"""Struct-layout risk between two Fallout4.exe builds.

Vendored from FOr4/addrlib/struct_risk.py (2026-10-14); the checks are
unchanged, the builds and the slot assumptions are parameters.

For each engine class: find its vtables via RTTI in both builds, compare
  - vtable slot count and whether every slot maps to the matched function
  - the code of every function that references the vtable (ctors / dtors /
    inline-constructing factories): identical after relocation masking?
  - allocation sizes seen right before constructing the object: for each
    vtable-referencing function and each of its callers, the nearest
    preceding `call` whose argument setup has `mov edx|ecx, imm` (the
    MemoryManager::Allocate size / operator new size) is recorded
A size or vtable-length change suggests the layout changed.
"""
import re, bisect, collections

# Engine classes whose layout the plugin reads (src/layout/, f4se headers).
TYPES = ['BSLight', 'NiLight', 'NiPointLight', 'NiSpotLight', 'NiDirectionalLight',
         'ShadowSceneNode', 'NiParticlesData', 'NiPSysData', 'BSGeometry', 'BSTriShape',
         'BSDynamicTriShape', 'BSSubIndexTriShape', 'BSMultiStreamInstanceTriShape',
         'NiAVObject', 'NiNode', 'BSFadeNode', 'TESObjectREFR', 'Actor', 'PlayerCharacter',
         'TESObjectCELL', 'TES', 'Sky', 'Moon', 'TESWeather', 'BSShadowLight',
         'BSShadowDirectionalLight', 'BSShadowParabolicLight', 'BSShadowFrustumLight',
         'BSLightingShaderProperty', 'BSEffectShaderProperty', 'BSWaterShaderProperty',
         'BSLightingShaderMaterialBase', 'NiCamera', 'PlayerCamera', 'TESWaterSystem']

# Plugin assumptions "class vtable slot N holds table entry E" (None = only
# that the slot maps across; the plugin reads it, it is not a table entry).
SLOT_CHECKS = [
    ('BSLightingShaderProperty', 43, 'BSLightingShaderProperty_GetRenderPasses', 'GetRenderPasses hook'),
    ('BSWaterShaderProperty', 43, 'BSWaterShaderProperty_GetRenderPasses', 'GetRenderPasses hook'),
    ('BSEffectShaderProperty', 43, 'BSEffectShaderProperty_GetRenderPasses', 'GetRenderPasses hook'),
    ('BSShadowDirectionalLight', 0x70 // 8, 'BSShadowDirectionalLight_Setup', 'Setup hook (vslot +0x70)'),
    ('BSShadowParabolicLight', 0x70 // 8, 'BSShadowParabolicLight_Setup', 'Setup hook (vslot +0x70)'),
    ('BSShadowFrustumLight', 0x70 // 8, 'BSShadowFrustumLight_Setup', 'Setup hook (vslot +0x70)'),
    ('BSLight', 2, None, 'SetLight'),
    ('Moon', 2, None, 'Moon::Update'),
    ('TESWeather', 9, None, 'TESWeather::Load'),
    ('BSLightingShaderMaterialLandscape', 5, None, 'GetType (lighting_static.cpp)'),
]

IMM_RE = re.compile(r'^mov (?:edx|ecx|rdx|rcx), (0x[0-9a-f]+|\d+)$')


def run(A, B, fmap, dvotes, base_rva_of, log=print):
    """A, B: common.Side; base_rva_of(entry name) -> base-build RVA.
    Returns (rows, slot_rows); a row with a non-empty 'risk' list needs a look."""
    def mapc(pa):
        if pa in fmap:
            return fmap[pa][0]
        v = dvotes.get(pa)
        if v and len(v) == 1:
            return next(iter(v))
        # leaf function without .pdata: both neighbouring functions moved by the same delta
        i = bisect.bisect_right(A.begins, pa)
        if 0 < i < len(A.begins):
            p_, n_ = A.begins[i - 1], A.begins[i]
            if p_ in fmap and n_ in fmap and fmap[p_][0] - p_ == fmap[n_][0] - n_:
                return pa + fmap[p_][0] - p_
        return None

    def build_index(S):
        refs_to = collections.defaultdict(list)   # target -> [(func, idx, kind)]
        for f, d in S.funcs.items():
            for (i, k, t) in d['refs']:
                refs_to[t].append((f, i, k))
        return refs_to

    log('struct risk: indexing refs ...')
    RA, RB = build_index(A), build_index(B)

    def alloc_size(S, f, idx):
        toks = S.toks(f)[0]
        for j in range(idx - 1, max(-1, idx - 40), -1):
            if toks[j] == 'call X' or toks[j].startswith('call qword ptr'):
                for k in range(j - 1, max(-1, j - 8), -1):
                    mm = IMM_RE.match(toks[k])
                    if mm:
                        v = int(mm.group(1), 0)
                        if 8 <= v <= 0x10000:
                            return v
                    if toks[k].startswith('call'):
                        break
                return None
        return None

    def sizes_for(S, R, vt):
        sizes = collections.Counter()
        users = set()
        for (f, i, k) in R.get(vt, []):
            if k != 'd':
                continue
            users.add(f)
            s = alloc_size(S, f, i)           # inline construction
            if s:
                sizes[s] += 1
            for (g, gi, gk) in R.get(f, []):  # callers of the vtable user
                if gk != 'c':
                    continue
                s = alloc_size(S, g, gi)
                if s:
                    sizes[s] += 1
        return sizes, users

    rows = []
    for name in TYPES:
        key = '.?AV%s@@' % name
        va = sorted(A.vtables_for_name(key), key=lambda x: x[1])
        vb = sorted(B.vtables_for_name(key), key=lambda x: x[1])
        if not va:
            rows.append(dict(name=name, status='no RTTI in the base build', risk=[]))
            continue
        r = dict(name=name, nvt=(len(va), len(vb)), vts=[])
        risk = []
        if len(va) != len(vb):
            risk.append('vtable count %d -> %d' % (len(va), len(vb)))
        offs_b = {o: v for v, o in vb}
        for (vta, off) in va:
            vtb = offs_b.get(off)
            if vtb is None:
                risk.append('no new-build vtable at COL offset 0x%X' % off)
                continue
            na, nb = A.vtable_len(vta), B.vtable_len(vtb)
            same = diff = miss = 0
            for s in range(min(na, nb)):
                pa = A.img.u64(vta + 8 * s) - A.img.base
                pb = B.img.u64(vtb + 8 * s) - B.img.base
                q = mapc(pa)
                if q is None:
                    miss += 1
                elif q == pb:
                    same += 1
                else:
                    diff += 1
            if na != nb:
                risk.append('vtable@0x%X slots %d -> %d' % (off, na, nb))
            if diff:
                risk.append('vtable@0x%X %d slots point to different functions' % (off, diff))
            r['vts'].append(dict(off=off, a=vta, b=vtb, na=na, nb=nb, same=same, diff=diff, miss=miss))
        prim_a = [v for v, o in va if o == 0]
        prim_b = [v for v, o in vb if o == 0]
        if prim_a and prim_b:
            sa, ua = sizes_for(A, RA, prim_a[0])
            sb, ub = sizes_for(B, RB, prim_b[0])
            ident = chg = unm = 0
            chg_list = []
            for f in ua:
                g = fmap.get(f, (None,))[0]
                if g is None:
                    unm += 1
                elif A.funcs[f]['h'] == B.funcs[g]['h']:
                    ident += 1
                else:
                    chg += 1
                    chg_list.append('0x%X->0x%X' % (f, g))
            r.update(users=(len(ua), len(ub)), ident=ident, chg=chg, unm=unm, chg_list=chg_list,
                     sizes_a=dict(sa), sizes_b=dict(sb))
            if set(sa) != set(sb):
                risk.append('alloc sizes differ: %s -> %s' % (
                    sorted('0x%X' % x for x in sa), sorted('0x%X' % x for x in sb)))
            if chg:
                risk.append('%d vtable-referencing function(s) changed: %s' % (chg, ', '.join(chg_list[:6])))
            if unm:
                risk.append('%d vtable-referencing function(s) unmatched' % unm)
            if len(ua) != len(ub):
                risk.append('vtable users %d -> %d' % (len(ua), len(ub)))
        r['risk'] = risk
        rows.append(r)

    slot_rows = []
    for (cls, slot, entry, what) in SLOT_CHECKS:
        va = [v for v, o in A.vtables_for_name('.?AV%s@@' % cls) if o == 0]
        vb = [v for v, o in B.vtables_for_name('.?AV%s@@' % cls) if o == 0]
        if len(va) != 1 or len(vb) != 1:
            slot_rows.append(dict(cls=cls, slot=slot, what=what, ok=False,
                                  status='vtable not unique (%d/%d)' % (len(va), len(vb))))
            continue
        pa = A.img.u64(va[0] + 8 * slot) - A.img.base
        pb = B.img.u64(vb[0] + 8 * slot) - B.img.base
        q = mapc(pa)
        exp = base_rva_of(entry) if entry else None
        okb = exp is None or pa == exp
        ok = q == pb and okb
        st = ('OK' if ok else ('base slot is 0x%X, not the table entry 0x%X' % (pa, exp) if not okb
                               else 'MISMATCH (base slot maps to %s, new slot is 0x%X)' % (
                                   '-' if q is None else '0x%X' % q, pb)))
        slot_rows.append(dict(cls=cls, slot=slot, what=what, ok=ok, status=st))
    return rows, slot_rows
