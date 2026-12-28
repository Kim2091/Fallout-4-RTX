"""Replaces the game's fake lights with Remix lights: a mod folder and a report per run.

    python -B tools/light_placement/real_lights.py --data "<game>/Data" --out <folder> \\
        [--cell <EDID> ...] [--world <EDID>[@x,y,radius] ...] [--all] [--survey survey.md]

A fake light is geometry that draws light instead of giving it (fake_lights.classify): glow cards,
light cones, halos and flares, light decals. Mist cards and sun shafts are fakes too but stand for no
lamp, so they only stay hidden.

What the mod does for each placed fake light:
  - Hiding: the plugin leaves fake-light effect shapes out of the path tracer at its default settings
    ([Effects] SkipFakeLightMeshes=1, Effects::FakeLightMeshReason). The report lists any shape that
    rule misses.
  - Light: when no game light lights the fixture (a placed LIGH near it, the LIGH itself, or an engine
    light the model attaches), the mod adds a Remix light where the fake one implied light. A sphere
    at a glow's center, a spot at a cone's apex along its axis with the cone's half-angle. The new light
    is a child of a nearby placed game light's replacement prim (light_<key>), offset from it. Remix
    keeps the game light and adds the child at the anchor's position plus the offset.

Everything is read from the official masters and archives in memory. The output holds positions,
keys and numbers only. The run is deterministic: the same game data and arguments give the same files.
"""

import argparse
import collections
import json
import math
import os
import re
import struct
import sys

import numpy as np

import fake_lights as fl
import fill_lights
import game_data as gd
import table as fixture_table

HERE = os.path.dirname(os.path.abspath(__file__))
FIXTURE_TABLE = os.path.join(HERE, '..', '..', 'src', 'fixture_lights_data.inc')

# Base record types a fake light can be placed with.
WORLD_TYPES = {'STAT', 'MSTT', 'SCOL', 'LIGH', 'ACTI', 'FURN', 'DOOR', 'MISC', 'CONT', 'TERM', 'FLOR',
               'IDLM', 'BNDS'}
# Kinds that stand for a lamp's light. The others are only hidden.
LIGHT_KINDS = ('light_cone', 'sun_shaft', 'glow_card', 'halo_flare', 'glow_decal')
BEAM_KINDS = ('light_cone', 'sun_shaft')

# LIGH DATA flags.
F_CARRIED, F_FLICKER, F_OFF, F_PULSE = 0x2, 0x8, 0x20, 0x80
F_SPOT_SHADOW, F_SPOT = 0x400, 0x4000
ANCHOR_BAD_FLAGS = F_CARRIED | F_FLICKER | F_OFF | F_PULSE | F_SPOT_SHADOW | F_SPOT
REF_DISABLED, REF_DELETED = 0x800, 0x20

SITE_GAP = 48.0        # fake shapes of one reference closer than this are one fixture
COVER_NEAR = 128.0     # a game light this close to a fixture lights it
COVER_FAR = 256.0      # and one this close does when the fixture is inside half its radius
ANCHOR_REACH = 2048.0  # an exterior anchor is a placed light within this distance
MERGE_GAP = 64.0       # new lights closer than this serve one fixture
SPOT_RADIUS = 4.0      # a new spot's emitter, in front of the lens
SPHERE_RADIUS_MAX = 8.0

# Calibration: a new light looks like a vanilla LIGH of this radius and fade, through the plugin's
# engine-matched mapping (remix_renderer.cpp deriveRecord, [Lights] IntensityMode=1 defaults).
MATCH_FRACTION, NEAR_FIELD_BOOST, MAX_EMITTER = 0.5, 64.0, 24.0
ENGINE_MATCH_SCALE = 0.1138


def engine_matched(fo4_radius, fade):
    """The Remix sphere radius and intensity the plugin gives a LIGH of this radius and fade."""
    r = max(fo4_radius * 0.025, 0.5)
    r = max(r, min(MATCH_FRACTION * fo4_radius / math.sqrt(NEAR_FIELD_BOOST), MAX_EMITTER))
    w = (1 - MATCH_FRACTION ** 2) ** 2
    d_over_r = MATCH_FRACTION * fo4_radius / r
    return r, ENGINE_MATCH_SCALE * fade * w * d_over_r * d_over_r


def asset_key(name):
    """FNV-1a 64 of an asset name (docs/modding-replacements.md)."""
    h = 0xCBF29CE484222325
    for b in re.sub('/+', '/', name.replace('\\', '/')).lower().encode():
        h = ((h ^ b) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return '%016X' % (h or 1)


def light_key(form):
    """The prim name of a placed light: form is '<plugin>|<local id hex6>'."""
    plugin, local = form.split('|')
    return 'light_' + asset_key('light|%s|%06x' % (plugin.lower(), int(local, 16)))


def to_remix(v):
    """FO4 world axes to the plugin's Remix axes (X and Y swapped)."""
    return np.array([v[1], v[0], v[2]], float)


def orient_quat(direction):
    """A quaternion (w, x, y, z) that turns -Z, a USD light's axis, onto `direction`."""
    d = np.asarray(direction, float)
    d = d / (np.linalg.norm(d) or 1.0)
    a = np.array([0.0, 0.0, -1.0])
    c = float(a @ d)
    if c > 1 - 1e-9:
        return (1.0, 0.0, 0.0, 0.0)
    if c < -1 + 1e-9:
        return (0.0, 1.0, 0.0, 0.0)
    axis = np.cross(a, d)
    axis /= np.linalg.norm(axis)
    half = math.acos(max(-1.0, min(1.0, c))) / 2
    s = math.sin(half)
    return (math.cos(half), axis[0] * s, axis[1] * s, axis[2] * s)


def quat_rotate(q, v):
    w, x, y, z = q
    u = np.array([x, y, z])
    v = np.asarray(v, float)
    return v + 2 * np.cross(u, np.cross(u, v) + w * v)


# ---- the game's records ----

class World:
    def __init__(self, data_dir):
        self.data_dir = data_dir
        self.archives = gd.Archives(data_dir)
        self.records, self.worlds = {}, {}
        self.plugins = gd.official_plugins(data_dir)
        for p in self.plugins:
            gd.load_records(p, self.records, self.worlds)
        self.bases, self.ligh, self.scol, self.addon_lights = {}, {}, {}, {}
        self.cells, self.world_edid = {}, {}
        # Pack-in templates: the editor copies their contents into the cells, so the ESM already holds the copies.
        self.packin_cells = set()
        self.refs = []
        for key, r in self.records.items():
            if r.type in ('REFR',):
                ref = self._ref(r)
                if ref:
                    self.refs.append(ref)
            elif r.type == 'CELL':
                self.cells[key] = self._cell(r)
            elif r.type == 'WRLD':
                self.world_edid[key] = self._edid(r)
            elif r.type == 'LIGH':
                self.ligh[key] = gd.parse_ligh(r)
                self.bases[key] = {'type': 'LIGH', 'edid': self.ligh[key]['edid'],
                                   'model': self.ligh[key]['model']}
            elif r.type in WORLD_TYPES:
                self.bases[key] = self._base(r)
                if r.type == 'SCOL':
                    self.scol[key] = self._scol(r)
            elif r.type == 'ADDN':
                self._addn(r)
            elif r.type == 'PKIN':
                for tag, v in r.subs():
                    if tag == 'CNAM' and len(v) == 4:
                        self.packin_cells.add(r.form(struct.unpack('<I', v)[0]))
        self.refs.sort(key=lambda x: x['key'])

    @staticmethod
    def _edid(r):
        for tag, v in r.subs():
            if tag == 'EDID':
                return gd.zstring(v)
        return ''

    def _base(self, r):
        out = {'type': r.type, 'edid': '', 'model': ''}
        for tag, v in r.subs():
            if tag == 'EDID':
                out['edid'] = gd.zstring(v)
            elif tag == 'MODL' and not out['model']:
                s = gd.zstring(v)
                if s.lower().endswith('.nif'):
                    out['model'] = gd.normalize(s, 'meshes/')
        return out

    def _scol(self, r):
        parts, current = [], None
        for tag, v in r.subs():
            if tag == 'ONAM' and len(v) >= 4:
                current = r.form(struct.unpack_from('<I', v)[0])
            elif tag == 'DATA' and current:
                for i in range(len(v) // 28):
                    x, y, z, rx, ry, rz, s = struct.unpack_from('<7f', v, i * 28)
                    parts.append((current, (x, y, z, rx, ry, rz), s))
        return parts

    def _addn(self, r):
        value = light = None
        for tag, v in r.subs():
            if tag == 'DATA' and len(v) == 4:
                value, = struct.unpack('<I', v)
            elif tag == 'LNAM' and len(v) == 4:
                light = r.form(struct.unpack('<I', v)[0])
        if value is not None and light:
            self.addon_lights[value] = light

    def _cell(self, r):
        out = {'key': r.key, 'edid': '', 'interior': False, 'world': self.worlds.get(r.key), 'grid': None}
        for tag, v in r.subs():
            if tag == 'EDID':
                out['edid'] = gd.zstring(v)
            elif tag == 'DATA' and len(v) >= 1:
                out['interior'] = bool(v[0] & 1)
            elif tag == 'XCLC' and len(v) >= 8:
                out['grid'] = struct.unpack_from('<ii', v)
        return out

    def _ref(self, r):
        base = pos = parent = None
        scale = 1.0
        for tag, v in r.subs():
            if tag == 'NAME' and len(v) == 4:
                base = r.form(struct.unpack('<I', v)[0])
            elif tag == 'XSCL' and len(v) == 4:
                scale, = struct.unpack('<f', v)
            elif tag == 'DATA' and len(v) == 24:
                pos = struct.unpack('<6f', v)
            elif tag == 'XESP' and len(v) >= 4:
                parent = r.form(struct.unpack_from('<I', v)[0])
        if not base or not pos or r.flags & REF_DELETED:
            return None
        return {'key': r.key, 'base': base, 'cell': r.cell, 'pos': pos[:3], 'rot': pos[3:], 'scale': scale,
                'flags': r.flags, 'parent': parent}

    def model_fakes(self, path, cache={}):
        if path not in cache:
            try:
                cache[path] = fl.model_fakes(self.archives, path)
            except (ValueError, IndexError, OSError, struct.error) as e:
                cache[path] = {'model': path, 'error': '%s: %s' % (type(e).__name__, e)}
        return cache[path]

    def engine_light(self, path, cache={}):
        """True when the model makes its own light: an addon node with a light, or a stored NiPointLight."""
        if path not in cache:
            hit = False
            try:
                d = self.archives.read(path)
                if d and (b'BSValueNode' in d or b'NiPointLight' in d):
                    m = gd.Model(d, path)
                    for o in m.order:
                        if o.type == 'BSValueNode' and o.value in self.addon_lights:
                            hit = True
                        elif o.type == 'NiPointLight' and m.bsx & (1 << 11):
                            hit = True
            except (ValueError, IndexError, OSError, struct.error):
                pass
            cache[path] = hit
        return cache[path]


def placements(world, ref):
    """(base, model, R, T, S) for a reference, with a static collection's parts expanded."""
    base = world.bases.get(ref['base'])
    if base is None:
        return []
    R = gd.euler_matrix(ref['rot'])
    T, S = np.array(ref['pos'], float), float(ref['scale'])
    out = []
    if base['type'] == 'SCOL' and ref['base'] in world.scol:
        for part, p, s in world.scol[ref['base']]:
            pb = world.bases.get(part)
            if not pb or not pb['model']:
                continue
            pr = gd.euler_matrix(p[3:])
            out.append((part, pb['model'], R @ pr, T + S * (R @ np.array(p[:3])), S * s))
    elif base['model']:
        out.append((ref['base'], base['model'], R, T, S))
    return out


# ---- sites ----

def _cluster(points, gap):
    """Single-link groups of points closer than gap, as lists of indices in a stable order."""
    n = len(points)
    parent = list(range(n))

    def find(i):
        while parent[i] != i:
            parent[i] = parent[parent[i]]
            i = parent[i]
        return i

    for i in range(n):
        for j in range(i + 1, n):
            if np.linalg.norm(points[i] - points[j]) < gap:
                a, b = find(i), find(j)
                if a != b:
                    parent[max(a, b)] = min(a, b)
    groups = collections.defaultdict(list)
    for i in range(n):
        groups[find(i)].append(i)
    return [groups[k] for k in sorted(groups)]


def texture_color(archives, fake):
    """The card's tint: base color times the texture's alpha-weighted mean, brightest channel 1."""
    color = np.clip(np.array(fake['color'][:3], float), 0, None)
    if fake['texture']:
        image = archives.image(fake['texture'])
        if image is not None:
            a = image[..., 3:4] if image.shape[2] > 3 else np.ones(image.shape[:2] + (1,))
            w = float(a.sum())
            if w > 0:
                color = color * (image[..., :3] * a).sum((0, 1)) / w
    peak = float(color.max())
    if peak <= 1e-4:
        return np.ones(3)
    return color / peak


def sites_of(world, ref, cell):
    """The fixtures a reference fakes light for, in world space."""
    out = []
    for base, model, R, T, S in placements(world, ref):
        info = world.model_fakes(model)
        if not info or 'error' in info:
            continue
        shapes = []
        for f in info['fakes']:
            if f['kind'] == 'not_light':
                continue
            w = dict(f)
            w['w_center'] = T + S * (R @ np.array(f['center']))
            w['w_apex'] = T + S * (R @ np.array(f['apex']))
            w['w_axis'] = R @ np.array(f['axis'])
            w['w_size'] = S * f['size']
            w['w_length'] = S * f['length']
            shapes.append(w)
        if not shapes:
            continue
        groups = _cluster([s['w_apex'] if s['kind'] in BEAM_KINDS else s['w_center'] for s in shapes], SITE_GAP)
        for gi, g in enumerate(groups):
            members = [shapes[i] for i in g]
            out.append(make_site(world, ref, cell, base, model, members, gi, info))
    return out


def make_site(world, ref, cell, base, model, members, index, info):
    kinds = collections.Counter(m['kind'] for m in members)
    lit = [m for m in members if m['kind'] in LIGHT_KINDS]
    # A beam that swings (a rotating beacon) has no fixed axis: it becomes a sphere.
    cones = [m for m in lit if m['kind'] in BEAM_KINDS and not m['animated']]
    site = {
        'ref': ref['key'], 'base': base, 'base_edid': world.bases[base]['edid'], 'model': model,
        'cell': cell, 'index': index, 'kinds': dict(sorted(kinds.items())),
        'shapes': [{'shape': m['shape'], 'kind': m['kind'], 'texture': m['texture'],
                    'hidden_by_plugin': m['hidden_by_plugin'], 'key': 'mesh_' + asset_key(
                        '%s|%s|%d' % (model, m['shape'], m['index']))} for m in members],
        'standalone': info['other_shapes'] == 0,
        # A static collection draws its parts from one combined model, so the parts' mesh keys do not apply.
        'in_collection': base != ref['base'],
        'gives_light': bool(lit),
        # A window glow or shaft, or a free-standing beam no lamp's name claims: indoors or out, the light
        # it fakes may be the sun's.
        'sun': bool(lit) and all(m['kind'] in BEAM_KINDS for m in lit) and (
            any(m['kind'] == 'sun_shaft' for m in lit) or
            (info['other_shapes'] == 0 and not fl.names_lamp(model, world.bases[base]['edid']))),
        'window': any(m['kind'] == 'sun_shaft' for m in lit),
        'animated': any(m['animated'] for m in lit),
    }
    if not lit:
        site['center'] = np.mean([m['w_center'] for m in members], 0)
        return site
    if cones:
        c = max(cones, key=lambda m: m['w_length'])
        axis = c['w_axis'] / (np.linalg.norm(c['w_axis']) or 1.0)
        site.update(shape='spot', center=c['w_apex'] + axis * 2.0, axis=axis,
                    half_angle=float(np.clip(c['half_angle'], 10.0, 70.0)), reach=c['w_length'])
    else:
        # A glow's center is its bulb. A swinging beam starts at its lamp, so its apex is.
        glows = [m for m in lit if m['kind'] not in BEAM_KINDS]
        centers = np.array([m['w_center'] for m in glows] if glows else [m['w_apex'] for m in lit])
        size = max(m['w_size'] for m in glows) if glows else 16.0
        site.update(shape='sphere', center=centers.mean(0), size=size)
    colors = [texture_color(world.archives, m) for m in lit]
    color = np.mean(colors, 0)
    site['color'] = color / (color.max() or 1.0)
    site['strength'] = max(float(max(m['color'][:3]) * max(m['scale'], 0.0)) for m in lit)
    return site


# ---- lights of a cell ----

class LightSet(list):
    """Placed lights with their positions as one array, for distance queries."""

    @property
    def pos(self):
        if getattr(self, '_pos', None) is None or len(self._pos) != len(self):
            self._pos = np.array([L['pos'] for L in self], float).reshape(-1, 3)
        return self._pos


def cell_lights(world, refs, fills=None):
    """Placed LIGH references among refs, with what the generator needs. `fill` marks a light the plugin
    may leave out as a fill light at its defaults ([Lights] FillLights, fill_lights.Classifier), `fill_any`
    one it may leave out at a higher FillLightMaxFade."""
    fills = fills or fill_lights.Classifier()
    out = LightSet()
    for ref in refs:
        light = world.ligh.get(ref['base'])
        if light is None:
            continue
        fade = light['fade'] + fill_lights.ref_overrides(world.records[ref['key']])['xlig_fade']
        out.append({'ref': ref['key'], 'pos': np.array(ref['pos'], float), 'radius': light['radius'],
                    'flags': light['flags'], 'edid': light['edid'], 'model': light['model'],
                    'color': light['color'], 'disabled': bool(ref['flags'] & REF_DISABLED),
                    'parent': ref['parent'], 'spot': light['spot'],
                    'fill': fills.candidate(ref['key'], light, fade),
                    'fill_any': fills.candidate(ref['key'], light, fade, capped=False)})
    return out


def _distances(site, lights):
    lights = lights if isinstance(lights, LightSet) else LightSet(lights)
    if not len(lights):
        return lights, np.zeros(0)
    return lights, np.linalg.norm(lights.pos - np.asarray(site['center'], float), axis=1)


def covering_light(site, lights):
    """The nearest placed light that lights the fixture: within COVER_NEAR, or within COVER_FAR and
    inside half its radius. A fill light the plugin may leave out lights nothing."""
    lights, d = _distances(site, lights)
    radius = np.array([L['radius'] for L in lights], float)
    fill = np.array([bool(L.get('fill')) for L in lights], bool)
    ok = ((d <= COVER_NEAR) | ((d <= COVER_FAR) & (d <= 0.5 * radius))) & ~fill
    if not ok.any():
        return None
    i = min(np.nonzero(ok)[0], key=lambda k: (d[k], lights[k]['ref']))
    return lights[i], float(d[i])


def anchor_for(site, lights, placed_rows, reach):
    """The nearest placed light that can carry a child light: omni, steady, enabled, not moved by the
    plugin's fixture table and without a model (its position is the reference's)."""
    lights, d = _distances(site, lights)
    best = None
    for i in np.argsort(d, kind='stable'):
        if d[i] > reach:
            break
        L = lights[i]
        if anchor_problem(L, placed_rows):
            continue
        if best is None or (d[i], L['ref']) < (best[1], best[0]['ref']):
            best = (L, float(d[i]))
        elif d[i] > best[1]:
            break
    return best


def anchor_problem(L, placed_rows):
    if L['flags'] & ANCHOR_BAD_FLAGS:
        return 'spot, flickering, pulsing, carried or off by default'
    if L['disabled'] or L['parent']:
        return 'initially disabled or has an enable parent'
    if L['model']:
        return 'has a model'
    if L.get('fill') or L.get('fill_any'):
        return 'a fill light the plugin may leave out'
    if L['ref'] in placed_rows:
        return 'moved by the fixture table'
    return None


# ---- one run ----

def fixture_placed_keys(path=FIXTURE_TABLE):
    if not os.path.exists(path):
        return set()
    t = fixture_table.read(path)
    return {'%s|%06x' % (t.plugins[p], local) for (p, local), _, _, _ in t.placed}


def new_light(site, anchor, args):
    """The Remix light for a site, relative to its anchor."""
    strength = float(np.clip(site.get('strength', 1.0), 0.3, 1.0))
    fade = args.fade * strength
    if site['shape'] == 'spot':
        fo4_radius = float(np.clip(site["reach"], 128, 512))
    else:
        fo4_radius = float(np.clip(site['size'] * 6.0, 96, 512))
    r0, intensity = engine_matched(fo4_radius, fade)
    # A smaller emitter than the plugin's sphere, with the same flux: it sits at a bulb or lens.
    if site['shape'] == 'spot':
        radius = min(r0, SPOT_RADIUS)
    else:
        radius = min(r0, SPHERE_RADIUS_MAX, max(site['size'] * 0.1, 2.0))
    intensity *= (r0 / radius) ** 2
    offset = to_remix(site['center'] - anchor['pos']) * args.unit_scale
    light = {
        'shape': site['shape'], 'offset': offset, 'radius': radius * args.unit_scale,
        'intensity': intensity * args.intensity, 'color': site['color'],
        'fo4_radius': fo4_radius, 'fade': fade,
    }
    if site['shape'] == 'spot':
        light['direction'] = to_remix(site['axis'])
        light['half_angle'] = site['half_angle']
    return light


def select_refs(world, args):
    """The references of the chosen cells and worldspace areas: {area name: (refs, light refs)}."""
    by_cell = collections.defaultdict(list)
    for ref in world.refs:
        by_cell[ref['cell']].append(ref)
    areas = collections.OrderedDict()
    edid_cell = {c['edid'].lower(): k for k, c in world.cells.items() if c['edid']}
    edid_world = {e.lower(): k for k, e in world.world_edid.items() if e}
    for name in args.cell or []:
        key = edid_cell.get(name.lower())
        if key is None:
            raise SystemExit('no cell with the editor ID ' + name)
        refs = by_cell.get(key, [])
        areas['cell ' + world.cells[key]['edid']] = {'refs': refs, 'lights': refs, 'interior':
                                                    world.cells[key]['interior'], 'cells': {key}}
    for spec in args.world or []:
        m = re.fullmatch(r'([^@]+)(?:@(-?[\d.]+),(-?[\d.]+),([\d.]+))?', spec)
        wkey = edid_world.get(m.group(1).lower())
        if wkey is None:
            raise SystemExit('no worldspace with the editor ID ' + m.group(1))
        cells = {k for k, c in world.cells.items() if c['world'] == wkey}
        refs = [r for k in sorted(cells) for r in by_cell.get(k, [])]
        if m.group(2):
            c = np.array([float(m.group(2)), float(m.group(3))])
            rad = float(m.group(4))
            inside = [r for r in refs if np.linalg.norm(np.array(r['pos'][:2]) - c) <= rad]
            near = [r for r in refs if np.linalg.norm(np.array(r['pos'][:2]) - c) <= rad + ANCHOR_REACH]
        else:
            inside = near = refs
        areas['world ' + spec] = {'refs': inside, 'lights': near, 'interior': False, 'cells': cells}
    if args.all:
        # An exterior cell's fixtures may be lit, or carried, by a light of a cell next to it.
        world_lights = collections.defaultdict(list)
        for key, refs in by_cell.items():
            c = world.cells.get(key)
            if c and not c['interior'] and c['world']:
                world_lights[c['world']] += [r for r in refs if r['base'] in world.ligh]
        for key in sorted(by_cell, key=lambda k: k or ''):
            c = world.cells.get(key)
            if c is None or key in world.packin_cells:
                continue
            name = ('cell ' + c['edid']) if c['edid'] else 'cell ' + key
            lights = by_cell[key]
            if not c['interior'] and c['world']:
                lights = world_lights[c['world']]
            areas[name] = {'refs': by_cell[key], 'lights': lights, 'interior': c['interior'], 'cells': {key}}
    return areas


def run(world, args):
    placed_rows = fixture_placed_keys()
    fills = fill_lights.Classifier()
    areas = select_refs(world, args)
    results = collections.OrderedDict()
    for name, area in areas.items():
        lights = cell_lights(world, area['lights'], fills)
        reach = math.inf if area['interior'] else ANCHOR_REACH
        rows = []
        for ref in area['refs']:
            if world.bases.get(ref['base'], {}).get('type') is None:
                continue
            for site in sites_of(world, ref, ref['cell']):
                rows.append(decide(world, site, ref, lights, placed_rows, reach, args, area['interior']))
        merge_adds(rows)
        results[name] = {'rows': rows, 'lights': len(lights)}
    return results


def merge_adds(rows):
    """One new light per fixture: a fixture and its beam are often two references side by side. A spot
    wins over a sphere, then the lower reference."""
    adds = sorted((r for r in rows if r['action'] == 'add'),
                  key=lambda r: (r['light']['shape'] != 'spot', r['site']['ref'], r['site']['index']))
    kept = []
    for r in adds:
        near = next((k for k in kept if np.linalg.norm(k['site']['center'] - r['site']['center']) < MERGE_GAP), None)
        if near is None:
            kept.append(r)
            continue
        r['action'] = 'hide'
        r['reason'] = 'lit by a new light of the same fixture'
        r['why'] = 'lit by the new light %s of %s' % (near['prim'], near['site']['ref'])
        for k in ('anchor', 'anchor_prim', 'light', 'prim'):
            r.pop(k, None)


def decide(world, site, ref, lights, placed_rows, reach, args, interior):
    row = {'site': site, 'action': '', 'why': ''}
    unhidden = [s for s in site['shapes'] if not s['hidden_by_plugin']]
    row['unhidden'] = unhidden
    if not site['gives_light']:
        row['action'] = 'hide'
        row['why'] = 'stands for no lamp (%s)' % ', '.join(site['kinds'])
        row['reason'] = 'no lamp: mist, fill or plain card'
        return row
    if site['sun'] and not interior:
        row['action'] = 'hide'
        row['why'] = 'a free-standing beam or window glow outdoors: the sun lights it in Remix'
        row['reason'] = 'beam or window glow outdoors: the sun lights it'
        return row
    if not site['sun'] and not fl.is_lamp(site['model'], site['base_edid']):
        row['action'] = 'hide'
        row['why'] = 'an effect prop, not a lamp (%s)' % ', '.join(site['kinds'])
        row['reason'] = 'effect prop (steam, drips, sparks), not a lamp'
        return row
    base = world.bases.get(ref['base'], {})
    if base.get('type') == 'LIGH':
        row['action'] = 'hide'
        row['why'] = 'the card belongs to a light reference, which lights it'
        row['reason'] = 'part of a light reference'
        return row
    if world.engine_light(site['model']):
        row['action'] = 'hide'
        row['why'] = 'the model attaches its own engine light'
        row['reason'] = 'the model attaches its own light'
        return row
    cover = covering_light(site, lights)
    if cover:
        L, d = cover
        row['action'] = 'hide'
        row['why'] = 'lit by placed light %s (%s, radius %d) at %.0f units' % (L['ref'], L['edid'], L['radius'], d)
        row['cover'] = L['ref']
        row['reason'] = 'lit by a placed light nearby'
        return row
    if site['window'] and interior:
        row['action'] = 'manual'
        row['why'] = 'a window glow or shaft indoors: place a window light by hand if the room needs it'
        return row
    anchor = anchor_for(site, lights, placed_rows, reach)
    if anchor is None:
        row['action'] = 'manual'
        row['why'] = 'no placed light nearby to carry a new light'
        return row
    L, d = anchor
    row['action'] = 'add'
    row['anchor'] = L['ref']
    row['anchor_prim'] = light_key(L['ref'])
    row['light'] = new_light(site, L, args)
    row['prim'] = 'real_' + asset_key('real|%s|%s|%d' % (site['ref'], site['model'], site['index']))
    row['why'] = 'no game light within %d units; child of %s (%s) at %.0f units' % (
        COVER_NEAR, L['ref'], L['edid'], d)
    return row


# ---- output ----

def fmt(v):
    return '%.6g' % float(v)


def usda(results):
    by_anchor = collections.OrderedDict()
    for area in results.values():
        for row in area['rows']:
            if row['action'] == 'add':
                by_anchor.setdefault(row['anchor_prim'], (row['anchor'], []))[1].append(row)
    hide = {}
    for area in results.values():
        for row in area['rows']:
            if row['site']['in_collection']:
                continue
            for shape in row['unhidden']:
                hide.setdefault(shape['key'], '%s|%s' % (row['site']['model'], shape['shape']))
    out = ['#usda 1.0', '(', '    customLayerData = {', '        string lightspeed_game_name = "Fallout4"',
           '        string lightspeed_layer_type = "replacement"', '    }', '    upAxis = "Z"', ')', '',
           'over "RootNode"', '{']
    if hide:
        # Fake-light shapes the plugin's rule misses, hidden by their mesh key wherever they are placed loose.
        out += ['    over "meshes"', '    {']
        for key in sorted(hide):
            out += ['        # %s' % hide[key], '        over "%s"' % key, '        {',
                    '            over "mesh" (', '                active = false', '            )',
                    '            {', '            }', '        }']
        out += ['    }']
    out += ['    over "lights"', '    {']
    for prim in sorted(by_anchor):
        anchor, rows = by_anchor[prim]
        out += ['        # %s: the game light stays; each child adds a light at an offset from it.' % anchor,
                '        over "%s"' % prim, '        {']
        for row in sorted(rows, key=lambda r: r['prim']):
            L, site = row['light'], row['site']
            kind = 'SphereLight'
            out += ['            # %s %s (%s): %s' % (site['ref'], site['base_edid'], ', '.join(site['kinds']),
                                                     site['model']),
                    '            def %s "%s"' % (kind, row['prim']), '            {',
                    '                float inputs:intensity = %s' % fmt(L['intensity']),
                    '                color3f inputs:color = (%s, %s, %s)' % tuple(fmt(c) for c in L['color']),
                    '                float inputs:radius = %s' % fmt(L['radius'])]
            if L['shape'] == 'spot':
                q = orient_quat(L['direction'])
                out += ['                float inputs:shaping:cone:angle = %s' % fmt(L['half_angle']),
                        '                float inputs:shaping:cone:softness = 0.2']
            else:
                q = (1.0, 0.0, 0.0, 0.0)
                out += ['                float inputs:shaping:cone:angle = 180']
            out += ['                double3 xformOp:translate = (%s, %s, %s)' % tuple(fmt(c) for c in L['offset']),
                    '                quatf xformOp:orient = (%s, %s, %s, %s)' % tuple(fmt(c) for c in q),
                    '                uniform token[] xformOpOrder = ["xformOp:translate", "xformOp:orient"]',
                    '            }']
        out += ['        }']
    out += ['    }', '}', '']
    return '\n'.join(out)


def _shapes(site):
    return '; '.join('%s `%s`%s' % (x['kind'], x['shape'] or '-', '' if x['hidden_by_plugin'] else ' **NOT HIDDEN**')
                     for x in site['shapes'])


def report(results, args):
    out = ['# Real lights: change list', '',
           'Generated by `tools/light_placement/real_lights.py`. Positions are FO4 world units (x, y, z), as '
           '`player.getpos` and the console `coc`/`player.setpos` use them. "Hidden" means the plugin leaves the '
           'fake shape out at its default settings ([Effects] SkipFakeLightMeshes=1); a shape the plugin misses '
           'is marked **NOT HIDDEN** and hidden by a mesh override in the mod instead.', '']
    totals = collections.Counter()
    for name, area in results.items():
        rows = area['rows']
        c = collections.Counter(r['action'] for r in rows)
        totals.update(c)
        out += ['## %s' % name, '',
                '%d fake-light sites: %d hidden only, %d hidden with a new light, %d need a manual fix. '
                '%d placed lights in reach.' % (len(rows), c['hide'], c['add'], c['manual'], area['lights']), '']
        adds = sorted((r for r in rows if r['action'] == 'add'), key=lambda r: (r['site']['ref'], r['site']['index']))
        if adds:
            out += ['### New lights', '', '| # | Light | At (x, y, z) | Fixture | Fake shapes hidden | Why |',
                    '|---|---|---|---|---|---|']
            for i, r in enumerate(adds, 1):
                s, L, p = r['site'], r['light'], r['site']['center']
                light = '%s `%s`, intensity %.3g, radius %.3g%s' % (
                    L['shape'], r['prim'], L['intensity'], L['radius'],
                    ', cone %.0f deg, aim (%.2f, %.2f, %.2f)' % ((L['half_angle'],) + tuple(s['axis']))
                    if L['shape'] == 'spot' else '')
                out.append('| %d | %s | %.0f, %.0f, %.0f | %s `%s` | %s | %s |' % (
                    i, light, p[0], p[1], p[2], s['ref'], s['base_edid'], _shapes(s), r['why']))
            out.append('')
        manual = sorted((r for r in rows if r['action'] == 'manual'), key=lambda r: (r['site']['ref'], r['site']['index']))
        if manual:
            out += ['### Manual', '', '| # | At (x, y, z) | Fixture | Fake shapes hidden | Why |', '|---|---|---|---|---|']
            for i, r in enumerate(manual, 1):
                s, p = r['site'], r['site']['center']
                out.append('| %d | %.0f, %.0f, %.0f | %s `%s` | %s | %s |' % (
                    i, p[0], p[1], p[2], s['ref'], s['base_edid'], _shapes(s), r['why']))
            out.append('')
        hidden = collections.OrderedDict()
        for r in sorted((r for r in rows if r['action'] == 'hide'), key=lambda r: (r['reason'], r['site']['model'],
                                                                                   r['site']['ref'])):
            hidden.setdefault((r['reason'], r['site']['model']), []).append(r)
        if hidden:
            out += ['### Hidden only', '', '| Why | Model | Fake shapes | Count | One of them at (x, y, z) |',
                    '|---|---|---|---|---|']
            for (reason, model), group in hidden.items():
                p = group[0]['site']['center']
                out.append('| %s | %s | %s | %d | %.0f, %.0f, %.0f (%s) |' % (
                    reason, model.split('/')[-1], _shapes(group[0]['site']), len(group), p[0], p[1], p[2],
                    group[0]['site']['ref']))
            out.append('')
    out = out[:4] + ['Totals: %d hidden only, %d hidden with a new light, %d manual.' % (
        totals['hide'], totals['add'], totals['manual']), ''] + out[4:]
    return '\n'.join(out)


def jsonable(v):
    if isinstance(v, np.ndarray):
        return [round(float(x), 4) for x in v]
    if isinstance(v, (np.floating, float)):
        return round(float(v), 4)
    if isinstance(v, dict):
        return {k: jsonable(x) for k, x in v.items()}
    if isinstance(v, (list, tuple)):
        return [jsonable(x) for x in v]
    return v


def write(results, args):
    os.makedirs(args.out, exist_ok=True)
    with open(os.path.join(args.out, 'mod.usda'), 'w', encoding='utf-8', newline='\n') as f:
        f.write(usda(results))
    with open(os.path.join(args.out, 'report.md'), 'w', encoding='utf-8', newline='\n') as f:
        f.write(report(results, args))
    with open(os.path.join(args.out, 'report.json'), 'w', encoding='utf-8', newline='\n') as f:
        json.dump(jsonable(results), f, indent=1, sort_keys=True)


# ---- survey ----

def survey(world, path, jobs=None):
    """Every fake-light shape in the official models, with how often the game places it."""
    total, models = fl.scan_models(world.data_dir, world.archives, jobs)
    users = collections.defaultdict(list)
    for key, b in world.bases.items():
        if b['model']:
            users[b['model']].append(key)
    placed = collections.Counter(r['base'] for r in world.refs if r['cell'] not in world.packin_cells)
    in_scol = collections.Counter()
    for key, parts in world.scol.items():
        for part, _, _ in parts:
            in_scol[part] += placed[key]
    rows = []
    for model in sorted(models):
        info = models[model]
        if 'error' in info:
            continue
        bases = users.get(model, [])
        refs = sum(placed[b] + in_scol[b] for b in bases)
        types = sorted({world.bases[b]['type'] for b in bases})
        for f in info['fakes']:
            rows.append((f, refs, types, info['other_shapes'] == 0, bases))
    kinds = list(fl.KINDS) + ['not_light']
    lines = ['# Fake-light survey', '',
             'Generated by `tools/light_placement/real_lights.py --survey`. %d models read; %d hold a fake-light '
             'shape. "Placed" counts references of every base that uses the model (static collections '
             'expanded), so it is what the game draws.' % (total, len(models)), '',
             '| Kind | What | Shapes | In world models | Placed | Hidden by the plugin | Standalone effect / part of a fixture |',
             '|---|---|---|---|---|---|---|']
    for k in kinds:
        sel = [r for r in rows if r[0]['kind'] == k]
        world_sel = [r for r in sel if r[2]]
        about = fl.KINDS.get(k, {}).get('about', 'not a fake light, but the plugin leaves it out')
        hidden = sum(1 for r in world_sel if r[0]['hidden_by_plugin'])
        alone = sum(1 for r in world_sel if r[3])
        lines.append('| %s | %s | %d | %d | %d | %d of %d | %d / %d |' % (
            k, about, len(sel), len(world_sel), sum(r[1] for r in world_sel), hidden, len(world_sel), alone,
            len(world_sel) - alone))
    lines += ['', '## World models by kind', '',
              'Models placed in the world (STAT, MSTT, SCOL, LIGH, ACTI, FURN, ...), most placed first.', '']
    for k in kinds:
        sel = sorted([r for r in rows if r[0]['kind'] == k and r[2]], key=lambda r: (-r[1], r[0]['model'],
                                                                                    r[0]['shape']))
        if not sel:
            continue
        lines += ['### %s' % k, '', '| Model | Shape | Texture | Flags | Placed | Types | Hidden |',
                  '|---|---|---|---|---|---|---|']
        for f, refs, types, alone, _ in sel[:60]:
            flags = ','.join(n for n, on in (('effect', f['effect']), ('falloff', f['falloff']), ('soft', f['soft']),
                                             ('additive', f['additive']), ('decal', f['decal'])) if on)
            lines.append('| %s | %s | %s | %s | %d | %s | %s |' % (
                f['model'], f['shape'] or '-', f['texture'] or f['material'] or '-', flags or '-', refs,
                ','.join(types), 'yes' if f['hidden_by_plugin'] else '**no**'))
        if len(sel) > 60:
            lines.append('| ... %d more | | | | | | |' % (len(sel) - 60))
        lines.append('')
    lines += ['## Placed decals', '',
              'Texture-set decals (TXST references) whose names speak of light, glow or pools. None paints a '
              'pool of light; they are rust, blood and paint, so the generator leaves decals alone.', '',
              '| Texture set | Editor ID | Placed |', '|---|---|---|']
    for key, r in sorted(world.records.items()):
        if r.type != 'TXST' or not placed[key]:
            continue
        edid = world._edid(r)
        names = ' '.join([edid] + [gd.zstring(v) for t, v in r.subs() if t.startswith('TX0') or t == 'MNAM'])
        if re.search(r'glow(?!ing)|light|lamp|beam|halo|flare|pool', names, re.I):
            lines.append('| %s | %s | %d |' % (key, edid, placed[key]))
    with open(path, 'w', encoding='utf-8', newline='\n') as f:
        f.write('\n'.join(lines) + '\n')
    return rows


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--data', required=True, help='the game\'s Data folder (read only)')
    ap.add_argument('--out', help='the mod folder to write (mod.usda, report.md, report.json)')
    ap.add_argument('--cell', action='append', help='an interior or exterior cell by editor ID')
    ap.add_argument('--world', action='append', help='a worldspace by editor ID, optionally @x,y,radius')
    ap.add_argument('--all', action='store_true', help='every cell')
    ap.add_argument('--survey', help='write the fake-light survey to this file')
    ap.add_argument('--fade', type=float, default=0.6, help='the fade of the vanilla light a new light matches')
    ap.add_argument('--intensity', type=float, default=1.0, help='a factor on every new light')
    ap.add_argument('--unit-scale', type=float, default=1.0, help='[Output] UnitScale when ScaleEnabled=1')
    ap.add_argument('--jobs', type=int)
    args = ap.parse_args(argv)
    world = World(args.data)
    if args.survey:
        survey(world, args.survey, args.jobs)
    if args.out:
        results = run(world, args)
        write(results, args)
        for name, area in results.items():
            c = collections.Counter(r['action'] for r in area['rows'])
            print('%s: %d hidden, %d new lights, %d manual' % (name, c['hide'], c['add'], c['manual']))


if __name__ == '__main__':
    sys.exit(main())
