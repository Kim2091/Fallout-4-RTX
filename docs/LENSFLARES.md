# Lens flares

Fallout 4 gives a light a lens flare through its LIGH record's LENS (Fat Man: `ExplosionLightNuke01` ->
`WepNukeLensFlare`; also spotlights, candles, fires and plasma). A LENS is a list of sprites: texture, colour,
width, height, position along the line from the light through the screen centre, angular fade, opacity, flags.

The plugin (`src/lens_flares.cpp`, `[Effects] LensFlares`) indexes every LIGH that carries a LENS once the game
data is loaded, and each frame finds the lights in view that carry one: placed lights by their base LIGH, lights
from the engine's list (explosions, weapons) by radius and colour. Each source's intensity follows its light's
dimmer relative to the highest seen (an explosion's light fades out) and falls to zero at the LENS fade distance
(its scale times the light radius). The four strongest sources and up to 32 of their sprites go to the
`fo4_lensflare` RemixFx effect as `__fo4.lens.*` game values; the effect draws them additively after the tone
mapper and hides a source the scene covers (a 3x3 linear-depth test around it).

The sprite textures are the game's own: at start the plugin copies the 11 textures the vanilla LENS records use
from the game's archives into `remix-shaders/fo4_lensflare/`, where the effect's manifest names them. Nothing of
the game's is shipped. A sprite whose texture is not one of the 11 is skipped (logged as `[LensFlares]`).

Memory layout (1.11.240) is in the header comment of `src/lens_flares.cpp`. The sprite size and position
conventions are fitted to the game's frames (the effect's `size` parameter scales them).

Brightness: the effect's `strength` (4) was fitted to explosions. `[Effects] LensFlareStrength` (default 0.35,
live) multiplies every sprite's colour the plugin sends, so the flares show at about a third of that: a weapon
shot at night (a Tesla rifle's long streaks and star) no longer covers the screen. 1 is the earlier look, 0 hides
the flares while keeping the effect on.
