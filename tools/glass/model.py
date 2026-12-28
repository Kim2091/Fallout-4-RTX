"""Joins shapes with materials into effective render state, the way the game resolves it."""
from common import *
import pickle, collections, mats, re
import numpy as np

def norm_mat(name):
    if not name: return ''
    n = name.replace(chr(92), '/').lower()
    if not n.endswith(('.bgsm', '.bgem')): return ''
    i = n.rfind('materials/')
    return 'materials/' + (n[i + 10:] if i >= 0 else n.lstrip('/'))

def norm_tex(name):
    if not name: return ''
    n = name.replace(chr(92), '/').lower()
    i = n.rfind('textures/')
    return 'textures/' + (n[i + 9:] if i >= 0 else n.lstrip('/'))

def effective(a, r):
    """r: scan row (or a stub with mat/kind/aflags/flags)."""
    mp = norm_mat(r['mat'])
    m = mats.read(a, mp) if mp else None
    f1, f2 = r.get('flags', 0) & 0xFFFFFFFF, r.get('flags', 0) >> 32
    af = r.get('aflags', 0)
    e = dict(mat=mp, has_mat=m is not None)
    if m:
        e.update(effect=m['effect'], blend=m['blend'], src=m['src'], dst=m['dst'], test=m['test'],
                 ref=m['ref'], zwrite=m['zwrite'], decal=m['decal'], two_sided=m['two_sided'],
                 envmap=bool(m.get('envmap')), refraction=m['refraction'], alpha=m['alpha'],
                 falloff=bool(m.get('falloff')), falloff_params=m.get('falloff_params'),
                 color=m.get('color'), scale=m.get('scale'), tex=norm_tex(m.get('texture')),
                 palette=m['palette'], palette_alpha=bool(m.get('palette_alpha')),
                 gray=norm_tex(m.get('grayscale')), env_window=bool(m.get('env_window')),
                 env_eye=bool(m.get('env_eye')), emit=bool(m.get('emit')), glowmap=bool(m.get('glowmap')),
                 influence=m.get('influence'), effect_lighting=bool(m.get('effect_lighting')),
                 soft=bool(m.get('soft')), non_occluder=m['non_occluder'], uvscale=m['uv'][2:],
                 env_mask_scale=m.get('env_mask_scale'), smoothness=m.get('smoothness'),
                 spec_mult=m.get('spec_mult'))
    else:
        tex = r.get('tex') or []
        e.update(effect=r.get('kind') == 'BSEffectShaderProperty', blend=bool(af & 1),
                 src=(af >> 1) & 15, dst=(af >> 5) & 15, test=bool(af & 0x200), ref=r.get('aref', 0),
                 zwrite=bool(f2 & 1), decal=bool(f1 & (1 << 26)), two_sided=bool(f2 & 16),
                 envmap=bool(f1 & 0x80), refraction=bool(f1 & 0x8000), alpha=r.get('salpha') or 1.0,
                 falloff=bool(f1 & 0x40), falloff_params=r.get('falloff'), color=r.get('color'),
                 scale=r.get('scale'), tex=norm_tex(tex[0]) if tex and tex[0] else '',
                 palette=bool(f1 & 0x10), palette_alpha=bool(f1 & 0x20), gray='',
                 env_window=False, env_eye=bool(f1 & (1 << 17)), emit=False, glowmap=bool(f2 & 64),
                 influence=None, effect_lighting=bool(f2 & (1 << 30)), soft=bool(f1 & (1 << 30)),
                 non_occluder=False, uvscale=(1, 1), env_mask_scale=None, smoothness=None, spec_mult=None)
    return e

_stats = {}
def tex_stats(a, tex):
    if tex in _stats: return _stats[tex]
    img = a.image(tex) if tex else None
    if img is None:
        s = None
    else:
        al = img[:, :, 3].ravel(); rgb = img[:, :, :3].reshape(-1, 3)
        lum = rgb @ np.array([0.2126, 0.7152, 0.0722])
        s = dict(a_mean=float(al.mean()), a_p05=float(np.percentile(al, 5)), a_p50=float(np.percentile(al, 50)),
                 a_p95=float(np.percentile(al, 95)), a_lo=float((al < 0.1).mean()), a_hi=float((al > 0.9).mean()),
                 a_std=float(al.std()), rgb=tuple(float(x) for x in rgb.mean(0)), lum=float(lum.mean()),
                 lum_std=float(lum.std()), w=img.shape[1], h=img.shape[0])
    _stats[tex] = s
    return s
