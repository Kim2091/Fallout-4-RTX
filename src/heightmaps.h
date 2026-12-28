#pragma once

// [Displacement] height maps for the runtime's parallax displacement (POM).
//
// Fallout 4 draws no parallax, so the plugin finds a height map path per
// material and reads the file itself (GameFiles: loose files, then BA2
// archives). Sources, first found wins:
//   1. the name of a parallax lighting material's height texture
//      (BSLightingShaderMaterialParallax / ParallaxOcc),
//   2. the BGSM file's displacement texture (BGSM versions 1 and 2),
//   3. texture set slot 3, unless the material comes from a BGSM file or
//      uses the slot as a grayscale palette (shader flags 1, bits 4 and 5),
//   4. the sidecar <diffuse base>_h.dds next to the diffuse, where the base
//      is the diffuse path without its "_d.dds" (or ".dds") ending. Only a
//      loose file or one from a mod's archive.
// 1 to 3 need [Displacement] MaterialSlots, 4 needs [Displacement] Sidecars.
//
// Files are read on one worker thread. A drawable whose height map is still
// loading waits like one whose textures are still decoding, at most
// kWaitSeconds per material; after that it is submitted without and the
// map is used by objects resolved later. The pixels are kept until the
// runtime holds the texture, and read again if the runtime drops it.

#include "bs_extraction.h"  // ExtractedTexture, TextureSupply
#include "game_files.h"

#include <cstdint>
#include <string>
#include <vector>

namespace HeightMaps {
    struct Source {
        std::string parallax;  // a parallax material's height texture
        std::string material;  // the BGSM file
        std::string slot3;     // texture set slot 3
        std::string diffuse;   // the diffuse texture, for the sidecar
        bool Empty() const { return parallax.empty() && material.empty() && slot3.empty() && diffuse.empty(); }
    };

    // Game thread. The height map sources of a lighting material. `property`
    // is its BSLightingShaderProperty (its name is the BGSM path), propFlags
    // the property's shader flags (+0x30), diffuseName the diffuse texture's
    // name. SEH-guarded reads; false when nothing applies.
    bool Describe(void* material, void* property, uint64_t propFlags, const char* diffuseName,
                  Source& out);

    // Game thread. The height map texture hash for these sources, 0 for none.
    // *outPending is set while the file is being read (retry next tick).
    // supplyPixels: hand the pixels to the submit through newTextures when
    // the runtime does not hold the texture yet.
    uint64_t Resolve(const Source& src, bool supplyPixels, TextureSupply& newTextures, bool* outPending);

    // Starts the worker thread, which indexes the archives first. Resolve
    // starts it too; calling it at startup has the index ready earlier.
    void Start();

    // A one-channel chain (BC4, R8 or R16) as RGBA8 with the value in red, green and blue and opaque alpha.
    // False for another format or a chain shorter than its size says.
    bool ExpandOneChannelToRgba8(const GameFiles::Texture& t, std::vector<uint8_t>& out);
}
