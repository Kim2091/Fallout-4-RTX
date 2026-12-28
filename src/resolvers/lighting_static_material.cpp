// Static-lit resolver, part 3 of 5: material-derived shading inputs (_s
// slot filtering, spec-aware roughness floor, per-pixel metalness) and the
// character skin-tier classifier. Moved verbatim from
// lighting_static.cpp.
#include "lighting_static.h"
#include "lighting_static_internal.h"

#include "../bs_extraction.h"
#include "../semantic_capture.h"
#include "../config.h"
#include "../layout/bs_shader_property.h"
#include "f4se/NiObjects.h"
#include "f4se/NiNodes.h"
#include "f4se/BSGeometry.h"
#include "f4se/NiMaterials.h"
#include "f4se/PluginAPI.h"  // _MESSAGE

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <array>
#include <cmath>
#include <cstring>

namespace Resolvers {
namespace detail {

// ---- _s slot filtering + material-aware roughness (2026-09-27) ----
// A lighting material whose texture set has no _s path still carries a
// texture in spSmoothnessSpecMaskTexture: one of the engine's
// DefaultTexture_* singletons (White/Black/Grey/...). Read as a spec/gloss
// map, DefaultTexture_White is G = 1 (roughness 0, a mirror) and R = 1 (full
// metal under SpecMetalMode) -- the "no-_s materials come out chrome" case.
bool IsEngineDefaultTexture(NiTexture* t) {
    if (!t) return false;
    const char* n = t->name.c_str();
    return n && _strnicmp(n, "DefaultTexture", 14) == 0;
}

// The _s texture to use for a material, or nullptr for "no map" (then the
// constant fallback applies). Terrain LOD (BSLightingShaderMaterialLOD-
// Landscape) has diffuse + _msn only and its shader shades no specular, so
// whatever sits in the slot is never what the game shows.
NiTexture* MaterialSpecMap(BSLightingShaderMaterialBase* mat, bool isLodLand) {
    if (!mat) return nullptr;
    NiTexture* t = mat->spSmoothnessSpecMaskTexture;
    if (isLodLand && g_config.lodLandRough) return nullptr;
    if (g_config.ignoreDefaultSpecMap && IsEngineDefaultTexture(t)) return nullptr;
    return t;
}

// [Materials] SpecMetalEnvScale: how much an envmap material reflects is its
// specular level x fEnvmapScale (the engine adds cubemap x mask x scale on top
// of the highlights). Materials with a low specular level and a high scale are
// chrome in the game: pre-war Codsworth's shell is 0.3 x 10. Only ever raises
// the level, so scales below 1 change nothing.
static float EnvReflectionBoost(const BSLightingShaderMaterialBase* mat) {
    if (!g_config.specMetalEnvScale || !mat) return 1.0f;
    auto* m = const_cast<BSLightingShaderMaterialBase*>(mat);
    if (m->GetType() != BSLightingShaderMaterialBase::kType_Envmap) return 1.0f;
    const float s = static_cast<BSLightingShaderMaterialEnvmap*>(m)->fEnvmapScale;
    return (s > 1.0f && s <= 100.0f) ? s : 1.0f;  // NaN / layout drift -> 1
}

// Per-material roughness floor (0..255) for SpecAwareRoughness. FO4:
//   gloss    = _s.G x fSmoothness
//   specular = _s.R x kSpecularColor x fSpecularColorScale
// Remix decodes roughness = max(1 - G, floor) and reflects a fixed ~4%
// Fresnel on dielectrics, so (a) the smoothness scalar becomes the floor
// 1 - fSmoothness (exact for the flat G = 1 maps that failed: FO4 authors
// many _s maps with G = 1 and sets the gloss on the material), and (b) a
// material whose spec level is low -- nearly no highlight in game -- has its
// floor pushed toward SpecAwareRoughMax, since Remix cannot dim its Fresnel.
// Returns 0 when off or not applicable.
uint8_t SpecAwareRoughnessFloor(const BSLightingShaderMaterialBase* mat, float* outSmooth,
                                       float* outLevel) {
    if (!g_config.specAwareRoughness || !mat) return 0;
    float smooth = mat->fSmoothness;
    if (!(smooth >= 0.0f)) smooth = 0.0f;  // NaN-safe
    if (smooth > 1.0f) smooth = 1.0f;      // wet variants author 4.0
    const float c = (std::max)({ mat->kSpecularColor.r, mat->kSpecularColor.g,
                                 mat->kSpecularColor.b });
    float level = mat->fSpecularColorScale * (std::clamp)(c, 0.0f, 1.0f);
    if (!(level >= 0.0f)) level = 0.0f;
    level = (std::min)(level * EnvReflectionBoost(mat), (std::max)(level, 1.0f));
    float floorR = 1.0f - smooth;
    const float thr = g_config.specAwareLevelThreshold;
    if (thr > 0.0f && level < thr) {
        const float t = std::pow(1.0f - level / thr, g_config.specAwareCurve);
        const float target = (std::max)(floorR, g_config.specAwareRoughMax);
        floorR += (target - floorR) * t;
    }
    if (outSmooth) *outSmooth = smooth;
    if (outLevel)  *outLevel  = level;
    floorR = (std::clamp)(floorR, 0.0f, 1.0f);
    return (uint8_t)(floorR * 255.0f + 0.5f);
}

// ---- Per-pixel metalness from the _s map (2026-09) ----
// FO4 _s maps: R = specular level, G = gloss, B unused (see bs_extraction.h
// TexturePostProcess). Content converted from metal/rough keeps its metals as
// "bright/coloured specular over a black diffuse" and its dielectrics near
// #383838 (~0.22, F0 0.04). The runtime turns the R channel into metalness
// with a ramp (SpecMetalLow..SpecMetalHigh on spec x max(spec colour)), an
// albedo gate (texels brighter than SpecMetalAlbedoLumMax stay dielectric:
// FO4 also ships bright specular masks on painted/plastic surfaces), and, for
// metal texels, albedo = spec x spec colour (their F0). Conservative scope:
// by default only kType_Envmap materials -- FO4's "shiny metal" class --
// qualify, and not those whose cubemap is one of the *_Dielectric variants
// (Bethesda's non-metal reflective setup). SpecMetalMode=2 widens it to every
// material with an _s map except skin/hair/face/eye.
void ApplySpecMetal(ExtractedMesh& mesh, BSLightingShaderMaterialBase* mat,
                           bool isFaceGenPart, const char* shapeName, const char* matPath)
{
    mesh.specMetalStrength = 0.0f;
    if (g_config.specMetalMode == 0 || g_config.specMetalStrength <= 0.0f || isFaceGenPart) return;
    const auto type = mat->GetType();
    if (type == BSLightingShaderMaterialBase::kType_Face ||
        type == BSLightingShaderMaterialBase::kType_SkinTint ||
        type == BSLightingShaderMaterialBase::kType_HairTint ||
        type == BSLightingShaderMaterialBase::kType_Eye) return;
    const bool isEnvmap = type == BSLightingShaderMaterialBase::kType_Envmap;
    if (g_config.specMetalMode == 1 && !isEnvmap) return;
    const char* envName = "";
    if (isEnvmap) {
        NiTexture* env = static_cast<BSLightingShaderMaterialEnvmap*>(mat)->spEnvTexture;
        envName = (env && env->name.c_str()) ? env->name.c_str() : "";
        // Not metal: also clear the metal conversion's constant, which
        // metallic = max(constant, per-texel) would otherwise keep.
        if (g_config.specMetalSkipDielectricEnv && NameContainsCI(envName, "dielectric")) {
            mesh.metallicConstant = 0.0f;
            return;
        }
    }

    float tint[3] = { 1.0f, 1.0f, 1.0f };
    if (g_config.specMetalUseSpecColor) {
        float scale = mat->fSpecularColorScale;
        if (!(scale >= 0.0f && scale <= 100.0f)) scale = 1.0f;  // NaN / layout drift
        const float c[3] = { mat->kSpecularColor.r, mat->kSpecularColor.g, mat->kSpecularColor.b };
        float peak = 0.0f;
        for (int i = 0; i < 3; ++i) {
            float v = c[i] * scale;
            if (!(v >= 0.0f)) v = 0.0f;
            tint[i] = v > 1.0f ? 1.0f : v;
            peak = (std::max)(peak, tint[i]);
        }
        if (peak <= 0.0f) {  // specular off: nothing can be metal
            mesh.metallicConstant = 0.0f;
            return;
        }
        // Reflective non-metals with a high scale (hightech glass, eyes, the
        // Pip-Boy screen, waxed floors, wet creature skin) keep their level.
        static const char* const kNotMetal[] = { "glass", "eye", "screen", "floor", "ground",
                                                 "bloodbug", "radstag" };
        bool boost = !mesh.alphaBlendEnabled && !mesh.isGlass;
        for (const char* w : kNotMetal) boost = boost && !NameContainsCI(matPath, w);
        const float level = boost ? (std::min)(1.0f, peak * EnvReflectionBoost(mat)) : peak;
        // The engine tints only the highlights with the specular colour; the
        // cubemap reflection, most of what a metal shows, stays neutral.
        // Taken whole it turned chrome fridges and coffee pots gold.
        const float sat = g_config.specMetalTintSaturation;
        for (float& t : tint) t = level * (1.0f + (t / peak - 1.0f) * sat);
    }

    mesh.specMetalStrength     = g_config.specMetalStrength;
    mesh.specMetalLow          = g_config.specMetalLow;
    mesh.specMetalHigh         = g_config.specMetalHigh;
    mesh.specMetalAlbedoLumMax = g_config.specMetalAlbedoLumMax;
    for (int i = 0; i < 3; ++i) {
        mesh.specMetalTint[i] = g_config.specMetalUseSpecColor ? tint[i] : 0.0f;
    }
    // The per-pixel value supersedes the scalar fSmoothness derivation (which
    // the shader would otherwise use as a floor everywhere on the surface).
    mesh.metallicConstant = 0.0f;

    static std::atomic<int> sLogs{0};
    const int n = sLogs.fetch_add(1, std::memory_order_relaxed);
    if (n < 40) {
        _MESSAGE("FO4RemixPlugin: [SpecMetal] #%d shape=\"%s\" type=%u env=\"%s\" "
                 "specColor=(%.2f,%.2f,%.2f)x%.2f -> tint=(%.2f,%.2f,%.2f) strength=%.2f",
                 n, shapeName ? shapeName : "", (unsigned)type, envName,
                 mat->kSpecularColor.r, mat->kSpecularColor.g, mat->kSpecularColor.b,
                 mat->fSpecularColorScale, mesh.specMetalTint[0], mesh.specMetalTint[1],
                 mesh.specMetalTint[2], mesh.specMetalStrength);
    }
}

static bool ReadTemplateName(const void* prop, char* out, size_t cap) {
    __try {
        const auto* str = reinterpret_cast<const BSFixedString*>(reinterpret_cast<uintptr_t>(prop) +
                                                                 Layout::BSLightingShaderProperty::kRootName);
        const char* s = str->c_str();
        size_t n = 0;
        for (; s && s[n] && n + 1 < cap; ++n) out[n] = s[n];
        out[n] = 0;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out[0] = 0;
        return false;
    }
}

void MaterialTemplateOf(const NiProperty* prop, char* out, size_t cap) {
    out[0] = 0;
    static bool sOff = false;  // game thread only
    if (sOff || !prop) return;
    char leaf[64] = "";
    SemanticCapture::GetLeafClassName(const_cast<NiProperty*>(prop), leaf, sizeof(leaf));
    if (std::strcmp(leaf, "BSLightingShaderProperty") != 0) return;
    const bool read = ReadTemplateName(prop, out, cap);
    if (read && (!out[0] || NameContainsCI(out, ".bgsm") || NameContainsCI(out, ".bgem"))) return;
    // Another game version keeps something else there: go by the other signals.
    sOff = true;
    for (char* c = out; *c; ++c) if ((unsigned char)*c < 32 || (unsigned char)*c > 126) *c = '?';
    _MESSAGE("FO4RemixPlugin: [MatTable] the material's template name reads \"%s\": not used in this session", out);
    out[0] = 0;
}

bool NameContainsCI(const char* hay, const char* needle) {
    if (!hay || !needle || !*needle) return false;
    const size_t n = std::strlen(needle);
    for (const char* p = hay; *p; ++p) {
        size_t i = 0;
        while (i < n && p[i] &&
               std::tolower((unsigned char)p[i]) ==
                   std::tolower((unsigned char)needle[i]))
            ++i;
        if (i == n) return true;
    }
    return false;
}

// True when this drawable hangs off a FaceGen head node -- eyes, lashes,
// brows, mouth, the head itself. Structural, not name-based: every facegen
// part logs p1="BSFaceGenNiNodeSkinned" (2026-07-31 [HeadDiag] run).
//
// Needed because GetType() cannot separate face parts from props in this
// build: the eyeball and its wet overlay both report kType_Envmap (==1), the
// same value the power-armor stands and street lamps use, so the metal/envmap
// conversion was treating eyeballs as painted metal. See the exclusion at the
// kType_Envmap branch below.
// NOTE: "BSFaceGenNiNodeSkinned" is the node's NAME (NiObjectNET::m_name), not
// its RTTI class -- Bethesda names the node after a class. The first cut of this
// compared it against GetLeafClassName and so returned false for every drawable,
// silently disabling both eye fixes (2026-07-31 run: zero "GATE eye wet overlay
// skipped" lines while FemaleEyesHumanWet kept refreshing 59 times). Match on
// the name, and accept an RTTI leaf hit too in case a build reports it there.
bool IsFaceGenPart(const SemanticCapture::DrawableState& state) {
    if (!state.parent1) return false;
    const char* p1Name = static_cast<NiAVObject*>(state.parent1)->m_name.c_str();
    if (NameContainsCI(p1Name, "facegen")) return true;
    char p1Leaf[64] = "";
    SemanticCapture::GetLeafClassName(state.parent1, p1Leaf, sizeof(p1Leaf));
    return NameContainsCI(p1Leaf, "facegen");
}

// ---- [Skin] character tier classification (2026-09-26) ----
// Which calibrated subsurface profile a character part gets
// (ExtractedMesh::skinTier; the research notes). Structural first:
//   - Shader-property flags (merged SLSF1 word at property+0x30): bit 21
//     Skin_Tint and bit 10 Face -- the two bits the technique builder
//     0x142172540 tests as "SkinTint / FaceGen" in its (flags & 0x200410)
//     palette check (the research notes) -- plus
//     bit 17 Eye_Environment_Mapping for eyeballs.
//   - The BSLightingShaderMaterialSkinTint RTTI leaf (bodies, hands, rear
//     head; the same test the tint block uses). GetType() is not used: it
//     drifts in this build (eyeballs report kType_Envmap, hair type 2).
//   - IsFaceGenPart (parent node named BSFaceGenNiNodeSkinned).
// Names only split the FaceGen parts (eyes / wet shell / mouth) and act as a
// fallback for bodies whose flags were not readable. Hair (HairColor LUT,
// HairTint leaf, SLSF1 bit 18 Hair) and decals (bits 26/27) are never skin.
// Alpha-blended parts are dropped at the assignment site (overlays).
uint8_t ClassifySkinTier(BSTriShape* tri, BSLightingShaderMaterialBase* mat,
                                uint64_t propFlags, bool isFaceGenPart, bool isSkinned,
                                const char** why) {
    *why = "";
    if (!isSkinned && !isFaceGenPart) return kSkinTier_None;
    if (propFlags & 0x0C000000ULL) return kSkinTier_None;          // decal / dynamic decal
    const char* name = tri->m_name.c_str() ? tri->m_name.c_str() : "";
    char matLeaf[64] = "";
    if (mat) SemanticCapture::GetLeafClassName(mat, matLeaf, sizeof(matLeaf));
    const NiTexture* lut = nullptr;
    if (mat) lut = mat->spLookupTexture;
    const char* lutName = (lut && lut->name.c_str()) ? lut->name.c_str() : nullptr;
    if (NameContainsCI(lutName, "haircolor") ||
        std::strcmp(matLeaf, "BSLightingShaderMaterialHairTint") == 0 ||
        (propFlags & 0x40000ULL) != 0 ||                           // SLSF1 Hair
        NameContainsCI(name, "hair") || NameContainsCI(name, "brow") ||
        NameContainsCI(name, "beard") || NameContainsCI(name, "lash")) {
        return kSkinTier_None;
    }
    const bool eyeFlag = (propFlags & (1ULL << 17)) != 0;          // Eye_Environment_Mapping
    if (isFaceGenPart && NameContainsCI(name, "eyes") && NameContainsCI(name, "wet")) {
        *why = "facegen eyes wet shell";
        return kSkinTier_Cornea;
    }
    if (eyeFlag || (isFaceGenPart && NameContainsCI(name, "eyes"))) {
        // EyesHumanAO / shadow shells are darkening overlays, not the eyeball.
        if (NameContainsCI(name, "wet") || NameContainsCI(name, "ao") ||
            NameContainsCI(name, "shadow")) {
            return kSkinTier_None;
        }
        *why = eyeFlag ? "eye env flag" : "facegen eyes";
        return kSkinTier_Eye;
    }
    if (isFaceGenPart && (NameContainsCI(name, "mouth") || NameContainsCI(name, "teeth") ||
                          NameContainsCI(name, "tongue"))) {
        *why = "facegen mouth";
        return kSkinTier_Flesh;
    }
    if (std::strcmp(matLeaf, "BSLightingShaderMaterialSkinTint") == 0) {
        *why = "SkinTint material";
        return kSkinTier_Skin;
    }
    if ((propFlags & (1ULL << 21)) != 0) { *why = "Skin_Tint flag"; return kSkinTier_Skin; }
    if ((propFlags & (1ULL << 10)) != 0 && isFaceGenPart) { *why = "Face flag"; return kSkinTier_Skin; }
    static const char* const kSkinNames[] = {
        "headhuman", "basemalebody", "basefemalebody", "basemalehands", "basefemalehands",
        "malehead", "femalehead", "malebody", "femalebody", "malehands", "femalehands" };
    for (const char* k : kSkinNames) {
        if (NameContainsCI(name, k)) { *why = "name"; return kSkinTier_Skin; }
    }
    // Creatures: feral ghouls and super mutants carry neither flag nor the
    // SkinTint class. Name match on skinned parts, minus their gear.
    if (g_config.skinIncludeCreatures && isSkinned &&
        (NameContainsCI(name, "ghoul") || NameContainsCI(name, "mutant"))) {
        static const char* const kGear[] = {
            "armor", "armour", "outfit", "helmet", "hat", "cloth", "weapon", "gore",
            "cap", "eye", "teeth", "mouth", "strap", "belt", "bag", "gun" };
        for (const char* k : kGear) {
            if (NameContainsCI(name, k)) return kSkinTier_None;
        }
        *why = "creature name";
        return kSkinTier_Skin;
    }
    return kSkinTier_None;
}

}  // namespace detail
}  // namespace Resolvers
