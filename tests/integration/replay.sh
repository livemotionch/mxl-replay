#!/usr/bin/env bash
# Start the replay, wait until it is ready (including NMOS registration when a
# registry is configured), check the API (transport, TSL, operators and the
# multiview of OP1_MULTIVIEW), then SIGTERM it. With MXL_CLEANUP_ON_EXIT the
# process removes only its own output domain, and the registry sees a DELETE.
set -euo pipefail
BIN=${1:-./build/mxl-replay}
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
DIR=$(mktemp -d)
PORT=${REPLAY_TEST_PORT:-18150}
NMOS_PORT_VALUE=${REPLAY_TEST_NMOS_PORT:-18152}
REG_PORT=${REPLAY_TEST_REG_PORT:-18160}
QUERY_PORT=${REPLAY_TEST_QUERY_PORT:-18161}
TSL_UDP=${REPLAY_TEST_TSL_UDP_PORT:-18914}
TSL_TCP=${REPLAY_TEST_TSL_TCP_PORT:-18915}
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
  if curl -sf "http://127.0.0.1:${REG_PORT}/" >/dev/null; then
    break
  fi
  sleep 0.05
done
curl -sf "http://127.0.0.1:${REG_PORT}/" >/dev/null

HOST_ADDRESS=$(ip -4 -o addr show scope global 2>/dev/null | awk '{print $4}' | cut -d/ -f1 | head -n 1 || true)
if [[ -z "$HOST_ADDRESS" ]]; then
  HOST_ADDRESS=10.255.0.10
fi

REPLAY_FORMAT=64x32p50 \
REPLAY_INPUTS=2 \
REPLAY_CHANNELS=2 \
OP1_MULTIVIEW=true \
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
NMOS_SEED=ci-replay \
NMOS_LABEL="CI Replay" \
MXL_DOMAIN_SCAN_PATH="$DIR/mxl" \
MXL_OUTPUT_DOMAIN_DIR="$DIR/mxl/replay-ci" \
MXL_OUTPUT_DOMAIN_ID=44444444-4444-4444-4444-444444444444 \
MXL_CLEANUP_ON_EXIT=true \
SHUTDOWN_TIMEOUT_S=10 \
HOST_ID=ci-replay \
TSL_ENABLE=true \
TSL_UDP_PORT="$TSL_UDP" \
TSL_TCP_PORT="$TSL_TCP" \
"$BIN" >"$DIR/log.txt" 2>&1 &
PID=$!

ready=0
for _ in $(seq 1 200); do
  if curl -sf "http://127.0.0.1:${PORT}/readyz" | grep -q ready; then
    ready=1
    break
  fi
  # A build without NMOS never registers (readyz stays "registering"): only with REPLAY_TEST_ALLOW_NO_NMOS=1 (local
  # builds) the rest is tested without the registry. CI builds with NMOS and fails here when it is missing.
  if [[ "${REPLAY_TEST_ALLOW_NO_NMOS:-0}" == 1 ]] && grep -q nmos_not_linked "$DIR/log.txt" && curl -sf "http://127.0.0.1:${PORT}/api/v2/state/config/replay" >/dev/null; then
    ready=1
    break
  fi
  if ! kill -0 "$PID" 2>/dev/null; then
    echo "replay exited before ready"
    cat "$DIR/log.txt"
    exit 1
  fi
  sleep 0.1
done
if [[ "$ready" != 1 ]]; then
  echo "readyz did not succeed"
  cat "$DIR/log.txt"
  exit 1
fi

curl -sf "http://127.0.0.1:${PORT}/livez" | grep -q ok
curl -sf "http://127.0.0.1:${PORT}/metrics" | grep -q mxl_replay_
curl -sf "http://127.0.0.1:${PORT}/api/v2/state" | grep -q cameras
curl -sf "http://127.0.0.1:${PORT}/api/v2/nmos" | grep -q "$HOST_ADDRESS"
curl -sf -X POST "http://127.0.0.1:${PORT}/api/v2/channels/1/transport" \
  -H 'content-type: application/json' -d '{"command":"pause"}' | grep -q '"rev":' 
# TSL: LH red on display 0 (channel 1) plays the paused channel over UDP; off, pause and red again over TCP.
tsl() {
  python3 - "$@" <<'EOF'
import socket, struct, sys
proto, port, control = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
packet = struct.pack("<HBBHHHH", 10, 0, 0, 0, 0, control, 0)
if proto == "udp":
    socket.socket(socket.AF_INET, socket.SOCK_DGRAM).sendto(packet, ("127.0.0.1", port))
else:
    with socket.create_connection(("127.0.0.1", port)) as s:
        s.sendall(b"\xfe\x02" + packet + b"\xfe\x03")
EOF
}
shot_is() {
  for _ in $(seq 1 40); do
    if curl -sf "http://127.0.0.1:${PORT}/api/v2/state/channels/1" | grep -q "\"shot\":\"$1\""; then
      return 0
    fi
    sleep 0.05
  done
  echo "channel 1 is not $1"
  cat "$DIR/log.txt"
  return 1
}
shot_is paused
tsl udp "$TSL_UDP" 16
shot_is playing
tsl tcp "$TSL_TCP" 0
curl -sf -X POST "http://127.0.0.1:${PORT}/api/v2/channels/1/transport" \
  -H 'content-type: application/json' -d '{"command":"pause"}' | grep -q '"rev":' 
tsl tcp "$TSL_TCP" 16
shot_is playing
curl -sf "http://127.0.0.1:${PORT}/metrics" | grep -q 'mxl_replay_tally_plays_total{channel="1",path="tsl"} 2'
test "$(grep -c '"tally_play"' "$DIR/log.txt")" = 2
# Operators (docs/plans/multiview.md): one operator owns both channels and controls channel 1.
API="http://127.0.0.1:${PORT}/api/v2"
# jq-free JSON checks: `json_ok <url> <python expression on d>`.
json_ok() {
  curl -sf "$1" | python3 -c 'import json, sys; d = json.load(sys.stdin); sys.exit(0 if eval(sys.argv[1]) else 1)' "$2" || {
    echo "check failed: $1: $2"
    curl -s "$1"
    echo
    cat "$DIR/log.txt"
    return 1
  }
}
code_is() {
  local want=$1
  shift
  local got
  got=$(curl -s -o /dev/null -w '%{http_code}' "$@")
  if [[ "$got" != "$want" ]]; then
    echo "expected $want, got $got: $*"
    return 1
  fi
}
post() {
  curl -sf -X POST "$API$1" -H 'content-type: application/json' -d "$2"
}
json_ok "$API/state?c=operators" 'len(d["state"]["operators"]) == 1 and (lambda o: o["id"] == 1 and o["label"] == "Operator 1" and o["channels"] == [1, 2] and o["controlled"] == [1] and o["primary"] == 1 and o["multiview"] == {"enabled": True, "follow": 1})(d["state"]["operators"][0])'
json_ok "$API/state?c=operators,channels" 'd["state"]["operators"][0]["primary"] == 1 and [c["operator"] for c in d["state"]["channels"]] == [1, 1]'
post /operators/1/control '{"channels":[2]}' >/dev/null
json_ok "$API/state/operators/1" 'd["entity"]["controlled"] == [2] and d["entity"]["primary"] == 2 and d["entity"]["multiview"]["follow"] == 2'
code_is 400 -X POST "$API/operators/1/control" -H 'content-type: application/json' -d '{"channels":[]}'
code_is 400 -X POST "$API/operators/1/control" -H 'content-type: application/json' -d '{"channels":[3]}'
code_is 400 -X POST "$API/operators/1/control" -H 'content-type: application/json' -d '{}'
code_is 404 -X POST "$API/operators/2/control" -H 'content-type: application/json' -d '{"channels":[1]}'
code_is 404 "$API/state/operators/2"
code_is 404 "$API/operators/1/other"
code_is 404 "http://127.0.0.1:${PORT}/api/v1/status"
# A channel command does not change control.
post /channels/1/transport '{"command":"pause"}' >/dev/null
json_ok "$API/state/operators/1" 'd["entity"]["controlled"] == [2]'
post /operators/1/control '{"channels":[1]}' >/dev/null
json_ok "$API/state/operators/1" 'd["entity"]["primary"] == 1'
# The synced pick of the paused channel: every camera has a stored frame at its position, and the camera
# preview at that position answers it.
shot_is paused
picked=""
for _ in $(seq 1 40); do
  picked=$(curl -sf "$API/state?c=channels&motion=picks" | python3 -c 'import json, sys; d = json.load(sys.stdin); rows = {r[0]: r for r in d["motion"]["picks"]["rows"]}; live = d["state"]["channels"][0]["live"]; print(rows["1:2"][2] if not live and all(rows[k][2] for k in ("1:1", "1:2")) else "")')
  [[ -n "$picked" ]] && break
  sleep 0.05
done
test -n "$picked"
curl -sf -o "$DIR/synced.jpg" -w '%{content_type}' "$API/cameras/2/preview.jpg?tai_ns=${picked}" | grep -q image/jpeg
test "$(head -c 2 "$DIR/synced.jpg" | od -An -tx1 | tr -d ' ')" = ffd8
code_is 400 "$API/cameras/2/preview.jpg?tai_ns=x"
code_is 404 "$API/cameras/2/preview.jpg?tai_ns=1"
# A clip of chosen angles: camera 2 only.
post /channels/1/marks '{"which":"in"}' >/dev/null
post /channels/1/position '{"frames":-10}' >/dev/null
post /channels/1/marks '{"which":"in"}' >/dev/null
post /channels/1/position '{"frames":5}' >/dev/null
post /channels/1/marks '{"which":"out"}' >/dev/null
clip=$(post /clips '{"channel":1,"name":"angles","angles":[2]}' | sed -n 's/.*"id":"\([^"]*\)".*/\1/p')
test -n "$clip"
json_ok "$API/state?c=clips" "[(c['camera'], c['name'], bool(c['group'])) for c in d['state']['clips'] if c['id'] == '${clip}'] == [(2, 'angles Cam 2', True)]"
code_is 400 -X POST "$API/clips" -H 'content-type: application/json' -d '{"channel":1,"name":"bad","angles":[3]}'
# OP1_MULTIVIEW: its layout (header, both channels, both cameras), its picture, its metrics and its NMOS sender.
json_ok "$API/operators/1/multiview/layout" 'd["enabled"] is True and d["width"] == 64 and d["height"] == 32 and [(t["kind"], t["index"]) for t in d["tiles"]] == [("channel", 1), ("channel", 2), ("camera", 1), ("camera", 2)]'
curl -sf -o "$DIR/multiview.jpg" -w '%{content_type}' "$API/operators/1/multiview/preview.jpg" | grep -q image/jpeg
test "$(head -c 2 "$DIR/multiview.jpg" | od -An -tx1 | tr -d ' ')" = ffd8
code_is 404 "$API/operators/2/multiview/preview.jpg"
METRICS=$(curl -sf "http://127.0.0.1:${PORT}/metrics")
grep -q 'mxl_replay_multiview_compose_seconds_count{operator="1"} [1-9]' <<<"$METRICS"
grep -q 'mxl_replay_multiview_tiles_total{operator="1",result="drawn"} [1-9]' <<<"$METRICS"
grep -q 'mxl_replay_multiview_late_total{operator="1"}' <<<"$METRICS"
grep -q 'mxl_replay_multiview_compose_skipped_total{operator="1"}' <<<"$METRICS"
MV_SENDER=$(curl -sf "$API/nmos" | python3 -c 'import json, sys; m = json.load(sys.stdin)["multiview_senders"]; assert [s["label"] for s in m] == ["Operator 1 Multiview"]; print(m[0]["video_sender"])')
test -n "$MV_SENDER"
NMOS=1
[[ "${REPLAY_TEST_ALLOW_NO_NMOS:-0}" == 1 ]] && grep -q nmos_not_linked "$DIR/log.txt" && NMOS=0
if [[ "$NMOS" == 1 ]]; then
  for _ in $(seq 1 40); do
    grep -q "POST sender ${MV_SENDER}" "$DIR/registry.log" && break
    sleep 0.1
  done
  grep -q "POST sender ${MV_SENDER}" "$DIR/registry.log"
fi
NODE_ID=$(curl -sf "http://127.0.0.1:${PORT}/api/v2/nmos" | sed -n 's/.*"node_id":"\([^"]*\)".*/\1/p')
test -n "$NODE_ID"
if ! grep -q mxl_disabled "$DIR/log.txt"; then
  test -f "$DIR/mxl/replay-ci/domain_def.json"
fi

kill -TERM "$PID"
set +e
wait "$PID"
code=$?
set -e
PID=""
if [[ "$code" != 143 ]]; then
  echo "expected exit 143, got $code"
  cat "$DIR/log.txt"
  exit 1
fi
if ! grep -q mxl_disabled "$DIR/log.txt"; then
  if [[ -d "$DIR/mxl/replay-ci" ]]; then
    echo "own domain was not removed"
    cat "$DIR/log.txt"
    exit 1
  fi
fi
if [[ "$NMOS" == 1 ]] && ! grep -q "DELETE /x-nmos/registration/v1.3/resource/nodes/${NODE_ID}" "$DIR/registry.log"; then
  echo "node was not deregistered"
  cat "$DIR/registry.log" || true
  cat "$DIR/log.txt"
  exit 1
fi
[[ "$NMOS" == 1 ]] || echo "(built without NMOS: registration not checked)"
echo "integration ok"
