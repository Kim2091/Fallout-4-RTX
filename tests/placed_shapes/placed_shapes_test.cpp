// Standalone test of src/placed_shapes.h: finding listed shapes in a baked mesh and their placement.
// Exit code 0 = all passed. Not part of the plugin.
//
//   placed_shapes_test [list file] [mesh file]
//
// With both files it splits that mesh and prints what it finds. Mesh file: the diffuse on the first line, then "x y z u v" per vertex.

#include "placed_shapes.h"

#include <cmath>
#include <cstdio>
#include <fstream>
#include <random>
#include <sstream>
#include <string>
#include <vector>

namespace {

int g_checks = 0, g_failures = 0;
void Check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) { ++g_failures; std::printf("FAIL: %s\n", what); }
}

struct V { float p[3]; float n[3]; float uv[2]; };

PlacedShapes::Vertices View(const std::vector<V>& v) { return { v[0].p, v[0].uv, sizeof(V), v.size() }; }

std::vector<V> Shape(uint32_t seed, size_t count) {
    std::mt19937 rng(seed);
    std::uniform_real_distribution<float> at(-60.0f, 60.0f), uv(0.0f, 1.0f);
    std::vector<V> v(count);
    for (V& x : v) x = { { at(rng), at(rng), at(rng) }, { 0, 0, 1 }, { uv(rng), uv(rng) } };
    return v;
}

std::string Row(const std::vector<V>& v, const char* name) {
    std::ostringstream s;
    char hash[64];
    std::snprintf(hash, sizeof(hash), "%016llx|%016llx", (unsigned long long)PlacedShapes::HashUvs(View(v), 0, PlacedShapes::kStart),
                  (unsigned long long)PlacedShapes::HashUvs(View(v), 0, v.size()));
    s << v.size() << '|' << hash << "|Textures\\Plants/Leaf_d.dds|meshes\\" << name << ".nif|" << name << "|0|";
    for (size_t i = 0; i < v.size(); i += 5) s << (i ? ";" : "") << i << ',' << v[i].p[0] << ',' << v[i].p[1] << ',' << v[i].p[2];
    return s.str() + "\r\n";
}

// Turned about z, then tilted about x, scaled and moved, and rounded as a 16-bit float is near 500.
void Bake(std::vector<V>& to, const std::vector<V>& shape, float yaw, float tilt, float scale, float x, float y, float z, float grid) {
    const float c = std::cos(yaw), s = std::sin(yaw), ct = std::cos(tilt), st = std::sin(tilt);
    for (V v : shape) {
        const float a = c * v.p[0] - s * v.p[1], b = s * v.p[0] + c * v.p[1], d = v.p[2];
        const float q[3] = { a, ct * b - st * d, st * b + ct * d }, m[3] = { x, y, z };
        for (int k = 0; k < 3; ++k) v.p[k] = std::round((q[k] * scale + m[k]) / grid) * grid;
        v.n[0] = 0; v.n[1] = -st; v.n[2] = ct;
        to.push_back(v);
    }
}

void Test() {
    const std::vector<V> bush = Shape(1, 90), fern = Shape(2, 40), stranger = Shape(3, 25);
    std::vector<V> twin = bush;  // the same picture layout on another form
    for (V& v : twin) v.p[2] *= 0.3f;
    std::istringstream list("# remark\n" + Row(twin, "twin") + Row(bush, "bush") + Row(fern, "fern") + "12|zz|a|b|c|d|0|0,1,2,3\nshort line\n");
    PlacedShapes::Table table;
    size_t bad = 0;
    Check(table.Read(list, bad) == 3 && bad == 2, "rows read and refused");

    std::vector<V> mesh;
    Bake(mesh, bush, 1.1f, 0.2f, 1.25f, 480, -510, 30, 0.25f);
    Bake(mesh, stranger, 0, 0, 1, 0, 0, 0, 0.25f);
    Bake(mesh, fern, -2.6f, -0.4f, 0.7f, -300, 20, -8, 0.25f);
    Bake(mesh, bush, 3.1f, 0.0f, 1.0f, 100, 100, 100, 0.25f);
    const auto parts = table.Split(View(mesh), "data/textures/plants/LEAF_D.dds");
    Check(parts.size() == 3, "three shapes found");
    if (parts.size() == 3) {
        Check(parts[0].name == "meshes\\bush.nif|bush|0", "the form decides between shapes with the same picture layout");
        Check(parts[0].firstVertex == 0 && parts[1].firstVertex == 115 && parts[2].firstVertex == 155, "places in the mesh");
        Check(parts[1].name == "meshes\\fern.nif|fern|0" && parts[1].vertexCount == 40, "behind an unknown shape");
        Check(std::fabs(parts[0].scale - 1.25f) < 0.01f && std::fabs(parts[1].scale - 0.7f) < 0.01f, "scale");
        double worst = 0, normal = 0;
        for (const auto& part : parts) {
            const std::vector<V>& from = part.vertexCount == 40 ? fern : bush;
            for (uint32_t i = 0; i < part.vertexCount; ++i) {
                V v = mesh[part.firstVertex + i];
                PlacedShapes::Unplace(part, v.p, v.n);
                for (int k = 0; k < 3; ++k) worst = std::max(worst, (double)std::fabs(v.p[k] - from[i].p[k]));
                normal = std::max(normal, (double)std::fabs(v.n[2] - 1.0f));
            }
        }
        Check(worst < 0.5, "vertices return to the shape's own space");
        Check(normal < 0.01, "normals too");
    }
    Check(table.Split(View(mesh), "textures/other_d.dds").empty(), "another picture");
    std::vector<V> bent = bush;
    for (V& v : bent) v.p[0] += v.p[1] * v.p[1] * 0.02f;
    Check(table.Split(View(bent), "textures/plants/leaf_d.dds").empty(), "a changed form is not taken");
    std::vector<V> cut(mesh.begin(), mesh.begin() + 60);
    Check(table.Split(View(cut), "textures/plants/leaf_d.dds").empty(), "half a shape is not taken");
    std::vector<V> flat = Shape(5, 30);
    for (V& v : flat) v.p[2] = 0;
    std::istringstream flatList(Row(flat, "flat"));
    PlacedShapes::Table flatTable;
    flatTable.Read(flatList, bad);
    std::vector<V> flatMesh;
    Bake(flatMesh, flat, 2.0f, 1.0f, 1.0f, 10, 20, 30, 0.01f);
    Check(flatTable.Split(View(flatMesh), "textures/plants/leaf_d.dds").size() == 1, "a flat shape");
}

int Show(const char* listFile, const char* meshFile) {
    std::ifstream list(listFile), in(meshFile);
    PlacedShapes::Table table;
    size_t bad = 0;
    std::printf("%zu rows, ", table.Read(list, bad));
    std::printf("%zu refused\n", bad);
    std::string diffuse;
    std::getline(in, diffuse);
    std::vector<V> mesh;
    for (V v{}; in >> v.p[0] >> v.p[1] >> v.p[2] >> v.uv[0] >> v.uv[1];) mesh.push_back(v);
    for (const auto& p : table.Split(View(mesh), diffuse.c_str())) {
        std::printf("%u +%u %s scale %.3f at %.1f %.1f %.1f\n", p.firstVertex, p.vertexCount, p.name.c_str(), p.scale, p.shift[0], p.shift[1], p.shift[2]);
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc == 3) return Show(argv[1], argv[2]);
    Test();
    std::printf("%d checks, %d failed\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
