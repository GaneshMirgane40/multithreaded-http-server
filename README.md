# Fault-Tolerant HTTP Load Balancer & Cluster (C++17)

A C++17 multithreaded reverse proxy, fault-tolerant HTTP load balancer, and backend cluster built from scratch using **POSIX sockets**, **TCP/IP**, and **standard C++17 concurrency primitives** — with zero external networking libraries.

> **Status**: Completed Phases 0–7 (educational/systems engineering project; **not** intended for production deployment).

---

## Architecture

```mermaid
flowchart LR
    Client["Clients / Browsers"] -->|HTTP/1.1| LB["load_balancer (port 8080)"]
    subgraph Proxy["Reverse Proxy Core"]
        Accept["poll() Accept Loop + Self-Pipe Signals"] --> Pool["Bounded ProxyThreadPool\n(workers + maxQueue, 503 backpressure)"]
        Pool --> Local["Local Monitoring\n/stats · /api/stats · /backends · /proxy-stats"]
        Pool --> RR["Health-Aware Round-Robin\n+ Safe GET/HEAD Failover"]
        HM["HealthMonitor Thread\n(/healthz every 500ms)"] -.->|updates status| Nodes["Shared BackendNode Registry\n+ ProxyStats"]
        RR -.->|reads status & records metrics| Nodes
    end
    LB --> Accept
    RR -->|TCP/HTTP| B1["http_server #1\n127.0.0.1:9001"]
    RR -->|TCP/HTTP| B2["http_server #2\n127.0.0.1:9002"]
    RR -->|TCP/HTTP| B3["http_server #3\n127.0.0.1:9003"]
```

---

## Features (Phases 0–7)

- **Independent Backend Nodes (`http_server`, Phase 0)**: Configurable listening port and worker threads, static file serving (HTML, CSS, JS) with MIME detection, `/healthz`, `/node-info`, `/stats`, `/api/stats`, custom `404`, and thread-safe logging.
- **HTTP/1.1 Reverse Proxy (`load_balancer`, Phase 1)**: POSIX socket forwarding with partial read/write loops, non-blocking `connect()` timeouts (`3s`), I/O timeouts (`5s`), `Content-Length` request body forwarding, header/body size limits (`64 KiB` / `10 MiB`), and explicit `501` rejection for unsupported `Transfer-Encoding` / upgrades.
- **Round-Robin Load Balancing (Phase 2)**: Thread-safe round-robin selection across multiple IPv4 backends with `selectionMutex` released before any network I/O and per-backend counters.
- **Background Health Monitoring (Phase 3)**: Single dedicated `HealthMonitor` thread polling `/healthz` every `500ms` with configurable `failureThreshold` (`2`) and `recoveryThreshold` (`2`), excluding `UNHEALTHY` nodes and returning `503 Service Unavailable` when no healthy backend exists.
- **Automatic Failover & Retry Safety (Phase 4)**: Immediate unhealthy marking on live request failure, bounded retries (`DEFAULT_MAX_RETRIES = 2`, each backend attempted at most once), response buffering (up to `10 MiB`) for clean mid-response failover, and strict retry restriction to safe/idempotent **`GET` and `HEAD` only** (`POST`/`PUT`/`PATCH`/`DELETE` are never replayed).
- **Dedicated Bounded `ProxyThreadPool` (Phase 5)**: Fixed reusable worker threads, bounded task queue, non-blocking overload rejection (`503 Service Unavailable` with `Retry-After: 1`), and `std::shared_ptr<SocketFd>` RAII socket ownership across every path.
- **Cluster Observability & Graceful Shutdown (Phase 6)**: Centralized thread-safe `ProxyStats`, auto-refreshing HTML dashboard (`GET /stats`), structured JSON metrics (`GET /api/stats`), detailed health registry (`GET /backends`), concurrency metrics (`GET /proxy-stats`), `10s` drain grace period, and shared async-signal-safe `SignalController` self-pipe (`SIGINT`/`SIGTERM`) used by both executables.
- **Benchmarking, Fault Injection & Validation (Phase 7)**: Reproducible scripts under [benchmarks/](benchmarks/) and full report in [benchmarks/README.md](benchmarks/README.md).

---

## Project Structure

```text
.
├── CMakeLists.txt
├── README.md
├── benchmarks/
│   ├── README.md                 # Full Phase 7 benchmark & validation report
│   ├── http_bench.py             # Stdlib Python fallback when ab/wrk unavailable
│   ├── run_benchmarks.sh         # Benchmarks A–C & E runner
│   ├── run_fault_tests.sh        # Fault-injection, saturation & shutdown suite
│   └── benchmark_results/        # Saved raw timestamped outputs
├── config/
│   └── server.config
├── include/
│   ├── backend_node.h
│   ├── config.h
│   ├── file_handler.h
│   ├── health_monitor.h
│   ├── http_request.h
│   ├── logger.h
│   ├── mime_types.h
│   ├── proxy_stats.h
│   ├── proxy_thread_pool.h
│   ├── reverse_proxy.h
│   ├── router.h
│   ├── server.h
│   ├── server_stats.h
│   ├── signal_utils.h
│   ├── socket_fd.h
│   └── thread_pool.h
├── public/                       # Static HTML/CSS/JS assets for http_server
└── src/
    ├── config.cpp
    ├── file_handler.cpp
    ├── health_monitor.cpp
    ├── http_request.cpp
    ├── load_balancer_main.cpp
    ├── logger.cpp
    ├── main.cpp
    ├── mime_types.cpp
    ├── proxy_stats.cpp
    ├── proxy_thread_pool.cpp
    ├── reverse_proxy.cpp
    ├── router.cpp
    ├── server.cpp
    ├── server_stats.cpp
    └── thread_pool.cpp
```

---

## Build

Requirements: Linux/Ubuntu, C++17 compiler (`g++` or `clang++`), CMake `>= 3.10`.

```bash
cmake -S . -B build && cmake --build build
```

This builds two independent executables in `build/`:
- `build/http_server` — backend HTTP node
- `build/load_balancer` — fault-tolerant reverse proxy & load balancer

---

## Run the Cluster

Open four terminals from the project root:

```bash
# Terminals 1–3: Start three backend nodes
./build/http_server 9001 4
./build/http_server 9002 4
./build/http_server 9003 4

# Terminal 4: Start load balancer (port, workers, max_queue, backends...)
./build/load_balancer 8080 8 256 127.0.0.1:9001 127.0.0.1:9002 127.0.0.1:9003
```

Backwards-compatible `load_balancer` forms are also supported:
- `./build/load_balancer 8080 127.0.0.1:9001 127.0.0.1:9002 127.0.0.1:9003` (defaults: `8` workers, `256` queue)
- `./build/load_balancer 8080 127.0.0.1 9001` (Phase 1 single-backend format)
- `./build/load_balancer` (defaults: `8080 8 256 127.0.0.1:9001`)

---

## Monitoring & Endpoints

### Proxy (`load_balancer`) — handled locally, never forwarded
| Endpoint | Method | Description |
| --- | --- | --- |
| `/stats` | `GET`, `HEAD` | Responsive HTML cluster observability dashboard (2s auto-refresh) |
| `/api/stats` | `GET`, `HEAD` | Consolidated JSON metrics (requests, cluster, proxy, failover, performance, backends) |
| `/backends` | `GET`, `HEAD` | Detailed backend health registry and failover counters |
| `/proxy-stats` | `GET`, `HEAD` | Worker pool, queue depth/peak, accepted/completed/rejected counts |

### Backend (`http_server`)
| Endpoint | Description |
| --- | --- |
| `/`, `/about`, `/contact`, `/style.css`, `/script.js` | Static web assets |
| `/healthz` | Lightweight JSON health check (no file/log disk I/O) |
| `/node-info` | Lightweight JSON node identifier (`node`, `port`, `threads`) |
| `/stats`, `/api/stats` | Per-node statistics (HTML and JSON) when queried directly |

---

## Complete Step-by-Step Testing Guide

Run every command from the project root (`~/"CPP PROJECT 1"` — **not** inside `build/`).

### 1. Build Both Executables

```bash
cmake -S . -B build && cmake --build build
```

### 2. Start the 3-Node Cluster (4 terminals)

```bash
# Terminal 1
./build/http_server 9001 4

# Terminal 2
./build/http_server 9002 4

# Terminal 3
./build/http_server 9003 4

# Terminal 4 (load balancer: port 8080, 8 workers, queue capacity 256)
./build/load_balancer 8080 8 256 127.0.0.1:9001 127.0.0.1:9002 127.0.0.1:9003
```

*(If port `8080` is already in use, replace `8080` with another free port such as `8180`.)*

### 3. Verify Round-Robin, Routes & Monitoring Endpoints (Terminal 5)

```bash
# Verify round-robin rotation across 9001, 9002, 9003
for i in $(seq 1 15); do curl -s http://localhost:8080/node-info; echo; done

# Proxy-local monitoring endpoints
curl -i http://localhost:8080/api/stats
curl -i http://localhost:8080/backends
curl -i http://localhost:8080/proxy-stats

# Forwarded backend routes
curl -i http://localhost:8080/
curl -i http://localhost:8080/about
curl -i http://localhost:8080/contact
curl -i http://localhost:8080/healthz
curl -i http://localhost:8080/does-not-exist
```

Open the live HTML dashboard in a browser: `http://localhost:8080/stats` (auto-refreshes every 2s).

### 4. Manual Failover & Recovery Test

```bash
# 1. Stop backend 9002 with Ctrl+C in Terminal 2
# 2. Immediately send traffic and inspect health status
for i in $(seq 1 6); do curl -s http://localhost:8080/node-info; echo; done
curl -s http://localhost:8080/backends

# 3. Restart backend 9002 in Terminal 2
./build/http_server 9002 4

# 4. Wait ~1-2s and verify backend-9002 returns to HEALTHY
curl -s http://localhost:8080/backends
```

### 5. Run Performance Benchmarks (Benchmarks A–C & E)

Optional — install Apache Bench (`ab`) on Ubuntu (if absent, `run_benchmarks.sh` automatically falls back to `benchmarks/http_bench.py`):

```bash
sudo apt update && sudo apt install -y apache2-utils
```

Run the full suite against your running cluster:

```bash
./benchmarks/run_benchmarks.sh
```

Or specify custom ports/endpoints:

```bash
PROXY_URL=http://127.0.0.1:8180 BACKEND_URL=http://127.0.0.1:9001 ENDPOINT=/node-info ./benchmarks/run_benchmarks.sh
```

Or run single Apache Bench commands directly:

```bash
ab -n 100 -c 10 http://127.0.0.1:9001/node-info      # warmup backend
ab -n 10000 -c 100 http://127.0.0.1:9001/node-info   # direct backend baseline
ab -n 100 -c 10 http://127.0.0.1:8080/node-info      # warmup proxy
ab -n 10000 -c 100 http://127.0.0.1:8080/node-info   # through load balancer
```

### 6. Run Fault-Injection, Queue Saturation & Shutdown Suite (Tests F, G1–G6, H, I)

Self-contained (uses isolated ports `8180`/`9101–9103`, `8280`/`9201–9203`, `8380`/`9301` and never kills unrelated processes):

```bash
./benchmarks/run_fault_tests.sh
```

Raw outputs are saved without overwriting under `benchmarks/benchmark_results/`.

### 7. Test Graceful Shutdown

Press `Ctrl+C` (`SIGINT`) — or run `kill -TERM <pid>` — in Terminal 4 (`load_balancer`), then in Terminals 1–3 (`http_server`). Confirm logs show:
- Shutdown signal received (`SIGINT`/`SIGTERM`)
- Accept loop stopped
- `HealthMonitor` stopped
- Worker-pool draining completed within grace period
- Final backend/failover/concurrency summaries and clean exit (`0`)

### 8. Optional: Build with ASan + UBSan

```bash
cmake -S . -B /tmp/asan_build \
  -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer -g -O1" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined"
cmake --build /tmp/asan_build

# Run the same commands using /tmp/asan_build/http_server and /tmp/asan_build/load_balancer
# Clean up afterwards:
rm -rf /tmp/asan_build
```

### Verified Highlights (Intel i7-8550U, Ubuntu 22.04, `g++ 11.4.0`, loopback, `http_bench.py`)

See [benchmarks/README.md](benchmarks/README.md) for full tables, raw logs, and methodology.

| Test | Measured Result |
| --- | --- |
| Direct backend (`n=10000, c=100`) | `7478.75 req/s`, `0` failed |
| Reverse proxy (`8` workers, `queue=256`, `n=10000, c=100`) | `6200.76 req/s` (`-17.09%` vs direct), `0` failed |
| Traffic distribution (47,000 cumulative requests) | `15,667` / `15,667` / `15,666` (`0` failed) |
| Failure detection (`9102` stopped, poll `500ms`, threshold `2`) | `826.7 ms` |
| Recovery detection (`9102` restarted, threshold `2`) | `926.2 ms` |
| Queue saturation (`2` workers, `queue=5`, `30` concurrent) | `7` HTTP `200`, `23` HTTP `503`, `peakQueue=5/5` |
| Graceful shutdown under 30 concurrent requests | `SIGTERM`: `3.4 ms` (`30/30`), `SIGINT`: `3.7 ms` (`30/30`), exit `0` |
| ASan + UBSan (+ LSan) validation (300 concurrent + failover) | `0` findings across all 4 processes |

---

## Docker & Docker Compose Deployment (Phase 8)

### Prerequisites
- Docker Engine `>= 20.10` and Docker Compose plugin (`docker compose`)

### Container Architecture
- **`lb-proxy` (`load-balancer`)**: Multi-stage `ubuntu:22.04` image (`125 MB`, non-root `appuser`, minimal runtime: `libstdc++6` + `curl`). Publishes port **`8080`** to the host and reaches backends over the internal `lb_cluster_net` bridge network using Docker service names (`backend-1:9001`, `backend-2:9002`, `backend-3:9003`).
- **`lb-backend-1/2/3` (`backend-1`, `backend-2`, `backend-3`)**: Multi-stage `ubuntu:22.04` images (`124 MB`, non-root `appuser`). Internal ports `9001`, `9002`, `9003` are **not** published to the host. Each mounts `./config/server.config` read-only and stores logs in a named persistent volume (`backend-1-logs`, `backend-2-logs`, `backend-3-logs`).
- **`restart: "no"`** on all services so crashes are not masked during testing.
- **Health checks**: Docker `HEALTHCHECK` probes `/healthz` (backends) and `/proxy-stats` (proxy), while the proxy's own `HealthMonitor` continues performing fast (`500 ms`) application-level failure detection and recovery independently.
- **Graceful shutdown**: Both executables run as PID 1 (exec-form `ENTRYPOINT`) so `SIGTERM`/`SIGINT` trigger `SignalController` directly (`stop_grace_period: 15s` on proxy, `10s` on backends).

### Environment Variables (`load_balancer` & `http_server`)
- **`load_balancer`**: `LB_PORT`, `LB_WORKERS`, `LB_MAX_QUEUE`, `LB_BACKENDS` (comma-separated `host:port`), `LB_MAX_RETRIES`, `LB_SHUTDOWN_GRACE_SEC`, `LB_HEALTH_INTERVAL_MS`, `LB_HEALTH_TIMEOUT_MS`, `LB_FAILURE_THRESHOLD`, `LB_RECOVERY_THRESHOLD`.
- **`http_server`**: `PORT`, `THREADS`, `CONFIG_PATH`, `LOG_FILE` (CLI arguments take precedence over env vars and `config/server.config`).

### Build and Start

```bash
# Build images from scratch
docker compose build --no-cache

# Start the entire cluster and wait for all health checks
docker compose up -d --wait

# Check container status and health
docker compose ps
```

### Inspect Logs, Health & Dashboard

```bash
# Follow all container logs (or a single service)
docker compose logs -f
docker compose logs -f load-balancer
docker compose logs -f backend-1

# Check backend health registry & cluster metrics
curl -s http://localhost:8080/backends
curl -s http://localhost:8080/api/stats
curl -s http://localhost:8080/proxy-stats

# Round-robin verification
for i in $(seq 1 12); do curl -s http://localhost:8080/node-info; echo; done

# Open live HTML dashboard in browser
# http://localhost:8080/stats
```

### Stop & Rebuild After Source Changes

```bash
# Stop gracefully (preserves named log volumes)
docker compose stop

# Stop and remove containers + bridge network
docker compose down

# Rebuild and restart after editing C++ source files
docker compose up -d --build --wait
```

To use a different host port if `8080` is busy:
```bash
LB_HOST_PORT=8180 docker compose up -d --wait
```

---

## Known Limitations

- **Apache Bench (`ab`) / `wrk`**: Not installed in the test environment; measured numbers used [benchmarks/http_bench.py](benchmarks/http_bench.py).
- **TSan runtime**: Built cleanly with `-fsanitize=thread`, but GCC 11.4 + kernel `6.8.0` ASLR exited with `unexpected memory mapping`.
- **Protocol & pooling**: IPv4 only, EOF-based response framing (`Connection: close`, no persistent backend connection pooling), no TLS/HTTPS, no HTTP/2, no chunked request bodies or protocol upgrades.
- **Bottlenecks**: Per-request TCP connect overhead and global console-logging mutex contention on high-rate tiny loopback requests.
- **Not production-ready**: Built for learning and systems-engineering demonstration.

---

## Author

**Ganesh Rajabhau Mirgane** — B.Tech Information Technology, Walchand College of Engineering, Sangli
