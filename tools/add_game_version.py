"""Add (or refresh) a Fallout4.exe version in the plugin's address table.

  python tools/add_game_version.py <new Fallout4.exe> --base-exe <known Fallout4.exe>
        [--base 1.11.240] [--address-file <dir>] [--no-table] [--accept-changed]
        [--addrlib-bin <version-1-11-191-0.bin>] [--report <file.md>]
  python tools/add_game_version.py --verify <Fallout4.exe> [<Fallout4.exe> ...]
  python tools/add_game_version.py --fill-signatures <Next-Gen Fallout4.exe> [...]
  python tools/add_game_version.py --add-pinned <Fallout4.exe> [...]

Adding a version (docs/game-versions.md has the whole procedure):
  1. index both exes (tools/game_versions/peindex.py, cached in
     tools/game_versions/.cache) and match every function and global between
     them (matcher.py);
  2. map every table entry from the base version -- by default the newest
     version the table knows -- to the new exe and grade it (resolve.py:
     exact / moved / changed / not found);
  3. check every entry's expected bytes / RTTI name / section at the new RVA;
     where only rip-relative or rel32 fields differ, store the new bytes as
     that version's override;
  4. struct risk for the engine classes the plugin reads (struct_risk.py);
  5. regenerate every entry's byte signature against the new and base exe
     (Next-Gen versions only, see below);
  6. write src/game_addresses_versions.h (unless --no-table) and, with
     --address-file, the runtime address file for a plugin built without it;
  7. print the report (and --report writes it as Markdown).

Entries graded "not found", and Data entries graded "changed" (a global only
the section check guards at runtime), are written with RVA 0, so their feature
stays off, unless --accept-changed. Everything flagged needs a human.

Pins: tools/game_versions/pins-<a>-<b>-<c>.txt, when present for the new
version, lists entries a human mapped by hand (one per line: name, RVA, the
evidence). A pinned entry is graded "pinned" and written as given, Data
included; where its checked bytes differ in code (a recompiled prologue), the
new bytes become that version's expected-bytes override. Every pinned entry is
still checked like any other. Pins exist for builds the matcher cannot pair
well, such as the pre-Next-Gen 1.10.163 (another compiler).

Signatures cover the Next-Gen lineage (1.10.980 and later): the unknown-version
fallback is for future patches, which descend from it. Mapping a pre-Next-Gen
version leaves every signature as it is, and --verify does not count a
signature that does not resolve on a pre-Next-Gen exe as a problem.

--verify replays GameAddr::Init()'s checks offline against each exe at the RVAs
the table holds for its version, and checks every signature resolves to them.

--fill-signatures <Next-Gen Fallout4.exe> [...] looks for a signature for every
entry that has none, without mapping anything: each new signature must match
exactly once in every exe given and land on that exe's table RVA. Use it when
an entry was added or pinned without one, or a signature could not be made
against an exe that is no longer at hand; the report names the exes it was
checked against.

--add-pinned <Fallout4.exe> [...] writes the pinned entries the table has no
RVA for yet into each exe's existing version block and touches nothing else: no
other row, no signature, no "mapped from". Use it for an entry added later when
a full rerun would need an exe that is no longer at hand (1.11.240 was mapped
from 1.11.191).

Requires Python with pefile and capstone.
"""
import argparse, os, struct, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, 'game_versions'))

import peindex, matcher, resolve, struct_risk, signatures, table  # noqa: E402
from common import Side  # noqa: E402
from table import vstr  # noqa: E402

CACHE = os.path.join(HERE, 'game_versions', '.cache')
NEXT_GEN = (1, 10, 980)   # first Next-Gen build; signatures cover it and later


def pins_path(v):
    return os.path.join(HERE, 'game_versions', 'pins-%d-%d-%d.txt' % v)


def read_pins(v, entries):
    """{name: (rva, evidence)} from the version's pins file (empty without one)."""
    p = pins_path(v)
    if not os.path.exists(p):
        return {}
    names = {e.name for e in entries}
    out = {}
    for n, line in enumerate(open(p, encoding='utf-8'), 1):
        line = line.strip()
        if not line or line.startswith('#'):
            continue
        parts = line.split(None, 2)
        if len(parts) < 3 or parts[0] not in names:
            sys.exit('%s:%d: want "<entry name> <rva> <evidence>"' % (p, n))
        out[parts[0]] = (int(parts[1], 16), parts[2])
    return out


def log(*a):
    print(*a, flush=True)


# ---- the startup check, offline (GameAddr::CheckEntry) ----

def section(img, rva, size=1):
    for s in img.pe.sections:
        end = s.VirtualAddress + max(s.Misc_VirtualSize, s.SizeOfRawData)
        if s.VirtualAddress <= rva and rva + size <= end:
            return s
    return None


def relocs_of(img):
    import pefile
    pe = img.pe
    pe.parse_data_directories(directories=[pefile.DIRECTORY_ENTRY['IMAGE_DIRECTORY_ENTRY_BASERELOC']])
    return {e.rva for b in getattr(pe, 'DIRECTORY_ENTRY_BASERELOC', []) for e in b.entries if e.type}


def check_entry(img, relocs, e, rva, expected):
    """(ok, why) as GameAddr::CheckEntry would decide in the running game."""
    if not rva:
        return False, 'no RVA for this version'
    if e.kind in ('Function', 'MidFunction'):
        want = bytes(int(x, 16) for x in expected.split())
        s = section(img, rva, len(want))
        if not s or not (s.Characteristics & 0x20000000):
            return False, 'not in an executable section'
        have = img.img[rva:rva + len(want)]
        if have != want:
            return False, 'found %s' % have.hex(' ').upper()
        if [r for r in relocs if r - 7 < rva + len(want) and r + 8 > rva]:
            return False, 'base relocation inside the window (ASLR changes these bytes)'
        return True, '%d bytes match' % len(want)
    if e.kind == 'Vtable':
        s = section(img, rva, 8)
        if not s or (s.Characteristics & 0x20000000):
            return False, 'not in a data section'
        try:
            col = img.u64(rva - 8) - img.base
            td = img.u32(col + 0xC)
            nm = img.img[td + 0x10:td + 0x50].split(b'\0')[0].decode('latin1')
        except struct.error:
            return False, 'no RTTI'
        return nm == expected, 'RTTI %s' % nm
    s = section(img, rva)
    if not s or not (s.Characteristics & 0x80000000):
        return False, 'not in a writable section'
    return True, 'in %s' % s.Name.rstrip(b'\0').decode()


def masked_equal(img_new, rva, new_bytes, old_bytes):
    """True when old and new bytes differ only in relocatable fields."""
    mask = signatures.wild_mask(img_new, rva, len(new_bytes))
    return all(m or a == b for m, a, b in zip(mask, new_bytes, old_bytes))


# ---- --verify ----

def verify(exes):
    entries = table.read_hand()
    vs = table.read_versions()
    bad = 0
    for exe in exes:
        v = table.exe_version(exe)
        img = peindex.Image(exe)
        relocs = relocs_of(img)
        log('== %s: Fallout4.exe %s' % (exe, vstr(v)))
        if v not in vs.known():
            log('   not in the table (known: %s)' % ', '.join(vstr(k) for k in vs.known()))
            bad += 1
            continue
        nsig = 0
        for e in entries:
            rva = vs.rva(entries, v, e.name)
            ok, why = check_entry(img, relocs, e, rva, vs.expected(entries, v, e.name))
            lib, sig, d, nx = vs.extra.get(e.name, (0, None, -1, 0))
            sig_ok = sig and signatures.resolves(img, sig, d, nx, rva)
            nsig += bool(sig_ok)
            sig_counts = v >= NEXT_GEN
            bad += (not ok) + (bool(sig) and not sig_ok and sig_counts)
            if sig_ok:
                sig_note = ''
            elif not sig_counts:
                sig_note = '  [signature n/a: pre-Next-Gen]'
            else:
                sig_note = '  [signature FAILS]' if sig else '  [no signature]'
            log('   %-4s %-40s %-11s %08X  %s%s' % ('ok' if ok else 'FAIL', e.name, e.feature, rva, why,
                                                    sig_note))
        log('   %d entries, %d signatures resolve' % (len(entries), nsig))
    log('%d problems' % bad)
    return bad


# ---- --fill-signatures ----

def fill_signatures(exes):
    entries = table.read_hand()
    vs = table.read_versions()
    sides = []
    for exe in exes:
        v = table.exe_version(exe)
        if v < NEXT_GEN:
            sys.exit('%s is Fallout4.exe %s: signatures cover Next-Gen builds only' % (exe, vstr(v)))
        if v not in vs.known():
            sys.exit('%s is Fallout4.exe %s, which the table does not know' % (exe, vstr(v)))
        sides.append((v, Side(peindex.Image(exe), peindex.index(exe, CACHE, log))))
    log('checking against %s' % ', '.join(vstr(v) for v, _ in sides))
    (v0, S0), rest = sides[0], sides[1:]
    want = [e for e in entries if not vs.extra.get(e.name, (0, None, -1, 0))[1]]
    sites = signatures.reference_sites(S0, [vs.rva(entries, v0, e.name) for e in want
                                            if e.kind in ('Data', 'Vtable')])
    added = 0
    for e in want:
        rva = vs.rva(entries, v0, e.name)
        others = [(S, vs.rva(entries, v, e.name)) for v, S in rest]
        if not rva or any(not r for _, r in others):
            log('   %-40s no RVA in every exe given; skipped' % e.name)
            continue
        if e.kind in ('Function', 'MidFunction'):
            sig = signatures.for_function(S0, rva, others)
        else:
            sig = signatures.for_reference(S0, rva, sites.get(rva, []), others)
        lib = vs.extra.get(e.name, (0, None, -1, 0))[0]
        if sig:
            vs.extra[e.name] = (lib, sig[0], sig[1], sig[2])
            added += 1
            log('   %-40s %s' % (e.name, sig[0]))
        else:
            log('   %-40s still none: no window is unique in every exe given' % e.name)
    if added:
        table.write_versions(entries, vs)
    log('%d of %d missing signatures added' % (added, len(want)))
    return len(want) - added


# ---- --add-pinned ----

def add_pinned(exes):
    entries = table.read_hand()
    vs = table.read_versions()
    bad = added = 0
    for exe in exes:
        v = table.exe_version(exe)
        if v not in vs.rows:
            sys.exit('%s is Fallout4.exe %s, which has no block in the generated table' % (exe, vstr(v)))
        img = peindex.Image(exe)
        relocs = relocs_of(img)
        pins = read_pins(v, entries)
        log('== %s: Fallout4.exe %s' % (exe, vstr(v)))
        for e in entries:
            if e.name not in pins or vs.rva(entries, v, e.name):
                continue
            rva, exp = pins[e.name][0], None
            if e.kind in ('Function', 'MidFunction'):
                exp = img.img[rva:rva + len(e.expected.split())].hex(' ').upper()
                if exp == e.expected:
                    exp = None
            ok, why = check_entry(img, relocs, e, rva, exp or e.expected)
            log('   %-4s %-40s %08X  %s%s' % ('ok' if ok else 'FAIL', e.name, rva, why,
                                              ' (bytes taken from the pinned site)' if exp else ''))
            if ok:
                vs.rows[v][e.name] = (rva, exp)
                added += 1
            bad += not ok
    if added:
        table.write_versions(entries, vs)
    log('%d pinned rows added, %d failed' % (added, bad))
    return bad


# ---- add / refresh a version ----

def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('exe', nargs='*')
    ap.add_argument('--verify', action='store_true')
    ap.add_argument('--fill-signatures', action='store_true')
    ap.add_argument('--add-pinned', action='store_true')
    ap.add_argument('--base-exe')
    ap.add_argument('--base')
    ap.add_argument('--address-file', metavar='DIR')
    ap.add_argument('--no-table', action='store_true')
    ap.add_argument('--accept-changed', action='store_true')
    ap.add_argument('--addrlib-bin')
    ap.add_argument('--report')
    a = ap.parse_args()
    if a.verify:
        sys.exit(1 if verify(a.exe) else 0)
    if a.fill_signatures:
        if not a.exe:
            ap.error('want at least one Next-Gen Fallout4.exe')
        sys.exit(2 if fill_signatures(a.exe) else 0)
    if a.add_pinned:
        if not a.exe:
            ap.error('want at least one Fallout4.exe')
        sys.exit(1 if add_pinned(a.exe) else 0)
    if len(a.exe) != 1 or not a.base_exe:
        ap.error('want <new Fallout4.exe> and --base-exe')
    t0 = time.time()
    entries = table.read_hand()
    vs = table.read_versions()
    new_v = table.exe_version(a.exe[0])
    base_exe_v = table.exe_version(a.base_exe)
    if new_v == table.ANCHOR and not a.no_table:
        sys.exit('%s is the anchor of game_addresses.h (hand-written); only --no-table runs map it'
                 % vstr(new_v))
    known = [k for k in vs.known() if k != new_v]
    base_v = table.parse_version(a.base) if a.base else max(known)
    if base_v not in known:
        sys.exit('base %s is not in the table (known: %s)' % (vstr(base_v), ', '.join(vstr(k) for k in known)))
    if base_exe_v != base_v:
        sys.exit('--base-exe is Fallout4.exe %s, the base is %s' % (vstr(base_exe_v), vstr(base_v)))
    missing = [e.name for e in entries if not vs.rva(entries, base_v, e.name)]
    if missing and base_v != table.ANCHOR:
        log('note: no %s RVA for %s (not found there, or added to the table later: '
            'refresh %s first to map them)' % (vstr(base_v), ', '.join(missing), vstr(base_v)))
    log('mapping Fallout4.exe %s -> %s' % (vstr(base_v), vstr(new_v)))

    img_a, img_b = peindex.Image(a.base_exe), peindex.Image(a.exe[0])
    fa = peindex.index(a.base_exe, CACHE, log)
    fb = peindex.index(a.exe[0], CACHE, log)
    log('matching functions ...')
    fmap, dvotes = matcher.match(fa, fb, img_a, img_b, log)
    A, B = Side(img_a, fa), Side(img_b, fb)
    base_rva = {e.name: vs.rva(entries, base_v, e.name) for e in entries}
    R = resolve.Resolver(A, B, fmap, dvotes, {r for r in base_rva.values() if r})
    relocs_b = relocs_of(img_b)
    pins = read_pins(new_v, entries)
    if pins:
        log('pins: %d entries from %s' % (len(pins), pins_path(new_v)))

    results = []   # dict per entry
    for e in entries:
        r = dict(e=e, base=base_rva[e.name], new=0, grade='not found', method='', notes='', exp=None,
                 check='', ok=False, flags=[])
        if r['base']:
            rb, method, grade, notes = R.map(r['base'], e.kind)
            r.update(new=rb or 0, method=method, grade=grade, notes=notes)
        else:
            r['method'] = 'no %s RVA' % vstr(base_v)
        if e.name in pins:
            prva, why = pins[e.name]
            r['notes'] = 'matcher: %s %s' % (r['grade'], ('%08X' % r['new']) if r['new'] else '-')
            r.update(new=prva, grade='pinned', method='pinned: ' + why)
        if r['grade'] == 'not found':
            r['flags'].append('not found')
        elif r['grade'] == 'changed':
            r['flags'].append('changed: ' + (r['notes'] or r['method']))
        if r['new']:
            base_exp = vs.expected(entries, base_v, e.name)
            ok, why = check_entry(img_b, relocs_b, e, r['new'], base_exp)
            if not ok and e.kind in ('Function', 'MidFunction'):
                n = len(base_exp.split())
                have = img_b.img[r['new']:r['new'] + n]
                old = bytes(int(x, 16) for x in base_exp.split())
                pinned = r['grade'] == 'pinned'
                if pinned or masked_equal(img_b, r['new'], have, old):
                    r['exp'] = have.hex(' ').upper()
                    if r['exp'] == e.expected:
                        r['exp'] = None
                    ok, why = check_entry(img_b, relocs_b, e, r['new'], r['exp'] or e.expected)
                    why = ('expected bytes taken from the pinned site: ' if pinned else
                           'expected bytes updated (displacements only): ') + why
                else:
                    r['flags'].append('expected bytes differ in code (%s): feature off until a human '
                                      'updates game_addresses.h' % why)
            elif ok and e.kind in ('Function', 'MidFunction') and base_exp != e.expected:
                r['exp'] = base_exp       # the base override still holds
            elif not ok:
                r['flags'].append('check fails: %s' % why)
            r.update(ok=ok, check=why)
        drop = r['grade'] == 'not found' or (r['grade'] == 'changed' and e.kind == 'Data'
                                             and not a.accept_changed)
        if r['grade'] == 'pinned' and not r['ok']:
            r['flags'].append('pinned entry fails its check (%s)' % r['check'])
        r['write'] = 0 if drop else r['new']
        if drop and r['new']:
            r['flags'].append('written as RVA 0 (Data entry graded changed; --accept-changed writes it)')
        results.append(r)

    log('struct risk ...')
    srows, slots = struct_risk.run(A, B, fmap, dvotes, lambda n: base_rva.get(n, 0), log)

    log('signatures ...')
    sites = signatures.reference_sites(B, [r['new'] for r in results
                                           if r['new'] and r['e'].kind in ('Data', 'Vtable')])
    if a.addrlib_bin:
        import struct as _s
        data = open(a.addrlib_bin, 'rb').read()
        nlib = _s.unpack_from('<Q', data, 0)[0]
        by_rva = {}
        for i in range(nlib):
            id_, rva_ = _s.unpack_from('<QQ', data, 8 + i * 16)
            by_rva.setdefault(rva_, id_)
    keep_sigs = new_v < NEXT_GEN
    if keep_sigs:
        log('note: %s is pre-Next-Gen; signatures are left as they are' % vstr(new_v))
    for r in results:
        e = r['e']
        lib, old_sig, od, onx = vs.extra.get(e.name, (0, None, -1, 0))
        if a.addrlib_bin:
            lib = by_rva.get(e.rva, lib)
        sig = None
        if keep_sigs:
            r['sig'] = (old_sig, od, onx) if old_sig and signatures.resolves(
                img_b, old_sig, od, onx, r['new']) else None
            continue
        if r['write']:
            others = [(A, r['base'])] if r['base'] else []
            if e.kind in ('Function', 'MidFunction'):
                sig = signatures.for_function(B, r['new'], others)
            else:
                sig = signatures.for_reference(B, r['new'], sites.get(r['new'], []), others)
            if not sig and old_sig and signatures.resolves(img_b, old_sig, od, onx, r['new']):
                sig = (old_sig, od, onx)
        r['sig'] = sig
        if not sig:
            r['flags'].append('no signature (unknown-version fallback cannot find it)')
        vs.extra[e.name] = (lib, sig[0] if sig else None, sig[1] if sig else -1, sig[2] if sig else 0)

    rows = {r['e'].name: (r['write'], r['exp']) for r in results}
    wrote = []
    if not a.no_table:
        vs.versions = [(v, f) for v, f in vs.versions if v != new_v] + [(new_v, base_v)]
        vs.rows[new_v] = rows
        table.write_versions(entries, vs)
        wrote.append(table.GEN)
    elif new_v in vs.rows or new_v == table.ANCHOR:
        log('note: --no-table: the existing %s rows stay as they are' % vstr(new_v))
    if a.address_file:
        os.makedirs(a.address_file, exist_ok=True)
        p = os.path.join(a.address_file, table.address_file_name(new_v))
        table.write_address_file(p, entries, new_v, base_v, rows)
        wrote.append(p)

    rep = report(new_v, base_v, a, results, srows, slots, wrote, time.time() - t0)
    print(rep)
    if a.report:
        open(a.report, 'w', encoding='utf-8', newline='\n').write(rep)
    flagged = sum(bool(r['flags']) for r in results) + sum(bool(r['risk']) for r in srows) + \
        sum(not s['ok'] for s in slots)
    sys.exit(2 if flagged else 0)


def report(new_v, base_v, a, results, srows, slots, wrote, secs):
    L = ['# Fallout4.exe %s (mapped from %s)' % (vstr(new_v), vstr(base_v)), '',
         '- new exe: `%s`' % a.exe[0], '- base exe: `%s`' % a.base_exe,
         '- written: %s' % (', '.join('`%s`' % w for w in wrote) or 'nothing'),
         '- %.0f s' % secs, '']
    grades = {}
    for r in results:
        grades[r['grade']] = grades.get(r['grade'], 0) + 1
    L.append('Grades: ' + ', '.join('%s %d' % (g, grades.get(g, 0))
                                   for g in ('exact', 'moved', 'changed', 'not found', 'pinned')) +
             '; checks pass %d/%d; signatures %d/%d' % (
                 sum(r['ok'] for r in results), len(results),
                 sum(bool(r['sig']) for r in results), len(results)))
    L.append('')
    flagged = [r for r in results if r['flags']]
    risky = [s for s in srows if s['risk']]
    bad_slots = [s for s in slots if not s['ok']]
    if flagged or risky or bad_slots:
        L += ['## NEEDS A HUMAN', '']
        for r in flagged:
            L.append('- **%s** (%s): %s' % (r['e'].name, r['e'].feature, '; '.join(r['flags'])))
        for s in risky:
            L.append('- struct **%s**: %s' % (s['name'], '; '.join(s['risk'])))
        for s in bad_slots:
            L.append('- vtable slot **%s[%d]** (%s): %s' % (s['cls'], s['slot'], s['what'], s['status']))
        L.append('')
    else:
        L += ['Nothing flagged.', '']
    L += ['## Entries', '', '| entry | feature | kind | %s | %s | grade | check | signature |' % (
        vstr(base_v), vstr(new_v)), '|---|---|---|---|---|---|---|---|']
    for r in results:
        e = r['e']
        grade = r['grade'] + (' (%s; %s)' % (r['method'][len('pinned: '):], r['notes'])
                              if r['grade'] == 'pinned' else '')
        L.append('| %s | %s | %s | %08X | %08X | %s | %s%s | %s |' % (
            e.name, e.feature, e.kind, r['base'], r['write'], grade,
            'ok' if r['ok'] else 'FAIL', (' (%s)' % r['check']) if r['check'] else '',
            '%d bytes' % len(r['sig'][0].split()) if r['sig'] else '-'))
    L += ['', '## Struct risk', '', '| class | verdict | detail |', '|---|---|---|']
    for s in srows:
        if 'status' in s:
            L.append('| %s | n/a | %s |' % (s['name'], s['status']))
            continue
        p = next((v for v in s['vts'] if v['off'] == 0), None)
        det = []
        if p:
            det.append('slots %d -> %d (%d differ)' % (p['na'], p['nb'], p['diff']))
        if 'sizes_a' in s:
            det.append('alloc %s -> %s' % (', '.join('0x%X' % k for k in sorted(s['sizes_a'])) or '-',
                                           ', '.join('0x%X' % k for k in sorted(s['sizes_b'])) or '-'))
        if s['risk']:
            det.append('**' + '; '.join(s['risk']) + '**')
        L.append('| %s | %s | %s |' % (s['name'], 'CHECK' if s['risk'] else 'LOW', '; '.join(det)))
    L += ['', '## Vtable-slot assumptions', '', '| class | slot | used for | result |', '|---|---|---|---|']
    for s in slots:
        L.append('| %s | %d | %s | %s |' % (s['cls'], s['slot'], s['what'], s['status']))
    L.append('')
    return '\n'.join(L)


if __name__ == '__main__':
    main()
