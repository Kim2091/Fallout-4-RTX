# MeshOverrides: quick geometry swaps

MeshOverrides swaps the geometry of a shape for an `.obj` file. The shape keeps its placements, its transforms and
(by default) its material; only the triangles change. You write one line of text per shape and drop the files in a
folder.

## Which route to use

**Remix USD replacements are the main way to replace assets.** They are described in
[modding-replacements.md](modding-replacements.md). Use them unless you have a reason not to:

| | Remix USD replacement | MeshOverride |
|---|---|---|
| What it replaces | meshes, materials and lights | the geometry of one shape |
| Materials | can bring its own | keeps the shape's material (`keep`), or an opaque diffuse only (`opaque`) |
| Authoring | RTX Remix Toolkit, or a `mod.usda` by hand | an `.obj` export and one text line |
| Several mods | one folder per mod under `rtx-remix\mods` | one shared folder; each mod ships its own `.txt` |
| Changes while the game runs | reloads | needs a game restart |
| Shapes inside precombines | by the key of the loose object with a ShapeKeys list, or by their `geom|...` key | alpha-tested pieces only, by fingerprint |

A MeshOverride is the quick route when only the geometry changes and the shape's own textures should stay: a
higher-poly plant, a fixed mesh, a card turned into real blades. Anything that needs new textures, new material
settings or more than one material is a USD replacement.

MeshOverrides started as the output format of `tools/foliage_mesher`, the plugin's own grass generator. Its
`index.txt` rows match strictly and are not meant to be written by hand. This page is about the hand-made rows.

## Turning it on

- `FO4RemixPlugin.ini`: `[Foliage] MeshOverrides=1` (default 0).
- Or in game: Remix menu (F8 or Alt+X), Host Settings tab, section *Grass and terrain*, **Foliage: solid blade
  meshes**, then **Re-resolve materials** (section *Materials*) so objects already on screen pick it up.

Keep `[Replacements] StableMeshKeys=1` (the default) so that the in-game key picker below shows the model path and
shape name.

## Files

Everything goes in one folder, as loose files (the plugin does not read BA2 archives here):

```
<Fallout 4>\Data\FO4Remix\MeshOverrides\
    index.txt            the generator's rows (leave it alone)
    MyMod.txt            your rows
    MyMod\fern01.obj     your meshes
    MyMod\fern01.dds     optional, opaque mode only
```

The plugin reads `index.txt` first, then every other `*.txt` directly in that folder in name order (case does not
matter). Files in subfolders are not read as row files. Give your rows file your mod's name so it does not clash
with other mods.

## Writing rows

One row per line, fields separated by `|`, with no spaces around the `|` (spaces at the end of a line are fine).
Lines starting with `#` and empty lines are skipped. File paths are relative to the `MeshOverrides` folder; `/` and
`\` both work.

```
# by the stable mesh key: loose-path | model path | shape name | shape index or * | obj | dds or - | mode
loose-path|meshes/landscape/plants/fern01.nif|fern01:0|0|MyMod/fern01.obj|-|keep

# by fingerprint (engine grass, precombined pieces): loose-fp | fp | obj | dds or - | mode
loose-fp|4e17ad41c8646fa0|MyMod/bramble01.obj|-|keep
```

### loose-path: by model path and shape name

For a shape of a placed object (anything with a base form and a model), alpha-tested or opaque.

- **model path**: the `.nif` as the object's base form names it. Case does not matter, and a leading `meshes/` or
  `data/meshes/` may be there or not. Must end in `.nif`.
- **shape name**: the shape's name inside the NIF, as the key picker logs it. Case does not matter.
- **shape index**: `0` unless the NIF has several shapes with the same name; then it counts them (0, 1, 2...).
  `*` matches every shape of that name in the model.

No vertex count, fingerprint or texture check is done, so the row keeps working if another mod edits the NIF, as
long as the path and shape name stay the same.

A loose-path row never matches a piece inside a precombine: the precombine has no model path. If the same object
is both placed loose and precombined in your area, add a `loose-fp` row for the precombined piece as well.

### loose-fp: by fingerprint

For shapes that have no model path: engine grass and pieces inside a precombine. Only shapes with alpha testing on
and alpha blending off are matched this way.

- **fp**: the `fp=` value of the shape's `[MeshOverride] census` line in `FO4RemixPlugin.log` (16 hex digits).

The fingerprint is computed from the mesh data itself (counts, bounds, UVs). It changes when anything changes the
source mesh: a mod that edits the grass or plant NIF, a rebuilt precombine. Take the fingerprint with the same mods
installed as the people who will use your override.

A precombined piece can show up in several census lines with `precombineSegment=1`, one per LOD band of the
source shape, each with its own `fp=`. Each band is matched on its own; a band without a row keeps its original
geometry.

### Mode

- `keep` (or `alpha`): the shape keeps its whole material: textures, normal map, alpha test and its one- or
  two-sidedness. Your obj's UVs must fit the shape's own textures. The dds field is ignored; write `-`.
- `opaque`: alpha testing off, the normal, specular and height maps are dropped (they belong to the old UV layout),
  and the mesh is drawn two-sided. If you give a dds it becomes the diffuse; with `-` the shape keeps its own
  diffuse. Alpha blending is not turned off, so an alpha-blended shape stays see-through; use `keep` for those.

### When several rows fit

The plugin checks loose-path rows first, then loose-fp rows, then the generator's rows. Among loose-path rows for
the same shape, a row with the exact shape index wins over a `*` row. Otherwise the first row read wins (`index.txt`
first, then the other files in name order, top to bottom).

## Step by step

1. Turn the feature on (above).
2. **Find the shape.** In game, look at the object, open the Remix menu, Host Settings tab, section
   *Replacements*, press **Log asset keys at the crosshair**. `FO4RemixPlugin.log` gets a line like
   ```
   [AssetKey] pick: object at 312 units (drawable 0x...): mesh_B869AD88B49D4A81 "meshes/landscape/plants/fern01.nif|fern01:0|0", ...
   ```
   The quoted part is model path, shape name and shape index: copy them into a `loose-path` row.
   For engine grass or a precombined piece the pick shows `geom|...` instead. Find the shape's
   `[MeshOverride] census` line (by its `tex=`, `verts=` and `tris=`) and copy its `fp=` into a `loose-fp` row.
3. **Make the mesh.** Import the NIF (for example with PyNifly in Blender), edit the shape, and export it as OBJ:
   Z up, Y forward, scale 1, with normals and UVs. The positions must be in the shape's own space, the same numbers
   as the shape's vertices in the NIF (FO4 units, 1 unit is about 1.43 cm), without the shape's transform; the
   plugin places the result with the shape's own transform, as it did the original.
4. **Install it.** Put the obj (and dds, for `opaque`) under `Data\FO4Remix\MeshOverrides` and the row in your
   `.txt` there.
5. **Start the game and check the log** (below). Rows are read once per game start, so restart after editing a row
   or an obj.

## The OBJ file

- Read: `v x y z`, `vt u v`, `vn x y z` and `f` lines. Everything else (`o`, `g`, `s`, `usemtl`, `mtllib`, comments)
  is ignored, so one obj holds one mesh with one material.
- Faces: triangles, quads and larger polygons (split as a fan, so keep polygons convex), with corners written as
  `v/vt/vn`, `v//vn`, `v/vt` or `v`. Negative (relative) indices work.
- UVs use the usual OBJ convention (v up); the plugin flips them for the game.
- Normals: export them. If the file has no `vn` lines at all, smooth normals are made from the faces. If it has
  some, a corner written without one gets a normal pointing straight up (+Z).
- Vertex colours are not read; the mesh is drawn with white vertex colour.
- The whole file fails to load (`failed to load` in the log, the shape keeps its own mesh) if a face has fewer than
  three corners, a face corner is not a number, a face uses a vertex that does not exist, or there are no faces.

## The DDS file (opaque mode only)

- Uncompressed 32-bit RGBA with the classic (DX9) header, red in the first byte (R8G8B8A8). Block-compressed (BC1 to
  BC7) files, files with the DX10 header and BGRA files are refused.
- Up to 8192 pixels on a side. Mip maps are optional, but every mip level the header declares must be in the file.
- Read as sRGB colour. Alpha is ignored; the surface is fully opaque.
- With texconv, for example: `texconv -f R8G8B8A8_UNORM -dx9 -m 0 fern01.png`.
- A refused file logs `[MeshOverride] ...dds: not an uncompressed 32-bit RGBA DDS -- the shape keeps its own
  diffuse`. The mesh is still swapped.

## Checking the log

All lines are in `FO4RemixPlugin.log` and start with `[MeshOverride]`.

| Line | Meaning |
|---|---|
| `indexed N row(s) (... hand-made: A loose-path keys over B NIFs, C loose-fp) from ... (MyMod.txt=2)` | Rows read, per file. A file missing from the list had no readable rows. |
| `MyMod.txt line 3 skipped: <why>` | A row the plugin could not read: wrong field count, not a `.nif`, bad index, bad fingerprint, unknown mode. The first 32 are logged. |
| `failed to load <obj>` | The obj could not be opened or parsed (see *The OBJ file*). |
| `loaded=N failed=M (of K index rows)` | Loading finished. |
| `match=loose-path nif=... shape="..." index=0 ... override=... (MyMod.txt:2)` | A shape matched, with the row that matched it. Logged once per shape. |
| `census nif=... shape="..." ... fp=... reason=...` | A shape that was looked at and not replaced, once per shape. |
| `summary ... used path=.. fp=.. seg=.. ... miss=..` | Every 600 frames. loose-path matches count under `path`, loose-fp under `fp`, or `seg` for precombined pieces. |
| `census-top` | Every 1800 frames, the 20 unreplaced shapes with the most instances. |

The same counters are in the Remix menu, Host Settings tab, section *Statistics*, row **Mesh overrides**.

Census reasons for hand-made rows:

- `loose-path: model listed, shape name "x" not`: a row names this model, but not this shape. Check the spelling
  against the key picker. Other shapes of a model you listed show up here too; that is harmless.
- `loose-path: shape index N not listed for this shape`: the name matches, the index does not. Use the index from
  the key picker, or `*`.
- `override did not load: <obj>`: the row matched, but its obj failed to load.

Census lines are only written for shapes the plugin looks at: every alpha-tested or alpha-blended static shape, plus
the opaque shapes of models that a loose-path row names. An opaque shape of a model no row names gets no line.

## What cannot be overridden

- Skinned meshes (actors, creatures, anything with bones), 1st-person meshes, effects, decals, water, terrain and
  meshes with animated alpha.
- Opaque or alpha-blended pieces inside a precombine (loose-fp only takes alpha-tested ones).
- Precombines that the plugin draws from the engine's own baked geometry (`[MergeBake]`): their vertices are
  already in world space, so no fingerprint matches.
- In both modes the material's UV offset and scale are not applied to the obj's UVs. Most shapes have none.
- One mesh per shape: an obj cannot add material slots or split a shape into parts with different materials.
- No reload while the game runs.
