#!/usr/bin/env python3
"""
Lightweight stdlib-only HTTP/1.1 load generator used as a fallback when
Apache Bench (ab) or wrk is not installed.

Reports metrics analogous to ab:
  - Complete / failed requests and HTTP status counts
  - Wall time, requests/sec, time per request (mean & across concurrent)
  - Transfer rate (KiB/s)
  - Connect / Waiting / Total latency statistics (min, mean, p50, p95, p99, max)
"""

import argparse
import concurrent.futures
import math
import socket
import sys
import time
from urllib.parse import urlparse


def percentile(sorted_vals, pct):
    if not sorted_vals:
        return 0.0
    k = (len(sorted_vals) - 1) * (pct / 100.0)
    f = math.floor(k)
    c = math.ceil(k)
    if f == c:
        return sorted_vals[int(k)]
    return sorted_vals[f] * (c - k) + sorted_vals[c] * (k - f)


def summarize(vals):
    if not vals:
        return {"min": 0.0, "mean": 0.0, "p50": 0.0, "p95": 0.0, "p99": 0.0, "max": 0.0}
    s = sorted(vals)
    return {
        "min": s[0],
        "mean": sum(s) / len(s),
        "p50": percentile(s, 50),
        "p95": percentile(s, 95),
        "p99": percentile(s, 99),
        "max": s[-1],
    }


def single_request(host, port, path, timeout):
    t_start = time.perf_counter()
    try:
        sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        sock.settimeout(timeout)
        sock.connect((host, port))
        t_conn = time.perf_counter()

        req = (
            f"GET {path} HTTP/1.1\r\n"
            f"Host: {host}:{port}\r\n"
            f"Connection: close\r\n\r\n"
        ).encode("ascii")
        sock.sendall(req)

        first_chunk = sock.recv(4096)
        t_first = time.perf_counter()
        if not first_chunk:
            sock.close()
            return False, 0, 0, 0.0, 0.0, 0.0, "empty_response"

        chunks = [first_chunk]
        total_bytes = len(first_chunk)
        while True:
            ch = sock.recv(4096)
            if not ch:
                break
            chunks.append(ch)
            total_bytes += len(ch)
        sock.close()
        t_end = time.perf_counter()

        raw = b"".join(chunks)
        first_line = raw.split(b"\r\n", 1)[0].decode("latin1", errors="replace")
        parts = first_line.split()
        code = int(parts[1]) if len(parts) >= 2 and parts[1].isdigit() else 0

        conn_ms = (t_conn - t_start) * 1000.0
        wait_ms = (t_first - t_conn) * 1000.0
        total_ms = (t_end - t_start) * 1000.0
        ok = (200 <= code < 400)
        return ok, code, total_bytes, conn_ms, wait_ms, total_ms, ("" if ok else f"http_{code}")
    except Exception as exc:
        t_end = time.perf_counter()
        return False, 0, 0, 0.0, 0.0, (t_end - t_start) * 1000.0, type(exc).__name__


def main():
    parser = argparse.ArgumentParser(description="Stdlib HTTP/1.1 benchmark runner")
    parser.add_argument("-n", "--requests", type=int, required=True, help="Total requests")
    parser.add_argument("-c", "--concurrency", type=int, required=True, help="Concurrent workers")
    parser.add_argument("--timeout", type=float, default=5.0, help="Per-socket timeout seconds")
    parser.add_argument("url", help="Target URL (http://host:port/path)")
    args = parser.parse_args()

    parsed = urlparse(args.url)
    host = parsed.hostname or "127.0.0.1"
    port = parsed.port or 80
    path = parsed.path or "/"
    if parsed.query:
        path = f"{path}?{parsed.query}"

    t0 = time.perf_counter()
    complete = 0
    failed = 0
    total_bytes = 0
    status_counts = {}
    error_counts = {}
    conn_times = []
    wait_times = []
    total_times = []

    with concurrent.futures.ThreadPoolExecutor(max_workers=args.concurrency) as ex:
        futs = [ex.submit(single_request, host, port, path, args.timeout) for _ in range(args.requests)]
        for fut in concurrent.futures.as_completed(futs):
            ok, code, nbytes, conn_ms, wait_ms, total_ms, err = fut.result()
            if code:
                status_counts[code] = status_counts.get(code, 0) + 1
            if ok:
                complete += 1
                total_bytes += nbytes
                conn_times.append(conn_ms)
                wait_times.append(wait_ms)
                total_times.append(total_ms)
            else:
                failed += 1
                error_counts[err] = error_counts.get(err, 0) + 1

    wall = time.perf_counter() - t0
    rps = (complete / wall) if wall > 0 else 0.0
    time_per_req_all = ((wall * 1000.0) / args.requests) if args.requests > 0 else 0.0
    transfer_kbps = ((total_bytes / 1024.0) / wall) if wall > 0 else 0.0

    c_stat = summarize(conn_times)
    w_stat = summarize(wait_times)
    t_stat = summarize(total_times)

    print(f"Benchmarking {host}:{port}{path} (python-http-bench fallback)")
    print(f"Concurrency Level:      {args.concurrency}")
    print(f"Time taken for tests:   {wall:.4f} seconds")
    print(f"Complete requests:      {complete}")
    print(f"Failed requests:        {failed}")
    print(f"Total transferred:      {total_bytes} bytes")
    print(f"Requests per second:    {rps:.2f} [#/sec] (mean)")
    print(f"Time per request:       {t_stat['mean']:.3f} [ms] (mean)")
    print(f"Time per request:       {time_per_req_all:.3f} [ms] (mean, across all concurrent requests)")
    print(f"Transfer rate:          {transfer_kbps:.2f} [Kbytes/sec] received")
    print(f"Status codes:           {status_counts}")
    if error_counts:
        print(f"Errors:                 {error_counts}")
    print("")
    print("Connection Times (ms)")
    print("              min   mean    p50    p95    p99    max")
    print(f"Connect:   {c_stat['min']:6.2f} {c_stat['mean']:6.2f} {c_stat['p50']:6.2f} {c_stat['p95']:6.2f} {c_stat['p99']:6.2f} {c_stat['max']:6.2f}")
    print(f"Waiting:   {w_stat['min']:6.2f} {w_stat['mean']:6.2f} {w_stat['p50']:6.2f} {w_stat['p95']:6.2f} {w_stat['p99']:6.2f} {w_stat['max']:6.2f}")
    print(f"Total:     {t_stat['min']:6.2f} {t_stat['mean']:6.2f} {t_stat['p50']:6.2f} {t_stat['p95']:6.2f} {t_stat['p99']:6.2f} {t_stat['max']:6.2f}")

    return 0 if complete > 0 or failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
