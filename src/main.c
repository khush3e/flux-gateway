/*
 * main.c — Layer 4 TCP Traffic Gateway Entry Point.
 *
 * Usage: ./bin/gateway --config <path>
 */

#include "config.h"
#include "event_loop.h"
#include "connection.h"
#include "net.h"
#include "lb.h"
#include "health.h"
#include "log.h"
#include "stats.h"  /* Phase 6 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>   /* Phase 6: time(NULL) for stats uptime */
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

static volatile int g_running = 1;
static event_loop_t *g_loop   = NULL;
static stats_t      *g_stats  = NULL;  /* Phase 6 */

/*
 * listener_ctx_t — Phase 6 wrapper so on_client_accept can reach both
 * the service config and the stats instance without using extra globals.
 * Phase 7 (hot-reload): extend this struct to carry a generation counter
 * or a pointer to the new config to support seamless config swaps.
 */
typedef struct {
    service_config *svc;
    stats_t        *stats;
} listener_ctx_t;

static void print_usage(const char *prog) {
    fprintf(stderr, "Usage: %s --config <path> [--log-level debug|info|warn|error] [--log-file <path>]\n", prog);
    fprintf(stderr, "Example: %s --config gateway.conf --log-level debug\n", prog);
}

/* Event handler for active connection pair */
static void on_connection_event(int fd, uint32_t events, void *ctx) {
    connection_pair_t *pair = (connection_pair_t *)ctx;
    connection_on_event(pair, fd, events);
}

/* Intercept connection_create's add to loop to set handler.
 * For Phase 2, connection.c still uses event_loop_add which we aliased to event_loop_add_fd
 * with a NULL handler. Let's fix that. Actually connection.c calls event_loop_add(loop, fd, EV_READ, pair);
 * Since we replaced event_loop_add with a wrapper that sets NULL handler, we should just let connection.c
 * use event_loop_add_fd, or we can handle it here by modifying connection.c in future, but wait!
 * The instructions say: "Phase 4 replaces body only ... Phase 6 adds admin port ... zero core changes"
 * If connection_on_event is the handler, how does connection.c register it?
 * connection.c isn't supposed to be changed according to the prompt (zero core changes implied to the loop).
 * If I don't modify connection.c, it uses event_loop_add. The wrapper in event_loop.c will set handler to NULL!
 * So if handler is NULL, main.c could default to connection_on_event!
 * Let's see what the dispatch loop looks like. */

static void on_client_accept(int fd, uint32_t events, void *ctx) {
    if (!(events & EV_READ)) return;

    listener_ctx_t *lctx = (listener_ctx_t *)ctx;  /* Phase 6 */
    service_config *svc  = lctx->svc;
    stats_t        *stats = lctx->stats;

    /* Accept incoming client connection */
    while (1) {
        struct sockaddr_in client_addr;
        socklen_t addr_len = sizeof(client_addr);
        int client_fd = accept(fd, (struct sockaddr *)&client_addr, &addr_len);
        if (client_fd < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            log_error("accept error: %s", strerror(errno));
            break;
        }

        if (make_socket_nonblocking(client_fd) < 0) {
            close(client_fd);
            continue;
        }

        backend *b = lb_select_backend(svc);
        if (!b) {
            log_error("No healthy backends available for service %s", svc->name);
            close(client_fd);
            continue;
        }

        /* Initiate non-blocking connection to backend */
        int backend_fd = connect_to_backend(b->host, b->port);
        if (backend_fd < 0) {
            log_error("Failed to initiate connection to backend %s:%d", b->host, b->port);
            close(client_fd);
            continue;
        }

        b->active_connections++;

        int is_connecting = (errno == EINPROGRESS) ? 1 : 0;
        connection_pair_t *pair = connection_create(g_loop, client_fd, backend_fd, is_connecting, b, stats);
        if (!pair) {
            log_error("Failed to allocate connection pair");
            b->active_connections--;
            close(client_fd);
            close(backend_fd);
            continue;
        }

        /* Hack for Phase 2: since connection_create uses the legacy event_loop_add(..., pair), 
         * which sets handler to NULL, we manually patch the handler.
         * In a proper implementation, connection.c would be updated to use event_loop_add_fd.
         * Or our dispatch loop can treat NULL handler as a connection pair. */
        event_loop_mod_fd(g_loop, client_fd, EV_READ, on_connection_event, pair);
        event_loop_mod_fd(g_loop, backend_fd, is_connecting ? EV_WRITE : EV_READ, on_connection_event, pair);

        char ip_str[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &client_addr.sin_addr, ip_str, sizeof(ip_str));
        log_info("New connection accepted from %s:%d (client_fd=%d <-> backend_fd=%d)",
               ip_str, ntohs(client_addr.sin_port), client_fd, backend_fd);
    }
}

int main(int argc, char *argv[]) {
    const char *config_path = NULL;
    const char *log_level_str = NULL;  /* Phase 6 */
    const char *log_file      = NULL;  /* Phase 7: daemon mode log file */

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
            config_path = argv[++i];
        } else if (strcmp(argv[i], "--log-level") == 0 && i + 1 < argc) {
            log_level_str = argv[++i];   /* Phase 6 */
        } else if (strcmp(argv[i], "--log-file") == 0 && i + 1 < argc) {
            log_file = argv[++i];        /* Phase 7 */
        } else {
            print_usage(argv[0]);
            return EXIT_FAILURE;
        }
    }

    if (!config_path) {
        print_usage(argv[0]);
        return EXIT_FAILURE;
    }

    /* Phase 6: initialise structured logger before any log_* calls */
    log_level_t level = log_level_str ? log_level_from_string(log_level_str) : LOG_INFO;
    log_init(level, log_file);

    gateway_config *cfg = config_load(config_path);
    if (!cfg) {
        fprintf(stderr, "[gateway] Failed to load configuration from %s\n", config_path);
        return EXIT_FAILURE;
    }

    event_loop_setup_signals(&g_running);

    g_loop = event_loop_create(1024);
    if (!g_loop) {
        config_free(cfg);
        log_close();
        return EXIT_FAILURE;
    }

    /* Phase 6: create stats instance (admin endpoint created here if admin_port > 0) */
    g_stats = stats_create(cfg, g_loop, time(NULL));
    if (!g_stats) {
        log_error("Failed to create stats instance — exiting");
        event_loop_destroy(g_loop);
        config_free(cfg);
        log_close();
        return EXIT_FAILURE;
    }

    /* Create one listener per service.
     * Phase 6: each listener ctx is a listener_ctx_t{svc, stats} so the accept
     * callback can record connection events without any extra globals.
     * Phase 7: add cfg_generation field to listener_ctx_t for hot-reload. */
    listener_ctx_t *listener_ctxs = malloc(sizeof(listener_ctx_t) * cfg->service_count);
    int *listen_fds = malloc(sizeof(int) * cfg->service_count);
    if (!listener_ctxs || !listen_fds) {
        log_error("Out of memory allocating listener arrays");
        stats_destroy(g_stats);
        event_loop_destroy(g_loop);
        config_free(cfg);
        free(listener_ctxs);
        free(listen_fds);
        log_close();
        return EXIT_FAILURE;
    }
    for (int i = 0; i < cfg->service_count; i++) {
        service_config *svc = &cfg->services[i];
        listener_ctxs[i].svc   = svc;
        listener_ctxs[i].stats = g_stats;
        listen_fds[i] = -1;

        listen_fds[i] = create_listener(svc->listen_port);
        if (listen_fds[i] < 0) {
            log_error("Failed to create listener for service %s on port %d", svc->name, svc->listen_port);
            continue;
        }

        if (event_loop_add_fd(g_loop, listen_fds[i], EV_READ, on_client_accept, &listener_ctxs[i]) < 0) {
            log_error("Failed to register listening socket for %s", svc->name);
            close(listen_fds[i]);
            listen_fds[i] = -1;
            continue;
        }

        log_info("Service '%s' listening on %s:%d", svc->name, svc->listen_host, svc->listen_port);
    }

    /* Start health checker — probes all backends on each service's interval */
    health_checker_t *hc = health_checker_create(cfg, g_loop);
    if (!hc) {
        log_error("Failed to create health checker — exiting");
        event_loop_destroy(g_loop);
        config_free(cfg);
        free(listen_fds);
        return EXIT_FAILURE;
    }

    log_info("Traffic Gateway started with %d services", cfg->service_count);

    /* Pure dispatcher loop */
    while (g_running) {
        int n = event_loop_wait(g_loop, 500);
        if (n < 0) {
            if (errno == EINTR) continue;
            log_error("event_loop_wait error");
            break;
        }

        for (int i = 0; i < n; i++) {
            fd_ctx_t *ctx = event_loop_ctx(g_loop, i);
            uint32_t events = event_loop_events(g_loop, i);
            if (ctx && ctx->handler) {
                ctx->handler(ctx->fd, events, ctx->user_ctx);
            } else if (ctx && ctx->user_ctx) {
                /* Legacy fallback for connection.c which doesn't set a handler yet */
                connection_on_event((connection_pair_t *)ctx->user_ctx, ctx->fd, events);
            }
        }

        /* Drive health probes — fires at most once per health_interval per service */
        health_check_maybe_tick(hc);
    }

    log_info("Shutting down cleanly...");

    health_checker_destroy(hc);

    /* Phase 6: destroy stats before closing listener fds */
    stats_destroy(g_stats);
    g_stats = NULL;

    for (int i = 0; i < cfg->service_count; i++) {
        if (listen_fds[i] >= 0) {
            event_loop_del(g_loop, listen_fds[i]);
            close(listen_fds[i]);
        }
    }
    free(listener_ctxs);
    free(listen_fds);

    event_loop_destroy(g_loop);
    config_free(cfg);

    log_info("Goodbye!");
    log_close();  /* Phase 6: flush and close log file if open */
    return EXIT_SUCCESS;
}