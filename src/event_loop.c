/*
 * event_loop.c — Cross-platform I/O event loop implementation.
 *
 * Compile-time backend selection:
 *   __linux__  → epoll(7)  edge-triggered, O(1) per event
 *   otherwise  → poll(2)   POSIX, works natively on macOS / BSD
 *
 * Both paths implement the same event_loop_t interface from event_loop.h.
 */

#include "event_loop.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <errno.h>

/* ═══════════════════════════════════════════════════════════════════════════
 *  Platform selection
 * ═══════════════════════════════════════════════════════════════════════════ */
#ifdef __linux__
#  include <sys/epoll.h>
#  define USE_EPOLL 1
#else
#  include <poll.h>
#  define USE_EPOLL 0
#endif

/* ═══════════════════════════════════════════════════════════════════════════
 *  Per-fd slot — stores user data alongside each registered descriptor
 * ═══════════════════════════════════════════════════════════════════════════ */
typedef fd_ctx_t fd_slot_t;

/* ═══════════════════════════════════════════════════════════════════════════
 *  Concrete event_loop_t definition (hidden from callers via event_loop.h)
 * ═══════════════════════════════════════════════════════════════════════════ */
struct event_loop {
    int       max_fds;      /* capacity: max registered fds         */
    int       nfds;         /* current count of registered fds      */
    int       nready;       /* fds ready after last _wait() call    */

    /* Unified ready-event arrays — filled by event_loop_wait() */
    int      *ready_fds;
    uint32_t *ready_events;
    fd_ctx_t **ready_ctx;

#if USE_EPOLL
    int                 epfd;       /* epoll instance fd                 */
    struct epoll_event *ep_events;  /* scratch buffer for epoll_wait()   */
    fd_slot_t          *slots;      /* indexed directly by fd value      */
    int                 slot_cap;   /* current capacity of slots[]       */
#else
    struct pollfd *pfds;    /* poll's own fd+events array                */
    fd_slot_t     *slots;   /* parallel array: slots[i] mirrors pfds[i]  */
#endif
};

/* ═══════════════════════════════════════════════════════════════════════════
 *  Flag-translation helpers
 * ═══════════════════════════════════════════════════════════════════════════ */
#if USE_EPOLL

static uint32_t ev_to_epoll(uint32_t ev) {
    uint32_t out = EPOLLET;           /* always edge-triggered */
    if (ev & EV_READ)  out |= EPOLLIN;
    if (ev & EV_WRITE) out |= EPOLLOUT;
    return out;
}

static uint32_t epoll_to_ev(uint32_t ep) {
    uint32_t out = 0;
    if (ep & EPOLLIN)  out |= EV_READ;
    if (ep & EPOLLOUT) out |= EV_WRITE;
    if (ep & EPOLLERR) out |= EV_ERR;
    if (ep & EPOLLHUP) out |= EV_HUP;
    return out;
}

#else  /* poll backend */

static short ev_to_poll(uint32_t ev) {
    short out = 0;
    if (ev & EV_READ)  out |= POLLIN;
    if (ev & EV_WRITE) out |= POLLOUT;
    return out;
}

static uint32_t poll_to_ev(short re) {
    uint32_t out = 0;
    if (re & POLLIN)   out |= EV_READ;
    if (re & POLLOUT)  out |= EV_WRITE;
    if (re & POLLERR)  out |= EV_ERR;
    if (re & POLLHUP)  out |= EV_HUP;
    if (re & POLLNVAL) out |= EV_ERR;
    return out;
}

#endif  /* USE_EPOLL */

/* ═══════════════════════════════════════════════════════════════════════════
 *  Lifecycle
 * ═══════════════════════════════════════════════════════════════════════════ */

event_loop_t *event_loop_create(int max_fds) {
    if (max_fds <= 0) max_fds = 64;

    event_loop_t *loop = calloc(1, sizeof(*loop));
    if (!loop) { perror("calloc event_loop"); return NULL; }

    loop->max_fds = max_fds;

    loop->ready_fds    = malloc((size_t)max_fds * sizeof(int));
    loop->ready_events = malloc((size_t)max_fds * sizeof(uint32_t));
    loop->ready_ctx  = malloc((size_t)max_fds * sizeof(fd_ctx_t *));
    if (!loop->ready_fds || !loop->ready_events || !loop->ready_ctx)
        goto oom;

#if USE_EPOLL
    loop->epfd = epoll_create1(EPOLL_CLOEXEC);
    if (loop->epfd < 0) { perror("epoll_create1"); goto oom; }

    loop->ep_events = malloc((size_t)max_fds * sizeof(struct epoll_event));
    loop->slot_cap  = max_fds * 4;   /* sparse table indexed by fd value */
    loop->slots     = calloc((size_t)loop->slot_cap, sizeof(fd_slot_t));
    if (!loop->ep_events || !loop->slots) goto oom;

    for (int i = 0; i < loop->slot_cap; i++) loop->slots[i].fd = -1;
#else
    loop->pfds  = calloc((size_t)max_fds, sizeof(struct pollfd));
    loop->slots = calloc((size_t)max_fds, sizeof(fd_slot_t));
    if (!loop->pfds || !loop->slots) goto oom;

    for (int i = 0; i < max_fds; i++) {
        loop->pfds[i].fd  = -1;  /* poll skips fds with fd == -1 */
        loop->slots[i].fd = -1;
    }
#endif

    return loop;

oom:
    perror("malloc event_loop");
    event_loop_destroy(loop);
    return NULL;
}

void event_loop_destroy(event_loop_t *loop) {
    if (!loop) return;
#if USE_EPOLL
    if (loop->epfd >= 0) close(loop->epfd);
    free(loop->ep_events);
#else
    free(loop->pfds);
#endif
    free(loop->slots);
    free(loop->ready_fds);
    free(loop->ready_events);
    free(loop->ready_ctx);
    free(loop);
}

/* ═══════════════════════════════════════════════════════════════════════════
 *  Registration — epoll backend
 * ═══════════════════════════════════════════════════════════════════════════ */
#if USE_EPOLL

/* Grow the sparse slots[] table if fd >= slot_cap. */
static int ensure_slot_cap(event_loop_t *loop, int fd) {
    if (fd < loop->slot_cap) return 0;
    int new_cap = loop->slot_cap;
    while (new_cap <= fd) new_cap *= 2;

    fd_slot_t *ns = realloc(loop->slots,
                             (size_t)new_cap * sizeof(fd_slot_t));
    if (!ns) { perror("realloc slots"); return -1; }
    for (int i = loop->slot_cap; i < new_cap; i++) ns[i].fd = -1;
    loop->slots    = ns;
    loop->slot_cap = new_cap;
    return 0;
}

int event_loop_add_fd(event_loop_t *loop, int fd, uint32_t events, fd_handler handler, void *ctx) {
    if (ensure_slot_cap(loop, fd) < 0) return -1;
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events  = ev_to_epoll(events);
    ev.data.fd = fd;
    if (epoll_ctl(loop->epfd, EPOLL_CTL_ADD, fd, &ev) < 0) {
        perror("epoll_ctl ADD"); return -1;
    }
    loop->slots[fd].fd       = fd;
    loop->slots[fd].handler  = handler;
    loop->slots[fd].user_ctx = ctx;
    loop->nfds++;
    return 0;
}

int event_loop_add(event_loop_t *loop, int fd, uint32_t events, void *udata) {
    return event_loop_add_fd(loop, fd, events, NULL, udata);
}

int event_loop_mod_fd(event_loop_t *loop, int fd, uint32_t events, fd_handler handler, void *ctx) {
    if (fd < 0 || fd >= loop->slot_cap || loop->slots[fd].fd < 0) return -1;
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events  = ev_to_epoll(events);
    ev.data.fd = fd;
    if (epoll_ctl(loop->epfd, EPOLL_CTL_MOD, fd, &ev) < 0) {
        perror("epoll_ctl MOD"); return -1;
    }
    loop->slots[fd].handler  = handler;
    loop->slots[fd].user_ctx = ctx;
    return 0;
}

int event_loop_mod(event_loop_t *loop, int fd, uint32_t events, void *udata) {
    if (fd < 0 || fd >= loop->slot_cap || loop->slots[fd].fd < 0) return -1;
    return event_loop_mod_fd(loop, fd, events, loop->slots[fd].handler, udata);
}

int event_loop_del(event_loop_t *loop, int fd) {
    if (fd < 0 || fd >= loop->slot_cap || loop->slots[fd].fd < 0) return -1;
    if (epoll_ctl(loop->epfd, EPOLL_CTL_DEL, fd, NULL) < 0) {
        perror("epoll_ctl DEL"); return -1;
    }
    loop->slots[fd].fd       = -1;
    loop->slots[fd].handler  = NULL;
    loop->slots[fd].user_ctx = NULL;
    loop->nfds--;
    return 0;
}

int event_loop_wait(event_loop_t *loop, int timeout_ms) {
    int n = epoll_wait(loop->epfd, loop->ep_events,
                       loop->max_fds, timeout_ms);
    if (n < 0) {
        if (errno == EINTR) { loop->nready = 0; return 0; }
        perror("epoll_wait");
        return -1;
    }
    loop->nready = n;
    for (int i = 0; i < n; i++) {
        int efd = loop->ep_events[i].data.fd;
        loop->ready_fds[i]    = efd;
        loop->ready_events[i] = epoll_to_ev(loop->ep_events[i].events);
        loop->ready_ctx[i]    = (efd >= 0 && efd < loop->slot_cap)
                                   ? &loop->slots[efd] : NULL;
    }
    return n;
}

/* ═══════════════════════════════════════════════════════════════════════════
 *  Registration — poll backend (macOS / BSD)
 * ═══════════════════════════════════════════════════════════════════════════ */
#else

/* Linear scan: find index of fd in pfds[], or -1. */
static int find_slot(event_loop_t *loop, int fd) {
    for (int i = 0; i < loop->max_fds; i++)
        if (loop->pfds[i].fd == fd) return i;
    return -1;
}

/* Linear scan: find first free slot, or -1 if at capacity. */
static int free_slot(event_loop_t *loop) {
    for (int i = 0; i < loop->max_fds; i++)
        if (loop->pfds[i].fd == -1) return i;
    return -1;
}

int event_loop_add_fd(event_loop_t *loop, int fd, uint32_t events, fd_handler handler, void *ctx) {
    int idx = free_slot(loop);
    if (idx < 0) {
        fprintf(stderr, "event_loop: at capacity (%d fds)\n", loop->max_fds);
        return -1;
    }
    loop->pfds[idx].fd      = fd;
    loop->pfds[idx].events  = ev_to_poll(events);
    loop->pfds[idx].revents = 0;
    loop->slots[idx].fd       = fd;
    loop->slots[idx].handler  = handler;
    loop->slots[idx].user_ctx = ctx;
    loop->nfds++;
    return 0;
}

int event_loop_add(event_loop_t *loop, int fd, uint32_t events, void *udata) {
    return event_loop_add_fd(loop, fd, events, NULL, udata);
}

int event_loop_mod_fd(event_loop_t *loop, int fd, uint32_t events, fd_handler handler, void *ctx) {
    int idx = find_slot(loop, fd);
    if (idx < 0) return -1;
    loop->pfds[idx].events = ev_to_poll(events);
    loop->slots[idx].handler  = handler;
    loop->slots[idx].user_ctx = ctx;
    return 0;
}

int event_loop_mod(event_loop_t *loop, int fd, uint32_t events, void *udata) {
    int idx = find_slot(loop, fd);
    if (idx < 0) return -1;
    return event_loop_mod_fd(loop, fd, events, loop->slots[idx].handler, udata);
}

int event_loop_del(event_loop_t *loop, int fd) {
    int idx = find_slot(loop, fd);
    if (idx < 0) return -1;
    loop->pfds[idx].fd      = -1;
    loop->pfds[idx].events  = 0;
    loop->pfds[idx].revents = 0;
    loop->slots[idx].fd       = -1;
    loop->slots[idx].handler  = NULL;
    loop->slots[idx].user_ctx = NULL;
    loop->nfds--;
    return 0;
}

int event_loop_wait(event_loop_t *loop, int timeout_ms) {
    int n = poll(loop->pfds, (nfds_t)loop->max_fds, timeout_ms);
    if (n < 0) {
        if (errno == EINTR) { loop->nready = 0; return 0; }
        perror("poll");
        return -1;
    }
    int r = 0;
    for (int i = 0; i < loop->max_fds && r < n; i++) {
        if (loop->pfds[i].revents == 0) continue;
        loop->ready_fds[r]    = loop->pfds[i].fd;
        loop->ready_events[r] = poll_to_ev(loop->pfds[i].revents);
        loop->ready_ctx[r]    = &loop->slots[i];
        r++;
    }
    loop->nready = r;
    return r;
}

#endif  /* USE_EPOLL */

/* ═══════════════════════════════════════════════════════════════════════════
 *  Accessors (identical for both backends)
 * ═══════════════════════════════════════════════════════════════════════════ */

int event_loop_nready(event_loop_t *loop) {
    return loop ? loop->nready : 0;
}

int event_loop_fd(event_loop_t *loop, int i) {
    return (loop && i >= 0 && i < loop->nready) ? loop->ready_fds[i] : -1;
}

uint32_t event_loop_events(event_loop_t *loop, int i) {
    return (loop && i >= 0 && i < loop->nready) ? loop->ready_events[i] : 0;
}

fd_ctx_t *event_loop_ctx(event_loop_t *loop, int i) {
    return (loop && i >= 0 && i < loop->nready) ? loop->ready_ctx[i] : NULL;
}

/* ═══════════════════════════════════════════════════════════════════════════
 *  Signal utilities
 * ═══════════════════════════════════════════════════════════════════════════ */

static volatile int *g_running_flag = NULL;

static void signal_handler(int sig) {
    (void)sig;
    if (g_running_flag) *g_running_flag = 0;
}

void event_loop_setup_signals(volatile int *flag) {
    g_running_flag = flag;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = signal_handler;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT,  &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
}