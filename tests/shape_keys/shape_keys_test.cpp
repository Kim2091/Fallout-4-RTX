// Standalone test of src/shape_keys.h (the list's rows and lookups) and
// src/filler_triangles.h.
//
//   shape_keys_test [source folder]
//
// With the source folder it also reads the shipped list data/solid-shapes.
// Exit code 0 = all passed. Not part of the plugin.

#include "filler_triangles.h"
#include "shape_keys.h"

#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>

namespace {

int g_checks = 0;
int g_failures = 0;

void Check(bool ok, const std::string& what) {
    ++g_checks;
    if (!ok) {
        ++g_failures;
        std::printf("FAIL: %s\n", what.c_str());
    }
}

void TestFillers() {
    std::vector<uint32_t> a = { 0, 1, 2, 7, 7, 7, 2, 1, 3, 4, 4, 5, 4, 5, 4, 5, 4, 4 };
    Check(FillerTriangles::Drop(a) == 4, "four fillers removed");
    Check(a == std::vector<uint32_t>({ 0, 1, 2, 2, 1, 3 }), "the others keep their order and winding");
    std::vector<uint32_t> b = { 0, 0, 0 };
    Check(FillerTriangles::Drop(b) == 1 && b.empty(), "nothing but fillers");
    std::vector<uint32_t> c;
    Check(FillerTriangles::Drop(c) == 0 && c.empty(), "no triangles");
}

void TestTable() {
    std::istringstream in(
        "# comment\r\n"
        "\r\n"
        "a888546f599b5d13|Landscape/Trees/MapleAtlas02_d.dds|meshes\\landscape\\trees\\treemapleforest4.nif|TreeMapleForest4:1|0|0\r\n"
        "7365da9717ac0ca4|landscape\\trees\\mapleatlas02_d.dds|meshes\\landscape\\trees\\treemapleforest4.nif|TreeMapleForest4:1|0|1\n"
        "a888546f599b5d13|landscape\\trees\\mapleatlas02_d.dds|meshes\\other.nif|Other|0|0\n"
        "a888546f599b5d13|landscape\\trees\\other_d.dds|meshes\\other.nif|Other|2|0\n"
        "a888546f599b5d1|x.dds|meshes\\a.nif|A|0|0\n"
        "a888546f599b5d1g|x.dds|meshes\\a.nif|A|0|0\n"
        "a888546f599b5d13|x.dds|meshes\\a.obj|A|0|0\n"
        "a888546f599b5d13|x.dds|meshes\\a.nif|A||0\n"
        "a888546f599b5d13|x.dds|meshes\\a.nif|A|0|3\n"
        "a888546f599b5d13|x.dds|meshes\\a.nif|A|0\n");
    ShapeKeys::Table t;
    size_t rejected = 0;
    Check(t.empty(), "empty before reading");
    Check(t.Read(in, rejected) == 4, "four good rows");
    Check(rejected == 6, "six bad rows");
    Check(t.size() == 3, "a repeated fingerprint and diffuse counts once");

    const std::string* whole = t.Find(0xa888546f599b5d13ULL, "Data\\Textures\\Landscape\\Trees\\MapleAtlas02_d.dds");
    Check(whole && *whole == "meshes\\landscape\\trees\\treemapleforest4.nif|TreeMapleForest4:1|0", "first row wins, any path form");
    const std::string* later = t.Find(0x7365da9717ac0ca4ULL, "landscape/trees/mapleatlas02_d.dds");
    Check(later && *later == "meshes\\landscape\\trees\\treemapleforest4.nif|TreeMapleForest4:1|0|band1", "a later distance level has its own name");
    const std::string* other = t.Find(0xa888546f599b5d13ULL, "landscape\\trees\\other_d.dds");
    Check(other && *other == "meshes\\other.nif|Other|2", "the diffuse tells equal shapes apart");
    Check(t.Find(0xa888546f599b5d13ULL, "landscape\\trees\\none_d.dds") == nullptr, "another diffuse is not listed");
    Check(t.Find(1, "landscape\\trees\\mapleatlas02_d.dds") == nullptr, "another fingerprint is not listed");
    Check(t.Find(0xa888546f599b5d13ULL, nullptr) == nullptr, "no diffuse name");
    Check(t.Lists("Textures\\Landscape\\Trees\\MapleAtlas02_d.DDS") && !t.Lists("landscape\\trees\\none_d.dds") && !t.Lists(nullptr), "textures that are listed at all");
}

void TestShippedList(const std::string& source) {
    std::ifstream in(source + "/data/solid-shapes/fallout4.txt");
    ShapeKeys::Table t;
    size_t rejected = 0;
    const size_t rows = in ? t.Read(in, rejected) : 0;
    Check(rows > 1000, "the shipped list of solid shapes is there");
    Check(rejected == 0, "every row of the shipped list is good");
    Check(t.size() == rows, "no shape is listed twice");
}

}  // namespace

int main(int argc, char** argv) {
    TestFillers();
    TestTable();
    if (argc > 1) TestShippedList(argv[1]);
    std::printf("shape_keys_test: %d checks, %d failed\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
