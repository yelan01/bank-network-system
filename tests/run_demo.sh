#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
LOG="/tmp/bank_server_demo_$$.log"
./build/bank_server 19090 8 >"$LOG" 2>&1 &
PID=$!
cleanup() {
  kill -INT "$PID" 2>/dev/null || true
  wait "$PID" 2>/dev/null || true
}
trap cleanup EXIT
sleep 0.4
./build/bank_client --stress 100 5 127.0.0.1 19090
kill -INT "$PID"
wait "$PID"
trap - EXIT
printf '\n=== Server shutdown evidence ===\n'
cat "$LOG"
