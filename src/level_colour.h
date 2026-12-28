#pragma once

// The colour of a small level of a picture, for the mean of the whole picture (picture_colour.h). Reads the formats the game's colour
// and _s pictures come in. Pure code, no game or Direct3D types: tests/material_signals checks it.

#include "bcdec_bc7.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <utility>

namespace LevelColour {

enum class Kind { Unknown, Bc1, Bc2, Bc3, Bc5, Bc7, Rgba, Bgra, Bgrx };

// DXGI_FORMAT, each with its typeless and its sRGB form: the bytes are the same.
inline Kind KindOf(uint32_t dxgi) {
    switch (dxgi) {
        case 70: case 71: case 72: return Kind::Bc1;
        case 73: case 74: case 75: return Kind::Bc2;
        case 76: case 77: case 78: return Kind::Bc3;
        case 82: case 83: return Kind::Bc5;
        case 97: case 98: case 99: return Kind::Bc7;
        case 27: case 28: case 29: return Kind::Rgba;
        case 87: case 90: case 91: return Kind::Bgra;
        case 88: case 92: case 93: return Kind::Bgrx;
        default: return Kind::Unknown;
    }
}
inline bool Blocks(Kind k) { return k == Kind::Bc1 || k == Kind::Bc2 || k == Kind::Bc3 || k == Kind::Bc5 || k == Kind::Bc7; }

// The level to read: the smallest one with 32 texels on its longer side that can be copied on its own (blocks need multiples of 4).
// Returns false when none can.
inline bool Level(Kind k, uint32_t width, uint32_t height, uint32_t levels, uint32_t& level) {
    bool found = false;
    for (uint32_t m = 0; m < levels && m < 16; ++m) {
        const uint32_t w = (std::max)(width >> m, 1u), h = (std::max)(height >> m, 1u);
        if (m > 0 && (std::max)(w, h) < 32) break;
        if (Blocks(k) && ((w & 3) || (h & 3))) continue;
        level = m;
        found = true;
    }
    return found;
}

// One channel of 4 x 4 texels: the alpha of BC3, red and green of BC5.
inline void Channel(const uint8_t* b, uint8_t* out) {
    int a[8] = { b[0], b[1] };
    for (int i = 1; i < 7; ++i)
        a[i + 1] = a[0] > a[1] ? ((7 - i) * a[0] + i * a[1]) / 7 : i < 5 ? ((5 - i) * a[0] + i * a[1]) / 5 : i == 5 ? 0 : 255;
    uint64_t bits = 0;
    for (int i = 0; i < 6; ++i) bits |= (uint64_t)b[2 + i] << (8 * i);
    for (int t = 0; t < 16; ++t) out[4 * t] = (uint8_t)a[bits >> (3 * t) & 7];
}

// 4 x 4 texels, RGBA as stored.
inline void Block(Kind k, const uint8_t* b, uint8_t out[64]) {
    if (k == Kind::Bc7) {
        bcdec_bc7(b, out, 16);
        return;
    }
    if (k == Kind::Bc5) {
        for (int t = 0; t < 16; ++t) { out[4 * t + 2] = 0; out[4 * t + 3] = 255; }
        Channel(b, out);
        Channel(b + 8, out + 1);
        return;
    }
    const uint8_t* const c = k == Kind::Bc1 ? b : b + 8;
    const uint32_t c0 = c[0] | c[1] << 8, c1 = c[2] | c[3] << 8;
    int p[4][4] = {};
    const auto open = [](uint32_t v, int* to) {
        const int r = v >> 11 & 31, g = v >> 5 & 63, bl = v & 31;
        to[0] = r << 3 | r >> 2;
        to[1] = g << 2 | g >> 4;
        to[2] = bl << 3 | bl >> 2;
        to[3] = 255;
    };
    open(c0, p[0]);
    open(c1, p[1]);
    const bool four = k != Kind::Bc1 || c0 > c1;
    for (int i = 0; i < 3; ++i) {
        p[2][i] = four ? (2 * p[0][i] + p[1][i]) / 3 : (p[0][i] + p[1][i]) / 2;
        p[3][i] = four ? (p[0][i] + 2 * p[1][i]) / 3 : 0;
    }
    p[2][3] = 255;
    p[3][3] = four ? 255 : 0;
    const uint32_t pick = c[4] | c[5] << 8 | c[6] << 16 | (uint32_t)c[7] << 24;
    for (int t = 0; t < 16; ++t) {
        const int* const from = p[pick >> (2 * t) & 3];
        for (int i = 0; i < 4; ++i) out[4 * t + i] = (uint8_t)from[i];
        if (k == Kind::Bc2) out[4 * t + 3] = (uint8_t)((b[t / 2] >> (4 * (t & 1)) & 15) * 17);
    }
    if (k == Kind::Bc3) Channel(b, out + 3);
}

inline float Linear(uint8_t v) {
    static const std::array<float, 256> table = [] {
        std::array<float, 256> t = {};
        for (int i = 0; i < 256; ++i) {
            const float x = i / 255.0f;
            t[(size_t)i] = x <= 0.04045f ? x / 12.92f : std::pow((x + 0.055f) / 1.055f, 2.4f);
        }
        return t;
    }();
    return table[v];
}

// 16 x 16 texels spread evenly over the level, RGBA as stored: the same work however large the level is, and two pictures of different
// size can be laid over each other.
constexpr int kSide = 16;
using Grid = std::array<uint8_t, kSide * kSide * 4>;
inline void Sample(Kind k, uint32_t w, uint32_t h, const uint8_t* bytes, size_t rowPitch, Grid& out) {
    uint8_t block[64] = {};
    size_t have = ~(size_t)0;
    for (int y = 0; y < kSide; ++y)
        for (int x = 0; x < kSide; ++x) {
            const uint32_t tx = (std::min)((uint32_t)((x + 0.5f) * w / kSide), w - 1), ty = (std::min)((uint32_t)((y + 0.5f) * h / kSide), h - 1);
            uint8_t* const to = &out[(size_t)(y * kSide + x) * 4];
            if (Blocks(k)) {
                const size_t at = (ty / 4) * rowPitch + (tx / 4) * (k == Kind::Bc1 ? 8 : 16);
                if (at != have) Block(k, bytes + at, block);
                have = at;
                std::memcpy(to, block + ((ty & 3) * 4 + (tx & 3)) * 4, 4);
            } else {
                std::memcpy(to, bytes + ty * rowPitch + (size_t)tx * 4, 4);
                if (k != Kind::Rgba) std::swap(to[0], to[2]);
                if (k == Kind::Bgrx) to[3] = 255;
            }
        }
}

// Mean colour, linear. Clear texels count little: what a cut-out picture has there is not seen.
inline void Mean(const Grid& g, float out[3]) {
    double sum[3] = {}, all = 0.0;
    for (size_t i = 0; i < g.size(); i += 4) {
        const double w = g[i + 3] / 255.0 + 0.02;
        for (int c = 0; c < 3; ++c) sum[c] += w * Linear(g[i + c]);
        all += w;
    }
    for (int c = 0; c < 3; ++c) out[c] = (float)(sum[c] / all);
}

// Mean of one stored channel, 0..1.
inline float MeanChannel(const Grid& g, int channel) {
    uint32_t sum = 0;
    for (size_t i = (size_t)channel; i < g.size(); i += 4) sum += g[i];
    return (float)sum / (255.0f * kSide * kSide);
}

// How the runtime finds the metal in a pair of colour and _s picture (opaque_surface_material_interaction.slangh): a high
// specular level (red of the _s picture times `peak`) over a dark colour. The values are those of [Materials] SpecMetal*.
struct MetalRule {
    float peak = 1.0f;     // the strongest channel of the specular colour the material is sent with
    float low = 0.33f, high = 0.67f;
    float lumMax = 0.6f;   // stored brightness from which a texel is paint; 1 = no such limit
};

// Mean colour of the metal in the pair, linear, and the metal's share of the picture.
inline void MeanMetal(const Grid& colour, const Grid& spec, const MetalRule& rule, float out[3], float& share) {
    double sum[3] = {}, all = 0.0;
    const float most = std::pow(rule.lumMax, 2.2f), least = 0.25f * most;
    for (size_t i = 0; i < colour.size(); i += 4) {
        const float c[3] = { Linear(colour[i]), Linear(colour[i + 1]), Linear(colour[i + 2]) };
        const float level = spec[i] / 255.0f * rule.peak;
        float w = (std::clamp)((level - rule.low) / (std::max)(rule.high - rule.low, 1.0f / 255.0f), 0.0f, 1.0f);
        if (rule.lumMax < 1.0f) {
            const float t = (std::clamp)((0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2] - least) / (std::max)(most - least, 1.0e-4f), 0.0f, 1.0f);
            w *= 1.0f - t * t * (3.0f - 2.0f * t);
        }
        for (int k = 0; k < 3; ++k) sum[k] += (double)w * c[k];
        all += w;
    }
    share = (float)(all / (kSide * kSide));
    for (int k = 0; k < 3; ++k) out[k] = all > 0.0 ? (float)(sum[k] / all) : 0.0f;
}

}  // namespace LevelColour
