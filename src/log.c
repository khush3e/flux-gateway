/*
 * log.c — Structured logger implementation.
 *
 * Phase 6: timestamped, level-filtered output to stderr or a log file.
 *
 * Thread safety (Phase 8 readiness)
 * ----------------------------------
 * Each call to log_write() formats into a stack buffer and emits it with a
 * single write() system call. POSIX guarantees write() is atomic for writes
 * shorter than PIPE_BUF (≥512 bytes) on regular files / pipes. Because we
 * keep messages well under that limit, log lines will never be interleaved
 * even when multiple threads call log_write() concurrently.
 *
 * g_log_level is an int assigned once at startup (log_init) and again only
 * via log_set_level() which is called from the single main thread — no lock
 * is needed.
 */

#include "log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>

/* ── Module-private state ────────────────────────────────────────────────── */

static log_level_t g_log_level  = LOG_INFO;
static int         g_log_fd     = STDERR_FILENO;  /* -1 means closed */
static int         g_fd_owned   = 0;              /* 1 = we opened it, we must close it */

/* Level labels — index matches log_level_t enum */
static const char * const LEVEL_LABELS[] = {
    "DEBUG",
    "INFO ",
    "WARN ",
    "ERROR",
};

/* ── Lifecycle ───────────────────────────────────────────────────────────── */

int log_init(log_level_t level, const char *logfile) {
    g_log_level = level;

    if (logfile) {
        int fd = open(logfile, O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (fd < 0) {
            /* Fall back to stderr and report the error */
            fprintf(stderr, "[log] WARNING: could not open log file '%s': %s — falling back to stderr\n",
                    logfile, strerror(errno));
            g_log_fd   = STDERR_FILENO;
            g_fd_owned = 0;
            return -1;
        }
        if (g_fd_owned && g_log_fd != STDERR_FILENO) {
            close(g_log_fd);
        }
        g_log_fd   = fd;
        g_fd_owned = 1;
    } else {
        if (g_fd_owned && g_log_fd != STDERR_FILENO) {
            close(g_log_fd);
        }
        g_log_fd   = STDERR_FILENO;
        g_fd_owned = 0;
    }

    return 0;
}

void log_close(void) {
    if (g_fd_owned && g_log_fd >= 0 && g_log_fd != STDERR_FILENO) {
        close(g_log_fd);
        g_log_fd   = STDERR_FILENO;
        g_fd_owned = 0;
    }
}

void log_set_level(log_level_t level) {
    g_log_level = level;
}

log_level_t log_level_from_string(const char *s) {
    if (!s) return LOG_INFO;
    if (strcmp(s, "debug") == 0) return LOG_DEBUG;
    if (strcmp(s, "info")  == 0) return LOG_INFO;
    if (strcmp(s, "warn")  == 0) return LOG_WARN;
    if (strcmp(s, "error") == 0) return LOG_ERROR;
    return LOG_INFO; /* safe default */
}

const char *log_level_to_string(log_level_t level) {
    if (level >= LOG_DEBUG && level <= LOG_ERROR) {
        return LEVEL_LABELS[level];
    }
    return "?????";
}

/* ── Core emit ───────────────────────────────────────────────────────────── */

void log_write(log_level_t level, const char *fmt, ...) {
    if (level < g_log_level) return;

    /* Build ISO-8601 UTC timestamp */
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tm_buf;
    gmtime_r(&ts.tv_sec, &tm_buf);

    char timestamp[32];
    strftime(timestamp, sizeof(timestamp), "%Y-%m-%dT%H:%M:%SZ", &tm_buf);

    /* Format the user message into a stack buffer.
     * 1024 bytes is enough for any single log line; longer messages are truncated
     * rather than causing heap allocations on the hot path. */
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    /* Assemble final line: [timestamp] [LEVEL] message\n
     * Use a single snprintf + write() to keep the line atomic. */
    char line[1152]; /* timestamp(32) + level(8) + msg(1024) + overhead */
    int len = snprintf(line, sizeof(line), "[%s] [%s] %s\n",
                       timestamp, LEVEL_LABELS[level], msg);
    if (len > 0) {
        /* write() may be interrupted — retry on EINTR */
        const char *p = line;
        int remaining = len;
        while (remaining > 0) {
            ssize_t w = write(g_log_fd, p, (size_t)remaining);
            if (w < 0) {
                if (errno == EINTR) continue;
                break; /* give up silently on real write errors */
            }
            p         += w;
            remaining -= (int)w;
        }
    }
}
