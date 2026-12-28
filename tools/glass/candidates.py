"""Per-shape data for every blended env-mapped effect shape (the core flag rule), with UV-footprint
texture statistics. Writes candidates.pkl."""
from common import *
from model import *
import scan
a = gd.Archives(DATA)
S = pickle.load(open(OUT + '/shapes.pkl', 'rb')); P = pickle.load(open(OUT + '/placed.pkl', 'rb'))

def facing(e):
    f = e['falloff_params']
    if not e['falloff'] or not f: return 1.0
    a0, a1, o0, o1 = f
    if abs(a0 - a1) < 1e-6: return o0
    t = min(1.0, max(0.0, (1.0 - a1) / (a0 - a1)))
    return o1 + (o0 - o1) * t

def uv_stats(img, uv, tris, pts, scale):
    if img is None or uv is None or not len(tris): return None
    h, w = img.shape[:2]
    c = uv[tris].mean(1) * np.array(scale)
    p = pts[tris]
    area = np.linalg.norm(np.cross(p[:, 1] - p[:, 0], p[:, 2] - p[:, 0]), axis=1) + 1e-9
    samples = np.concatenate([c, (uv[tris] * np.array(scale)).reshape(-1, 2)])
    wts = np.concatenate([area, np.repeat(area / 3, 3)])
    x = (np.floor(samples[:, 0] % 1.0 * w)).astype(int) % w
    y = (np.floor(samples[:, 1] % 1.0 * h)).astype(int) % h
    px = img[y, x]
    wts = wts / wts.sum()
    al = px[:, 3]
    order = np.argsort(al); cw = np.cumsum(wts[order])
    q = lambda f: float(al[order][min(len(al) - 1, np.searchsorted(cw, f))])
    return dict(a=float((al * wts).sum()), a10=q(0.1), a90=q(0.9), rgb=tuple(float(v) for v in (px[:, :3] * wts[:, None]).sum(0)),
                a_lo=float(wts[al < 0.1].sum()), a_hi=float(wts[al > 0.9].sum()))

by_nif = collections.defaultdict(list)
core = []
nblend = 0
for r in S['rows']:
    e = effective(a, r)
    if e['blend']: nblend += 1
    if e['effect'] and e['blend'] and e['envmap']:
        by_nif[r['nif']].append((r, e))
out = []
for nif, lst in by_nif.items():
    m = scan.M(a.read(nif), nif)
    shapes = {}
    for o in m.shapes(): shapes.setdefault(o.name, []).append(o)
    seen = collections.Counter()
    for r, e in lst:
        cand = [o for o in shapes.get(r['shape'], []) if (o.shader or {}).get('name', '') == r['mat']]
        o = cand[min(seen[(r['shape'], r['mat'])], len(cand) - 1)] if cand else None
        seen[(r['shape'], r['mat'])] += 1
        img = a.image(e['tex']) if e['tex'] else None
        us = uv_stats(img, o.uv, o.triangles, o.points, e['uvscale']) if o is not None else None
        ts = tex_stats(a, e['tex'])
        ext = sorted(r['size']) if r['size'] else None
        out.append(dict(r=r, e=e, us=us, ts=ts, facing=facing(e), refs=P['model_refs'].get(nif, 0),
                        bases=P['model_bases'].get(nif, []), ext=ext))
pickle.dump(dict(rows=out, nblend=nblend), open(OUT + '/candidates.pkl', 'wb'))
print('blended loose shapes', nblend, 'core candidates', len(out), 'nifs', len(by_nif))
