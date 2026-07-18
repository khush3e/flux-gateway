/*
 * stats.c — Runtime counters and plaintext admin TCP endpoint.
 *
 * Design decisions
 * ----------------
 * 1. Per-backend byte/connection counters are stored in the `backend` struct
 *    (config.h Phase 6 fields). stats_t only holds global aggregates to avoid
 *    duplicating data that's already co-located with the backend.
 *
 * 2. The admin endpoint is one-shot: on connect we format and write the full
 *    dump, then close the client fd. This keeps the implementation simple,
 *    avoids managing a partial-write state machine for the admin path, and
 *    works perfectly with `nc localhost 8090` or `curl telnet://localhost:8090`.
 *
 * 3. We register up to MAX_ADMIN_CLIENTS admin connections in the event loop.
 *    Each writes its dump on the first EV_WRITE and closes. We keep track of
 *    open admin fds so stats_destroy() can clean them up.
 *
 * Phase 8 readiness
 * -----------------
 * Replace `uint64_t` counter fields with `_Atomic uint64_t` and use
 * atomic_fetch_add() in stats_record_* — no structural changes needed.
 */

#include "stats.h"
#include "log.h"
#include "net.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#define MAX_ADMIN_CLIENTS 16

/* ── Admin client context ────────────────────────────────────────────────── */

typedef struct {
    stats_t *stats;
    int      fd;
} admin_client_ctx_t;

/* ── Stats struct ────────────────────────────────────────────────────────── */

struct stats {
    gateway_config *cfg;
    event_loop_t   *loop;
    time_t          start_time;

    /* Global counters
     * Phase 8: change to _Atomic uint64_t for lock-free multi-thread access */
    uint64_t total_connections;
    uint64_t active_connections;
    uint64_t bytes_in_total;
    uint64_t bytes_out_total;
    uint64_t backend_errors;

    /* Admin endpoint */
    int admin_listen_fd;                             /* -1 if disabled */
    admin_client_ctx_t *admin_clients[MAX_ADMIN_CLIENTS]; /* open admin conns */
};

/* ── Internal helpers ────────────────────────────────────────────────────── */

/* Format a byte count into a human-readable string (B / KB / MB / GB). */
static void format_bytes(uint64_t bytes, char *buf, size_t bufsz) {
    if (bytes >= (uint64_t)1024 * 1024 * 1024) {
        snprintf(buf, bufsz, "%.2fGB", (double)bytes / (1024.0 * 1024 * 1024));
    } else if (bytes >= 1024 * 1024) {
        snprintf(buf, bufsz, "%.2fMB", (double)bytes / (1024.0 * 1024));
    } else if (bytes >= 1024) {
        snprintf(buf, bufsz, "%.2fKB", (double)bytes / 1024.0);
    } else {
        snprintf(buf, bufsz, "%lluB", (unsigned long long)bytes);
    }
}

/* Format gateway uptime from start_time to now. */
static void format_uptime(time_t start_time, char *buf, size_t bufsz) {
    time_t now     = time(NULL);
    long   elapsed = (long)(now - start_time);
    long   h       = elapsed / 3600;
    long   m       = (elapsed % 3600) / 60;
    long   s       = elapsed % 60;
    snprintf(buf, bufsz, "%ldh %ldm %lds", h, m, s);
}

/*
 * Build the complete plaintext stats dump into a heap-allocated buffer.
 * Caller must free() the result.
 * Returns NULL on allocation failure.
 */
static char *build_stats_dump(stats_t *s) {
    /* Use a dynamically grown buffer via repeated snprintf + realloc.
     * We pre-estimate: 512 header bytes + 256 bytes per backend. */
    int capacity = 512 + 256 * 8; /* start generous */
    char *buf = malloc((size_t)capacity);
    if (!buf) return NULL;

    int pos = 0;

#define APPEND(...) do { \
    int _n = snprintf(buf + pos, (size_t)(capacity - pos), __VA_ARGS__); \
    if (_n < 0) { free(buf); return NULL; } \
    if (pos + _n >= capacity) { \
        capacity = (pos + _n + 1) * 2; \
        char *_tmp = realloc(buf, (size_t)capacity); \
        if (!_tmp) { free(buf); return NULL; } \
        buf = _tmp; \
        _n = snprintf(buf + pos, (size_t)(capacity - pos), __VA_ARGS__); \
    } \
    pos += _n; \
} while (0)

    char uptime[64];
    format_uptime(s->start_time, uptime, sizeof(uptime));

    char bin_total[32], bout_total[32];
    format_bytes(s->bytes_in_total,  bin_total,  sizeof(bin_total));
    format_bytes(s->bytes_out_total, bout_total, sizeof(bout_total));

    APPEND("=== Traffic Gateway Stats ===\n");
    APPEND("uptime:             %s\n",   uptime);
    APPEND("total_connections:  %llu\n", (unsigned long long)s->total_connections);
    APPEND("active_connections: %llu\n", (unsigned long long)s->active_connections);
    APPEND("bytes_in:           %s\n",   bin_total);
    APPEND("bytes_out:          %s\n",   bout_total);
    APPEND("backend_errors:     %llu\n", (unsigned long long)s->backend_errors);
    APPEND("\n");

    for (int i = 0; i < s->cfg->service_count; i++) {
        service_config *svc = &s->cfg->services[i];
        const char *strat = "round_robin";
        if (svc->strategy == LB_LEAST_CONN)   strat = "least_conn";
        if (svc->strategy == LB_WEIGHTED_RR)  strat = "weighted_rr";

        APPEND("[service:%s]  listen=%s:%d  strategy=%s\n",
               svc->name, svc->listen_host, svc->listen_port, strat);

        for (int j = 0; j < svc->backend_count; j++) {
            backend *b = &svc->backends[j];
            char bin[32], bout[32];
            format_bytes(b->bytes_in,  bin,  sizeof(bin));
            format_bytes(b->bytes_out, bout, sizeof(bout));

            char host_port[300];
            snprintf(host_port, sizeof(host_port), "%s:%d", b->host, b->port);

            APPEND("  backend %-22s  %-4s  active=%-5d  total=%-8llu  bytes_in=%-10s  bytes_out=%s\n",
                   host_port,
                   b->healthy ? "UP" : "DOWN",
                   b->active_connections,
                   (unsigned long long)b->total_connections,
                   bin, bout);
        }
        APPEND("\n");
    }

#undef APPEND

    return buf;
}

/* Locate a free slot in s->admin_clients[]. Returns -1 if full. */
static int find_free_admin_slot(stats_t *s) {
    for (int i = 0; i < MAX_ADMIN_CLIENTS; i++) {
        if (!s->admin_clients[i]) return i;
    }
    return -1;
}

/* ── Event callbacks ─────────────────────────────────────────────────────── */

void stats_on_admin_client(int fd, uint32_t events, void *ctx) {
    admin_client_ctx_t *ac = (admin_client_ctx_t *)ctx;
    stats_t            *s  = ac->stats;

    if (events & EV_WRITE) {
        char *dump = build_stats_dump(s);
        if (dump) {
            /* Best-effort write — partial writes on admin path are acceptable */
            size_t len  = strlen(dump);
            size_t sent = 0;
            while (sent < len) {
                ssize_t w = write(fd, dump + sent, len - sent);
                if (w <= 0) {
                    if (w < 0 && errno == EINTR) continue;
                    break;
                }
                sent += (size_t)w;
            }
            free(dump);
        }
    }

    /* Close admin client after the dump regardless of events */
    event_loop_del(s->loop, fd);
    close(fd);

    /* Clear the slot */
    for (int i = 0; i < MAX_ADMIN_CLIENTS; i++) {
        if (s->admin_clients[i] && s->admin_clients[i]->fd == fd) {
            free(s->admin_clients[i]);
            s->admin_clients[i] = NULL;
            break;
        }
    }

    log_debug("Admin client fd=%d disconnected after stats dump", fd);
}

void stats_on_admin_accept(int fd, uint32_t events, void *ctx) {
    stats_t *s = (stats_t *)ctx;
    if (!(events & EV_READ)) return;

    while (1) {
        struct sockaddr_in addr;
        socklen_t addrlen = sizeof(addr);
        int cfd = accept(fd, (struct sockaddr *)&addr, &addrlen);
        if (cfd < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            if (errno == EINTR) continue;
            log_error("stats admin accept: %s", strerror(errno));
            break;
        }

        int slot = find_free_admin_slot(s);
        if (slot < 0) {
            log_warn("Admin client limit reached — rejecting fd=%d", cfd);
            close(cfd);
            continue;
        }

        if (make_socket_nonblocking(cfd) < 0) {
            close(cfd);
            continue;
        }

        admin_client_ctx_t *ac = malloc(sizeof(*ac));
        if (!ac) {
            close(cfd);
            continue;
        }
        ac->stats = s;
        ac->fd    = cfd;
        s->admin_clients[slot] = ac;

        /* Register for write-ready so we flush the dump immediately */
        event_loop_add_fd(s->loop, cfd, EV_WRITE, stats_on_admin_client, ac);

        char ip[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &addr.sin_addr, ip, sizeof(ip));
        log_debug("Admin client connected from %s:%d (fd=%d)", ip, ntohs(addr.sin_port), cfd);
    }
}

/* ── Lifecycle ───────────────────────────────────────────────────────────── */

stats_t *stats_create(gateway_config *cfg, event_loop_t *loop, time_t start_time) {
    stats_t *s = calloc(1, sizeof(*s));
    if (!s) return NULL;

    s->cfg            = cfg;
    s->loop           = loop;
    s->start_time     = start_time;
    s->admin_listen_fd = -1;

    if (cfg->admin_port > 0) {
        int lfd = create_listener(cfg->admin_port);
        if (lfd < 0) {
            log_error("Failed to create admin listener on port %d", cfg->admin_port);
            /* Non-fatal: continue without admin endpoint */
        } else {
            s->admin_listen_fd = lfd;
            if (event_loop_add_fd(loop, lfd, EV_READ, stats_on_admin_accept, s) < 0) {
                log_error("Failed to register admin listener in event loop");
                close(lfd);
                s->admin_listen_fd = -1;
            } else {
                log_info("Admin stats endpoint listening on port %d", cfg->admin_port);
            }
        }
    }

    return s;
}

void stats_destroy(stats_t *s) {
    if (!s) return;

    /* Close all open admin clients */
    for (int i = 0; i < MAX_ADMIN_CLIENTS; i++) {
        if (s->admin_clients[i]) {
            event_loop_del(s->loop, s->admin_clients[i]->fd);
            close(s->admin_clients[i]->fd);
            free(s->admin_clients[i]);
            s->admin_clients[i] = NULL;
        }
    }

    /* Close admin listener */
    if (s->admin_listen_fd >= 0) {
        event_loop_del(s->loop, s->admin_listen_fd);
        close(s->admin_listen_fd);
    }

    free(s);
}

/* ── Recording functions ─────────────────────────────────────────────────── */

void stats_record_bytes(stats_t *s, backend *b, uint64_t bytes_in, uint64_t bytes_out) {
    if (!s) return;
    s->bytes_in_total  += bytes_in;
    s->bytes_out_total += bytes_out;
    if (b) {
        b->bytes_in  += bytes_in;
        b->bytes_out += bytes_out;
    }
}

void stats_record_new_connection(stats_t *s, backend *b) {
    if (!s) return;
    s->total_connections++;
    s->active_connections++;
    if (b) {
        b->total_connections++;
    }
}

void stats_record_closed_connection(stats_t *s, backend *b) {
    if (!s) return;
    if (s->active_connections > 0) s->active_connections--;
    (void)b;  /* reserved for per-backend active tracking in Phase 7 */
}

void stats_record_backend_error(stats_t *s, backend *b) {
    if (!s) return;
    s->backend_errors++;
    (void)b;
}

/* ── Accessors ───────────────────────────────────────────────────────────── */

uint64_t stats_active_connections(const stats_t *s) {
    return s ? s->active_connections : 0;
}

uint64_t stats_total_connections(const stats_t *s) {
    return s ? s->total_connections : 0;
}

uint64_t stats_backend_errors(const stats_t *s) {
    return s ? s->backend_errors : 0;
}
