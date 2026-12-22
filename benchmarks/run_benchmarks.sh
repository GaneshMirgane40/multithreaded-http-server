#!/usr/bin/env bash
# Reproducible benchmark runner for the C++17 HTTP Load Balancer & Cluster.
# Does NOT kill unrelated processes or start duplicate server instances.
# Start your backend nodes and load balancer before running this script.
#
# Usage:
#   ./benchmarks/run_benchmarks.sh
#
# Optional environment overrides:
#   PROXY_URL=http://127.0.0.1:8080
#   BACKEND_URL=http://127.0.0.1:9001
#   ENDPOINT=/node-info

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
PROXY_URL="${PROXY_URL:-http://127.0.0.1:8080}"
BACKEND_URL="${BACKEND_URL:-http://127.0.0.1:9001}"
ENDPOINT="${ENDPOINT:-/node-info}"

TIMESTAMP="$(date -u +%Y%m%dT%H%M%SZ)"
OUT_DIR="${SCRIPT_DIR}/benchmark_results/run_${TIMESTAMP}"
mkdir -p "${OUT_DIR}"

echo "=== Benchmark Run (${TIMESTAMP}) ==="
echo "Project root : ${PROJECT_ROOT}"
echo "Proxy URL    : ${PROXY_URL}"
echo "Backend URL  : ${BACKEND_URL}"
echo "Endpoint     : ${ENDPOINT}"
echo "Output dir   : ${OUT_DIR}"

# 1. Verify executables exist
for bin in "${PROJECT_ROOT}/build/http_server" "${PROJECT_ROOT}/build/load_balancer"; do
    if [[ ! -x "${bin}" ]]; then
        echo "ERROR: Required executable not found: ${bin}" >&2
        echo "Build first with: cmake -S . -B build && cmake --build build" >&2
        exit 1
    fi
done

# 2. Detect benchmark tool (prefer Apache Bench, optional wrk, fallback python)
BENCH_TOOL=""
if command -v ab >/dev/null 2>&1; then
    BENCH_TOOL="ab"
    echo "Primary tool : ab ($(ab -V 2>&1 | head -n 1))"
elif command -v wrk >/dev/null 2>&1; then
    BENCH_TOOL="wrk"
    echo "Notice: Apache Bench (ab) not installed. Install on Ubuntu with:"
    echo "  sudo apt update && sudo apt install -y apache2-utils"
    echo "Using wrk    : $(wrk --version 2>&1 | head -n 1)"
elif command -v python3 >/dev/null 2>&1; then
    BENCH_TOOL="python"
    echo "Notice: Apache Bench (ab) and wrk are not installed."
    echo "Install Apache Bench on Ubuntu with:"
    echo "  sudo apt update && sudo apt install -y apache2-utils"
    echo "Using fallback: ${SCRIPT_DIR}/http_bench.py"
else
    echo "ERROR: No benchmark tool found (need ab, wrk, or python3)." >&2
    exit 1
fi

# 3. Verify backend and proxy reachability
if ! curl -sf --max-time 2 "${BACKEND_URL}/healthz" >/dev/null; then
    echo "ERROR: Backend not reachable at ${BACKEND_URL}/healthz" >&2
    echo "Start backends first, e.g.:" >&2
    echo "  ./build/http_server 9001 4" >&2
    echo "  ./build/http_server 9002 4" >&2
    echo "  ./build/http_server 9003 4" >&2
    exit 1
fi

if ! curl -sf --max-time 2 "${PROXY_URL}/backends" >/dev/null; then
    echo "ERROR: Proxy not reachable at ${PROXY_URL}/backends" >&2
    echo "Start proxy first, e.g.:" >&2
    echo "  ./build/load_balancer 8080 8 256 127.0.0.1:9001 127.0.0.1:9002 127.0.0.1:9003" >&2
    exit 1
fi

# Record configuration and environment
{
    echo "timestamp_utc=${TIMESTAMP}"
    echo "proxy_url=${PROXY_URL}"
    echo "backend_url=${BACKEND_URL}"
    echo "endpoint=${ENDPOINT}"
    echo "bench_tool=${BENCH_TOOL}"
    echo "uname=$(uname -a)"
    echo "compiler=$(g++ --version 2>&1 | head -n 1)"
} > "${OUT_DIR}/meta.txt"

run_load() {
    local label="$1"
    local total="$2"
    local conc="$3"
    local url="$4"
    local outfile="${OUT_DIR}/${label}.txt"

    echo ""
    echo "--- Running ${label}: n=${total}, c=${conc}, url=${url} ---"
    if [[ "${BENCH_TOOL}" == "ab" ]]; then
        ab -n "${total}" -c "${conc}" "${url}" | tee "${outfile}"
    elif [[ "${BENCH_TOOL}" == "wrk" ]]; then
        wrk -t"${conc}" -c"${conc}" -d5s "${url}" | tee "${outfile}"
    else
        python3 "${SCRIPT_DIR}/http_bench.py" -n "${total}" -c "${conc}" "${url}" | tee "${outfile}"
    fi
}

# Benchmark A: Direct backend baseline
run_load "A_warmup_backend" 100 10 "${BACKEND_URL}${ENDPOINT}"
run_load "A_direct_backend_10000_c100" 10000 100 "${BACKEND_URL}${ENDPOINT}"

# Benchmark B: Reverse proxy performance
run_load "B_warmup_proxy" 100 10 "${PROXY_URL}${ENDPOINT}"
run_load "B_proxy_10000_c100" 10000 100 "${PROXY_URL}${ENDPOINT}"

# Benchmark C: Multiple concurrency levels
run_load "C1_proxy_1000_c10" 1000 10 "${PROXY_URL}${ENDPOINT}"
run_load "C2_proxy_5000_c25" 5000 25 "${PROXY_URL}${ENDPOINT}"
run_load "C3_proxy_10000_c50" 10000 50 "${PROXY_URL}${ENDPOINT}"
run_load "C4_proxy_10000_c100" 10000 100 "${PROXY_URL}${ENDPOINT}"
run_load "C5_proxy_10000_c200" 10000 200 "${PROXY_URL}${ENDPOINT}"

# Benchmark E: Backend distribution
run_load "E_distribution_900_c30" 900 30 "${PROXY_URL}${ENDPOINT}"
curl -sS "${PROXY_URL}/backends" > "${OUT_DIR}/E_backends.json"
curl -sS "${PROXY_URL}/api/stats" > "${OUT_DIR}/final_api_stats.json"

echo ""
echo "=== Benchmarks complete. Results saved to: ${OUT_DIR} ==="
