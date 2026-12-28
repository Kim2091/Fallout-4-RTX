#pragma once

// ---------------------------------------------------------------------------
// The values a material table class carries (src/material_table.h, format 1).
// Plain data; the resolver copies what it needs into the mesh (WP-T3).
// Roughness values are perceptual. Unset optional fields keep the defaults
// below (coat IOR 1.5, white coat, coat darkening 0, white fuzz).
// ---------------------------------------------------------------------------

#include <cstdint>

namespace MaterialTable {

    struct ClassValues {
        // coat = weight roughness
        bool  hasCoat = false;
        float coatWeight = 0.0f;
        float coatRoughness = 0.0f;
        // ramp = lo hi: coat weight from the base roughness (OpenPBR revision 4)
        bool  hasRamp = false;
        float rampMin = 0.0f;
        float rampMax = 0.0f;
        // coat.noramp: the coat for a runtime without the ramp
        enum class NoRamp : uint8_t {
            Same,     // absent: the same coat, applied uniformly
            Off,      // "none": no coat without the ramp
            Values,   // its own weight and roughness
        };
        NoRamp noRamp = NoRamp::Same;
        float  noRampWeight = 0.0f;
        float  noRampRoughness = 0.0f;
        // coat.ior, coat.color, coat.darkening
        bool  hasCoatIor = false;
        float coatIor = 1.5f;
        bool  hasCoatColor = false;
        float coatColor[3] = { 1.0f, 1.0f, 1.0f };
        bool  hasCoatDarkening = false;
        float coatDarkening = 0.0f;   // FO4's diffuse maps already show the coated look (2026-12-07)
        // fuzz = weight roughness; fuzz.color = r g b | albedo mix
        bool  hasFuzz = false;
        float fuzzWeight = 0.0f;
        float fuzzRoughness = 0.0f;
        enum class FuzzColor : uint8_t {
            White,    // absent
            Rgb,      // fuzzColor
            Albedo,   // white mixed toward the texture's mean colour by fuzzAlbedoMix (material_signals.h)
        };
        FuzzColor fuzzColorMode = FuzzColor::White;
        float     fuzzColor[3] = { 1.0f, 1.0f, 1.0f };
        float     fuzzAlbedoMix = 0.0f;
        // diffuse.roughness
        bool  hasDiffuseRoughness = false;
        float diffuseRoughness = 0.0f;
        // specular = weight [ior] [r g b]
        bool  hasSpecular = false;
        float specularWeight = 1.0f;
        bool  hasSpecularIor = false;
        float specularIor = 1.5f;
        bool  hasSpecularColor = false;
        float specularColor[3] = { 1.0f, 1.0f, 1.0f };
        // metal.tint = r g b (F82 specular colour, sent once the runtime reads it)
        bool  hasMetalTint = false;
        float metalTint[3] = { 1.0f, 1.0f, 1.0f };
        // film = thickness_nm [ior]
        bool  hasFilm = false;
        float filmThickness = 0.0f;
        bool  hasFilmIor = false;
        float filmIor = 1.5f;

        // No field set (class none).
        bool Empty() const {
            return !hasCoat && !hasRamp && noRamp == NoRamp::Same && !hasCoatIor && !hasCoatColor &&
                   !hasCoatDarkening && !hasFuzz && fuzzColorMode == FuzzColor::White && !hasDiffuseRoughness &&
                   !hasSpecular && !hasMetalTint && !hasFilm;
        }

        // The coat a runtime sends: with the ramp the coat (plus the ramp), without it coat.noramp.
        // Returns false when there is no coat.
        bool CoatFor(bool runtimeHasRamp, float& weight, float& roughness) const {
            weight = 0.0f;
            roughness = 0.0f;
            if (!hasCoat) return false;
            if (runtimeHasRamp || noRamp == NoRamp::Same) {
                weight = coatWeight;
                roughness = coatRoughness;
                return true;
            }
            if (noRamp == NoRamp::Off) return false;
            weight = noRampWeight;
            roughness = noRampRoughness;
            return true;
        }
    };

    // What the lighting resolver hands the renderer (ExtractedMesh::layers). The submit copies it into
    // remixapi_MaterialInfoOpenPbrEXT (MaterialLayers::FillOpenPbr) and folds it into the material hash
    // (MaterialLayers::Hash), so materials of different classes never share a handle.
    struct Layers {
        bool        active = false;   // send the OpenPBR struct ([Materials] MaterialTable, opaque lit material)
        ClassValues values;           // empty for class none, an exclusion or no match
        // What a coloured metal reflects seen straight on, times the specular level the material has (material_signals.h).
        // Linear. The resolver folds it into ExtractedMesh::specMetalTint and dielectricF0, which are part of the material key.
        float       metalFace[3] = { 1.0f, 1.0f, 1.0f };
    };

}  // namespace MaterialTable
