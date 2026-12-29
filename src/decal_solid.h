#pragma once
// [Materials] DecalSolidSurfaces (2026-12-16): decal-flagged lighting shapes
// that the game draws fully opaque are solid surfaces, not decals.
//
// FO4 sets the decal flags (SLSF1 bit 26 Decal, bit 27 Dynamic_Decal) on
// whole ground and foundation meshes that sit on the terrain, for the depth
// bias: Diamond City's market ground uses CommonwealthDefault01_d.DDS (from
// Landscape/Ground) with both flags, no blending and an alpha test
// at threshold 0. The game's alpha test is clip(alpha - threshold), so a
// threshold of 0 never discards a texel: the raster image shows a solid mesh.
//
// Sent as a decal (DECAL_STATIC category) the runtime puts the shape in its
// unordered TLAS as never-opaque geometry: it only tints the next opaque hit
// behind it and has no surface of its own. The ground vanished and the
// terrain below showed through; puddle decals and wet films over it floated.
//
// Header-only so tests/decal_solid can check it without the game headers.

#include <cstdint>

namespace DecalSolid {

// Vulkan compare ops, as ExtractAlphaState writes mesh.alphaTestType.
constexpr uint32_t kVkGreater        = 4;
constexpr uint32_t kVkGreaterOrEqual = 6;
constexpr uint32_t kVkAlways         = 7;

// True when the game draws every texel of the shape opaque: no blending, and
// no alpha test, an Always test, or a Greater / GreaterOrEqual test at
// threshold 0 (clip(alpha - 0) never discards). Any other test can cut texels
// (a real cutout decal) and any blend lets the surface below show through.
inline bool DrawsSolid(bool alphaBlendEnabled, bool alphaTestEnabled, uint32_t alphaTestType,
                       uint8_t alphaTestRef)
{
    if (alphaBlendEnabled) return false;
    if (!alphaTestEnabled) return true;
    if (alphaTestType == kVkAlways) return true;
    return alphaTestRef == 0 && (alphaTestType == kVkGreater || alphaTestType == kVkGreaterOrEqual);
}

}  // namespace DecalSolid
