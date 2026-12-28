#include "fill_lights_game.h"

#include "asset_keys.h"
#include "bs_extraction.h"
#include "config.h"
#include "f4se/PluginAPI.h"  // _MESSAGE

#include <algorithm>
#include <cstdlib>
#include <iterator>
#include <string>
#include <unordered_map>
#include <utility>

namespace FillLights {
namespace {

#include "fill_lights_data.inc"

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

// The table's row for a reference, by runtime form ID.
std::unordered_map<uint32_t, const Row*> g_rowByRef;
// Whether a LIGH base has a model, by form.
std::unordered_map<uintptr_t, bool> g_baseHasModel;

const Row* FindRow(uintptr_t refr, uint32_t refrFormID) {
    const auto [it, first] = g_rowByRef.try_emplace(refrFormID, nullptr);
    if (first) {
        std::string name;
        Form form;
        if (AssetKeys::FormName(refr, name) && ParseForm(name, &form)) {
            const Row* row = std::lower_bound(std::begin(kRows), std::end(kRows), form,
                                              [](const Row& a, const Form& key) { return a.light < key; });
            if (row != std::end(kRows) && row->light == form) it->second = row;
        }
    }
    return it->second;
}

bool BaseHasModel(uintptr_t base) {
    const auto [it, first] = g_baseHasModel.try_emplace(base, false);
    if (first) {
        std::string path;
        it->second = AssetKeys::BaseModelPath(base, path);
    }
    return it->second;
}

const char* const kModeNames[] = { "all sent", "covered fills left out", "all fills left out" };

}  // namespace

Class ClassifyPlaced(uintptr_t refr, uint32_t refrFormID, uintptr_t base, uint32_t flags, const char* gobo,
                     float fade) {
    const Row* row = FindRow(refr, refrFormID);
    const Kind* kind = row ? &row->kind : nullptr;
    const Class c = Classify(kind, flags, gobo, fade, g_config.lightsFillLightMaxFade);
    if (c == Class::None || BaseHasModel(base)) return Class::None;
    return c;
}

void Apply(std::vector<ExtractedLight>& lights) {
    const uint32_t mode = g_config.lightsFillLights;
    std::vector<Light> in;
    in.reserve(lights.size());
    for (const ExtractedLight& l : lights) {
        in.push_back({ { l.position[0], l.position[1], l.position[2] }, l.radius, l.fillClass });
    }
    std::vector<uint8_t> drop;
    const Counts c = Decide(in, mode, g_config.lightsFillLightCoverUnits, &drop);
    if (c.dropped) {
        size_t out = 0;
        for (size_t i = 0; i < lights.size(); ++i) {
            if (drop[i]) continue;
            if (out != i) lights[out] = std::move(lights[i]);
            ++out;
        }
        lights.resize(out);
    }

    static uint32_t s_lastMode = ~0u;
    static Counts s_last;
    if (mode != s_lastMode || c.fills != s_last.fills || c.dropped != s_last.dropped ||
        c.anchors != s_last.anchors) {
        s_lastMode = mode;
        s_last = c;
        _MESSAGE("FO4RemixPlugin: [Lights] fill lights (%s): %u of %zu lights are fills (%u ambient only), "
                 "%u left out, %u kept with no real light near, %u anchors kept",
                 kModeNames[mode < std::size(kModeNames) ? mode : 0], c.fills, in.size(), c.ambient,
                 c.dropped, mode == kModeKeepAll ? c.fills : c.alone, c.anchors);
    }
}

}  // namespace FillLights
