"""Minimal Fallout 4 BA2 (BTDX) reader: GNRL (meshes) and DX10 (textures).

DX10 entries are rebuilt into a standalone .dds (DX10 header) so Pillow or
Blender can open them.
"""
import os, struct, zlib


class BA2:
    def __init__(self, path):
        self.path = path
        f = self.f = open(path, "rb")
        magic, ver, typ, n, nameoff = struct.unpack("<4sI4sIQ", f.read(24))
        if magic != b"BTDX":
            raise ValueError("not a BA2: " + path)
        self.type = typ
        self.recs = []
        if typ == b"GNRL":
            for _ in range(n):
                nh, ext, dh, flags, off, packed, unpacked, align = struct.unpack(
                    "<I4sIIQIII", f.read(36))
                self.recs.append((off, packed, unpacked))
        elif typ == b"DX10":
            for _ in range(n):
                (nh, ext, dh, unk8, nchunks, chsz, h, w, nmips, fmt, unk16) = struct.unpack(
                    "<I4sIBBHHHBBH", f.read(24))
                chunks = [struct.unpack("<QIIHHI", f.read(24)) for _ in range(nchunks)]
                self.recs.append((h, w, nmips, fmt, chunks))
        f.seek(nameoff)
        self.names = {}
        for i in range(n):
            (ln,) = struct.unpack("<H", f.read(2))
            self.names[f.read(ln).decode("latin-1").lower().replace("/", "\\")] = i

    def _chunk(self, off, packed, unpacked):
        self.f.seek(off)
        raw = self.f.read(packed if packed else unpacked)
        return zlib.decompress(raw) if packed else raw

    def read(self, name):
        i = self.names.get(name.lower().replace("/", "\\"))
        if i is None:
            return None
        r = self.recs[i]
        if self.type == b"GNRL":
            return self._chunk(*r)
        h, w, nmips, fmt, chunks = r
        blob = b"".join(self._chunk(o, p, u) for (o, p, u, _, _, _) in chunks)
        return dds_header(w, h, nmips, fmt) + blob


def dds_header(w, h, nmips, fmt):
    bc = 8 if fmt in (71, 72, 80, 81) else 16
    linear = max(1, (w + 3) // 4) * max(1, (h + 3) // 4) * bc
    hdr = struct.pack("<4sIIIIIII44x", b"DDS ", 124, 0x1 | 0x2 | 0x4 | 0x1000 | 0x20000 | 0x80000,
                      h, w, linear, 0, nmips)
    hdr += struct.pack("<II4s20x", 32, 0x4, b"DX10")  # pixel format
    hdr += struct.pack("<IIIII", 0x1000 | 0x400000 | 0x8, 0, 0, 0, 0)
    hdr += struct.pack("<IIIII", fmt, 3, 0, 1, 0)  # DX10 ext: 2D texture
    return hdr


def open_all(data_dir, kind):
    """kind: 'Meshes' or 'Textures'. Vanilla archives only, loose/patch last wins."""
    out = []
    for fn in sorted(os.listdir(data_dir)):
        low = fn.lower()
        if low.startswith("fallout4 - " + kind.lower()) and low.endswith(".ba2"):
            out.append(BA2(os.path.join(data_dir, fn)))
    return out


def find(archives, name):
    for a in reversed(archives):
        d = a.read(name)
        if d is not None:
            return d
    return None
