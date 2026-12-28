#pragma once

// Where a picture has holes, read from the picture that the running game has loaded, and whether a shape shows any of them ([Materials]
// OpaqueWithoutHoles). Many materials test their picture's opacity although no part of it on the shape has a hole. Drawn as solid ones they
// need no look at the picture on every ray. Works for shapes and pictures of mods too, unlike the list of [Materials] SolidShapes.

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

class NiTexture;

namespace PictureHoles {
    // Halves an opacity plane while its shorter side stays at `side` or above. Single clear texels in a wall are no holes to look through.
    inline constexpr uint32_t kHoleSide = 128;
    inline void Shrink(std::vector<uint8_t>& alpha, uint32_t& w, uint32_t& h, uint32_t side) {
        while ((std::min)(w, h) / 2 >= side) {
            const uint32_t w2 = w / 2, h2 = h / 2;
            std::vector<uint8_t> to((size_t)w2 * h2);
            for (uint32_t y = 0; y < h2; ++y)
                for (uint32_t x = 0; x < w2; ++x) {
                    const uint8_t* const p = &alpha[(size_t)(2 * y) * w + 2 * x];
                    to[(size_t)y * w2 + x] = (uint8_t)((p[0] + p[1] + p[w] + p[w + 1] + 2) / 4);
                }
            alpha = std::move(to);
            w = w2;
            h = h2;
        }
    }

    // The same picture in 64 x 64 cells, each with the least opacity in it or one texel beside it (the card reads between two texels).
    inline constexpr int kFine = 64;
    inline void Least(const uint8_t* alpha, uint32_t w, uint32_t h, uint8_t out[kFine * kFine]) {
        const auto range = [](uint32_t c, uint32_t n, uint32_t& a, uint32_t& b) {
            a = c * n / kFine;
            b = (std::max)((c + 1) * n / kFine, a + 1);
        };
        for (uint32_t cy = 0; cy < (uint32_t)kFine; ++cy) {
            uint32_t y0, y1;
            range(cy, h, y0, y1);
            for (uint32_t cx = 0; cx < (uint32_t)kFine; ++cx) {
                uint32_t x0, x1;
                range(cx, w, x0, x1);
                uint8_t least = 255;
                for (uint32_t y = y0 + h - 1; y <= y1 + h; ++y)
                    for (uint32_t x = x0 + w - 1; x <= x1 + w; ++x) least = (std::min)(least, alpha[(size_t)(y % h) * w + x % w]);
                out[cy * kFine + cx] = least;
            }
        }
    }

    // Whether no triangle touches a cell below `floor`: then the holes that the material allows are nowhere on this shape.
    template <class Vertex>
    inline bool SolidThere(const uint8_t least[kFine * kFine], const Vertex* v, size_t vertices, const uint32_t* index, size_t indices, bool wrapU, bool wrapV,
                           uint8_t floor) {
        if (indices < 3) return false;
        if (*std::min_element(least, least + kFine * kFine) >= floor) return true;
        for (size_t t = 0; t + 2 < indices; t += 3) {
            float lo[2] = { 1e30f, 1e30f }, hi[2] = { -1e30f, -1e30f };
            for (int c = 0; c < 3; ++c) {
                if (index[t + c] >= vertices) return false;
                for (int k = 0; k < 2; ++k) {
                    const float x = v[index[t + c]].texcoord[k];
                    if (!(std::fabs(x) < 1.0e4f)) return false;
                    lo[k] = (std::min)(lo[k], x);
                    hi[k] = (std::max)(hi[k], x);
                }
            }
            int from[2], to[2];
            const bool wrap[2] = { wrapU, wrapV };
            for (int k = 0; k < 2; ++k) {
                from[k] = (int)std::floor(lo[k] * kFine);
                to[k] = (int)std::floor(hi[k] * kFine);
                if (wrap[k]) {
                    if (to[k] - from[k] >= kFine) { from[k] = 0; to[k] = kFine - 1; }
                } else {
                    from[k] = (std::min)((std::max)(from[k], 0), kFine - 1);
                    to[k] = (std::min)((std::max)(to[k], 0), kFine - 1);
                }
            }
            for (int y = from[1]; y <= to[1]; ++y)
                for (int x = from[0]; x <= to[0]; ++x)
                    if (least[(size_t)(((y % kFine) + kFine) % kFine) * kFine + ((x % kFine) + kFine) % kFine] < floor) return false;
        }
        return true;
    }

    enum class State { Waiting, Ready, Unreadable };

    // hkPresent thread. The least opacity per cell (kFine * kFine) of a loaded picture. It is read once from one of its smaller levels and
    // decoded on a side thread. Waiting: ask again later. The pointer stays valid.
    State Of(const NiTexture* picture, const uint8_t** least);
}
