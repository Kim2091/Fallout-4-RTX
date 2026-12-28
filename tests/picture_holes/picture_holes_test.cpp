// Whether a shape shows a hole of its picture (src/picture_holes.h).
#include "picture_holes.h"

#include <cstdio>

static int g_failed = 0;
static void Check(bool ok, const char* what) {
    if (ok) return;
    ++g_failed;
    std::printf("FAILED: %s\n", what);
}

int main() {
    using namespace PictureHoles;
    struct Corner { float texcoord[2]; };
    // Solid left half, clear right half.
    std::vector<uint8_t> left(64 * 32, 0), least(kFine * kFine);
    for (int y = 0; y < 32; ++y)
        for (int x = 0; x < 32; ++x) left[y * 64 + x] = 255;
    Least(left.data(), 64, 32, least.data());
    const uint32_t tri[] = { 0, 1, 2 }, wrong[] = { 0, 1, 7 };
    const Corner inside[] = { { { 0.1f, 0.1f } }, { { 0.4f, 0.1f } }, { { 0.1f, 3.9f } } }, across[] = { { { 0.1f, 0.1f } }, { { 0.6f, 0.1f } }, { { 0.1f, 0.9f } } };
    const Corner next[] = { { { -0.9f, 0.1f } }, { { -0.6f, 0.1f } }, { { -0.9f, 0.9f } } }, past[] = { { { 1.1f, 0.1f } }, { { 1.4f, 0.1f } }, { { 1.1f, 0.9f } } };
    Check(SolidThere(least.data(), inside, 3, tri, 3, true, true, 250), "a triangle on the solid half, over several repeats");
    Check(!SolidThere(least.data(), across, 3, tri, 3, true, true, 250), "one that reaches the hole");
    Check(SolidThere(least.data(), next, 3, tri, 3, true, true, 250), "in the repeat to the left");
    Check(SolidThere(least.data(), past, 3, tri, 3, true, true, 250), "in the repeat to the right");
    Check(!SolidThere(least.data(), past, 3, tri, 3, false, true, 250), "past the edge without repeats: the clear edge");
    Check(!SolidThere(least.data(), across, 3, tri, 0, true, true, 250), "nothing to draw says nothing");
    Check(!SolidThere(least.data(), inside, 3, wrong, 3, true, true, 250), "a corner that does not exist");
    const std::vector<uint8_t> all(8 * 8, 255);
    Least(all.data(), 8, 8, least.data());
    Check(SolidThere(least.data(), across, 3, tri, 3, false, false, 250), "a picture without holes, smaller than the cells");
    // Halving stops at the wanted side and keeps a hole of a few texels.
    std::vector<uint8_t> big(512 * 256, 255);
    for (int y = 100; y < 108; ++y)
        for (int x = 200; x < 208; ++x) big[y * 512 + x] = 0;
    uint32_t w = 512, h = 256;
    Shrink(big, w, h, kHoleSide);
    Check(w == 256 && h == 128 && big.size() == 256u * 128u, "halved once");
    Check(big[52 * 256 + 102] == 0 && big[0] == 255, "the hole is still there");
    std::printf(g_failed ? "%d checks failed\n" : "picture_holes: all checks passed\n", g_failed);
    return g_failed ? 1 : 0;
}
