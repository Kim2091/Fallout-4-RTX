"""Whole-program function + data matcher between two peindex indexes.

Vendored from FOr4/addrlib/matcher.py (2026-10-14); the stages are unchanged,
the builds are parameters (match()) instead of fixed 1.11.191 / 1.11.240 paths.

Stages
  A  unique normalised-hash matches (relocation-insensitive identical code)
  B  propagation: for every pair with identical normalised code the reference
     lists line up 1:1, so call/jmp targets give function pairs and rip-relative
     targets give data (and code-pointer) pairs. Votes are counted; repeat
     until stable.
  C  order alignment: between consecutive matched anchors (monotonic in both
     builds) the unmatched functions are paired in order when both gaps have
     the same count, else by best token similarity (difflib) for small gaps.
  D  propagation again from stage-C pairs whose code is identical.

Returns
  fmap    {rva_old: (rva_new, method)}  method in hash / call-prop / order / sim
  dvotes  {rva_old: {rva_new: votes}}   data / non-entry targets
"""
import collections, difflib, bisect, time
from peindex import make_md, norm_func


def match(A, B, img_a, img_b, log=print):
    """A, B: peindex function dicts; img_a, img_b: peindex.Image of each build."""
    t0 = time.time()
    fmap = {}     # a -> (b, method)
    rmap = {}     # b -> a
    dvotes = collections.defaultdict(collections.Counter)
    fvotes = collections.defaultdict(collections.Counter)

    def add(a, b, m):
        if a in fmap or b in rmap:
            return False
        fmap[a] = (b, m)
        rmap[b] = a
        return True

    # ---- A: unique hash
    ha = collections.defaultdict(list)
    hb = collections.defaultdict(list)
    for a, f in A.items():
        ha[f['h']].append(a)
    for b, f in B.items():
        hb[f['h']].append(b)
    for h, la in ha.items():
        lb = hb.get(h)
        if lb and len(la) == 1 and len(lb) == 1 and A[la[0]]['n'] >= 3:
            add(la[0], lb[0], 'hash')
    log('  A hash-unique: %d' % len(fmap))

    # ---- B: propagation
    def propagate(pairs):
        for a in pairs:
            b = fmap[a][0]
            fa, fb = A[a], B[b]
            if fa['h'] != fb['h'] or len(fa['refs']) != len(fb['refs']):
                continue
            for (ia, ka, ta), (ib, kb, tb) in zip(fa['refs'], fb['refs']):
                if ia != ib or ka != kb:
                    break
                if ta in A and tb in B:
                    fvotes[ta][tb] += 1
                else:
                    dvotes[ta][tb] += 1

    def accept_fvotes(tag):
        n = 0
        for ta, c in fvotes.items():
            if ta in fmap:
                continue
            (tb, v), = c.most_common(1)
            tot = sum(c.values())
            if v * 2 > tot and tb not in rmap:
                if add(ta, tb, tag):
                    n += 1
        return n

    frontier = list(fmap)
    for rnd in range(10):
        propagate(frontier)
        before = set(fmap)
        n = accept_fvotes('call-prop')
        frontier = [a for a in fmap if a not in before]
        log('  B round %d new %d' % (rnd, n))
        if not n:
            break

    # ---- C: order alignment between monotonic anchors
    md = make_md()
    tokcache = {}

    def toks(side, rva):
        key = (side, rva)
        if key not in tokcache:
            img, funcs = (img_a, A) if side == 'a' else (img_b, B)
            tokcache[key] = norm_func(md, img, rva, funcs[rva]['end'], img.base)[0]
        return tokcache[key]

    for passno in range(3):
        sa = sorted(A)
        sb = sorted(B)
        # anchors: matched pairs, keep a monotonic chain (LIS on b)
        anchors = [(a, fmap[a][0]) for a in sa if a in fmap]
        tails, tidx, prev = [], [], [None] * len(anchors)
        for i, (a, b) in enumerate(anchors):
            j = bisect.bisect_left(tails, b)
            if j == len(tails):
                tails.append(b); tidx.append(i)
            else:
                tails[j] = b; tidx[j] = i
            prev[i] = tidx[j - 1] if j > 0 else None
        chain = []
        k = tidx[-1] if tidx else None
        while k is not None:
            chain.append(anchors[k]); k = prev[k]
        chain.reverse()
        log('  pass %d anchors %d monotonic %d' % (passno, len(anchors), len(chain)))
        newc = 0
        ia_pos = {a: i for i, a in enumerate(sa)}
        ib_pos = {b: i for i, b in enumerate(sb)}
        for (a0, b0), (a1, b1) in zip(chain, chain[1:]):
            ga = [x for x in sa[ia_pos[a0] + 1:ia_pos[a1]] if x not in fmap]
            gb = [x for x in sb[ib_pos[b0] + 1:ib_pos[b1]] if x not in rmap]
            if not ga or not gb:
                continue
            if len(ga) == len(gb):
                for x, y in zip(ga, gb):
                    if add(x, y, 'order'):
                        newc += 1
            elif len(ga) <= 12 and len(gb) <= 12:
                cands = []
                for x in ga:
                    for y in gb:
                        na, nb = A[x]['n'], B[y]['n']
                        if min(na, nb) * 2 < max(na, nb) and max(na, nb) > 8:
                            continue
                        r = difflib.SequenceMatcher(None, toks('a', x), toks('b', y), autojunk=False).ratio()
                        if r >= 0.6:
                            cands.append((r, x, y))
                cands.sort(reverse=True)
                for r, x, y in cands:
                    if x in fmap or y in rmap:
                        continue
                    if add(x, y, 'sim%.2f' % r):
                        newc += 1
        log('    C new %d' % newc)
        # ---- D: propagate from new identical pairs
        frontier = [a for a in fmap if fmap[a][1] not in ('hash',)]
        propagate(frontier)
        nd = accept_fvotes('call-prop')
        log('    D new %d' % nd)
        if not newc and not nd:
            break

    meth = collections.Counter(m if not m.startswith('sim') else 'sim' for (_, m) in fmap.values())
    log('  matched %d of %d %s %.1fs' % (len(fmap), len(A), dict(meth), time.time() - t0))
    return fmap, {k: dict(v) for k, v in dvotes.items()}
