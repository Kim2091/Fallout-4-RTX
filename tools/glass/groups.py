"""Every blended (or glass-named) material group, with state, texture statistics and counts. Writes groups.pkl and groups.tsv."""
from common import *
from model import *
a = gd.Archives(DATA)
S = pickle.load(open(OUT + '/shapes.pkl', 'rb')); P = pickle.load(open(OUT + '/placed.pkl', 'rb'))
KW = re.compile(r'glass|window|windshield|lens|bottle|jar|visor|screen|canopy|dome|aquarium|crystal|bulb|tube|vial|flask|syringe|cup|goggle')
G = {}
def group(e, r):
    if e['mat']: return e['mat']
    return '<nif>|%s|%s|%d|%d|%d' % ('fx' if e['effect'] else 'lit', e['tex'], e['blend'], e['src'], e['dst'])
nshapes = collections.Counter()
for r in S['rows']:
    e = effective(a, r)
    text = ' '.join((r['nif'], r['shape'], e['mat'], e['tex'])).lower()
    kw = bool(KW.search(text))
    if not (e['blend'] or kw): continue
    k = group(e, r)
    g = G.get(k)
    if g is None:
        g = G[k] = dict(e, key=k, nifs=set(), shapes=collections.Counter(), n=0, placed=0, pre=0, tris=0,
                        vc_min=[], types=collections.Counter(), skinned=0, kw=kw, sizes=[], cells=collections.Counter(), bases=collections.Counter())
    refs = P['model_refs'].get(r['nif'], 0)
    g['n'] += 1; g['shapes'][r['shape']] += 1; g['placed'] += refs; g['tris'] += r['ntri']
    g['types'][r['type']] += 1; g['skinned'] += r['skinned']
    if r['nif'] not in g['nifs']:
        g['nifs'].add(r['nif'])
        for c, n in P['model_cells'].get(r['nif'], {}).items(): g['cells'][c] += n
        for t, ed in P['model_bases'].get(r['nif'], []): g['bases'][t] += 1
    if r['vc']: g['vc_min'].append(r['vc'][1])
    if r['size']: g['sizes'].append(sorted(r['size']))
for (mat, kind, bl, typ), n in S['pre'].items():
    e = effective(a, dict(mat=mat, kind=kind, aflags=bl, flags=0))
    if e['mat'] in G: G[e['mat']]['pre'] += n
for g in G.values():
    g['ts'] = tex_stats(a, g['tex']); g['gs'] = tex_stats(a, g['gray']) if g['gray'] else None
    g['nifs'] = sorted(g['nifs'])
pickle.dump(G, open(OUT + '/groups.pkl', 'wb'))
print(len(G), 'groups;', sum(1 for g in G.values() if g['blend']), 'blended;', sum(g['n'] for g in G.values() if g['blend']), 'blended shapes')
print('all loose shapes', len(S['rows']))
