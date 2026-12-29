#include "host_settings.h"

#include "alpha_census.h"
#include "asset_keys.h"
#include "bs_extraction.h"
#include "config.h"
#include "game_addresses.h"
#include "plugin_stats.h"
#include "present_hook.h"
#include "remix/remix_c.h"
#include "semantic_capture.h"
#include "window_manager.h"
#include "f4se/PluginAPI.h"  // _MESSAGE

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace {

enum class Kind : uint8_t { Bool, UInt, Float, Enum, Action };

// When a change takes effect.
//   Live    -- g_config is read where it is used, so the next frame/tick.
//   Resolve -- read when an object resolves: new objects immediately,
//              loaded ones after Materials > Re-resolve materials.
//   Restart -- read once at startup; the menu only writes the ini.
enum class Apply : uint8_t { Live, Resolve, Restart };

struct Setting {
    const char* uiSection;
    const char* iniSection;  // null for actions
    const char* iniKey;
    const char* label;
    const char* tooltip;
    Kind  kind;
    Apply apply;
    void* field;             // bool* / uint32_t* / float*; null for actions
    double def, lo, hi, step;
    const char* const* enumLabels;
    uint32_t enumCount;

    remixapi_HostSettingHandle handle = 0;
    double last = 0.0;       // value last applied (or registered)
    bool userMenu = false;   // also shown in the runtime's simple menu, under Game Settings
};

std::mutex s_mutex;
std::vector<Setting> s_settings;
std::atomic<bool> s_ready { false };
PFN_remixapi_RegisterHostSetting       s_register = nullptr;
PFN_remixapi_GetHostSettingsGeneration s_generation = nullptr;
PFN_remixapi_GetHostSettingValue       s_get = nullptr;
PFN_remixapi_SetHostSettingValue       s_set = nullptr;
PFN_remixapi_ClearHostSettings         s_clear = nullptr;
uint64_t s_lastGeneration = 0;

// Statistics rows (PluginStats::Row): read-only single-label ENUMs whose one
// label is the row's text. Re-registering an existing key replaces the label
// in place and keeps the handle; it does not bump the menu generation, and
// Poll never reads these (they are not in s_settings).
struct StatRow {
    remixapi_HostSettingHandle handle = 0;
    std::string text;
};
StatRow s_statRows[PluginStats::kRowCount];

bool RegisterStatRowLocked(int row, const char* text) {
    const char* labels[1] = { text };
    remixapi_HostSettingInfo info = {};
    info.structSize   = sizeof(info);
    info.key          = PluginStats::RowKey(row);
    info.label        = PluginStats::RowLabel(row);
    info.section      = "Statistics";
    info.tooltip      = PluginStats::RowTooltip(row);
    info.type         = REMIXAPI_HOST_SETTING_TYPE_ENUM;
    info.flags        = REMIXAPI_HOST_SETTING_FLAG_READ_ONLY;
    info.enumLabels   = labels;
    info.enumCount    = 1;
    remixapi_HostSettingHandle h = 0;
    if (s_register(&info, &h) != REMIXAPI_ERROR_CODE_SUCCESS || !h) return false;
    s_statRows[row].handle = h;
    s_statRows[row].text = text;
    return true;
}

const char* const kSpecMetalModes[] = {
    "Off", "Envmap materials only", "Every material with an _s map" };
const char* const kPaletteGlossModes[] = {
    "Off", "Shiny metal only (robots, turrets)", "Everything painted from a palette (cars too)" };
const char* const kUiAlphaModes[] = { "Premultiplied", "Straight" };
const char* const kUiGammaModes[] = { "As captured", "Decode sRGB", "Encode sRGB" };
const char* const kLightIntensityModes[] = { "Legacy (fade x 0.1 x radius)", "Engine-matched" };
const char* const kFillLightModes[] = { "All sent", "Covered ones left out", "All left out" };
const char* const kWindowLightModes[] = { "Off (game daylight lights)", "On" };
const char* const kLoadingFadeModes[] = { "Off", "Follow the game", "Plugin's own fade" };
const char* const kPlantLooks[] = { "Dead", "Autumn", "Summer", "Winter" };
const char* const kPipboyPresentations[] = {
    "Both (wrist feed + panel)", "Panel only", "Follow the game (wrist / 2D screen)" };

void AddBool(const char* ui, const char* sec, const char* key, const char* label,
             Apply apply, bool* field, bool def, const char* tip) {
    s_settings.push_back({ ui, sec, key, label, tip, Kind::Bool, apply, field,
                           def ? 1.0 : 0.0, 0.0, 1.0, 0.0, nullptr, 0 });
}

void AddUInt(const char* ui, const char* sec, const char* key, const char* label,
             Apply apply, uint32_t* field, uint32_t def, uint32_t lo, uint32_t hi,
             double step, const char* tip) {
    s_settings.push_back({ ui, sec, key, label, tip, Kind::UInt, apply, field,
                           (double)def, (double)lo, (double)hi, step, nullptr, 0 });
}

void AddFloat(const char* ui, const char* sec, const char* key, const char* label,
              Apply apply, float* field, float def, float lo, float hi, double step,
              const char* tip) {
    s_settings.push_back({ ui, sec, key, label, tip, Kind::Float, apply, field,
                           (double)def, (double)lo, (double)hi, step, nullptr, 0 });
}

void AddEnum(const char* ui, const char* sec, const char* key, const char* label,
             Apply apply, uint32_t* field, uint32_t def, const char* const* labels,
             uint32_t count, const char* tip) {
    s_settings.push_back({ ui, sec, key, label, tip, Kind::Enum, apply, field,
                           (double)def, 0.0, (double)(count - 1), 0.0, labels, count });
}

void AddAction(const char* ui, const char* key, const char* label, const char* tip) {
    s_settings.push_back({ ui, nullptr, key, label, tip, Kind::Action, Apply::Live,
                           nullptr, 0.0, 0.0, 0.0, 0.0, nullptr, 0 });
}

void BuildTable() {
    s_settings.clear();
    PluginConfig& c = g_config;
    const Apply L = Apply::Live, R = Apply::Resolve, S = Apply::Restart;

    // ---- Materials (first: the ones being A/B tested) ----
    const char* M = "Materials";
    AddAction(M, "FO4.Action.ReresolveMaterials", "Re-resolve materials",
        "Rebuild every loaded object so material and texture settings changed here reach "
        "geometry that already resolved. Objects stay drawn and switch to the new material "
        "when it is ready, nearest objects in view first (up to 8 new rebuilds start per "
        "frame inside ResolveBudgetMs; most take two frames). Objects the new settings no "
        "longer draw are removed. Log: [Reresolve], with a 'gen N complete' line at the end.");
    AddBool(M, "Materials", "SpecGlossNative", "Spec/gloss native", R, &c.specGlossNative, true,
        "Hand the _s map to the runtime untouched and declare it spec/gloss on the material "
        "(roughness = 1 - G, optional metalness from R). Off converts it to a roughness map. "
        "Needs a runtime with spec/gloss materials.");
    AddBool(M, "Materials", "SpecMapLegacyChannels", "Legacy _s channels", R, &c.specMapLegacyChannels, false,
        "Converted path only: pre-2026-09 channel choice (gloss from G for BC5, 1 - R otherwise).");
    AddBool(M, "Materials", "GpuTint", "GPU skin/hair tint", R, &c.gpuTint, true,
        "Put skin/hair tints on the material and let the runtime multiply them in, so the untinted "
        "diffuse is imported on the GPU and shared by every tint. Off bakes each tint into its own "
        "CPU-decoded texture copy. Needs a runtime with material albedo tints.");
    AddBool(M, "Materials", "SkinTintSoftLight", "Skin tint as soft light", R, &c.skinTintSoftLight, true,
        "Skin-tinted bodies, hands, the backs of heads and baby Shaun: the game's skin-tint soft light over "
        "the half-bright texture, taken at the skin textures' average colour, which brightens it to the "
        "face's colour (no seam at the neck). Off: Skin tint gain.");
    AddFloat(M, "Materials", "SkinTintGain", "Skin tint gain", R, &c.skinTintGain,
        2.0f, 0.25f, 4.0f, 0.01, "Only with Skin tint soft light off: a plain linear factor on skin-tinted bodies, hands and "
        "the backs of heads (SkinTint materials), whose textures are about half as bright as a FaceGen face. "
        "At 1 those parts render darker than faces.");
    AddBool(M, "Materials", "DielectricSpecular", "Specular level from the material", R, &c.dielectricSpecular, true,
        "Non-metal parts reflect as strongly as the game's specular colour, multiplier and _s map say "
        "(F0 = scale x colour x multiplier x _s red) instead of a fixed 4%. Glossy tiles get their highlights, "
        "hair loses its grey sheen. Faces, skin and eyes keep 4%. Needs Remix API 1.10.");
    AddBool(M, "Materials", "DielectricSpecularDirectOnly", "Specular level: highlights only", R, &c.dielectricSpecularDirectOnly, true,
        "Materials without an environment map: the game draws their specular only as highlights from lights, so their "
        "reflections of the room stay at 4%. Environment-mapped materials keep the full level. Needs the runtime's revision 2.");
    AddBool(M, "Materials", "SpecularOcclusion", "Specular occlusion", R, &c.specularOcclusion, true,
        "Rough ground and foliage lose reflection at shallow angles where their small relief (wood chips, gravel, "
        "leaf litter) would block it: a per-class occlusion value (SpecularOcclusionTerrain, SpecularOcclusionFoliage, "
        "SpecularOcclusionOther) reduces their F0. Needs SpecularFollowsMaterial=1 and Remix API 1.11 and "
        "rtx.specularOcclusion.enable, which the release rtx.conf turns on (off here turns it off).");
    AddBool(M, "Materials", "SurfaceLayers", "Realistic materials", R, &c.surfaceLayers, true,
        "Paint, varnish and wax get a clear layer on top, cloth and fur a soft sheen in their own colour, brass, copper and "
        "gold their colour, and rough surfaces look dry and flat instead of smooth. Read from the game's own materials, so "
        "mods get it too. Off = every surface is the same plain material.");
    AddFloat(M, "Materials", "DiffuseRoughness", "Dry look of rough surfaces", R, &c.diffuseRoughness, 1.0f, 0.0f, 1.0f, 0.05,
        "Concrete, plaster, bare wood and soil look flatter and drier the rougher the game says they are. 1 = as the game "
        "says, 0 = off.");
    AddBool(M, "Materials", "MaterialTable", "Material table (OpenPBR layers)", R, &c.materialTable, true,
        "Opaque lit materials use the runtime's energy-conserving BSDF and take the coat (paint, lacquer, screens), "
        "fuzz (cloth), metal tint and other OpenPBR values their class in Data\\FO4Remix\\Materials\\*.txt gives them. The "
        "release rtx.conf turns that BSDF, its coat and its fuzz on for all materials. "
        "Off = no OpenPBR values, materials as before. Needs a runtime with remixapi_MaterialInfoOpenPbrEXT.");
    AddBool(M, "Materials", "MaterialTableFallback", "Material table: smoothness fallback", R,
        &c.materialTableFallback, true,
        "Materials no table rule names are classified from their own data (_s map, specular flag and level, "
        "smoothness): glossy non-metals get a light coat on their glossy texels only (needs the coat ramp, "
        "OpenPBR revision 4). Never fuzz, never on metal.");
    AddBool(M, "Materials", "MaterialTableLog", "Material table: log", R, &c.materialTableLog, false,
        "Logs one [MatTable] line per new material: class, rule and file:line (or fallback or exclusion), the "
        "values sent and the inputs (texture, material file, mesh, shape, smoothness, specular level, flags).");
    AddFloat(M, "Materials", "DielectricSpecularScale", "Specular level scale", R, &c.dielectricSpecularScale,
        0.18f, 0.0f, 1.0f, 0.005, "F0 at a specular level of 1 (white colour, multiplier 1, _s red 1).");
    AddBool(M, "Materials", "HairColorFromNpc", "Hair colour from NPC", R, &c.hairColorFromNpc, true,
        "Hair, beards and brows take the NPC's hair colour: the row of the HairColor gradient "
        "the game stores in the material, remapped per pixel like other palette materials. "
        "Never a black tint. Off = the old emissive-colour tint (black hair, gray beards). "
        "Log: [Tint] hair.");
    AddBool(M, "Materials", "FaceGenRuntimeTextures", "Per-NPC generated face textures", R,
        &c.faceGenRuntimeTextures, true,
        "NPCs without baked FaceGen (Nick Valentine, generated settlers) get face textures the game "
        "composites at runtime, all named FaceCustomization*. Each NPC now gets its own Remix "
        "texture, captured only after the game finished compositing it, and the head refreshes "
        "when the game redoes it. Off = one shared texture per name (black or wrong faces). "
        "Baked faces are unaffected. Log: [FaceGenRT].");
    AddBool(M, "Materials", "MaterialUvTransform", "Material UV tiling", R,
        &c.materialUvTransform, true,
        "Materials that tile or shift their texture (the stubble, some brick walls and rock trims) "
        "use their own UV scale and offset, as the game draws them. Off = every texture at scale 1 "
        "(the stubble shows as large, sparse dots). Log: [UvTransform].");
    AddBool(M, "Materials", "OpaqueWithoutHoles", "Solid where a texture has no holes", R, &c.opaqueWithoutHoles, true,
        "Many things are marked as having holes in their texture although none of them shows. They are drawn as solid things, "
        "which is less work for the graphics card and looks the same. Off = as the game marks them.");
    AddBool(M, "Materials", "PaletteVertexAlpha", "Palette vertex alpha", R, &c.paletteVertexAlpha, true,
        "Palette materials (hair, beards, painted clutter) fade by their vertex alpha like the game's "
        "shader does, so strand tips and card edges cut out instead of drawing solid between strands. "
        "Off = vertex alpha ignored. Log: [Tint] hair (vtxAlpha=).");
    AddBool(M, "Materials", "PaletteRowsPerPart", "Painted parts keep their own colour", R, &c.paletteRowsPerPart, true,
        "Many painted things share one gray texture, and each part picks its colour from a palette. With this on, every "
        "part of a building or object gets its own colour, as in the game: black trim stays black beside white boards. "
        "Off = the whole piece takes its most common colour, which is wrong for some shopfronts and brick walls. "
        "Log: [PaletteRows].");
    AddBool(M, "Materials", "LitVertexAlpha", "Lit vertex alpha", R, &c.litVertexAlpha, true,
        "Alpha-tested or blended lit meshes with a vertex-colour stream fade by its alpha, as the game's "
        "shader does (leaf piles, moss and grime overlays cut out at their faded edges instead of drawing "
        "solid). Off = vertex alpha ignored outside decals and palette meshes. Log: [LitVertexAlpha].");
    AddBool(M, "Materials", "HairBlendShade", "Blended hair shading", R, &c.hairBlendShade, true,
        "Blended hair (hairlines, HairTint beards, hair parts) darkens the hair colour by the texture's "
        "gray like the game's hair shader (colour x 1.8 x gray), so the gaps between strands are dark. "
        "Off = the flat palette colour. Log: [Tint] hair (hairShade=).");
    AddBool(M, "Materials", "HairCards", "Hair as cutout hair cards", R, &c.hairCards, true,
        "Hair, beards, brows and hairlines (not decal-flagged ones) are cutouts tagged as hair cards: "
        "full-resolution coverage at a distance, both faces traced. A blended one cuts at alpha 128 "
        "instead of blending, which the path tracer showed as dark, smeared strands. "
        "Off = the game's blend. Log: [HairCard].");
    AddBool(M, "Materials", "TranslucentGlass", "Translucent glass", R, &c.translucentGlass, true,
        "Effect-shader glass (windows, bottles, jars, windshields, display cases) is a thin-walled "
        "translucent material: clear with Fresnel reflections, tinted by its color and opacity, both "
        "faces traced, no emission. Off = the game's blended card, which looks milky. Classifier limits "
        "are under Glass. Overrides: Data\\FO4Remix\\GlassOverrides.txt (read once). Log: [Glass].");
    const char* GlassSec = "Glass";
    AddFloat(GlassSec, "Glass", "OpacityMax", "Max facing opacity", R, &c.glassOpacityMax, 0.85f, 0.0f, 1.0f, 0.01,
        "A pane more opaque than this, facing the camera, is frosted or near-opaque and stays as the game draws it.");
    AddFloat(GlassSec, "Glass", "OpacityMaxNamed", "Max facing opacity (glass names)", R, &c.glassOpacityMaxNamed,
        0.95f, 0.0f, 1.0f, 0.01, "The same limit for shapes whose names say glass, window, bottle, jar and the like.");
    AddFloat(GlassSec, "Glass", "EmitMaxAdditive", "Light limit (additive)", R, &c.glassEmitMaxAdditive,
        1.2f, 0.0f, 100.0f, 0.05, "Additive shapes that add more light than this are lights, not glass: color x "
        "color scale x the texture's and the vertices' color and alpha. A lit lantern's globe adds about 0.1, a "
        "light panel 2 or more.");
    AddFloat(GlassSec, "Glass", "EmitMaxBlend", "Light limit (blended)", R, &c.glassEmitMaxBlend,
        1.5f, 0.0f, 100.0f, 0.05, "Alpha-blended shapes with max(color) x scale above this are lights, not glass.");
    AddFloat(GlassSec, "Glass", "CutoutMax", "Max cut-out share", R, &c.glassCutoutMax, 0.10f, 0.0f, 1.0f, 0.01,
        "Shapes whose alpha test removes more than this share of their surface (knocked-out panes) stay as the "
        "game draws them: a translucent material cannot cut holes.");
    AddFloat(GlassSec, "Glass", "Ior", "Glass IOR", R, &c.glassIor, 1.5f, 1.0f, 3.0f, 0.01,
        "Refractive index. Thin walls do not bend rays; it sets the reflection strength.");
    AddBool(GlassSec, "Glass", "DirtyTextures", "Keep dirt on glass", R, &c.glassDirtyTextures, true,
        "Glass whose texture is a dirt or grime texture (the name says dirt, grime or smudge, like the Porta-Diner's "
        "dome) keeps it: the dirt darkens and tints the glass where the texture has it, like old window glass. "
        "Off = perfectly clean glass, which can look like no glass at all.");
    AddBool(GlassSec, "Glass", "DirtLayer", "Dirt is lit", R, &c.glassDirtLayer, true,
        "Dirt on glass (dirty window panes and the glass above) is a thin layer that the room's light falls on, "
        "so grime looks dusty and lit. Off = the dirt only darkens and tints the light going through.");
    AddFloat(GlassSec, "Glass", "DirtStrength", "Dirt strength", R, &c.glassDirtStrength, 1.0f, 0.0f, 8.0f, 0.1,
        "How strongly the dirt on glass shows. 1 = as the game shows it, 2 = twice as visible, 0 = no dirt (the "
        "glass keeps its tint). Window panes keep the stronger dirt they had before.");
    AddBool(GlassSec, "Glass", "Log", "Log rejected candidates", L, &c.glassLog, false,
        "[Glass] lines for blended env-mapped effect shapes the rules reject, with the reason (at most 64). "
        "Classified glass is always logged (at most 64 lines).");
    AddBool(M, "Materials", "DecalFix", "Decal fix", R, &c.decalFix, true,
        "Decals (blood, grime, dynamic decals) are not emissive unless they have a glow map, "
        "additive/premultiplied blends are mapped to plain blending, alpha-tested decals are "
        "blended so the runtime layers them on the surface, and vertex alpha fades them. "
        "Off = old behaviour. Log: [Decal].");
    AddBool("Decals", "Decals", "Enabled", "Blood, bullet holes, puddles and stains", L, &c.projectedDecals, true,
        "Shows the marks the game projects onto surfaces: blood, bullet holes and scorch marks from fights, and the "
        "puddles, moss, rust, stains and leaves placed in the world. Marks on doors and other moving things are not "
        "shown yet.");
    AddUInt("Decals", "Decals", "MaxShown", "Most marks shown at one time", L, &c.projectedDecalsMax, 1500, 50, 8000, 50,
        "The nearest marks are shown first. Lower this if a place with very many of them is slow.");
    AddBool(M, "Materials", "DecalDynamicFlag", "Decal fix: Dynamic_Decal flag", R, &c.decalDynamicFlag, true,
        "Treat a shape with only the Dynamic_Decal flag (bit 27) as a decal. Needs Decal fix.");
    AddBool(M, "Materials", "DecalAlphaTestBlend", "Decal fix: alpha-tested to blended", R,
        &c.decalAlphaTestBlend, true,
        "Alpha-tested-only decals are submitted as blended so the runtime layers them. Needs Decal fix.");
    AddBool(M, "Materials", "DecalBlendRemap", "Decal fix: additive to plain blend", R, &c.decalBlendRemap, true,
        "Additive/premultiplied decal blends become plain alpha/colour blending. Needs Decal fix.");
    AddBool(M, "Materials", "DecalStripEmissive", "Decal fix: no emission", R, &c.decalStripEmissive, true,
        "Decals without a glow map do not emit, nor do the stains and streaks on building walls. Needs Decal fix.");
    AddBool(M, "Materials", "DecalVertexAlpha", "Decal fix: vertex alpha", R, &c.decalVertexAlpha, true,
        "Vertex alpha fades decal edges. Needs Decal fix.");
    AddBool(M, "Materials", "DecalSolidSurfaces", "Solid ground under decal flags", R, &c.decalSolidSurfaces, true,
        "Some ground and building-base meshes carry the game's decal flag but are drawn fully solid (Diamond City's "
        "market ground). They are kept as solid surfaces. Off = they are sent as decals and the ground under them "
        "goes missing in the ray traced picture. Log: [Decal] solid surface.");
    AddBool(M, "Materials", "SeparatePlates", "Keep thin plates in order", R, &c.separatePlates, true,
        "Signs and sheet metal are two plates that face opposite ways and lie in almost the same plane. In places the back "
        "lies a hair in front of the front, which shows as a black patch, or as the plain back over the front. The plates are "
        "moved apart by about a millimetre. Off = they stay as in the game's files. Log: [Plates].");
    AddEnum(M, "Materials", "SpecMetalMode", "Spec metal mode", R, &c.specMetalMode, 1,
        kSpecMetalModes, 3,
        "Per-pixel metalness from the _s red (specular) channel. Needs Spec/gloss native.");
    AddEnum(M, "Materials", "PaletteGloss", "Palette gloss", R, &c.paletteGloss, 1,
        kPaletteGlossModes, 3,
        "The game's paint palettes say how shiny each colour is: bare metal shines, rust does not. "
        "Off = such robots look like mirrors. Needs Spec/gloss native.");
    AddFloat(M, "Materials", "SpecMetalStrength", "Spec metal strength", R, &c.specMetalStrength,
        1.0f, 0.0f, 1.0f, 0.005, "Maximum metalness.");
    AddFloat(M, "Materials", "SpecMetalLow", "Spec metal low", R, &c.specMetalLow,
        0.33f, 0.0f, 1.0f, 0.005, "Spec level (gamma, x spec colour) where metal starts. "
        "High is kept at least 0.07 above it.");
    AddFloat(M, "Materials", "SpecMetalHigh", "Spec metal high", R, &c.specMetalHigh,
        0.67f, 0.0f, 1.0f, 0.005, "Spec level where a texel is fully metal.");
    AddFloat(M, "Materials", "SpecMetalAlbedoLumMax", "Spec metal albedo lum max", R,
        &c.specMetalAlbedoLumMax, 0.6f, 0.0f, 1.0f, 0.005,
        "Albedo luminance (gamma) above which a texel stays dielectric. 1 = no gate.");
    AddBool(M, "Materials", "SpecMetalUseSpecColor", "Spec metal uses spec colour", R,
        &c.specMetalUseSpecColor, true, "Metal texels take spec x kSpecularColor as albedo.");
    AddBool(M, "Materials", "SpecMetalEnvScale", "Chrome follows reflection strength", R,
        &c.specMetalEnvScale, true,
        "Metals the game makes shiny through strong reflections (Codsworth before the war, copper and brass "
        "parts) are chrome here too. Off = they look dark and flat.");
    AddFloat(M, "Materials", "SpecMetalTintSaturation", "Metal tint", R,
        &c.specMetalTintSaturation, 0.25f, 0.0f, 1.0f, 0.05,
        "How much of the highlight colour a metal's reflections take. 0 = neutral, 1 = all of it "
        "(fridges and coffee pots turn gold).");
    AddBool(M, "Materials", "SpecMetalSkipDielectricEnv", "Skip dielectric envmaps", R,
        &c.specMetalSkipDielectricEnv, true,
        "Envmap materials whose cubemap is a \"Dielectric\" one are not metal.");
    AddFloat(M, "Materials", "SpecMetalDirtGlossLow", "Spec metal dirt: gloss low", L,
        &c.specMetalDirtGlossLow, 0.0f, 0.0f, 1.0f, 0.005,
        "Spec-metal texels whose _s gloss (green) is at or below this are dirt: a non-metal with the "
        "diffuse colour and 4% F0. Off while High <= Low. Runtime rtx.opaqueMaterial.specularMetalGlossLow.");
    AddFloat(M, "Materials", "SpecMetalDirtGlossHigh", "Spec metal dirt: gloss high", L,
        &c.specMetalDirtGlossHigh, 0.0f, 0.0f, 1.0f, 0.005,
        "Spec-metal texels with gloss at or above this stay full metal. 0 = off. "
        "Runtime rtx.opaqueMaterial.specularMetalGlossHigh.");
    AddBool(M, "Materials", "RoughnessMapsEnabled", "Roughness maps", R, &c.roughnessMapsEnabled, true,
        "Use _s maps for per-pixel roughness. Off falls back to a roughness constant.");
    AddFloat(M, "Materials", "RoughnessMapFloor", "Roughness map floor", R, &c.roughnessMapFloor,
        0.15f, 0.0f, 1.0f, 0.005, "Floor on _s-derived roughness (decals clamp at >= 0.3).");
    AddBool(M, "Materials", "SpecAwareRoughness", "Material-aware roughness", R, &c.specAwareRoughness, true,
        "FO4 gloss is _s green x the material's smoothness, and its specular is _s red x spec colour x "
        "spec mult; Remix reads only 1 - green. On: roughness is floored at 1 - smoothness and raised "
        "further as the material's spec level (spec mult x spec colour) drops below the threshold. "
        "Fixes concrete/tile/wood that came out as mirrors. Log: [SpecAware].");
    AddFloat(M, "Materials", "SpecAwareLevelThreshold", "Material-aware: spec level threshold", R,
        &c.specAwareLevelThreshold, 0.5f, 0.0f, 4.0f, 0.01,
        "Spec level (spec mult x max spec colour) below which roughness is pushed up. 0 = smoothness only.");
    AddFloat(M, "Materials", "SpecAwareRoughMax", "Material-aware: roughness at no spec", R,
        &c.specAwareRoughMax, 1.0f, 0.0f, 1.0f, 0.005, "Roughness floor for a material with spec level 0.");
    AddFloat(M, "Materials", "SpecAwareCurve", "Material-aware: ramp curve", R, &c.specAwareCurve,
        1.0f, 0.1f, 8.0f, 0.05, "Exponent on the ramp below the threshold. >1 = gentler near the threshold. "
        "Floor mode only (per-texel mode is linear).");
    AddBool(M, "Materials", "SpecAwarePerTexel", "Material-aware: per texel", R, &c.specAwarePerTexel, true,
        "With a runtime reporting spec/gloss version 2: smoothness x green and the spec-level ramp on "
        "_s red x spec level are evaluated per texel (fixes low-red maps like the Red Rocket floor). "
        "Off, or an older runtime: one roughness floor per material.");
    AddFloat(M, "Materials", "SpecAwareGlossExponent", "Material-aware: gloss exponent", R,
        &c.specAwareGlossExponent, 1.0f, 0.5f, 3.0f, 0.05,
        "Per texel only: smoothness = (green x material smoothness)^this. >1 reads mid-gloss maps rougher "
        "(e.g. 1.5: green 0.4 -> roughness 0.75 instead of 0.6). 1 = linear.");
    AddBool(M, "Materials", "DecalMaterialKey", "Decals: own material key", R, &c.decalMaterialKey, true,
        "Decals never share a material/mesh bucket with the surface they sit on. Off = old key (a surface "
        "sharing geometry and material with a decal could be drawn as a decal: see-through holes).");
    AddBool(M, "Materials", "IgnoreDefaultSpecMap", "Ignore engine default _s", R, &c.ignoreDefaultSpecMap, true,
        "A material without an _s map carries the engine's DefaultTexture_* in that slot (white = mirror "
        "and full metal). Treat it as no map and use the no-_s roughness.");
    AddFloat(M, "Materials", "NoSpecMapRoughness", "No-_s roughness", R, &c.noSpecMapRoughness,
        0.8f, 0.0f, 1.0f, 0.005, "Roughness constant for materials without an _s map.");
    AddBool(M, "Materials", "LodLandRough", "Terrain LOD rough", R, &c.lodLandRough, true,
        "Distant terrain (LOD landscape) has no _s map and no specular in game: give it a flat rough "
        "constant instead of whatever sits in its _s slot.");
    AddFloat(M, "Materials", "LodLandRoughness", "Terrain LOD roughness", R, &c.lodLandRoughness,
        0.9f, 0.0f, 1.0f, 0.005, "Roughness of distant terrain.");
    AddBool(M, "Materials", "MetalConversionEnabled", "Metal conversion", R, &c.metalConversionEnabled, true,
        "kType_Envmap materials: classification + hue-preserving albedo luminance floor "
        "(recovers the near-black FO4 metals).");
    AddBool(M, "Materials", "WetFilmOverlays", "Wet film overlays", R, &c.wetFilmOverlays, true,
        "Blended decals with an envmap lighting material whose texture is water (shower water "
        "drops, wet streaks: the texture's file name holds water, wet, drips, puddle, pond or "
        "raindrop), or that have no colour texture of their own (gloss-only layers), are clear "
        "water films: dielectric, roughness from their gloss only, no metal conversion or albedo "
        "floor. Other glossy decals (painted numbers, armour decals) stay decals.");
    AddBool(M, "Materials", "MetalMetallicEnabled", "Metal: derived metallic", R, &c.metalMetallicEnabled, false,
        "Apply the metallic constant derived from fSmoothness.");
    AddBool(M, "Materials", "MetalRoughnessEnabled", "Metal: derived roughness", R, &c.metalRoughnessEnabled, false,
        "Apply the roughness constant derived from fSmoothness.");
    AddFloat(M, "Materials", "MetalMetallic", "Metal metallic", R, &c.metalMetallic,
        0.85f, 0.0f, 1.0f, 0.005, "Metallic at fSmoothness = 1 (0.2x of this at 0).");
    AddFloat(M, "Materials", "MetalAlbedoLumFloor", "Metal albedo lum floor", R, &c.metalAlbedoLumFloor,
        0.0f, 0.0f, 1.0f, 0.005, "Minimum diffuse luminance for envmap materials. It lifts "
        "dark dielectric texels too and forces the diffuse onto the CPU path. 0 = off.");
    AddBool(M, "Materials", "VertexColors", "Vertex colours", L, &c.vertexColorsEnabled, true,
        "Multiply albedo by the mesh's vertex colours (baked AO, dirt, tints) as the game does.");
    AddFloat(M, "Materials", "MetalMinRoughness", "Metal min roughness", R, &c.metalMinRoughness,
        0.15f, 0.0f, 1.0f, 0.005, "Floor on (1 - fSmoothness) so metals are not mirrors.");
    AddBool(M, "Materials", "TextureUpgradeOnApproach", "Texture upgrade on approach", R,
        &c.textureUpgradeOnApproach, false,
        "Poll submitted objects and re-resolve them when the engine streams a sharper mip in. "
        "Costs release/re-resolve churn while moving. The poll starts at once; textures "
        "extracted before the change keep their name-only cache key.");
    AddBool(M, "Materials", "InPlaceTextureUpgrade", "In-place texture upgrade", R,
        &c.inPlaceTextureUpgrade, true,
        "GPU-imported textures get one Remix handle per texture name + variant; when the engine "
        "streams a different mip set in, the handle is re-pointed at it in place (no release, "
        "re-resolve, new material or BLAS). Needs a runtime with remixapi_ReplaceD3D11TextureEx "
        "(dev menu: Host Integration (API) > Replace Imported Textures In Place). Off = one "
        "handle per engine texture object, as before.");
    AddBool(M, "Materials", "TextureStreamUpgrade", "Streamed texture upgrade", L,
        &c.textureStreamUpgrade, true,
        "When the engine streams a sharper mip set in for a texture the plugin captured blurry, "
        "upgrade just that texture in the existing Remix handle (GPU imports re-pointed, CPU "
        "textures re-read + decoded in the background). No object is released or re-resolved. "
        "Needs remixapi_ReplaceD3D11TextureEx. Textures captured before it was switched on are "
        "not tracked. Log: [TexUpgrade] stream.");
    AddUInt(M, "Materials", "TextureStreamUpgradeMiB", "Streamed upgrade MiB per frame", L,
        &c.textureStreamUpgradeMiB, 16, 1, 256, 1,
        "Source texture bytes the streamed upgrade may start reading back per frame (one "
        "upgrade always may start).");
    AddFloat(M, "Materials", "TextureStreamUpgradeMs", "Streamed upgrade ms per frame", L,
        &c.textureStreamUpgradeMs, 0.5f, 0.05f, 10.0f, 0.05,
        "Game-thread time the streamed upgrade scan and hand-off may use per frame.");
    AddUInt(M, "Materials", "TextureStreamReleaseFrames", "Streamed texture release frames", L,
        &c.textureStreamReleaseFrames, 300, 0, 100000, 10,
        "When the engine moves an imported texture to another resource of the same or a smaller size "
        "(it streamed the sharp mips out, or loaded the texture again), the Remix handle follows it "
        "after this many frames, so Remix does not keep the old image alive next to the engine's. "
        "Under runtime VRAM pressure it follows after 30 frames. 0 = keep the largest image forever.");
    AddBool(M, "Materials", "KeepSharpCutouts", "Keep tree and fence textures sharp", L,
        &c.keepSharpCutouts, true,
        "Branches, leaves, fences and other textures with see-through parts keep the sharpest version the "
        "game has loaded while they are in use. Off, they turn blurry whenever the game switches to a "
        "smaller version. Released when video memory runs low.");
    AddBool(M, "Materials", "PerInstanceMaterial", "Per-instance materials (shared geometry)", R,
        &c.perInstanceMaterial, false,
        "Plain static objects (not merged/precombined, not skinned, not water) key their mesh by "
        "geometry only and pass the material per instance, so one mesh, geometry copy and BLAS "
        "serve every material variant. Needs a runtime with "
        "remixapi_GetInstanceMaterialOverrideVersion (dev menu: Host Integration (API) > Share "
        "Geometry/BLAS Across Instance Material Overrides). Applies to objects resolved after "
        "the change. Log: [MatOverride].");
    AddBool(M, "Materials", "EyeWetOverlay", "Eye wet overlay", R, &c.eyeWetOverlay, false,
        "Submit the eye \"wet\" shell (films over the iris when path traced).");
    // ---- Skin (character subsurface scattering, the research notes) ----
    const char* SkinSec = "Skin";
    AddBool(SkinSec, "Skin", "Enabled", "Skin subsurface scattering", R, &c.skinEnabled, false,
        "Skin, mouth interior and eyeballs of characters get Remix's diffusion-profile subsurface "
        "scattering, with the albedo (and its skin tint) as the transmittance texture; the eye wet "
        "shell becomes a thin translucent cornea. Off = plain opaque materials as before. Then "
        "press Materials > Re-resolve materials. Log: [Skin].");
    AddBool(SkinSec, "Skin", "SeamFix", "Seam fix (accept any SSS material)", L, &c.skinSeamFix, true,
        "While skin SSS is on, set rtx.subsurface.acceptAnySubsurfaceHit so scatter samples may cross "
        "from head to body to hands (separate materials) instead of leaving dark seams at the "
        "boundaries. Needs a runtime with that option (fo4/skin-sss).");
    AddBool(SkinSec, "Skin", "IncludeCreatures", "Include creatures", R, &c.skinIncludeCreatures, true,
        "Also treat feral ghoul and super mutant bodies as skin (by mesh name; they carry no "
        "skin-tint or face flag). Human and humanoid-ghoul NPCs are skin either way.");
    AddBool(SkinSec, "Skin", "Cornea", "Cornea shell", R, &c.skinCornea, true,
        "Submit the EyesHumanWet shell as a thin-walled translucent cornea (it carries the eye's wet "
        "highlight) and make the eyeball under it fully matte. Off = shell skipped (as with "
        "Materials > Eye wet overlay off) and the eyeball keeps its own specular.");
    AddFloat(SkinSec, "Skin", "RadiusMultiplier", "Radius multiplier (all tiers)", R, &c.skinRadiusMultiplier,
        1.0f, 0.0f, 20.0f, 0.05,
        "Scales skin, flesh and eye radius together so their ratios hold. 0 disables the scatter.");
    AddFloat(SkinSec, "Skin", "SkinRadiusScale", "Skin radius scale", R, &c.skinRadiusScale,
        15.4f, 0.0f, 500.0f, 0.1,
        "Remix subsurface_radius_scale for skin. Remix treats 1 world unit as 1 cm; FO4 units are "
        "1.4286 cm, so the calibrated 22 (~2.2 mm) becomes 22 x 0.7 = 15.4.");
    AddFloat(SkinSec, "Skin", "FleshRadiusScale", "Mouth/teeth radius scale", R, &c.skinFleshRadiusScale,
        4.2f, 0.0f, 500.0f, 0.1, "Interior flesh (mouth, tongue, teeth): calibrated 6 x 0.7.");
    AddFloat(SkinSec, "Skin", "EyeRadiusScale", "Eyeball radius scale", R, &c.skinEyeRadiusScale,
        1.05f, 0.0f, 500.0f, 0.05, "Eyeball: calibrated 1.5 x 0.7. Larger washes out the iris.");
    AddFloat(SkinSec, "Skin", "RadiusColorR", "Radius colour R", R, &c.skinRadiusColor[0], 1.0f, 0.0f, 1.0f, 0.01,
        "Per-channel scatter distance (not a tint): red travels farthest.");
    AddFloat(SkinSec, "Skin", "RadiusColorG", "Radius colour G", R, &c.skinRadiusColor[1], 0.4f, 0.0f, 1.0f, 0.01,
        "Per-channel scatter distance, green.");
    AddFloat(SkinSec, "Skin", "RadiusColorB", "Radius colour B", R, &c.skinRadiusColor[2], 0.2f, 0.0f, 1.0f, 0.01,
        "Per-channel scatter distance, blue. A flat white radius looks waxy.");
    AddFloat(SkinSec, "Skin", "MaxSampleRadius", "Max sample radius", R, &c.skinMaxSampleRadius,
        0.142857f, 0.0f, 1.0f, 0.01,
        "subsurface_max_sample_radius in metres (0..1, x 100 x rtx.sceneScale). 0.142857 = 10 FO4 units at "
        "rtx.sceneScale 0.7, the cap the skin was tuned with. Must be above 0 "
        "or SSS never engages; lower it if scatter picks up nearby geometry (hair, hat brims).");
    AddFloat(SkinSec, "Skin", "CorneaThickness", "Cornea thickness (units)", R, &c.skinCorneaThickness,
        0.028f, 0.0f, 10.0f, 0.001, "Thin-wall thickness in FO4 units: 0.04 cm = 0.028 units.");
    AddFloat(SkinSec, "Skin", "CorneaIor", "Cornea IOR", R, &c.skinCorneaIor, 1.4f, 1.0f, 3.0f, 0.01,
        "Refractive index of the cornea shell.");
    // ---- Displacement (height maps for parallax displacement, heightmaps.h) ----
    const char* DispSec = "Displacement";
    AddBool(DispSec, "Displacement", "Enabled", "Height maps", R, &c.heightmapsEnabled, true,
        "Give materials that have a height map Remix parallax displacement. The plugin reads the map "
        "itself (loose files, then BA2 archives). Materials without one are unchanged. Then press "
        "Materials > Re-resolve materials. Needs rtx.displacement.mode above 0. Log: [Height].");
    AddBool(DispSec, "Displacement", "Sidecars", "Sidecar files (<diffuse>_h.dds)", R, &c.heightmapSidecars, true,
        "Look for <diffuse base>_h.dds next to the diffuse texture: wall_d.dds -> wall_h.dds. Only files of mods count.");
    AddBool(DispSec, "Displacement", "MaterialSlots", "Material height slots", R, &c.heightmapMaterialSlots, true,
        "Use a height texture the material names: a parallax material's height texture, the BGSM "
        "displacement texture, or texture set slot 3 (not on grayscale-palette materials). These win "
        "over the sidecar file.");
    AddFloat(DispSec, "Displacement", "DisplaceIn", "Inward depth", R, &c.displaceIn, 0.05f, 0.0f, 1.0f, 0.005,
        "Remix displace_in: the deepest point as a ratio of the texture's world width (0.05: a texture "
        "shown 1 m wide is at most 5 cm deep). 0.05 is the Remix material default. Scaled live by "
        "rtx.displacement.displacementFactor.");
    AddFloat(DispSec, "Displacement", "DisplaceOut", "Outward height", R, &c.displaceOut, 0.0f, 0.0f, 1.0f, 0.005,
        "Remix displace_out: how far white rises above the surface, as for the inward depth. 0 keeps "
        "the relief inside the surface, so silhouettes do not change.");
    AddBool(DispSec, "Displacement", "LogMaterials", "Log material slots", L, &c.heightmapLogMaterials, false,
        "Log the texture set slots and BGSM texture lists of the first 64 materials ([Height] lines), to "
        "check where a mod's height map is named.");

    AddUInt(M, "Materials", "MaxTextureDimension", "Max texture dimension", S, &c.maxTextureDimension,
        2048, 0, 16384, 16, "Longest texture edge extracted; larger textures use a smaller mip. "
        "0 = uncapped. Not part of every cache key, so it needs a restart.");
    AddBool(M, "Materials", "DiskTextureCache", "Disk texture cache", L, &c.diskTextureCache, true,
        "Stream converted texture chains from %LOCALAPPDATA%\\FO4Remix\\texcache. "
        "A texture whose file changed is converted anew.");
    AddUInt(M, "Materials", "DiskTextureCacheGiB", "Disk texture cache GiB", S, &c.diskTextureCacheGiB,
        8, 0, 1024, 1, "Size cap of the disk texture cache, checked once per session.");

    // ---- Performance ----
    const char* P = "Performance";
    AddBool(P, "Performance", "RetainedInstances", "Retained instances", L, &c.retainedInstances, true,
        "Register static draws once and replay them with one call per frame. Off "
        "unregisters them and draws every bucket with DrawInstance.");
    AddBool(P, "Performance", "RetainSkinned", "Keep trees and people registered", L, &c.retainSkinned, false,
        "Trees, people and creatures are registered once, and their pose is sent again only when the "
        "game moved them. Saves time in woods, where most trees stand still. New, so off for now. "
        "Needs Retained instances.");
    AddBool(P, "Performance", "DirtyDrivenScene", "Dirty-driven scene", L, &c.dirtyDrivenScene, true,
        "Rebuild a static draw only when it changed (added, removed, moved) instead of every "
        "draw every frame. Needs Retained instances and Keep retained when culled. Off "
        "rebuilds the whole scene every frame.");
    AddUInt(P, "Performance", "DirtySceneVerifyFrames", "Dirty-scene verify period", L,
        &c.dirtySceneVerifyFrames, 1800, 0, 100000, 60,
        "Frames between self-checks of the dirty-driven scene (log: [Scene] verify). "
        "0 = off.");
    AddUInt(P, "Performance", "DirtySceneVerifySlices", "Dirty-scene verify slices (frames)", L,
        &c.dirtySceneVerifySlices, 30, 1, 600, 1,
        "Spread each dirty-scene self-check over this many frames instead of re-sending "
        "every static draw in one frame (a 12-25 ms hitch every verify period). "
        "1 = the old single-frame check.");
    AddUInt(P, "Performance", "RetainedDestroyBatchFrames", "Batch retained destroys (frames)", L,
        &c.retainedDestroyBatchFrames, 30, 0, 600, 1,
        "Objects that left the world (cell unload, destroyed, picked up) are hidden the same "
        "frame and unregistered together within this many frames. "
        "0 = unregister after the 300-frame idle window.");
    AddFloat(P, "Performance", "PoseDeadband", "Pose deadband (units)", L, &c.poseDeadband,
        0.01f, 0.0f, 16.0f, 0.001,
        "Ignore pose changes smaller than this (translation, game units; rotation 1/1000 of "
        "it) so float noise on objects at rest never reads as a move. Slow motion still "
        "accumulates. 0 = any bit change is a move.");
    AddUInt(P, "Performance", "ReadbackStagingPoolMiB", "Readback staging pool MiB", L,
        &c.readbackStagingPoolMiB, 64, 0, 4096, 8,
        "Reuse finished texture-readback staging textures (same size and format) and "
        "merge-slice staging buffers (same size class) instead of creating one per "
        "readback. Budget per pool. 0 = off.");
    AddBool(P, "Performance", "FenceOverlayReadback", "Fence HUD readback", L,
        &c.fenceOverlayReadback, true,
        "CPU HUD overlay path: map a readback slot only after the GPU finished its copy, "
        "so the map never waits for the Remix thread. Off = map with DO_NOT_WAIT only.");
    AddBool(P, "Performance", "RespondToMemoryPressure", "Respond to runtime VRAM pressure", L,
        &c.respondToMemoryPressure, true,
        "When the runtime's VRAM budget has used its own levers and asks for help, park "
        "far objects (beyond the distance below, furthest first, by distance only) until "
        "it reports no pressure. Needs a runtime with remixapi_GetMemoryPressure.");
    AddFloat(P, "Performance", "MemoryPressureMinDistance", "Memory pressure: min distance", L,
        &c.memoryPressureMinDistance, 12288.0f, 0.0f, 1000000.0f, 256.0,
        "Only objects farther than this (game units; 4096 = one cell) are parked when the "
        "runtime asks. They return within 90% of it.");
    AddUInt(P, "Performance", "MemoryPressureBatch", "Memory pressure: objects per sweep", L,
        &c.memoryPressureBatch, 128, 1, 4096, 16,
        "How many objects one sweep (every 60 frames) parks while the runtime asks.");
    AddUInt(P, "Performance", "ResolveVramGatePct", "Pause resolves above VRAM %", L,
        &c.resolveVramGatePct, 100, 0, 200, 1,
        "Stop resolving new objects while VRAM pressure (driver usage minus free space "
        "inside the allocator's chunks) is above this percent of the driver budget. The runtime "
        "makes room by itself from 90% on, but only while it draws: until the picture has been up "
        "for 30 seconds the limit is 15% higher. "
        "Logged as [SemCapture] VRAM resolve gate ON/OFF. 0 = never pause.");
    AddBool(P, "Performance", "ResetOnLoadingMenu", "Reset scene on loading screens", L,
        &c.resetOnLoadingMenu, true,
        "Drop every tracked object when a loading screen opens (load doors, fast travel), "
        "as a save load does. Off leaves the previous cells drawing until they age out.");
    AddBool(P, "Performance", "IncrementalResolveScan", "Incremental resolve scan", L,
        &c.incrementalResolveScan, true,
        "Each frame the resolve loop looks only at objects that can have work (waiting to "
        "resolve, pending rebuilds, live textures) plus the 1/64 of the rest whose poll "
        "slot is due, not at every tracked object. Same result. Off = scan everything "
        "every frame (old). [PluginPhase] tick.resolve.scan.");
    AddBool(P, "Performance", "FastLodSnapshots", "Fast LOD snapshots", L,
        &c.fastLodSnapshots, true,
        "Build the per-frame LOD chunk age and hidden lists in one pass over a cached chunk "
        "list instead of two lookups per chunk. Same result. Off = old path. "
        "[PluginPhase] onFrame.snap.lod.");
    AddBool(P, "Performance", "RetainedIncrementalBookkeeping", "Incremental retained bookkeeping", L,
        &c.retainedIncrementalBookkeeping, true,
        "Each frame, check only the retained draws that are not held by an unchanged static "
        "bucket, instead of all of them. Same result. Off = walk every registration every "
        "frame (old). [PluginPhase] onFrame.draw.retained.");
    AddUInt(P, "Performance", "LruStampFrames", "LRU stamp period (frames)", L,
        &c.lruStampFrames, 16, 1, 60, 1,
        "A drawn object refreshes its material and textures' last-used frame at most this "
        "often (the LRU keeps them for 75-600 frames). 1 = every frame (old). "
        "[PluginPhase] onFrame.draw.writeback.");
    AddBool(P, "Performance", "GpuImportMaterialMaps", "GPU-import material maps", S,
        &c.gpuImportMaterialMaps, true,
        "Import emissive, normal and smoothness maps straight from the game's GPU textures "
        "(runtime decodes them). The import choice is not part of the texture cache key, so "
        "already-extracted textures keep their path until restart.");
    AddAction(P, "FO4.Action.ToggleRasterView", "Switch between Remix and the game's raster",
        "Show the game's own raster frame instead of the Remix output, or go back, for "
        "before/after comparisons. Same as [Window] RasterToggleHotkey (default F10). While the "
        "raster view shows, ray tracing is off (rtx.enableRaytracing) and the game's shadows, "
        "settings and HUD are its own; the Remix scene stays loaded. Ignored outside the world. "
        "Log: [RasterView].");
    AddBool(P, "Performance", "SuppressGameRaster", "Suppress game raster", L, &c.suppressGameRaster, true,
        "Skip the game's own scene draws (the UI phase and occlusion queries still run). "
        "Wants Overlay > HUD overlay on, or no UI is visible.");
    AddBool(P, "Performance", "SuppressGameCompute", "Suppress game compute", L,
        &c.suppressGameCompute, true,
        "With Suppress game raster, also skip the game's compute dispatches (lighting, AO, "
        "god rays, post). UI-phase and occlusion-scope work still runs. The hook installs "
        "at startup when Suppress game raster is on.");
    AddBool(P, "Performance", "RasterSuppressFailSafe", "Fail-safe raster suppression", L,
        &c.rasterSuppressFailSafe, true,
        "While the Remix output is latched on, suppress the game's scene even when the UI "
        "render target is unknown (UI comes from the Scaleform scene scope and UI-target "
        "binds), clear the backbuffer when Remix skips a frame, and self-heal a scene leak. "
        "Off = the old behaviour (suppression dormant until UI detection) for A/B tests.");
    AddBool(P, "Performance", "SuppressBackbufferComposite", "Suppress backbuffer composite", L,
        &c.suppressBackbufferComposite, true,
        "With Suppress game raster, also skip the final composite onto the game backbuffer. "
        "Turn off if save thumbnails matter.");
    AddBool(P, "Performance", "UiKeepLockWhileHidden", "Keep UI RT lock while UI is hidden", L,
        &c.uiKeepLockWhileHidden, true,
        "While no UI is drawn at all (console tm), do not count the quiet time towards "
        "dropping the interface render target. Off: after ~5 s hidden the lock drops and the "
        "HUD only comes back once the RT is bound again (or a pause menu clears it).");
    AddBool(P, "Performance", "UiRelockOnPreviousRT", "Re-lock previous UI RT after loads", L,
        &c.uiRelockOnPreviousRT, true,
        "After a load or a quiet HUD, re-detect the interface render target as soon as the "
        "previous one is bound again, instead of waiting for the engine to clear it (which "
        "it rarely does in gameplay). Until then Suppress game raster is dormant.");
    AddBool(P, "Performance", "RasterGateLatch", "Keep Remix output on in-world (raster gate latch)", L,
        &c.rasterGateLatch, true,
        "Once Remix has shown a valid frame in the world, keep the Remix output (and raster "
        "suppression) on until a loading screen, the main menu, a missing player camera or a "
        "failed Remix submit. Frames with no scene mesh (VATS, VRAM resolve gate, load resets) "
        "no longer hand the screen back to the game's own renderer. Off: the old per-frame "
        "decision. Each switch logs a [RasterGate] line with its reason.");
    AddBool(P, "Performance", "BatchedMirrorBase", "Batched mirror base", L, &c.batchedMirrorBase, true,
        "Hoist the X/Y-swap reflection into batched base transforms so instanced batches "
        "face the same way as single draws.");
    AddFloat(P, "Performance", "ResolveBudgetMs", "Resolve budget (ms)", L, &c.resolveBudgetMs,
        3.0f, 0.0f, 100.0f, 0.05, "Per-tick time budget for resolving geometry. 0 = unbounded.");
    AddFloat(P, "Performance", "ResolveSlowLogMs", "Log resolves slower than (ms)", L, &c.resolveSlowLogMs,
        5.0f, 0.0f, 1000.0f, 0.5,
        "Log a per-step time breakdown for any single resolve that holds the game thread "
        "longer than this. 0 = off.");
    AddUInt(P, "Performance", "MaxUploadMiBPerTick", "Max upload MiB per tick", L, &c.maxUploadMiBPerTick,
        48, 0, 4096, 1, "Cap on bytes handed to the runtime per tick. 0 = uncapped.");
    AddFloat(P, "Performance", "SceneOpsBudgetMs", "Scene-op budget per frame (ms)", L,
        &c.sceneOpsBudgetMs, 4.0f, 0.0f, 100.0f, 0.25,
        "Time budget for creating/replacing/releasing queued objects at the start of each "
        "frame; the rest waits for the next frame, in order. Stops texture-upgrade bursts "
        "from stretching several frames in a row. 0 = no time budget (byte cap only).");
    AddBool(P, "Performance", "ReadbackFenceAfterPresent", "Fence texture readbacks after Present", L,
        &c.readbackFenceAfterPresent, true,
        "Mark finished texture readbacks right after the game's Present instead of mid-frame, "
        "where the marker forces a D3D11 flush that can block the game thread for a whole "
        "GPU frame. Off = the old mid-frame fence.");
    AddUInt(P, "Performance", "MaxPendingTextureReadbacks", "Max pending texture readbacks", L,
        &c.maxPendingTextureReadbacks, 256, 0, 4096, 1,
        "Concurrent async texture readbacks. 0 = built-in default (256).");
    AddUInt(P, "Performance", "CpuTextureCacheMiB", "CPU texture cache MiB", L, &c.cpuTextureCacheMiB,
        1024, 0, 65536, 16, "Soft budget of the decoded-texture cache. 0 = unbounded.");
    AddBool(P, "Performance", "GpuInstancing", "GPU instancing", S, &c.gpuInstancingEnabled, true,
        "Share mesh handles across identical drawables and batch them. Changes cache keys, "
        "so it only applies at startup.");
    AddUInt(P, "Performance", "DecodeWorkerPercent", "Decode worker %", S, &c.decodeWorkerPercent,
        25, 1, 100, 1, "Share of logical cores for the texture decode pool (created once).");
    AddUInt(P, "Performance", "DecodeWorkerMax", "Decode worker max", S, &c.decodeWorkerMax,
        4, 0, 64, 1, "Ceiling on decode workers. 0 = no cap.");
    AddBool(P, "Performance", "AsyncMeshParse", "Async mesh parse", S, &c.asyncMeshParse, true,
        "Parse meshes and bake merge chunks on worker threads.");
    AddBool(P, "Performance", "VNextMeshes", "Meshes from engine buffers", L, &c.vnextMeshes, true,
        "Create static meshes from the engine's own vertex layout (Remix API 1.2+), decoded on "
        "the GPU. Off = the 64-byte vertex path. Applies to meshes created after the change.");
    AddBool(P, "Performance", "VNextTextures", "Textures as stored", L, &c.vnextTextures, true,
        "Upload BC1 cutouts, BC2, BC4 and smoothness/normal maps in the engine's own block "
        "format (Remix API 1.6+) instead of decoding them to RGBA8 on the CPU. With API 1.7 "
        "the runtime also makes palette, luminance-alpha and metal-floor albedos on the GPU. "
        "Applies to textures extracted after the change.");

    // ---- Game side (engine render-pass skips) ----
    const char* Gs = "Game side";
    AddBool(Gs, "GameSide", "SkipSunShadows", "Skip sun shadow maps", L,
        &c.gameSideSkipSunShadows, true,
        "Tell the game the sun casts no shadow this frame: no cascade fitting, caster culls, "
        "cascade or focus-shadow draws, god-ray volume or shadow visibility query. Only while "
        "the game's own raster is suppressed. Objects the game only saw through the sun's "
        "shadow cull stop refreshing; watch for pop-in off screen.");
    AddBool(Gs, "GameSide", "SkipLocalShadows", "Skip local shadow maps", L,
        &c.gameSideSkipLocalShadows, true,
        "Tell the game each shadow-casting point and spot light casts nothing this frame: no "
        "fitting, caster cull or shadow-map draws for them.");
    AddBool(Gs, "GameSide", "SkipRainRoofMap", "Skip the game's rain roof map", L,
        &c.gameSideSkipRainRoofMap, true,
        "In rain the game works out every frame where roofs stop its own raindrops, which Remix does not show. "
        "Skipping that saves processor time while it rains. The rain you see stays the same.");
    AddBool(Gs, "GameSide", "SkipDecalPass", "Skip the game's decal pass", L,
        &c.gameSideSkipDecalPass, true,
        "The game sorts and draws its projected puddles and stains into a picture that Remix does not show. "
        "Skipping that saves a little time. The picture you see stays the same.");
    AddBool(Gs, "GameSide", "SkipAmbientOcclusion", "Skip the game's corner shading", L,
        &c.gameSideSkipAmbientOcclusion, true,
        "The game darkens corners in a picture that Remix does not show. Skipping that saves a little time. "
        "The picture you see stays the same.");
    AddBool(Gs, "GameSide", "FastVisibleLookup", "Faster search for visible objects", L,
        &c.gameSideFastVisibleLookup, true,
        "For every visible object the game tries all plugin numbers, also those no object has. Those are answered "
        "at once now. Same picture, less processor time, most of all with light plugins (.esl).");
    AddBool(Gs, "GameSide", "SkipGodraysApply", "Skip god-ray composite", L,
        &c.gameSideSkipGodraysApply, true,
        "Skip the game's NVIDIA god-ray composite into its (discarded) HDR target.");
    AddBool(Gs, "GameSide", "GuardTextureArrayUploads", "Guard texture array uploads", L,
        &c.gameSideGuardTextureArrayUploads, true,
        "Check each texture-array slice the game uploads against the array: keep the array "
        "alive while it uploads, convert a BC1 slice for a BC2/BC3 array, and skip any slice "
        "too small for the array instead of reading past its end.");

    // ---- Game side: in-memory setting overrides ----
    const char* Go = "Game side overrides";
    AddBool(Go, "GameSideOverrides", "NoFocusShadows", "No focus shadows", L,
        &c.gsoNoFocusShadows, false,
        "Set the renderer's focus-shadow limits to 0 while the game's raster is suppressed, so "
        "it stops picking actors for focus shadows. Restored when suppression ends.");
    AddBool(Go, "GameSideOverrides", "NoWaterDisplacements", "No water displacement", L,
        &c.gsoNoWaterDisplacements, false,
        "Turn off the game's water ripple simulation and its render pass while its raster is "
        "suppressed. In memory only; the game's INI files are never written with it.");
    AddBool(Go, "GameSideOverrides", "NoDepthOfField", "No depth of field", L,
        &c.gsoNoDepthOfField, false,
        "Turn off the game's depth of field passes while its raster is suppressed. In memory "
        "only; restored while the pause menu is open.");
    AddBool(Go, "GameSideOverrides", "NoRadialBlur", "No radial blur", L,
        &c.gsoNoRadialBlur, false,
        "Turn off the game's radial blur pass while its raster is suppressed. In memory only. "
        "The path-traced picture's radial blur is [Effects] RadialBlur.");
    AddBool(Go, "GameSideOverrides", "NoPrecipitationOcclusion", "No precipitation occlusion", L,
        &c.gsoNoPrecipitationOcclusion, false,
        "Turn off the game's top-down occlusion render for rain and snow while its raster is "
        "suppressed. Takes effect at the next sky update. In memory only.");
    AddFloat(Go, "GameSideOverrides", "MeshLodDistanceScale", "Full-detail distance", L,
        &c.gsoMeshLodDistanceScale, 4.0f, 1.0f, 20.0f, 0.5,
        "Objects keep their full-detail model this many times farther out than the game's "
        "own distances, while the game's raster is suppressed. They then switch detail less "
        "often as you move, so the ray tracing scene rebuilds less. 1 = the game's distances. "
        "In memory only; the game's settings files are never changed.");

    // ---- Culling ----
    const char* C = "Culling";
    AddBool(C, "Culling", "KeepRetainedWhenCulled", "Keep retained when culled", L,
        &c.cullingKeepRetained, true,
        "With retained instances, frustum/occlusion-culled static buckets stay registered "
        "and visible (no rebuild churn when turning around; off-screen geometry stays in "
        "reflections and GI). Skinned and first-person draws are still culled.");
    AddBool(C, "Culling", "FrustumCull", "Frustum cull", L, &c.cullingFrustumEnabled, true,
        "Skip draws fully outside a margin-expanded view frustum and beyond the keep radius.");
    AddFloat(C, "Culling", "FrustumKeepRadius", "Frustum keep radius", L, &c.cullingFrustumKeepRadius,
        4096.0f, 0.0f, 100000.0f, 16.0, "Everything within this distance renders regardless of view "
        "direction (also the occlusion keep radius). Game units.");
    AddFloat(C, "Culling", "FrustumFovMarginDeg", "Frustum FOV margin (deg)", L,
        &c.cullingFrustumFovMarginDeg, 12.0f, 0.0f, 90.0f, 0.1,
        "Guard band added to each frustum half-angle.");
    AddBool(C, "Culling", "FrustumCullLodChunks", "Frustum cull LOD chunks", L,
        &c.cullingFrustumLodChunks, false, "Also frustum-cull worldspace LOD chunks.");
    AddBool(C, "Culling", "OcclusionCull", "Occlusion cull", L, &c.cullingOcclusionEnabled, true,
        "Skip draws the engine stopped drawing (its previs/occlusion verdict).");
    AddUInt(C, "Culling", "OcclusionStaleFrames", "Occlusion stale frames", L,
        &c.cullingOcclusionStaleFrames, 30, 0, 1000, 1,
        "Frames an engine draw must be absent before its bucket is culled.");
    AddUInt(C, "Culling", "OcclusionMinSceneDraws", "Occlusion min scene draws", L,
        &c.cullingOcclusionMinSceneDraws, 500, 0, 20000, 10,
        "Below this many distinct draws in a frame, occlusion is suspended.");
    AddBool(C, "Culling", "LodEngineResidency", "LOD follows engine state", L,
        &c.cullingLodEngineResidency, true,
        "Show a LOD chunk exactly while the engine has it attached and not hidden (level "
        "switches, per-cell hides once full-detail cells attach, loaded grid, interiors, "
        "app-culled nodes), hide it the same frame the engine does, never for being off "
        "screen or far away. Full-detail objects follow their cell's attach/detach. "
        "Overrides the LOD chunk settings below. Off = those settings.");
    AddUInt(C, "Culling", "LodReplacementHoldFrames", "LOD replacement hold (frames)", L,
        &c.cullingLodReplacementHoldFrames, 90, 0, 600, 1,
        "Keep a replaced LOD chunk until what replaces it (level-switch children, the "
        "full-detail cell) has reached Remix, at most this many frames. 0 = hide at once.");
    AddUInt(C, "Culling", "LodNotDrawnFrames", "LOD hidden when not drawn (frames)", L,
        &c.cullingLodNotDrawnFrames, 10, 0, 600, 1,
        "With LOD following the engine: hide a LOD chunk the engine has not drawn for this "
        "many frames while it is in view (held while off screen); never-drawn chunks stay "
        "hidden until the engine draws them. 0 = off.");
    AddBool(C, "Culling", "LodCoverLoadedArea", "Cut LOD out of the loaded area", L,
        &c.cullingLodCoverLoadedArea, true,
        "With LOD following the engine: object LOD that hides none of its cells loses the "
        "triangles inside the loaded area, where its full detail is; a block wholly inside is "
        "hidden. Where the engine gives no LOD-land drop rectangle, the loaded cell area is "
        "used and terrain LOD follows it too.");
    AddBool(C, "Culling", "InteriorHidesLod", "Interiors hide distant LOD", L,
        &c.cullingInteriorHidesLod, true,
        "Inside interiors, distant terrain and object LOD is never part of the ray-traced "
        "scene. Some interiors (Museum of Freedom) draw the outside landscape as a backdrop "
        "behind their windows; ray traced, it cut through the rooms. Entering or leaving an "
        "interior also drops the LOD the plugin held. Off = LOD follows the engine there too.");
    AddBool(C, "Culling", "LodFollowsMoves", "Rebuild LOD that moved", L,
        &c.cullingLodFollowsMoves, true,
        "With LOD following the engine: a LOD piece that now sits somewhere else than when it "
        "was built (after leaving an interior with a landscape backdrop) is rebuilt where it "
        "is, so it hides and cuts correctly under the loaded area. Log: [LodResidency] moved.");
    AddBool(C, "Culling", "LodFastWalk", "Fast LOD residency walk", L,
        &c.cullingLodFastWalk, true,
        "With LOD following the engine: read each shared LOD node once per frame instead of "
        "once per chunk under it, prefetch ahead and copy segment tables in one read. Same "
        "verdicts, same frame. Off = old walk. [PluginPhase] tick.lod.residency.");
    AddBool(C, "Culling", "FullDetailFollowsCell", "Full detail follows cell attach", L,
        &c.cullingFullDetailFollowsCell, true,
        "With LOD following the engine: hide full-detail objects whose cell detached into "
        "the cell buffer (the engine shows that cell's LOD again), show them when it "
        "re-attaches.");
    AddUInt(C, "Culling", "LodChunkStaleFrames", "LOD chunk stale frames", L,
        &c.cullingLodChunkStaleFrames, 30, 0, 10000, 1,
        "Stop drawing a LOD chunk the engine has not drawn for this many frames. 0 = off.");
    AddBool(C, "Culling", "LodChunkStaleOnScreenOnly", "LOD chunk stale check on screen only", L,
        &c.cullingLodChunkStaleOnScreenOnly, true,
        "Only hide a LOD chunk for not being drawn while it is on screen; off screen the "
        "engine skips it for its own view culling, so the last verdict is kept. Stops chunks "
        "being hidden and rebuilt on every camera turn. Off = the old behaviour.");
    AddBool(C, "Culling", "LodChunkResidencyFromEngine", "LOD chunk residency from engine state", L,
        &c.cullingLodChunkResidencyFromEngine, false,
        "Show/hide LOD chunks from the engine's own LOD state (level switches, per-cell hides "
        "once full-detail cells attach, loaded grid, interiors) instead of whether it drew them, "
        "so culled or occluded chunks stay. Replaces the stale check above. Off = stale check.");
    AddUInt(C, "Culling", "LodChunkResidencyHysteresisFrames", "LOD chunk residency hysteresis", L,
        &c.cullingLodChunkResidencyHysteresisFrames, 10, 0, 600, 1,
        "Frames the engine LOD state must hold before a chunk is shown or hidden.");
    AddFloat(C, "Culling", "LodChunkFarExtentRatio", "LOD chunk far extent ratio", L,
        &c.cullingLodChunkFarExtentRatio, 0.0f, 0.0f, 1000.0f, 0.1,
        "Skip a LOD chunk when its box distance exceeds extent x ratio. 0 = off.");

    const char* H = "Culling: Hi-Z occlusion";
    AddBool(H, "Culling", "HzbCull", "Hi-Z cull", L, &c.cullingHzbEnabled, false,
        "CPU software Hi-Z of large static occluders; culls items hidden behind walls.");
    AddUInt(H, "Culling", "HzbWidth", "Hi-Z width", L, &c.cullingHzbWidth, 256, 16, 1024, 1, "");
    AddUInt(H, "Culling", "HzbHeight", "Hi-Z height", L, &c.cullingHzbHeight, 144, 16, 1024, 1, "");
    AddFloat(H, "Culling", "HzbKeepRadius", "Hi-Z keep radius", L, &c.cullingHzbKeepRadius,
        1024.0f, 0.0f, 100000.0f, 8.0, "Never Hi-Z-cull within this distance. Game units.");
    AddFloat(H, "Culling", "HzbOccluderMinSize", "Hi-Z occluder min size", L,
        &c.cullingHzbOccluderMinSize, 512.0f, 0.0f, 100000.0f, 8.0,
        "Smallest world-AABB dimension trusted as an occluder.");
    AddUInt(H, "Culling", "HzbCullDelayFrames", "Hi-Z cull delay frames", L,
        &c.cullingHzbCullDelayFrames, 10, 0, 1000, 1,
        "Consecutive occluded frames before a cull. Keep above the rebuild interval.");
    AddFloat(H, "Culling", "HzbDepthMargin", "Hi-Z depth margin", L, &c.cullingHzbDepthMargin,
        0.002f, 0.0f, 0.1f, 0.0001, "Normalized depth cushion behind the occluder.");
    AddUInt(H, "Culling", "HzbOccluderMinAgeFrames", "Hi-Z occluder min age", L,
        &c.cullingHzbOccluderMinAge, 30, 0, 10000, 1, "Frames before a static can occlude.");
    AddUInt(H, "Culling", "HzbMaxOccluders", "Hi-Z max occluders", L, &c.cullingHzbMaxOccluders,
        256, 0, 10000, 1, "");
    AddUInt(H, "Culling", "HzbMaxTris", "Hi-Z max triangles", L, &c.cullingHzbMaxTris,
        200000, 0, 10000000, 1000, "");
    AddUInt(H, "Culling", "HzbRebuildInterval", "Hi-Z rebuild interval", L,
        &c.cullingHzbRebuildInterval, 2, 0, 120, 1, "Rebuild the Hi-Z every N frames.");

    const char* V = "Culling: VRAM and LRU";
    AddUInt(V, "Culling", "TextureLRUGraceFrames", "Texture LRU grace frames", L,
        &c.cullingTextureLRUGraceFrames, 600, 0, 100000, 10, "");
    AddUInt(V, "Culling", "TextureLRUSweepPeriod", "Texture LRU sweep period", L,
        &c.cullingTextureLRUSweepPeriod, 60, 0, 10000, 1, "0 = no LRU sweeps.");
    AddUInt(V, "Culling", "TextureBudgetMiB", "Texture budget MiB", L, &c.cullingTextureBudgetMiB,
        0, 0, 65536, 16, "Soft cap on material texture VRAM. 0 = TTL only.");
    AddUInt(V, "Culling", "MaterialLRUGraceFrames", "Material LRU grace frames", L,
        &c.cullingMaterialLRUGraceFrames, 600, 0, 100000, 10, "");
    AddUInt(V, "Culling", "ForceEvictVramPct", "Force-evict VRAM %", L, &c.cullingForceEvictVramPct,
        0, 0, 100, 1, "Oldest-first eviction above this % of the VRAM budget. 0 = off (default: "
        "with engine-owned lifetime it evicts objects that are still loaded).");
    AddUInt(V, "Culling", "ReleaseUnloadedFrames", "Release unloaded content after frames", L,
        &c.cullingReleaseUnloadedFrames, 600, 0, 100000, 30,
        "Objects the engine unloaded (cell left the loaded grid, reference disabled or 3D unloaded) "
        "but keeps in its cell buffer release their Remix meshes, materials and textures once the "
        "engine has not drawn them for this many frames. They come back when the engine draws them "
        "again. Off-screen objects of loaded cells are kept. 0 = off. Log: [Unloaded].");
    AddBool(V, "Culling", "InteriorKeepUntilUnload", "Interiors keep culled geometry", L,
        &c.cullingInteriorKeepUntilUnload, true,
        "In interiors, release only objects the engine unloaded (disabled, deleted, 3D unloaded, "
        "cell detached). Rooms the engine culls (portals, previs) stay until the cell unloads, so "
        "roofs and walls keep blocking light. Off = the exterior rules.");
    AddFloat(V, "Culling", "SeedNearbyRadius", "Load objects behind you (distance)", L,
        &c.cullingSeedNearbyRadius, 6000.0f, 0.0f, 65536.0f, 100.0f,
        "Objects this close to you are added to the ray-traced scene as soon as the game has loaded them, "
        "also behind the camera. Without it, the walls behind you are missing after a load until you turn "
        "around, and light comes in through them. 0 = off. Log: [SeedNearby].");
    AddBool(V, "Culling", "SeedInteriorRooms", "Load every room of an interior", L,
        &c.cullingSeedInteriorRooms, true,
        "In interiors built from rooms and portals (police station, Big Dig, Red Rocket and others), "
        "all rooms are added to the ray-traced scene as soon as the game has loaded them, also the "
        "ones the game hides because you cannot see them. Without it, those rooms appear only when "
        "you walk into them. Needs the distance above to be on. Log: [SeedRooms].");
    AddBool(V, "Culling", "SeedInteriorWholeCell", "Load the whole interior", L,
        &c.cullingSeedInteriorWholeCell, true,
        "In interiors, objects are added from the whole interior, not only within the distance above. "
        "Log: [SeedNearby].");
    AddUInt(V, "Culling", "ForceEvictPerSweep", "Force-evict per sweep", L,
        &c.cullingForceEvictPerSweep, 512, 0, 100000, 8, "");
    AddUInt(V, "Culling", "ForceEvictViewPct", "Park behind-camera VRAM %", L,
        &c.cullingForceEvictViewPct, 0, 0, 100, 1,
        "Park far behind-camera objects above this % of the VRAM budget. 0 = off.");
    AddFloat(V, "Culling", "ForceEvictBehindDistance", "Park behind distance", L,
        &c.cullingForceEvictBehindDistance, 8000.0f, 0.0f, 1000000.0f, 50.0, "Game units.");
    AddFloat(V, "Culling", "ForceEvictAlwaysBehindDistance", "Always park behind distance", L,
        &c.cullingForceEvictAlwaysBehindDistance, 0.0f, 0.0f, 1000000.0f, 100.0,
        "Park behind-camera objects beyond this regardless of VRAM. 0 = off.");
    AddFloat(V, "Culling", "ForceEvictLodBehindDistance", "Park LOD behind distance", L,
        &c.cullingForceEvictLodBehindDistance, 0.0f, 0.0f, 1000000.0f, 100.0,
        "Park LOD chunks behind the camera beyond this. 0 = off (12000 recommended when on).");

    // ---- Lights ----
    const char* Li = "Lights";
    const char* lightNote = " Existing lights pick it up at the next light poll (about once a "
                            "second) when Live update is on.";
    static std::string tipIntensity = std::string("Multiplier on light radiance.") + lightNote;
    static std::string tipRadius = std::string("Multiplier on the emitter radius.") + lightNote;
    static std::string tipColor = std::string("0 = white, 1 = full game colour.") + lightNote;
    static std::string tipNearVM = std::string("Lights this close to the camera ignore the "
        "first-person model for shadows. 0 = off.") + lightNote;
    AddAction(Li, "FO4.Action.DumpLights", "Dump lights to the log",
        "Write every light within 8192 units of the player to FO4RemixPlugin.log at the next "
        "light poll, nearest first: [LightDump] lines with source (ref / live-world / "
        "engine-list), reference and light form, parent nodes, position, radius, fade and "
        "distance. Use it standing next to a light that looks wrong.");
    AddBool(Li, "Lights", "Enabled", "Lights", L, &c.lightsEnabled, true,
        "Draw extracted game lights. Off stops drawing them immediately.");
    AddFloat(Li, "Lights", "Intensity", "Intensity", L, &c.lightIntensity, 1.0f, 0.0f, 1000.0f, 0.01,
        tipIntensity.c_str());
    AddFloat(Li, "Lights", "RadiusMultiplier", "Radius multiplier", L, &c.lightRadius,
        1.0f, 0.0f, 1000.0f, 0.01, tipRadius.c_str());
    AddFloat(Li, "Lights", "ColorStrength", "Colour strength", L, &c.lightColorStrength,
        1.0f, 0.0f, 1.0f, 0.005, tipColor.c_str());
    static std::string tipLinear = std::string("Light colours as the game lights with them: each channel to "
        "the power 2.2 (a light's color is stored as an sRGB value). Off = the stored value, paler and brighter "
        "for colored lights.") + lightNote;
    AddBool(Li, "Lights", "LinearColor", "Game light colours", L, &c.lightsLinearColor, true, tipLinear.c_str());
    AddBool(Li, "Lights", "LiveUpdate", "Live update", L, &c.lightsLiveUpdate, true,
        "Update changed lights in place (keeps RTXDI reservoirs). Off keeps creation-time params.");
    AddBool(Li, "Lights", "DrawEachFrame", "Draw lights every frame", L, &c.lightsDrawEachFrame,
        false,
        "Call DrawLightInstance for every light every frame. The runtime already draws "
        "created lights on its own, so this only costs CPU; on for runtimes without that.");
    AddFloat(Li, "Lights", "NearCameraIgnoreViewModelUnits", "Near-camera ignore view model", L,
        &c.lightsNearCameraIgnoreVMUnits, 150.0f, 0.0f, 10000.0f, 1.0, tipNearVM.c_str());
    static std::string tipMode = std::string("Engine-matched: a light is as bright at "
        "Match fraction x its radius as the game makes it there, whatever its radius; the "
        "radius multiplier then only sets softness. Legacy: fade x 0.1 x radius, so big lights "
        "overpower small ones.") + lightNote;
    AddEnum(Li, "Lights", "IntensityMode", "Intensity mapping", L, &c.lightsIntensityMode, 1,
        kLightIntensityModes, 2, tipMode.c_str());
    static std::string tipMatch = std::string("Engine-matched mapping: the distance, as a "
        "fraction of the light's radius, where brightness equals the game's. Lower = dimmer "
        "far away, brighter near the light.") + lightNote;
    AddFloat(Li, "Lights", "MatchFraction", "Match fraction", L, &c.lightsMatchFraction,
        0.5f, 0.05f, 0.95f, 0.01, tipMatch.c_str());
    static std::string tipOverrides = std::string("Apply each placed light's own radius and "
        "fade/FOV adjustments (XRDS/XLIG), as the game does. Off = base light form only.") +
        lightNote;
    AddBool(Li, "Lights", "UseRefOverrides", "Per-reference radius/fade", L,
        &c.lightsUseRefOverrides, true, tipOverrides.c_str());
    static std::string tipSpot = std::string("Spot lights (LIGH flags 0x400/0x4000, workshop "
        "spotlights) become cones aimed where the game aims them, with the game's cone angle. "
        "Off = every light is omni.") + lightNote;
    AddBool(Li, "Lights", "SpotShaping", "Spot cones", L, &c.lightsSpotShaping, true,
        tipSpot.c_str());
    static std::string tipState = std::string("Skip lights the game is not showing: disabled "
        "references, fade <= 0, culled light nodes, unpowered Off By Default lights.") +
        lightNote;
    AddBool(Li, "Lights", "HonourEngineState", "Follow game light state", L,
        &c.lightsHonourEngineState, true, tipState.c_str());
    static std::string tipLivePos = std::string("Place each light where the game's light "
        "object is (a lamp's bulb, a workshop fixture's light node) instead of at its "
        "reference's origin (the foot of the lamp post).") + lightNote;
    AddBool(Li, "Lights", "UseLiveWorldPosition", "Light at the game's light position", L,
        &c.lightsUseLiveWorldPosition, true, tipLivePos.c_str());
    static std::string tipFixtures = std::string("Vanilla lamps light from what glows in "
        "them: a sphere at each bulb, a cylinder around a tube, a panel or disk at a lens. "
        "Off = a sphere at the game's light position. A replaced model keeps the game's "
        "position. Needs Light at the game's light position. Existing lights change at the "
        "next light poll (about once a second).");
    AddBool(Li, "Lights", "FixtureLights", "Lights at the fixtures", L,
        &c.lightsFixtureLights, true, tipFixtures.c_str());
    AddEnum(Li, "Lights", "FillLights", "Fill lights", L, &c.lightsFillLights, 1, kFillLightModes, 3,
        "Placed lights that only fill or bounce, with no lamp: the path tracer already bounces the real "
        "lights' light. Covered ones left out: a fill is left out while a real light is within its "
        "cover distance. Lights change at the next light poll (about once a second).");
    AddFloat(Li, "Lights", "FillLightMaxFade", "Fill lights: max fade", L, &c.lightsFillLightMaxFade,
        2.0f, 0.0f, 100.0f, 0.05,
        "Fill lights brighter than this fade are sent as real lights (some rooms are lit by strong fills).");
    AddFloat(Li, "Lights", "FillLightCoverUnits", "Fill lights: cover distance", L,
        &c.lightsFillLightCoverUnits, 256.0f, 0.0f, 1024.0f, 8.0,
        "A real light this close covers a fill light, or within the larger radius of the two, up to "
        "1024 game units.");
    AddEnum(Li, "Lights", "WindowLights", "Window daylight", L, &c.lightsWindowLights, 1, kWindowLightModes, 2,
        "Interiors take their daylight through their windows. A window with a real opening lets the sky and "
        "sun in; a sealed one gets a light on the pane that follows the time of day. The game's daylight "
        "lights in front of the windows are left out. Off = the game's daylight lights. Lights change at the "
        "next light poll (about once a second); open panes need the window to resolve again.");
    AddBool(Li, "Lights", "WindowOpenPanes", "Open window panes", R, &c.lightsWindowOpenPanes, true,
        "Windows with a real opening lose their black backing and glow card, so the sky lights the room "
        "through them. Off = every window gets a light on the pane instead.");
    AddBool(Li, "Lights", "WindowGlass", "Glass in open windows", R, &c.lightsWindowGlass, true,
        "An open window keeps a clear glass pane. Off = the pane is left out.");
    AddFloat(Li, "Lights", "WindowLightIntensity", "Window light brightness", L, &c.lightsWindowLightIntensity,
        1.0f, 0.0f, 100.0f, 0.05,
        "Brightness of the lights on sealed windows. 1 = as bright as the game's daylight lights they replace.");
    AddFloat(Li, "Lights", "WindowPaneGlow", "Sealed window glow", R, &c.lightsWindowPaneGlow, 0.25f, 0.0f,
        10.0f, 0.05,
        "How much a sealed window's pane glows, times the game's glow, dimmer at night (set when the window loads). "
        "Its window light lights the room.");
    AddBool(Li, "Lights", "WindowGlassDirt", "Dirty window glass", R, &c.lightsWindowGlassDirt, true,
        "The glass in open windows is old glass: its own scratched glass texture leaves faint grime and "
        "streaks and a slight tint (set when the window loads). Sunlight still passes it. Off = clear glass.");
    AddFloat(Li, "Lights", "WindowGlassHaze", "Window glass haze", R, &c.lightsWindowGlassHaze, 0.001f, 0.0f,
        0.1f, 0.001,
        "How much the dust on dirty window glass glows with daylight, dimmer as the sun sets and none at night "
        "(set when the window loads). 0 = no haze.");
    AddBool(Li, "Lights", "Gobos", "Game light gobos", R, &c.lightsGobos, true,
        "Spot lights that project a pattern in the game (window shadows, grilles, caustics) project it in Remix "
        "too. Off = plain spot lights.");
    AddFloat(Li, "Lights", "GoboRotation", "Gobo rotation", R, &c.lightsGoboRotation, 0.0f, -360.0f, 360.0f, 1.0,
        "Turns every light gobo around its spot axis, in degrees.");
    AddFloat(Li, "Lights", "GoboEmitterRadius", "Gobo light size", R, &c.lightsGoboEmitterRadius, 1.0f, 0.0f, 64.0f, 0.25,
        "Largest size of a light that projects a gobo, in game units. Smaller is sharper; brightness stays the same. "
        "0 = the usual size.");
    AddBool(Li, "Lights", "EmittanceRegions", "Day and night for daylight lights", L,
        &c.lightsEmittanceRegions, true,
        "Lights and window lights tied to the sky, indoors and outdoors, take the game's color for the hour, "
        "times their own color: full by day, dim and blue at night, left out while the game turns them off (at "
        "night, or by day for night lights). Off = full strength at every hour.");
    static std::string tipEngineList = std::string("Also send lights the game renders with no "
        "light reference: workshop lights (addon nodes), lights inside object models.") +
        lightNote;
    AddBool(Li, "Lights", "EngineLightList", "Lights from the game's light list", L,
        &c.lightsEngineLightList, true, tipEngineList.c_str());
    AddBool(Li, "Lights", "TransientLights", "Weapon and explosion lights", L,
        &c.lightsTransientLights, true,
        "Lights the game adds for a moment (muzzle flashes, projectiles, explosions, flamer flames) "
        "light the scene the frame they appear and go out the frame the game removes them. Off = they "
        "wait for the once-a-second light poll. Needs 'Lights from the game's light list' and "
        "'Follow moving lights'.");
    AddUInt(Li, "Lights", "FollowIntervalFrames", "Follow moving lights (frames)", L,
        &c.lightsFollowIntervalFrames, 1, 0, 600, 1,
        "Re-read light positions this often between the once-a-second light polls, so lights "
        "on moving objects (workshop placement, doors) follow them. 0 = only at polls.");
    AddFloat(Li, "Lights", "FollowMinMoveUnits", "Follow: min move", L,
        &c.lightsFollowMinMoveUnits, 1.0f, 0.0f, 1000.0f, 0.5,
        "A light is updated when it moved more than this many game units (or a spot turned).");
    AddBool(Li, "Lights", "Flicker", "Flickering lights", L, &c.lightsFlicker, true,
        "Candles, fires and broken lamps flicker and pulse as in the game. Off = they shine steadily, at their "
        "average brightness.");
    static std::string tipNearField = std::string("Engine-matched mapping: grow the emitter so a "
        "surface touching a light is at most this many times as bright as at Match fraction x "
        "its radius (the game: ~1.8x). Stops hotspots where a light sits against a pole or "
        "wall. 0 = off (up to 400x).") + lightNote;
    AddFloat(Li, "Lights", "NearFieldBoostMax", "Near-field boost cap", L,
        &c.lightsNearFieldBoostMax, 64.0f, 0.0f, 100000.0f, 1.0, tipNearField.c_str());
    static std::string tipMaxEmit = std::string("Largest emitter radius the near-field cap may "
        "grow a light to (game units); larger reaches through nearby walls.") + lightNote;
    AddFloat(Li, "Lights", "MaxEmitterRadius", "Max emitter radius", L,
        &c.lightsMaxEmitterRadius, 24.0f, 0.5f, 4096.0f, 0.5, tipMaxEmit.c_str());
    static std::string tipEditorFace = std::string("While you edit a character, lights close to the "
        "face are as bright on it as in the game. Off: faces in the mirror come out too bright.") + lightNote;
    AddBool(Li, "Lights", "EditorFaceMatch", "Character editor: face brightness as in the game", L,
        &c.lightsEditorFaceMatch, true, tipEditorFace.c_str());
    static std::string tipSanity = std::string("Drop lights from the game's light list that "
        "the game is not drawing here: "
        "lights the game switched off, lights with fade > 25, and lights farther than the distance below from the "
        "player (stray lights at the map origin or across the map). Rejections are logged "
        "([Lights] engine list ... rejected).") + lightNote;
    AddBool(Li, "Lights", "EngineListSanity", "Light list sanity filter", L,
        &c.lightsEngineListSanity, true, tipSanity.c_str());
    static std::string tipMaxDist = std::string("Sanity filter: lights from the game's light "
        "list farther than this from the player (game units) are dropped. 0 = no distance "
        "limit.") + lightNote;
    AddFloat(Li, "Lights", "EngineListMaxDistance", "Light list max distance", L,
        &c.lightsEngineListMaxDistance, 16384.0f, 0.0f, 1.0e6f, 256.0, tipMaxDist.c_str());
    AddFloat(Li, "Lights", "FollowFadeRatio", "Follow: fade change ratio", L,
        &c.lightsFollowFadeRatio, 1.5f, 0.0f, 100.0f, 0.05,
        "Lights from the game's light list (explosions, muzzle flashes, creature glows): take "
        "the game's current brightness when it changed by more than this factor, and drop the "
        "light the moment the game turns it off. 0 = keep the brightness sampled at the poll.");
    AddFloat(Li, "Lights", "VolumetricScale", "Volumetric scale", L,
        &c.lightsVolumetricScale, 1.0f, 0.0f, 100.0f, 0.01,
        "Multiplier on how much every game light scatters in fog: the runtime's froxel "
        "volumetrics and the aerial perspective's local-light glow (Atmosphere > Aerial "
        "Perspective > Local Lights). 1 = unchanged. Existing lights pick it up at the next "
        "light poll.");
    AddFloat(Li, "Lights", "PlayerLightHaze", "Pip-Boy light in fog", L,
        &c.lightsPlayerLightHaze, 0.0f, 0.0f, 100.0f, 0.01,
        "How strongly the Pip-Boy light and the power armour's all-round light show in fog and "
        "haze. 0 = they light the world but not the fog, 1 = like any other light, which can "
        "color the whole picture in thick fog. Beams such as headlamps are not affected.");

    // ---- Emissive ----
    const char* Em = "Emissive";
    AddBool(Em, "Emissive", "GlowMapsEnabled", "Glow maps", R, &c.emissiveGlowMapsEnabled, true,
        "Extract glow-map textures.");
    AddBool(Em, "Emissive", "GlowMapColor", "Glowing parts keep their colour", R, &c.glowMapColor, true,
        "Lamps, fungus and eyes glow in the colour the game gives them, such as the red bulbs in cages and the warm "
        "subway lamps. Off = the colour of their glow texture alone. Set when an object loads.");
    AddBool(Em, "Emissive", "SkipFaintGlow", "Leave out glows too faint to see", R, &c.skipFaintGlow, true,
        "Road signs, vultures and a few other things have a glow so weak that the game shows nothing of it. At night "
        "the picture is brightened so much that it turned white. Off = they glow.");
    AddBool(Em, "Emissive", "GlowMapEngineEmit", "Glow maps: engine emit gate", R,
        &c.glowMapEngineEmit, true,
        "A glow map emits only when its material's emit colour is set (BGSM EmitEnabled), at the "
        "engine's strength (colour x scale, gamma 2.2). Off = every glow map emits at the emit "
        "scale: glowing foliage, awnings and hair masks.");
    AddBool(Em, "Materials", "HonorTextureClamp", "Texture clamp from material", R,
        &c.honorTextureClamp, true,
        "Sample textures with the material's clamp/wrap mode (BGSM tile flags). Off = always "
        "repeat: grass cards with UVs past the texture edge wrap onto the opposite side of the "
        "atlas and draw solid triangles.");
    AddBool(Em, "Emissive", "EmissiveColorEnabled", "Emissive colour", R, &c.emissiveColorEnabled, true,
        "Use the shader property's emissive colour and scale.");
    AddBool(Em, "Emissive", "LiveEmission", "Lamps and signs follow their switch", L, &c.emissiveLive,
        true,
        "The glass of lamps, signs and other glowing objects lights up and goes dark when the game "
        "switches them, by power or by hand, or by the time of day. Off = they keep the look they had when they were loaded.");
    AddFloat(Em, "Emissive", "Intensity", "Emissive intensity", R, &c.emissiveIntensity,
        1.0f, 0.0f, 1000.0f, 0.01, "Global multiplier on emissive intensity.");
    AddBool(Em, "Emissive", "EffectEmitters", "Effect-shader light sources", R, &c.effectEmitters,
        true,
        "Send glowing effect-shader geometry (Institute light strips and fixture tubes, "
        "fluorescent tubes, console glows) to the path tracer as emissive surfaces. Beams, mist, "
        "glass and glow sprites stay out.");
    AddFloat(Em, "Emissive", "EffectEmitterMinStrength", "Effect emitters: min strength", R,
        &c.effectEmitterMinStrength, 1.2f, 0.0f, 1000.0f, 0.05,
        "Effect geometry emits only when max(base colour) x base colour scale reaches this.");
    AddFloat(Em, "Emissive", "EffectEmitterIntensity", "Effect emitters: intensity", R,
        &c.effectEmitterIntensity, 1.0f, 0.0f, 1000.0f, 0.01,
        "Multiplier on the effect material's base colour scale (the engine's glow strength).");
    AddBool(Em, "Emissive", "EffectEmitterSkipSprites", "Effect emitters: skip sprites", R,
        &c.effectEmitterSkipSprites, true,
        "Leave out effect geometry whose texture is a sprite or see-through (glow, smoke, "
        "spark, puff, bits, fire, flare, reticle, window, scratched glass; shapes named "
        "*window* / *beam*): as an opaque "
        "emitter it would be a bright flat card or block the view/sunlight.");

    // ---- Effects ----
    const char* Fx = "Effects";
    AddBool(Fx, "Effects", "Enabled", "Effects (weapons, fire, explosions)", L,
        &c.effectsEnabled, true,
        "Send the game's effect-shader geometry to the path tracer: muzzle flashes, impacts, "
        "beams, tracers, flame cards and explosion shells (effect meshes), and smoke, sparks, "
        "fire and debris (particle systems, rebuilt as camera-facing quads every frame). "
        "Effects draw only while the game draws them. Off = none of it is visible.");
    AddBool(Fx, "Effects", "Meshes", "Effects: meshes", L, &c.effectsMeshes, true,
        "Effect-shader meshes (muzzle flashes, beams, flame cards, explosion shells).");
    AddBool(Fx, "Effects", "Particles", "Effects: particle systems", L, &c.effectsParticles,
        true, "Particle systems (smoke, sparks, fire, explosion debris). Takes effect at once: off "
        "hides every particle system, on shows them again.");
    AddBool(Fx, "Effects", "CheapParticleUpdates", "Effects: cheaper particle updates", L,
        &c.effectsCheapParticleUpdates, true,
        "Particles look the same but cost less: each particle system sends only about as many "
        "particles as are alive instead of its full size, and Remix reuses their memory instead of "
        "making new copies every frame. Off = every system sends its full size every frame, for "
        "comparing the cost. The [Effects] particle upload line in the log shows the difference.");
    AddUInt(Fx, "Effects", "MaxParticles", "Effects: max particles per system", R,
        &c.effectsMaxParticles, 2048, 16, 8192, 16.0,
        "Particles drawn per system; the rest are dropped. Each system is one mesh of this "
        "many quads at most (sized to the system's own maximum).");
    AddBool(Fx, "Effects", "SkipFakeLightMeshes", "Skip fake light meshes", R,
        &c.effectsSkipFakeLightMeshes, true,
        "Leave out geometry that only fakes light: light beam, shaft and cone cards, god "
        "rays, mist cards, glow and halo sprites, lens flares. Path tracing and volumetrics "
        "make the real light. A lamp's own lens, glass, windows and fire stay. Applies with "
        "Effects off too (glowing effect emitters).");
    AddFloat(Fx, "Effects", "EmissiveIntensity", "Effects: self-lit intensity", R,
        &c.effectsEmissiveIntensity, 1.0f, 0.0f, 1000.0f, 0.05,
        "Multiplier on the effect's base colour scale used as its material emission. "
        "Self-lit effects (non-additive, low lighting influence) emit with it directly. "
        "Additive effects glow through the runtime's emissive blend override "
        "(rtx.emissiveBlendOverrideEmissiveIntensity), which uses this only with "
        "rtx.emissiveBlendOverrideScaleByMaterial on.");
    AddFloat(Fx, "Effects", "ParticleSize", "Effects: particle size", L,
        &c.effectsParticleSize, 1.0f, 0.05f, 20.0f, 0.05,
        "Multiplier on particle quad size (radius x size x system scale).");
    AddUInt(Fx, "Effects", "PaletteRowBands", "Effects: palette rows per particle", R,
        &c.effectsPaletteRowBands, 16, 0, 64, 1.0,
        "Fire and smoke particles take their palette colour per particle, as in the game (white-hot "
        "core, then orange, then smoke): Remix makes the texture as this many bands of palette rows "
        "and each particle picks its band. Costs this many times the texture's memory per palette "
        "particle material. 0 or 1 = one row for the whole system. Needs Remix API 1.9.");
    AddFloat(Fx, "Effects", "PaletteRowGamma", "Effects: palette row gamma", L,
        &c.effectsPaletteRowGamma, 1.0f, 0.1f, 4.0f, 0.05,
        "A palette particle's row is pow(its grey, this) x the base colour's green. 1 = linear; "
        "0.4545 is the curve the lighting shader's palette uses (1/2.2).");
    AddBool(Fx, "Effects", "PaletteAlpha", "Effects: soft fire and smoke edges", R,
        &c.effectsPaletteAlpha, true,
        "Fire and smoke particles that take their see-through parts from a colour ramp (flamer "
        "spray, grenade fire and smoke) fade and thin out at their edges as in the game, instead "
        "of drawing as solid blocks. Off = the texture's own edges.");
    AddBool(Fx, "Effects", "PaletteVertexRows", "Effects: ramp colours across effect meshes", R,
        &c.effectsPaletteVertexRows, true,
        "Effect meshes coloured from a colour ramp (the laser rifle's red muzzle ring) take the "
        "ramp's colour at each corner, as in the game, so the ring fades out at its edge. Off = "
        "one colour for the whole mesh.");
    AddBool(Fx, "Effects", "GlowSheets", "Effects: clouds, mist and flames shine evenly", R,
        &c.effectsGlowSheets, true,
        "Mist, distant clouds and flames made of see-through sheets give light in "
        "proportion to how solid they are, as the game draws them. Off = they are dark where you "
        "can see through them and glaring where you cannot. Burning logs and coals only glow with it, "
        "and no lamp lights them.");
    AddBool(Fx, "Effects", "LitSheets", "Effects: foam, mist and steam sheets are lit like smoke", R,
        &c.effectsLitSheets, false,
        "Foam, mist and steam made of see-through sheets take their light layer by layer, like "
        "smoke, which avoids a pattern of dark dots. New, so off for now.");
    AddBool(Fx, "Effects", "SkyLitParticles", "Effects: outdoor smoke lit by the sky", R,
        &c.effectsSkyLitParticles, true,
        "Outdoor smoke and dust take the sky's light, as well as the sun's and the lamps'. Without "
        "it, chimney smoke under a cloudy sky draws almost black, with hard dark edges. Off = lit "
        "by the sun and lamps only.");
    AddBool(Fx, "Effects", "RasterSmoke", "Effects: draw smoke without ray tracing", L,
        &c.effectsRasterSmoke, true,
        "Smoke, dust, steam and mist are drawn over the finished picture instead of being ray "
        "traced, which is much faster in thick smoke. They then no longer show in mirrors, "
        "glass or water. Fire, sparks and other glowing effects stay ray traced. Off = all "
        "effects ray traced. Needs a matching Remix runtime; with an older one this does nothing.");
    AddBool(Fx, "Effects", "SmokeInReflections", "Effects: smoke in mirrors, glass and water", L,
        &c.effectsSmokeInReflections, true,
        "With smoke drawn without ray tracing (the setting above), the smoke shows in mirrors, "
        "glass and water again: a ray-traced copy of it is seen only in reflections, through "
        "glass and in bounced light, never directly. Costs some speed where reflections show "
        "smoke. The player's own effects are left out. Off = smoke drawn without ray tracing "
        "does not show in reflections. Needs a matching Remix runtime; with an older one this "
        "does nothing.");
    AddBool(Fx, "Effects", "SoftDepth", "Effects: mist fades out over the game's own distance", L,
        &c.effectsSoftDepth, true,
        "Smoke, mist and glows fade out in front of walls and floors over the distance the game gives each of "
        "them, so no line shows where they meet. Off = one short distance for all of them.");
    AddFloat(Fx, "Effects", "MaxParticleHalfSize", "Effects: max particle half size", R,
        &c.effectsMaxParticleHalfSize, 2048.0f, 0.0f, 1000000.0f, 16.0,
        "Cap on a particle quad's half width/height in FO4 units (after aspect). Vanilla "
        "systems stay under ~100; anything past the cap is clamped and logged ([Effects] "
        "oversized particle). 0 = no cap.");
    AddBool(Fx, "Effects", "RainSceneParticles", "Effects: rain splash/drip particles", L,
        &c.effectsRainSceneParticles, true,
        "Draw the RainScene splash and drip systems FO4 spawns around the player in rain. "
        "Off leaves them out (A/B for rain artefacts).");
    AddBool(Fx, "Effects", "LensFlares", "Effects: lens flares", L,
        &c.effectsLensFlares, true,
        "The game's lens flares on lights that carry one (explosions, spotlights, fires), drawn by the "
        "fo4_lensflare effect from the game's own sprites.");
    AddFloat(Fx, "Effects", "LensFlareStrength", "Effects: lens flare brightness", L,
        &c.effectsLensFlareStrength, 0.35f, 0.0f, 4.0f, 0.01,
        "How bright the lens flares are (shots, explosions, lamps). 1 is the earlier, much brighter look; "
        "0 hides them.");
    AddBool(Fx, "Effects", "SkipRefraction", "Skip refraction shells", R,
        &c.effectsSkipRefraction, true,
        "Leave out lighting-shader shapes with the Refraction flag: the heat-haze / shockwave "
        "shells of explosions and impacts. The game only uses them to warp the view; drawn by "
        "the path tracer they are solid spheres. Applies whether Effects is on or off.");
    AddBool(Fx, "Effects", "FalloffShells", "Effects: soft-edged shells", R,
        &c.effectsFalloffShells, true,
        "World effect meshes with view-angle falloff (explosion fireball domes, shockwave "
        "shells) fade toward their edges as in the game: each vertex takes the falloff every "
        "frame. Off, they draw as solid shells with hard edges.");
    AddBool(Fx, "Effects", "ImageSpaceValues", "Effects: ImageSpace values for RemixFx", R,
        &c.effectsImageSpaceValues, true,
        "Hand the game's screen effects (an explosion's white flash, blur and radial blur shaped as "
        "in the game, damage and radiation tint) to Remix's fo4_imagespace post effect, and the weather's and "
        "location's grading (saturation, brightness, contrast, tint) to Remix's color grade "
        "(rtx.tonemap.gameGrade).");
    AddBool(Fx, "Effects", "RadialBlur", "Radial blur", L,
        &c.effectsRadialBlur, true,
        "The game's radial blur (explosions, hits, VATS, the edge of some scopes), shaped as in the "
        "game and only while the game draws one. Off: never any radial blur.");
    AddEnum(Fx, "Effects", "LoadingFade", "Fade to black at loading screens", L,
        &c.effectsLoadingFade, 1, kLoadingFadeModes, 3,
        "The picture fades to black before a loading screen (doors, fast travel, loading a save) and back "
        "in after it, as in the original game. Follow the game: the game's own fade, with its timing (where "
        "the game's fade cannot be read, the plugin's own fade is used). Plugin's own fade: a fade of the "
        "length below. Off: the picture cuts straight to the loading screen and back.");
    AddFloat(Fx, "Effects", "LoadingFadeSeconds", "Fade to black: length of the plugin's own fade", L,
        &c.effectsLoadingFadeSeconds, 0.4f, 0.05f, 3.0f, 0.05,
        "Seconds the plugin's own fade takes to go to black, and again to come back after the loading "
        "screen. Only used by \"Plugin's own fade\", or where the game's fade cannot be read.");
    AddBool(Fx, "Effects", "ColourTables", "Game colour grading", L,
        &c.effectsColourTables, true,
        "Use the game's own colour grading for the current weather or place, as the original does on "
        "its finished picture. Days get their richer colours back. Off leaves the picture as it is.");
    AddFloat(Fx, "Effects", "ColourTableStrength", "Game colour grading: strength", L,
        &c.effectsColourTableStrength, 0.5f, 0.0f, 1.0f, 0.05,
        "How much of the game's colour grading is used. 1 = all of it, 0 = none. At 1 the tables, made for the "
        "game's much less saturated picture, push warm colours into clipping.");
    AddFloat(Fx, "Effects", "ColourTableBrightness", "Game colour grading: contrast", L,
        &c.effectsColourTableBrightness, 0.25f, 0.0f, 1.0f, 0.05,
        "The game's grading also darkens shadows and brightens the light parts. This is how much of "
        "that is used. 1 = as in the original, which makes caves and nights very dark here; 0 = "
        "colours only.");
    AddBool(Fx, "Effects", "Distortion", "Effects: heat haze and shockwave distortion", R,
        &c.effectsDistortion, true,
        "The game's refraction shells (an explosion's heat-haze sphere, shockwaves) bend the view "
        "behind them, through Remix's distortion volumes and the fo4_imagespace post effect. "
        "Needs Remix Plus with Remix API 1.9.");
    AddBool(Fx, "Effects", "LiveMeshes", "Effects: animated effect meshes", R,
        &c.effectsLiveMeshes, true,
        "Animated effect meshes (explosion shockwaves, fireball domes and rings) follow the "
        "game's live colour, glow, alpha and texture scrolling every frame. Off, they keep the "
        "colour of their first frame (a shockwave stays blue, a ring that starts black stays "
        "black).");
    AddFloat(Fx, "Effects", "SkipBelowPixels", "Effects: smallest step of moving pictures", L,
        &c.effectsSkipBelowPixels, 0.5f, 0.0f, 100000.0f, 0.1,
        "Mist, foam and glows whose picture moves are sent to Remix again only once it has moved this many "
        "pixels on the screen (for a picture 1080 lines high). Saves time where they are far away. "
        "0 = every change.");
    AddBool(Fx, "Effects", "AnimatedAlpha", "Effects: dissolving meshes", R,
        &c.effectsAnimatedAlpha, true,
        "Lighting-shader meshes with an animated alpha threshold (plasma / cryo goo, ash piles, "
        "fading impact meshes) become effects: drawn per frame with the game's live threshold "
        "and alpha, so they grow and dissolve. With Effects off they are left out.");
    AddBool(Fx, "Effects", "Log", "Effects: log", L, &c.effectsLog, true,
        "Capped [Effects] log lines: classification, particle layout, submits.");

    // ---- Sky / weather (the research notes) ----
    const char* Wx = "Weather";
    AddBool(Wx, "Weather", "Enabled", "Report the game weather to Remix", L, &c.weatherEnabled, false,
        "Tell the runtime which weather the game shows (FormID, EditorID and class) and how far its "
        "transition is, so the Remix weather preset bound to it takes over the sky. The presets are "
        "files in rtx-remix/weather, edited in the Remix menu under Sky > Weather. Off = the Remix sky "
        "ignores the game's weather.");
    AddBool(Wx, "Weather", "Log", "Weather: log", L, &c.weatherLog, true,
        "Log [Weather] lines when the game's current or outgoing weather changes.");
    AddBool(Wx, "Weather", "MoonPhases", "Weather: moon phases", L, &c.weatherMoonPhases, false,
        "The moon waxes and wanes as in the game, and its light with it: nights around the new moon get "
        "very little. Off = always a full moon, so every night is equally bright, like in the game.");
    AddBool(Wx, "Weather", "MoonThroughClouds", "Weather: moonlight under clouds", L,
        &c.weatherMoonThroughClouds, true,
        "The game hides the moon in rain and overcast weather. Remix's clouds already dim the "
        "moonlight, so the moon stays while it is up and rainy nights are lit as in the game. "
        "Off = rainy and overcast nights get starlight only and are nearly black.");
    AddBool(Wx, "Weather", "RuntimePrecipitation", "Weather: Remix rain and snow", L,
        &c.weatherRuntimePrecipitation, false,
        "Remix's raster particles draw the rain and snow (amounts from the weather presets' "
        "weather.rain / weather.snow; needs rtx.rasterParticles.enable), and the game's falling "
        "rain sheets are left out of the path-traced scene. Puddle ripples and splashes stay. "
        "Off = the game's rain sheets are path traced as blended geometry.");
    AddBool(Wx, "Weather", "WetSurfaces", "Rain makes surfaces wet", L, &c.weatherWetSurfaces, false,
        "While it rains, streets, walls and other surfaces under the open sky get darker and shiny, and dry again "
        "afterwards, at the game's own pace. Surfaces under a roof stay dry. Off = everything looks dry in the rain.");
    AddFloat(Wx, "Weather", "PrecipitationWind", "Weather: rain wind (m/s)", L,
        &c.weatherPrecipitationWind, 3.0f, 0.0f, 50.0f, 0.1,
        "How far the weather's wind blows Remix's rain and snow: metres per second at the "
        "weather's full wind speed, along the weather's wind direction (WTHR DATA).");
    AddFloat(Wx, "Weather", "MoonlightColor", "Moonlight colour from the game", L, &c.weatherMoonlightColor,
        1.6f, 0.0f, 2.0f, 0.05,
        "How much of the game's night light colour the sky's moon takes: its light on the scene, the "
        "moonlit sky and clouds, and the fog it lights. The game lights its nights with a blue moonlight; "
        "the real moon is almost white, which leaves the night grey. 0 = the real moon's colour, 1 = the "
        "game's colour, above 1 = bluer still (1.6, the default, comes closest to the game's night on "
        "screen). Brightness stays the moon's own.");
    AddBool(Wx, "GameSky", "SunlightGameCurve", "Sun weakens and reddens as in the game", L,
        &c.gameSkySunlightGameCurve, false,
        "Overcast days get much less direct sun and evenings a much redder one, as strongly as in the game. Off = a "
        "milder change. The brightness of the picture was tuned with this off.");
    AddFloat(Wx, "GameSky", "ExposureStrength", "Dull weather darkens the picture", L, &c.gameSkyExposureStrength,
        2.0f, 0.0f, 4.0f, 0.05,
        "How much darker overcast, rain and storms look than sunshine, by day. 0 = every weather equally bright.");
    AddBool(Wx, "GameSky", "ClosedInteriors", "No daylight in closed interiors", L, &c.gameSkyClosedInteriors, true,
        "Switches sun, moon and sky light off in interiors where the game shows no sky and no window is "
        "open. Without it, daylight leaks in through gaps in the walls, as on the Prydwen's decks.");
    AddFloat(Wx, "GameSky", "InteriorNightDimming", "Darken dim interiors like a night", L,
        &c.gameSkyInteriorNightDimming, 0.25f, 0.0f, 1.0f, 0.05,
        "Remix darkens every dim scene so that nights look like night. How much of that applies in interiors: 0 = none, "
        "1 = as much as outdoors. 0.25 comes closest to the original game.");
    AddFloat(Wx, "GameSky", "InteriorExposure", "Interior brightness (stops)", L, &c.gameSkyInteriorExposure,
        0.0f, -4.0f, 6.0f, 0.05,
        "Makes all interiors brighter (above 0) or darker (below 0). One stop up is twice the light.");

    // How each weather looks is the runtime's weather presets (rtx-remix/weather,
    // Remix menu > Sky > Weather), bound to the ids reported above.

    // ---- Water ----
    const char* Wa = "Water";
    AddBool(Wa, "Water", "CalmWaves", "Water: calm, fine waves", R, &c.waterCalmWaves, true,
        "Draw water with fine waves of every size, as a light wind makes them. Off = the game's own "
        "wave pictures, which are so steep that the sun breaks into large white spots on them. "
        "Applies to water loaded after the change (Materials > Re-resolve materials for water "
        "already in view).");
    AddFloat(Wa, "Water", "WaveStrength", "Water: wave strength", R, &c.waterWaveStrength,
        1.0f, 0.0f, 8.0f, 0.05,
        "How steep the calm waves are. 0 = a mirror, 1 = a lake in a light wind, 2 = choppy. "
        "Applies to water loaded after the change.");
    AddBool(Wa, "Water", "WorldSpaceUVs", "World-space water UVs", R, &c.waterWorldUVs, true,
        "Map the water normal maps with world-space planar UVs, as the game's water shader does, "
        "instead of the mesh UVs (stretched or collapsed ripples, broken tangent frame).");
    AddFloat(Wa, "Water", "UvTileSize", "UV tile size", R, &c.waterUvTileSize,
        0.0f, 0.0f, 65536.0f, 16.0,
        "World units per primary normal-map tile. 0 = 1120 with calm waves, else from the water form (layer 1 UV scale).");
    AddBool(Wa, "Water", "SyncAnimation", "Sync animation to water form", L, &c.waterSyncAnimation, true,
        "Drive the runtime's two animated normal samples (scroll velocities, second-layer UV "
        "scale) from the water form's layer 1 and 2 settings. Off leaves the runtime's own values.");
    AddFloat(Wa, "Water", "AnimationSpeed", "Animation speed", L, &c.waterAnimationSpeed,
        1.0f, 0.0f, 20.0f, 0.05, "Multiplier on the synced scroll velocities.");
    AddBool(Wa, "Water", "LodWaterResidency", "Hide LOD water under loaded cells", R,
        &c.waterLodResidency, true,
        "Treat water under the worldspace LOD tree as an LOD chunk, so the chunk filters hide it "
        "where loaded cells draw their own water (the coplanar pair z-fights and flashes).");
    AddBool(Wa, "Water", "SkipDisplacementQuads", "Skip wading/displacement quads", R,
        &c.waterSkipDisplacement, true,
        "Do not submit the game's wading/displacement water quads (per-actor ripple-simulation "
        "planes, not a visible surface; submitted they sit on the water and flicker around "
        "wading actors).");
    AddFloat(Wa, "Water", "Clarity", "Water clarity", R, &c.waterClarity,
        1.0f, 0.1f, 20.0f, 0.1,
        "How far you can see into water. 1 = as deep as the game's own fog for each kind of "
        "water (puddles and creeks are clear near the edge and darker where deep, lakes and "
        "the sea further). 2 = twice as clear, 0.5 = twice as murky. Applies to water loaded "
        "after the change (Materials > Re-resolve materials for water already in view).");
    AddBool(Wa, "Water", "UnderwaterMedium", "Underwater camera medium", L,
        &c.waterUnderwaterMedium, true,
        "While the camera is below the water surface, make an absorbing translucent water "
        "medium the camera medium (murk + tint on everything seen underwater); cleared above "
        "water. Also enables the runtime's rtx.underwater look (caustics, depth murk) when "
        "the runtime has it.");
    AddFloat(Wa, "Water", "UnderwaterColorR", "Underwater colour R", L,
        &c.waterUnderwaterColor[0], 0.12f, 0.0f, 1.0f, 0.01,
        "Underwater medium transmittance colour: what is left of white light after "
        "Underwater distance.");
    AddFloat(Wa, "Water", "UnderwaterColorG", "Underwater colour G", L,
        &c.waterUnderwaterColor[1], 0.30f, 0.0f, 1.0f, 0.01, "");
    AddFloat(Wa, "Water", "UnderwaterColorB", "Underwater colour B", L,
        &c.waterUnderwaterColor[2], 0.55f, 0.0f, 1.0f, 0.01, "");
    AddFloat(Wa, "Water", "UnderwaterDistance", "Underwater distance", L,
        &c.waterUnderwaterDistance, 105.0f, 1.0f, 100000.0f, 5.0,
        "Game units over which light is reduced to the underwater colour (~70 per metre). "
        "Smaller = murkier.");

    // ---- View model ----
    const char* Vm = "View model";
    AddBool(Vm, "ViewModel", "Enabled", "First-person view model", L, &c.viewModelEnabled, true,
        "Render the first-person arms/weapon/Pip-Boy. First-person geometry skipped while off "
        "may need Re-resolve materials after turning it back on.");
    AddBool(Vm, "ViewModel", "BoneConventionFix", "Bone convention fix", L,
        &c.viewModelBoneConventionFix, true, "");
    AddBool(Vm, "ViewModel", "SeparateCamera", "Separate camera", L, &c.viewModelSeparateCamera, true,
        "Submit a VIEW_MODEL camera with the game's first-person FOV.");
    AddBool(Vm, "ViewModel", "SightOffset", "Sight camera offset", L, &c.viewModelSightOffset, true,
        "While aiming, move the view model by the sight's camera offset, as the game moves its "
        "camera, so reflex sights and scopes line up with the screen center.");
    AddBool(Vm, "ViewModel", "AnchorNiCamera", "Anchor on first-person camera", L,
        &c.viewModelAnchorNiCamera, true,
        "Place the view model from the first-person camera node the game renders from, "
        "instead of the Camera bone it hangs under.");
    AddBool(Vm, "ViewModel", "ReticleOnSight", "Reticle on sight glass", L,
        &c.viewModelReticleOnSight, true,
        "Draw a sight reticle on the sight's glass instead of far in front of the weapon. "
        "Its screen position stays the same.");
    AddFloat(Vm, "ViewModel", "FovOverride", "FOV override", L, &c.viewModelFovOverride,
        0.0f, 0.0f, 179.0f, 0.1, "Vertical FOV for the view-model camera. 0 = auto.");
    AddBool(Vm, "ViewModel", "CategoryTag", "View-model category tag", L, &c.viewModelCategoryTag, true, "");
    AddUInt(Vm, "ViewModel", "ScreenRefreshFrames", "Screen refresh frames", L,
        &c.viewModelScreenRefreshFrames, 12, 0, 600, 1,
        "Refresh period of live render-target textures on meshes. 0 = off. The Pip-Boy "
        "screen feed does not use it: it updates every frame.");
    AddBool(Vm, "ViewModel", "PipboyScreenFeed", "Pip-Boy screen feed", L, &c.pipboyScreenFeed, true,
        "Show the Pip-Boy UI on the wrist screen, updated every frame on the GPU. Needs a runtime "
        "with remixapi_ReplaceD3D11TextureEx; without it the Pip-Boy shows as a panel.");
    AddFloat(Vm, "ViewModel", "PipboyScreenTintR", "Pip-Boy tint R", L, &c.pipboyScreenTintR,
        0.08f, 0.0f, 1.0f, 0.005, "");
    AddFloat(Vm, "ViewModel", "PipboyScreenTintG", "Pip-Boy tint G", L, &c.pipboyScreenTintG,
        1.0f, 0.0f, 1.0f, 0.005, "");
    AddFloat(Vm, "ViewModel", "PipboyScreenTintB", "Pip-Boy tint B", L, &c.pipboyScreenTintB,
        0.09f, 0.0f, 1.0f, 0.005, "");
    AddFloat(Vm, "ViewModel", "PipboyScreenEmissiveScale", "Pip-Boy emissive scale", R,
        &c.pipboyScreenEmissiveScale, 1.5f, 0.0f, 100.0f, 0.01, "");
    AddBool(Vm, "ViewModel", "GlowFollowsExposure", "Pip-Boy screen and lights keep their brightness", L,
        &c.viewModelGlowFollowsExposure, true,
        "The Pip-Boy screen, its lights and other glowing parts of your hands and weapon look as bright as in the "
        "game, also in dark places. Off: auto exposure brightens them along with a dark scene, and the Pip-Boy "
        "screen turns into flat bright green. Needs a runtime from 2026-12-15 or later.");
    AddFloat(Vm, "ViewModel", "GlowReferenceExposure", "Pip-Boy screen and lights brightness", L,
        &c.viewModelGlowReferenceExposure, 1.15f, 0.01f, 64.0f, 0.01,
        "How bright they are while the setting above is on. Higher = brighter. 1.15 matches the look with auto "
        "exposure off.");

    // ---- Skinning ----
    const char* Sk = "Skinning";
    AddBool(Sk, "Skinning", "Enabled", "Skinned meshes", R, &c.skinningEnabled, true,
        "Extract and animate characters and creatures.");
    AddBool(Sk, "Skinning", "LiveFaces", "Moving faces", L, &c.liveFaces, true,
        "People move their lips, blink and show moods. Off = every face keeps the look it first appeared with.");
    AddUInt(Sk, "Skinning", "FaceEveryTicks", "Look at each face every ... frames", L, &c.faceEveryTicks, 2, 0, 600, 1,
        "Higher = less work, but lips move less smoothly.");
    AddUInt(Sk, "Skinning", "FacesPerTick", "Most faces updated in one frame", L, &c.facesPerTick, 8, 0, 1000, 1,
        "The others wait for the next frame.");
    AddUInt(Sk, "Skinning", "OffscreenUpdateInterval", "Off-screen bone update interval", L,
        &c.skinnedOffscreenUpdateInterval, 2, 1, 60, 1,
        "Ticks between bone updates for actors outside the view and beyond the keep radius. "
        "1 = every tick. They still animate in reflections and shadows, at this rate.");
    AddFloat(Sk, "Skinning", "FarUpdateDistance", "Far bone update distance", L,
        &c.skinnedFarUpdateDistance, 6000.0f, 0.0f, 100000.0f, 64.0,
        "Actors farther than this (game units) update bones every Far bone update interval "
        "ticks. 0 = off.");
    AddUInt(Sk, "Skinning", "FarUpdateInterval", "Far bone update interval", L,
        &c.skinnedFarUpdateInterval, 2, 1, 60, 1, "Ticks between bone updates for far actors.");
    AddFloat(Sk, "Skinning", "ThrottleKeepRadius", "Bone throttle keep radius", L,
        &c.skinnedThrottleKeepRadius, 1024.0f, 0.0f, 100000.0f, 16.0,
        "Actors this close to the camera always update bones every tick.");
    AddBool(Sk, "Skinning", "StaleHideOnScreenOnly", "Hide undrawn actors only on screen", L,
        &c.skinnedStaleOnScreenOnly, true,
        "An actor the game stopped drawing is dropped only when it is near the camera or in "
        "view; off screen it keeps drawing (shadows, reflections) instead of being rebuilt "
        "when you turn back. Off = drop every undrawn actor (old behaviour).");
    AddBool(Sk, "Skinning", "ResidencyFromEngine", "Actor residency from engine load state", L,
        &c.skinnedResidencyFromEngine, true,
        "Keep an actor in the scene while its 3D is loaded, it is enabled and its cell is "
        "attached, even when the game culls or occludes it; each part keeps its last "
        "drawn/hidden state (hats over hair) until the actor is drawn again. Unloaded, "
        "disabled or detached actors drop even off screen. The player keeps the old logic. "
        "Off = the stale-draw logic only.");
    AddUInt(Sk, "Skinning", "ResidencyHeldUpdateInterval", "Bone interval for undrawn resident actors", L,
        &c.skinnedResidencyHeldUpdateInterval, 4, 1, 60, 1,
        "Ticks between bone updates for actors kept only because they are loaded (the game "
        "is not drawing them; they show in shadows and reflections). 1 = normal throttle.");
    AddBool(Sk, "Skinning", "SyncRigidAttachments", "Sync rigid attachments to bones", L,
        &c.skinnedSyncRigidAttachments, true,
        "Re-read the pose of rigid parts attached to actors and the 1st-person view (hair "
        "pieces, weapons and mods, helmets, Pip-Boy) every frame at the same moment as the "
        "bones, so they no longer run ahead of or behind the body. Off = the pose captured "
        "when the game renders the part (old behaviour).");
    AddUInt(Sk, "Skinning", "BoneSource", "Animation sample point (1 = render, 0 = present)", L,
        &c.skinnedBoneSource, 1, 0, 1, 1,
        "1 = take bones, attached parts and the camera when the game renders the frame (the "
        "pose it drew). 0 = read them at present, when the game may already be updating the "
        "next frame (stop-motion / lag).");
    AddBool(Sk, "Skinning", "RenderCaptureUnlocked", "Render bone snapshot outside lock", L,
        &c.skinnedRenderCaptureUnlocked, true,
        "The render-time bone snapshot copies each actor's bones without holding the skinned "
        "registry lock, so the game's render threads no longer queue behind each other. "
        "Same bones. Off = copy under the lock (old).");
    AddBool(Sk, "Skinning", "DismemberSegments", "Hide dismemberment caps (segments)", R,
        &c.skinnedDismemberSegments, true,
        "Actor meshes draw only the segments the game shows, so gore caps and neck stumps stay "
        "hidden on intact NPCs; a part is rebuilt when a limb is severed. Off = the whole mesh, "
        "caps included. Log: [Dismember].");
    AddBool(Sk, "Skinning", "FollowBodyChanges", "Follow changed bodies", L,
        &c.skinnedFollowBodyChanges, true,
        "A body that a mod reshapes while it is there (sliders, weight) is made again. Off = it keeps the shape it had when "
        "it was first drawn. Log: [Skinning].");
    AddBool(Sk, "Skinning", "HideAppCulledParts", "Hide app-culled actor parts", L,
        &c.skinnedHideAppCulledParts, true,
        "Skip skinned parts the game has hidden with the app-culled flag (cap shapes, suppressed "
        "pieces). Off = draw them anyway.");
    AddBool(Sk, "Skinning", "FaceGenSegments", "Hide neck gore (FaceGen segments)", R,
        &c.faceGenSegments, true,
        "FaceGen head parts also draw only the segments the game shows, so the neck gore stays "
        "hidden on intact NPCs and appears on decapitation. Needs DismemberSegments. Off = FaceGen "
        "parts drawn whole. Log: [Dismember], [GoreDiag].");
    AddBool(Sk, "Skinning", "BoneGuard", "Guard against torn bone sets", L,
        &c.skinnedBoneGuard, true,
        "A skinned part whose bones are spread far wider than its bind pose allows (one bone "
        "left at a rest value, often near the world origin) keeps its last good bones, or is "
        "hidden if it has none, until its bones look sane again. Off = send every bone set as "
        "read. Log: [SkinGuard].");
    AddFloat(Sk, "Skinning", "BoneGuardFactor", "Bone guard spread factor", L,
        &c.skinnedBoneGuardFactor, 8.0f, 2.0f, 1000.0f, 0.5,
        "Allowed bone spread, as a multiple of the part's bind-pose extent (plus 256 units). "
        "Higher = fewer parts held.");
    AddBool(Sk, "Skinning", "RebindWait", "Wait for re-bound bones", L,
        &c.skinnedRebindWait, true,
        "When a skinned part is bound to new bones (it loads, or the engine re-attaches a head "
        "or outfit to a rebuilt skeleton), its bones are not sent until the engine has posed "
        "them in the part's scene graph. The part keeps its last pose meanwhile. Off = send "
        "new bones as soon as they are read. Log: [SkinRebind].");
    AddBool(Sk, "Skinning", "BodyWeight", "Body weight shape", L,
        &c.skinnedBoneAxisScales, true,
        "Give characters the body shape the game gives them: thin, muscular or large builds "
        "widen or narrow the body, clothes and armour. Off = every character has the same "
        "base build (slimmer than in the game). Log: [BoneScale].");

    // ---- Precombines ----
    const char* Pc = "Precombines";
    AddBool(Pc, "Precombines", "MergeInstanceExpansion", "Merge instance expansion", R,
        &c.mergeInstanceExpansion, true, "");
    AddBool(Pc, "Precombines", "MergeInstanceRowVector", "Merge instance row vector", R,
        &c.mergeInstanceRowVector, true, "");
    AddBool(Pc, "Precombines", "MergeInstanceConjugate", "Merge instance conjugate", R,
        &c.mergeInstanceConjugate, false, "");
    AddBool(Pc, "Precombines", "MergeInstanceDrawCapture", "Merge instance draw capture", R,
        &c.mergeInstanceDrawCapture, true, "");
    AddBool(Pc, "Precombines", "MergeTwoSided", "Draw merged pieces from both sides", R, &c.mergeTwoSided, true,
        "Off: only pieces whose material is two-sided in the game are.");
    AddBool(Pc, "Precombines", "MergeShareSubMeshes", "Share kit pieces across buildings", R,
        &c.mergeShareSubMeshes, false,
        "Let identical precombine pieces from different buildings share one mesh and one "
        "GPU-instanced draw. Off keeps sharing inside each building (the behaviour before "
        "2026-09-22). Suspect for buildings rendering scattered.");

    // ---- Grass and terrain ----
    const char* Gt = "Grass and terrain";
    AddFloat(Gt, "Foliage", "LeafLight", "Light through leaves", R, &c.leafLight, 1.0f, 0.0f, 3.0f, 0.1,
        "How much sunlight comes through leaves, needles and grass, so that they glow against the light instead of "
        "turning black. 1 = as much as in the game, 2 = twice, 0 = none.");
    AddBool(Gt, "Grass", "ExpandInstances", "Grass: draw every placement", R,
        &c.grassInstances, true,
        "Engine grass is one model plus lists of placements the game's vertex shader "
        "applies. On: read the model correctly and draw it at every placement as one "
        "GPU-instanced draw, updated as cells add or drop grass. Off = the old behaviour "
        "(one untextured copy at the block origin, so grass is missing). Log: [Grass].");
    AddUInt(Gt, "Grass", "MaxInstancesPerShape", "Grass: max placements per shape", R,
        &c.grassMaxInstancesPerShape, 4096, 0, 65536, 64,
        "Placements drawn per grass model and 12x12-cell block, nearest to the player "
        "first. 0 = no cap.");
    AddFloat(Gt, "Grass", "MaxDistance", "Grass: max distance", R, &c.grassMaxDistance,
        8192.0f, 0.0f, 100000.0f, 256.0,
        "Leave out placements farther than this from the player (world units; one cell is "
        "4096). The list is updated after the player walks a quarter of it. 0 = no limit.");
    AddFloat(Gt, "Grass", "TrimCellSize", "Grass: trim cell size", L, &c.grassTrimCellSize,
        1024.0f, 0.0f, 16384.0f, 128.0,
        "When a grass model has more placements in range than the cap, keep whole square "
        "cells of this size (world units), nearest first. A kept cell stays until another "
        "cell is a full cell nearer, so walking only adds and drops cells at the edge. "
        "0 = the nearest placements one by one.");
    AddBool(Gt, "Foliage", "WindAnimation", "Foliage: trees sway in the wind", R,
        &c.windAnimation, false,
        "Loose trees and shrubs near you sway with the game's wind, the way the game moves them. "
        "Needs a Remix runtime that supports it and its \"tree wind\" option on; otherwise nothing "
        "changes. Trees that are part of merged building chunks (most trees in settlements) stay "
        "still. Use Re-resolve materials after changing. Log: [WindAnim].");
    AddFloat(Gt, "Foliage", "WindRadius", "Foliage: tree sway distance", L, &c.windRadius,
        WIND_RADIUS_DEFAULT, 0.0f, 100000.0f, 70.0,
        "Trees farther than this from the camera stay still (world units; 70 = 1 m). The sway "
        "fades out over the outer quarter.");
    AddUInt(Gt, "Foliage", "WindMaxTrees", "Foliage: most swaying trees", L,
        &c.windMaxTrees, WIND_MAX_TREES_DEFAULT, 0, 1024, 1,
        "At most this many trees sway at once, nearest first. Each one costs a copy of its "
        "vertices in video memory and a little GPU time per frame.");
    AddBool(Gt, "Foliage", "WindGrass", "Foliage: grass sways in the wind", R,
        &c.windGrass, false,
        "Grass leans with the game's wind, each tuft as a whole. Needs a Remix runtime that "
        "supports it and its \"grass wind\" option on; otherwise nothing changes. Off by default "
        "until checked against the game's own grass. Use Re-resolve materials after changing.");
    AddFloat(Gt, "Foliage", "WindGrassAmplitude", "Foliage: grass sway strength", L,
        &c.windGrassAmplitude, 1.0f, 0.0f, 10.0f, 0.05,
        "How far grass leans: 1 = the game's own amount, 0.5 = half, 0 = still.");
    AddEnum(Gt, "Foliage", "PlantLook", "Foliage: look of the new plants", L, &c.plantLook, 0, kPlantLooks, 4,
        "The look of the trees, bushes and grass in the FO4RTX-Plants mod. Dead is closest to the game. Plants without "
        "a look of their own for a season keep the dead one. The plants load again when you change it, which takes a "
        "moment. Without that mod nothing changes. Log: [PlantLook].");
    s_settings.back().userMenu = true;
    AddBool(Gt, "Foliage", "MeshOverrides", "Foliage: solid blade meshes", R,
        &c.foliageMeshOverrides, false,
        "Replace alpha-tested foliage cards with generated meshes from Data/FO4Remix/MeshOverrides "
        "(tools/foliage_mesher): solid blades / branches (opaque, no alpha test) for grass and "
        "twig shrubs, tight alpha cards (most empty area removed) for leafy cards. Matched by the "
        "object's model path, else an exact geometry fingerprint (grass, precombines); anything "
        "unmatched keeps its card and is listed in the census log. Placements and transforms are "
        "unchanged. For the generator's own output; mods replace meshes with Remix USD "
        "replacements keyed by the stable keys (Replacements). Use Re-resolve materials after "
        "changing. Log: [MeshOverride].");

    const char* Rp = "Replacements";
    AddAction(Rp, "FO4.Action.PickAssetKeys", "Log asset keys at the crosshair",
        "Next frame: log the stable keys and names of the object at the screen center and of the "
        "light nearest the view direction ([AssetKey] pick lines), and copy their Remix prim names "
        "(mesh_..., mat_..., light_...) to the clipboard.");
    AddBool(Rp, "Replacements", "StableMeshKeys", "Stable mesh keys", R, &c.stableMeshKeys, true,
        "Give each mesh a key built from its model path, shape name and shape index (else its "
        "content), so a Remix mod's mesh_<key> replacement matches in every session. The previous "
        "mesh hash stays an alias, so replacements made against it keep matching. Off = meshes "
        "are keyed by their hash only.");
    AddBool(Rp, "Replacements", "StableMaterialKeys", "Stable material keys", R, &c.stableMaterialKeys,
        true,
        "Give each lighting material a key built from its diffuse, normal and smoothness texture "
        "file names, so a Remix mod's mat_<key> replacement matches in every session. The runtime "
        "tries the key first, then the material's content hash. Off = materials are keyed by "
        "their content hash only.");
    AddBool(Rp, "Replacements", "StableLightKeys", "Stable light keys", R, &c.stableLightKeys, true,
        "Give each light a key built from its reference's plugin file and local form ID, or from "
        "its place in its owner's model, so a Remix mod's light_<key> replacement matches in every "
        "session and load order. The light hash stays the fallback. Applies to lights created "
        "after the change.");
    AddBool(Rp, "Replacements", "LogAssetKeys", "Log asset keys", L, &c.logAssetKeys, false,
        "Log each new mesh, material and light key once with its name ([AssetKey] lines, at most "
        "20000 a session).");
    AddBool(Rp, "Replacements", "SplitPlacedShapes", "Replacements in baked scenery", R, &c.splitPlacedShapes, true,
        "Many plants are baked into larger pieces of scenery. This finds them there, so that a "
        "Remix mod replaces them too. Off = baked plants of this kind keep the game's look.");
    AddBool(Gt, "Terrain", "BlendLayers", "Terrain: blend texture layers", R,
        &c.terrainBlendLayers, true,
        "Render each landscape quadrant's texture layers (up to four, blended by the "
        "per-vertex weights the game uses) into one albedo, normal and smoothness texture "
        "on the GPU. Off = the old behaviour (first layer only). Log: [Terrain].");
    AddUInt(Gt, "Terrain", "LayerMode", "Terrain: layer mode (0 bake, 1 layers)", R,
        &c.terrainLayerMode, 1, 0, 1, 1,
        "How the layers are drawn. 1 = each triangle with its strongest layer's own textures "
        "at the game's tiling, and its second layer blended on top as a decal: full texture "
        "detail. 0 = the blend baked into one texture set per quadrant (BakeSize): coarse. "
        "Applies to quadrants resolved after the change.");
    AddFloat(Gt, "Terrain", "LayerMinAlpha", "Terrain: min overlay alpha", R,
        &c.terrainLayerMinAlpha, 0.02f, 0.0f, 1.0f, 0.01,
        "Layer mode: a triangle's second layer is drawn only where it reaches this blend "
        "weight at one corner at least.");
    AddUInt(Gt, "Terrain", "BakeSize", "Terrain: baked texture size", R,
        &c.terrainBakeSize, 512, 128, 4096, 128,
        "Edge of the baked textures per quadrant (2048 world units). VRAM per quadrant: "
        "512 = ~4 MiB, 1024 = ~16 MiB, 2048 = ~64 MiB. Applies to quadrants resolved "
        "after the change.");
    AddUInt(Gt, "Terrain", "BakeSizeNear", "Terrain: near baked size", R,
        &c.terrainBakeSizeNear, 1024, 0, 4096, 128,
        "Baked texture edge for quadrants within the near radius when they load. "
        "0 = use BakeSize everywhere.");
    AddFloat(Gt, "Terrain", "BakeNearRadius", "Terrain: near radius", R,
        &c.terrainBakeNearRadius, 4096.0f, 0.0f, 65536.0f, 256.0,
        "Quadrants whose centre is this close to the player when they load use "
        "BakeSizeNear (world units; one cell is 4096).");

    // ---- Overlay / camera / capture / diagnostics ----
    const char* O = "Overlay and camera";
    AddBool(O, "Performance", "GpuHudOverlay", "GPU HUD overlay", L, &c.gpuHudOverlay, true,
        "Hand the UI render targets to the runtime on the GPU instead of reading them back "
        "and uploading them every frame. Falls back to the CPU path on older runtimes.");
    AddBool(O, "Overlay", "HudOverlayEnabled", "HUD overlay", L, &c.hudOverlayEnabled, true,
        "Composite the game UI into the Remix output.");
    AddBool(O, "Overlay", "MultiLayerCapture", "Multi-layer UI capture", L, &c.overlayMultiLayer, true, "");
    AddBool(O, "Overlay", "CaptureMainMenu", "Capture main menu", L, &c.captureMainMenu, true, "");
    AddEnum(O, "Overlay", "PipboyPresentation", "Pip-Boy presentation", L, &c.pipboyPresentation, 2,
        kPipboyPresentations, 3,
        "Follow the game: on the wrist screen while the game shows the wrist Pip-Boy, on "
        "the game's own full-screen Pip-Boy geometry otherwise (Power Armor, Pip-Boy "
        "removed; needs the menu screen projector, else a panel). Panel only: always the panel. "
        "Both: wrist and panel at once (the old duplicated screen). Terminals show on their own "
        "screen through the menu screen projector, else as a panel.");
    AddBool(O, "Overlay", "PipboyUseFinalTarget", "Pip-Boy: use renderer's final target", L,
        &c.pipboyUseFinalTarget, true,
        "Show the Pip-Boy renderer's final 876x700 target, drawn after its menu layer "
        "(with the gamepad cursor), instead of the menu layer itself.");
    AddBool(O, "Overlay", "Interface3DCapture", "Interface 3D capture (Power Armor HUD, menu 3D)", L,
        &c.interface3dCapture, true,
        "Capture what the game's interface 3D renderers draw straight into its own frame, "
        "which Remix replaces: the Power Armor helmet HUD and menu 3D such as the lockpicking "
        "lock. Composited with the rest of the UI.");
    AddBool(O, "Overlay", "Interface3DCaptureRain", "Power Armor visor rain capture", L,
        &c.interface3dCaptureRain, false,
        "Same capture for the rain drops on the Power Armor visor. Experimental: the effect "
        "may sample the game's own (hidden) frame.");
    AddBool(O, "Overlay", "KeepInterface3DOutOfWorld", "Keep interface 3D out of the world", L,
        &c.keepInterface3DOutOfWorld, true,
        "The HUD glass and shadow quads, menu backgrounds and other interface 3D the game draws "
        "with its own camera are not sent to the path tracer as world meshes. Off: they float "
        "near the world origin, show in reflections and cast shadows. Takes effect for shapes "
        "seen after the change.");
    AddBool(O, "Overlay", "WorkshopHighlight", "Workshop: outline on the selected object", L,
        &c.workshopHighlight, true,
        "In workshop mode, show the game's own coloured outline on the object you aim at or place "
        "(red when it cannot be placed). Off: the object is covered in rainbow colours.");
    AddBool(O, "Overlay", "MenuScreenProjector", "Menus on their screen meshes", L,
        &c.menuScreenProjector, true,
        "Draw terminals and the Power Armor Pip-Boy on the screen meshes the game shows them on, "
        "with the game's camera, so they sit where the cursor hits them. Off: they show as a "
        "centered panel. Game 1.10.163, 1.10.984, 1.11.191 and 1.11.240 only.");
    AddBool(O, "Overlay", "ScreenSpaceMenuCapture", "Capture screen-space menus (cursor)", L,
        &c.screenSpaceMenuCapture, true,
        "Capture the menus the game draws straight into its own frame, which Remix replaces "
        "(the mouse cursor over the Pip-Boy), and composite them above the rest of the UI.");
    AddBool(O, "Overlay", "OtherMenus", "Show menus of other mods", L, &c.otherMenus, true,
        "Menus and displays that other mods draw themselves show on top of the Remix picture. Log: [OtherMenus].");
    AddEnum(O, "Overlay", "UiAlphaMode", "UI alpha mode", L, &c.overlayUiAlphaMode, 0,
        kUiAlphaModes, 2,
        "How the captured UI colour is weighted. Premultiplied: Scaleform's own output, faint "
        "glow adds light at full strength. Straight: colour weighted by alpha again, so faint "
        "glow and soft edges fall off as alpha squared (SrcAlpha/InvSrcAlpha composite).");
    AddFloat(O, "Overlay", "UiAlphaCutoff", "UI alpha cutoff", L, &c.overlayUiAlphaCutoff,
        0.005f, 0.0f, 1.0f, 0.005,
        "UI pixels with alpha at or below this are dropped (kills the faint glow halo). "
        "Runs on the GPU HUD overlay when the runtime supports it, otherwise uses the CPU path.");
    AddEnum(O, "Overlay", "UiGamma", "UI gamma", L, &c.overlayUiGamma, 0, kUiGammaModes, 3,
        "Colour transfer applied to the captured UI. Anything but As captured bypasses the "
        "GPU HUD overlay.");
    AddUInt(O, "Overlay", "UiSkipLayerMask", "UI skip layer mask", L, &c.overlayUiSkipLayerMask,
        0, 0, 255, 1,
        "Bit i drops recorded UI layer #i (numbering from the [UILayer] log lines).");
    AddUInt(O, "Overlay", "UiHiddenClearFrames", "UI hidden clear frames", L,
        &c.overlayUiHiddenClearFrames, 4, 0, 600, 1,
        "Clear the overlay after this many frames with no UI drawn (console tm, hidden HUD). "
        "0 = keep the last UI image forever.");
    AddBool(O, "Overlay", "RestoreLegacyInput", "Restore legacy input", S, &c.restoreLegacyInput, false, "");
    AddBool(O, "Camera", "FovFromFrustum", "FOV from frustum", L, &c.cameraFovFromFrustum, true,
        "Read the live NiCamera frustum for FOV/aspect/near/far.");
    AddBool(O, "Camera", "LatchWithBones", "Sample camera with the bones", L,
        &c.cameraLatchWithBones, true,
        "Take the camera at the same moment as the skinned bones and attached parts, so "
        "characters and held items cannot trail the view by a frame. Off = read the camera "
        "when the Remix frame starts (old behaviour).");

    const char* Ou = "World units and origin";
    AddBool(Ou, "Output", "ScaleEnabled", "Scale output to Remix units", S,
        &c.outputScaleEnabled, false,
        "Multiply every world-space value sent to Remix (object and retained transforms, "
        "camera, lights, bones, material distances, world-unit settings) by Unit scale. "
        "Off = FO4 units (old).");
    AddFloat(Ou, "Output", "UnitScale", "Unit scale", S, &c.outputUnitScale, 1.428571f,
        0.001f, 1000.0f, 0.01,
        "Remix units per FO4 unit. 1.428571 = centimetres (70 FO4 units = 1 m), Remix's "
        "native unit.");
    AddBool(Ou, "Output", "SetSceneScale", "Set rtx.sceneScale to match", S,
        &c.outputSetSceneScale, true,
        "While scaling, push rtx.sceneScale = 0.7 x Unit scale (1.0 for centimetres), so the "
        "runtime's metres (NuMOS clouds and haze, fog, volumetrics) match the scaled world.");
    AddFloat(Ou, "Output", "MinNearPlane", "Min near plane (FO4 units)", L,
        &c.outputMinNearPlane, 0.0f, 0.0f, 1000.0f, 0.5,
        "Raise the camera near plane sent to Remix to at least this (the plugin's equivalent of "
        "rtx.nearPlaneOverride, which the runtime ignores for API cameras). Skinning-wobble test. "
        "Too high clips nearby geometry. 0 = the game's near plane.");

    const char* D = "Capture and diagnostics";
    AddAction(D, "FO4.Action.DumpUiTargets", "Dump UI render targets",
        "Next frame: let every game draw run (one frame, no raster suppression), then write "
        "each 8-bit RGBA render target of 256x256 or more that got a clear or a draw to "
        "Data\\F4SE\\Plugins\\FO4RemixUiDump\\*.bmp with [UIDump] and [UICensus] log lines. "
        "Use it with the Pip-Boy open (cursor) and in Power Armor (HUD). Max 24 files per session.");
    AddUInt(D, "SemanticCapture", "ResolveRetryWindowFrames", "Resolve retry window", L,
        &c.resolveRetryWindowFrames, 600, 0, 100000, 10, "");
    AddBool(D, "SemanticCapture", "Enabled", "Semantic capture", S, &c.semanticCaptureEnabled, true,
        "Install the capture hook (startup only).");
    AddBool(D, "SemanticCapture", "EngineLifetime", "Engine-owned lifetime", S, &c.engineLifetime, true,
        "Release an object the frame the engine destroys it, instead of minutes after it was "
        "last drawn, and hide one whose reference was disabled, deleted or unloaded (workshop "
        "scrap); objects the game only culls stay. The destructor hook is installed at startup, so switching this on needs a "
        "restart; switching it off stops the releases at once.");
    AddBool(D, "SemanticCapture", "FastSightings", "Lock-free sightings", L, &c.fastSightings, true,
        "Record repeat sightings of unchanged objects without taking the capture lock. "
        "Cuts the capture hook's per-frame cost.");
    AddBool(D, "Diagnostics", "Enabled", "Periodic diagnostics", L, &c.diagEnabled, true, "");
    AddUInt(D, "Diagnostics", "BucketTransformDump", "Bucket transform dump", L,
        &c.bucketTransformDump, 0, 0, 64, 1,
        "0 = off. N = every 600 frames, log up to N GPU-instanced buckets: member keys, their "
        "transforms, and the transforms actually submitted ([BucketDump] lines).");
    AddBool(D, "Diagnostics", "PerfLogging", "Performance logging", L, &c.perfLogging, false,
        "Every N presents, log frame / hkPresent / game Present percentiles, Tick and OnFrame phase times, "
        "contended lock waits and Remix API calls per frame ([PluginPerf], [PluginPhase], [PluginLocks], "
        "[PluginApi]), plus [PluginSpike] lines for slow frames. Pair with the runtime's "
        "rtx.profile.detailedLogging; tools/perf_report.py reads both logs.");
    AddUInt(D, "Diagnostics", "PerfLogIntervalFrames", "Performance log interval (frames)", L,
        &c.perfLogIntervalFrames, 300, 10, 100000, 10, "");
    AddFloat(D, "Diagnostics", "PerfSpikeMs", "Spike threshold (ms)", L, &c.perfSpikeMs, 50.0f, 1.0f, 10000.0f, 1.0,
        "A frame slower than max(this, 2 x rolling median) is logged as a [PluginSpike] (5 per interval).");
    AddFloat(D, "Diagnostics", "PerfHookSpikeMs", "hkPresent spike threshold (ms)", L, &c.perfHookSpikeMs, 10.0f, 0.0f,
        10000.0f, 1.0, "Plugin work in hkPresent above this is logged as a [PluginSpike]. 0 = off.");
    AddBool(D, "Diagnostics", "StatusActiveStats", "Status log: active-object stats", L,
        &c.statusActiveStats, false,
        "Walk every tracked object for the active/isLod/fadedIn fields of the 'OnFrame status' "
        "line (every 300 frames). Costs a few ms on that frame; off logs them as 0.");
    AddBool(D, "Diagnostics", "StatsPanel", "Statistics section", S, &c.statsPanel, true,
        "The read-only Statistics section at the top of this tab: measured game raster (draws and "
        "dispatches that actually executed), raster gate, frame and plugin CPU time, Remix "
        "submission, LOD, VRAM, texture upgrades. Also installs the draw/dispatch hooks while "
        "Suppress game raster is off, so a running raster is still measured, and logs "
        "[RasterStat] WARNING lines when the game raster runs under the Remix output.");
    AddBool(D, "Diagnostics", "StatsRasterGpuTiming", "Statistics: game raster GPU time", L,
        &c.statsRasterGpuTiming, true,
        "Time the game's executed scene draws on the GPU with D3D11 timestamp queries (first scene "
        "draw to the UI phase). Only issued while scene draws execute.");
    AddFloat(D, "Diagnostics", "NearbyDumpRadius", "Nearby shape dump radius", L,
        &c.nearbyDumpRadius, 0.0f, 0.0f, 65536.0f, 256.0,
        "0 = off. Every interval, walk the loaded cells around the player and log each shown "
        "shape within this radius with what the plugin did with it ([Nearby] lines): never "
        "captured, waiting at a resolver gate, tagged as LOD and hidden, hidden with its cell, "
        "or submitted. For finding geometry missing from the scene.");
    AddUInt(D, "Diagnostics", "NearbyDumpIntervalFrames", "Nearby shape dump interval (frames)", L,
        &c.nearbyDumpIntervalFrames, 600, 30, 100000, 30, "");
    AddBool(D, "Diagnostics", "AlphaCensus", "Material census", L, &c.alphaCensus, false,
        "Catalogue every material resolved while this is on: its FO4 flags, what the plugin "
        "sends to Remix, and whether Remix sees it fully opaque (and why not). Alpha-tested "
        "objects also have their diffuse read back (one fine mip, in the background) and "
        "their triangles tested against the texels they cover. Every 600 frames the log "
        "gets an [AlphaCensus] alpha-test block. Counts objects resolved from the moment it "
        "is switched on: press Materials > Re-resolve materials (or load a save) to include "
        "what is already loaded. Draws nothing differently. Off discards the census.");
    AddAction(D, "FO4.Action.LogAlphaCensus", "Log material census now",
        "At the next frame: write the alpha-test block and a material summary to "
        "FO4RemixPlugin.log ([AlphaCensus]) and the full catalogue to Documents\\My Games\\"
        "Fallout4\\F4SE\\FO4Remix_material_census.csv (overwritten each time). Material "
        "census must be on. Alpha results arrive as readbacks finish, so a block written "
        "right after a load can still show textures pending.");
    AddBool(D, "Logging", "LogShapeInfo", "Log shape info", L, &c.logShapeInfo, false, "");
    AddBool(D, "Logging", "LogRejections", "Log rejections", L, &c.logRejections, true, "");
    AddBool(D, "Logging", "LogTextures", "Log textures", L, &c.logTextures, false, "");
    AddBool(D, "Logging", "LogLights", "Log lights", L, &c.logLights, false, "");
    AddUInt(D, "Logging", "LightAuditMax", "Light audit lines (references)", L, &c.lightAuditMax,
        600, 0, 100000, 50,
        "[LightAudit] lines: each light's source, form values, flags, engine light class and "
        "shape, cone, direction source and gobo texture, and the Remix light made from it, for "
        "this many lights. 0 = off.");
    AddBool(D, "Logging", "LogMainMenuRT", "Log main-menu RTs", L, &c.logMainMenuRT, false, "");
    AddBool(D, "Logging", "UiDrawCensus", "Log UI draw census", L, &c.logUiDrawCensus, true,
        "[UICensus] lines when the Pip-Boy or the cursor menu opens: every render target that "
        "got a clear or a draw over two frames, forwarded vs suppressed. Capped per session.");
    AddBool(D, "Emissive", "LogEmissive", "Log emissive", L, &c.logEmissive, false, "");

    // ---- Experimental ----
    const char* Ex = "Experimental";
    AddBool(Ex, "Experimental", "ElideRetainedStatics", "Skip engine passes for retained statics", L,
        &c.elideRetainedStatics, true,
        "While the game's raster is suppressed, the engine builds and issues no render passes for "
        "full-detail statics of attached exterior cells that Remix already holds. What Remix "
        "renders is unchanged. Objects that move, actors, LOD, terrain, grass, decals, effects, "
        "water and the first-person view are never skipped, and nothing is skipped while the "
        "Pip-Boy or a cursor menu is open. Log: [Elide] on the [Sightings] line.");

    // ---- Address check (the per-feature status rows follow, see Register) ----
    const char* Ac = "Address check";
    AddBool(Ac, "AddressCheck", "VerifyBytes", "Verify game addresses at startup", S,
        &c.addrCheckVerifyBytes, true,
        "Before anything is hooked, compare the bytes at every Fallout4.exe hook/call site and "
        "every vtable's RTTI name with the plugin's table for the running game version (Game "
        "version below). A mismatch turns off only the feature it belongs to (listed below); a "
        "core one stops the plugin loading. Off = trust the table (no comparisons). Log: "
        "[AddrCheck].");
}

// Address check rows: the detected game version and where its addresses
// came from, then one read-only single-label ENUM per feature with the
// startup result (GameAddr::Init ran in F4SEPlugin_Load, long before this).
uint32_t RegisterAddrCheckRowsLocked() {
    uint32_t n = 0;
    {
        const char* labels[1] = { GameAddr::AddressSourceText() };
        remixapi_HostSettingInfo info = {};
        info.structSize = sizeof(info);
        info.key        = "FO4.AddressCheck.GameVersion";
        info.label      = "Game version";
        info.section    = "Address check";
        info.tooltip    =
            "The running Fallout4.exe version (its file version) and where the plugin's addresses "
            "for it came from: a built-in table (1.11.191, or one generated by "
            "tools/add_game_version.py), an address file in Data\\F4SE\\Plugins\\FO4Remix\\ "
            "written by the same script, or byte signatures. Every address is checked either way.";
        info.type       = REMIXAPI_HOST_SETTING_TYPE_ENUM;
        info.flags      = REMIXAPI_HOST_SETTING_FLAG_READ_ONLY;
        info.enumLabels = labels;
        info.enumCount  = 1;
        remixapi_HostSettingHandle h = 0;
        if (s_register(&info, &h) == REMIXAPI_ERROR_CODE_SUCCESS && h) ++n;
    }
    for (size_t i = 0; i < (size_t)GameAddr::Feature::Count; ++i) {
        const GameAddr::Feature f = (GameAddr::Feature)i;
        char text[256];
        if (GameAddr::FeatureOk(f)) {
            snprintf(text, sizeof(text), "pass (%u)", GameAddr::FeatureEntryCount(f));
        } else if (GameAddr::FeatureUnavailable(f)) {
            snprintf(text, sizeof(text), "not available on %s yet: %s", GameAddr::GameVersionText(),
                     GameAddr::FeatureFallback(f));
        } else {
            snprintf(text, sizeof(text), "FAIL: %s", GameAddr::FeatureFailures(f));
        }
        const std::string key = std::string("FO4.AddressCheck.") + GameAddr::FeatureName(f);
        const std::string tip = std::string(GameAddr::FeatureDescription(f)) +
            "\n\nStartup result of the address check (entries checked in parentheses). FAIL "
            "lists the entries whose bytes did not match; the feature stays off this session. "
            "\"Not available\": this game version has no addresses for the feature yet, so it is "
            "off; nothing is wrong with the install.";
        const char* labels[1] = { text };
        remixapi_HostSettingInfo info = {};
        info.structSize = sizeof(info);
        info.key        = key.c_str();
        info.label      = GameAddr::FeatureName(f);
        info.section    = "Address check";
        info.tooltip    = tip.c_str();
        info.type       = REMIXAPI_HOST_SETTING_TYPE_ENUM;
        info.flags      = REMIXAPI_HOST_SETTING_FLAG_READ_ONLY;
        info.enumLabels = labels;
        info.enumCount  = 1;
        remixapi_HostSettingHandle h = 0;
        if (s_register(&info, &h) == REMIXAPI_ERROR_CODE_SUCCESS && h) ++n;
    }
    return n;
}

double ReadField(const Setting& s) {
    switch (s.kind) {
    case Kind::Bool:  return *static_cast<bool*>(s.field) ? 1.0 : 0.0;
    case Kind::UInt:
    case Kind::Enum:  return (double)*static_cast<uint32_t*>(s.field);
    case Kind::Float: return (double)*static_cast<float*>(s.field);
    default:          return 0.0;
    }
}

void WriteField(const Setting& s, double v) {
    switch (s.kind) {
    case Kind::Bool:  *static_cast<bool*>(s.field) = v != 0.0; break;
    case Kind::UInt:
    case Kind::Enum:  *static_cast<uint32_t*>(s.field) = (uint32_t)std::llround((std::max)(v, 0.0)); break;
    case Kind::Float: *static_cast<float*>(s.field) = (float)v; break;
    default: break;
    }
}

std::string FormatIni(const Setting& s, double v) {
    char buf[64];
    switch (s.kind) {
    case Kind::Bool:  return v != 0.0 ? "1" : "0";
    case Kind::UInt:
    case Kind::Enum:  snprintf(buf, sizeof(buf), "%u", (uint32_t)std::llround((std::max)(v, 0.0))); break;
    default:          snprintf(buf, sizeof(buf), "%.6g", v); break;
    }
    return buf;
}

std::string BuildTooltip(const Setting& s) {
    std::string t = s.tooltip ? s.tooltip : "";
    const char* note = nullptr;
    if (s.apply == Apply::Resolve) {
        note = "Applies to objects resolved after the change. Press Materials > Re-resolve "
               "materials to apply it to everything already loaded.";
    } else if (s.apply == Apply::Restart) {
        note = "Read once at startup: the change is saved to the ini and takes effect after a restart.";
    }
    if (note) {
        if (!t.empty()) t += "\n\n";
        t += note;
    }
    if (s.iniSection) {
        if (!t.empty()) t += "\n";
        t += std::string("ini: [") + s.iniSection + "] " + s.iniKey;
    }
    return t;
}

Setting* Find(const char* iniSection, const char* iniKey) {
    for (auto& s : s_settings) {
        if (s.iniSection && strcmp(s.iniSection, iniSection) == 0 && strcmp(s.iniKey, iniKey) == 0)
            return &s;
    }
    return nullptr;
}

void SaveToIni(const Setting& s, double v) {
    const char* path = GetPluginIniPath();
    if (!s.iniSection || !path || !path[0]) return;
    const std::string str = FormatIni(s, v);
    if (!WritePrivateProfileStringA(s.iniSection, s.iniKey, str.c_str(), path)) {
        _MESSAGE("FO4RemixPlugin: [HostSettings] could not write [%s] %s=%s to %s (err=%lu)",
                 s.iniSection, s.iniKey, str.c_str(), path, GetLastError());
    }
}

// Mirrors the load-time rule in config.cpp: High stays >= Low + 0.07.
void EnforceSpecMetalRange() {
    if (g_config.specMetalHigh >= g_config.specMetalLow + 0.07f) return;
    g_config.specMetalHigh = (std::min)(1.0f, g_config.specMetalLow + 0.07f);
    if (Setting* hi = Find("Materials", "SpecMetalHigh")) {
        hi->last = (double)g_config.specMetalHigh;
        if (s_set) s_set(hi->handle, hi->last);
        SaveToIni(*hi, hi->last);
    }
}

void ApplyChange(Setting& s, double v) {
    const double old = s.last;
    s.last = v;
    if (s.kind == Kind::Action) {
        if (strcmp(s.iniKey, "FO4.Action.ReresolveMaterials") == 0) {
            SemanticCapture::RequestMaterialReresolve();
        } else if (strcmp(s.iniKey, "FO4.Action.DumpLights") == 0) {
            BsExtraction::RequestLightDump();
        } else if (strcmp(s.iniKey, "FO4.Action.DumpUiTargets") == 0) {
            PresentHook::RequestUiTargetDump();
        } else if (strcmp(s.iniKey, "FO4.Action.LogAlphaCensus") == 0) {
            AlphaCensus::RequestLog();
        } else if (strcmp(s.iniKey, "FO4.Action.PickAssetKeys") == 0) {
            AssetKeys::RequestPick();
        } else if (strcmp(s.iniKey, "FO4.Action.ToggleRasterView") == 0) {
            WindowManager::RequestRasterViewToggle("dev-menu");
        }
        return;
    }
    const std::string oldStr = FormatIni(s, old), newStr = FormatIni(s, v);
    if (s.apply != Apply::Restart) {
        WriteField(s, v);
    }
    SaveToIni(s, v);
    _MESSAGE("FO4RemixPlugin: [HostSettings] [%s] %s: %s -> %s%s", s.iniSection, s.iniKey,
             oldStr.c_str(), newStr.c_str(),
             s.apply == Apply::Restart ? " (saved; applies after restart)" :
             s.apply == Apply::Resolve ? " (newly resolved objects; re-resolve for loaded ones)" : "");
    if (s.iniSection && strcmp(s.iniSection, "Materials") == 0 &&
        (strcmp(s.iniKey, "SpecMetalLow") == 0 || strcmp(s.iniKey, "SpecMetalHigh") == 0)) {
        EnforceSpecMetalRange();
    }
}

}  // namespace

void HostSettings::Register(HMODULE remixDll) {
    std::lock_guard<std::mutex> lock(s_mutex);
    if (s_ready.load(std::memory_order_acquire) || !remixDll) return;

    s_register   = reinterpret_cast<PFN_remixapi_RegisterHostSetting>(
        GetProcAddress(remixDll, "remixapi_RegisterHostSetting"));
    s_generation = reinterpret_cast<PFN_remixapi_GetHostSettingsGeneration>(
        GetProcAddress(remixDll, "remixapi_GetHostSettingsGeneration"));
    s_get        = reinterpret_cast<PFN_remixapi_GetHostSettingValue>(
        GetProcAddress(remixDll, "remixapi_GetHostSettingValue"));
    s_set        = reinterpret_cast<PFN_remixapi_SetHostSettingValue>(
        GetProcAddress(remixDll, "remixapi_SetHostSettingValue"));
    s_clear      = reinterpret_cast<PFN_remixapi_ClearHostSettings>(
        GetProcAddress(remixDll, "remixapi_ClearHostSettings"));
    if (!s_register || !s_generation || !s_get || !s_set || !s_clear) {
        _MESSAGE("FO4RemixPlugin: [HostSettings] runtime has no host-settings exports; "
                 "menu controls unavailable (ini only)");
        s_register = nullptr; s_generation = nullptr; s_get = nullptr; s_set = nullptr; s_clear = nullptr;
        return;
    }

    // Statistics first: sections appear in first-registration order.
    uint32_t statRows = 0;
    if (g_config.statsPanel) {
        for (int i = 0; i < PluginStats::kRowCount; ++i) {
            if (RegisterStatRowLocked(i, "(open the menu in game; refreshes every 0.5 s)")) ++statRows;
        }
    }

    BuildTable();
    uint32_t ok = 0, failed = 0, live = 0, resolve = 0, restart = 0;
    for (auto& s : s_settings) {
        const std::string tip = BuildTooltip(s);
        const std::string key = s.kind == Kind::Action
            ? std::string(s.iniKey)
            : std::string("FO4.") + s.iniSection + "." + s.iniKey;
        remixapi_HostSettingInfo info = {};
        info.structSize   = sizeof(info);
        info.key          = key.c_str();
        info.label        = s.label;
        info.section      = s.uiSection;
        info.tooltip      = tip.c_str();
        info.type         = s.kind == Kind::Bool  ? REMIXAPI_HOST_SETTING_TYPE_BOOL
                          : s.kind == Kind::UInt  ? REMIXAPI_HOST_SETTING_TYPE_INT
                          : s.kind == Kind::Float ? REMIXAPI_HOST_SETTING_TYPE_FLOAT
                          : s.kind == Kind::Enum  ? REMIXAPI_HOST_SETTING_TYPE_ENUM
                                                  : REMIXAPI_HOST_SETTING_TYPE_ACTION;
        info.flags        = (s.apply == Apply::Restart ? REMIXAPI_HOST_SETTING_FLAG_REQUIRES_RESTART : 0u)
                          | (s.userMenu ? REMIXAPI_HOST_SETTING_FLAG_USER_MENU : 0u);
        info.minValue     = s.lo;
        info.maxValue     = s.hi;
        info.step         = s.step;
        info.defaultValue = s.def;
        info.currentValue = s.field ? ReadField(s) : 0.0;
        info.enumLabels   = s.enumLabels;
        info.enumCount    = s.enumCount;
        if (s_register(&info, &s.handle) != REMIXAPI_ERROR_CODE_SUCCESS || !s.handle) {
            ++failed;
            _MESSAGE("FO4RemixPlugin: [HostSettings] register FAILED for %s", key.c_str());
            s.handle = 0;
            continue;
        }
        // The menu may clamp a value outside its range; track what it holds
        // so an unrelated change never re-applies the clamped copy.
        double shown = info.currentValue;
        s_get(s.handle, &shown);
        s.last = shown;
        if (s.field && shown != info.currentValue) {
            _MESSAGE("FO4RemixPlugin: [HostSettings] %s=%g is outside the menu range; the menu "
                     "shows %g (ini value kept until changed)", key.c_str(), info.currentValue, shown);
        }
        ++ok;
        if (s.kind != Kind::Action) {
            if (s.apply == Apply::Live) ++live;
            else if (s.apply == Apply::Resolve) ++resolve;
            else ++restart;
        }
    }
    const uint32_t addrRows = RegisterAddrCheckRowsLocked();
    s_lastGeneration = s_generation();
    s_ready.store(true, std::memory_order_release);
    _MESSAGE("FO4RemixPlugin: [HostSettings] registered %u settings in the Remix menu (Host Settings tab): "
             "%u live, %u on next resolve, %u after restart, %u action(s); %u failed; ini=%s",
             ok, live, resolve, restart, ok - live - resolve - restart, failed, GetPluginIniPath());
    if (g_config.statsPanel) {
        _MESSAGE("FO4RemixPlugin: [HostSettings] Statistics section: %u of %d read-only rows registered",
                 statRows, (int)PluginStats::kRowCount);
    }
    _MESSAGE("FO4RemixPlugin: [HostSettings] Address check section: %u of %d rows registered "
             "(game version + one per feature)", addrRows, (int)GameAddr::Feature::Count + 1);
}

void HostSettings::SetStatRow(int row, const char* text) {
    if (row < 0 || row >= PluginStats::kRowCount || !text) return;
    if (!s_ready.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> lock(s_mutex);
    if (!s_ready.load(std::memory_order_relaxed) || !s_register) return;
    StatRow& r = s_statRows[row];
    if (!r.handle || r.text == text) return;
    RegisterStatRowLocked(row, text);
}

void HostSettings::Poll() {
    if (!s_ready.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> lock(s_mutex);
    if (!s_ready.load(std::memory_order_relaxed)) return;
    const uint64_t gen = s_generation();
    if (gen == s_lastGeneration) return;
    s_lastGeneration = gen;
    for (auto& s : s_settings) {
        if (!s.handle) continue;
        double v = 0.0;
        if (s_get(s.handle, &v) != REMIXAPI_ERROR_CODE_SUCCESS) continue;
        if (v != s.last) ApplyChange(s, v);
    }
}

#ifdef FO4RTX_TEST_DRIVER
bool HostSettings::Change(const char* iniSection, const char* iniKey, double value) {
    std::lock_guard<std::mutex> lock(s_mutex);
    if (!s_ready.load(std::memory_order_relaxed)) return false;
    Setting* s = nullptr;
    if (strcmp(iniSection, "action") == 0) {
        for (Setting& e : s_settings) if (e.kind == Kind::Action && strcmp(e.iniKey, iniKey) == 0) s = &e;
    } else {
        s = Find(iniSection, iniKey);
        if (s) s_set(s->handle, value);
    }
    if (!s) return false;
    ApplyChange(*s, value);
    return true;
}
#endif

void HostSettings::Shutdown() {
    std::lock_guard<std::mutex> lock(s_mutex);
    if (s_ready.load(std::memory_order_relaxed) && s_clear) s_clear();
    s_ready.store(false, std::memory_order_release);
    s_settings.clear();
    for (StatRow& r : s_statRows) r = StatRow{};
    s_register = nullptr; s_generation = nullptr; s_get = nullptr; s_set = nullptr; s_clear = nullptr;
}
