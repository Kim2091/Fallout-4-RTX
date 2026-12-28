#pragma once

// How far a picture that scrolls over a glow, mist or foam shape moves on the
// screen, so OnFrame can leave out steps nobody can see ([Effects]
// SkipBelowPixels). Every step sent costs an upload, a BLAS refit and the
// merging of the shapes around it. Pure functions (tests/effect_step).

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace EffectStep {

// A shape in its own space.
struct Extent {
    float center[3] = {};
    float radius = 0.0f;
    // How far on the surface one unit of each texture coordinate reaches, by
    // the size of its triangles. 0 = cannot say: every step counts.
    float unitsPerU = 0.0f;
    float unitsPerV = 0.0f;
};

// position(i) and texcoord(i) return pointers to three and two floats.
template <class Position, class Texcoord>
Extent Measure(size_t vertexCount, const uint32_t* indices, size_t indexCount, Position position, Texcoord texcoord) {
    Extent e;
    if (vertexCount == 0) return e;
    float lo[3], hi[3];
    for (int k = 0; k < 3; ++k) lo[k] = hi[k] = position(0)[k];
    for (size_t i = 1; i < vertexCount; ++i) {
        for (int k = 0; k < 3; ++k) {
            lo[k] = (std::min)(lo[k], position(i)[k]);
            hi[k] = (std::max)(hi[k], position(i)[k]);
        }
    }
    float r2 = 0.0f;
    for (int k = 0; k < 3; ++k) {
        e.center[k] = 0.5f * (lo[k] + hi[k]);
        r2 += 0.25f * (hi[k] - lo[k]) * (hi[k] - lo[k]);
    }
    e.radius = std::sqrt(r2);

    // The length of dP/du and dP/dv of each triangle, squared and weighted by area.
    double sumU = 0.0, sumV = 0.0, area = 0.0;
    for (size_t t = 0; t + 2 < indexCount; t += 3) {
        const uint32_t a = indices[t], b = indices[t + 1], c = indices[t + 2];
        if (a >= vertexCount || b >= vertexCount || c >= vertexCount) return e;
        const float *pa = position(a), *pb = position(b), *pc = position(c);
        const float *ta = texcoord(a), *tb = texcoord(b), *tc = texcoord(c);
        double e1[3], e2[3];
        for (int k = 0; k < 3; ++k) { e1[k] = (double)pb[k] - pa[k]; e2[k] = (double)pc[k] - pa[k]; }
        const double u1 = (double)tb[0] - ta[0], v1 = (double)tb[1] - ta[1];
        const double u2 = (double)tc[0] - ta[0], v2 = (double)tc[1] - ta[1];
        const double det = u1 * v2 - u2 * v1;
        const double n[3] = { e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0] };
        const double size = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
        if (!(size > 1.0e-9) || !(std::fabs(det) > 1.0e-12)) continue;
        double u = 0.0, v = 0.0;
        for (int k = 0; k < 3; ++k) {
            const double du = (e1[k] * v2 - e2[k] * v1) / det;
            const double dv = (e2[k] * u1 - e1[k] * u2) / det;
            u += du * du;
            v += dv * dv;
        }
        sumU += u * size;
        sumV += v * size;
        area += size;
    }
    if (area > 0.0) {
        e.unitsPerU = (float)std::sqrt(sumU / area);
        e.unitsPerV = (float)std::sqrt(sumV / area);
    }
    return e;
}

// How far the picture moves on a screen of 1080 lines when its coordinates
// change by (du, dv). `scale`: the shape's size in the world. `distance`: from
// the camera to the shape's middle. Taken where the shape is nearest; inside
// it, or when the shape cannot say, the answer is endless.
inline float Pixels(const Extent& e, float du, float dv, float scale, float distance, float fovYDegrees) {
    constexpr float kEndless = 3.0e38f;
    const float nearest = distance - e.radius * scale;
    const float half = std::tan(0.5f * fovYDegrees * 0.01745329252f);
    if (!(nearest > 1.0f) || !(half > 0.0f) || !(e.unitsPerU > 0.0f) || !(e.unitsPerV > 0.0f)) return kEndless;
    const float x = du * e.unitsPerU * scale, y = dv * e.unitsPerV * scale;
    const float pixels = std::sqrt(x * x + y * y) / nearest * (540.0f / half);
    return pixels >= 0.0f ? pixels : kEndless;  // NaN: endless
}

}  // namespace EffectStep
