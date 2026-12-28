"""Regenerates src/fixture_lights_data.inc from the official game's files.

    python -B tools/light_placement/generate.py --data "<game>/Data" [--audit audit.md] [--cache state.pkl]

Reads the base game, the installed DLC and Creation Club content, all in
memory. Writes the table, and with --audit the status of every light source.
Needs numpy, scipy and Pillow. validate.py checks the result.
"""

import argparse
import collections
import concurrent.futures
import gzip
import os
import pickle
import struct
import time

import numpy as np

import fixtures
import game_data as gd
import inventory
import placed
import solve
import sources
import table as table_mod

HERE = os.path.dirname(os.path.abspath(__file__))
DEFAULT_OUT = os.path.join(HERE, '..', '..', 'src', 'fixture_lights_data.inc')
CHECKS_MAX = 4

_state = {}


def _worker(data_dir, small):
    archives = gd.Archives(data_dir)
    srcs, _ = sources.build(archives, small)
    _state.update(archives=archives, sources=srcs)


def cone_of(src):
    return float(np.clip(max([x['fov'] for x in src.lights if x['spot']] or [90.0]) / 2, 1, 160))


def spot_axis(src):
    return src.direction / np.linalg.norm(src.direction) if src.spot else None


def solve_source(index, srcs, archives):
    src = srcs[index]
    rule = fixtures.rule_for(fixtures.ATTACHED, src.host, src.node)
    out = {'index': index, 'host': src.host, 'node': src.node, 'path': src.path, 'key': src.key,
           'lights': [x['key'] for x in src.lights], 'edids': sorted({x['edid'] for x in src.lights}),
           'anchor': src.anchor['name'], 'position': src.position, 'spot': src.spot, 'radius': src.radius,
           'before_radius': solve.sphere_radius(src.radius), 'users': sorted({u[1] for u in src.users})}
    if rule is None:
        out.update(status=fixtures.OPEN, why='no rule covers this source')
        return out
    out.update(status=rule.action, why=rule.why)
    if rule.action in (fixtures.LEAVE, fixtures.OPEN):
        return out
    if src.path != 'nif-light' and len({x['spot'] for x in src.lights}) > 1:
        out.update(status=fixtures.OPEN, why='spot and omni bases share the model')
        return out
    fx = solve.Fixture(src.surfaces(archives))
    axis = spot_axis(src)
    cone = cone_of(src)
    if rule.action == fixtures.SAME:
        res = solve.check_unchanged(fx, rule, src.position, src.radius, axis, cone)
        out.update(status=res.status, why=res.why, seen=res.seen, seen_before=res.seen_before,
                   before_inside=res.before_inside)
        return out
    floor = 0.0 if rule.opts.get('floor') else None
    siblings = [s.position for s in srcs
                if s.host == src.host and fixtures.rule_for(fixtures.ATTACHED, s.host, s.node) is rule]
    res = solve.solve(fx, rule, src.position, src.radius, axis, cone, floor, siblings)
    out.update(status=res.status, why=res.why, seen=res.seen, seen_before=res.seen_before,
               flux=res.flux, balance=res.rule, moved=res.moved,
               checks=res.checks, count=len(res.emits),
               kinds=dict(collections.Counter(e.kind for e in res.emits)))
    game = sources_emitter(src.position, res.before_radius)
    out['before_inside'] = len(fx.fitter.intruders(game, None))
    if res.status != fixtures.FIX:
        return out
    row, why = attached_row(src, fx, res, rule)
    if row is None:
        out.update(status=fixtures.OPEN, why=why)
    else:
        out['row'] = row
    return out


def sources_emitter(center, radius):
    return solve.Emitter('sphere', center, radius)


def attached_row(src, fx, res, rule):
    """The table row: emitters in the anchor's space and the shapes that identify the model."""
    a = src.anchor
    host = a['host']
    host_chain = list(host.ancestors())
    moving = src.model.moving()

    def lca(shape):
        chain = list(shape.ancestors())
        ids = {id(o) for o in host_chain}
        for n, o in enumerate(chain):
            if id(o) in ids:
                up = next(i for i, h in enumerate(host_chain) if h is o)
                steady = not any(x.name in moving for x in chain[:n])
                # A spot's lens also has to be rigid with the node that aims it.
                if src.spot:
                    steady = steady and not any(x.name in moving for x in host_chain[:up])
                return up, steady
        return None, False

    weight = collections.Counter()
    for sel in {id(s): s for s in res.selected if s is not None}.values():
        for i in sel.index:
            weight[int(fx.scene.owner[i])] += 1
    selected = [fx.surfs[i].shape for i, _ in weight.most_common()]
    others = sorted((s.shape for s in fx.surfs if s.mode != 'skip' and s.shape not in selected),
                    key=lambda o: (-o.num_triangles, o.name))
    usable = []
    for shape in selected + others:
        if shape.skinned or not shape.name or shape.type == 'BSDynamicTriShape' or not shape.num_vertices:
            continue
        up, steady = lca(shape)
        if up is None or not steady:
            if shape in selected[:1] and up is not None:
                return None, 'the glow moves apart from its light'
            continue
        if up > 16:
            continue
        usable.append((shape, up))
    if not usable and any(s.skinned for s in selected + others):
        return None, 'the model is skinned, and its pose exists only in the game'

    def holds_still(members):
        top = host_chain[max(u for _, u in members)]
        for shape, _ in members:
            for o in shape.ancestors():
                if o is top:
                    break
                if o.name in moving:
                    return False
        return True

    picked = usable[:1]
    for shape, up in [u for u in usable[1:] if u[0] in others] + [u for u in usable[1:] if u[0] in selected]:
        if len(picked) >= CHECKS_MAX:
            break
        # A handle above a swinging lamp would put the row's node above the swing.
        if holds_still(picked + [(shape, up)]):
            picked.append((shape, up))
    if not picked:
        return None, 'no rigid shape in the model identifies it'
    up = max(u for _, u in picked)
    levels = up + (1 if a.get('created') else 0)
    top = host_chain[up]

    def local(p):
        return (np.asarray(p) - top.T) @ top.R / top.S

    # What lies between a picked shape and the node the row climbs to must hold still.
    if not holds_still(picked):
        return None, 'the glow moves apart from its fixture'
    checks = []
    for shape, _ in picked:
        c = shape.T + shape.S * (shape.R @ shape.center)
        checks.append((shape.name, int(shape.num_triangles), int(shape.num_vertices), local(c),
                       float(shape.bound_radius * shape.S / top.S)))
    s = top.S
    exact = rule.parts[0][0] == 'exact'
    emits = []
    for e in res.emits:
        emits.append((e.kind, local(e.c), e.axis @ top.R, e.x @ top.R, np.array((e.a / s, e.b / s)),
                      e.k * s * s))
    mid = sum(e.c * e.weight for e in res.emits) / sum(e.weight for e in res.emits)
    balance, reach = 'same', 0.0
    if res.rule.startswith('receiver'):
        balance, reach = 'past', float(solve.fitting.RECEIVER / s)
    elif res.rule.startswith('ground'):
        ground = local(np.array([mid[0], mid[1], 0.0]))
        balance, reach = 'below', float(ground[2])
    light = local(src.position)
    if exact:
        light = np.array([0.0, 0.0, rule.parts[0][2]['light_height']])
    return {'anchor': a['name'].lower(), 'levels': levels, 'spot': bool(src.spot), 'balance': balance,
            'reach': reach, 'light': light, 'mid': local(mid), 'shapes': checks, 'emitters': emits}, ''


def solve_all(data_dir, inv, jobs):
    small = {k: inv[k] for k in ('ligh', 'addons', 'users', 'models')}
    archives = gd.Archives(data_dir)
    srcs, failed = sources.build(archives, small)
    out = []
    with concurrent.futures.ProcessPoolExecutor(jobs, initializer=_worker,
                                                initargs=(data_dir, small)) as pool:
        futures = [pool.submit(_solve_index, i) for i in range(len(srcs))]
        for i, f in enumerate(futures):
            try:
                out.append(f.result())
            except (MemoryError, concurrent.futures.BrokenExecutor) as e:
                # The machine failed, so no source has a status and nothing is written.
                raise SystemExit('a worker failed (%s). Nothing was written; run again with fewer --jobs.'
                                 % type(e).__name__) from e
            except Exception as e:
                s = srcs[i]
                out.append({'index': i, 'host': s.host, 'node': s.node, 'path': s.path, 'key': s.key,
                            'lights': [x['key'] for x in s.lights],
                            'edids': sorted({x['edid'] for x in s.lights}), 'position': s.position,
                            'spot': s.spot, 'radius': s.radius, 'status': fixtures.OPEN,
                            'before_radius': solve.sphere_radius(s.radius), 'users': [],
                            'why': 'the fit failed: %s: %s' % (type(e).__name__, e)})
    for path, host, node, why, keys in failed:
        out.append({'index': -1, 'host': host, 'node': node, 'path': path, 'lights': keys,
                    'key': '%s|%s|%s' % (path, host, node), 'status': fixtures.OPEN,
                    'edids': [inv['ligh'][k]['edid'] for k in keys if k in inv['ligh']],
                    'why': 'the model is not in the game\'s archives' if 'FileNotFound' in why else why,
                    'users': [], 'spot': False, 'radius': 0, 'before_radius': 0})
    return out


def _solve_index(i):
    return solve_source(i, _state['sources'], _state['archives'])


def packin_cells(records):
    cells = set()
    for r in records.values():
        if r.type == 'PKIN':
            for tag, v in r.subs():
                if tag == 'CNAM' and len(v) == 4:
                    cells.add(r.form(struct.unpack('<I', v)[0]))
    return cells


def placed_records(archives, inv, data_dir):
    records = {}
    for p in gd.official_plugins(data_dir):
        gd.load_records(p, records)
    storage = packin_cells(records)
    del records
    p = placed.pair(archives, inv)
    out = {}
    for key, ref in p.lights.items():
        status, why = p.status[key]
        row = {'status': status, 'why': why, 'base': ref[1], 'cell': ref[2], 'position': ref[3][:3]}
        hit = p.placed.get(key)
        if hit and status == fixtures.FIX:
            plugin = key.split('|')[0]
            if ref[2] in storage:
                row.update(status=fixtures.OPEN, why='a pack-in template, whose copies get runtime IDs')
            elif any(ln['fixture'].split('|')[0] != plugin for ln in hit['links']):
                row.update(status=fixtures.OPEN, why='the fixture is from another plugin than the light')
            else:
                row.update(spot=hit['spot'], balance=hit['rule'], flux=hit['flux'], moved=hit['moved'],
                           count=hit['emitters'], shaded=hit['shaded'], links=[])
                for ln in hit['links']:
                    emits = [(e.kind, e.c, e.axis, e.x, np.array((e.a, e.b)), e.weight / e.projected)
                             for e in ln['emits']]
                    row['links'].append({k: ln[k] for k in ('fixture', 'base', 'model', 'light', 'scale',
                                                            'gain', 'seen', 'pieces')} | {'emitters': emits})
        out[key] = row
    peaks = {path: {'count': len(m.refs), 'peaks': m.peaks, 'why': m.why} for path, m in p.models.items()}
    return out, peaks


def build_table(archives, attached, refs):
    t = table_mod.Table()
    rows = {}
    for a in attached:
        if a['status'] != fixtures.FIX:
            continue
        r = a['row']
        ef, ec = t.add_emitters(r['emitters'])
        sf, sc = t.add_shapes(r['shapes'])
        key = (r['anchor'], r['levels'], r['spot'], r['balance'], tuple(np.round(r['light'], 3)), sf, sc, ef, ec)
        rows.setdefault(key, (r['anchor'], r['levels'], r['spot'], r['balance'], r['reach'], r['light'],
                              r['mid'], sf, sc, ef, ec))
    t.attached = sorted(rows.values(), key=lambda r: (r[0].encode('ascii'), r[7], r[9]))

    fixed = {k: r for k, r in refs.items() if r['status'] == fixtures.FIX}
    plugins, models = set(), set()
    for key, r in fixed.items():
        plugins.add(key.split('|')[0])
        for ln in r['links']:
            plugins.update((ln['fixture'].split('|')[0], ln['base'].split('|')[0]))
            models.add(ln['model'])
    t.plugins = sorted(plugins)
    paths = sorted(models)
    for path in paths:
        t.models.append((path, table_mod.file_hash(archives.read(path))))
    index = {p: i for i, p in enumerate(paths)}
    for key in sorted(fixed, key=lambda k: t.form(k)):
        r = fixed[key]
        first = len(t.links)
        for ln in r['links']:
            ef, ec = t.add_emitters(ln['emitters'])
            t.links.append((t.form(ln['fixture']), t.form(ln['base']), index[ln['model']], ef, ec,
                            ln['gain'], ln['light']))
        t.placed.append((t.form(key), r['spot'], first, len(t.links) - first))
    return t


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--data', required=True, help="the game's Data folder (read only)")
    ap.add_argument('--out', default=DEFAULT_OUT)
    ap.add_argument('--cache', help='keep the statuses for validate.py and the audit')
    ap.add_argument('--audit', help='write the per-source status table')
    ap.add_argument('--jobs', type=int, default=max(1, min(4, (os.cpu_count() or 2) // 2)),
                    help='each worker holds every source model, several GB')
    args = ap.parse_args()

    t0 = time.time()
    archives, inv = inventory.collect(args.data)
    print('inventory: %d LIGH, %d models, %.0f s' % (len(inv['ligh']), inv['model_count'], time.time() - t0),
          flush=True)
    attached = solve_all(args.data, inv, args.jobs)
    print('attached:', dict(collections.Counter(a['status'] for a in attached)), '%.0f s' % (time.time() - t0),
          flush=True)
    refs, peaks = placed_records(archives, inv, args.data)
    print('placed:', dict(collections.Counter(r['status'] for r in refs.values())), '%.0f s' % (time.time() - t0),
          flush=True)
    t = build_table(archives, attached, refs)
    t.write(args.out)
    print('table: %d attached, %d placed, %d links, %d emitters, %d check shapes, %d models, %d bytes, %s'
          % (len(t.attached), len(t.placed), len(t.links), len(t.emitters), len(t.shapes), len(t.models),
             os.path.getsize(args.out), table_mod.digest(args.out)))
    if args.cache:
        with gzip.open(args.cache, 'wb', compresslevel=3) as f:
            pickle.dump({'inv': inv, 'attached': attached, 'refs': refs, 'peaks': peaks}, f)
    if args.audit:
        import audit
        audit.write(args.audit, inv, attached, refs, peaks)


if __name__ == '__main__':
    main()
