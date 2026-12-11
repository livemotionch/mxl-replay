#!/usr/bin/env bash
# IS-07 tally (SPECIFICATION.md §8.8) against a fake IS-07 source (is07_fake_source.py): the receivers as the
# stack's contract has them (lm-mxl-stack docs/tally-is07.md §4.2.1), activation over IS-05, the subscription,
# state to the channel's and the camera's tally, play on a rising red, a lost link (connection gone, and 12 s
# without a message), reconnect without a replay, deactivation. The retired TSL settings of an older instance are
# set (1.8.7-lm.27): the replay starts, ignores them and binds no TSL port.
set -euo pipefail
BIN=${1:-./build/mxl-replay}
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
DIR=$(mktemp -d)
PORT=${REPLAY_TEST_PORT:-18185}
NMOS_PORT_VALUE=${REPLAY_TEST_NMOS_PORT:-18187}
REG_PORT=${REPLAY_TEST_REG_PORT:-18188}
QUERY_PORT=${REPLAY_TEST_QUERY_PORT:-18189}
SOURCE_PORT=${REPLAY_TEST_IS07_PORT:-18190}
PID=""
REGPID=""
cleanup() {
  if [[ -n "${PID}" ]] && kill -0 "$PID" 2>/dev/null; then
    kill -TERM "$PID" 2>/dev/null || true
    wait "$PID" || true
  fi
  if [[ -n "${REGPID}" ]] && kill -0 "$REGPID" 2>/dev/null; then
    kill "$REGPID" 2>/dev/null || true
    wait "$REGPID" || true
  fi
  rm -rf "$DIR"
}
trap cleanup EXIT

python3 "$ROOT/tests/integration/registry_stub.py" "$REG_PORT" "$QUERY_PORT" "$DIR/registry.log" >"$DIR/registry.out" 2>&1 &
REGPID=$!
for _ in $(seq 1 50); do
  curl -sf "http://127.0.0.1:${REG_PORT}/" >/dev/null && break
  sleep 0.05
done

HOST_ADDRESS=$(ip -4 -o addr show scope global 2>/dev/null | awk '{print $4}' | cut -d/ -f1 | head -n 1 || true)
if [[ -z "$HOST_ADDRESS" ]]; then
  HOST_ADDRESS=10.255.0.10
fi

REPLAY_FORMAT=64x32p50 \
REPLAY_INPUTS=1 \
REPLAY_CHANNELS=1 \
REPLAY_BUFFER_HOURS=0.01 \
REPLAY_STORAGE_DIR="$DIR/media" \
REPLAY_STATE_DIR="$DIR/state" \
REPLAY_STORAGE_MIN_MBPS=0 \
REPLAY_SYNTHETIC=true \
WEB_PORT="$PORT" \
NMOS_ENABLE=true \
NMOS_DNS_SD=false \
NMOS_PORT="$NMOS_PORT_VALUE" \
NMOS_REGISTRY_ADDRESS=127.0.0.1 \
NMOS_REGISTRY_PORT="$REG_PORT" \
NMOS_QUERY_ADDRESS=127.0.0.1 \
NMOS_QUERY_PORT="$QUERY_PORT" \
NMOS_HOST_ADDRESS="$HOST_ADDRESS" \
NMOS_SEED=ci-replay-tally \
NMOS_LABEL="CI Replay" \
MXL_DOMAIN_SCAN_PATH="$DIR/mxl" \
MXL_OUTPUT_DOMAIN_DIR="$DIR/mxl/replay-ci" \
MXL_OUTPUT_DOMAIN_ID=44444444-4444-4444-4444-444444444447 \
MXL_CLEANUP_ON_EXIT=true \
SHUTDOWN_TIMEOUT_S=10 \
HOST_ID=ci-replay \
TSL_ENABLE=true \
TSL_UDP_PORT=18914 \
TSL_TCP_PORT=18915 \
TSL_MAP=0:1 \
"$BIN" >"$DIR/log.txt" 2>&1 &
PID=$!

for _ in $(seq 1 200); do
  curl -sf "http://127.0.0.1:${PORT}/readyz" | grep -q ready && break
  if ! kill -0 "$PID" 2>/dev/null; then
    echo "replay exited before ready"
    cat "$DIR/log.txt"
    exit 1
  fi
  sleep 0.1
done
if grep -q -E "TSL_|tsl_" "$DIR/log.txt"; then
  echo "the retired TSL settings were not ignored"
  grep -E "TSL_|tsl_" "$DIR/log.txt"
  exit 1
fi

if ! python3 "$ROOT/tests/integration/tally_is07_driver.py" "http://127.0.0.1:${PORT}" "http://127.0.0.1:${NMOS_PORT_VALUE}" "$SOURCE_PORT" \
  "$ROOT/tests/integration/is07_fake_source.py"; then
  echo "--- replay log"
  grep -i -E "tally|is-07|websocket|error" "$DIR/log.txt" | tail -60
  exit 1
fi
echo "tally is-07 ok"
