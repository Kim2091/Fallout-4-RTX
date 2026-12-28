"""Full BGSM/BGEM reader (versions 1-2 in full; later versions base block only)."""
from common import *
from functools import lru_cache

@lru_cache(maxsize=None)
def read(archives, name):
    key = gd.normalize(name, 'materials/')
    d = archives.read(key)
    if d is None or d[:4] not in (b'BGSM', b'BGEM'):
        return None
    c = gd.Cursor(d, 4)
    ver = c.get('I')
    m = {'path': key, 'effect': d[:4] == b'BGEM', 'version': ver}
    m['tile'] = c.get('I')
    m['uv'] = c.get('4f')
    m['alpha'] = c.get('f')
    blend, m['src'], m['dst'] = c.get('BII')
    m['blend'] = bool(blend)
    m['ref'], test = c.get('BB')
    m['test'] = bool(test)
    zw, zt, ssr, wssr = c.get('4B')
    m['zwrite'], m['ztest'], m['ssr'] = bool(zw), bool(zt), bool(ssr)
    decal, two, nofade, nonocc = c.get('4B')
    m['decal'], m['two_sided'], m['non_occluder'] = bool(decal), bool(two), bool(nonocc)
    refr, rfall, m['refraction_power'] = c.get('BBf')
    m['refraction'] = bool(refr)
    if ver < 10:
        env, m['env_mask_scale'] = c.get('Bf')
        m['envmap'] = bool(env)
    else:
        c.p += 1
        m['envmap'] = None
    m['palette'] = bool(c.get('B'))
    if ver >= 6:
        c.p += 1
    if ver > 2:
        m['partial'] = True
        m['textures'] = [c.text()]
        m['texture'] = m['textures'][0]
        return m
    if m['effect']:
        t = [c.text() for _ in range(5)]
        m['textures'] = t
        m['texture'], m['grayscale'], m['env_tex'], m['normal'], m['env_mask'] = t
        blood, lit, falloff, fcol, pal_a, soft = c.get('6B')
        m.update(effect_lighting=bool(lit), falloff=bool(falloff), falloff_color=bool(fcol),
                 palette_alpha=bool(pal_a), soft=bool(soft))
        m['color'] = c.get('3f')
        m['scale'] = c.get('f')
        m['falloff_params'] = c.get('4f')
        m['influence'] = c.get('f')
        m['env_min_lod'] = c.get('B')
        m['soft_depth'] = c.get('f')
        return m
    t = [c.text() for _ in range(9)]
    m['textures'] = t
    m['texture'], m['normal'], m['spec'], m['grayscale'], m['env_tex'], m['glow'] = t[:6]
    c.p += 1 + 1 + 4 + 4
    c.p += 1 + 4
    spec = c.get('B')
    m['spec_color'] = c.get('3f')
    m['spec_mult'] = c.get('f')
    m['smoothness'], m['fresnel'] = c.get('2f')
    c.p += 24
    m['root'] = c.text()
    c.p += 1
    emit = c.get('B')
    m['emit'] = bool(emit)
    m['color'] = c.get('3f') if emit else (0.0, 0.0, 0.0)
    m['scale'] = c.get('f')
    c.p += 8
    m['glowmap'] = bool(c.get('B'))
    win, eye = c.get('2B')
    m['env_window'], m['env_eye'] = bool(win), bool(eye)
    return m
