// The part of a surface inside a projected decal's box (src/decal_cut.h).
#include "decal_cut.h"

#include <array>
#include <cstdio>

using namespace DecalCut;

static int g_failed = 0;
static void Check(bool ok, const char* what) {
    if (ok) return;
    ++g_failed;
    std::printf("FAILED: %s\n", what);
}
static bool Near(float a, float b, float by = 1e-3f) { return std::fabs(a - b) <= by; }

struct Mesh {
    std::vector<std::array<float, 3>> p;
    std::vector<std::array<int16_t, 3>> n;
    std::vector<uint16_t> i;
    Surface At(float x = 0, float y = 0, float z = 0) const {
        Surface s;
        s.positions = reinterpret_cast<const float(*)[3]>(p.data());
        s.normals = reinterpret_cast<const int16_t(*)[3]>(n.data());
        s.corners = p.size();
        s.short_ = i.data();
        s.indices = i.size();
        for (int k = 0; k < 3; ++k) s.toWorld[k][k] = 1.0f;
        s.toWorld[0][3] = x; s.toWorld[1][3] = y; s.toWorld[2][3] = z;
        return s;
    }
    void Quad(std::array<float, 3> a, std::array<float, 3> b, std::array<float, 3> c, std::array<float, 3> d, std::array<int16_t, 3> normal) {
        const uint16_t at = (uint16_t)p.size();
        for (const auto& q : { a, b, c, d }) { p.push_back(q); n.push_back(normal); }
        for (int k : { 0, 1, 2, 0, 2, 3 }) i.push_back((uint16_t)(at + k));
    }
};

static float Area(const Result& r) {
    float sum = 0;
    for (size_t t = 0; t < r.indices.size(); t += 3) {
        const float* a = r.corners[r.indices[t]].position; const float* b = r.corners[r.indices[t + 1]].position; const float* c = r.corners[r.indices[t + 2]].position;
        const float u[3] = { b[0] - a[0], b[1] - a[1], b[2] - a[2] }, v[3] = { c[0] - a[0], c[1] - a[1], c[2] - a[2] };
        const float x = u[1] * v[2] - u[2] * v[1], y = u[2] * v[0] - u[0] * v[2], z = u[0] * v[1] - u[1] * v[0];
        sum += 0.5f * std::sqrt(x * x + y * y + z * z);
    }
    return sum;
}

// A decal that looks straight down onto the floor: u along +x, v along -y, into the floor -z.
static Box Down(float w, float h, float d) {
    Box b;
    const float axes[3][3] = { { 1, 0, 0 }, { 0, -1, 0 }, { 0, 0, -1 } };
    for (int r = 0; r < 3; ++r) for (int c = 0; c < 3; ++c) b.axis[r][c] = axes[r][c];
    b.size[0] = w; b.size[1] = h; b.size[2] = d;
    return b;
}

int main() {
    Mesh floor;
    floor.Quad({ -100, -100, 0 }, { 100, -100, 0 }, { 100, 100, 0 }, { -100, 100, 0 }, { 0, 0, 32767 });
    const size_t kMost = 1000;

    {   // Worked by hand: 40 wide, 20 high, middle at (50000, 30010, 512).
        Box b = Down(40, 20, 10);
        b.origin[0] = 50000; b.origin[1] = 30010; b.origin[2] = 512;
        Result r;
        Check(Cut(b, floor.At(50000, 30000, 512), 0.0f, kMost, r), "a floor fits the limit");
        Check(Near(Area(r), 800.0f, 0.5f), "the piece is as large as the decal");
        bool corners[4] = {};
        for (const Corner& c : r.corners) {
            // The left edge (x = -20) is u 0; the far edge (y = +10) is v 0, as v runs along -y.
            Check(Near(c.uv[0], (c.position[0] + 20) / 40) && Near(c.uv[1], (10 - c.position[1]) / 20), "texture coordinates follow the axes");
            Check(Near(c.position[2], 0) && Near(c.normal[2], 1) && Near(c.fade, 1), "on the floor, facing up, full strength");
            for (int k = 0; k < 4; ++k)
                if (Near(c.position[0], (k & 1) ? 20.f : -20.f) && Near(c.position[1], (k & 2) ? 10.f : -10.f)) corners[k] = true;
        }
        Check(corners[0] && corners[1] && corners[2] && corners[3], "all four corners are there");
        for (size_t t = 0; t < r.indices.size(); t += 3) {
            const float* a = r.corners[r.indices[t]].position; const float* e = r.corners[r.indices[t + 1]].position; const float* c = r.corners[r.indices[t + 2]].position;
            Check((e[0] - a[0]) * (c[1] - a[1]) - (e[1] - a[1]) * (c[0] - a[0]) > 0, "the triangles keep the floor's order");
        }
        b.quarter = 2;   // the lower left quarter
        Result q;
        Cut(b, floor.At(50000, 30000, 512), 0.0f, kMost, q);
        for (const Corner& c : q.corners)
            Check(Near(c.uv[0], (c.position[0] + 20) / 80) && Near(c.uv[1], 0.5f + (10 - c.position[1]) / 40), "a quarter of the texture");
        Check(!q.corners.empty(), "the quarter is drawn");
    }
    {   // Turned by 30 degrees about the vertical and tilted by 45 about its own u axis.
        const float a = 3.14159265f / 6, s = std::sin(a), c = std::cos(a), h = std::sqrt(0.5f);
        Box b;
        const float u[3] = { c, s, 0 }, into[3] = { s * h, -c * h, -h }, v[3] = { s * h, -c * h, h };
        for (int k = 0; k < 3; ++k) { b.axis[0][k] = u[k]; b.axis[1][k] = v[k]; b.axis[2][k] = into[k]; }
        b.size[0] = 30; b.size[1] = 20; b.size[2] = 100;
        Check(Sane(b, 1000), "a turned box is usable");
        Result r;
        Cut(b, floor.At(), 0.0f, kMost, r);
        Check(Near(Area(r), 30 * 20 / h, 1.0f), "a tilted box draws longer on the floor");
        for (const Corner& k : r.corners) {
            const float du = k.position[0] * u[0] + k.position[1] * u[1], dv = k.position[0] * v[0] + k.position[1] * v[1];
            Check(Near(k.uv[0], du / 30 + 0.5f) && Near(k.uv[1], dv / 20 + 0.5f), "tilted texture coordinates");
            Check(k.uv[0] > -1e-3f && k.uv[0] < 1.001f && k.uv[1] > -1e-3f && k.uv[1] < 1.001f, "inside the texture");
        }
    }
    {   // Over the edge of a step: the top ends at x = 0, the side falls away from there.
        Mesh step;
        step.Quad({ -100, -100, 0 }, { 0, -100, 0 }, { 0, 100, 0 }, { -100, 100, 0 }, { 0, 0, 32767 });
        step.Quad({ 0, -100, 0 }, { 0, -100, -50 }, { 0, 100, -50 }, { 0, 100, 0 }, { 32767, 0, 0 });
        Result r;
        Cut(Down(40, 40, 20), step.At(), 0.0f, kMost, r);
        Check(Near(Area(r), 800.0f, 0.5f), "half of the decal lies on the step, nothing hangs in the air or runs down the side");
        Box slanted = Down(40, 40, 60);
        const float h = std::sqrt(0.5f);
        const float axes[3][3] = { { h, 0, -h }, { 0, -1, 0 }, { -h, 0, -h } };
        for (int i = 0; i < 3; ++i) for (int k = 0; k < 3; ++k) slanted.axis[i][k] = axes[i][k];
        Result both;
        Cut(slanted, step.At(), 0.0f, kMost, both);
        float low = 0;
        for (const Corner& c : both.corners) low = (std::min)(low, c.position[2]);
        Check(low < -10, "a slanted one covers both sides of the edge");
    }
    {   // Nothing there.
        Result r;
        Box high = Down(40, 40, 10);
        high.origin[2] = 20;
        Check(Cut(high, floor.At(), 0.0f, kMost, r) && r.indices.empty(), "above the floor: empty");
        Mesh ceiling;
        ceiling.Quad({ -100, -100, 0 }, { -100, 100, 0 }, { 100, 100, 0 }, { 100, -100, 0 }, { 0, 0, -32767 });
        Check(Cut(Down(40, 40, 10), ceiling.At(), 0.0f, kMost, r) && r.indices.empty(), "the underside: empty");
        Check(Cut(Down(40, 40, 10), Surface{}, 0.0f, kMost, r) && r.indices.empty(), "no surface: empty");
        Mesh wrong = floor;
        wrong.i[1] = 99;
        Cut(Down(400, 400, 10), wrong.At(), 0.0f, kMost, r);
        Check(r.indices.size() == 3, "a corner that does not exist drops its triangle only");
    }
    {   // Mirrored and scaled surface, lift, limit, bounds.
        Surface s = floor.At();
        s.toWorld[0][0] = -2.0f;
        Result r;
        Cut(Down(40, 20, 10), s, 0.25f, kMost, r);
        Check(Near(Area(r), 800.0f, 0.5f), "a mirrored floor is covered too");
        const float* a = r.corners[r.indices[0]].position; const float* e = r.corners[r.indices[1]].position; const float* c = r.corners[r.indices[2]].position;
        Check((e[0] - a[0]) * (c[1] - a[1]) - (e[1] - a[1]) * (c[0] - a[0]) > 0, "and front stays front");
        Check(Near(a[2], 0.25f) && Near(r.corners[0].normal[2], 1), "lifted off the surface");
        Result few;
        Check(!Cut(Down(40, 20, 10), floor.At(), 0.0f, 1, few) && few.indices.size() <= 3, "stops at the limit");
        const Bounds box = BoundsOf(Down(40, 20, 10));
        Check(Near(box.low[0], -20) && Near(box.high[1], 10) && Near(box.high[2], 5), "the box around it");
        Check(Overlap(box, { { 19, 0, 0 }, { 30, 1, 1 } }) && !Overlap(box, { { 21, 0, 0 }, { 30, 1, 1 } }), "overlap");
        Box bad = Down(40, 0, 10);
        Check(!Sane(bad, 1000), "a box without height is refused");
        bad = Down(40, 20, 10);
        bad.axis[0][0] = NAN;
        Check(!Sane(bad, 1000) && Sane(Down(40, 20, 10), 1000), "and one with broken numbers");
    }
    std::printf(g_failed ? "%d checks failed\n" : "decal_cut: all checks passed\n", g_failed);
    return g_failed ? 1 : 0;
}
