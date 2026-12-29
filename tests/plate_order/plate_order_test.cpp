// Standalone test of src/plate_order.h: plates that face opposite ways and lie in almost one plane.
// With a file (one triangle per line: 3 x position and normal) it also prints what Separate does to a real model.
// Exit code 0 = all passed. Not part of the plugin.

#include "plate_order.h"

#include <chrono>
#include <cstdio>
#include <string>

namespace {

struct Vertex { float position[3]; float normal[3]; };
int g_failures = 0;
void Check(bool ok, const char* what) { if (!ok) { ++g_failures; std::printf("FAIL: %s\n", what); } }

// A square of 20 units that faces up (up = 1) or down (-1), its corners at the four heights.
void Plate(std::vector<Vertex>& v, std::vector<uint32_t>& i, const float height[4], float up, float x = 0) {
    const uint32_t base = (uint32_t)v.size();
    const float corner[4][2] = { { 0, 0 }, { 20, 0 }, { 20, 20 }, { 0, 20 } };
    for (int k = 0; k < 4; ++k) v.push_back({ { x + corner[k][0], corner[k][1], height[k] }, { 0, 0, up } });
    if (up > 0) i.insert(i.end(), { base, base + 1, base + 2, base, base + 2, base + 3 });
    else i.insert(i.end(), { base, base + 2, base + 1, base, base + 3, base + 2 });
}

// Triangles covered in the wrong order: something that faces the other way lies up to 0.25 in front of them.
size_t Covered(const std::vector<Vertex>& v, const std::vector<uint32_t>& i) {
    std::vector<PlateOrder::Face> f;
    for (size_t t = 0; t < i.size() / 3; ++t) {
        PlateOrder::Face a;
        PlateOrder::Vec s = { 0, 0, 0 };
        for (int k = 0; k < 3; ++k) {
            const Vertex& p = v[i[t * 3 + k]];
            a.p[k] = { p.position[0], p.position[1], p.position[2] };
            s = { s.x + p.normal[0], s.y + p.normal[1], s.z + p.normal[2] };
        }
        const PlateOrder::Vec c = PlateOrder::Cross(PlateOrder::Sub(a.p[1], a.p[0]), PlateOrder::Sub(a.p[2], a.p[0]));
        const float l = std::sqrt(PlateOrder::Dot(c, c)), d = (PlateOrder::Dot(c, s) < 0 ? -1.0f : 1.0f) / (l > 0 ? l : 1.0f);
        a.n = { c.x * d, c.y * d, c.z * d };
        if (l > 1e-3f) f.push_back(a);
    }
    size_t n = 0;
    for (size_t a = 0; a < f.size(); ++a) {
        bool covered = false;
        for (size_t b = 0; b < f.size() && !covered; ++b) {
            float low, high;
            covered = a != b && PlateOrder::Dot(f[a].n, f[b].n) < -0.98f && PlateOrder::CoverRange(f[a], f[b], low, high) && high > 0 && high <= 0.25f && low >= -0.25f;
        }
        n += covered;
    }
    return n;
}

void Pairs() {
    const float flat[4] = { 0, 0, 0, 0 }, above[4] = { 0.1f, 0.1f, 0.1f, 0.1f }, tilted[4] = { 0.1f, -0.1f, 0.1f, -0.1f }, far[4] = { 3, 3, 3, 3 },
                below[4] = { -0.5f, -0.5f, -0.5f, -0.5f };
    struct Case { const char* name; const float* front; const float* back; bool moves; } cases[] = {
        { "the back lies in front of the front", flat, above, true }, { "both in one plane", flat, flat, true }, { "the plates cross", flat, tilted, true },
        { "a gap of three units is a room, not a plate", flat, far, false }, { "a sheet with a real thickness", flat, below, false } };
    for (const Case& c : cases) {
        std::vector<Vertex> v;
        std::vector<uint32_t> i;
        Plate(v, i, c.front, 1);
        Plate(v, i, c.back, -1);
        const std::vector<Vertex> before = v;
        const size_t moved = PlateOrder::Separate(v, i);
        Check((moved > 0) == c.moves, c.name);
        if (!c.moves) continue;
        Check(Covered(v, i) == 0, c.name);
        for (int k = 0; k < 4; ++k) {
            Check(v[k].position[2] > v[k + 4].position[2], "the front is in front at every corner");
            Check(v[k].position[0] == before[k].position[0] && v[k].position[1] == before[k].position[1], "a plate moves straight out");
            Check(std::fabs(v[k].position[2] - before[k].position[2]) < 0.16f, "a plate moves by a hair only");
        }
        Check(PlateOrder::Separate(v, i) == 0, "a second time there is nothing left to do");
    }
}

void Others() {
    const float flat[4] = { 0, 0, 0, 0 }, above[4] = { 0.1f, 0.1f, 0.1f, 0.1f };
    std::vector<Vertex> v;
    std::vector<uint32_t> i;
    Plate(v, i, flat, 1);
    Plate(v, i, above, 1);
    Check(PlateOrder::Separate(v, i) == 0, "two layers that face the same way stay, such as paint on a wall");
    v.clear(); i.clear();
    Plate(v, i, flat, 1);
    Plate(v, i, above, -1, 20);
    Check(PlateOrder::Separate(v, i) == 0, "plates beside each other stay");
    v.clear(); i.clear();
    Plate(v, i, flat, 1);
    for (int k = 0; k < 4; ++k) v.push_back({ { v[k].position[0], v[k].position[1], 0.1f }, { 0, 0, -1 } });
    i.insert(i.end(), { 4, 6, 5, 9000, 7, 6, 4, 4, 4 });
    Check(PlateOrder::Separate(v, i) > 0, "a triangle with a bad index is passed over");
    v.assign(1, Vertex{});
    i = { 0, 0, 0, 0, 0, 0 };
    Check(PlateOrder::Separate(v, i) == 0, "triangles without area");
    i.clear(); v.clear();
    Check(PlateOrder::Separate(v, i) == 0, "nothing");
}

void Large() {  // Walls of a merged piece: 30000 triangles, no pairs. It must not take noticeable time.
    std::vector<Vertex> v;
    std::vector<uint32_t> i;
    for (int n = 0; n < 7500; ++n) {
        const float h = (float)(n % 25) * 8, top[4] = { h, h, h, h }, under[4] = { h - 4, h - 4, h - 4, h - 4 };
        Plate(v, i, top, 1, (float)(n / 25) * 21);
        Plate(v, i, under, -1, (float)(n / 25) * 21);
    }
    const auto start = std::chrono::steady_clock::now();
    Check(PlateOrder::Separate(v, i) == 0, "a large piece without pairs");
    std::printf("30000 triangles without pairs: %.1f ms\n", std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
}

void Real(const char* path) {
    std::FILE* f = std::fopen(path, "r");
    if (!f) { Check(false, "the model file opens"); return; }
    std::vector<Vertex> v;
    std::vector<uint32_t> i;
    Vertex p;
    while (std::fscanf(f, "%f %f %f %f %f %f", &p.position[0], &p.position[1], &p.position[2], &p.normal[0], &p.normal[1], &p.normal[2]) == 6) {
        i.push_back((uint32_t)v.size());
        v.push_back(p);
    }
    std::fclose(f);
    const size_t before = Covered(v, i), moved = PlateOrder::Separate(v, i), after = Covered(v, i);
    std::printf("%s: %zu triangles, covered %zu -> %zu, %zu vertices moved\n", path, i.size() / 3, before, after, moved);
}

}  // namespace

int main(int argc, char** argv) {
    Pairs();
    Others();
    Large();
    for (int k = 1; k < argc; ++k) Real(argv[k]);
    std::printf(g_failures ? "%d checks failed\n" : "plate_order: all checks passed\n", g_failures);
    return g_failures ? 1 : 0;
}
