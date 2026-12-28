// Standalone test of src/texture_alpha_scale.h ([Glass] DirtStrength): RGBA8 alpha scaling and BC3 alpha blocks
// in both palette modes, with and without clamping, against min(255, alpha * scale) of the decoded source.
//
//   texture_alpha_scale_test
//
// Exit code 0 = all passed. Not part of the plugin.

#include "texture_alpha_scale.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>

using namespace TextureAlphaScale;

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

void MakeBlock(uint8_t* blk, uint8_t a0, uint8_t a1, uint64_t bits)
{
    std::memset(blk, 0, 16);
    blk[0] = a0;
    blk[1] = a1;
    for (int i = 0; i < 6; ++i) blk[2 + i] = (uint8_t)(bits >> (8 * i));
    for (int i = 8; i < 16; ++i) blk[i] = (uint8_t)(0x5A + i);  // colour half, must survive
}

// Largest |decoded scaled block - min(255, source * scale)| over the 16 texels.
int BlockError(const uint8_t* src, const uint8_t* dst, uint32_t q)
{
    uint8_t a[16], b[16];
    Bc3AlphaDecode(src, a);
    Bc3AlphaDecode(dst, b);
    int worst = 0;
    for (int t = 0; t < 16; ++t) {
        const int want = ScaleByte(a[t], q);
        const int d = std::abs(want - (int)b[t]);
        if (d > worst) worst = d;
    }
    return worst;
}

void TestScaleQ()
{
    Check(ScaleQ(1.0f) == kAlphaScaleOne, "ScaleQ(1) is one");
    Check(ScaleQ(2.0f) == 512, "ScaleQ(2)");
    Check(ScaleQ(-1.0f) == 0, "ScaleQ(<0) is 0");
    Check(ScaleQ(100.0f) == 8 * kAlphaScaleOne, "ScaleQ clamps at 8");
    Check(ScaleByte(100, 512) == 200, "100 * 2");
    Check(ScaleByte(200, 512) == 255, "200 * 2 clamps");
    Check(ScaleByte(77, 0) == 0, "strength 0");
}

void TestRgba8()
{
    uint8_t px[8] = { 10, 20, 30, 40, 50, 60, 70, 200 };
    ScaleRgba8(px, sizeof(px), 512);
    Check(px[0] == 10 && px[1] == 20 && px[2] == 30, "RGBA8 colour kept");
    Check(px[3] == 80, "RGBA8 alpha doubled");
    Check(px[7] == 255, "RGBA8 alpha clamped");
}

void TestBc3Fixed()
{
    uint8_t src[16], blk[16];
    // 8-value mode, no clamp at x2: endpoints only, indices and colour kept.
    MakeBlock(src, 100, 20, 0x123456789ABCull);
    std::memcpy(blk, src, 16);
    ScaleBc3Block(blk, 512);
    Check(blk[0] == 200 && blk[1] == 40, "8-value endpoints doubled");
    Check(std::memcmp(blk + 2, src + 2, 14) == 0, "8-value indices and colour kept");
    Check(BlockError(src, blk, 512) <= 1, "8-value x2 decodes to doubled alpha");

    // 8-value mode that clamps at x2: re-encoded.
    MakeBlock(src, 200, 10, 0xFEDCBA987654ull);
    std::memcpy(blk, src, 16);
    ScaleBc3Block(blk, 512);
    Check(std::memcmp(blk + 8, src + 8, 8) == 0, "re-encode keeps colour");
    Check(BlockError(src, blk, 512) <= 24, "8-value clamped x2 within block error");

    // 6-value mode, x2, no clamp: endpoints only (0 and 255 stay right).
    MakeBlock(src, 30, 90, 0xFAC688FAC688ull);
    std::memcpy(blk, src, 16);
    ScaleBc3Block(blk, 512);
    Check(blk[0] == 60 && blk[1] == 180, "6-value endpoints doubled");
    Check(BlockError(src, blk, 512) <= 1, "6-value x2 decodes to doubled alpha");

    // 6-value mode at x0.5: 255 must become 128, so re-encoded.
    std::memcpy(blk, src, 16);
    ScaleBc3Block(blk, 128);
    Check(BlockError(src, blk, 128) <= 12, "6-value x0.5 within block error");

    // Strength 0: fully clear.
    std::memcpy(blk, src, 16);
    ScaleBc3Block(blk, 0);
    Check(BlockError(src, blk, 0) == 0, "x0 is all zero");

    // Strength 1: untouched.
    std::memcpy(blk, src, 16);
    ScaleBc3Block(blk, kAlphaScaleOne);
    Check(std::memcmp(blk, src, 16) == 0, "x1 leaves the block alone");
}

void TestBc3Random()
{
    std::mt19937 rng(12345);
    const uint32_t qs[] = { 0, 64, 128, 300, 512, 768, 1024, 2048 };
    int worst = 0;
    for (int n = 0; n < 20000; ++n) {
        uint8_t src[16], blk[16];
        const uint64_t bits = ((uint64_t)rng() << 32 | rng()) & 0xFFFFFFFFFFFFull;
        MakeBlock(src, (uint8_t)(rng() & 255), (uint8_t)(rng() & 255), bits);
        for (uint32_t q : qs) {
            std::memcpy(blk, src, 16);
            ScaleBc3Block(blk, q);
            const int e = BlockError(src, blk, q);
            if (e > worst) worst = e;
            if (std::memcmp(blk + 8, src + 8, 8) != 0) Check(false, "random: colour half changed");
        }
    }
    // A re-encoded block spends its levels over the block's own range: 8-value
    // mode is at most half a step of 255/7 off; the encoder keeps whichever
    // mode has the smaller total error, which can cost a texel a little more.
    std::printf("random BC3 blocks: worst alpha error %d/255\n", worst);
    Check(worst <= 26, "random BC3 blocks within about half a palette step");
}

// Palette-alpha ramp ([Effects] PaletteAlpha): packing, table, RGBA8, BC3.
void TestRamp()
{
    Check(PackRamp(0.0f, 1.0f) == 0, "identity ramp packs to 0");
    Check(PackRamp(0.5f, 0.5f) == 0, "empty ramp packs to 0");
    Check(PackRamp(0.6f, 0.2f) == 0, "reversed ramp packs to 0");
    const uint32_t r = PackRamp(0.34f, 1.59f);
    float lo = 0, hi = 0;
    Check(r != 0 && UnpackRamp(r, lo, hi), "ramp unpacks");
    Check(std::fabs(lo - 0.34f) < 0.001f && std::fabs(hi - 1.59f) < 0.001f, "ramp ends kept");
    const uint32_t neg = PackRamp(-0.25f, 0.5f);
    Check(UnpackRamp(neg, lo, hi) && std::fabs(lo + 0.25f) < 0.001f, "negative low end kept");

    uint8_t table[256];
    Check(!RampTable(0, table) && table[0] == 0 && table[128] == 128 && table[255] == 255,
          "no ramp is the identity table");
    Check(RampTable(PackRamp(0.25f, 0.75f), table), "ramp table built");
    Check(table[0] == 0 && table[63] == 0 && table[255] == 255 && table[192] == 255, "ramp clamps both ends");
    Check(std::abs((int)table[128] - 128) <= 2, "ramp middle stays in the middle");

    uint8_t px[8] = { 10, 20, 30, 128, 40, 50, 60, 200 };
    RampRgba8(px, sizeof(px), table);
    Check(px[0] == 10 && px[1] == 20 && px[2] == 30 && px[4] == 40, "RGBA8 ramp leaves colour alone");
    Check(px[3] == table[128] && px[7] == table[200], "RGBA8 ramp maps alpha");

    std::mt19937 rng(777);
    int worst = 0;
    for (int n = 0; n < 5000; ++n) {
        uint8_t blk[16], before[16];
        const uint64_t bits = ((uint64_t)rng() << 32 | rng()) & 0xFFFFFFFFFFFFull;
        MakeBlock(blk, (uint8_t)(rng() & 255), (uint8_t)(rng() & 255), bits);
        std::memcpy(before, blk, 16);
        uint8_t va[16], vb[16];
        Bc3AlphaDecode(before, va);
        RampBc3Blocks(blk, 16, table);
        Bc3AlphaDecode(blk, vb);
        for (int t = 0; t < 16; ++t) {
            const int e = std::abs((int)vb[t] - (int)table[va[t]]);
            if (e > worst) worst = e;
        }
        if (std::memcmp(blk + 8, before + 8, 8) != 0) Check(false, "ramp: colour half changed");
    }
    std::printf("ramped BC3 blocks: worst alpha error %d/255\n", worst);
    Check(worst <= 26, "ramped BC3 blocks within about half a palette step");
}

// [Glass] DirtStrength per shape: panes keep 2 x strength; other dirty glass follows the game's opacity, halved
// for the lit layer the runtime crosses twice.
void TestDirtAlphaScale()
{
    Check(DirtAlphaScale(1.0f, true, 0.25f, true) == 2.0f, "pane at strength 1: 2 (as before at the old default)");
    Check(DirtAlphaScale(3.0f, true, 0.25f, false) == 6.0f, "pane: 2 x strength, shape opacity ignored");
    Check(DirtAlphaScale(1.0f, false, 0.25f, false) == 0.25f, "tint only: the game's factor");
    Check(DirtAlphaScale(1.0f, false, 0.25f, true) == 0.125f, "lit layer: half per crossing");
    Check(DirtAlphaScale(2.0f, false, 2.0f, true) == 1.0f, "shape opacity clamps to 1");
    Check(DirtAlphaScale(0.0f, false, 0.25f, true) == 0.0f && DirtAlphaScale(NAN, true, 1.0f, true) == 0.0f,
          "strength 0 or NaN: no dirt");
    Check(DirtAlphaScale(1.0f, false, 0.0f, true) == 0.0f && DirtAlphaScale(1.0f, false, NAN, true) == 0.0f,
          "no shape opacity: no dirt");
    // Porta-Diner dome: texture alpha 0.404, game opacity 0.10. Two crossings at half must darken like one blend.
    const float tex = 0.404f, game = 0.10f;
    const float a = tex * DirtAlphaScale(1.0f, false, game / tex, true);
    const float twoPass = (1.0f - a) * (1.0f - a);
    Check(std::fabs(a - 0.05f) < 1e-4f, "dome dirt opacity per crossing ~0.05");
    Check(std::fabs(twoPass - (1.0f - game)) < 0.003f, "dome: two crossings pass ~ the game's 1 - 0.10");
    // The quantised scale stays in the cache key and is exact enough.
    const uint32_t q = ScaleQ(DirtAlphaScale(1.0f, false, game / tex, true));
    Check(q == 32u, "dome scale quantises to 32/256");
}

}  // namespace

int main()
{
    TestDirtAlphaScale();
    TestScaleQ();
    TestRgba8();
    TestBc3Fixed();
    TestBc3Random();
    TestRamp();
    std::printf("%d checks, %d failed\n", g_checks, g_failures);
    return g_failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
