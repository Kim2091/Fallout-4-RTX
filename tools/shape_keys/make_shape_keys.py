"""Write the list that gives merged pieces and engine grass the names of their models ([Replacements] ShapeKeys).

    python make_shape_keys.py <Fallout 4 Data folder> <list of shapes> <out.txt> [<list to stay clear of> ...]

The list of shapes has one line per replaced shape: model path|shape name|shape index (what the plugin's key picker logs).
Only reads the game's archives. Each row: fingerprint|diffuse|model path|shape name|shape index|band (src/shape_keys.h).

Beside it, in ../PlacedShapes/<same file name>, goes the list that finds the same shapes in baked meshes whose vertices are already placed
(src/placed_shapes.h): vertices|hash of the first UVs|hash of all UVs|diffuse|model path|shape name|shape index|some vertices with their place.

The fingerprint does not cover the vertex alpha and the alpha test's threshold. For a list where those matter, name finished lists of other
shapes at the end: a row that also appears in one of them is left out.

A shape gets a row for its whole geometry and, when the model has distance levels, one per level: the engine draws the levels of a merged
object as separate pieces. The plugin removes the engine's filler triangles before it takes the fingerprint, so the counts here are those
of the triangles that use three different vertices. Shapes with a UV offset or scale in their material get rows for both forms.
"""
import collections, os, re, struct, sys
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "foliage_mesher"))
import ba2, extract


def plain(texture):
    """A texture path the way the plugin compares it: the game's files write the same path in several ways."""
    t = re.sub(r"[\\/]+", r"\\", texture.lower())
    return t.split("textures\\", 1)[-1]


def uv_transform(mats, material):
    d = ba2.find(mats, "materials\\" + re.sub(r"[\\/]+", r"\\", material.lower()).removeprefix("materials\\")) if material else None
    if not d or len(d) < 28 or d[:4] != b"BGSM":
        return None
    ou, ov, su, sv = struct.unpack_from("<4f", d, 12)
    return None if (ou, ov, su, sv) == (0.0, 0.0, 1.0, 1.0) else (ou, ov, su, sv)


START = 6    # kStart in src/placed_shapes.h


def uv_hash(uv):
    h = 0xCBF29CE484222325
    for u, v in uv:
        for w in struct.unpack("<2I", struct.pack("<2f", u + 0.0, v + 0.0)):
            h = ((h ^ w) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h


def placed_row(shape, diffuse, nif, index):
    """None for a shape with fewer vertices than the plugin looks at."""
    P, n = shape["lpos"], len(shape["lpos"])
    if n < START:
        return None
    pick = {round(i * (n - 1) / 31) for i in range(32)}
    for k in range(3):
        pick |= {min(range(n), key=lambda i: P[i][k]), max(range(n), key=lambda i: P[i][k])}
    places = ";".join("%d,%.6g,%.6g,%.6g" % ((i,) + tuple(P[i])) for i in sorted(pick))
    return "%d|%016x|%016x|%s|%s|%s|%d|%s" % (n, uv_hash(shape["uv"][:START]), uv_hash(shape["uv"]), diffuse, nif, shape["name"], index, places)


def main():
    data, listing, out = sys.argv[1:4]
    taken = set()
    for path in sys.argv[4:]:
        taken.update((int(r[0], 16), plain(r[1])) for r in (l.split("|") for l in open(path, encoding="latin-1")) if not r[0].startswith("#"))
    want = collections.defaultdict(set)
    for line in open(listing, encoding="latin-1"):
        line = line.strip()
        if line and not line.startswith("#"):
            nif, shape, index = line.rsplit("|", 2)
            want[re.sub(r"[\\/]+", r"\\", nif.lower())].add((shape.lower(), int(index)))
    meshes, mats = ba2.open_all(data, "Meshes"), ba2.open_all(data, "Materials")
    rows, seen, missing, shared, placed = [], {}, 0, 0, []
    for nif in sorted(want):
        blob = ba2.find(meshes, nif)
        found, count = set(), collections.Counter()
        for s in extract.parse_shapes(blob) if blob else []:
            low = s["name"].lower()
            index = count[low]; count[low] += 1
            if (low, index) not in want[nif]:
                continue
            found.add((low, index))
            bgsm = s["material"] if s["material"].lower().endswith(".bgsm") else ""
            tex = extract.bgsm_textures(mats, bgsm) if bgsm else []
            diffuse = (tex or [t for t in s["textures"] if t] or [""])[0]
            row = placed_row(s, diffuse, nif, index)
            if row:
                placed.append(row)
            parts = [(0, s["tris"])] + [(b["band"], s["tris"][b["start"]:b["start"] + b["count"]]) for b in s["bands"]]
            uvs = [s["uv"]]
            t = uv_transform(mats, bgsm)
            if t:
                uvs.append([(u * t[2] + t[0], v * t[3] + t[1]) for u, v in s["uv"]])
            for band, tris in parts:
                real = [x for x in tris if len(set(x)) == 3]
                for form in (tris, real) if len(real) != len(tris) else (tris,):
                    for uv in uvs:
                        fp = extract.fingerprint(s["lpos"], uv, form)
                        k = (fp, plain(diffuse))
                        if form and k not in seen:
                            seen[k] = nif
                            if k in taken:
                                shared += 1
                                continue
                            rows.append("%016x|%s|%s|%s|%d|%d" % (fp, diffuse, nif, s["name"], index, band))
        for shape, index in want[nif] - found:
            missing += 1
            print("not found in the game: %s|%s|%d" % (nif, shape, index))
    with open(out, "w", encoding="latin-1", newline="\n") as f:
        f.write("# fingerprint|diffuse|model path|shape name|shape index|band (made by tools/shape_keys/make_shape_keys.py)\n")
        f.write("\n".join(rows) + "\n")
    folder = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(out))), "PlacedShapes")
    os.makedirs(folder, exist_ok=True)
    with open(os.path.join(folder, os.path.basename(out)), "w", encoding="latin-1", newline="\n") as f:
        f.write("# vertices|hash of the first UVs|hash of all UVs|diffuse|model path|shape name|shape index|vertices with their place (made by tools/shape_keys/make_shape_keys.py)\n")
        f.write("\n".join(placed) + "\n")
    print("%d rows for %d models, %d shapes not found, %d rows left out" % (len(rows), len(want), missing, shared))
    return 1 if missing else 0


if __name__ == "__main__":
    sys.exit(main())
