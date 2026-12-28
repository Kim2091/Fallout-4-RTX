"""Shared helpers: one build's view (function lookup, leaf bodies, RTTI) and
token-list alignment.

Vendored from FOr4/addrlib/common.py (2026-10-14); Side takes an Image and a
peindex function dict instead of fixed cache tags.
"""
import struct, bisect, difflib
from peindex import Image, make_md, norm_func


class Side:
    """One build: image, function index, sorted begins, token cache."""
    def __init__(self, img, funcs):
        self.img = img
        self.funcs = funcs
        self.begins = sorted(self.funcs)
        self.md = make_md()
        self._tok = {}

    def containing(self, rva):
        i = bisect.bisect_right(self.begins, rva) - 1
        if i < 0:
            return None
        b = self.begins[i]
        if rva < self.funcs[b]['end']:
            return b
        return None

    def toks(self, b):
        if b not in self._tok:
            self._tok[b] = norm_func(self.md, self.img, b, self.funcs[b]['end'], self.img.base)
        return self._tok[b]

    def raw(self, b):
        return self.img.img[b:self.funcs[b]['end']]

    def leaf(self, rva, maxn=400):
        """Body of a function with no .pdata entry (leaf): disassemble from rva
        until ret / unconditional jmp out / int3, or the next .pdata begin.
        Returns (tokens, refs, end_rva)."""
        i = bisect.bisect_right(self.begins, rva)
        lim = self.begins[i] if i < len(self.begins) else rva + 0x1000
        lim = min(lim, rva + 0x1000)
        toks, refs, offs = norm_func(self.md, self.img, rva, lim, self.img.base)
        end = len(toks)
        maxtgt = 0
        for k, t in enumerate(toks):
            # keep going past a ret if an internal branch targets beyond it
            if t.startswith(('jmp L', 'je L', 'jne L', 'ja L', 'jb L', 'jae L', 'jbe L', 'jg L',
                             'jl L', 'jge L', 'jle L', 'js L', 'jns L', 'jp L', 'jnp L', 'jo L', 'jno L')):
                maxtgt = max(maxtgt, int(t.split(' L')[1], 16))
            if (t.startswith('ret') or t == 'jmp X' or t.startswith('int3') or
                    (t.startswith('jmp ') and 'ptr' in t)) and offs[k] >= maxtgt:
                end = k + 1
                break
            if k + 1 >= maxn:
                end = k + 1
                break
        nb = offs[end] if end < len(offs) else (lim - rva)
        refs = [r for r in refs if r[0] < end]
        return toks[:end], refs, rva + nb

    # ---- RTTI
    def col_of_vtable(self, vt):
        """vtable RVA -> (col_rva, offset, type_name) or None."""
        try:
            p = self.img.u64(vt - 8)
        except struct.error:
            return None
        col = p - self.img.base
        if not (0 < col < self.img.size - 24):
            return None
        sig, off, cdo, td, chd, selfr = struct.unpack_from('<IIIIII', self.img.img, col)
        if sig != 1 or selfr != col:
            return None
        name = self.img.img[td + 0x10: td + 0x10 + 256].split(b'\0')[0].decode('latin1')
        return col, off, name

    def vtable_len(self, vt):
        """Number of consecutive slots pointing into .text."""
        tva, tvs = self.img.sect('.text')
        n = 0
        while True:
            p = self.img.u64(vt + n * 8) - self.img.base
            if not (tva <= p < tva + tvs):
                break
            n += 1
            if n > 2000:
                break
            # next vtable's COL pointer would stop it (points to .rdata)
        return n

    def vtables_for_name(self, name):
        """All vtables whose COL names `name`: [(vt_rva, col_offset)]."""
        key = name.encode('latin1') + b'\0'
        out = []
        dva, dvs = self.img.sect('.data')
        rva_, rvs = self.img.sect('.rdata')
        mem = self.img.img
        start = dva
        tds = []
        while True:
            i = mem.find(key, start, dva + dvs)
            if i < 0:
                break
            tds.append(i - 0x10)
            start = i + 1
        for td in tds:
            pat = struct.pack('<I', td)
            s = rva_
            while True:
                j = mem.find(pat, s, rva_ + rvs)
                if j < 0:
                    break
                col = j - 12
                s = j + 1
                if col % 4:
                    continue
                sig, off, cdo, td2, chd, selfr = struct.unpack_from('<IIIIII', mem, col)
                if sig != 1 or selfr != col:
                    continue
                vp = struct.pack('<Q', col + self.img.base)
                k0 = rva_
                while True:
                    k = mem.find(vp, k0, rva_ + rvs)
                    if k < 0:
                        break
                    if k % 8 == 0:
                        out.append((k + 8, off))
                    k0 = k + 1
        return out


def align_index(ta, tb, ia):
    """Map instruction index ia in token list ta to tb via difflib matching blocks."""
    sm = difflib.SequenceMatcher(None, ta, tb, autojunk=False)
    for (a, b, n) in sm.get_matching_blocks():
        if a <= ia < a + n:
            return b + (ia - a), sm.ratio()
    return None, sm.ratio()


def ratio(ta, tb):
    return difflib.SequenceMatcher(None, ta, tb, autojunk=False).ratio()
