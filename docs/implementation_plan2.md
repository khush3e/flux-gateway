# Traffic Gateway — Layer 4 TCP Proxy

> **Note:** This document was written at the start of the project as a planning reference, before any code was written. It uses future tense throughout because that's how it was drafted. Everything described here has since been fully implemented — including the stretch goals (Phases 7 and 8). For the current state of the system, see `architecture.md` and `README.md`.

The idea is pretty simple — build a TCP proxy in C that sits in front of your backend servers, handles routing, and doesn't fall over when things get busy. No libraries, no frameworks, just raw syscalls. We're calling it **Traffic Gateway**.

The core challenge here: can we build something that actually behaves like a real load balancer, written completely from scratch in C11?

---

## Why C? Why no libraries?

Honestly, C was the obvious choice. We wanted to deal directly with the OS — `socket()`, `epoll()`, `fork()`, `read()`, `write()`. No abstraction layers getting in the way. It also forces you to actually think about memory, which makes the whole project more interesting.

No third-party libraries either. Everything from the config parser to the ring buffer is hand-rolled. Partly because the rules said so, partly because it's more fun.

We're targeting Linux primarily (epoll is just faster), but we added a poll() fallback so it compiles and runs on macOS too during development.

---

## What we're building — the rough idea

```
Clients → [Gateway] → Backend Pool
               |
               ├─ load balance across backends
               ├─ health check them periodically
               ├─ rate limit dodgy IPs
               └─ expose live metrics
```

The gateway reads a config file (`gateway.conf`) at startup. You define services, their listen ports, and the backend servers behind them. No code changes needed to add a new service — just edit the config.

### Main data structures

| Struct | What it does |
|--------|-------------|
| `gateway_config` | holds everything parsed from the config file |
| `service` | one logical service — a listen port + a pool of backends |
| `backend` | a single `host:port`, plus health status and active connection count |
| `connection_pair` | the core proxy unit — ties one client fd to one backend fd |
| `event_loop` | wraps epoll/poll, dispatches events to callbacks |

---

## Build plan — broken into phases

We split the work into phases so each one is independently runnable and testable. Don't skip phases — each one builds directly on the previous.

---

### Phase 1 — Get bytes moving

The only goal here is proving the data path works. One client, one hardcoded backend, bytes flow in both directions. Nothing fancy.

**New files:**
- `Makefile` — `all`, `clean`, `debug` targets. Flags: `-Wall -Wextra -Werror -std=c11 -D_GNU_SOURCE`. Output goes to `bin/`.
- `src/main.c` — CLI args (`--port`, `--backend`), non-blocking listener socket, minimal epoll loop, SIGINT/SIGTERM shutdown
- `src/net.c` — socket helpers: `make_nonblocking()`, `create_listener()`, `connect_to_backend()`, EAGAIN-safe read/write wrappers
- `src/event_loop.c` — thin wrapper around `epoll_create1` / `epoll_ctl` / `epoll_wait` with a callback table
- `src/connection.c` — `connection_pair` struct with fixed 8KB buffers each direction, relay logic, teardown
- `tests/echo_server.c` — dead simple echo server for local testing

**How to test:** `./bin/echo_server 9000` in one terminal, `./bin/gateway --port 8080 --backend 127.0.0.1:9000` in another, then `nc localhost 8080` and type stuff. Should echo back.

---

### Phase 2 — Config file + multi-service routing

Hard-coding ports is fine for phase 1, but we need the gateway to be config-driven so you can add services without touching C code.

Format we're going with (INI-style, custom parser — no YAML/JSON, that'd need a library):

```ini
[service:web]
listen = 0.0.0.0:8080
backend = 127.0.0.1:9001

[service:api]
listen = 0.0.0.0:8081
backend = 127.0.0.1:9002
```

**New files:**
- `src/config.c` — parses the above format, validates it (duplicate ports, bad addresses), returns a `gateway_config` struct

**Changes:**
- `src/main.c` — switch to `--config <path>`, create one listener socket per `[service]` block, route each client to the right service
- `src/event_loop.c` — needs to handle multiple listener fds registered at once

**How to test:** Two echo servers on different ports, single gateway config pointing to each. Verify traffic ends up on the right backend.

---

### Phase 3 — Handle real concurrency + backpressure

With fixed 8KB buffers you're going to have problems when one side is slower than the other. This phase fixes that.

The tricky bit: when `write()` returns `EAGAIN` (target buffer full), you can't just drop the bytes or spin. You need to park them in a ring buffer, stop reading from the source, and wait for an `EPOLLOUT` on the target before you try again. That's backpressure.

**New files:**
- `src/buffer.c` — dynamic ring buffer, starts at 4KB, grows up to 64KB. Handles wrap-around properly.
- `tests/stress_test.sh` — spawns 200+ concurrent nc connections, checks nothing gets corrupted or deadlocked

**Changes:**
- `src/connection.c` — replace fixed buffers with `buffer_t`, implement the pause/resume logic via event mask changes
- `src/event_loop.c` — add support for `epoll_ctl(EPOLL_CTL_MOD)` to toggle EPOLLIN/EPOLLOUT per fd

**How to test:** Run `stress_test.sh`, watch it complete without hanging or data errors.

---

### Phase 4 — Load balancing

Now we actually distribute traffic. The config gets multiple backends per service and a strategy field:

```ini
[service:web]
listen = 0.0.0.0:8080
strategy = least_conn
backend = 127.0.0.1:9001
backend = 127.0.0.1:9002
backend = 127.0.0.1:9003
```

Three strategies:
- **Round Robin** — just rotate through the list, simple
- **Least Connections** — pick whoever has the fewest active connections right now
- **Weighted RR** — some backends are beefier, give them more traffic

**New files:**
- `src/lb.c` — `lb_select_backend(service*)` picks a backend based on the configured strategy. Each backend tracks its `active_connections` count.

**Changes:**
- `src/config.c` — parse multiple `backend =` lines, `strategy =`, and `weight =`
- `src/main.c` — call `lb_select_backend()` instead of always picking the first backend

**How to test:** 3 echo servers, connect a bunch of clients through the gateway, count how many landed on each backend.

---

### Phase 5 — Health checking + failover

If a backend crashes the gateway shouldn't keep sending traffic to it. This phase adds automatic detection and recovery.

Two kinds of checks:
- **Active** — a background timer fires every few seconds, tries to TCP connect to each backend, marks it UP or DOWN based on consecutive results
- **Passive** — if a real connection to a backend fails, immediately increment a failure counter. Past the threshold, mark it down without waiting for the next timer tick.

```ini
[service:web]
health_interval     = 5   # probe every 5s
unhealthy_threshold = 3   # 3 consecutive fails = DOWN
healthy_threshold   = 2   # 2 consecutive passes = back UP
```

**New files:**
- `src/health.c` — integrates a `timerfd` into the event loop, probes backends, toggles their `healthy` flag

**Changes:**
- `src/lb.c` — skip any backend where `healthy == false`. If all are down, reject the client (close immediately).
- `src/config.c` — parse the new health check fields
- `src/main.c` — wire health timer into the event loop startup

**How to test:** Start 3 backends, kill one mid-test, confirm the gateway stops routing to it. Restart it, confirm it comes back.

---

### Phase 6 — Observability

At this point the gateway works but you can't see what it's doing. This phase fixes that.

**Logging** — structured output to stderr with log levels (DEBUG / INFO / WARN / ERROR):
```
[2026-07-17T14:30:00Z] [INFO] backend 127.0.0.1:9001 marked DOWN after 3 failures
```

**Live metrics** — a plain-text admin endpoint. Connect with `nc localhost 8090` and get a live dump:
```
uptime: 3h 42m
active_connections: 23
[service:web]
  127.0.0.1:9001  UP    active=12  total=6420  bytes_in=1.2GB
  127.0.0.1:9002  DOWN  active=0   total=6100  bytes_in=1.1GB
```

No HTTP, just raw text. Keep it simple.

**New files:**
- `src/log.c` — atomic writes to stderr, configurable level via config or `--log-level` flag
- `src/stats.c` — lock-free atomic counters for connections, bytes, errors. Listens on `admin_port` and dumps stats on connect.

**Changes:**
- Replace all `printf`/`fprintf` calls across `src/` with the proper log functions

---

### Phase 7 — Hardening (stretch goal)

The core works at this point. This phase is about making it trustworthy enough to actually run in production.

Things to add:
- **Idle timeout** — close connections that haven't moved any data in N seconds. Prevents zombie connections from piling up.
- **Max connections cap** — if `active_connections >= max_conns`, start rejecting new clients. Protects backends from being crushed.
- **Graceful drain** — on SIGTERM, stop accepting new connections but let existing ones finish. Wait up to `drain_timeout` seconds before forcing exit.
- **Config hot-reload** — SIGHUP re-reads `gateway.conf` and applies changes to backend pools without dropping existing connections.
- **Daemon mode** — `--daemon` flag: `fork()`, `setsid()`, redirect stdin/stdout/stderr to `/dev/null`.

**New files:**
- `src/ratelimit.c` — token bucket rate limiter per source IP. Configured via `max_conn_rate` per service.

---

### Phase 8 — Performance (stretch goal)

This is the "go fast" phase. Honestly if we get here we've already built something pretty solid — this is just squeezing more out of it.

- **Edge-triggered epoll** (`EPOLLET`) — reduces syscall overhead vs level-triggered
- **Multi-process workers** — `fork()` N worker processes (one per CPU core), each creating its own listener with `SO_REUSEPORT`. The kernel distributes connections across them automatically. No userspace locks needed.
- **splice() zero-copy** — on Linux, you can move data from socket to socket entirely in kernel space without copying through userspace buffers. Big throughput win for large transfers. (Note: macOS doesn't have splice, so this is Linux-only)

**New files:**
- `src/worker.c` — coordinator forks workers, monitors them with `waitpid()`, restarts any that crash
- `tests/benchmark.c` — our own load testing tool in C. Opens N concurrent connections, sends M bytes each, reports throughput and p50/p95/p99 latency. No wrk or ab — we build it ourselves.

---

## Final file structure

```
SideCode/
├── Makefile
├── gateway.conf
├── README.md
├── src/
│   ├── main.c              # entry point, CLI, coordinator loop, signals
│   ├── config.c / .h       # config parser + SIGHUP reload
│   ├── event_loop.c / .h   # epoll/poll abstraction
│   ├── net.c / .h          # socket helpers
│   ├── connection.c / .h   # bidirectional relay, backpressure, timeouts
│   ├── buffer.c / .h       # dynamic ring buffer
│   ├── lb.c / .h           # load balancing strategies
│   ├── health.c / .h       # active + passive health checking
│   ├── log.c / .h          # structured logging
│   ├── stats.c / .h        # metrics + admin endpoint
│   ├── ratelimit.c / .h    # token bucket rate limiter
│   └── worker.c / .h       # multi-process worker manager
├── tests/
│   ├── echo_server.c       # test backend
│   ├── stress_test.sh      # concurrent connection test
│   └── benchmark.c         # load generator
└── docs/
    └── architecture.md
```

---

## How we test each phase

| Phase | What we're testing |
|-------|--------------------|
| 1 | Basic echo round-trip with nc |
| 2 | Routing to different services based on port |
| 3 | stress_test.sh — 200+ concurrent connections, no corruption |
| 4 | Traffic distribution across backends — count per-backend |
| 5 | Kill a backend, verify failover. Restart it, verify recovery. |
| 6 | Admin endpoint shows correct stats. Logs show state changes. |
| 7-8 | benchmark.c — throughput numbers, latency percentiles |

For memory we run `valgrind --leak-check=full` and build with `-fsanitize=address` in debug mode. Graceful shutdown gets tested by sending SIGTERM mid-transfer and verifying nothing gets dropped.
