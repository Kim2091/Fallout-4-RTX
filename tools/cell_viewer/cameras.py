"""Cameras for a cell export: chosen around the light clusters, or given by hand.

Coordinates are the game's world units and axes (the console's `getpos`). Yaw is the heading in degrees, 0 looking
along +Y and 90 along +X; pitch is degrees above the horizon. fov is the horizontal field of view, as the game's
fDefaultWorldFov.

Auto cameras, CPU only, from the exported triangles:
  1. The placed lights that are not switched off are grouped (single link, 300 units), a group of more than 12
     lights that spans 600 units or more is split at its middle, and the groups are ranked by fade x radius.
  2. Around each of the top groups, standpoints on rings 200 to 640 units out are tried at eye height (120 above the
     floor found below them). A standpoint must see the group's middle at eye height, have 40 units of room around
     it, and be inside the cell's shell: rays straight up and down hit geometry, and at most 10% of 50 rays in all
     directions leave without a hit within 4000 units. It is scored by how many of the group's lights it sees, with
     a little for other lights in sight within 1200 units. A group with no such standpoint gets no view.
  3. The best standpoint looks at the group, a little below the lights.
"""

import json
import math
import os
import sys
import types

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', 'light_placement'))

import geometry  # noqa: E402

EYE = 120.0
CLUSTER_GAP = 300.0
SPLIT_COUNT, SPLIT_EXTENT = 12, 600.0  # a group with more lights and a longer extent is split
RINGS = (200.0, 320.0, 480.0, 640.0)
ANGLES = 16
CLEARANCE = 40.0
DEFAULT_FOV = 80.0


def read_host_scene(cell_dir):
    meshes, instances = {}, []
    with open(os.path.join(cell_dir, 'host_scene.txt'), encoding='ascii') as f:
        for line in f:
            t = line.split()
            if not t:
                continue
            if t[0] == 'mesh':
                meshes[int(t[1])] = (int(t[3]), int(t[4]), int(t[5]), int(t[6]), int(t[7]))
            elif t[0] == 'instance':
                instances.append((int(t[1]), np.array([float(x) for x in t[3:15]]).reshape(3, 4)))
    return meshes, instances


def scene_triangles(cell_dir, materials):
    """Every opaque or cutout instanced triangle, in game space."""
    meshes, instances = read_host_scene(cell_dir)
    blob = np.fromfile(os.path.join(cell_dir, 'meshes.bin'), np.uint8)
    out = []
    for mesh_id, xf in instances:
        mat, voff, vcount, ioff, icount = meshes[mesh_id]
        if materials[mat]['blend']:
            continue
        v = blob[voff:voff + vcount * 64].view(np.float32).reshape(vcount, 16)[:, :3].astype(float)
        idx = blob[ioff:ioff + icount * 4].view(np.uint32).reshape(-1, 3)
        world = v @ xf[:, :3].T + xf[:, 3]
        out.append(world[idx][:, :, [1, 0, 2]])
    return np.concatenate(out) if out else np.zeros((0, 3, 3))


class Rays:
    def __init__(self, tris):
        surf = types.SimpleNamespace(mode='opaque', tris=tris, opacity=np.ones(len(tris)),
                                     glow=np.zeros(len(tris), bool))
        self.scene = geometry.Scene([surf])

    def clear(self, a, b, slack=8.0):
        """True for each segment a->b with nothing in the way (ending `slack` short of b)."""
        a, b = np.atleast_2d(a).astype(float), np.atleast_2d(b).astype(float)
        d = b - a
        n = np.linalg.norm(d, axis=1)
        dirs = d / np.maximum(n, 1e-9)[:, None]
        out = np.ones(len(a), bool)
        for length in np.unique(np.maximum(n - slack, 1.0)):
            pick = np.maximum(n - slack, 1.0) == length
            out[pick] = self.scene.transmission(a[pick], dirs[pick], length) > 0.5
        return out

    def distance(self, origins, dirs, far):
        """The distance to the first blocker along each ray, or far when there is none."""
        origins, dirs = np.atleast_2d(origins).astype(float), np.atleast_2d(dirs).astype(float)
        lo, hi = np.zeros(len(origins)), np.full(len(origins), float(far))
        hit = self.scene.transmission(origins, dirs, far) <= 0.5
        for _ in range(12):
            mid = (lo + hi) / 2
            blocked = np.zeros(len(origins), bool)
            if hit.any():
                # The tree casts one length at a time.
                for m in np.unique(mid[hit]):
                    pick = hit & (mid == m)
                    blocked[pick] = self.scene.transmission(origins[pick], dirs[pick], m) <= 0.5
            hi = np.where(hit & blocked, mid, hi)
            lo = np.where(hit & ~blocked, mid, lo)
        return np.where(hit, hi, far)


def clusters(points, weights, gap=CLUSTER_GAP):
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
                parent[find(j)] = find(i)
    groups = {}
    for i in range(n):
        groups.setdefault(find(i), []).append(i)
    # A long chain of lights (one big room) is split at its middle until each part is small.
    out, todo = [], list(groups.values())
    while todo:
        g = todo.pop()
        pts = np.array([points[i] for i in g])
        extent = np.ptp(pts, 0) if len(g) > 1 else np.zeros(3)
        if len(g) <= SPLIT_COUNT or extent.max() < SPLIT_EXTENT:
            out.append(g)
            continue
        axis = int(extent.argmax())
        order = sorted(g, key=lambda i: points[i][axis])
        todo += [order[:len(order) // 2], order[len(order) // 2:]]
    return sorted(out, key=lambda g: -sum(weights[i] for i in g))


def lit_lights(scene):
    out = []
    for L in scene['lights']:
        if L['refFlags'] & 0x820 or L['flags'] & 0x20:
            continue
        fade = L['fade'] + (L['xligFade'] or 0.0)
        radius = L['radius'] + (L['xrds'] or 0.0)
        if fade <= 0 or radius <= 0:
            continue
        out.append((np.array(L['pos'], float), fade * radius, L['form']))
    return out


def look(pos, target):
    d = np.asarray(target, float) - np.asarray(pos, float)
    yaw = math.degrees(math.atan2(d[0], d[1])) % 360.0
    pitch = math.degrees(math.atan2(d[2], math.hypot(d[0], d[1])))
    return yaw, pitch


SPHERE = geometry.sphere_dirs(14)
# The enclosure test: rays this long in these directions, straight up and down among them.
ENCLOSE_DIRS = np.vstack([geometry.sphere_dirs(48), [[0, 0, 1.0], [0, 0, -1.0]]])
ENCLOSE_UP, ENCLOSE_DOWN = len(ENCLOSE_DIRS) - 2, len(ENCLOSE_DIRS) - 1
ENCLOSE_REACH = 4000.0
ENCLOSE_OPEN_SHARE = 0.1  # at most this share of the rays may leave without hitting anything


def enclosed(rays, p):
    """True when p is inside the cell's shell: geometry above, below, and in nearly every direction around."""
    ends = p + ENCLOSE_DIRS * ENCLOSE_REACH
    open_ = rays.clear(np.repeat([p], len(ENCLOSE_DIRS), 0), ends, slack=0.0)
    up, down = open_[ENCLOSE_UP], open_[ENCLOSE_DOWN]
    return not up and not down and open_.mean() <= ENCLOSE_OPEN_SHARE


def best_view(rays, group, all_lights):
    pts = np.array([g[0] for g in group])
    center = pts.mean(0)
    floor = center[2] - rays.distance(center, [0, 0, -1], 2000.0)[0]
    eye_z = floor + EYE
    anchor = np.array([center[0], center[1], eye_z])
    best = None
    for r in RINGS:
        for k in range(ANGLES):
            a = 2 * math.pi * k / ANGLES
            p = anchor + r * np.array([math.cos(a), math.sin(a), 0.0])
            down = rays.distance(p + [0, 0, 60.0], [0, 0, -1], 1000.0)[0]
            if down >= 1000.0:
                continue
            # Eye height above the standpoint's own floor.
            p[2] = anchor[2] + 60.0 - down + EYE
            if not rays.clear(anchor, p, slack=CLEARANCE)[0]:
                continue
            if not rays.clear(np.repeat([p], len(SPHERE), 0), p + SPHERE * CLEARANCE, slack=0.0).all():
                continue
            if not enclosed(rays, p):
                continue
            seen = rays.clear(np.repeat([p], len(pts), 0), pts).sum()
            if not seen:
                continue
            # Other lights in sight light the surfaces around the group too.
            near = all_lights[np.linalg.norm(all_lights - p, axis=1) < 1200.0]
            others = int(rays.clear(np.repeat([p], len(near), 0), near).sum()) if len(near) else 0
            score = seen / len(pts) + 0.15 * min(r, 480.0) / 480.0 + 0.03 * min(others, 10)
            if best is None or score > best[0]:
                target = np.array([center[0], center[1], max(floor + 60.0, center[2] - 150.0)])
                best = (score, p.copy(), target, int(seen), math.degrees(a))
    return best


def auto(cell_dir, count=4, fov=DEFAULT_FOV, log=print):
    with open(os.path.join(cell_dir, 'scene.json'), encoding='utf-8') as f:
        scene = json.load(f)
    tris = scene_triangles(cell_dir, scene['materials'])
    log('ray tree over %d triangles' % len(tris))
    rays = Rays(tris)
    lights = lit_lights(scene)
    groups = clusters([L[0] for L in lights], [L[1] for L in lights])
    all_lights = np.array([L[0] for L in lights]).reshape(-1, 3)
    views = []
    for g in groups:
        if len(views) >= count:
            break
        group = [lights[i] for i in g]
        hit = best_view(rays, group, all_lights)
        if hit is None:
            continue
        _, p, target, seen, _ = hit
        yaw, pitch = look(p, target)
        views.append({'name': 'view_%02d' % (len(views) + 1), 'pos': [round(float(x), 1) for x in p],
                      'yaw': round(yaw, 1), 'pitch': round(pitch, 1), 'fov': fov,
                      'target': [round(float(x), 1) for x in target],
                      'lights': [L[2] for L in group], 'seen': seen, 'auto': True})
    return views


def parse_camera(text, fov=DEFAULT_FOV):
    """'x,y,z:yaw,pitch[:fov]' or 'x,y,z@tx,ty,tz[:fov]'."""
    if '@' in text:
        pos, rest = text.split('@', 1)
        parts = rest.split(':')
        p = np.array([float(v) for v in pos.split(',')])
        t = np.array([float(v) for v in parts[0].split(',')])
        yaw, pitch = look(p, t)
    else:
        parts = text.split(':')
        p = np.array([float(v) for v in parts[0].split(',')])
        yaw, pitch = (float(v) for v in parts[1].split(','))
        parts = parts[1:]
    if len(parts) > 1:
        fov = float(parts[1])
    return {'pos': [float(x) for x in p], 'yaw': round(yaw, 3), 'pitch': round(pitch, 3), 'fov': fov,
            'auto': False}


def vectors(cam, aspect):
    """Remix-space position, forward, up, right and vertical fov for the host (the game's X and Y swapped)."""
    yaw, pitch = math.radians(cam['yaw']), math.radians(cam['pitch'])
    fwd = np.array([math.sin(yaw) * math.cos(pitch), math.cos(yaw) * math.cos(pitch), math.sin(pitch)])
    right = np.array([math.cos(yaw), -math.sin(yaw), 0.0])
    up = np.cross(right, fwd)
    swap = [1, 0, 2]
    fov_y = math.degrees(2 * math.atan(math.tan(math.radians(cam['fov']) / 2) / aspect))
    return (np.asarray(cam['pos'], float)[swap], fwd[swap], up[swap], right[swap], fov_y)
