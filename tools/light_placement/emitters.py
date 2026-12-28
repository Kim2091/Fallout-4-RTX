"""The four emitter shapes: what lies inside them, what they see, what they give.

Irradiance and intensity are in units of the radiance times pi, as Remix takes
plain radiance for every shape (docs/LIGHTS.md). A sphere of radius r gives
r^2 / d^2. A one-sided shape emits only along its axis. A cylinder emits from
its side and has no caps.
"""

import math

import numpy as np

import geometry

KINDS = ('sphere', 'disk', 'rect', 'cylinder')
FLAT_HALF = 0.05          # half the thickness in which geometry cuts a flat emitter


class Emitter:
    """Center, size and frame in a model's space, with a share of the fixture's light."""

    def __init__(self, kind, center, a, b=0.0, axis=(0, 0, -1), x=None, weight=1.0, k=0.0):
        self.kind = kind
        self.c = np.asarray(center, float)
        self.a, self.b = float(a), float(b)      # radius; a cylinder's length; a rect's full sizes
        self.axis = np.asarray(axis, float) / np.linalg.norm(axis)
        if x is None:
            x = geometry.basis(self.axis)[0]
        x = np.asarray(x, float)
        x = x - self.axis * (x @ self.axis)
        self.x = x / np.linalg.norm(x)
        # x, y and -axis are right-handed, so they stay so after the X/Y swap.
        self.y = np.cross(self.x, self.axis) * 1.0
        self.weight, self.k = float(weight), float(k)

    def scaled(self, rot, origin, scale):
        """The same emitter in a world that holds the model at `rot`, `origin`, `scale`."""
        return Emitter(self.kind, origin + scale * (rot @ self.c), self.a * scale, self.b * scale,
                       rot @ self.axis, rot @ self.x, self.weight, self.k / (scale * scale))

    @property
    def projected(self):
        """The largest projected area over pi."""
        if self.kind in ('sphere', 'disk'):
            return self.a * self.a
        if self.kind == 'rect':
            return self.a * self.b / math.pi
        return 2 * self.a * self.b / math.pi

    @property
    def flux(self):
        """Flux at radiance 1."""
        if self.kind == 'sphere':
            return 4 * math.pi ** 2 * self.a ** 2
        if self.kind == 'disk':
            return math.pi ** 2 * self.a ** 2
        if self.kind == 'rect':
            return math.pi * self.a * self.b
        return 2 * math.pi ** 2 * self.a * self.b

    def bounds(self):
        if self.kind in ('sphere', 'disk'):
            e = np.full(3, self.a + FLAT_HALF)
        elif self.kind == 'rect':
            e = np.abs(self.x) * self.a / 2 + np.abs(self.y) * self.b / 2 + FLAT_HALF
        else:
            e = np.abs(self.axis) * self.b / 2 + self.a
        return self.c - e, self.c + e

    def intensity(self, dirs):
        """Radiant intensity along each unit direction, over pi."""
        dirs = np.atleast_2d(dirs)
        if self.kind == 'sphere':
            return np.full(len(dirs), self.a * self.a)
        cos = dirs @ self.axis
        if self.kind == 'cylinder':
            return self.projected * np.sqrt(np.clip(1 - cos * cos, 0, 1))
        return self.projected * np.maximum(cos, 0)

    def irradiance(self, point, normal):
        point, normal = np.asarray(point, float), np.asarray(normal, float)
        v = self.c - point
        dist = np.linalg.norm(v)
        if self.kind == 'sphere':
            return self.a * self.a / (dist * dist) * max(v @ normal / dist, 0.0)
        x, y, n = self.x, self.y, self.axis
        if self.kind == 'disk':
            if np.linalg.norm(np.cross(-v, n)) < 1e-6 and abs(normal @ n + 1) < 1e-6 and -v @ n > 0:
                return self.a * self.a / (dist * dist + self.a * self.a)
            rr = self.a * np.sqrt((np.arange(8) + 0.5) / 8)
            phi = (np.arange(24) + 0.5) * 2 * math.pi / 24
            r, p = (g.ravel() for g in np.meshgrid(rr, phi))
            pts = self.c + (r * np.cos(p))[:, None] * x + (r * np.sin(p))[:, None] * y
            norms = np.tile(n, (len(pts), 1))
            area = math.pi * self.a ** 2 / len(pts)
        elif self.kind == 'rect':
            t = (np.arange(16) + 0.5) / 16 - 0.5
            u, w = (g.ravel() for g in np.meshgrid(t * self.a, t * self.b))
            pts = self.c + u[:, None] * x + w[:, None] * y
            norms = np.tile(n, (len(pts), 1))
            area = self.a * self.b / len(pts)
        else:
            phi = (np.arange(32) + 0.5) * 2 * math.pi / 32
            t = ((np.arange(16) + 0.5) / 16 - 0.5) * self.b
            p, t = (g.ravel() for g in np.meshgrid(phi, t))
            norms = np.cos(p)[:, None] * x + np.sin(p)[:, None] * y
            pts = self.c + t[:, None] * n + self.a * norms
            area = 2 * math.pi * self.a * self.b / len(pts)
        v = pts - point
        d2 = (v * v).sum(1)
        v = v / np.sqrt(d2)[:, None]
        return float((np.maximum(-(v * norms).sum(1), 0) * np.maximum(v @ normal, 0) / d2).sum()
                     * area / math.pi)


# ---- geometry inside ----

def _clip(poly, axis, sign, limit):
    out = []
    for i in range(len(poly)):
        p, q = poly[i - 1], poly[i]
        a, b = sign * p[axis] - limit, sign * q[axis] - limit
        if (a <= 0) != (b <= 0):
            t = a / (a - b)
            out.append(tuple(p[j] + t * (q[j] - p[j]) for j in range(3)))
        if b <= 0:
            out.append(q)
    return out


def _near_origin_2d(poly, r):
    if not poly:
        return False
    r2 = r * r
    sign_pos = sign_neg = False
    area = 0.0
    for i in range(len(poly)):
        ax, ay = poly[i - 1][0], poly[i - 1][1]
        bx, by = poly[i][0], poly[i][1]
        dx, dy = bx - ax, by - ay
        d2 = dx * dx + dy * dy
        t = min(max(-(ax * dx + ay * dy) / d2, 0.0), 1.0) if d2 > 1e-18 else 0.0
        cx, cy = ax + t * dx, ay + t * dy
        if cx * cx + cy * cy <= r2:
            return True
        c = ax * by - ay * bx
        area += c
        sign_pos |= c > 0
        sign_neg |= c < 0
    return abs(area) > 1e-9 and not (sign_pos and sign_neg)


def inside(e, tris):
    """Which triangles reach into the emitter."""
    out = np.zeros(len(tris), bool)
    if not len(tris):
        return out
    lo, hi = e.bounds()
    near = np.nonzero((tris.min(1) <= hi).all(1) & (tris.max(1) >= lo).all(1))[0]
    if not len(near):
        return out
    if e.kind == 'sphere':
        out[near] = geometry.distances(e.c, tris[near]) < e.a
        return out
    local = (tris[near] - e.c) @ np.stack([e.x, e.y, e.axis], 1)
    half = e.b / 2 if e.kind == 'cylinder' else FLAT_HALF
    z = local[:, :, 2]
    for j in np.nonzero((z.min(1) <= half) & (z.max(1) >= -half))[0]:
        poly = [tuple(p) for p in local[j].tolist()]
        poly = _clip(_clip(poly, 2, 1, half), 2, -1, half)
        if e.kind == 'rect':
            for axis, size in ((0, e.a), (1, e.b)):
                for sign in (1, -1):
                    if poly:
                        poly = _clip(poly, axis, sign, size / 2)
            out[near[j]] = bool(poly)
        else:
            out[near[j]] = _near_origin_2d(poly, e.a)
    return out


def reach_along(e, tri):
    """How far along a cylinder's axis a triangle is inside its bounding box, from the center."""
    poly = [tuple(p) for p in ((tri - e.c) @ np.stack([e.x, e.y, e.axis], 1)).tolist()]
    for axis, size in ((0, e.a), (1, e.a), (2, e.b / 2)):
        for sign in (1, -1):
            if poly:
                poly = _clip(poly, axis, sign, size)
    if not poly:
        return None
    z = [p[2] for p in poly]
    return min(z), max(z)


# ---- visibility ----

def _sequence(n, base):
    out = np.zeros(n)
    i, f = np.arange(n) + 1, 1.0
    while i.any():
        f /= base
        out += f * (i % base)
        i //= base
    return out


def rays(e, n=256, cone=None):
    """Rays that carry equal light out of the emitter. `cone` is (axis, half angle in degrees)."""
    u, v, s, t = (_sequence(n, b) for b in (2, 3, 5, 7))
    if cone:
        x, y, z = geometry.basis(cone[0])
        cos_max = math.cos(math.radians(min(cone[1], 89.9)))
        cz = 1 - u * (1 - cos_max)
        sr = np.sqrt(1 - cz * cz)
        phi = 2 * math.pi * v
        d = (sr * np.cos(phi))[:, None] * x + (sr * np.sin(phi))[:, None] * y + cz[:, None] * z
        px = np.cross(d, np.where(np.abs(d[:, :1]) < 0.9, [1.0, 0, 0], [0, 1.0, 0]))
        px /= np.linalg.norm(px, axis=1)[:, None]
        py = np.cross(d, px)
        q = np.sqrt(s) * 0.995
        p = 2 * math.pi * t
        offset = (q * np.cos(p))[:, None] * px + (q * np.sin(p))[:, None] * py
        offset += np.sqrt(np.maximum(1 - q * q, 0))[:, None] * d
        return e.c + offset * e.a, d
    phi = 2 * math.pi * v
    if e.kind == 'sphere':
        z = 1 - 2 * u
        r = np.sqrt(np.maximum(1 - z * z, 0))
        normal = np.stack([r * np.cos(phi), r * np.sin(phi), z], 1)
        origin = e.c + normal * e.a
    elif e.kind == 'cylinder':
        normal = np.cos(phi)[:, None] * e.x + np.sin(phi)[:, None] * e.y
        origin = e.c + normal * e.a + ((u - 0.5) * e.b)[:, None] * e.axis
    else:
        normal = np.tile(e.axis, (n, 1))
        if e.kind == 'disk':
            q = e.a * np.sqrt(u)
            origin = e.c + (q * np.cos(phi))[:, None] * e.x + (q * np.sin(phi))[:, None] * e.y
        else:
            origin = e.c + ((u - 0.5) * e.a)[:, None] * e.x + ((v - 0.5) * e.b)[:, None] * e.y
    tx = np.cross(normal, np.where(np.abs(normal[:, :1]) < 0.9, [1.0, 0, 0], [0, 1.0, 0]))
    tx /= np.linalg.norm(tx, axis=1)[:, None]
    ty = np.cross(normal, tx)
    q, p = np.sqrt(s) * 0.999, 2 * math.pi * t
    d = (q * np.cos(p))[:, None] * tx + (q * np.sin(p))[:, None] * ty
    d += np.sqrt(1 - q * q)[:, None] * normal
    return origin, d


def visible(e, scene, n=256, cone=None):
    """The share of the emitter's light that gets out of the model."""
    origin, d = rays(e, n, cone)
    return float(scene.transmission(origin, d).mean())
