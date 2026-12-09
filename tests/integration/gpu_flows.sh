#!/usr/bin/env bash
# GPU flows (REPLAY_GPU_FLOWS, IMPLEMENTATION_PLAN.md 81 and 83) on a host with an NVIDIA GPU and Docker (NVIDIA runtime).
#
#   REPLAY_IMAGE=<the replay's image> AGENT_IMAGE=<mxl-gpu-agent 0.2 image> tests/integration/gpu_flows.sh
#
# Camera 1 from `mxl-gpu-test host-writer` (grain i: one 32-bit tag derived from i, deterministic) with the
# mxl-gpu-agent uploading it; camera 2 from `mxl-gpu-test gpu-writer --host on-demand --slots 16` (the same tags, drawn
# into its own GPU copy; host grains only on demand, else committed invalid: a GPU-only source). Replays recording
# camera 1 with a channel playing out: A with REPLAY_GPU_FLOWS=auto, B with off, C auto with VMX, D auto in 1080i25;
# E auto recording camera 2. Checks:
#   1. A records from the GPU copy (GET /api/v2/gpu-flows: inputs[0].copy grows, host small, no gaps, no re-encodes;
#      its copy grown to the 15 slots it asked for);
#   2. the frames A stored equal B's (the previews of the same 25 positions, byte for byte);
#   3. A's output GPU copy equals its host grains (mxl-gpu-test gpu-reader --verify host: host_same > 0, host_diff 0)
#      for GPU-rendered grains (live, copied on the device); so do C's (REPLAY_CODEC=vmx: rendered on the CPU, every
#      grain uploaded; its input stays on the host grains) and D's (1080i25, nothing recorded: black fields uploaded);
#   4. the agent killed mid-run: A records from the host grains without a gap (frames keep coming at the grain rate,
#      the dropped count stays 0), and from the copy again once the agent is back (a new generation, imported again);
#   5. E records the GPU-only camera from its copy only: no gap, no host grain, the writer writes no host payload
#      (host_valid 0, host_invalid at the grain rate), and E's stored frames equal B's (the same tags from RAM).
# Containers are named "${PREFIX}-*" and labelled ${LABEL}=1 (default gfr); the MXL domains live in ${DOMAIN_DIR} (created, removed after).
set -euo pipefail
REPLAY_IMAGE=${REPLAY_IMAGE:?REPLAY_IMAGE}
AGENT_IMAGE=${AGENT_IMAGE:?AGENT_IMAGE}
PREFIX=${PREFIX:-gfr}
LABEL=${LABEL:-gfr}
DOMAIN_DIR=${DOMAIN_DIR:-/dev/shm/${PREFIX}}
WORK=${WORK:-$HOME/${PREFIX}/run}
PORT_A=${PORT_A:-18351}
PORT_B=${PORT_B:-18352}
PORT_C=${PORT_C:-18353}
PORT_D=${PORT_D:-18354}
PORT_E=${PORT_E:-18355}
CAM_FLOW=5fb1e8f0-6a4a-4b8e-9f0e-0000000000c1
GPU_CAM_FLOW=5fb1e8f0-6a4a-4b8e-9f0e-0000000000c2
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
    for c in replay-a replay-b replay-c replay-d replay-e agent writer gpu-writer; do
      echo "-- ${PREFIX}-t-$c (last lines)"
      $DOCKER logs "${PREFIX}-t-$c" 2>&1 | tail -15 || true
    done
  fi
  $DOCKER ps -aq --filter "label=${LABEL}=1" --filter "name=${PREFIX}-t-" | xargs -r $DOCKER rm -f >/dev/null 2>&1 || true
  if [[ -z "${KEEP:-}" ]]; then
    sudo rm -rf "${DOMAIN_DIR:?}"/* "${WORK:?}"
  fi
}
trap cleanup EXIT
v2() { curl -sf "http://127.0.0.1:$1/api/v2/$2"; }
# A path of GET /api/v2/gpu-flows (python expression on G), e.g. g 18351 'G["inputs"][0]["copy"]'.
g() { v2 "$1" gpu-flows | python3 -c "import json,sys; G=json.load(sys.stdin); print(json.dumps($2))"; }
# Camera 1's stored frames, dropped grains and newest frame (the stats and cameras motion rows) and the read's TAI time.
cam() {
  v2 "$1" 'state?c=config&motion=stats,cameras' | python3 -c '
import json, sys
S = json.load(sys.stdin)
m = S["motion"]
row = lambda s: [r for r in m[s]["rows"] if r[0] == 1][0]
col = lambda s, c: row(s)[1 + m[s]["cols"].index(c)]
print(json.dumps({"frames": col("stats", "frames"), "dropped": col("stats", "dropped"), "newest_ns": col("cameras", "newest_ns"), "t": S["tai_ns"]}))'
}
# The config entity's gpu_flows (instance sync: the states, no counters).
synced() { v2 "$1" 'state?c=config' | python3 -c 'import json,sys; print(json.dumps(json.load(sys.stdin)["state"]["config"][0]["gpu_flows"]))'; }

cleanup
sudo install -d -o 1000 -g 1000 -m 2775 "$DOMAIN_DIR" "$DOMAIN_DIR/cams"
mkdir -p "$WORK"
for r in a b c d e; do sudo install -d -o 1000 -g 1000 "$WORK/$r/state" "$WORK/$r/media"; done
echo "{\"id\":\"${CAM_DOMAIN_ID}\",\"label\":\"gpu-flows test cameras\"}" | sudo -u "#1000" tee "$DOMAIN_DIR/cams/domain_def.json" >/dev/null
for r in a b c d e; do
  flow=$CAM_FLOW
  [[ $r == e ]] && flow=$GPU_CAM_FLOW
  echo "[{\"camera\":1,\"phase\":1,\"video\":true,\"active\":true,\"domain_id\":\"${CAM_DOMAIN_ID}\",\"flow_id\":\"${flow}\",\"sender_id\":\"\",\"state\":\"waiting\"}]" |
    sudo -u "#1000" tee "$WORK/$r/state/routes.json" >/dev/null
done

say "camera: mxl-gpu-test host-writer, 1080p50; agent on the camera domain"
$DOCKER run -d --name "${PREFIX}-t-writer" --label "${LABEL}=1" --user 1000:1000 -v "$DOMAIN_DIR:/mxg" \
  --entrypoint /opt/mxl-gpu/bin/mxl-gpu-test "$AGENT_IMAGE" host-writer --domain /mxg/cams --flow "$CAM_FLOW" --name cam1 >/dev/null
start_agent() {
  $DOCKER run -d --name "${PREFIX}-t-agent" --label "${LABEL}=1" "${GPU[@]}" --user 1000:1000 -v "$DOMAIN_DIR:/mxg" \
    "$AGENT_IMAGE" --domain /mxg/cams --stats-s 5 >/dev/null
}
start_agent
say "GPU-only camera: mxl-gpu-test gpu-writer --host on-demand --slots 16 (its own GPU copy, host grains on demand)"
$DOCKER run -d --name "${PREFIX}-t-gpu-writer" --label "${LABEL}=1" "${GPU[@]}" --user 1000:1000 -v "$DOMAIN_DIR:/mxg" \
  --entrypoint /opt/mxl-gpu/bin/mxl-gpu-test "$AGENT_IMAGE" gpu-writer --domain /mxg/cams --flow "$GPU_CAM_FLOW" --host on-demand --slots 16 \
  --name cam2 >/dev/null

replay() { # replay <name> <port> <REPLAY_GPU_FLOWS> [more docker run options]
  local name=$1 port=$2 flows=$3
  shift 3
  $DOCKER run -d --name "${PREFIX}-t-replay-$name" --label "${LABEL}=1" "${GPU[@]}" --network host --user 1000:1000 \
    -v "$DOMAIN_DIR:/mxl" -v "$WORK/$name/state:/config" -v "$WORK/$name/media:/data" \
    -e REPLAY_GPU_FLOWS="$flows" -e REPLAY_INPUTS=1 -e REPLAY_CHANNELS=1 -e REPLAY_FORMAT=1080p50 -e REPLAY_BUFFER_HOURS=0.02 \
    -e REPLAY_STORAGE_DIR=/data -e REPLAY_STATE_DIR=/config -e REPLAY_STORAGE_MIN_MBPS=0 -e CAM1_AUDIO=false \
    -e MXL_DOMAIN_SCAN_PATH=/mxl -e MXL_OUTPUT_DOMAIN_DIR="/mxl/replay-$name" \
    -e MXL_OUTPUT_DOMAIN_ID="5fb1e8f0-6a4a-4b8e-9f0e-0000000000$(printf '%x' "'$name")" \
    -e NMOS_ENABLE=false -e NMOS_SEED="${PREFIX}-gpu-flows-$name" -e NMOS_HOST_ADDRESS="$HOST_ADDRESS" -e HOST_ID="${PREFIX}-$name" \
    -e WEB_PORT="$port" -e NMOS_PORT="$((port + 100))" -e LOG_FORMAT=json "$@" \
    "$REPLAY_IMAGE" >/dev/null
}
say "replays: A (REPLAY_GPU_FLOWS=auto) on :$PORT_A, B (off) on :$PORT_B, C (auto, vmx) on :$PORT_C, D (auto, 1080i25) on :$PORT_D, E (auto, GPU-only camera) on :$PORT_E"
replay a "$PORT_A" auto
replay b "$PORT_B" off
replay c "$PORT_C" auto -e REPLAY_CODEC=vmx
replay d "$PORT_D" auto -e REPLAY_FORMAT=1080i25
replay e "$PORT_E" auto
for port in "$PORT_A" "$PORT_B" "$PORT_C" "$PORT_D" "$PORT_E"; do
  for _ in $(seq 1 120); do
    curl -sf "http://127.0.0.1:${port}/livez" >/dev/null 2>&1 && break
    sleep 0.5
  done
  curl -sf "http://127.0.0.1:${port}/livez" >/dev/null
done
sleep 12

say "1. recording from the GPU copy"
A=$(g "$PORT_A" 'G')
echo "A gpu_flows: $A"
check "A: gpu_flows on" 'J["state"]=="on"' "$A"
check "A: input on, recorded from the copy, no gap, nothing encoded twice" \
  'J["inputs"][0]["state"]=="on" and J["inputs"][0]["copy"]>250 and J["inputs"][0]["gaps"]==0 and J["inputs"][0]["reencodes"]==0' "$A"
check "A: asked for 300 ms (15 slots) and the agent grew its copy to them" 'J["inputs"][0]["wanted_slots"]==15 and J["inputs"][0]["slots"]>=15' "$A"
check "A: output publishes a GPU copy" 'J["outputs"][0]["state"]=="on"' "$A"
check "A: the recording budget was measured" 'J["record_capacity"]["state"] in ("ok","tight") and J["record_capacity"]["grains_per_s"]>50' "$A"
check "A: instance sync has the states (config.gpu_flows), without counters" \
  'J["state"]=="on" and J["inputs"][0]["state"]=="on" and "copy" not in J["inputs"][0]' "$(synced "$PORT_A")"
B=$(g "$PORT_B" 'G')
echo "B gpu_flows: $B"
check "B: gpu_flows off, nothing listed" 'J["state"]=="off" and J["inputs"]==[] and J["outputs"]==[]' "$B"
R="{\"b_copies\":$(sudo find "$DOMAIN_DIR/replay-b" -name '.mxl-gpu' | wc -l),\"a_copies\":$(sudo find "$DOMAIN_DIR/replay-a" -name '.mxl-gpu' | wc -l)}"
check "B: no GPU copy of its outputs (off: nothing written), A has one" 'J["b_copies"]==0 and J["a_copies"]==1' "$R"
echo "A camera 1: $(cam "$PORT_A")"
echo "B camera 1: $(cam "$PORT_B")"

say "2. stored frames A (from the GPU copy) vs B (from the host grains)"
# compare <port X> <port Y> <label>: the previews of 25 consecutive positions, 2 s before the older newest frame.
compare() {
  local nx ny at same=0 differ=0 missing=0 distinct="" ha hb t
  nx=$(cam "$1" | python3 -c 'import json,sys; print(json.load(sys.stdin)["newest_ns"])')
  ny=$(cam "$2" | python3 -c 'import json,sys; print(json.load(sys.stdin)["newest_ns"])')
  at=$(( (nx < ny ? nx : ny) - 2000000000 ))
  for k in $(seq 0 24); do
    t=$((at - k * 20000000))
    ha=$(curl -sf "http://127.0.0.1:$1/api/v2/cameras/1/preview.jpg?tai_ns=$t" | sha256sum | cut -c1-16)
    hb=$(curl -sf "http://127.0.0.1:$2/api/v2/cameras/1/preview.jpg?tai_ns=$t" | sha256sum | cut -c1-16)
    if [[ "$ha" == e3b0c44298fc1c14 || "$hb" == e3b0c44298fc1c14 ]]; then missing=$((missing + 1))
    elif [[ "$ha" == "$hb" ]]; then same=$((same + 1)); distinct="$distinct $ha"
    else differ=$((differ + 1)); echo "  differs at $t: $ha $hb"; fi
  done
  local n
  n=$(echo "$distinct" | tr ' ' '\n' | sort -u | grep -c . || true)
  R="{\"same\":$same,\"differ\":$differ,\"missing\":$missing,\"distinct\":$n}"
  echo "previews of 25 positions: $R"
  check "$3: the stored frames are equal" 'J["same"]>=24 and J["differ"]==0' "$R"
  check "$3: and they are 25 different pictures" 'J["distinct"]>=24' "$R"
}
compare "$PORT_A" "$PORT_B" "A vs B"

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
  timeout "$3" $DOCKER run --rm --name "${PREFIX}-t-verify" --label "${LABEL}=1" "${GPU[@]}" --user 1000:1000 -v "$DOMAIN_DIR:/mxg" \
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
OUT_BEFORE=$(g "$PORT_A" 'G["outputs"][0]')
V=$(verify_output a live 12)
OUT_AFTER=$(g "$PORT_A" 'G["outputs"][0]')
echo "gpu-reader --verify host: $V"
echo "A output counters before: $OUT_BEFORE"
echo "A output counters after:  $OUT_AFTER"
check "every GPU grain read equals its host grain" 'J["host_same"]>250 and J["host_diff"]==0 and J["corrupt"]==0' "$V"
D=$(python3 -c "import json,sys; a=json.loads(sys.argv[1]); b=json.loads(sys.argv[2]); print(json.dumps({k:b[k]-a[k] for k in ('device','upload','skipped','failed')}))" "$OUT_BEFORE" "$OUT_AFTER")
echo "written meanwhile: $D"
check "copied on the device while the reader read" 'J["device"]>250 and J["failed"]==0' "$D"

uploaded() { # uploaded <replay> <port> <label> <min grains>: the output's GPU copy when its grains are uploaded
  local before after v d
  before=$(g "$2" 'G["outputs"][0]')
  v=$(verify_output "$1" "$3" 10)
  after=$(g "$2" 'G["outputs"][0]')
  echo "gpu-reader --verify host: $v"
  d=$(python3 -c "import json,sys; a=json.loads(sys.argv[1]); b=json.loads(sys.argv[2]); print(json.dumps({k:b[k]-a[k] for k in ('device','upload','skipped','failed')}))" "$before" "$after")
  echo "written meanwhile: $d"
  check "$3: every GPU grain read equals its host grain" "J['host_same']>$4 and J['host_diff']==0 and J['corrupt']==0" "$v"
  check "$3: uploaded" "J['upload']>$4 and J['device']==0 and J['failed']==0" "$d"
}
say "3b. C (REPLAY_CODEC=vmx): rendered on the CPU, uploaded"
C=$(g "$PORT_C" 'G')
echo "C gpu_flows: $C"
check "C: input on the host grains (cpu)" 'J["inputs"][0]["state"]=="host" and J["inputs"][0]["reason"]=="cpu" and J["inputs"][0]["copy"]==0' "$C"
uploaded c "$PORT_C" "vmx" 250

say "3c. D (1080i25, its input not recordable): black fields uploaded"
echo "D gpu_flows: $(g "$PORT_D" 'G')"
uploaded d "$PORT_D" "interlaced" 250

say "4. the agent killed mid-run, then started again"
snap() { python3 -c 'import json,sys; c=json.loads(sys.argv[1]); c["in"]=json.loads(sys.argv[2]); print(json.dumps(c))' "$(cam "$1")" "$(g "$1" 'G["inputs"][0]')"; }
before=$(snap "$PORT_A")
$DOCKER kill "${PREFIX}-t-agent" >/dev/null
$DOCKER rm -f "${PREFIX}-t-agent" >/dev/null
sleep 6
mid=$(snap "$PORT_A")
start_agent
sleep 8
after=$(snap "$PORT_A")
echo "before: $before"
echo "killed: $mid"
echo "back:   $after"
R=$(python3 - "$before" "$mid" "$after" <<'EOF'
import json, sys
b, m, a = (json.loads(x) for x in sys.argv[1:])
def rate(x, y):  # recorded frames per grain over the interval (the ring is not full yet: 0.02 h)
    return (y["frames"] - x["frames"]) / ((y["t"] - x["t"]) / 20e6)
print(json.dumps({
    "killed_host": m["in"]["host"] - b["in"]["host"], "killed_gpu": m["in"]["copy"] - b["in"]["copy"],
    "killed_rate": round(rate(b, m), 3), "killed_dropped": m["dropped"] - b["dropped"], "killed_state": m["in"]["state"],
    "back_gpu": a["in"]["copy"] - m["in"]["copy"], "back_rate": round(rate(m, a), 3), "back_dropped": a["dropped"] - m["dropped"],
    "back_state": a["in"]["state"], "imports": a["in"]["imports"], "generation": [b["in"]["generation"], a["in"]["generation"]],
    "gaps": a["in"]["gaps"] - b["in"]["gaps"], "reencodes": a["in"]["reencodes"]}))
EOF
)
echo "$R"
check "agent gone: recorded from the host grains at the grain rate, nothing dropped" \
  'J["killed_host"]>200 and J["killed_rate"]>0.98 and J["killed_dropped"]==0 and J["killed_state"]=="fallback"' "$R"
check "agent back: from the GPU copy again, a new generation imported" \
  'J["back_gpu"]>200 and J["back_rate"]>0.98 and J["back_dropped"]==0 and J["back_state"]=="on" and J["imports"]>=2 and J["generation"][1]>J["generation"][0]' "$R"
check "agent gone and back: no gap, nothing encoded twice" 'J["gaps"]==0 and J["reencodes"]==0' "$R"

say "5. E: the GPU-only camera (gpu-writer, host grains on demand) recorded from its copy only"
e0=$(snap "$PORT_E")
w0=$($DOCKER logs "${PREFIX}-t-gpu-writer" 2>&1 | wc -l)
sleep 10
e1=$(snap "$PORT_E")
WR=$($DOCKER logs "${PREFIX}-t-gpu-writer" 2>&1 | tail -n +"$((w0 + 1))" | python3 -c '
import json, sys
t = {"published": 0, "host_valid": 0, "host_invalid": 0, "seconds": 0}
for line in sys.stdin:
    try:
        e = json.loads(line[line.find("{"):])
    except Exception:
        continue
    if "published" in e:
        t["seconds"] += 1
        for k in ("published", "host_valid", "host_invalid"):
            t[k] += e.get(k, 0)
print(json.dumps(t))')
echo "E gpu_flows input: $(g "$PORT_E" 'G["inputs"][0]')"
echo "the GPU-only writer meanwhile: $WR"
R=$(python3 - "$e0" "$e1" <<'EOF2'
import json, sys
a, b = (json.loads(x) for x in sys.argv[1:])
print(json.dumps({"copy": b["in"]["copy"] - a["in"]["copy"], "host": b["in"]["host"] - a["in"]["host"], "gaps": b["in"]["gaps"],
                  "reencodes": b["in"]["reencodes"], "dropped": b["dropped"] - a["dropped"], "state": b["in"]["state"],
                  "want_host": b["in"]["want_host"], "rate": round((b["frames"] - a["frames"]) / ((b["t"] - a["t"]) / 20e6), 3)}))
EOF2
)
echo "$R"
check "E: every grain from the copy, at the grain rate; no host grain, no gap" \
  'J["state"]=="on" and J["copy"]>450 and J["host"]==0 and J["gaps"]==0 and J["reencodes"]==0 and J["dropped"]==0 and J["rate"]>0.98 and not J["want_host"]' "$R"
check "E: the writer wrote no host payload meanwhile (host grains committed invalid)" \
  'J["seconds"]>=8 and J["host_valid"]==0 and J["host_invalid"]>=400' "$WR"
compare "$PORT_E" "$PORT_B" "E (GPU-only camera, from its copy) vs B (host-writer camera, from RAM)"

say "publish time per output grain (playout_seconds, stage publish; A copies into its GPU copy while read)"
for port in "$PORT_A" "$PORT_B" "$PORT_C" "$PORT_E"; do
  curl -sf "http://127.0.0.1:${port}/metrics" | python3 -c '
import sys, re
v = {}
for line in sys.stdin:
    m = re.match(r"mxl_replay_playout_seconds_(sum|count)\{channel=\"1\",stage=\"publish\"\} (\S+)", line)
    if m: v[m.group(1)] = float(m.group(2))
print("  :'"$port"' %d grains, %.3f ms average" % (v.get("count", 0), 1000 * v.get("sum", 0) / max(1, v.get("count", 1))))'
done

say "logs (gpu_flow events of A)"
$DOCKER logs "${PREFIX}-t-replay-a" 2>&1 | grep -E '"event":"(gpu_flow|record_capacity|recording_gap|recording_caught_up)' | head -20 || true
say "logs (gpu_flow events of E)"
$DOCKER logs "${PREFIX}-t-replay-e" 2>&1 | grep -E '"event":"(gpu_flow|record_capacity|recording_gap|recording_caught_up)' | head -20 || true
if [[ $FAIL -ne 0 ]]; then
  say "FAILED"
  $DOCKER logs "${PREFIX}-t-replay-a" 2>&1 | tail -30
  exit 1
fi
say "all checks passed"
