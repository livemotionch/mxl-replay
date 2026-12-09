#!/usr/bin/env bash
# Instance sync (SPECIFICATION.md §14.3, 1.8.7-lm.16) against the running binary: tests/integration/sync_driver.py
# speaks the WebSocket at /api/v2/sync (hello, sub, snapshot, changes, ticks, out of turn, resume, ids, 4000, 4005,
# pings) and reads GET /api/v2/state.
set -euo pipefail
BIN=${1:-./build/mxl-replay}
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
DIR=$(mktemp -d)
PORT=${REPLAY_TEST_PORT:-18180}
PID=""
cleanup() {
  if [[ -n "${PID}" ]] && kill -0 "$PID" 2>/dev/null; then
    kill -TERM "$PID" 2>/dev/null || true
    wait "$PID" || true
  fi
  rm -rf "$DIR"
}
trap cleanup EXIT

REPLAY_FORMAT=64x32p50 \
REPLAY_INPUTS=1 \
REPLAY_CHANNELS=2 \
REPLAY_BUFFER_HOURS=0.01 \
REPLAY_STORAGE_DIR="$DIR/media" \
REPLAY_STATE_DIR="$DIR/state" \
REPLAY_STORAGE_MIN_MBPS=0 \
REPLAY_SYNTHETIC=true \
WEB_PORT="$PORT" \
NMOS_ENABLE=false \
NMOS_HOST_ADDRESS=10.255.0.10 \
MXL_DOMAIN_SCAN_PATH="$DIR/mxl" \
MXL_OUTPUT_DOMAIN_DIR="$DIR/mxl/replay-ci" \
MXL_OUTPUT_DOMAIN_ID=44444444-4444-4444-4444-444444444446 \
HOST_ID=ci-sync \
"$BIN" >"$DIR/log.txt" 2>&1 &
PID=$!

for _ in $(seq 1 200); do
  if curl -sf "http://127.0.0.1:${PORT}/readyz" | grep -q ready; then
    break
  fi
  if ! kill -0 "$PID" 2>/dev/null; then
    echo "replay exited before ready"
    cat "$DIR/log.txt"
    exit 1
  fi
  sleep 0.1
done
curl -sf "http://127.0.0.1:${PORT}/readyz" | grep -q ready

if ! python3 "$ROOT/tests/integration/sync_driver.py" "http://127.0.0.1:${PORT}"; then
  tail -n 50 "$DIR/log.txt"
  exit 1
fi
grep -q '"event":"sync_close","code":"4000"' "$DIR/log.txt"
grep -q '"event":"sync_refused"' "$DIR/log.txt"
echo "sync ok"
