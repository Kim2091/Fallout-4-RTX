"""Checks src/fixture_lights_data.inc against the game's triangles.

    python -B tools/light_placement/validate.py --data "<game>/Data" --cache state.pkl.gz [--report out.md]
           [--installed]

Reads the table as the compiler does. For every corrected entry it measures,
from the model's triangles, the distance to the glow, the geometry inside each
emitter, the share of light that gets out, and the flux against the game's
sphere. It also runs the plugin's matching over every light source, so that no
other light gets a fixture's emitters. --installed adds which entries this
install's mods turn off.
"""

import argparse
import collections
import glob
import gzip
import os
import pickle
import struct
import sys

import numpy as np

import emitters
import fixtures
import game_data as gd
import generate
import geometry
import placed
import solve
import sources
import table as table_mod
from emitters import Emitter

HERE = os.path.dirname(os.path.abspath(__file__))


def emitters_of(rows, rot, origin, scale, gain=1.0):
    out = []
    for kind, c, axis, x, size, k in rows:
        e = Emitter(kind, origin + scale * (rot @ c), size[0] * scale, size[1] * scale,
                    rot @ axis, rot @ x)
        e.k = k * gain / (scale * scale)
        out.append(e)
    return out


def flux(emits):
    return sum(e.k * e.flux for e in emits) / (4 * np.pi ** 2)


def gap_to(e, tris):
    if not len(tris):
        return 0.0
    d = float(geometry.distances(e.c, tris).min())
    return max(d - e.a, 0.0) if e.kind in ('sphere', 'cylinder') else d


def far_change(emits, light, radius):
    """Unshadowed irradiance over the game's, at half the radius along the six axes: least and most."""
    d = max(radius * 0.5, 32.0)
    out = []
    for axis in np.vstack([np.eye(3), -np.eye(3)]):
        p = light + axis * d
        out.append(sum(e.k * e.irradiance(p, -axis) for e in emits) * d * d)
    return min(out), max(out)


class Check:
    def __init__(self):
        self.failures = []
        self.attached = []
        self.placed = []

    def fail(self, where, what):
        self.failures.append('%s: %s' % (where, what))


def equivalent(emits, want):
    """The same emitters, give or take what one model's variants differ by."""
    return len(emits) == len(want) and all(
        e.kind == k[0] and np.linalg.norm(e.c - k[1]) < 0.6 and abs(e.a - k[2]) < 0.6 and
        abs(e.k / k[3] - 1) < 0.1 for e, k in zip(emits, want))


def check_attached(check, t, srcs, state, archives):
    by_key = {a['key']: a for a in state}
    for src in srcs:
        a = src.anchor
        want = by_key.get(src.key)
        found = table_mod.match(t, a, src.position, bool(src.spot))
        if want is None or want['status'] != fixtures.FIX:
            if found:
                check.fail(src.key, 'matches a fixture, but its status is %s' % (want and want['status']))
            continue
        if not found:
            check.fail(src.key, 'no table row matches')
            continue
        index, top, gain = found
        first, count = t.attached[index][9:11]
        emits = emitters_of(t.emitters[first:first + count], top.R, top.T, top.S, gain)
        levels = want['row']['levels'] - (1 if a.get('created') else 0)
        own = list(a['host'].ancestors())[levels]
        meant = []
        for kind, c, _, _, size, k in want['row']['emitters']:
            meant.append((kind, own.T + own.S * (own.R @ c), size[0] * own.S, k / (own.S * own.S)))
        if not equivalent(emits, meant):
            check.fail(src.key, 'matches another fixture\'s emitters')
        rule = fixtures.rule_for(fixtures.ATTACHED, src.host, src.node)
        fx = solve.Fixture(src.surfaces(archives))
        exact = rule.parts[0][0] == 'exact'
        sels = []
        for kind, select, o in rule.parts:
            if select is not None and kind != 'keep':
                index = fx.select(select)
                if len(index):
                    sels.append(index)
        chosen = np.unique(np.concatenate(sels)) if sels else np.nonzero(fx.scene.glow)[0]
        target = fx.scene.tris[chosen] if len(chosen) else np.zeros((0, 3, 3))
        groups = []
        if sels:
            split = rule.parts[0][2].get('split', True) and rule.parts[0][0] != 'exact'
            for kind, select, o in rule.parts:
                groups += fx.pieces(select, o.get('split', split), o.get('gap', 0.3)) if select else []
        axis = generate.spot_axis(src)
        cone = (axis, generate.cone_of(src)) if axis is not None else None
        inside = 0
        seen = 0.0
        total = sum(e.k * e.projected for e in emits)
        worst = 0.0
        for e in emits:
            sel = None
            if groups and e.kind in ('sphere', 'cylinder') and rule.parts[0][0] != 'lens':
                sel = min(groups, key=lambda s: gap_to(e, s.tris) + np.linalg.norm(s.center - e.c) * 1e-3)
            hits = fx.fitter.intruders(e, sel)
            if hits and not exact:
                names = sorted({fx.surfs[fx.scene.owner[i]].name for i in hits})
                check.fail(src.key, 'geometry inside the emitter: ' + ', '.join(names))
            inside += len(hits)
            vis = emitters.visible(e, fx.scene, 384, cone)
            seen += vis * e.k * e.projected / total
            gap = gap_to(e, target)
            worst = max(worst, gap)
            limit = solve.NEAR_GLOW + (max(e.a, e.b) / 2 if e.kind != 'sphere' else 0)
            if rule.parts[0][0] == 'lens':
                limit += 24
            if gap > limit + 1 and not exact and sels:
                check.fail(src.key, '%.1f from the glow' % gap)
            if not (np.isfinite(e.k) and e.k > 0 and e.a > 0):
                check.fail(src.key, 'bad size or radiance')
            if src.spot and e.kind != 'sphere':
                check.fail(src.key, 'a spot emitter that is not a sphere')
        game = Emitter('sphere', src.position, solve.sphere_radius(src.radius))
        before_hits = len(fx.fitter.intruders(game, None))
        before_seen = emitters.visible(game, fx.scene, 384, cone)
        shaded = rule.opts.get('shaded', False)
        need = solve.SEE_OUT_SHADED if shaded else solve.SEE_OUT - 0.02
        if seen < need and seen < (solve.SEE_OUT_AS_TODAY - 0.02) * before_seen:
            check.fail(src.key, 'only %.2f gets out' % seen)
        mean = np.mean([e.c for e in emits], 0)
        lo, hi = far_change(emits, src.position, src.radius) if not src.spot else (1.0, 1.0)
        check.attached.append({'key': src.key, 'n': len(emits), 'gap': worst if sels else 0.0, 'inside': inside,
                               'before_inside': before_hits, 'seen': seen, 'before_seen': before_seen,
                               'flux': flux(emits), 'lo': lo, 'hi': hi, 'exact': exact,
                               'moved': float(np.linalg.norm(mean - src.position))})


def check_placed(check, t, archives, inv):
    refs = {r[0]: r for r in inv['refs']}
    hashes = {}
    models = {}
    world = placed.World(archives, inv)
    form = lambda f: '%s|%06x' % (t.plugins[f[0]], f[1])
    last = None
    for light_form, spot, first, count in t.placed:
        if last is not None and not last < light_form:
            check.fail(form(light_form), 'the table is not sorted')
        last = light_form
        key = form(light_form)
        lref = refs.get(key)
        if lref is None:
            check.fail(key, 'the light reference does not exist')
            continue
        base = inv['ligh'][lref[1]]
        if placed.fill_reason(base) or base['model']:
            check.fail(key, 'a fill light or a light with a model')
        if bool(base['spot']) != spot:
            check.fail(key, 'spot or omni differs')
        light = np.array(lref[3][:3])
        axis = gd.euler_matrix(lref[3][3:])[:, 0] if spot else None
        flat = []
        row = {'key': key, 'inside': 0, 'world': 0, 'gap': 0.0, 'before_inside': 0}
        seen = before = 0.0
        links = t.links[first:first + count]
        skip = set()
        for fixture, fbase, model, ef, ec, gain, local in links:
            fkey = form(fixture)
            skip.add(fkey)
            fref = refs.get(fkey)
            path, want_hash = t.models[model]
            if path not in hashes:
                hashes[path] = table_mod.file_hash(archives.read(path))
            if hashes[path] != want_hash:
                check.fail(key, 'model hash of ' + path)
            if fref is None or fref[1] != form(fbase) or fkey.split('|')[0] != key.split('|')[0]:
                check.fail(key, 'fixture reference ' + fkey)
                continue
            rot, origin = gd.euler_matrix(fref[3][3:]), np.array(fref[3][:3])
            scale = int(fref[4] * 100 + 0.01) / 100.0  # the game holds hundredths
            if np.abs((light - origin) @ rot / scale - local).max() > table_mod.PLACED_SLACK:
                check.fail(key, 'the light is not where the table has it from %s' % fkey)
            if path not in models:
                models[path] = (solve.Fixture(geometry.surfaces(archives, gd.Model(archives.read(path)))), {})
            fx, memo = models[path]
            run = (ef, ec, None if axis is None else tuple(np.round(axis @ rot, 2)))
            if run not in memo:
                rule = fixtures.rule_for(fixtures.PLACED, path)
                kind, select, o = rule.parts[0]
                exact = kind == 'exact'
                groups = [] if exact else fx.pieces(select, o.get('split', True), o.get('gap', 0.3))
                local_emits = emitters_of(t.emitters[ef:ef + ec], np.eye(3), np.zeros(3), 1.0)
                cone = None if axis is None else (axis @ rot, 45.0)
                inside, gap, vis = 0, 0.0, []
                target = np.concatenate([s.tris for s in groups]) if groups else np.zeros((0, 3, 3))
                for e in local_emits:
                    sel = None
                    if groups and e.kind in ('sphere', 'cylinder') and axis is None:
                        sel = min(groups, key=lambda s: gap_to(e, s.tris) + np.linalg.norm(s.center - e.c) * 1e-3)
                    inside += 0 if exact else len(fx.fitter.intruders(e, sel))
                    gap = max(gap, gap_to(e, target))
                    vis.append(emitters.visible(e, fx.scene, 256, cone))
                need = solve.SEE_OUT_SHADED if rule.opts.get('shaded') else solve.SEE_OUT - 0.02
                memo[run] = (inside, gap, float(np.mean(vis)), need)
            inside, gap, vis, need = memo[run]
            row['inside'] += inside
            row['gap'] = max(row['gap'], gap)
            seen += vis / count
            if inside:
                check.fail(key, 'fixture geometry inside the emitter in ' + path)
            if vis < need:
                check.fail(key, 'only %.2f gets out of %s' % (vis, path))
            flat += emitters_of(t.emitters[ef:ef + ec], rot, origin, scale, gain)
            game = Emitter('sphere', (light - origin) @ rot / scale,
                           solve.sphere_radius(base['radius']) / scale)
            near = fx.scene.tris[fx.scene.opacity > 0.25]
            row['before_inside'] += int(emitters.inside(game, near).sum())
        if not flat:
            continue
        lo = np.min([e.bounds()[0] for e in flat], 0) - 1
        hi = np.max([e.bounds()[1] for e in flat], 0) + 1
        tris = world.around(lref[2], lo, hi, skip)
        for e in flat:
            probe = e
            if e.kind == 'sphere' and e.a > 0.6:
                probe = Emitter('sphere', e.c, e.a - 0.3)
            n = int(emitters.inside(probe, tris).sum())
            row['world'] += n
        if row['world']:
            check.fail(key, 'cell geometry inside the emitter')
        row.update(n=len(flat), flux=flux(flat), seen=seen,
                   moved=float(np.linalg.norm(np.mean([e.c for e in flat], 0) - light)),
                   model=t.models[links[0][2]][0])
        if spot:
            row.update(lo=1.0, hi=1.0)
        else:
            row['lo'], row['hi'] = far_change(flat, light, base['radius'])
        check.placed.append(row)


class Installed:
    """The files this install serves: loose, then every archive by load order."""

    def __init__(self, data_dir, order):
        self.data = data_dir
        rank = {os.path.splitext(p)[0].lower(): i for i, p in enumerate(order)}
        self.files = {}
        arch = [os.path.basename(p) for p in glob.glob(os.path.join(data_dir, '*.[bB][aA]2'))]
        arch = sorted(set(arch), key=str.lower, reverse=True)
        arch.sort(key=lambda a: rank.get(a.lower().split(' - ')[0], -1))
        self.reader = gd.Archives.__new__(gd.Archives)
        self.reader.general, self.reader.textures = {}, {}
        for a in arch:
            if ' - voices' in a.lower() or ' - sounds' in a.lower():
                continue
            try:
                self.reader._index(os.path.join(data_dir, a))
            except struct.error:
                pass

    def read(self, rel):
        loose = os.path.join(self.data, rel.replace('/', os.sep))
        if os.path.isfile(loose):
            with open(loose, 'rb') as f:
                return f.read()
        return self.reader.read(rel)


def installed_report(data_dir, t, inv, archives, srcs, check):
    order = [os.path.basename(p) for p in gd.official_plugins(data_dir)]
    listed = os.path.join(os.environ.get('LOCALAPPDATA', ''), 'Fallout4', 'plugins.txt')
    if os.path.isfile(listed):
        with open(listed, encoding='utf-8', errors='replace') as f:
            order += [ln[1:].strip() for ln in f if ln.startswith('*')]
    inst = Installed(data_dir, order)
    replaced = sorted(p for p, h in t.models if table_mod.file_hash(inst.read(p) or b'') != h)
    out = ['Fixture models of placed lights that this install replaces: %d of %d. %s' % (
        len(replaced), len(t.models), ', '.join(p.rsplit('/', 1)[-1] for p in replaced))]
    off = set()
    for light, spot, first, count in t.placed:
        if any(t.models[ln[2]][0] in replaced for ln in t.links[first:first + count]):
            off.add(light)
    out.append('Placed corrections that fall back for a replaced model here: %d of %d.' % (len(off), len(t.placed)))

    fixed = {r['key'] for r in check.attached}
    changed, lost, gains = [], [], []
    cache = {}
    for src in srcs:
        if src.key not in fixed:
            continue
        if src.host not in cache:
            cache[src.host] = inst.read(src.host) != archives.read(src.host)
        if not cache[src.host]:
            continue
        changed.append(src.key)

        class Reader:
            general = inst.reader.general

            @staticmethod
            def read(path):
                return inst.read(path)
        try:
            alone, _ = sources.build(Reader, dict(inv, models={src.host: inv['models'][src.host]}
                                                  if src.host in inv['models'] else {},
                                                  ligh={x['key']: x for x in src.lights}))
            again = [s for s in alone if s.key == src.key]
            got = again and table_mod.match(t, again[0].anchor, again[0].position, bool(again[0].spot))
            if not got:
                lost.append(src.key)
            elif got[2] != 1.0:
                gains.append('%s x%.2f' % (src.host.rsplit('/', 1)[-1][:-4], got[2]))
        except (ValueError, KeyError, IndexError):
            lost.append(src.key)
    out.append('Attached fixture models that this install replaces: %d, of which %d fall back. %s' % (
        len(changed), len(lost), ', '.join(k.split('|')[1].rsplit('/', 1)[-1] for k in lost)))
    out.append('Of the rest, with the light moved on the same mesh (radiance factor): %s.' % (
        ', '.join(gains) or 'none'))
    return out


def summary(check, t):
    def span(rows, key):
        v = np.array([r[key] for r in rows]) if rows else np.zeros(1)
        return '%.2f / %.2f / %.2f' % (v.min(), np.median(v), v.max())

    out = ['## Validation (tools/light_placement/validate.py)', '',
           '| Measure (least / median / most) | Attached | Placed |', '|---|---|---|',
           '| Entries checked | %d | %d |' % (len(check.attached), len(check.placed)),
           '| Emitters | %d | %d |' % (sum(r['n'] for r in check.attached), sum(r['n'] for r in check.placed)),
           '| Distance from the emitter to the glow | %s | %s |' % (
               span([r for r in check.attached if not r['exact']], 'gap'), span(check.placed, 'gap')),
           '| Entries with fixture geometry inside (confirmed lamp disk excepted) | %d | %d |' % (
               sum(1 for r in check.attached if r['inside'] and not r['exact']),
               sum(1 for r in check.placed if r['inside'])),
           '| The same, in the game\'s sphere | %d | %d |' % (
               sum(1 for r in check.attached if r['before_inside']),
               sum(1 for r in check.placed if r['before_inside'])),
           '| Entries with other cell geometry inside | not applicable | %d |' % sum(
               1 for r in check.placed if r['world']),
           '| Unblocked share of the light | %s | %s |' % (span(check.attached, 'seen'), span(check.placed, 'seen')),
           '| The same, for the game\'s sphere | %s | not measured |' % span(check.attached, 'before_seen'),
           '| Flux over the game\'s | %s | %s |' % (span(check.attached, 'flux'), span(check.placed, 'flux')),
           '| Distance moved | %s | %s |' % (span(check.attached, 'moved'), span(check.placed, 'moved')),
           '| Failures | %d | in the same count |' % len(check.failures)]
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--data', required=True)
    ap.add_argument('--cache', required=True, help='the state generate.py --cache wrote')
    ap.add_argument('--table', default=generate.DEFAULT_OUT)
    ap.add_argument('--report')
    ap.add_argument('--results', help='keep every measurement')
    ap.add_argument('--installed', action='store_true')
    args = ap.parse_args()
    with gzip.open(args.cache, 'rb') as f:
        state = pickle.load(f)
    inv = state['inv']
    archives = gd.Archives(args.data)
    t = table_mod.read(args.table)
    srcs, _ = sources.build(archives, inv)
    check = Check()
    names = [r[0].encode('ascii') for r in t.attached]
    if names != sorted(names):
        check.fail('table', 'the attached rows are not sorted by anchor')
    check_attached(check, t, srcs, state['attached'], archives)
    check_placed(check, t, archives, inv)
    fixed = sum(1 for a in state['attached'] if a['status'] == fixtures.FIX)
    if len(check.attached) != fixed or len(check.placed) != len(t.placed):
        check.fail('table', 'checked %d of %d attached and %d of %d placed entries' % (
            len(check.attached), fixed, len(check.placed), len(t.placed)))
    lines = summary(check, t)
    if args.installed:
        lines += ['', '## This install', ''] + installed_report(args.data, t, inv, archives, srcs, check)
    print('\n'.join(lines))
    for key, n in collections.Counter(f.split(': ', 1)[-1][:90] for f in check.failures).most_common():
        print('FAIL x%d %s' % (n, key))
    if args.report:
        with open(args.report, 'w', encoding='utf-8', newline='\n') as f:
            f.write('\n'.join(lines) + '\n')
            f.write(''.join('- FAIL %s\n' % x for x in check.failures))
    if args.results:
        with gzip.open(args.results, 'wb') as f:
            pickle.dump({'attached': check.attached, 'placed': check.placed, 'failures': check.failures}, f)
    return 1 if check.failures else 0


if __name__ == '__main__':
    sys.exit(main())
