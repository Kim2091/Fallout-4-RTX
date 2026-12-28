// The look layer in the plant mod's mod.usda ([Foliage] PlantLook, src/plant_look_rules.h).
#include "plant_look_rules.h"

#include <cstdio>
#include <string>

static int s_failed = 0;

static void Check(bool ok, const char* what) {
    if (!ok) { std::printf("FAILED: %s\n", what); ++s_failed; }
}

int main() {
    using namespace PlantLookRules;
    const std::string head = "#usda 1.0\n(\n    subLayers = [\n        @./";
    const std::string tail = "@\n    ]\n    upAxis = \"Z\"\n)\n";
    size_t at = 0;

    for (uint32_t from = 0; from < kLookCount; ++from) {
        const std::string text = head + LayerFile(from) + tail;
        Check(FindLook(text, at) == from && at == head.size(), "the look is found");
        for (uint32_t to = 0; to < kLookCount; ++to) {
            const std::string out = WithLook(text, to);
            if (from == to) Check(out.empty(), "the same look writes nothing");
            else Check(out == head + LayerFile(to) + tail, "only the name of the layer changes");
        }
        Check(WithLook(text, kLookCount).empty(), "an unknown look writes nothing");
    }

    // Files of other people stay as they are.
    Check(WithLook("", 1).empty(), "an empty file");
    Check(WithLook(head + "mine.usda" + tail, 1).empty(), "a layer that is no look");
    Check(WithLook(head + "dead.usda@,\n        @./summer.usda" + tail, 1).empty(), "two looks");
    Check(WithLook(head + "dead.usda@,\n        @./dead.usda" + tail, 1).empty(), "the same look twice");
    Check(WithLook(head + "looks/dead.usda" + tail, 1).empty(), "a look in another folder");
    Check(WithLook(head + "undead.usda" + tail, 1).empty(), "a name that ends like a look");
    Check(WithLook(head + "mine.usda@,\n        @./dead.usda" + tail, 1) == head + "mine.usda@,\n        @./autumn.usda" + tail,
          "another layer beside the look stays");

    std::printf("plant_look_test: %s\n", s_failed ? "FAILED" : "all passed");
    return s_failed ? 1 : 0;
}
