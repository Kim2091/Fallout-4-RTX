#pragma once
// [Effects] PaletteVertexRows: the per-vertex palette row of effect meshes as a vertex colour.
//
// Pure functions, no engine or D3D types, so the unit test (tests/glass) builds them alone.

#include <cstddef>
#include <cstdint>

namespace PaletteVertexRows {

// Whether a mesh takes its palette rows per vertex. Glass never does (car windows put every
// vertex on row 0, and their colour stays as before), nor does a mesh whose vertices all share
// one row: it keeps the one row of the base colour.
inline bool Use(const uint8_t* rows, size_t count, bool isGlass)
{
    if (isGlass || !rows || count < 2) return false;
    for (size_t i = 1; i < count; ++i) {
        if (rows[i] != rows[0]) return true;
    }
    return false;
}

// A vertex's colour: its row's colour relative to the baked row's, per channel, in 0..1, packed
// as 0x00RRGGBB. A channel the baked row does not have stays white.
inline uint32_t RelativeColour(const float rowRgb[3], const float bakedRgb[3])
{
    uint32_t rgb = 0;
    for (int k = 0; k < 3; ++k) {
        float ratio = 1.0f;
        if (bakedRgb[k] > 1e-4f) {
            ratio = rowRgb[k] / bakedRgb[k];
            ratio = ratio < 0.0f ? 0.0f : (ratio > 1.0f ? 1.0f : ratio);
        }
        rgb |= (uint32_t)(ratio * 255.0f + 0.5f) << (16u - 8u * (uint32_t)k);
    }
    return rgb;
}

}  // namespace PaletteVertexRows
