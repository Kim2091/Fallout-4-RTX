# Materials: what makes cloth, metal, wood and stone differ

Every opaque surface goes to Remix with its colour, roughness and reflection from the game's own material. On top of that the plugin
sends what kind of surface it is. Everything is read from the running game, so replaced materials and those of mods get it too.

| Surface | What it gets |
| --- | --- |
| Paint, varnish, wax, glaze, plastic, wet stone, shell | A clear, thin layer on top (coat). On most of them only the parts the game draws glossy get it, so worn and dirty parts stay dull |
| Cloth, sacks, carpets, curtains, bedding, fur, moss | A soft sheen towards the edge (fuzz), in the colour of the cloth's own picture |
| Brass, copper, gold | Their colour in the reflection and at the edge |
| Other metal | The colour of its picture at the edge, if that is warm (rust, bronze); paint is left out |
| Every solid surface | A rough diffuse: concrete, plaster, bare wood and soil look flat and dry, as rough as the game says they are |

Skin, hair, eyes, water and glass have their own handling and get none of this.

## How a surface is recognised

`src/material_table.h` picks a class with the list in `Data\FO4Remix\Materials` (`00-base.txt`). A rule can look at:

1. **The template** the material file names (`root = `), such as `template/ClothTemplate_Wool_Wet.bgsm`. About half of the game's material
   files name one. It is read at `Layout::BSLightingShaderProperty::kRootName`, checked in 1.10.163 and 1.11.240. If something there does
   not look like a material file, the plugin stops using it and says so once in the log.
2. **The environment map** (`env = `): a bronze, copper or gold one tells the metal, one named "dielectric" is lacquer or plastic.
3. **Flags and numbers** (`when = `): metal, decal, see-through, cut-out, smoothness.
4. **Names** of the texture, the material file, the model and the shape.

The game's templates are not always right (a pipe uses the wool one), so in the list the names of well-known things come first, then the
template, then the environment map.

An environment map alone does not make a metal: bark, boulders and wet things have one too. A surface is a metal only if its class is called
`metal.` something, and it is tinted at the edge only if at least 5 % of its picture is drawn as metal.

The rest comes from the material's own pictures (`src/material_signals.h`). 16 x 16 texels of the colour and the smoothness picture are read
back once per picture (`src/picture_colour.h`); the first surface that shows one waits a few frames for them. The cloth's colour includes the
game's palettes and tints. The rough diffuse is 1 minus the mean smoothness; terrain, which mixes several layers, takes a fixed 0.7.

## Painted things: the row of the palette

Wood trim, bricks, metal panels, vehicles and much clutter have a gray texture and take their colour from a palette. The gray picks the
column. The row is `GrayscaleToPaletteScale - 1 + red of the vertex colour`, so the game can give every vertex its own row. When it merges
objects into one piece it writes each part's scale into the red of that part's vertices, or keeps it in the part's placement record, whose
17th value the vertex shader multiplies the vertex colour with.

Remix gets one finished texture per material. `[Materials] PaletteRowsPerPart` therefore sorts the triangles of a mesh into groups
(`src/palette_row_groups.h`):

- A triangle takes the row of its middle corner. Rows that look the same (mean difference under 2 %) are one group. A mesh has at most 6
  groups, and a row without a group of its own goes to the one that looks nearest. No triangle is left out.
- A piece of a merged object with one row takes that row's textures. It stays one object with the same mesh key.
- A mesh that mixes rows itself goes to Remix as one mesh with a surface for each group. It moves, bends and hides as one object, it keeps the
  key of the whole shape, and a mesh replacement still replaces all of it.
- Colour and gloss textures are shared between all meshes that use the same picture, palette and row.
- Hair, skin, faces, landscape and effects are left as they were. So are swaying trees and the few merged pieces whose finished vertices are
  read back from the game: they take their most common row.

Where the row runs smoothly over a shape (tanks, dirt, clothes) the groups show as steps. Compared with the game's own calculation on the
vanilla models this is closer than one row, and in nearly all cases closer than tinting the vertices.

## Settings

In `[Materials]` of `FO4RemixPlugin.ini` and in the settings menu:

- `SurfaceLayers=1` ("Realistic materials"): one switch for all of it.
- `DiffuseRoughness=1.0` ("Dry look of rough surfaces"): 0 = off, 1 = as rough as the game says.
- `PaletteRowsPerPart=1` ("Painted parts keep their own colour"): 0 = the whole mesh takes its most common row. Log: `[PaletteRows]`.
- `MaterialTableLog=1`: one log line per material with its class, the rule that decided and the values sent.

## Rules of your own

Put a text file such as `90-user.txt` into `Data\FO4Remix\Materials`. Its rules are tried before the game's list, and they still count with
`SurfaceLayers=0`. Example:

```
format = 1

[class cloth.mine]
fuzz       = 0.40 0.55
fuzz.color = albedo 1

[rule my-coat]
class = cloth.mine
tex   = mymod\coat
```

`fuzz.color = albedo 1` takes the picture's colour; without it the sheen is white. Class `none` keeps every layer off. For a metal, name the
class `metal.` something, with `metal.tint = r g b` for the edge, or without it to take the colour of the picture.
