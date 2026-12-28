#pragma once

// Water absorption from the game's own water-type values ([Water] Clarity).
// Pure math, no game or Remix types, so tests/water_medium can check it.
//
// What the game gives (BSWaterShaderMaterial, filled from the WATR form by
// 1.11.191 0x14056C2B0):
//   kShallowColor.rgb, kDeepColor.rgb = pow(form byte / 255, 2.2), so linear
//     and dark: ExtPuddleWater's deep colour (58,55,41) is (0.038,0.034,0.018).
//     They are the colour of the fog the game blends over the bed, not a
//     transmittance.
//   kWaterParams.w = max(form "depth amount", 1): the water depth in game
//     units at which the game's fog has fully covered the bed (puddle 290,
//     lake 1413, ocean 3007, trough 36).
//
// The path tracer only absorbs (Beer-Lambert over the distance a ray travels
// in the water), so the water's colour becomes a tint and the fog depth sets
// how fast light fades: after Clarity x fog depth, kLeftAtFogDepth of the
// light is left in the water's brightest channel, less in the others.

#include <algorithm>
#include <cmath>

namespace Resolvers {
namespace Water {

// Light left after one (Clarity-scaled) fog depth, brightest channel.
constexpr float kLeftAtFogDepth = 0.2f;
// Fog depth bounds (game units) and the value used when the material has none.
constexpr float kMinFogDepth     = 16.0f;
constexpr float kMaxFogDepth     = 16384.0f;
constexpr float kDefaultFogDepth = 500.0f;
// Darkest relative channel: keeps every channel's transmittance above 0 (a 0
// channel would absorb everything at any depth).
constexpr float kMinHue = 0.05f;

struct WaterMedium {
    float color[3]  = { 1.0f, 1.0f, 1.0f };  // transmittance left after `distance`
    float distance  = kDefaultFogDepth;       // game units
    bool  fallbackColor = false;              // the material's colours were unusable
    bool  fallbackDepth = false;              // the material's fog depth was unusable
};

inline float WaterFinite01(float v) {
    return std::isfinite(v) ? std::clamp(v, 0.0f, 1.0f) : 0.0f;
}

// shallow/deep: the material's linear colours. fogDepth: kWaterParams.w.
// clarity: [Water] Clarity (multiplies the distance).
inline WaterMedium ComputeWaterMedium(const float shallow[3], const float deep[3],
                                      float fogDepth, float clarity) {
    WaterMedium m;
    float base[3];
    for (int k = 0; k < 3; ++k) {
        base[k] = 0.35f * WaterFinite01(shallow[k]) + 0.65f * WaterFinite01(deep[k]);
    }
    float top = (std::max)({ base[0], base[1], base[2] });
    if (!(top > 1.0e-4f)) {
        // No colour (a default material): a neutral green-blue water.
        base[0] = 0.25f; base[1] = 0.40f; base[2] = 0.38f;
        top = 0.40f;
        m.fallbackColor = true;
    }
    for (int k = 0; k < 3; ++k) {
        const float hue = std::clamp(base[k] / top, kMinHue, 1.0f);
        m.color[k] = kLeftAtFogDepth * hue;
    }
    if (std::isfinite(fogDepth) && fogDepth > 1.0f) {
        m.distance = std::clamp(fogDepth, kMinFogDepth, kMaxFogDepth);
    } else {
        m.distance = kDefaultFogDepth;
        m.fallbackDepth = true;
    }
    const float c = (std::isfinite(clarity) && clarity > 0.0f) ? clarity : 1.0f;
    m.distance *= c;
    return m;
}

// Transmittance after `d` game units in the medium (for logs and tests).
inline float WaterTransmittanceAt(const WaterMedium& m, int channel, float d) {
    return std::pow(m.color[channel], d / m.distance);
}

}  // namespace Water
}  // namespace Resolvers
