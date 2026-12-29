// Pure test of src/exposure_step.h: c++ -std=c++20 -Wall -Isrc tests/exposure_step/exposure_step_test.cpp
#include "exposure_step.h"

#include <cstdio>
#include <limits>

static int g_failed = 0;

static void Near(const char* what, float got, float want) {
    const bool ok = std::fabs(got - want) < 0.03f;
    std::printf("%s %-46s %.3f (expected %.3f)\n", ok ? "ok  " : "FAIL", what, got, want);
    g_failed += ok ? 0 : 1;
}

int main() {
    using ExposureStep::ByDay;
    // Light and sunlight scale of Fallout4.esm's weathers by day.
    Near("clear", ByDay(1.25f, 2.0f, 4.5f), 0.05f);
    Near("overcast keeps its step", ByDay(0.74f, 2.0f, 6.5f), -1.45f);
    Near("rain keeps its step", ByDay(0.71f, 2.0f, 1.0f), -1.56f);
    Near("rad storm", ByDay(0.58f, 2.0f, 12.0f), -0.86f);
    Near("Glowing Sea overcast", ByDay(0.83f, 2.0f, 9.0f), -0.45f);
    Near("dark skies 3", ByDay(0.64f, 2.0f, 17.0f), -0.74f);
    Near("scale not known: as before", ByDay(0.58f, 2.0f, 0.0f), -2.13f);
    Near("scale not a number: as before", ByDay(0.58f, 2.0f, std::numeric_limits<float>::quiet_NaN()), -2.13f);
    Near("strength 0", ByDay(0.58f, 0.0f, 12.0f), 0.0f);
    Near("bright weather is not raised further", ByDay(3.0f, 2.0f, 17.0f), 0.5f);
    Near("no light", ByDay(0.0f, 2.0f, 12.0f), 0.0f);
    // A weather change moves the scale smoothly: no jump where the correction starts.
    Near("no jump", ByDay(0.7f, 2.0f, 6.51f) - ByDay(0.7f, 2.0f, 6.5f), 0.0f);
    std::printf(g_failed ? "%d FAILED\n" : "all passed\n", g_failed);
    return g_failed ? 1 : 0;
}
