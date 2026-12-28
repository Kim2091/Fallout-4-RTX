#!/usr/bin/env python3
"""Apply material tables (format 1) to the archive name lists, offline, the way the plugin does.

The format-1 reader and matcher live in table.py (mirrored by src/material_table.cpp). Run with python3 -I.
Table arguments are files or folders (a folder gives its *.txt files sorted by name, as the plugin reads
Data\\FO4Remix\\Materials\\); later files layer over earlier ones.

  match.py match  <tables..> --names names-textures.txt.gz [--data DIR] [--ramp on|off] [--no-fallback]
                  [--tsv out.tsv.gz] [--list RULE] [--unmatched REGEX]
  match.py gate   <tables..> --v2-table material-table-v2.txt --names N --future matches-future.tsv.gz
                  --today matches-today.tsv.gz [--out gate.txt]
  match.py report <tables..> --names N --data DIR --out DIR [--prev matches-future.tsv.gz] [--v2-table T]
  match.py sample --names N --data DIR --out sample-keys.tsv [--every 20] [--table 00-base.txt]
  match.py parity <tables..> --sample sample-keys.tsv --out expected.tsv [--no-fallback]
  match.py --v2   <material-table-v2.txt> <names> [--mode today|future] [--list RULE] [--unmatched REGEX]
                  [--tsv out.tsv.gz] [--patterns MIN]       (the test plugin's v2 table, unchanged output)

--data is the folder with materials.tsv.gz, materials-x.tsv.gz and specmaps.tsv.gz
(deploy/bsdf-plan/material-table/). With it each diffuse key gets the first BGSM (by path) that uses it:
mat, smoothness, spec level, flags and _s map statistics, so 'when' rules and the fallback classifier
run offline. Shape and mesh names are not in the archives' name tables (WP-T8), so keys are
"<texture>|" and shape/mesh rules cannot hit here.
"""
import collections, gzip, os, re, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import table as T  # noqa: E402

NONDIFFUSE = re.compile(r'_(n|s|g|e|r|l|m|em|sk|p|h|msn|bl|t|spec|normal|glow|mask)\.dds$')


# ============================================================================================ v2 (legacy)

def v2_parse_rule(line):
    """Parse one v2 rule line the way the test plugin's sscanf does; extra tokens: ramp=lo,hi."""
    if len(line) >= 1023:
        raise SystemExit('line longer than the plugin fgets buffer: ' + line[:60])
    p = line.split()
    if len(p) < 6:
        return None
    if len(p[0]) > 63 or len(p[5]) > 699 or (len(p) > 6 and len(p[6]) > 299):
        raise SystemExit('token longer than the plugin sscanf widths: ' + p[0])
    exc = p[6][1:].split('|') if len(p) > 6 and p[6].startswith('!') else []
    ramp = None
    for t in p[6:]:
        if t.startswith('ramp='):
            lo, hi = t[5:].split(',')
            ramp = (float(lo), float(hi))
    return dict(name=p[0], cw=float(p[1]), cr=float(p[2]), fw=float(p[3]), fr=float(p[4]),
                inc=[t for t in p[5].split('|') if t], exc=[t for t in exc if t], ramp=ramp)


def v2_load_rules(path, future=False):
    """future=False: today's test plugin ('#' lines skipped, ramp ignored).
    future=True: '#@ ' lines are rules too, ramp tokens honoured, today-fallbacks skipped."""
    rules = []
    prev_future_inc = None
    for line in open(path, encoding='utf-8'):
        fut = line.startswith('#@ ')
        if fut:
            if not future:
                continue
            line = line[3:]
            r = v2_parse_rule(line)
            if r is None or r['ramp'] is None or not r['ramp'][0] < r['ramp'][1]:
                raise SystemExit('"#@ " rule without a valid ramp=: ' + line[:60])
            r['name'] = '@' + r['name']
            rules.append(r)
            prev_future_inc = line.split()[5]
            continue
        if line[0] in '#\n\r':
            continue
        r = v2_parse_rule(line)
        if r:
            if not future:
                r['ramp'] = None
            elif prev_future_inc is not None and line.split()[5] == prev_future_inc:
                prev_future_inc = None
                continue
            prev_future_inc = None
            rules.append(r)
    return rules


def v2_classify(rules, key):
    for r in rules:
        if any(t in key for t in r['inc']) and not any(t in key for t in r['exc']):
            return r
    return None


def v2_main(a):
    table, names = a[0], a[1]
    opt = dict(zip(a[2::2], a[3::2]))
    future = opt.get('--mode', 'today') == 'future'
    rules = v2_load_rules(table, future)
    keys = [k + '|' for k in diffuse_keys(names)]
    hits = collections.defaultdict(list)
    for k in keys:
        r = v2_classify(rules, k)
        hits[r['name'] if r else '-'].append(k)
    print('mode %s: %d rules, %d diffuse texture keys' % ('future' if future else 'today', len(rules), len(keys)))
    for r in rules + [dict(name='-', cw=0, cr=0, fw=0, fr=0, ramp=None)]:
        h = hits.get(r['name'], [])
        ramp = r['ramp']
        print('%-16s coat %.2f/%.2f fuzz %.2f/%.2f %s %5d' % (r['name'], r['cw'], r['cr'], r['fw'], r['fr'],
              ('ramp %.2f-%.2f' % ramp) if ramp else '              ', len(h)))
    if '--list' in opt:
        for k in hits.get(opt['--list'], []):
            print('   ', k)
    if '--unmatched' in opt:
        rx = re.compile(opt['--unmatched'])
        for k in hits.get('-', []):
            if rx.search(k):
                print('   ', k)
    if '--patterns' in opt:
        thr = int(opt['--patterns'])
        print('\npatterns hitting >= %d texture names (raw, before first-match):' % thr)
        for r in rules:
            if r['cw'] == 0 and r['fw'] == 0:
                continue
            for t in r['inc']:
                h = [k for k in keys if t in k]
                dirs = set('\\'.join(k.split('\\')[1:3]) for k in h)
                if len(h) >= thr:
                    print('  %-14s %-28s %4d names in %3d folders' % (r['name'], t, len(h), len(dirs)))
    if '--tsv' in opt:
        with gzip.open(opt['--tsv'], 'wt', encoding='utf-8') as o:
            for name, ks in sorted(hits.items()):
                for k in ks:
                    o.write('%s\t%s\n' % (name, k.rstrip('|')))


def v2_values(r, ramp_on):
    """(coat w, coat r, fuzz w, fuzz r, ramp) of a v2 rule, rounded to float32 like the format-1 reader."""
    if r is None:
        return (0.0, 0.0, 0.0, 0.0, None)
    ramp = tuple(T.f32(x) for x in r['ramp']) if (ramp_on and r['ramp']) else None
    cw, cr = (T.f32(r['cw']), T.f32(r['cr'])) if (r['cw'] or r['cr']) else (0.0, 0.0)
    fw, fr = (T.f32(r['fw']), T.f32(r['fr'])) if (r['fw'] or r['fr']) else (0.0, 0.0)
    return (cw, cr, fw, fr, ramp if cw else None)


# ============================================================================================ data

def diffuse_keys(names_gz):
    """Distinct diffuse texture paths (textures\\...dds) in the name list, sorted."""
    return sorted(key_archives(names_gz))


def key_archives(names_gz):
    """diffuse texture path -> first archive that holds it."""
    out = {}
    with gzip.open(names_gz, 'rt', encoding='utf-8') as f:
        for line in f:
            a, n = line.rstrip('\n').split('\t')
            if n.endswith('.dds') and not NONDIFFUSE.search(n):
                out.setdefault(n, a)
    return out


def archive_group(a):
    a = a.lower()
    for pre, g in (('cc', 'cc'), ('dlcrobot', 'dlc-robot'), ('dlcworkshop01', 'dlc-ws01'), ('dlccoast', 'dlc-coast'),
                   ('dlcworkshop02', 'dlc-ws02'), ('dlcworkshop03', 'dlc-ws03'), ('dlcnukaworld', 'dlc-nukaworld'),
                   ('fallout4', 'base')):
        if a.startswith(pre):
            return g
    return 'other'


GROUPS = ('base', 'dlc-robot', 'dlc-ws01', 'dlc-coast', 'dlc-ws02', 'dlc-ws03', 'dlc-nukaworld', 'cc', 'other')


def folder(k):
    p = k.split('\\')
    return '\\'.join(p[1:3]) if len(p) > 3 else (p[1] if len(p) > 1 else k)


def _tsv(path):
    rows = [l.rstrip('\n').split('\t') for l in gzip.open(path, 'rt', encoding='utf-8')]
    return rows[1:]


def bgsm_fields(data):
    """diffuse 'textures\\...' -> dict(mat, smooth, speclevel, flags, gloss, smap) from the first BGSM (by path)."""
    mats = _tsv(os.path.join(data, 'materials.tsv.gz'))
    X = {x[0]: x for x in _tsv(os.path.join(data, 'materials-x.tsv.gz'))}
    S = {s[1]: s for s in _tsv(os.path.join(data, 'specmaps.tsv.gz'))}
    M = {}
    with gzip.open(os.path.join(data, 'materials-bgsm.tsv.gz'), 'rt', encoding='utf-8', errors='replace') as f:
        head = f.readline().rstrip('\n').split('\t')
        for line in f:
            row = dict(zip(head, line.rstrip('\n').split('\t')))
            M.setdefault(row['material'], row)
    out = {}
    for m in sorted(mats, key=lambda m: m[1]):
        if len(m) < 7 or not m[4]:
            continue
        d = 'textures\\' + m[4].lower()
        if d in out:
            continue
        if m[2] == 'BGEM':
            out[d] = dict(mat=m[1], smooth=1.0, speclevel=1.0, flags=['effect'], gloss=None, smap='')
            continue
        x = X.get(m[1])
        if m[2] != 'BGSM' or x is None:
            continue
        fl = []
        smap = 'textures\\' + m[6].lower() if m[6] else ''
        if x[10] == '1': fl.append('specflag')
        if smap.endswith('_s.dds'): fl.append('specmap')
        if x[9] == '1':
            fl.append('envmap')
            if '_dielectric' in x[16].lower():
                fl.append('dielectricenv')
            else:
                fl.append('metal')
        if x[6] == '1': fl.append('alphatest')
        if x[2] == '1': fl.append('alphablend')
        if x[7] == '1': fl.append('decal')
        if x[8] == '1': fl.append('twosided')
        root = M[m[1]]['rootmat'] if m[1] in M else ''
        st = S.get(smap)
        out[d] = dict(mat=m[1], smooth=float(x[15]),
                      speclevel=float(x[14]) * min(1.0, max(float(x[11]), float(x[12]), float(x[13]))),
                      flags=fl, gloss=(float(st[6]), float(st[7])) if st else None, smap=smap, root=root,
                      env='textures\\' + x[16].lower() if x[9] == '1' and x[16] else '')
    return out


def offline_field(fld, k):
    """A query field for a bare texture key (no shape, mesh or mat offline)."""
    return k + '|' if fld == 'any' else (k if fld == 'tex' else '')


def flags_value(names):
    v = 0
    for n in names:
        v |= T.FLAG_BIT[n]
    return v


def make_query(tex, f):
    if f is None:
        return T.Query(tex=tex)
    return T.Query(tex=tex, mat=f['mat'], smooth=f['smooth'], speclevel=f['speclevel'], flags=flags_value(f['flags']),
                   gloss=f['gloss'], root=f.get('root', ''), env=f.get('env', ''))


def opts(a, flags=()):
    """Split argv into positional args and --opt value pairs (flags take no value)."""
    pos, o, i = [], {}, 0
    while i < len(a):
        if a[i] in flags:
            o[a[i]] = True
            i += 1
        elif a[i].startswith('--'):
            o[a[i]] = a[i + 1]
            i += 2
        else:
            pos.append(a[i])
            i += 1
    return pos, o


def classify_all(t, keys, fields=None, use_fallback=False):
    fields = fields or {}
    return {k: t.classify(make_query(k, fields.get(k)), use_fallback) for k in keys}


def write_matches(path, res):
    """'rule<TAB>texture' like the v2 matches files; unmatched (and fallback) keys are '-'."""
    with gzip.open(path, 'wt', encoding='utf-8') as o:
        by = collections.defaultdict(list)
        for k, r in res.items():
            by[r.name if r.source in ('rule', 'material') else '-'].append(k)
        for name, ks in sorted(by.items()):
            for k in sorted(ks):
                o.write('%s\t%s\n' % (name, k))


def read_matches(path):
    out = {}
    for l in gzip.open(path, 'rt', encoding='utf-8'):
        r, k = l.rstrip('\n').split('\t')
        out[k] = r
    return out


# ============================================================================================ commands

def cmd_match(a):
    pos, o = opts(a, ('--no-fallback',))
    t = T.load_or_die(pos)
    ramp_on = o.get('--ramp', 'on') == 'on'
    keys = diffuse_keys(o['--names'])
    fields = bgsm_fields(o['--data']) if '--data' in o else {}
    res = classify_all(t, keys, fields, '--data' in o and '--no-fallback' not in o)
    hits = collections.defaultdict(list)
    for k in keys:
        hits[res[k].tag()].append(k)
    print('%d files, %d rules, %d classes, %d material overrides; %d diffuse keys; ramp %s'
          % (len(t.files), len(t.rules), len(t.classes), len(t.materials), len(keys), 'on' if ramp_on else 'off'))
    for r in t.rules:
        v = t.classes[r.cls].effective(ramp_on)
        print('%-18s %-22s coat %.2f/%.2f fuzz %.2f/%.2f %s %5d' % (r.name, r.cls, v[0], v[1], v[2], v[3],
              ('ramp %.2f-%.2f' % v[4]) if v[4] else '              ', len(hits.get('rule:' + r.name, []))))
    for tag in sorted(x for x in hits if not x.startswith('rule:')):
        print('%-41s %5d' % (tag, len(hits[tag])))
    if '--list' in o:
        for k in hits.get('rule:' + o['--list'], []):
            print('   ', k)
    if '--unmatched' in o:
        rx = re.compile(o['--unmatched'])
        for k in keys:
            if res[k].source != 'rule' and rx.search(k):
                print('   ', k)
    if '--tsv' in o:
        write_matches(o['--tsv'], res)


def gate(t, v2_table, keys, future_tsv, today_tsv):
    """Conversion gate. Returns (report lines, number of differences)."""
    out, ndiff = [], 0
    for mode, tsv in (('future', future_tsv), ('today', today_tsv)):
        ramp_on = mode == 'future'
        ref = read_matches(tsv)
        v2rules = {r['name']: r for r in v2_load_rules(v2_table, ramp_on)}
        # the v2 tsv must still be what the v2 table gives (else the reference is stale)
        stale = sum(1 for k in keys if ref.get(k) != ((v2_classify(list(v2rules.values()), k + '|') or {}).get('name', '-')))
        res = classify_all(t, keys)
        rule_diff, val_diff, explained = [], [], collections.Counter()
        for k in keys:
            old = ref[k]
            new = res[k].name if res[k].source == 'rule' else '-'
            ov = v2_values(v2rules.get(old), ramp_on)
            nv = res[k].values.effective(ramp_on) if res[k].source == 'rule' else (0.0, 0.0, 0.0, 0.0, None)
            if ov != nv:
                val_diff.append((k, old, new, ov, nv))
            if old.lstrip('@') != new:
                if not ramp_on and res[k].source == 'rule' and ov == nv and nv == (0.0, 0.0, 0.0, 0.0, None) and \
                        t.classes[res[k].cls].noramp == 'none' and (old == '-' or not any(v2_values(v2rules[old], False)[:4])):
                    explained['%s (v2 today: %s)' % (new, old)] += 1
                else:
                    rule_diff.append((k, old, new))
        n = len(rule_diff) + len(val_diff)
        ndiff += n + stale
        out.append('%s (ramp %s), %d keys against %s:' % (mode, 'on' if ramp_on else 'off', len(keys), os.path.basename(tsv)))
        out.append('  reference rows that no longer match the v2 table: %d' % stale)
        out.append('  value differences (coat w/r, fuzz w/r, ramp): %d' % len(val_diff))
        out.append('  rule differences (v2 name without "@" against the format-1 rule): %d' % len(rule_diff))
        if explained:
            out.append('  same values, different rule by design (ramp-only rule with coat.noramp = none; v2 skipped'
                       ' the "#@" line so the key fell through to a rule without values or to no rule): %d'
                       % sum(explained.values()))
            for x, c in sorted(explained.items()):
                out.append('    %-50s %5d' % (x, c))
        for d in (val_diff + rule_diff)[:40]:
            out.append('  DIFF ' + repr(d))
    return out, ndiff


def cmd_gate(a):
    pos, o = opts(a)
    t = T.load_or_die(pos)
    keys = diffuse_keys(o['--names'])
    lines, n = gate(t, o['--v2-table'], keys, o['--future'], o['--today'])
    lines.append('GATE %s: %d differences' % ('PASSED' if n == 0 else 'FAILED', n))
    text = '\n'.join(lines) + '\n'
    sys.stdout.write(text)
    if '--out' in o:
        open(o['--out'], 'w').write(text)
    raise SystemExit(0 if n == 0 else 1)


def cmd_report(a):
    pos, o = opts(a)
    t = T.load_or_die(pos)
    outdir = o['--out']
    os.makedirs(outdir, exist_ok=True)
    arch = key_archives(o['--names'])
    keys = sorted(arch)
    fields = bgsm_fields(o['--data'])
    res_rules = classify_all(t, keys, fields, False)
    res_fb = classify_all(t, keys, fields, True)
    files = ', '.join('%s (%d rules, %d classes, %d materials)' % f for f in t.files)
    head = ['# tables: ' + files, '# %d diffuse texture keys from %s; BGSM fields from %s' %
            (len(keys), os.path.basename(o['--names']), o['--data']), '']

    # --- counts per class and per rule, per archive group
    L = list(head)
    def table_by(label, keyf, order):
        cnt = collections.defaultdict(collections.Counter)
        for k in keys:
            cnt[keyf(res_fb[k])][archive_group(arch[k])] += 1
        L.append('%-36s %6s ' % (label, 'total') + ' '.join('%7s' % g[:7] for g in GROUPS))
        for name in order(cnt):
            c = cnt[name]
            L.append('%-36s %6d ' % (name, sum(c.values())) + ' '.join('%7d' % c[g] for g in GROUPS))
        L.append('')
    L.append('Per rule (first match; "-" rows: the fallback classifier, offline from the first BGSM that uses the'
             ' texture; textures without a BGSM have no specmap flag and land in fb-none-nomap):')
    rule_order = [r.name for r in t.rules]
    table_by('rule', lambda r: r.tag(), lambda c: ['rule:' + n for n in rule_order if 'rule:' + n in c] +
             sorted(x for x in c if not x.startswith('rule:')))
    L.append('Per class (ramp on; fallback coats only with the ramp):')
    table_by('class', lambda r: r.cls if r.source != 'fallback' else ('fallback-coat' if r.values.coat else 'none (fallback)'),
             lambda c: sorted(c))
    L.append('Effective values per class: ramp on | ramp off')
    for c in sorted(t.classes):
        L.append('  %-22s %s' % (c, t.classes[c].format()))
    L.append('  %-22s %s' % ('(fallback gloss)', t.fallback_values.format()))
    open(os.path.join(outdir, 'counts.txt'), 'w').write('\n'.join(L) + '\n')

    # --- unmatched keys by folder
    L = list(head)
    um = [k for k in keys if res_rules[k].source == '-']
    by = collections.defaultdict(list)
    for k in um:
        by[folder(k)].append(k)
    L.append('%d keys match no rule or material override (the fallback classifier takes them in game).' % len(um))
    L.append('By folder, largest first (fallback class of each key in brackets counts):')
    for f, ks in sorted(by.items(), key=lambda kv: (-len(kv[1]), kv[0])):
        fc = collections.Counter(res_fb[k].name for k in ks)
        L.append('  %-44s %5d  %s' % (f, len(ks), ' '.join('%s=%d' % x for x in sorted(fc.items()))))
    open(os.path.join(outdir, 'unmatched.txt'), 'w').write('\n'.join(L) + '\n')

    # --- dead rules and shadowed / dead patterns
    L = list(head)
    first = collections.Counter(res_rules[k].name for k in keys if res_rules[k].source == 'rule')
    L.append('Dead rules (never the first match on a texture key; shape/mesh/mat rules cannot hit offline):')
    for r in t.rules:
        if not first[r.name]:
            L.append('  %-18s (%s:%d)' % (r.name, r.file, r.line))
    L.append('')
    L.append('Patterns per rule: "dead" = no raw hit on any texture key (shape names are not offline),'
             ' "shadowed" = raw hits, but every hit is taken by an earlier rule or excluded:')
    for r in t.rules:
        for fld in T.PATTERN_FIELDS:
            for p in r.inc.get(fld, []):
                raw = [k for k in keys if p.match(offline_field(fld, k))]
                if not raw:
                    L.append('  dead      %-18s %s = %s' % (r.name, fld, p.text))
                elif not any(res_rules[k].name == r.name and res_rules[k].source == 'rule' for k in raw):
                    takers = collections.Counter(res_rules[k].name if res_rules[k].source == 'rule' else '(excluded)'
                                                 for k in raw)
                    L.append('  shadowed  %-18s %s = %-30s %4d raw hits, taken by %s' % (
                        r.name, fld, p.text, len(raw), ', '.join('%s %d' % x for x in takers.most_common(4))))
    open(os.path.join(outdir, 'dead-rules.txt'), 'w').write('\n'.join(L) + '\n')

    # --- broad patterns: bare words (no backslash) can also hit shape names
    L = list(head)
    L.append('Bare-word patterns (no backslash; in "any" they also hit shape names, which are not offline).')
    L.append('Raw texture hits, first-match hits, and the folders with the most raw hits:')
    for r in t.rules:
        for p in r.inc.get('any', []):
            if '\\' in p.text:
                continue
            raw = [k for k in keys if p.match(k + '|')]
            won = sum(1 for k in raw if res_rules[k].source == 'rule' and res_rules[k].name == r.name)
            fc = collections.Counter(folder(k) for k in raw)
            L.append('  %-14s %-26s raw %4d in %3d folders, first %4d  %s' % (
                r.name, p.text, len(raw), len(fc), won, ', '.join('%s %d' % x for x in fc.most_common(3))))
    open(os.path.join(outdir, 'broad-patterns.txt'), 'w').write('\n'.join(L) + '\n')

    # --- evidence check: uniform coats (no ramp) and the _s statistics behind them
    L = list(head)
    errs, rows, nostats = 0, [], 0
    for k in keys:
        r = res_rules[k]
        if r.source == '-' or r.values.coat is None or r.values.ramp is not None:
            continue
        f = fields.get(k)
        g = f['gloss'] if f else None
        if g is None:
            smap = k[:-6] + '_s.dds' if k.endswith('_d.dds') else ''
            st = None
            if smap:
                st = _specmap_stats(o['--data']).get(smap)
            g = (float(st[6]), float(st[7])) if st else None
        if g is None:
            nostats += 1
            rows.append('  ?      %-16s %-70s no _s statistics' % (r.name, k))
            continue
        bad = g[0] < 0.6
        errs += bad
        rows.append('  %-6s %-16s %-70s G p10 %.2f p50 %.2f' % ('ERROR' if bad else 'ok', r.name, k, g[0], g[1]))
    L.append('Keys with a uniform coat (class without ramp). A uniform coat on a map whose G p10 < 0.6 is an error'
             ' (rough areas would be coated).')
    L.append('errors %d, ok %d, no statistics %d' % (errs, len(rows) - errs - nostats, nostats))
    L += sorted(rows, key=lambda s: (not s.startswith('  ERROR'), s))
    open(os.path.join(outdir, 'evidence.txt'), 'w').write('\n'.join(L) + '\n')

    # --- matches, and the diff against the previous version's matches
    write_matches(os.path.join(outdir, 'matches-future.tsv.gz'), res_rules)
    L = list(head)
    if '--prev' in o:
        prev = read_matches(o['--prev'])
        ch = collections.Counter()
        ex = collections.defaultdict(list)
        for k in keys:
            old = prev.get(k, '(absent)').lstrip('@')
            new = res_rules[k].name if res_rules[k].source == 'rule' else '-'
            if old != new:
                ch[(old, new)] += 1
                ex[(old, new)].append(k)
        L.append('Rule changes per key against %s ("@" stripped from v2 names): %d keys' % (o['--prev'], sum(ch.values())))
        for (a_, b_), c in ch.most_common():
            L.append('  %-18s -> %-18s %5d  e.g. %s' % (a_, b_, c, ex[(a_, b_)][0]))
    open(os.path.join(outdir, 'diff.txt'), 'w').write('\n'.join(L) + '\n')
    if '--v2-table' in o and '--prev' in o and '--prev-today' in o:
        lines, n = gate(t, o['--v2-table'], keys, o['--prev'], o['--prev-today'])
        lines.append('GATE %s: %d differences' % ('PASSED' if n == 0 else 'FAILED', n))
        open(os.path.join(outdir, 'gate.txt'), 'w').write('\n'.join(lines) + '\n')
    print('report written to', outdir)


_SPEC = {}
def _specmap_stats(data):
    if not _SPEC:
        _SPEC.update({s[1]: s for s in _tsv(os.path.join(data, 'specmaps.tsv.gz'))})
    return _SPEC


# --- sample and parity

SAMPLE_HEADER = '# tex\tmat\tmesh\tshape\tstablekey\tsmooth\tspeclevel\tflags\tgloss_p10\tgloss_p50\troot\tenv'

# Hand-written rows that exercise what the texture names cannot: shape, mesh, mat, stable keys, flags.
SYNTHETIC = [
    # tex, mat, mesh, shape, stablekey, smooth, speclevel, flags, gloss
    ('textures\\setdressing\\piano\\piano01_d.dds', '', 'meshes\\furniture\\piano01.nif', 'PianoBody', '', 1, 1, '', None),
    ('textures\\setdressing\\piano\\piano01_d.dds', '', '', 'PianoBody', '', 1, 1, '', None),
    ('textures\\setdressing\\foo\\baz_d.dds', '', '', 'ScreenGlass01', '', 1, 1, '', None),
    ('textures\\setdressing\\foo\\baz_d.dds', '', '', 'Washer:0', '', 1, 1, 'specflag,specmap', (0.7, 0.8)),
    ('Textures/SetDressing/Foo/Qux_D.dds', 'Materials/SetDressing/Foo/Qux.BGSM', 'Meshes/SetDressing/Foo/Qux.nif',
     'Qux:0', '', 0.8, 0.5, 'specflag,specmap', (0.65, 0.9)),
    ('Textures/SetDressing/Foo/Qux_D.dds', 'Materials/SetDressing/Foo/Qux.BGSM', '', '', '', 0.8, 0.5,
     'specflag,specmap,metal', (0.65, 0.9)),
    ('textures\\setdressing\\foo\\bar_d.dds', '', '', '', 'mat_6A9474D3CF7EFDE1', 1, 1, '', None),
    ('textures\\setdressing\\foo\\bar_d.dds', '', '', '', 'mat_0000000000000001', 1, 1, '', None),
    ('textures\\props\\foo_d.dds', '', '', '', '', 1, 1, '', None),
    ('textures\\props\\foo_d.dds', '', '', '', 'mat_6a9474d3cf7efde1', 1, 1, '', None),
    ('textures\\architecture\\buildings\\tilewall01_d.dds', '', '', '', '', 0.9, 1, 'specflag,specmap', (0.75, 0.9)),
    ('textures\\architecture\\buildings\\tilewall01_d.dds', '', '', '', '', 0.9, 1, 'specflag,specmap', (0.4, 0.9)),
    ('textures\\architecture\\buildings\\tilewall01_d.dds', '', '', '', '', 0.6, 1, 'specflag,specmap', None),
    ('textures\\architecture\\buildings\\tilewall01_d.dds', '', '', '', '', 0.9, 1, 'specflag,specmap,metal', (0.9, 0.9)),
    ('textures\\test\\glob\\abc_x_def_d.dds', '', '', '', '', 1, 1, '', None),
    ('textures\\test\\glob\\abc_def_d.dds', '', '', '', '', 1, 1, '', None),
    ('textures\\test\\glob\\xabc_def_d.dds', '', '', '', '', 1, 1, '', None),
    ('textures\\test\\glob\\abcdef_d.dds', '', '', '', '', 1, 1, '', None),
    ('textures\\test\\glob\\defabc_d.dds', '', '', '', '', 1, 1, '', None),
    ('textures\\test\\anchor\\end_d.dds', '', '', '', '', 1, 1, '', None),
    ('textures\\test\\anchor\\end_d.dds', '', '', 'EndShape', '', 1, 1, '', None),
    ('textures\\test\\anchor\\end_d.dds', '', '', 'endshape2', '', 1, 1, '', None),
    ('textures\\test\\when\\w_d.dds', '', '', '', '', 1, 1, 'skin,twosided,alphatest', None),
    ('textures\\test\\when\\w_d.dds', '', '', '', '', 1, 1, 'twosided,alphatest', None),
    ('textures\\test\\when\\w_d.dds', '', '', '', '', 1, 1, 'twosided,alphatest,decal', None),
    ('textures\\test\\when\\w_d.dds', '', '', '', '', 0.5, 0.2, 'specflag', None),
    ('textures\\test\\when\\w_d.dds', '', '', '', '', 0.5, 0.5, 'specflag', None),
    ('textures\\test\\mesh\\m_d.dds', '', '', '', '', 1, 1, '', None),
    ('textures\\test\\mesh\\m_d.dds', '', 'meshes\\test\\thing.nif', '', '', 1, 1, '', None),
    ('textures\\test\\prio\\p_d.dds', '', '', '', '', 1, 1, '', None),
    ('textures\\setdressing\\towel\\deleted_towel_d.dds', '', '', '', '', 1, 1, '', None),
    ('textures\\setdressing\\couch\\couch01_d.dds', '', '', '', '', 1, 1, '', None),
    ('textures\\setdressing\\couch\\x_d.dds', '', '', 'armchair01', '', 1, 1, '', None),
    ('', '', '', '', '', 1, 1, '', None),
    ('textures\\none\\fb_d.dds', '', '', '', '', 0.96, 0.8, 'specflag,specmap', None),
    ('textures\\none\\fb_d.dds', '', '', '', '', 0.95, 0.8, 'specflag,specmap', None),
    ('textures\\none\\fb_d.dds', '', '', '', '', 0.80, 0.8, 'specflag,specmap', None),
    ('textures\\none\\fb_d.dds', '', '', '', '', 0.72, 0.8, 'specflag,specmap', None),
    ('textures\\none\\fb_d.dds', '', '', '', '', 0.70, 0.8, 'specflag,specmap', None),
    ('textures\\none\\fb_d.dds', '', '', '', '', 0.69, 0.8, 'specflag,specmap', None),
    ('textures\\none\\fb_d.dds', '', '', '', '', 0.80, 0.29, 'specflag,specmap', None),
    ('textures\\none\\fb_d.dds', '', '', '', '', 0.80, 0.30, 'specflag,specmap', None),
    ('textures\\none\\fb_d.dds', '', '', '', '', 0.80, 0.8, 'specmap', None),
    ('textures\\none\\fb_d.dds', '', '', '', '', 0.80, 0.8, 'specflag,specmap,decal', None),
    ('textures\\none\\fb_d.dds', '', '', '', '', 0.80, 0.8, 'specflag,specmap,hair', None),
    ('textures\\none\\fb_d.dds', '', '', '', '', 0.80, 0.8, 'specflag,specmap,envmap,dielectricenv', None),
    ('textures\\none\\fb_d.dds', '', '', '', '', 0.80, 0.8, 'specflag,specmap,envmap,metal', None),
]


def cmd_sample(a):
    pos, o = opts(a)
    every = int(o.get('--every', '20'))
    keys = diffuse_keys(o['--names'])
    fields = bgsm_fields(o['--data'])
    base = T.load_or_die([o['--table']]) if '--table' in o else None
    rows = []
    for i, k in enumerate(keys):
        keep = i % every == 0
        if base is not None and not keep:
            r = base.classify(make_query(k, fields.get(k)), False)
            keep = r.source == 'rule' and not r.values.empty()
        if not keep:
            continue
        f = fields.get(k)
        if f is None:
            rows.append((k, '', '', '', '', 1.0, 1.0, '', None))
        else:
            rows.append((k, f['mat'], '', '', '', f['smooth'], f['speclevel'], ','.join(f['flags']), f['gloss'],
                         f.get('root', ''), f.get('env', '')))
    rows += SYNTHETIC
    with open(o['--out'], 'w', newline='\n') as w:
        w.write('# Parity sample for the material table (generated by tools/material_table/match.py sample).\n')
        w.write('# Diffuse keys from the game archives (every %dth key, plus every key the base table gives values),'
                ' fields from the first BGSM using the texture, then hand-written rows.\n' % every)
        w.write(SAMPLE_HEADER + '\n')
        for r in rows:
            g = r[8]
            w.write('\t'.join([r[0], r[1], r[2], r[3], r[4], '%.3f' % r[5], '%.3f' % r[6], r[7],
                               '%.3f' % g[0] if g else '-', '%.3f' % g[1] if g else '-',
                               r[9] if len(r) > 9 else '', r[10] if len(r) > 10 else '']) + '\n')
    print('%d rows written to %s' % (len(rows), o['--out']))


def read_sample(path):
    rows = []
    for line in open(path, 'rb').read().decode('latin-1').split('\n'):
        if not line or line.startswith('#'):
            continue
        c = line.split('\t')
        if len(c) != 12:
            raise SystemExit('bad sample row: ' + line)
        flags = 0
        for n in c[7].split(','):
            if n:
                flags |= T.FLAG_BIT[n]
        gloss = None if c[8] == '-' else (T.parse_number(c[8]), T.parse_number(c[9]))
        rows.append(T.Query(c[0], c[1], c[2], c[3], c[4], T.parse_number(c[5]), T.parse_number(c[6]), flags, gloss,
                            c[10], c[11]))
    return rows


def cmd_parity(a):
    pos, o = opts(a, ('--no-fallback',))
    t = T.load_or_die(pos)
    rows = read_sample(o['--sample'])
    with open(o['--out'], 'w', newline='\n') as w:
        for q in rows:
            w.write(t.classify(q, '--no-fallback' not in o).format() + '\n')
    print('%d rows written to %s' % (len(rows), o['--out']))


def main():
    a = sys.argv[1:]
    if not a:
        raise SystemExit(__doc__)
    if a[0] == '--v2':
        return v2_main(a[1:])
    cmds = dict(match=cmd_match, gate=cmd_gate, report=cmd_report, sample=cmd_sample, parity=cmd_parity)
    if a[0] not in cmds:
        raise SystemExit(__doc__)
    cmds[a[0]](a[1:])


if __name__ == '__main__':
    main()
