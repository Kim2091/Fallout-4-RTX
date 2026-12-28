#pragma once

// [Lights] WindowLights (docs/LIGHTS.md, "Window lights"): interiors take their
// daylight from the sky through their windows. Pure data types and math, with
// no game memory access (tests/window_lights). window_lights_game.h reads the
// game.
//
// The table (window_lights_data.inc, tools/light_placement/window_lights.py)
// has one row per window pane with a sun or sky emittance region and one per
// placed light with an emittance region. An open window loses its black
// backing, glow card and lit sheet, so the Remix sky and sun come through the
// opening, and a dim rect light on the pane at night. A sealed window gets a
// one-sided rect light on the pane. Either way the daylight stand-ins the
// window covers are left out.

#include "fixture_lights.h"  // Form, Emitter
#include "light_record.h"    // ExtractedLight

#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace WindowLights {

using Form = FixtureLights::Form;

// How a window lets daylight in.
enum class Mode : uint8_t {
    Open,     // a real opening to the outside: the sky comes through
    Emitter,  // sealed, or the cell leaks sky elsewhere: a rect light on the pane
};

enum class LightKind : uint8_t { Omni, Fill, Spot };

// An emittance region: the color of its weather's effect-lighting row for
// early sunrise, sunrise, late sunrise, day, early sunset, sunset, late sunset
// and night.
struct Region {
    const char* name;
    float colors[8][3];
};

// A window pane. The rect is in the reference's space: center a few units
// into the room, normal into the room, the width axis, the two sides, and the
// radiance factor k (FixtureLights::Emitter::k).
struct Window {
    Form  ref;
    Form  base;
    uint8_t region;
    Mode  mode;
    float center[3];
    float normal[3];
    float xAxis[3];
    float size[2];
    float k;
};

// A placed light with an emittance region, and the window that covers it.
struct LightRow {
    Form      light;
    uint8_t   region;
    LightKind kind;
    uint32_t  window;
};

// The window light the plugin makes has fade 1 and this radius; the
// generator sets k for it.
constexpr float kLightRadius = 256.0f;
// The pane's glass when an open window keeps it: a thin wall that lets most
// light through.
constexpr float kGlassTransmittance[3] = { 0.92f, 0.94f, 0.95f };
constexpr float kGlassIor = 1.5f;
// The pane as old glass ([Lights] WindowGlassDirt): the runtime blends this
// tint toward the pane's own texture by its alpha, so the scratches and grime
// of the texture take light away where they are.
constexpr float kDirtyGlassTransmittance[3] = { 0.99f, 1.0f, 0.98f };

// ---- time of day ----

// A region's color at an hour (0..24). The sunrise window (climate[0] to
// climate[1]) runs in four even steps from night through early sunrise,
// sunrise and late sunrise to day; the sunset window (climate[2] to
// climate[3]) from day through early sunset, sunset and late sunset to night.
// Day and night hold in between. A NaN hour reads as noon.
inline void RegionColor(const Region& r, const float climate[4], float hour, float out[3]) {
    if (!std::isfinite(hour)) hour = 12.0f;
    hour = std::fmod(hour, 24.0f);
    if (hour < 0.0f) hour += 24.0f;
    // Color indices: 0 early sunrise, 1 sunrise, 2 late sunrise, 3 day, 4 early
    // sunset, 5 sunset, 6 late sunset, 7 night.
    const float rise = (climate[1] - climate[0]) / 4.0f, set = (climate[3] - climate[2]) / 4.0f;
    const float at[10] = { climate[0], climate[0] + rise, climate[0] + 2.0f * rise, climate[0] + 3.0f * rise,
                           climate[1], climate[2], climate[2] + set, climate[2] + 2.0f * set,
                           climate[2] + 3.0f * set, climate[3] };
    static constexpr int kColor[10] = { 7, 0, 1, 2, 3, 3, 4, 5, 6, 7 };
    int a = 9, b = 9;
    float t = 0.0f;
    if (hour >= at[0] && hour < at[9]) {
        for (int i = 0; i < 9; ++i) {
            if (hour >= at[i] && hour < at[i + 1]) {
                a = i;
                b = i + 1;
                const float span = at[i + 1] - at[i];
                t = span > 0.0f ? (hour - at[i]) / span : 1.0f;
                break;
            }
        }
    }
    const float* ca = r.colors[kColor[a]];
    const float* cb = r.colors[kColor[b]];
    for (int k = 0; k < 3; ++k) out[k] = ca[k] + (cb[k] - ca[k]) * t;
}

// The plugin's sun elevation for an hour, in degrees (weather_bridge.cpp).
inline float SunElevation(float hour) {
    return std::sin((hour - 6.0f) / 12.0f * 3.14159265f) * 90.0f;
}

// How much of its window light an open window has at an hour: none while
// the sun is up, all of it once the sun is 10 degrees below the horizon. By
// night the sky is too dark to light a room; the light, in the region's night
// color, stands in for the moonlight the game gives it.
inline float OpenNightWeight(float hour) {
    if (!std::isfinite(hour)) return 0.0f;
    const float w = -SunElevation(hour) / 10.0f;
    return w <= 0.0f ? 0.0f : (w >= 1.0f ? 1.0f : w);
}

// The emission factor of a shut window's glow card or lit sheet: [Lights]
// WindowPaneGlow, times the region's brightness at the hour against its
// brightness at noon when region is given, fading to none as the sun sets
// (OpenNightWeight), so a sealed window is dark at night.
inline float PaneGlowScale(const Region* region, const float climate[4], float hour, float paneGlow) {
    if (!region) return paneGlow;
    paneGlow *= 1.0f - OpenNightWeight(hour);
    float now[3], noon[3];
    RegionColor(*region, climate, hour, now);
    RegionColor(*region, climate, 12.0f, noon);
    const float a = std::fmax(now[0], std::fmax(now[1], now[2]));
    const float b = std::fmax(noon[0], std::fmax(noon[1], noon[2]));
    return b > 0.0f ? paneGlow * std::fmin(a / b, 1.0f) : paneGlow;
}

// The emission of the dust on an open window's dirty glass: [Lights]
// WindowGlassHaze times the region's brightness at the hour against noon,
// fading to none as the sun sets, as for a shut window's glow. Without a
// region it only fades at night.
inline float GlassHazeScale(const Region* region, const float climate[4], float hour, float haze) {
    if (!region) return haze * (1.0f - OpenNightWeight(hour));
    return PaneGlowScale(region, climate, hour, haze);
}

// ---- shapes of an open window ----

enum class ShapeRole : uint8_t {
    Keep,     // frame, bars, real glass
    Backing,  // the black pane behind the glow (SolidGlass materials)
    Glow,     // the glow card (an effect material with "glow" in its name)
    Sheet,    // a lit window texture in a wall hole (a lit material with "window" in its name)
};

inline bool ContainsCI(const char* text, const char* word) {
    if (!text) return false;
    for (const char* s = text; *s; ++s) {
        size_t i = 0;
        for (; word[i]; ++i) {
            if (std::tolower(static_cast<unsigned char>(s[i])) != word[i]) break;
        }
        if (!word[i]) return true;
    }
    return false;
}

// The role of a shape of a window reference from its material path, shape
// name, whether it is an effect shape and whether it emits on its own.
// tools/light_placement/window_lights.py (shape_role) is the same rule.
inline ShapeRole RoleOf(const char* materialPath, const char* shapeName, bool effect, bool emits) {
    if (ContainsCI(materialPath, "solidglass")) return ShapeRole::Backing;
    if (effect && (ContainsCI(materialPath, "glow") || ContainsCI(shapeName, "glow"))) return ShapeRole::Glow;
    if (!effect && emits && ContainsCI(materialPath, "window")) return ShapeRole::Sheet;
    return ShapeRole::Keep;
}

// ---- settings ----

// [Lights] WindowLights.
enum : uint32_t {
    kWindowsOff = 0,  // the game's daylight stand-ins
    kWindowsOn  = 1,  // open panes and window lights replace them
};

// The mode a window has with the settings: an open window stays shut, with a
// light on it, unless [Lights] WindowOpenPanes is on.
inline Mode EffectiveMode(const Window& w, bool openPanes) {
    return (w.mode == Mode::Open && openPanes) ? Mode::Open : Mode::Emitter;
}

// The emitter of a window, in its reference's space (FixtureLights::Derive).
inline FixtureLights::Emitter EmitterOf(const Window& w) {
    FixtureLights::Emitter e = {};
    e.shape = FixtureLights::Shape::Rect;
    for (int k = 0; k < 3; ++k) {
        e.center[k] = w.center[k];
        e.axis[k] = w.normal[k];
        e.xAxis[k] = w.xAxis[k];
    }
    e.size[0] = w.size[0];
    e.size[1] = w.size[1];
    e.k = w.k;
    return e;
}

// The hash of a window's light.
inline uint64_t WindowLightHash(uint32_t refFormID) {
    return FnvHashCombine(0x57494E444F574C54ull, static_cast<uint64_t>(refFormID));
}

// A sealed window's rect light, from its reference's angles, position (game
// space) and scale. color is the region's for the hour, intensity [Lights]
// WindowLightIntensity. emitter must outlive the light. False when the
// reference's frame is not usable.
inline bool BuildWindowLight(uint32_t index, const Window& row, const FixtureLights::Emitter* emitter,
                             const float rot[3], const float pos[3], float scale, uint32_t refFormID,
                             const float color[3], float intensity, ExtractedLight* out) {
    FixtureLights::Part part;
    if (!FixtureLights::FrameFromAngles(rot, scale, &part.frame)) return false;
    part.emitters = emitter;
    part.count = 1;
    part.gain = 1.0f;
    part.origin[0] = pos[1];
    part.origin[1] = pos[0];
    part.origin[2] = pos[2];
    ExtractedLight& light = *out;
    light = ExtractedLight{};
    light.hash = WindowLightHash(refFormID);
    light.refrFormID = refFormID;
    const FixtureLights::Derived d = FixtureLights::Derive(*emitter, part, 1.0f);
    std::memcpy(light.position, d.center, sizeof(light.position));
    std::memcpy(light.color, color, sizeof(light.color));
    light.fade = intensity;
    light.radius = kLightRadius;
    light.castsShadow = true;
    light.windowLight = true;
    light.windowRegion = row.region;
    light.windowIndex = index;
    light.fixture.placed = std::make_shared<const std::vector<FixtureLights::Part>>(1, part);
    return true;
}

// Leaves out the lights that a present window covers. present[i] is 1 for
// each window found in the loaded cells. Returns how many were left out.
inline uint32_t DropCovered(std::vector<ExtractedLight>& lights, const std::vector<uint8_t>& present) {
    uint32_t dropped = 0;
    size_t out = 0;
    for (size_t i = 0; i < lights.size(); ++i) {
        const uint32_t w = lights[i].windowIndex;
        if (!lights[i].windowLight && w < present.size() && present[w]) {
            ++dropped;
            continue;
        }
        if (out != i) lights[out] = std::move(lights[i]);
        ++out;
    }
    lights.resize(out);
    return dropped;
}

}  // namespace WindowLights
