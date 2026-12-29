// Standalone test of src/decal_solid.h ([Materials] DecalSolidSurfaces): which decal-flagged shapes the game draws
// fully opaque, with the alpha states logged in Diamond City (FO4RemixPlugin log of 2026-12-16).
//
//   decal_solid_test
//
// Exit code 0 = all passed. Not part of the plugin.

#include "decal_solid.h"

#include <cstdio>
#include <string>

using namespace DecalSolid;

namespace {

int g_checks = 0;
int g_failures = 0;

void Check(bool ok, const std::string& what)
{
    ++g_checks;
    if (!ok) {
        ++g_failures;
        std::printf("FAIL: %s\n", what.c_str());
    }
}

constexpr uint32_t kVkNever = 0, kVkLess = 1, kVkEqual = 2;

}  // namespace

int main()
{
    // Diamond City market ground: CommonwealthDefault01_d.DDS, Decal + Dynamic_Decal, alpha test at 0 (function
    // Always: ExtractAlphaState keeps Always when the threshold is 0), no blend. Solid in the raster image.
    Check(DrawsSolid(false, true, kVkAlways, 0), "ground mesh, Always test at 0");
    // The same with a Greater / GreaterOrEqual test at 0: clip(alpha - 0) discards nothing.
    Check(DrawsSolid(false, true, kVkGreater, 0), "Greater test at 0");
    Check(DrawsSolid(false, true, kVkGreaterOrEqual, 0), "GreaterOrEqual test at 0");
    // No alpha state at all: opaque.
    Check(DrawsSolid(false, false, kVkAlways, 128), "no test, no blend");

    // Real cutout decals keep the decal path: diamondconcretedamage01_d (test at 121), posters (128),
    // DiamondRubbleTrash02_d (10), DriedGrass01_D (110).
    Check(!DrawsSolid(false, true, kVkGreater, 121), "concrete damage decal, test at 121");
    Check(!DrawsSolid(false, true, kVkGreater, 128), "poster, test at 128");
    Check(!DrawsSolid(false, true, kVkGreater, 10), "rubble trash, test at 10");
    Check(!DrawsSolid(false, true, kVkGreaterOrEqual, 1), "GreaterOrEqual test at 1");
    // Blended decals keep the decal path: commonwealthdefault01alpha_d (blend, no test), PuddleDecal01_d.
    Check(!DrawsSolid(true, false, kVkAlways, 128), "blended ground edge / puddle decal");
    Check(!DrawsSolid(true, true, kVkAlways, 0), "blended with a test at 0");
    // Tests that can cut at threshold 0 are not solid.
    Check(!DrawsSolid(false, true, kVkLess, 0), "Less test at 0");
    Check(!DrawsSolid(false, true, kVkEqual, 0), "Equal test at 0");
    Check(!DrawsSolid(false, true, kVkNever, 0), "Never test");

    std::printf("decal_solid: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
