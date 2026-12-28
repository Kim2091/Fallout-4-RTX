"""Cells that place the most flagged glass, per class. Writes spots.txt."""
from common import *
import pickle, collections, re
P = pickle.load(open(OUT + '/placed.pkl', 'rb'))
F = pickle.load(open(OUT + '/final.pkl', 'rb'))
cells, worlds = P['cells'], P['worlds']
WANT = (('pre-war house windows', r'res01playerhouse_window|prewarwindows|res01modern'),
        ('Diamond City glass', r'diamondglass|glasstile01off'),
        ('Institute glass', r'insglass02'),
        ('vehicle glass', r'car_glass01|carprewarsanctuary_glass'),
        ('greenhouse', r'greenhsglass|grnhs'),
        ('storefront / high-tech', r'hittechglassexterior01|interiors/hightech/glasstile01|interiors/building/glasstile01'),
        ('display cases', r'caseglass|displaycase|glassforclass|phonebooth'),
        ('bottles and jars', r'nukacolaglass|nukabottle|institutepanel02|beakers|bottleglass'),
        ('vault windows', r'vltglass'))
out = []
for name, rx in WANT:
    per = collections.Counter()
    nifs = set()
    for c in F['rows']:
        if not c['ok']:
            continue
        key = ' '.join((c['e']['mat'], c['e']['tex'], c['r']['nif']))
        if re.search(rx, key):
            nifs.add(c['r']['nif'])
    for nif in nifs:
        for cell, n in P['model_cells'].get(nif, {}).items():
            per[cell] += n
    out.append('%s (%d models)' % (name, len(nifs)))
    shown = 0
    for cell, n in per.most_common(60):
        ed = cells.get(cell, '')
        w = cells.get(worlds.get(cell, ''), '')
        if not ed:
            continue
        out.append('  %4d  coc %-34s %s %s' % (n, ed, cell, ('(world ' + w + ')') if w else '(interior)'))
        shown += 1
        if shown >= 8:
            break
    out.append('')
open(OUT + '/spots.txt', 'w').write('\n'.join(out) + '\n')
print('\n'.join(out))
