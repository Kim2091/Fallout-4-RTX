from common import *
import pickle, collections, sys, rules, importlib
import os
C = pickle.load(open(OUT + ('/classified.pkl' if os.path.exists(OUT + '/classified.pkl') else '/candidates.pkl'), 'rb'))
G = collections.OrderedDict()
for c in C['rows']:
    r, e = c['r'], c['e']
    s = dict(e, shape=r['shape'], nif=r['nif'], skinned=r['skinned'], tex_alpha=c['us']['a'] if c['us'] else None,
             vc_alpha=r['vc'][1] if r['vc'] else None, facing=c['facing'], cut=c.get('cut', 0.0),
             tex_rgb=c['us']['rgb'] if c['us'] else (c['ts']['rgb'] if c['ts'] else None),
             vc_rgb=tuple(r['vc'][3:6]) if r['vc'] else None,
             # The plugin applies vertex colours with the Vertex_Colors flag, not with grayscale-to-palette.
             vc_apply=bool((r['flags'] >> 32) & 0x20) and not e['palette'])
    col = s['color'] or (1, 1, 1)
    if len(col) == 4: s['alpha'] = s['alpha'] * col[3]
    s['color'] = tuple(col[:3])
    c['s'] = s
    ok, why = rules.classify(s)
    c['ok'], c['why'], c['opacity'] = ok, why, s.get('opacity')
    key = e['mat'] or '<>' + e['tex'].replace('textures/', '') + '|%d/%d' % (e['src'], e['dst'])
    g = G.setdefault((key, ok, why.split(' (')[0]), dict(n=0, refs=0, shapes=collections.Counter(), ops=[], nifs=set(), c=c))
    g['n'] += 1; g['refs'] += c['refs']; g['shapes'][r['shape']] += 1; g['nifs'].add(r['nif'])
    if c['opacity'] is not None: g['ops'].append(c['opacity'])
pickle.dump(C, open(OUT + '/classified.pkl', 'wb'))
want = sys.argv[1] == 'yes'
for (key, ok, why), g in sorted(G.items(), key=lambda kv: -kv[1]['refs']):
    if ok != want: continue
    e = g['c']['s']; col = e['color']
    op = ('O%.2f-%.2f' % (min(g['ops']), max(g['ops']))) if g['ops'] else ''
    print(g['refs'], g['n'], '%d/%d' % (e['src'], e['dst']), 'A%.2f f%.2f' % (e['alpha'], g['c']['facing']), op, '%.2f,%.2f,%.2fx%.2f' % (*col, e['scale'] or 0),
          '|', key.replace('materials/', '')[:60], '|', why, '|', '; '.join(k for k, _ in g['shapes'].most_common(2))[:40], '|', sorted(g['nifs'])[0].split('/')[-1][:28])
