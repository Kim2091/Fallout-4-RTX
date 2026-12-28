#pragma once

// Waves for the path tracer's water: the wave field of New Vegas RTX 1.4.0
// (src/comp/game/api_water.cpp there), as a normal map that repeats without a
// seam. Pure math, no game or Remix types, so tests/wave_field can check it.
//
// Why not the game's wave pictures: they are drawn for a shader that fakes the
// reflection. Nearly all of their slope sits in waves of one size (8 to 32 to
// a tile) and is steep, so a true reflection of the sun breaks into fat white
// blobs. Here a light wind's waves of every size from a third of the tile down
// to a two-hundredth share the slope evenly, and smaller mip levels average
// the slopes, so far water gets calmer instead of glittering.
//
// Made in frequency space: every wave gets a random height and phase, falling
// with the square of its frequency, and one inverse Fourier transform makes
// the slopes of all of them. Whole waves per tile only, hence no seam.

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdint>
#include <vector>

namespace Resolvers {
namespace Water {

constexpr int   kWaveFieldSize  = 1024;
// The map holds four times the slope that is wanted, else its 8 bits show as
// steps; the material's ripple strength takes it back.
constexpr float kWaveFieldSlope = 0.3f;     // root mean square
constexpr float kWaveFieldStrength = 0.25f; // gives 0.075, a lake in a light wind
constexpr float kWaveFieldTile  = 1120.0f;  // world units, 16 m
constexpr float kWaveFieldSecondScale = 0.31f;  // the second sample's tile is 52 m; the two never line up
constexpr float kWaveFieldDrift = 21.0f;    // world units a second, first sample
constexpr float kWaveFieldSecondDrift = 35.0f;

struct WaveFieldMap {
    uint32_t size = 0;
    uint32_t mips = 0;
    std::vector<uint8_t> rgba;     // all levels, tightly packed; red and green = octahedral normal, alpha 255
};

namespace detail {
using WaveC = std::complex<float>;

inline void WaveFft(WaveC* a, size_t stride, int n, const std::vector<WaveC>& turn, const std::vector<int>& rev,
                    std::vector<WaveC>& t) {
    for (int i = 0; i < n; ++i) t[rev[i]] = a[i * stride];
    for (int len = 2; len <= n; len <<= 1) {
        const int half = len >> 1, step = n / len;
        for (int i = 0; i < n; i += len) {
            for (int j = 0; j < half; ++j) {
                const WaveC w = turn[(size_t)j * step], u = t[i + j], x = t[i + j + half];
                const WaveC v(x.real() * w.real() - x.imag() * w.imag(), x.real() * w.imag() + x.imag() * w.real());
                t[i + j] = u + v;
                t[i + j + half] = u - v;
            }
        }
    }
    for (int i = 0; i < n; ++i) a[i * stride] = t[i];
}

struct WaveRandom {  // splitmix64: the same waves on every machine
    uint64_t s;
    float Uniform() {
        uint64_t z = (s += 0x9E3779B97F4A7C15ull);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return ((float)((z ^ (z >> 31)) >> 40) + 0.5f) * (1.0f / 16777216.0f);
    }
    WaveC Gaussian() {
        const float r = std::sqrt(-2.0f * std::log(Uniform())), t = 6.28318530718f * Uniform();
        return { r * std::cos(t), r * std::sin(t) };
    }
};

inline float WaveStep(float a, float b, float x) {
    const float t = std::clamp((x - a) / (b - a), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}
}  // namespace detail

// size: a power of two, 16 or more.
inline WaveFieldMap BuildWaveField(int size = kWaveFieldSize, float slope = kWaveFieldSlope) {
    using detail::WaveC;
    WaveFieldMap map;
    const int n = size;
    if (n < 16 || (n & (n - 1))) return map;
    std::vector<WaveC> f((size_t)n * n);
    const auto at = [n](int x, int y) { return (size_t)((y + n) % n) * n + (size_t)((x + n) % n); };
    const float first = 3.0f, last = (std::min)(n / 3.0f, 200.0f);
    detail::WaveRandom random{ 0x534B5957415445ull };
    for (int y = 0; y < n / 2; ++y) {
        for (int x = -n / 2 + 1; x < n / 2; ++x) {
            if (y == 0 && x <= 0) continue;  // the other half mirrors this one
            const float k = std::sqrt((float)(x * x + y * y));
            if (k < first * 0.5f || k > last) continue;
            const float band = detail::WaveStep(first * 0.5f, first, k) * (1.0f - detail::WaveStep(last * 0.6f, last, k));
            const float along = (0.8f * x + 0.6f * y) / k;  // mostly with the wind, some across
            const WaveC h = random.Gaussian() * (band * std::sqrt(0.4f + 0.6f * along * along) / (k * k));
            // Slopes in x and y as the real and the imaginary part of one transform.
            const WaveC sx = WaveC(-h.imag(), h.real()) * (float)x, sy = WaveC(-h.imag(), h.real()) * (float)y;
            f[at(x, y)]   = sx + WaveC(-sy.imag(), sy.real());
            f[at(-x, -y)] = std::conj(sx) + WaveC(sy.imag(), sy.real());
        }
    }
    {
        std::vector<WaveC> turn(n / 2), t(n);
        std::vector<int> rev(n);
        int bits = 0;
        while ((1 << bits) < n) ++bits;
        for (int j = 0; j < n / 2; ++j) {
            const double a = 6.283185307179586 * j / n;
            turn[j] = { (float)std::cos(a), (float)std::sin(a) };
        }
        for (int i = 0; i < n; ++i)
            for (int b = 0; b < bits; ++b) if (i >> b & 1) rev[i] |= 1 << (bits - 1 - b);
        for (int y = 0; y < n; ++y) detail::WaveFft(&f[(size_t)y * n], 1, n, turn, rev, t);
        for (int x = 0; x < n; ++x) detail::WaveFft(&f[x], n, n, turn, rev, t);
    }
    double sum = 0.0;
    for (const WaveC& s : f) sum += (double)std::norm(s);
    const float scale = slope / (float)std::sqrt((std::max)(sum / ((double)n * n), 1e-30));
    for (WaveC& s : f) s *= scale;

    map.size = (uint32_t)n;
    for (int w = n;; w /= 2) {
        ++map.mips;
        for (int i = 0; i < w * w; ++i) {
            // The normal (-slope, 1), folded onto the octahedron as the runtime unfolds it.
            const float x = -f[i].real(), y = -f[i].imag(), s = std::fabs(x) + std::fabs(y) + 1.0f;
            const auto byte = [](float v) { return (uint8_t)std::clamp((v * 0.5f + 0.5f) * 255.0f + 0.5f, 0.0f, 255.0f); };
            map.rgba.insert(map.rgba.end(), { byte((x + y) / s), byte((x - y) / s), (uint8_t)0, (uint8_t)255 });
        }
        if (w == 1) break;
        for (int y = 0; y < w / 2; ++y)  // in place: always writes before where it reads
            for (int x = 0; x < w / 2; ++x) {
                const size_t a = (size_t)(2 * y) * w + 2 * x;
                f[(size_t)y * (w / 2) + x] = 0.25f * (f[a] + f[a + 1] + f[a + w] + f[a + w + 1]);
            }
    }
    return map;
}

}  // namespace Water
}  // namespace Resolvers
