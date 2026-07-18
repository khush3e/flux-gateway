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
#include "ratelimit.h"
#include "stats.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>   /* Phase 6: time(NULL) for stats uptime */
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <signal.h>
#include <time.h>

static volatile int g_running = 1;
static volatile int g_draining = 0;
static volatile int g_reload = 0;
static time_t g_drain_start = 0;

static event_loop_t *g_loop = NULL;
static gateway_config *g_cfg = NULL;
static stats_t      *g_stats  = NULL;

/*
 * listener_ctx_t — Phase 6 wrapper so on_client_accept can reach both
 * the service config and the stats instance without using extra globals.
 * Phase 7 (hot-reload): extend this struct to carry a generation counter
 * or a pointer to the new config to support seamless config swaps.
 */
typedef struct {
    service_config *svc;
    stats_t        *stats;
    ratelimit_t    *rl;
} listener_ctx_t;

static listener_ctx_t *g_listener_ctxs = NULL;
static int *g_listen_fds = NULL;

static void print_usage(const char *prog) {
    fprintf(stderr, "Usage: %s --config <path> [--log-level debug|info|warn|error] [--log-file <path>]\n", prog);
    fprintf(stderr, "Example: %s --config gateway.conf --log-level debug\n", prog);
}

static void sig_handler(int signo) {
    if (signo == SIGTERM) {
        g_draining = 1;
        if (g_drain_start == 0) {
            g_drain_start = time(NULL);
        }
    } else if (signo == SIGHUP) {
        g_reload = 1;
    } else if (signo == SIGINT) {
        g_running = 0;
    }
}

static void setup_signals() {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = sig_handler;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT,  &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP,  &sa, NULL);
}

static int get_total_active_connections(gateway_config *cfg) {
    int total = 0;
    for (int i = 0; i < cfg->service_count; i++) {
        for (int j = 0; j < cfg->services[i].backend_count; j++) {
            if (cfg->services[i].backends[j]) {
                total += cfg->services[i].backends[j]->active_connections;
            }
        }
    }
    return total;
}

static void handle_hot_reload(const char *path) {
    log_info("Reloading configuration from %s...", path);
    gateway_config *new_cfg = config_load(path);
    if (!new_cfg) {
        log_error("SIGHUP reload failed — keeping old config");
        return;
    }

    g_cfg->max_connections = new_cfg->max_connections;
    g_cfg->drain_timeout = new_cfg->drain_timeout;
    g_cfg->idle_timeout = new_cfg->idle_timeout;

    /* Diff services */
    for (int i = 0; i < g_cfg->service_count; i++) {
        service_config *old_svc = &g_cfg->services[i];
        service_config *new_svc = NULL;
        for (int j = 0; j < new_cfg->service_count; j++) {
            if (strcmp(old_svc->name, new_cfg->services[j].name) == 0 &&
                old_svc->listen_port == new_cfg->services[j].listen_port) {
                new_svc = &new_cfg->services[j];
                break;
            }
        }

        if (new_svc) {
            old_svc->max_conn_rate = new_svc->max_conn_rate;
            
            if (old_svc->max_conn_rate > 0 && !g_listener_ctxs[i].rl) {
                g_listener_ctxs[i].rl = ratelimit_create(old_svc->max_conn_rate, 1024);
            } else if (old_svc->max_conn_rate == 0 && g_listener_ctxs[i].rl) {
                ratelimit_destroy(g_listener_ctxs[i].rl);
                g_listener_ctxs[i].rl = NULL;
            }

            for (int k = 0; k < old_svc->backend_count; k++) {
                old_svc->backends[k]->zombie = true;
            }
            
            for (int k = 0; k < new_svc->backend_count; k++) {
                backend *nb = new_svc->backends[k];
                bool found = false;
                for (int m = 0; m < old_svc->backend_count; m++) {
                    backend *ob = old_svc->backends[m];
                    if (strcmp(ob->host, nb->host) == 0 && ob->port == nb->port) {
                        ob->zombie = false;
                        ob->weight = nb->weight;
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    old_svc->backends = realloc(old_svc->backends, (old_svc->backend_count + 1) * sizeof(backend*));
                    backend *nb_copy = calloc(1, sizeof(backend));
                    memcpy(nb_copy, nb, sizeof(backend));
                    nb_copy->zombie = false;
                    nb_copy->active_connections = 0;
                    nb_copy->ref_count = 0;
                    nb_copy->probe_fd = -1;
                    old_svc->backends[old_svc->backend_count++] = nb_copy;
                }
            }
            
            int write_idx = 0;
            for (int k = 0; k < old_svc->backend_count; k++) {
                backend *ob = old_svc->backends[k];
                if (ob->zombie && ob->ref_count == 0) {
                    free(ob);
                } else {
                    old_svc->backends[write_idx++] = ob;
                }
            }
            old_svc->backend_count = write_idx;
        } else {
            /* Removed service */
            if (g_listen_fds[i] >= 0) {
                event_loop_del(g_loop, g_listen_fds[i]);
                close(g_listen_fds[i]);
                g_listen_fds[i] = -1;
            }
            for (int k = 0; k < old_svc->backend_count; k++) {
                old_svc->backends[k]->zombie = true;
            }
        }
    }
    
    config_free(new_cfg);
    log_info("Reload complete.");
}

static void on_connection_event(int fd, uint32_t events, void *ctx) {
    connection_pair_t *pair = (connection_pair_t *)ctx;
    connection_on_event(pair, fd, events);
}

static void on_client_accept(int fd, uint32_t events, void *ctx) {
    if (!(events & EV_READ)) return;
    listener_ctx_t *lctx = (listener_ctx_t *)ctx;
    service_config *svc = lctx->svc;
    ratelimit_t *rl = lctx->rl;
    stats_t *stats = lctx->stats;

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

        if (g_draining) {
            close(client_fd);
            continue;
        }

        char ip_str[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &client_addr.sin_addr, ip_str, sizeof(ip_str));

        if (g_cfg->max_connections > 0 && get_total_active_connections(g_cfg) >= g_cfg->max_connections) {
            log_warn("Max connections (%d) reached — rejecting client %s", g_cfg->max_connections, ip_str);
            close(client_fd);
            continue;
        }

        if (svc->max_conn_rate > 0 && rl) {
            if (!ratelimit_check(rl, client_addr.sin_addr.s_addr)) {
                log_warn("Rate limit exceeded for %s — rejecting", ip_str);
                close(client_fd);
                continue;
            }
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

        event_loop_mod_fd(g_loop, client_fd, EV_READ, on_connection_event, pair);
        event_loop_mod_fd(g_loop, backend_fd, is_connecting ? EV_WRITE : EV_READ, on_connection_event, pair);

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

    g_cfg = config_load(config_path);
    if (!g_cfg) {
        fprintf(stderr, "[gateway] Failed to load configuration from %s\n", config_path);
        return EXIT_FAILURE;
    }

    setup_signals();

    g_loop = event_loop_create(1024);
    if (!g_loop) {
        config_free(g_cfg);
        log_close();
        return EXIT_FAILURE;
    }

    /* Phase 6: create stats instance (admin endpoint created here if admin_port > 0) */
    g_stats = stats_create(g_cfg, g_loop, time(NULL));
    if (!g_stats) {
        log_error("Failed to create stats instance — exiting");
        event_loop_destroy(g_loop);
        config_free(g_cfg);
        log_close();
        return EXIT_FAILURE;
    }

    g_listen_fds = malloc(sizeof(int) * g_cfg->service_count);
    g_listener_ctxs = malloc(sizeof(listener_ctx_t) * g_cfg->service_count);
    if (!g_listener_ctxs || !g_listen_fds) {
        log_error("Out of memory allocating listener arrays");
        stats_destroy(g_stats);
        event_loop_destroy(g_loop);
        config_free(g_cfg);
        free(g_listener_ctxs);
        free(g_listen_fds);
        log_close();
        return EXIT_FAILURE;
    }
    
    for (int i = 0; i < g_cfg->service_count; i++) {
        service_config *svc = &g_cfg->services[i];
        
        g_listener_ctxs[i].svc = svc;
        g_listener_ctxs[i].stats = g_stats;
        g_listener_ctxs[i].rl = (svc->max_conn_rate > 0) ? ratelimit_create(svc->max_conn_rate, 1024) : NULL;

        g_listen_fds[i] = -1;
        g_listen_fds[i] = create_listener(svc->listen_port);
        if (g_listen_fds[i] < 0) {
            log_error("Failed to create listener for service %s on port %d", svc->name, svc->listen_port);
            continue;
        }

        if (event_loop_add_fd(g_loop, g_listen_fds[i], EV_READ, on_client_accept, &g_listener_ctxs[i]) < 0) {
            log_error("Failed to register listening socket for %s", svc->name);
            close(g_listen_fds[i]);
            g_listen_fds[i] = -1;
            continue;
        }

        log_info("Service '%s' listening on %s:%d", svc->name, svc->listen_host, svc->listen_port);
    }

    health_checker_t *hc = health_checker_create(g_cfg, g_loop);
    if (!hc) {
        log_error("Failed to create health checker — exiting");
        event_loop_destroy(g_loop);
        config_free(g_cfg);
        free(g_listen_fds);
        free(g_listener_ctxs);
        return EXIT_FAILURE;
    }

    log_info("Traffic Gateway started with %d services", g_cfg->service_count);

    time_t last_tick = time(NULL);

    while (g_running) {
        if (g_draining) {
            if (get_total_active_connections(g_cfg) == 0 || 
               (g_cfg->drain_timeout > 0 && time(NULL) - g_drain_start >= g_cfg->drain_timeout)) {
                log_info("Drain complete or timeout reached. Exiting.");
                g_running = 0;
                break;
            }
        }

        if (g_reload) {
            g_reload = 0;
            handle_hot_reload(config_path);
        }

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
                connection_on_event((connection_pair_t *)ctx->user_ctx, ctx->fd, events);
            }
        }

        health_check_maybe_tick(hc);
        
        time_t now = time(NULL);
        if (now - last_tick >= 1) {
            last_tick = now;
            connection_check_all_timeouts(g_cfg->idle_timeout);
            for (int i = 0; i < g_cfg->service_count; i++) {
                if (g_listener_ctxs[i].rl) ratelimit_tick(g_listener_ctxs[i].rl);
            }
        }
    }

    log_info("Shutting down cleanly...");

    health_checker_destroy(hc);
    /* Phase 6: destroy stats before closing listener fds */
    stats_destroy(g_stats);
    g_stats = NULL;

    for (int i = 0; i < g_cfg->service_count; i++) {
        if (g_listen_fds[i] >= 0) {
            event_loop_del(g_loop, g_listen_fds[i]);
            close(g_listen_fds[i]);
        }
        if (g_listener_ctxs[i].rl) ratelimit_destroy(g_listener_ctxs[i].rl);
    }

    free(g_listen_fds);
    free(g_listener_ctxs);
    
    event_loop_destroy(g_loop);
    config_free(g_cfg);
    log_info("Goodbye!");
    log_close();  /* Phase 6: flush and close log file if open */
    return EXIT_SUCCESS;
}