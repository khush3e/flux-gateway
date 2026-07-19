# Design Decisions

A bunch of people will ask "why did you do it this way?" during the demo. This doc is here so we have actual answers beyond "it seemed like a good idea."

---

## C, not C++

The short answer: C forces you to be explicit. There's no RAII cleaning up after you, no `std::vector` deciding when to allocate, no exceptions silently unwinding the stack. Every allocation and every file descriptor is your problem to track and close.

For a proxy specifically, that matters. We're managing thousands of file descriptors and the whole thing has to behave correctly under partial writes, half-closed connections, and backends that just disappear mid-transfer. Being explicit about all of that is an asset here, not a liability.

C++ would've been fine too, but honestly the extra features don't help much in this context. The patterns we're using — callback tables, manual memory management, non-blocking state machines — work cleanly in C.

---

## No third-party libraries

The obvious alternative was using libuv or libev for the event loop, and something like cJSON for config parsing. That would've probably saved a day or two of work.

We didn't, partly because the problem statement asked us not to, and partly because it makes the project easier to understand end-to-end. Every line of code in this repo does exactly one thing and you can trace it from a syscall all the way up.

The things we built from scratch:
- INI-style config parser
- Dynamic ring buffer
- epoll/poll abstraction layer
- Token bucket rate limiter
- Lock-free stats counters
- Load balancing algorithms

None of these are particularly hard to write. They're maybe 200-400 lines each. The tradeoff is build time vs understandability, and for a hackathon project we'd rather have something we can explain in full than something that mostly delegates to a library.

---

## epoll with a poll() fallback

epoll is Linux-only and it's genuinely better than poll() for high connection counts — O(1) event delivery instead of O(n) scanning. But we also needed to be able to develop and test on macOS, so we wrapped the event loop to use poll() when epoll isn't available.

The abstraction isn't perfect — edge-triggered mode only works with epoll, for instance — but it means the codebase compiles and runs correctly on both platforms, which matters when your development machine is a Mac.

In production you'd run this on Linux and get the full epoll performance. The poll() path is just for development convenience.

---

## Edge-triggered epoll (EPOLLET)

Level-triggered epoll wakes you up every time a fd is readable. Edge-triggered only wakes you up when new data arrives. The difference matters at high connection counts — with thousands of fds that all have data buffered, level-triggered epoll calls your handler repeatedly even if you've already processed everything.

The catch with edge-triggered is you *have* to drain the fd completely when you get a notification, because you won't get another one until new data arrives. If you do a single read and return, you'll miss the rest. We handle this by looping on read() until we hit EAGAIN.

It requires more careful code but the syscall reduction at scale is worth it.

---

## Multi-process instead of multi-threaded

The original idea was to use pthreads — one thread per CPU core, each with its own event loop. That's the classic reactor pattern.

We went with `fork()` instead, for a few reasons:

**Isolation**: if a worker crashes, the coordinator just restarts it. A crashed thread in a multi-threaded design can corrupt shared heap state and take down the whole process. Separate processes have fully isolated memory.

**No shared state on the hot path**: each worker has its own connection table, its own event loop, its own stats. Nothing is shared between workers. With threads you'd need locks or atomics on basically everything.

**SO_REUSEPORT does the work**: with `SO_REUSEPORT`, each worker creates its own listening socket bound to the same port. The kernel distributes incoming connections across all the sockets in the group. We get horizontal scaling across cores without writing a single line of load-balancing code between workers.

The downside is that per-worker stats are isolated — if you want global totals you have to aggregate across processes. We're doing that in the admin endpoint currently by just summing what each worker wrote to shared memory. Not perfect but good enough.

---

## Token bucket for rate limiting (not leaky bucket)

Both work. Leaky bucket gives you a perfectly smooth output rate. Token bucket allows bursts up to the bucket size, then enforces the rate.

For connection rate limiting, bursts are actually fine. If a client opens 20 connections in the first 100ms and then nothing for 10 seconds, that's normal browser behavior. Leaky bucket would throttle that. Token bucket lets the burst through and then refills at the steady-state rate.

The implementation is simple: each IP gets a bucket with a max capacity, tokens accumulate at the configured rate, and each new connection costs one token. If the bucket is empty, the connection is dropped.

---

## Custom INI format over JSON/YAML

JSON would've required writing a JSON parser (or using a library, which we're not doing). YAML is notoriously annoying to parse correctly. INI-style with `[section]` headers and `key = value` lines is maybe 150 lines of C to parse reliably.

The format is also readable. You can look at `gateway.conf` and immediately understand what it does without knowing any special syntax.

---

## Why the ring buffer starts at 4KB and grows to 64KB

Each active connection needs two buffers (client→backend and backend→client). If you statically allocate 64KB for each direction on every connection, and you're handling 10,000 connections, that's 1.28GB of buffers even if most connections are idle.

Starting at 4KB and growing to 64KB on demand means an idle connection uses 8KB total. A connection moving large files gets the headroom it needs. It's just a more honest use of memory.

The 64KB cap is aligned to the default Linux TCP socket buffer size, which means in normal operation the ring buffer fills, we block reading, the kernel drains to the socket buffer, and then we unblock. It's a reasonable ceiling.

---

## Splice() / zero-copy — why it's not the default

`splice()` moves data between file descriptors entirely in kernel space — no copy into userspace, no copy back out. It's a significant throughput improvement for large transfers.

The problem: it's Linux-only. There's no equivalent on macOS or BSD. Since we're developing on macOS and want the code to actually compile and run during development, we can't make this the default path.

The ring buffer approach works correctly on every platform and is fast enough for this use case. On a real production Linux deployment you'd want to add the splice() path behind an `#ifdef __linux__` and fall back to ring buffers otherwise.

---

## Graceful drain on SIGTERM

The naive approach to shutdown is: receive SIGTERM, close all sockets, exit. Fast, but any in-flight transfers get cut off from the client's perspective.

Graceful drain is: receive SIGTERM, stop accepting new connections, let existing ones finish naturally, then exit. The `drain_timeout` puts a ceiling on how long you wait — if connections are still open after 30 seconds, you force-exit anyway.

This matters if you're restarting the gateway for a config change or deploy. Without it, every client that was mid-transfer gets a connection reset. With it, the restart is essentially invisible to active clients.
