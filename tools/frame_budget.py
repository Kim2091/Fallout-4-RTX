#!/usr/bin/env python3
"""Where every millisecond of a frame goes, place by place, from the logs of a benchmark run.

  python3 tools/frame_budget.py RUN                 one row per place, then each place's steps by cost
  python3 tools/frame_budget.py RUN --places        only the table
  python3 tools/frame_budget.py RUN --place NAME    only the places whose name contains NAME
  python3 tools/frame_budget.py BEFORE AFTER        the same places of two runs, the differences by size
  options: --top N (steps per list, 12), --min MS (smallest difference listed, 0.05)

RUN is a folder with remix-dxvk.log, FO4RemixPlugin.log and steps.txt.results.jsonl. A place is a `stats NAME SECONDS` step of the
test route. A run without such steps is cut at every `coc`, `cow`, `set gamehour` and `fw` instead.

What the columns are, all in ms per frame:
  frame      the time from one picture to the next (fps, p50, p95 and p99 come from it)
  card       the graphics card at work, unexplained time included, waiting not
  render     the runtime's render thread at work (it records all commands, the game's and the ray tracing)
  game       the game thread at work, split into the game (with other plugins) and this plugin
  limit      what holds the frame rate
  ?          behind card, render and game: the part of it that no step explains

It reads, inside the place's time: [PerfFrame] [PerfGpu] [PerfCpu] [PerfApi] [SceneStats] and [FrameBalance] of the runtime
(rtx.profile.detailedLogging), and [PerfPlace] and [PerfCalls] of the plugin. In logs without [FrameBalance] the card's steps are the
ones of [PerfGpu] and "?" is what they leave of the card's busy time. The results file holds durations only, so its own time of last
change gives the clock: keep it when copying a run (cp -p). Standard library only.
"""

import argparse
import datetime
import json
import os
import re
import statistics
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
NUM = r"-?\d+(?:\.\d+)?(?:e[-+]?\d+)?"
PAIR = re.compile(r"(\S+?)=(" + NUM + r")(?=[\s|]|$)")
DAY = 86400.0
SHORT_OF_MEMORY = 0.88  # of the card's budget: from here on far objects and micromaps are left out, so a place looks cheaper or dearer


# ---------------------------------------------------------------- reading

def pairs(text):
    return {k: float(v) for k, v in PAIR.findall(text)}


def frame_times(line):
    """[PerfFrame]: the number of frames and the frame times. The figures after them have the same names."""
    head, _, rest = line.partition(" | ")
    return {**pairs(head), **pairs(rest.partition(" | ")[0])}


def balance(line):
    """A [FrameBalance] line: its sums, and the parts of each list."""
    head, *lists = line.split(" | ")
    out = {"facts": pairs(head), "steps": {}, "idle": {}, "unexplained": {}, "engine by module": {}}
    for text in lists:
        title, _, rest = text.partition(":")
        if title.strip() in out:
            out[title.strip()] = pairs(rest)
    return out


def percentiles(line):
    """name=p50/p95/max -> the median."""
    return {k: float(v) for k, v in re.findall(r"(\S+?)=(" + NUM + r")/" + NUM + "/", line)}


class Interval:
    """What the runtime logged at once for one interval of frames."""

    def __init__(self, begin, end):
        self.begin, self.end = begin, end
        self.lines = {}


def read_runtime(path, clock_end):
    """The intervals of remix-dxvk.log, with their time as seconds since 1970."""
    day = datetime.datetime.fromtimestamp(clock_end).replace(hour=0, minute=0, second=0, microsecond=0).timestamp()
    out = []
    last = None
    with open(path, errors="replace") as log:
        for line in log:
            m = re.match(r"\[(\d+):(\d+):([\d.]+)\] \w+:\s+\[(\w+)\] ?(.*)", line)
            if not m or m[4] not in ("PerfFrame", "PerfGpu", "PerfCpu", "PerfApi", "SceneStats", "FrameBalance", "PerfGpuOrder"):
                continue
            t = day + int(m[1]) * 3600 + int(m[2]) * 60 + float(m[3])
            if t > clock_end + DAY / 2:
                t -= DAY  # the run went past midnight
            kind, text = m[4], m[5]
            if kind == "PerfFrame":
                f = frame_times(text)
                if "frames" not in f or "avg" not in f:
                    continue
                spans = f["frames"] * f["avg"] / 1000.0
                out.append(Interval(max(t - spans, last or 0.0), t))
                last = t
            if not out or t - out[-1].end > 2.0:
                continue
            if kind == "FrameBalance":
                kind += " " + (re.search(r"side=(\w+)", text) or [None, "?"])[1]
            out[-1].lines[kind] = text
    return out


def read_steps(run):
    """The steps of the test route as (begin, end, record). The file holds how long each took and was last written at the end."""
    path = os.path.join(run, "steps.txt.results.jsonl")
    with open(path, errors="replace") as f:
        records = [json.loads(line) for line in f if line.strip()]
    end = t = os.path.getmtime(path)
    out = []
    for r in reversed(records):
        begin = t - r.get("ms", 0) / 1000.0
        out.append((begin, t, r))
        t = begin
    return out[::-1], end


def cut_places(steps, end):
    """Name -> (begin, end, where it was). Measuring steps, or else every stay at a place, hour and weather."""
    out = {}

    def add(name, begin, finish, where):
        key, n = name, 2
        while key in out:
            key, n = "%s#%d" % (name, n), n + 1
        out[key] = (begin, finish, where)

    for begin, finish, r in steps:
        words = r["cmd"].split()
        if words[0] == "stats" and len(words) > 1:
            add(words[1], begin, finish, r.get("state", {}).get("place", ""))
    if out:
        return out, True

    at = {}
    since = None
    where = ""
    for begin, finish, r in steps + [(end, end, {"cmd": "end"})]:
        words = r["cmd"].split()
        change = None
        if words[0] == "console" and len(words) > 2:
            if words[1] in ("coc", "cow"):
                change = {"place": " ".join(words[2:])}
            elif words[1] == "set" and "gamehour" in words:
                change = {"hour": words[-1]}
            elif words[1] == "fw":
                change = {"weather": words[2].upper()}
        if change or words[0] == "end":
            if since is not None and at.get("place"):
                name = "_".join([at["place"].replace(" ", ",")] + ["%s%s" % (k[0], at[k]) for k in ("hour", "weather") if k in at])
                add(name, since, begin, where)
            if not change:
                break
            at = {**change} if "place" in change and "hour" not in at else {**at, **change}
            since = finish
        where = r.get("state", {}).get("place", where)
    return out, False


def read_plugin(path):
    """[PerfPlace] and [PerfCalls] by name, in the order they were written."""
    out = {}
    if not os.path.exists(path):
        return out
    names = {}
    with open(path, errors="replace") as log:
        for line in log:
            m = re.search(r"\[(PerfPlace|PerfCalls)\] name=(\S+) (.*)", line)
            if not m:
                continue
            if m[1] == "PerfPlace":
                n = names[m[2]] = names.get(m[2], 0) + 1
                facts, _, where = m[3].partition(" | ")
                out[m[2] if n == 1 else "%s#%d" % (m[2], n)] = {"facts": pairs(facts), "where": where.strip(), "calls": {}}
            else:
                n = names.get(m[2], 1)
                place = out.get(m[2] if n == 1 else "%s#%d" % (m[2], n))
                if place:
                    place["calls"] = pairs(m[3].rpartition("): ")[2])
    return out


def read_names():
    """Return address in the game's exe -> what is called there (tools/re/calls-<version>.tsv)."""
    out = {}
    path = os.path.join(HERE, "re", "calls-1.7.104.tsv")
    if os.path.exists(path):
        with open(path, encoding="utf-8") as f:
            for line in f:
                cells = line.rstrip("\n").split("\t")
                if len(cells) == 4 and not line.startswith("#"):
                    out[cells[0]] = cells[3] or ("calls %s" % cells[2] if cells[2] else "a call through a pointer")
    return out


# ---------------------------------------------------------------- one place

def average(values, weights):
    total = sum(weights)
    return sum(v * w for v, w in zip(values, weights)) / total if total else 0.0


def merge_balances(intervals, side, weight_key):
    """The average of several [FrameBalance] lines of one side. A step a line does not name is under what that line calls small."""
    lines = [balance(i.lines["FrameBalance " + side]) for i in intervals if "FrameBalance " + side in i.lines]
    lines = [b for b in lines if b["facts"].get(weight_key)]
    if not lines:
        return None
    weights = [b["facts"][weight_key] for b in lines]
    out = {"facts": {}}
    for k in {k for b in lines for k in b["facts"]}:
        out["facts"][k] = average([b["facts"].get(k, 0.0) for b in lines], weights)
    for part in ("steps", "idle", "unexplained"):
        out[part] = {k: average([b[part].get(k, 0.0) for b in lines], weights) for k in {k for b in lines for k in b[part]}}
    return out


class Place:
    """One place's figures; what a log does not have stays None."""

    def __init__(self, name, begin, end, where, intervals, plugin):
        self.name, self.where = name, where
        self.fps = self.frame = self.p50 = self.p95 = self.p99 = None
        self.card = self.card_unknown = self.render = self.render_unknown = None
        self.engine = self.plugin = self.game_unknown = self.limit_wait = self.present_wait = None
        self.steps = {"card": {}, "render": {}, "game": {}}
        self.idle = {"card": {}, "render": {}, "game": {}}
        self.unknown = {"card": {}, "render": {}, "game": {}}
        self.modules, self.calls, self.scene, self.api = {}, {}, {}, {}
        self.memory = None
        self.exact = True

        def inside(i):
            return (min(i.end, end + 0.5) - max(i.begin, begin)) / max(i.end - i.begin, 1e-3)

        mine = [i for i in intervals if inside(i) > 0.9]
        if not mine:
            mine = [i for i in intervals if inside(i) > 0.5]
            self.exact = False
        self.intervals = len(mine)
        if mine:
            self.read_runtime(mine)
        if plugin:
            self.read_plugin(plugin)

    def read_runtime(self, mine):
        frames = [(frame_times(i.lines["PerfFrame"]), i.lines["PerfFrame"]) for i in mine]
        weights = [f["frames"] for f, _ in frames]
        self.frame = average([f["avg"] for f, _ in frames], weights)
        self.fps = 1000.0 / self.frame if self.frame else None
        self.p50 = statistics.median(f["p50"] for f, _ in frames)
        self.p95 = statistics.median(f["p95"] for f, _ in frames)
        self.p99 = max(f["p99"] for f, _ in frames)

        card = merge_balances(mine, "card", "samples")
        if card:
            # The sampled frames stand for all of the interval.
            self.card = card["facts"]["frameMs"] - card["facts"]["idle"]
            self.card_unknown = card["facts"]["unexplained"]
            self.steps["card"] = dict(card["steps"], **{"(small steps)": card["facts"]["small"]})
            self.idle["card"], self.unknown["card"] = card["idle"], card["unexplained"]
        else:
            gpu = [percentiles(i.lines["PerfGpu"]) for i in mine if "PerfGpu" in i.lines]
            for k in {k for g in gpu for k in g}:
                self.steps["card"][k] = statistics.median(g.get(k, 0.0) for g in gpu)
            idle = [re.search(r"gpuIdle=([\d.]+)%", line) for _, line in frames]
            self.card = self.frame * (1.0 - average([float(m[1]) if m else 0.0 for m in idle], weights) / 100.0)
            self.card_unknown = self.card - sum(self.steps["card"].values()) if gpu else None
            if gpu:
                self.unknown["card"] = {"all": self.card_unknown}

        cpu = [pairs(i.lines["PerfCpu"]) for i in mine if "PerfCpu" in i.lines]
        render = merge_balances(mine, "render", "frames")
        if render:
            self.render = render["facts"]["frameMs"] - render["facts"]["idle"]
            self.render_unknown = render["facts"]["unexplained"]
            self.steps["render"] = dict(render["steps"], **{"(small steps)": render["facts"]["small"]})
            self.idle["render"], self.unknown["render"] = render["idle"], render["unexplained"]
        elif cpu:
            self.render = statistics.median(c.get("csThreadCpuMsPerFrame", 0.0) for c in cpu)
            lines = [percentiles(i.lines["PerfCpu"]) for i in mine if "PerfCpu" in i.lines]
            for name in ("inject", "scenePrep", "retainedReplay", "apiDraws", "texUpload", "flush"):
                self.steps["render"][name] = statistics.median(p.get(name, 0.0) for p in lines)
            self.steps["render"]["inject"] = max(0.0, self.steps["render"]["inject"] - self.steps["render"]["scenePrep"])

        for i in mine:
            if "PerfApi" in i.lines:
                self.api["remixApiUs"] = pairs(i.lines["PerfApi"]).get("totalUsPerFrame", 0.0)
            if "SceneStats" in i.lines:
                facts = pairs(i.lines["SceneStats"])
                for k in ("tlasInstances", "surfaces", "tris", "active", "alphaTestedInstances", "mergedBlasBuilt", "mergedBlasRefit",
                          "perGeomBuilt", "perGeomRefit"):
                    if k in facts:
                        self.scene[k] = facts[k]
                self.read_memory(i.lines["SceneStats"])

    def read_memory(self, line):
        """Card memory in use and its budget, at the fullest interval. Close to the budget the runtime and the plugin leave things out."""
        used, budget = (re.search(r"\b%s=(\d+)" % k, line) for k in ("driverUsed", "budget"))
        micromaps = re.search(r"ommCacheMiB=(\d+)/(\d+)", line)
        if not used or not budget or not int(budget[1]):
            return
        now = (int(used[1]) / int(budget[1]), int(used[1]), int(budget[1]), bool(micromaps) and int(micromaps[2]) == 0)
        no_micromaps = now[3] or bool(self.memory and self.memory[3])
        self.memory = max(now, self.memory or now)[:3] + (no_micromaps,)

    def short_of_memory(self):
        return bool(self.memory) and (self.memory[0] >= SHORT_OF_MEMORY or self.memory[3])

    def read_plugin(self, plugin):
        f = plugin["facts"]
        if not f.get("frames"):
            return
        self.where = plugin["where"] or self.where
        self.fps, self.frame = f.get("fps"), f.get("frameMs")
        self.p50, self.p95, self.p99 = f.get("p50"), f.get("p95"), f.get("p99")
        self.engine, self.plugin = f.get("engineMs"), f.get("pluginMs")
        self.present_wait, self.limit_wait = f.get("presentWaitMs"), f.get("limitWaitMs")
        self.game_unknown = f.get("unexplainedMs")
        self.idle["game"] = {"presentWait": self.present_wait or 0.0, "limitWait": self.limit_wait or 0.0}
        for k, v in f.items():
            if k.startswith("engineIn."):
                self.modules[k[9:]] = v
            elif k.startswith("unexplained."):
                self.unknown["game"][k[12:]] = v
            elif k.startswith(("plugin.", "engine.")):
                self.steps["game"][k] = v
        if "smallMs" in f:
            self.steps["game"]["(small steps)"] = f["smallMs"]
        else:  # a plugin that does not split its time yet
            self.steps["game"].update({"plugin": self.plugin or 0.0, "engine": self.engine or 0.0})
        for k in ("engineWaitingMs", "captureHookMs", "threadCpuMs", "draws", "drawables", "lights", "engineSamples"):
            if k in f:
                self.scene[k] = f[k]
        self.calls = plugin["calls"]

    def game(self):
        return None if self.engine is None else self.engine + self.plugin

    def limit(self):
        """What holds the frame rate: the one that works nearly the whole frame."""
        if not self.frame:
            return "-"
        busy = [((self.card or 0.0) / self.frame, "card"), ((self.render or 0.0) / self.frame, "render thread")]
        if self.game() is not None:
            busy.append((self.game() / self.frame, "game thread (%s)" % ("game" if self.engine >= self.plugin else "plugin")))
        share, name = max(busy)
        if (self.limit_wait or 0.0) >= 0.1 * self.frame and share < 0.95:
            return "frame rate limit"
        if share >= 0.9:
            return name
        if self.game() is None:
            return "not the %s (%.0f%%): game thread or frame rate limit" % (name, 100.0 * share)
        return "mixed, most: %s %.0f%%" % (name, 100.0 * share)


class Run:
    def __init__(self, folder):
        self.folder = folder
        steps, end = read_steps(folder)
        cuts, self.measured = cut_places(steps, end)
        intervals = read_runtime(os.path.join(folder, "remix-dxvk.log"), end)
        plugin = read_plugin(os.path.join(folder, "FO4RemixPlugin.log"))
        self.places, self.empty = {}, []
        for name, (begin, finish, where) in cuts.items():
            p = Place(name, begin, finish, where, intervals, plugin.get(name) if self.measured else None)
            if p.frame:
                self.places[name] = p
            else:
                self.empty.append(name)


# ---------------------------------------------------------------- writing

def ms(v, digits=2):
    return "-" if v is None else "%.*f" % (digits, v)


def table(headers, rows):
    widths = [max(len(str(r[i])) for r in [headers] + rows) for i in range(len(headers))]
    for n, r in enumerate([headers] + rows):
        print("  ".join(str(c).ljust(w) if i == 0 or i == len(headers) - 1 else str(c).rjust(w)
                        for i, (c, w) in enumerate(zip(r, widths))).rstrip())
        if n == 0:
            print("  ".join("-" * w for w in widths))


NAMES = {}


def label(step):
    m = re.match(r"engine\.(own\.)?([0-9A-F]+)$", step)
    if not m:
        return step
    if m[1]:
        return "%s (its own code)" % step
    return "%s (%s)" % (step, NAMES[m[2]]) if m[2] in NAMES else step


def step_lines(steps, top, whole):
    rows = sorted(((v, k) for k, v in steps.items() if abs(v) >= 0.005), reverse=True)
    for v, k in rows[:top]:
        print("    %7.2f  %4.1f%%  %s" % (v, 100.0 * v / whole if whole else 0.0, label(k)))
    if len(rows) > top:
        print("    %7.2f         %d more" % (sum(v for v, _ in rows[top:]), len(rows) - top))


def show_table(run):
    print("%s: %d places%s" % (run.folder, len(run.places), "" if run.measured else " (no `stats` steps: cut at each change of place, hour and weather)"))
    rows = []
    for p in run.places.values():
        rows.append([p.name + ("" if p.exact else " ~") + (" !" if p.short_of_memory() else ""), ms(p.fps, 1), ms(p.frame), ms(p.p50, 1), ms(p.p95, 1), ms(p.p99, 1),
                     ms(p.card), ms(p.card_unknown), ms(p.render), ms(p.render_unknown), ms(p.game()), ms(p.engine), ms(p.plugin),
                     ms(p.game_unknown), ms(p.limit_wait), p.limit()])
    table(["place", "fps", "frame", "p50", "p95", "p99", "card", "?", "render", "?", "game", "of it game", "plugin", "?", "limit wait",
           "held by"], rows)
    if any(not p.exact for p in run.places.values()):
        print("~ no interval lies fully inside: measure longer, or set rtx.profile.detailedLogIntervalFrames lower")
    if any(p.short_of_memory() for p in run.places.values()):
        print("! short of card memory: parts of the scene were left out, do not compare this place with another run")
    if run.empty:
        print("without a full interval of the runtime's log: " + ", ".join(run.empty))


def show_place(p, top):
    print()
    print("== %s: %s fps, held by: %s" % (p.name, ms(p.fps, 1), p.limit()))
    if p.where:
        print("   " + p.where)
    if p.scene:
        print("   " + ", ".join("%s %.6g" % (k, v) for k, v in p.scene.items()))
    if p.memory:
        print("   card memory %d of %d MiB (%.0f%%)%s%s" % (p.memory[1], p.memory[2], 100.0 * p.memory[0],
              ", no room for micromaps" if p.memory[3] else "", ", SHORT" if p.short_of_memory() else ""))
    for side, title, busy in (("card", "graphics card", p.card), ("render", "render thread", p.render), ("game", "game thread", p.game())):
        if not p.steps[side]:
            continue
        print("  %s: %s ms at work" % (title, ms(busy)))
        step_lines(p.steps[side], top, p.frame)
        for title, parts in (("waits", p.idle[side]), ("unexplained", p.unknown[side])):
            text = ", ".join("%s %.2f" % (k, v) for k, v in sorted(parts.items(), key=lambda kv: -kv[1]) if abs(v) >= 0.005)
            if text:
                print("    %s: %s" % (title, text))
    if p.modules:
        print("  the game's part by the module that ran: " + ", ".join("%s %.2f" % kv for kv in sorted(p.modules.items(), key=lambda kv: -kv[1])))
    deep = sorted(((v, k) for k, v in p.calls.items() if ">" in k), reverse=True)[:top]
    if deep:
        print("  calls inside the game's steps: " + ", ".join("%s %.2f" % (k, v) for v, k in deep))


def compare(a, b, args):
    names = [n for n in a.places if n in b.places and wanted(n, args)]
    print("before: %s\nafter:  %s" % (a.folder, b.folder))
    missing = [n for n in a.places if n not in b.places] + [n for n in b.places if n not in a.places]
    if missing:
        print("only in one of them: " + ", ".join(missing))
    if not names:
        sys.exit("no place in both runs")
    short = [n for n in names if a.places[n].short_of_memory() or b.places[n].short_of_memory()]
    if short:
        print("short of card memory in one of them, not comparable: " + ", ".join(short))

    def change(x, y, digits=2):
        return "-" if x is None or y is None else "%.*f>%.*f (%+.*f)" % (digits, x, digits, y, digits, y - x)

    rows = []
    for n in names:
        p, q = a.places[n], b.places[n]
        rows.append([n, change(p.fps, q.fps, 1), change(p.frame, q.frame), change(p.p99, q.p99, 1), change(p.card, q.card),
                     change(p.render, q.render), change(p.engine, q.engine), change(p.plugin, q.plugin), q.limit()])
    table(["place", "fps", "frame", "p99", "card", "render", "game", "plugin", "held by (after)"], rows)

    totals = {}
    for n in names:
        p, q = a.places[n], b.places[n]
        found = []
        for side in ("card", "render", "game"):
            for part in (0, 1):
                x, y = ((p.steps, q.steps), (p.unknown, q.unknown))[part]
                x, y = x[side], y[side]
                if not x or not y:
                    continue
                for k in set(x) | set(y):
                    key = side + (" unexplained: " if part else ": ") + label(k)
                    d = y.get(k, 0.0) - x.get(k, 0.0)
                    totals.setdefault(key, []).append(d)
                    # A step that only one of them names is small in the other, not zero.
                    found.append((d, key, x.get(k), y.get(k)))
        found = sorted((f for f in found if abs(f[0]) >= args.min), key=lambda f: -abs(f[0]))
        print("\n== %s" % n)
        for d, key, x, y in found[:args.top]:
            print("    %+7.2f  %s  %s > %s" % (d, key, ms(x) if x is not None else "small", ms(y) if y is not None else "small"))
        if not found:
            print("    nothing changed by %.2f ms or more" % args.min)
        elif len(found) > args.top:
            print("             %d more" % (len(found) - args.top))
    print("\n== average over the %d places" % len(names))
    mean = sorted(((sum(d) / len(names), k, len(d)) for k, d in totals.items()), key=lambda t: -abs(t[0]))
    for d, k, _ in [m for m in mean if abs(m[0]) >= args.min][:args.top]:
        print("    %+7.2f  %s" % (d, k))


def wanted(name, args):
    return not args.place or any(p.lower() in name.lower() for p in args.place)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("run")
    parser.add_argument("after", nargs="?")
    parser.add_argument("--places", action="store_true")
    parser.add_argument("--place", action="append")
    parser.add_argument("--top", type=int, default=12)
    parser.add_argument("--min", type=float, default=0.05)
    args = parser.parse_args()
    NAMES.update(read_names())
    run = Run(args.run)
    if args.after:
        compare(run, Run(args.after), args)
        return
    run.places = {k: v for k, v in run.places.items() if wanted(k, args)}
    if not run.places:
        sys.exit("no place with log lines inside: is rtx.profile.detailedLogging on, and does steps.txt.results.jsonl still have the "
                 "time it was written at?")
    show_table(run)
    if not args.places:
        for p in run.places.values():
            show_place(p, args.top)


if __name__ == "__main__":
    try:
        main()
    except BrokenPipeError:
        pass
