# Demo Guide

This is the setup you need to actually show the gateway working. Open a few terminal windows before you start — trying to juggle this in one terminal is a mess.

---

## Before anything else

```bash
make clean && make
```

You need at least three echo servers running as fake backends:

```bash
./bin/echo_server 9001 &
./bin/echo_server 9002 &
./bin/echo_server 9003 &
```

Then start the gateway:

```bash
./bin/gateway --config gateway.conf
```

The gateway logs everything to stderr so you'll see what's happening in real time.

---

## 1. Basic routing

Connect to the web service (port 8080) and send something:

```bash
nc 127.0.0.1 8080
```

Type anything and hit enter. You'll get it echoed back — that's the echo server on 9001/9002/9003 responding through the gateway.

Watch the gateway terminal. You'll see which backend got picked. Open a second `nc` connection and you'll see it go to a different backend (round robin at work).

---

## 2. Load balancing

To actually see load balancing working, the quickest way is to connect a few clients at once and check which backend each one hit.

Open 3 terminals, each running:
```bash
nc 127.0.0.1 8080
```

Gateway logs will show each connection and the backend selected. With `round_robin` they rotate. Switch the config to `least_conn` (`SIGHUP` to reload — see below) and reconnect — now it picks the one with fewest active connections.

For weighted routing, the api service on port 8081 is already configured with weights in `gateway.conf`. Connect to `:8081` and run a few connections. Backend 9004 has weight=3 so it should get ~75% of the traffic.

---

## 3. Health check + failover

This is one of the better demos.

Start with 3 backends running (9001, 9002, 9003), all connected through `:8080`.

Kill one:
```bash
kill %1   # kills the first background job (echo_server 9001)
```

Wait a few seconds. The gateway is probing backends every 5 seconds by default. Once it hits the `unhealthy_threshold` (3 consecutive fails), you'll see this in the logs:

```
[INFO] backend 127.0.0.1:9001 marked DOWN
```

From this point, all new connections go to 9002 and 9003. You can verify by watching which backend each new `nc` hits.

Now bring 9001 back:
```bash
./bin/echo_server 9001 &
```

After `healthy_threshold` passes (2 consecutive successful probes), it comes back:
```
[INFO] backend 127.0.0.1:9001 marked UP
```

Traffic starts flowing to it again automatically.

---

## 4. Live metrics / admin endpoint

While you have active connections open, in a new terminal:

```bash
nc 127.0.0.1 8090
```

You'll get a plain-text dump of everything happening right now — active connections, bytes in/out per backend, health status. The connection closes automatically after the dump.

Good to show this right after the failover demo — you'll see 9001 listed as DOWN and the active connection count only on 9002 and 9003.

---

## 5. Hot config reload (zero downtime)

This one is good to show without breaking any active connections.

1. Open an `nc` client and leave it connected (don't type anything)
2. Edit `gateway.conf` — change the strategy on `[service:web]` from `round_robin` to `least_conn`, or add a comment, anything
3. Send SIGHUP:

```bash
kill -HUP $(pgrep gateway)
```

The gateway logs show:
```
[INFO] Received SIGHUP, reloading config...
[INFO] Configuration reloaded successfully
```

The nc session you left open is still alive. The config change only affects new connections. That's the whole point.

---

## 6. Rate limiting

`gateway.conf` has `max_conn_rate = 10` on the web service. That's 10 new connections per second from a single IP.

To trigger it, just hammer the port quickly:

```bash
for i in $(seq 1 25); do nc -z 127.0.0.1 8080; done
```

Some of those connections will get dropped. You'll see the rate limit log entries. The backends never see the excess connections — that's the whole point of doing it at the gateway.

---

## 7. Graceful shutdown

Leave a client connected (`nc 127.0.0.1 8080`) and just press Ctrl+C on the gateway terminal. The gateway enters drain mode — it stops accepting new connections but lets the existing nc session stay alive until you disconnect it, then exits cleanly.

You can also do `kill -TERM $(pgrep gateway)` which is the same thing.

---

## 8. Benchmark

This runs a real load test using our custom tool:

```bash
# 4 threads, 250 connections each, 8192 bytes per connection
./bin/benchmark 127.0.0.1 8080 4 250 8192
```

Output shows total throughput (connections/sec, MB/sec) and latency percentiles. Run it before and after changing the number of workers in the config to show how `SO_REUSEPORT` multi-process distribution helps under load.
