#pragma once

// ---------------------------------------------------------------------------
// Foliage wind: the plugin's side of remixapi_InstanceInfoWindEXT (Remix API
// 1.15, struct id 0x4E56100B). Pure math, no game or runtime calls, so
// tests/foliage_wind checks it on its own. the research notes
// has the game's formulas; deploy/foliage-anim-plan/PLAN-20261215.md
// sections 0.2 and 5 the contract.
//
// Spaces: the game's world is "game" space. The plugin's Remix space swaps
// the game's x and y (SemanticCapture::BuildRemixTransform); the output
// ("render") space is Remix space times the output scale s, minus the render
// origin. Mesh vertices are sent in the game's object axes (the swap lives
// in the instance transform), so per-vertex weights and their gradients are
// in the game's object axes too.
// ---------------------------------------------------------------------------

#include "remix/remix_c.h"

#include <cmath>
#include <cstddef>
#include <cstdint>

// The runtime's remix_c.h (1.15 and later) defines the struct itself; an
// older vendored header gets this copy of revisions 1 and 2.
#ifndef REMIXAPI_WIND_MODEL_FO4_TREE
#define REMIXAPI_WIND_MODEL_FO4_TREE  1u
#define REMIXAPI_WIND_MODEL_FO4_GRASS 2u
typedef struct remixapi_InstanceInfoWindEXT {
    remixapi_StructType sType;
    void*               pNext;
    uint32_t            bodySize;
    uint32_t            revision;
    uint32_t            model;
    uint32_t            flags;
    float               amplitude;
    float               leafPhase;
    float               bendPhase;
    float               ampMin;
    float               ampHalf;
    float               invHeight;
    float               leafScale;
    float               direction[3];
    float               reserved[2];
    float               time;
    float               timePrev;
    float               speed;
    float               weight[4];
    float               phaseOffset;
    float               gameScale;
    float               reserved2;
} remixapi_InstanceInfoWindEXT;
#endif
#ifndef REMIXAPI_WIND_MODEL_FO4_GRASS
#define REMIXAPI_WIND_MODEL_FO4_GRASS 2u
#endif

namespace FoliageWind {

constexpr uint32_t kStructType    = 0x4E56100Bu;  // REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_WIND_EXT
constexpr uint32_t kBodySizeRev1  = 64;            // trees
constexpr uint32_t kBodySizeRev2  = 104;           // + grass
constexpr uint32_t kModelTree     = REMIXAPI_WIND_MODEL_FO4_TREE;
constexpr uint32_t kModelGrass    = REMIXAPI_WIND_MODEL_FO4_GRASS;

using WindStruct = remixapi_InstanceInfoWindEXT;

#define FO4_WIND_BODY_OFFSET(f) (offsetof(remixapi_InstanceInfoWindEXT, f) - offsetof(remixapi_InstanceInfoWindEXT, bodySize))
static_assert(offsetof(remixapi_InstanceInfoWindEXT, bodySize) == 16, "wind: header 16 bytes on x64");
static_assert(FO4_WIND_BODY_OFFSET(revision) == 4, "wind rev 1 layout");
static_assert(FO4_WIND_BODY_OFFSET(model) == 8, "wind rev 1 layout");
static_assert(FO4_WIND_BODY_OFFSET(flags) == 12, "wind rev 1 layout");
static_assert(FO4_WIND_BODY_OFFSET(amplitude) == 16, "wind rev 1 layout");
static_assert(FO4_WIND_BODY_OFFSET(leafPhase) == 20, "wind rev 1 layout");
static_assert(FO4_WIND_BODY_OFFSET(bendPhase) == 24, "wind rev 1 layout");
static_assert(FO4_WIND_BODY_OFFSET(ampMin) == 28, "wind rev 1 layout");
static_assert(FO4_WIND_BODY_OFFSET(ampHalf) == 32, "wind rev 1 layout");
static_assert(FO4_WIND_BODY_OFFSET(invHeight) == 36, "wind rev 1 layout");
static_assert(FO4_WIND_BODY_OFFSET(leafScale) == 40, "wind rev 1 layout");
static_assert(FO4_WIND_BODY_OFFSET(direction) == 44, "wind rev 1 layout");
static_assert(FO4_WIND_BODY_OFFSET(reserved) == 56, "wind rev 1 layout");
static_assert(FO4_WIND_BODY_OFFSET(reserved) + 2 * sizeof(float) == kBodySizeRev1, "wind rev 1 body is 64 bytes");
static_assert(FO4_WIND_BODY_OFFSET(time) == 64, "wind rev 2 layout");
static_assert(FO4_WIND_BODY_OFFSET(timePrev) == 68, "wind rev 2 layout");
static_assert(FO4_WIND_BODY_OFFSET(speed) == 72, "wind rev 2 layout");
static_assert(FO4_WIND_BODY_OFFSET(weight) == 76, "wind rev 2 layout");
static_assert(FO4_WIND_BODY_OFFSET(phaseOffset) == 92, "wind rev 2 layout");
static_assert(FO4_WIND_BODY_OFFSET(gameScale) == 96, "wind rev 2 layout");
static_assert(FO4_WIND_BODY_OFFSET(reserved2) == 100, "wind rev 2 layout");
static_assert(FO4_WIND_BODY_OFFSET(reserved2) + sizeof(float) == kBodySizeRev2, "wind rev 2 body is 104 bytes");

constexpr double kTwoPi = 6.283185307179586;

// The frame's game wind: Wind = (angle, 0, previous time, current time),
// WindParams = (amplitude min, max, speed). Game units, radians.
struct GameWind {
    float  angle = 0.0f;
    double time = 0.0;
    double timePrev = 0.0;
    float  ampMin = 0.0f, ampMax = 0.0f, speed = 0.0f;
};

// The game's wind direction (cos a, sin a, 0) in Remix/render space.
inline void RenderDirection(float angle, float out[3]) {
    out[0] = std::sin(angle);  // Remix x = game y
    out[1] = std::cos(angle);
    out[2] = 0.0f;
}

// Revision 1, REMIXAPI_WIND_MODEL_FO4_TREE. tree = TreeParams (height scale,
// 0, leaf amplitude, leaf frequency); originSum = the placement's world
// translation x + y + z in game units (the shader's per-object phase); s =
// render units per game unit; amplitude = the distance fade [0, 1].
inline WindStruct MakeTreeWind(const GameWind& g, const float tree[4], double originSum, float s,
                               float amplitude) {
    WindStruct w = {};
    w.sType     = static_cast<remixapi_StructType>(kStructType);
    w.bodySize  = kBodySizeRev1;
    w.revision  = 1;
    w.model     = kModelTree;
    w.amplitude = amplitude;
    const double k = (double)tree[3] * 20.0;
    const double t = g.time;
    w.leafPhase = (float)std::fmod(t * k * (double)g.speed * 5.0 + originSum, kTwoPi);
    w.bendPhase = (float)std::fmod(originSum + t * (double)g.speed * k, kTwoPi);
    w.ampMin    = g.ampMin * s;
    w.ampHalf   = (g.ampMax - g.ampMin) * 0.5f * s;
    // TreeParams.x is FLT_MAX without a height: invHeight ~0, no bend.
    w.invHeight = (float)(1.0 / ((double)tree[0] * (double)s));
    // The flutter is an object-space length: ampMin/ampHalf carry s, so the
    // scale divides it back out.
    w.leafScale = tree[2] * 0.035f / s;
    RenderDirection(g.angle, w.direction);
    return w;
}

// Revision 2, REMIXAPI_WIND_MODEL_FO4_GRASS. weight = (c, gx, gy, gz), the
// fit of alpha^2 / 2 in mesh (game object) axes; blockSum = the grass
// block's world origin x + y (game units); ampScale = [Foliage]
// WindGrassAmplitude. ampMin/ampHalf are in render units (times s) like the
// tree model's, scaled by ampScale; amplitude stays 1.
inline WindStruct MakeGrassWind(const GameWind& g, const float weight[4], double blockSum, float s,
                                float ampScale) {
    WindStruct w = {};
    w.sType       = static_cast<remixapi_StructType>(kStructType);
    w.bodySize    = kBodySizeRev2;
    w.revision    = 2;
    w.model       = kModelGrass;
    w.amplitude   = 1.0f;
    w.ampMin      = g.ampMin * s * ampScale;
    w.ampHalf     = (g.ampMax - g.ampMin) * 0.5f * s * ampScale;
    RenderDirection(g.angle, w.direction);
    w.time        = (float)g.time;
    w.timePrev    = (float)g.timePrev;
    w.speed       = g.speed;
    for (int i = 0; i < 4; ++i) w.weight[i] = weight[i];
    w.phaseOffset = (float)(blockSum / 128.0);
    w.gameScale   = 1.0f / s;
    return w;
}

// The grass weight fit ("G-lin" of deploy/foliage-anim-plan/weight-fit/fit.py):
// least squares of alpha^2 / 2 against c + g . p over the vertices the
// triangles use, p in mesh (game object) axes. Flat or one-row cards make the
// system singular; a tiny ridge on the centred positions picks the smallest
// gradient that fits, so a direction the card does not span gets 0.
// Returns false ("no wind": the game moves nothing) when the mesh has no
// colour stream, no vertices, or every alpha is 0.
struct GrassFit {
    bool  wind = false;
    float weight[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    float maxWeight = 0.0f;  // largest alpha^2 / 2
    float rms = 0.0f;        // fit residual, rms over the used vertices
};

// getPos(i, float out[3]); getAlpha(i) -> 0..255.
template <class GetPos, class GetAlpha>
GrassFit FitGrassWeights(bool hasColor, size_t vertexCount, const uint32_t* indices, size_t indexCount,
                         GetPos getPos, GetAlpha getAlpha) {
    GrassFit r;
    if (!hasColor || vertexCount == 0) return r;
    // Used vertices (the fit script's used_vertices): referenced by a triangle.
    auto used = [&](auto&& fn) {
        if (!indices || indexCount == 0) {
            for (size_t i = 0; i < vertexCount; ++i) fn(i);
            return;
        }
        // Mark-once without an allocation per call: a small bitset.
        const size_t words = (vertexCount + 63) / 64;
        uint64_t stackBits[64];
        uint64_t* bits = stackBits;
        uint64_t* heap = nullptr;
        if (words > 64) bits = heap = new uint64_t[words];
        for (size_t i = 0; i < words; ++i) bits[i] = 0;
        for (size_t k = 0; k < indexCount; ++k) {
            const uint32_t v = indices[k];
            if (v >= vertexCount) continue;
            const uint64_t m = 1ull << (v & 63);
            if (bits[v >> 6] & m) continue;
            bits[v >> 6] |= m;
            fn((size_t)v);
        }
        delete[] heap;
    };
    double n = 0.0, sp[3] = { 0, 0, 0 }, sw = 0.0, maxW = 0.0;
    used([&](size_t i) {
        float p[3];
        getPos(i, p);
        const double a = (double)getAlpha(i) / 255.0;
        const double w = a * a * 0.5;
        n += 1.0;
        for (int k = 0; k < 3; ++k) sp[k] += p[k];
        sw += w;
        if (w > maxW) maxW = w;
    });
    if (n <= 0.0 || !(maxW > 0.0)) return r;
    const double mp[3] = { sp[0] / n, sp[1] / n, sp[2] / n };
    const double mw = sw / n;
    double C[3][3] = { { 0, 0, 0 }, { 0, 0, 0 }, { 0, 0, 0 } }, b[3] = { 0, 0, 0 };
    used([&](size_t i) {
        float p[3];
        getPos(i, p);
        const double a = (double)getAlpha(i) / 255.0;
        const double w = a * a * 0.5 - mw;
        const double d[3] = { p[0] - mp[0], p[1] - mp[1], p[2] - mp[2] };
        for (int r0 = 0; r0 < 3; ++r0) {
            b[r0] += d[r0] * w;
            for (int c0 = 0; c0 < 3; ++c0) C[r0][c0] += d[r0] * d[c0];
        }
    });
    const double lambda = 1e-9 * (C[0][0] + C[1][1] + C[2][2]) + 1e-12;
    for (int k = 0; k < 3; ++k) C[k][k] += lambda;
    // Gaussian elimination with partial pivoting.
    double A[3][4];
    for (int r0 = 0; r0 < 3; ++r0) {
        for (int c0 = 0; c0 < 3; ++c0) A[r0][c0] = C[r0][c0];
        A[r0][3] = b[r0];
    }
    for (int c0 = 0; c0 < 3; ++c0) {
        int piv = c0;
        for (int r0 = c0 + 1; r0 < 3; ++r0)
            if (std::fabs(A[r0][c0]) > std::fabs(A[piv][c0])) piv = r0;
        if (piv != c0)
            for (int k = 0; k < 4; ++k) { const double t = A[c0][k]; A[c0][k] = A[piv][k]; A[piv][k] = t; }
        if (!(std::fabs(A[c0][c0]) > 0.0)) return r;
        for (int r0 = 0; r0 < 3; ++r0) {
            if (r0 == c0) continue;
            const double f = A[r0][c0] / A[c0][c0];
            for (int k = c0; k < 4; ++k) A[r0][k] -= f * A[c0][k];
        }
    }
    double g[3];
    for (int k = 0; k < 3; ++k) g[k] = A[k][3] / A[k][k];
    const double c = mw - (g[0] * mp[0] + g[1] * mp[1] + g[2] * mp[2]);
    double ss = 0.0;
    used([&](size_t i) {
        float p[3];
        getPos(i, p);
        const double a = (double)getAlpha(i) / 255.0;
        const double e = c + g[0] * p[0] + g[1] * p[1] + g[2] * p[2] - a * a * 0.5;
        ss += e * e;
    });
    for (int k = 0; k < 4; ++k) {
        const double v = k == 0 ? c : g[k - 1];
        if (!std::isfinite(v)) return r;
        r.weight[k] = (float)v;
    }
    r.wind = true;
    r.maxWeight = (float)maxW;
    r.rms = (float)std::sqrt(ss / n);
    return r;
}

// TreeParams.z as the game's prepass writes it (the research notes
// 2.5 and 2.7): amp = gust x the leaf node's own amplitude (+0x1C4, from the
// TREE record), faded by camera distance: full up to fadeStart, none from
// fadeEnd, linear between, with the game's maxss/minss order, so a negative
// amp (the gust swings both ways) is passed unfaded.
inline float LeafAmplitudeAt(float amp, float distance, float fadeStart, float fadeEnd) {
    if (!(fadeEnd > fadeStart)) return amp;
    float x = (1.0f - (distance - fadeStart) / (fadeEnd - fadeStart)) * amp;
    x = x > 0.0f ? x : 0.0f;   // maxss x, 0
    return x < amp ? x : amp;  // minss x, amp
}

// The game's leaf-flutter gust (the global the prepass multiplies the leaf
// node's amplitude by, 0x142F974B0 on 1.11.240), as the leaf manager
// (0x1406F5510) rewrites it every frame from the game timer (seconds):
//   gust = SinC3 x sum_i sin(pi x Ci x rate x timer),  Ci = 1, 3, 5, 7
// with the [Trees] defaults fFlutterTurbulentC0..C3 = 1, 3, 5, 7,
// fFlutterTurbulentSinC3 = 0.25 and rate 0.03 (manager +0x78, 3.0 x 0.01 from
// its constructor). The weight vector's last shuffle is a splat (shufps 0x00),
// so SinC0..SinC2 never count: every harmonic gets SinC3. Range about
// +-0.735, fundamental period 66.7 s. The plugin used to read this global
// once per tree at resolve, which froze each tree's flutter at whatever the
// gust was then (often near 0): the main reason trees barely moved.
constexpr double kGustRate = 0.03;
constexpr double kGustSinC3 = 0.25;
inline float LeafGustScale(double timerSeconds) {
    const double pi = 3.14159274101257324;  // the game's float pi
    const double x = timerSeconds * kGustRate;
    return (float)(kGustSinC3 * (std::sin(x * pi) + std::sin(x * 3.0 * pi) + std::sin(x * 5.0 * pi) +
                                 std::sin(x * 7.0 * pi)));
}

}  // namespace FoliageWind
