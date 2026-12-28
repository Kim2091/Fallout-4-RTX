// Standalone test of src/window_lights.h and the generated table: the region
// colors over the day, the shape rule, the window light's rect and radiance,
// the cover drop and the table's invariants. Built by build_test.bat; not part
// of the plugin.

#include "window_lights.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iterator>

namespace WindowLights {
namespace {
#include "window_lights_data.inc"
}  // namespace
}  // namespace WindowLights

PluginConfig g_config = {};

namespace {

using namespace WindowLights;

int g_failures = 0;

void Check(const char* what, bool ok) {
    if (ok) return;
    std::printf("FAIL %s\n", what);
    ++g_failures;
}

bool Near(float a, float b, float tol = 1e-3f) {
    return std::fabs(a - b) <= tol * (1.0f + std::fabs(b));
}

const Region kTest = { "test", {
    { 0.1f, 0.1f, 0.1f },  // early sunrise
    { 0.2f, 0.2f, 0.2f },  // sunrise
    { 0.3f, 0.3f, 0.3f },  // late sunrise
    { 1.0f, 1.0f, 1.0f },  // day
    { 0.8f, 0.8f, 0.8f },  // early sunset
    { 0.6f, 0.6f, 0.6f },  // sunset
    { 0.4f, 0.4f, 0.4f },  // late sunset
    { 0.0f, 0.0f, 0.5f },  // night
} };
const float kTestClimate[4] = { 5.0f, 8.0f, 17.0f, 20.0f };

void TestColors() {
    float c[3];
    RegionColor(kTest, kTestClimate, 12.0f, c);
    Check("noon is day", Near(c[0], 1.0f));
    RegionColor(kTest, kTestClimate, 8.0f, c);
    Check("end of sunrise is day", Near(c[0], 1.0f));
    RegionColor(kTest, kTestClimate, 17.0f, c);
    Check("start of sunset is day", Near(c[0], 1.0f));
    RegionColor(kTest, kTestClimate, 5.75f, c);
    Check("a quarter into sunrise is early sunrise", Near(c[0], 0.1f));
    RegionColor(kTest, kTestClimate, 6.125f, c);
    Check("between early sunrise and sunrise", Near(c[0], 0.15f));
    RegionColor(kTest, kTestClimate, 5.0f, c);
    Check("start of sunrise is night", Near(c[2], 0.5f) && Near(c[0], 0.0f));
    RegionColor(kTest, kTestClimate, 18.5f, c);
    Check("halfway through sunset is sunset", Near(c[0], 0.6f));
    RegionColor(kTest, kTestClimate, 20.0f, c);
    Check("end of sunset is night", Near(c[2], 0.5f) && Near(c[0], 0.0f));
    RegionColor(kTest, kTestClimate, 0.0f, c);
    Check("midnight is night", Near(c[2], 0.5f) && Near(c[0], 0.0f));
    RegionColor(kTest, kTestClimate, 24.0f + 12.0f, c);
    Check("hours wrap", Near(c[0], 1.0f));
    RegionColor(kTest, kTestClimate, NAN, c);
    Check("no hour is noon", Near(c[0], 1.0f));
    // Continuity over the day.
    float last[3];
    RegionColor(kTest, kTestClimate, 0.0f, last);
    float worst = 0.0f;
    for (int i = 1; i <= 24 * 60; ++i) {
        RegionColor(kTest, kTestClimate, i / 60.0f, c);
        worst = std::fmax(worst, std::fabs(c[0] - last[0]) + std::fabs(c[2] - last[2]));
        for (int k = 0; k < 3; ++k) last[k] = c[k];
    }
    Check("colors change smoothly", worst < 0.05f);
    Check("no night light by day", OpenNightWeight(12.0f) == 0.0f && OpenNightWeight(17.9f) == 0.0f);
    Check("night light at midnight", OpenNightWeight(0.0f) == 1.0f && OpenNightWeight(19.0f) == 1.0f);
    const float dusk = OpenNightWeight(18.2f);
    Check("night light fades in at dusk", dusk > 0.3f && dusk < 0.7f);
    Check("no night light without an hour", OpenNightWeight(NAN) == 0.0f);
    Check("pane glow by day", Near(PaneGlowScale(&kTest, kTestClimate, 12.0f, 0.25f), 0.25f));
    Check("no pane glow at night", Near(PaneGlowScale(&kTest, kTestClimate, 0.0f, 0.25f), 0.0f));
    Check("pane glow before sunset", Near(PaneGlowScale(&kTest, kTestClimate, 17.5f, 0.25f), 0.25f * 0.8667f));
    Check("pane glow without a region", Near(PaneGlowScale(nullptr, kTestClimate, 0.0f, 0.25f), 0.25f));
    Check("glass haze by day", Near(GlassHazeScale(&kTest, kTestClimate, 12.0f, 0.001f), 0.001f));
    Check("no glass haze at night", Near(GlassHazeScale(&kTest, kTestClimate, 0.0f, 0.001f), 0.0f));
    Check("no glass haze at night without a region", Near(GlassHazeScale(nullptr, kTestClimate, 0.0f, 0.001f), 0.0f));
    Check("glass haze by day without a region", Near(GlassHazeScale(nullptr, kTestClimate, 12.0f, 0.001f), 0.001f));
}

void TestRoles() {
    Check("backing", RoleOf("Materials\\Interiors\\Building\\SolidGlass01.BGSM", "BldGlassSolid01:19", false, false) ==
                         ShapeRole::Backing);
    Check("glow card", RoleOf("materials\\Interiors\\Building\\GlassGlowExt01.BGEM", "Solid:0", true, false) ==
                           ShapeRole::Glow);
    Check("lit sheet", RoleOf("Materials\\Interiors\\Building\\DiamondWindows01.bgsm", "BldFreeWindow01:12", false,
                              true) == ShapeRole::Sheet);
    Check("unlit window texture", RoleOf("Materials\\Interiors\\Building\\DiamondWindows01.bgsm", "x", false,
                                         false) == ShapeRole::Keep);
    Check("frame", RoleOf("Materials\\Interiors\\Building\\BldWoodDoor01.BGSM", "Object:11", false, false) ==
                       ShapeRole::Keep);
    Check("tinted glass", RoleOf("Materials\\Interiors\\HighTech\\GlassTile01.BGEM", "HitWindowGlass01:39", true,
                                 false) == ShapeRole::Keep);
    Check("no names", RoleOf(nullptr, nullptr, true, true) == ShapeRole::Keep);
}

void TestWindowLight() {
    PluginConfig cfg = {};
    cfg.lightRadius = 1.0f;
    cfg.lightIntensity = 1.0f;
    cfg.lightColorStrength = 1.0f;
    cfg.lightsIntensityMode = 1;
    cfg.lightsMatchFraction = 0.5f;
    cfg.lightsNearFieldBoostMax = 64.0f;
    cfg.lightsMaxEmitterRadius = 24.0f;
    cfg.lightsFixtureLights = false;
    cfg.lightsVolumetricScale = 1.0f;
    Window w = {};
    w.region = 0;
    w.mode = Mode::Emitter;
    const float center[3] = { 3.0f, 0.0f, 128.0f }, normal[3] = { 1.0f, 0.0f, 0.0f }, xAxis[3] = { 0.0f, 1.0f, 0.0f };
    for (int k = 0; k < 3; ++k) {
        w.center[k] = center[k];
        w.normal[k] = normal[k];
        w.xAxis[k] = xAxis[k];
    }
    w.size[0] = 200.0f;
    w.size[1] = 100.0f;
    w.k = 0.01f;
    const FixtureLights::Emitter e = EmitterOf(w);
    // Turned 90 degrees about Z (clockwise, the game's angle), at (1000, 2000, 300), scale 2.
    const float rot[3] = { 0.0f, 0.0f, 1.5707963f }, pos[3] = { 1000.0f, 2000.0f, 300.0f };
    const float color[3] = { 0.5f, 1.0f, 1.0f };
    ExtractedLight light;
    Check("built", BuildWindowLight(7, w, &e, rot, pos, 2.0f, 0x1234u, color, 1.0f, &light));
    Check("a window light", light.windowLight && light.windowIndex == 7 && light.fixture.Count() == 1);
    Check("emitter count without fixtures", EmitterCount(light, cfg) == 1);
    LightRecord rec;
    DeriveLightRecord(light, 0, cfg, nullptr, rec);
    Check("a rect", rec.shape == FixtureLights::Shape::Rect && rec.atFixture);
    Check("rect sides scale", Near(rec.size[0], 400.0f) && Near(rec.size[1], 200.0f));
    // Local +X turned clockwise by 90 degrees about Z is game -Y; Remix swaps X and Y.
    Check("rect faces the room", Near(rec.axis[0], -1.0f) && Near(std::fabs(rec.axis[1]), 0.0f, 1e-3f));
    const float expect[3] = { pos[1] - 2.0f * 3.0f, pos[0], pos[2] + 2.0f * 128.0f };
    Check("rect center", Near(rec.position[0], expect[0]) && Near(rec.position[1], expect[1]) &&
                             Near(rec.position[2], expect[2]));
    // radiance = 0.1138 x window(0.5) x 0.5^2 x radius^2 x k / scale^2 x color.
    const float w2 = 0.75f * 0.75f;
    const float want = 0.1138f * w2 * 0.25f * kLightRadius * kLightRadius * 0.01f / 4.0f;
    Check("radiance", Near(rec.radiance[1], want) && Near(rec.radiance[0], want * 0.5f));

    std::vector<ExtractedLight> lights(3);
    lights[0].windowIndex = 7;
    lights[1].windowIndex = 2;
    lights[2] = light;
    std::vector<uint8_t> present(8, 0);
    present[7] = 1;
    Check("covered dropped", DropCovered(lights, present) == 1 && lights.size() == 2 &&
                                 lights[0].windowIndex == 2 && lights[1].windowLight);
}

void TestTable() {
    const size_t windows = std::size(kWindows), regions = std::size(kRegions), lights = std::size(kLights);
    std::printf("table: %zu windows, %zu lights, %zu regions\n", windows, lights, regions);
    Check("windows", windows > 100);
    size_t open = 0;
    for (size_t i = 0; i < windows; ++i) {
        const Window& w = kWindows[i];
        if (i) Check("windows sorted and unique", kWindows[i - 1].ref < w.ref);
        Check("window region", w.region < regions);
        Check("window plugin", w.ref.plugin < std::size(kPlugins) && w.base.plugin < std::size(kPlugins));
        const float n = std::sqrt(FixtureLights::Dot(w.normal, w.normal));
        const float x = std::sqrt(FixtureLights::Dot(w.xAxis, w.xAxis));
        Check("unit normal", Near(n, 1.0f, 1e-3f) && Near(x, 1.0f, 1e-3f));
        Check("width across the normal", std::fabs(FixtureLights::Dot(w.normal, w.xAxis)) < 1e-3f);
        Check("sides", w.size[0] >= 1.0f && w.size[1] >= 1.0f && w.size[0] < 2000.0f && w.size[1] < 2000.0f);
        Check("k", w.k > 0.0f && w.k <= 10.0f);
        open += w.mode == Mode::Open;
    }
    std::printf("table: %zu open windows\n", open);
    for (size_t i = 0; i < lights; ++i) {
        const LightRow& l = kLights[i];
        if (i) Check("lights sorted and unique", kLights[i - 1].light < l.light);
        Check("light region", l.region < regions);
        Check("light window", l.window == kNoWindow || l.window < windows);
    }
    // Exterior lights have rows too: Diamond City's red light under the tarps
    // (fallout4.esm 0B2A05, DiamondRedFiltered01NS) is off at night.
    uint16_t fo4 = 0xFFFF;
    for (uint16_t p = 0; p < std::size(kPlugins); ++p) {
        if (std::strcmp(kPlugins[p], "fallout4.esm") == 0) fo4 = p;
    }
    const Form red = { fo4, 0x0B2A05 };
    const LightRow* row = std::lower_bound(std::begin(kLights), std::end(kLights), red,
                                           [](const LightRow& a, const Form& key) { return a.light < key; });
    const bool found = row != std::end(kLights) && row->light == red;
    Check("exterior region light", found && row->window == kNoWindow &&
                                       std::strcmp(kRegions[row->region].name, "FXLightRegionSunlightOffAtNight") == 0);
    if (found) {
        float night[3], noon[3];
        RegionColor(kRegions[row->region], kClimate, 0.0f, night);
        RegionColor(kRegions[row->region], kClimate, 12.0f, noon);
        Check("off at night", night[0] == 0.0f && night[1] == 0.0f && night[2] == 0.0f && noon[0] > 0.5f);
    }
    for (size_t i = 0; i < regions; ++i) {
        for (const auto& c : kRegions[i].colors) {
            Check("region colors", c[0] >= 0.0f && c[0] <= 1.0f && c[1] >= 0.0f && c[1] <= 1.0f &&
                                       c[2] >= 0.0f && c[2] <= 1.0f);
        }
    }
    Check("climate", kClimate[0] < kClimate[1] && kClimate[1] < kClimate[2] && kClimate[2] < kClimate[3]);
}

}  // namespace

int main() {
    TestColors();
    TestRoles();
    TestWindowLight();
    TestTable();
    if (g_failures) {
        std::printf("%d failures\n", g_failures);
        return 1;
    }
    std::printf("window lights: all passed\n");
    return 0;
}
