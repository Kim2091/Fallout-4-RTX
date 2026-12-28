#pragma once

#include <cstdint>
#include <string>

// Rules of [Foliage] PlantLook (plant_look.h): which look layer the plant mod's mod.usda names. Pure logic, no files,
// so tests/plant_look can check it.
namespace PlantLookRules {

constexpr const char* kLookNames[] = { "dead", "autumn", "summer", "winter" };
constexpr uint32_t kLookCount = 4;
constexpr uint32_t kNoLook = ~0u;

inline std::string LayerFile(uint32_t look) {
    return std::string(kLookNames[look < kLookCount ? look : 0]) + ".usda";
}

// Finds the look layer the text names, as "@./dead.usda@".
// Returns kNoLook when it names none or more than one.
// `at` is where the name starts, right after "@./".
inline uint32_t FindLook(const std::string& text, size_t& at) {
    uint32_t found = kNoLook;
    for (uint32_t i = 0; i < kLookCount; ++i) {
        const std::string layer = "@./" + LayerFile(i) + "@";
        for (size_t p = text.find(layer); p != std::string::npos; p = text.find(layer, p + 1)) {
            if (found != kNoLook) return kNoLook;
            found = i;
            at = p + 3;
        }
    }
    return found;
}

// Returns the text with its look layer changed to `look`.
// Returns an empty string when there is nothing to write: the text already names that look, or it does not name exactly
// one. A mod file somebody else wrote stays as it is that way.
inline std::string WithLook(const std::string& text, uint32_t look) {
    size_t at = 0;
    const uint32_t current = FindLook(text, at);
    if (look >= kLookCount || current == kNoLook || current == look) return {};
    std::string out = text;
    out.replace(at, LayerFile(current).size(), LayerFile(look));
    return out;
}

}  // namespace PlantLookRules
