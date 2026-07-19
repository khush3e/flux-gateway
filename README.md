# L4 TCP Proxy

It is a fast, robust, and highly scalable **Layer 4 TCP Proxy** written in C11 from scratch with **zero third-party libraries**. It acts as a front door to your backend services, handling connections, routing, load balancing, and health checking seamlessly.

Built using systems-programming best practices, it relies purely on native OS APIs (like `poll`/`epoll`, `fork`, and non-blocking I/O) to achieve high performance.

---

##  Current Working Features

We successfully built a production-grade system that meets and exceeds the core hackathon challenges:

1. **Fully Config-Driven Routing**: Define your services, listen ports, and backend pools in `gateway.conf` without touching a single line of C code.
2. **Asynchronous Event Loop**: Uses `poll` (macOS) or `epoll` (Linux) with edge-triggered non-blocking I/O to handle thousands of concurrent client connections without a thread-per-connection bottleneck.
3. **Advanced Load Balancing**: 
   - **Round Robin**: Distributes traffic evenly.
   - **Least Connections**: Sends traffic to the backend currently handling the fewest active clients.
   - **Weighted Round Robin**: Send more traffic to stronger servers.
4. **Active & Passive Health Checking**: The gateway automatically probes backend servers. If a server crashes, it is instantly marked `DOWN` and traffic is routed around it. When it recovers, it is marked `UP` and resumes taking traffic.
5. **Observability & Live Metrics**: Includes a built-in admin dashboard (connect via `nc localhost 8090`). Operators get a lock-free, real-time view of active connections, total data transferred (MBs), and the health status of all backends.
6. **Zero-Downtime Hot Reloading**: Edit your `gateway.conf` and send a `SIGHUP` signal (`kill -HUP <pid>`). The gateway updates its routing rules in real-time *without dropping any active client connections*.
7. **Production Resilience**:
   - **Backpressure**: Dynamic ring buffers automatically pause reading if the receiver is slow, preventing memory bloat.
   - **Graceful Draining**: Sending `SIGTERM` stops accepting new connections but allows in-flight transfers to finish safely before exiting.
   - **IP Rate Limiting**: Token-bucket rate limiting protects backends from connection flooding.
8. **Multi-Processing (`SO_REUSEPORT`)**: The gateway spawns multiple worker processes, allowing the OS kernel to natively and locklessly distribute incoming connections across CPU cores for maximum performance.
9. **Custom Benchmarking**: Includes a custom C-based load generator (`bin/benchmark`) to measure throughput and latency percentiles.

---

##  How to Build & Run

### 1. Compile the Project
Open your terminal in the project directory and run:
```bash
make clean && make
```
*(Executables generated: `bin/gateway`, `bin/echo_server`, `bin/benchmark`)*

### 2. Start the Backend Servers
Start a few instances of the provided test echo server in the background:
```bash
./bin/echo_server 9001 &
./bin/echo_server 9002 &
./bin/echo_server 9003 &
```

### 3. Start the Gateway
The gateway uses the rules defined in `gateway.conf`.
```bash
./bin/gateway --config gateway.conf
```

### 4. Test the Traffic
Connect to the gateway's mapped port (e.g., port 8080 mapping to the web backends) and send data:
```bash
nc localhost 8080
```
Type a message and press Enter. Check the gateway logs to see the load balancer routing your request!

### 5. View Live Admin Metrics
Open a new terminal and connect to the admin port:
```bash
nc localhost 8090
```

---

##  Future Improvements & Compromises

Due to the strict time limitations of the hackathon and our commitment to using zero third-party abstractions, we had to compromise on a few advanced features. These remain as future improvements:

### 1. True Zero-Copy Splicing (`splice`)
**The Compromise**: We originally planned to implement Linux's `splice()` system call for Phase 8. `splice()` allows moving data directly from socket-to-socket within the kernel, completely bypassing user-space memory copies. However, because our target development platform was macOS (Darwin), which lacks the `splice()` syscall, we could not implement this while keeping the project functional.
**Future Improvement**: Add an `#ifdef __linux__` branch in `connection.c` to conditionally use `splice()` when running on Linux production servers, falling back to our highly-optimized dynamic ring buffers on macOS.

### 2. TLS/SSL Termination
**The Compromise**: The proxy operates entirely on raw TCP bytes (Layer 4). Terminating encrypted HTTPS/TLS traffic would mandate integrating a massive third-party cryptography library (like OpenSSL or BoringSSL). 
**Future Improvement**: Introduce optional TLS termination at the edge, allowing the gateway to accept encrypted traffic, decrypt it, and pass it to backend servers securely.

### 3. Advanced L7 (HTTP) Routing
**The Compromise**: We kept the scope strictly to Layer 4 to avoid building a complex HTTP parser in C from scratch. 
**Future Improvement**: Add Layer 7 capabilities to peek into the first few bytes of a connection and route traffic based on HTTP Host headers or URL paths.

### 4. Dynamic API Configuration
**The Compromise**: We implemented `SIGHUP` file-based hot reloading, which requires a human or script to edit `gateway.conf`.
**Future Improvement**: Implement a REST API listener on the admin port to dynamically add, remove, or adjust the weight of backend servers in memory, making it ideal for integration with Kubernetes or Docker Swarm auto-scalers.
