#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
LOG="/tmp/bank_security_server_$$.log"
./build/bank_server 19091 4 >"$LOG" 2>&1 &
PID=$!
cleanup() {
  kill -INT "$PID" 2>/dev/null || true
  wait "$PID" 2>/dev/null || true
}
trap cleanup EXIT
sleep 0.3
set +e
printf '1001\nwrong-password\n' | ./build/bank_client 127.0.0.1 19091
RC=$?
set -e
printf '\nExpected authentication failure client exit code: %d\n' "$RC"
kill -INT "$PID"
wait "$PID"
trap - EXIT
printf '\n=== Security demo server log ===\n'
cat "$LOG"
