#include "window_lights_game.h"

#include "asset_keys.h"
#include "config.h"
#include "layout/tes_form.h"
#include "layout/tes_object_cell.h"
#include "layout/tes_object_refr.h"
#include "light_record.h"
#include "weather_bridge.h"
#include "f4se/PluginAPI.h"  // _MESSAGE

#include <windows.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <mutex>
#include <string>
#include <unordered_map>

namespace WindowLights {
namespace {

#include "window_lights_data.inc"

constexpr uint32_t kRefGone = 0x820;  // deleted, disabled
constexpr uint32_t kRegionCount = static_cast<uint32_t>(std::size(kRegions));
constexpr uint32_t kWindowCount = static_cast<uint32_t>(std::size(kWindows));

template <typename T>
bool Peek(uintptr_t at, T* out) {
    __try {
        memcpy(out, reinterpret_cast<const void*>(at), sizeof(T));
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool ParseForm(const std::string& name, Form* out) {
    const size_t bar = name.find('|');
    if (bar == std::string::npos) return false;
    for (uint16_t i = 0; i < std::size(kPlugins); ++i) {
        if (name.compare(0, bar, kPlugins[i]) == 0) {
            out->plugin = i;
            out->local = static_cast<uint32_t>(std::strtoul(name.c_str() + bar + 1, nullptr, 16));
            return true;
        }
    }
    return false;
}

bool ReadForm(uintptr_t form, Form* out) {
    std::string name;
    return AssetKeys::FormName(form, name) && ParseForm(name, out);
}

// The emitters of the windows, in table order.
const FixtureLights::Emitter* Emitters() {
    static const std::unique_ptr<FixtureLights::Emitter[]> s_emitters = [] {
        std::unique_ptr<FixtureLights::Emitter[]> e(new FixtureLights::Emitter[kWindowCount]);
        for (uint32_t i = 0; i < kWindowCount; ++i) e[i] = EmitterOf(kWindows[i]);
        return e;
    }();
    return s_emitters.get();
}

// A reference's window row, by runtime form ID: the row index, or kNone.
std::mutex g_mutex;
std::unordered_map<uint32_t, uint32_t> g_windowByRef;
std::unordered_map<uint32_t, const LightRow*> g_lightByRef;

uint32_t FindWindowLocked(uintptr_t refr, uint32_t refrFormID) {
    const auto [it, first] = g_windowByRef.try_emplace(refrFormID, ExtractedLight::kNone);
    if (first) {
        Form form;
        if (ReadForm(refr, &form)) {
            const Window* row = std::lower_bound(std::begin(kWindows), std::end(kWindows), form,
                                                 [](const Window& a, const Form& key) { return a.ref < key; });
            if (row != std::end(kWindows) && row->ref == form) {
                it->second = static_cast<uint32_t>(row - std::begin(kWindows));
            }
        }
    }
    return it->second;
}

// True when the reference still has the row's base form.
bool SameBase(uintptr_t refr, const Window& row) {
    uintptr_t base = 0;
    Form form;
    return Peek(refr + Layout::TESObjectREFR::kBaseForm, &base) && base && ReadForm(base, &form) &&
           form == row.base;
}

float GameHourNow() {
    return WeatherBridge::GameHour();
}

void ColorAt(uint32_t region, float hour, float out[3]) {
    if (region >= kRegionCount) {
        out[0] = out[1] = out[2] = 1.0f;
        return;
    }
    RegionColor(kRegions[region], kClimate, hour, out);
}

// The rect light of a present window, at weight times its brightness.
bool MakeWindowLight(uint32_t index, uintptr_t refr, uint32_t refrFormID, float hour, float weight,
                     ExtractedLight* out) {
    namespace Ref = Layout::TESObjectREFR;
    const Window& row = kWindows[index];
    float rot[3], pos[3];
    uint16_t scale = 0;
    if (!Peek(refr + Ref::kRotation, &rot) || !Peek(refr + Ref::kPosition, &pos) || !Peek(refr + Ref::kScale, &scale)) {
        return false;
    }
    float color[3];
    ColorAt(row.region, g_config.lightsEmittanceRegions ? hour : 12.0f, color);
    if (!BuildWindowLight(index, row, Emitters() + index, rot, pos, scale * 0.01f, refrFormID, color,
                          g_config.lightsWindowLightIntensity * weight, out)) {
        return false;
    }
    std::string name;
    if (g_config.stableLightKeys && AssetKeys::FormName(refr, name)) {
        out->assetName = "window|" + name;
        out->assetKey = AssetKeys::KeyOf(out->assetName);
    }
    return true;
}

struct Counts {
    uint32_t windows = 0, open = 0, emitters = 0, covered = 0, regionLights = 0, regionOff = 0;
    int hourBucket = -1;
    uint32_t mode = ~0u;

    bool operator!=(const Counts& o) const {
        return windows != o.windows || open != o.open || emitters != o.emitters || covered != o.covered ||
               regionLights != o.regionLights || regionOff != o.regionOff || hourBucket != o.hourBucket ||
               mode != o.mode;
    }
};

// The open windows of the last poll, per cell.
std::mutex g_openMutex;
std::vector<std::pair<uintptr_t, uint32_t>> g_openByCell;

}  // namespace

void ClassifyLight(uintptr_t refr, uint32_t refrFormID, ExtractedLight* light) {
    std::lock_guard<std::mutex> lock(g_mutex);
    const auto [it, first] = g_lightByRef.try_emplace(refrFormID, nullptr);
    if (first) {
        Form form;
        if (ReadForm(refr, &form)) {
            const LightRow* row = std::lower_bound(std::begin(kLights), std::end(kLights), form,
                                                   [](const LightRow& a, const Form& key) { return a.light < key; });
            if (row != std::end(kLights) && row->light == form) it->second = row;
        }
    }
    if (!it->second) return;
    light->windowRegion = it->second->region;
    light->windowIndex = it->second->window;
}

int OpenWindowsIn(uintptr_t cell) {
    const std::lock_guard<std::mutex> lock(g_openMutex);
    for (const auto& [polled, open] : g_openByCell) {
        if (cell && polled == cell) return static_cast<int>(open);
    }
    return -1;
}

void Apply(std::vector<ExtractedLight>& lights, const std::vector<uintptr_t>& cells) {
    const float hour = GameHourNow();
    Counts counts;
    std::vector<std::pair<uintptr_t, uint32_t>> openByCell;
    for (const uintptr_t cell : cells) openByCell.emplace_back(cell, 0u);
    counts.mode = g_config.lightsWindowLights;
    counts.hourBucket = std::isfinite(hour) ? static_cast<int>(hour * 4.0f) : -1;

    // Region lights take the region's color for the hour, as the game gives
    // them: times their own color, not in place of it. Most daylight lights
    // are white, where the two agree, but a colored light with a region keeps
    // its hue: the Red Rocket cave's green fungus lights (BlueFungusNowGreen,
    // 169,214,141, region FXConcordSky) came out sky white in place of green.
    // A light the region turns off for the hour (the sunlight regions at night,
    // the night regions by day) is left out, as the game draws nothing: sent at
    // zero it still counted as a real light in the fill pass and kept the fills
    // around it out. Exterior lights have rows too since 2026-12-15: Diamond
    // City's red light under the tarps (DiamondRedFiltered01NS, region
    // FXLightRegionSunlightOffAtNight, fade 3.2 to 3.8) shone all night.
    if (g_config.lightsEmittanceRegions) {
        size_t kept = 0;
        for (size_t i = 0; i < lights.size(); ++i) {
            ExtractedLight& l = lights[i];
            if (l.windowRegion < kRegionCount) {
                float region[3];
                ColorAt(l.windowRegion, hour, region);
                for (int k = 0; k < 3; ++k) l.color[k] *= region[k];
                ++counts.regionLights;
                if (!(region[0] > 0.0f || region[1] > 0.0f || region[2] > 0.0f)) {
                    ++counts.regionOff;
                    continue;
                }
            }
            if (kept != i) lights[kept] = std::move(l);
            ++kept;
        }
        lights.resize(kept);
    }

    if (g_config.lightsWindowLights != kWindowsOff) {
        // The windows of the loaded cells.
        struct SimpleArray {
            uintptr_t* entries;
            uint32_t capacity;
            uint32_t pad0C;
            uint32_t count;
        };
        static std::vector<uint8_t> s_present;
        s_present.assign(kWindowCount, 0);
        std::vector<ExtractedLight> added;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            for (const uintptr_t cell : cells) {
                SimpleArray list = {};
                if (!cell || !Peek(cell + Layout::TESObjectCELL::kObjectList, &list) || !list.entries) continue;
                for (uint32_t i = 0; i < list.count && i < 65536; ++i) {
                    uintptr_t refr = 0;
                    uint32_t id = 0, flags = 0;
                    if (!Peek(reinterpret_cast<uintptr_t>(list.entries + i), &refr) || !refr ||
                        !Peek(refr + Layout::TESForm::kFormID, &id)) {
                        continue;
                    }
                    const uint32_t index = FindWindowLocked(refr, id);
                    if (index == ExtractedLight::kNone || s_present[index]) continue;
                    if (!Peek(refr + Layout::TESForm::kFormFlags, &flags) || (flags & kRefGone)) continue;
                    const Window& row = kWindows[index];
                    if (!SameBase(refr, row)) continue;
                    s_present[index] = 1;
                    ++counts.windows;
                    float weight = 1.0f;
                    if (EffectiveMode(row, g_config.lightsWindowOpenPanes) == Mode::Open) {
                        ++counts.open;
                        for (auto& entry : openByCell) entry.second += entry.first == cell ? 1u : 0u;
                        weight = OpenNightWeight(hour);
                        if (!(weight > 0.0f)) continue;
                    }
                    ExtractedLight light;
                    if (MakeWindowLight(index, refr, id, hour, weight, &light)) {
                        added.push_back(std::move(light));
                        ++counts.emitters;
                    }
                }
            }
        }
        // The stand-ins of a present window are left out.
        counts.covered = DropCovered(lights, s_present);
        for (ExtractedLight& l : added) lights.push_back(std::move(l));
    }

    {
        const std::lock_guard<std::mutex> lock(g_openMutex);
        g_openByCell.swap(openByCell);
    }

    static Counts s_last;
    if (counts != s_last) {
        s_last = counts;
        _MESSAGE("FO4RemixPlugin: [Lights] windows (%s): %u windows loaded, %u open, %u window lights, "
                 "%u stand-ins left out, %u region lights (%u off for the hour) at hour %.2f",
                 counts.mode == kWindowsOff ? "off" : "on", counts.windows, counts.open, counts.emitters,
                 counts.covered, counts.regionLights, counts.regionOff, std::isfinite(hour) ? hour : -1.0f);
    }
}

ShapeRole ShapeRoleFor(const void* geometry, const char* materialPath, const char* shapeName, bool effect,
                       bool emits, bool* open, float* glowScale) {
    *open = false;
    *glowScale = 1.0f;
    const ShapeRole role = RoleOf(materialPath, shapeName, effect, emits);
    if (role == ShapeRole::Keep) return role;
    char model[8];
    uintptr_t owner = 0;
    AssetKeys::ModelPathOf(geometry, model, sizeof(model), &owner);
    uint32_t id = 0;
    if (!owner || !Peek(owner + Layout::TESForm::kFormID, &id)) return ShapeRole::Keep;
    std::lock_guard<std::mutex> lock(g_mutex);
    const uint32_t index = FindWindowLocked(owner, id);
    if (index == ExtractedLight::kNone || !SameBase(owner, kWindows[index])) return ShapeRole::Keep;
    const Window& row = kWindows[index];
    *open = g_config.lightsWindowLights != kWindowsOff &&
            EffectiveMode(row, g_config.lightsWindowOpenPanes) == Mode::Open;
    if (!*open && g_config.lightsWindowLights != kWindowsOff &&
        (role == ShapeRole::Glow || role == ShapeRole::Sheet)) {
        const Region* region = (g_config.lightsEmittanceRegions && row.region < kRegionCount)
                                   ? &kRegions[row.region] : nullptr;
        *glowScale = PaneGlowScale(region, kClimate, GameHourNow(), g_config.lightsWindowPaneGlow);
    }
    if (*open && role == ShapeRole::Glow && g_config.lightsWindowGlassDirt) {
        const Region* region = (g_config.lightsEmittanceRegions && row.region < kRegionCount)
                                   ? &kRegions[row.region] : nullptr;
        *glowScale = GlassHazeScale(region, kClimate, GameHourNow(), g_config.lightsWindowGlassHaze);
    }
    return role;
}

}  // namespace WindowLights
