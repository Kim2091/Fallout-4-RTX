"""Makes a variant of an exported cell for experiments: the same cell with some shapes left out and some light
families scaled or removed. CPU only. The variant is a cell folder of its own (work/<cell>@<name>), so every cellview
command works on it. The big files are hard links to the source cell's.

  python -B tools/cell_viewer/variant.py ConcordSpeakeasy nowin --drop-shape diamondwindows01 --scale-light RandomSpot*=0

--drop-shape TEXT     leaves out every shape whose "model|shape|material" contains TEXT (case-insensitive, repeatable)
--scale-light GLOB=F  multiplies the fade of placed lights whose editor ID matches GLOB by F (repeatable; 0 removes
                      them; the first matching rule wins). The scaled fade goes through the plugin's own light code.
--keep-light GLOB     removes every light that matches no --keep-light (repeatable)
--list                prints the light families and the window-like shapes of the cell and exits
"""
import argparse
import fnmatch
import json
import os
import shutil
from collections import Counter

HERE = os.path.dirname(os.path.abspath(__file__))
WORK = os.path.join(HERE, 'work')
LINKED = ('meshes.bin', 'textures.bin')
COPIED = ('scene.json', 'cameras.json', 'viewer.json')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('cell')
    ap.add_argument('name', nargs='?')
    ap.add_argument('--drop-shape', action='append', default=[])
    ap.add_argument('--scale-light', action='append', default=[])
    ap.add_argument('--keep-light', action='append', default=[])
    ap.add_argument('--list', action='store_true')
    args = ap.parse_args()
    src = os.path.join(WORK, args.cell)
    with open(os.path.join(src, 'scene.json'), encoding='utf-8') as f:
        scene = json.load(f)
    mats = scene['materials']

    def text(m):
        return ('%s|%s|%s' % (m['model'], m['shape'], mats[m['material']]['source'])).lower()

    if args.list:
        fam = Counter(l['edid'] for l in scene['lights'])
        for k, n in fam.most_common():
            print('%4d  %s' % (n, k))
        for m in scene['meshes']:
            t = text(m)
            if any(w in t for w in ('window', 'glass', 'skylight')):
                print('shape %d  %s  [%s, %s]' % (m['id'], t, m['mode'], m['why']))
        return
    if not args.name:
        raise SystemExit('a variant name is needed')
    dst = os.path.join(WORK, '%s@%s' % (args.cell, args.name))
    os.makedirs(dst, exist_ok=True)
    for n in LINKED:
        p = os.path.join(dst, n)
        if not os.path.exists(p):
            os.link(os.path.join(src, n), p)
    for n in COPIED:
        if os.path.exists(os.path.join(src, n)):
            shutil.copyfile(os.path.join(src, n), os.path.join(dst, n))

    drops = [d.lower() for d in args.drop_shape]
    dropped_meshes = {m['id'] for m in scene['meshes'] if any(d in text(m) for d in drops)}
    rules = [(r.rsplit('=', 1)[0], float(r.rsplit('=', 1)[1])) for r in args.scale_light]
    edid = {l['form']: l['edid'] for l in scene['lights']}
    out, n_inst, n_light, n_scaled = [], 0, 0, 0
    skip_attached = False
    with open(os.path.join(src, 'host_scene.txt'), encoding='utf-8') as f:
        for line in f:
            t = line.split()
            if not t:
                continue
            if t[0] == 'attached' and skip_attached:
                continue
            skip_attached = False
            if t[0] == 'instance' and int(t[1]) in dropped_meshes:
                n_inst += 1
                continue
            if t[0] == 'light':
                e = edid.get(t[1], '')
                scale = 1.0
                if args.keep_light and not any(fnmatch.fnmatchcase(e, g) for g in args.keep_light):
                    scale = 0.0
                else:
                    for g, s in rules:
                        if fnmatch.fnmatchcase(e, g):
                            scale = s
                            break
                if scale == 0.0:
                    n_light += 1
                    skip_attached = True
                    continue
                if scale != 1.0:
                    # Fields: 11 = the base fade, 14 = the reference's fade delta ('-' when it has none).
                    base = float(t[11])
                    delta = 0.0 if t[14] == '-' else float(t[14])
                    t[14] = repr((base + delta) * scale - base)
                    line = ' '.join(t) + '\n'
                    n_scaled += 1
            out.append(line)
    with open(os.path.join(dst, 'host_scene.txt'), 'w', encoding='utf-8', newline='\n') as f:
        f.writelines(out)
    with open(os.path.join(dst, 'variant.json'), 'w', encoding='utf-8') as f:
        json.dump({'source': args.cell, 'dropShape': args.drop_shape, 'scaleLight': args.scale_light,
                   'keepLight': args.keep_light, 'instancesDropped': n_inst, 'lightsRemoved': n_light,
                   'lightsScaled': n_scaled}, f, indent=1)
    print('%s: %d instances left out (%d shapes), %d lights removed, %d scaled' %
          (dst, n_inst, len(dropped_meshes), n_light, n_scaled))


if __name__ == '__main__':
    main()
