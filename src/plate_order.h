#pragma once

// Thin plates in the game's models: a front and a back that face opposite ways and lie in almost the same plane, such as road signs and
// corrugated panels. Rounded corners put the back a hair in FRONT of the front in places. The game never draws the side that faces away, so
// it shows no fault. Ray traced, the camera looks through the back as well, but the light that should reach the front starts in the gap
// between the two and is blocked: a black patch. Drawn from both sides, the back covers the front instead.
//
// Separate moves such pairs apart, each plate a little to its own side. No game types, so it is tested on its own (tests/plate_order).

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace PlateOrder {
    struct Limits {
        float furthest = 0.25f;  // plates further apart than this are left alone, in the model's units
        float margin = 0.03f;    // how far each plate ends up on its own side
        float opposite = 0.98f;  // cosine: how exactly the two face opposite ways
        size_t mostTriangles = 60000;
        size_t mostPairs = 4000000;  // looked at; beyond it the rest of the mesh stays as it is
    };

    struct Vec { float x, y, z; };
    inline Vec Sub(const Vec& a, const Vec& b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
    inline float Dot(const Vec& a, const Vec& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
    inline Vec Cross(const Vec& a, const Vec& b) { return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x }; }
    inline float Axis(const Vec& a, int i) { return i == 0 ? a.x : i == 1 ? a.y : a.z; }

    struct Face {
        Vec p[3];
        Vec n;          // unit length, to the side the vertex normals show
        Vec low, high;
        float push;     // 0 = stays
    };

    // The part of `a` that lies over `b`, seen along b's normal: the lowest and highest distance of a's plane there from b's plane, measured
    // along a's normal, so above 0 = b lies in front of a. False when the two do not overlap.
    inline bool CoverRange(const Face& a, const Face& b, float& low, float& high) {
        Vec poly[10], next[10];
        int count = 3;
        for (int i = 0; i < 3; ++i) poly[i] = a.p[i];
        const Vec middle = { (b.p[0].x + b.p[1].x + b.p[2].x) / 3, (b.p[0].y + b.p[1].y + b.p[2].y) / 3, (b.p[0].z + b.p[1].z + b.p[2].z) / 3 };
        for (int e = 0; e < 3 && count > 0; ++e) {
            const Vec& from = b.p[e];
            Vec inward = Cross(b.n, Sub(b.p[(e + 1) % 3], from));
            const float length = std::sqrt(Dot(inward, inward));
            if (length < 1e-9f) return false;
            const float sign = Dot(inward, Sub(middle, from)) < 0 ? -1.0f / length : 1.0f / length;
            int kept = 0;
            for (int i = 0; i < count; ++i) {
                const Vec& p = poly[i];
                const Vec& q = poly[(i + 1) % count];
                // A little inside, so that neighbours that only share an edge do not count.
                const float dp = Dot(inward, Sub(p, from)) * sign - 0.01f, dq = Dot(inward, Sub(q, from)) * sign - 0.01f;
                if (dp >= 0) next[kept++] = p;
                if ((dp >= 0) != (dq >= 0)) {
                    const float t = dp / (dp - dq);
                    next[kept++] = { p.x + (q.x - p.x) * t, p.y + (q.y - p.y) * t, p.z + (q.z - p.z) * t };
                }
            }
            count = kept;
            for (int i = 0; i < count; ++i) poly[i] = next[i];
        }
        if (count < 3) return false;
        const float along = Dot(a.n, b.n);
        low = 3.4e38f;
        high = -3.4e38f;
        for (int i = 0; i < count; ++i) {
            const float d = Dot(Sub(b.p[0], poly[i]), b.n) / along;
            low = (std::min)(low, d);
            high = (std::max)(high, d);
        }
        return true;
    }

    // Moves vertices of `vertices` (position[3], normal[3]). Returns how many moved; 0 = nothing changed. No indices = a plain triangle list.
    template <typename Vertex>
    size_t Separate(std::vector<Vertex>& vertices, const std::vector<uint32_t>& indices, const Limits& limits = Limits()) {
        const size_t triangles = (indices.empty() ? vertices.size() : indices.size()) / 3;
        if (triangles < 2 || triangles > limits.mostTriangles) return 0;
        const auto index = [&](size_t t, int k) { return indices.empty() ? (uint32_t)(t * 3 + k) : indices[t * 3 + k]; };
        std::vector<Face> faces;
        std::vector<uint32_t> source;
        faces.reserve(triangles);
        source.reserve(triangles);
        for (size_t t = 0; t < triangles; ++t) {
            Face f;
            Vec shown = { 0, 0, 0 };
            bool usable = true;
            for (int k = 0; k < 3; ++k) {
                const uint32_t v = index(t, k);
                if (v >= vertices.size()) { usable = false; break; }
                f.p[k] = { vertices[v].position[0], vertices[v].position[1], vertices[v].position[2] };
                shown = { shown.x + vertices[v].normal[0], shown.y + vertices[v].normal[1], shown.z + vertices[v].normal[2] };
            }
            if (!usable) continue;
            const Vec c = Cross(Sub(f.p[1], f.p[0]), Sub(f.p[2], f.p[0]));
            const float length = std::sqrt(Dot(c, c));
            if (!(length > 1e-3f)) continue;  // no area, or not a number
            const float scale = (Dot(c, shown) < 0 ? -1.0f : 1.0f) / length;
            f.n = { c.x * scale, c.y * scale, c.z * scale };
            f.low = f.high = f.p[0];
            for (int k = 1; k < 3; ++k) {
                f.low = { (std::min)(f.low.x, f.p[k].x), (std::min)(f.low.y, f.p[k].y), (std::min)(f.low.z, f.p[k].z) };
                f.high = { (std::max)(f.high.x, f.p[k].x), (std::max)(f.high.y, f.p[k].y), (std::max)(f.high.z, f.p[k].z) };
            }
            f.push = 0;
            faces.push_back(f);
            source.push_back((uint32_t)t);
        }

        // Along the axis a plate faces it is thin, so only few others share its range there. 0.57 = the least largest part of a direction.
        // Only faces to opposite sides of the axis can be a pair, so the two sides are kept apart: ground and walls, which have one side, cost
        // nothing here.
        size_t looked = 0;
        bool any = false;
        struct Entry { float low; uint32_t face; };
        const auto before = [](const Entry& a, const Entry& b) { return a.low != b.low ? a.low < b.low : a.face < b.face; };
        std::vector<Entry> sides[2];
        for (int axis = 0; axis < 3; ++axis) {
            sides[0].clear();
            sides[1].clear();
            for (uint32_t i = 0; i < faces.size(); ++i) {
                const float along = Axis(faces[i].n, axis);
                if (std::fabs(along) > 0.55f) sides[along < 0].push_back({ Axis(faces[i].low, axis), i });
            }
            if (sides[0].empty() || sides[1].empty()) continue;
            for (std::vector<Entry>& side : sides) std::sort(side.begin(), side.end(), before);
            const int other = (axis + 1) % 3, third = (axis + 2) % 3;
            const float reach = limits.furthest;
            for (int s = 0; s < 2; ++s) {
                const std::vector<Entry>& ones = sides[s];
                const std::vector<Entry>& others = sides[1 - s];
                size_t first = 0;  // the first of the others that comes after the one looked at
                for (size_t i = 0; i < ones.size() && looked < limits.mostPairs; ++i) {
                    while (first < others.size() && before(others[first], ones[i])) ++first;
                    if (first == others.size()) break;
                    Face& a = faces[ones[i].face];
                    const float end = Axis(a.high, axis) + reach;
                    for (size_t j = first; j < others.size() && looked < limits.mostPairs; ++j) {
                        if (others[j].low > end) break;
                        ++looked;
                        Face& b = faces[others[j].face];
                        if (Axis(b.low, other) > Axis(a.high, other) || Axis(a.low, other) > Axis(b.high, other) ||
                            Axis(b.low, third) > Axis(a.high, third) || Axis(a.low, third) > Axis(b.high, third) ||
                            Dot(a.n, b.n) > -limits.opposite) continue;
                        float low, high;
                        if (!CoverRange(a, b, low, high)) continue;
                        // In the right order with room to spare, or no pair of plates at all.
                        if (high <= -limits.margin || high > reach || low < -reach) continue;
                        const float push = (std::max)(high, 0.0f) * 0.5f + limits.margin;
                        a.push = (std::max)(a.push, push);
                        b.push = (std::max)(b.push, push);
                        any = true;
                    }
                }
            }
        }
        if (!any) return 0;

        std::vector<Vec> direction(vertices.size(), Vec{ 0, 0, 0 });
        std::vector<float> amount(vertices.size(), 0.0f);
        for (size_t i = 0; i < faces.size(); ++i) {
            const Face& f = faces[i];
            if (f.push <= 0) continue;
            for (int k = 0; k < 3; ++k) {
                const uint32_t v = index(source[i], k);
                direction[v] = { direction[v].x + f.n.x, direction[v].y + f.n.y, direction[v].z + f.n.z };
                amount[v] = (std::max)(amount[v], f.push);
            }
        }
        size_t moved = 0;
        for (size_t v = 0; v < vertices.size(); ++v) {
            const float length = std::sqrt(Dot(direction[v], direction[v]));
            if (amount[v] <= 0 || length < 0.3f) continue;  // a vertex both plates share has no side of its own
            vertices[v].position[0] += direction[v].x * (amount[v] / length);
            vertices[v].position[1] += direction[v].y * (amount[v] / length);
            vertices[v].position[2] += direction[v].z * (amount[v] / length);
            ++moved;
        }
        return moved;
    }
}
