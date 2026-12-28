"""Fill lights: placed LIGH references that only fill or bounce, for [Lights] FillLights.

    python -B tools/light_placement/fill_lights.py --data "<game>/Data" [--out src/fill_lights_data.inc]
        [--decisions decisions.tsv.gz] [--jobs N]

The plugin leaves a fill light out while a real light is near it (docs/LIGHTS.md, "Fill lights"). It finds most
fills by a rule on the LIGH record: a model-less light with the non-specular or ambient-only flag (0x8000,
0x100000) or a BounceLightGobo gobo. This tool writes the per-reference table for what the rule cannot see:

  - Fill: a fill that only its name, its dimness or the missing source near it shows, and the shadowless daylight
    omnis with a sun or sky region (DefaultLightWhite01NS and the like).
  - Anchor: a light the rule catches that must stay: a lit fixture's only light, or a light on a moving node.

Everything is read from the official masters and archives in memory, after the fixture table
(src/fixture_lights_data.inc), whose corrected lights are never fills. The run is deterministic.
Needs numpy, scipy and Pillow. real_lights.py reads the table through `Classifier`.
"""

import argparse
import collections
import concurrent.futures
import gzip
import os
import re
import struct
import sys
import time

import numpy as np

import fake_lights as fl
import game_data as gd

HERE = os.path.dirname(os.path.abspath(__file__))
DEFAULT_OUT = os.path.join(HERE, '..', '..', 'src', 'fill_lights_data.inc')

# The rule the plugin applies to every model-less placed light (FillLights::kRuleFlags).
FLAG_NON_SPECULAR = 0x8000
FLAG_AMBIENT_ONLY = 0x100000
RULE_FLAGS = FLAG_NON_SPECULAR | FLAG_AMBIENT_ONLY
BOUNCE_GOBO = 'bouncelightgobo'
# The plugin's defaults: [Lights] FillLightMaxFade and FillLightCoverUnits.
MAX_FADE = 2.0
COVER_UNITS = 256.0
COVER_MAX = 1024.0

FILL, ANCHOR = 'Fill', 'Anchor'

# ---- the rule and the table, shared with real_lights.py ----


def rule_catches(flags, gobo):
    return bool(flags & RULE_FLAGS) or BOUNCE_GOBO in (gobo or '').lower()


def read_table(path=DEFAULT_OUT):
    """{reference key: Fill or Anchor} from the generated table, empty when there is none."""
    if not os.path.exists(path):
        return {}
    plugins, rows, block = [], {}, None
    with open(path, encoding='ascii') as f:
        for line in f:
            m = re.match(r'inline constexpr .* (k\w+)\[\] = \{', line)
            if m:
                block = m.group(1)
            elif line.startswith('};'):
                block = None
            elif block == 'kPlugins':
                plugins.append(line.strip().rstrip(',').strip('"'))
            elif block == 'kRows':
                m = re.match(r'\s*\{\{(\d+),0x([0-9A-F]+)\},Kind::(\w+)\}', line)
                if m:
                    rows['%s|%06x' % (plugins[int(m.group(1))], int(m.group(2), 16))] = m.group(3)
    return rows


class Classifier:
    """What the plugin does with a placed light, as FillLights::Classify does."""

    def __init__(self, table=None, max_fade=MAX_FADE):
        self.table = read_table() if table is None else table
        self.max_fade = max_fade

    def candidate(self, key, light, fade, capped=True):
        """True when the plugin may leave the light out. light is a game_data.parse_ligh row, fade the
        reference's effective fade (FNAM plus its XLIG delta). With capped false, at any FillLightMaxFade."""
        if light['model'] or (capped and fade > self.max_fade):
            return False
        kind = self.table.get(key)
        if kind == FILL:
            return True
        return kind != ANCHOR and rule_catches(light['flags'], light['gobo'])


def ref_overrides(record):
    """XRDS radius delta, XLIG fade delta, XEMI form and XATR form of a light reference."""
    out = {'xrds': 0.0, 'xlig_fade': 0.0, 'xemi': None, 'xatr': None}
    for tag, v in record.subs():
        if tag == 'XRDS' and len(v) == 4:
            out['xrds'], = struct.unpack('<f', v)
        elif tag == 'XLIG' and len(v) >= 8:
            out['xlig_fade'], = struct.unpack_from('<f', v, 4)
        elif tag == 'XEMI' and len(v) == 4:
            out['xemi'] = record.form(struct.unpack('<I', v)[0])
        elif tag == 'XATR' and len(v) >= 4:
            out['xatr'] = record.form(struct.unpack_from('<I', v)[0])
    return out


# ---- what stands near a light ----

OFF = re.compile(r'(?<![a-z])off(?![a-z])|off\d*$|broken|destroyed|dead|unlit|nolight|_off|lightsoff', re.I)
FIRE = re.compile(r'fxfire|fire\d|firegrating|barrel\w*fire|campfire|cookingfire|brazier|woodfire(?!_doused)|fireplace|'
                  r'firepit|flames|(?<![a-z])torch|bonfire|skullbowl|burning|furnace|molten|lava(?!t)|embers', re.I)
SCREEN = re.compile(r'terminal|monitor|(?<![a-z])tv(?![a-z])|television|screen|computer|console|projector|jukebox|'
                    r'pipboy|arcade|pinball|slotmachine|vending|nukacolamachine', re.I)
WINDOW = re.compile(r'window|skylight|godray|sunbeam|lightshaft|sunshaft|beamsmoky|lightray|wallhole|ceilhole|'
                    r'roofhole|flrplathole|ceilonlyhole|bldglasstrans|wina\d+\w*glass|hitwindow', re.I)
SIGN = re.compile(r'sign|neon|marquee|billboard|letter', re.I)
JUNK = re.compile(r'workshopborder|skyplane|cg_nuke|marker|trigger|collision|fxsmoke|fxsteam|fxdrip|mist|fog|dust|'
                  r'steam|smoke|water(?!pump)|drips|splash|rain|cloud|ocean|lod(?![a-z])', re.I)
NOT_SOURCE = re.compile(r'candlepuddle|extinguisher|lighter(?![a-z])|burnt|doused|bowl\d+empty|safetytri', re.I)
LIGHT_KINDS = ('light_cone', 'sun_shaft', 'glow_card', 'halo_flare', 'glow_decal')
ROLES = ('own', 'window', 'lamp_on', 'fire', 'screen', 'sign', 'glow')
SOURCE_ROLES = ('lamp_on', 'fire', 'screen', 'sign', 'own', 'window', 'glow')
MESH_ROLES = ('lamp_on', 'fire', 'screen', 'sign', 'glow')

_archives = None
_addons = None


def _open(data_dir, addons):
    global _archives, _addons
    _archives = gd.Archives(data_dir)
    _addons = addons


def _scan_one(path):
    """What glows in one model, by the plugin's emissive rules (geometry.submit)."""
    import geometry
    row = {'model': path}
    d = _archives.read(path)
    if not d:
        return row
    m = gd.Model(d, path)
    row['own_light'] = any((o.type == 'BSValueNode' and o.value in _addons) or
                           (o.type == 'NiPointLight' and m.bsx & (1 << 11)) for o in m.order)
    area, center = 0.0, np.zeros(3)
    lo, hi = np.full(3, 1e9), np.full(3, -1e9)
    for s in geometry.surfaces(_archives, m):
        if len(s.tris):
            p = s.tris.reshape(-1, 3)
            lo, hi = np.minimum(lo, p.min(0)), np.maximum(hi, p.max(0))
        if not s.emits or not s.glow.any() or s.mode == 'skip':
            continue
        t = s.tris[s.glow].astype(float)
        a = 0.5 * np.linalg.norm(np.cross(t[:, 1] - t[:, 0], t[:, 2] - t[:, 0]), axis=1)
        if a.sum() <= 0:
            continue
        area += float(a.sum())
        center += (t.mean(1) * a[:, None]).sum(0)
    if area > 0:
        row.update(glow_area=area, glow_center=(center / area).tolist())
    if hi[0] > lo[0]:
        row['bound_center'] = ((lo + hi) / 2).tolist()
    fakes = fl.model_fakes(_archives, path, d)
    if fakes:
        row['fakes'] = [(f['kind'], list(f['center'])) for f in fakes['fakes']]
    return row


def _scan(paths):
    out = []
    for p in paths:
        try:
            out.append(_scan_one(p))
        except Exception as e:  # a model that does not parse glows nowhere
            out.append({'model': p, 'error': '%s: %s' % (type(e).__name__, e)})
    return out


def scan_models(data_dir, paths, addons, jobs):
    chunks = [paths[i:i + 200] for i in range(0, len(paths), 200)]
    out = {}
    with concurrent.futures.ProcessPoolExecutor(jobs, initializer=_open, initargs=(data_dir, addons)) as pool:
        for part in pool.map(_scan, chunks):
            for r in part:
                out[r['model']] = r
    return out


def role_of(base, model, info):
    """What a placed model is to a light beside it, or None."""
    name = os.path.basename(model)[:-4]
    text = name + ' ' + base.get('edid', '')
    glow = info.get('glow_area', 0.0)
    fakes = [f for f in info.get('fakes', ()) if f[0] in LIGHT_KINDS]
    sun = any(f[0] == 'sun_shaft' for f in info.get('fakes', ()))
    own = bool(info.get('own_light')) or base.get('type') == 'LIGH'
    if JUNK.search(name) and not WINDOW.search(name):
        return None
    if NOT_SOURCE.search(name):
        return None
    lamp = fl.is_lamp(model, base.get('edid', ''))
    off = bool(OFF.search(text))
    if own:
        return 'own'
    if sun or WINDOW.search(name):
        return 'window'
    if lamp and (glow or fakes) and not off:
        return 'lamp_on'
    if FIRE.search(text) and not off and not lamp:
        return 'fire'
    if lamp and FIRE.search(text) and (glow or fakes):
        return 'fire'
    if (base.get('type') == 'TERM' or SCREEN.search(text)) and glow:
        return 'screen'
    if SIGN.search(text) and glow and not off:
        return 'sign'
    if glow and 4 <= glow <= 2e5 and not off:
        return 'glow'
    return None


def glow_point(info):
    """Where a model's light comes from, in the model's space."""
    c = info.get('glow_center')
    if c is None and info.get('fakes'):
        fk = [f for f in info['fakes'] if f[0] in LIGHT_KINDS] or info['fakes']
        c = fk[0][1]
    if c is None:
        c = info.get('bound_center')
    return c


# ---- classification ----

BOUNCE_NAME = re.compile(r'Bounce|Fill|Amb(?![a-z])|Ambient|NonSpec', re.I)
SOURCE_NAME = re.compile(
    r'Fire|Candle|Torch|Lantern|Fungus|Water|Caustic|Uranium|Blood|Bottles|Molten|Reactor|TV(?![a-z])|'
    r'ExitSign|Neon|Sign(?![a-z])|Xmas|Star(?![a-z])|Screen|Terminal|Lava|Plasma|Glowing|Cryo(?!Amb)|'
    r'Pod(?![a-z])|Spark|Elec|Tesla|Nuka|Quantum|Projector|Fusion|Mushroom|Radiation|Rad(?![a-z])|'
    r'Explosion|Flare|Klaxon|Siren|Emergency|Alarm|UFO|Alien|Laser|Portal|Teleport|Bulb|Lamp|Fluor|'
    r'Spotlight|Flashlight|Headlight|Cage|IndCat|Blight|Elevator|Diamond(?=Light|Neon)', re.I)
SUN = re.compile(r'Sunlight|Sky(?![a-z])|ConcordSky|DiamondSky', re.I)
NIGHT = re.compile(r'Invert|Moonlight', re.I)
NEAR = 128.0        # a source this close is the light's own
OWN_REACH = 160.0   # a kept light this close already lights the source
SHADOW_FLAGS = 0x1C00
REF_DISABLED = 0x800


def category(a):
    """One category per light (docs/LIGHTS.md, "Fill lights")."""
    if a['fixed']:
        return 'fixed'
    if a['packin']:
        return 'P'
    if a['xatr']:
        return 'A'
    src = a['source_near']
    if a['fill']:
        if a['sun']:
            return 'B1'
        if a['rule']:
            return 'C1' if a['flags'] & RULE_FLAGS else 'C2'
        if src and a['fade'] >= 0.5:
            return 'C4'
        return 'C3'
    if a['sun']:
        return 'D1' if a['interior'] else 'D2'
    if a['night']:
        return 'E'
    if a['spot'] or a['shadow']:
        return 'F1' if src else 'F2'
    if a['source_name']:
        if src:
            return 'G1'
        return 'G2a' if a['fade'] < 0.5 else 'G2b'
    if src:
        return 'H'
    return 'I1' if a['fade'] < 0.5 else 'I2'


CANDIDATE_CATEGORIES = ('B1', 'C1', 'C2', 'C3', 'D2', 'I1', 'G2a')


def daylight_fill(a):
    """An interior daylight stand-in the rule does not catch: a shadowless omni with a sun or sky region (D1).
    The game draws it as ambient daylight; path traced it lights the room from mid-air."""
    return a['cat'] == 'D1' and not a['spot'] and not a['shadow']


def compatible(kept, cand):
    """A kept light that is on whenever the candidate is."""
    if kept['disabled'] and not cand['disabled']:
        return False
    return kept['parent'] is None or kept['parent'] == cand['parent']


def lit_fixture_alone(a, A):
    """The mesh role when a candidate is a lit fixture's only light: a lamp, fire, screen, sign or glowing mesh
    within NEAR, and no kept light or model light within OWN_REACH."""
    mesh = None
    for role in MESH_ROLES:
        h = a['near'].get(role)
        if h and h[0] <= NEAR and (mesh is None or h[0] < mesh[1]):
            mesh = (role, h[0])
    if mesh is None:
        return None
    own = a['near'].get('own')
    if own and own[0] <= OWN_REACH:
        return None
    for k, d in a['others']:
        b = A[k]
        if d <= OWN_REACH and not b['cand'] and b['cat'] != 'P' and compatible(b, a):
            return None
    return mesh[0]


def collect(data_dir, jobs, fixture_keys):
    import real_lights as rl
    from scipy.spatial import cKDTree

    t0 = time.time()
    w = rl.World(data_dir)
    print('records: %d references, %.0f s' % (len(w.refs), time.time() - t0), flush=True)

    space_of = {k: (k if c['interior'] or not c['world'] else c['world']) for k, c in w.cells.items()}
    models = set()
    for ref in w.refs:
        for _, model, _, _, _ in rl.placements(w, ref):
            models.add(model)
    info = scan_models(data_dir, sorted(models), w.addon_lights, jobs)
    print('models: %d read, %.0f s' % (len(info), time.time() - t0), flush=True)

    role_cache = {}
    points = collections.defaultdict(lambda: collections.defaultdict(list))
    for ref in w.refs:
        sp = space_of.get(ref['cell'])
        if sp is None:
            continue
        for base, model, R, T, S in rl.placements(w, ref):
            key = (base, model)
            if key not in role_cache:
                role_cache[key] = role_of(w.bases.get(base, {}), model, info.get(model, {}))
            role = role_cache[key]
            if role is None:
                continue
            c = glow_point(info.get(model, {}))
            pos = T + S * (R @ np.array(c, float)) if c is not None else T
            points[sp][role].append(pos)

    lights = {}
    for ref in w.refs:
        L = w.ligh.get(ref['base'])
        if L is None or L['model']:
            continue
        cell = w.cells.get(ref['cell'], {})
        ov = ref_overrides(w.records[ref['key']])
        xemi = w.records.get(ov['xemi']) if ov['xemi'] else None
        region = w._edid(xemi) if xemi is not None and xemi.type == 'REGN' else ''
        fade = L['fade'] + ov['xlig_fade']
        rule = rule_catches(L['flags'], L['gobo'])
        bounce_name = bool(BOUNCE_NAME.search(L['edid']))
        lights[ref['key']] = {
            'key': ref['key'], 'base': ref['base'], 'edid': L['edid'], 'flags': L['flags'], 'gobo': L['gobo'],
            'fade': fade, 'radius': L['radius'] + ov['xrds'], 'spot': L['spot'],
            'shadow': bool(L['flags'] & SHADOW_FLAGS), 'interior': bool(cell.get('interior')),
            'cell': cell.get('edid') or w.world_edid.get(cell.get('world'), '') or ref['cell'],
            'space': space_of.get(ref['cell']), 'pos': np.array(ref['pos'], float),
            'parent': ref['parent'], 'disabled': bool(ref['flags'] & REF_DISABLED),
            'fixed': ref['key'] in fixture_keys, 'packin': ref['cell'] in w.packin_cells,
            'xatr': bool(ov['xatr']), 'sun': bool(SUN.search(region)), 'night': bool(NIGHT.search(region)),
            'rule': rule, 'fill': rule or bounce_name,
            'source_name': bool(SOURCE_NAME.search(BOUNCE_NAME.sub('', L['edid']))),
            'near': {}, 'others': [],
        }
    by_space = collections.defaultdict(list)
    for k, a in lights.items():
        by_space[a['space']].append(k)
    for sp, keys in by_space.items():
        lp = np.array([lights[k]['pos'] for k in keys])
        for role in ROLES:
            pts = points.get(sp, {}).get(role)
            if not pts:
                continue
            d, _ = cKDTree(np.array(pts)).query(lp, k=1, distance_upper_bound=2 * NEAR)
            for j, k in enumerate(keys):
                if np.isfinite(d[j]):
                    lights[k]['near'][role] = (float(d[j]),)
        tree = cKDTree(lp)
        for j, k in enumerate(keys):
            lights[k]['others'] = sorted((keys[i], float(np.linalg.norm(lp[i] - lp[j])))
                                         for i in tree.query_ball_point(lp[j], COVER_MAX) if i != j)
    for a in lights.values():
        hits = [a['near'][r][0] for r in SOURCE_ROLES if r in a['near']]
        a['source_near'] = bool(hits) and min(hits) <= NEAR
    print('lights: %d model-less placed references, %.0f s' % (len(lights), time.time() - t0), flush=True)
    return lights


def decide(lights):
    """Categories, the table rows, and the plugin's result at its default settings."""
    A = lights
    for a in A.values():
        a['cat'] = category(a)
        a['cand'] = a['cat'] in CANDIDATE_CATEGORIES or daylight_fill(a)
    rows = {}
    for a in A.values():
        # A lit fixture's only light stays: an Anchor row when the rule would catch it, no row otherwise.
        a['mesh'] = lit_fixture_alone(a, A) if a['cand'] else None
        if a['mesh']:
            if a['rule']:
                rows[a['key']] = ANCHOR
        elif a['cand'] and not a['rule']:
            rows[a['key']] = FILL
        elif a['rule'] and a['cat'] == 'A':
            rows[a['key']] = ANCHOR
    # The plugin: candidates by rule or table, the fade cap, the cover test over the lights it keeps.
    for a in A.values():
        kind = rows.get(a['key'])
        a['runtime'] = (kind == FILL or (kind != ANCHOR and a['rule'])) and a['fade'] <= MAX_FADE and \
            a['cat'] not in ('fixed', 'P')
    for a in A.values():
        if not a['runtime']:
            a['act'] = 'anchor' if rows.get(a['key']) == ANCHOR or a['mesh'] else 'keep'
        elif a['flags'] & FLAG_AMBIENT_ONLY:
            a['act'] = 'drop'
        else:
            a['act'] = 'drop' if covered_runtime(a, A) else 'orphan'
    return rows


def covered_runtime(a, A):
    for k, d in a['others']:
        b = A[k]
        if b['runtime'] or b['cat'] == 'P' or not compatible(b, a):
            continue
        if d <= min(COVER_MAX, max(COVER_UNITS, a['radius'], b['radius'])):
            return True
    own = a['near'].get('own')
    return bool(own and own[0] <= COVER_UNITS)


def write_table(path, rows):
    plugins = sorted({k.split('|')[0] for k in rows})
    index = {p: i for i, p in enumerate(plugins)}
    forms = sorted((index[k.split('|')[0]], int(k.split('|')[1], 16), kind) for k, kind in rows.items())
    out = ['// Generated by tools/light_placement/fill_lights.py from the official game\'s records',
           '// and models. Do not edit. It holds names, form IDs and kinds only.', '',
           'inline constexpr const char* kPlugins[] = {']
    out += ['    "%s",' % p for p in plugins]
    out += ['};', '', '// light reference, kind. Sorted by form.', 'inline constexpr Row kRows[] = {']
    out += ['    {{%d,0x%06X},Kind::%s},' % f for f in forms]
    out += ['};', '']
    with open(path, 'w', encoding='ascii', newline='\n') as f:
        f.write('\n'.join(out))


def write_decisions(path, lights, rows):
    with gzip.open(path, 'wt', encoding='utf-8', newline='\n') as f:
        f.write('reference\tbase\tedid\tcell\tinterior\tx\ty\tz\tfade\tradius\tflags\tcategory\ttable\taction\n')
        for k in sorted(lights):
            a = lights[k]
            f.write('%s\t%s\t%s\t%s\t%d\t%.1f\t%.1f\t%.1f\t%.3f\t%.0f\t0x%06x\t%s\t%s\t%s\n' % (
                k, a['base'], a['edid'], a['cell'], a['interior'], *a['pos'], a['fade'], a['radius'], a['flags'],
                a['cat'], rows.get(k, ''), a['act']))


def summary(lights, rows):
    acts = collections.Counter(a['act'] for a in lights.values())
    kinds = collections.Counter(rows.values())
    print('table: %d Fill rows, %d Anchor rows' % (kinds[FILL], kinds[ANCHOR]))
    print('categories:', dict(sorted(collections.Counter(a['cat'] for a in lights.values()).items())))
    print('at the defaults (FillLights=1, FillLightMaxFade=%.1f, FillLightCoverUnits=%.0f), cover only from lights '
          'that are on whenever the fill is:' % (MAX_FADE, COVER_UNITS))
    print('  left out %d, candidates kept as the only light near them %d, anchors %d, other lights %d' % (
        acts['drop'], acts['orphan'], acts['anchor'], acts['keep']))
    print('  left out with FillLights=2: %d' % (acts['drop'] + acts['orphan']))
    by_plugin = collections.Counter(k.split('|')[0] for k, a in lights.items() if a['act'] == 'drop')
    print('  left out by plugin:', dict(by_plugin.most_common()))


def main(argv=None):
    import real_lights as rl
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--data', required=True, help="the game's Data folder (read only)")
    ap.add_argument('--out', default=DEFAULT_OUT)
    ap.add_argument('--decisions', help='write one row per light reference (tsv.gz)')
    ap.add_argument('--jobs', type=int, default=max(1, min(4, (os.cpu_count() or 2) // 2)))
    args = ap.parse_args(argv)
    lights = collect(args.data, args.jobs, rl.fixture_placed_keys())
    rows = decide(lights)
    write_table(args.out, rows)
    if args.decisions:
        write_decisions(args.decisions, lights, rows)
    summary(lights, rows)


if __name__ == '__main__':
    sys.exit(main())
