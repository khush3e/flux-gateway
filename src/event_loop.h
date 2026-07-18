/*
 * event_loop.h — Cross-platform I/O event loop abstraction.
 *
 * Backend selection (compile-time, automatic):
 *   Linux  (#ifdef __linux__) → epoll(7)  – O(1), edge-triggered
 *   macOS / BSD               → poll(2)   – POSIX, zero external deps
 *
 * Portable event flags:
 *   EV_READ  – fd has data to read
 *   EV_WRITE – fd is ready for writing
 *   EV_ERR   – error condition on fd
 *   EV_HUP   – peer hung up
 *
 * Typical usage
 * -------------
 *   volatile int running = 1;
 *   event_loop_setup_signals(&running);
 *
 *   event_loop_t *loop = event_loop_create(128);
 *   event_loop_add_fd(loop, listen_fd, EV_READ, on_client_accept, svc);
 *
 *   while (running) {
 *       int n = event_loop_wait(loop, 500);
 *       for (int i = 0; i < n; i++) {
 *           fd_ctx_t *ctx = event_loop_ctx(loop, i);
 *           uint32_t ev   = event_loop_events(loop, i);
 *           if (ctx && ctx->handler) {
 *               ctx->handler(ctx->fd, ev, ctx->user_ctx);
 *           }
 *       }
 *   }
 *   event_loop_destroy(loop);
 */

#ifndef EVENT_LOOP_H
#define EVENT_LOOP_H

#include <stdint.h>

/* ── Portable event-flag constants ─────────────────────────────────────── */
#define EV_READ  (1u << 0)
#define EV_WRITE (1u << 1)
#define EV_ERR   (1u << 2)
#define EV_HUP   (1u << 3)

/* ── Opaque handle ──────────────────────────────────────────────────────── */
typedef struct event_loop event_loop_t;

/* ── Dispatch Callback ──────────────────────────────────────────────────── */
typedef void (*fd_handler)(int fd, uint32_t events, void *ctx);

typedef struct {
    int fd;
    fd_handler handler;
    void *user_ctx;
} fd_ctx_t;

/* ── Lifecycle ──────────────────────────────────────────────────────────── */

/** Allocate an event loop able to track up to @max_fds descriptors.
 *  Returns NULL on allocation/syscall failure. */
event_loop_t *event_loop_create(int max_fds);

/** Release every resource held by @loop (closes epfd on Linux). */
void event_loop_destroy(event_loop_t *loop);

/* ── Registration ───────────────────────────────────────────────────────── */

/** Start watching @fd for @events. @handler and @ctx will be provided in
 *  event_loop_ctx() when @fd fires. Returns 0 / -1. */
int event_loop_add_fd(event_loop_t *loop, int fd, uint32_t events, fd_handler handler, void *ctx);

/** Legacy API (mapped to event_loop_add_fd with NULL handler) */
int event_loop_add(event_loop_t *loop, int fd, uint32_t events, void *udata);

/** Change the event mask and/or udata for an already-registered @fd. */
int event_loop_mod_fd(event_loop_t *loop, int fd, uint32_t events, fd_handler handler, void *ctx);

/** Legacy API (mapped to event_loop_mod_fd preserving existing handler) */
int event_loop_mod(event_loop_t *loop, int fd, uint32_t events, void *udata);

/** Stop watching @fd.  Returns 0 / -1. */
int event_loop_del(event_loop_t *loop, int fd);

/* ── Dispatch ───────────────────────────────────────────────────────────── */

/** Block up to @timeout_ms ms (-1 = forever) waiting for events.
 *  Returns number of ready fds (>= 0) or -1 on fatal error. */
int event_loop_wait(event_loop_t *loop, int timeout_ms);

/* ── Ready-event accessors (valid after event_loop_wait) ────────────────── */

/** Number of fds that fired in the last wait. */
int      event_loop_nready(event_loop_t *loop);

/** The i-th ready fd (0-indexed). */
int      event_loop_fd(event_loop_t *loop, int i);

/** EV_* flags that fired for the i-th ready fd. */
uint32_t event_loop_events(event_loop_t *loop, int i);

/** Context pointer registered for the i-th ready fd. */
fd_ctx_t *event_loop_ctx(event_loop_t *loop, int i);

/* ── Signal utilities ───────────────────────────────────────────────────── */

/** Install SIGINT/SIGTERM handlers that set *flag = 0.
 *  Call once from main() before entering the event loop. */
void event_loop_setup_signals(volatile int *flag);

#endif /* EVENT_LOOP_H */