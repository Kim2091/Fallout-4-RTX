"""Light pass helpers: source shapes near a light, and correct USD for a replacement light.

    python -B tools/cell_viewer/lightgen.py <cell> --sources <light_key> [--radius 300]
    python -B tools/cell_viewer/lightgen.py <cell> --sources-all [--top 20] [--radius 300] [--run NAME]
    python -B tools/cell_viewer/lightgen.py <cell> --key <light_key> --shape rect|disk|sphere|cylinder
        --center x,y,z [--normal nx,ny,nz] [--size w,h | --radius r [--length l]] [--width-axis x,y,z]
        [--intensity I|auto] [--gain G] [--color r,g,b] [--name N] [--zero-parent]
    python -B tools/cell_viewer/lightgen.py <cell> --key <light_key> --from-source N [--radius 300] [--zero-parent]

Every input and output position or direction is in the game's world units and axes (z up, the console's getpos), the
axes lights.json and the briefs use. --normal is the way a rect or disk faces (the side it lights); for a cylinder it
is the tube's axis. --size is a rect's full width and height; width runs horizontally unless --width-axis says
otherwise.

The output is one `over "light_<key>" { def ... }` block for mod.usda, to go inside `over "RootNode" { over "lights"`.

How the runtime places a light under `over "light_<key>"` (dxvk-remix rtx_mod_usd.cpp processLight,
rtx_light_manager.cpp resolveExternalLightReplacement, rtx_light_utils.cpp getLightTransform, rtx_lights_data.cpp
extractTransform), which this tool reproduces so nobody has to:
  - The over has no transform of its own, so the child's transform is relative to the plugin's light: the child's
    local matrix is applied, then the light's frame. That frame is the light's position, plus for a spot, rect or disk
    the rotation getOrientation(-Z, direction); unshaped spheres and cylinders have no rotation.
  - Remix space is the game's with X and Y swapped (the plugin's convention), so a game direction is not the same
    vector in the mod.
  - USD rect, disk and shaped sphere lights emit along their local -Z; a rect's width is local X and its height local
    Y; a cylinder's axis is local X.
  - Positions relative to the light keep working when the plugin moves its render origin; absolute ones would not.
"""

import argparse
import json
import math
import os
import pathlib
import sys

import numpy as np

HERE = pathlib.Path(__file__).resolve().parent
WORK = HERE / 'work'
SWAP = [1, 0, 2]
UP = np.array([0.0, 0.0, 1.0])

SOURCE_WORDS = [
    ('window', ('window', 'skylight', 'bldglass', 'solidglass', 'windowglass')),
    ('glass', ('glass',)),
    ('sign', ('sign', 'neon', 'marquee', 'billboard')),
    ('screen', ('screen', 'monitor', 'terminal', 'television', 'computer')),
    ('lamp', ('lamp', 'light', 'bulb', 'lantern', 'candle', 'chandelier', 'sconce', 'fixture', 'fluor', 'tube')),
    ('fire', ('fire', 'flame', 'brazier', 'torch', 'fireplace')),
]
PRIORITY = {'window': 0, 'glow': 1, 'sign': 1, 'screen': 1, 'glass': 2, 'lamp': 2, 'fire': 3}


def vec(text):
    v = [float(x) for x in text.split(',')]
    if len(v) != 3:
        raise SystemExit('expected x,y,z, not %r' % text)
    return np.array(v)


def unit(v, fallback=(0.0, 0.0, 1.0)):
    v = np.asarray(v, float)
    n = float(np.linalg.norm(v))
    return v / n if n > 1e-9 else np.asarray(fallback, float)


def remix(v):
    """A game-space point or direction in Remix space (X and Y swapped)."""
    return np.asarray(v, float)[SWAP]


# ---- the runtime's parent frame ----

def get_orientation(src, dst):
    """dxvk util_quat.h getOrientation: the quaternion (x, y, z, w) that turns src onto dst."""
    src, dst = np.asarray(src, float), np.asarray(dst, float)
    tmp = float(src @ dst)
    flip = tmp < 0
    if flip:
        src = np.array([src[0], -src[1], -src[2]])
    v = np.cross(src, dst)
    w = math.sqrt((1.0 + abs(tmp)) / 2.0)
    t = v / (2.0 * w)
    q = np.array([t[0], t[1], t[2], w])
    if flip:
        # Vector4(q.w, q.z, -q.y, -q.x) as (x, y, z, w).
        q = np.array([q[3], q[2], -q[1], -q[0]])
    return q


def quat_matrix(q):
    """util_matrix.h Matrix4(quaternion, translation): the rotation, as a column-vector matrix."""
    x, y, z, w = q
    cols = [
        [1 - 2 * (y * y + z * z), 2 * (x * y + z * w), 2 * (z * x - y * w)],
        [2 * (x * y - z * w), 1 - 2 * (z * z + x * x), 2 * (y * z + x * w)],
        [2 * (z * x + y * w), 2 * (y * z - x * w), 1 - 2 * (y * y + x * x)],
    ]
    return np.array(cols).T


def parent_frame(emitter):
    """(R, T) in Remix space of the plugin's light a child is relative to (LightUtils::getLightTransform).
    emitter is the light's first emitter in lights.json (game axes)."""
    T = remix(emitter['position'])
    shape = emitter['shape']
    if shape == 'sphere' and emitter.get('spot'):
        d = unit(remix(emitter['spotDirection']))
    elif shape in ('rect', 'disk'):
        d = unit(remix(emitter['axis']))
    else:
        return np.eye(3), T
    return quat_matrix(get_orientation((0.0, 0.0, -1.0), d)), T


# ---- the child's frame ----

def world_frame(shape, normal_game, width_axis_game=None):
    """The child's USD local axes in Remix space, as columns X, Y, Z of a proper rotation.
    rect/disk: -Z faces along the normal and X is the width; cylinder: X along the axis."""
    if shape == 'sphere':
        return np.eye(3)
    n = unit(remix(normal_game))
    if shape == 'cylinder':
        x = n
        ref = UP if abs(x @ UP) < 0.9 else np.array([1.0, 0.0, 0.0])
        y = unit(np.cross(ref, x))
        return np.column_stack([x, y, np.cross(x, y)])
    z = -n
    if width_axis_game is not None:
        x = remix(width_axis_game)
        x = x - n * (x @ n)
    elif abs(n @ UP) < 0.9:
        x = np.cross(UP, n)  # horizontal
    else:
        x = np.array([1.0, 0.0, 0.0]) - n * n[0]
    x = unit(x, (1.0, 0.0, 0.0))
    y = np.cross(z, x)
    return np.column_stack([x, y, z])


def local_matrix(R, T, axes, center_game):
    """The USD row-vector matrix of the child relative to the parent frame: rows X, Y, Z, translation."""
    c = remix(center_game)
    rows = (R.T @ axes).T
    t = R.T @ (c - T)
    m = np.zeros((4, 4))
    m[:3, :3] = rows
    m[3, :3] = t
    m[3, 3] = 1.0
    return m


def apply_runtime(m, R, T, shape):
    """What the runtime makes of a local matrix under the parent: world center, emission direction and the width
    axis (rect/disk) or the axis (cylinder), in game space. Used by the tests and printed as a check."""
    pos = R @ m[3, :3] + T
    x = R @ m[0, :3]
    z_dir = R @ -m[2, :3]  # extractTransform flips USD -Z into Remix +Z
    back = lambda v: np.asarray(v)[SWAP]  # noqa: E731
    return back(pos), back(unit(z_dir)), back(unit(x))


def flux_area(shape, size, radius, length):
    """pi x emitting area, so radiance = flux / this (sheet.flux)."""
    if shape == 'rect':
        return math.pi * size[0] * size[1]
    if shape == 'disk':
        return math.pi * math.pi * radius * radius
    if shape == 'cylinder':
        return math.pi * 2 * math.pi * radius * length
    return math.pi * 4 * math.pi * radius * radius


# ---- lights.json ----

def find_light(cell, key, run=None):
    """(run name, light row) of the newest run whose lights.json has the key."""
    key = key if key.startswith('light_') else 'light_' + key
    runs = sorted((WORK / cell / 'runs').glob('*/lights.json'), key=lambda p: p.stat().st_mtime, reverse=True)
    if run:
        runs = [WORK / cell / 'runs' / run / 'lights.json']
    for p in runs:
        if not p.exists():
            continue
        for L in json.loads(p.read_text(encoding='utf-8'))['lights']:
            if L.get('key', '').upper() == key.upper():
                return p.parent.name, L
    raise SystemExit('no light %s in a run of %s; run "cellview.py lights %s --run <name>" first' % (key, cell, cell))


def fmt(v, digits=1):
    return '(%s)' % ', '.join(('%.' + str(digits) + 'f') % x for x in v)


def usd_block(key, shape, name, matrix, color, intensity, size, radius, length, zero_parent, comments):
    kind = {'rect': 'RectLight', 'disk': 'DiskLight', 'sphere': 'SphereLight', 'cylinder': 'CylinderLight'}[shape]
    L = ['over "%s"' % key, '{']
    if zero_parent:
        L.append('    float inputs:intensity = 0')
    L.append('    def %s "%s"' % (kind, name))
    L.append('    {')
    L += ['        # %s' % c for c in comments]
    if shape == 'rect':
        L += ['        float inputs:width = %.6g' % size[0], '        float inputs:height = %.6g' % size[1]]
    else:
        L.append('        float inputs:radius = %.6g' % radius)
    if shape == 'cylinder':
        L.append('        float inputs:length = %.6g' % length)
    L.append('        float inputs:intensity = %.6g' % intensity)
    L.append('        color3f inputs:color = (%.4g, %.4g, %.4g)' % tuple(color))
    rows = ', '.join('(%s)' % ', '.join('%.9g' % (0.0 if abs(x) < 5e-10 else x) for x in r) for r in matrix)
    L.append('        matrix4d xformOp:transform = ( %s )' % rows)
    L.append('        uniform token[] xformOpOrder = ["xformOp:transform"]')
    L += ['    }', '}']
    return '\n'.join(L)


def generate(cell, key, shape, center, normal=None, size=None, radius=None, length=None, width_axis=None,
             intensity='auto', gain=1.0, color=None, name=None, zero_parent=False, run=None):
    run_name, light = find_light(cell, key, run)
    key = light['key']
    if not light['emitters']:
        raise SystemExit('%s is not sent in run %s (status %s): it has no frame to hang a light on'
                         % (key, run_name, light['status']))
    parent = light['emitters'][0]
    R, T = parent_frame(parent)
    if shape in ('rect', 'disk', 'cylinder') and normal is None:
        raise SystemExit('--normal is needed for a %s' % shape)
    if shape == 'rect' and size is None:
        raise SystemExit('--size w,h is needed for a rect')
    if shape in ('disk', 'sphere', 'cylinder') and radius is None:
        raise SystemExit('--radius is needed for a %s' % shape)
    if shape == 'cylinder' and length is None:
        raise SystemExit('--length is needed for a cylinder')
    axes = world_frame(shape, normal if normal is not None else UP, width_axis)
    m = local_matrix(R, T, axes, center)
    rad = np.asarray(parent['radiance'], float)
    peak = float(rad.max()) or 1.0
    if color is None:
        color = rad / peak
    color = np.asarray(color, float)
    if str(intensity) == 'auto':
        # The parent emitter's flux (lights.json) over the new emitting area, at the color's brightest channel 1.
        intensity = gain * float(parent.get('flux', 0.0)) / flux_area(shape, size, radius, length) / max(color.max(), 1e-6)
        how = 'intensity matches the replaced light\'s flux x %g' % gain
    else:
        intensity = float(intensity) * gain
        how = 'intensity as given'
    pos, facing, xaxis = apply_runtime(m, R, T, shape)
    parent_desc = '%s%s at %s' % (parent['shape'], ' spot' if parent.get('spot') else '', fmt(parent['position']))
    comments = ['lightgen.py: %s, center %s game' % (shape, fmt(center)) +
                (', facing %s' % fmt(unit(normal), 3) if shape in ('rect', 'disk') else '') +
                (', axis %s' % fmt(unit(normal), 3) if shape == 'cylinder' else ''),
                'relative to the plugin light (%s, run %s); %s' % (parent_desc, run_name, how)]
    if shape in ('rect', 'disk', 'cylinder'):
        check = facing if shape != 'cylinder' else xaxis
        comments.append('check: the runtime puts it at %s, %s %s' % (
            fmt(pos), 'facing' if shape != 'cylinder' else 'axis', fmt(check, 3)))
    return usd_block(key, shape, name or shape, m, color, intensity, size, radius, length, zero_parent, comments)


# ---- source shapes ----

def _scene(cell):
    d = WORK / cell
    scene = json.loads((d / 'scene.json').read_text(encoding='utf-8'))
    meshes, instances = {}, []
    with open(d / 'host_scene.txt', encoding='ascii') as f:
        for line in f:
            t = line.split()
            if t and t[0] == 'mesh':
                meshes[int(t[1])] = (int(t[3]), int(t[4]), int(t[5]), int(t[6]), int(t[7]))
            elif t and t[0] == 'instance':
                instances.append((int(t[1]), np.array([float(x) for x in t[3:15]]).reshape(3, 4)))
    blob = np.fromfile(d / 'meshes.bin', np.uint8)
    return scene, meshes, instances, blob


# Names that look like a source and are not one.
NOT_SOURCE = ('candlepuddle', 'damagelight', 'lightswitch', 'platesetting', 'bottle', 'extinguisher', 'burnt',
              'doused', 'unlit', 'broken')


def _category(text, glow):
    low = text.lower()
    if any(w in low for w in NOT_SOURCE):
        return None
    for cat, words in SOURCE_WORDS:
        if any(w in low for w in words):
            return cat
    return 'glow' if glow else None


def room_side(rays, center, normal, reach):
    """+1 when the room is on the normal's side of a flat shape, -1 on the other, 0 when both sides are alike:
    the room side is the one enclosed by geometry (cameras.enclosed's open share is lower)."""
    if rays is None:
        return 0
    import cameras
    shares = []
    for sign in (1.0, -1.0):
        p = center + normal * sign * reach
        ends = p + cameras.ENCLOSE_DIRS * cameras.ENCLOSE_REACH
        shares.append(float(rays.clear(np.repeat([p], len(ends), 0), ends, slack=0.0).mean()))
    if abs(shares[0] - shares[1]) < 0.05:
        return 0
    return 1 if shares[0] < shares[1] else -1


def opening(rays, fit, depth=48.0, cells=16):
    """The part of a flat shape the room sees through: a grid on its face is tested with rays into the room, up to
    depth units; the bounds of the cells nothing blocks. (center, width, height), or None when every cell is
    blocked or there is no ray tree."""
    if rays is None:
        return None
    n, u = fit['normal'], fit['widthAxis']
    v = np.cross(n, u)
    w, h = fit['size']
    gu = (np.arange(cells) + 0.5) / cells - 0.5
    U, V = np.meshgrid(gu * w, gu * h, indexing='ij')
    starts = fit['center'] + n * (fit['thickness'] / 2 + 0.5) + U.reshape(-1, 1) * u + V.reshape(-1, 1) * v
    free = rays.clear(starts, starts + n * depth, slack=0.0).reshape(cells, cells)
    if not free.any():
        return None
    iu, iv = np.nonzero(free)
    du, dv = w / cells, h / cells
    lo_u, hi_u = gu[iu.min()] * w - du / 2, gu[iu.max()] * w + du / 2
    lo_v, hi_v = gu[iv.min()] * h - dv / 2, gu[iv.max()] * h + dv / 2
    center = fit['center'] + u * (lo_u + hi_u) / 2 + v * (lo_v + hi_v) / 2
    return center, float(hi_u - lo_u), float(hi_v - lo_v)


def _describe(pts, light):
    """Plane or tube fit of world points (game space): kind, center, size, normal/axis, thickness."""
    c0 = pts.mean(0)
    _, s, vt = np.linalg.svd(pts - c0, full_matrices=False)
    ext = np.ptp((pts - c0) @ vt.T, axis=0)
    e1, e2, e3 = ext
    if e1 > 3 * max(e2, 1e-3) and e2 < 2.5 * max(e3, 1e-3) and e2 < 40:
        axis = vt[0]
        lo, hi = ((pts - c0) @ axis).min(), ((pts - c0) @ axis).max()
        center = c0 + axis * (lo + hi) / 2
        return {'kind': 'tube', 'center': center, 'axis': unit(axis), 'length': float(e1),
                'radius': float((e2 + e3) / 4)}
    if e3 <= max(2.0, 0.15 * e2):
        n = unit(vt[2])
        if abs(n @ UP) < 0.7:
            u = unit(np.cross(UP, n))
        else:
            u = unit(vt[0] - n * (vt[0] @ n))
        v = np.cross(n, u)
        pu, pv, pn = (pts - c0) @ u, (pts - c0) @ v, (pts - c0) @ n
        center = c0 + u * (pu.min() + pu.max()) / 2 + v * (pv.min() + pv.max()) / 2 + n * (pn.min() + pn.max()) / 2
        if (light - center) @ n < 0:
            n = -n
        return {'kind': 'flat', 'center': center, 'normal': n, 'widthAxis': u,
                'size': (float(np.ptp(pu)), float(np.ptp(pv))), 'thickness': float(np.ptp(pn))}
    lo, hi = pts.min(0), pts.max(0)
    return {'kind': 'solid', 'center': (lo + hi) / 2, 'size3': hi - lo, 'radius': float(e2 / 2)}


def sources(cell, key, radius=300.0, data=None, rays=None):
    """Source candidates near a light, best first: dicts with category, fit, distance and names."""
    scene, meshes, instances, blob = data or _scene(cell)
    key = key if key.startswith('light_') else 'light_' + key
    hits = [L for L in scene['lights'] if ('light_' + L['assetKey']).upper() == key.upper()]
    if not hits:
        raise SystemExit('no light %s in the export of %s' % (key, cell))
    light = np.array(hits[0]['pos'], float)
    mesh_rows = {m['id']: m for m in scene['meshes']}
    materials = scene['materials']
    # A model whose name says what it is (a window, a lamp, a fire barrel) is one source: all its shapes in one
    # placement together. Other shapes count on their own, by their shape or material name or their glow.
    groups = {}
    for i, (mesh_id, xf) in enumerate(instances):
        mat_id, voff, vcount, ioff, icount = meshes[mesh_id]
        row = mesh_rows.get(mesh_id, {})
        mat = materials[mat_id]
        glow = mat.get('emissiveKind', 0) > 0
        model_cat = _category(row.get('model', ''), False)
        shape_cat = _category('%s %s' % (row.get('shape', ''), mat.get('source', '')), glow)
        v = blob[voff:voff + vcount * 64].view(np.float32).reshape(vcount, 16)[:, :3].astype(float)
        pts = None
        if model_cat:
            key_ = ('model', row.get('model', ''), tuple(np.round(xf[:, 3], 1)))
            pts = (v @ xf[:, :3].T + xf[:, 3])[:, SWAP]
            g = groups.setdefault(key_, {'cat': model_cat, 'pts': [], 'model': row.get('model', ''),
                                         'shape': '*', 'material': mat.get('source', ''), 'glow': False,
                                         'instance': i})
            g['pts'].append(pts)
            g['glow'] = g['glow'] or glow
        if shape_cat and (glow or not model_cat):
            pts = pts if pts is not None else (v @ xf[:, :3].T + xf[:, 3])[:, SWAP]
            groups[('shape', i)] = {'cat': 'glow' if glow else shape_cat, 'pts': [pts], 'model': row.get('model', ''),
                                    'shape': row.get('shape', ''), 'material': mat.get('source', ''), 'glow': glow,
                                    'instance': i}
    out = []
    for g in groups.values():
        pts = np.vstack(g['pts'])
        lo, hi = pts.min(0), pts.max(0)
        dist = float(np.linalg.norm(np.clip(light, lo, hi) - light))
        if dist > radius:
            continue
        cat = g['cat']
        fit = _describe(pts, light)
        if fit['kind'] == 'flat':
            # The normal points into the room: the enclosed side, else the light's side.
            side = room_side(rays, fit['center'], fit['normal'], fit['thickness'] / 2 + 40.0)
            fit['roomSide'] = 'enclosed side' if side else 'light side'
            if side < 0:
                fit['normal'] = -fit['normal']
            if cat in ('window', 'glass'):
                fit['opening'] = opening(rays, fit)
        out.append(dict(fit, category=cat, distance=dist, model=g['model'], shape=g['shape'],
                        material=g['material'], instance=g['instance'], glow=g['glow']))
    out.sort(key=lambda s: (PRIORITY.get(s['category'], 9), 0 if s['kind'] == 'flat' else 1, s['distance']))
    # One entry per place: a window's frame and glass fit the same rectangle.
    kept = []
    for s in out:
        if not any(k['kind'] == s['kind'] == 'flat' and np.linalg.norm(k['center'] - s['center']) < 4 and
                   abs(k['size'][0] - s['size'][0]) < 8 and abs(k['size'][1] - s['size'][1]) < 8 for k in kept):
            kept.append(s)
    return light, kept


def room_extent(light, rays):
    """Distances from the light to geometry along the six axes (game space), or None without a ray tree."""
    if rays is None:
        return None
    dirs = np.array([[1, 0, 0], [-1, 0, 0], [0, 1, 0], [0, -1, 0], [0, 0, 1], [0, 0, -1]], float)
    return rays.distance(np.repeat([light], 6, 0), dirs, 3000.0)


def describe_sources(cell, key, radius=300.0, top=10, data=None, rays=None):
    light, found = sources(cell, key, radius, data, rays)
    key = key if key.startswith('light_') else 'light_' + key
    lines = ['%s at %s: %d source candidates within %.0f' % (key, fmt(light, 0), len(found), radius)]
    ext = room_extent(light, rays)
    if ext is not None:
        lines.append('  free space: +x %.0f -x %.0f +y %.0f -y %.0f up %.0f down %.0f (3000 = open)' % tuple(ext))
    for i, s in enumerate(found[:top], 1):
        name = '%s:%s' % (os.path.basename(s['model']), s['shape'])
        if s['kind'] == 'flat':
            geo = 'flat %.0fx%.0f thick %.0f center %s room normal %s (%s)' % (
                s['size'][0], s['size'][1], s['thickness'], fmt(s['center'], 0), fmt(s['normal'], 2),
                s['roomSide'])
            if s.get('opening'):
                oc, ow, oh = s['opening']
                geo += ' opening %.0fx%.0f at %s' % (ow, oh, fmt(oc, 0))
        elif s['kind'] == 'tube':
            geo = 'tube len %.0f r %.1f center %s axis %s' % (s['length'], s['radius'], fmt(s['center'], 0),
                                                            fmt(s['axis'], 2))
        else:
            geo = 'solid %s center %s' % ('x'.join('%.0f' % x for x in s['size3']), fmt(s['center'], 0))
        lines.append('  [%d] %s%s %s dist %.0f | %s | %s' % (
            i, s['category'], ' glowing' if s['glow'] else '', geo, s['distance'], name,
            os.path.basename(s['material']) or '-'))
    if found:
        lines.append('  build one: lightgen.py %s --key %s --from-source <N> [--zero-parent]' % (cell, key))
    return '\n'.join(lines)


def scene_rays(cell, data):
    sys.path.insert(0, str(HERE))
    import cameras
    return cameras.Rays(cameras.scene_triangles(str(WORK / cell), data[0]['materials']))


def from_source(cell, key, index, radius=300.0, gain=1.0, zero_parent=False, name=None, run=None):
    data = _scene(cell)
    light, found = sources(cell, key, radius, data, scene_rays(cell, data))
    if not 1 <= index <= len(found):
        raise SystemExit('source %d does not exist (%d found)' % (index, len(found)))
    s = found[index - 1]
    nm = name or s['category']
    if s['kind'] == 'flat':
        # A rect on the face, one unit out on the room side so the shape does not hide it.
        center = s['center'] + s['normal'] * (s['thickness'] / 2 + 1.0)
        w, h = s['size']
        if s.get('opening'):
            # Only the part the room sees through.
            oc, w, h = s['opening']
            center = oc + s['normal'] * (s['thickness'] / 2 + 1.0)
        if s['category'] == 'lamp' and abs(w - h) < 0.2 * max(w, h):
            return generate(cell, key, 'disk', center, s['normal'], radius=max(w, h) / 2, gain=gain, name=nm,
                            zero_parent=zero_parent, run=run)
        return generate(cell, key, 'rect', center, s['normal'], size=(max(w, 1.0), max(h, 1.0)),
                        width_axis=s['widthAxis'], gain=gain, name=nm, zero_parent=zero_parent, run=run)
    if s['kind'] == 'tube':
        return generate(cell, key, 'cylinder', s['center'], s['axis'], radius=max(s['radius'], 0.5),
                        length=s['length'], gain=gain, name=nm, zero_parent=zero_parent, run=run)
    return generate(cell, key, 'sphere', s['center'], radius=min(max(s['radius'], 1.0), 8.0), gain=gain, name=nm,
                    zero_parent=zero_parent, run=run)


MOD_HEADER = """#usda 1.0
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
"""


def merge_blocks(blocks):
    """One over block per light key from several generated blocks: their children and parent attributes together."""
    order, bodies = [], {}
    for b in blocks:
        lines = b.strip().split('\n')
        key = lines[0]
        if key not in bodies:
            order.append(key)
            bodies[key] = []
        for line in lines[2:-1]:
            if line.strip() == 'float inputs:intensity = 0' and line in bodies[key]:
                continue
            bodies[key].append(line)
    return ['\n'.join([k, '{'] + bodies[k] + ['}']) for k in order]


def write_mod(path, blocks):
    """A complete mod.usda with the blocks under RootNode/lights."""
    pad = ' ' * 8
    body = '\n'.join(pad + line if line else line for b in merge_blocks(blocks) for line in b.split('\n'))
    path = pathlib.Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(MOD_HEADER + body + '\n    }\n}\n', encoding='utf-8')
    return path


def convention_test(out_dir):
    """The box-room check of lightgen's conventions (cellview.py spike scene): under the spot, a red rect on the +x
    wall facing into the room; under the sphere, a green rect on the +y wall facing away from the room (into the
    wall) and a blue disk under the ceiling facing down. Both plugin lights are switched off."""
    sys.path.insert(0, str(HERE))
    import export_cell
    spot = 'light_%016X' % export_cell.fnv64('light|cellviewerspike.esp|000802')
    sphere = 'light_%016X' % export_cell.fnv64('light|cellviewerspike.esp|000801')
    blocks = [
        generate('_spike', spot, 'rect', np.array([398.0, 50.0, 150.0]), np.array([-1.0, 0, 0]), size=(200.0, 120.0),
                 color=(1.0, 0.05, 0.05), intensity=5.0, name='red_in', zero_parent=True),
        generate('_spike', sphere, 'rect', np.array([50.0, 397.0, 150.0]), np.array([0, 1.0, 0]), size=(120.0, 120.0),
                 color=(0.05, 1.0, 0.05), intensity=5.0, name='green_away', zero_parent=True),
        generate('_spike', sphere, 'disk', np.array([-150.0, 100.0, 297.0]), np.array([0, 0, -1.0]), radius=30.0,
                 color=(0.05, 0.05, 1.0), intensity=10.0, name='blue_down', zero_parent=True),
    ]
    return write_mod(pathlib.Path(out_dir) / 'LightgenTest' / 'mod.usda', blocks)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('cell')
    ap.add_argument('--sources', metavar='KEY')
    ap.add_argument('--sources-all', action='store_true', help='--sources for the sent lights with no fixture')
    ap.add_argument('--top', type=int, default=20, help='--sources-all: this many lights, by flux')
    ap.add_argument('--radius', type=float, default=None,
                    help='with --shape: the radius of the light; otherwise the source search radius (default 300)')
    ap.add_argument('--run', help='the run whose lights.json gives the plugin lights (default: the newest)')
    ap.add_argument('--no-rays', action='store_true',
                    help='no ray tree: no free-space line, and flat shapes face the light instead of the enclosed side')
    ap.add_argument('--key')
    ap.add_argument('--from-source', type=int)
    ap.add_argument('--shape', choices=('rect', 'disk', 'sphere', 'cylinder'))
    ap.add_argument('--center')
    ap.add_argument('--normal')
    ap.add_argument('--width-axis')
    ap.add_argument('--size')
    ap.add_argument('--length', type=float)
    ap.add_argument('--intensity', default='auto')
    ap.add_argument('--gain', type=float, default=1.0)
    ap.add_argument('--color')
    ap.add_argument('--name')
    ap.add_argument('--zero-parent', action='store_true', help='also set the plugin light\'s own intensity to 0')
    ap.add_argument('--convention-test', metavar='MODS_DIR',
                    help='cell _spike: write the box-room convention test mod into MODS_DIR/LightgenTest')
    a = ap.parse_args(argv)
    if a.convention_test:
        print(convention_test(a.convention_test))
        return
    if a.sources or a.sources_all:
        data = _scene(a.cell)
        rays = None if a.no_rays else scene_rays(a.cell, data)
        keys = [a.sources] if a.sources else []
        if a.sources_all:
            run_dir = sorted((WORK / a.cell / 'runs').glob('*/lights.json'), key=lambda p: p.stat().st_mtime)
            if a.run:
                run_dir = [WORK / a.cell / 'runs' / a.run / 'lights.json']
            doc = json.loads(run_dir[-1].read_text(encoding='utf-8'))
            rows = [L for L in doc['lights'] if L['sent'] and L['fixture'] == 'none']
            rows.sort(key=lambda L: -L['flux'])
            keys = [L['key'] for L in rows[:a.top]]
        for k in keys:
            print(describe_sources(a.cell, k, a.radius or 300.0, data=data, rays=rays))
        return
    if not a.key:
        raise SystemExit('give --sources, --sources-all, or --key with --from-source or --shape')
    if a.from_source:
        print(from_source(a.cell, a.key, a.from_source, a.radius or 300.0, a.gain, a.zero_parent, a.name, a.run))
        return
    if not (a.shape and a.center):
        raise SystemExit('--shape and --center are needed')
    print(generate(a.cell, a.key, a.shape, vec(a.center), vec(a.normal) if a.normal else None,
                   tuple(float(x) for x in a.size.split(',')) if a.size else None, a.radius, a.length,
                   vec(a.width_axis) if a.width_axis else None, a.intensity, a.gain,
                   vec(a.color) if a.color else None, a.name, a.zero_parent, a.run))


if __name__ == '__main__':
    main()
