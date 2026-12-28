# foliage_mesher

Replaces FO4 alpha-tested grass and twig/dead-shrub cards with solid (no alpha test) geometry, and produces the files the plugin loads for `[Foliage] MeshOverrides`.
The generator is a headless-Blender rebuild of a friend's Cinema 4D recipe (`BeachGrassObj01.c4d`):

1. Each connected card cluster → its lowest-Z vertices → a bottom polyline (the "spline").
2. Helper disks are placed along the polyline at `t ~ Beta(clump, clump)`, which clumps them toward the midpoint, plus lateral jitter. Disk radius grows with the spline length.
3. Each disk face (`disk_faces`, default 8) gets one blade picked at random from a procedural library of tapered, curved, twisted strips. The blade gets a random outward lean, yaw, scale and offset.
4. A static wind bend displaces each blade along `wind_dir_deg`, weighted by height².
5. The disks are generator-only and are never exported.

**Colour.** `extract.py` traces the opaque stems in the card's own diffuse, from each stem base upward. Each blade is UV-mapped along one traced stem, so stem colour and seed heads come from the original texture. The UV has zero width across the blade: it follows the stem line. The texture is exported without alpha (transparent texels are filled with the nearest opaque colour, so mips never bleed black). The material is opaque and double-sided.

**Budget.** The triangle count is `max_tri_ratio` × the card's triangles: 40× by default, 20× for `beachgrass*` (`type_overrides`). The generator always fills the budget. Blades are shared across clusters by card area. Blade width is then scaled (clamped to `width_scale_range`) so the blade area approaches `area_match` × the cards' opaque area, which makes dense cards give broader blades.

**Skipped types stay alpha-tested cards; no override is written for them:**
- names or texture folders matching `skip_name_patterns` (debris, rubble, rocks, twigs, gravel);
- the leaf-litter textures in `skip_textures` (forestgrass01, prewarforestgrass01, gravel);
- textures with no real alpha cutout (opaque coverage 0 or ≥ `skip_min_opaque_coverage`);
- flat-lying cards (mean |n.z| > `skip_flatness`);
- textures with fewer than `min_stems` traced stems.

## Requirements
- Blender 5.2 (`C:\Program Files\Blender Foundation\Blender 5.2\blender.exe`). No add-ons.
- Python 3 with Pillow and numpy, for extraction (the BC7 decode goes through Pillow).

## Commands
```sh
# full batch: every vanilla landscape\grass NIF + grass-like plants (nif_list.txt)
./batch.sh                     # -> staging/MeshOverrides (+ batch.log, extract.log)

# single mesh with a preview render
python extract.py "C:/Games/Fallout 4/Data" out "meshes\landscape\grass\beachgrassobj01.nif"
"/c/Program Files/Blender Foundation/Blender 5.2/blender.exe" -b --factory-startup \
    --python generate.py -- out/beachgrassobj01 [more dirs...] [--staging staging/MeshOverrides] \
    [--params params.json] [--seed 7] [--no-render] [--engine CYCLES]
```

## Game install (plugin side)
Copy `staging/MeshOverrides` to `<Fallout 4>\Data\FO4Remix\MeshOverrides`. Then set `[Foliage] MeshOverrides=1`, or use the dev-menu toggle "Foliage: solid blade meshes" and then Re-resolve materials.

`index.txt` (v3) has one row per generated shape, plus one row per LOD band of `BSMeshLODTriShape` shapes: `model path|shape name|used verts|tris|fingerprint|source diffuse|override obj|override dds or -|band|mode`.

- **Geometry.** OBJs are in raw shape-local NIF units, Z up, with GL `vt`.
- **Modes.**
  - `opaque`: solid blades or branches, with an alpha-free albedo in `textures/`.
  - `alpha`: tight cards that keep the card's own texture and alpha test (no dds).

**LOD bands and precombines.** The three `BSMeshLODTriShape` sizes partition the triangle list into consecutive segments; DeadShrub01, for example, splits 0/123/198. The engine's precombined `BSMergeInstancedTriShape` meshes draw exactly these segments, compacted, and instance each one per record. The plugin fingerprints every precombine segment:
- band 0 (the first non-empty segment) gets the whole override;
- later bands are dropped, because band 0's override already covers them.

**Matching** (`src/mesh_override.cpp`). It also requires equal used-vertex/triangle counts and an equal source diffuse. Anything unmatched or ambiguous keeps its card.
1. `path`: the owning reference → base form → model `.nif`, plus the shape name.
2. `fp`: an order-independent fingerprint of the live geometry (used-vertex count, index count, quantised AABB, UV bounds and sums), for engine grass and shapes without a form.
3. `seg`: precombine segments, matched by fingerprint against the band rows.

There is no shape-name fallback, because names repeat across NIFs.

**Log lines** (grep `[MeshOverride]`):
- `indexed … row(s)` and `loaded=…`
- `match=path|fp|seg nif=… shape=… tris=… band=… mode=…`, once per unique shape
- `census nif=… shape=… verts=… tris=… tex=… fp=… alphaTest=… alphaBlend=… [precombineSegment=1] reason=no-index|no-form|fp-mismatch|count-mismatch (row wants ...)|tex-mismatch (row wants ...)|ambiguous|alpha-blended|override did not load`, once per unconverted alpha shape. Hand-made `loose-path` / `loose-fp` rows (docs/mesh-overrides.md) can sit in `index.txt` or any other `*.txt` beside it
- `summary …` every 600 frames
- `census-top #n instances=…` every 1800 frames (top 20)

## Recipes
- **grass** (`landscape\grass`, cattails, beach-grass bluffs): blades, 40× (beach 20×).
- **branch tubes** (opt-in only, `--recipe branches`; not in the shipped staging): connected four-sided tubes along the alpha skeleton of each card, mapped per card (so they run across the quad diagonal), with their radius taken from the stroke width. Near-opaque triangles stay solid. On the contact sheet it still loses too much twig detail at 20×, so it is not the default. The round-2 ribbon version looked broken in game.
- **every non-grass alpha-tested shape (default)**, including twig shrubs and bare trees, as well as leafy shrubs, hedges, vines, creepers, cedars, ferns, saplings, holly, forsythia, leaf piles, canopies, fungal clusters, litter): tight cards.
  - Each card triangle is cut down to rectangles around the texels that pass the alpha test, on a 256² mask, with runs merged into rectangles. The quads keep the card's plane, UVs, texture and alpha test, so the look is unchanged and only empty alpha-tested area is removed.
  - The grid coarsens to 128² or 64² when the result would exceed `tight_hard_ratio` (60×). `stats.json` reports `transparent_removed` and whether the result went over the 20× soft cap.
- **Left alone:** shapes whose texture is ≥ 90% opaque (nothing to gain), and opaque, effect or skinned shapes. They are listed in `manifest.json`.

## Outputs (`out/<name>/`)
| file | what |
|---|---|
| `<name>_blades.usda` (+ `textures/albedo.png`) | Z-up, NIF units (metersPerUnit=1 means 1 unit = 1 NIF unit), UsdPreviewSurface, opacity 1, doubleSided |
| `<name>_blades.obj` | all shapes combined |
| `albedo.png` / `albedo.dds` | alpha-free, colour-dilated diffuse (512²) |
| `preview.png` | Eevee render: original cards (left) vs generated blades (right) |
| `stats.json` | triangle counts, ratio, width scale, skip reason |

Committed: the previews, stats, `out/contact_sheet.png`, `staging/MeshOverrides/index.txt` and `manifest.json`.

## Known gaps
- **Leafy clumps:** meadow-style clumps read thinner than the cards, even at 40×.
- **Lawn colour:** lawn grass comes out paler than the cards.
- **Cattail heads:** missing (only blades are generated).
- **Leafy cards** use tight alpha cards, which remove only part of the empty area on densely scattered leaf textures (see `transparent_removed` per shape). They stay alpha-tested.
- **Twig density:** twig shrubs at 20× lose their finest twig ends, so they look a little sparser than the cards.
- **Segment matching not verified in game:** precombine segment matching assumes the engine keeps the source vertex data (positions and UVs) unchanged. The census shows `precombineSegment=1 reason=no-form` if it does not.
