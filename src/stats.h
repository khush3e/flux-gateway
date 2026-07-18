/*
 * stats.h — Runtime counters and plaintext admin TCP endpoint.
 *
 * Phase 6: Provides live visibility into gateway activity.
 *
 * Extensibility notes
 * -------------------
 * Phase 7 (Hardening):
 *   - stats_snapshot() can be added to take an atomic copy of all counters
 *     for safe inspection without locking.
 *   - Admin endpoint can return JSON by changing format_stats() internals only.
 *
 * Phase 8 (Multi-thread):
 *   - stats_record_* functions can be made lock-free with C11 _Atomic counters.
 *     The struct layout doesn't change; just add `_Atomic` qualifiers to the
 *     counter fields and replace += with atomic_fetch_add().
 *   - One stats_t is shared across all worker threads; the admin endpoint
 *     lives on the main/coordinator thread as it does today.
 *
 * Design
 * ------
 * Per-backend byte and connection counters are stored directly in the
 * `backend` struct (config.h), which was already pre-wired for Phase 6.
 * stats_t holds only global aggregates + the admin listener fd + start time.
 *
 * The admin endpoint is one-shot: connect → receive text dump → connection
 * closed by gateway. No HTTP, no keep-alive, nc/curl-friendly.
 */

#ifndef STATS_H
#define STATS_H

#include "config.h"
#include "event_loop.h"
#include <time.h>
#include <stdint.h>

/* ── Opaque handle ──────────────────────────────────────────────────────── */
typedef struct stats stats_t;

/* ── Lifecycle ──────────────────────────────────────────────────────────── */

/**
 * Create a stats instance.
 *   @cfg        — gateway config (read to set up per-service display and
 *                 to access backend[] arrays for byte counters).
 *   @loop       — event loop used to register the admin listener.
 *   @start_time — gateway start time (pass time(NULL) from main).
 *
 * If cfg->admin_port > 0, binds and registers a TCP listener on that port.
 * Returns NULL on fatal allocation failure.
 */
stats_t *stats_create(gateway_config *cfg, event_loop_t *loop, time_t start_time);

/**
 * Deregister the admin listener from the event loop, close all open
 * admin client fds, and free all memory owned by @s.
 * Idempotent — safe to call with NULL.
 */
void stats_destroy(stats_t *s);

/* ── Per-event recording (called from connection.c) ─────────────────────── */

/**
 * Record bytes relayed through a connection to/from @b.
 *   @bytes_in  — bytes received from backend (backend→client direction)
 *   @bytes_out — bytes sent to backend (client→backend direction)
 * Increments both the per-backend counters in the backend struct and the
 * global totals in stats_t.
 */
void stats_record_bytes(stats_t *s, backend *b, uint64_t bytes_in, uint64_t bytes_out);

/**
 * Record that a new connection was established to @b.
 * Increments global total_connections and backend->total_connections.
 */
void stats_record_new_connection(stats_t *s, backend *b);

/**
 * Record that a connection to @b was closed.
 * Decrements global active_connections.
 */
void stats_record_closed_connection(stats_t *s, backend *b);

/**
 * Record a backend connection error (connect() failure or SO_ERROR).
 * Increments global backend_errors.
 */
void stats_record_backend_error(stats_t *s, backend *b);

/* ── Event loop callbacks (registered internally; exposed for testing) ───── */

/** Accept callback for the admin listener fd. */
void stats_on_admin_accept(int fd, uint32_t events, void *ctx);

/** Read/write callback for an accepted admin client fd.
 *  Writes the stats dump and closes the client. */
void stats_on_admin_client(int fd, uint32_t events, void *ctx);

/* ── Accessors (for Phase 7/8 extensions) ───────────────────────────────── */

/** Return current global active connection count. */
uint64_t stats_active_connections(const stats_t *s);

/** Return total connections since startup. */
uint64_t stats_total_connections(const stats_t *s);

/** Return total backend errors since startup. */
uint64_t stats_backend_errors(const stats_t *s);

#endif /* STATS_H */
