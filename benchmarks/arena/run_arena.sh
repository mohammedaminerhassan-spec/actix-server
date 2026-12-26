#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
THREADS="${THREADS:-$(nproc)}"
DURATION="${DURATION:-10s}"
CONNS="${CONNS:-256}"
WRK_THREADS="${WRK_THREADS:-2}"
PORT_BASE="${PORT_BASE:-18080}"
SUMMARY_FILE="${GITHUB_STEP_SUMMARY:-/tmp/arena_summary.md}"

mkdir -p "${SCRIPT_DIR}/results"

# List of frameworks: "Display Name|binary_path|extra_env"
FRAMEWORKS=(
  "Chttp-web (C++20, epoll)|${SCRIPT_DIR}/chttp/build/bench_chttp|USE_IO_URING=0"
  "Chttp-web (C++20, io_uring)|${SCRIPT_DIR}/chttp/build/bench_chttp|USE_IO_URING=1"
  "Actix-web (Rust)|${SCRIPT_DIR}/actix/target/release/bench_actix|"
  "ntex (Rust)|${SCRIPT_DIR}/ntex/target/release/bench_ntex|"
  "Proa/Axum (Rust)|${SCRIPT_DIR}/proa/target/release/bench_proa|"
  "Drogon+Trantor (C++)|${SCRIPT_DIR}/drogon/build/bench_drogon|"
  "Cinatra (C++20)|${SCRIPT_DIR}/cinatra/build/bench_cinatra|"
)

get_rss_kb() {
  local pid="$1"
  if [[ -r "/proc/${pid}/status" ]]; then
    awk '/^VmRSS:/ {print $2}' "/proc/${pid}/status"
  else
    ps -o rss= -p "${pid}" 2>/dev/null | tr -d ' ' || echo "0"
  fi
}

parse_wrk() {
  local file="$1"
  local rps lat
  rps="$(awk '/Requests\/sec:/ {print $2}' "${file}" | tail -n1)"
  lat="$(awk '/Latency / {print $2}' "${file}" | head -n1)"
  echo "${rps:-0}|${lat:-0}"
}

run_one() {
  local name="$1"
  local bin="$2"
  local port="$3"
  local extra_env="${4:-}"

  if [[ ! -x "${bin}" ]]; then
    echo "| ${name} | _skipped (missing bin)_ | - | - | - | - | - |" >> "${SUMMARY_FILE}"
    return
  fi

  echo "==> Benchmarking ${name} on 127.0.0.1:${port} (THREADS=${THREADS} ${extra_env})"
  if [[ -n "${extra_env}" ]]; then
    env PORT="${port}" THREADS="${THREADS}" ${extra_env} "${bin}" >/dev/null 2>&1 &
  else
    PORT="${port}" THREADS="${THREADS}" "${bin}" >/dev/null 2>&1 &
  fi
  local pid=$!

  # Wait until ready
  for _ in $(seq 1 50); do
    if curl -sf "http://127.0.0.1:${port}/plaintext" >/dev/null 2>&1; then
      break
    fi
    sleep 0.1
  done

  if ! kill -0 "${pid}" 2>/dev/null; then
    echo "| ${name} | _failed to start_ | - | - | - | - | - |" >> "${SUMMARY_FILE}"
    return
  fi

  local idle_rss
  idle_rss="$(get_rss_kb "${pid}")"

  # Warmup
  wrk -t"${WRK_THREADS}" -c64 -d2s "http://127.0.0.1:${port}/plaintext" >/dev/null 2>&1 || true

  # 1. Plaintext (no pipeline)
  local pt_file="${SCRIPT_DIR}/results/pt_${port}.txt"
  wrk -t"${WRK_THREADS}" -c"${CONNS}" -d"${DURATION}" "http://127.0.0.1:${port}/plaintext" > "${pt_file}" 2>&1
  local pt_rss
  pt_rss="$(get_rss_kb "${pid}")"
  local pt_res pt_rps pt_lat
  pt_res="$(parse_wrk "${pt_file}")"
  pt_rps="${pt_res%%|*}"
  pt_lat="${pt_res##*|}"

  # 2. Plaintext (pipelined x16)
  local pp_file="${SCRIPT_DIR}/results/pp_${port}.txt"
  wrk -t"${WRK_THREADS}" -c"${CONNS}" -d"${DURATION}" -s "${SCRIPT_DIR}/pipeline.lua" "http://127.0.0.1:${port}/plaintext" -- /plaintext > "${pp_file}" 2>&1
  local pp_res pp_rps
  pp_res="$(parse_wrk "${pp_file}")"
  pp_rps="${pp_res%%|*}"

  # 3. JSON
  local js_file="${SCRIPT_DIR}/results/js_${port}.txt"
  wrk -t"${WRK_THREADS}" -c"${CONNS}" -d"${DURATION}" "http://127.0.0.1:${port}/json" > "${js_file}" 2>&1
  local peak_rss
  peak_rss="$(get_rss_kb "${pid}")"
  local js_res js_rps js_lat
  js_res="$(parse_wrk "${js_file}")"
  js_rps="${js_res%%|*}"
  js_lat="${js_res##*|}"

  kill "${pid}" 2>/dev/null || true
  wait "${pid}" 2>/dev/null || true

  local idle_mb peak_mb
  idle_mb="$(awk "BEGIN {printf \"%.2f\", ${idle_rss:-0}/1024}")"
  peak_mb="$(awk "BEGIN {printf \"%.2f\", (${peak_rss:-${pt_rss:-0}})/1024}")"

  echo "| **${name}** | ${pt_rps} | ${pt_lat} | ${pp_rps} | ${js_rps} | ${idle_mb} MB | ${peak_mb} MB |" >> "${SUMMARY_FILE}"
}

CPU_MODEL="$(lscpu 2>/dev/null | awk -F: '/Model name/ {gsub(/^[ \t]+/, "", $2); print $2; exit}' || echo "unknown")"

{
  echo "# HTTP Framework Benchmark Arena (Linux)"
  echo ""
  echo "- **Host CPUs**: \`$(nproc)\` cores (\`${CPU_MODEL}\`)"
  echo "- **Config**: \`THREADS=${THREADS}\`, \`CONNS=${CONNS}\`, \`DURATION=${DURATION}\`, \`WRK_THREADS=${WRK_THREADS}\`"
  echo "- **Pipelining**: 16 requests/batch via \`wrk\` Lua script"
  echo ""
  echo "| Framework | Plaintext RPS | Plaintext Avg Latency | Pipelined x16 RPS | JSON RPS | Idle RSS | Peak RSS |"
  echo "|---|---:|---:|---:|---:|---:|---:|"
} > "${SUMMARY_FILE}"

idx=0
for entry in "${FRAMEWORKS[@]}"; do
  IFS='|' read -r name bin extra_env <<< "${entry}"
  run_one "${name}" "${bin}" "$((PORT_BASE + idx))" "${extra_env}"
  idx=$((idx + 1))
done

echo ""
echo "========================================"
cat "${SUMMARY_FILE}"
echo "========================================"
