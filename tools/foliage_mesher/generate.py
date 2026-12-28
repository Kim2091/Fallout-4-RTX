"""Blender (headless) generator: FO4 grass cards -> solid blade geometry.

Reproduces the C4D recipe: bottom edges of each card cluster -> spline ->
helper disks along it (clumped toward the midpoint, jittered sideways) ->
one random blade per disk face (random rotation/scale/offset) -> static wind
bend. Disks are never exported.

Blades are UV-mapped onto traced opaque stems of the card's own diffuse
(extract.py writes the stems plus an alpha-free, colour-dilated albedo), so
stem colour and seed heads come through with an opaque material.

usage:
  blender -b --factory-startup --python generate.py -- <mesh dir> [<mesh dir> ...]
          [--params params.json] [--seed N] [--no-render] [--engine EEVEE|CYCLES]
          [--staging <dir>]
<mesh dir> is an extract.py output folder (mesh.json + albedo.png/dds).
Writes <mesh dir>/<name>_blades.usda (+textures/), <name>_blades.obj, preview.png,
stats.json; with --staging also <staging>/<nif path without .nif>.obj + .dds
(the layout the plugin reads under Data/FO4Remix/MeshOverrides).
"""
import json, math, os, shutil, sys

import bpy
import numpy as np
from mathutils import Matrix, Vector


def args():
    a = sys.argv[sys.argv.index("--") + 1:] if "--" in sys.argv else []
    here = os.path.dirname(os.path.abspath(__file__))
    o = dict(dirs=[], params=os.path.join(here, "params.json"), seed=None, render=True,
             engine="EEVEE", staging=None)
    i = 0
    while i < len(a):
        if a[i] == "--params": o["params"] = a[i + 1]; i += 1
        elif a[i] == "--seed": o["seed"] = int(a[i + 1]); i += 1
        elif a[i] == "--no-render": o["render"] = False
        elif a[i] == "--engine": o["engine"] = a[i + 1].upper(); i += 1
        elif a[i] == "--staging": o["staging"] = a[i + 1]; i += 1
        elif a[i] == "--recipe": o["recipe"] = a[i + 1]; i += 1
        else: o["dirs"].append(a[i])
        i += 1
    return o


# ---------------------------------------------------------------- source mesh
def load_source(d):
    m = json.load(open(os.path.join(d, "mesh.json")))
    P, UV, T = [], [], []
    for s in m["shapes"]:
        b = len(P)
        P += s["pos"]; UV += [(u, 1 - v) for u, v in s["uv"]]  # DX -> GL v
        T += [(a + b, c + b, e + b) for a, c, e in s["tris"]]
    return np.array(P, float), np.array(UV, float), np.array(T, int), m


def clusters(P, T):
    parent = list(range(len(P)))

    def f(x):
        while parent[x] != x:
            parent[x] = parent[parent[x]]; x = parent[x]
        return x
    for a, b, c in T:
        parent[f(b)] = f(a); parent[f(c)] = f(a)
    # merge coincident verts (cards are sometimes split)
    key = {}
    for i, p in enumerate(P):
        k = tuple(np.round(p, 2))
        if k in key: parent[f(i)] = f(key[k])
        else: key[k] = i
    used = set(T.flatten())
    groups = {}
    for i in used:
        groups.setdefault(f(i), []).append(i)
    return list(groups.values())


def bottom_spline(P, idx, band):
    """Lowest-Z boundary verts of a cluster, ordered along their main XY axis."""
    pts = P[idx]
    z0, z1 = pts[:, 2].min(), pts[:, 2].max()
    low = pts[pts[:, 2] <= z0 + band * max(z1 - z0, 1e-3)]
    low = np.unique(np.round(low, 3), axis=0)
    if len(low) >= 2:
        xy = low[:, :2] - low[:, :2].mean(0)
        axis = np.linalg.svd(xy, full_matrices=False)[2][0]
        low = low[np.argsort(xy @ axis)]
    return low, z1 - z0


def sample_polyline(poly, t):
    if len(poly) == 1:
        return poly[0].copy(), np.array([1.0, 0, 0])
    seg = np.linalg.norm(np.diff(poly, axis=0), axis=1)
    L = seg.sum()
    if L < 1e-6:
        return poly[0].copy(), np.array([1.0, 0, 0])
    s = t * L
    c = np.concatenate([[0], np.cumsum(seg)])
    k = min(np.searchsorted(c, s, side="right") - 1, len(seg) - 1)
    u = (s - c[k]) / max(seg[k], 1e-9)
    tan = (poly[k + 1] - poly[k]) / max(seg[k], 1e-9)
    return poly[k] + u * (poly[k + 1] - poly[k]), tan


def polylen(poly):
    return float(np.linalg.norm(np.diff(poly, axis=0), axis=1).sum()) if len(poly) > 1 else 0.0


# ---------------------------------------------------------------- blades
def blade_library(rng, prm, ncols):
    """Unit-height blades (base at origin, +Z up, bend toward +Y)."""
    lib = []
    S = prm["blade_segments"]
    for k in range(prm["blade_library"]):
        wf = rng.uniform(*prm["blade_width_frac"])
        curve = rng.uniform(*prm["blade_curve"])
        twist = rng.uniform(-0.6, 0.6)
        V, UV, F = [], [], []
        for i in range(S):
            t = i / S
            w = wf * (1 - t) ** 0.7
            y = curve * t * t
            z = t * math.sqrt(max(1 - (curve * t) ** 2, 0.2))
            a = twist * t
            dx, dy = math.cos(a) * w * 0.5, math.sin(a) * w * 0.5
            V += [(-dx, y - dy, z), (dx, y + dy, z)]
            UV += [t, t]
        V.append((0.0, curve, math.sqrt(max(1 - curve ** 2, 0.2))))
        UV.append(1.0)
        for i in range(S - 1):
            a = 2 * i
            F += [(a, a + 1, a + 3), (a, a + 3, a + 2)]
        a = 2 * (S - 1)
        F.append((a, a + 1, 2 * S))
        lib.append((np.array(V), np.array(UV), F))
    return lib


def stem_uv(stem, t):
    """Point at fraction t along a traced stem (12 samples, GL UVs)."""
    x = t * (len(stem) - 1)
    k = min(int(x), len(stem) - 2)
    f = x - k
    return stem[k] * (1 - f) + stem[k + 1] * f


def resolve_params(prm, name):
    p = dict(prm)
    for pat, over in prm.get("type_overrides", {}).items():
        if pat in name:
            p.update(over)
    return p


def skip_reason(meta, name, prm):
    diffuse = (meta.get("diffuse") or "").lower().replace("/", "\\")
    tex = diffuse.rsplit("\\", 1)[-1]
    for pat in prm["skip_name_patterns"]:
        if pat in name or ("\\%s\\" % pat) in diffuse:
            return "name/texture folder matches '%s' (litter/rubble/rocks)" % pat
    if tex in prm["skip_textures"]:
        return "litter texture %s" % tex
    cov = meta.get("coverage", 0.0)
    if cov <= 0.0 or cov >= prm["skip_min_opaque_coverage"]:
        return "texture not alpha-tested cards (opaque coverage %.2f)" % cov
    if meta.get("card_flatness", 0.0) > prm["skip_flatness"]:
        return "cards lie flat (|n.z| %.2f)" % meta["card_flatness"]
    if len(meta.get("stems", [])) < prm["min_stems"]:
        return "too few blade stems in texture (%d)" % len(meta.get("stems", []))
    return None


def generate(P, SUV, T, stems, prm, rng, lib):
    groups = clusters(P, T)
    splines = []
    for g in groups:
        poly, hgt = bottom_spline(P, g, prm["bottom_band"])
        if hgt <= 1e-3:
            continue
        # stems whose base lies in this card's UV rectangle (GL UVs)
        tv = set(T[np.isin(T, g).any(1)].flatten())
        uv = SUV[list(tv)]
        lo, hi = uv.min(0) - 0.02, uv.max(0) + 0.02
        mine = [st for st in stems if lo[0] <= st[0][0] <= hi[0] and lo[1] <= st[0][1] <= hi[1]]
        vext = max(hi[1] - lo[1] - 0.04, 1e-3)
        splines.append((poly, hgt, mine or stems, vext))
    tpb = len(lib[0][2])
    blades_total = int(prm["max_tri_ratio"] * len(T)) // tpb
    wts = np.array([h * max(polylen(p), h * 0.3) for p, h, _, _ in splines])
    share = np.maximum(1, np.round(blades_total * wts / max(wts.sum(), 1e-9)).astype(int))
    while share.sum() > blades_total and share.max() > 1:
        share[share.argmax()] -= 1
    V, UV, F, disks = [], [], [], []
    wind = np.array([math.cos(math.radians(prm["wind_dir_deg"])), math.sin(math.radians(prm["wind_dir_deg"])), 0])
    nf = prm["disk_faces"]
    for (poly, hgt, cstems, vext), nblades in zip(splines, share):
        L = polylen(poly)
        ndisks = -(-int(nblades) // nf)
        left = int(nblades)
        for _ in range(ndisks):
            t = rng.beta(prm["clump"], prm["clump"])
            c, tan = sample_polyline(poly, t)
            side = np.array([-tan[1], tan[0], 0.0])
            if np.linalg.norm(side) < 1e-6: side = np.array([0, 1.0, 0])
            side /= np.linalg.norm(side)
            j = prm["lateral_jitter"] * max(L, hgt * 0.5)
            c = c + side * rng.uniform(-j, j) + tan * rng.uniform(-j, j) * 0.5
            disks.append(c)
            rot0 = rng.uniform(0, 2 * math.pi)
            for f in range(min(nf, left)):
                left -= 1
                ang = rot0 + (f + 0.5) * 2 * math.pi / nf
                # triangle-fan face centroid sits at 2/3 radius
                rad = max(prm["disk_radius"], prm["disk_radius_frac"] * L)
                fc = c + np.array([math.cos(ang), math.sin(ang), 0]) * rad * rng.uniform(0.35, 1.0)
                fc += np.append(rng.uniform(-1, 1, 2) * prm["blade_offset"], 0)
                bv, bt, bf = lib[rng.integers(len(lib))]
                stem = np.array(cstems[rng.integers(len(cstems))])
                # blade height follows the traced stem's length on the card
                rel_len = np.clip((stem[-1][1] - stem[0][1]) / vext, prm["stem_height_floor"], 1.1)
                h = hgt * rel_len * rng.uniform(*prm["blade_height"]) * rng.uniform(*prm["scale_jitter"])
                lean = math.radians(rng.uniform(*prm["blade_lean_deg"]))
                yaw = rng.uniform(0, 2 * math.pi)
                M = (Matrix.Rotation(ang, 4, "Z") @ Matrix.Rotation(lean, 4, "Y")
                     @ Matrix.Rotation(yaw - ang, 4, "Z"))
                R = np.array(M.to_3x3())
                pts = (bv * h) @ R.T + fc
                # static wind: height-weighted bend with per-blade variation
                w = prm["wind_strength"] * (1 + rng.uniform(-1, 1) * prm["wind_variation"])
                rel = np.clip((pts[:, 2] - fc[2]) / max(h, 1e-6), 0, 1) ** 2
                pts = pts + np.outer(rel * w * h, wind)
                pts[:, 2] -= rel * (w * h) * 0.35 * rel
                b = len(V)
                V += pts.tolist()
                UV += [stem_uv(stem, tt).tolist() for tt in bt]
                F += [(a + b, c2 + b, e + b) for a, c2, e in bf]
    return V, UV, F, disks, len(splines)


def opaque_card_area(P, SUV, T, grid):
    """Card area x opaque fraction under each triangle (sampled on the 64^2 grid)."""
    G = np.asarray(grid, float)
    if G.size == 0:
        return 0.0
    bary = np.array([(a, b, 1 - a - b) for a in np.linspace(0.05, 0.9, 6)
                     for b in np.linspace(0.05, 0.9, 6) if a + b < 0.95])
    tot = 0.0
    for a, b, c in T:
        area = 0.5 * np.linalg.norm(np.cross(P[b] - P[a], P[c] - P[a]))
        uv = bary @ SUV[[a, b, c]]
        u = np.clip((uv[:, 0] % 1.0) * 64, 0, 63).astype(int)
        v = np.clip(((1 - uv[:, 1]) % 1.0) * 64, 0, 63).astype(int)  # GL -> DX rows
        tot += area * G[v, u].mean()
    return tot


def mesh_area(V, F):
    V = np.asarray(V, float); F = np.asarray(F, int)
    return float(0.5 * np.linalg.norm(np.cross(V[F[:, 1]] - V[F[:, 0]], V[F[:, 2]] - V[F[:, 0]]), axis=1).sum())


def vertex_normals(V, F):
    V = np.asarray(V, float); F = np.asarray(F, int)
    n = np.zeros_like(V)
    fn = np.cross(V[F[:, 1]] - V[F[:, 0]], V[F[:, 2]] - V[F[:, 0]])
    for k in range(3):
        np.add.at(n, F[:, k], fn)
    ln = np.linalg.norm(n, axis=1, keepdims=True)
    return n / np.where(ln > 0, ln, 1)


def write_obj(path, V, UV, F, comment, normals=True):
    """Plain triangle OBJ (Z up, NIF units, GL vt) - the plugin's input format.
    normals=False (flat tight cards) leaves vn out; the plugin then derives
    area-weighted vertex normals from the faces."""
    lines = ["# %s" % comment]
    lines += ["v %.2f %.2f %.2f" % tuple(v) for v in V]
    lines += ["vt %.4f %.4f" % tuple(t) for t in UV]
    if normals:
        lines += ["vn %.2f %.2f %.2f" % tuple(n) for n in vertex_normals(V, F)]
        lines += ["f %d/%d/%d %d/%d/%d %d/%d/%d" % (a + 1, a + 1, a + 1, b + 1, b + 1, b + 1, c + 1, c + 1, c + 1)
                  for a, b, c in F]
    else:
        lines += ["f %d/%d %d/%d %d/%d" % (a + 1, a + 1, b + 1, b + 1, c + 1, c + 1) for a, b, c in F]
    with open(path, "w", newline="\n") as f:
        f.write("\n".join(lines) + "\n")


# ---------------------------------------------------------------- blender io
def make_obj(name, V, F, UV=None, mat=None, smooth=False):
    me = bpy.data.meshes.new(name)
    me.from_pydata([tuple(v) for v in V], [], [tuple(f) for f in F])
    if UV is not None:
        uvl = me.uv_layers.new(name="UVMap")
        loops_uv = [UV[vi] for f in me.polygons for vi in f.vertices]
        uvl.data.foreach_set("uv", np.array(loops_uv, float).flatten())
    if smooth:
        me.shade_smooth()
    me.update()
    ob = bpy.data.objects.new(name, me)
    bpy.context.scene.collection.objects.link(ob)
    if mat:
        ob.data.materials.append(mat)
    return ob


def material(name, img, alpha=False):
    m = bpy.data.materials.new(name)
    m.use_nodes = True
    nt = m.node_tree
    bsdf = next(n for n in nt.nodes if n.type == "BSDF_PRINCIPLED")
    bsdf.inputs["Roughness"].default_value = 0.8
    tex = nt.nodes.new("ShaderNodeTexImage")
    tex.image = img
    nt.links.new(tex.outputs["Color"], bsdf.inputs["Base Color"])
    if alpha:
        nt.links.new(tex.outputs["Alpha"], bsdf.inputs["Alpha"])
        for attr, val in (("surface_render_method", "DITHERED"), ("blend_method", "CLIP")):
            try: setattr(m, attr, val)
            except Exception: pass
    m.use_backface_culling = False
    return m


def export(ob, path_noext):
    bpy.ops.object.select_all(action="DESELECT")
    ob.select_set(True)
    bpy.context.view_layer.objects.active = ob
    usd_ok = False
    try:
        bpy.ops.wm.usd_export(filepath=path_noext + ".usda", selected_objects_only=True,
                              export_materials=True, export_uvmaps=True, export_normals=True,
                              relative_paths=True)
        usd_ok = True
    except Exception as e:
        print("USD export failed:", e)
    return usd_ok


def render(path, orig, gen, span, engine):
    sc = bpy.context.scene
    sc.render.resolution_x, sc.render.resolution_y = 1600, 800
    sc.render.film_transparent = False
    eng = {"EEVEE": ("BLENDER_EEVEE", "BLENDER_EEVEE_NEXT"), "CYCLES": ("CYCLES",)}[engine]
    for e in eng:
        try: sc.render.engine = e; break
        except Exception: pass
    if sc.render.engine == "CYCLES":
        sc.cycles.samples = 64; sc.cycles.device = "CPU"
    w = span * 0.65
    for ob in (orig if isinstance(orig, list) else [orig]): ob.location.x = -w
    for ob in (gen if isinstance(gen, list) else [gen]): ob.location.x = w
    world = bpy.data.worlds.new("w"); sc.world = world
    world.use_nodes = True
    world.node_tree.nodes["Background"].inputs[0].default_value = (0.55, 0.65, 0.8, 1)
    world.node_tree.nodes["Background"].inputs[1].default_value = 0.6
    sun = bpy.data.objects.new("sun", bpy.data.lights.new("sun", "SUN"))
    sun.data.energy = 4; sun.rotation_euler = (math.radians(50), 0, math.radians(35))
    sc.collection.objects.link(sun)
    gm = bpy.data.materials.new("ground"); gm.use_nodes = True
    next(n for n in gm.node_tree.nodes if n.type == "BSDF_PRINCIPLED").inputs["Base Color"].default_value = (0.45, 0.4, 0.3, 1)
    g = make_obj("ground", [(-4 * span, -4 * span, -3.5), (4 * span, -4 * span, -3.5), (4 * span, 4 * span, -3.5), (-4 * span, 4 * span, -3.5)], [(0, 1, 2, 3)], mat=gm)
    cam = bpy.data.objects.new("cam", bpy.data.cameras.new("cam"))
    sc.collection.objects.link(cam); sc.camera = cam
    cam.data.lens = 50
    cam.data.clip_start = max(0.1, span * 0.01)
    cam.data.clip_end = span * 40
    d = span * 2.9
    cam.location = (0, -d, span * 0.75)
    tgt = Vector((0, 0, span * 0.25))
    cam.rotation_euler = (tgt - cam.location).to_track_quat("-Z", "Y").to_euler()
    sc.render.filepath = path
    try:
        bpy.ops.render.render(write_still=True)
    except Exception as e:
        print("render failed with", sc.render.engine, e)
        if sc.render.engine != "CYCLES":
            sc.render.engine = "CYCLES"; sc.cycles.samples = 32; sc.cycles.device = "CPU"
            bpy.ops.render.render(write_still=True)


EDITOR_SHAPES = ("visibilityeditormarker", "editormarker")

BLADE_CATEGORIES = ("grass",)


def category(nif):
    """Report category + recipe family from the NIF path."""
    n = nif.lower().replace("/", "\\")
    base = n.rsplit("\\", 1)[-1]
    if "\\grass\\" in n or "cattail" in base or "beachgrassbluff" in base:
        return "grass"
    if "\\trees\\" in n or "\\forest\\" in n:
        return "tree"
    if "fern" in base:
        return "fern"
    if "vine" in base or "creeper" in base or "seaweed" in base or "kelp" in base:
        return "vine"
    if any(k in base for k in ("shrub", "bush", "bramble", "hedge", "boxwood", "forsythia",
                               "creosote", "holly", "rose", "privet", "evergreen", "moss")):
        return "shrub"
    return "plant"


def shape_arrays(sh):
    P = np.array(sh["pos"], float)
    UV = np.array([(u, 1 - v) for u, v in sh["uv"]], float)  # DX -> GL v
    T = np.array(sh["tris"], int).reshape(-1, 3)
    return P, UV, T


def to_local(V, xf):
    """Root-space points -> the shape's own space (inverse of the composed transform)."""
    M = np.array(xf["m"], float).reshape(3, 3)
    t = np.array(xf["t"], float)
    return ((np.asarray(V, float) - t) @ np.linalg.inv(M).T).tolist()


def generate_shape(P, SUV, T, meta, prm):
    """Blade recipe + area match for one shape."""
    stems = meta["stems"]
    rng = np.random.default_rng(prm["seed"])
    lib = blade_library(rng, prm, 8)
    V, UV, F, disks, nclus = generate(P, SUV, T, stems, prm, rng, lib)
    target = prm["area_match"] * opaque_card_area(P, SUV, T, meta.get("alpha64", []))
    got = mesh_area(V, F) if F else 0.0
    wscale = 1.0
    if target > 0 and got > 0:
        wscale = float(np.clip(target / got, *prm["width_scale_range"]))
        p2 = dict(prm, blade_width_frac=[x * wscale for x in prm["blade_width_frac"]])
        rng = np.random.default_rng(prm["seed"])
        lib = blade_library(rng, p2, 8)
        V, UV, F, disks, nclus = generate(P, SUV, T, stems, p2, rng, lib)
    return V, UV, F


# ---------------------------------------------------------------- card recipe
def card_trace(P, SUV, T, tex, prm, rng):
    """Branch + solid leaf-cluster recipe for non-grass cards.

    Per card triangle, from the 64x64 opaque grid of its texture:
      * (nearly) fully opaque footprint -> the triangle is kept as solid geometry
        (trunks, bark, opaque atlas parts);
      * partly opaque -> traced stems inside it become branch ribbons, opaque
        cells become small leaf cards (the cell's own texture patch, jittered
        and tilted out of the card plane for volume);
      * empty -> dropped.
    Returns (V, UV, F, info) or (None, None, None, reason)."""
    G = np.asarray(tex["alpha64"], float)
    if G.size == 0:
        return None, None, None, "no alpha grid"
    N = G.shape[0]
    # skeleton branch segments (u0, v0, w0, u1, v1, w1), widths in UV units
    segl = []
    for st in tex.get("branches", []):
        for q in range(len(st) - 1):
            segl.append(list(st[q]) + list(st[q + 1]))
    SEG = np.array(segl, float).reshape(-1, 6)
    SMID = 0.5 * (SEG[:, 0:2] + SEG[:, 3:5])
    budget = int(prm["max_tri_ratio_cards"] * len(T))

    def opq(u, v):  # GL uv -> opaque fraction (texture wraps)
        c = np.floor(np.mod(u, 1.0) * N).astype(int) % N
        r = np.floor(np.mod(1.0 - v, 1.0) * N).astype(int) % N
        return G[r, c]

    # sparse textures (twigs, dead shrubs): branches only, leaf cards read as confetti
    leaves_on = prm["leaf_cards"] and tex["coverage"] >= prm["leaf_min_coverage"]
    bfrac = prm["branch_budget_frac"] if leaves_on else 1.0
    solid_V, solid_UV, solid_F = [], [], []
    leaves, branches = [], []   # leaves: (centre, du3, dv3, uv0, normal); branches: (pts3d, uvs)
    for a, b, c in T:
        pa, pb, pc = P[a], P[b], P[c]
        ua, ub, uc = SUV[a], SUV[b], SUV[c]
        e1u, e2u = ub - ua, uc - ua
        det = e1u[0] * e2u[1] - e1u[1] * e2u[0]
        n3 = np.cross(pb - pa, pc - pa)
        if abs(det) < 1e-9 or np.linalg.norm(n3) < 1e-9:
            continue
        nrm = n3 / np.linalg.norm(n3)
        # UV -> 3D affine: p = pa + J (uv - ua)
        inv = np.array([[e2u[1], -e2u[0]], [-e1u[1], e1u[0]]]) / det
        J = np.stack([pb - pa, pc - pa], 1) @ inv          # 3x2: columns dP/du, dP/dv
        lo = np.minimum(np.minimum(ua, ub), uc); hi = np.maximum(np.maximum(ua, ub), uc)
        ci = np.arange(np.floor(lo[0] * N), np.ceil(hi[0] * N))
        cj = np.arange(np.floor(lo[1] * N), np.ceil(hi[1] * N))
        if len(ci) * len(cj) > 40000:
            continue
        cu, cv = np.meshgrid((ci + 0.5) / N, (cj + 0.5) / N)
        cu, cv = cu.ravel(), cv.ravel()
        # barycentric inside test in UV
        l1 = ((cu - ua[0]) * e2u[1] - (cv - ua[1]) * e2u[0]) / det
        l2 = ((cv - ua[1]) * e1u[0] - (cu - ua[0]) * e1u[1]) / det
        inside = (l1 >= 0) & (l2 >= 0) & (l1 + l2 <= 1)
        cu, cv = cu[inside], cv[inside]
        if len(cu) == 0:  # sub-cell triangle: judge by corners + centroid
            su = np.array([ua[0], ub[0], uc[0], (ua[0] + ub[0] + uc[0]) / 3])
            sv = np.array([ua[1], ub[1], uc[1], (ua[1] + ub[1] + uc[1]) / 3])
            f = float(opq(su, sv).mean())
        else:
            f = float(opq(cu, cv).mean())
        if f >= prm["solid_thresh"]:
            base = len(solid_V)
            solid_V += [pa.tolist(), pb.tolist(), pc.tolist()]
            solid_UV += [ua.tolist(), ub.tolist(), uc.tolist()]
            solid_F.append((base, base + 1, base + 2))
            continue
        if f <= 0.02 or len(cu) == 0:
            continue
        o = opq(cu, cv)
        du3, dv3 = J[:, 0] / N, J[:, 1] / N
        for u0, v0, oo in zip(cu, cv, o):
            if leaves_on and oo >= prm["leaf_cell_min"]:
                ctr = pa + J @ (np.array([u0, v0]) - ua)
                leaves.append((ctr, du3, dv3, (u0, v0), nrm, oo))
        # branch segments whose midpoint lies in this triangle's UV footprint;
        # both ends go through this triangle's UV->3D map (no gaps at edges)
        if len(SEG):
            m1 = ((SMID[:, 0] - ua[0]) * e2u[1] - (SMID[:, 1] - ua[1]) * e2u[0]) / det
            m2 = ((SMID[:, 1] - ua[1]) * e1u[0] - (SMID[:, 0] - ua[0]) * e1u[1]) / det
            ins = np.nonzero((m1 >= 0) & (m2 >= 0) & (m1 + m2 <= 1))[0]
            juv = 0.5 * (np.linalg.norm(J[:, 0]) + np.linalg.norm(J[:, 1]))
            for q in ins:
                sg = SEG[q]
                p0 = pa + J @ (sg[0:2] - ua); p1 = pa + J @ (sg[3:5] - ua)
                branches.append((p0, p1, sg[0:2], sg[3:5], sg[2] * juv, sg[5] * juv, nrm))

    used = len(solid_F)
    left = budget - used
    if left < 0:
        return None, None, None, "opaque part alone exceeds %dx" % prm["max_tri_ratio_cards"]
    btris = 2 * len(branches)
    if btris > left * bfrac:
        # keep the longest segments (main branches); drop fine twig ends
        lens = [float(np.linalg.norm(b[1] - b[0])) for b in branches]
        order = np.argsort(lens)[::-1]
        nkeep = int(left * bfrac) // 2
        tot = sum(lens)
        kept = [branches[i] for i in order[:nkeep]]
        acc = 2 * len(kept)
        dropped = 1 - sum(lens[i] for i in order[:nkeep]) / max(tot, 1e-9)
        if dropped > prm["max_branch_drop"]:
            return None, None, None, "branch network needs %.0fx (would drop %.0f%% of it)" % (
                (used + btris) / max(len(T), 1), 100 * dropped)
        branches, btris = kept, acc
    lt = 2 * len(leaves)
    keep = min(1.0, (left - btris) / max(lt, 1))
    if leaves and keep < prm["min_leaf_keep"]:
        return None, None, None, "needs %.0fx for the leaf cover (keep %.2f < %.2f)" % (
            (used + btris + lt) / max(len(T), 1), keep, prm["min_leaf_keep"])
    if not branches and not (leaves and keep > 0):
        # only solid copies of near-opaque triangles: that just drops the alpha
        # test and fills up to 5% holes -- not a foliage conversion, leave it
        return None, None, None, "effectively opaque card (no branches/leaves to build); left alone"
    V, UV, F = list(solid_V), list(solid_UV), list(solid_F)
    grow = 1.0 / np.sqrt(max(keep, 1e-3))
    tilt = math.radians(prm["leaf_tilt_deg"])
    for ctr, du3, dv3, (u0, v0), nrm, oo in leaves:
        if rng.random() > keep:
            continue
        sc = prm["leaf_scale"] * grow * rng.uniform(0.8, 1.2)
        # tilt the leaf out of the card plane about a random in-plane axis
        ax = du3 / (np.linalg.norm(du3) + 1e-9)
        ang = rng.uniform(0, 2 * math.pi)
        ay = np.cross(nrm, ax)
        axis = math.cos(ang) * ax + math.sin(ang) * ay
        R = np.array(Matrix.Rotation(rng.uniform(-tilt, tilt), 3, Vector(axis.tolist())))
        c3 = ctr + nrm * rng.uniform(-1, 1) * prm["leaf_depth_jitter"] * np.linalg.norm(du3) * N / 8
        corners, cuv = [], []
        hu, hv = 0.5 * sc, 0.5 * sc
        for su, sv in ((0.0, -hv * 1.25), (hu * 1.1, 0.0), (0.0, hv * 1.25), (-hu * 1.1, 0.0)):  # leaf-shaped rhombus
            corners.append((c3 + R @ (du3 * su + dv3 * sv)).tolist())
            cuv.append((u0 + su / N, v0 + sv / N))
        b = len(V)
        V += corners; UV += cuv
        F += [(b, b + 1, b + 2), (b, b + 2, b + 3)]
    for p0, p1, uv0, uv1, w0, w1, nrm in branches:
        d = p1 - p0
        ln = np.linalg.norm(d)
        if ln < 1e-6:
            continue
        dn = d / ln
        side = np.cross(dn, nrm)
        sl = np.linalg.norm(side)
        side = side / sl if sl > 1e-9 else np.array([1.0, 0, 0])
        h0 = max(prm["branch_min_width"], 0.5 * w0 * prm["branch_width_scale"])
        h1 = max(prm["branch_min_width"], 0.5 * w1 * prm["branch_width_scale"])
        a0 = p0 - dn * h0; a1 = p1 + dn * h1   # overlap the joints
        b = len(V)
        V += [(a0 - side * h0).tolist(), (a0 + side * h0).tolist(),
              (a1 - side * h1).tolist(), (a1 + side * h1).tolist()]
        UV += [uv0.tolist(), uv0.tolist(), uv1.tolist(), uv1.tolist()]
        F += [(b, b + 1, b + 3), (b, b + 3, b + 2)]
    info = dict(solid_tris=len(solid_F), leaves=len(leaves), branch_tris=btris,
                leaf_keep=round(keep, 2))
    return V, UV, F, info


# ---------------------------------------------------------------- branch tubes (opt-in)
def card_components(T):
    """Card triangles grouped into connected cards (shared vertex indices)."""
    parent = {}

    def f(x):
        while parent.setdefault(x, x) != x:
            parent[x] = parent[parent[x]]; x = parent[x]
        return x
    for a, b, c in T:
        parent[f(b)] = f(a); parent[f(c)] = f(a)
    groups = {}
    for i, (a, b, c) in enumerate(T):
        groups.setdefault(f(a), []).append(i)
    return list(groups.values())


def branch_tubes(P, SUV, T, tex, prm):
    """Opt-in branch recipe v2: connected 4-sided tubes along the alpha
    skeleton of each card.

    Near-opaque card triangles are kept as solid triangles (trunks). Every
    skeleton polyline is mapped into each card whose UV footprint holds it --
    per card (not per triangle), so a path runs continuously across the
    card's quad diagonal -- through the containing triangle's UV->3D map.
    Tubes follow the path points, share rings at every interior point,
    and take their radius from the stroke width (distance transform) scaled
    to the card. Returns (V, UV, F, info) or (None, None, None, reason)."""
    G = np.asarray(tex["alpha64"], float)
    N = G.shape[0]
    budget = int(prm["max_tri_ratio_cards"] * len(T))
    paths = [np.array(pth, float) for pth in tex.get("branches", []) if len(pth) >= 2]

    def opq(u, v):
        c = np.floor(np.mod(u, 1.0) * N).astype(int) % N
        r = np.floor(np.mod(1.0 - v, 1.0) * N).astype(int) % N
        return G[r, c]

    V, UV, F = [], [], []
    solid = set()
    tri_maps = {}
    for ti, (a, b, c) in enumerate(T):
        pa, pb, pc = P[a], P[b], P[c]
        ua, ub, uc = SUV[a], SUV[b], SUV[c]
        e1u, e2u = ub - ua, uc - ua
        det = e1u[0] * e2u[1] - e1u[1] * e2u[0]
        n3 = np.cross(pb - pa, pc - pa)
        if abs(det) < 1e-9 or np.linalg.norm(n3) < 1e-9:
            continue
        inv = np.array([[e2u[1], -e2u[0]], [-e1u[1], e1u[0]]]) / det
        J = np.stack([pb - pa, pc - pa], 1) @ inv
        tri_maps[ti] = (ua, e1u, e2u, det, pa, J, n3 / np.linalg.norm(n3))
        su = np.array([ua[0], ub[0], uc[0], (ua[0] + ub[0] + uc[0]) / 3])
        sv = np.array([ua[1], ub[1], uc[1], (ua[1] + ub[1] + uc[1]) / 3])
        lo = np.minimum(np.minimum(ua, ub), uc); hi = np.maximum(np.maximum(ua, ub), uc)
        gu, gv = np.meshgrid(np.linspace(lo[0], hi[0], 6), np.linspace(lo[1], hi[1], 6))
        gu, gv = gu.ravel(), gv.ravel()
        l1 = ((gu - ua[0]) * e2u[1] - (gv - ua[1]) * e2u[0]) / det
        l2 = ((gv - ua[1]) * e1u[0] - (gu - ua[0]) * e1u[1]) / det
        ins = (l1 >= 0) & (l2 >= 0) & (l1 + l2 <= 1)
        vals = np.concatenate([opq(su, sv), opq(gu[ins], gv[ins])])
        if vals.mean() >= prm["solid_thresh"]:
            solid.add(ti)
            base = len(V)
            V += [pa.tolist(), pb.tolist(), pc.tolist()]
            UV += [ua.tolist(), ub.tolist(), uc.tolist()]
            F.append((base, base + 1, base + 2))
    tubes = []   # (pts3d (n,3), uvs (n,2), radius (n,), normal)
    for comp in card_components(T):
        tris = [ti for ti in comp if ti in tri_maps and ti not in solid]
        if not tris:
            continue
        for pth in paths:
            n = len(pth)
            owner = np.full(n, -1)
            for ti in tris:
                ua, e1u, e2u, det, pa, J, nrm = tri_maps[ti]
                l1 = ((pth[:, 0] - ua[0]) * e2u[1] - (pth[:, 1] - ua[1]) * e2u[0]) / det
                l2 = ((pth[:, 1] - ua[1]) * e1u[0] - (pth[:, 0] - ua[0]) * e1u[1]) / det
                ins = (l1 >= -1e-3) & (l2 >= -1e-3) & (l1 + l2 <= 1 + 1e-3) & (owner < 0)
                owner[ins] = ti
            k = 0
            while k < n:
                if owner[k] < 0:
                    k += 1; continue
                e = k
                while e + 1 < n and owner[e + 1] >= 0:
                    e += 1
                if e > k:
                    pts, rad = [], []
                    for q in range(k, e + 1):
                        ua, e1u, e2u, det, pa, J, nrm = tri_maps[owner[q]]
                        pts.append(pa + J @ (pth[q, :2] - ua))
                        juv = 0.5 * (np.linalg.norm(J[:, 0]) + np.linalg.norm(J[:, 1]))
                        rad.append(max(prm["branch_min_width"], 0.5 * pth[q, 2] * juv * prm["branch_width_scale"]))
                    tubes.append((np.array(pts), pth[k:e + 1, :2], np.array(rad), tri_maps[owner[k]][6]))
                k = e + 1
    sides = prm["tube_sides"]
    tube_tris = sum(2 * sides * (len(t[0]) - 1) for t in tubes)
    left = budget - len(F)
    dropped = 0.0
    if tube_tris > left:
        lens = [float(np.linalg.norm(np.diff(t[0], axis=0), axis=1).sum()) for t in tubes]
        order = np.argsort(lens)[::-1]
        kept, acc = [], 0
        for i in order:
            t2 = 2 * sides * (len(tubes[i][0]) - 1)
            if acc + t2 > left:
                continue
            kept.append(tubes[i]); acc += t2
        dropped = 1 - sum(lens[i] for i in range(len(tubes)) if any(tubes[i] is x for x in kept)) / max(sum(lens), 1e-9)
        tubes = kept
    for pts, uvs, rad, nrm in tubes:
        n = len(pts)
        base = len(V)
        for q in range(n):
            d = pts[min(q + 1, n - 1)] - pts[max(q - 1, 0)]
            ln = np.linalg.norm(d)
            d = d / ln if ln > 1e-9 else np.array([0.0, 0.0, 1.0])
            side = np.cross(d, nrm)
            sl = np.linalg.norm(side)
            side = side / sl if sl > 1e-9 else np.cross(d, [0.0, 0.0, 1.0])
            side = side / (np.linalg.norm(side) + 1e-12)
            up = np.cross(side, d)
            for j in range(sides):
                ang = 2 * math.pi * j / sides
                V.append((pts[q] + rad[q] * (math.cos(ang) * side + math.sin(ang) * up)).tolist())
                UV.append(uvs[q].tolist())
        for q in range(n - 1):
            for j in range(sides):
                a0 = base + q * sides + j; a1 = base + q * sides + (j + 1) % sides
                b0 = a0 + sides; b1 = a1 + sides
                F += [(a0, a1, b1), (a0, b1, b0)]
    info = dict(solid_tris=len(solid), tubes=len(tubes), tube_tris=len(F) - len(solid),
                branch_length_dropped=round(dropped, 2))
    if not tubes and not solid:
        return None, None, None, "no branches"
    return V, UV, F, info


# ---------------------------------------------------------------- tight cards
def tight_cards(P, SUV, T, tex, prm, grid_div=1):
    """Leafy-card recipe: keep the card's own texture and alpha test, but trim
    each card triangle to rectangles around its opaque cells (runs of cells
    merged into rectangles). The quads lie in the card plane with the card's
    UVs, so the look is unchanged while the empty, alpha-tested area -- the
    ray cost -- is mostly removed. Returns V, UV, F, info."""
    if tex.get("mask256"):
        G = np.unpackbits(np.array([bytearray.fromhex(r) for r in tex["mask256"]], np.uint8), axis=1).astype(bool)
    else:
        G = np.asarray(tex["alpha64"], float) > prm["tight_cell_min"]
    if grid_div > 1:
        n = G.shape[0] // grid_div
        G = G.reshape(n, grid_div, n, grid_div).any((1, 3))
    N = G.shape[0]
    V, UV, F = [], [], []
    card_area = kept_area = 0.0
    for a, b, c in T:
        pa, pb, pc = P[a], P[b], P[c]
        ua, ub, uc = SUV[a], SUV[b], SUV[c]
        e1u, e2u = ub - ua, uc - ua
        det = e1u[0] * e2u[1] - e1u[1] * e2u[0]
        area = 0.5 * np.linalg.norm(np.cross(pb - pa, pc - pa))
        card_area += area
        if abs(det) < 1e-9 or area < 1e-9:
            continue
        inv = np.array([[e2u[1], -e2u[0]], [-e1u[1], e1u[0]]]) / det
        J = np.stack([pb - pa, pc - pa], 1) @ inv
        lo = np.minimum(np.minimum(ua, ub), uc); hi = np.maximum(np.maximum(ua, ub), uc)
        i0, i1 = int(np.floor(lo[0] * N)), int(np.ceil(hi[0] * N))
        j0, j1 = int(np.floor(lo[1] * N)), int(np.ceil(hi[1] * N))
        if (i1 - i0) * (j1 - j0) > 65536:
            continue
        if i1 <= i0 or j1 <= j0:
            continue
        ci = np.arange(i0, i1); cj = np.arange(j0, j1)
        cu, cv = np.meshgrid((ci + 0.5) / N, (cj + 0.5) / N)   # rows = v (GL), cols = u
        l1 = ((cu - ua[0]) * e2u[1] - (cv - ua[1]) * e2u[0]) / det
        l2 = ((cv - ua[1]) * e1u[0] - (cu - ua[0]) * e1u[1]) / det
        inside = (l1 >= -0.02) & (l2 >= -0.02) & (l1 + l2 <= 1.02)
        col = np.mod(ci, N)
        row = np.mod(N - 1 - cj, N)         # GL v up -> grid rows top->bottom
        occ = inside & G[np.ix_(row, col)]
        if not occ.any():
            continue
        tri_uv_area = abs(det) * 0.5
        # rows of runs -> rectangles, merged down while the run is identical
        open_runs = {}
        rects = []
        for y in range(occ.shape[0]):
            runs, x = [], 0
            while x < occ.shape[1]:
                if occ[y, x]:
                    x2 = x
                    while x2 + 1 < occ.shape[1] and occ[y, x2 + 1]:
                        x2 += 1
                    runs.append((x, x2)); x = x2 + 1
                else:
                    x += 1
            nxt = {}
            for r_ in runs:
                if r_ in open_runs:
                    nxt[r_] = open_runs.pop(r_)
                else:
                    nxt[r_] = y
            for r_, y0 in open_runs.items():
                rects.append((r_[0], r_[1], y0, y - 1))
            open_runs = nxt
        for r_, y0 in open_runs.items():
            rects.append((r_[0], r_[1], y0, occ.shape[0] - 1))
        for x0, x1, y0, y1 in rects:
            u0, u1 = (i0 + x0) / N, (i0 + x1 + 1) / N
            v0, v1 = (j0 + y0) / N, (j0 + y1 + 1) / N
            quv = [(u0, v0), (u1, v0), (u1, v1), (u0, v1)]
            base = len(V)
            for q in quv:
                V.append((pa + J @ (np.array(q) - ua)).tolist())
                UV.append(q)
            F += [(base, base + 1, base + 2), (base, base + 2, base + 3)]
            kept_area += area * ((u1 - u0) * (v1 - v0)) / tri_uv_area
    info = dict(alpha_area_before=round(card_area, 1), alpha_area_after=round(kept_area, 1),
                transparent_removed=round(1 - kept_area / max(card_area, 1e-9), 3) if card_area else 0.0)
    return V, UV, F, info


# ---------------------------------------------------------------- per NIF
def run_one(d, o, prm0, summary, index_lines):
    bpy.ops.wm.read_factory_settings(use_empty=True)
    name = os.path.basename(d.rstrip("\\/"))
    meta = json.load(open(os.path.join(d, "mesh.json")))
    prm = resolve_params(prm0, name)
    cat = category(meta["nif"])
    textures = meta.get("textures") or {}
    nif_key = norm_model_path(meta["nif"])
    bad = next((p for p in prm.get("skip_looks_bad", []) if p in name), None)
    shapes_out, skipped_shapes, gen_objs, orig_objs = [], [], [], []
    src_tris = gen_tris = 0
    for k, sh in enumerate(meta["shapes"]):
        sname = sh["name"]
        why = None
        tex = textures.get(sh.get("tex")) if sh.get("tex") else None
        if sname.lower().split(":")[0] in EDITOR_SHAPES or not sh["tris"]:
            continue
        if not sh["alpha_test"]:
            why = "opaque shape (kept)"
        elif sh["effect"] or sh["skinned"] or sh.get("alpha_blend"):
            why = "effect/skinned/blended shape"
        elif not tex:
            why = "texture missing"
        mode, recipe, tinfo = "opaque", None, None
        force_tight = False
        if why is None:
            smeta = dict(diffuse=sh.get("diffuse"), coverage=tex["coverage"],
                         card_flatness=sh["card_flatness"], stems=tex["stems"], alpha64=tex["alpha64"],
                         thickness_px=tex.get("thickness_px", 0))
            P, SUV, T = shape_arrays(sh)
            sp = dict(prm, seed=prm["seed"] + k)
            if bad:
                why = "family looked bad with solid recipes ('%s')" % bad
            elif cat in BLADE_CATEGORIES:
                why = skip_reason(smeta, name, prm)
                if why is None:
                    V, UV, F = generate_shape(P, SUV, T, smeta, sp)
                    recipe = "blades"
                    if not F:
                        why = "no blades generated"
            elif o.get("recipe") == "branches":
                # opt-in branch-tube variant (evaluation only, not the default)
                why = card_skip_reason(smeta, name, prm)
                if why is None:
                    V, UV, F, info = branch_tubes(P, SUV, T, tex, sp)
                    recipe = "branches"
                    if V is None:
                        why = info
                    elif not F:
                        why = "nothing opaque"
            else:
                # default for every non-grass card: tight alpha cards (exact look)
                why = "cards use the tight recipe by default"
                force_tight = True
            # fallback for everything the solid recipes cannot do (leafy cards,
            # hedges, vines, litter, over-budget twigs): tight alpha cards
            if why and tex["coverage"] < prm["tight_max_coverage"]:
                solid_why = why
                for div in (1, 2, 4):
                    V, UV, F, tinfo = tight_cards(P, SUV, T, tex, prm, div)
                    if len(F) <= prm["tight_hard_ratio"] * len(T) or div == 4:
                        break
                if F and tinfo["transparent_removed"] > 0.0 and (
                        force_tight or tinfo["transparent_removed"] >= prm["tight_min_removed"]):
                    why, mode, recipe = None, "alpha", "tight"
                    if not force_tight:
                        tinfo["solid_recipe_skipped"] = solid_why
                    tinfo["grid"] = (256 if tex.get("mask256") else 64) // div
                    tinfo["over_soft_cap"] = len(F) > prm["tight_soft_ratio"] * len(T)
                elif F:
                    why = solid_why + "; tight cards remove only %.0f%% transparent area" % (
                        100 * tinfo["transparent_removed"])
            elif why:
                why += " (texture %.0f%% opaque: nothing to gain)" % (100 * tex["coverage"])
        if why:
            skipped_shapes.append(dict(shape=sname, reason=why))
            continue
        ratio = len(F) / max(len(T), 1)
        stem_rel = os.path.splitext(meta["nif"])[0] + ("" if k == 0 else "__%d" % k)
        comment = "foliage_mesher %s shape '%s' recipe %s tris %d (source %d)" % (
            meta["nif"], sname, "blades" if cat in BLADE_CATEGORIES else "cards", len(F), len(T))
        if o["staging"]:
            dkey = (sh["fp"], norm_tex_path(sh.get("diffuse") or ""), mode)
            if dkey in DEDUPE:
                stem_rel = DEDUPE[dkey]     # identical card geometry + texture: share the file
            else:
                DEDUPE[dkey] = stem_rel
                dst = os.path.join(o["staging"], stem_rel.replace("\\", os.sep))
                os.makedirs(os.path.dirname(dst), exist_ok=True)
                write_obj(dst + ".obj", to_local(V, sh["xf"]), UV, F, comment, normals=(mode != "alpha"))
            dds_rel = "-"
            if mode == "opaque":
                tdir = os.path.join(o["staging"], "textures")
                os.makedirs(tdir, exist_ok=True)
                tdst = os.path.join(tdir, sh["tex"] + ".dds")
                if not os.path.exists(tdst):
                    shutil.copyfile(os.path.join(d, "tex_%s.dds" % sh["tex"]), tdst)
                dds_rel = "textures\\" + sh["tex"] + ".dds"
            texn = norm_tex_path(sh.get("diffuse") or "")
            uv_ = str(sh.get("used_verts", len(sh["lpos"])))
            index_lines.append("|".join([nif_key, sname.lower(), uv_, str(len(T)), sh["fp"], texn,
                                         stem_rel + ".obj", dds_rel, "-1", mode]))
            # precombine segments = LOD bands of this shape: band 0 carries the
            # whole override, the other bands are dropped (covered by band 0)
            for bd in sh.get("bands", []):
                index_lines.append("|".join([nif_key, sname.lower(), str(bd["verts"]), str(bd["count"]),
                                             bd["fp"], texn, stem_rel + ".obj", dds_rel,
                                             str(bd["band"]), mode]))
        src_tris += len(T); gen_tris += len(F)
        shapes_out.append(dict(shape=sname, recipe=recipe, mode=mode, source_tris=len(T), generated_tris=len(F),
                               ratio=round(ratio, 1), tight=tinfo))
        if o["render"]:
            if mode == "alpha":
                img = bpy.data.images.load(os.path.join(d, "tex_%s_diffuse.png" % sh["tex"]))
                gen_objs.append(make_obj("%s_gen%d" % (name, k), V, F, UV, material("g%d" % k, img, alpha=True)))
            else:
                img = bpy.data.images.load(os.path.join(d, "tex_%s.png" % sh["tex"]))
                gen_objs.append(make_obj("%s_gen%d" % (name, k), V, F, UV, material("g%d" % k, img), smooth=True))
    if not shapes_out:
        stats = dict(name=name, nif=meta["nif"], category=cat, skipped="; ".join(
            "%s: %s" % (x["shape"], x["reason"]) for x in skipped_shapes) or "no shapes",
            source_tris=sum(len(sh["tris"]) for sh in meta["shapes"]))
        json.dump(stats, open(os.path.join(d, "stats.json"), "w"), indent=1)
        print("SKIP", name, cat, stats["skipped"][:200])
        summary.append(stats)
        return
    stats = dict(name=name, nif=meta["nif"], category=cat, shapes=shapes_out, kept_shapes=skipped_shapes,
                 source_tris=src_tris, generated_tris=gen_tris, ratio=round(gen_tris / max(src_tris, 1), 1),
                 recipes=sorted({x["recipe"] for x in shapes_out}))
    json.dump(stats, open(os.path.join(d, "stats.json"), "w"), indent=1)
    print("STATS", json.dumps({k: v for k, v in stats.items() if k not in ("shapes", "kept_shapes")}))
    summary.append(stats)
    if o["render"]:
        allP = []
        for k, sh in enumerate(meta["shapes"]):
            if sh["name"].lower().split(":")[0] in EDITOR_SHAPES or not sh["tris"]:
                continue
            P, SUV, T = shape_arrays(sh)
            allP.append(P)
            dp = os.path.join(d, "tex_%s_diffuse.png" % sh["tex"]) if sh.get("tex") else None
            img = bpy.data.images.load(dp) if dp and os.path.exists(dp) else None
            orig_objs.append(make_obj("%s_card%d" % (name, k), P.tolist(), T.tolist(), SUV.tolist(),
                                      material("c%d" % k, img, alpha=sh["alpha_test"])))
        # shapes left alone (opaque, or kept as alpha cards) also appear on the generated side
        for k, sh in enumerate(meta["shapes"]):
            if any(x["shape"] == sh["name"] for x in skipped_shapes) and                     sh["name"].lower().split(":")[0] not in EDITOR_SHAPES and not sh["effect"]:
                P, SUV, T = shape_arrays(sh)
                dp = os.path.join(d, "tex_%s_diffuse.png" % sh["tex"]) if sh.get("tex") else None
                img = bpy.data.images.load(dp) if dp and os.path.exists(dp) else None
                gen_objs.append(make_obj("%s_kept%d" % (name, k), P.tolist(), T.tolist(), SUV.tolist(),
                                         material("k%d" % k, img, alpha=sh["alpha_test"])))
        A = np.concatenate(allP)
        span = float(max(np.ptp(A[:, 0]), np.ptp(A[:, 1]), np.ptp(A[:, 2])))
        render(os.path.join(d, "preview.png"), orig_objs, gen_objs, span, o["engine"])


DEDUPE = {}


def norm_model_path(pth):
    """Lower-case, backslashes, no leading data\\ or meshes\\ (TESModel paths are
    relative to Meshes). mesh_override.cpp NormModelPath() must match."""
    q = pth.lower().replace("/", "\\").lstrip("\\")
    for pre in ("data\\", "meshes\\"):
        if q.startswith(pre):
            q = q[len(pre):]
    return q


def norm_tex_path(pth):
    """Texture path after the last 'textures\\' (lower case). mesh_override.cpp matches."""
    q = pth.lower().replace("/", "\\")
    i = q.rfind("textures\\")
    return q[i + 9:] if i >= 0 else q.lstrip("\\")


def card_skip_reason(meta, name, prm):
    diffuse = (meta.get("diffuse") or "").lower()
    for pat in prm["card_skip_name_patterns"]:
        if pat in name or ("\\%s\\" % pat) in diffuse:
            return "name/texture folder matches '%s'" % pat
    if meta["coverage"] <= 0.0:
        return "texture alpha empty"
    if meta.get("thickness_px", 0) > prm["leafy_thickness_px"]:
        return "leafy card (thin-part thickness %.2f px > %.2f): the leaf recipe reads as confetti, kept as cards" % (
            meta["thickness_px"], prm["leafy_thickness_px"])
    if len(meta.get("alpha64", [])) == 0:
        return "no alpha grid"
    return None


def main():
    o = args()
    prm = json.load(open(o["params"]))
    if o["seed"] is not None:
        prm["seed"] = o["seed"]
    summary, index_lines = [], []
    for d in o["dirs"]:
        try:
            run_one(os.path.abspath(d), o, prm, summary, index_lines)
        except Exception as e:
            import traceback; traceback.print_exc()
            summary.append(dict(name=os.path.basename(d), error=str(e)))
    if o["staging"]:
        os.makedirs(o["staging"], exist_ok=True)
        json.dump(summary, open(os.path.join(o["staging"], "manifest.json"), "w"), indent=1)
        with open(os.path.join(o["staging"], "index.txt"), "w", newline="\n") as f:
            f.write("# v3: model path|shape name|used verts|tris|fingerprint|source diffuse|override obj|override dds or -|band (-1 whole, 0..2 LOD band)|mode (opaque|alpha)\n")
            f.write("\n".join(index_lines) + "\n")


main()
