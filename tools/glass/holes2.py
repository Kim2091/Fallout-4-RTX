"""Cut-out share (alpha below the alpha-test threshold over the UV footprint) for flagged shapes whose material tests alpha."""
from common import *
from model import *
import scan, pickle, collections
a = gd.Archives(DATA)
C = pickle.load(open(OUT + '/classified.pkl', 'rb'))
by = collections.defaultdict(list)
for c in C['rows']:
    if c['e']['test'] and not c['e']['palette_alpha'] and c['e']['tex']: by[c['r']['nif']].append(c)
for nif, cs in by.items():
    m = scan.M(a.read(nif), nif)
    sh = collections.defaultdict(list)
    for o in m.shapes(): sh[o.name].append(o)
    for c in cs:
        o = sh[c['r']['shape']][0]
        img = a.image(c['e']['tex'])
        if img is None or o.uv is None or not len(o.triangles): continue
        h, w = img.shape[:2]
        uv = (o.uv[o.triangles].mean(1)) * np.array(c['e']['uvscale'])
        p = o.points[o.triangles]
        area = np.linalg.norm(np.cross(p[:, 1] - p[:, 0], p[:, 2] - p[:, 0]), axis=1) + 1e-9
        al = img[(np.floor(uv[:, 1] % 1 * h)).astype(int) % h, (np.floor(uv[:, 0] % 1 * w)).astype(int) % w, 3]
        c['cut'] = float(area[al * min(c['e']['alpha'], 1.0) < c['e']['ref'] / 255.0].sum() / area.sum())
pickle.dump(C, open(OUT + '/classified.pkl', 'wb'))
G = collections.defaultdict(list)
for c in C['rows']:
    if 'cut' in c and c['ok']: G[c['e']['mat'] or '<>' + c['e']['tex']].append(c)
for k, cs in G.items():
    cut = np.array([c['cut'] for c in cs])
    print('%-70s ref %3d n %3d refs %4d cut min %.2f med %.2f max %.2f n(cut>0.1) %d' % (k[-70:], cs[0]['e']['ref'], len(cs), sum(c['refs'] for c in cs), cut.min(), np.median(cut), cut.max(), (cut > 0.1).sum()))
