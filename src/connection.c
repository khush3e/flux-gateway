/*
 * connection.c — Bidirectional TCP connection pair relay implementation.
 */

#include "connection.h"
#include "net.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/socket.h>

struct connection_pair {
    event_loop_t *loop;
    int           client_fd;
    int           backend_fd;

    /* Client -> Backend buffer */
    char          c2b_buf[RELAY_BUF_SIZE];
    size_t        c2b_len;

    /* Backend -> Client buffer */
    char          b2c_buf[RELAY_BUF_SIZE];
    size_t        b2c_len;

    /* State flags */
    int           backend_connecting; /* 1 if connect() returned EINPROGRESS */
    int           client_eof;         /* 1 if client sent FIN */
    int           backend_eof;        /* 1 if backend sent FIN */
};

/* Helper to update the monitored event loop mask depending on buffer state */
static void update_event_masks(connection_pair_t *pair) {
    if (!pair || pair->client_fd < 0 || pair->backend_fd < 0) return;

    /* Client socket mask:
     * - EV_READ if we haven't seen client EOF and c2b_buf isn't full
     * - EV_WRITE if we have bytes waiting in b2c_buf to be written to client
     */
    uint32_t client_events = 0;
    if (!pair->client_eof && pair->c2b_len < RELAY_BUF_SIZE) {
        client_events |= EV_READ;
    }
    if (pair->b2c_len > 0) {
        client_events |= EV_WRITE;
    }
    event_loop_mod(pair->loop, pair->client_fd, client_events, pair);

    /* Backend socket mask:
     * - EV_READ if we haven't seen backend EOF and b2c_buf isn't full
     * - EV_WRITE if we are still connecting OR if c2b_buf has bytes to write
     */
    uint32_t backend_events = 0;
    if (!pair->backend_eof && pair->b2c_len < RELAY_BUF_SIZE) {
        backend_events |= EV_READ;
    }
    if (pair->backend_connecting || pair->c2b_len > 0) {
        backend_events |= EV_WRITE;
    }
    event_loop_mod(pair->loop, pair->backend_fd, backend_events, pair);
}

connection_pair_t *connection_create(event_loop_t *loop, int client_fd, int backend_fd, int backend_is_connecting) {
    connection_pair_t *pair = calloc(1, sizeof(*pair));
    if (!pair) {
        perror("calloc connection_pair");
        return NULL;
    }

    pair->loop = loop;
    pair->client_fd = client_fd;
    pair->backend_fd = backend_fd;
    pair->backend_connecting = backend_is_connecting;

    /* Add both fds to the event loop initially */
    if (event_loop_add(loop, client_fd, EV_READ, pair) < 0) {
        free(pair);
        return NULL;
    }

    uint32_t backend_initial_events = EV_READ | (backend_is_connecting ? EV_WRITE : 0);
    if (event_loop_add(loop, backend_fd, backend_initial_events, pair) < 0) {
        event_loop_del(loop, client_fd);
        free(pair);
        return NULL;
    }

    update_event_masks(pair);
    return pair;
}

void connection_close(connection_pair_t *pair) {
    if (!pair) return;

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

    free(pair);
}

/* Check if the connection pair is fully finished and should be cleaned up */
static void check_lifecycle_and_cleanup(connection_pair_t *pair) {
    /* If both sides have closed/EOF and all buffers are fully drained -> close */
    if (pair->client_eof && pair->backend_eof && pair->c2b_len == 0 && pair->b2c_len == 0) {
        connection_close(pair);
        return;
    }
    /* If client disconnected and we have nothing left to send to backend, shutdown write side */
    if (pair->client_eof && pair->c2b_len == 0 && pair->backend_fd >= 0) {
        shutdown(pair->backend_fd, SHUT_WR);
    }
    /* If backend disconnected and we have nothing left to send to client, shutdown write side */
    if (pair->backend_eof && pair->b2c_len == 0 && pair->client_fd >= 0) {
        shutdown(pair->client_fd, SHUT_WR);
    }
    /* If either side is closed and buffer to the peer is empty and peer already EOF -> close */
    if ((pair->client_eof && pair->c2b_len == 0 && pair->backend_eof) ||
        (pair->backend_eof && pair->b2c_len == 0 && pair->client_eof)) {
        connection_close(pair);
        return;
    }

    update_event_masks(pair);
}

static void flush_buffer_to_fd(int fd, char *buf, size_t *len) {
    if (*len == 0 || fd < 0) return;

    ssize_t n = safe_write(fd, buf, *len);
    if (n < 0) {
        /* Fatal write error (e.g. ECONNRESET, EPIPE) */
        *len = 0;
        return;
    }
    if (n > 0) {
        if ((size_t)n < *len) {
            memmove(buf, buf + n, *len - (size_t)n);
            *len -= (size_t)n;
        } else {
            *len = 0;
        }
    }
}

static void handle_client_events(connection_pair_t *pair, uint32_t events) {
    if (events & (EV_ERR | EV_HUP)) {
        connection_close(pair);
        return;
    }

    /* Read from client into c2b_buf */
    if ((events & EV_READ) && !pair->client_eof && pair->c2b_len < RELAY_BUF_SIZE) {
        int is_eof = 0;
        ssize_t n = safe_read(pair->client_fd, pair->c2b_buf + pair->c2b_len,
                              RELAY_BUF_SIZE - pair->c2b_len, &is_eof);
        if (n < 0 && !is_eof) {
            connection_close(pair);
            return;
        }
        if (n > 0) {
            pair->c2b_len += (size_t)n;
            /* Try to flush immediately to backend */
            if (!pair->backend_connecting) {
                flush_buffer_to_fd(pair->backend_fd, pair->c2b_buf, &pair->c2b_len);
            }
        }
        if (is_eof) {
            pair->client_eof = 1;
        }
    }

    /* Write pending bytes from b2c_buf to client */
    if ((events & EV_WRITE) && pair->b2c_len > 0) {
        ssize_t n = safe_write(pair->client_fd, pair->b2c_buf, pair->b2c_len);
        if (n < 0) {
            connection_close(pair);
            return;
        }
        if (n > 0) {
            if ((size_t)n < pair->b2c_len) {
                memmove(pair->b2c_buf, pair->b2c_buf + n, pair->b2c_len - (size_t)n);
                pair->b2c_len -= (size_t)n;
            } else {
                pair->b2c_len = 0;
            }
        }
    }

    check_lifecycle_and_cleanup(pair);
}

static void handle_backend_events(connection_pair_t *pair, uint32_t events) {
    if (events & (EV_ERR | EV_HUP)) {
        connection_close(pair);
        return;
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
    if ((events & EV_READ) && !pair->backend_eof && pair->b2c_len < RELAY_BUF_SIZE) {
        int is_eof = 0;
        ssize_t n = safe_read(pair->backend_fd, pair->b2c_buf + pair->b2c_len,
                              RELAY_BUF_SIZE - pair->b2c_len, &is_eof);
        if (n < 0 && !is_eof) {
            connection_close(pair);
            return;
        }
        if (n > 0) {
            pair->b2c_len += (size_t)n;
            /* Try to flush immediately to client */
            flush_buffer_to_fd(pair->client_fd, pair->b2c_buf, &pair->b2c_len);
        }
        if (is_eof) {
            pair->backend_eof = 1;
        }
    }

    /* Write pending bytes from c2b_buf to backend */
    if ((events & EV_WRITE) && !pair->backend_connecting && pair->c2b_len > 0) {
        ssize_t n = safe_write(pair->backend_fd, pair->c2b_buf, pair->c2b_len);
        if (n < 0) {
            connection_close(pair);
            return;
        }
        if (n > 0) {
            if ((size_t)n < pair->c2b_len) {
                memmove(pair->c2b_buf, pair->c2b_buf + n, pair->c2b_len - (size_t)n);
                pair->c2b_len -= (size_t)n;
            } else {
                pair->c2b_len = 0;
            }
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
