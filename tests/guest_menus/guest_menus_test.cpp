// Standalone test of src/guest_menus.h: who counts as another mod's menu, and how its alpha is written.
// Built by build_test.bat, or: g++ -std=c++17 -Wall -Wextra -Isrc tests/guest_menus/guest_menus_test.cpp
// Not part of the plugin.

#include "guest_menus.h"

#include <cmath>
#include <cstdio>

namespace {

using namespace GuestMenus;
using Kind = Callers::Kind;

int g_failures = 0;

void Check(const char* what, bool ok) {
    if (ok) return;
    std::printf("FAIL %s\n", what);
    ++g_failures;
}

void TestCallers() {
    Callers c;
    Check("nobody yet", !c.Find(0x1000));
    Callers::Entry* menu = c.Add(0x10000, 0x20000, Kind::Guest);
    Callers::Entry* own = c.Add(0x20000, 0x30000, Kind::Game);
    Check("first byte", c.Find(0x10000) == menu);
    Check("last byte", c.Find(0x1FFFF) == menu);
    Check("the neighbour", c.Find(0x20000) == own);
    Check("past the end", !c.Find(0x30000));
    Check("an empty range is refused", !c.Add(0x40000, 0x40000, Kind::Guest));

    Callers::NoteDuringMovie(*own);
    Check("ours stays ours", own->kind == Kind::Game);
    Callers::NoteDuringMovie(*menu);
    Check("who draws inside a movie passes on the game's draws", menu->kind == Kind::Relay);
    Callers::NoteDuringMovie(*menu);
    Check("and stays that", menu->kind == Kind::Relay);

    size_t n = 2;
    while (c.Add(0x100000 + n * 0x1000, 0x100000 + n * 0x1000 + 0x1000, Kind::Guest)) ++n;
    Check("the table has an end", n == Callers::kMax);
}

float Factor(uint32_t f, float alpha) {
    return f == kZero ? 0.0f : f == kOne ? 1.0f : f == kSrcAlpha ? alpha : 1.0f - alpha;
}

// Draws two colours over a scene directly, and into an empty picture that is laid over the scene afterwards.
void TestPicture(const char* name, uint32_t destColor, uint32_t srcAlpha, uint32_t destAlpha, bool expectChange) {
    uint32_t s = srcAlpha, d = destAlpha;
    Check(name, AlphaFor(destColor, srcAlpha, destAlpha, s, d) == expectChange);
    const float colour[2] = { 0.8f, 0.3f }, alpha[2] = { 0.9f, 0.4f };
    const float scene = 0.5f;
    float direct = scene, picture = 0.0f, pictureAlpha = 0.0f;
    for (int i = 0; i < 2; ++i) {
        direct = colour[i] * alpha[i] + Factor(destColor, alpha[i]) * direct;
        picture = colour[i] * alpha[i] + Factor(destColor, alpha[i]) * picture;
        pictureAlpha = alpha[i] * Factor(s, alpha[i]) + pictureAlpha * Factor(d, alpha[i]);
    }
    const float shown = picture + (1.0f - pictureAlpha) * scene;
    if (std::fabs(shown - direct) > 1e-5f) {
        std::printf("FAIL %s: shows %.4f instead of %.4f\n", name, shown, direct);
        ++g_failures;
    }
}

void TestAlpha() {
    TestPicture("right already", kInvSrcAlpha, kOne, kInvSrcAlpha, false);
    TestPicture("older menu library", kInvSrcAlpha, kInvSrcAlpha, kZero, true);
    TestPicture("same factors for colour and alpha", kInvSrcAlpha, kSrcAlpha, kInvSrcAlpha, true);
    TestPicture("light on top", kOne, kOne, kOne, true);
    TestPicture("light on top, right already", kOne, kZero, kOne, false);
    uint32_t s = 7, d = 7;
    Check("others stay as they are", !AlphaFor(kZero, kOne, kZero, s, d) && s == 7 && d == 7);
}

}  // namespace

int main() {
    TestCallers();
    TestAlpha();
    if (g_failures) {
        std::printf("%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("guest menus: all tests pass\n");
    return 0;
}
