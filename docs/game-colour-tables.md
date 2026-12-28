# The game's colour tables (2026-12-13)

Fallout 4's ImageSpace records name a colour look-up table (TX00), a 16x16x16 grid stored as a 256x16 strip: red across
a 16x16 tile, green down, blue picks the tile. The game's last full-screen pass (ISGammaLUT) applies it. The plugin
(`src/game_lut.cpp`) finds the tables in use, and `fo4_imagespace.remixfx.slang` applies them to Remix's picture.

## What the game does (1.11.240 code and memory)

The ImageSpaceManager (`ImageSpaceManager` in the address table) points at its blended data. In it:

| Offset | Contents |
|---|---|
| +0x130 | BSFixedString[4]: table paths, "" = no table in this slot (the game uses a neutral one) |
| +0x150 | float[4]: weights, sum 1 |
| +0x160 | NiTexture*[4] |
| +0x180 | BSGraphics::Texture*[4] |
| +0x1A0 | another block that replaces this one on loading screens; not used here |

- The sky update fills up to four slots: the current and the outgoing weather, each with the two nearest times of day.
  Interiors use the cell's ImageSpace with weight 1; room bounds blend two.
- The pixel shader (Shaders011.fxp, the only one with four 3D textures): `c = pow(color, 1/2.2)`, then the weighted sum
  of `table.Sample(c * 15/16 + 1/32)`, shown as it is. It runs after the tone mapping, the cinematic values, the tint
  and the fade.
- `LUT_CW_ClearDAY` is the outdoor table of nearly all Commonwealth weathers at every hour, night and rain included.
  Diamond City's weathers and the Museum of Freedom have none. The Red Rocket cave and most buildings have their own.

1.10.163 and 1.10.984: the same offsets, confirmed in their code on 2026-12-22. The pass that applies the tables (vtable
slot 7 of `BSImagespaceShaderGammaCorrectLUT`; 1.11.240 0x21AA3A0, 1.10.984 0x204D200, 1.10.163 0x2805EE0) reads the
weights at +0x150 to +0x15C and the textures at +0x180 to +0x198 in all three. The plugin also checks the block every
frame: readable, each name empty or a `.dds` path, each weight 0 to 1, sum 1. If that fails for
30 frames it uses no table and logs `[ColourTables] SKIP` with what it read.

## What the plugin does

1. At load, before Remix loads its effects: reads the ImageSpace group of every plugin file in `Data`, collects the
   table paths, reads them (loose files first, then archives) and writes
   `<game>\remix-shaders\fo4_imagespace\colour_tables.dds`: 128 strips, strip 0 neutral. The file is only rewritten
   when its contents change. It is written with the option off too, because the effect does not load without it.
2. Every frame: `__fo4.lut.slots`, four numbers, each 2 x strip + weight (row and weight in one number, so they always
   arrive together), `__fo4.lut.strength` and `__fo4.lut.brightness`. "0 0 0 0" = no table.
3. The effect looks the picture up in each strip and blends by weight. Without a table, or at strength 0, the step is
   skipped and the picture is exactly what it was.

A table that is named but cannot be read counts as neutral and is logged. Of the base game and its DLCs' 43 names, 37
exist; the other 6 are not in the archives either. More than 127 tables (mods): the rest is neutral, logged.

## Brightness: only a quarter of it

The tables do two things: richer colours, and more contrast (darker shadows, brighter light parts). They were made for
the game's picture, whose shadows are brighter than Remix's. In full, the cave's median brightness falls from 11 to 2
(the original has 15) and the Sanctuary night's from 36 to 28 (original 35), of 255. So the effect keeps the table's colour and
moves the brightness only `ColourTableBrightness` of the way. 1 = the game's table unchanged.

Simulated on 24 pairs of original and path-traced captures, each with the table the game uses there. Brightness distance
to the original (0 to 255, lower is better):

| | noon | low sun | dusk | night | interior | cave | mean |
|---|---|---|---|---|---|---|---|
| no table | 20.3 | 10.1 | 18.7 | 9.7 | 23.1 | 11.5 | 15.6 |
| whole table | 31.0 | 18.9 | 15.4 | 14.6 | 24.6 | 20.8 | 20.9 |
| brightness 0.25, tone curve as shipped (anchor 0.45) | 21.6 | 11.1 | 17.6 | 10.3 | 23.5 | 13.7 | 16.3 |
| brightness 0.25, anchor 0.25 | 20.0 | 9.4 | 17.8 | 10.3 | 23.1 | 13.8 | 15.7 |

Saturation error (0 = as the original): noon -0.058 without a table, 0.000 with it at anchor 0.25; low sun
-0.118 and -0.066; night -0.031 and -0.003; dusk and the cave end up too colourful, +0.024 to +0.116 and -0.118 to
+0.113. `rtx-remix/colorgrade/FO4.conf` uses anchor 0.25 since 2026-12-13, after a comparison in the game.

Tools and full output: `deploy/game-lut-20261213/` in the workspace; test route `deploy/testrun/routes/game-lut.txt`.

## Not proven yet

The plugin and effect have not run in the game. Open: the log lines on both game versions, the transition between
weathers, and the look of each scene.
