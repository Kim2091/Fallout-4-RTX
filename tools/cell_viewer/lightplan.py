"""Builds a cell's LightPass mod.usda from a plain-text light plan, so an agent never writes USD transforms.

Usage: python -B tools/cell_viewer/lightplan.py <cell> [--plan FILE] [--mod FILE]
Defaults: work/<cell>/lightplan.txt -> work/<cell>/mods/LightPass/mod.usda

Plan lines (anything after # is the reason, copied into the mod as a comment):
  remove <key>                                   # turn the light off
  keep <key>                                     # no change (notes only)
  source <key> <N> [gain=G] [keep-parent]        # a light on source N of `brief.py --sources <key>`; the floating
                                                 #   light goes off unless keep-parent
  shape <key> rect|disk|sphere|cylinder center=x,y,z [normal=x,y,z] [size=w,h] [radius=r] [length=l]
        [gain=G] [color=r,g,b] [keep-parent]     # a light from world values (game units and axes)
Each line is checked; errors are listed and the mod is written from the valid lines.
"""
import argparse
import pathlib
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import lightgen  # noqa: E402

WORK = pathlib.Path(__file__).resolve().parent / 'work'


def opts(tokens):
    flags, values = set(), {}
    for t in tokens:
        if '=' in t:
            k, v = t.split('=', 1)
            values[k] = v
        else:
            flags.add(t)
    return flags, values


def nums(text):
    return tuple(float(x) for x in text.split(','))


def build(cell, plan_path, mod_path):
    blocks, removes, errors, count = [], [], [], 0
    for n, raw in enumerate(plan_path.read_text(encoding='utf-8').splitlines(), 1):
        line, _, why = raw.partition('#')
        parts = line.split()
        if not parts:
            continue
        verb, rest = parts[0].lower(), parts[1:]
        try:
            if verb == 'keep':
                continue
            if verb == 'remove':
                key = rest[0] if rest[0].startswith('light_') else 'light_' + rest[0]
                removes.append((key, why.strip()))
            elif verb == 'source':
                flags, values = opts(rest[2:])
                blocks.append(lightgen.from_source(cell, rest[0], int(rest[1]), gain=float(values.get('gain', 1.0)),
                                                   zero_parent='keep-parent' not in flags))
            elif verb == 'shape':
                flags, values = opts(rest[2:])
                blocks.append(lightgen.generate(
                    cell, rest[0], rest[1], nums(values['center']),
                    normal=nums(values['normal']) if 'normal' in values else None,
                    size=nums(values['size']) if 'size' in values else None,
                    radius=float(values['radius']) if 'radius' in values else None,
                    length=float(values['length']) if 'length' in values else None,
                    gain=float(values.get('gain', 1.0)),
                    color=nums(values['color']) if 'color' in values else None,
                    zero_parent='keep-parent' not in flags))
            else:
                raise ValueError(f'unknown verb {verb!r}')
            count += 1
            if why.strip() and verb in ('source', 'shape'):
                b = blocks[-1].split('\n')
                blocks[-1] = '\n'.join([b[0], b[1], '    # ' + why.strip()] + b[2:])
        except (SystemExit, Exception) as e:  # noqa: BLE001 - every bad line is reported, not fatal
            errors.append(f'line {n}: {raw.strip()} -> {e}')
    merged = lightgen.merge_blocks(blocks)
    taken = {b.split('\n')[0] for b in merged}
    pad = ' ' * 8
    body = [pad + l if l else l for b in merged for l in b.split('\n')]
    for key, why in removes:
        if any(key in t for t in taken):
            errors.append(f'{key}: both removed and given a new light; kept the new light')
            continue
        # The runtime ignores `active = false` on a light override; a zero intensity switches the light off.
        body += [pad + '# ' + (why or 'removed'), pad + f'over "{key}"', pad + '{',
                 pad + '    float inputs:intensity = 0', pad + '}']
    mod_path.parent.mkdir(parents=True, exist_ok=True)
    mod_path.write_text(lightgen.MOD_HEADER + '\n'.join(body) + '\n    }\n}\n', encoding='utf-8')
    print(f'wrote {mod_path}: {count} lines applied, {len(errors)} errors')
    for e in errors:
        print('  ' + e)
    return not errors


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('cell')
    ap.add_argument('--plan')
    ap.add_argument('--mod')
    a = ap.parse_args()
    cd = WORK / a.cell
    build(a.cell, pathlib.Path(a.plan) if a.plan else cd / 'lightplan.txt',
          pathlib.Path(a.mod) if a.mod else cd / 'mods' / 'LightPass' / 'mod.usda')


if __name__ == '__main__':
    main()
