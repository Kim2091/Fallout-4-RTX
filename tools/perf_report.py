#!/usr/bin/env python3
"""Compact performance report from one FO4-Remix play session.

Usage:
    python tools/perf_report.py <remix-dxvk.log> <FO4RemixPlugin.log> [--top N] [--spikes N]
    python tools/perf_report.py <folder containing both logs>

Either log may be omitted; each file is recognised by its content. Reads the
detailed lines from rtx.profile.detailedLogging ([PerfFrame] [PerfGpu] [PerfCpu]
[PerfApi] [SceneStats] [Spike] [GpuStall]) and [Diagnostics] PerfLogging
([PluginPerf] [PluginPhase] [PluginLocks] [PluginApi] [PluginSpike]), and falls
back to the older lines ([FrameTiming] [AccelMem] [GamePresent] "OnFrame perf"
[ResolveBudget]) when a log predates them. Standard library only.
"""

import argparse
import math
import os
import re
import sys

NUM = r"[-+]?\d+(?:\.\d+)?(?:[eE][-+]?\d+)?"
TS_RE = re.compile(r"^\[(\d+):(\d+):(\d+)\.(\d+)\]")
# Stage values above this are wrapped/stale timestamps (the pre-fix [FrameTiming] bug).
SANE_MS = 5000.0


# ---------------------------------------------------------------- helpers

def fnum(s):
    try:
        return float(s)
    except (TypeError, ValueError):
        return None


def ts_of(line):
    m = TS_RE.match(line)
    if not m:
        return None
    h, mi, s, ms = (int(x) for x in m.groups())
    return h * 3600 + mi * 60 + s + ms / 1000.0


def fmt_ts(t):
    if t is None:
        return "--:--:--"
    t = int(t) % 86400
    return "%02d:%02d:%02d" % (t // 3600, (t // 60) % 60, t % 60)


def pct(values, q):
    v = sorted(x for x in values if x is not None)
    if not v:
        return None
    return v[min(len(v) - 1, int(q * (len(v) - 1) + 0.5))]


def mean(values):
    v = [x for x in values if x is not None]
    return sum(v) / len(v) if v else None


def pearson(xs, ys):
    pairs = [(x, y) for x, y in zip(xs, ys) if x is not None and y is not None]
    if len(pairs) < 4:
        return None
    mx = sum(p[0] for p in pairs) / len(pairs)
    my = sum(p[1] for p in pairs) / len(pairs)
    sxx = sum((p[0] - mx) ** 2 for p in pairs)
    syy = sum((p[1] - my) ** 2 for p in pairs)
    if sxx <= 0 or syy <= 0:
        return None
    sxy = sum((p[0] - mx) * (p[1] - my) for p in pairs)
    return sxy / math.sqrt(sxx * syy)


def f(v, digits=1):
    if v is None:
        return "-"
    if abs(v) >= 1e5:
        return "%.3g" % v
    return ("%." + str(digits) + "f") % v


def kv(text):
    """key=number pairs (keys may contain . + ( ) -)."""
    out = {}
    for m in re.finditer(r"([A-Za-z_][\w.+()\-]*)=(" + NUM + r")(?![\w/,.])", text):
        out[m.group(1)] = float(m.group(2))
    return out


def triples(text, width=3):
    """name=a/b/c[/d] tuples."""
    pat = r"([A-Za-z_][\w.+()\-]*)=(" + NUM + r")" + (r"/(" + NUM + r")") * (width - 1)
    out = {}
    for m in re.finditer(pat, text):
        out[m.group(1)] = tuple(float(x) for x in m.groups()[1:])
    return out


def section(title):
    print()
    print("=" * 78)
    print(title)
    print("=" * 78)


def table(rows, headers):
    if not rows:
        print("  (none)")
        return
    widths = [len(h) for h in headers]
    for r in rows:
        for i, c in enumerate(r):
            widths[i] = max(widths[i], len(str(c)))
    line = "  " + "  ".join(h.ljust(widths[i]) for i, h in enumerate(headers))
    print(line)
    print("  " + "  ".join("-" * w for w in widths))
    for r in rows:
        print("  " + "  ".join(str(c).ljust(widths[i]) for i, c in enumerate(r)))


# ---------------------------------------------------------------- runtime log

class Runtime:
    def __init__(self):
        self.intervals = []   # dicts: t, fps, avg, p50, p95, p99, max, gpu_busy, idle_pct, verdict, cs_cpu, stages{}, source
        self.gpu = []         # [PerfGpu] dicts name -> (p50,p95,max)
        self.cpu = []         # [PerfCpu] dicts
        self.api = []         # [PerfApi] dicts name -> (calls, us, maxUs, items)
        self.scene = []       # [SceneStats] dict + t
        self.accel = []       # [AccelMem] merged/builds dicts + t
        self.spikes = []      # raw [Spike] lines
        self.stalls = []      # raw [GpuStall] lines
        self.other_events = []


def parse_runtime(path):
    rt = Runtime()
    with open(path, encoding="utf-8-sig", errors="replace") as fh:
        for raw in fh:
            line = raw.rstrip("\n")
            t = ts_of(line)
            if "[PerfFrame]" in line and "frames=" in line:
                d = {"t": t, "source": "PerfFrame"}
                m = re.search(r"frameMs p50=(\S+) p95=(\S+) p99=(\S+) max=(\S+) avg=(\S+) fps=(\S+)", line)
                if m:
                    d["p50"], d["p95"], d["p99"], d["max"], d["avg"], d["fps"] = (fnum(x) for x in m.groups())
                m = re.search(r"gpuBusyEstMs p50=(\S+) p95=(\S+) p99=(\S+) max=(\S+)", line)
                if m:
                    d["gpu_busy"], d["gpu_busy_p95"] = fnum(m.group(1)), fnum(m.group(2))
                m = re.search(r"gpuIdle=(\S+)% verdict=(\S+)", line)
                if m:
                    d["idle_pct"], d["verdict"] = fnum(m.group(1)), m.group(2)
                m = re.search(r"gpuRemixMs\((\d+) samples\) p50=(\S+) p95=(\S+) p99=(\S+) max=(\S+)", line)
                if m:
                    d["gpu_remix_p50"], d["gpu_remix_p95"] = fnum(m.group(2)), fnum(m.group(3))
                m = re.search(r"latencyWaitMs p50=(\S+) p95=(\S+) max=(\S+)", line)
                if m:
                    d["latency_p50"] = fnum(m.group(1))
                m = re.search(r"gpuStalls=(\d+) longestFenceWaitMs=(\d+)", line)
                if m:
                    d["stalls"], d["longest_fence"] = int(m.group(1)), int(m.group(2))
                m = re.search(r"spikes=(\d+)", line)
                if m:
                    d["spikes"] = int(m.group(1))
                d["stages"] = {}
                rt.intervals.append(d)
            elif "[FrameTiming]" in line and " frames: avg " in line:
                d = {"t": t, "source": "FrameTiming", "stages": {}}
                m = re.search(r"avg (\S+) ms \((\S+) fps\), worst (\S+) ms", line)
                if m:
                    d["avg"], d["fps"], d["max"] = (fnum(x) for x in m.groups())
                m = re.search(r"GPU busy ~(\S+) ms/frame, idle (\S+) ms/frame \(([^)]+)\)", line)
                if m:
                    d["gpu_busy"] = fnum(m.group(1))
                    idle = fnum(m.group(2))
                    d["verdict"] = m.group(3)
                    if d.get("avg"):
                        d["idle_pct"] = 100.0 * idle / d["avg"]
                m = re.search(r"remix CS thread: cpu (\S+) ms/frame; injectRTX (\S+) ms \(scene prep (\S+) ms\), "
                              r"API retained replay (\S+) ms, API draws (\S+) ms \((\S+)/frame\)", line)
                if m:
                    d["cs_cpu"], d["inject"], d["scene_prep"], d["retained"], d["api_draws"], d["api_draws_n"] = \
                        (fnum(x) for x in m.groups())
                m = re.search(r"all CS threads executing (\S+) ms/frame", line)
                if m:
                    d["cs_exec"] = fnum(m.group(1))
                m = re.search(r"scene prep by phase:(.*?)(?:\||$)", line)
                if m:
                    d["prep"] = kv(m.group(1))
                m = re.search(r"top (.*)$", line)
                if m and "GPU stages" in line:
                    stages = kv(m.group(1))
                    bad = [k for k, v in stages.items() if v > SANE_MS]
                    d["stages"] = {k: v for k, v in stages.items() if v <= SANE_MS}
                    d["stages_invalid"] = bool(bad)
                rt.intervals.append(d)
            elif "[PerfGpu]" in line:
                rt.gpu.append(triples(line.split(")", 1)[-1], 3))
            elif "[PerfCpu]" in line:
                d = triples(line, 3)
                m = re.search(r"csThreadCpuMsPerFrame=(\S+)", line)
                d["_cs_cpu"] = fnum(m.group(1)) if m else None
                m = re.search(r"apiDrawsPerFrame=(\S+)", line)
                d["_api_draws_n"] = fnum(m.group(1)) if m else None
                rt.cpu.append(d)
                if rt.intervals and rt.intervals[-1]["source"] == "PerfFrame":
                    rt.intervals[-1]["cs_cpu"] = d["_cs_cpu"]
            elif "[PerfApi]" in line:
                d = {}
                for m in re.finditer(r"(\w+)=(" + NUM + r"),(" + NUM + r"),(" + NUM + r")(?:,(" + NUM + r"))?", line):
                    d[m.group(1)] = tuple(fnum(x) for x in m.groups()[1:])
                rt.api.append(d)
            elif "[SceneStats]" in line:
                d = kv(line)
                d["_t"] = t
                rt.scene.append(d)
            elif "[AccelMem]" in line and "merged:" in line:
                d = {"t": t}
                m = re.search(r"frame (\d+)", line)
                d["frame"] = int(m.group(1)) if m else None
                m = re.search(r"merged: (\d+) buckets, (\d+) instances, (\d+) prims", line)
                if m:
                    d["buckets"], d["instances"], d["prims"] = (int(x) for x in m.groups())
                m = re.search(r"per-geometry BLAS: (\d+)", line)
                if m:
                    d["per_geom"] = int(m.group(1))
                m = re.search(r"retained (\d+)", line)
                if m:
                    d["retained"] = int(m.group(1))
                rt.accel.append(d)
            elif "[AccelMem] builds over" in line:
                m = re.search(r"builds over (\d+) frames", line)
                frames = max(1, int(m.group(1))) if m else 300
                d = {"t": t, "builds": True}
                m = re.search(r"merged BLAS: rebuilt (\d+), refit (\d+)", line)
                if m:
                    d["merged_built_pf"] = int(m.group(1)) / frames
                    d["merged_refit_pf"] = int(m.group(2)) / frames
                m = re.search(r"\((\d+) prims/frame\)", line)
                if m:
                    d["prims_pf"] = int(m.group(1))
                m = re.search(r"per-geometry BLAS: built (\d+), refit (\d+)", line)
                if m:
                    d["pergeom_built_pf"] = int(m.group(1)) / frames
                rt.accel.append(d)
            elif "[Spike]" in line:
                rt.spikes.append(line)
            elif "[GpuStall]" in line:
                rt.stalls.append(line)
            elif re.search(r"DEVICE_LOST|Aftermath detected|Exiting after GPU device loss", line):
                rt.other_events.append(line)
    # Pair [PerfGpu] with [PerfFrame] intervals (same order within a run).
    pf = [d for d in rt.intervals if d["source"] == "PerfFrame"]
    for d, g in zip(pf, rt.gpu):
        d["stages"] = {k: v[0] for k, v in g.items()}
        d["stages_p95"] = {k: v[1] for k, v in g.items()}
    return rt


# ---------------------------------------------------------------- plugin log

class Plugin:
    def __init__(self):
        self.intervals = []   # dicts
        self.phases = []      # [PluginPhase] dicts name -> (p50,p95,max,avg)
        self.locks = []
        self.api = []
        self.spikes = []
        self.onframe = []     # old "OnFrame perf" dicts
        self.status = []      # OnFrame status drawables
        self.resolve_hits = 0
        self.resolve_lines = 0
        self.resolve_slow = []


def parse_plugin(path):
    pl = Plugin()
    with open(path, encoding="utf-8-sig", errors="replace") as fh:
        for raw in fh:
            line = raw.rstrip("\n")
            if "[PluginPerf]" in line and "frames=" in line:
                d = {"source": "PluginPerf"}
                for key, name in (("frameMs", "frame"), ("hookMs", "hook"), ("gamePresentMs", "present"),
                                  ("outsidePluginMs", "outside")):
                    m = re.search(key + r" p50=(\S+) p95=(\S+)(?: p99=(\S+))? max=(\S+) avg=(\S+)", line)
                    if m:
                        d[name + "_p50"], d[name + "_p95"] = fnum(m.group(1)), fnum(m.group(2))
                        d[name + "_max"], d[name + "_avg"] = fnum(m.group(4)), fnum(m.group(5))
                m = re.search(r"fps=(\S+)", line)
                d["fps"] = fnum(m.group(1)) if m else None
                for name in ("drawables", "buckets", "dynamicMembers", "boneSets", "faceUpdates", "resolveAttempts"):
                    m = re.search(r"\b" + name + r"=(" + NUM + ")/(" + NUM + ")/(" + NUM + ")", line)
                    if m:
                        d[name] = fnum(m.group(1))
                m = re.search(r"firesPerFrame p50=(\S+)", line)
                d["fires"] = fnum(m.group(1)) if m else None
                m = re.search(r"captureHook .*? msPerFrame p50=(\S+) p95=(\S+) max=(\S+) avg=(\S+)", line)
                d["capture_ms"] = fnum(m.group(4)) if m else None
                pl.intervals.append(d)
            elif "[GamePresent] over" in line:
                d = {"source": "GamePresent"}
                m = re.search(r"frame avg (\S+) ms \((\S+) fps\) worst (\S+) ms", line)
                if m:
                    d["frame_avg"], d["fps"], d["frame_max"] = (fnum(x) for x in m.groups())
                m = re.search(r"plugin work in hkPresent (\S+) ms", line)
                d["hook_avg"] = fnum(m.group(1)) if m else None
                m = re.search(r"inside game Present (\S+) ms", line)
                d["present_avg"] = fnum(m.group(1)) if m else None
                m = re.search(r"rest of game frame (\S+) ms", line)
                d["outside_avg"] = fnum(m.group(1)) if m else None
                pl.intervals.append(d)
            elif "[PluginPhase]" in line:
                pl.phases.append(triples(line.split(")", 1)[-1], 4))
            elif "[PluginLocks]" in line:
                d = {}
                for m in re.finditer(r"(g_\w+)=(" + NUM + r"),(" + NUM + r")/(" + NUM + r")/(" + NUM + r"),(" + NUM + r")", line):
                    d[m.group(1)] = tuple(fnum(x) for x in m.groups()[1:])
                pl.locks.append(d)
            elif "[PluginApi]" in line:
                d = {}
                for m in re.finditer(r"(\w+)=(" + NUM + r"),(" + NUM + r"),(" + NUM + r")(?:,(" + NUM + r"))?", line):
                    d[m.group(1)] = tuple(fnum(x) for x in m.groups()[1:])
                pl.api.append(d)
            elif "[PluginSpike]" in line:
                pl.spikes.append(line)
            elif "OnFrame perf" in line:
                d = kv(line.replace("fires/frame", "fires_per_frame").replace("fireUs/frame", "fireUs_per_frame")
                       .replace("tickUs/frame", "tickUs_per_frame"))
                pl.onframe.append(d)
            elif "OnFrame status" in line:
                m = re.search(r"drawables=(\d+) buckets=(\d+)", line)
                if m:
                    pl.status.append((int(m.group(1)), int(m.group(2))))
            elif "[ResolveBudget]" in line:
                pl.resolve_lines += 1
                if "HIT" in line:
                    pl.resolve_hits += 1
            elif "[ResolveSlow]" in line:
                m = re.search(r"(" + NUM + r")ms", line)
                if m:
                    pl.resolve_slow.append(fnum(m.group(1)))
    # Attach per-interval top phases / old OnFrame perf by order.
    pp = [d for d in pl.intervals if d["source"] == "PluginPerf"]
    for d, ph in zip(pp, pl.phases):
        d["phases"] = ph
    gp = [d for d in pl.intervals if d["source"] == "GamePresent"]
    for d, of in zip(gp, pl.onframe):
        d["onframe"] = of
    for d, st in zip(gp, pl.status):
        d["drawables"] = st[0]
        d["buckets"] = st[1]
    return pl


# ---------------------------------------------------------------- report

def classify(path):
    with open(path, encoding="utf-8-sig", errors="replace") as fh:
        head = fh.read(200000)
    if "FO4RemixPlugin:" in head:
        return "plugin"
    if re.search(r"^\[\d+:\d+:\d+\.\d+\] (info|warn|err)", head, re.M) or "dxvk" in head.lower():
        return "runtime"
    return None


def report_runtime(rt, top, max_spikes):
    section("RUNTIME (remix-dxvk.log)")
    iv = rt.intervals
    if not iv:
        print("  no [PerfFrame] or [FrameTiming] lines (enable rtx.profile.detailedLogging)")
    else:
        src = sorted(set(d["source"] for d in iv))
        print("  intervals: %d (%s)" % (len(iv), ", ".join(src)))
        fps = [d.get("fps") for d in iv]
        avgs = [d.get("avg") for d in iv]
        print("  fps over intervals: min %s  median %s  max %s | interval avg frame ms: median %s, worst interval %s"
              % (f(min(x for x in fps if x) if any(fps) else None), f(pct(fps, 0.5)),
                 f(max(x for x in fps if x) if any(fps) else None), f(pct(avgs, 0.5)), f(max(x for x in avgs if x) if any(avgs) else None)))
        verdicts = {}
        for d in iv:
            verdicts[d.get("verdict", "?")] = verdicts.get(d.get("verdict", "?"), 0) + 1
        print("  verdicts: " + ", ".join("%s x%d" % kvp for kvp in sorted(verdicts.items(), key=lambda x: -x[1])))

        print()
        print("  Per interval (frame ms p50/p95/max from [PerfFrame]; avg/worst from [FrameTiming]):")
        rows = []
        for i, d in enumerate(iv):
            top_stage = "-"
            if d.get("stages"):
                k = max(d["stages"], key=d["stages"].get)
                top_stage = "%s %s" % (k, f(d["stages"][k]))
            elif d.get("stages_invalid"):
                top_stage = "(stage timestamps invalid)"
            frame_col = ("%s/%s/%s" % (f(d.get("p50")), f(d.get("p95")), f(d.get("max")))) if d["source"] == "PerfFrame" \
                else ("avg %s worst %s" % (f(d.get("avg")), f(d.get("max"))))
            rows.append((i, fmt_ts(d.get("t")), f(d.get("fps")), frame_col, f(d.get("gpu_busy")),
                         f(d.get("idle_pct")) + "%", d.get("verdict", "?"), f(d.get("cs_cpu")), top_stage))
        table(rows, ["#", "time", "fps", "frame ms", "gpuBusy", "gpuIdle", "verdict", "csCpu", "top GPU stage"])

    # GPU stages across intervals
    section("RUNTIME: top GPU stages (ms per frame, mean of interval p50s; p95 in brackets)")
    agg = {}
    agg95 = {}
    for d in iv:
        for k, v in d.get("stages", {}).items():
            agg.setdefault(k, []).append(v)
        for k, v in d.get("stages_p95", {}).items():
            agg95.setdefault(k, []).append(v)
    if agg:
        total = sum(mean(v) for v in agg.values())
        rows = []
        for k, v in sorted(agg.items(), key=lambda kvp: -mean(kvp[1]))[:top]:
            rows.append((k, f(mean(v), 2), "[" + f(mean(agg95.get(k, [])), 2) + "]" if k in agg95 else "",
                         f(100.0 * mean(v) / total if total else 0) + "%"))
        table(rows, ["stage", "ms", "p95", "share"])
        print("  sum of listed stage means: %s ms (injectRTX GPU work only; game raster and other passes not included)"
              % f(sum(mean(v) for v in agg.values()), 1))
    else:
        bad = any(d.get("stages_invalid") for d in iv)
        print("  (no valid GPU stage timings%s)" % (": stage timestamps in this log are the pre-fix wrapped values" if bad else ""))

    # CPU phases
    section("RUNTIME: CS-thread CPU phases (ms per frame)")
    if rt.cpu:
        agg = {}
        for d in rt.cpu:
            for k, v in d.items():
                if k.startswith("_") or not isinstance(v, tuple):
                    continue
                agg.setdefault(k, []).append(v)
        rows = []
        for k, v in sorted(agg.items(), key=lambda kvp: -mean([x[0] for x in kvp[1]]))[:top + 6]:
            rows.append((k, f(mean([x[0] for x in v]), 2), f(mean([x[1] for x in v]), 2), f(max(x[2] for x in v), 1)))
        table(rows, ["phase", "p50", "p95", "max"])
        print("  CS thread CPU (GetThreadTimes): %s ms/frame; API draws %s/frame"
              % (f(mean([d.get("_cs_cpu") for d in rt.cpu]), 2), f(mean([d.get("_api_draws_n") for d in rt.cpu]), 0)))
    else:
        ft = [d for d in iv if d["source"] == "FrameTiming"]
        if ft:
            rows = []
            for key, name in (("cs_cpu", "CS thread cpu"), ("inject", "injectRTX"), ("scene_prep", "  scene prep"),
                              ("retained", "API retained replay"), ("api_draws", "API draws"), ("cs_exec", "all CS threads executing")):
                vals = [d.get(key) for d in ft]
                rows.append((name, f(mean(vals), 2), f(max(x for x in vals if x is not None), 2) if any(v is not None for v in vals) else "-"))
            prep = {}
            for d in ft:
                for k, v in d.get("prep", {}).items():
                    prep.setdefault(k, []).append(v)
            for k, v in sorted(prep.items(), key=lambda kvp: -mean(kvp[1]))[:6]:
                rows.append(("  prep." + k, f(mean(v), 2), f(max(v), 2)))
            table(rows, ["phase ([FrameTiming] averages)", "mean", "worst interval"])
        else:
            print("  (none)")

    if rt.api:
        section("RUNTIME: Remix API calls from the host (per frame)")
        agg = {}
        for d in rt.api:
            for k, v in d.items():
                agg.setdefault(k, []).append(v)
        rows = []
        for k, v in sorted(agg.items(), key=lambda kvp: -mean([x[1] for x in kvp[1]])):
            rows.append((k, f(mean([x[0] for x in v]), 1), f(mean([x[1] for x in v]), 0), f(max(x[2] for x in v), 0),
                         f(mean([x[3] for x in v if x[3] is not None]), 1) if any(x[3] is not None for x in v) else ""))
        table(rows, ["call", "calls", "us", "max us", "items"])

    # Scene
    section("RUNTIME: scene")
    if rt.scene:
        last = rt.scene[-1]
        keys = ["tlasInstances", "surfaces", "mergedBlas", "perGeomBlas", "tris", "alphaTestedInstances",
                "ommInstances", "ommReady", "ommPending", "ommCoveragePct", "ommTrisCoveragePct", "lights", "active",
                "rtxdiInitialSamples", "driverUsed", "budget", "slack"]
        print("  last [SceneStats]: " + "  ".join("%s=%s" % (k, f(last.get(k), 0)) for k in keys if k in last))
        for k in ("tlasInstances", "tris", "ommCoveragePct", "mergedBlasBuilt", "primsBuilt"):
            vals = [d.get(k) for d in rt.scene]
            if any(v is not None for v in vals):
                print("  %-16s min %s  median %s  max %s" % (k, f(min(v for v in vals if v is not None), 1),
                                                         f(pct(vals, 0.5), 1), f(max(v for v in vals if v is not None), 1)))
    else:
        acc = [d for d in rt.accel if "instances" in d]
        if acc:
            print("  [AccelMem] merged instances: min %d max %d; merged buckets max %d; per-geometry BLAS max %d; retained max %s"
                  % (min(d["instances"] for d in acc), max(d["instances"] for d in acc), max(d["buckets"] for d in acc),
                     max(d.get("per_geom", 0) for d in acc), max(d.get("retained", 0) for d in acc)))
            b = [d for d in rt.accel if d.get("builds")]
            if b:
                print("  merged BLAS rebuilt/frame: median %s max %s; prims built/frame median %s"
                      % (f(pct([d.get("merged_built_pf") for d in b], 0.5), 2), f(max(d.get("merged_built_pf", 0) for d in b), 2),
                         f(pct([d.get("prims_pf") for d in b], 0.5), 0)))
        else:
            print("  (no [SceneStats] or [AccelMem] lines)")

    # Correlations
    section("RUNTIME: correlations with frame time (Pearson r over intervals)")
    ft = [d.get("avg") for d in iv]
    corr_rows = []
    if rt.scene and len(rt.scene) >= 4:
        n = min(len(rt.scene), len(iv))
        for k in ("tlasInstances", "surfaces", "tris", "mergedBlas", "perGeomBlas", "alphaTestedInstances", "ommPending",
                  "lights", "mergedBlasBuilt", "primsBuilt", "addedInstances", "perGeomRefit", "ommBakedKTris", "driverUsed"):
            r = pearson(ft[:n], [d.get(k) for d in rt.scene[:n]])
            if r is not None:
                corr_rows.append((k, f(r, 2)))
    elif rt.accel:
        # Old logs: pair each interval with the nearest [AccelMem] lines in time.
        def nearest(t, pred):
            best = None
            for d in rt.accel:
                if d.get("t") is None or t is None or not pred(d):
                    continue
                if best is None or abs(d["t"] - t) < abs(best["t"] - t):
                    best = d
            return best if best is not None and abs(best["t"] - t) < 30 else None
        for key, pred, name in (("instances", lambda d: "instances" in d, "merged instances"),
                                ("buckets", lambda d: "buckets" in d, "merged buckets"),
                                ("retained", lambda d: "retained" in d, "retained draws"),
                                ("merged_built_pf", lambda d: d.get("builds"), "merged BLAS rebuilt/frame"),
                                ("prims_pf", lambda d: d.get("builds"), "prims built/frame")):
            xs, ys = [], []
            for d in iv:
                a = nearest(d.get("t"), pred)
                if a is not None and d.get("avg") is not None:
                    xs.append(a.get(key))
                    ys.append(d["avg"])
            r = pearson(ys, xs)
            if r is not None:
                corr_rows.append((name + " (nearest [AccelMem])", f(r, 2)))
    cs = [d.get("cs_cpu") for d in iv]
    r = pearson(ft, cs)
    if r is not None:
        corr_rows.append(("CS thread cpu", f(r, 2)))
    gb = [d.get("gpu_busy") for d in iv]
    r = pearson(ft, gb)
    if r is not None:
        corr_rows.append(("GPU busy", f(r, 2)))
    table(corr_rows, ["metric", "r vs frame ms"])
    print("  (|r| > 0.7 with >= 6 intervals is worth a look; r needs varied scenes to mean anything)")

    section("RUNTIME: spikes and stalls")
    print("  [Spike] lines: %d, [GpuStall] lines: %d, device-loss/Aftermath lines: %d"
          % (len(rt.spikes), len(rt.stalls), len(rt.other_events)))
    for line in sorted(rt.spikes, key=lambda l: -(fnum((re.search(r" ms=(" + NUM + ")", l) or [None, None])[1]) or 0))[:max_spikes]:
        print("  " + shorten(line, 420))
    for line in rt.stalls[:max_spikes]:
        print("  " + shorten(line, 420))
    for line in rt.other_events[:5]:
        print("  " + shorten(line, 300))
    slow = [d for d in iv if d.get("max") and d["max"] > 1000]
    if slow:
        print("  intervals with a frame over 1 s: " + ", ".join("#%d %s (%s ms)" % (iv.index(d), fmt_ts(d.get("t")), f(d["max"], 0)) for d in slow))


def shorten(s, n):
    s = re.sub(r"^\[[\d:.]+\] \w+:\s+", "", s).replace("FO4RemixPlugin: ", "")
    return s if len(s) <= n else s[:n - 3] + "..."


def report_plugin(pl, top, max_spikes):
    section("PLUGIN (FO4RemixPlugin.log)")
    iv = pl.intervals
    if not iv:
        print("  no [PluginPerf] or [GamePresent] lines (set [Diagnostics] PerfLogging=1)")
        return
    src = sorted(set(d["source"] for d in iv))
    print("  intervals: %d (%s)" % (len(iv), ", ".join(src)))
    rows = []
    for i, d in enumerate(iv):
        if d["source"] == "PluginPerf":
            top_phase = "-"
            ph = d.get("phases", {})
            leaf = {k: v for k, v in ph.items() if k not in ("tick", "onFrame", "tick.resolve", "onFrame.bucket")}
            if leaf:
                k = max(leaf, key=lambda x: leaf[x][3])
                top_phase = "%s %s" % (k, f(leaf[k][3], 2))
            rows.append((i, f(d.get("fps")), "%s/%s/%s" % (f(d.get("frame_p50")), f(d.get("frame_p95")), f(d.get("frame_max"))),
                         f(d.get("hook_avg"), 2), f(d.get("present_avg")), f(d.get("outside_avg")),
                         f(d.get("drawables"), 0), f(d.get("boneSets"), 0), top_phase))
        else:
            of = d.get("onframe", {})
            rows.append((i, f(d.get("fps")), "avg %s worst %s" % (f(d.get("frame_avg")), f(d.get("frame_max"))),
                         f(d.get("hook_avg"), 2), f(d.get("present_avg")), f(d.get("outside_avg")),
                         str(d.get("drawables", "-")), "-",
                         ("OnFrame total %sus tick %sus" % (f(of.get("total"), 0), f(of.get("tickUs_per_frame"), 0))) if of else "-"))
    table(rows, ["#", "fps", "frame ms", "hook", "gamePresent", "outside", "drawables", "boneSets", "top phase (avg ms)"])
    print("  hook = plugin work in hkPresent; gamePresent = inside the game's Present (D3D11 frame-latency wait = GPU"
          " backpressure); outside = game CPU outside the plugin")

    section("PLUGIN: phases (ms per frame, mean of interval p50 / p95 / avg; nested phases indented)")
    if pl.phases:
        agg = {}
        for d in pl.phases:
            for k, v in d.items():
                agg.setdefault(k, []).append(v)
        rows = []
        avg_of = {k: mean([x[3] for x in v]) for k, v in agg.items()}

        def parent(k):
            p = k.rsplit(".", 1)[0] if "." in k else None
            while p is not None and p not in agg:
                p = p.rsplit(".", 1)[0] if "." in p else None
            return p

        def emit(k, depth):
            v = agg[k]
            rows.append(("  " * depth + k, f(mean([x[0] for x in v]), 3), f(mean([x[1] for x in v]), 3),
                         f(max(x[2] for x in v), 2), f(avg_of[k], 3)))
            for c in sorted((c for c in agg if parent(c) == k), key=lambda c: -avg_of[c]):
                emit(c, depth + 1)

        for root in sorted((k for k in agg if parent(k) is None), key=lambda k: -avg_of[k]):
            emit(root, 0)
        table(rows, ["phase", "p50", "p95", "max", "avg"])
    else:
        of = pl.onframe
        if of:
            keys = ["lockWait", "snap", "bucket", "draw", "present", "total", "fireUs_per_frame", "tickUs_per_frame", "fires_per_frame"]
            rows = [(k, f(mean([d.get(k) for d in of]), 0), f(max((d.get(k) or 0) for d in of), 0)) for k in keys]
            table(rows, ["OnFrame perf (us/frame, old format)", "mean", "worst interval"])
    if pl.locks:
        section("PLUGIN: contended lock waits")
        agg = {}
        for d in pl.locks:
            for k, v in d.items():
                agg.setdefault(k, []).append(v)
        rows = [(k, f(mean([x[0] for x in v]), 2), f(mean([x[1] for x in v]), 3), f(mean([x[2] for x in v]), 3),
                 f(max(x[4] for x in v), 2)) for k, v in agg.items()]
        table(rows, ["mutex", "hits/frame", "wait p50 ms", "wait p95 ms", "max single ms"])
    if pl.api:
        section("PLUGIN: Remix API calls (per frame)")
        agg = {}
        for d in pl.api:
            for k, v in d.items():
                agg.setdefault(k, []).append(v)
        rows = []
        for k, v in sorted(agg.items(), key=lambda kvp: -mean([x[1] for x in kvp[1]])):
            rows.append((k, f(mean([x[0] for x in v]), 1), f(mean([x[1] for x in v]), 0), f(max(x[2] for x in v), 0),
                         f(mean([x[3] for x in v if x[3] is not None]), 1) if any(x[3] is not None for x in v) else ""))
        table(rows, ["call", "calls", "us", "max us", "items"])

    section("PLUGIN: correlations with frame time (Pearson r over intervals)")
    fts = [d.get("frame_avg", d.get("frame_p50")) for d in iv]
    rows = []
    for k, name in (("drawables", "drawables"), ("boneSets", "bone sets/frame (animated actors)"),
                    ("faceUpdates", "face updates/frame"), ("resolveAttempts", "resolve attempts/frame"),
                    ("fires", "capture fires/frame"), ("hook_avg", "plugin hkPresent ms"),
                    ("present_avg", "inside game Present ms"), ("outside_avg", "game CPU outside plugin ms")):
        r = pearson(fts, [d.get(k) for d in iv])
        if r is not None:
            rows.append((name, f(r, 2)))
    table(rows, ["metric", "r vs frame ms"])

    section("PLUGIN: spikes")
    print("  [PluginSpike] lines: %d; [ResolveBudget] lines %d (%d budget hits); [ResolveSlow] %d (worst %s ms)"
          % (len(pl.spikes), pl.resolve_lines, pl.resolve_hits, len(pl.resolve_slow),
             f(max(pl.resolve_slow), 1) if pl.resolve_slow else "-"))
    for line in sorted(pl.spikes, key=lambda l: -(fnum((re.search(r"frameMs=(" + NUM + ")", l) or [None, None])[1]) or 0))[:max_spikes]:
        print("  " + shorten(line, 420))
    slow = [d for d in iv if (d.get("frame_max") or 0) > 1000]
    if slow:
        print("  intervals with a frame over 1 s: " + ", ".join("#%d (%s ms)" % (iv.index(d), f(d["frame_max"], 0)) for d in slow))


def summary(rt, pl):
    section("SUMMARY")
    if rt and rt.intervals:
        iv = rt.intervals
        gpu_bound = sum(1 for d in iv if str(d.get("verdict", "")).startswith("GPU"))
        print("  runtime: %d/%d intervals GPU-bound; median fps %s" % (gpu_bound, len(iv), f(pct([d.get("fps") for d in iv], 0.5))))
        stages = {}
        for d in iv:
            for k, v in d.get("stages", {}).items():
                stages.setdefault(k, []).append(v)
        if stages:
            topk = sorted(stages.items(), key=lambda kvp: -mean(kvp[1]))[:3]
            print("  heaviest GPU stages: " + ", ".join("%s %s ms" % (k, f(mean(v), 2)) for k, v in topk))
        cs = [d.get("cs_cpu") for d in iv if d.get("cs_cpu") is not None]
        if cs:
            print("  Remix CS thread CPU: median %s ms/frame (caps fps at ~%s once the GPU is not the limit)"
                  % (f(pct(cs, 0.5)), f(1000.0 / max(pct(cs, 0.5), 0.1), 0)))
        if rt.stalls:
            print("  GPU stalls logged: %d (see [GpuStall] lines)" % len(rt.stalls))
    if pl and pl.intervals:
        hooks = [d.get("hook_avg") for d in pl.intervals if d.get("hook_avg") is not None]
        pres = [d.get("present_avg") for d in pl.intervals if d.get("present_avg") is not None]
        outs = [d.get("outside_avg") for d in pl.intervals if d.get("outside_avg") is not None]
        print("  plugin: hkPresent work median %s ms, inside game Present median %s ms, game outside plugin median %s ms"
              % (f(pct(hooks, 0.5), 2), f(pct(pres, 0.5), 1), f(pct(outs, 0.5), 1)))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("logs", nargs="+", help="remix-dxvk.log and/or FO4RemixPlugin.log, or a folder holding them")
    ap.add_argument("--top", type=int, default=12, help="rows in the top-N tables (default 12)")
    ap.add_argument("--spikes", type=int, default=8, help="spike lines to print per log (default 8)")
    args = ap.parse_args()

    paths = []
    for p in args.logs:
        if os.path.isdir(p):
            for name in ("remix-dxvk.log", "FO4RemixPlugin.log"):
                if os.path.exists(os.path.join(p, name)):
                    paths.append(os.path.join(p, name))
        else:
            paths.append(p)
    rt = pl = None
    for p in paths:
        kind = classify(p)
        if kind == "plugin":
            pl = parse_plugin(p)
            print("plugin log:  " + p)
        elif kind == "runtime":
            rt = parse_runtime(p)
            print("runtime log: " + p)
        else:
            print("skipped (not recognised): " + p)
    if rt:
        report_runtime(rt, args.top, args.spikes)
    if pl:
        report_plugin(pl, args.top, args.spikes)
    summary(rt, pl)
    return 0


if __name__ == "__main__":
    sys.exit(main())
