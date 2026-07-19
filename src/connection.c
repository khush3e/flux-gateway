/*
 * connection.c — Bidirectional TCP connection pair relay implementation.
 */

#include "connection.h"
#include "net.h"
#include "buffer.h"
#include "stats.h"  /* Phase 6: byte/connection event recording */
#include "log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/socket.h>
#include <time.h>
#include "log.h"

struct connection_pair {
    event_loop_t *loop;
    int           client_fd;
    int           backend_fd;
    backend      *b;
    stats_t      *stats;  /* Phase 6: may be NULL if stats disabled */

    /* Client -> Backend buffer */
    buffer_t     *c2b_buf;

    /* Backend -> Client buffer */
    buffer_t     *b2c_buf;

    /* State flags */
    int           backend_connecting; /* 1 if connect() returned EINPROGRESS */
    int           client_eof;         /* 1 if client sent FIN */
    int           backend_eof;        /* 1 if backend sent FIN */

    /* Phase 7: Idle timeout & linked list */
    time_t        last_activity;
    struct connection_pair *next;
    struct connection_pair *prev;
};

static connection_pair_t *g_conn_list_head = NULL;

/* Helper to update the monitored event loop mask depending on buffer state */
static void update_event_masks(connection_pair_t *pair) {
    if (!pair || pair->client_fd < 0 || pair->backend_fd < 0) return;

    /* Client socket mask:
     * - EV_READ if we haven't seen client EOF and c2b_buf isn't full
     * - EV_WRITE if we have bytes waiting in b2c_buf to be written to client
     */
    uint32_t client_events = 0;
    if (!pair->client_eof && buffer_available_space(pair->c2b_buf) > 0) {
        client_events |= EV_READ;
    }
    if (buffer_available_data(pair->b2c_buf) > 0) {
        client_events |= EV_WRITE;
    }
    event_loop_mod(pair->loop, pair->client_fd, client_events, pair);

    /* Backend socket mask:
     * - EV_READ if we haven't seen backend EOF and b2c_buf isn't full
     * - EV_WRITE if we are still connecting OR if c2b_buf has bytes to write
     */
    uint32_t backend_events = 0;
    if (!pair->backend_eof && buffer_available_space(pair->b2c_buf) > 0) {
        backend_events |= EV_READ;
    }
    if (pair->backend_connecting || buffer_available_data(pair->c2b_buf) > 0) {
        backend_events |= EV_WRITE;
    }
    event_loop_mod(pair->loop, pair->backend_fd, backend_events, pair);
}

connection_pair_t *connection_create(event_loop_t *loop, int client_fd, int backend_fd,
                                     int backend_is_connecting, backend *b,
                                     stats_t *stats, int buf_init, int buf_max) {
    connection_pair_t *pair = calloc(1, sizeof(*pair));
    if (!pair) {
        perror("calloc connection_pair");
        return NULL;
    }

    pair->loop = loop;
    pair->client_fd = client_fd;
    pair->backend_fd = backend_fd;
    pair->backend_connecting = backend_is_connecting;
    pair->b = b;
    if (pair->b) {
        pair->b->ref_count++;
    }

    pair->last_activity = time(NULL);
    pair->stats = stats;  /* Phase 6 */
    
    pair->next = g_conn_list_head;
    pair->prev = NULL;
    if (g_conn_list_head) {
        g_conn_list_head->prev = pair;
    }
    g_conn_list_head = pair;

    pair->c2b_buf = buffer_create(buf_init, buf_max);
    pair->b2c_buf = buffer_create(buf_init, buf_max);
    if (!pair->c2b_buf || !pair->b2c_buf) {
        if (pair->c2b_buf) buffer_free(pair->c2b_buf);
        if (pair->b2c_buf) buffer_free(pair->b2c_buf);
        free(pair);
        return NULL;
    }

    /* Add both fds to the event loop initially */
    if (event_loop_add(loop, client_fd, EV_READ, pair) < 0) {
        if (pair->prev) pair->prev->next = pair->next;
        else g_conn_list_head = pair->next;
        if (pair->next) pair->next->prev = pair->prev;
        if (pair->b) pair->b->ref_count--;
        buffer_free(pair->c2b_buf);
        buffer_free(pair->b2c_buf);
        free(pair);
        return NULL;
    }

    uint32_t backend_initial_events = EV_READ | (backend_is_connecting ? EV_WRITE : 0);
    if (event_loop_add(loop, backend_fd, backend_initial_events, pair) < 0) {
        event_loop_del(loop, client_fd);
        if (pair->prev) pair->prev->next = pair->next;
        else g_conn_list_head = pair->next;
        if (pair->next) pair->next->prev = pair->prev;
        if (pair->b) pair->b->ref_count--;
        buffer_free(pair->c2b_buf);
        buffer_free(pair->b2c_buf);
        free(pair);
        return NULL;
    }

    update_event_masks(pair);

    /* Phase 6: record new connection event */
    stats_record_new_connection(pair->stats, pair->b);

    return pair;
}

void connection_close(connection_pair_t *pair) {
    if (!pair) return;

    /* Remove from list */
    if (pair->prev) pair->prev->next = pair->next;
    else g_conn_list_head = pair->next;
    if (pair->next) pair->next->prev = pair->prev;

    /* Phase 6: record connection close before decrementing active_connections */
    stats_record_closed_connection(pair->stats, pair->b);

    if (pair->b) {
        if (pair->b->active_connections > 0) pair->b->active_connections--;
        pair->b->ref_count--;
        if (pair->b->ref_count == 0 && pair->b->zombie) {
            free(pair->b);
        }
    }

    if (pair->client_fd >= 0) {
        event_loop_del(pair->loop, pair->client_fd);
        close(pair->client_fd);
        pair->client_fd = -1;
    }

    if (pair->backend_fd >= 0) {
        event_loop_del(pair->loop, pair->backend_fd);
        close(pair->backend_fd);
        pair->backend_fd = -1;
    }

    if (pair->c2b_buf) buffer_free(pair->c2b_buf);
    if (pair->b2c_buf) buffer_free(pair->b2c_buf);

    free(pair);
}

/* Check if the connection pair is fully finished and should be cleaned up */
static void check_lifecycle_and_cleanup(connection_pair_t *pair) {
    if (!pair) return;

    /* If both sides have signalled EOF and all in-flight data is flushed -> tear down */
    if (pair->client_eof && pair->backend_eof &&
        buffer_available_data(pair->c2b_buf) == 0 &&
        buffer_available_data(pair->b2c_buf) == 0) {
        connection_close(pair);
        return;
    }

    /* Client finished sending — forward the FIN to the backend once its buffer
     * is fully drained, so the backend knows the request stream is complete. */
    if (pair->client_eof && buffer_available_data(pair->c2b_buf) == 0 && pair->backend_fd >= 0) {
        shutdown(pair->backend_fd, SHUT_WR);
    }

    /* Backend finished sending — close the write side to the client once all
     * buffered response data has been delivered. */
    if (pair->backend_eof && buffer_available_data(pair->b2c_buf) == 0 && pair->client_fd >= 0) {
        shutdown(pair->client_fd, SHUT_WR);
    }

    update_event_masks(pair);
}

static int flush_buffer_to_fd(connection_pair_t *pair, int fd, buffer_t *buf, int is_client_to_backend) {
    if (fd < 0 || buffer_available_data(buf) == 0) return 0;

    char tmp[8192];
    size_t to_write = buffer_peek(buf, tmp, sizeof(tmp));
    if (to_write == 0) return 0;

    ssize_t written = write(fd, tmp, to_write);
    if (written < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
        return -1;
    }
    buffer_consume(buf, (size_t)written);
    if (pair) pair->last_activity = time(NULL);
    
    /* Phase 6: record bytes relayed.
     * is_client_to_backend=1 → bytes travelling client→backend (bytes_out from backend's perspective)
     * is_client_to_backend=0 → bytes travelling backend→client (bytes_in  from backend's perspective) */
    if (is_client_to_backend) {
        stats_record_bytes(pair->stats, pair->b, 0, (uint64_t)written);
    } else {
        stats_record_bytes(pair->stats, pair->b, (uint64_t)written, 0);
    }
    
    return (int)written;
}

static void handle_client_events(connection_pair_t *pair, uint32_t events) {
    if (events & EV_ERR) {
        connection_close(pair);
        return;
    }

    /* Read from client into c2b_buf */
    if ((events & (EV_READ | EV_HUP)) && !pair->client_eof && buffer_available_space(pair->c2b_buf) > 0) {
        int is_eof = 0;
        char tmp[8192];
        size_t space = buffer_available_space(pair->c2b_buf);
        size_t read_len = sizeof(tmp) < space ? sizeof(tmp) : space;
        
        ssize_t n = safe_read(pair->client_fd, tmp, read_len, &is_eof);
        if (n < 0 && !is_eof) {
            connection_close(pair);
            return;
        }
        if (n > 0) {
            buffer_write(pair->c2b_buf, tmp, (size_t)n);
            /* Try to flush immediately to backend: client→backend = direction 1 */
            if (!pair->backend_connecting) {
                if (flush_buffer_to_fd(pair, pair->backend_fd, pair->c2b_buf, 1) < 0) {
                    connection_close(pair);
                    return;
                }
            }
        }
        if (is_eof) {
            pair->client_eof = 1;
        }
    }

    /* Write pending bytes from b2c_buf to client */
    if ((events & EV_WRITE) && buffer_available_data(pair->b2c_buf) > 0) {
        if (flush_buffer_to_fd(pair, pair->client_fd, pair->b2c_buf, 0) < 0) {
            connection_close(pair);
            return;
        }
    }

    check_lifecycle_and_cleanup(pair);
}

time_t connection_last_activity(const connection_pair_t *pair) {
    return pair ? pair->last_activity : 0;
}

void connection_check_all_timeouts(int idle_timeout_secs, int connect_timeout_secs) {
    if (idle_timeout_secs <= 0 && connect_timeout_secs <= 0) return;
    
    time_t now = time(NULL);
    connection_pair_t *curr = g_conn_list_head;
    while (curr) {
        connection_pair_t *next = curr->next;
        
        int is_connecting = curr->backend_connecting;
        int active_timeout = is_connecting ? connect_timeout_secs : idle_timeout_secs;
        
        if (active_timeout > 0 && now - curr->last_activity > (time_t)active_timeout) {
            log_debug("Closing connection due to timeout (client_fd=%d, backend_fd=%d, connecting=%d)", 
                     curr->client_fd, curr->backend_fd, is_connecting);
            connection_close(curr);
        }
        curr = next;
    }
}

static void handle_backend_events(connection_pair_t *pair, uint32_t events) {
    if (events & EV_ERR) {
        connection_close(pair);
        return;
    }
    /* EV_HUP: backend closed its write side (sent FIN). There may still be bytes
     * in the kernel recv buffer to read — fall through to the read path below
     * which will drain them, then return 0=EOF and set backend_eof. */
    if (events & EV_HUP) {
        events |= EV_READ; /* ensure we attempt a read to drain remaining data */
    }

    /* If non-blocking connect() just completed, check SO_ERROR */
    if (pair->backend_connecting && (events & EV_WRITE)) {
        int err = 0;
        socklen_t len = sizeof(err);
        if (getsockopt(pair->backend_fd, SOL_SOCKET, SO_ERROR, &err, &len) < 0 || err != 0) {
            /* Backend connection failed */
            connection_close(pair);
            return;
        }
        pair->backend_connecting = 0;
    }

    /* Read from backend into b2c_buf */
    if ((events & EV_READ) && !pair->backend_eof && buffer_available_space(pair->b2c_buf) > 0) {
        int is_eof = 0;
        char tmp[8192];
        size_t space = buffer_available_space(pair->b2c_buf);
        size_t read_len = sizeof(tmp) < space ? sizeof(tmp) : space;
        
        ssize_t n = safe_read(pair->backend_fd, tmp, read_len, &is_eof);
        if (n < 0 && !is_eof) {
            connection_close(pair);
            return;
        }
        if (n > 0) {
            buffer_write(pair->b2c_buf, tmp, (size_t)n);
            pair->last_activity = time(NULL);
            /* Try to flush immediately to client */
            /* backend→client = direction 0 */
            if (flush_buffer_to_fd(pair, pair->client_fd, pair->b2c_buf, 0) < 0) {
                connection_close(pair);
                return;
            }
        }
        if (is_eof) {
            pair->backend_eof = 1;
        }
    }

    /* Write pending bytes from c2b_buf to backend */
    if ((events & EV_WRITE) && !pair->backend_connecting && buffer_available_data(pair->c2b_buf) > 0) {
        if (flush_buffer_to_fd(pair, pair->backend_fd, pair->c2b_buf, 1) < 0) {
            connection_close(pair);
            return;
        }
    }

    check_lifecycle_and_cleanup(pair);
}

void connection_on_event(connection_pair_t *pair, int fd, uint32_t events) {
    if (!pair) return;

    if (fd == pair->client_fd) {
        handle_client_events(pair, events);
    } else if (fd == pair->backend_fd) {
        handle_backend_events(pair, events);
    }
}
