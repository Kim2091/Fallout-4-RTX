#pragma once
// [Materials] PaletteRowsPerPart: which palette rows a lit mesh uses, and which triangles take which row.
//
// The game reads the row of a grayscale-to-palette mesh from each vertex (the colour stream's red). Merged pieces hold
// parts with different rows, and some models paint several rows into one shape. Remix gets one baked texture per
// material, so the triangles are sorted into a few groups of rows that look the same.
//
// Pure functions, no engine or D3D types, so the unit test (tests/palette_row_groups) builds them alone.

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace PaletteRowGroups {

constexpr int    kMaxGroups = 6;      // groups per mesh; more change almost nothing (docs/materials.md)
constexpr float  kTolerance = 0.02f;  // rows closer than this look the same (5 of 255)
constexpr double kMinShare  = 0.002;  // a new group needs this share of the mesh's area

// A palette row at evenly spaced grays: red, green, blue as shown (gamma), and the palette's gloss.
constexpr int kSamples = 24;
struct RowLook { float value[kSamples][4]; };

// How different two rows look: the mean difference of their colours. The gloss counts a quarter.
inline float Difference(const RowLook& a, const RowLook& b, bool withGloss)
{
    float colour = 0.0f, gloss = 0.0f;
    for (int i = 0; i < kSamples; ++i) {
        for (int c = 0; c < 3; ++c) colour += std::fabs(a.value[i][c] - b.value[i][c]);
        gloss += std::fabs(a.value[i][3] - b.value[i][3]);
    }
    colour /= 3.0f * kSamples;
    gloss  /= 4.0f * kSamples;
    return withGloss ? (std::max)(colour, gloss) : colour;
}

// The row of a triangle: the middle one of its corners. Where the row runs smoothly over a shape this is closest to the
// game, and a triangle on the border of two parts takes the row that two of its corners have.
inline uint8_t MiddleRow(uint8_t a, uint8_t b, uint8_t c)
{
    return (std::max)((std::min)(a, b), (std::min)((std::max)(a, b), c));
}

struct Groups {
    int     count = 0;              // 0 = not made; 1 = the whole mesh has one row
    uint8_t row[kMaxGroups] = {};   // the row byte each group is baked with
    uint8_t groupOf[256] = {};      // row byte -> group
};

// Sorts the row bytes with a weight (area) into groups. Group 0 has the row `base`, which the mesh would be baked with
// alone. A row that gets no group of its own goes to the one that looks nearest, so no triangle is ever left out.
// `difference(a, b)` compares two row bytes.
template <class DifferenceOf>
Groups Build(const double (&weight)[256], uint8_t base, DifferenceOf&& difference,
             float tolerance = kTolerance, int maxGroups = kMaxGroups, double minShare = kMinShare)
{
    Groups g;
    g.count = 1;
    g.row[0] = base;
    maxGroups = (std::min)((std::max)(maxGroups, 1), kMaxGroups);

    std::vector<int> used;
    double total = 0.0;
    for (int b = 0; b < 256; ++b) {
        if (weight[b] > 0.0) { used.push_back(b); total += weight[b]; }
    }
    if (!(total > 0.0)) return g;

    const size_t n = used.size();
    std::vector<float> nearest(n);
    for (size_t i = 0; i < n; ++i) nearest[i] = difference((uint8_t)used[i], base);
    std::vector<float> between(n * n, 0.0f);
    bool compared = false;
    while (g.count < maxGroups) {
        if (std::none_of(nearest.begin(), nearest.end(), [&](float d) { return d > tolerance; })) break;
        if (!compared) {
            compared = true;
            for (size_t i = 0; i < n; ++i) {
                for (size_t j = i + 1; j < n; ++j) {
                    between[i * n + j] = between[j * n + i] = difference((uint8_t)used[i], (uint8_t)used[j]);
                }
            }
        }
        // The row that takes the most wrong colour away.
        double best = 0.0;
        size_t pick = n;
        for (size_t c = 0; c < n; ++c) {
            if (!(nearest[c] > tolerance)) continue;
            double gain = 0.0, share = 0.0;
            for (size_t i = 0; i < n; ++i) {
                const float d = between[c * n + i];
                if (!(d < nearest[i])) continue;
                gain += weight[used[i]] * (nearest[i] - d);
                if (nearest[i] > tolerance) share += weight[used[i]];
            }
            if (share < minShare * total) continue;
            if (gain > best) { best = gain; pick = c; }
        }
        if (pick == n) break;
        for (size_t i = 0; i < n; ++i) {
            if (between[pick * n + i] < nearest[i]) {
                nearest[i] = between[pick * n + i];
                g.groupOf[used[i]] = (uint8_t)g.count;
            }
        }
        g.row[g.count++] = (uint8_t)used[pick];
    }
    return g;
}

// The area and the number of triangles per row byte. Triangles without area (the fillers of merged meshes) do not count.
template <class PositionOf>
void Weigh(const uint32_t* indices, size_t indexCount, const uint8_t* rows, size_t vertexCount, PositionOf&& position,
           double (&area)[256], uint32_t (&triangles)[256])
{
    std::fill(std::begin(area), std::end(area), 0.0);
    std::fill(std::begin(triangles), std::end(triangles), 0u);
    for (size_t t = 0; t + 2 < indexCount; t += 3) {
        const uint32_t a = indices[t], b = indices[t + 1], c = indices[t + 2];
        if (a >= vertexCount || b >= vertexCount || c >= vertexCount || a == b || b == c || a == c) continue;
        const float* pa = position(a);
        const float* pb = position(b);
        const float* pc = position(c);
        const double u[3] = { (double)pb[0] - pa[0], (double)pb[1] - pa[1], (double)pb[2] - pa[2] };
        const double v[3] = { (double)pc[0] - pa[0], (double)pc[1] - pa[1], (double)pc[2] - pa[2] };
        const double x = u[1] * v[2] - u[2] * v[1], y = u[2] * v[0] - u[0] * v[2], z = u[0] * v[1] - u[1] * v[0];
        const double size = std::sqrt(x * x + y * y + z * z);
        if (!(size > 0.0)) continue;
        const uint8_t row = MiddleRow(rows[a], rows[b], rows[c]);
        area[row] += size;
        ++triangles[row];
    }
}

// The rows of a merged piece. The game multiplies each vertex's red by a factor of the part it belongs to (the 17th value
// of the part's record): the part's own palette row. `rows` holds one red per vertex, or nothing when all have `own`.
// recordOf(triangle) names the part, factorOf(part) gives its factor. Returns the row most vertices have; `rows` is
// left empty when that is the only one. Triangles without area (the fillers of merged meshes) do not count.
template <class RecordOf, class FactorOf>
uint8_t ScaleRows(const uint32_t* indices, size_t indexCount, size_t vertexCount, uint8_t own, std::vector<uint8_t>& rows,
                  RecordOf&& recordOf, FactorOf&& factorOf)
{
    if (rows.size() != vertexCount) rows.assign(vertexCount, own);
    std::vector<uint8_t> done(vertexCount, 0);
    size_t count[256] = {};
    for (size_t t = 0; t * 3 + 2 < indexCount; ++t) {
        const uint32_t a = indices[t * 3], b = indices[t * 3 + 1], c = indices[t * 3 + 2];
        if (a == b || b == c || a == c) continue;
        const float factor = factorOf(recordOf(t));
        for (const uint32_t v : { a, b, c }) {
            if (v >= vertexCount || done[v]) continue;
            done[v] = 1;
            if (factor >= 0.0f && factor <= 4.0f) {  // not for a value that is no factor
                rows[v] = (uint8_t)(std::min)(rows[v] * factor + 0.5f, 255.0f);
            }
            ++count[rows[v]];
        }
    }
    int most = own;
    for (int b = 0; b < 256; ++b) if (count[b] > count[most]) most = b;
    size_t used = 0;
    for (const size_t n : count) used += n > 0;
    if (used <= 1) {
        rows.clear();
    } else {
        for (size_t v = 0; v < vertexCount; ++v) if (!done[v]) rows[v] = (uint8_t)most;
    }
    return (uint8_t)most;
}

// The groups that a piece of the mesh (its triangles) uses. groups[0] is the piece's own material; partOf has one entry
// per triangle, an index into groups, and is empty when the whole piece is in one group.
struct Piece {
    std::vector<uint8_t> groups;
    std::vector<uint8_t> partOf;
};

// keepBase: group 0 stays the piece's own material when any triangle uses it. Otherwise the group with the most
// triangles is. Indices past the end count as the base row.
inline Piece PieceOf(const uint32_t* indices, size_t indexCount, const uint8_t* rows, size_t vertexCount,
                     const Groups& g, bool keepBase)
{
    Piece p;
    const size_t triangles = indexCount / 3;
    std::vector<uint8_t> group(triangles);
    size_t count[kMaxGroups] = {};
    for (size_t t = 0; t < triangles; ++t) {
        const uint32_t a = indices[t * 3], b = indices[t * 3 + 1], c = indices[t * 3 + 2];
        const bool inside = a < vertexCount && b < vertexCount && c < vertexCount;
        group[t] = inside ? g.groupOf[MiddleRow(rows[a], rows[b], rows[c])] : 0;
        ++count[group[t]];
    }
    int own = 0;
    if (!keepBase || count[0] == 0) {
        for (int i = 1; i < kMaxGroups; ++i) if (count[i] > count[own]) own = i;
    }
    uint8_t place[kMaxGroups] = {};
    p.groups.push_back((uint8_t)own);
    for (int i = 0; i < kMaxGroups; ++i) {
        if (i == own || count[i] == 0) continue;
        place[i] = (uint8_t)p.groups.size();
        p.groups.push_back((uint8_t)i);
    }
    if (p.groups.size() > 1) {
        for (uint8_t& x : group) x = place[x];
        p.partOf = std::move(group);
    }
    return p;
}

// The triangles of one part with only the vertices they use, in the order they are first used. `vertices` gets the old
// vertex index of each new vertex, `out` the new indices.
inline void TakePart(const uint32_t* indices, size_t indexCount, const std::vector<uint8_t>& partOf, uint8_t part,
                     size_t vertexCount, std::vector<uint32_t>& vertices, std::vector<uint32_t>& out)
{
    vertices.clear();
    out.clear();
    std::vector<uint32_t> place(vertexCount, UINT32_MAX);
    for (size_t t = 0; t * 3 + 2 < indexCount && t < partOf.size(); ++t) {
        if (partOf[t] != part) continue;
        if (indices[t * 3] >= vertexCount || indices[t * 3 + 1] >= vertexCount || indices[t * 3 + 2] >= vertexCount) continue;
        for (int k = 0; k < 3; ++k) {
            uint32_t& to = place[indices[t * 3 + k]];
            if (to == UINT32_MAX) {
                to = (uint32_t)vertices.size();
                vertices.push_back(indices[t * 3 + k]);
            }
            out.push_back(to);
        }
    }
}

}  // namespace PaletteRowGroups
