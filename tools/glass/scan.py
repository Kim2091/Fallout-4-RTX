"""Scans every official NIF. Writes shapes.pkl: rows for loose-model shapes, per-material counts for precombined."""
from common import *
import mats, pickle, collections, concurrent.futures, struct, re, time
import numpy as np

class M(gd.Model):
    def _shape(self, o, c):
        p0 = c.p
        super()._shape(o, c)
        o.vc = None
        try:
            desc, = struct.unpack_from('<Q', self.d, p0 + 28)
            ntri, nv, size = struct.unpack_from('<IHI', self.d, p0 + 36)
            stride = (desc & 0xF) * 4
            attrs = desc >> 44
            o.vattrs = attrs
            if size and nv and stride and attrs & 0x20:
                off = ((desc >> 24) & 0xF) * 4
                raw = np.frombuffer(self.d, np.uint8, nv * stride, p0 + 46).reshape(nv, stride)
                col = raw[:, off:off + 4].astype(float) / 255
                o.vc = (float(col[:, 3].min()), float(col[:, 3].mean()), float(col[:, 3].max()),
                        float(col[:, 0].mean()), float(col[:, 1].mean()), float(col[:, 2].mean()))
        except Exception:
            pass

_a = None
def _open():
    global _a
    _a = gd.Archives(DATA)

def _scan(paths):
    rows, pre, errs, nshapes = [], collections.Counter(), [], 0
    for path in paths:
        try:
            d = _a.read(path)
            m = M(d, path)
            is_pre = '/precombined/' in path
            for o in m.shapes():
                nshapes += 1
                s = o.shader or {}
                if is_pre:
                    pre[(s.get('name', '').lower(), s.get('kind', ''), o.alpha_flags & 1, o.type)] += 1
                    continue
                size = None
                if len(o.points):
                    size = tuple(float(x) for x in (o.points.max(0) - o.points.min(0)))
                rows.append(dict(nif=path, shape=o.name, type=o.type, kind=s.get('kind', ''),
                                 mat=s.get('name', ''), flags=s.get('flags', 0),
                                 aflags=o.alpha_flags, aref=o.alpha_ref,
                                 tex=s.get('textures') or ([s['texture']] if s.get('texture') else []),
                                 color=s.get('color'), scale=s.get('scale'), salpha=s.get('alpha'),
                                 falloff=s.get('falloff'),
                                 ntri=o.num_triangles, radius=float(o.bound_radius), size=size,
                                 skinned=o.skinned, vc=getattr(o, 'vc', None),
                                 parents=[a.name for a in list(o.ancestors())[1:4]]))
        except Exception as e:
            errs.append((path, '%s: %s' % (type(e).__name__, e)))
    return rows, pre, errs, nshapes

if __name__ == '__main__':
    t = time.time()
    a = gd.Archives(DATA)
    paths = sorted(k for k in a.general if k.endswith('.nif'))
    chunks = [paths[i:i + 1000] for i in range(0, len(paths), 1000)]
    rows, pre, errs, n = [], collections.Counter(), [], 0
    with concurrent.futures.ProcessPoolExecutor(10, initializer=_open) as pool:
        for r, p, e, k in pool.map(_scan, chunks):
            rows += r; pre.update(p); errs += e; n += k
    pickle.dump(dict(rows=rows, pre=pre, errs=errs, nshapes=n, nifs=len(paths)), open(OUT + '/shapes.pkl', 'wb'))
    print('nifs', len(paths), 'shapes', n, 'rows', len(rows), 'pre keys', len(pre), 'errs', len(errs), 'sec', time.time() - t)
    for e in errs[:20]: print(e)
