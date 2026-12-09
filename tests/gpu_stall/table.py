#!/usr/bin/env python3
"""Summarise stall.py runs: per mode and stall length, over every stall of that length in every run."""
import json, sys
from collections import defaultdict

rows = [json.loads(l) for l in open(sys.argv[1]) if l.strip()]
agg = defaultdict(lambda: {"stalls": 0, "lost": [], "lost_cams": 0, "caught_ms": [], "behind": [], "out_max": [], "late": 0, "missing": 0, "took": []})
runs = defaultdict(list)
for r in rows:
    runs[r["mode"]].append(r)
    for s in r["stalls"]:
        a = agg[(r["mode"], s["ms"])]
        a["stalls"] += 1
        a["lost"].append(s["lost_total"])
        a["lost_cams"] = max(a["lost_cams"], max(s["lost"].values()))
        a["caught_ms"] += [c["ms"] for c in s["caught_up"]]
        a["behind"] += [c["grains_max"] for c in s["caught_up"]]
        if s.get("took_ms"):
            a["took"].append(s["took_ms"])
        for o in s["outputs"].values():
            if o["max_ms"] is not None:
                a["out_max"].append(o["max_ms"])
            a["late"] += o["late_gt_40ms"]
            a["missing"] += o["missing"]

print("mode     stall | n | stall took ms | lost grains (8 cams) total/mean per stall, max one cam | behind max grains | catch-up ms p50/max | outputs max late ms p50/max, grains >40 ms")
for (mode, ms) in sorted(agg, key=lambda k: ({"auto": 0, "gpuonly": 1, "off": 2}.get(k[0], 3), k[1])):
    a = agg[(mode, ms)]
    srt = lambda v: sorted(v) if v else [None]
    took = f"{min(a['took']):.0f}-{max(a['took']):.0f}" if a["took"] else "-"
    cm = srt(a["caught_ms"])
    om = srt(a["out_max"])
    print(f"{mode:8s} {ms:4d} | {a['stalls']} | {took:>13s} | {sum(a['lost']):3d} / {sum(a['lost']) / a['stalls']:5.1f}, max {a['lost_cams']:2d} | "
          f"{max(a['behind']) if a['behind'] else 0:3d} | {cm[len(cm) // 2]}/{cm[-1]} | {om[len(om) // 2]}/{om[-1]}, {a['late']}")
print()
print("mode     run | others on the GPU | quiet before | resyncs | dropped during | outputs overall p50/p99 ms | capacity grains/s (ms/grain) | gaps/host/copy/overwritten/reencodes (sum of inputs, whole run)")
for mode, rs in runs.items():
    for k, r in enumerate(rs):
        oo = " ".join(f"{v['p50_ms']}/{v['p99_ms']}" for v in r["outputs_overall"].values())
        gf = r.get("gpu_flows_after") or []
        sums = {f: sum(i.get(f, 0) for i in gf) for f in ("gaps", "host", "copy", "overwritten", "reencodes")}
        rc = r.get("record_capacity") or {}
        print(f"{mode:8s} {k + 1:3d} | {','.join(r.get('others', [])) or '-'} | {max(r.get('quiet_before') or [0])} | {r['resyncs']} | "
              f"{int(sum(r['dropped_during'].values()))} | {oo} | {rc.get('grains_per_s')} ({rc.get('ms_per_grain')}) | "
              f"{sums['gaps']}/{sums['host']}/{sums['copy']}/{sums['overwritten']}/{sums['reencodes']}")
