#ifndef CONFIG_H
#define CONFIG_H

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

/* ── Per-backend entry ──────────────────────────────────────────────────────
 * Phase 2: host + port only (others are zero/false — safe defaults)
 * Phase 4: weight, active_connections used by lb_select_backend()
 * Phase 5: healthy, consecutive_failures used by health checker
 * Phase 6: bytes_in, bytes_out used by stats reporter
 */
typedef struct {
    char     host[256];
    int      port;

    /* Load balancing (Phase 4) */
    int      weight;              // default 1
    int      active_connections;  // incremented on connect, decremented on close

    /* Health (Phase 5) */
    bool     healthy;             // default true
    int      consecutive_failures;
    int      consecutive_successes;
    int      probe_fd;            // -1 = no probe in-flight, else the probe socket fd
    struct timespec probe_start;  // monotonic time when probe was started
    void     *probe_ctx;          // pointer to probe context for cleanup on timeout

    /* Stats (Phase 6) */
    uint64_t bytes_in;
    uint64_t bytes_out;
    uint64_t total_connections;

    /* Phase 7 (Hot-reload) */
    int      ref_count;    // active connection_pair_t pointers to this backend
    bool     zombie;       // true = removed from config, free when ref_count hits 0
} backend;

/* ── Per-service config ─────────────────────────────────────────────────────
 * Phase 2: backends[0] only, strategy ignored
 * Phase 4: backend_count > 1, strategy used by lb_select_backend()
 * Phase 5: health_interval, health_timeout, thresholds used by health.c
 */
typedef enum {
    LB_ROUND_ROBIN = 0,   // default
    LB_LEAST_CONN,
    LB_WEIGHTED_RR,
} lb_strategy;

typedef struct {
    char        name[64];
    char        listen_host[256];
    int         listen_port;

    /* Backend pool (Phase 2 populates [0], Phase 4 adds more) */
    backend   **backends;         // Array of pointers to support zombie backends (Phase 7)
    int         backend_count;
    int         lb_index;         // current round-robin cursor (Phase 4)
    lb_strategy strategy;         // default LB_ROUND_ROBIN

    /* Health check params (Phase 5) */
    int             health_interval;  // seconds, default 5
    int             health_timeout;   // seconds, default 2
    int             unhealthy_threshold; // default 3
    int             healthy_threshold;   // default 2
    struct timespec last_health_tick; // monotonic time of last probe batch

    /* Phase 7 (Rate Limiting) */
    int             max_conn_rate;    // new connections per second per IP (0 = unlimited)
} service_config;

/* ── Top-level config ───────────────────────────────────────────────────── */
typedef struct {
    service_config *services;
    int             service_count;
    int             admin_port;   // Phase 6 stats endpoint, 0 = disabled

    /* Phase 7 (Hardening) */
    int             max_connections;  // 0 = unlimited. Global cap.
    int             drain_timeout;    // seconds, default 30
    int             idle_timeout;     // seconds, 0 = disabled. Close idle connections.
    int             connect_timeout;      // seconds, default 3
    int             max_conn_rate_ips;    // default 1024
    int             buffer_initial_size;  // default 4096
    int             buffer_max_size;      // default 65536
    
    /* Phase 8 (Multi-Process) */
    int             workers;          // 0 = auto (defaults to CPU count)
} gateway_config;

/* ── Functions ──────────────────────────────────────────────────────────── */
gateway_config *config_load(const char *path);
void config_free(gateway_config *cfg);

#endif // CONFIG_H
