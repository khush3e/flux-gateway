/*
 * connection.h — Bidirectional TCP connection pair relay state and buffers.
 *
 * Each connection_pair_t tracks:
 *   - client_fd and backend_fd
 *   - c2b_buf: buffer for bytes moving Client -> Backend
 *   - b2c_buf: buffer for bytes moving Backend -> Client
 *   - connection lifecycle states (connecting, EOF handling)
 *
 * Phase 6: accepts a stats_t* for recording byte counts and connection events.
 *   Pass NULL to disable stats recording (backward compatible).
 *
 * Phase 8: connection_pair_t is single-thread-owned; no locking needed.
 *   stats_record_* calls are safe to make from any worker thread because
 *   stats_t counters will become _Atomic in Phase 8.
 */

#ifndef CONNECTION_H
#define CONNECTION_H

#include "event_loop.h"
#include "config.h"
#include <stddef.h>

/* Forward declaration — avoids circular include with stats.h */
typedef struct stats stats_t;

#define RELAY_BUF_SIZE 16384

typedef struct connection_pair connection_pair_t;

/**
 * Allocate and initialize a connection pair between accepted @client_fd
 * and newly initiated @backend_fd. Registers both file descriptors with @loop.
 * Returns NULL on failure.
 */
connection_pair_t *connection_create(event_loop_t *loop, int client_fd, int backend_fd,
                                     int backend_is_connecting, backend *b,
                                     stats_t *stats, int buf_init, int buf_max);

/**
 * Handle ready events triggered by the event loop for a specific descriptor
 * (which could be client_fd or backend_fd inside the pair).
 */
void connection_on_event(connection_pair_t *pair, int fd, uint32_t events);

/* ── Phase 7: Idle Timeout ───────────────────────────────────────────────── */

/* Returns the monotonic timestamp of the last byte activity on the pair */
time_t connection_last_activity(const connection_pair_t *pair);

/* Called from the main loop tick — checks all active connections and closes
 * any that have exceeded timeouts. Pass 0 to disable. */
void connection_check_all_timeouts(int idle_timeout_secs, int connect_timeout_secs);

/**
 * Close both descriptors, unregister them from the event loop, and free memory.
 */
void connection_close(connection_pair_t *pair);

#endif /* CONNECTION_H */
