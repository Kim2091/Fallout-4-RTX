// [Water] Clarity: ComputeWaterMedium on real water types from Fallout4.esm.
// Colours are the WATR DNAM bytes; the game stores pow(byte / 255, 2.2) in the
// material (1.11.191 0x14056C2B0), and kWaterParams.w = the form's depth amount.
#include "resolvers/water_medium.h"

#include <cmath>
#include <cstdio>

using namespace Resolvers::Water;

static int g_fail = 0;

static void Check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) ++g_fail;
}

static float Lin(int byte) { return std::pow(byte / 255.0f, 2.2f); }

struct Type {
    const char* name;
    int shallow[3], deep[3];
    float depth;
};

int main() {
    const Type types[] = {
        { "ExtPuddleWater",         { 60, 53, 47 }, { 58, 55, 41 },  290.0f },
        { "ExtCreekSanctuaryWater", { 57, 54, 34 }, { 47, 48, 41 },  471.0f },
        { "ExtLakeWater",           { 57, 60, 47 }, { 43, 51, 50 }, 1413.0f },
        { "ExtOceanWater",          { 45, 62, 62 }, { 46, 61, 57 }, 3007.0f },
        { "ExtTroughWater",         { 51, 43, 23 }, { 58, 56, 41 },   36.0f },
    };
    for (const Type& t : types) {
        float s[3], d[3];
        for (int k = 0; k < 3; ++k) { s[k] = Lin(t.shallow[k]); d[k] = Lin(t.deep[k]); }
        const WaterMedium m = ComputeWaterMedium(s, d, t.depth, 1.0f);
        std::printf("%-24s T=(%.3f,%.3f,%.3f) over %.0f; left after 10/50/fog depth: "
                    "%.2f/%.2f/%.2f (old: %.2f/%.2f/%.2f)\n",
                    t.name, m.color[0], m.color[1], m.color[2], m.distance,
                    WaterTransmittanceAt(m, 0, 10.0f), WaterTransmittanceAt(m, 0, 50.0f),
                    WaterTransmittanceAt(m, 0, t.depth),
                    std::pow(d[0], 10.0f / 500.0f), std::pow(d[0], 50.0f / 500.0f),
                    std::pow(d[0], t.depth / 500.0f));
        Check(!m.fallbackColor && !m.fallbackDepth, "uses the material's colours and depth");
        Check(m.distance == std::fmax(t.depth, kMinFogDepth), "distance = fog depth");
        const float top = std::fmax(m.color[0], std::fmax(m.color[1], m.color[2]));
        Check(std::fabs(top - kLeftAtFogDepth) < 1e-5f, "brightest channel leaves kLeftAtFogDepth");
        for (int k = 0; k < 3; ++k) Check(m.color[k] > 0.0f && m.color[k] <= kLeftAtFogDepth, "channel in (0, left]");
        // A shallow 10 units (14 cm) must stay clear except in troughs (fog depth 36).
        if (t.depth >= 200.0f) {
            Check(WaterTransmittanceAt(m, 0, 10.0f) > 0.9f, "10 units of water lets > 90% through");
        }
    }
    // Clarity scales the distance.
    {
        const float s[3] = { Lin(60), Lin(53), Lin(47) }, d[3] = { Lin(58), Lin(55), Lin(41) };
        const WaterMedium a = ComputeWaterMedium(s, d, 290.0f, 2.0f);
        Check(std::fabs(a.distance - 580.0f) < 1e-3f, "Clarity 2 doubles the distance");
    }
    // Black, junk and missing values fall back; never a 0 channel.
    {
        const float z[3] = { 0, 0, 0 };
        const WaterMedium a = ComputeWaterMedium(z, z, 0.0f, 1.0f);
        Check(a.fallbackColor && a.fallbackDepth, "black colours and no depth fall back");
        Check(a.distance == kDefaultFogDepth, "default distance");
        const float nan = std::nanf("");
        const float j[3] = { nan, -5.0f, 1e30f };
        const WaterMedium b = ComputeWaterMedium(j, j, nan, nan);
        for (int k = 0; k < 3; ++k) Check(b.color[k] > 0.0f && std::isfinite(b.color[k]), "junk stays finite and > 0");
        Check(std::isfinite(b.distance) && b.distance > 0.0f, "junk distance finite");
    }
    std::printf("%s (%d failures)\n", g_fail ? "FAILED" : "ALL PASSED", g_fail);
    return g_fail ? 1 : 0;
}
