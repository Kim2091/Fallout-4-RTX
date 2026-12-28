"""Byte signatures for the plugin's address table (GameAddr signature fallback).

A signature is a hex pattern with ?? wildcards over every relocatable field in
its window: rip-relative displacements, rel32 call/jmp/jcc targets and
image-base-relative displacements ([reg + reg*s + RVA]). Everything else
(opcodes, registers, struct offsets, immediates) stays fixed.

  Function / MidFunction: the window starts at the entry; the match is the
      address.
  Data / Vtable: the window starts at an instruction that references the
      target rip-relatively; the match + `disp` holds that instruction's
      disp32 and the match + `next` is its end, so
      target = match + next + int32(match + disp).

A signature is accepted only when it matches exactly once in .text of every
build it is checked against, and resolves to that build's address there.
"""
import re, struct
import capstone
from capstone import x86

_md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
_md.detail = True

WINDOWS = (16, 20, 24, 32, 40, 48, 64, 80, 96, 128)


def wild_mask(img, start, length):
    """[True = wildcard] for img bytes [start, start + length)."""
    mask = [False] * length
    code = img.img[start:start + length + 16]
    for ins in _md.disasm(code, start):
        off = ins.address - start
        if off >= length:
            break
        for op in ins.operands:
            if op.type == x86.X86_OP_MEM and ins.disp_size == 4:
                d = op.mem.disp & 0xFFFFFFFF
                if op.mem.base == x86.X86_REG_RIP or (op.mem.index != 0 and 0x1000 <= d < img.size):
                    for i in range(ins.disp_offset, ins.disp_offset + 4):
                        if off + i < length:
                            mask[off + i] = True
            elif op.type == x86.X86_OP_IMM and ins.imm_size == 4 and (
                    capstone.CS_GRP_JUMP in ins.groups or capstone.CS_GRP_CALL in ins.groups):
                for i in range(ins.imm_offset, ins.imm_offset + 4):
                    if off + i < length:
                        mask[off + i] = True
    return mask


def fmt(img, start, length, mask):
    return ' '.join('??' if m else '%02X' % img.img[start + i] for i, m in enumerate(mask))


def parse(sig):
    return [None if t == '??' else int(t, 16) for t in sig.split()]


def _regex(pat):
    return re.compile(b''.join(b'.' if b is None else re.escape(bytes([b])) for b in pat), re.DOTALL)


def find(img, sig, limit=2):
    """Match offsets (RVAs) of `sig` in .text, at most `limit`."""
    tva, tvs = img.sect('.text')
    rx = _regex(parse(sig))
    out = []
    for m in rx.finditer(img.img, tva, tva + tvs):
        out.append(m.start())
        if len(out) >= limit:
            break
    return out


def target(img, match, disp, nxt):
    if disp < 0:
        return match
    return match + nxt + struct.unpack_from('<i', img.img, match + disp)[0]


def resolves(img, sig, disp, nxt, want):
    """True when sig matches once in img and lands on `want`."""
    hits = find(img, sig)
    return len(hits) == 1 and target(img, hits[0], disp, nxt) == want


def for_function(side, rva, others):
    """Shortest unique signature at entry `rva` of side (common.Side), valid in
    every (side, rva) of `others` too. Returns (sig, -1, 0) or None."""
    img = side.img
    fa = side.containing(rva)
    end = side.funcs[fa]['end'] if fa is not None else side.leaf(rva)[2]
    # A function split into .pdata chunks (shrink-wrapped prologue) goes on in
    # the chunks chained to it that follow directly.
    while fa is not None and end in side.funcs and side.funcs[end].get('primary') == fa:
        end = side.funcs[end]['end']
    for n in WINDOWS:
        n = min(n, end - rva)
        mask = wild_mask(img, rva, n)
        if sum(not m for m in mask) < 8:
            continue
        sig = fmt(img, rva, n, mask)
        if resolves(img, sig, -1, 0, rva) and all(resolves(s.img, sig, -1, 0, r) for s, r in others):
            return sig, -1, 0
        if n >= end - rva:
            break
    return None


def reference_sites(side, rvas):
    """{rva: [(function, insn index)]} of the rip-relative references to each
    of `rvas` in side (one pass over the index)."""
    want = set(rvas)
    out = {r: [] for r in want}
    for fb, f in side.funcs.items():
        for (idx, kind, tgt) in f['refs']:
            if kind == 'd' and tgt in want:
                out[tgt].append((fb, idx))
    return out


def for_reference(side, rva, sites, others, max_sites=400):
    """Shortest unique signature on an instruction (from `sites`, see
    reference_sites) that references `rva` rip-relatively, valid in `others`
    too. Returns (sig, disp, next) or None."""
    img = side.img
    best = None
    for fb, idx in sites[:max_sites]:
        offs = side.toks(fb)[2]
        if idx >= len(offs):
            continue
        at = fb + offs[idx]
        ins = next(_md.disasm(img.img[at:at + 16], at), None)
        if ins is None or ins.disp_size != 4:
            continue
        disp, nxt = ins.disp_offset, ins.size
        if target(img, at, disp, nxt) != rva:
            continue
        end = side.funcs[fb]['end']
        for n in WINDOWS:
            n = min(n, end - at)
            if n < nxt:
                break
            mask = wild_mask(img, at, n)
            if sum(not m for m in mask) < 8:
                if n >= end - at:
                    break
                continue
            sig = fmt(img, at, n, mask)
            if resolves(img, sig, disp, nxt, rva) and all(resolves(s.img, sig, disp, nxt, r) for s, r in others):
                if best is None or len(sig) < len(best[0]):
                    best = (sig, disp, nxt)
                break
            if n >= end - at:
                break
        if best and len(best[0]) <= 3 * 24:
            break
    return best
