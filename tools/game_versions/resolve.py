"""Map table addresses from one Fallout4.exe build to another and grade them.

Vendored from FOr4/addrlib/resolve.py (2026-10-14). The mapping and grading
logic is unchanged; the targets are the plugin's address table entries
(tools/game_versions/table.py) instead of a harvested list, and the builds are
parameters.

Grades
  exact     whole containing function byte-identical (raw bytes, incl. rel32s)
            / data: same RVA
  moved     same code after masking rip-relative displacements and branch /
            call targets (i.e. only addresses changed); data: every identical
            referencing instruction pair agrees on one new address
  changed   counterpart found but the code differs (or data votes disagree,
            or only inferred from a neighbour) -- a human should look
  not found no counterpart
"""
import collections, bisect
from common import align_index, ratio


class Resolver:
    def __init__(self, A, B, fmap, dvotes, want):
        """A, B: common.Side of the base and new build; want: base RVAs that
        will be asked for (xrefs into them are indexed once)."""
        self.A, self.B, self.fmap, self.dvotes = A, B, fmap, dvotes
        self.dkeys = sorted(dvotes)
        self.xref = collections.defaultdict(list)
        for fa, f in A.funcs.items():
            for (idx, kind, tgt) in f['refs']:
                if tgt in want:
                    self.xref[tgt].append((fa, idx, kind))

    # kind: Function / MidFunction / Data / Vtable (game_addresses.h Kind)
    def map(self, rva, kind):
        A = self.A
        if kind in ('Function', 'MidFunction'):
            fa = A.containing(rva)
            if fa is None:
                return self.map_leaf(rva)
            return self.map_func_site(rva)
        if kind == 'Vtable':
            return self.map_vtable(rva)
        return self.map_data(rva)

    @staticmethod
    def meth_name(mm):
        return {'hash': 'fingerprint (unique normalised-code hash)',
                'call-prop': 'call-graph (callee of matched identical caller)',
                'order': 'order (between matched neighbours)'}.get(mm, mm)

    def map_func_site(self, rva):
        A, B, fmap = self.A, self.B, self.fmap
        fa = A.containing(rva)
        if fa is None:
            return None, 'not in .pdata', 'not found', ''
        off = rva - fa
        f = A.funcs[fa]
        if fa not in fmap:
            return None, 'no function match', 'not found', 'containing fn 0x%X+0x%X' % (fa, off)
        fb, mm = fmap[fa]
        notes = []
        same_h = f['h'] == B.funcs[fb]['h']
        same_raw = f['rh'] == B.funcs[fb]['rh']
        if same_raw:
            grade = 'exact'
        elif same_h:
            grade = 'moved'
        else:
            grade = 'changed'
            r = ratio(A.toks(fa)[0], B.toks(fb)[0])
            notes.append('code differs, similarity %.3f (insns %d -> %d)' % (r, f['n'], B.funcs[fb]['n']))
        method = self.meth_name(mm)
        if f.get('primary'):
            notes.append('chained fragment of 0x%X' % f['primary'])
        if off == 0:
            rb = fb
        else:
            ta, _, oa = A.toks(fa)
            tb, _, ob = B.toks(fb)
            if off not in oa:
                notes.append('offset +0x%X is not an instruction boundary' % off)
                ia = bisect.bisect_right(oa, off) - 1
                extra = off - oa[ia]
            else:
                ia = oa.index(off)
                extra = 0
            if same_h:
                ib = ia
            else:
                ib, _ = align_index(ta, tb, ia)
            if ib is None:
                notes.append('mid-function insn not in an aligned block')
                rb = None
                grade = 'changed'
            else:
                rb = fb + ob[ib] + extra
                ins_a, ins_b = ta[ia], tb[ib]
                notes.append('site fn 0x%X+0x%X -> 0x%X+0x%X (insn #%d->#%d "%s"%s)' % (
                    fa, off, fb, rb - fb, ia, ib, ins_a,
                    '' if ins_a == ins_b else ' vs "%s"' % ins_b))
                method += '; mid-fn re-found by instruction alignment'
        return rb, method, grade, '; '.join(notes)

    def map_data(self, rva):
        A, B, fmap, dvotes, dkeys = self.A, self.B, self.fmap, self.dvotes, self.dkeys
        notes = []
        v = dvotes.get(rva)
        if v:
            best = max(v, key=v.get)
            tot = sum(v.values())
            if len(v) == 1:
                grade = 'exact' if best == rva else 'moved'
                return best, 'data xref (%d identical ref pairs agree)' % tot, grade, ''
            notes.append('votes ' + ', '.join('0x%X:%d' % kv for kv in sorted(v.items(), key=lambda x: -x[1])))
            return best, 'data xref (majority)', 'changed', '; '.join(notes)
        # refs only from changed functions: align instructions
        votes = collections.Counter()
        for (fa, idx, kind) in self.xref.get(rva, []):
            if fa not in fmap:
                continue
            fb = fmap[fa][0]
            ta, ra, _ = A.toks(fa)
            tb, rb_, _ = B.toks(fb)
            ib, _ = align_index(ta, tb, idx)
            if ib is None:
                continue
            for (j, k, tg) in rb_:
                if j == ib and k == kind:
                    votes[tg] += 1
        if votes:
            best, n = votes.most_common(1)[0]
            g = 'moved' if len(votes) == 1 else 'changed'
            return best, 'data xref via aligned instructions in changed code (%d refs)' % n, g, \
                ('' if len(votes) == 1 else 'votes ' + str(dict(votes)))
        # neighbour delta
        i = bisect.bisect_left(dkeys, rva)
        lo = hi = None
        for j in range(i - 1, max(-1, i - 50), -1):
            k = dkeys[j]
            if rva - k > 0x400:
                break
            if len(dvotes[k]) == 1:
                lo = k; break
        for j in range(i, min(len(dkeys), i + 50)):
            k = dkeys[j]
            if k - rva > 0x400:
                break
            if len(dvotes[k]) == 1:
                hi = k; break
        if lo is None and hi is None:
            return None, 'no data xref', 'not found', ''
        dl = (next(iter(dvotes[lo])) - lo) if lo is not None else None
        dh = (next(iter(dvotes[hi])) - hi) if hi is not None else None
        d = dl if dl is not None else dh
        txt = 'not referenced directly; neighbours lower 0x%s (delta %s) upper 0x%s (delta %s)' % (
            '%X' % lo if lo is not None else '-', hex(dl) if dl is not None else '-',
            '%X' % hi if hi is not None else '-', hex(dh) if dh is not None else '-')
        g = 'moved' if (dl is not None and dh is not None and dl == dh) else 'changed'
        return rva + d, 'neighbour delta (struct/array member)', g, txt

    def map_vtable(self, rva):
        A, B = self.A, self.B
        ca = A.col_of_vtable(rva)
        res = self.map_data(rva)
        notes = []
        if not ca:
            return res[0], res[1], res[2], 'no COL at vtable-8; ' + res[3]
        col, off, name = ca
        cands = [vt for (vt, o) in B.vtables_for_name(name) if o == off]
        rb = res[0]
        method = 'RTTI %s (COL offset 0x%X)' % (name, off)
        if rb is not None and rb in cands:
            method += ' + ' + res[1]
        elif len(cands) == 1:
            if rb is not None and rb != cands[0]:
                notes.append('xref said 0x%X' % rb)
            rb = cands[0]
        elif not cands:
            return res[0], res[1], 'changed' if res[0] else 'not found', 'RTTI name not found in the new build'
        else:
            notes.append('RTTI ambiguous: ' + ' '.join('0x%X' % c for c in cands))
        na, nb = A.vtable_len(rva), B.vtable_len(rb)
        same = diff = miss = 0
        for s in range(min(na, nb)):
            pa = A.img.u64(rva + 8 * s) - A.img.base
            pb = B.img.u64(rb + 8 * s) - B.img.base
            q = self.map_code_ptr(pa)
            if q is not None:
                if q == pb:
                    same += 1
                else:
                    diff += 1
            else:
                miss += 1
        notes.append('slots %d -> %d; slot functions matched %d, mismatched %d, unmatched %d' % (
            na, nb, same, diff, miss))
        grade = 'moved' if (na == nb and diff == 0) else 'changed'
        if rb == rva and grade == 'moved':
            grade = 'exact'
        return rb, method, grade, '; '.join(notes)

    def map_code_ptr(self, pa):
        """Map any code address (pdata entry or leaf) quickly; None if unknown."""
        if pa in self.fmap:
            return self.fmap[pa][0]
        v = self.dvotes.get(pa)
        if v and len(v) == 1:
            return next(iter(v))
        d = self.text_delta(pa)
        return pa + d if d is not None else None

    def text_delta(self, rva):
        """Delta of the surrounding .pdata functions if both neighbours agree."""
        A, fmap = self.A, self.fmap
        i = bisect.bisect_right(A.begins, rva)
        if i == 0 or i >= len(A.begins):
            return None
        p, n = A.begins[i - 1], A.begins[i]
        if p in fmap and n in fmap:
            dp, dn = fmap[p][0] - p, fmap[n][0] - n
            if dp == dn:
                return dp
        return None

    def map_leaf(self, rva):
        """Function without a .pdata entry (leaf, no stack frame)."""
        A, B, fmap = self.A, self.B, self.fmap
        ta, ra, enda = A.leaf(rva)
        cands = collections.OrderedDict()
        v = self.dvotes.get(rva)
        if v:
            for k, n in v.items():
                cands.setdefault(k, []).append('call/ref xref from identical code (%d)' % n)
        for (fa, idx, kind) in self.xref.get(rva, []):
            if fa not in fmap:
                continue
            fb = fmap[fa][0]
            if A.funcs[fa]['h'] == B.funcs[fb]['h']:
                continue  # already in dvotes
            ib, _ = align_index(A.toks(fa)[0], B.toks(fb)[0], idx)
            if ib is None:
                continue
            for (j, k, tg) in B.toks(fb)[1]:
                if j == ib and k == kind:
                    cands.setdefault(tg, []).append('xref aligned in changed caller 0x%X' % fa)
        d = self.text_delta(rva)
        if d is not None:
            cands.setdefault(rva + d, []).append('between matched neighbours (same delta 0x%X)' % d)
        if not cands:
            return None, 'leaf fn (no .pdata): no xref / neighbour match', 'not found', \
                'leaf body %d insns' % len(ta)
        best = None
        for c, why in cands.items():
            tb, rb_, endb = B.leaf(c)
            same_raw = A.img.img[rva:enda] == B.img.img[c:endb]
            same_n = ta == tb
            r = 1.0 if same_n else ratio(ta, tb)
            score = (same_n, len(why), r)
            if best is None or score > best[0]:
                best = (score, c, why, same_raw, same_n, r, len(tb))
        _, c, why, same_raw, same_n, r, nb = best
        grade = 'exact' if same_raw else ('moved' if same_n else 'changed')
        notes = 'leaf fn (no .pdata), body %d insns' % len(ta)
        if not same_n:
            notes += ' -> %d, similarity %.3f' % (nb, r)
        if len(cands) > 1:
            notes += '; candidates ' + ' '.join('0x%X' % k for k in cands)
        return c, 'leaf: ' + '; '.join(why), grade, notes
