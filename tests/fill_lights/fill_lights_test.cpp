// Standalone test of src/fill_lights.h and the generated table: the class
// rule, the fade cap, the cover test in each mode and the table's invariants.
// Built by build_test.bat; not part of the plugin.

#include "fill_lights.h"

#include <cstdio>
#include <iterator>

namespace FillLights {
namespace {
#include "fill_lights_data.inc"
}  // namespace
}  // namespace FillLights

namespace {

using namespace FillLights;

int g_failures = 0;

void Check(const char* what, bool ok) {
    if (ok) return;
    std::printf("FAIL %s\n", what);
    ++g_failures;
}

void TestClassify() {
    const Kind fill = Kind::Fill, anchor = Kind::Anchor;
    Check("plain light", Classify(nullptr, 0x1, "", 0.2f, 2.0f) == Class::None);
    Check("non-specular", Classify(nullptr, 0x8001, "", 0.2f, 2.0f) == Class::Fill);
    Check("ambient only", Classify(nullptr, 0x100000, "", 0.2f, 2.0f) == Class::AmbientOnly);
    Check("bounce gobo", Classify(nullptr, 0, "Textures\\GOBO\\BounceLightGobo03_d.dds", 0.2f, 2.0f) ==
                             Class::Fill);
    Check("window gobo", Classify(nullptr, 0x4000, "Textures\\GOBO\\BldPlugGoboA_d.dds", 0.2f, 2.0f) ==
                             Class::None);
    Check("table fill", Classify(&fill, 0, "", 0.2f, 2.0f) == Class::Fill);
    Check("table anchor", Classify(&anchor, 0x8000, "", 0.2f, 2.0f) == Class::Anchor);
    Check("at the fade cap", Classify(nullptr, 0x8000, "", 2.0f, 2.0f) == Class::Fill);
    Check("above the fade cap", Classify(nullptr, 0x8000, "", 2.5f, 2.0f) == Class::None);
    Check("no gobo", !IsBounceGobo(nullptr) && !IsBounceGobo(""));
}

Light At(float x, float y, float z, float radius, Class c) {
    return { { x, y, z }, radius, c };
}

void TestCover() {
    std::vector<uint8_t> drop;
    std::vector<Light> lights = {
        At(0, 0, 0, 200, Class::None),          // a real light
        At(200, 0, 0, 100, Class::Fill),        // within 256: covered
        At(300, 0, 0, 100, Class::Fill),        // 300 > 256, radii 100 and 200: alone
        At(0, 600, 0, 700, Class::Fill),        // within its own radius: covered
        At(0, 0, 5000, 64, Class::AmbientOnly),  // ambient only: always left out
        At(-1000, -10, 0, 2000, Class::Fill),   // 1000 < 1024 cap: covered across grid cells
        At(0, 0, -1100, 4000, Class::Fill),     // 1100 > 1024 cap: alone
        At(5000, 0, 0, 100, Class::Anchor),     // an anchor stays
        At(5100, 0, 0, 100, Class::Fill),       // and covers
    };
    Counts c = Decide(lights, kModeKeepAll, 256.0f, &drop);
    Check("keep all drops nothing", c.dropped == 0 && c.fills == 7 && c.ambient == 1 && c.anchors == 1);

    c = Decide(lights, kModeCovered, 256.0f, &drop);
    const uint8_t want[] = { 0, 1, 0, 1, 1, 1, 0, 0, 1 };
    for (size_t i = 0; i < std::size(want); ++i) {
        char what[64];
        std::snprintf(what, sizeof(what), "covered mode, light %zu", i);
        Check(what, drop[i] == want[i]);
    }
    Check("covered counts", c.dropped == 5 && c.alone == 2);

    c = Decide(lights, kModeCovered, 400.0f, &drop);
    Check("a wider cover distance", drop[2] == 1);

    c = Decide(lights, kModeAll, 256.0f, &drop);
    Check("all fills dropped", c.dropped == 7 && drop[0] == 0 && drop[7] == 0);

    std::vector<Light> negative = { At(-10, -10, -10, 50, Class::None), At(10, 10, 10, 50, Class::Fill) };
    Decide(negative, kModeCovered, 256.0f, &drop);
    Check("across the origin", drop[1] == 1);
}

void TestTable() {
    bool sorted = true;
    for (size_t i = 1; i < std::size(kRows); ++i) {
        if (!(kRows[i - 1].light < kRows[i].light)) sorted = false;
    }
    Check("rows sorted and unique", sorted);
    bool plugins = true;
    for (const Row& r : kRows) {
        if (r.light.plugin >= std::size(kPlugins)) plugins = false;
    }
    Check("plugin indices", plugins);
}

}  // namespace

int main() {
    TestClassify();
    TestCover();
    TestTable();
    std::printf("%d failure(s); %u table rows\n", g_failures, static_cast<unsigned>(std::size(kRows)));
    return g_failures ? 1 : 0;
}
