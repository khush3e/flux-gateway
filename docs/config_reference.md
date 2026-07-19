# gateway.conf — Config Reference

The config file uses a simple INI-style format. Lines starting with `#` are comments. Whitespace around `=` is ignored. Unknown keys are silently skipped (for now — probably should warn, future improvement).

There's a global section at the top and then one `[service:name]` block per service.

---

## Global options

These go at the top of the file, before any `[service]` block.

```ini
admin_port      = 8090
max_connections = 1000
drain_timeout   = 30
idle_timeout    = 60
workers         = 0
```

### `admin_port`
The port the gateway listens on for the stats/admin endpoint. Connect with `nc localhost <port>` to get a live text dump of all metrics. If you leave this out, the admin endpoint is disabled.

### `max_connections`
Global cap on total active connections across all services combined. Once this is hit, new clients get rejected immediately. Set to `0` for unlimited.

### `drain_timeout`
When the gateway receives SIGTERM, it stops accepting new connections and waits up to this many seconds for existing ones to finish before force-exiting. Default is 30 seconds. If you set it too low you might cut off in-flight transfers.

### `idle_timeout`
Any connection that hasn't moved any data in this many seconds gets closed. Useful for cleaning up dead connections where the client just disappeared without sending FIN (common with mobile clients, flaky networks, etc.). Set to `0` to disable.

### `workers`
Number of worker processes to fork. Each worker runs its own independent event loop and has its own listener socket (using `SO_REUSEPORT`), so the kernel distributes connections across them without any coordination needed in userspace.

Set to `0` (or leave it out) to auto-detect based on CPU count. That's usually what you want.

---

## Service blocks

Each service gets its own `[service:name]` block. The name is just a label — it shows up in logs and the admin output.

```ini
[service:web]
listen              = 0.0.0.0:8080
strategy            = round_robin
max_conn_rate       = 100
health_interval     = 5
unhealthy_threshold = 3
healthy_threshold   = 2
backend             = 127.0.0.1:9001
backend             = 127.0.0.1:9002
backend             = 127.0.0.1:9003
```

### `listen`
The address and port to bind. Use `0.0.0.0` to accept connections from anywhere, or a specific IP to bind to just that interface. Format is `host:port`.

### `strategy`
How to pick which backend handles each new connection. Options:

- `round_robin` — just rotate through the list. Simple, works fine when all backends are roughly equivalent.
- `least_conn` — pick whichever backend currently has the fewest active connections. Better when requests take variable amounts of time.
- `weighted_rr` — like round robin but some backends get proportionally more traffic. Requires `weight` lines (see below).

Defaults to `round_robin` if you leave it out.

### `backend`
A backend server address in `host:port` format. You can have as many of these as you want. Backends are probed by the health checker and skipped if they're down.

### `weight`
Only used with `weighted_rr`. Put it directly after the `backend` line it applies to:

```ini
backend = 127.0.0.1:9001
weight  = 3
backend = 127.0.0.1:9002
weight  = 1
```

This sends 75% of traffic to 9001 and 25% to 9002. If you forget to add a weight for a backend it defaults to 1.

### `health_interval`
How often (in seconds) the health checker probes each backend with a TCP connect attempt. Lower = faster detection but more overhead. 5 seconds is a reasonable default for most cases.

### `unhealthy_threshold`
How many consecutive failed health checks before a backend gets marked DOWN. Setting this to 1 makes detection faster but also means a single blip takes a backend out of rotation. 3 is a reasonable middle ground.

### `healthy_threshold`
How many consecutive successful health checks before a DOWN backend gets marked UP again. Prevents backends that are just barely coming back from getting immediately flooded.

### `max_conn_rate`
Maximum new connections per second from a single source IP. Uses a token bucket algorithm — bursts above this limit get dropped at the gateway before reaching any backend. Set to `0` to disable rate limiting for this service.

---

## Full example

This is basically what `gateway.conf` looks like in the repo:

```ini
# Traffic Gateway config

admin_port      = 8090
max_connections = 1000
drain_timeout   = 30
idle_timeout    = 60

[service:web]
listen              = 0.0.0.0:8080
strategy            = round_robin
max_conn_rate       = 10
health_interval     = 5
unhealthy_threshold = 3
healthy_threshold   = 2
backend             = 127.0.0.1:9001
backend             = 127.0.0.1:9002
backend             = 127.0.0.1:9003

[service:api]
listen              = 0.0.0.0:8081
strategy            = weighted_rr
health_interval     = 5
unhealthy_threshold = 3
healthy_threshold   = 2
backend             = 127.0.0.1:9004
weight              = 3
backend             = 127.0.0.1:9005
weight              = 1

[service:db]
listen              = 0.0.0.0:5555
strategy            = least_conn
health_interval     = 5
unhealthy_threshold = 3
healthy_threshold   = 2
backend             = 127.0.0.1:5433
backend             = 127.0.0.1:5434
```

---

## Hot reloading

You can edit the config file and reload it without restarting the gateway or dropping any active connections:

```bash
kill -HUP $(pgrep gateway)
```

Changes to backends, weights, strategies, and health check intervals all take effect immediately for new connections. Existing connections aren't touched.

One thing that *doesn't* hot-reload: `listen` ports. You can't change which ports the gateway binds to without a full restart — that would require tearing down and recreating the listener sockets.
