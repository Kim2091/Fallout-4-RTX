// Standalone test of src/particle_route.h ([Effects] RasterSmoke): which
// particle systems go to the runtime's raster particle pass and which stay
// path traced, and the live-quad copy. Also [Effects] SmokeInReflections:
// which raster systems get a traced copy for secondary rays, and the in-place
// live-quad compaction that copy sends.
//
//   particle_route_test
//
// Exit code 0 = all passed. Not part of the plugin.

#include "particle_route.h"

#include <cstdio>
#include <limits>
#include <string>
#include <vector>

using namespace ParticleRoute;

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

System Smoke() {
    System s;
    s.alphaBlend = true;
    s.srcBlend = kSrcAlpha;
    s.dstBlend = kOneMinusSrcAlpha;
    s.emissiveIntensity = 0.0f;
    s.textureHash = 0x1234;
    return s;
}

void TestClassify() {
    Check(Classify(Smoke()) == Reason::Raster, "alpha-blended unlit smoke goes raster");

    System s = Smoke();
    s.alphaBlend = false;
    Check(Classify(s) == Reason::NotBlended, "alpha-tested cards stay traced");

    s = Smoke();
    s.srcBlend = kSrcAlpha;
    s.dstBlend = 1;  // ONE: additive
    Check(Classify(s) == Reason::NotAlphaBlend, "additive systems stay traced");

    s = Smoke();
    s.srcBlend = 2;  // lit additive (SRC_COLOR / ONE_MINUS_SRC_COLOR)
    s.dstBlend = 3;
    Check(Classify(s) == Reason::NotAlphaBlend, "lit additive systems stay traced");

    s = Smoke();
    s.emissiveIntensity = 0.5f;
    Check(Classify(s) == Reason::Emissive, "glowing systems stay traced");

    s = Smoke();
    s.emissiveIntensity = std::numeric_limits<float>::quiet_NaN();
    Check(Classify(s) == Reason::Emissive, "a NaN emission counts as glowing");

    s = Smoke();
    s.viewModel = true;
    Check(Classify(s) == Reason::ViewModel, "first-person effects stay traced");

    s = Smoke();
    s.textureHash = 0;
    Check(Classify(s) == Reason::NoTexture, "untextured systems stay traced");

    for (int r = 0; r < (int)Reason::Count; ++r) {
        Check(std::string(ReasonName((Reason)r)) != "?", "every reason has a name");
    }
}

void TestRasterTexture() {
    AlbedoSource a;
    a.diffuseHash = 0x1111222233334444ull;
    Check(RasterTexture(a) == a.diffuseHash, "a plain upload is sampled as uploaded");

    a.mapped = true;
    Check(RasterTexture(a) == a.diffuseHash, "a made albedo without a palette is made under the diffuse hash");

    a.palette = true;
    Check(RasterTexture(a) == (a.diffuseHash ^ kEffectPaletteMadeSalt),
          "an effect palette albedo is made under its own hash");

    a.bandsHash = 0x5555666677778888ull;
    Check(RasterTexture(a) == a.bandsHash, "palette row bands are made under the bands hash");

    a.mapped = false;
    Check(RasterTexture(a) == a.diffuseHash, "an unmapped texture ignores palette and bands");
}

void TestUseRaster() {
    Check(UseRaster(Reason::Raster, true, true, true), "raster with setting, export and texture");
    Check(!UseRaster(Reason::Raster, false, true, true), "setting off keeps it traced");
    Check(!UseRaster(Reason::Raster, true, false, true), "an older runtime keeps it traced");
    Check(!UseRaster(Reason::Raster, true, true, false), "a mapped or missing texture keeps it traced");
    Check(!UseRaster(Reason::Emissive, true, true, true), "a traced class never goes raster");
}

struct V {
    float position[3];
    float normal[3];
    float texcoord[2];
    uint32_t color;
};

struct P {
    float position[3];
    float texcoord[2];
    uint32_t color;
};

void TestCopyLiveQuads() {
    std::vector<V> in(12);
    for (size_t i = 0; i < in.size(); ++i) {
        in[i].position[0] = (float)i;
        in[i].position[1] = (float)i * 2.0f;
        in[i].position[2] = (float)i * 3.0f;
        in[i].texcoord[0] = 0.25f;
        in[i].texcoord[1] = 0.75f;
        in[i].color = 0xFF808080u;
    }
    // Quad 1 is dead padding: every corner's alpha is 0.
    for (int k = 4; k < 8; ++k) in[k].color = 0x00808080u;
    // Quad 2 has one visible corner: it stays.
    for (int k = 8; k < 12; ++k) in[k].color = 0x00FFFFFFu;
    in[10].color = 0x01FFFFFFu;

    std::vector<P> out(12);
    const size_t n = CopyLiveQuads(in.data(), 3, out.data());
    Check(n == 2, "the dead quad is dropped");
    Check(out[0].position[0] == 0.0f && out[3].position[2] == 9.0f, "the first quad is copied in order");
    Check(out[4].position[0] == 8.0f && out[6].color == 0x01FFFFFFu, "the partly visible quad follows");
    Check(out[1].texcoord[0] == 0.25f && out[1].texcoord[1] == 0.75f, "texture coordinates are copied");
    Check(CopyLiveQuads(in.data(), 0, out.data()) == 0, "no quads copies nothing");
}

void TestUseSecondaryCopy() {
    Check(UseSecondaryCopy(true, true, true, false), "a raster system gets a traced copy with the setting and runtime");
    Check(!UseSecondaryCopy(false, true, true, false), "a traced system needs no copy");
    Check(!UseSecondaryCopy(true, false, true, false), "setting off: no copy");
    Check(!UseSecondaryCopy(true, true, false, false), "a runtime without the struct would show the copy on screen: no copy");
    Check(!UseSecondaryCopy(true, true, true, true), "the player's own effects get no copy");
    Check(kSecondaryBillboardMaxQuads * 4 == 65536, "billboards need every index to fit 16 bits");
    Check(kSecondaryPsrMaxSteps >= 16 && kSecondaryPsrMaxSteps <= 32 && kDefaultPsrMaxSteps == 128,
          "the PSR step cap while copies are sent, and the runtime default to restore");
}

struct H {  // remixapi_HardcodedVertex-like: the compaction keeps every field
    float position[3];
    float normal[3];
    float texcoord[2];
    uint32_t color;
};

void TestCompactLiveQuads() {
    std::vector<H> v(16);
    for (size_t i = 0; i < v.size(); ++i) {
        v[i] = {};
        v[i].position[0] = (float)i;
        v[i].normal[2] = (float)i + 0.5f;
        v[i].color = 0xFF000000u | (uint32_t)i;
    }
    // Quads 0 and 2 are dead padding (all corners alpha 0); quad 3 has one visible corner.
    for (int k = 0; k < 4; ++k) v[k].color &= 0x00FFFFFFu;
    for (int k = 8; k < 12; ++k) v[k].color &= 0x00FFFFFFu;
    for (int k = 12; k < 16; ++k) v[k].color &= 0x00FFFFFFu;
    v[13].color |= 0x01000000u;
    const size_t n = CompactLiveQuads(v.data(), 4);
    Check(n == 2, "two live quads are kept");
    Check(v[0].position[0] == 4.0f && v[3].position[0] == 7.0f, "the first live quad moves to the front, in order");
    Check(v[0].normal[2] == 4.5f, "whole vertices move, normals included");
    Check(v[4].position[0] == 12.0f && v[5].color == (0x01000000u | 13u), "the partly visible quad follows");
    std::vector<H> live(4);
    for (auto& h : live) { h = {}; h.color = 0xFF000000u; h.position[0] = 1.0f; }
    Check(CompactLiveQuads(live.data(), 1) == 1 && live[0].position[0] == 1.0f, "an all-live system is unchanged");
    Check(CompactLiveQuads(live.data(), 0) == 0, "no quads keeps nothing");
}

}  // namespace

int main() {
    TestClassify();
    TestRasterTexture();
    TestUseRaster();
    TestCopyLiveQuads();
    TestUseSecondaryCopy();
    TestCompactLiveQuads();
    std::printf("particle_route_test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
