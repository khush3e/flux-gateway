# It — Architecture Document

## Overview

It is a production-grade Layer 4 TCP proxy written in C11 from scratch with **zero third-party dependencies**. It acts as an edge router, accepting client connections and efficiently relaying raw TCP bytes to backend service pools.

It operates using a **multi-process, non-blocking, event-driven architecture**. A coordinator process manages configuration, spawns worker processes, and monitors their health. Each worker runs its own independent event loop handling thousands of concurrent connections without threads or locks.

All I/O is performed via raw POSIX/Linux syscalls: `socket`, `epoll`/`poll`, `read`, `write`, `connect`, `splice`, `fork`, `kill`, `pipe`.

---

## 1. High-Level Architecture

```
Clients              Coordinator Process          Worker Processes           Backends
                     ┌─────────────────────┐      ┌──────────────────┐
Client 1 ──────────► │  Socket Listeners   │      │   Event Loop     │ ──►  :9001 ✅
                     │  :8080 :8081 :5555  │      │   (epoll/poll)   │
Client 2 ──────────► │                     │─────►│                  │ ──►  :9002 ✅
                     │  Rate Limiter       │      │  Connection Pair │
Client N ──────────► │  (Token Bucket)     │      │  Ring Buffers    │ ──►  :9003 🔴 (down)
                     │                     │      │  Backpressure    │
                     │  Load Balancer      │      └──────────────────┘
                     │  RR / LC / Weighted │           Worker 2...
                     │                     │           Worker N...
Admin ─── (dashed) ► │  Stats Engine       │
                     │  :8090              │      ┌──────────────────┐
                     │                     │      │  Health Checker  │─ ── ►  probe
                     │  Health Checker     │      │  (timerfd)       │
                     │  Config Hot-Reload  │      └──────────────────┘
                     └─────────────────────┘
```

---

## 2. Components

### `config.c` — Configuration Parser
Reads an INI-style `gateway.conf` at startup. Parses `[service:*]` blocks defining listen ports, backend pools, load balancing strategy, health check intervals, and rate limits.

Supports **live config hot-reloading**: sending a `SIGHUP` signal to the coordinator causes it to re-read the config file and apply changes to backend pools without dropping any active client connections.

### `event_loop.c` — I/O Multiplexer
A cross-platform abstraction over `epoll(7)` (Linux) and `poll(2)` (macOS/POSIX). Uses **edge-triggered** (`EPOLLET`) mode on Linux to reduce syscall overhead.

Every registered FD receives its own `fd_ctx_t` struct with a callback:
```c
typedef void (*fd_handler)(int fd, uint32_t events, void *ctx);
typedef struct { int fd; fd_handler handler; void *user_ctx; } fd_ctx_t;
```
This means the main loop is a pure dispatcher. Adding new FD types (timers, signals, health probes) requires zero changes to the event loop itself.

### `connection.c` — Bidirectional TCP Relay
The core proxy engine. One `connection_pair_t` maps exactly one client socket to one backend socket. Manages:
- **Bidirectional byte relay** using dynamic ring buffers
- **Backpressure**: If a target socket returns `EAGAIN`, the source is paused (EV_READ disabled) until the target drains
- **Half-close handling**: Correctly forwards TCP `FIN` in each direction independently
- **Idle timeout**: Closes connections that have been silent beyond `idle_timeout` seconds

### `buffer.c` — Dynamic Ring Buffer
Buffers start at 4 KB and grow up to 64 KB. This keeps memory usage low for idle connections while absorbing burst traffic. Wraps gracefully using modulo arithmetic.

### `lb.c` — Load Balancer
Three strategies, selectable per service in `gateway.conf`:
- **Round Robin** — rotating index across the backend pool
- **Least Connections** — picks the backend with the fewest active `connection_pair_t`s
- **Weighted Round Robin** — assigns proportional traffic share per backend via `weight = N`

Automatically skips backends marked as `DOWN` by the health checker.

### `health.c` — Active Health Checker
Uses a `timerfd` integrated into the event loop (fires every `health_interval` seconds). For each backend it attempts a non-blocking TCP `connect()`. Consecutive failures beyond `unhealthy_threshold` mark a backend `DOWN`. Consecutive successes beyond `healthy_threshold` promote it back to `UP`. Passive checks also detect failures at connection time.

### `ratelimit.c` — IP Rate Limiter
Implements a **Token Bucket** algorithm per source IP address. Configured via `max_conn_rate` per service in `gateway.conf`. Connections that exceed the rate are dropped before the backend ever sees them.

### `stats.c` — Observability Engine
Lock-free atomic counters track:
- `total_connections`, `active_connections` (global + per backend)
- `bytes_in`, `bytes_out` (global + per backend)
- `backend_errors`, `health_check_failures`
- Gateway uptime

An **admin listener** on `:8090` dumps these as plain text when any client connects (`nc localhost 8090`).

### `worker.c` — Multi-Process Worker Manager
The coordinator forks one worker process per CPU core (`sysconf(_SC_NPROCESSORS_ONLN)`). Each worker independently calls `create_listener()` with `SO_REUSEPORT` set — the kernel then distributes incoming TCP `SYN` packets across all workers natively, with no userspace locking on the accept path.

The coordinator monitors all workers via `waitpid()` and automatically restarts any worker that crashes.

### `log.c` — Structured Logger
Atomic, race-free writes to stderr. Format:
```
[2026-07-19T06:00:00Z] [INFO] Service 'web' backend 127.0.0.1:9001 marked DOWN
```
Configurable log levels: `DEBUG`, `INFO`, `WARN`, `ERROR`.

---

## 3. TCP Relay & Backpressure

### Non-Blocking State Machine

1. **Connect**: Backend sockets use non-blocking `connect()`, yielding `EINPROGRESS`. The event loop waits for `EV_WRITE`, then calls `getsockopt(SO_ERROR)` to confirm success.
2. **Read**: `EV_READ` fires on the source socket. Bytes are read into the ring buffer.
3. **Write**: An immediate flush attempt is made to the target socket. If `EAGAIN` is returned (target TCP buffer full), the bytes stay in the ring buffer.
4. **Event Masking** (`update_event_masks`):
   - Register `EV_WRITE` on the target to wait for drain
   - Disable `EV_READ` on the source if the ring buffer is full
   - Re-enable `EV_READ` once the buffer drains

---

## 4. Connection Lifecycle & Teardown

The `connection_pair_t` tracks two independent EOF flags:
- `client_eof`: set when `read(client_fd)` returns 0
- `backend_eof`: set when `read(backend_fd)` returns 0

**Teardown rules:**
1. On `client_eof`: call `shutdown(backend_fd, SHUT_WR)` — tells backend the request stream is complete, but keep reading the response.
2. On `backend_eof`: call `shutdown(client_fd, SHUT_WR)` — deliver remaining bytes to client.
3. Only `connection_close()` (full teardown + `free()`) when **both** EOFs are set **and** both ring buffers are empty.
4. Hard errors (`ECONNRESET`, `EPIPE`) immediately tear down the pair.

---

## 5. Process Lifecycle

```
main() ──► parse config ──► [--daemon: fork/setsid] ──► spawn N workers
                                                              │
                  ┌───────────────────────────────────────────┘
                  │
            worker child:
            create_listener() [SO_REUSEPORT]
            event_loop_create()
            register all listener FDs
            event_loop_run() ──► (infinite dispatch loop)

coordinator:
            waitpid() loop ──► restart crashed workers
            SIGHUP handler ──► reload config
            SIGTERM handler ──► broadcast SIGTERM to all workers
                                wait for drain_timeout
                                exit
```

---

## 6. Signal Handling

| Signal | Coordinator Behaviour | Worker Behaviour |
|--------|-----------------------|-----------------|
| `SIGTERM` | Stops accepting, broadcasts SIGTERM to workers, waits `drain_timeout` | Drains active connections, exits cleanly |
| `SIGHUP` | Re-reads `gateway.conf`, applies changes live | Not forwarded |
| `SIGCHLD` | Detects crashed worker, respawns it | — |

---

## 7. File Map

```
src/
  main.c          Entry point, CLI flags, coordinator loop, signal handling
  config.c/.h     INI config parser, SIGHUP hot-reload
  event_loop.c/.h epoll/poll abstraction, edge-triggered mode
  net.c/.h        Socket helpers (create_listener, connect_to_backend)
  connection.c/.h Connection pair relay, backpressure, idle timeout
  buffer.c/.h     Dynamic ring buffer
  lb.c/.h         Round Robin, Least Connections, Weighted RR
  health.c/.h     Active TCP health probing via timerfd
  ratelimit.c/.h  Token bucket IP rate limiter
  stats.c/.h      Lock-free metrics, admin text endpoint
  log.c/.h        Structured atomic logger
  worker.c/.h     Multi-process worker spawner and supervisor

tests/
  echo_server.c   Minimal TCP echo backend for local testing
  benchmark.c     Custom load generator (throughput + p50/p95/p99 latency)
  stress_test.sh  Concurrent connection integrity test

docs/
  architecture.md This document
```
