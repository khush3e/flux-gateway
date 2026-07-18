# Traffic Gateway — Architecture Document

## Overview
Traffic Gateway is a fast, lightweight Layer 4 TCP proxy written in C11 from scratch. It is designed to act as an edge router, accepting client connections and efficiently relaying raw TCP bytes to backend services. 

It operates entirely asynchronously using a single-threaded, non-blocking event loop. It has zero third-party dependencies and exclusively leverages POSIX syscalls (`socket`, `epoll`/`poll`, `read`, `write`, `connect`).

---

## 1. High-Level Architecture

```mermaid
graph LR
    C1[Client 1] -->|TCP| L1[Listener :8080]
    C2[Client 2] -->|TCP| L1
    C3[Client N] -->|TCP| L2[Listener :8081]
    
    subgraph Traffic Gateway
        L1 -->|Dispatch| EL[Event Loop]
        L2 -->|Dispatch| EL
        EL -->|on_accept| LB[Load Balancer]
        LB -->|Connects| CP[Connection Pair Relay]
    end
    
    CP -->|TCP| B1[Backend 1 (Web)]
    CP -->|TCP| B2[Backend 2 (API)]
```

### Components

- **Configuration Parser (`config.c`)**: Reads an INI-style `gateway.conf` file at startup. Parses `[service:*]` blocks to define which ports to listen on and what backend pools are associated with those services.
- **Event Loop (`event_loop.c`)**: A cross-platform I/O multiplexer abstracting Linux's `epoll(7)` and POSIX `poll(2)`. It uses a dynamic dispatch table mapping File Descriptors (FDs) to `fd_handler` callbacks.
- **Listeners (`main.c`)**: Non-blocking server sockets bound to the ports defined in the config. They are registered with the event loop to fire an `on_client_accept` callback when a new client connects.
- **Load Balancer (`lb.c`)**: When a client connects, the load balancer is queried to select a specific backend node from a service's pool.
- **Connection Pair (`connection.c`)**: The core proxy engine. A struct that maps exactly 1 client socket to 1 backend socket, managing the bidirectional flow of bytes and the lifecycle of the TCP connection.
- **Dynamic Buffer (`buffer.c`)**: A dynamically resizing ring-buffer used to absorb throughput mismatches (backpressure) between the client and the backend.

---

## 2. The Event Loop Dispatch Table

To guarantee extensibility without modifying the core loop, the system relies on a unified callback interface. 

Instead of a monolithic `switch` statement checking `if (fd == listen_fd)`, every FD registered with the event loop receives its own `fd_ctx_t` struct:

```c
typedef void (*fd_handler)(int fd, uint32_t events, void *ctx);

typedef struct {
    int fd;
    fd_handler handler;
    void *user_ctx;
} fd_ctx_t;
```

The `event_loop_wait` loop is simply a pure dispatcher:
```c
for (int i = 0; i < n; i++) {
    fd_ctx_t *ctx = event_loop_ctx(g_loop, i);
    uint32_t events = event_loop_events(g_loop, i);
    ctx->handler(ctx->fd, events, ctx->user_ctx);
}
```

This guarantees that as features like Timer FDs (for health checks) or Signal FDs (for graceful shutdown) are added, the event loop itself remains untouched.

---

## 3. TCP Relay & Backpressure Technicalities

Moving bytes efficiently between two sockets over a WAN or LAN requires careful management of TCP backpressure (e.g., when a client sends data faster than the backend can consume it).

### Non-blocking State Machine
1. **Connect**: Outbound backend sockets are strictly non-blocking. A `connect()` call immediately yields `EINPROGRESS`. The event loop waits for `EV_WRITE` on the backend FD, and then validates the connection using `getsockopt(..., SO_ERROR)`.
2. **Read**: The loop triggers `EV_READ` on a source socket. `safe_read()` pulls bytes into the `buffer_t` ring buffer.
3. **Write**: The loop attempts to flush the ring buffer immediately via `safe_write()`. If the OS network buffers are full, `safe_write()` returns `EAGAIN`. 
4. **Event Masking**: 
   - If `EAGAIN` is hit, the remaining bytes stay in the ring buffer.
   - The connection pair modifies its event mask using `update_event_masks()` to listen for `EV_WRITE` on the target socket, and simultaneously disables `EV_READ` on the source socket if the ring buffer runs out of available space.
   - Once the target socket fires `EV_WRITE`, the buffer drains, and `EV_READ` is re-enabled on the source.

### The Ring Buffer (`buffer.c`)
To minimize static memory overhead (handling 10,000+ connections), buffers start small (e.g., 4KB). If a burst of data arrives, the ring buffer dynamically resizes up to a hard limit (e.g., 64KB).
When data wraps around the end of the linear memory block, the buffer gracefully handles the boundary via modulo arithmetic or double-`memcpy` chunking.

---

## 4. Connection Lifecycle & Graceful Teardown

TCP teardown is famously complex due to half-closed states (e.g., the client sends `FIN` but the backend is still sending the rest of a response).

The `connection_pair_t` explicitly tracks:
- `client_eof`: 1 if `read(client) == 0`
- `backend_eof`: 1 if `read(backend) == 0`

**Teardown Logic:**
1. If the client disconnects (`client_eof == 1`), the proxy issues `shutdown(backend_fd, SHUT_WR)` to tell the backend the client is done sending data, but keeps reading from the backend until it finishes sending its response.
2. The `connection_pair_t` is only destroyed and memory freed when **both** sides have sent EOF **and** both ring buffers are completely empty.
3. Fatal errors (`ECONNRESET`, `EPIPE`) instantly kill the pair and drop both sockets.

---

## 5. Extensibility Roadmap

The codebase is currently in Phase 3 of its evolution. The architecture strictly isolates concerns to ensure future phases require extending logic, not rewriting it:

- **Load Balancing (`lb.c`)**: Currently acts as a stub. In Phase 4, the config will populate multiple backends per service, and the stub will be replaced with Round Robin and Least-Connection algorithms.
- **Health Checks (`health.c`)**: In Phase 5, a dedicated `timerfd` will be attached to the event loop. The `fd_handler` will periodically ping backends and toggle their `healthy` boolean in the `backend` struct. The Load Balancer automatically skips unhealthy nodes.
- **Observability (`stats.c`)**: Because all connections pass through `connection_on_event`, we can atomically increment global throughput and active connection metrics without adding locks.
