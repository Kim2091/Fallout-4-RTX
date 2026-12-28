#pragma once

// ---------------------------------------------------------------------------
// Projected decals ([Decals], projected_decals.h): cuts the part of a surface that lies in a decal's box and gives it the
// decal's texture coordinates. No game types, so it is tested on its own (tests/decal_cut).
//
// The game projects a decal through a box: u runs along the first axis, v along the second, and the third points into the
// surface. All world values here are in the game's axes and units.
// ---------------------------------------------------------------------------

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace DecalCut {

// Facing: full above this cosine between the triangle and the decal, below it the corner normals fade the decal out, and
// nothing is drawn where they fall under it too. The game's own numbers.
constexpr float kFullFacing = 0.3f;
constexpr float kFadeSlope = 4.0f;
constexpr uint8_t kWholeTexture = 255;

struct Box {
    float axis[3][3] = { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } };   // u, v, and into the surface; unit length
    float origin[3] = {};                                           // the middle
    float size[3] = {};                                             // width, height, depth (whole lengths)
    uint8_t quarter = kWholeTexture;                                // 0..3 = that quarter of the texture
};

struct Bounds {
    float low[3], high[3];
};

// The world box around a decal's box.
inline Bounds BoundsOf(const Box& b) {
    Bounds out;
    for (int i = 0; i < 3; ++i) {
        const float half = 0.5f * (std::fabs(b.axis[0][i]) * b.size[0] + std::fabs(b.axis[1][i]) * b.size[1] +
                                   std::fabs(b.axis[2][i]) * b.size[2]);
        out.low[i] = b.origin[i] - half;
        out.high[i] = b.origin[i] + half;
    }
    return out;
}

inline bool Overlap(const Bounds& a, const Bounds& b) {
    for (int i = 0; i < 3; ++i)
        if (a.low[i] > b.high[i] || b.low[i] > a.high[i]) return false;
    return true;
}

// Usable numbers: a box with some size and three unit axes at right angles.
inline bool Sane(const Box& b, float largest) {
    for (int i = 0; i < 3; ++i) {
        if (!std::isfinite(b.origin[i]) || !(b.size[i] > 0.0f && b.size[i] <= largest)) return false;
        float len = 0.0f, next = 0.0f;
        for (int k = 0; k < 3; ++k) {
            len += b.axis[i][k] * b.axis[i][k];
            next += b.axis[i][k] * b.axis[(i + 1) % 3][k];
        }
        if (!(len > 0.9f && len < 1.1f) || !(std::fabs(next) < 0.1f)) return false;
    }
    return true;
}

// One surface: corners in its own space and the matrix to the world (world = m * p + the last column).
struct Surface {
    const float (*positions)[3] = nullptr;
    const int16_t (*normals)[3] = nullptr;   // 32767 = 1
    size_t corners = 0;
    const uint16_t* short_ = nullptr;        // one of the two index lists
    const uint32_t* long_ = nullptr;
    size_t indices = 0;
    float toWorld[3][4] = {};
};

struct Corner {
    float position[3];   // world, from the decal's middle
    float normal[3];     // world, unit length
    float uv[2];
    float fade;          // 0..1 by how squarely the surface faces the decal
};

struct Result {
    std::vector<Corner> corners;
    std::vector<uint32_t> indices;
};

namespace detail {

struct Point {
    float c[3];   // box space, -0.5..0.5
    float p[3];
    float n[3];
};

inline Point Mix(const Point& a, const Point& b, float t) {
    Point r;
    for (int i = 0; i < 3; ++i) {
        r.c[i] = a.c[i] + (b.c[i] - a.c[i]) * t;
        r.p[i] = a.p[i] + (b.p[i] - a.p[i]) * t;
        r.n[i] = a.n[i] + (b.n[i] - a.n[i]) * t;
    }
    return r;
}

inline float Dot(const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

inline void Unit(float* v) {
    const float len = std::sqrt(Dot(v, v));
    if (len > 1e-12f) for (int i = 0; i < 3; ++i) v[i] /= len;
}

// Keeps what is on the inner side of the box face c[axis] = side * 0.5. `poly` holds `n` points, room for 9.
inline int Clip(Point* poly, int n, int axis, float side) {
    Point out[10];
    int m = 0;
    for (int i = 0; i < n; ++i) {
        const Point& a = poly[i];
        const Point& b = poly[(i + 1) % n];
        const float da = 0.5f - side * a.c[axis], db = 0.5f - side * b.c[axis];
        if (da >= 0.0f) out[m++] = a;
        if ((da >= 0.0f) != (db >= 0.0f)) out[m++] = Mix(a, b, da / (da - db));
    }
    for (int i = 0; i < m; ++i) poly[i] = out[i];
    return m;
}

}  // namespace detail

// Adds the part of `s` inside the box to `out`, lifted by `lift` units off the surface. Stops at `most` triangles and
// returns false then. The triangles keep the order of the surface's corners as seen in the world: a surface whose matrix
// mirrors it is turned round, so that front stays front.
inline bool Cut(const Box& box, const Surface& s, float lift, size_t most, Result& out) {
    using namespace detail;
    if (s.corners == 0 || s.indices < 3 || (!s.short_ && !s.long_)) return true;

    // Surface space to box space in one step.
    float into[3][3], offset[3], move[3];
    for (int k = 0; k < 3; ++k) move[k] = (float)((double)s.toWorld[k][3] - (double)box.origin[k]);
    for (int i = 0; i < 3; ++i) {
        for (int k = 0; k < 3; ++k)
            into[i][k] = (box.axis[i][0] * s.toWorld[0][k] + box.axis[i][1] * s.toWorld[1][k] + box.axis[i][2] * s.toWorld[2][k]) / box.size[i];
        offset[i] = Dot(box.axis[i], move) / box.size[i];
    }
    const auto& w = s.toWorld;
    const float det = w[0][0] * (w[1][1] * w[2][2] - w[1][2] * w[2][1]) - w[0][1] * (w[1][0] * w[2][2] - w[1][2] * w[2][0]) +
                      w[0][2] * (w[1][0] * w[2][1] - w[1][1] * w[2][0]);
    const bool mirrored = det < 0.0f;
    // Normals go through the cofactors, so that a stretched surface keeps right ones.
    float turn[3][3];
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c) {
            const int r1 = (r + 1) % 3, r2 = (r + 2) % 3, c1 = (c + 1) % 3, c2 = (c + 2) % 3;
            turn[r][c] = (w[r1][c1] * w[r2][c2] - w[r1][c2] * w[r2][c1]) * (mirrored ? -1.0f : 1.0f);
        }

    // Which box faces each corner is outside of: most triangles go by this alone.
    thread_local std::vector<uint8_t> outside;
    outside.resize(s.corners);
    for (size_t i = 0; i < s.corners; ++i) {
        uint8_t bits = 0;
        for (int a = 0; a < 3; ++a) {
            const float c = Dot(into[a], s.positions[i]) + offset[a];
            if (c < -0.5f) bits |= (uint8_t)(1u << (2 * a));
            if (c > 0.5f) bits |= (uint8_t)(2u << (2 * a));
        }
        outside[i] = bits;
    }

    const float scale = box.quarter == kWholeTexture ? 1.0f : 0.5f;
    const float middleU = box.quarter == kWholeTexture ? 0.5f : ((box.quarter & 1) ? 0.75f : 0.25f);
    const float middleV = box.quarter == kWholeTexture ? 0.5f : ((box.quarter & 2) ? 0.75f : 0.25f);
    const float up[3] = { -box.axis[2][0], -box.axis[2][1], -box.axis[2][2] };

    for (size_t t = 0; t + 2 < s.indices; t += 3) {
        uint32_t id[3];
        for (int k = 0; k < 3; ++k) id[k] = s.short_ ? s.short_[t + k] : s.long_[t + k];
        if (id[0] >= s.corners || id[1] >= s.corners || id[2] >= s.corners) continue;
        if (outside[id[0]] & outside[id[1]] & outside[id[2]]) continue;

        Point poly[10];
        for (int k = 0; k < 3; ++k) {
            const float* p = s.positions[id[k]];
            const int16_t* n = s.normals[id[k]];
            const float nf[3] = { (float)n[0], (float)n[1], (float)n[2] };
            for (int i = 0; i < 3; ++i) {
                poly[k].p[i] = Dot(w[i], p) + move[i];
                poly[k].c[i] = Dot(into[i], p) + offset[i];
                poly[k].n[i] = Dot(turn[i], nf);
            }
            Unit(poly[k].n);
        }
        // The triangle's own direction, on the side its corner normals point to.
        float e1[3], e2[3];
        for (int i = 0; i < 3; ++i) { e1[i] = poly[1].p[i] - poly[0].p[i]; e2[i] = poly[2].p[i] - poly[0].p[i]; }
        float face[3] = { e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0] };
        if (!(Dot(face, face) > 1e-16f)) continue;
        Unit(face);
        const float mean[3] = { poly[0].n[0] + poly[1].n[0] + poly[2].n[0], poly[0].n[1] + poly[1].n[1] + poly[2].n[1],
                                poly[0].n[2] + poly[1].n[2] + poly[2].n[2] };
        if (Dot(face, mean) < 0.0f) for (float& f : face) f = -f;
        const bool square = Dot(face, up) >= kFullFacing;
        const auto fadeOf = [&](const float* n) {
            return square ? 1.0f : (std::min)(1.0f, (std::max)(0.0f, kFadeSlope * (Dot(n, up) - kFullFacing)));
        };
        if (!square && fadeOf(poly[0].n) <= 0.0f && fadeOf(poly[1].n) <= 0.0f && fadeOf(poly[2].n) <= 0.0f) continue;

        int n = 3;
        const uint8_t any = outside[id[0]] | outside[id[1]] | outside[id[2]];
        for (int a = 0; a < 3 && n >= 3; ++a) {
            if (any & (1u << (2 * a))) n = Clip(poly, n, a, -1.0f);
            if (n >= 3 && (any & (2u << (2 * a)))) n = Clip(poly, n, a, 1.0f);
        }
        if (n < 3) continue;
        if (out.indices.size() / 3 + (size_t)(n - 2) > most) return false;

        const uint32_t base = (uint32_t)out.corners.size();
        for (int k = 0; k < n; ++k) {
            Corner c;
            Unit(poly[k].n);
            for (int i = 0; i < 3; ++i) {
                c.normal[i] = poly[k].n[i];
                c.position[i] = poly[k].p[i] + face[i] * lift;
            }
            c.uv[0] = poly[k].c[0] * scale + middleU;
            c.uv[1] = poly[k].c[1] * scale + middleV;
            c.fade = fadeOf(poly[k].n);
            out.corners.push_back(c);
        }
        for (int k = 1; k + 1 < n; ++k) {
            // A cut through a corner leaves slivers without area.
            float a[3], b[3];
            for (int i = 0; i < 3; ++i) { a[i] = poly[k].p[i] - poly[0].p[i]; b[i] = poly[k + 1].p[i] - poly[0].p[i]; }
            const float x = a[1] * b[2] - a[2] * b[1], y = a[2] * b[0] - a[0] * b[2], z = a[0] * b[1] - a[1] * b[0];
            if (!(x * x + y * y + z * z > 1e-8f)) continue;
            out.indices.push_back(base);
            out.indices.push_back(base + (uint32_t)(mirrored ? k + 1 : k));
            out.indices.push_back(base + (uint32_t)(mirrored ? k : k + 1));
        }
    }
    return true;
}

}  // namespace DecalCut
