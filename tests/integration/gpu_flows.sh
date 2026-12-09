#!/usr/bin/env bash
# GPU flows (REPLAY_GPU_FLOWS, IMPLEMENTATION_PLAN.md 81) on a host with an NVIDIA GPU and Docker (NVIDIA runtime).
#
#   REPLAY_IMAGE=<the replay's image> AGENT_IMAGE=<mxl-gpu-agent 0.1.0 image> tests/integration/gpu_flows.sh
#
# A camera flow from `mxl-gpu-test host-writer` (grain i: one 32-bit tag derived from i, deterministic), the
# mxl-gpu-agent uploading it, and two replays recording it with a channel playing out: A with REPLAY_GPU_FLOWS=auto,
# B with off. Checks:
#   1. A records from the GPU copy (status gpu_flows.inputs[0].gpu grows, host/fallback stay small);
#   2. the frames A stored equal B's (the previews of the same 25 positions, byte for byte);
#   3. A's output GPU copy equals its host grains (mxl-gpu-test gpu-reader --verify host: host_same > 0, host_diff 0)
#      for GPU-rendered grains (live, copied on the device); so do C's (REPLAY_CODEC=vmx: rendered on the CPU, every
#      grain uploaded; its input stays on the host grains) and D's (1080i25, nothing recorded: black fields uploaded);
#   4. the agent killed mid-run: A records from the host grains without a gap (frames keep coming at the grain rate,
#      record_dropped stays 0), and from the copy again once the agent is back (a new generation, imported again).
# Containers are named "${PREFIX}-*" and labelled gfr=1; the MXL domains live in ${DOMAIN_DIR} (created, removed after).
set -euo pipefail
REPLAY_IMAGE=${REPLAY_IMAGE:?REPLAY_IMAGE}
AGENT_IMAGE=${AGENT_IMAGE:?AGENT_IMAGE}
PREFIX=${PREFIX:-gfr}
DOMAIN_DIR=${DOMAIN_DIR:-/dev/shm/${PREFIX}}
WORK=${WORK:-$HOME/${PREFIX}/run}
PORT_A=${PORT_A:-18351}
PORT_B=${PORT_B:-18352}
PORT_C=${PORT_C:-18353}
PORT_D=${PORT_D:-18354}
CAM_FLOW=5fb1e8f0-6a4a-4b8e-9f0e-0000000000c1
CAM_DOMAIN_ID=5fb1e8f0-6a4a-4b8e-9f0e-0000000000d1
DOCKER=${DOCKER:-sudo docker}
HOST_ADDRESS=$(ip -4 -o addr show scope global 2>/dev/null | awk '{print $4}' | cut -d/ -f1 | head -n 1 || true)
HOST_ADDRESS=${HOST_ADDRESS:-10.255.0.10}
GPU=(--runtime nvidia --gpus all -e NVIDIA_DRIVER_CAPABILITIES=compute,video,utility)
FAIL=0

say() { printf '\n== %s\n' "$*"; }
check() { # check <description> <python condition on the variables passed as JSON in $J>
  if python3 -c "import json,sys; J=json.loads(sys.argv[1]); sys.exit(0 if ($2) else 1)" "$3"; then
    echo "ok   $1"
  else
    echo "FAIL $1 ($3)"
    FAIL=1
  fi
}
cleanup() {
  local code=$?
  if [[ $code -ne 0 ]]; then
    for c in replay-a replay-b replay-c replay-d agent writer; do
      echo "-- ${PREFIX}-t-$c (last lines)"
      $DOCKER logs "${PREFIX}-t-$c" 2>&1 | tail -15 || true
    done
  fi
  $DOCKER ps -aq --filter "label=gfr=1" --filter "name=${PREFIX}-t-" | xargs -r $DOCKER rm -f >/dev/null 2>&1 || true
  if [[ -z "${KEEP:-}" ]]; then
    sudo rm -rf "${DOMAIN_DIR:?}"/* "${WORK:?}"
  fi
}
trap cleanup EXIT
status() { curl -sf "http://127.0.0.1:$1/api/v1/status"; }
# A path of the status JSON (python expression on S), e.g. j 18351 'S["gpu_flows"]["inputs"][0]["gpu"]'.
j() { status "$1" | python3 -c "import json,sys; S=json.load(sys.stdin); print(json.dumps($2))"; }

cleanup
sudo install -d -o 1000 -g 1000 -m 2775 "$DOMAIN_DIR" "$DOMAIN_DIR/cams"
mkdir -p "$WORK"
for r in a b c d; do sudo install -d -o 1000 -g 1000 "$WORK/$r/state" "$WORK/$r/media"; done
echo "{\"id\":\"${CAM_DOMAIN_ID}\",\"label\":\"gpu-flows test cameras\"}" | sudo -u "#1000" tee "$DOMAIN_DIR/cams/domain_def.json" >/dev/null
for r in a b c d; do
  echo "[{\"camera\":1,\"phase\":1,\"video\":true,\"active\":true,\"domain_id\":\"${CAM_DOMAIN_ID}\",\"flow_id\":\"${CAM_FLOW}\",\"sender_id\":\"\",\"state\":\"waiting\"}]" |
    sudo -u "#1000" tee "$WORK/$r/state/routes.json" >/dev/null
done

say "camera: mxl-gpu-test host-writer, 1080p50; agent on the camera domain"
$DOCKER run -d --name "${PREFIX}-t-writer" --label gfr=1 --user 1000:1000 -v "$DOMAIN_DIR:/mxg" \
  --entrypoint /opt/mxl-gpu/bin/mxl-gpu-test "$AGENT_IMAGE" host-writer --domain /mxg/cams --flow "$CAM_FLOW" --name cam1 >/dev/null
start_agent() {
  $DOCKER run -d --name "${PREFIX}-t-agent" --label gfr=1 "${GPU[@]}" --user 1000:1000 -v "$DOMAIN_DIR:/mxg" \
    "$AGENT_IMAGE" --domain /mxg/cams --stats-s 5 >/dev/null
}
start_agent

replay() { # replay <name> <port> <REPLAY_GPU_FLOWS> [more docker run options]
  local name=$1 port=$2 flows=$3
  shift 3
  $DOCKER run -d --name "${PREFIX}-t-replay-$name" --label gfr=1 "${GPU[@]}" --network host --user 1000:1000 \
    -v "$DOMAIN_DIR:/mxl" -v "$WORK/$name/state:/config" -v "$WORK/$name/media:/data" \
    -e REPLAY_GPU_FLOWS="$flows" -e REPLAY_INPUTS=1 -e REPLAY_CHANNELS=1 -e REPLAY_FORMAT=1080p50 -e REPLAY_BUFFER_HOURS=0.02 \
    -e REPLAY_STORAGE_DIR=/data -e REPLAY_STATE_DIR=/config -e REPLAY_STORAGE_MIN_MBPS=0 -e CAM1_AUDIO=false \
    -e MXL_DOMAIN_SCAN_PATH=/mxl -e MXL_OUTPUT_DOMAIN_DIR="/mxl/replay-$name" \
    -e MXL_OUTPUT_DOMAIN_ID="5fb1e8f0-6a4a-4b8e-9f0e-0000000000$(printf '%x' "'$name")" \
    -e NMOS_ENABLE=false -e NMOS_SEED="${PREFIX}-gpu-flows-$name" -e NMOS_HOST_ADDRESS="$HOST_ADDRESS" -e HOST_ID="${PREFIX}-$name" \
    -e WEB_PORT="$port" -e NMOS_PORT="$((port + 100))" -e LOG_FORMAT=json "$@" \
    "$REPLAY_IMAGE" >/dev/null
}
say "replays: A (REPLAY_GPU_FLOWS=auto) on :$PORT_A, B (off) on :$PORT_B, C (auto, vmx) on :$PORT_C, D (auto, 1080i25) on :$PORT_D"
replay a "$PORT_A" auto
replay b "$PORT_B" off
replay c "$PORT_C" auto -e REPLAY_CODEC=vmx
replay d "$PORT_D" auto -e REPLAY_FORMAT=1080i25
for port in "$PORT_A" "$PORT_B" "$PORT_C" "$PORT_D"; do
  for _ in $(seq 1 120); do
    curl -sf "http://127.0.0.1:${port}/livez" >/dev/null 2>&1 && break
    sleep 0.5
  done
  curl -sf "http://127.0.0.1:${port}/livez" >/dev/null
done
sleep 12

say "1. recording from the GPU copy"
A=$(j "$PORT_A" 'S["gpu_flows"]')
echo "A gpu_flows: $A"
check "A: gpu_flows on" 'J["state"]=="on"' "$A"
check "A: input on, recorded from the copy" 'J["inputs"][0]["state"]=="on" and J["inputs"][0]["gpu"]>250 and J["inputs"][0]["fallback"]<=2' "$A"
check "A: output publishes a GPU copy" 'J["outputs"][0]["state"]=="on"' "$A"
B=$(j "$PORT_B" 'S["gpu_flows"]')
echo "B gpu_flows: $B"
check "B: gpu_flows off, nothing listed" 'J["state"]=="off" and J["inputs"]==[] and J["outputs"]==[]' "$B"
R="{\"b_copies\":$(sudo find "$DOMAIN_DIR/replay-b" -name '.mxl-gpu' | wc -l),\"a_copies\":$(sudo find "$DOMAIN_DIR/replay-a" -name '.mxl-gpu' | wc -l)}"
check "B: no GPU copy of its outputs (off: nothing written), A has one" 'J["b_copies"]==0 and J["a_copies"]==1' "$R"
CAMS=$(j "$PORT_A" '[S["cameras"][0][k] for k in ("frames","dropped","recording")]')
echo "A camera 1 frames, dropped, recording: $CAMS"
echo "B camera 1 frames, dropped, recording: $(j "$PORT_B" '[S["cameras"][0][k] for k in ("frames","dropped","recording")]')"

say "2. stored frames A (from the GPU copy) vs B (from the host grains)"
NEWEST=$(j "$PORT_B" 'S["cameras"][0]["newest_ns"]')
NEWEST_A=$(j "$PORT_A" 'S["cameras"][0]["newest_ns"]')
AT=$(( (NEWEST < NEWEST_A ? NEWEST : NEWEST_A) - 2000000000 ))
same=0; differ=0; missing=0; distinct=""
for k in $(seq 0 24); do
  t=$((AT - k * 20000000))
  ha=$(curl -sf "http://127.0.0.1:${PORT_A}/api/v1/cameras/1/preview.jpg?tai_ns=$t" | sha256sum | cut -c1-16)
  hb=$(curl -sf "http://127.0.0.1:${PORT_B}/api/v1/cameras/1/preview.jpg?tai_ns=$t" | sha256sum | cut -c1-16)
  if [[ "$ha" == e3b0c44298fc1c14 || "$hb" == e3b0c44298fc1c14 ]]; then missing=$((missing + 1))
  elif [[ "$ha" == "$hb" ]]; then same=$((same + 1)); distinct="$distinct $ha"
  else differ=$((differ + 1)); echo "  differs at $t: $ha $hb"; fi
done
ndistinct=$(echo "$distinct" | tr ' ' '\n' | sort -u | grep -c . || true)
R="{\"same\":$same,\"differ\":$differ,\"missing\":$missing,\"distinct\":$ndistinct}"
echo "previews of 25 positions: $R"
check "A's stored frames equal B's" 'J["same"]>=24 and J["differ"]==0' "$R"
check "and they are 25 different pictures" 'J["distinct"]>=24' "$R"

out_flow() { # the video flow of channel 1 in replay $1's output domain
python3 - "$DOMAIN_DIR/replay-$1" <<'EOF'
import json, os, sys
d = sys.argv[1]
for name in os.listdir(d):
    if name.endswith(".mxl-flow"):
        try:
            f = json.load(open(os.path.join(d, name, "flow_def.json")))
        except Exception:
            continue
        if f.get("media_type") == "video/v210" and ":Video" in json.dumps(f.get("tags", {})):
            print(f["id"]); break
EOF
}
echo "A's channel 1 output video flow: $(out_flow a)"
verify_output() { # verify_output <replay> <label> <seconds>
  $DOCKER rm -f "${PREFIX}-t-verify" >/dev/null 2>&1 || true
  timeout "$3" $DOCKER run --rm --name "${PREFIX}-t-verify" --label gfr=1 "${GPU[@]}" --user 1000:1000 -v "$DOMAIN_DIR:/mxg" \
    --entrypoint /opt/mxl-gpu/bin/mxl-gpu-test "$AGENT_IMAGE" gpu-reader --domain "/mxg/replay-$1" --flow "$(out_flow "$1")" --verify host \
    >"$WORK/verify-$2.log" 2>&1 || true
  $DOCKER rm -f "${PREFIX}-t-verify" >/dev/null 2>&1 || true
  python3 - "$WORK/verify-$2.log" <<'EOF'
import json, sys
t = {"dev_ok": 0, "fb_ok": 0, "host_same": 0, "host_diff": 0, "missed": 0, "corrupt": 0}
for line in open(sys.argv[1]):
    try:
        e = json.loads(line)
    except Exception:
        continue
    for k in t:
        t[k] += e.get(k, 0)
print(json.dumps(t))
EOF
}

say "3a. A's output GPU copy vs its host grains: channel live (GPU-rendered, copied on the device)"
OUT_BEFORE=$(j "$PORT_A" 'S["gpu_flows"]["outputs"][0]')
V=$(verify_output a live 12)
OUT_AFTER=$(j "$PORT_A" 'S["gpu_flows"]["outputs"][0]')
echo "gpu-reader --verify host: $V"
echo "A output counters before: $OUT_BEFORE"
echo "A output counters after:  $OUT_AFTER"
check "every GPU grain read equals its host grain" 'J["host_same"]>250 and J["host_diff"]==0 and J["corrupt"]==0' "$V"
D=$(python3 -c "import json,sys; a=json.loads(sys.argv[1]); b=json.loads(sys.argv[2]); print(json.dumps({k:b[k]-a[k] for k in ('device','upload','skipped','failed')}))" "$OUT_BEFORE" "$OUT_AFTER")
echo "written meanwhile: $D"
check "copied on the device while the reader read" 'J["device"]>250 and J["failed"]==0' "$D"

uploaded() { # uploaded <replay> <port> <label> <min grains>: the output's GPU copy when its grains are uploaded
  local before after v d
  before=$(j "$2" 'S["gpu_flows"]["outputs"][0]')
  v=$(verify_output "$1" "$3" 10)
  after=$(j "$2" 'S["gpu_flows"]["outputs"][0]')
  echo "gpu-reader --verify host: $v"
  d=$(python3 -c "import json,sys; a=json.loads(sys.argv[1]); b=json.loads(sys.argv[2]); print(json.dumps({k:b[k]-a[k] for k in ('device','upload','skipped','failed')}))" "$before" "$after")
  echo "written meanwhile: $d"
  check "$3: every GPU grain read equals its host grain" "J['host_same']>$4 and J['host_diff']==0 and J['corrupt']==0" "$v"
  check "$3: uploaded" "J['upload']>$4 and J['device']==0 and J['failed']==0" "$d"
}
say "3b. C (REPLAY_CODEC=vmx): rendered on the CPU, uploaded"
C=$(j "$PORT_C" 'S["gpu_flows"]')
echo "C gpu_flows: $C"
check "C: input on the host grains (cpu)" 'J["inputs"][0]["state"]=="host" and J["inputs"][0]["reason"]=="cpu" and J["inputs"][0]["gpu"]==0' "$C"
uploaded c "$PORT_C" "vmx" 250

say "3c. D (1080i25, its input not recordable): black fields uploaded"
echo "D gpu_flows: $(j "$PORT_D" 'S["gpu_flows"]')"
uploaded d "$PORT_D" "interlaced" 250

say "4. the agent killed mid-run, then started again"
before=$(j "$PORT_A" '{"in":S["gpu_flows"]["inputs"][0],"frames":S["cameras"][0]["frames"],"dropped":S["cameras"][0]["dropped"],"t":S["tai_ns"]}')
$DOCKER kill "${PREFIX}-t-agent" >/dev/null
$DOCKER rm -f "${PREFIX}-t-agent" >/dev/null
sleep 6
mid=$(j "$PORT_A" '{"in":S["gpu_flows"]["inputs"][0],"frames":S["cameras"][0]["frames"],"dropped":S["cameras"][0]["dropped"],"t":S["tai_ns"]}')
start_agent
sleep 8
after=$(j "$PORT_A" '{"in":S["gpu_flows"]["inputs"][0],"frames":S["cameras"][0]["frames"],"dropped":S["cameras"][0]["dropped"],"t":S["tai_ns"]}')
echo "before: $before"
echo "killed: $mid"
echo "back:   $after"
R=$(python3 - "$before" "$mid" "$after" <<'EOF'
import json, sys
b, m, a = (json.loads(x) for x in sys.argv[1:])
def rate(x, y):  # recorded frames per grain over the interval (the ring is not full yet: 0.02 h)
    return (y["frames"] - x["frames"]) / ((y["t"] - x["t"]) / 20e6)
print(json.dumps({
    "killed_host": m["in"]["host"] - b["in"]["host"], "killed_gpu": m["in"]["gpu"] - b["in"]["gpu"],
    "killed_rate": round(rate(b, m), 3), "killed_dropped": m["dropped"] - b["dropped"], "killed_state": m["in"]["state"],
    "back_gpu": a["in"]["gpu"] - m["in"]["gpu"], "back_rate": round(rate(m, a), 3), "back_dropped": a["dropped"] - m["dropped"],
    "back_state": a["in"]["state"], "imports": a["in"]["imports"], "generation": [b["in"]["generation"], a["in"]["generation"]],
    "fallback": a["in"]["fallback"]}))
EOF
)
echo "$R"
check "agent gone: recorded from the host grains at the grain rate, nothing dropped" \
  'J["killed_host"]>200 and J["killed_rate"]>0.98 and J["killed_dropped"]==0 and J["killed_state"]=="fallback"' "$R"
check "agent back: from the GPU copy again, a new generation imported" \
  'J["back_gpu"]>200 and J["back_rate"]>0.98 and J["back_dropped"]==0 and J["back_state"]=="on" and J["imports"]>=2 and J["generation"][1]>J["generation"][0]' "$R"

say "publish time per output grain (playout_seconds, stage publish; A copies into its GPU copy while read)"
for port in "$PORT_A" "$PORT_B" "$PORT_C"; do
  curl -sf "http://127.0.0.1:${port}/metrics" | python3 -c '
import sys, re
v = {}
for line in sys.stdin:
    m = re.match(r"mxl_replay_playout_seconds_(sum|count)\{channel=\"1\",stage=\"publish\"\} (\S+)", line)
    if m: v[m.group(1)] = float(m.group(2))
print("  :'"$port"' %d grains, %.3f ms average" % (v.get("count", 0), 1000 * v.get("sum", 0) / max(1, v.get("count", 1))))'
done

say "logs (gpu_flow events of A)"
$DOCKER logs "${PREFIX}-t-replay-a" 2>&1 | grep -E '"event":"gpu_flow' | head -20 || true
if [[ $FAIL -ne 0 ]]; then
  say "FAILED"
  $DOCKER logs "${PREFIX}-t-replay-a" 2>&1 | tail -30
  exit 1
fi
say "all checks passed"
