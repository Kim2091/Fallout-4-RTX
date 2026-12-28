#!/usr/bin/env python3
"""Convert the test plugin's material-table-v2.txt to format 1 (MATERIAL-TABLE-PLAN.md 2.11 step 1).

  python3 -I convert_v2.py material-table-v2.txt data/materials/00-base.txt

- One class per distinct value set, named by family (FAMILY below). All-zero rules map to class none.
- A '#@ ' rule and its today-fallback line (the next rule line with the same include) become one rule whose
  class has 'ramp' and 'coat.noramp' (the fallback's coat). A '#@ ' rule without a fallback gets
  'coat.noramp = none'. Normal rules with ramp= keep the uniform coat without the ramp (no coat.noramp line).
- Patterns go to 'any =' (v2 matched "<texture>|<shape>"), excludes to 'not.any ='. Rule order is kept.
- Coat darkening is not written: format 1 defaults it to 0 (decision 2026-12-07: FO4's diffuse maps already
  show the coated look), as the test plugin does since dd6582d.
- The '# ---' category comments of v2 are carried over as '; ' comments above their rules.
Check the result with match.py gate (zero differences against the v2 matches).
"""
import os, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from match import v2_parse_rule  # noqa: E402

FAMILY = {
    'eyes': 'eye.coat',
    'screen-crt': 'screen.crt',
    'screen-pipboy': 'screen.pipboy',
    'car-prewar': 'paint.car.prewar',
    'car-worn': 'paint.car.worn',
    'paint-heavy': 'paint.heavy',
    'paint-robot': 'paint.robot',
    'paint-arch': 'paint.arch',
    'sign-enamel': 'paint.sign',
    'terminal': 'paint.terminal',
    'pa-paint': 'paint.powerarmor',
    'pa-station': 'paint.pastation',
    'velvet': 'cloth.velvet',
    'felt': 'cloth.felt',
    'leather-lacq': 'leather.lacquered',
    'leather': 'leather.plain',
    'wood-piano': 'wood.lacquer',
    'wood-furn': 'wood.furniture',
    'wood-stock': 'wood.stock',
    'floor-lane': 'floor.polished',
    'floor-inst': 'floor.institute',
    'floor-wood': 'floor.wood',
    'floor-vinyl': 'floor.vinyl',
    'wall-marble': 'wall.marble',
    'enamel': 'enamel.appliance',
    'ceramic': 'ceramic.glazed',
    'plastic': 'plastic.glossy',
    'cloth-couch': 'cloth.couch',
    'cloth-bed': 'cloth.bed',
    'cloth-towel': 'cloth.towel',
    'cloth-rug': 'cloth.rug',
    'cloth-drape': 'cloth.drape',
    'cloth-sand': 'cloth.sandbag',
    'cloth-wear': 'cloth.wear',
}

HEADER = """\
; Fallout 4 RTX material table: base (Fallout4.esm, DLC and Creation Club content).
; Format 1, see docs/material-table.md (MATERIAL-TABLE-PLAN.md 2.3-2.5). Read from Data\\FO4Remix\\Materials\\,
; every *.txt in file-name order; later files are tried first and may redefine classes and rules by name.
; Converted from the test plugin's material-table-v2.txt by tools/material_table/convert_v2.py
; (gate: same rule and values per texture key as v2, with and without the coat ramp).
;
; Classes hold values (perceptual roughness), rules hold matching. 'any' matches "<diffuse texture>|<shape name>"
; as v2 did: case-insensitive substring, first rule wins. Patterns with a backslash can only hit the texture
; path; bare words also hit shape names (README "risky rules"); a later pass splits them into tex/shape/mesh.
; coat = weight roughness; ramp = lo hi (coat from base roughness, OpenPBR revision 4); coat.noramp = the coat
; for a runtime without the ramp ("none" = no coat there; absent = the same coat, uniform).
; Coat IOR 1.5, white, darkening 0 (defaults). Fuzz is white.
"""


def fmt(x):
    return '%.2f' % x


def wrap(key, pats, width=112):
    lines, cur = [], []
    for p in pats:
        trial = ' | '.join(cur + [p])
        if cur and len(key) + 3 + len(trial) > width:
            lines.append(cur)
            cur = [p]
        else:
            cur.append(p)
    if cur:
        lines.append(cur)
    return ['%-7s = %s' % (key, ' | '.join(l)) for l in lines]


def main():
    src, dst = sys.argv[1], sys.argv[2]
    rules = []         # dict(name, cw, cr, fw, fr, inc, exc, ramp, noramp, comments)
    comments = []
    prev_future = None  # (rule dict, include token) of the last rule line if it was '#@ '
    seen_rule = False
    in_block = False
    for raw in open(src, encoding='utf-8'):
        line = raw.rstrip('\n')
        if line.startswith('#@ '):
            r = v2_parse_rule(line[3:])
            assert r and r['ramp'] and r['ramp'][0] < r['ramp'][1], line
            assert r['fw'] == 0 and r['fr'] == 0, 'ramp-only rule with fuzz: ' + r['name']
            r['noramp'] = 'none'
            r['comments'], comments = comments, []
            rules.append(r)
            prev_future = (r, line[3:].split()[5])
            seen_rule = True
            continue
        if line.startswith('#') or not line.strip():
            if line.startswith('# ---'):
                in_block = True
            if (seen_rule or in_block) and line.startswith('#') and not line.startswith('#@'):
                comments.append(line[1:].strip())
            continue
        r = v2_parse_rule(line)
        if r is None:
            continue
        seen_rule = True
        if prev_future and line.split()[5] == prev_future[1]:
            fr_ = prev_future[0]
            assert r['name'] == fr_['name'], 'today-fallback with another name: ' + r['name']
            assert (r['fw'], r['fr']) == (fr_['fw'], fr_['fr']), 'today-fallback changes the fuzz: ' + r['name']
            assert r['exc'] == fr_['exc'], 'today-fallback with other excludes: ' + r['name']
            fr_['noramp'] = (r['cw'], r['cr']) if (r['cw'] or r['cr']) else 'none'
            fr_['comments'] += comments
            comments = []
            prev_future = None
            continue
        prev_future = None
        r['noramp'] = None
        r['comments'], comments = comments, []
        rules.append(r)

    names = [r['name'] for r in rules]
    assert len(names) == len(set(names)), 'duplicate rule names'
    classes = {}       # value key -> class name
    order = []
    for r in rules:
        for p in r['inc'] + r['exc']:
            assert p == p.lower() and not any(c in p for c in '/*^$;#|') and p.strip() == p, \
                'pattern format 1 would read differently: %r in %s' % (p, r['name'])
        assert not (r['cw'] == 0 and r['cr'] != 0) and not (r['fw'] == 0 and r['fr'] != 0), r['name']
        vk = (r['cw'], r['cr'], r['fw'], r['fr'], r['ramp'] if r['cw'] else None, r['noramp'] if r['cw'] else None)
        if not any(vk[:4]):
            r['class'] = 'none'
            continue
        if vk not in classes:
            cname = FAMILY[r['name']]
            assert cname not in classes.values(), 'class name used twice: ' + cname
            classes[vk] = cname
            order.append(vk)
        r['class'] = classes[vk]

    o = [HEADER, 'format = 1', '']
    o.append('; ---------------------------------------------------------------- classes')
    o.append('')
    o.append('[class none]                     ; nothing: stops matching, no coat and no fuzz')
    o.append('')
    for vk in order:
        cw, cr, fw, fr, ramp, noramp = vk
        o.append('[class %s]' % classes[vk])
        if cw:
            o.append('coat        = %s %s' % (fmt(cw), fmt(cr)))
            if ramp:
                o.append('ramp        = %s %s' % (fmt(ramp[0]), fmt(ramp[1])))
            if noramp == 'none':
                o.append('coat.noramp = none')
            elif noramp is not None:
                o.append('coat.noramp = %s %s' % (fmt(noramp[0]), fmt(noramp[1])))
        if fw:
            o.append('fuzz        = %s %s' % (fmt(fw), fmt(fr)))
        o.append('')
    o.append('; ---------------------------------------------------------------- fallback (FALLBACK.md)')
    o.append('; Materials no rule matches: a coat only with the ramp, never on metal, dull or map-less materials.')
    o.append('')
    o.append('[fallback]')
    o.append('gloss.coat    = 0.25 0.20')
    o.append('gloss.ramp    = 0.25 0.45')
    o.append('smooth.min    = 0.70')
    o.append('speclevel.min = 0.30')
    o.append('')
    o.append('; ---------------------------------------------------------------- rules (first match wins)')
    o.append('')
    for r in rules:
        for c in r['comments']:
            o.append(('; ' + c.lstrip('- ').rstrip()) if c else ';')
        o.append('[rule %s]' % r['name'])
        o.append('%-7s = %s' % ('class', r['class']))
        o += wrap('any', r['inc'])
        if r['exc']:
            o += wrap('not.any', r['exc'])
        o.append('')
    text = '\n'.join(o).rstrip('\n') + '\n'
    with open(dst, 'w', encoding='utf-8', newline='\n') as f:
        f.write(text)
    print('%d rules, %d classes (+ none) written to %s' % (len(rules), len(order), dst))


if __name__ == '__main__':
    main()
