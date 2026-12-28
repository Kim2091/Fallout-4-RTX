# Mesh LOD distances (`[GameSideOverrides] MeshLodDistanceScale`)

Objects in the loaded cells change their level of detail as the player moves. Each change makes Remix see
different geometry, so merged BLAS buckets go dirty and rebuild on the CPU. A real 5080 log showed
`merged dirty: geometry 1474-2467` per 300 frames while moving and `mergeInstancesIntoBlas` spikes up to 7.8 ms.
`MeshLodDistanceScale` pushes the game's switch distances out while the game's raster is suppressed, so these
switches happen farther away, where fewer objects are still drawn.

Code: `src/mesh_lod_distance.{h,cpp}`, the table map and logic in `src/mesh_lod_distance_math.h`, test
`tests/mesh_lod_distance`. Address table feature `MeshLod`. Research scripts: `deploy/meshlod-20261219/re/` in the
project folder (`lodmap.py` prints the table map from an exe).

## What the game does

Both supported builds do the same; 1.11.240 addresses first, 1.10.163 in brackets (RVAs, image base 0x140000000).

- **Settings** (all `:Display`, in Fallout4.ini): `fMeshLODLevel1FadeDist` 3500, `fMeshLODLevel2FadeDist` 2000,
  `fMeshLODLevel1FadeTreeDistance` 2844, `fMeshLODLevel2FadeTreeDistance` 2048, `fInteriorMeshLODLevel1FadeDist`
  2600, `fInteriorMeshLODLevel2FadeDist` 1950, `fMeshLODFadeScalar` 1.0.
- **The filler** `MeshLodFade_Update` 0x217E780 [0x27D2240], a leaf function: writes scalar x each setting into a
  48-float table `MeshLodFadeTable` 0x3E5DD20 [0x6721948], then four fade timing globals. Called only from renderer
  setup 0x2180DF0 [0x27D4F90] and the display-settings apply 0xB08270 [0xBC3910], which are also the only other
  readers of `fMeshLODFadeScalar`. So changing a setting in memory does nothing until one of those runs.
- **The table**: four rows of 12 (exterior level 1, exterior level 2, interior level 1, interior level 2), one entry
  per fade-node kind, entry 4 = trees. Exterior row 0 entry 11 is -1; entries 11 of the other rows are never
  written; interior level-2 entry 8 takes the exterior level-2 value. The map is identical in both builds (1.11.240
  is SIMD code, 1.10.163 scalar; `lodmap.py` runs both symbolically).
- **The level pick** `BSFadeNode_UpdateLodLevel` 0x217DA80 [0x27D1660], per fade node per frame from the scene
  walk: beyond the level-1 distance -> level 1, between the two -> level 2, within the level-2 distance -> level 3.
  With mesh LOD switched off in the game it uses 3. The node keeps its level at +0x11E, the previous one at +0x11F,
  the fade state at +0x11D.
- **What a level means** (1.11.240): `BSMeshLODTriShape` vtable slot 57 (0x2243810) reads its fade node's level and
  draws `sum(lodSize[0..level-1])` indices (0x2243780). Level 3 = the whole index buffer (full detail), level 1 =
  only the first part. During a cross-fade it also draws the next part.

So the level-2 distance is the full-detail range and the level-1 distance the reduced-detail range. Setting a
distance to 0 would put everything at level 1 (coarsest); the option never goes below the game's values.

## What the plugin does

- Once per Present: reads the table. The first time it holds data, checks its shape (entry 11 = -1, every distance
  a positive number, entries from one setting equal) and, when the settings can be read through the
  `IniOverrides` feature, that it equals scalar x settings. Any mismatch turns the feature off for the session with
  a log line; nothing is written.
- While scene suppression is live and the scale is above 1: every distance entry = the game's value x scale.
  An entry that no longer holds what the plugin wrote was written by the game again (display settings applied, a
  per-entry setter, another mod); its new value becomes the game's value and is scaled again.
- 30 frames after suppression ends (raster view, boot, loading screens), and when the scale goes back to 1: the
  game's values are written back.
- **Why write the table, not call the filler:** the filler also rewrites four fade timing globals and is the
  game's code for its own threads. Writing the 44 scaled floats gives the same table without that. Each entry is
  an aligned 4-byte float, so the fade-node update, which reads it during the scene walk, sees either the old or
  the new value; a frame with a mix picks some levels one frame early or late, as the game's own refill does.
- Settings are never touched, so nothing reaches Fallout4.ini or Fallout4Prefs.ini.
- **Level counter:** `BSFadeNode_UpdateLodLevel` is hooked (whatever the scale) to count level changes: two byte
  reads per call and one relaxed atomic add per change. If the hook cannot be placed (another mod owns the site),
  the scale still works and the log says so.

## Default 4 and the trade-off

- At x4 the exterior full-detail range is 8000 units (about 2 cells) and the reduced range 14000; trees 8192 /
  11376; interiors 7800 / 10400, so almost no interior switches at all.
- Why not a small value like 2: the number of switches per metre walked grows with the ring's circumference, so
  pushing a ring out only helps where fewer objects are still drawn. Small objects fade out on their own (by size)
  well before 8000 units, while at 2000-4000 most are still drawn, so x4 should put both rings where mainly large
  objects remain (expected, not measured: the counter below shows it). Values of 8 and up put them past the loaded
  5x5 grid, so almost nothing switches.
- Cost: objects keep their full-detail index ranges farther out, so Remix holds and traces more triangles (more
  VRAM, slightly more BLAS build on first sight, slightly more trace work, more alpha-tested foliage). The game's
  own raster of that geometry is suppressed while the option is live, so the game's GPU cost does not grow;
  its CPU cost (culling, render passes) does not depend on the level.
- 1 = vanilla. The dev menu (Game side overrides > Full-detail distance) changes it live.

## Log lines

At start:

```
[MeshLod] table at 0x... (RVA 0x03E5DD20), MeshLodDistanceScale=4.00 (used x4.00; applied only while the game's raster is suppressed), level counter on
```

When the game has filled the table:

```
[MeshLod] table matches the game's settings (fMeshLODFadeScalar 1.000, Level1/2FadeDist 3500/2000, tree 2844/2048, interior 2600/1950)
[MeshLod] game distances: exterior full detail within 2000, reduced within 3500; trees 2048 / 2844; interior 1950 / 2600 (game units; a cell is 4096)
[MeshLod] applied x4.00; table read back: exterior full detail within 8000, reduced within 14000; trees 8192 / 11376; interior 7800 / 10400
```

Every 300 frames:

```
[MeshLod] (last 300 frames) LOD level changes=N (to finer N, to coarser N) | scale x4.00 applied, live 300/300 frames, game rewrites 0
```

Also: `the game wrote N of its LOD distances again ...` (display settings applied; up to 20 per session),
`restored the game's distances; table read back: ...`, and `off: ...` lines naming why the feature stopped.

## Testing from logs

Two runs of the same route, one with `MeshLodDistanceScale=1`, one with 4 (or 8):

- Plugin log: `[MeshLod] LOD level changes` per 300 frames should drop with the scale.
- Runtime log (`remix-dxvk.log`): `[AccelMem] ... merged dirty: ... geometry N` per window, `[AccelDirty]` (meshes
  that dirtied merged buckets, reason column "geometry"), and `[PerfCpu]` `prep.mergeInstancesIntoBlas` p50 / max
  should drop. VRAM (`[VRAM]` plugin lines) and GPU frame time may rise a little.
- The fade-node counter counts every level change, also of nodes whose meshes have no LOD parts, so it is an upper
  bound on the switches Remix sees; the runtime's geometry-dirty count is the number that matters.
