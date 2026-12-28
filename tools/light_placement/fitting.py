"""Fits an emitter to the part of a model that glows, clear of everything else."""

import math

import numpy as np
from scipy.spatial import ConvexHull, QhullError

import emitters
import geometry
from emitters import Emitter

GAP = 0.06               # between an emitter and the surface it covers
SHELL = 0.35             # a lit shell this close to the glow is the glow's own surface
SOLID = 0.25             # opacity from which geometry must stay out of an emitter
SEALED = 0.02            # light reaching a triangle below which nobody can see it
RECEIVER = 128.0         # a receiver's distance past the game's light
GRAZING = 1.6            # how much a receiver's slant may add
MOVED = 12.0             # moves from which the receiver, not the far field, sets the radiance


class Selection:
    """The glowing part a fixture's emitter covers: a set of the scene's triangles."""

    def __init__(self, scene, index):
        self.index = np.asarray(index, int)
        self.tris = scene.tris[self.index]
        self.points = self.tris.reshape(-1, 3)
        self.lo, self.hi = self.points.min(0), self.points.max(0)
        self.center = (self.lo + self.hi) / 2
        self.mask = np.zeros(len(scene.tris), bool)
        self.mask[self.index] = True
        self._body = None

    def body(self, scene):
        """The luminous body: the selection, the shells that lie on it and what glows inside it."""
        if self._body is not None:
            return self._body
        body = self.mask.copy()
        lo, hi = self.lo - SHELL, self.hi + SHELL
        near = np.nonzero((scene.tris.min(1) >= lo).all(1) & (scene.tris.max(1) <= hi).all(1) & ~self.mask)[0]
        if len(near):
            lit = np.array([scene.surfs[scene.owner[i]].emits for i in near])
            try:
                eq = ConvexHull(self.points).equations
                p = scene.tris[near].reshape(-1, 3)
                held = (p @ eq[:, :3].T + eq[:, 3]).max(1).reshape(len(near), 3).max(1) <= SHELL
            except QhullError:  # a flat selection holds nothing
                held = np.zeros(len(near), bool)
            body[near[lit & held]] = True
            memo = {}

            def on_surface(p):
                key = tuple(np.round(p, 3))
                hit = memo.get(key)
                if hit is None:
                    hit = memo[key] = bool(geometry.distances(p, self.tris).min() <= SHELL)
                return hit

            for i in near:
                if not body[i]:
                    t = scene.tris[i]
                    body[i] = all(on_surface(p) for p in (t[0], t[1], t[2], t.mean(0)))
        self._body = body
        return body


def components(tris, gap=0.3):
    """Groups of triangles whose boxes touch, after joining shared corners."""
    n = len(tris)
    parent = list(range(n))

    def find(i):
        while parent[i] != i:
            parent[i] = parent[parent[i]]
            i = parent[i]
        return i

    seen = {}
    for i, tri in enumerate(np.round(tris, 2).tolist()):
        for p in tri:
            key = tuple(p)
            if key in seen:
                parent[find(i)] = find(seen[key])
            else:
                seen[key] = i
    groups = {}
    for i in range(n):
        groups.setdefault(find(i), []).append(i)
    boxes = [(tris[g].min((0, 1)), tris[g].max((0, 1)), g) for g in groups.values()]
    merged = True
    while merged:
        merged = False
        out = []
        while boxes:
            lo, hi, g = boxes.pop()
            for j, (l2, h2, g2) in enumerate(out):
                if (lo <= h2 + gap).all() and (hi >= l2 - gap).all():
                    out[j] = (np.minimum(lo, l2), np.maximum(hi, h2), g + g2)
                    merged = True
                    break
            else:
                out.append((lo, hi, g))
        boxes = out
    order = sorted(boxes, key=lambda b: tuple(np.round((b[0] + b[1]) / 2, 1)))
    return [np.array(sorted(g), int) for _, _, g in order]


class Fitter:
    def __init__(self, scene):
        self.scene = scene
        self._sealed = {}

    def sealed(self, i):
        """True when no light from outside reaches either side of a triangle."""
        hit = self._sealed.get(i)
        if hit is None:
            t = self.scene.tris[i]
            n = np.cross(t[1] - t[0], t[2] - t[0])
            length = np.linalg.norm(n)
            if length < 1e-9:
                hit = True
            else:
                n /= length
                d = geometry.sphere_dirs(48)
                side = np.where((d @ n)[:, None] >= 0, n, -n)
                origin = t.mean(0) + side * 0.02
                hit = bool(self.scene.transmission(origin, d).mean() < SEALED)
            self._sealed[i] = hit
        return hit

    def foreign(self, sel):
        keep = self.scene.opacity > SOLID
        if sel is not None:
            keep = keep & ~sel.body(self.scene)
        return np.nonzero(keep)[0]

    def intruders(self, e, sel, foreign=None):
        foreign = self.foreign(sel) if foreign is None else foreign
        hit = foreign[emitters.inside(e, self.scene.tris[foreign])]
        return [int(i) for i in hit if not self.sealed(int(i))]

    def clearance(self, c, foreign, limit):
        tris = self.scene.tris[foreign]
        near = np.nonzero((tris.min(1) <= c + limit).all(1) & (tris.max(1) >= c - limit).all(1))[0]
        if not len(near):
            return limit
        d = geometry.distances(c, tris[near])
        for j in np.argsort(d):
            if d[j] >= limit:
                break
            if not self.sealed(int(foreign[near[j]])):
                return float(d[j])
        return limit

    # ---- shapes ----

    def bulb(self, sel, radius=None):
        foreign = self.foreign(sel)
        ext = sel.hi - sel.lo
        cands = [sel.center]
        for s in (0.08, 0.16, 0.26, 0.4):
            for a in range(3):
                for sign in (-1, 1):
                    u = np.zeros(3)
                    u[a] = sign * s * ext[a]
                    cands.append(sel.center + u)
        full = float(np.linalg.norm(sel.points - sel.center, axis=1).max())
        best = None
        for i, c in enumerate(cands):
            reach = float(np.linalg.norm(sel.points - c, axis=1).max()) + GAP
            r = min(reach, full * 1.3 + GAP)
            if radius:
                r = min(r, radius)
            r = min(r, self.clearance(c, foreign, r + 0.05) - 0.03)
            if r < 0.3:
                continue
            e = Emitter('sphere', c, r)
            vis = emitters.visible(e, self.scene, 96)
            score = vis - 0.002 * i
            if best is None or score > best[0]:
                best = (score, e)
            if i == 0 and vis > 0.9:
                break
        return best[1] if best else None

    def tube(self, sel, axis=None, pad=GAP):
        """Cylinders along the piece, between what crosses it. They share its light by length."""
        if axis is None:
            p = sel.points - sel.points.mean(0)
            w, vec = np.linalg.eigh(p.T @ p)
            box = np.eye(3)[int((sel.hi - sel.lo).argmax())]
            axis = box if abs(vec[:, 2] @ box) > 0.985 else vec[:, 2]
        axis = np.asarray(axis, float) / np.linalg.norm(axis)
        x, y, _ = geometry.basis(axis)
        z = sel.points @ axis
        lo, hi = float(z.min()), float(z.max())
        u, v = sel.points @ x, sel.points @ y
        cu, cv = (u.min() + u.max()) / 2, (v.min() + v.max()) / 2
        radius = float(np.hypot(u - cu, v - cv).max()) + pad
        foreign = self.foreign(sel)
        best = None
        for rf in (1.0, 0.975, 0.95, 0.9, 0.8, 0.65):
            r = radius * rf
            probe = Emitter('cylinder', cu * x + cv * y + (lo + hi) / 2 * axis, r, hi - lo + 1e-3, axis, x)
            hits = self.intruders(probe, sel, foreign)
            spans = [(lo, hi)]
            if hits:
                # What is left of the axis between the intruders.
                cuts = []
                mid = (lo + hi) / 2
                for i in hits:
                    tz = emitters.reach_along(probe, self.scene.tris[i])
                    if tz:
                        cuts.append((mid + tz[0] - 0.05, mid + tz[1] + 0.05))
                spans, at = [], lo
                for a, b in sorted(cuts) + [(hi, hi)]:
                    if a > at:
                        spans.append((at, min(a, hi)))
                    at = max(at, b)
            got = []
            for a, b in sorted(spans, key=lambda s: s[0] - s[1])[:4]:
                if b - a < max(0.5, 0.15 * (hi - lo)):
                    continue
                e = Emitter('cylinder', cu * x + cv * y + (a + b) / 2 * axis, r, b - a, axis, x)
                if not self.intruders(e, sel, foreign):
                    got.append(e)
            if not got:
                continue
            length = sum(e.b for e in got)
            for e in got:
                e.weight = e.b / length
            seen = sum(e.weight * emitters.visible(e, self.scene, 96) for e in got)
            score = seen * math.sqrt(min(length / max(hi - lo, 1e-3), 1.0))
            if best is None or score > best[0]:
                best = (score, got)
            if score > 0.9:
                break
        return best[1] if best else None

    def flat(self, sel, kind, direction, size=None, push=6.0, fill=0.94):
        d = np.asarray(direction, float) / np.linalg.norm(direction)
        x, _, _ = geometry.basis(d)
        if kind == 'rect':
            # Along the glow's own long side.
            q = sel.points - sel.points.mean(0)
            q = q - np.outer(q @ d, d)
            _, vec = np.linalg.eigh(q.T @ q)
            box = []
            for cand in (vec[:, 2], x):
                cand = cand - d * (cand @ d)
                cand /= np.linalg.norm(cand)
                other = np.cross(cand, d)
                box.append((np.ptp(sel.points @ cand) * np.ptp(sel.points @ other), tuple(cand)))
            x = np.array(min(box)[1])
        y = np.cross(x, d)
        u, v = sel.points @ x, sel.points @ y
        center = (u.min() + u.max()) / 2 * x + (v.min() + v.max()) / 2 * y
        if kind == 'disk':
            a, b = size or float(min(np.ptp(u), np.ptp(v))) / 2 * fill, 0.0
        else:
            a, b = size or (float(np.ptp(u)) * fill, float(np.ptp(v)) * fill)
        if a < 0.3 or (kind == 'rect' and b < 0.3):
            return None
        foreign = self.foreign(None)
        front = float((sel.points @ d).max())
        at = front + GAP * 3
        while at <= front + push:
            e = Emitter(kind, center + at * d, a, b, d, x)
            hits = self.intruders(e, None, foreign)
            if not hits:
                return e
            at += max(0.2, min(1.0, 0.05 * push))
        return None

    def lens(self, start, axis, radius, push=24.0, cone=45.0):
        """A spot's sphere in front of `start` along the axis, out of the housing."""
        axis = np.asarray(axis, float) / np.linalg.norm(axis)
        foreign = self.foreign(None)
        best = None
        r = radius
        while r >= 0.45:
            t = 0.0
            while t <= push:
                c = start + axis * t
                if self.clearance(c, foreign, r + 0.05) >= r:
                    e = Emitter('sphere', c, r, axis=axis)
                    vis = emitters.visible(e, self.scene, 128, (axis, cone))
                    score = vis - 0.004 * t
                    if best is None or score > best[0] + 0.05:
                        best = (score, e)
                    if vis >= 0.97:
                        return e
                t += 0.5
            r *= 0.7
        return best[1] if best else None

    def keep(self, center, default):
        """The game's position, with a radius that clears the fixture."""
        r = min(default, self.clearance(center, self.foreign(None), default + 0.05) - 0.03)
        return Emitter('sphere', center, r) if r >= 0.3 else None

    def shrink(self, e, sel):
        """A copy smaller until nothing is inside, or None."""
        for _ in range(12):
            if not self.intruders(e, sel):
                return e
            e = Emitter(e.kind, e.c, e.a * 0.92, e.b * (0.92 if e.kind != 'sphere' else 1), e.axis,
                        e.x, e.weight)
        return None


# ---- radiance ----

def balance(emits, light, floor=None, axis=None, distance=RECEIVER):
    """Sets each emitter's k, where its radiance is the sphere's times rs^2 times k.

    A fixture that stays within MOVED keeps the sphere's far-field intensity:
    every way for spheres, along each axis for one-sided shapes, across the
    axis for cylinders. Several spheres always share the sphere's flux. A
    fixture that moved keeps the sphere's irradiance on
    a receiver: the ground below for floor lamps (`floor`, its height), else
    `distance` past the game's light on the line from the fixture, or on a
    spot's axis. Returns the rule used.
    """
    for e in emits:
        e.k = e.weight / e.projected
    total = sum(e.weight for e in emits)
    dirs = []
    for e in emits:
        if e.kind == 'sphere':
            dirs += [e.x, e.y, e.axis]
        elif e.kind == 'cylinder':
            dirs += [e.x, e.y]
        else:
            dirs.append(e.axis)
    far = 1.0 / float(np.mean(sum(e.k * e.intensity(np.array(dirs)) for e in emits)))
    mean = sum(e.c * e.weight for e in emits) / total
    moved = float(np.linalg.norm(light - mean))
    if len(emits) > 1 and all(e.kind == 'sphere' for e in emits):
        _scale(emits, 1.0 / total)
        return 'flux'
    if floor is not None:
        up = np.array([0, 0, 1.0])
        below = np.array([mean[0], mean[1], floor])
        h = float(light[2] - floor)
        new = sum(e.k * e.irradiance(below, up) for e in emits)
        if h > 0 and new > 0:
            _scale(emits, (1.0 / (h * h)) / new)
            return 'ground below, %.0f' % h
    if moved > MOVED:
        u = (light - mean) / moved if axis is None else np.asarray(axis)
        p = light + u * distance
        new = sum(e.k * e.irradiance(p, -u) for e in emits)
        if new > 0:
            f = (1.0 / (distance * distance)) / new
            # A receiver off a one-sided or side emitter's lit side stands for nothing it lights.
            if f <= GRAZING * far * ((distance + moved) / distance) ** 2:
                _scale(emits, f)
                return 'receiver %.0f past the light' % distance
    if any(e.kind != 'sphere' for e in emits):
        _scale(emits, far)
        return 'intensity along the emitters'
    _scale(emits, 1.0 / total)
    return 'flux'


def _scale(emits, f):
    for e in emits:
        e.k *= f


def flux_ratio(emits):
    return sum(e.k * e.flux for e in emits) / (4 * math.pi ** 2)
