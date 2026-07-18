/*
 * log.h — Structured logger for the Traffic Gateway.
 *
 * Phase 6: Real timestamped, level-filtered implementation replacing the
 *           Phase 2 fprintf stubs.
 *
 * Extensibility notes
 * -------------------
 * Phase 7 (Hardening): log_init() already accepts a file path — daemon mode
 *   can redirect logs to a file without any API change.
 * Phase 8 (Multi-thread): log_write() performs one atomic write() call per
 *   message, so log output is not interleaved when multiple threads emit.
 *   g_log_level is an int read with no lock — acceptable for a flag.
 *
 * Usage
 * -----
 *   log_init(LOG_INFO, NULL);          // stderr, INFO and above
 *   log_init(LOG_DEBUG, "/var/log/gw.log"); // file, all levels
 *
 *   log_info("Service '%s' listening on port %d", name, port);
 *   log_debug("epoll returned %d events", n);
 *
 * All macros accept printf-style format strings.
 */

#ifndef LOG_H
#define LOG_H

#include <stdarg.h>

/* ── Log levels ─────────────────────────────────────────────────────────── */
typedef enum {
    LOG_DEBUG = 0,
    LOG_INFO  = 1,
    LOG_WARN  = 2,
    LOG_ERROR = 3,
} log_level_t;

/* ── Lifecycle ──────────────────────────────────────────────────────────── */

/**
 * Initialise the logger. Call once from main() before entering the event loop.
 *   @level   — minimum level to emit (LOG_DEBUG … LOG_ERROR).
 *   @logfile — absolute path to append to, or NULL to use stderr.
 * Returns 0 on success, -1 if @logfile could not be opened (falls back to stderr).
 */
int  log_init(log_level_t level, const char *logfile);

/** Change the minimum log level at runtime (e.g. after parsing --log-level). */
void log_set_level(log_level_t level);

/** Parse "debug"/"info"/"warn"/"error" → log_level_t.
 *  Returns LOG_INFO for unrecognised strings. */
log_level_t log_level_from_string(const char *s);

/** Return the current log level label string (e.g. "INFO"). */
const char *log_level_to_string(log_level_t level);

/** Internal: emit a log line. Use the macros below instead. */
void log_write(log_level_t level, const char *fmt, ...);

/** Close any open log file. Idempotent. */
void log_close(void);

/* ── Convenience macros (drop-in for the Phase 2 stubs) ────────────────── */
#define log_debug(fmt, ...) log_write(LOG_DEBUG, fmt, ##__VA_ARGS__)
#define log_info(fmt, ...)  log_write(LOG_INFO,  fmt, ##__VA_ARGS__)
#define log_warn(fmt, ...)  log_write(LOG_WARN,  fmt, ##__VA_ARGS__)
#define log_error(fmt, ...) log_write(LOG_ERROR, fmt, ##__VA_ARGS__)

#endif /* LOG_H */
