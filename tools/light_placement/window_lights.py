"""Window lights: daylight windows of the interiors, for [Lights] WindowLights (docs/LIGHTS.md, "Window lights").

    python -B tools/light_placement/window_lights.py --data "<game>/Data" [--out src/window_lights_data.inc]
        [--decisions decisions.tsv.gz] [--cells A,B] [--jobs N]

Fallout 4 marks a window that daylight comes through with an emittance region (XEMI) on the pane: a region whose
weather gives the pane, and the placed lights around it, a color for the hour. The room's daylight is a set of
model-less placed lights with the same kind of region: shadowless omnis in mid-air, fills, window-shaped gobo spots
and shadow spots outside the wall that aim through the pane.

This tool writes one row per marked pane and one per placed light with an emittance region:

  - Window, Open: the pane has a real opening to the outside and the cell's shell keeps the sky out everywhere
    else. The plugin leaves out the pane's black backing and its glow card or lit sheet (window_lights.h, RoleOf),
    so the Remix sky and sun light the room through the opening. The lights the window covers are left out. At
    night the window gets the Emitter's light at the region's night color.
  - Window, Emitter: the pane is sealed (a wall, boards or nothing behind it) or the cell leaks sky elsewhere. The
    plugin puts a one-sided rect light on the part of the pane the room sees, as bright as the lights it covers
    together, colored by the region.
  - Light: the light's region, and the window that covers it, if any. Outdoor lights with a region get rows too,
    without a window, so they follow the hour as the game does (Diamond City's red light under the tarps is off at
    night).

Openings and leaks are measured with rays against the cell's geometry, as the plugin submits it (geometry.py).
Region colors are the weather's effect-lighting row for the eight times of day, with DefaultClimate's sunrise and
sunset. Everything is read from the official masters and archives in memory. The run is deterministic.
"""

import argparse
import collections
import concurrent.futures
import gzip
import math
import os
import re
import struct
import sys
import time

import numpy as np

import game_data as gd
import geometry

HERE = os.path.dirname(os.path.abspath(__file__))
DEFAULT_OUT = os.path.join(HERE, '..', '..', 'src', 'window_lights_data.inc')

# Regions whose light is daylight through a window (fill_lights.SUN).
SUN = re.compile(r'Sunlight|Sky(?![a-z])|ConcordSky|DiamondSky', re.I)
# The weather row that holds the emittance color, and the times of day in NAM0 order.
COLOR_ROW = 9
TIMES8 = ('sunrise', 'day', 'sunset', 'night', 'early sunrise', 'late sunrise', 'early sunset', 'late sunset')
# The order through the day the plugin blends them in (window_lights.h, RegionColor).
DAY_ORDER = ('early sunrise', 'sunrise', 'late sunrise', 'day', 'early sunset', 'sunset', 'late sunset', 'night')
REF_DELETED, REF_DISABLED = 0x20, 0x800

# A pane: a flat shape, thinner than this, with both sides at least this long.
PANE_THICK, PANE_SIDE = 3.0, 24.0
# Room side from the lights: lights within this reach count, and one side needs this share of them.
SIDE_REACH, SIDE_CLEAR = 600.0, 0.8
# Ray tests (game units).
FAR = 1.0e6
SIDE_PROBE = 40.0         # how far from the pane the two sides are probed
SIDE_DIRS = 96
SIDE_REACH_RAYS = 2048.0  # a side ray that travels this far counts as open
SIDE_MARGIN = 0.15        # the open shares of the two sides must differ by this much
OPEN_GRID = 4             # points per side on the pane's outside face
OPEN_DIRS = 64            # directions of the sphere, of which those that leave through the outside face count
OPEN_MIN = 0.2            # share of the rays from the outside face that must reach the sky
SKY_NONE = 0.05           # the room face of a pane sees less sky than this
THROUGH_MIN = 0.05        # share of the rays from the room side, out through the pane, that must reach the sky
THROUGH_DEPTH = 24.0      # how far in front of the pane the room-side points stand
OPENING_CELLS = 16        # grid on the pane for the part the room sees
OPENING_DEPTH = 48.0      # a grid cell is part of the opening when this much space in front of it is free
LEAK_DIRS = 128
LEAK_POINT_OUTSIDE = 0.4  # a sample point that sees this much sky with the windows shut is outside the shell
LEAK_POINT = 0.01         # an inside point that sees more sky than this with the windows shut sees a leak
LEAK_MAX = 0.01           # the shell leaks when the mean sky share of its inside points is above this
LEAK_SAMPLES = 160
# What a window covers: a sun-region light this close (or within its radius, up to the cap) and not more than this
# far behind the pane. A spot is the window's when its axis passes the pane within SPOT_OFF.
COVER_MIN, COVER_CAP, COVER_BEHIND = 384.0, 768.0, 16.0
SPOT_OFF, SPOT_REACH = 160.0, 1024.0
# The emitter: the plugin's synthetic light has fade 1 and this radius (window_lights.h, kLightRadius).
EMITTER_RADIUS = 256.0
EMITTER_SHRINK = 0.96     # of the pane's sides
EMITTER_OUT = 3.0         # units from the pane into the room
K_MIN, K_MAX = 1.0e-5, 10.0


def edid(w, key):
    r = w.records.get(key)
    return w._edid(r) if r is not None else ''


# ---- shape roles (window_lights.h, ShapeRoleOf) ----

KEEP, BACKING, GLOW, SHEET = 'Keep', 'Backing', 'Glow', 'Sheet'


def shape_role(material, shape_name, effect, emits):
    """What a shape of an open window is: the black backing, the glow card, a lit window sheet, or a shape that
    stays (frame, bars, real glass). The plugin's rule, on the material path and the shape name only."""
    m = (material or '').lower()
    if 'solidglass' in m:
        return BACKING
    if effect and ('glow' in m or 'glow' in (shape_name or '').lower()):
        return GLOW
    if not effect and emits and 'window' in m:
        return SHEET
    return KEEP


def shape_emits(archives, shape):
    """Whether a lighting-shader shape has its own emission (BsExtraction::ExtractEmissiveData, simplified)."""
    s = shape.shader
    if s is None or s['kind'] != 'BSLightingShaderProperty':
        return False
    if s['name'].lower().endswith('.bgsm'):
        mat = gd.read_material(archives, s['name'])
        return bool(mat and (mat.get('emit') or mat.get('glowmap')))
    return bool(s.get('flags', 0) & (1 << 22)) or s.get('type') == 2


def is_effect(archives, shape):
    s = shape.shader
    if s is None:
        return False
    if s['name'].lower().endswith(('.bgsm', '.bgem')):
        mat = gd.read_material(archives, s['name'])
        if mat:
            return bool(mat['effect'])
    return s['kind'] == 'BSEffectShaderProperty'


def plane_fit(points):
    """center, normal, width axis, height axis, sizes and thickness of a point set."""
    c0 = points.mean(0)
    _, _, vt = np.linalg.svd(points - c0, full_matrices=False)
    n = vt[2] / np.linalg.norm(vt[2])
    up = np.array([0.0, 0.0, 1.0])
    if abs(n @ up) < 0.7:
        u = np.cross(up, n)
    else:
        u = vt[0] - n * (vt[0] @ n)
    u /= np.linalg.norm(u)
    v = np.cross(n, u)
    pu, pv, pn = (points - c0) @ u, (points - c0) @ v, (points - c0) @ n
    center = c0 + u * (pu.min() + pu.max()) / 2 + v * (pv.min() + pv.max()) / 2 + n * (pn.min() + pn.max()) / 2
    return center, n, u, v, float(np.ptp(pu)), float(np.ptp(pv)), float(np.ptp(pn))


def pane_shapes(archives, model):
    """The flat shapes of a window model, each with its role: list of dicts in model space."""
    out = []
    for o in model.shapes():
        if not len(o.triangles) or geometry.is_editor_marker(o) or o.shader is None:
            continue
        if o.shader['kind'] not in ('BSLightingShaderProperty', 'BSEffectShaderProperty'):
            continue
        pts = o.points[np.unique(o.triangles)]
        center, n, u, v, su, sv, th = plane_fit(pts)
        effect = is_effect(archives, o)
        emits = shape_emits(archives, o)
        role = shape_role(o.shader['name'], o.name, effect, emits)
        texture = ''
        if effect:
            mat = gd.read_material(archives, o.shader['name']) if o.shader['name'].lower().endswith('.bgem') else None
            texture = (mat or o.shader).get('texture') or ''
        else:
            texture = (o.shader.get('textures') or [''])[0]
        name_text = ('%s %s' % (o.shader['name'], texture)).lower()
        flat = th <= PANE_THICK and su >= PANE_SIDE and sv >= PANE_SIDE
        glassy = role != KEEP or 'glass' in name_text or 'window' in name_text
        out.append({'name': o.name, 'block': o.block, 'material': o.shader['name'], 'role': role,
                    'flat': flat, 'pane': flat and glassy, 'center': center, 'normal': n, 'u': u, 'v': v,
                    'size': (su, sv), 'thick': th, 'area': su * sv})
    return out


def window_rect(shapes):
    """The pane a window's light sits on: the largest glow card, else the largest backing, else glass."""
    panes = [s for s in shapes if s['pane']]
    if not panes:
        return None
    order = {GLOW: 0, BACKING: 1, SHEET: 2, KEEP: 3}
    panes.sort(key=lambda s: (order[s['role']], -s['area']))
    return panes[0]


# ---- regions and their colors ----

def climate_hours(w):
    """DefaultClimate's sunrise begin and end and sunset begin and end, in hours."""
    for key, r in w.records.items():
        if r.type == 'CLMT' and w._edid(r) == 'DefaultClimate':
            for tag, v in r.subs():
                if tag == 'TNAM' and len(v) >= 4:
                    return tuple(b / 6.0 for b in v[:4])
    return (5.0, 9.0, 17.0, 21.0)


def region_colors(w, key):
    """The 8 colors (0..1, DAY_ORDER) of a region's weather's emittance row, or None."""
    r = w.records.get(key)
    if r is None or r.type != 'REGN':
        return None
    weather = None
    for tag, v in r.subs():
        if tag == 'RDWT' and len(v) >= 12:
            best = max((struct.unpack_from('<III', v, i * 12) for i in range(len(v) // 12)), key=lambda t: t[1])
            weather = r.form(best[0])
            break
    wr = w.records.get(weather) if weather else None
    if wr is None:
        return None
    for tag, v in wr.subs():
        if tag != 'NAM0':
            continue
        if len(v) == 19 * 32:
            row = [struct.unpack_from('<3B', v, COLOR_ROW * 32 + j * 4) for j in range(8)]
            by = dict(zip(TIMES8, row))
        elif len(v) == 17 * 16:
            row = [struct.unpack_from('<3B', v, COLOR_ROW * 16 + j * 4) for j in range(4)]
            four = dict(zip(TIMES8[:4], row))
            by = dict(four, **{'early sunrise': four['night'], 'late sunrise': four['sunrise'],
                               'early sunset': four['day'], 'late sunset': four['sunset']})
        else:
            return None
        return linear_colors([tuple(c / 255.0 for c in by[t]) for t in DAY_ORDER])
    return None


def linear_colors(colors):
    """Weather colors are sRGB: compared in linear light, so night is as much darker than day as the game shows
    it, and scaled so the day color's brightest channel keeps its stored value, as placed lights use theirs."""
    lin = [tuple(c ** 2.2 for c in col) for col in colors]
    day = DAY_ORDER.index('day')
    raw_max, lin_max = max(colors[day]), max(lin[day])
    scale = raw_max / lin_max if lin_max > 0 else 1.0
    return [tuple(round(min(c * scale, 1.0), 4) for c in col) for col in lin]


# ---- the records pass ----

def xemi_of(rec):
    for tag, v in rec.subs():
        if tag == 'XEMI' and len(v) == 4:
            return rec.form(struct.unpack('<I', v)[0])
    return None


def overrides(rec):
    out = {'xrds': 0.0, 'xlig_fade': 0.0, 'xlig_fov': 0.0}
    for tag, v in rec.subs():
        if tag == 'XRDS' and len(v) == 4:
            out['xrds'], = struct.unpack('<f', v)
        elif tag == 'XLIG' and len(v) >= 8:
            out['xlig_fov'], out['xlig_fade'] = struct.unpack_from('<ff', v, 0)
    return out


def collect(w, cell_filter=None):
    """Regions, windows and region lights of the interiors, then the region lights of the exteriors."""
    interiors = {k for k, c in w.cells.items() if c['interior'] and k not in w.packin_cells}
    if cell_filter:
        want = {c.lower() for c in cell_filter}
        interiors = {k for k in interiors if w.cells[k]['edid'].lower() in want}
    regions, region_index = [], {}
    model_cache = {}
    windows, lights = [], []
    for ref in w.refs:
        if ref['cell'] not in interiors or ref['flags'] & REF_DELETED:
            continue
        rec = w.records[ref['key']]
        x = xemi_of(rec)
        if not x:
            continue
        name = edid(w, x)
        if not name.lower().startswith('fx'):
            continue
        if x not in region_index:
            colors = region_colors(w, x)
            if colors is None:
                continue
            region_index[x] = len(regions)
            regions.append({'key': x, 'edid': name, 'colors': colors, 'sun': bool(SUN.search(name))})
        reg = region_index[x]
        base = w.bases.get(ref['base'])
        if base is None:
            continue
        L = w.ligh.get(ref['base'])
        if L is not None and not L['model']:
            ov = overrides(rec)
            fov = L['fov'] + ov['xlig_fov']
            lights.append({'key': ref['key'], 'cell': ref['cell'], 'region': reg, 'edid': L['edid'],
                           'pos': np.array(ref['pos'], float), 'rot': ref['rot'], 'fade': L['fade'] + ov['xlig_fade'],
                           'radius': L['radius'] + ov['xrds'], 'flags': L['flags'], 'fov': fov,
                           'spot': L['spot'] and fov < 180, 'disabled': bool(ref['flags'] & REF_DISABLED)})
            continue
        if not regions[reg]['sun'] or not base['model'] or base['model'].startswith('meshes/effects/'):
            continue
        if ref['flags'] & REF_DISABLED:
            continue
        model = base['model']
        if model not in model_cache:
            d = w.archives.read(model)
            shapes = []
            if d:
                try:
                    shapes = pane_shapes(w.archives, gd.Model(d, model))
                except (ValueError, IndexError, struct.error):
                    shapes = []
            model_cache[model] = shapes
        shapes = model_cache[model]
        rect = window_rect(shapes)
        if rect is None:
            continue
        R = gd.euler_matrix(ref['rot'])
        T, S = np.array(ref['pos'], float), float(ref['scale'])
        windows.append({'key': ref['key'], 'base': ref['base'], 'cell': ref['cell'], 'region': reg,
                        'model': model, 'rect': rect, 'R': R, 'T': T, 'S': S,
                        'center': T + S * (R @ rect['center']), 'n': R @ rect['normal'],
                        'u': R @ rect['u'], 'v': R @ rect['v'],
                        'size': (S * rect['size'][0], S * rect['size'][1]),
                        'roles': {s['block']: s['role'] for s in shapes if s['role'] != KEEP},
                        'opaque': any(s['role'] == BACKING for s in shapes)})
    if not cell_filter:
        collect_exterior_lights(w, regions, region_index, lights)
    return regions, windows, lights, interiors


def collect_exterior_lights(w, regions, region_index, lights):
    """The model-less placed lights of the exteriors with an emittance region: rows without a window.

    The game gives them the region's color for the hour as it does indoors. Diamond City's red light under the
    tarps (DiamondRedFiltered01NS, region FXLightRegionSunlightOffAtNight, fade 3.2 to 3.8) is off at night in the
    game; without a row it shone at full strength all night. A second pass, so the interior regions keep their
    indices."""
    for ref in w.refs:
        cell = w.cells.get(ref['cell'])
        if cell is None or cell['interior'] or ref['cell'] in w.packin_cells or ref['flags'] & REF_DELETED:
            continue
        L = w.ligh.get(ref['base'])
        if L is None or L['model']:
            continue
        rec = w.records[ref['key']]
        x = xemi_of(rec)
        if not x:
            continue
        name = edid(w, x)
        if not name.lower().startswith('fx'):
            continue
        if x not in region_index:
            colors = region_colors(w, x)
            if colors is None:
                continue
            region_index[x] = len(regions)
            regions.append({'key': x, 'edid': name, 'colors': colors, 'sun': bool(SUN.search(name))})
        ov = overrides(rec)
        fov = L['fov'] + ov['xlig_fov']
        # No window covers an exterior light: decide() looks for windows in the light's own cell only.
        lights.append({'key': ref['key'], 'cell': ref['cell'], 'region': region_index[x], 'edid': L['edid'],
                       'pos': np.array(ref['pos'], float), 'rot': ref['rot'], 'fade': L['fade'] + ov['xlig_fade'],
                       'radius': L['radius'] + ov['xrds'], 'flags': L['flags'], 'fov': fov,
                       'spot': L['spot'] and fov < 180, 'disabled': bool(ref['flags'] & REF_DISABLED)})


# ---- the cell geometry, in workers ----

_archives = None
_surfaces = {}


def _open(data_dir):
    global _archives
    _archives = gd.Archives(data_dir)


def _model_surfaces(path):
    if path not in _surfaces:
        d = _archives.read(path)
        out = []
        if d:
            try:
                m = gd.Model(d, path)
                for s in geometry.surfaces(_archives, m):
                    if s.mode == 'skip' or not len(s.tris):
                        continue
                    keep = s.opacity > 0.02
                    if keep.any():
                        out.append((s.shape.block, s.tris[keep].astype(np.float32)))
            except (ValueError, IndexError, struct.error):
                out = []
        if len(_surfaces) >= 3000:
            _surfaces.clear()
        _surfaces[path] = out
    return _surfaces[path]


class Blockers:
    def __init__(self, tris):
        import types
        surf = types.SimpleNamespace(mode='opaque', tris=tris, opacity=np.ones(len(tris)),
                                     glow=np.zeros(len(tris), bool))
        self.scene = geometry.Scene([surf])

    def free(self, origins, dirs, length=FAR):
        return self.scene.transmission(np.asarray(origins, float), np.asarray(dirs, float), length) > 0.5


def quad(center, u, v, su, sv, grow=1.0):
    a, b = u * su * 0.5 * grow, v * sv * 0.5 * grow
    p = [center - a - b, center + a - b, center + a + b, center - a + b]
    return np.array([[p[0], p[1], p[2]], [p[0], p[2], p[3]]])


def _hemisphere(n, normal):
    d = geometry.sphere_dirs(n)
    return d[d @ normal > 0.15]


def _cell_job(job):
    """Ray measurements for one cell: per window its open sides and outside share, and the shell's leak."""
    placements, wins, probes = job['placements'], job['windows'], job['probes']
    shell, removed = [], []
    for ref_key, path, R, T, S, roles in placements:
        R = np.asarray(R, float)
        for block, tris in _model_surfaces(path):
            world = (tris.reshape(-1, 3) @ (S * R).T + T).reshape(-1, 3, 3)
            if roles and block in roles:
                removed.append(world)
            else:
                shell.append(world)
    shell = np.concatenate(shell) if shell else np.zeros((0, 3, 3))
    rays = Blockers(shell)
    out = {'windows': [], 'triangles': len(shell)}
    sphere = geometry.sphere_dirs(SIDE_DIRS)
    room_probes = []
    for win in wins:
        c, n = np.array(win['center']), np.array(win['n'])
        u, v = np.array(win['u']), np.array(win['v'])
        # How open each side is near the pane: the room is the more enclosed side.
        shares = []
        for sign in (1.0, -1.0):
            p = c + n * sign * SIDE_PROBE
            shares.append(float(rays.free(np.repeat([p], len(sphere), 0), sphere, SIDE_REACH_RAYS).mean()))
        # How much sky each face sees: rays from points just off the face, away from the pane.
        sky = {}
        g = (np.arange(OPEN_GRID) + 0.5) / OPEN_GRID - 0.5
        for sign in (1.0, -1.0):
            nn = n * sign
            out_dirs = _hemisphere(OPEN_DIRS, nn)
            pts = [c + nn * 2.0 + u * a * win['size'][0] * 0.9 + v * b * win['size'][1] * 0.9 for a in g for b in g]
            o = np.repeat(np.array(pts), len(out_dirs), 0)
            d = np.tile(out_dirs, (len(pts), 1))
            sky[sign] = float(rays.free(o, d).mean())
        # The opening on each side: the part of the pane that side sees (a pane often reaches into the wall
        # around its hole), and how much sky that side sees through it, past boards, bars and anything else in
        # front of the pane.
        through, opening = {}, {}
        for sign in (1.0, -1.0):
            nn = n * sign
            gu = (np.arange(OPENING_CELLS) + 0.5) / OPENING_CELLS - 0.5
            U, V = np.meshgrid(gu * win['size'][0], gu * win['size'][1], indexing='ij')
            starts = c + nn * 1.0 + U.reshape(-1, 1) * u + V.reshape(-1, 1) * v
            free = rays.free(starts, np.repeat([nn], len(starts), 0), OPENING_DEPTH).reshape(
                OPENING_CELLS, OPENING_CELLS)
            if not free.any():
                opening[sign], through[sign] = None, 0.0
                continue
            iu, iv = np.nonzero(free)
            du, dv = win['size'][0] / OPENING_CELLS, win['size'][1] / OPENING_CELLS
            lo_u, hi_u = gu[iu.min()] * win['size'][0] - du / 2, gu[iu.max()] * win['size'][0] + du / 2
            lo_v, hi_v = gu[iv.min()] * win['size'][1] - dv / 2, gu[iv.max()] * win['size'][1] + dv / 2
            opening[sign] = (float(lo_u), float(hi_u), float(lo_v), float(hi_v), float(free.mean()))
            out_dirs = _hemisphere(OPEN_DIRS, -nn)
            pts = [c + nn * THROUGH_DEPTH + u * ((lo_u + hi_u) / 2 + a * (hi_u - lo_u) * 0.8) +
                   v * ((lo_v + hi_v) / 2 + b * (hi_v - lo_v) * 0.8) for a in g for b in g]
            o = np.repeat(np.array(pts), len(out_dirs), 0)
            d = np.tile(out_dirs, (len(pts), 1))
            through[sign] = float(rays.free(o, d).mean())
        out['windows'].append({'key': win['key'], 'side_open': shares, 'sky': sky, 'through': through,
                               'opening': opening})
        if abs(shares[0] - shares[1]) >= SIDE_MARGIN:
            room_probes.append(c + n * (64.0 if shares[0] < shares[1] else -64.0))
    # The shell: inside points (in front of the panes on the room side, and the cell's lamps), with every
    # window shut by a plug at its pane.
    plugs = [quad(np.array(wn['center']), np.array(wn['u']), np.array(wn['v']), wn['size'][0], wn['size'][1], 1.04)
             for wn in wins]
    shut = Blockers(np.concatenate([shell] + plugs) if plugs else shell)
    dirs = geometry.sphere_dirs(LEAK_DIRS)
    shares, open_shares = [], []
    for p in room_probes + list(probes):
        o = np.repeat([p], len(dirs), 0)
        s = float(shut.free(o, dirs).mean())
        if s >= LEAK_POINT_OUTSIDE:
            continue
        shares.append(s)
        open_shares.append(float(rays.free(o, dirs).mean()))
    out['shares'] = shares
    out['leaky_points'] = int(sum(1 for s in shares if s > LEAK_POINT))
    out['leak'] = float(np.mean(shares)) if shares else 0.0
    out['sky'] = float(np.mean(open_shares)) if open_shares else 0.0
    out['probes'] = len(shares)
    return job['cell'], out


def measure(w, windows, lights, data_dir, jobs):
    import real_lights as rl
    by_cell = collections.defaultdict(list)
    for win in windows:
        by_cell[win['cell']].append(win)
    lights_by_cell = collections.defaultdict(list)
    for L in lights:
        lights_by_cell[L['cell']].append(L)
    window_roles = {win['key']: win['roles'] for win in windows}
    work = []
    rng = np.random.default_rng(7)
    for cell, wins in sorted(by_cell.items()):
        placements = []
        for ref in w.refs:
            if ref['cell'] != cell or ref['flags'] & (REF_DELETED | REF_DISABLED):
                continue
            for _, path, R, T, S in rl.placements(w, ref):
                roles = window_roles.get(ref['key'])
                placements.append((ref['key'], path, R.tolist(), np.asarray(T, float), float(S),
                                   set(roles) if roles else None))
        # Inside sample points: the cell's placed lights without an emittance region (lamps, fires, fills), which
        # stand inside the rooms. Sun-region lights can stand outside the walls.
        probes = []
        region_lights = {L['key'] for L in lights_by_cell.get(cell, ())}
        cell_lights = [r for r in w.refs if r['cell'] == cell and r['base'] in w.ligh
                       and r['key'] not in region_lights and not r['flags'] & (REF_DELETED | REF_DISABLED)]
        pts = [np.array(r['pos'], float) for r in cell_lights]
        if len(pts) > LEAK_SAMPLES:
            pts = [pts[i] for i in sorted(rng.choice(len(pts), LEAK_SAMPLES, replace=False))]
        probes += pts
        work.append({'cell': cell, 'placements': placements, 'probes': probes,
                     'windows': [{'key': x['key'], 'center': x['center'].tolist(), 'n': x['n'].tolist(),
                                  'u': x['u'].tolist(), 'v': x['v'].tolist(), 'size': x['size']} for x in wins]})
    results = {}
    t0 = time.time()
    with concurrent.futures.ProcessPoolExecutor(jobs, initializer=_open, initargs=(data_dir,)) as pool:
        for i, (cell, res) in enumerate(pool.map(_cell_job, work)):
            results[cell] = res
            print('  %d/%d %s: %d windows, %d triangles, leak %.4f (%d of %d points see sky), %.0f s' % (
                i + 1, len(work), w.cells[cell]['edid'], len(res['windows']), res['triangles'], res['leak'],
                res['leaky_points'], res['probes'], time.time() - t0), flush=True)
    return results


# ---- decisions ----

def light_flux(L):
    """fade x radius^2 x the share of the sphere a spot's cone keeps (the plugin's engine-matched flux)."""
    flux = max(L['fade'], 0.0) * max(L['radius'], 0.0) ** 2
    if L['spot']:
        half = math.radians(min(max(L['fov'], 2.0), 320.0) / 2.0)
        flux *= (1.0 - math.cos(half)) / 2.0
    return flux


def decide(w, regions, windows, lights, results):
    by_cell = collections.defaultdict(list)
    for win in windows:
        by_cell[win['cell']].append(win)
    # Room side and mode.
    for cell, wins in by_cell.items():
        res = results.get(cell, {})
        rays = {r['key']: r for r in res.get('windows', ())}
        sun_lights = [L for L in lights if L['cell'] == cell and regions[L['region']]['sun']]
        lp = np.array([L['pos'] for L in sun_lights]) if sun_lights else np.zeros((0, 3))
        shell_ok = res.get('leak', 1.0) <= LEAK_MAX
        for win in wins:
            r = rays.get(win['key'])
            side, why = 0, ''
            if r:
                # The outside is the face that sees the sky while the other does not; else the more open side.
                sp, sn = r['sky'][1.0], r['sky'][-1.0]
                a, b = r['side_open']
                if max(sp, sn) >= OPEN_MIN and min(sp, sn) < SKY_NONE:
                    side, why = (-1 if sp > sn else 1), 'sky'
                elif abs(a - b) >= SIDE_MARGIN:
                    side, why = (1 if a < b else -1), 'rays'
            if not side and len(lp):
                d = lp - win['center']
                dist = np.linalg.norm(d, axis=1)
                near = dist <= SIDE_REACH
                along = d[near] @ win['n']
                pos, neg = int((along > 8).sum()), int((along < -8).sum())
                if pos + neg and max(pos, neg) >= SIDE_CLEAR * (pos + neg):
                    side, why = (1 if pos > neg else -1), 'lights'
            win['side'], win['side_why'] = side, why
            if not side:
                win['mode'], win['why'] = None, 'no room side'
                continue
            win['room_n'] = win['n'] * side
            sky = r['sky'][-side] if r else 0.0
            through = r['through'][side] if r else 0.0
            win['sky'], win['through'] = sky, through
            win['opening'] = r['opening'][side] if r else None
            if sky < OPEN_MIN:
                win['mode'], win['why'] = 'Emitter', 'sealed: the outside face sees %.2f sky' % sky
            elif through < THROUGH_MIN:
                win['mode'], win['why'] = 'Emitter', 'blocked: the room sees %.2f sky through it' % through
            elif not shell_ok:
                win['mode'], win['why'] = 'Emitter', 'the shell leaks %.4f' % res.get('leak', 0)
            else:
                win['mode'], win['why'] = 'Open', 'sky %.2f, room sees %.2f, shell leak %.4f' % (
                    sky, through, res.get('leak', 0))
    # Lights to windows.
    used = [win for win in windows if win.get('mode')]
    win_by_cell = collections.defaultdict(list)
    for win in used:
        win_by_cell[win['cell']].append(win)
    for L in lights:
        L['window'] = None
        if not regions[L['region']]['sun']:
            continue
        best = None
        for win in win_by_cell.get(L['cell'], ()):
            d = L['pos'] - win['center']
            if L['spot']:
                # The spot aims through the pane: the pane lies ahead of it on its axis.
                axis = gd.euler_matrix(L['rot'])[:, 0]
                ahead = -d
                t = float(ahead @ axis)
                if t <= 0 or t > SPOT_REACH:
                    continue
                off = float(np.linalg.norm(ahead - axis * t))
                if off <= SPOT_OFF and (best is None or off < best[0]):
                    best = (off, win)
                continue
            dist = float(np.linalg.norm(d))
            front = float(d @ win['room_n'])
            reach = max(COVER_MIN, min(L['radius'], COVER_CAP))
            if dist <= reach and front > -COVER_BEHIND and (best is None or dist < best[0]):
                best = (dist, win)
        if best is None and L['spot']:
            # A spot inside the room that points down at the floor: the nearest window, as an omni would.
            for win in win_by_cell.get(L['cell'], ()):
                d = L['pos'] - win['center']
                dist = float(np.linalg.norm(d))
                if dist <= COVER_MIN and float(d @ win['room_n']) > -COVER_BEHIND and \
                        (best is None or dist < best[0]):
                    best = (dist, win)
        if best is not None:
            L['window'] = best[1]
            best[1].setdefault('covers', []).append(L)
    # Emitter brightness: the flux of the lights it covers, over its area.
    ks = collections.defaultdict(list)
    for win in used:
        rect = win['rect']
        area = rect_of(win)[1][0] * rect_of(win)[1][1]
        flux = sum(light_flux(L) for L in win.get('covers', ()) if not L['disabled'])
        win['k'] = 4.0 * math.pi * flux / (EMITTER_RADIUS ** 2 * area) if flux > 0 else None
        if win['k']:
            ks[win['cell']].append(win['k'])
    every = [k for v in ks.values() for k in v]
    fallback = float(np.median(every)) if every else 1.0
    for win in used:
        if win['k'] is None:
            win['k'] = float(np.median(ks[win['cell']])) if ks[win['cell']] else fallback
            win['k_from'] = 'median'
        win['k'] = float(min(max(win['k'], K_MIN), K_MAX))


def rect_of(win):
    """The emitter rect of a window in its model's space: center on the pane and the two sides, over the part of
    the pane the room sees (the opening), shrunk a little."""
    rect = win['rect']
    S = win['S']
    center, su, sv = rect['center'], rect['size'][0], rect['size'][1]
    op = win.get('opening')
    if op:
        lo_u, hi_u, lo_v, hi_v = (x / S for x in op[:4])
        # World u and v are the model's u and v turned by the reference; the opening is measured along them.
        center = center + rect['u'] * (lo_u + hi_u) / 2 + rect['v'] * (lo_v + hi_v) / 2
        su, sv = hi_u - lo_u, hi_v - lo_v
    return center, (su * EMITTER_SHRINK, sv * EMITTER_SHRINK)


# ---- the table ----

def form_parts(key, index):
    plugin, local = key.split('|')
    return index[plugin], int(local, 16)


def f3(v):
    return '{%s}' % ','.join('%.4ff' % float(x) for x in v)


def write_table(path, regions, windows, lights, climate):
    used = sorted((win for win in windows if win.get('mode')), key=lambda x: x['key'])
    rows = [L for L in lights]
    plugins = sorted({k['key'].split('|')[0] for k in used} | {k['base'].split('|')[0] for k in used} |
                     {L['key'].split('|')[0] for L in rows})
    index = {p: i for i, p in enumerate(plugins)}
    order = sorted(range(len(used)), key=lambda i: form_parts(used[i]['key'], index))
    used = [used[i] for i in order]
    win_index = {win['key']: i for i, win in enumerate(used)}
    out = ['// Generated by tools/light_placement/window_lights.py from the official game\'s records',
           '// and models. Do not edit. It holds names, form IDs, colors and pane rectangles only.', '',
           'inline constexpr const char* kPlugins[] = {']
    out += ['    "%s",' % p for p in plugins]
    out += ['};', '',
            '// DefaultClimate: sunrise begin and end, sunset begin and end, in hours.',
            'inline constexpr float kClimate[4] = {%s};' % ','.join('%.4ff' % h for h in climate), '',
            '// Emittance regions: editor ID and the color for early sunrise, sunrise, late sunrise, day,',
            '// early sunset, sunset, late sunset and night.',
            'inline constexpr Region kRegions[] = {']
    for r in regions:
        out.append('    {"%s",{%s}},' % (r['edid'], ','.join(f3(c) for c in r['colors'])))
    out += ['};', '',
            '// Windows: reference, base, region, mode, and the pane in the reference\'s space: center (3 units',
            '// into the room), normal into the room, width axis, sides, and k. Sorted by reference.',
            'inline constexpr Window kWindows[] = {']
    for win in used:
        rect = win['rect']
        side = win['side']
        n = rect['normal'] * side
        center, sizes = rect_of(win)
        center = center + n * EMITTER_OUT
        u = rect['u']
        out.append('    {{%d,0x%06X},{%d,0x%06X},%d,Mode::%s,%s,%s,%s,{%.2ff,%.2ff},%.5ff},' % (
            *form_parts(win['key'], index), *form_parts(win['base'], index), win['region'], win['mode'],
            f3(center), f3(n), f3(u), sizes[0], sizes[1], win['k']))
    out += ['};', '',
            '// Placed lights with an emittance region: reference, region, kind, and the index of the window',
            '// that covers it (kNoWindow for none). Sorted by reference.',
            'inline constexpr uint32_t kNoWindow = 0xFFFFFFFFu;',
            'inline constexpr LightRow kLights[] = {']
    rows.sort(key=lambda L: form_parts(L['key'], index))
    for L in rows:
        kind = 'Spot' if L['spot'] else ('Fill' if L['flags'] & 0x8000 else 'Omni')
        wi = win_index.get(L['window']['key']) if L.get('window') else None
        out.append('    {{%d,0x%06X},%d,LightKind::%s,%s},' % (
            *form_parts(L['key'], index), L['region'], kind, 'kNoWindow' if wi is None else str(wi)))
    out += ['};', '']
    with open(path, 'w', encoding='ascii', newline='\n') as f:
        f.write('\n'.join(out))


def write_decisions(path, w, windows, lights):
    with gzip.open(path, 'wt', encoding='utf-8', newline='\n') as f:
        f.write('kind\treference\tcell\tmodel_or_edid\tx\ty\tz\tmode\twhy\tside\tsky\tk\tcovers\twindow\n')
        for win in sorted(windows, key=lambda x: x['key']):
            f.write('window\t%s\t%s\t%s\t%.1f\t%.1f\t%.1f\t%s\t%s\t%s\t%.3f\t%.4f\t%d\t\n' % (
                win['key'], w.cells[win['cell']]['edid'], win['model'], *win['center'], win.get('mode') or '-',
                win.get('why', ''), win.get('side_why', ''), win.get('sky', 0.0), win.get('k') or 0.0,
                len(win.get('covers', ()))))
        for L in sorted(lights, key=lambda x: x['key']):
            f.write('light\t%s\t%s\t%s\t%.1f\t%.1f\t%.1f\t\t\t\t\t\t\t%s\n' % (
                L['key'], w.cells[L['cell']]['edid'], L['edid'], *L['pos'],
                L['window']['key'] if L.get('window') else ''))


def summary(w, regions, windows, lights, results):
    modes = collections.Counter(win.get('mode') for win in windows)
    print('regions: %d (%s)' % (len(regions), ', '.join(r['edid'] for r in regions)))
    print('windows: %d panes in %d cells: %d open, %d emitters, %d without a room side' % (
        len(windows), len({x['cell'] for x in windows}), modes['Open'], modes['Emitter'], modes[None]))
    covered = [L for L in lights if L.get('window')]
    print('lights: %d with a region, %d covered by a window (%d by open ones), %d spots covered' % (
        len(lights), len(covered), sum(1 for L in covered if L['window']['mode'] == 'Open'),
        sum(1 for L in covered if L['spot'])))
    rows = []
    for cell in sorted({x['cell'] for x in windows}, key=lambda c: w.cells[c]['edid']):
        ws = [x for x in windows if x['cell'] == cell]
        m = collections.Counter(x.get('mode') for x in ws)
        res = results.get(cell, {})
        rows.append('  %-32s panes %3d open %3d emitter %3d none %2d  leak %.4f sky %.3f' % (
            w.cells[cell]['edid'], len(ws), m['Open'], m['Emitter'], m[None], res.get('leak', 0), res.get('sky', 0)))
    print('per cell:')
    print('\n'.join(rows))


def main(argv=None):
    import real_lights as rl
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--data', required=True, help="the game's Data folder (read only)")
    ap.add_argument('--out', default=DEFAULT_OUT)
    ap.add_argument('--decisions', help='write one row per window and light (tsv.gz)')
    ap.add_argument('--cells', help='only these interior cells, comma separated editor IDs (for a look; the table '
                                    'is then partial)')
    ap.add_argument('--jobs', type=int, default=max(1, min(4, (os.cpu_count() or 2) // 2)))
    args = ap.parse_args(argv)
    t0 = time.time()
    w = rl.World(args.data)
    print('records: %.0f s' % (time.time() - t0), flush=True)
    regions, windows, lights, _ = collect(w, args.cells.split(',') if args.cells else None)
    print('collected %d regions, %d windows, %d lights, %.0f s' % (len(regions), len(windows), len(lights),
                                                                  time.time() - t0), flush=True)
    results = measure(w, windows, lights, args.data, args.jobs)
    decide(w, regions, windows, lights, results)
    write_table(args.out, regions, windows, lights, climate_hours(w))
    if args.decisions:
        write_decisions(args.decisions, w, windows, lights)
    summary(w, regions, windows, lights, results)
    print('wrote %s, %.0f s' % (args.out, time.time() - t0))


if __name__ == '__main__':
    sys.exit(main())
