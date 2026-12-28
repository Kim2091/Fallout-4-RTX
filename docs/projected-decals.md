# Projected decals

Blood, bullet holes and scorch marks from fights, and the placed puddles, moss, rust, stains and leaves, are not shapes in Fallout 4. The game
projects each one through a box onto whatever lies in it, in a pass of its own picture. Remix never sees that pass, so the plugin makes the
decals itself (`src/projected_decals.cpp`).

## How it works

1. **The game's list.** The main scene node lists every living decal. A decal enters when it is made and leaves when it is destroyed.
   The camera does not matter, and neither does the game's own pass, which `[GameSide] SkipDecalPass` leaves out. The plugin looks at
   the list every 8 frames.
2. **The surfaces.** The plugin keeps a compact copy (positions, normals, triangles) of each solid, still surface it sends to Remix. Equal
   shapes share one copy, and all of them together stay under 384 MB. This covers objects, merged buildings and terrain, and also what mods
   and the plugin's own replacement meshes add.
3. **The cut.** A worker clips the triangles in a decal's box (`src/decal_cut.h`, tested by `tests/decal_cut`), gives them the decal's
   texture coordinates, and fades them where the surface turns away from the decal, with the game's own limits.
4. **The decal.** The piece goes to Remix once, 0.1 units above the surface. After that it costs the plugin nothing until something
   under it changes.

## What happens when

| Case | What you see |
|---|---|
| The surface is not loaded yet | Nothing. The decal is cut when the surface arrives |
| The surface is replaced or removed | The old piece stays until the new one is ready, or goes if nothing is left |
| A thing under it starts to move | That thing loses its part of the decal |
| The decal belongs to a door or another moving thing | Not shown yet; the log counts them |
| You look away | It stays, so mirrors and bounced light keep it |
| More than `MaxShown` | The farthest ones are left out |
| A Remix mod replaces the mesh below | The decal keeps the shape of the original: the plugin cannot see a mesh that is replaced inside Remix |
| Distant detail | None: decals lie on the full world only |

## Material

Colour and opacity, normal map, and the specular and gloss map come from the decal's own texture set. The smoothness is used as it is, so
puddles are wet. Half of the specular level is an ordinary surface (4 % reflection straight on). A decal gives no light. Decals that only darken
in the game are drawn as ordinary see-through layers, and the log counts them. The height map of a decal is not used.

## Safety

- The list is read under the game's own lock. If the lock is taken, the plugin tries again 8 frames later instead of waiting. A read
  that fails is caught, and the lock is always given back.
- The list keeps its decals alive while the lock is held. The plugin takes its own reference on the textures there, and gives it back on
  the game thread when the decal goes.
- Nothing is read during a load screen. A load drops all decals and surfaces, and cuts that are still running are thrown away.

## Places in the game's memory

The scene node is `ShadowSceneNodeSingleton` in the address tables. No function of the game is hooked or called.

| What | Place |
|---|---|
| Scene node: array, capacity, count, lock | +0x1D8, +0x1E0, +0x1E8, +0x1F0 |
| Decal: ten texture handles (0 colour, 1 normal, 7 specular and gloss) | +0x10 |
| Decal: three axes, middle, size, strength | +0x70, +0xA0, +0xB0, +0xC0 |
| Decal: on a moving thing, quarter of the texture, darkens only | +0xC4, +0xC6, +0xC8 |
| Texture handle: state, texture | +0x0C, +0x20 |

The same in 1.10.163, 1.10.984 and 1.11.240.

## The log

`[Decals]` writes at most every 10 seconds, and only when something changed: how many decals the game has, how many are shown, and why the
others are not; then the surfaces, the cuts and their times.
