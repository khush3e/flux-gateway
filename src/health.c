/*
 * health.c — Phase 5: Active health checking and automatic failover.
 *
 * Each backend gets a periodic non-blocking TCP connect() probe issued
 * into the main event loop. Results are evaluated asynchronously in
 * health_on_probe_event() when the probe fd becomes writable or errors.
 *
 * Timer approach: clock_gettime(CLOCK_MONOTONIC) is checked once per loop
 * turn in health_check_maybe_tick() — no timerfd needed (macOS compatible).
 */

#include "health.h"
#include "net.h"
#include "log.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/socket.h>
#include <time.h>

/* ── Internal context passed as user_ctx to each probe fd ───────────────── */
typedef struct {
    health_checker_t *hc;
    service_config   *svc;
    backend          *b;
} probe_ctx_t;

/* ── Concrete health_checker_t ──────────────────────────────────────────── */
struct health_checker {
    gateway_config *cfg;
    event_loop_t   *loop;
};

/* ── Helpers ────────────────────────────────────────────────────────────── */

static double timespec_diff_sec(const struct timespec *a, const struct timespec *b) {
    /* Returns a - b in seconds */
    return (double)(a->tv_sec  - b->tv_sec) +
           (double)(a->tv_nsec - b->tv_nsec) / 1e9;
}

/* Record one probe failure: update counters and flip healthy flag if threshold
 * crossed. Called both from the event callback and for hard connect errors. */
static void record_failure(service_config *svc, backend *b) {
    b->consecutive_successes = 0;
    b->consecutive_failures++;

    if (b->healthy && b->consecutive_failures >= svc->unhealthy_threshold) {
        b->healthy = false;
        log_warn("Backend %s:%d is now DOWN (failures=%d)",
                 b->host, b->port, b->consecutive_failures);
    }
}

/* Record one probe success: update counters and flip healthy flag if threshold
 * crossed. */
static void record_success(service_config *svc, backend *b) {
    b->consecutive_failures  = 0;
    b->consecutive_successes++;

    if (!b->healthy && b->consecutive_successes >= svc->healthy_threshold) {
        b->healthy = true;
        log_info("Backend %s:%d is now UP (successes=%d)",
                 b->host, b->port, b->consecutive_successes);
    }
}

/* ── Public API ─────────────────────────────────────────────────────────── */

health_checker_t *health_checker_create(gateway_config *cfg, event_loop_t *loop) {
    if (!cfg || !loop) return NULL;

    health_checker_t *hc = calloc(1, sizeof(*hc));
    if (!hc) {
        perror("calloc health_checker");
        return NULL;
    }
    hc->cfg  = cfg;
    hc->loop = loop;
    return hc;
}

void health_on_probe_event(int fd, uint32_t events, void *ctx) {
    probe_ctx_t *pc = (probe_ctx_t *)ctx;
    if (!pc) { close(fd); return; }

    backend        *b   = pc->b;
    service_config *svc = pc->svc;

    /* Unregister and close the probe fd regardless of outcome */
    event_loop_del(pc->hc->loop, fd);
    close(fd);
    b->probe_fd = -1;

    /* Evaluate connection result */
    if (events & EV_ERR) {
        /* epoll/poll reported an error on the fd itself */
        record_failure(svc, b);
        free(pc);
        return;
    }

    int       err = 0;
    socklen_t len = sizeof(err);
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) < 0 || err != 0) {
        record_failure(svc, b);
    } else {
        record_success(svc, b);
    }

    free(pc);
}

void health_check_maybe_tick(health_checker_t *hc) {
    if (!hc) return;

    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);

    gateway_config *cfg = hc->cfg;

    for (int si = 0; si < cfg->service_count; si++) {
        service_config *svc = &cfg->services[si];

        /* Has enough time passed since the last probe batch? */
        double elapsed = timespec_diff_sec(&now, &svc->last_health_tick);
        if (elapsed < (double)svc->health_interval) continue;

        /* Update the tick timestamp */
        svc->last_health_tick = now;

        for (int bi = 0; bi < svc->backend_count; bi++) {
            backend *b = &svc->backends[bi];

            /* Skip if a probe is already in-flight for this backend */
            if (b->probe_fd != -1) continue;

            /* Issue a non-blocking connect probe */
            int probe_fd = connect_to_backend(b->host, b->port);
            if (probe_fd < 0) {
                /* Hard failure: address unresolvable or socket error */
                record_failure(svc, b);
                continue;
            }

            /* Apply the per-socket send timeout so a stalled probe expires */
            set_socket_send_timeout(probe_fd, svc->health_timeout);

            probe_ctx_t *pc = malloc(sizeof(*pc));
            if (!pc) {
                /* Out of memory — close probe and skip this cycle */
                close(probe_fd);
                continue;
            }
            pc->hc  = hc;
            pc->svc = svc;
            pc->b   = b;

            /* Register probe_fd in the event loop; wait for writability
             * (non-blocking connect completes) or error */
            if (event_loop_add_fd(hc->loop, probe_fd, EV_WRITE,
                                  health_on_probe_event, pc) < 0) {
                close(probe_fd);
                free(pc);
                continue;
            }

            b->probe_fd = probe_fd;
        }
    }
}

void health_checker_destroy(health_checker_t *hc) {
    if (!hc) return;

    /* Close all in-flight probe fds cleanly */
    gateway_config *cfg = hc->cfg;
    for (int si = 0; si < cfg->service_count; si++) {
        service_config *svc = &cfg->services[si];
        for (int bi = 0; bi < svc->backend_count; bi++) {
            backend *b = &svc->backends[bi];
            if (b->probe_fd != -1) {
                event_loop_del(hc->loop, b->probe_fd);
                close(b->probe_fd);
                b->probe_fd = -1;
                /* Note: the corresponding probe_ctx_t is leaked here.
                 * Acceptable at shutdown — process is about to exit.
                 * Phase 7 can add a cleanup list if needed. */
            }
        }
    }

    free(hc);
}
