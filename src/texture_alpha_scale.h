#pragma once
// Alpha scaling for dirty glass ([Glass] DirtStrength): alpha' = min(1, alpha * scale).
//
// Pure functions on texel/block bytes, no engine or D3D types, so the unit test
// (tests/texture_alpha_scale) builds them alone. The scale travels as a fixed-point
// value in 1/256 steps (kAlphaScaleOne = 1.0) so it is exact in a cache key.
//
// BC3 stays compressed: a block whose scaled values are what its scaled endpoints
// interpolate (8-value mode without clamping, 6-value mode with scale >= 1 without
// clamping) just gets new endpoints and keeps its indices. Any other block (a value
// clamps at 255, or 6-value mode's fixed 0/255 entries cannot follow the scale) is
// decoded and its alpha re-encoded from the scaled values.

#include <cstddef>
#include <cstdint>

namespace TextureAlphaScale {

constexpr uint32_t kAlphaScaleOne = 256;

// Strength (any float) to the fixed-point scale, clamped to [0, 8].
inline uint32_t ScaleQ(float strength)
{
    if (!(strength > 0.0f)) return 0;  // also NaN
    if (strength > 8.0f) strength = 8.0f;
    return (uint32_t)(strength * (float)kAlphaScaleOne + 0.5f);
}

// The alpha scale for a dirty glass's dirt texture ([Glass] DirtStrength).
// - A window's pane ([Lights] WindowGlassDirt): the texture's alpha times
//   kPaneDirtScale at strength 1 (the look its dirt was tuned for).
// - Other dirty glass ([Glass] DirtyTextures): the game's own opacity, the
//   texture's alpha times shapeOpacity (material alpha x facing falloff x
//   vertex alpha, Glass::Result::shapeOpacity), at strength 1. With the dirt
//   as a lit layer ([Glass] DirtLayer) the runtime crosses the layer twice,
//   on the way in and out, so each crossing gets half: (1 - a/2)^2 is
//   1 - a + a^2/4, the game's one blend (1 - a) to within a^2/4.
constexpr float kPaneDirtScale = 2.0f;

inline float DirtAlphaScale(float strength, bool windowPane, float shapeOpacity, bool dirtLayer)
{
    if (!(strength > 0.0f)) return 0.0f;  // also NaN
    if (windowPane) return strength * kPaneDirtScale;
    if (!(shapeOpacity > 0.0f)) return 0.0f;
    if (shapeOpacity > 1.0f) shapeOpacity = 1.0f;
    const float s = strength * shapeOpacity;
    return dirtLayer ? 0.5f * s : s;
}

inline uint8_t ScaleByte(uint8_t a, uint32_t q)
{
    const uint32_t v = ((uint32_t)a * q + kAlphaScaleOne / 2) / kAlphaScaleOne;
    return (uint8_t)(v > 255u ? 255u : v);
}

// The eight alpha values a BC3 alpha block's endpoints give (BC3 palette rule).
inline void Bc3AlphaPalette(uint8_t a0, uint8_t a1, uint8_t out[8])
{
    out[0] = a0;
    out[1] = a1;
    if (a0 > a1) {
        for (int i = 1; i <= 6; ++i) out[1 + i] = (uint8_t)(((7 - i) * a0 + i * a1 + 3) / 7);
    } else {
        for (int i = 1; i <= 4; ++i) out[1 + i] = (uint8_t)(((5 - i) * a0 + i * a1 + 2) / 5);
        out[6] = 0;
        out[7] = 255;
    }
}

inline uint64_t Bc3AlphaIndexBits(const uint8_t* b)
{
    uint64_t bits = 0;
    for (int i = 0; i < 6; ++i) bits |= (uint64_t)b[2 + i] << (8 * i);
    return bits;
}

inline void Bc3AlphaDecode(const uint8_t* b, uint8_t out[16])
{
    uint8_t pal[8];
    Bc3AlphaPalette(b[0], b[1], pal);
    const uint64_t bits = Bc3AlphaIndexBits(b);
    for (int t = 0; t < 16; ++t) out[t] = pal[(bits >> (3 * t)) & 7];
}

// Encodes 16 alpha values into a BC3 alpha block: the better of 8-value mode
// over [min, max] and 6-value mode over the values other than 0 and 255 (which
// that mode holds exactly).
inline void Bc3AlphaEncode(const uint8_t v[16], uint8_t* b)
{
    auto tryMode = [&](uint8_t a0, uint8_t a1, uint8_t* blk) -> uint32_t {
        uint8_t pal[8];
        Bc3AlphaPalette(a0, a1, pal);
        uint64_t bits = 0;
        uint32_t err = 0;
        for (int t = 0; t < 16; ++t) {
            int best = 0;
            int bestD = 1 << 30;
            for (int k = 0; k < 8; ++k) {
                const int d = (int)v[t] - (int)pal[k];
                if (d * d < bestD) { bestD = d * d; best = k; }
            }
            err += (uint32_t)bestD;
            bits |= (uint64_t)best << (3 * t);
        }
        blk[0] = a0;
        blk[1] = a1;
        for (int i = 0; i < 6; ++i) blk[2 + i] = (uint8_t)(bits >> (8 * i));
        return err;
    };
    uint8_t lo = 255, hi = 0, lo6 = 255, hi6 = 0;
    for (int t = 0; t < 16; ++t) {
        if (v[t] < lo) lo = v[t];
        if (v[t] > hi) hi = v[t];
        if (v[t] != 0 && v[t] != 255) {
            if (v[t] < lo6) lo6 = v[t];
            if (v[t] > hi6) hi6 = v[t];
        }
    }
    uint8_t best[8];
    uint32_t bestErr;
    if (hi == lo) {
        bestErr = tryMode(lo, lo, best);  // a0 == a1: every index 0 is the value
    } else {
        bestErr = tryMode(hi, lo, best);  // 8-value mode (a0 > a1)
    }
    if (bestErr != 0) {
        uint8_t alt[8];
        // 6-value mode (a0 <= a1); a block of only 0 and 255 uses a0 = a1 = 0.
        const uint32_t e = lo6 <= hi6 ? tryMode(lo6, hi6, alt) : tryMode(0, 0, alt);
        if (e < bestErr) {
            for (int i = 0; i < 8; ++i) best[i] = alt[i];
        }
    }
    for (int i = 0; i < 8; ++i) b[i] = best[i];
}

// Scales the alpha of one BC3 block (16 bytes: alpha block first).
inline void ScaleBc3Block(uint8_t* blk, uint32_t q)
{
    if (q == kAlphaScaleOne) return;
    const uint8_t a0 = blk[0], a1 = blk[1];
    const uint32_t hiScaled = (uint32_t)(a0 > a1 ? a0 : a1) * q;
    const bool noClamp = hiScaled <= 255u * kAlphaScaleOne;
    if (noClamp) {
        const uint8_t n0 = ScaleByte(a0, q), n1 = ScaleByte(a1, q);
        // 8-value mode: the palette is linear in the endpoints; rounding must
        // not swap or merge them (that would change the mode).
        if (a0 > a1 && n0 > n1) { blk[0] = n0; blk[1] = n1; return; }
        // 6-value mode keeps its fixed 0 and 255: right only when 255 stays 255.
        if (a0 <= a1 && q >= kAlphaScaleOne && n0 <= n1) { blk[0] = n0; blk[1] = n1; return; }
    }
    uint8_t v[16];
    Bc3AlphaDecode(blk, v);
    for (int t = 0; t < 16; ++t) v[t] = ScaleByte(v[t], q);
    Bc3AlphaEncode(v, blk);
}

inline void ScaleBc3Blocks(uint8_t* data, size_t bytes, uint32_t q)
{
    for (size_t o = 0; o + 16 <= bytes; o += 16) ScaleBc3Block(data + o, q);
}

// Scales byte 3 of every 4-byte texel (RGBA8 and BGRA8 alike).
inline void ScaleRgba8(uint8_t* data, size_t bytes, uint32_t q)
{
    if (q == kAlphaScaleOne) return;
    for (size_t o = 3; o < bytes; o += 4) data[o] = ScaleByte(data[o], q);
}

// Alpha ramp for palette-alpha effects ([Effects] PaletteAlpha):
// alpha' = clamp((alpha - lo) / (hi - lo), 0, 1), alpha and the ends in 0..1.
// The ends travel packed in one value, each a signed 16-bit count of 1/1024
// steps (lo in the low half), so the ramp is exact in a cache key. 0 = no ramp.
constexpr float kRampStep = 1024.0f;

inline uint32_t PackRamp(float lo, float hi)
{
    if (!(hi > lo) || lo < -30.0f || hi > 30.0f) return 0;  // also NaN
    const int qlo = (int)(lo * kRampStep + (lo < 0.0f ? -0.5f : 0.5f));
    const int qhi = (int)(hi * kRampStep + (hi < 0.0f ? -0.5f : 0.5f));
    if (qhi <= qlo) return 0;
    if (qlo == 0 && qhi == (int)kRampStep) return 0;  // identity
    return (uint32_t)(uint16_t)(int16_t)qlo | ((uint32_t)(uint16_t)(int16_t)qhi << 16);
}

inline bool UnpackRamp(uint32_t packed, float& lo, float& hi)
{
    if (packed == 0) return false;
    lo = (float)(int16_t)(uint16_t)(packed & 0xFFFFu) / kRampStep;
    hi = (float)(int16_t)(uint16_t)(packed >> 16) / kRampStep;
    return hi > lo;
}

// The ramp as a byte table. False (table = identity) for no ramp.
inline bool RampTable(uint32_t packed, uint8_t out[256])
{
    float lo = 0.0f, hi = 1.0f;
    const bool ok = UnpackRamp(packed, lo, hi);
    for (int a = 0; a < 256; ++a) {
        float v = ok ? ((float)a / 255.0f - lo) / (hi - lo) : (float)a / 255.0f;
        v = v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
        out[a] = (uint8_t)(v * 255.0f + 0.5f);
    }
    return ok;
}

// Maps the alpha of every BC3 block through the table (decode, map, encode).
inline void RampBc3Blocks(uint8_t* data, size_t bytes, const uint8_t table[256])
{
    for (size_t o = 0; o + 16 <= bytes; o += 16) {
        uint8_t v[16];
        Bc3AlphaDecode(data + o, v);
        for (int t = 0; t < 16; ++t) v[t] = table[v[t]];
        Bc3AlphaEncode(v, data + o);
    }
}

// Maps byte 3 of every 4-byte texel through the table.
inline void RampRgba8(uint8_t* data, size_t bytes, const uint8_t table[256])
{
    for (size_t o = 3; o < bytes; o += 4) data[o] = table[data[o]];
}

}  // namespace TextureAlphaScale
