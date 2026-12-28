#pragma once

// [Materials] PaletteGloss: the smoothness map of a grayscale-to-palette
// material.
//
// The game's palette texture carries a colour and, in its alpha, how glossy
// that colour is: bare metal shines, rust does not. The palette pixel shader
// multiplies the _s map's green (gloss) by that alpha. Materials made for it
// (Mr Handy, protectrons, turrets) have an _s map that is fully glossy
// everywhere, so without the alpha they come out as mirrors.
//
// The runtime has no input for this, so the plugin makes the product: an _s
// map with green x palette alpha, from the _s and diffuse files (GameFiles)
// on one worker thread. A drawable waits for it like for a texture that is
// still decoding, at most kWaitSeconds, then is submitted with the plain _s
// map. Palettes without alpha (hair, weapons, power armour, sidings) need no
// map and keep their own.

#include "bs_extraction.h"  // ExtractedTexture, TextureSupply

#include <array>
#include <cstdint>

class NiTexture;

namespace PaletteGloss {
    // Game thread. The hash of the combined map, 0 when the material keeps
    // its own _s map. `rowV` is the final palette row. *outPending is set
    // while the map is being made (retry next tick). supplyPixels: hand the
    // pixels to the submit through newTextures when the runtime does not hold
    // the texture yet. The palette must be decoded (SampleLookupColor == 0).
    uint64_t Resolve(NiTexture* specMap, NiTexture* diffuse, NiTexture* palette, float rowV,
                     bool supplyPixels, TextureSupply& newTextures, bool* outPending);
}
