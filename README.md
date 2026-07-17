# Phase 1: Layer 4 TCP Proxy

**Traffic Gateway** is a fast, lightweight **Layer 4 TCP Proxy** written in C11 from scratch with **zero third-party libraries**. It uses an asynchronous event loop (`poll()` on macOS / `epoll()` on Linux) and non-blocking circular buffers (`16 KB` per direction) to relay TCP traffic between clients and target backend servers without threads or blocking delays.

---

##  How to Build

Open your terminal in the project directory and run:

```bash
# Build the gateway and echo server binaries
make all
```
*(Executables will be generated inside the `bin/` folder: `bin/gateway` and `bin/echo_server`)*

---

##  How to Run & Test (3-Terminal Demo)

To see the proxy relaying live traffic, open **3 terminal tabs** side-by-side:

### Terminal 1: Start the Backend Echo Server (Port 9000)
Starts a standalone test server that echoes back any data sent to it:
```bash
./bin/echo_server 9000
```

### Terminal 2: Start the Traffic Gateway (Port 8080 ➔ 9000)
Starts the proxy listening on port `8080` and forwarding all traffic to port `9000`:
```bash
./bin/gateway --port 8080 --backend 127.0.0.1:9000
```

### Terminal 3: Send Client Traffic (`nc`)
Connect to the Gateway (`port 8080`) using single quotes around your message or interactive `nc`:

```bash
# Quick pipe test:
echo 'Hello Hackathon Gateway!' | nc localhost 8080

# OR Interactive Chat Mode:
nc localhost 8080
```
** Result:** Every line you type is forwarded instantly through your proxy to port `9000` and echoed straight back to your screen! Press **`Ctrl + C`** anywhere to cleanly shut down the connections with zero memory leaks (`make debug` verified).
