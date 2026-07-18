/*
 * health.h — Phase 5: Active health checking and automatic failover.
 *
 * Design
 * ------
 * All probes are non-blocking connect() calls registered in the main
 * event loop — no threads, no blocking I/O. The checker is driven by
 * health_check_maybe_tick(), which is called once per main loop iteration
 * and uses clock_gettime(CLOCK_MONOTONIC) to decide when to fire probes.
 *
 * This is cross-platform: timerfd_create() is Linux-only, but CLOCK_MONOTONIC
 * works on both Linux and macOS. Cost is one clock_gettime() per loop turn.
 *
 * Extendability
 * -------------
 * Phase 6 (Stats): add health_get_stats() accessor — zero changes to internals.
 * Phase 7 (Hardening): health_checker_destroy() already closes all in-flight
 *   probe fds cleanly, so graceful shutdown is covered for free.
 * Phase 8 (Multi-thread): health checker only touches its own probe fds and
 *   backend->healthy flags — easy to confine to the main/coordinator thread.
 */

#ifndef HEALTH_H
#define HEALTH_H

#include "config.h"
#include "event_loop.h"

/* Opaque handle — callers only see this type. */
typedef struct health_checker health_checker_t;

/**
 * Allocate a health checker that monitors all backends in @cfg.
 * Stores pointers into @cfg and @loop — does NOT copy them.
 * Returns NULL on allocation failure.
 */
health_checker_t *health_checker_create(gateway_config *cfg, event_loop_t *loop);

/**
 * Call once per main loop iteration (after event_loop_wait).
 * Internally checks whether health_interval has elapsed for each service
 * and issues non-blocking TCP probe connects for each backend that is
 * not already being probed.
 */
void health_check_maybe_tick(health_checker_t *hc);

/**
 * Event loop callback for a probe fd becoming writable (connect completed)
 * or erroring. Evaluates SO_ERROR, updates backend->healthy and counters,
 * logs state transitions, then closes and unregisters the probe fd.
 *
 * Registered via event_loop_add_fd() with a probe_ctx_t* as @ctx.
 */
void health_on_probe_event(int fd, uint32_t events, void *ctx);

/**
 * Close all in-flight probe fds, remove them from the event loop,
 * and free all memory owned by @hc.
 */
void health_checker_destroy(health_checker_t *hc);

#endif /* HEALTH_H */
