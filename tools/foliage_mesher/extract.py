"""Extract FO4 grass NIFs + their diffuse from the vanilla BA2s.

Writes <out>/<name>/mesh.json: per shape the root-space positions (NIF
units, Z up), the raw shape-local positions, the composed shape->root
transform, UVs, triangles, alpha-test state, texture key and the geometry
fingerprint the plugin recomputes from live buffers (see fingerprint()).
Per texture: tex_<key>.png/.dds (alpha-free, colour-dilated), traced stems
and a 64x64 opaque grid. The first alpha-tested shape's texture is also
written as albedo.png/.dds + diffuse.png (the grass recipe's inputs).

usage: python extract.py <Fallout4\\Data> <outdir> <nif path | @listfile> ...
  nif path e.g. meshes\\landscape\\grass\\beachgrassobj01.nif
"""
import io, json, os, re, shutil, struct, sys

import ba2

try:
    from PIL import Image
except ImportError:
    Image = None


class R:
    def __init__(self, b, o=0):
        self.b, self.o = b, o

    def u(self, fmt):
        v = struct.unpack_from("<" + fmt, self.b, self.o)
        self.o += struct.calcsize("<" + fmt)
        return v if len(v) > 1 else v[0]

    def sized(self, lenfmt="I"):
        n = self.u(lenfmt)
        s = self.b[self.o:self.o + n]
        self.o += n
        return s.rstrip(b"\0").decode("latin-1")


def parse_nif(data):
    r = R(data)
    line_end = data.index(b"\n")
    r.o = line_end + 1
    ver, endian, user, nblocks, bsver = r.u("IBIII")
    if ver != 0x14020007 or bsver < 130:
        raise ValueError("not a FO4 NIF (ver %x bs %d)" % (ver, bsver))
    for _ in range(4):  # author, process script, export script, max filepath
        r.sized("B")
    ntypes = r.u("H")
    types = [r.sized() for _ in range(ntypes)]
    tidx = [r.u("H") for _ in range(nblocks)]
    sizes = [r.u("I") for _ in range(nblocks)]
    nstr, _maxlen = r.u("II")
    strings = [r.sized() for _ in range(nstr)]
    ngroups = r.u("I")
    r.o += 4 * ngroups
    blocks, o = [], r.o
    for i in range(nblocks):
        blocks.append((types[tidx[i]], o, sizes[i]))
        o += sizes[i]
    return blocks, strings


def read_avobject(r, strings):
    name = r.u("i")
    next_ = r.u("I")
    extras = [r.u("i") for _ in range(next_)]
    ctrl = r.u("i")
    flags = r.u("I")
    t = r.u("3f")
    rot = r.u("9f")
    scale = r.u("f")
    coll = r.u("i")
    return dict(name=strings[name] if 0 <= name < len(strings) else "", t=t, rot=rot, s=scale)


def xform(p, av):
    m, t, s = av["rot"], av["t"], av["s"]
    # NIF stores rotation row-major; v' = R*v*s + t
    return (
        (m[0] * p[0] + m[1] * p[1] + m[2] * p[2]) * s + t[0],
        (m[3] * p[0] + m[4] * p[1] + m[5] * p[2]) * s + t[1],
        (m[6] * p[0] + m[7] * p[1] + m[8] * p[2]) * s + t[2],
    )


def parse_shapes(data):
    blocks, strings = parse_nif(data)
    shapes, texsets, shader_names, parents, alphas = [], {}, {}, {}, {}
    for i, (typ, off, size) in enumerate(blocks):
        r = R(data, off)
        if typ == "NiAlphaProperty":
            r.u("i"); nx = r.u("I"); r.o += 4 * nx; r.u("i")
            flags = r.u("H"); thr = r.u("B")
            alphas[i] = (bool(flags & 0x200), thr, bool(flags & 1))
        elif typ.endswith("Node"):
            av = read_avobject(r, strings)
            n = r.u("I")
            for c in (r.u("i") for _ in range(n)):
                if c >= 0:
                    parents[c] = (i, av)
        elif typ == "BSShaderTextureSet":
            n = r.u("I")
            texsets[i] = [r.sized() for _ in range(n)]
        elif typ in ("BSLightingShaderProperty", "BSEffectShaderProperty"):
            if typ == "BSLightingShaderProperty":
                r.u("I")  # skyrim shader type
            name = r.u("i")
            nx = r.u("I"); r.o += 4 * nx; r.u("i")  # extras, controller
            if typ == "BSLightingShaderProperty":
                r.u("II")  # shader flags 1/2
                r.o += 16  # uv offset, uv scale
                ts = r.u("i")
            else:
                ts = -1
            shader_names[i] = (strings[name] if 0 <= name < len(strings) else "", ts,
                               typ == "BSEffectShaderProperty")
    for i, (typ, off, size) in enumerate(blocks):
        if typ not in ("BSTriShape", "BSSubIndexTriShape", "BSMeshLODTriShape"):
            continue
        r = R(data, off)
        av = read_avobject(r, strings)
        r.o += 16  # bounding sphere
        skin, shader, alpha = r.u("iii")
        desc = r.u("Q")
        ntri = r.u("I")
        nvert = r.u("H")
        dsize = r.u("I")
        vsize = (desc & 0xF) * 4
        uvoff = ((desc >> 8) & 0xF) * 4  # VF3 = UV1 offset
        attrs = desc >> 44
        full = bool(attrs & 0x400)
        pos, uv, lpos = [], [], []
        if dsize == 0 or nvert == 0:
            continue
        # composed shape -> root transform (row-major 3x3 incl. scale, + t)
        chain = [av]
        c = i
        seen = {c}
        while c in parents:
            c, pav = parents[c]
            if c in seen:
                raise ValueError("parent loop at block %d (%s)" % (c, blocks[c][0]))
            seen.add(c)
            chain.append(pav)
        M = [1, 0, 0, 0, 1, 0, 0, 0, 1]; T = [0.0, 0.0, 0.0]
        for a in chain:  # root-ward: M' = Ra*sa*M, T' = Ra*sa*T + ta
            m, t_, sc = a["rot"], a["t"], a["s"]
            M = [sum(m[r_ * 3 + k] * M[k * 3 + c_] for k in range(3)) * sc for r_ in range(3) for c_ in range(3)]
            T = [sum(m[r_ * 3 + k] * T[k] for k in range(3)) * sc + t_[r_] for r_ in range(3)]
        base = r.o
        for v in range(nvert):
            o = base + v * vsize
            if full:
                p = struct.unpack_from("<3f", data, o)
            else:
                p = struct.unpack_from("<3e", data, o)
            lpos.append(p)
            pos.append(tuple(sum(M[r_ * 3 + k] * p[k] for k in range(3)) + T[r_] for r_ in range(3)))
            uv.append(struct.unpack_from("<2e", data, o + uvoff) if attrs & 0x2 else (0.0, 0.0))
        r.o = base + nvert * vsize
        tris = [r.u("3H") for _ in range(ntri)]
        bands = []
        if typ == "BSMeshLODTriShape" and r.o + 12 <= off + size:
            lods = r.u("3I")
            if lods:
                for b, a, n in lod_bands(ntri, lods):
                    if n == ntri:
                        continue
                    bands.append(dict(band=b, start=a, count=n,
                                      fp="%016x" % fingerprint(lpos, uv, tris[a:a + n]),
                                      verts=len({i for t in tris[a:a + n] for i in t})))
        sname, ts, effect = shader_names.get(shader, ("", -1, False))
        at, aref, ablend = alphas.get(alpha, (False, 128, False))
        shapes.append(dict(name=av["name"], block=typ, material=sname, effect=effect,
                           skinned=skin >= 0, alpha_test=at, alpha_ref=aref, alpha_blend=ablend,
                           textures=texsets.get(ts, []), pos=pos, lpos=lpos, uv=uv, tris=tris,
                           xf=dict(m=M, t=T), fp="%016x" % fingerprint(lpos, uv, tris),
                           used_verts=len({i for t in tris for i in t}), bands=bands))
    return shapes


def fingerprint(lpos, uv, tris):
    """Order-independent geometry fingerprint of the vertices the triangles use.

    mesh_override.cpp Fingerprint() must match. FNV-1a 64 over uint32 LE:
    used-vertex count, index count, AABB floor(x*8+0.5) (min xyz, max xyz),
    UV bounds floor(u*4096+0.5) (min u, min v, max u, max v) and the UV sums
    (sum u, sum v, wrapped to 32 bits; D3D v as stored). Order independence
    lets it match the engine's compacted precombine segments."""
    import math
    used = sorted({i for t in tris for i in t})
    P = [lpos[i] for i in used]
    U = [uv[i] for i in used]
    vals = [len(P), len(tris) * 3]
    if P:
        for k in range(3):
            vals.append(math.floor(min(p[k] for p in P) * 8 + 0.5))
        for k in range(3):
            vals.append(math.floor(max(p[k] for p in P) * 8 + 0.5))
        qu = [math.floor(u * 4096 + 0.5) for u, _ in U]
        qv = [math.floor(v * 4096 + 0.5) for _, v in U]
        vals += [min(qu), min(qv), max(qu), max(qv), sum(qu), sum(qv)]
    h = 0xcbf29ce484222325
    for x in vals:
        for b in struct.pack("<I", int(x) & 0xFFFFFFFF):
            h ^= b
            h = (h * 0x100000001b3) & 0xFFFFFFFFFFFFFFFF
    return h


def lod_bands(ntri, lods):
    """BSMeshLODTriShape's three sizes partition the triangle list into
    consecutive segments (they sum to the triangle count; e.g. DeadShrub01
    0/123/198). The engine's precombine segment table (+0x1A0) holds the same
    three counts. Returns [(ordinal among non-empty segments, start, count)]."""
    if sum(lods) != ntri:
        return []
    out, start = [], 0
    for n in lods:
        if n:
            out.append((len(out), start, n))
        start += n
    return out


def bgsm_alpha(mats, path):
    """(alpha test, ref) from a BGSM header, or None."""
    d = ba2.find(mats, "materials\\" + path.lower().replace("/", "\\").removeprefix("materials\\"))
    if not d or len(d) < 43 or d[:4] != b"BGSM":
        return None
    return bool(d[42]), d[41]


def bgsm_textures(mats, path):
    d = ba2.find(mats, "materials\\" + path.lower().replace("/", "\\").removeprefix("materials\\"))
    if not d:
        return []
    return [m.decode("latin-1") for m in re.findall(rb"[\w\\/ .-]+\.dds", d, re.I)]


ALB_RES = 512


def dilate_opaque(rgba):
    """RGB of transparent texels <- nearest opaque colour (so filtering and mips
    never bleed black into the thin stems); alpha forced to 255."""
    import numpy as np
    rgb = rgba[..., :3].astype(np.float32)
    known = rgba[..., 3] >= 128
    if not known.any():
        return rgba
    rgb[~known] = 0
    for _ in range(64):
        if known.all():
            break
        acc = np.zeros_like(rgb); cnt = np.zeros(known.shape, np.float32)
        for dy, dx in ((1, 0), (-1, 0), (0, 1), (0, -1)):
            k = np.roll(known, (dy, dx), (0, 1)); c = np.roll(rgb, (dy, dx), (0, 1))
            acc += c * k[..., None]; cnt += k
        new = (~known) & (cnt > 0)
        rgb[new] = acc[new] / cnt[new][:, None]
        known = known | new
    rgb[~known] = rgb[known].mean(0)
    out = np.empty_like(rgba)
    out[..., :3] = np.clip(rgb + 0.5, 0, 255).astype(np.uint8)
    out[..., 3] = 255
    return out


def write_dds_rgba(path, img):
    """Uncompressed RGBA8 DDS (legacy header) with a full box-filtered mip chain."""
    import numpy as np
    h, w = img.shape[:2]
    mips = [img]
    while mips[-1].shape[0] > 1 or mips[-1].shape[1] > 1:
        m = mips[-1].astype(np.float32)
        hh, ww = max(1, m.shape[0] // 2), max(1, m.shape[1] // 2)
        m = m[:hh * 2 if m.shape[0] > 1 else 1, :ww * 2 if m.shape[1] > 1 else 1]
        if m.shape[0] > 1: m = (m[0::2] + m[1::2]) / 2
        if m.shape[1] > 1: m = (m[:, 0::2] + m[:, 1::2]) / 2
        mips.append((m + 0.5).astype(np.uint8))
    hdr = struct.pack("<4sIIIIIII44x", b"DDS ", 124, 0x1 | 0x2 | 0x4 | 0x8 | 0x1000 | 0x20000,
                      h, w, w * 4, 0, len(mips))
    hdr += struct.pack("<IIIIIIII", 32, 0x41, 0, 32, 0xFF, 0xFF00, 0xFF0000, 0xFF000000)
    hdr += struct.pack("<IIIII", 0x1000 | 0x400000 | 0x8, 0, 0, 0, 0)
    with open(path, "wb") as f:
        f.write(hdr)
        for m in mips:
            f.write(np.ascontiguousarray(m).tobytes())


def trace_stems(alpha, min_len_frac=0.06, step=2):
    """Vertical opaque stem paths, bottom -> top, as GL UVs (v up)."""
    import numpy as np
    H, W = alpha.shape
    op = alpha >= 128
    stems, used = [], np.zeros_like(op)
    for y0 in range(H - 1, H // 8, -3):
        for x0 in range(0, W, step):
            if not op[y0, x0] or used[y0, x0]:
                continue
            if y0 + 1 < H and op[y0 + 1, max(0, x0 - 1):x0 + 2].any():
                continue  # not a stem base (opaque below)
            path, x, y, gap, dx = [(x0, y0)], x0, y0, 0, 0.0
            while y > 0:
                y -= 1
                best = None
                for c in range(-2, 3):
                    xx = int(round(x + dx)) + c
                    if 0 <= xx < W and op[y, xx] and (best is None or abs(c) < abs(best - int(round(x + dx)))):
                        best = xx
                if best is None:
                    gap += 1
                    if gap > 3:
                        break
                    continue
                gap = 0
                dx = 0.7 * dx + 0.3 * (best - x)
                x = best
                path.append((x, y))
            if len(path) >= min_len_frac * H:
                for (px, py) in path:
                    used[py, max(0, px - 1):px + 2] = True
                idx = np.linspace(0, len(path) - 1, 12).round().astype(int)
                stems.append([((path[k][0] + 0.5) / W, 1 - (path[k][1] + 0.5) / H) for k in idx])
    return stems


def rdp(path, i, j, eps):
    """Douglas-Peucker on pixel path[i..j]; returns kept indices."""
    import numpy as np
    a, b = np.array(path[i], float), np.array(path[j], float)
    if j - i < 2:
        return [i, j] if i != j else [i]
    d = b - a
    ln = np.hypot(*d)
    pts = np.array(path[i + 1:j], float)
    if ln < 1e-9:
        dist = np.hypot(*(pts - a).T)
    else:
        dist = np.abs(d[0] * (pts[:, 1] - a[1]) - d[1] * (pts[:, 0] - a[0])) / ln
    k = int(np.argmax(dist))
    if dist[k] <= eps:
        return [i, j]
    m = i + 1 + k
    return rdp(path, i, m, eps)[:-1] + rdp(path, m, j, eps)


def skeleton_branches(alpha, ref, min_len=10, step=4):
    """Branch polylines from the skeleton of the opaque mask (all directions).

    Returns (paths, median width px): each path is [(u, v_gl, width_uv), ...]
    sampled every `step` skeleton pixels, width = 2 x distance to the edge."""
    import numpy as np
    from scipy.ndimage import distance_transform_edt
    from skimage.morphology import skeletonize
    H, W = alpha.shape
    mask = alpha >= ref
    if not mask.any():
        return [], 0.0
    edt = distance_transform_edt(mask)
    sk = skeletonize(mask)
    ys, xs = np.nonzero(sk)
    pix = set(zip(ys.tolist(), xs.tolist()))
    nb = [(-1, -1), (-1, 0), (-1, 1), (0, -1), (0, 1), (1, -1), (1, 0), (1, 1)]

    def nbrs(q):
        return [(q[0] + dy, q[1] + dx) for dy, dx in nb if (q[0] + dy, q[1] + dx) in pix]
    deg = {q: len(nbrs(q)) for q in pix}
    seen_edges, paths = set(), []
    starts = [q for q in pix if deg[q] != 2]
    for st in starts:
        for n1 in nbrs(st):
            if (st, n1) in seen_edges:
                continue
            path, prev, cur = [st], st, n1
            seen_edges.add((st, n1)); seen_edges.add((n1, st))
            while True:
                path.append(cur)
                if deg[cur] != 2:
                    break
                nxt = [q for q in nbrs(cur) if q != prev]
                if not nxt or (cur, nxt[0]) in seen_edges:
                    break
                seen_edges.add((cur, nxt[0])); seen_edges.add((nxt[0], cur))
                prev, cur = cur, nxt[0]
            if len(path) >= min_len:
                idx = rdp(path, 0, len(path) - 1, 1.0)
                paths.append([((path[k][1] + 0.5) / W, 1 - (path[k][0] + 0.5) / H,
                               round(float(max(1.0, 2 * edt[path[k]])) / W, 5)) for k in idx])
    # mean thickness of the thin structures (px): opaque area / skeleton length,
    # ignoring trunk-wide regions (and a 6 px halo around them)
    from scipy.ndimage import binary_dilation
    thin = mask & ~binary_dilation(edt >= 6, iterations=6)
    sk_thin = int((sk & thin).sum())
    return paths, float(thin.sum()) / sk_thin if sk_thin > 32 else 0.0


def classify(shapes):
    """Card orientation: mean |normal.z| (area weighted). Flat cards = litter."""
    import numpy as np
    nz = area = 0.0
    for s in shapes:
        P = np.array(s["pos"], float)
        for a, b, c in s["tris"]:
            n = np.cross(P[b] - P[a], P[c] - P[a])
            ar = np.linalg.norm(n)
            if ar > 0:
                nz += abs(n[2] / ar) * ar; area += ar
    return nz / area if area else 0.0


def process_texture(dds, od, key, ref=128):
    import numpy as np
    im = Image.open(io.BytesIO(dds)).convert("RGBA")
    im.save(os.path.join(od, "tex_%s_diffuse.png" % key))
    small = np.array(im.resize((ALB_RES, ALB_RES), Image.LANCZOS))
    alpha = small[..., 3]
    dil = dilate_opaque(small)
    write_dds_rgba(os.path.join(od, "tex_%s.dds" % key), dil)
    Image.fromarray(dil[..., :3]).save(os.path.join(od, "tex_%s.png" % key))
    stems = trace_stems(alpha)
    # skeleton at up to 1024 px with a lowered threshold: thin twigs break
    # apart when downsampled / cut at the full alpha-test reference
    sres = min(1024, max(im.size))
    salpha = np.array(im.resize((sres, sres), Image.BILINEAR))[..., 3]
    branches, _ = skeleton_branches(salpha, max(24, ref // 2))
    _, bw = skeleton_branches(alpha, ref)
    # 64x64 opaque-fraction grid (rows top->bottom, DX v) for area matching
    grid = (alpha >= ref).reshape(64, ALB_RES // 64, 64, ALB_RES // 64).mean((1, 3))
    # 256x256 "any texel passes the alpha test" mask, one hex string per row
    # (top -> bottom, DX v) for the tight-card recipe
    m256 = (alpha >= ref).reshape(256, ALB_RES // 256, 256, ALB_RES // 256).any((1, 3))
    mask256 = [np.packbits(row).tobytes().hex() for row in m256]
    return dict(stems=stems, branches=branches, thickness_px=round(bw, 2), mask256=mask256,
                coverage=float((alpha >= ref).mean()),
                alpha64=[[round(float(x), 3) for x in r] for r in grid])


def tex_key(path):
    return re.sub(r"[^a-z0-9_]+", "_", os.path.splitext(os.path.basename(path.lower().replace("\\", "/")))[0])


def main():
    data_dir, out, nifs = sys.argv[1], sys.argv[2], []
    for a in sys.argv[3:]:
        nifs += [l.strip() for l in open(a[1:]) if l.strip() and not l.startswith("#")] if a.startswith("@") else [a]
    meshes = ba2.open_all(data_dir, "Meshes")
    texs = ba2.open_all(data_dir, "Textures")
    mats = ba2.open_all(data_dir, "Materials")
    for nif in nifs:
        nif = nif.lower().replace("/", "\\")
        data = ba2.find(meshes, nif)
        if not data:
            print("missing", nif)
            continue
        name = os.path.splitext(os.path.basename(nif))[0]
        od = os.path.join(out, name)
        os.makedirs(od, exist_ok=True)
        open(os.path.join(od, name + ".nif"), "wb").write(data)
        try:
            shapes = parse_shapes(data)
        except Exception as e:
            print("  unparsable", nif, e)
            continue
        textures, primary = {}, None
        for sh in shapes:
            tx = [t for t in sh["textures"] if t]
            if not tx and sh["material"]:
                tx = bgsm_textures(mats, sh["material"])
                sh["textures"] = tx
            if sh["material"]:
                ba = bgsm_alpha(mats, sh["material"])
                if ba:
                    sh["alpha_test"] = sh["alpha_test"] or ba[0]
                    if ba[0]:
                        sh["alpha_ref"] = ba[1]
            sh["tex"] = None
            if not tx or not Image:
                continue
            p = tx[0].lower().replace("/", "\\")
            if not p.startswith("textures\\"):
                p = "textures\\" + p
            key = tex_key(p)
            sh["tex"] = key
            sh["diffuse"] = p
            if key not in textures:
                dds = ba2.find(texs, p)
                if not dds:
                    textures[key] = None
                    continue
                try:
                    textures[key] = process_texture(dds, od, key, sh["alpha_ref"] or 128)
                except Exception as e:
                    textures[key] = None
                    print("  could not decode", p, e)
            if primary is None and sh["alpha_test"] and textures.get(key) and not sh["skinned"] and not sh["effect"]:
                primary = key
        # grass-recipe inputs: the first alpha-tested shape's texture
        stems, coverage, grid, diffuse = [], 0.0, [], None
        if primary:
            t = textures[primary]
            stems, coverage, grid = t["stems"], t["coverage"], t["alpha64"]
            diffuse = next(sh["diffuse"] for sh in shapes if sh.get("tex") == primary)
            for ext in ("png", "dds"):
                shutil.copyfile(os.path.join(od, "tex_%s.%s" % (primary, ext)), os.path.join(od, "albedo." + ext))
            shutil.copyfile(os.path.join(od, "tex_%s_diffuse.png" % primary), os.path.join(od, "diffuse.png"))
        for sh in shapes:
            sh["card_flatness"] = classify([sh])
        prim_shapes = [sh for sh in shapes if sh.get("tex") == primary] or shapes
        flat = classify(prim_shapes)
        json.dump(dict(nif=nif, diffuse=diffuse, shapes=shapes, stems=stems, coverage=coverage, alpha64=grid,
                       card_flatness=flat, textures=textures), open(os.path.join(od, "mesh.json"), "w"))
        print(name, "shapes", len(shapes), "alpha", sum(1 for sh in shapes if sh["alpha_test"]),
              "tris", sum(len(sh["tris"]) for sh in shapes), "diffuse", diffuse,
              "stems", len(stems), "coverage %.3f flat %.2f" % (coverage, flat))


if __name__ == "__main__":
    main()
