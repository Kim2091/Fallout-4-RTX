#pragma once

// Which OpenPBR layers a material gets from what the running game says about it (docs/materials.md). The table
// (material_table.h) picks a class by the material's template, its environment map and, last, by names. This fills in what
// depends on the material's own pictures and numbers, so it holds for mods too.
// Pure math, no game or Remix types: tests/material_signals checks it.
//
//   cloth, fur, moss (the class has fibres)      a sheen in the colour of its own picture, not white
//   metal (the class says so AND it is drawn     a tint for the edge and, for coloured metal, the face
//          as metal in enough of the picture)
//   any solid surface                            a rough diffuse, as the game's own light has it: 1 - gloss

#include "material_class.h"

#include <algorithm>
#include <cmath>
#include <string>

namespace MaterialSignals {

// What the resolver found. Colours are linear.
struct Signals {
    bool  picturesKnown = false;   // metalColor and metalShare are read
    float metalColor[3] = {};      // mean colour picture where the material is drawn as metal
    float metalShare = 0.0f;       // how much of the picture that is
    bool  clothKnown = false;      // clothColor is read
    float clothColor[3] = {};      // mean colour of the picture, with the palette and the tint
    bool  solid = false;           // an ordinary surface: no skin, hair, eye, water or glass
    bool  glossKnown = false;
    float gloss = 0.0f;            // the game's smoothness: mean of the _s picture's green x fSmoothness
};

// Terrain is shaded from several layers: no one picture says how smooth it is, and all of it is soil, grass or road.
constexpr float kGroundGloss = 0.3f;

struct Switches {
    bool  layers = true;             // [Materials] SurfaceLayers
    float diffuseRoughness = 1.0f;   // [Materials] DiffuseRoughness
};

// A metal by its class. Everything else is not, however it is drawn: bark and boulders have an environment map too.
inline bool IsMetalClass(const std::string& cls) { return cls.compare(0, 6, "metal.") == 0; }

// The F82 tint of OpenPBR is what is left of each channel at 82 degrees, where a colourless metal is already half white.
// Measured gold (0.94 0.78 0.37) keeps about (1.0 0.95 0.75): the ratio to the strongest channel to the power of 0.3.
constexpr float kTintPower = 0.3f;
constexpr float kLeastTint = 0.6f;     // dirt in the picture is no reason for a black rim
constexpr float kColourless = 0.97f;   // less colour than this is not worth the runtime's work
constexpr float kLeastShare = 0.05f;   // less metal than this shows no rim
// A picture darker than the first value says nothing about the metal's colour (chrome is black there), above the second all.
constexpr float kDarkPicture = 0.04f, kClearPicture = 0.15f;

// The tint of rusty, brownish or painted-over metal, from its picture. Only warm hues: blue, green, red and orange are paint.
inline bool MetalTint(const float c[3], float tint[3]) {
    const float top = (std::max)({ c[0], c[1], c[2] });
    if (!(top > kDarkPicture) || !std::isfinite(top) || c[0] < top || c[1] < 0.5f * top || c[2] > c[1] * 1.05f) return false;
    const float t = (std::min)((top - kDarkPicture) / (kClearPicture - kDarkPicture), 1.0f);
    float least = 1.0f;
    for (int i = 0; i < 3; ++i) {
        const float full = (std::clamp)(std::pow((std::max)(c[i] / top, 0.0f), kTintPower), kLeastTint, 1.0f);
        tint[i] = 1.0f + (full - 1.0f) * t;
        least = (std::min)(least, tint[i]);
    }
    return least < kColourless;
}

// Fibres seen from the side are lighter than the cloth, in the same colour: twice as light, never whiter than wool.
constexpr float kFibreLift = 2.0f;
constexpr float kFibreMost = 0.8f;
inline void FibreColor(const float cloth[3], float out[3]) {
    const float top = (std::max)({ cloth[0], cloth[1], cloth[2], 0.0f });
    const float lift = top > 0.0f ? (std::max)((std::min)(kFibreLift, kFibreMost / top), 1.0f) : 1.0f;
    for (int c = 0; c < 3; ++c) out[c] = (std::clamp)(cloth[c] * lift, 0.0f, 1.0f);
}

// Changes the values the table gave for class cls. own: a rule or [material] section of the player or of a mod decided (not
// the base file); then only what it leaves open is filled in, and its class "none" stays empty.
inline void Apply(const Signals& s, const Switches& on, bool own, const std::string& cls, MaterialTable::Layers& layers) {
    using Values = MaterialTable::ClassValues;
    Values& v = layers.values;
    if (!on.layers && !own) {
        v = Values{};
        return;
    }
    const bool closed = own && v.Empty() && !IsMetalClass(cls);

    // Only in a colour that is known (a white film over a dark rug is worse than none), and not where the thing is bare metal.
    if (v.hasFuzz) {
        if (v.fuzzColorMode == Values::FuzzColor::Albedo && s.clothKnown) {
            FibreColor(s.clothColor, v.fuzzColor);
            for (float& c : v.fuzzColor) c = 1.0f + (c - 1.0f) * v.fuzzAlbedoMix;
            v.fuzzColorMode = Values::FuzzColor::Rgb;
        }
        const bool bare = !own && s.picturesKnown && s.metalShare > 0.5f;
        if (bare || v.fuzzColorMode == Values::FuzzColor::Albedo) {
            v.hasFuzz = false;
            v.fuzzWeight = 0.0f;
            v.fuzzColorMode = Values::FuzzColor::White;
        }
    }
    if (closed) return;

    if (IsMetalClass(cls)) {
        const bool drawn = s.picturesKnown && s.metalShare >= kLeastShare;
        if (v.hasMetalTint) {
            // A named metal (brass, copper, gold): the face gets the colour whose tint this is.
            for (int c = 0; c < 3; ++c) layers.metalFace[c] = std::pow((std::max)(v.metalTint[c], 0.0f), 1.0f / kTintPower);
        } else if (drawn) {
            v.hasMetalTint = MetalTint(s.metalColor, v.metalTint);
            for (int c = 0; c < 3; ++c) {
                if (!v.hasMetalTint) v.metalTint[c] = 1.0f;
                layers.metalFace[c] = v.metalTint[c];
            }
        }
        // Without a metal texel the runtime has nothing to tint; the colour of the reflection (metalFace) stays.
        if (!drawn && !own) {
            v.hasMetalTint = false;
            v.metalTint[0] = v.metalTint[1] = v.metalTint[2] = 1.0f;
        }
    }

    if (on.layers && s.solid && s.glossKnown && !v.hasDiffuseRoughness) {
        const float r = (std::clamp)(1.0f - s.gloss, 0.0f, 1.0f) * (std::clamp)(on.diffuseRoughness, 0.0f, 1.0f);
        if (r >= 0.02f) {
            v.hasDiffuseRoughness = true;
            v.diffuseRoughness = r;
        }
    }
}

}  // namespace MaterialSignals
