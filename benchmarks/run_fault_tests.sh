#!/usr/bin/env bash
# Controlled fault-injection, health-monitoring, queue-saturation, and graceful
# shutdown test suite. Runs in isolated dedicated ports (default 8180 / 9101-9103)
# and never kills unrelated processes.
#
# Usage:
#   ./benchmarks/run_fault_tests.sh

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
TIMESTAMP="$(date -u +%Y%m%dT%H%M%SZ)"
OUT_FILE="${SCRIPT_DIR}/benchmark_results/fault_tests_${TIMESTAMP}.txt"
mkdir -p "${SCRIPT_DIR}/benchmark_results"

for bin in "${PROJECT_ROOT}/build/http_server" "${PROJECT_ROOT}/build/load_balancer"; do
    if [[ ! -x "${bin}" ]]; then
        echo "ERROR: Required executable not found: ${bin}" >&2
        exit 1
    fi
done

echo "=== Fault-Injection & Resilience Suite (${TIMESTAMP}) ===" | tee "${OUT_FILE}"

python3 - "${PROJECT_ROOT}" <<'EOF' | tee -a "${OUT_FILE}"
import concurrent.futures
import json
import os
import signal
import socket
import subprocess
import sys
import threading
import time

ROOT = sys.argv[1]
HTTP_BIN = os.path.join(ROOT, "build", "http_server")
LB_BIN = os.path.join(ROOT, "build", "load_balancer")

def http_req(port, path, method="GET", body=b"", timeout=5.0):
    s = socket.create_connection(("127.0.0.1", port), timeout=timeout)
    req = (
        f"{method} {path} HTTP/1.1\r\n"
        f"Host: 127.0.0.1:{port}\r\n"
        f"Content-Length: {len(body)}\r\n"
        f"Connection: close\r\n\r\n"
    ).encode() + body
    s.sendall(req)
    data = b""
    while True:
        ch = s.recv(4096)
        if not ch:
            break
        data += ch
    s.close()
    if not data:
        return 0, b"", 0
    parts = data.split(b"\r\n\r\n", 1)
    first = parts[0].split(b"\r\n", 1)[0].decode("latin1", errors="replace")
    code = int(first.split()[1]) if len(first.split()) >= 2 else 0
    return code, (parts[1] if len(parts) > 1 else b""), data.count(b"HTTP/1.1 ")

def start_backend(port):
    return subprocess.Popen(
        [HTTP_BIN, str(port), "4"],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )

def wait_status(proxy_port, target_port, desired, max_wait=5.0):
    t0 = time.perf_counter()
    while time.perf_counter() - t0 < max_wait:
        try:
            code, body, _ = http_req(proxy_port, "/backends")
            if code == 200:
                for b in json.loads(body)["backends"]:
                    if b["port"] == target_port and b["status"] == desired:
                        return (time.perf_counter() - t0) * 1000.0
        except Exception:
            pass
        time.sleep(0.05)
    return -1.0

# ------------------------------------------------------------------
# F, G1, G2, G5, G6, I: Real 3-node cluster tests
# ------------------------------------------------------------------
PPORT = 8180
BPORTS = (9101, 9102, 9103)
bprocs = {p: start_backend(p) for p in BPORTS}
plog_path = "/tmp/phase7_fault_proxy.log"
plog = open(plog_path, "w+")
pproc = subprocess.Popen(
    [LB_BIN, str(PPORT), "8", "256",
     f"127.0.0.1:{BPORTS[0]}", f"127.0.0.1:{BPORTS[1]}", f"127.0.0.1:{BPORTS[2]}"],
    stdout=plog,
    stderr=subprocess.STDOUT,
    text=True,
)
time.sleep(1.2)

try:
    # Verify initial all HEALTHY
    code, body, _ = http_req(PPORT, "/backends")
    assert code == 200
    assert all(b["status"] == "HEALTHY" for b in json.loads(body)["backends"])
    print("[INIT] All 3 backends HEALTHY")

    # Test F: Health detection & recovery timing (without triggering request failover first)
    bprocs[9102].terminate()
    bprocs[9102].wait(timeout=3)
    fail_detect_ms = wait_status(PPORT, 9102, "UNHEALTHY")
    print(f"[F1 Failure Detection] backend-9102 marked UNHEALTHY in {fail_detect_ms:.1f} ms (poll=500ms, failureThreshold=2)")

    # Test G1: One backend unavailable under concurrent requests
    with concurrent.futures.ThreadPoolExecutor(max_workers=20) as ex:
        futs = [ex.submit(http_req, PPORT, "/node-info") for _ in range(90)]
        codes = {}
        ports_seen = {}
        for f in futs:
            c, b, _ = f.result()
            codes[c] = codes.get(c, 0) + 1
            if c == 200:
                pt = json.loads(b)["port"]
                ports_seen[pt] = ports_seen.get(pt, 0) + 1
    print(f"[G1 One Backend Down] codes={codes} served_by={ports_seen}")

    # Test F2 & G6: Restart 9102 and measure recovery detection
    bprocs[9102] = start_backend(9102)
    rec_detect_ms = wait_status(PPORT, 9102, "HEALTHY")
    print(f"[F2/G6 Recovery] backend-9102 recovered -> HEALTHY in {rec_detect_ms:.1f} ms (poll=500ms, recoveryThreshold=2)")

    # Test G2: Failure race BEFORE health detection
    # Kill 9103 and immediately fire requests before 500ms*2 poll marks it unhealthy
    bprocs[9103].terminate()
    bprocs[9103].wait(timeout=3)
    race_codes = {}
    before_fo = json.loads(http_req(PPORT, "/api/stats")[1])["failover"]
    for _ in range(6):
        c, _, _ = http_req(PPORT, "/node-info")
        race_codes[c] = race_codes.get(c, 0) + 1
    after_fo = json.loads(http_req(PPORT, "/api/stats")[1])["failover"]
    print(
        f"[G2 Pre-Detection Failover] codes={race_codes} "
        f"delta_attempts={after_fo['attempts'] - before_fo['attempts']} "
        f"delta_retries={after_fo['retries'] - before_fo['retries']} "
        f"delta_successful={after_fo['successful'] - before_fo['successful']}"
    )

    # Test G5: All backends unavailable -> 503 Service Unavailable
    for p in (9101, 9102):
        bprocs[p].terminate()
        bprocs[p].wait(timeout=3)
    wait_status(PPORT, 9101, "UNHEALTHY")
    wait_status(PPORT, 9102, "UNHEALTHY")
    wait_status(PPORT, 9103, "UNHEALTHY")
    c503, b503, _ = http_req(PPORT, "/node-info")
    print(f"[G5 All Backends Down] status={c503} body={b503.decode().strip()!r}")

    # Test G6 (full recovery): restart all 3 backends
    for p in BPORTS:
        bprocs[p] = start_backend(p)
    t_all = [wait_status(PPORT, p, "HEALTHY") for p in BPORTS]
    c_rec, _, _ = http_req(PPORT, "/node-info")
    print(f"[G6 All Backends Recovered] status={c_rec} detect_ms={[round(x,1) for x in t_all]}")

    # Test I (SIGTERM) under concurrent load
    with concurrent.futures.ThreadPoolExecutor(max_workers=16) as ex:
        futs = [ex.submit(http_req, PPORT, "/node-info") for _ in range(30)]
        time.sleep(0.005)
        t0 = time.perf_counter()
        pproc.send_signal(signal.SIGTERM)
        rc = pproc.wait(timeout=5)
        dt = (time.perf_counter() - t0) * 1000.0
        ok = sum(1 for f in futs if _try_200(f)) if False else 0
        for f in futs:
            try:
                if f.result()[0] == 200:
                    ok += 1
            except Exception:
                pass
    print(f"[I1 Proxy SIGTERM Under Load] exit={rc} duration={dt:.1f}ms completed_200={ok}/30")

    # Test I (SIGINT) on fresh proxy
    plog.close()
    plog = open("/tmp/phase7_fault_proxy_int.log", "w+")
    pproc = subprocess.Popen(
        [LB_BIN, str(PPORT), "8", "256",
         f"127.0.0.1:{BPORTS[0]}", f"127.0.0.1:{BPORTS[1]}", f"127.0.0.1:{BPORTS[2]}"],
        stdout=plog,
        stderr=subprocess.STDOUT,
        text=True,
    )
    time.sleep(0.8)
    with concurrent.futures.ThreadPoolExecutor(max_workers=16) as ex:
        futs = [ex.submit(http_req, PPORT, "/node-info") for _ in range(30)]
        time.sleep(0.005)
        t0 = time.perf_counter()
        pproc.send_signal(signal.SIGINT)
        rc = pproc.wait(timeout=5)
        dt = (time.perf_counter() - t0) * 1000.0
        ok = 0
        for f in futs:
            try:
                if f.result()[0] == 200:
                    ok += 1
            except Exception:
                pass
    print(f"[I2 Proxy SIGINT Under Load] exit={rc} duration={dt:.1f}ms completed_200={ok}/30")

    # Test I3: Backend graceful shutdown
    t0 = time.perf_counter()
    bprocs[9101].send_signal(signal.SIGTERM)
    brc = bprocs[9101].wait(timeout=5)
    bdt = (time.perf_counter() - t0) * 1000.0
    print(f"[I3 Backend SIGTERM] exit={brc} duration={bdt:.1f}ms")
finally:
    if pproc.poll() is None:
        pproc.terminate()
        pproc.wait(timeout=3)
    for b in bprocs.values():
        if b.poll() is None:
            b.terminate()
            b.wait(timeout=3)
    plog.close()
    for path in (plog_path, "/tmp/phase7_fault_proxy_int.log"):
        if os.path.exists(path):
            os.remove(path)

# ------------------------------------------------------------------
# G3 & G4: Mock backend tests (partial response + unsafe method policy)
# ------------------------------------------------------------------
modes = {9201: "ok", 9202: "ok", 9203: "ok"}
hits = {9201: 0, 9202: 0, 9203: 0}
mlock = threading.Lock()
stop_ev = threading.Event()

def mock_srv(port):
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("127.0.0.1", port))
    srv.listen(32)
    srv.settimeout(0.2)
    while not stop_ev.is_set():
        try:
            conn, _ = srv.accept()
        except socket.timeout:
            continue
        with conn:
            data = b""
            while b"\r\n\r\n" not in data:
                ch = conn.recv(4096)
                if not ch:
                    break
                data += ch
            if not data:
                continue
            line0 = data.split(b"\r\n", 1)[0].decode("latin1", errors="replace")
            method, path = line0.split()[0], line0.split()[1]
            if path == "/healthz":
                body = b'{"status":"ok"}'
                conn.sendall(b"HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n" + f"Content-Length: {len(body)}\r\nConnection: close\r\n\r\n".encode() + body)
                continue
            with mlock:
                hits[port] += 1
                mode = modes[port]
            if mode == "partial":
                conn.sendall(b"HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 500\r\nConnection: close\r\n\r\nPARTIAL")
            elif mode == "empty":
                pass
            else:
                body = f'{{"port":{port},"method":"{method}"}}'.encode()
                conn.sendall(b"HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n" + f"Content-Length: {len(body)}\r\nConnection: close\r\n\r\n".encode() + body)
    srv.close()

mthreads = [threading.Thread(target=mock_srv, args=(p,), daemon=True) for p in (9201, 9202, 9203)]
for t in mthreads:
    t.start()

mproxy = subprocess.Popen(
    [LB_BIN, "8280", "4", "64", "127.0.0.1:9201", "127.0.0.1:9202", "127.0.0.1:9203"],
    stdout=subprocess.DEVNULL,
    stderr=subprocess.DEVNULL,
)
time.sleep(1.0)
try:
    # G3: Partial response failover on GET
    with mlock:
        modes[9201] = "partial"
        modes[9202] = "ok"
        modes[9203] = "ok"
        for k in hits: hits[k] = 0
    c, b, hcount = http_req(8280, "/partial")
    print(f"[G3 Partial Response GET] status={c} http_status_count={hcount} body={b.decode()} hits={dict(hits)}")
    assert c == 200 and hcount == 1 and b"PARTIAL" not in b

    # G4: Non-idempotent methods never retried
    for m in ("POST", "PUT", "PATCH", "DELETE"):
        with mlock:
            for k in modes: modes[k] = "ok"
        for p in (9201, 9202, 9203):
            wait_status(8280, p, "HEALTHY")
        with mlock:
            for k in modes: modes[k] = "empty"
            for k in hits: hits[k] = 0
        c, _, hcount = http_req(8280, "/mutate", method=m, body=b"{}")
        total = sum(hits.values())
        print(f"[G4 Method {m}] status={c} http_status_count={hcount} total_backend_hits={total}")
        assert c == 502 and hcount == 1 and total == 1
finally:
    mproxy.terminate()
    mproxy.wait(timeout=3)
    stop_ev.set()
    for t in mthreads:
        t.join(timeout=2)

# ------------------------------------------------------------------
# H: Queue saturation (2 workers, queue capacity 5, 30 slow requests)
# ------------------------------------------------------------------
sstop = threading.Event()
def slow_srv():
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("127.0.0.1", 9301))
    srv.listen(64)
    srv.settimeout(0.2)
    def handle(conn):
        with conn:
            data = b""
            while b"\r\n\r\n" not in data:
                ch = conn.recv(4096)
                if not ch: return
                data += ch
            if b"GET /healthz " in data:
                body = b'{"status":"ok"}'
                conn.sendall(b"HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n" + f"Content-Length: {len(body)}\r\nConnection: close\r\n\r\n".encode() + body)
                return
            time.sleep(0.15)
            body = b'{"status":"ok"}'
            conn.sendall(b"HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n" + f"Content-Length: {len(body)}\r\nConnection: close\r\n\r\n".encode() + body)
    while not sstop.is_set():
        try:
            conn, _ = srv.accept()
        except socket.timeout:
            continue
        threading.Thread(target=handle, args=(conn,), daemon=True).start()
    srv.close()

st = threading.Thread(target=slow_srv, daemon=True)
st.start()
sproxy = subprocess.Popen(
    [LB_BIN, "8380", "2", "5", "127.0.0.1:9301"],
    stdout=subprocess.DEVNULL,
    stderr=subprocess.DEVNULL,
)
time.sleep(0.8)
try:
    codes = {}
    with concurrent.futures.ThreadPoolExecutor(max_workers=30) as ex:
        for f in [ex.submit(http_req, 8380, "/slow") for _ in range(30)]:
            c = f.result()[0]
            codes[c] = codes.get(c, 0) + 1
    _, body, _ = http_req(8380, "/proxy-stats")
    ps = json.loads(body)
    print(f"[H Queue Saturation] codes={codes} peakQueue={ps['queue']['peak']}/{ps['queue']['capacity']} rejected={ps['connections']['rejectedOverload']} accepted={ps['connections']['accepted']} completed={ps['connections']['completed']}")
finally:
    sproxy.terminate()
    sproxy.wait(timeout=3)
    sstop.set()
    st.join(timeout=2)

print("[ALL FAULT TESTS COMPLETE]")
EOF

echo "=== Saved fault test report to: ${OUT_FILE} ==="
