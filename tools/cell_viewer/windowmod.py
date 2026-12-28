"""Writes a mod that moves a family of placed lights onto the window they aim at. CPU only.

For each sent light whose editor ID matches --lights, the source shapes near it are listed with lightgen.py --sources
and the window or glowing pane nearest to the light's axis (a spot) or to the light (an omni) is picked. The light is
replaced by a RectLight on that shape with the same flux times --gain (lightgen.py --from-source --zero-parent).

  python -B tools/cell_viewer/windowmod.py ConcordSpeakeasy --run before --lights "RandomSpot02" --out work/ConcordSpeakeasy/mods_windows

--prefer glow|window   which source kind wins when both are near (default glow: the glowing pane itself)
--max-off UNITS        skip a light whose nearest source is farther than this from its axis (default 160)
"""
import argparse
import fnmatch
import json
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
SOURCE = re.compile(r'^\s*\[(\d+)\]\s+(\w+)\s.*?center \(([-\d.]+), ([-\d.]+), ([-\d.]+)\)')

HEAD = '''#usda 1.0
(
    customLayerData = {
        string lightspeed_game_name = "Fallout4"
        string lightspeed_layer_type = "replacement"
    }
    upAxis = "Z"
)

over "RootNode"
{
    over "lights"
    {
'''


def lightgen(*args):
    r = subprocess.run([sys.executable, '-B', os.path.join(HERE, 'lightgen.py'), *args], capture_output=True, text=True)
    if r.returncode != 0:
        raise SystemExit(r.stdout + r.stderr)
    return r.stdout


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('cell')
    ap.add_argument('--run', default='before')
    ap.add_argument('--lights', action='append', required=True, help='editor ID glob (repeatable)')
    ap.add_argument('--out', required=True, help='mods folder to write (a Windows/mod.usda inside it)')
    ap.add_argument('--gain', type=float, default=1.0)
    ap.add_argument('--prefer', choices=('glow', 'window'), default='glow')
    ap.add_argument('--max-off', type=float, default=160.0)
    ap.add_argument('--radius', type=float, default=300.0)
    ap.add_argument('--extra', help='a file of more blocks to put inside over "lights"')
    args = ap.parse_args()
    with open(os.path.join(HERE, 'work', args.cell, 'runs', args.run, 'lights.json'), encoding='utf-8') as f:
        lights = json.load(f)['lights']
    blocks, used = [], 0
    for l in lights:
        if not l['sent'] or not any(fnmatch.fnmatchcase(l['edid'], g) for g in args.lights):
            continue
        key = l['key']
        text = lightgen(args.cell, '--run', args.run, '--sources', key, '--radius', str(args.radius))
        p = l['position']
        d = l['emitters'][0]['spotDirection'] if l['spot'] else None
        best = None
        for line in text.splitlines():
            m = SOURCE.match(line)
            if not m or m.group(2) not in ('glow', 'window'):
                continue
            if 'boards' in line:
                continue
            c = [float(m.group(i)) for i in (3, 4, 5)]
            v = [c[i] - p[i] for i in range(3)]
            if d:
                t = sum(v[i] * d[i] for i in range(3))
                off = sum((v[i] - t * d[i]) ** 2 for i in range(3)) ** 0.5
                if t < 0:
                    continue
            else:
                off = sum(x * x for x in v) ** 0.5
            rank = (0 if m.group(2) == args.prefer else 1, off)
            if off <= args.max_off and (best is None or rank < best[0]):
                best = (rank, int(m.group(1)), line.strip())
        if not best:
            print('skipped %s %s: no window or pane near its axis' % (key, l['edid']))
            continue
        block = lightgen(args.cell, '--run', args.run, '--key', key, '--from-source', str(best[1]), '--radius',
                         str(args.radius), '--zero-parent', '--gain', str(args.gain))
        blocks.append('        # %s %s -> %s\n' % (l['edid'], l['form'], best[2][:150]))
        blocks.append(''.join('        ' + s + '\n' for s in block.splitlines()))
        used += 1
        print('%s %s -> source %d (%.0f off axis)' % (key, l['edid'], best[1], best[0][1]))
    extra = ''
    if args.extra:
        with open(args.extra, encoding='utf-8') as f:
            extra = f.read()
    folder = os.path.join(args.out, 'Windows')
    os.makedirs(folder, exist_ok=True)
    with open(os.path.join(folder, 'mod.usda'), 'w', encoding='utf-8', newline='\n') as f:
        f.write(HEAD + ''.join(blocks) + extra + '    }\n}\n')
    print('%d lights moved to windows: %s' % (used, os.path.join(folder, 'mod.usda')))


if __name__ == '__main__':
    main()
