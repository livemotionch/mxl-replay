#!/usr/bin/env python3
"""mxl-replay gpu-flows-2 stall test (IMPLEMENTATION_PLAN.md 83), on lm-ob1-io1.

One run = 8 cameras 1080p50 + one replay (8 inputs recorded, ch1 live on camera 1, ch2 slow motion 0.5 interpolated)
with REPLAY_GPU_FLOWS=auto or off. A GPU stall is forced inside the replay's own CUDA context (libgpustall.so,
LD_PRELOAD: every SM held by a busy kernel for N ms; an external busy process is only time-sliced against the replay,
about 4 ms) at each length of --stalls, --reps times, --gap s apart. Measured per stall: grains lost per camera
(recording_gap runs whose grains fall in the stall's window), the recorder's catch-up (recording_caught_up: ms, most
grains behind), and the outputs' lateness (outlat on both channels: when each output grain became readable after its
time).

    python3 stall.py --mode auto|off|gpuonly [--stalls 0,100,250,400] [--reps 3] [--gap 6] [--out stall.jsonl]

Tools: tests/gpu_stall/build.sh (libgpustall.so and outlat next to this script).
cameras: auto, off: mxl-gpu-test host-writer (+ mxl-gpu-agent for auto); gpuonly (auto): gpu-writer --host on-demand
--slots 16 (native GPU copies, host grains on demand). Containers grr-*, label grr=1, domain /dev/shm/grr.
"""
import argparse, calendar, json, os, re, subprocess, sys, time, urllib.request, uuid

REPLAY = os.environ.get("REPLAY_IMAGE", "grr-replay:dev")
AGENT = os.environ.get("AGENT_IMAGE", "ghcr.io/livemotionch/mxl-gpu-agent:0.2.0")
P, ROOT = "grr", "/dev/shm/grr"
HERE = os.path.dirname(os.path.abspath(__file__))
WORK = os.path.expanduser("~/grr-run")
GPU = ["--runtime", "nvidia", "--gpus", "all", "-e", "NVIDIA_DRIVER_CAPABILITIES=compute,video,utility"]
PORT = 18761
T = 20_000_000
TAI_OFFSET = 37

ap = argparse.ArgumentParser()
ap.add_argument("--mode", default="auto")
ap.add_argument("--cams", type=int, default=8)
ap.add_argument("--stalls", default="0,100,250,400")
ap.add_argument("--reps", type=int, default=3)
ap.add_argument("--gap", type=float, default=6)
ap.add_argument("--warm", type=float, default=20)
ap.add_argument("--out", default="stall.jsonl")
args = ap.parse_args()


def sh(cmd, check=True):
    r = subprocess.run(cmd, capture_output=True, text=True)
    if check and r.returncode != 0:
        raise RuntimeError(f"{' '.join(cmd)}: {r.returncode} {r.stderr}")
    return r.stdout


def docker(*a, check=True):
    return sh(["sudo", "docker", *a], check=check)


def run(name, *a, gpu=False, image=AGENT, env=None, entry=None, vols=(), net=None):
    cmd = ["run", "-d", "--name", f"{P}-{name}", "--label", f"{P}=1", "--user", "1000:1000", "-v", f"{ROOT}:/mxg"]
    for v in vols:
        cmd += ["-v", v]
    if gpu:
        cmd += GPU
    if net:
        cmd += ["--network", net]
    for k, v in (env or {}).items():
        cmd += ["-e", f"{k}={v}"]
    if entry:
        cmd += ["--entrypoint", entry]
    return docker(*cmd, image, *a).strip()


def cleanup():
    ids = docker("ps", "-aq", "--filter", f"label={P}=1").split()
    if ids:
        docker("rm", "-f", *ids, check=False)


def http(method, path, body=None):
    data = None if body is None else json.dumps(body).encode()
    req = urllib.request.Request(f"http://127.0.0.1:{PORT}{path}", data, {"content-type": "application/json"}, method=method)
    with urllib.request.urlopen(req, timeout=10) as r:
        return r.read().decode()


def metrics():
    out = {}
    for line in http("GET", "/metrics").splitlines():
        if not line or line[0] == "#":
            continue
        k, _, v = line.rpartition(" ")
        try:
            out[k.replace("mxl_replay_", "", 1)] = float(v)
        except ValueError:
            pass
    return out


def flows_of(domain):
    out = {}
    for d in os.listdir(f"{ROOT}/{domain}"):
        if d.endswith(".mxl-flow"):
            try:
                f = json.load(open(f"{ROOT}/{domain}/{d}/flow_def.json"))
            except Exception:
                continue
            if f.get("media_type") == "video/v210":
                out[f.get("label", d)] = d[: -len(".mxl-flow")]
    return out


def gpu_util():
    try:
        return int(sh(["nvidia-smi", "--query-gpu=utilization.gpu", "--format=csv,noheader,nounits"]).strip())
    except Exception:
        return -1


def tai_now():
    return time.clock_gettime(time.CLOCK_TAI)


def others():
    names = docker("ps", "--format", "{{.Names}}").split()
    return sorted(x for x in names if not x.startswith(("lm-", f"{P}-", "grafana", "victoria")))


def wait_quiet(limit_s=600):
    """Until the GPU's utilisation stays at most 15 % for 5 s (other agents use this GPU too); returns the samples."""
    start, seen = time.time(), []
    while time.time() - start < limit_s:
        seen = [gpu_util() for _ in range(5) if not time.sleep(1)]
        if max(seen) <= 15:
            return seen
    return seen


def main():
    n, mode = args.cams, args.mode
    cleanup()
    quiet = wait_quiet()
    sh(["sudo", "rm", "-rf", WORK])
    sh(["sudo", "install", "-d", "-o", "1000", "-g", "1000", "-m", "2775", ROOT])
    sh(["sudo", "bash", "-c", f"rm -rf {ROOT}/*"])
    sh(["sudo", "install", "-d", "-o", "1000", "-g", "1000", "-m", "2775", f"{ROOT}/cams"])
    for d in ("state", "media", "trigger"):
        sh(["sudo", "install", "-d", "-o", "1000", "-g", "1000", "-m", "2777", f"{WORK}/{d}"])
    cam_domain = str(uuid.uuid5(uuid.NAMESPACE_URL, f"{P}-cams"))
    sh(["sudo", "-u", "#1000", "bash", "-c", f"echo '{json.dumps({'id': cam_domain, 'label': 'grr cameras'})}' > {ROOT}/cams/domain_def.json"])
    cams = {k + 1: str(uuid.uuid5(uuid.NAMESPACE_URL, f"{P}-cam-{k}")) for k in range(n)}
    if mode == "gpuonly":
        loop = "".join(f"/opt/mxl-gpu/bin/mxl-gpu-test gpu-writer --domain /mxg/cams --flow {f} --host on-demand --slots 16 --name cam{k} > /dev/null & "
                       for k, f in cams.items())
        run("writers", "-c", loop + "wait", entry="/bin/sh", gpu=True)
    else:
        loop = "".join(f"/opt/mxl-gpu/bin/mxl-gpu-test host-writer --domain /mxg/cams --flow {f} --name cam{k} > /dev/null & " for k, f in cams.items())
        run("writers", "-c", loop + "wait", entry="/bin/sh")
    time.sleep(3)
    if mode == "auto":
        run("agent", "--domain", "/mxg/cams", "--stats-s", "5", gpu=True)
    routes = [{"camera": k, "phase": 1, "video": True, "active": True, "domain_id": cam_domain, "flow_id": f, "sender_id": "", "state": "waiting"}
              for k, f in cams.items()]
    sh(["sudo", "-u", "#1000", "bash", "-c", f"echo '{json.dumps(routes)}' > {WORK}/state/routes.json"])
    env = {"REPLAY_GPU_FLOWS": "off" if mode == "off" else "auto", "REPLAY_INPUTS": n, "REPLAY_CHANNELS": 2, "REPLAY_FORMAT": "1080p50",
           "REPLAY_BUFFER_HOURS": "0.05", "REPLAY_STORAGE_DIR": "/data", "REPLAY_STATE_DIR": "/config", "REPLAY_STORAGE_MIN_MBPS": 0,
           "MXL_DOMAIN_SCAN_PATH": "/mxg", "MXL_OUTPUT_DOMAIN_DIR": "/mxg/replay", "MXL_OUTPUT_DOMAIN_ID": str(uuid.uuid5(uuid.NAMESPACE_URL, f"{P}-replay")),
           "NMOS_ENABLE": "false", "NMOS_SEED": f"{P}-replay", "HOST_ID": f"{P}-replay", "WEB_PORT": PORT, "NMOS_PORT": PORT + 100, "LOG_FORMAT": "json",
           "LD_PRELOAD": "/stall/libgpustall.so", "GPUSTALL_TRIGGER": "/trigger/stall"}
    for k in cams:
        env[f"CAM{k}_AUDIO"] = "false"
    run("replay", gpu=True, image=REPLAY, net="host", env=env,
        vols=[f"{WORK}/state:/config", f"{WORK}/media:/data", f"{HERE}:/stall:ro", f"{WORK}/trigger:/trigger"])
    for _ in range(240):
        try:
            http("GET", "/livez")
            break
        except Exception:
            time.sleep(0.5)
    time.sleep(args.warm / 2)
    try:
        http("POST", "/api/v2/channels/2/position", {"seconds": -8})
        http("POST", "/api/v2/channels/2/speed", {"speed": 0.5, "play": True})
    except Exception as e:
        print(f"slow motion: {e}", file=sys.stderr)
    time.sleep(args.warm / 2)
    outs = {k: v for k, v in flows_of("replay").items() if "multiview" not in k.lower() and "mosaic" not in k.lower()}
    stalls = [int(x) for x in args.stalls.split(",")] * args.reps
    secs = len(stalls) * args.gap + 8
    probes = {label: subprocess.Popen(["sudo", "docker", "run", "--rm", "--name", f"{P}-outlat-{i}", "--label", f"{P}=1", "--user", "1000:1000",
                                       "-v", f"{ROOT}:/mxg", "-v", f"{HERE}:/stall:ro", "--entrypoint", "/stall/outlat", AGENT, "/mxg/replay",
                                       str(secs), f], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
              for i, (label, f) in enumerate(outs.items())}
    m0 = metrics()
    g0 = json.loads(http("GET", "/api/v2/gpu-flows"))
    util = []
    time.sleep(4)
    shots = []
    busy = others()
    for ms in stalls:
        util.append(gpu_util())
        t = tai_now()
        if ms > 0:
            with open(f"{WORK}/trigger/stall.tmp", "w") as f:
                f.write(str(ms))
            os.rename(f"{WORK}/trigger/stall.tmp", f"{WORK}/trigger/stall")
        shots.append({"ms": ms, "tai": t})
        time.sleep(args.gap)
    m1 = metrics()
    g1 = json.loads(http("GET", "/api/v2/gpu-flows"))
    lat = {}
    for label, p in probes.items():
        out, _ = p.communicate(timeout=secs + 30)
        lat[label] = [tuple(int(x) for x in l.split()) for l in out.splitlines() if re.match(r"^\d+ -?\d+$", l)]
    logs = subprocess.run(["sudo", "docker", "logs", "--timestamps", f"{P}-replay"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True).stdout
    events = []
    for line in logs.splitlines():
        ts, _, rest = line.partition(" ")
        i = rest.find("{")
        if i < 0:
            continue
        try:
            e = json.loads(rest[i:])
        except json.JSONDecodeError:
            continue
        try:
            wall = calendar.timegm(time.strptime(ts[:19], "%Y-%m-%dT%H:%M:%S")) + float("0." + ts[20:29])
        except Exception:
            wall = 0
        e["_tai"] = wall + TAI_OFFSET
        events.append(e)
    stall_ev = [e for e in events if e.get("ev") == "gpustall"]
    gaps = [e for e in events if e.get("event") == "recording_gap"]
    caught = [e for e in events if e.get("event") == "recording_caught_up"]
    capacity = [e for e in events if e.get("event") == "record_capacity"]
    resyncs = [e for e in events if e.get("event") == "output_resync"]
    res = []
    for k, s in enumerate(shots):
        near = [e for e in stall_ev if abs(e["tai_s"] - s["tai"]) < 1.0]
        real = min(near, key=lambda e: abs(e["tai_s"] - s["tai"])) if near and s["ms"] > 0 else None
        t0 = real["tai_s"] if real else s["tai"]
        t1 = t0 + args.gap - 0.5
        lost = {c: 0 for c in cams}
        for e in gaps:
            first = int(e["from"]) * T / 1e9
            if t0 - 0.5 <= first < t1:
                lost[int(e["camera"])] += int(e["grains"])
        cu = [e for e in caught if t0 <= e["_tai"] < t1]
        outl = {}
        for label, rows in lat.items():
            win = [l for i, l in rows if t0 - 0.1 <= i * T / 1e9 < t0 + 2]
            base = [l for i, l in rows if t0 - 3 <= i * T / 1e9 < t0 - 0.2 and l >= 0]
            outl[label] = {"max_ms": round(max(win) / 1000, 1) if win else None, "missing": sum(1 for l in win if l < 0),
                           "late_gt_40ms": sum(1 for l in win if l > 40000), "base_p50_ms": round(sorted(base)[len(base) // 2] / 1000, 1) if base else None}
        res.append({"ms": s["ms"], "took_ms": real["took_ms"] if real else None, "gpu_util_before": util[k], "lost": lost, "lost_total": sum(lost.values()),
                    "caught_up": [{"camera": int(e["camera"]), "ms": int(e["ms"]), "grains_max": int(e["grains_max"])} for e in cu],
                    "outputs": outl})
    allbase = {}
    for label, rows in lat.items():
        vals = sorted(l for _, l in rows if l >= 0)
        allbase[label] = {"p50_ms": round(vals[len(vals) // 2] / 1000, 2) if vals else None, "p99_ms": round(vals[int(len(vals) * 0.99)] / 1000, 2) if vals else None,
                          "missing": sum(1 for _, l in rows if l < 0), "grains": len(rows)}
    dropped = {k.split('"')[1]: m1.get(k, 0) - m0.get(k, 0) for k in m1 if k.startswith("record_dropped_total")}
    rec = {"mode": mode, "cams": n, "quiet_before": quiet, "others": busy, "stalls": res, "dropped_during": dropped, "outputs_overall": allbase, "capacity": capacity[:1],
           "resyncs": len(resyncs), "gpu_flows_before": g0.get("inputs"), "gpu_flows_after": g1.get("inputs"), "record_capacity": g1.get("record_capacity"),
           "busy": {k: v for k, v in m1.items() if k.startswith("record_busy_ratio")}}
    print(json.dumps(rec), flush=True)
    with open(args.out, "a") as f:
        f.write(json.dumps(rec) + "\n")
    cleanup()
    sh(["sudo", "bash", "-c", f"rm -rf {ROOT}/*"])


try:
    main()
except BaseException:
    cleanup()
    raise
