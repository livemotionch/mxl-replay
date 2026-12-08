#!/usr/bin/env bash
# Remote RIFE renders (docs/plans/remote-workers.md Phase 1) with the CPU binaries: the replay plus a worker with the
# fake blend engine (WORKER_FAKE_ENGINE=blend), no NMOS. An uploaded clip is rendered at 25 % on the worker; the worker
# is killed (SIGKILL) in the middle and started again on the same port; the render completes with every frame (the
# frame count, and an export of the result clip has as many frames). The result clip is exported on the worker and
# here, and both files are the same. A second render is cancelled and its job leaves the worker. Then, with REPLAY_LOCAL_JOBS=never and the worker down, a render stays queued.
# Usage: tests/integration/worker.sh [build/mxl-replay] [build/mxl-replay-worker]
set -euo pipefail
BIN=${1:-./build/mxl-replay}
WORKER_BIN=${2:-./build/mxl-replay-worker}
CURL=${CURL:-curl}
DIR=$(mktemp -d)
PORT=${REPLAY_TEST_PORT:-18181}
WPORT=${REPLAY_TEST_WORKER_PORT:-18182}
TOKEN=ci-worker-token
PID=""
WPID=""
cleanup() {
  for p in "$PID" "$WPID"; do
    if [[ -n "$p" ]] && kill -0 "$p" 2>/dev/null; then
      kill -TERM "$p" 2>/dev/null || true
      wait "$p" || true
    fi
  done
  rm -rf "$DIR"
}
trap cleanup EXIT
fail() {
  echo "FAIL: $*"
  echo "--- replay log"; tail -n 60 "$DIR/log.txt" || true
  echo "--- worker log"; tail -n 60 "$DIR/worker.txt" || true
  exit 1
}

# 20 frames of 64×32 at 50p, luma rising per frame.
python3 - "$DIR" <<'EOF'
import sys
d = sys.argv[1]
w, h = 64, 32
with open(f"{d}/clip.y4m", "wb") as f:
    f.write(f"YUV4MPEG2 W{w} H{h} F50:1 Ip A1:1 C420jpeg\n".encode())
    for i in range(20):
        f.write(b"FRAME\n" + bytes([30 + 10 * i]) * (w * h) + bytes([128]) * (w * h // 2))
EOF

start_worker() {
  WORKER_PORT="$WPORT" WORKER_TOKENS="ci:${TOKEN}" WORKER_SCRATCH_DIR="$DIR/worker" WORKER_FAKE_ENGINE=blend \
  WORKER_FAKE_DELAY_MS=150 LOG_FORMAT=json "$WORKER_BIN" >>"$DIR/worker.txt" 2>&1 &
  WPID=$!
  for _ in $(seq 1 100); do
    if "$CURL" -sf "http://127.0.0.1:${WPORT}/livez" | grep -q ok; then
      return 0
    fi
    sleep 0.05
  done
  fail "worker did not start"
}

start_replay() {
  REPLAY_FORMAT=64x32p50 REPLAY_INPUTS=1 REPLAY_CHANNELS=1 REPLAY_BUFFER_HOURS=0.01 \
  REPLAY_STORAGE_DIR="$DIR/media" REPLAY_STATE_DIR="$DIR/state" REPLAY_STORAGE_MIN_MBPS=0 REPLAY_SYNTHETIC=true \
  WEB_PORT="$PORT" NMOS_ENABLE=false NMOS_HOST_ADDRESS=10.255.0.10 MXL_DOMAIN_SCAN_PATH="$DIR/mxl" \
  MXL_OUTPUT_DOMAIN_DIR="$DIR/mxl/replay-ci" MXL_OUTPUT_DOMAIN_ID=44444444-4444-4444-4444-444444444448 HOST_ID=ci-replay \
  REPLAY_WORKERS="w1=http://127.0.0.1:${WPORT}" REPLAY_WORKER_TOKEN="$TOKEN" env "$@" "$BIN" >>"$DIR/log.txt" 2>&1 &
  PID=$!
  for _ in $(seq 1 200); do
    if "$CURL" -sf "http://127.0.0.1:${PORT}/readyz" | grep -q ready; then
      return 0
    fi
    kill -0 "$PID" 2>/dev/null || fail "replay exited before ready"
    sleep 0.1
  done
  fail "replay not ready"
}

stop_replay() {
  kill -TERM "$PID"
  wait "$PID" || true
  PID=""
}

api() { "$CURL" -sf "http://127.0.0.1:${PORT}$1"; }
field() { python3 -c 'import json,sys; d=json.load(sys.stdin); v=d
for k in sys.argv[1].split("."): v=v[k] if not isinstance(v,list) else v[int(k)]
print("null" if v is None else v)' "$1"; }

start_worker
start_replay

# The worker's health.
for _ in $(seq 1 100); do
  state=$(api /api/v2/workers | field 0.state)
  [[ "$state" == ok ]] && break
  sleep 0.1
done
[[ "$state" == ok ]] || fail "worker state $state"
api /api/v2/state/config/replay | field entity.local_jobs | grep -qx fallback || fail "status local_jobs"
api /api/v2/workers | field 0.name | grep -qx w1 || fail "status workers"
grep -q "$TOKEN" "$DIR/log.txt" && fail "the token is in the replay log"
api /api/v2/config/export | grep -q "$TOKEN" && fail "the token is in the config export"

# A clip to render.
"$CURL" -sf -X POST -H 'content-type: application/octet-stream' --data-binary "@$DIR/clip.y4m" \
  "http://127.0.0.1:${PORT}/api/v2/uploads?name=source" | grep -q '"kind":"clip"' || fail "upload"
CLIP=$(api "/api/v2/state?c=clips" | python3 -c '
import json, sys
clips = json.load(sys.stdin)["state"]["clips"]
print([c for c in clips if c["name"] == "source"][0]["id"])')

# An unknown worker: 400.
code=$("$CURL" -s -o /dev/null -w '%{http_code}' -X POST -H 'content-type: application/json' \
  -d '{"engine":"rife","speed":0.25,"where":"nobody"}' "http://127.0.0.1:${PORT}/api/v2/clips/${CLIP}/render")
[[ "$code" == 400 ]] || fail "unknown worker answered $code"

# Render on the worker; kill it in the middle, start it again.
RENDER=$("$CURL" -sf -X POST -H 'content-type: application/json' -d '{"engine":"rife","speed":0.25,"where":"auto"}' \
  "http://127.0.0.1:${PORT}/api/v2/clips/${CLIP}/render" | field job.id)
for _ in $(seq 1 200); do
  done_=$(api "/api/v2/renders" | python3 -c 'import json,sys; j=[r for r in json.load(sys.stdin) if r["id"]==sys.argv[1]][0]; print(j["frames_done"])' "$RENDER")
  (( done_ >= 15 )) && break
  sleep 0.05
done
(( done_ >= 15 )) || fail "render did not progress ($done_)"
job() { api /api/v2/renders | python3 -c 'import json,sys; j=[r for r in json.load(sys.stdin) if r["id"]==sys.argv[1]][0]; print(j[sys.argv[2]])' "$RENDER" "$1"; }
[[ "$(job where)" == w1 && "$(job worker)" == w1 ]] || fail "where/worker $(job where)/$(job worker)"
kill -KILL "$WPID"
wait "$WPID" 2>/dev/null || true
sleep 0.5
start_worker
for _ in $(seq 1 600); do
  state=$(job state)
  [[ "$state" == done || "$state" == failed ]] && break
  sleep 0.1
done
[[ "$state" == done ]] || fail "render ended $state: $(job error)"
[[ "$(job phase)" == done ]] || fail "phase $(job phase)"
TOTAL=$(job frames_total)
[[ "$(job frames_done)" == "$TOTAL" ]] || fail "frames_done $(job frames_done) of $TOTAL"
RESULT=$(job result_clip_id)
api "/api/v2/state?c=clips" | python3 -c '
import json, sys
clips = json.load(sys.stdin)["state"]["clips"]
c = [c for c in clips if c["id"] == sys.argv[1]][0]
frames = (c["out_ns"] - c["in_ns"]) // 20000000 + 1
assert frames == int(sys.argv[2]), (frames, sys.argv[2])
' "$RESULT" "$TOTAL" || fail "result clip range"
grep -q '"event":"worker_job_resubmitted"' "$DIR/log.txt" || fail "no resubmit after the worker restart"
api /metrics | grep -q 'mxl_replay_worker_jobs_total{kind="render",result="done",worker="w1"} 1' || fail "metrics"

# The result clip's stored frames, exported as they are: as many as the render made. Once on the worker (auto) and
# once here (local): the same file, byte for byte (x264 on both, docs/plans/remote-workers.md phase 2).
export_clip() {
  local id estate
  id=$("$CURL" -sf -X POST -H 'content-type: application/json' -d "{\"format\":\"mp4\",\"where\":\"$1\"}" \
    "http://127.0.0.1:${PORT}/api/v2/clips/${RESULT}/exports" | field job.id)
  for _ in $(seq 1 300); do
    estate=$(api /api/v2/exports | python3 -c 'import json,sys; print([e for e in json.load(sys.stdin) if e["id"]==sys.argv[1]][0]["state"])' "$id")
    [[ "$estate" == done || "$estate" == failed ]] && break
    sleep 0.1
  done
  echo "$id"
}
export_field() { api /api/v2/exports | python3 -c 'import json,sys; e=[e for e in json.load(sys.stdin) if e["id"]==sys.argv[1]][0]; v=e[sys.argv[2]]; print("null" if v is None else v)' "$1" "$2"; }
EXPORT=$(export_clip auto)
[[ "$(export_field "$EXPORT" state)" == done ]] || fail "remote export: $(export_field "$EXPORT" state) $(export_field "$EXPORT" error)"
[[ "$(export_field "$EXPORT" where)" == w1 && "$(export_field "$EXPORT" worker)" == w1 ]] || fail "remote export where/worker"
[[ "$(export_field "$EXPORT" phase)" == done ]] || fail "remote export phase"
[[ "$(export_field "$EXPORT" frames_total)" == "$TOTAL" ]] || fail "remote export frames $(export_field "$EXPORT" frames_total) (want $TOTAL)"
grep -q '"worker":"w1"' "$DIR/media/exports/${EXPORT}.json" || fail "the sidecar does not name the worker"
ls "$DIR/media/exports" | grep -q '\.part$' && fail "a .part is left in the archive"
api /metrics | grep -q 'mxl_replay_worker_jobs_total{kind="export",result="done",worker="w1"} 1' || fail "export metrics"
LOCAL=$(export_clip local)
[[ "$(export_field "$LOCAL" state)" == done && "$(export_field "$LOCAL" where)" == local && "$(export_field "$LOCAL" worker)" == null ]] \
  || fail "local export: $(export_field "$LOCAL" state)/$(export_field "$LOCAL" where)"
"$CURL" -sf -o "$DIR/remote.mp4" "http://127.0.0.1:${PORT}/api/v2/exports/${EXPORT}/file"
"$CURL" -sf -o "$DIR/local.mp4" "http://127.0.0.1:${PORT}/api/v2/exports/${LOCAL}/file"
cmp -s "$DIR/remote.mp4" "$DIR/local.mp4" || fail "the worker's export differs from the local one"
if command -v ffprobe >/dev/null; then
  n=$(ffprobe -v error -count_frames -select_streams v:0 -show_entries stream=nb_read_frames -of csv=p=0 "$DIR/remote.mp4")
  [[ "$n" == "$TOTAL" ]] || fail "the exported file has $n frames, not $TOTAL"
fi
# Fetched, checked and deleted on the worker: its scratch goes.
for _ in $(seq 1 50); do
  ls "$DIR/worker/jobs" 2>/dev/null | grep -q "${EXPORT}\$" || break
  sleep 0.1
done
ls "$DIR/worker/jobs" 2>/dev/null | grep -q "${EXPORT}\$" && fail "the export is still on the worker"
"$CURL" -sf "http://127.0.0.1:${WPORT}/metrics" | grep -q 'mxl_replay_worker_jobs_total{kind="export",result="done"} 1' || fail "worker export metrics"

# Cancel a render on the worker: its clip goes, the job leaves the worker.
RENDER=$("$CURL" -sf -X POST -H 'content-type: application/json' -d '{"engine":"rife","speed":0.25}' \
  "http://127.0.0.1:${PORT}/api/v2/clips/${CLIP}/render" | field job.id)
for _ in $(seq 1 100); do
  (( $(job frames_done) >= 3 )) && break
  sleep 0.05
done
RESULT=$(job result_clip_id)
code=$("$CURL" -s -o /dev/null -w '%{http_code}' -X DELETE "http://127.0.0.1:${PORT}/api/v2/renders/${RENDER}")
[[ "$code" == 200 ]] || fail "cancel answered $code"
for _ in $(seq 1 50); do
  "$CURL" -sf "http://127.0.0.1:${WPORT}/metrics" | grep -q 'mxl_replay_worker_running{kind="render"} 0' && break
  sleep 0.1
done
"$CURL" -sf "http://127.0.0.1:${WPORT}/metrics" | grep -q 'mxl_replay_worker_running{kind="render"} 0' || fail "the job still runs on the worker"
api "/api/v2/state?c=clips" | grep -q "\"${RESULT}\"" && fail "the cancelled render's clip is still there"
stop_replay

# REPLAY_LOCAL_JOBS=never with the worker down: the render stays queued.
kill -TERM "$WPID"
wait "$WPID" || true
WPID=""
start_replay REPLAY_LOCAL_JOBS=never
RENDER=$("$CURL" -sf -X POST -H 'content-type: application/json' -d '{"engine":"rife","speed":0.25}' \
  "http://127.0.0.1:${PORT}/api/v2/clips/${CLIP}/render" | field job.id)
sleep 3
[[ "$(job state)" == queued && "$(job phase)" == queued && "$(job where)" == None ]] || fail "never: $(job state)/$(job phase)/$(job where)"
api /api/v2/workers | field 0.state | grep -qx unreachable || fail "the worker is not unreachable"
api /api/v2/state/config/replay | field entity.local_jobs | grep -qx never || fail "status local_jobs never"
"$CURL" -sf -X DELETE "http://127.0.0.1:${PORT}/api/v2/renders/${RENDER}" >/dev/null
stop_replay
echo "worker ok"
