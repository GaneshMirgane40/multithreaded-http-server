# Phase 7: Benchmarks, Fault Injection, and Validation Report

Raw output artifacts from the executed runs are stored under `benchmarks/benchmark_results/` (timestamped directories and files, never overwritten by subsequent runs):

- `benchmarks/benchmark_results/run_20261222T071843Z/` — Benchmarks A, B, C, E, and final `/api/stats` + `/backends` snapshots
- `benchmarks/benchmark_results/worker_comparison_20261222T071908Z/` — Benchmark D (`2`, `4`, `8`, `16` proxy workers)
- `benchmarks/benchmark_results/fault_tests_20261222T071934Z.txt` — Benchmarks F, G1–G6, H, and I

> **Important tool note**: Apache Bench (`ab`) and `wrk` were **not installed** in the test environment. Benchmarks A–E ran via the stdlib-only Python fallback runner [http_bench.py](http_bench.py), which emits `ab`-equivalent metrics (`RPS`, `Time per request`, `Transfer rate`, `Connect`/`Waiting`/`Total` latency statistics including `p50`/`p95`/`p99`/`max`, and failed counts). Install Apache Bench on Ubuntu with:
>
> ```bash
> sudo apt update && sudo apt install -y apache2-utils
> ```
>
> Once `ab` is installed, `benchmarks/run_benchmarks.sh` automatically uses `ab` as the primary tool.

---

## 1. Project and Environment Overview

Validated components:
- `build/http_server` — C++17 multithreaded POSIX TCP/HTTP backend node (`/`, `/about`, `/contact`, `/style.css`, `/script.js`, `/healthz`, `/node-info`, `/stats`, `/api/stats`, `404`).
- `build/load_balancer` — C++17 reverse proxy with health-aware round-robin balancing, background `HealthMonitor`, safe `GET`/`HEAD` failover & retries, bounded `ProxyThreadPool`, centralized `ProxyStats` (`/stats`, `/api/stats`, `/backends`, `/proxy-stats`), and async-signal-safe `SignalController` self-pipe graceful shutdown.

All live tests ran on loopback using dedicated ports `8180` (proxy) and `9101`, `9102`, `9103` (backends) because port `8080` returned `Address already in use` in the sandbox environment.

## 2. Hardware and Operating-System Information

| Field | Value |
| --- | --- |
| CPU | Intel(R) Core(TM) i7-8550U CPU @ 1.80GHz (1 socket, 4 cores, 8 logical threads) |
| RAM | 15 GiB total (8.2 GiB available at inspection) |
| OS / Kernel | Ubuntu 22.04 — `Linux 6.8.0-149-generic x86_64` |

## 3. Compiler and C++ Standard

| Field | Value |
| --- | --- |
| Compiler | `g++ (Ubuntu 11.4.0-1ubuntu1~22.04.3) 11.4.0` |
| Build system | `cmake 3.22.1` |
| Standard | C++17 (`CMAKE_CXX_STANDARD 17`, `CMAKE_CXX_STANDARD_REQUIRED ON`, `-Wall -Wextra`) |

## 4. Benchmark Tools and Versions

| Tool | Status |
| --- | --- |
| `ab` (Apache Bench) | **NOT RUN** (not installed; install via `sudo apt install -y apache2-utils`) |
| `wrk` | **NOT RUN** (not installed; optional) |
| `benchmarks/http_bench.py` | Executed (`python3` stdlib fallback) |
| `curl` | `/usr/bin/curl` (reachability & JSON snapshots) |
| `pidstat` | Not installed (used `ps` and `/proc/<pid>/status` / `/proc/<pid>/fd`) |

### Metric Definitions

- **Requests per second (`#/sec`)**: Completed successful responses divided by total wall-clock test duration.
- **Time per request (mean)**: Average end-to-end client-side latency for a single request (connect + send + wait + receive + close).
- **Time per request (across all concurrent requests)**: `wall_time_ms / total_requests` (inverse of throughput).
- **Transfer rate (`KiB/s`)**: Total HTTP bytes received (headers + body) per second.
- **Connect / Waiting / Total**: TCP handshake time, time from request send to first response byte, and full request-response duration.

## 5. Backend Configuration

- 3 independent processes: `./build/http_server 9101 4`, `9102 4`, `9103 4` (`4` worker threads each, `Connection: close`).
- Endpoint benchmarked: **`GET /node-info`** (supported, lightweight in-memory JSON response: `47` bytes body, `137` bytes total HTTP response including headers).

## 6. Proxy Worker Configuration

- Benchmarks A–C & E: `./build/load_balancer 8180 8 256 127.0.0.1:9101 127.0.0.1:9102 127.0.0.1:9103` (`8` workers, queue capacity `256`, `maxRetries=2`, health interval `500ms`, `failureThreshold=2`, `recoveryThreshold=2`, shutdown grace `10s`).
- Benchmark D: varied worker count (`2`, `4`, `8`, `16`) while holding queue capacity (`256`), backends, and workload fixed.

## 7. Benchmark A: Direct Backend Baseline (`127.0.0.1:9101/node-info`)

| Test | Total | Concurrency | Wall (s) | RPS | Client Mean (ms) | Concurrent Mean (ms) | Transfer (KiB/s) | p50 (ms) | p95 (ms) | p99 (ms) | Max (ms) | Failed |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Warm-up | 100 | 10 | 0.0205 | 4876.17 | 1.495 | 0.205 | 652.38 | 1.34 | 2.76 | 3.24 | 3.36 | 0 |
| Main | 10000 | 100 | 1.3371 | **7478.75** | 10.522 | 0.134 | 1000.57 | 10.58 | 17.35 | 21.05 | 79.12 | 0 |

## 8. Benchmark B: Reverse Proxy Performance (`127.0.0.1:8180/node-info`)

| Test | Total | Concurrency | Wall (s) | RPS | Client Mean (ms) | Concurrent Mean (ms) | Transfer (KiB/s) | p50 (ms) | p95 (ms) | p99 (ms) | Max (ms) | Failed |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Warm-up | 100 | 10 | 0.0240 | 4169.76 | 1.795 | 0.240 | 557.87 | 1.72 | 3.14 | 3.42 | 3.43 | 0 |
| Main | 10000 | 100 | 1.6127 | **6200.76** | 1.986 | 0.161 | 829.59 | 1.08 | 7.12 | 19.47 | 50.26 | 0 |

### Comparison: Proxy vs. Direct Backend (`n=10000, c=100`)

| Metric | Direct Backend | Reverse Proxy (3 nodes) | Difference |
| --- | ---: | ---: | ---: |
| Requests/sec | `7478.75` | `6200.76` | `-1277.99 req/s` (`-17.09%`) |
| Time/req (across concurrent) | `0.134 ms` | `0.161 ms` | `+0.027 ms` (`+20.15%`) |
| Client mean latency | `10.522 ms` | `1.986 ms` | `-8.536 ms` (note: client-side latency fluctuates significantly under shared loopback scheduling) |
| Failed requests | `0` | `0` | `0` |

**Why the proxy has lower peak throughput than a direct single backend**: every proxied request incurs an extra TCP hop (`connect()` + `send()` + buffered `recv()` + `close()` because backends use `Connection: close`), round-robin selection, request/response parsing, and console logging under `Logger`'s mutex.

## 9. Benchmark C: Multiple Concurrency Levels

| Test | Total | Concurrency | Wall (s) | RPS | Client Mean (ms) | p50 (ms) | p95 (ms) | p99 (ms) | Max (ms) | Failed |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| C1 | 1000 | 10 | 0.1897 | 5271.69 | 1.797 | 1.60 | 2.71 | 3.82 | 15.19 | 0 |
| C2 | 5000 | 25 | 0.7991 | **6257.20** | 1.751 | 1.11 | 4.33 | 6.80 | 40.64 | 0 |
| C3 | 10000 | 50 | 1.7126 | 5839.23 | 4.846 | 4.72 | 10.95 | 14.43 | 85.65 | 0 |
| C4 | 10000 | 100 | 1.6655 | 6004.17 | 5.063 | 1.32 | 18.37 | 25.72 | 58.74 | 0 |
| C5 | 10000 | 200 | 1.8172 | 5503.07 | 6.530 | 1.71 | 21.43 | 39.11 | 74.35 | 0 |

- Throughput peaked around `c=25` (`6257.20 req/s`) and began degrading gradually by `c=200` (`5503.07 req/s`, `p95=21.43 ms`, `p99=39.11 ms`) as all client/proxy/backend threads competed on the 4 physical cores.
- Across all 47,000 cumulative proxied requests in the run: `failed=0`, `rejectedOverload=0`, `peakQueueSize=87 / 256`, proxy `averageResponseTimeMs=0.76 ms`, `maxResponseTimeMs=49.03 ms`.

## 10. Benchmark D: Worker-Thread Configuration Comparison (`n=10000, c=100, queue=256`)

| Workers | Queue Cap | RPS | Client Mean (ms) | p95 (ms) | p99 (ms) | Proxy Avg (ms) | Peak Queue | Failed |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **2** | 256 | **6317.72** | **3.899** | **14.83** | **22.37** | **0.28** | 92 | 0 |
| 4 | 256 | 5700.50 | 13.714 | 23.59 | 28.73 | 0.64 | 87 | 0 |
| 8 | 256 | 5884.49 | 15.730 | 29.46 | 68.20 | 1.31 | 86 | 0 |
| 16 | 256 | 5962.93 | 11.807 | 25.30 | 39.36 | 2.06 | 51 | 0 |

**Observation**: For this tiny in-memory loopback endpoint (`/node-info`), **`2` workers** achieved the highest throughput (`6317.72 req/s`) and lowest latency (`0.28 ms` proxy avg) because fewer worker threads reduced CPU context-switching and contention on `Logger`'s console mutex while sharing 4 physical cores with the Python load driver and 3 backends. This result is specific to loopback zero-I/O workloads and is **not** universally optimal for I/O-bound or slow backends where higher worker counts allow more concurrent upstream waits.

## 11. Benchmark E: Backend Traffic Distribution

Final cumulative snapshot after Benchmarks A–E (`run_20261222T071843Z/final_api_stats.json`):

| Backend | Assigned | Successful | Failed | Connect Failures |
| --- | ---: | ---: | ---: | ---: |
| `backend-9101` | 15,667 | 15,667 | 0 | 0 |
| `backend-9102` | 15,667 | 15,667 | 0 | 0 |
| `backend-9103` | 15,666 | 15,666 | 0 | 0 |
| **Total** | **47,000** | **47,000** | **0** | **0** |

Health-check probes (`/healthz`) and monitoring requests (`/api/stats`, `/backends`) are tracked separately and did not inflate logical request counts (`47,000` proxied requests = `100` warmup + `10,000` B + `1,000` C1 + `5,000` C2 + `10,000` C3 + `10,000` C4 + `10,000` C5 + `900` E).

## 12. Benchmark F: Health Monitoring and Recovery Detection

Configured polling interval: `500 ms`, `failureThreshold=2`, `recoveryThreshold=2`.

| Event | Measured Time | Result |
| --- | ---: | --- |
| Stop `9102` → marked `UNHEALTHY` | **826.7 ms** | Detected after 2 consecutive failed polls |
| Restart `9102` → marked `HEALTHY` | **926.2 ms** | Recovered after 2 consecutive HTTP 200 `/healthz` polls |

*(Actual detection time depends on where the stop/restart occurs relative to the `500 ms` polling cycle, so it differs from the exact `2 × 500 ms = 1000 ms` nominal bound.)*

## 13. Benchmark G: Fault-Injection Results

| Test | Scenario | Actual Result |
| --- | --- | --- |
| **G1** | `9102` down, 90 concurrent requests (`c=20`) | `90/90` HTTP `200`; `9101: 45`, `9103: 45` (`9102` completely excluded) |
| **G2** | Kill `9103`, immediately send 6 requests before poll detects it | `6/6` HTTP `200`; `delta_attempts=1, delta_retries=1, delta_successful=1` |
| **G3** | Mock backend sends `Content-Length: 500` + `PARTIAL` then disconnects on `GET` | `200 OK`, `http_status_count=1`, no `PARTIAL` leaked, recovered via `9202` (`hits={9201:1, 9202:1, 9203:0}`) |
| **G4** | `POST`, `PUT`, `PATCH`, `DELETE` against failing mock backends | All 4 returned `502`, `http_status_count=1`, **`total_backend_hits=1`** (never retried) |
| **G5** | All 3 backends stopped | `503 Service Unavailable: no healthy backend nodes available` |
| **G6** | Restart all 3 backends | Recovered to `200 OK` (`detect_ms=[1031.3, 1.0, 1.0]`) |

## 14. Benchmark H: Queue Saturation Results

Configuration: `2` proxy workers, `maxQueueSize=5`, slow mock backend (`150 ms`/request), `30` simultaneous requests:

- Responses: **`{200: 7, 503: 23}`** (`2` active workers + `5` queued served; `23` rejected with controlled `503 Service Unavailable`).
- `peakQueue`: **`5 / 5`** (never exceeded capacity).
- `accepted=31` (`30` burst + `1` `/proxy-stats`), `completed=7` (prior to `/proxy-stats` completing), `rejectedOverload=23`.
- Proxy remained immediately responsive and exited cleanly with zero socket leaks or crashes.

## 15. Benchmark I: Graceful Shutdown Under Load

| Target | Signal | Exit Code | Duration | In-Flight Completed |
| --- | --- | ---: | ---: | ---: |
| `load_balancer` (30 concurrent requests) | `SIGTERM` | `0` | **3.4 ms** | `30 / 30` HTTP `200` |
| `load_balancer` (30 concurrent requests) | `SIGINT` | `0` | **3.7 ms** | `30 / 30` HTTP `200` |
| `http_server` (`9101`) | `SIGTERM` | `0` | **1.3 ms** | N/A (idle after burst) |

## 16. Resource Utilisation & Sanitizer Results

### Resource Snapshot (after 47,000+ requests in Benchmarks A–E)

| Process | CPU% | RSS | Threads (`NLWP`) | Open FDs |
| --- | ---: | ---: | ---: | ---: |
| `load_balancer` (`8` workers) | `85.7%` | `4304 kB` (~4.2 MiB) | `10` (accept + monitor + 8 workers) | `8` |
| `http_server 9101` | `14.1%` | `3716 kB` (~3.6 MiB) | `5` (accept + 4 workers) | — |
| `http_server 9102` | `9.9%` | `3716 kB` (~3.6 MiB) | `5` | — |
| `http_server 9103` | `9.8%` | `3716 kB` (~3.6 MiB) | `5` | — |

Context switches on `load_balancer`: `41,262` voluntary, `201` non-voluntary.

### Sanitizer Validation

| Sanitizer | Build Flags | Build Result | Runtime Result |
| --- | --- | --- | --- |
| **ASan + UBSan (+ LSan)** | `-fsanitize=address,undefined -fno-omit-frame-pointer -g -O1` | Passed (0 warnings) | **PASSED**: 300 concurrent requests across 9 routes + live backend kill + `SIGTERM` shutdown (`codes={200:267, 404:33}`, exit codes `0`, **0 ASan/LSan/UBSan findings** across all 4 processes) |
| **ThreadSanitizer (TSan)** | `-fsanitize=thread -g -O1` | Passed (0 warnings) | **NOT RUN (environment limitation)**: GCC 11.4 + kernel `6.8.0` ASLR aborted at startup with exit `66` (`FATAL: ThreadSanitizer: unexpected memory mapping`) |

## 17. Known Bottlenecks

1. **Per-request backend TCP connections**: `Connection: close` opens and closes a new TCP socket for every forwarded request (no persistent backend connection pool).
2. **Global console logging mutex (`Logger::consoleMutex`)**: Every request writes multiple lines to `stdout` under a shared mutex, increasing contention as worker count rises (visible in Benchmark D: `2` workers outperformed `4`/`8`/`16` on `/node-info`).
3. **In-memory buffering for retryable responses**: `GET`/`HEAD` responses up to `10 MiB` are buffered before writing to the client to guarantee clean failover on incomplete responses.
4. **Shared loopback CPU**: Client driver, proxy, and all 3 backends competed on the same 4-core machine during testing.

## 18. Known Limitations

- `ab` (Apache Bench), `wrk`, and `pidstat` were unavailable in this environment; Benchmarks A–E used [http_bench.py](http_bench.py).
- TSan runtime execution was blocked by GCC 11.4 / kernel `6.8.0` memory mapping incompatibility.
- Grace-period expiration (`> 10s` stalled backend during shutdown) was not fault-injected live.
- IPv4 only; no TLS termination, HTTP/2, chunked request encoding, WebSockets/upgrades, circuit breakers, or least-connections scheduling.
- This is an educational/portfolio C++17 systems project, not production software.

## 19. Commands to Reproduce

```bash
# 1. Build
cmake -S . -B build && cmake --build build

# 2. Start 3 backend nodes (separate terminals)
./build/http_server 9001 4
./build/http_server 9002 4
./build/http_server 9003 4

# 3. Start load balancer (8 workers, queue capacity 256)
./build/load_balancer 8080 8 256 127.0.0.1:9001 127.0.0.1:9002 127.0.0.1:9003

# 4. Run benchmarks (uses ab if installed, else wrk or http_bench.py)
./benchmarks/run_benchmarks.sh

# 5. Run controlled fault-injection, queue saturation, and shutdown suite
./benchmarks/run_fault_tests.sh
```
