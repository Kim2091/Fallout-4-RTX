"""Compact view of a cell-viewer run for a light-editing agent.

Usage:
  python -B tools/cell_viewer/brief.py <cell> --run <name> [--top 40]
      Prints per-view luma, light totals and the lights worth a look (sent with no fixture, by flux), one line each,
      and writes runs/<name>/small.png: the contact sheet at half size.
  python -B tools/cell_viewer/brief.py <cell> --compare <before> <after>
      Prints the compare numbers and writes runs/compare_<before>_<after>/diff_small.png: only the difference panels,
      half size.
  python -B tools/cell_viewer/brief.py <cell> --light <key>
      Prints one light's full record from the newest run that has it.
  python -B tools/cell_viewer/brief.py <cell> --sources <key> [--radius 300]
  python -B tools/cell_viewer/brief.py <cell> --sources-all [--top 20] [--run <name>]
      The source shapes near a light (lightgen.py): windows and their openings, glowing, sign, screen, lamp and fire
      shapes, with centers, sizes and room-facing normals, numbered for `lightgen.py --from-source`.
"""
import argparse
import json
import pathlib
import sys

from PIL import Image

WORK = pathlib.Path(__file__).resolve().parent / "work"


def cell_dir(cell):
    d = WORK / cell
    if not d.is_dir():
        sys.exit(f"no work folder for {cell}; export it first")
    return d


def load(path):
    return json.loads(path.read_text(encoding="utf-8"))


def half(src, dst, crop_cols=None):
    img = Image.open(src)
    if crop_cols:
        w = img.width // crop_cols[1]
        img = img.crop((w * crop_cols[0], 0, w * (crop_cols[0] + 1), img.height))
    img = img.resize((max(1, img.width // 2), max(1, img.height // 2)), Image.LANCZOS)
    img.save(dst)
    return dst


def run_brief(cell, run, top):
    rd = cell_dir(cell) / "runs" / run
    stats = load(rd / "stats.json")
    lights = load(rd / "lights.json")
    print(f"{cell} run {run}")
    for name, v in stats.items():
        if not isinstance(v, dict):
            continue
        print(f"  {name}: mean {v.get('meanLuma')} median {v.get('medianLuma')} "
              f"clipped {v.get('clippedShare')} black {v.get('nearBlackShare')} lights in view {len(v.get('lightsInView') or [])}")
    tot = lights.get("totals", {})
    print("  totals: " + "; ".join(f"{k} {t.get('lights')} lights flux {round(t.get('flux', 0))}" for k, t in tot.items()))
    rows = [l for l in lights.get("lights", []) if str(l.get("status", "")).startswith("sent")
            and l.get("fixture") in (None, "none")]
    rows.sort(key=lambda l: -sum(e.get("flux", 0) for e in l.get("emitters", [])))
    print(f"  sent lights with no fixture: {len(rows)} (showing {min(top, len(rows))}, by flux)")
    for l in rows[:top]:
        em = l.get("emitters", [{}])
        e0 = em[0] if em else {}
        pos = e0.get("position") or l.get("position")
        pos = tuple(round(x) for x in pos) if pos else None
        print(f"  {l.get('key')} {l.get('status')} class={l.get('class')} pos={pos} r={l.get('radius')} "
              f"fade={l.get('fade')} flux={round(sum(e.get('flux', 0) for e in em))} {l.get('edid') or l.get('base') or ''}")
    small = half(rd / "sheet.png", rd / "small.png")
    print(f"  image: {small}")


def compare_brief(cell, before, after):
    cd = cell_dir(cell) / "runs" / f"compare_{before}_{after}"
    c = load(cd / "compare.json")
    for name, v in c.get("views", {}).items():
        print(f"  {name}: mean {v.get('meanLumaBefore')} -> {v.get('meanLumaAfter')}, changed share {v.get('changedShare')}")
    ls = c.get("lights", {})
    print(f"  lights: {len(ls.get('added', []))} added, {len(ls.get('removed', []))} removed, {len(ls.get('changed', []))} changed")
    img = Image.open(cd / "compare.png")
    w = img.width // 3
    diff = img.crop((2 * w, 0, img.width, img.height))
    diff = diff.resize((diff.width // 2, diff.height // 2), Image.LANCZOS)
    out = cd / "diff_small.png"
    diff.save(out)
    print(f"  image: {out}")


def light_brief(cell, key):
    runs = sorted((cell_dir(cell) / "runs").glob("*/lights.json"), key=lambda p: p.stat().st_mtime, reverse=True)
    for p in runs:
        for l in load(p).get("lights", []):
            if l.get("key") == key:
                print(p.parent.name)
                print(json.dumps(l, indent=1))
                return
    sys.exit(f"no light {key}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("cell")
    ap.add_argument("--run")
    ap.add_argument("--top", type=int, default=40)
    ap.add_argument("--compare", nargs=2)
    ap.add_argument("--light")
    ap.add_argument("--sources")
    ap.add_argument("--sources-all", action="store_true")
    ap.add_argument("--radius", type=float, default=300.0)
    a = ap.parse_args()
    if a.sources or a.sources_all:
        sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
        import lightgen
        args = [a.cell, "--radius", str(a.radius)]
        args += ["--sources", a.sources] if a.sources else ["--sources-all", "--top", str(a.top)]
        if a.run:
            args += ["--run", a.run]
        lightgen.main(args)
        return
    if a.compare:
        compare_brief(a.cell, *a.compare)
    elif a.light:
        light_brief(a.cell, a.light)
    elif a.run:
        run_brief(a.cell, a.run, a.top)
    else:
        sys.exit("give --run, --compare or --light")


if __name__ == "__main__":
    main()
