"""Final evaluation. Writes glass_shapes.tsv, glass_materials.tsv, counts.txt."""
from common import *
from model import *
import rules, pickle, collections, re, json
a = gd.Archives(DATA)
C = pickle.load(open(OUT + '/classified.pkl', 'rb'))
S = pickle.load(open(OUT + '/shapes.pkl', 'rb'))
P = pickle.load(open(OUT + '/placed.pkl', 'rb'))

# Hand labels, from reading every candidate group (yes.txt, no.txt, fxb.txt, ltb.txt).
# Flagged, but wrong as clean glass.
FP_KEYS = re.compile(r'mirvprojectile|synthchip|vltglass02mural')
# Glass the rules leave alone.
FN_KEYS = re.compile(r'newsstandglass|eatotronic01|jukebox01|portadiner02|memoryloungerglass01|cryopodfrost|'
                     r'cryopodwindow01|ballisticshieldglass|clothes/mobsters/glass[.]bgsm')
TINT_K_MAX = 0.7        # cap on the opacity used for the tint
NEUTRAL_K = 0.5         # share of the opacity a neutral pane absorbs
SAT_MIN = 0.25          # tint saturation above this is colored glass


def tint(c):
    s = c['s']
    rgb = np.array(c['us']['rgb'] if c['us'] else (c['ts']['rgb'] if c['ts'] else (1, 1, 1)))
    col = np.array(s['color'])
    return rgb * col if col.max() > 0 else rgb


rows = []
for c in C['rows']:
    s = c['s']
    ok, why = rules.classify(dict(s, cut=c.get('cut', 0.0)))
    c['ok'], c['why'] = ok, why
    o = rules.facing_opacity(s) if s['dst'] == 7 else 0.0
    t = tint(c)
    hue = t / t.max() if t.max() > 1e-4 else np.ones(3)
    sat = float(hue.max() - hue.min())
    colored = sat > SAT_MIN
    k = min(o, TINT_K_MAX)
    if colored:
        k = max(k, 0.35)
        T = 1.0 - k * (1.0 - hue)
    else:
        T = np.full(3, 1.0 - NEUTRAL_K * k)
    c.update(o=o, T=tuple(float(x) for x in T), colored=colored, sat=sat)
    rows.append(c)


def variant(c, level):
    s = dict(c['s'], cut=c.get('cut', 0.0))
    if level == 0:
        return (s['effect'] and s['blend'] and s['envmap'] and (s['src'], s['dst']) in ((6, 7), (6, 0)) and
                not (s['soft'] or s['decal'] or s['refraction'] or s['skinned']))
    if level == 1:
        if not variant(c, 0):
            return False
        names = ' '.join((s['mat'], s['tex'], s['shape'])).lower()
        return not rules.PATH_NEG.search(s['nif']) and not rules.NEG.search(names)
    if level == 2:
        s['tex_alpha'] = None
        s['cut'] = 0.0
        return rules.classify(s)[0]
    return rules.classify(s)[0]


def truth(c):
    key = (c['e']['mat'] or c['e']['tex']) + ' ' + c['r']['nif']
    if FN_KEYS.search(key):
        return True
    if c['ok']:
        return not FP_KEYS.search(key)
    return False


out = []
placed_nifs = {n for n, v in P['model_refs'].items() if v}
out.append('Universe: Fallout4.esm + 6 DLC masters, %d placed references, %d models placed at least once.'
           % (P['total_refs'], len(placed_nifs)))
out.append('Loose NIF shapes scanned: %d in %d models; precombined shapes: %d.'
           % (len(S['rows']), len({r['nif'] for r in S['rows']}), sum(S['pre'].values())))
out.append('Alpha-blended loose shapes: %d. Core candidates (effect shader + blend + env map): %d.'
           % (C['nblend'], len(rows)))
out.append('')
for lvl, name in ((0, 'flags only (b)'), (1, 'flags + names (a+b)'), (2, 'flags + names + material scalars'),
                  (3, 'full, with texture statistics (a+b+c)')):
    hit = [c for c in rows if variant(c, lvl)]
    fp = [c for c in hit if not truth(c)]
    pl = [c for c in hit if c['refs']]
    out.append('%-40s shapes %4d | in placed models: shapes %4d, models %4d, placed shape instances %6d | '
               'false positives: shapes %3d, placed instances %5d'
               % (name, len(hit), len(pl), len({c['r']['nif'] for c in pl}), sum(c['refs'] for c in hit), len(fp),
                  sum(c['refs'] for c in fp)))
hit = [c for c in rows if c['ok']]
fn_fx = [c for c in rows if truth(c) and not c['ok']]
out.append('')
out.append('False negatives among effect candidates (hand list): shapes %d, placed instances %d'
           % (len(fn_fx), sum(c['refs'] for c in fn_fx)))
why = collections.Counter()
whyrefs = collections.Counter()
for c in rows:
    if not c['ok']:
        w = c['why'].split(' (')[0].split(': ')[0]
        why[w] += 1
        whyrefs[w] += c['refs']
out.append('Rejections of core candidates by reason (shapes / placed instances):')
for w, n in why.most_common():
    out.append('  %-28s %4d / %6d' % (w, n, whyrefs[w]))
other = collections.Counter()
for r in S['rows']:
    e = effective(a, r)
    if not e['blend']:
        continue
    key = (e['mat'] or e['tex']) + ' ' + r['nif']
    if FN_KEYS.search(key) and not (e['effect'] and e['envmap']):
        other[e['mat'] or e['tex']] += P['model_refs'].get(r['nif'], 0)
out.append('Glass outside the core rule (no env-map flag, or lighting shader), placed instances: ' + json.dumps(other))

mat_ok = collections.defaultdict(lambda: [0, 0])
for c in rows:
    if c['e']['mat']:
        mat_ok[c['e']['mat']][0 if c['ok'] else 1] += 1
glass_mats = {m for m, (y, n) in mat_ok.items() if y > n}
pre_hit = collections.Counter()
pre_fx_blend = pre_nomat = 0
for (mat, kind, bl, typ), n in S['pre'].items():
    m = norm_mat(mat)
    if kind == 'BSEffectShaderProperty' and bl:
        pre_fx_blend += n
        if not m:
            pre_nomat += n
    if m in glass_mats:
        pre_hit[m] += n
out.append('')
out.append('Precombined shapes: %d blended effect shapes, %d of them with no material file; %d use a material the '
           'rules flag (%d materials).' % (pre_fx_blend, pre_nomat, sum(pre_hit.values()), len(pre_hit)))
for m, n in pre_hit.most_common(12):
    out.append('  %5d %s' % (n, m))
out.append('')

CLASSES = (('vehicle', r'vehicles/|car_glass|windshield|vertibird|fusionflea|minicar'),
           ('institute', r'institute|insglass'),
           ('bottle/jar/lab', r'bottle|jar|beaker|nukacola|ttube|chemistry|flask|vial|drinkingglass|beerglass|'
                              r'captainsblend|quartz|refresh'),
           ('pre-war house', r'prewarwindows|colorgrey35|res01'),
           ('greenhouse', r'greenh|grnhs'),
           ('display/case/machine', r'case|phonebooth|nukacolamachine|clock|parking|watch|protectronpod|cooler|'
                                    r'trafficlight'),
           ('building window', r'glasstile|hittech|window|capglass|vltglass|prywindows|glassclean|observatory|v111|'
                               r'overlook|diamond'))


def klass(c):
    t = ' '.join((c['e']['mat'], c['e']['tex'], c['r']['shape'], c['r']['nif'])).lower()
    for name, rx in CLASSES:
        if re.search(rx, t):
            return name
    return 'other'


cls = collections.Counter()
clsrefs = collections.Counter()
for c in hit:
    cls[klass(c)] += 1
    clsrefs[klass(c)] += c['refs']
out.append('Flagged shapes by class (shapes / placed instances):')
for k, n in cls.most_common():
    out.append('  %-22s %4d / %6d' % (k, n, clsrefs[k]))
out.append('Additive (pure reflection layer) %d shapes; alpha-blended %d; colored (tint saturation > %.2f) %d.'
           % (sum(1 for c in hit if c['s']['dst'] == 0), sum(1 for c in hit if c['s']['dst'] == 7), SAT_MIN,
              sum(1 for c in hit if c['colored'])))
ops = np.array([c['o'] for c in hit if c['s']['dst'] == 7])
out.append('Facing opacity of flagged alpha-blended shapes: p10 %.2f, median %.2f, p90 %.2f, max %.2f'
           % (*np.percentile(ops, [10, 50, 90]), ops.max()))
flags = collections.Counter()
for c in hit:
    e = c['e']
    flags['zwrite' if e['zwrite'] else 'no zwrite'] += 1
    flags['two-sided' if e['two_sided'] else 'one-sided'] += 1
    flags['alpha test' if e['test'] else 'no alpha test'] += 1
    flags['falloff' if e['falloff'] else 'no falloff'] += 1
    flags['palette alpha' if e['palette_alpha'] else 'texture alpha'] += 1
    flags['material file' if e['has_mat'] else 'NIF-embedded material'] += 1
    flags[c['r']['type']] += 1
out.append('Flags of flagged shapes: ' + ', '.join('%s %d' % kv for kv in sorted(flags.items())))
open(OUT + '/counts.txt', 'w').write('\n'.join(out) + '\n')
print('\n'.join(out))

with open(OUT + '/glass_shapes.tsv', 'w', encoding='utf8') as f:
    f.write('verdict\treason\ttruth\tplaced\tnif\tshape\tshape_type\tmaterial\tbase_texture\tblend\ttest\tref\t'
            'zwrite\ttwo_sided\tdecal\tenvmap\tfalloff\tsoft\tskinned\tpalette_alpha\tmat_alpha\tcolor\tscale\t'
            'facing_falloff\ttex_alpha_uv\ttex_alpha_whole\tcut\tfacing_opacity\tT_r\tT_g\tT_b\tcolored\ttris\t'
            'bases\n')
    for c in sorted(rows, key=lambda c: (-c['ok'], -c['refs'])):
        r, e, s = c['r'], c['e'], c['s']
        f.write('\t'.join(str(x) for x in (
            'glass' if c['ok'] else 'no', c['why'], int(truth(c)), c['refs'], r['nif'], r['shape'], r['type'],
            e['mat'], e['tex'], '%d/%d' % (e['src'], e['dst']), int(e['test']), e['ref'], int(e['zwrite']),
            int(e['two_sided']), int(e['decal']), int(e['envmap']), int(e['falloff']), int(e['soft']),
            int(r['skinned']), int(e['palette_alpha']), '%.2f' % s['alpha'], '%.2f,%.2f,%.2f' % tuple(s['color']),
            '%.2f' % (e['scale'] or 0), '%.2f' % c['facing'], ('%.2f' % c['us']['a']) if c['us'] else '',
            ('%.2f' % c['ts']['a_mean']) if c['ts'] else '', '%.2f' % c.get('cut', 0), '%.2f' % c['o'],
            *('%.2f' % x for x in c['T']), int(c['colored']), r['ntri'],
            ';'.join(sorted({t for t, _ in c['bases']})))) + '\n')

M = collections.OrderedDict()
for c in sorted(rows, key=lambda c: -c['refs']):
    k = c['e']['mat'] or 'tex:' + c['e']['tex']
    m = M.setdefault(k, dict(y=0, n=0, refs=0, o=[], T=[], why=collections.Counter(), c=c))
    m['y' if c['ok'] else 'n'] += 1
    m['refs'] += c['refs']
    m['o'].append(c['o'])
    m['T'].append(c['T'])
    m['why'][c['why'].split(' (')[0]] += 1
with open(OUT + '/glass_materials.tsv', 'w', encoding='utf8') as f:
    f.write('material_or_texture\tglass_shapes\tother_shapes\tplaced\tprecombined\treasons\tblend\tmat_alpha\t'
            'falloff_facing\topacity_min\topacity_med\topacity_max\tT_r\tT_g\tT_b\tcolored\texample_nif\n')
    for k, m in sorted(M.items(), key=lambda kv: (-(kv[1]['y'] > 0), -kv[1]['refs'])):
        c = m['c']
        T = np.median(np.array(m['T']), 0)
        f.write('\t'.join(str(x) for x in (
            k, m['y'], m['n'], m['refs'], pre_hit.get(k, 0), '; '.join('%s x%d' % kv for kv in m['why'].most_common()),
            '%d/%d' % (c['e']['src'], c['e']['dst']), '%.2f' % c['s']['alpha'], '%.2f' % c['facing'],
            '%.2f' % min(m['o']), '%.2f' % float(np.median(m['o'])), '%.2f' % max(m['o']),
            *('%.2f' % x for x in T), int(c['colored']), c['r']['nif'])) + '\n')
pickle.dump(dict(rows=rows), open(OUT + '/final.pkl', 'wb'))
