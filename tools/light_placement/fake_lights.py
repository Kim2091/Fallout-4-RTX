"""Finds geometry that fakes light: glow cards, light cones, halos, flares, mist cards and light decals.

classify() names the kind of one shape from its names, texture and shader flags. It is wider than the
plugin's runtime rule (Effects::FakeLightMeshReason, mirrored in geometry.fake_light_reason), so each
result also says whether the plugin already leaves the shape out of the path tracer.

survey() reads every model in the official archives and counts how often each fake shape is placed.
"""

import collections
import concurrent.futures
import os
import re

import numpy as np

import game_data as gd
import geometry

# Kinds. `light` says whether the kind stands for light a lamp gives.
KINDS = {
    'light_cone': {'light': True, 'about': 'beam or cone card out of a lamp'},
    'sun_shaft': {'light': True, 'about': 'god-ray, window shaft or window glow'},
    'halo_flare': {'light': True, 'about': 'halo or lens flare billboard'},
    'glow_card': {'light': True, 'about': 'glow sprite or soft card around a bulb'},
    'glow_decal': {'light': True, 'about': 'glow sprite flagged as a decal on a fixture'},
    'fill_card': {'light': False, 'about': 'glow fill or haze card, no lamp'},
    'mist_fog': {'light': False, 'about': 'mist or fog card'},
    'falloff_card': {'light': False, 'about': 'card with falloff and soft flags, no light name'},
}

SHAFT_NAMES = ('godray', 'lightray', 'sunray', 'lightshaft', 'sunshaft', 'volumetric', 'windowbright',
               'windowlight')
CONE_SHAPES = ('lightcone', 'spotcone', 'beamcone', 'lightbeam', 'beam', 'cone')
CONE_TEXTURES = ('lightcone', 'spotcone', 'beamcone', 'lightbeam')
HALO_NAMES = ('flare', 'halo', 'corona', 'lensglow')
GLOW_SPRITES = ('glowsoft', 'glowspot', 'glowcard', 'glowsprite', 'glowwhite', 'glowpart')
FILL_NAMES = ('glowfill',)
# A shape whose name says it is a lit surface, never a card.
SURFACE_NAMES = ('bulb', 'tube', 'lens', 'glass', 'screen', 'monitor', 'sign', 'neon')
# A lamp's own lens or bulb surface: the plugin keeps it as an emitter (docs/LIGHTS.md).
SURFACE_TEXTURES = ('colorwhiteutility', 'colorwhite')
# Effects that are not light: fire, smoke, water and steam cards. A fire's light is a LIGH of its own.
NOT_LIGHT = re.compile(r'fire|flame|smoke|ember|spark|steam|vapor|water|foam|spray|splash|ash(?!tray)|'
                       r'blood|dust(?!y)|rocket|exhaust|shock|electric|plasma|laser|tritium|sight|drip', re.I)
MIST = re.compile(r'(?<!che)mist|(?<![a-z])fog(?!ged)', re.I)
GLOW = re.compile(r'glow(?!ing)', re.I)

FLAG_DECAL = (1 << 26) | (1 << 27)


def _has(text, words):
    t = (text or '').lower()
    return any(w in t for w in words)


def _window_beam(text):
    t = (text or '').lower()
    return 'window' in t and ('beam' in t or 'ray' in t or 'shaft' in t or 'glow' in t)


LAMP = re.compile(r'light|lamp|lantern|bulb|sconce|chandelier|candle|torch|klaxon|beacon|flood|fixture|neon|'
                  r'spot|emergency|fluorescent', re.I)
# A generic beam model: placed under lamps and under windows alike.
GENERIC_BEAM = re.compile(r'lightbeam|beam', re.I)
NOT_LAMP = re.compile(r'steam|drip|spark|fire|vent|generator|monkey|toy|fill|cloud|mist|fog|water|pump|'
                      r'workstation|workbench', re.I)


def names_lamp(model, edid=''):
    """True when a model's or base's name says which lamp it belongs to, beyond a generic light beam."""
    name = GENERIC_BEAM.sub('', os.path.basename(model or '') + ' ' + (edid or ''))
    return bool(LAMP.search(name)) and not NOT_LAMP.search(name)


def is_lamp(model, edid=''):
    """True when a model or its base is a light fixture or a lamp's beam, not an effect prop."""
    name = os.path.basename(model or '') + ' ' + (edid or '')
    return bool(LAMP.search(name)) and not NOT_LAMP.search(name)


def classify(shape, texture, effect, falloff=False, soft=False, decal=False, additive=False):
    """The fake-light kind of one shape, or None.

    shape and texture are names; effect is True for BSEffectShaderProperty geometry, False for lighting
    shader geometry. A lighting-shader shape is never a card: it is a lit or emissive surface.
    """
    if not effect:
        return None
    if geometry._has(shape, geometry.WEAPON_NAMES) or geometry._has(texture, geometry.WEAPON_NAMES):
        return None
    shape, texture = shape or '', texture or ''
    both = shape + ' ' + texture
    if _has(texture, SURFACE_TEXTURES) and not (falloff or soft):
        return None
    if NOT_LIGHT.search(shape) or NOT_LIGHT.search(texture):
        return None
    if MIST.search(shape):
        return 'mist_fog'
    if _has(both, FILL_NAMES):
        return 'fill_card'
    if _has(both, SHAFT_NAMES) or _window_beam(both):
        return 'sun_shaft'
    if _has(shape, CONE_SHAPES) or _has(texture, CONE_TEXTURES):
        return 'light_cone'
    if _has(both, HALO_NAMES):
        return 'halo_flare'
    if _has(texture, GLOW_SPRITES) or ((falloff or soft) and GLOW.search(both) and
                                       not _has(shape, SURFACE_NAMES)):
        return 'glow_decal' if decal else 'glow_card'
    if MIST.search(texture):
        return 'mist_fog'
    if falloff and soft:
        return 'falloff_card'
    return None


def plugin_hides(shape, texture, effect, falloff, soft):
    """True when the plugin's default settings already leave the shape out ([Effects] SkipFakeLightMeshes)."""
    return effect and geometry.fake_light_reason(shape, texture, falloff, soft) is not None


def shader_facts(archives, s, alpha_flags=0):
    """Texture, effect, falloff, soft, decal and additive of a shape's shader, as the plugin reads them."""
    if s is None or s['kind'] not in ('BSLightingShaderProperty', 'BSEffectShaderProperty'):
        return None
    flags = s.get('flags', 0)
    material = None
    if s['name'].lower().endswith(('.bgsm', '.bgem')):
        material = gd.read_material(archives, s['name']) if archives is not None else None
    effect = material['effect'] if material else s['kind'] == 'BSEffectShaderProperty'
    blend = bool(alpha_flags & 1)
    additive = blend and (alpha_flags >> 5) & 15 == 0
    if material:
        additive = material['blend'] and material['dst'] == 0
    decal = bool(flags & FLAG_DECAL) or bool(material and material.get('decal'))
    if effect:
        src = material or s
        texture = src.get('texture') or ''
        if material and 'falloff' in material:
            falloff, soft = material['falloff'], material['soft']
        else:
            falloff, soft = bool(flags & 1 << 6), bool(flags & 1 << 30)
        color = tuple(src.get('color', (1, 1, 1, 1)))[:3]
        scale = float(src.get('scale', 1.0))
    else:
        if material:
            texture = material.get('texture', '')
            color, scale = tuple(material.get('color', (0, 0, 0))), float(material.get('scale', 0))
        else:
            textures = s.get('textures', [])
            texture = textures[0] if textures else ''
            color, scale = tuple(s.get('color', (0, 0, 0))), float(s.get('scale', 0))
        falloff = soft = False
    return {'texture': gd.normalize(texture, 'textures/') if texture else '', 'effect': effect,
            'falloff': falloff, 'soft': soft, 'decal': decal, 'additive': additive,
            'material': s['name'], 'color': color, 'scale': scale}


def shape_geometry(points):
    """Center, size, main axis, and for a cone its apex, direction, length and half-angle."""
    pts = np.asarray(points, float)
    lo, hi = pts.min(0), pts.max(0)
    center = (lo + hi) / 2
    size = float(np.linalg.norm(hi - lo))
    out = {'lo': lo.tolist(), 'hi': hi.tolist(), 'center': center.tolist(), 'size': size}
    if len(pts) < 3:
        out.update(axis=[0.0, 0.0, -1.0], apex=center.tolist(), length=0.0, half_angle=45.0)
        return out
    mean = pts.mean(0)
    _, sv, vt = np.linalg.svd(pts - mean, full_matrices=False)
    axis = vt[0]
    t = (pts - mean) @ axis
    length = float(t.max() - t.min())
    radial = np.linalg.norm((pts - mean) - np.outer(t, axis), axis=1)
    band = max(length * 0.25, 1e-3)
    low_end, high_end = t <= t.min() + band, t >= t.max() - band
    r_low = float(radial[low_end].max()) if low_end.any() else 0.0
    r_high = float(radial[high_end].max()) if high_end.any() else 0.0
    # The apex is the narrow end; the beam runs from it to the wide end.
    if r_low > r_high:
        axis, t, r_low, r_high = -axis, -t, r_high, r_low
    apex = mean + axis * float(t.min()) + 0.0
    spread = max(r_high - r_low, 0.0)
    half = float(np.degrees(np.arctan2(spread, max(length, 1e-3))))
    out.update(axis=axis.tolist(), apex=apex.tolist(), length=length, half_angle=half,
               narrow=r_low, wide=r_high)
    return out


def shape_record(archives, model, o, index, moving=frozenset()):
    """One fake shape of a model as the survey and the generator use it, or None."""
    facts = shader_facts(archives, o.shader, o.alpha_flags)
    if facts is None or not len(o.triangles) or geometry.is_editor_marker(o):
        return None
    hidden = plugin_hides(o.name, facts['texture'], facts['effect'], facts['falloff'], facts['soft'])
    kind = classify(o.name, facts['texture'] or facts['material'], facts['effect'], facts['falloff'],
                    facts['soft'], facts['decal'], facts['additive'])
    if kind is None and not hidden:
        return None
    rec = {
        'model': model.path, 'shape': o.name, 'index': index, 'kind': kind or 'not_light',
        'texture': facts['texture'], 'material': gd.normalize(facts['material'], 'materials/')
        if facts['material'].lower().endswith(('.bgsm', '.bgem')) else '',
        'effect': facts['effect'], 'falloff': facts['falloff'], 'soft': facts['soft'],
        'decal': facts['decal'], 'additive': facts['additive'], 'hidden_by_plugin': hidden,
        'color': [float(c) for c in facts['color']], 'scale': facts['scale'],
        'triangles': int(len(o.triangles)),
        'animated': any(a.name in moving for a in o.ancestors()),
    }
    rec.update(shape_geometry(o.points[np.unique(o.triangles)]))
    return rec


def model_fakes(archives, path, data=None):
    """The fake shapes of one model, with what else the model holds."""
    d = data if data is not None else archives.read(path)
    if not d:
        return None
    m = gd.Model(d, path)
    moving = frozenset(m.moving())
    seen = collections.Counter()
    fakes, others = [], 0
    for o in m.shapes():
        index = seen[o.name]
        seen[o.name] += 1
        rec = shape_record(archives, m, o, index, moving)
        if rec:
            fakes.append(rec)
        elif len(o.triangles) and not geometry.is_editor_marker(o):
            others += 1
    if not fakes:
        return None
    lights = [(o.name, o.type, o.T.tolist()) for o in m.lights()]
    return {'model': path, 'fakes': fakes, 'other_shapes': others, 'nif_lights': lights}


# ---- survey ----

_archives = None
WORDS = (b'glow', b'beam', b'flare', b'halo', b'cone', b'shaft', b'ray', b'mist', b'fog', b'volumetric',
         b'bseffectshaderproperty', b'.bgem', b'light', b'corona', b'pool')


def _open(data_dir):
    global _archives
    _archives = gd.Archives(data_dir)


def _scan(paths):
    out = []
    for path in paths:
        try:
            d = _archives.read(path)
            if not d:
                continue
            low = d.lower()
            if not any(w in low for w in WORDS):
                continue
            row = model_fakes(_archives, path, d)
            if row:
                out.append(row)
        except Exception as e:  # reported, never dropped
            out.append({'model': path, 'error': '%s: %s' % (type(e).__name__, e)})
    return out


def scan_models(data_dir, archives, jobs=None):
    paths = sorted(k for k in archives.general if k.endswith('.nif') and not k.startswith('meshes/precombined/'))
    chunks = [paths[i:i + 800] for i in range(0, len(paths), 800)]
    jobs = jobs or max(1, min(12, (os.cpu_count() or 2) // 2))
    out = []
    with concurrent.futures.ProcessPoolExecutor(jobs, initializer=_open, initargs=(data_dir,)) as pool:
        for part in pool.map(_scan, chunks):
            out += part
    return len(paths), {r['model']: r for r in out}
