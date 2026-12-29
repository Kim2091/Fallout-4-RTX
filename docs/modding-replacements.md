# Replacing meshes, materials and lights with Remix mods

Fallout 4 RTX sends every mesh, material and light to Remix with a **stable key**: a 64-bit number built from game
data (file paths, shape names, plugin names and form IDs). It is the same in every session, load order and game
version, so a Remix mod written against it keeps working after a restart. `[Replacements]` in `FO4RemixPlugin.ini`
turns the keys on (all three are on by default).

A Remix mod names its replacements by key, as 16 hex digits:

| Asset | Prim |
|---|---|
| mesh | `/RootNode/meshes/mesh_<KEY>` |
| material | `/RootNode/Looks/mat_<KEY>` |
| light | `/RootNode/lights/light_<KEY>` |

Mods go in `rtx-remix\mods\<your mod>\mod.usda` next to `Fallout4.exe`. Each mod has its own folder, so any number
of mods load side by side.

## Finding a key

- **In game:** look at the object, open the Remix menu (F8 or Alt+X), Host Settings tab, section *Replacements*, press **Log
  asset keys at the crosshair**. The prim names (`mesh_...`, `mat_...`, `light_...`) are copied to the clipboard, and
  `FO4RemixPlugin.log` gets lines like:
  ```
  [AssetKey] pick: object at 312 units (drawable 0x...): mesh_B869AD88B49D4A81 "meshes/landscape/plants/fern01.nif|fern01:0|0", mat_6A9474D3CF7EFDE1 "material|textures/landscape/plants/fern01_d.dds|textures/landscape/plants/fern01_n.dds|-"
  [AssetKey] pick: light at 540 units: light_67E6E264E6A0B5C4 "light|fallout4.esm|01a2b3" (hash light_...)
  ```
  The pick takes the nearest object whose bounds the view ray enters, and the light within 5 degrees of the view
  direction.
- **Every key:** set `[Replacements] LogAssetKeys=1` (also in the menu). Each new key is logged once:
  ```
  [AssetKey] mesh_B869AD88B49D4A81 "meshes/landscape/plants/fern01.nif|fern01:0|0" handle=0x... alias=0x...
  [AssetKey] mat_6A9474D3CF7EFDE1 "material|textures/.../fern01_d.dds|textures/.../fern01_n.dds|-" plugin material 0x...
  [AssetKey] light_67E6E264E6A0B5C4 "light|fallout4.esm|01a2b3" hash=0x...
  ```
- **Pieces your list misses:** with the same setting, a piece of a merged object that has the texture of a listed shape but matches no row is
  logged once as `[ShapeKeys] unnamed piece ...`, with its fingerprint, size, place and how the merged object was split.
- **Captures:** a Remix capture names meshes and materials by their keys, so a capture opened in the RTX Remix
  Toolkit already has the right prim names. This is the easiest way to author a replacement.
- **By hand:** the key is FNV-1a 64 of the name below, after lowercasing ASCII letters, turning `\` into `/` and
  runs of `/` into one (offset basis `0xCBF29CE484222325`, prime `0x100000001B3`; a result of 0 becomes 1). In Python:
  ```python
  import re

  def key(name):
      h = 0xCBF29CE484222325
      for b in re.sub("/+", "/", name.replace("\\", "/")).lower().encode():
          h = ((h ^ b) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
      return "%016X" % (h or 1)
  ```

## What the names are

**Meshes**
- A shape of a placed object: `<model path>|<shape name>|<shape index>`, for example
  `meshes/landscape/plants/fern01.nif|fern01:0|0`. The model is the base form's model as the winning plugin sets it.
  The shape index counts shapes with the same name before this one in the object's model; it is 0 unless names
  repeat.
- Everything else (precombined pieces, distant LOD, engine grass, actor parts, 1st-person parts):
  `geom|<16 hex>`, named by the mesh's content. These keys stay the same as long as the mesh data does; a mod that
  rebuilds precombines or edits the mesh changes them.
- Not keyed (hash only): skinned meshes, particles, meshes with animated alpha, water.
- A kit piece placed loose and the same piece inside a precombine have different keys (path vs `geom`), unless your
  mod ships a list of the shapes it replaces: see *Pieces of merged objects* below. Without a list, write both prims
  and reference the same asset from each.
- The hash the plugin used before stable keys stays an alias, so `mesh_<old hash>` replacements still match.

**Materials**
- `material|<diffuse>|<normal>|<smoothness>`, the material's texture files relative to Data, `-` for an empty slot:
  `material|textures/architecture/barn/barnwood01_d.dds|textures/architecture/barn/barnwood01_n.dds|textures/architecture/barn/barnwood01_s.dds`.
- One key covers every material with those three textures.
- Not keyed: materials whose diffuse has no file name (engine-made face textures, nameless textures), terrain,
  water and effect materials. They keep the runtime's content hash.
- Remix tries the key first, then the material's content hash, so `mat_<content hash>` replacements still match.
  Those hashes change every session for textures the plugin reads from the GPU, so use the key for new mods.

**Lights**
- A placed light (LIGH reference): `light|<plugin file>|<local form ID>`, for example `light|fallout4.esm|01a2b3`
  or `light|mymod.esp|000801`. The local form ID is the form ID without its load-order byte (6 hex digits; an ESL
  form keeps its low 3), so it does not change with the load order.
- A light inside a model (lamps on workshop objects, lights on actors and creatures):
  `light|<model path>|<light node name>|<index>`, or `light|<plugin file>|<base form local ID>|<light node name>|<index>`
  for an actor or an object without a model. A named light without an owner (Pip-Boy light, Power Armor lamp):
  `light|node|<light node name>`.
- Lights made at runtime (form IDs starting with FF) and unnamed lights without an owner have no key; they keep the
  plugin's light hash, which may change between sessions.
- Remix tries the key, then the light hash, so `light_<hash>` replacements still match.

## Pieces of merged objects

Most trees, bushes and kit pieces near settlements and in cities are merged into precombined meshes, and engine grass has
no model at all. A list in `Data\FO4Remix\ShapeKeys\<your mod>.txt` tells the plugin which model such a piece was made
from. It then gets the key of the loose object, so one replacement covers both.

1. Write a text file with one line per shape you replace, `model path|shape name|shape index`, as the key picker logs it.
2. Run `python tools/shape_keys/make_shape_keys.py "<Fallout 4>\Data" shapes.txt "<your mod>.txt"`.
3. Ship the result in `Data\FO4Remix\ShapeKeys\`, and the second list that the tool writes to the folder `PlacedShapes` beside the
   output's folder in `Data\FO4Remix\PlacedShapes\`. The second one finds the same shapes in baked meshes whose parts are already turned
   and moved to their place (`[Replacements] SplitPlacedShapes`). It works for scenery that a mod has baked again, as long as the model
   itself is unchanged.

Many plants and trees have distance levels, which the engine draws as separate pieces of a merged object, all at once
when you are near. The first one gets the normal key. The others get keys of their own, so that your replacement is not
drawn two or three times: `<model path>|<shape name>|<shape index>|band1` and `...|band2`. Hide those:

```usda
over "mesh_<key of the name with |band1>"
{
    over "mesh" (
        active = false
    )
    {
    }
}
```

The list names shapes by a fingerprint of the game's own geometry and by their diffuse texture. A mod that changes the
model needs its own list. The log says how many shapes each list names (`[ShapeKeys]`).

`geom` keys of merged pieces changed once with the version that added this: the engine fills merged pieces up with
unused triangles, which made the key of the same piece differ from one merged object to the next. They are left out now.

## Examples (`mod.usda`)

The keys below are the real keys of the example names; use the ones the game logs for your objects.

The mesh's points are in the shape's own space: FO4 units (1 unit is about 1.43 cm), Z up, the same coordinates as
the shape's vertices in the NIF without the shape's transform. A capture of the mesh shows the space.

```usda
#usda 1.0
(
    upAxis = "Z"
)

over "RootNode"
{
    over "meshes"
    {
        # meshes/landscape/plants/fern01.nif|fern01:0|0
        def Xform "mesh_B869AD88B49D4A81"
        {
            # Hides the original mesh. Without this the replacement draws next to it.
            over "mesh" (
                active = false
            )
            {
            }

            def Mesh "fern_hd"
            {
                uniform bool doubleSided = 1
                uniform token subdivisionScheme = "none"
                int[] faceVertexCounts = [3, 3]
                int[] faceVertexIndices = [0, 1, 2, 0, 2, 3]
                point3f[] points = [(-20, 0, 0), (20, 0, 0), (20, 0, 40), (-20, 0, 40)]
                normal3f[] normals = [(0, -1, 0), (0, -1, 0), (0, -1, 0), (0, -1, 0)] (
                    interpolation = "vertex"
                )
                texCoord2f[] primvars:st = [(0, 1), (1, 1), (1, 0), (0, 0)] (
                    interpolation = "vertex"
                )
                rel material:binding = </RootNode/Looks/mat_6A9474D3CF7EFDE1>
            }
        }
    }

    over "Looks"
    {
        # material|textures/landscape/plants/fern01_d.dds|textures/landscape/plants/fern01_n.dds|-
        # Also replaces this material on every other object that uses it.
        def Material "mat_6A9474D3CF7EFDE1"
        {
            token outputs:mdl:surface.connect = </RootNode/Looks/mat_6A9474D3CF7EFDE1/Shader.outputs:out>

            def Shader "Shader"
            {
                uniform token info:implementationSource = "sourceAsset"
                uniform asset info:mdl:sourceAsset = @AperturePBR_Opacity.mdl@
                uniform token info:mdl:sourceAsset:subIdentifier = "AperturePBR_Opacity"
                asset inputs:diffuse_texture = @./textures/fern01_hd_d.dds@ (
                    colorSpace = "auto"
                )
                float inputs:reflection_roughness_constant = 0.7
                token outputs:out
            }
        }
    }

    over "lights"
    {
        # light|fallout4.esm|01a2b3: warmer and brighter. Values not written here stay the game's.
        over "light_67E6E264E6A0B5C4"
        {
            color3f inputs:color = (1, 0.8, 0.6)
            float inputs:intensity = 2000
        }
    }
}
```

Normal, roughness and metal maps follow the RTX Remix Toolkit's texture rules; ingest them with the Toolkit.

## Light gobos

A gobo is a texture that a spot light projects, like a slide projector: window frames, blinds, fan blades, foliage
shadows. A Remix mod can add one to any spot light (a light with a cone) by overriding the light.

Gobos that Fallout 4 defines for its own spot lights (ceiling fans, some spotlights) are carried over on their own
(`[Lights] Gobos`, host settings "Game light gobos"). A mod override as below replaces or adds one.

1. **Make the mod folder:** `rtx-remix\mods\<your mod>\mod.usda` next to `Fallout4.exe`.
2. **Find the light's key:** look at the light, open the Remix menu (F8 or Alt+X), Host Settings tab, section
   *Replacements*, press **Log asset keys at the crosshair**. The `light_...` prim name is copied to the clipboard.
   Use this name, not the light debug view's "Initial Hash".
3. **Add the override** under `/RootNode/lights`. Write it as `over`, not `def`, and author only the gobo
   attributes. The light keeps its own position, cone, color and intensity.
4. **Add the texture:** a DDS file in the mod folder, for example `textures\window_gobo.dds`. 256 to 1024 pixels on a
   side, uncompressed RGBA with mip maps is safest. Black blocks the light, white passes it, colors tint it, and alpha
   is ignored. Fallout 4's own gobo textures sit inside BA2 archives; to use one, extract it to a DDS in your mod
   folder.
5. **Restart the game.**
6. **Check it:** Remix menu, *Lighting* > *Light Statistics*, turn on **Enable Debug Visualization** with **Show Cones
   and Gobos**, and hover the light. The tooltip shows **Gobo: Rendered** with a texture index, and a magenta frame
   shows where the texture lands. "Texture Index: None" means the texture was not found or not loaded.

```usda
#usda 1.0

over "RootNode"
{
    over "lights"
    {
        # The key copied by "Log asset keys at the crosshair".
        over "light_67E6E264E6A0B5C4"
        {
            asset inputs:shaping:gobo:file = @./textures/window_gobo.dds@
            float2 inputs:shaping:gobo:scale = (1, 1)
            float2 inputs:shaping:gobo:offset = (0, 0)
            float inputs:shaping:gobo:rotation = 0
            float inputs:shaping:gobo:fov = 0
        }
    }
}
```

| Attribute | Default | Meaning |
|---|---|---|
| `inputs:shaping:gobo:file` | none | The DDS texture, relative to `mod.usda`. |
| `inputs:shaping:gobo:scale` | (1, 1) | Above 1 makes the image smaller; negative mirrors it. Clamped to [-100, 100]. |
| `inputs:shaping:gobo:offset` | (0, 0) | Shifts the image, in texture widths and heights. Clamped to [-100, 100]. |
| `inputs:shaping:gobo:rotation` | 0 | Turns the image around the light's direction, in degrees. |
| `inputs:shaping:gobo:fov` | 0 | The angle the image spans, in degrees. 0 fills the cone (twice the cone angle). |

Only lights with a cone take a gobo; on a point light it is ignored. `rtx.lights.enableGobos` (menu: *Lighting* >
*Light Gobos*) turns all gobos off to compare. The full reference is `docs/LightGobos.md` in Remix Plus.

## MeshOverrides

The USD replacements above are the main way to replace meshes. For a quick change of geometry only, where the
shape keeps its own material, `[Foliage] MeshOverrides` swaps a shape's triangles for an `.obj` file, matched by a
one-line row in a text file. See [mesh-overrides.md](mesh-overrides.md).
