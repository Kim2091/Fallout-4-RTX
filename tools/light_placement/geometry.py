"""How the plugin submits a model's shapes, and what an emitter sees past them.

The rules mirror the plugin at its default settings:
  BsExtraction::ClassifyEffectEmitter  effect shapes sent as opaque emitters
  Effects::FakeLightMeshReason         beam cards, halos and flares (left out)
  Effects::ClassifyFx                  other effect shapes, blended as authored
  BsExtraction::ExtractEmissiveData    glow maps and emit colors
  BsExtraction::ExtractAlphaState      cutouts and blends
Only water and eye shells are translucent materials. Glass is an opaque
material whose opacity is the texture's alpha when it blends or tests.
"""

import numpy as np

import game_data as gd

FAKE_NAMES = ('beam', 'godray', 'lightray', 'sunray', 'lightshaft', 'sunshaft', 'lightcone',
              'spotcone', 'beamcone', 'volumetric', 'flare', 'halo', 'mist', 'fogcard', 'fogbank',
              'fogroll', 'windowbright')
GLOW_SPRITES = ('glowfill', 'glowsoft', 'glowspot', 'glowcard', 'glowsprite')
WEAPON_NAMES = ('laser', 'plasma', 'muzzle', 'tracer', 'bolt', 'projectile', 'gauss', 'cryo',
                'flamer', 'missile', 'grenade', 'explosion')
EMITTER_SKIP = ('glow', 'smoke', 'spark', 'puff', 'bits', 'fire', 'flare', 'reticle', 'window',
                'scratchedglass')
MIN_STRENGTH = 1.2        # [Emissive] EffectEmitterMinStrength
LEAF = 256
GLOW_MAP_CUT = 0.35       # a glow-mapped triangle glows above this luminance


def _has(text, words):
    t = (text or '').lower()
    return any(w in t for w in words)


def fake_light_reason(shape, texture, falloff, soft):
    if _has(shape, WEAPON_NAMES) or _has(texture, WEAPON_NAMES):
        return None
    if _has(shape, FAKE_NAMES):
        return 'beam, mist or flare shape'
    if _has(texture, FAKE_NAMES):
        return 'beam, mist or flare texture'
    if _has(texture, GLOW_SPRITES):
        return 'glow sprite'
    if (falloff or soft) and ('glow' in texture.lower() or 'glow' in shape.lower()):
        return 'glow card'
    if falloff and soft:
        return 'falloff and soft card'
    return None


def is_editor_marker(shape):
    return any('editormarker' in (o.name or '').lower() for o in shape.ancestors())


def on_state(model):
    """What the model's "On" sequence leaves behind: (object, controller, variable) to value."""
    return {(target, kind, var): last for seq, target, kind, var, _, last, _ in model.tracks
            if seq.lower() == 'on'}


def hidden(shape, state):
    """Culled while on, or an unselected child of a switch node."""
    for o in shape.ancestors():
        shown = state.get((o.name, 'NiVisController', -1))
        if shown is not None and shown < 0.5:
            return True
        if shown is None and o.parent is not None and o.flags & 1:
            return True
        p = o.parent
        if p is not None and p.type == 'NiSwitchNode' and o.block in p.children:
            if p.switch is not None and list(p.children).index(o.block) != p.switch:
                return True
    return False


class Surface:
    """A shape as the plugin submits it."""

    def __init__(self, shape):
        self.shape, self.name = shape, shape.name
        self.mode = 'skip'          # opaque, cutout, blend, additive or skip
        self.opacity = np.zeros(0)  # per triangle, as a shadow ray meets it
        self.glow = np.zeros(0, bool)
        self.emitter = False        # an opaque effect emitter
        self.emits = False          # its material emits
        self.why = ''
        self.animated = False       # its emission or visibility is driven by a controller
        self.tris = shape.points[shape.triangles] if len(shape.triangles) else np.zeros((0, 3, 3))


_SAMPLES = np.array([[1 / 3, 1 / 3, 1 / 3], [.6, .2, .2], [.2, .6, .2], [.2, .2, .6],
                     [.45, .45, .1], [.45, .1, .45], [.1, .45, .45]])


def _sample(image, uv):
    h, w = image.shape[:2]
    return image[np.mod(np.floor(uv[..., 1] * h).astype(int), h),
                 np.mod(np.floor(uv[..., 0] * w).astype(int), w)]


def _triangle_values(shape, image):
    if image is None or shape.uv is None:
        return None
    uv = np.nan_to_num(shape.uv[shape.triangles])
    return _sample(image, np.einsum('sk,tkc->tsc', _SAMPLES, uv))


def submit(archives, model, shape, state):
    out = Surface(shape)
    n = len(out.tris)
    out.opacity, out.glow = np.zeros(n), np.zeros(n, bool)
    s = shape.shader
    if not n or s is None or is_editor_marker(shape):
        out.why = 'not drawn'
        return out
    if hidden(shape, state):
        out.why = 'hidden'
        return out
    out.animated = s.get('controlled', False) or any(
        o.name == name for o in shape.ancestors() if o.parent is not None
        for name, ctl in model.animated if 'Vis' in ctl or 'ShaderProperty' in ctl)

    flags = s['flags']
    material = None
    if s['name'].lower().endswith(('.bgsm', '.bgem')):
        material = gd.read_material(archives, s['name'])
    effect = material['effect'] if material else s['kind'] == 'BSEffectShaderProperty'
    if s['kind'] not in ('BSLightingShaderProperty', 'BSEffectShaderProperty'):
        out.why = s['kind']
        return out

    blend = bool(shape.alpha_flags & 1)
    dst_one = blend and (shape.alpha_flags >> 5) & 15 == 0
    test, ref = bool(shape.alpha_flags & 0x200), shape.alpha_ref
    alpha = 1.0
    if material:
        blend, test, ref = material['blend'], material['test'], material['ref']
        dst_one = blend and material['dst'] == 0
        alpha = material['alpha']
    refraction = material['refraction'] if material else bool(flags & 1 << 15)
    if refraction:
        out.why = 'refraction'
        return out

    glow_color, glow_path = False, ''
    if effect:
        src = material or s
        texture = src.get('texture') or ''
        color = np.clip(np.asarray(src.get('color', (0, 0, 0)))[:3], 0, None)
        scale = max(src.get('scale', 0.0), 0.0)
        if material and 'falloff' in material:
            falloff, soft = material['falloff'], material['soft']
            palette = material['palette'] or material['palette_alpha']
            influence = material['influence']
        else:
            falloff, soft = bool(flags & 1 << 6), bool(flags & 1 << 30)
            palette = bool(flags & 0x30)
            influence = s.get('lighting', 255) / 255.0
        ctl = 'BSEffectShaderPropertyFloatController'
        scale = max(state.get((shape.name, ctl, 0), scale), 0.0)  # emissive multiple
        fake = fake_light_reason(shape.name, texture, falloff, soft)
        if fake:
            out.why = fake
            return out
        if shape.skinned:
            out.why = 'skinned effect'
            return out
        strength = float(color.max()) * scale
        out.emitter = (not (falloff or soft or palette) and strength >= MIN_STRENGTH and
                       not _has(texture, EMITTER_SKIP) and
                       not _has(shape.name, ('window', 'beam')))
        textured = '.dds' in texture.lower() and 'colorwhite' not in texture.lower()
        if out.emitter:
            # An emitter is a solid surface. A blended texture becomes a cutout.
            test, ref = textured and (blend or test), 127 if blend else ref
            blend = dst_one = False
            glow_color = True
            out.why = 'effect emitter %.2f' % strength
        else:
            if len(src.get('color', ())) == 4:
                alpha = src['color'][3]
            alpha *= state.get((shape.name, ctl, 5), 1.0)
            self_lit = influence < 0.5 and scale > 1.0
            glow_color = (dst_one or self_lit) and strength > 0
            out.why = 'visual effect %.2f' % strength
        if not textured:
            texture = ''
            test = test and not out.emitter
    else:
        if material:
            texture = material.get('texture', '')
            emit = material.get('emit', False)
            color, scale = np.asarray(material.get('color', (0, 0, 0))), material.get('scale', 0)
            if material.get('glow') and (material.get('glowmap') or s.get('type') == 2):
                glow_path = material['glow']
        else:
            textures = s.get('textures', [])
            texture = textures[0] if textures else ''
            emit = bool(flags & 1 << 22)
            color, scale = np.asarray(s.get('color', (0, 0, 0))), s.get('scale', 0)
            if s.get('type') == 2 and len(textures) > 2:
                glow_path = textures[2]
            alpha = s.get('alpha', 1.0)
        scale = state.get((shape.name, 'BSLightingShaderPropertyFloatController', 11), scale)
        strength = float(color.max()) * scale
        if glow_path and _has(glow_path, ('_n.dds', 'defaulttexture', 'flatflat')):
            glow_path = ''
        glow_color = emit and strength >= 0.15
        out.why = 'emissive %.2f' % strength if glow_color else 'lit'

    image = archives.alpha(gd.normalize(texture, 'textures/')) if texture and (blend or test) else None
    values = _triangle_values(shape, image)
    if dst_one:
        out.mode = 'additive'
    elif test:
        out.mode = 'cutout'
        out.opacity[:] = 1.0 if values is None else (values * 255 > ref).mean(1)
    elif blend:
        out.mode = 'blend'
        out.opacity[:] = np.clip(alpha, 0, 1) * (1.0 if values is None else values.mean(1))
    else:
        out.mode = 'opaque'
        out.opacity[:] = 1.0

    if glow_color:
        out.emits = True
        out.glow[:] = True
        if glow_path:
            lum = _triangle_values(shape, archives.luminance(gd.normalize(glow_path, 'textures/')))
            if lum is not None:
                mean = lum.mean(1)
                out.glow = mean >= max(GLOW_MAP_CUT * float(mean.max()), 0.08)
    return out


def surfaces(archives, model):
    state = on_state(model)
    return [submit(archives, model, o, state) for o in model.shapes()]


# ---- rays and distances ----

class Scene:
    def __init__(self, surfs):
        tris, opacity, glow, owner = [], [], [], []
        for i, s in enumerate(surfs):
            if s.mode == 'skip' or not len(s.tris):
                continue
            tris.append(s.tris)
            opacity.append(s.opacity)
            glow.append(s.glow)
            owner.append(np.full(len(s.tris), i))
        self.surfs = surfs
        self.tris = np.concatenate(tris) if tris else np.zeros((0, 3, 3))
        self.opacity = np.concatenate(opacity) if tris else np.zeros(0)
        self.glow = np.concatenate(glow) if tris else np.zeros(0, bool)
        self.owner = np.concatenate(owner) if tris else np.zeros(0, int)
        block = self.opacity > 0.02
        solid = self.tris[block]
        self.alpha = self.opacity[block]
        self.tree = []
        order = self._split(solid, np.arange(len(solid)), 0)[1] if len(solid) else []
        self.a = solid[order, 0].reshape(-1, 3)
        self.e1 = solid[order, 1].reshape(-1, 3) - self.a
        self.e2 = solid[order, 2].reshape(-1, 3) - self.a
        self.alpha = self.alpha[order] if len(solid) else self.alpha

    def _split(self, solid, index, start):
        """A bounding volume tree over the blockers, as (lo, hi, children or a range)."""
        at = len(self.tree)
        self.tree.append(None)
        part = solid[index]
        lo, hi = part.min((0, 1)) - 1e-4, part.max((0, 1)) + 1e-4
        if len(index) <= LEAF:
            self.tree[at] = (lo, hi, None, (start, start + len(index)))
            return at, index
        mid = part.mean(1)
        order = np.argsort(mid[:, int(np.ptp(mid, 0).argmax())], kind='stable')
        half = len(index) // 2
        left, li = self._split(solid, index[order[:half]], start)
        right, ri = self._split(solid, index[order[half:]], start + half)
        self.tree[at] = (lo, hi, (left, right), None)
        return at, np.concatenate([li, ri])

    def transmission(self, origins, dirs, length=np.inf):
        through = np.ones(len(origins))
        if not self.tree:
            return through
        inv = 1.0 / np.where(np.abs(dirs) < 1e-12, 1e-12, dirs)
        todo = [(0, np.arange(len(origins)))]
        while todo:
            at, rays = todo.pop()
            lo, hi, children, span = self.tree[at]
            t0 = (lo - origins[rays]) * inv[rays]
            t1 = (hi - origins[rays]) * inv[rays]
            near = np.minimum(t0, t1).max(1)
            far = np.maximum(t0, t1).min(1)
            rays = rays[(far >= near) & (far > 1e-3) & (near < length) & (through[rays] > 1e-4)]
            if not len(rays):
                continue
            if children:
                todo += [(children[0], rays), (children[1], rays)]
                continue
            i, j = span
            o, d = origins[rays], dirs[rays]
            ox, oy, oz = (o[:, k, None] for k in range(3))
            dx, dy, dz = (d[:, k, None] for k in range(3))
            ax, ay, az = self.a[i:j].T
            ux, uy, uz = self.e1[i:j].T
            vx, vy, vz = self.e2[i:j].T
            px, py, pz = dy * vz - dz * vy, dz * vx - dx * vz, dx * vy - dy * vx
            det = ux * px + uy * py + uz * pz
            ok = np.abs(det) > 1e-9
            f = 1.0 / np.where(ok, det, 1.0)
            sx, sy, sz = ox - ax, oy - ay, oz - az
            u = (sx * px + sy * py + sz * pz) * f
            ok &= (u >= -1e-6) & (u <= 1 + 1e-6)
            qx, qy, qz = sy * uz - sz * uy, sz * ux - sx * uz, sx * uy - sy * ux
            v = (dx * qx + dy * qy + dz * qz) * f
            t = (vx * qx + vy * qy + vz * qz) * f
            ok &= (v >= -1e-6) & (u + v <= 1 + 1e-6) & (t > 1e-3) & (t < length)
            ray, tri = np.nonzero(ok)
            np.multiply.at(through, rays[ray], 1.0 - self.alpha[i + tri])
        return through


def closest_points(p, tris):
    """The closest point on each triangle to p."""
    a, b, c = tris[:, 0], tris[:, 1], tris[:, 2]

    def segment(x, y):
        d = y - x
        t = np.clip(((p - x) * d).sum(1) / np.maximum((d * d).sum(1), 1e-20), 0, 1)
        return x + d * t[:, None]

    cand = np.stack([segment(a, b), segment(b, c), segment(c, a)], 1)
    k = ((cand - p) ** 2).sum(2).argmin(1)
    best = cand[np.arange(len(tris)), k]
    n = np.cross(b - a, c - a)
    nn = (n * n).sum(1)
    ok = nn > 1e-16
    q = p - n * (((p - a) * n).sum(1) / np.where(ok, nn, 1.0))[:, None]
    for x, y in ((a, b), (b, c), (c, a)):
        ok &= (np.cross(y - x, q - x) * n).sum(1) >= 0
    best[ok] = q[ok]
    return best


def distances(p, tris):
    if not len(tris):
        return np.zeros(0)
    return np.linalg.norm(closest_points(np.asarray(p, float), tris) - p, axis=1)


def sphere_dirs(n):
    i = np.arange(n) + 0.5
    z = 1 - 2 * i / n
    phi = i * np.pi * (3 - np.sqrt(5))
    r = np.sqrt(1 - z * z)
    return np.stack([r * np.cos(phi), r * np.sin(phi), z], 1)


def basis(axis):
    z = np.asarray(axis, float)
    z = z / np.linalg.norm(z)
    ref = np.array([1.0, 0, 0]) if abs(z[0]) < 0.9 else np.array([0, 1.0, 0])
    x = ref - z * (ref @ z)
    x /= np.linalg.norm(x)
    return x, np.cross(z, x), z
