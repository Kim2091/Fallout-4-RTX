// Standalone test of src/loading_fade_math.h ([Effects] LoadingFade): combining two fades into the
// fo4_imagespace effect's one fade, and the plugin's own fade around a loading screen.
//
//   loading_fade_test
//
// Exit code 0 = all passed. Not part of the plugin.

#include "loading_fade_math.h"

#include <cmath>
#include <cstdio>
#include <string>

using namespace LoadingFadeMath;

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

bool Near(float a, float b, float eps = 1e-4f) { return std::fabs(a - b) <= eps; }

// The effect's fade on one gamma-encoded channel value.
float ApplyFade(float x, const float fade[4]) {
    const float g = std::pow((std::max)(fade[0], 0.0f), 1.0f / 2.2f);
    return x + (g - x) * std::clamp(fade[3], 0.0f, 1.0f);
}

void TestCombine() {
    const float none[4] = { 1, 1, 1, 0 };
    const float black[4] = { 0, 0, 0, 0.5f };
    float out[4];

    Combine(none, black, out);
    Check(Near(out[0], 0) && Near(out[3], 0.5f), "no modifier: the screen fade alone");

    const float flash[4] = { 1, 1, 1, 0.3f };
    const float noScreen[4] = { 0, 0, 0, 0 };
    Combine(flash, noScreen, out);
    Check(Near(out[0], 1) && Near(out[3], 0.3f), "no screen fade: the modifier's fade unchanged");

    const float full[4] = { 0, 0, 0, 1 };
    Combine(flash, full, out);
    Check(Near(out[0], 0) && Near(out[3], 1), "full black wins over a flash");

    // Applying the combined fade once equals applying both in a row, for several picture values.
    const float firsts[][4] = { { 1, 1, 1, 0.3f }, { 0.2f, 0.5f, 0.9f, 0.7f }, { 0, 0, 0, 0.1f } };
    const float seconds[][4] = { { 0, 0, 0, 0.4f }, { 1, 1, 1, 0.25f }, { 0.5f, 0.1f, 0.3f, 0.9f } };
    for (const auto& f : firsts) {
        for (const auto& s : seconds) {
            Combine(f, s, out);
            for (int k = 0; k < 3; ++k) {
                for (float x : { 0.0f, 0.25f, 0.6f, 1.0f }) {
                    const float f1[4] = { f[k], 0, 0, f[3] };
                    const float s1[4] = { s[k], 0, 0, s[3] };
                    const float o1[4] = { out[k], 0, 0, out[3] };
                    const float twice = ApplyFade(ApplyFade(x, f1), s1);
                    const float once = ApplyFade(x, o1);
                    char what[128];
                    std::snprintf(what, sizeof(what), "combined fade = both in a row (x=%.2f k=%d: %.5f vs %.5f)", x, k,
                                  once, twice);
                    Check(Near(once, twice, 2e-4f), what);
                }
            }
        }
    }
}

struct Sim {
    OwnFade fade;
    OwnFadeInput in;
    float Run(float seconds, float dt = 1.0f / 60.0f, float len = 0.4f) {
        float a = fade.Alpha();
        for (float t = 0; t < seconds - 1e-6f; t += dt) a = fade.Step(in, dt, len);
        return a;
    }
};

void TestOwnFade() {
    // A load door: the FaderMenu opens, the screen goes black, the loading screen, then back in.
    Sim s;
    Check(Near(s.Run(1.0f), 0), "nothing open: no fade");
    s.in.faderOpen = true;
    const float half = s.Run(0.2f);
    Check(half > 0.4f && half < 0.6f, "fading out: about half way after half the length");
    Check(Near(s.Run(0.3f), 1), "black after the fade length");
    s.in.loadingOpen = true;
    Check(Near(s.Run(2.0f), 1), "black during the loading screen");
    // A long loading screen is one big step: still black right after it.
    s.in.loadingOpen = false;
    Check(Near(s.fade.Step(s.in, 5.0f, 0.4f), 1), "black on the first frame after the load (big step clamped)");
    Check(s.fade.AroundLoad(), "after the load: the fade in belongs to it");
    Check(Near(s.Run(0.1f), 1), "held black for the first frames of the new place");
    const float in = s.Run(0.25f);
    Check(in > 0.2f && in < 0.9f, "fading back in while the FaderMenu is still open");
    Check(Near(s.Run(0.5f), 0), "picture back after the fade in");
    s.in.faderOpen = false;
    Check(Near(s.Run(0.5f), 0), "FaderMenu closed: stays clear");
    s.Run(1.0f);
    Check(!s.fade.AroundLoad(), "a second after the load with the menu closed: done");

    // A scripted fade without a load: out while open, back in when it closes.
    Sim f;
    f.in.faderOpen = true;
    Check(Near(f.Run(0.6f), 1), "scripted fade out");
    f.in.faderOpen = false;
    Check(Near(f.Run(0.6f), 0), "scripted fade back in when the menu closes");

    // A scope's quick fade is left alone.
    Sim sc;
    sc.in.scopeOpen = true;
    sc.in.faderOpen = true;
    Check(Near(sc.Run(0.6f), 0), "no own fade for a scope");

    // Loading a save from the main menu: no fade before, black at the load, fade in after, also when the
    // FaderMenu opens only a few frames after the loading screen.
    Sim l;
    l.in.loadingOpen = true;
    Check(Near(l.Run(1.0f), 1), "save load: black during the loading screen");
    l.in.loadingOpen = false;
    l.Run(3.0f / 60.0f);
    l.in.faderOpen = true;
    Check(Near(l.Run(1.0f), 0), "save load: back in after it, FaderMenu opened late");

    // A new fade after a load fades out again (the next door).
    l.in.faderOpen = false;
    l.Run(1.2f);
    l.in.faderOpen = true;
    Check(Near(l.Run(0.6f), 1), "next door: fades out again");
}

}  // namespace

int main() {
    TestCombine();
    TestOwnFade();
    std::printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
