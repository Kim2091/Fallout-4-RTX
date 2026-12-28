#pragma once

// [Lights] FillLights (docs/LIGHTS.md, "Fill lights"): placed lights that only
// fill or bounce are left out while a real light is near them. Pure data types
// and math, with no game memory access (tests/fill_lights). fill_lights_game.h
// reads the game.

#include "fixture_lights.h"  // Form

#include <cmath>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace FillLights {

using Form = FixtureLights::Form;

// A row of fill_lights_data.inc.
enum class Kind : uint8_t {
    Fill,    // a fill that the flag and gobo rule does not catch
    Anchor,  // a light the rule catches that stays: a lit fixture's only light, or one on a moving node
};

struct Row {
    Form light;
    Kind kind;
};

// What a submitted light is to the cover test.
enum class Class : uint8_t {
    None,         // a real light: always sent, and it covers fills
    Fill,         // left out while a real light covers it
    AmbientOnly,  // the game applies it to the ambient term only: left out with every fill mode
    Anchor,       // a fill that stays, and covers fills like a real light
};

inline const char* ClassName(Class c) {
    switch (c) {
    case Class::Fill:        return "fill";
    case Class::AmbientOnly: return "ambient";
    case Class::Anchor:      return "anchor";
    default:                 return "none";
    }
}

// [Lights] FillLights.
enum Mode : uint32_t {
    kModeKeepAll = 0,  // every light is sent
    kModeCovered = 1,  // fills that a real light covers are left out
    kModeAll     = 2,  // every fill is left out
};

// LIGH DATA flags.
constexpr uint32_t kFlagNonSpecular = 0x8000;
constexpr uint32_t kFlagAmbientOnly = 0x100000;
constexpr uint32_t kRuleFlags = kFlagNonSpecular | kFlagAmbientOnly;

// A real light covers a fill within its own or the fill's radius, at least
// FillLightCoverUnits and at most this far.
constexpr float kCoverMax = 1024.0f;

// True when a gobo texture path names one of the game's bounce-light gobos.
inline bool IsBounceGobo(const char* path) {
    static const char kWord[] = "bouncelightgobo";
    if (!path) return false;
    for (const char* s = path; *s; ++s) {
        size_t i = 0;
        for (; kWord[i]; ++i) {
            char c = s[i];
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
            if (c != kWord[i]) break;
        }
        if (!kWord[i]) return true;
    }
    return false;
}

// The class of a model-less placed light that has no fixture. row is its kind
// in the table, or null. fade is its effective fade.
inline Class Classify(const Kind* row, uint32_t flags, const char* gobo, float fade, float maxFade) {
    if (row && *row == Kind::Anchor) return Class::Anchor;
    const bool tableFill = row && *row == Kind::Fill;
    if (!tableFill && !(flags & kRuleFlags) && !IsBounceGobo(gobo)) return Class::None;
    if (!(fade <= maxFade)) return Class::None;
    return (flags & kFlagAmbientOnly) ? Class::AmbientOnly : Class::Fill;
}

struct Light {
    float pos[3];
    float radius;
    Class cls;
};

struct Counts {
    uint32_t fills = 0;    // Fill and AmbientOnly lights
    uint32_t ambient = 0;  // AmbientOnly lights
    uint32_t anchors = 0;
    uint32_t dropped = 0;  // left out
    uint32_t alone = 0;    // fills kept because no real light covers them
};

// Which lights to leave out: (*drop)[i] is 1 for each. The cover test runs over
// every light that is not a fill, on a grid of kCoverMax cells.
inline Counts Decide(const std::vector<Light>& lights, uint32_t mode, float coverUnits,
                     std::vector<uint8_t>* drop) {
    Counts counts;
    drop->assign(lights.size(), 0);
    const auto isFill = [](Class c) { return c == Class::Fill || c == Class::AmbientOnly; };
    const auto cellOf = [](float v) { return static_cast<int64_t>(std::floor(v / kCoverMax)); };
    const auto keyOf = [](int64_t x, int64_t y, int64_t z) {
        return (static_cast<uint64_t>(x & 0x1FFFFF) << 42) | (static_cast<uint64_t>(y & 0x1FFFFF) << 21) |
               static_cast<uint64_t>(z & 0x1FFFFF);
    };
    std::unordered_map<uint64_t, std::vector<uint32_t>> grid;
    for (uint32_t i = 0; i < lights.size(); ++i) {
        const Light& l = lights[i];
        if (isFill(l.cls)) {
            ++counts.fills;
            if (l.cls == Class::AmbientOnly) ++counts.ambient;
            continue;
        }
        if (l.cls == Class::Anchor) ++counts.anchors;
        if (mode == kModeCovered) {
            grid[keyOf(cellOf(l.pos[0]), cellOf(l.pos[1]), cellOf(l.pos[2]))].push_back(i);
        }
    }
    if (mode == kModeKeepAll) return counts;
    const float minReach = coverUnits < kCoverMax ? coverUnits : kCoverMax;
    for (uint32_t i = 0; i < lights.size(); ++i) {
        const Light& f = lights[i];
        if (!isFill(f.cls)) continue;
        bool covered = mode == kModeAll || f.cls == Class::AmbientOnly;
        const int64_t cx = cellOf(f.pos[0]), cy = cellOf(f.pos[1]), cz = cellOf(f.pos[2]);
        for (int64_t dx = -1; dx <= 1 && !covered; ++dx) {
            for (int64_t dy = -1; dy <= 1 && !covered; ++dy) {
                for (int64_t dz = -1; dz <= 1 && !covered; ++dz) {
                    const auto it = grid.find(keyOf(cx + dx, cy + dy, cz + dz));
                    if (it == grid.end()) continue;
                    for (const uint32_t j : it->second) {
                        const Light& r = lights[j];
                        float reach = f.radius > r.radius ? f.radius : r.radius;
                        if (reach < minReach) reach = minReach;
                        if (reach > kCoverMax) reach = kCoverMax;
                        const float ex = f.pos[0] - r.pos[0], ey = f.pos[1] - r.pos[1],
                                    ez = f.pos[2] - r.pos[2];
                        if (ex * ex + ey * ey + ez * ez <= reach * reach) {
                            covered = true;
                            break;
                        }
                    }
                }
            }
        }
        if (covered) {
            (*drop)[i] = 1;
            ++counts.dropped;
        } else {
            ++counts.alone;
        }
    }
    return counts;
}

}  // namespace FillLights
