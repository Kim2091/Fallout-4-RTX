#pragma once

// The game's lens flares ([Effects] LensFlares): lights whose LIGH names a LENS record get the game's flare
// sprites, drawn by the fo4_lensflare RemixFx effect (rtx-remix/remix-shaders). See docs/LENSFLARES.md.

#include <vector>

struct ExtractedLight;

namespace LensFlares {
    // Writes the flare sprite textures from the game's archives into fo4_lensflare/ next to the effect,
    // where the effect's manifest names them. Call once at startup, before the renderer loads its effects.
    void WriteTextures();

    // Game thread, once per frame with the light snapshot: finds the lights in view that carry a flare and
    // publishes the __fo4.lens.* game values the effect reads. Clears them when there is none.
    void Update(const std::vector<ExtractedLight>& lights);
}
