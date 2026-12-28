"""Per-exe function index for Fallout4.exe build diffing.

Vendored from FOr4/addrlib (2026-10-14) for tools/add_game_version.py; the
indexing is unchanged, index() adds a cache keyed by the exe's size and mtime.

For every .pdata RUNTIME_FUNCTION entry: disassemble [begin,end) with capstone,
normalise each instruction (rip-relative displacements and branch/call targets
removed, intra-function branch targets made function-relative) and keep:
  - norm hash of the whole function (relocation-insensitive identity)
  - raw-bytes hash (exact identity)
  - ordered list of references: (insn_index, kind, target_rva)
      kind 'c' = call/jmp to outside the function, 'd' = rip-relative data/code ref
Result is pickled into <cache>/<tag>.pkl.

Usage: python peindex.py <exe> <tag> [cache dir]
"""
import sys, os, re, pickle, hashlib, struct, time
import pefile, capstone

RIP_RE = re.compile(r'\[rip ([+-]) (0x[0-9a-f]+|\d+)\]')
BR_MN = None

def load_pe(path):
    data = open(path, 'rb').read()
    pe = pefile.PE(data=data, fast_load=True)
    return data, pe

class Image:
    """Flat RVA-addressable view of a PE file (sections mapped)."""
    def __init__(self, path):
        self.path = path
        data, pe = load_pe(path)
        self.pe = pe
        self.size = pe.OPTIONAL_HEADER.SizeOfImage
        self.base = pe.OPTIONAL_HEADER.ImageBase
        img = bytearray(self.size)
        self.sections = []
        for s in pe.sections:
            name = s.Name.rstrip(b'\0').decode()
            raw = data[s.PointerToRawData:s.PointerToRawData + s.SizeOfRawData]
            n = min(len(raw), s.Misc_VirtualSize, self.size - s.VirtualAddress)
            img[s.VirtualAddress:s.VirtualAddress + n] = raw[:n]
            self.sections.append((name, s.VirtualAddress, s.Misc_VirtualSize))
        self.img = bytes(img)

    def section_of(self, rva):
        for name, va, vs in self.sections:
            if va <= rva < va + vs:
                return name
        return None

    def sect(self, name):
        # An unpacked exe can keep leftovers after a section's name (".rdatapr"),
        # so without an exact match the only section that starts with it counts.
        hits = [(va, vs) for n, va, vs in self.sections if n == name] or \
               [(va, vs) for n, va, vs in self.sections if n.startswith(name)]
        if not hits or len(set(hits)) > 1:
            raise KeyError(name)
        return hits[0]

    def u32(self, rva):
        return struct.unpack_from('<I', self.img, rva)[0]

    def u64(self, rva):
        return struct.unpack_from('<Q', self.img, rva)[0]

    def pdata(self):
        va, vs = self.sect('.pdata')
        out = []
        for off in range(va, va + vs - 11, 12):
            b, e, u = struct.unpack_from('<III', self.img, off)
            if b == 0 and e == 0:
                continue
            out.append((b, e, u))
        out.sort()
        return out

    def primary_of(self, unwind):
        """Follow chained unwind info to the primary function begin (or None)."""
        for _ in range(8):
            ui = self.img[unwind]
            if not ((ui >> 3) & 0x4):
                return None
            codes = (self.img[unwind + 2] + 1) & ~1
            ch = unwind + 4 + codes * 2
            b, e, u = struct.unpack_from('<III', self.img, ch)
            ui2 = self.img[u]
            if not ((ui2 >> 3) & 0x4):
                return b
            unwind = u
        return None


def make_md():
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    return md


IMGREL_RE = re.compile(r'\[([a-z0-9]+) \+ ([a-z0-9]+)\*([1248]) \+ (0x[0-9a-f]+)\]')


def norm_func(md, img, begin, end, base):
    """Return (tokens, refs, insn_offsets). refs: list of (idx, kind, target_rva).

    kind 'd' rip-relative target, 'c' branch/call target outside the range,
    'r' image-base-relative displacement ([base + idx*s + RVA], MSVC jump
    tables / static arrays indexed off the module base held in a register).
    Disassembly stops at the first in-range table (jump-table data that MSVC
    places after the code inside the .pdata range)."""
    code = img.img[begin:end]
    toks = []
    refs = []
    offs = []
    cut = end
    for (addr, size, mn, ops) in md.disasm_lite(code, base + begin):
        rva = addr - base
        if rva >= cut:
            break
        idx = len(toks)
        offs.append(rva - begin)
        if '*' in ops:
            m = IMGREL_RE.search(ops)
            if m:
                d = int(m.group(4), 16)
                if 0x1000 <= d < img.size:
                    refs.append((idx, 'r', d))
                    ops = IMGREL_RE.sub(r'[\1 + \2*\3 + R]', ops)
                    if begin < d < cut:
                        cut = d
        if 'rip' in ops:
            m = RIP_RE.search(ops)
            if m:
                d = int(m.group(2), 0)
                if m.group(1) == '-':
                    d = -d
                tgt = rva + size + d
                refs.append((idx, 'd', tgt))
                ops = RIP_RE.sub('[rip]', ops)
                if rva < tgt < cut and mn == 'lea':
                    cut = tgt
        if 'rip' in ops:
            m = RIP_RE.search(ops)
            if m:
                d = int(m.group(2), 0)
                if m.group(1) == '-':
                    d = -d
                tgt = rva + size + d
                refs.append((idx, 'd', tgt))
                ops = RIP_RE.sub('[rip]', ops)
        if (mn == 'call' or mn[0] == 'j' or mn.startswith('loop')) and ops.startswith('0x'):
            try:
                tgt = int(ops, 16) - base
            except ValueError:
                tgt = None
            if tgt is not None:
                if begin <= tgt < end:
                    ops = 'L%x' % (tgt - begin)
                else:
                    refs.append((idx, 'c', tgt))
                    ops = 'X'
        toks.append(mn + ' ' + ops)
    return toks, refs, offs


def build(path, tag, outdir):
    t0 = time.time()
    img = Image(path)
    md = make_md()
    funcs = {}
    pd = img.pdata()
    for (b, e, u) in pd:
        toks, refs, offs = norm_func(md, img, b, e, img.base)
        h = hashlib.blake2b('\n'.join(toks).encode(), digest_size=8).digest()
        rh = hashlib.blake2b(img.img[b:e], digest_size=8).digest()
        prim = img.primary_of(u)
        funcs[b] = dict(end=e, n=len(toks), h=h, rh=rh, refs=refs, primary=prim,
                        unwind=u)
    out = dict(path=path, tag=tag, funcs=funcs, sections=img.sections)
    with open(os.path.join(outdir, tag + '.pkl'), 'wb') as f:
        pickle.dump(out, f, protocol=pickle.HIGHEST_PROTOCOL)
    print('%s: %d funcs in %.1fs' % (tag, len(funcs), time.time() - t0))


def index(path, cache_dir, log=print):
    """Function index of `path`, built once per exe (size + mtime) and cached."""
    st = os.stat(path)
    tag = 'idx_%s_%x_%x' % (hashlib.blake2b(os.path.abspath(path).lower().encode(), digest_size=4).hexdigest(),
                           st.st_size, st.st_mtime_ns)
    pkl = os.path.join(cache_dir, tag + '.pkl')
    if not os.path.exists(pkl):
        os.makedirs(cache_dir, exist_ok=True)
        log('indexing %s ...' % path)
        build(path, tag, cache_dir)
    with open(pkl, 'rb') as f:
        return pickle.load(f)['funcs']


if __name__ == '__main__':
    here = os.path.dirname(os.path.abspath(__file__))
    build(sys.argv[1], sys.argv[2], sys.argv[3] if len(sys.argv) > 3 else os.path.join(here, '.cache'))
