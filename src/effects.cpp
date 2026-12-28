#include "effects.h"

#include "camera.h"
#include "config.h"
#include "game_addresses.h"
#include "glass.h"
#include "layout/bs_fixed_string.h"
#include "layout/bs_geometry.h"
#include "layout/bs_shader_property.h"
#include "layout/ni_alpha_property.h"
#include "layout/ni_av_object.h"
#include "layout/ni_particles_data.h"
#include "weather_bridge.h"
#include "semantic_capture.h"

#include "f4se/PluginAPI.h"   // _MESSAGE
#include "f4se/NiMaterials.h" // BSEffectShaderMaterial
#include "f4se/NiObjects.h"   // NiObjectNET (the property's name)
#include "f4se/NiTextures.h"  // NiTexture

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

namespace {

// Merged property flag bits (SLSF1 low word, SLSF2 high), the layout the
// lighting path and ClassifyEffectEmitter read.
constexpr uint64_t kFlagSkinned       = 1ull << 1;
constexpr uint64_t kFlagPaletteColour = 1ull << 4;
constexpr uint64_t kFlagPaletteAlpha  = 1ull << 5;
constexpr uint64_t kFlagFalloff       = 1ull << 6;
constexpr uint64_t kFlagEnvMap        = 1ull << 7;
// Effect_Lighting (CommonLibF4 kEffectLighting): without it the effect shader
// ignores the lighting influence and draws fully unlit.
constexpr uint64_t kFlagEffectLighting = 1ull << 62;
constexpr uint64_t kFlagRefraction    = 1ull << 15;
constexpr uint64_t kFlagDecals        = (1ull << 26) | (1ull << 27);  // Decal, Dynamic_Decal
constexpr uint64_t kFlagSoftEffect    = 1ull << 30;

bool ContainsCI(const char* hay, const char* needle) {
    if (!hay || !needle || !*needle) return false;
    for (const char* h = hay; *h; ++h) {
        size_t i = 0;
        while (needle[i] && h[i] &&
               std::tolower((unsigned char)h[i]) == std::tolower((unsigned char)needle[i])) ++i;
        if (!needle[i]) return true;
    }
    return false;
}

bool ContainsAnyCI(const char* s, const char* const* names, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        if (ContainsCI(s, names[i])) return true;
    }
    return false;
}

// Shape and texture names of geometry that only fakes light: beam, shaft,
// ray and cone cards, mist and fog cards, flares, halos, bright window
// planes. Matched against the shape name and the base texture.
constexpr const char* kFakeLightNames[] = {
    "beam", "godray", "lightray", "sunray", "lightshaft", "sunshaft", "lightcone", "spotcone",
    "beamcone", "volumetric", "flare", "halo", "mist", "fogcard", "fogbank", "fogroll" };
// Base textures of the falling rain and snow sheets the sky draws around the
// camera. Ripples (WaterRainRipples) and splash meshes are not among them.
constexpr const char* kPrecipitationTextures[] = { "fxraindrops", "fxsnowflakes" };

// The game's sky effects: Meshes/Sky/RadStormSkyEffect.nif, the rad storm's horizon lightning ("pLighting" glows and
// "Bolts", 0.1-0.3 s each). The engine draws it with the sky, behind everything, on a ring about 725 units around the
// camera. In the path-traced world that ring stands 10 m away, in front of the houses. The runtime's sky flashes with
// the game's strikes instead (WeatherBridge, __sky.lightningStrike).
constexpr const char* kSkyEffectNodes[] = { "skyeffect" };

// Glow sprite textures: soft gradient cards drawn around a lamp.
constexpr const char* kGlowSpriteTextures[] = {
    "glowfill", "glowsoft", "glowspot", "glowcard", "glowsprite" };
// Weapon and projectile names. "beam" is not one: laser and tracer beams
// carry "laser" or "tracer", and a lamp's beam card carries only "beam".
constexpr const char* kWeaponNames[] = {
    "laser", "plasma", "muzzle", "tracer", "bolt", "projectile", "gauss", "cryo", "flamer",
    "missile", "grenade", "explosion" };

bool IsWeaponName(const char* s) {
    return ContainsAnyCI(s, kWeaponNames, sizeof(kWeaponNames) / sizeof(kWeaponNames[0]));
}

const char* TexName(NiTexture* t) {
    return (t && t->name.c_str()) ? t->name.c_str() : "";
}

// ---- Particle capture ----

struct ParticleEntry {
    uint64_t frame = 0;       // frame of the published quads
    uint64_t claimed = 0;     // frame a capture was started for (one per frame)
    void*    geometry = nullptr;
    int8_t   viewModel = -1;   // -1 unknown, cached per geometry
    std::vector<remixapi_HardcodedVertex> quads;
};

std::mutex g_particleMx;
std::unordered_map<uint64_t, ParticleEntry> g_particles;

// [Effects] PaletteRowBands (Effects::SetPaletteBands), under g_particleMx.
struct PaletteBands {
    uint64_t madeHash = 0;
    uint32_t bands = 0;
    float    rowStart = 0.0f;
    float    rowEnd = 1.0f;
    float    baseGreen = 1.0f;
};
std::unordered_map<uint64_t, PaletteBands> g_paletteBands;
std::unordered_set<uint64_t> g_paletteBandsMade;
// [Effects] PaletteAlpha (Effects::SetPaletteAlpha), under g_particleMx.
std::unordered_map<uint64_t, std::vector<float>> g_paletteAlpha;

std::atomic<uint64_t> g_statSystems{0};
std::atomic<uint64_t> g_statParticles{0};
std::atomic<uint64_t> g_statDropped{0};
std::atomic<uint64_t> g_statFaults{0};

// Everything read from the engine, POD only: filled inside a __try frame.
struct ParticleSource {
    float    rot[3][3];
    float    pos[3];
    float    scale;
    uint16_t active;
    uint16_t maxCount;
    uint32_t subtexCount;
    float    aspect, aspect2, speed1, speed2;
    uint16_t aspectFlags;
    bool     multiplicative;  // NiAlphaProperty blend ZERO/SRC_COLOR or DEST_COLOR/ZERO
    bool     hasColour, hasRadii, hasSizes, hasRotation, hasTexIndex, hasVelocity;
};

// Per-particle copies, sized to the capture count before the guarded copy.
struct ParticleArrays {
    float*   pos;      // 3 per particle
    float*   colour;   // 4
    float*   radius;   // 1
    float*   size;     // 1
    float*   angle;    // 1
    uint8_t* texIndex; // 1
    float*   velocity; // 3
    float*   ageRatio; // 1: age / lifespan (NiPSysData particle info)
    float*   subtex;   // 4 per subtexture (up to kMaxSubtex)
};
constexpr uint32_t kMaxSubtex = 256;

uintptr_t g_psysDataVtbl = 0;  // NiPSysData vtable (GameAddr::NiPSysData_vtbl)

bool ReadParticleHeaderGuarded(const void* geometry, ParticleSource* src, const void** outData) {
    __try {
        using namespace Layout::NiParticlesData;
        using Layout::NiAVObject::kWorldRotate;
        using Layout::NiAVObject::kWorldTranslate;
        const uintptr_t g = reinterpret_cast<uintptr_t>(geometry);
        const uintptr_t d = *reinterpret_cast<const uintptr_t*>(g + Layout::NiParticles::kData);
        if (!d) return false;
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 3; ++c) {
                src->rot[r][c] = *reinterpret_cast<const float*>(g + kWorldRotate + r * 0x10 + c * 4);
            }
        }
        src->pos[0] = *reinterpret_cast<const float*>(g + kWorldTranslate);
        src->pos[1] = *reinterpret_cast<const float*>(g + kWorldTranslate + 4);
        src->pos[2] = *reinterpret_cast<const float*>(g + kWorldTranslate + 8);
        src->scale  = *reinterpret_cast<const float*>(g + Layout::NiAVObject::kWorldScale);
        src->maxCount = *reinterpret_cast<const uint16_t*>(d + kMaxCount);
        src->active   = *reinterpret_cast<const uint16_t*>(d + kActiveCount);
        src->subtexCount = *reinterpret_cast<const uint32_t*>(d + kSubtexCount);
        if (!*reinterpret_cast<const uintptr_t*>(d + kSubtexRects)) src->subtexCount = 0;
        src->aspect  = *reinterpret_cast<const float*>(d + kAspect);
        src->aspect2 = *reinterpret_cast<const float*>(d + kAspect2);
        src->speed1  = *reinterpret_cast<const float*>(d + kSpeed1);
        src->speed2  = *reinterpret_cast<const float*>(d + kSpeed2);
        src->aspectFlags = *reinterpret_cast<const uint16_t*>(d + kAspectFlags);
        // NiAlphaProperty (BSGeometry +0x130, flags u16 +0x28): bit 0 blend,
        // bits 1-4 src, 5-8 dst (NI kOne 0, kZero 1, kSrcColor 2, kDestColor 4).
        src->multiplicative = false;
        if (const uintptr_t ap = *reinterpret_cast<const uintptr_t*>(g + Layout::BSGeometry::kAlphaProperty)) {
            const uint16_t af = *reinterpret_cast<const uint16_t*>(ap + Layout::NiAlphaProperty::kFlags);
            const uint32_t niSrc = (af >> 1) & 0xF, niDst = (af >> 5) & 0xF;
            src->multiplicative = (af & 1) &&
                ((niSrc == 1 && niDst == 2) || (niSrc == 4 && niDst == 1));
        }
        src->hasColour   = *reinterpret_cast<const uintptr_t*>(d + kColors) != 0;
        src->hasRadii    = *reinterpret_cast<const uintptr_t*>(d + kRadii) != 0;
        src->hasSizes    = *reinterpret_cast<const uintptr_t*>(d + kSizes) != 0;
        src->hasRotation = *reinterpret_cast<const uintptr_t*>(d + kRotationAngles) != 0;
        src->hasTexIndex = *reinterpret_cast<const uintptr_t*>(d + kSubtexIndices) != 0;
        // Velocities live in NiPSysData's particle info (+0x90), which the
        // base NiParticlesData does not have.
        src->hasVelocity = g_psysDataVtbl != 0 &&
            *reinterpret_cast<const uintptr_t*>(d) == g_psysDataVtbl &&
            *reinterpret_cast<const uintptr_t*>(d + kParticleInfo) != 0;
        if (!*reinterpret_cast<const uintptr_t*>(d + kPositions)) return false;
        *outData = reinterpret_cast<const void*>(d);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool CopyParticlesGuarded(const void* data, const ParticleSource* src, uint32_t n,
                          ParticleArrays* dst) {
    __try {
        using namespace Layout::NiParticlesData;
        const uintptr_t d = reinterpret_cast<uintptr_t>(data);
        std::memcpy(dst->pos, *reinterpret_cast<const void* const*>(d + kPositions), (size_t)n * 12);
        if (src->hasColour)
            std::memcpy(dst->colour, *reinterpret_cast<const void* const*>(d + kColors), (size_t)n * 16);
        if (src->hasRadii)
            std::memcpy(dst->radius, *reinterpret_cast<const void* const*>(d + kRadii), (size_t)n * 4);
        if (src->hasSizes)
            std::memcpy(dst->size, *reinterpret_cast<const void* const*>(d + kSizes), (size_t)n * 4);
        if (src->hasRotation)
            std::memcpy(dst->angle, *reinterpret_cast<const void* const*>(d + kRotationAngles), (size_t)n * 4);
        if (src->hasTexIndex)
            std::memcpy(dst->texIndex, *reinterpret_cast<const void* const*>(d + kSubtexIndices), n);
        if (src->hasVelocity) {
            const uint8_t* info = *reinterpret_cast<const uint8_t* const*>(d + kParticleInfo);
            for (uint32_t i = 0; i < n; ++i) {
                const uint8_t* pi = info + (size_t)i * 32;
                std::memcpy(dst->velocity + i * 3, pi, 12);
                float age = 0.0f, life = 0.0f;
                std::memcpy(&age, pi + Layout::NiParticlesData::ParticleInfo::kAge, 4);
                std::memcpy(&life, pi + Layout::NiParticlesData::ParticleInfo::kLifespan, 4);
                dst->ageRatio[i] = (life > 0.0f && std::isfinite(age)) ? age / life : 0.0f;
            }
        }
        if (src->subtexCount) {
            const uint32_t sc = src->subtexCount < kMaxSubtex ? src->subtexCount : kMaxSubtex;
            std::memcpy(dst->subtex, *reinterpret_cast<const void* const*>(d + kSubtexRects), (size_t)sc * 16);
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

struct Scratch {
    std::vector<float>   pos, colour, radius, size, angle, velocity, ageRatio, subtex;
    std::vector<uint8_t> texIndex;
    void Reserve(uint32_t n) {
        if (pos.size() < (size_t)n * 3) {
            pos.resize((size_t)n * 3);
            colour.resize((size_t)n * 4);
            radius.resize(n);
            size.resize(n);
            angle.resize(n);
            velocity.resize((size_t)n * 3);
            ageRatio.resize(n);
            texIndex.resize(n);
        }
        if (subtex.empty()) subtex.resize((size_t)kMaxSubtex * 4);
    }
};

inline uint8_t ToByte(float v) {
    if (!(v > 0.0f)) return 0;
    if (v >= 1.0f) return 255;
    return (uint8_t)(v * 255.0f + 0.5f);
}

inline void Cross(const float a[3], const float b[3], float out[3]) {
    out[0] = a[1] * b[2] - a[2] * b[1];
    out[1] = a[2] * b[0] - a[0] * b[2];
    out[2] = a[0] * b[1] - a[1] * b[0];
}

inline float Dot(const float a[3], const float b[3]) {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

inline bool Normalize(float v[3]) {
    const float l2 = Dot(v, v);
    if (!(l2 > 1e-12f)) return false;
    const float inv = 1.0f / std::sqrt(l2);
    v[0] *= inv; v[1] *= inv; v[2] *= inv;
    return true;
}

// Subtexture rects are {u, width, v, height} (NiParticlesData +0x68, 16
// bytes each). Read live in run 42: a 4x2 atlas is (0,.25,0,.5),
// (.25,.25,0,.5), ... last (.75,.25,.5,.5); an 8x8 one ends (.875,.125,.875,.125).
// Reading them as {left, right, top, bottom} only got frame 0 right; later
// frames had zero or negative extents spanning several cells.
//
// Frame selection. The engine's vertex builder (0x14182EEB0) writes two
// things per particle: the subtexture index byte (+0x70, 0 when the array
// is absent) into position.w, and age / lifespan into the extra float; the
// particle vertex shader picks the frame from them. Vanilla systems carry
// no index array (run 36: every system drew the whole atlas when only the
// index was honoured), so a flipbook advances with age:
//   frame = index array ? index : floor(ageRatio x frameCount)
uint32_t SelectFrame(bool hasIndex, uint8_t index, float ageRatio, uint32_t count) {
    if (count <= 1) return 0;
    if (hasIndex) return index < count ? index : 0;
    if (!(ageRatio > 0.0f)) return 0;
    const uint32_t f = (uint32_t)(ageRatio * (float)count);
    return f < count ? f : count - 1;
}

}  // namespace

uint8_t Effects::GeometryType(const void* geometry) {
    return *reinterpret_cast<const uint8_t*>(reinterpret_cast<uintptr_t>(geometry) +
                                             Layout::BSGeometry::kGeometryType);
}

bool Effects::IsWeaponEffectName(const char* name) {
    static const char* const kNames[] = {
        "laser", "plasma", "muzzle", "tracer", "bolt", "projectile", "beam", "gauss",
        "cryo", "flamer", "missile", "grenade", "explosion" };
    for (const char* n : kNames) {
        if (ContainsCI(name, n)) return true;
    }
    return false;
}

namespace {
// NiAVObject: name BSFixedString +0x10 (entry, chars at +0x18), m_parent +0x28.
// True when the shape or one of its first three ancestors has a name that
// `match` accepts.
bool NodeNameMatchGuarded(const void* geometry, bool (*match)(const char*)) {
    __try {
        uintptr_t node = reinterpret_cast<uintptr_t>(geometry);
        for (int depth = 0; node && depth < 4; ++depth) {
            const uintptr_t entry = *reinterpret_cast<const uintptr_t*>(node + Layout::NiAVObject::kName);
            if (entry && match(reinterpret_cast<const char*>(entry + Layout::BSFixedString::kEntryChars)))
                return true;
            node = *reinterpret_cast<const uintptr_t*>(node + Layout::NiAVObject::kParent);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return false;
}
}  // namespace

namespace {
bool IsSkyEffectName(const char* name) {
    return ContainsAnyCI(name, kSkyEffectNodes, sizeof(kSkyEffectNodes) / sizeof(kSkyEffectNodes[0]));
}
}  // namespace

bool Effects::IsWeaponEffectNode(const void* geometry) {
    return geometry && NodeNameMatchGuarded(geometry, &Effects::IsWeaponEffectName);
}

namespace {
constexpr const char* kSightReticleNames[] = { "reticle", "reflexdot", "tritiumdot" };

bool IsSightReticleName(const char* s) {
    return ContainsAnyCI(s, kSightReticleNames,
                         sizeof(kSightReticleNames) / sizeof(kSightReticleNames[0]));
}

// Logs a first-person sight reticle once per property (at most 16 lines a
// session) with the depth flags the game draws it with: SLSF1 ZBuffer_Test
// (bit 31) and SLSF2 ZBuffer_Write (bit 32 of the merged word).
void NoteSightReticle(const void* property, const char* shapeName, const Effects::FxInfo& fx) {
    static std::atomic<int> sLogs{0};
    if (sLogs.load(std::memory_order_relaxed) >= 16) return;
    static std::mutex s_mx;
    static std::unordered_set<const void*> s_seen;
    {
        std::lock_guard<std::mutex> lk(s_mx);
        if (s_seen.size() >= 256 || !s_seen.insert(property).second) return;
    }
    if (sLogs.fetch_add(1, std::memory_order_relaxed) >= 16) return;
    _MESSAGE("FO4RemixPlugin: [ViewModel] reticle shape=\"%s\" texture=\"%s\" "
             "colour=(%.2f,%.2f,%.2f,%.2f)x%.2f lit=%.2f zTest=%d zWrite=%d flags=%016llX "
             "falloff=%d (%.5f..%.5f, opacity %.2f..%.2f)",
             shapeName ? shapeName : "", fx.textureName, fx.color[0], fx.color[1], fx.color[2],
             fx.color[3], fx.scale, fx.lightingInfluence,
             (fx.propFlags >> 31) & 1 ? 1 : 0, (fx.propFlags >> 32) & 1 ? 1 : 0,
             (unsigned long long)fx.propFlags, fx.hasFalloff ? 1 : 0, fx.falloff[0], fx.falloff[1],
             fx.falloff[2], fx.falloff[3]);
}
}  // namespace

bool Effects::IsViewModelReticle(void* property, void* geometry, const char* shapeName) {
    if (!property || !geometry || !g_config.viewModelEnabled) return false;
    if (!IsSightReticleName(shapeName)) {
        auto* mat = *reinterpret_cast<BSShaderMaterial* const*>(
            reinterpret_cast<uintptr_t>(property) + Layout::BSShaderProperty::kMaterial);
        if (!mat || mat->GetFeature() != 1) return false;
        if (!IsSightReticleName(TexName(static_cast<BSEffectShaderMaterial*>(mat)->spBaseTexture)))
            return false;
    }
    return SemanticCapture::IsViewModelGeometry(geometry);
}

bool Effects::IsSightGlassName(const char* shapeName) {
    return ContainsCI(shapeName, "glass") || ContainsCI(shapeName, "lens");
}

// Geometry that only fakes light ([Effects] SkipFakeLightMeshes). Dropped:
//   - light beam, shaft, ray and cone cards: LightBeamThinDusty01,
//     FluorescentLightBeam, WindowLightBeam, the workshop construction
//     light's Beam005 (texture AmbientBeams_d), god-ray planes;
//   - mist and fog cards (MistLargeRoundDusty01);
//   - glow, halo and bulb sprites (GlowSoft, GlowSpotLinear, GlowFillRndStatic
//     on lamp heads), lens flares (LightFlareRing);
//   - any glow texture on a card with the falloff or soft-effect flag, and
//     any mesh card with both flags (vanilla beams and mist cards carry
//     both: LightBeamThinDusty01 0xE0000040, MistLargeRoundDusty01
//     0xE0000070).
// Kept: weapon effects, a lamp's own lens or bulb surface (ColorWhiteUtility,
// no glow sprite), glass, windows and fire. A bright window plane
// (PrewarPlayerHouseWindowBrightFX) is the outside of an interior cell: the
// window is black without it, and it lights the room as daylight would.
const char* Effects::FakeLightMeshReason(const char* shapeName, const char* textureName,
                                         uint64_t propFlags, bool isParticles,
                                         const void* geometry) {
    if (IsWeaponName(shapeName) || IsWeaponName(textureName)) return nullptr;
    if (geometry && NodeNameMatchGuarded(geometry, &IsWeaponName)) return nullptr;
    constexpr size_t kFakeCount = sizeof(kFakeLightNames) / sizeof(kFakeLightNames[0]);
    constexpr size_t kGlowCount = sizeof(kGlowSpriteTextures) / sizeof(kGlowSpriteTextures[0]);
    if (ContainsAnyCI(shapeName, kFakeLightNames, kFakeCount))
        return "fake light (beam/mist/flare shape)";
    if (ContainsAnyCI(textureName, kFakeLightNames, kFakeCount))
        return "fake light (beam/mist/flare texture)";
    if (ContainsAnyCI(textureName, kGlowSpriteTextures, kGlowCount))
        return "fake light (glow sprite)";
    const bool falloff = (propFlags & kFlagFalloff) != 0;
    const bool soft = (propFlags & kFlagSoftEffect) != 0;
    if ((falloff || soft) && (ContainsCI(textureName, "glow") || ContainsCI(shapeName, "glow")))
        return "fake light (glow card)";
    // Fire and flame cards carry both flags too and are what the player sees burning.
    if (!isParticles && falloff && soft && !ContainsCI(textureName, "fire") &&
        !ContainsCI(textureName, "flame") && !ContainsCI(shapeName, "fire") &&
        !ContainsCI(shapeName, "flame")) {
        return "fake light (falloff + soft card)";
    }
    return nullptr;
}

void Effects::NoteFakeLightDrop(const void* property, const char* shapeName,
                                const char* textureName, uint64_t propFlags, const char* why) {
    if (!g_config.effectsLog) return;
    static std::atomic<int> sLogs{0};
    if (sLogs.load(std::memory_order_relaxed) >= 64) return;
    static std::mutex s_mx;
    static std::unordered_set<const void*> s_seen;
    {
        std::lock_guard<std::mutex> lk(s_mx);
        if (s_seen.size() >= 4096 || !s_seen.insert(property).second) return;
    }
    if (sLogs.fetch_add(1, std::memory_order_relaxed) >= 64) return;
    _MESSAGE("FO4RemixPlugin: [FakeLight] skip shape=\"%s\" texture=\"%s\" flags=%016llX -- %s",
             shapeName ? shapeName : "", textureName ? textureName : "",
             (unsigned long long)propFlags, why ? why : "?");
}

// [ActorGlass] lines: the first sight of a skinned effect property on an
// actor (true once per property; false once 64 lines are out).
static std::atomic<int> s_actorGlassLines{0};
static bool ActorGlassFirstSight(const void* property) {
    if (s_actorGlassLines.load(std::memory_order_relaxed) >= 64) return false;
    static std::mutex s_mx;
    static std::unordered_set<const void*> s_seen;
    std::lock_guard<std::mutex> lk(s_mx);
    return s_seen.size() < 4096 && s_seen.insert(property).second;
}

// [Effects] SkipShapes: comma-separated, case-insensitive substrings.
static bool SkipShapeListed(const char* shapeName) {
    const char* list = g_config.effectsSkipShapes;
    char item[64];
    while (*list) {
        size_t n = 0;
        while (*list == ' ' || *list == ',') ++list;
        while (*list && *list != ',' && n + 1 < sizeof(item)) item[n++] = *list++;
        while (n && item[n - 1] == ' ') --n;
        item[n] = 0;
        if (n && ContainsCI(shapeName, item)) return true;
        while (*list && *list != ',') ++list;
    }
    return false;
}

bool Effects::IsAdditiveBlend(uint32_t vkSrc, uint32_t vkDst) {
    (void)vkSrc;
    return vkDst == 1;  // VK_BLEND_FACTOR_ONE
}

bool Effects::IsMultiplicativeBlend(uint32_t vkSrc, uint32_t vkDst) {
    // VK_BLEND_FACTOR_ZERO 0, SRC_COLOR 2, DST_COLOR 4
    return (vkSrc == 0 && vkDst == 2) || (vkSrc == 4 && vkDst == 0);
}

bool Effects::IsPrecipitation(const char* textureName) {
    return ContainsAnyCI(textureName, kPrecipitationTextures,
                         sizeof(kPrecipitationTextures) / sizeof(kPrecipitationTextures[0]));
}

bool Effects::ClassifyFx(void* property, bool isParticles, const char* shapeName, bool full,
                         FxInfo* out, const void* geometry) {
    FxInfo info;
    auto done = [&](const char* why) {
        info.reject = why;
        if (out) *out = info;
        return why == nullptr;
    };
    if (!property) return done("no property");
    if (g_config.effectsSkipShapes[0] && shapeName && SkipShapeListed(shapeName)) {
        return done("listed in [Effects] SkipShapes");
    }
    const uintptr_t p = reinterpret_cast<uintptr_t>(property);
    info.propFlags = *reinterpret_cast<const uint64_t*>(p + Layout::BSShaderProperty::kFlags);
    auto* mat = *reinterpret_cast<BSShaderMaterial* const*>(p + Layout::BSShaderProperty::kMaterial);
    if (!mat) return done("no material");
    if (mat->GetFeature() != 1) return done("not an effect material");
    if (info.propFlags & kFlagRefraction) return done("refraction (distortion card)");

    auto* em = static_cast<BSEffectShaderMaterial*>(mat);
    info.material = em;
    NiTexture* tex = em->spBaseTexture;
    info.textureName = TexName(tex);
    // Skinned effect shapes on actors are membrane overlays (stealth, power
    // armor shimmer, hit shaders). Skinned shapes on animated world objects
    // (the Porta-Diner, Eat-o-tronic and jukebox glass) are normal effects
    // and may be glass, so only an actor owner (or no geometry to check)
    // rejects them. Real glass on an actor (the Protectron's canopy, Mr.
    // Handy's lenses, helmet visors) passes when [Materials]
    // TranslucentGlass is on, it is env-mapped and its names say glass
    // (Glass::ActorGlassName); it is drawn only if it then classifies as
    // glass (actorGlassOnly).
    if (!isParticles && (info.propFlags & kFlagSkinned)) {
        void* geo = const_cast<void*>(geometry);
        const bool viewModel = geo && SemanticCapture::IsViewModelGeometry(geo);
        if (!geo || viewModel || SemanticCapture::FindActorOwner(geo) != 0) {
            const char* propName = reinterpret_cast<NiObjectNET*>(property)->m_name.c_str();
            if (!propName) propName = "";
            const char* shape = shapeName ? shapeName : "";
            const char* why = nullptr;
            if (viewModel) why = "on the view model";
            else if (!g_config.translucentGlass) why = "[Materials] TranslucentGlass is off";
            else if (!(info.propFlags & kFlagEnvMap)) why = "not env-mapped";
            const bool named = !why && Glass::ActorGlassName(propName, info.textureName, shape);
            // One line per glass-named actor part (the names are only
            // checked again for the log, once per property).
            if (!full && !viewModel && ActorGlassFirstSight(property) &&
                (named || Glass::ActorGlassName(propName, info.textureName, shape)) &&
                s_actorGlassLines.fetch_add(1, std::memory_order_relaxed) < 64) {
                _MESSAGE("FO4RemixPlugin: [ActorGlass] shape=\"%s\" mat=\"%s\" tex=\"%s\" flags=%016llX "
                         "-- %s%s", shape, propName, info.textureName,
                         (unsigned long long)info.propFlags,
                         named ? "candidate (drawn if it classifies as glass)" : "left out: ",
                         named ? "" : why);
            }
            if (!named) return done("skinned on an actor (membrane overlay)");
            info.actorGlassOnly = true;
        }
    }
    info.sightReticle = !isParticles && geometry &&
        IsViewModelReticle(property, const_cast<void*>(geometry), shapeName);
    if (g_config.weatherRuntimePrecipitation && Effects::IsPrecipitation(info.textureName)) {
        return done("precipitation (the runtime draws it)");
    }
    if (geometry && NodeNameMatchGuarded(geometry, &IsSkyEffectName)) {
        return done("sky effect (the runtime's sky draws the lightning)");
    }
    if (g_config.effectsSkipFakeLightMeshes && !info.sightReticle) {
        const char* why = FakeLightMeshReason(shapeName, info.textureName, info.propFlags,
                                              isParticles, geometry);
        if (why) {
            if (!full) NoteFakeLightDrop(property, shapeName, info.textureName, info.propFlags, why);
            return done(why);
        }
    }

    const float r = em->kBaseColor.r, g = em->kBaseColor.g, b = em->kBaseColor.b;
    const float a = em->kBaseColor.a;
    const float s = em->fBaseColorScale;
    const float propAlpha = *reinterpret_cast<const float*>(p + Layout::BSShaderProperty::kAlpha);
    if (!std::isfinite(r) || !std::isfinite(g) || !std::isfinite(b) || !std::isfinite(a) ||
        !std::isfinite(s)) {
        return done("non-finite colour");
    }
    info.color[0] = std::clamp(r, 0.0f, 1.0f);
    info.color[1] = std::clamp(g, 0.0f, 1.0f);
    info.color[2] = std::clamp(b, 0.0f, 1.0f);
    info.color[3] = std::clamp(a * (std::isfinite(propAlpha) ? std::clamp(propAlpha, 0.0f, 1.0f) : 1.0f),
                               0.0f, 1.0f);
    info.scale = (std::max)(s, 0.0f);
    if (info.propFlags & kFlagFalloff) {
        const float f[4] = { em->fFalloffStartAngle, em->fFalloffStopAngle,
                             em->fFalloffStartOpacity, em->fFalloffStopOpacity };
        if (std::isfinite(f[0]) && std::isfinite(f[1]) && std::isfinite(f[2]) &&
            std::isfinite(f[3])) {
            info.hasFalloff = true;
            for (int k = 0; k < 4; ++k) info.falloff[k] = f[k];
        }
    }
    if ((info.propFlags & kFlagSoftEffect) && std::isfinite(em->fSoftDepth) && em->fSoftDepth > 0.0f)
        info.softDepth = (std::min)(em->fSoftDepth, 3000.0f);
    info.lightingInfluence = (info.propFlags & kFlagEffectLighting) ? em->uLightingInfluence / 255.0f : 0.0f;
    info.surfaceDecal = !isParticles && (info.propFlags & kFlagDecals) != 0;
    info.clampMode = em->uTextureClampMode;
    info.uvOffset[0] = em->textCoordOffset[0].x;
    info.uvOffset[1] = em->textCoordOffset[0].y;
    info.uvScale[0]  = em->textCoordScale[0].x;
    info.uvScale[1]  = em->textCoordScale[0].y;
    if (!std::isfinite(info.uvOffset[0]) || !std::isfinite(info.uvOffset[1])) {
        info.uvOffset[0] = info.uvOffset[1] = 0.0f;
    }
    if (!std::isfinite(info.uvScale[0]) || !std::isfinite(info.uvScale[1]) ||
        info.uvScale[0] == 0.0f || info.uvScale[1] == 0.0f) {
        info.uvScale[0] = info.uvScale[1] = 1.0f;
    }
    info.baseTexture = (ContainsCI(info.textureName, ".dds") &&
                        !ContainsCI(info.textureName, "colorwhite")) ? tex : nullptr;
    if (info.propFlags & kFlagPaletteColour) {
        NiTexture* pal = em->spGrayscaleTexture;
        if (ContainsCI(TexName(pal), ".dds")) info.paletteTexture = pal;
        info.paletteAlpha = info.paletteTexture && (info.propFlags & kFlagPaletteAlpha) != 0;
    }
    if (full) {
        char leaf[64] = "";
        SemanticCapture::GetLeafClassName(mat, leaf, sizeof(leaf));
        if (std::strcmp(leaf, "BSEffectShaderMaterial") != 0) return done("not a BSEffectShaderMaterial");
    }
    if (info.sightReticle && !full) NoteSightReticle(property, shapeName, info);
    return done(nullptr);
}

Effects::FxEmission Effects::ComputeFxEmission(const FxInfo& fx, bool blendEnabled,
                                              uint32_t vkSrc, uint32_t vkDst) {
    FxEmission e;
    const bool additive = blendEnabled && IsAdditiveBlend(vkSrc, vkDst);
    // Stains and streaks on building walls (BldStreaks01, HitTechStain,
    // HitTechStainDark) are effect cards without the Effect_Lighting flag, so
    // the unlit rule below (unlit = 1) made each one a lamp, and at night the
    // walls behind them glowed. They are painted on the surface: lit like it.
    // Additive decals (fluorescent tubes, candle glow) and boosted ones glow.
    if (fx.surfaceDecal && blendEnabled && !additive && fx.scale <= 1.0f &&
        g_config.decalFix && g_config.decalStripEmissive) {
        return e;
    }
    // The effect shader draws colour x scale: the (1 - influence) share
    // unlit, the rest lit. A lit surface here is at most white, so what the
    // game draws brighter than that glows:
    //  - the unlit share (explosion fireball puffs: SmokePuffsBrightNuke x38,
    //    influence 0.51, unlit 18.6, were grey smoke under the old
    //    influence < 0.5 rule alone);
    //  - the lit share's part above white, (scale - 1) x influence (the Fat
    //    Man's fireball dome, CoreSphereMesh x7.16 fully lit, was a brown
    //    dome), as bright as the sun lights the world now.
    // The game's lit share follows the scene's light, so it glows by
    // daylight and not at night (rain and water splashes, fully lit, glowed
    // through the night). An additive effect adds its whole lit share,
    // scale x influence, by the same daylight.
    const float lit = std::clamp(fx.lightingInfluence, 0.0f, 1.0f);
    const float daylight = WeatherBridge::DaylightLevel();
    const float unlit = fx.scale * (1.0f - lit);
    const float overbright = (std::max)(fx.scale - 1.0f, 0.0f) * lit * daylight;
    const bool oldSelfLit = fx.lightingInfluence < 0.5f && fx.scale > 1.0f;
    e.daylightDependent = lit > 0.0f && (additive || (!oldSelfLit && fx.scale > 1.0f));
    const bool selfLit = oldSelfLit || unlit >= 1.0f || overbright >= 1.0f;
    if (!additive && !selfLit) return e;
    const float intensity = additive ? unlit + fx.scale * lit * daylight
                                     : unlit + (oldSelfLit ? 0.0f : overbright);
    if (!(intensity > 0.0f)) {
        e.litAdditive = additive;
        return e;
    }
    for (int k = 0; k < 3; ++k) e.color[k] = std::pow(fx.color[k], 2.2f);
    e.intensity = intensity * g_config.effectsEmissiveIntensity;
    return e;
}

uint32_t Effects::ParticleCapacity(const void* geometry) {
    ParticleSource src = {};
    const void* data = nullptr;
    if (!ReadParticleHeaderGuarded(geometry, &src, &data)) return 0;
    uint32_t cap = src.maxCount;
    if (cap == 0) return 0;
    cap = (std::min)(cap, g_config.effectsMaxParticles);
    return (cap + 15u) & ~15u;
}

void Effects::CaptureParticles(uint64_t key, void* property, void* geometry, uint64_t frame) {
    if (!geometry) return;
    if (g_psysDataVtbl == 0) {
        static std::once_flag s_once;
        std::call_once(s_once, [] {
            g_psysDataVtbl = GameAddr::Addr(GameAddr::NiPSysData_vtbl);
        });
    }

    int8_t viewModel = -1;
    {
        std::lock_guard<std::mutex> lk(g_particleMx);
        ParticleEntry& e = g_particles[key];
        if (e.claimed == frame) return;  // one capture per frame (extra passes)
        e.claimed = frame;
        if (e.geometry != geometry) {
            e.geometry = geometry;
            e.viewModel = -1;
        }
        viewModel = e.viewModel;
    }
    if (viewModel < 0) {
        viewModel = SemanticCapture::IsViewModelGeometry(geometry) ? 1 : 0;
    }

    ParticleSource src = {};
    const void* data = nullptr;
    if (!ReadParticleHeaderGuarded(geometry, &src, &data)) {
        g_statFaults.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const uint32_t limit = (std::min)((uint32_t)src.maxCount, g_config.effectsMaxParticles);
    const uint32_t active = (std::min)((uint32_t)src.active, (uint32_t)src.maxCount);
    const uint32_t n = (std::min)(active, limit);
    if (active > n) g_statDropped.fetch_add(active - n, std::memory_order_relaxed);

    // Material: base colour tint (skipped for palette colour: the palette
    // remap replaces RGB, the tint picked the row), alpha, UV transform.
    FxInfo fx;
    Effects::ClassifyFx(property, /*isParticles=*/true, nullptr, /*full=*/false, &fx);
    const bool palette = fx.paletteTexture != nullptr;
    // [Effects] RainSceneParticles off: publish an empty frame (not drawn).
    const bool skipSystem = !g_config.effectsRainSceneParticles &&
                            ContainsCI(fx.textureName, "rainscene");

    thread_local Scratch s;
    s.Reserve((std::max)(n, 1u));
    ParticleArrays arr = { s.pos.data(), s.colour.data(), s.radius.data(), s.size.data(),
                           s.angle.data(), s.texIndex.data(), s.velocity.data(),
                           s.ageRatio.data(), s.subtex.data() };
    if (n > 0 && !CopyParticlesGuarded(data, &src, n, &arr)) {
        g_statFaults.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    // Billboard basis in the system's space. World systems face the render
    // camera (cameraNode rows: right, forward, up); view-model systems live
    // in the synthetic 1st-person space, which is locked to the camera bone
    // (NIF camera rows: right, up, backward).
    float camRight[3] = { 1, 0, 0 }, camUp[3] = { 0, 0, 1 }, camFwd[3] = { 0, 1, 0 };
    bool basisOk = false;
    if (viewModel == 1) {
        SemanticCapture::ViewModelAnchor anchor;
        if (SemanticCapture::GetViewModelAnchor(anchor)) {
            for (int k = 0; k < 3; ++k) {
                camRight[k] = anchor.rot[0][k];
                camUp[k]    = anchor.rot[1][k];
                camFwd[k]   = -anchor.rot[2][k];
            }
            basisOk = true;
        }
    } else {
        const CameraState cam = Camera::Get();
        if (cam.valid) {
            for (int k = 0; k < 3; ++k) {
                camRight[k] = cam.rawRot[0][k];
                camFwd[k]   = cam.rawRot[1][k];
                camUp[k]    = cam.rawRot[2][k];
            }
            basisOk = true;
        }
    }
    if (!basisOk) return;

    const float worldScale = (std::isfinite(src.scale) && src.scale > 0.0f) ? src.scale : 1.0f;
    const float sizeMul = worldScale * g_config.effectsParticleSize;
    const bool velocityAligned = src.hasVelocity && (src.aspectFlags & 0x1);
    const bool speedToAspect = src.hasVelocity && (src.aspectFlags & 0x100) &&
                               src.speed2 != src.speed1;
    const float baseAspect = (std::isfinite(src.aspect) && src.aspect > 0.01f && src.aspect < 100.0f)
                                 ? src.aspect : 1.0f;
    const uint32_t subCount = (std::min)(src.subtexCount, kMaxSubtex);

    // [Effects] PaletteRowBands: the bands of this system's made albedo, once
    // the runtime makes it that way.
    PaletteBands bands;
    bool banded = false;
    // [Effects] PaletteAlpha: the particle alpha's curve (the texture has the ramp).
    thread_local std::vector<float> alphaCurve;
    alphaCurve.clear();
    if (palette) {
        std::lock_guard<std::mutex> lk(g_particleMx);
        auto bIt = g_paletteBands.find(key);
        if (bIt != g_paletteBands.end() && g_paletteBandsMade.count(bIt->second.madeHash)) {
            bands = bIt->second;
            banded = true;
        }
        auto aIt = g_paletteAlpha.find(key);
        if (aIt != g_paletteAlpha.end()) alphaCurve = aIt->second;
    }

    thread_local std::vector<remixapi_HardcodedVertex> quads;
    quads.clear();
    quads.reserve((size_t)n * 4);
    uint32_t emitted = 0;
    const float halfCap = g_config.effectsMaxParticleHalfSize;
    uint32_t oversized = 0;
    float oversizedMax = 0.0f;
    for (uint32_t i = 0; i < n && !skipSystem; ++i) {
        const float* lp = &s.pos[(size_t)i * 3];
        float c[3];
        for (int k = 0; k < 3; ++k) {
            c[k] = (lp[0] * src.rot[0][k] + lp[1] * src.rot[1][k] + lp[2] * src.rot[2][k]) *
                       worldScale + src.pos[k];
        }
        // A particle read while the engine rewrites its buffer can hold any
        // value: non-finite or past the world (1e6 units) is dropped.
        constexpr float kMaxCenter = 1.0e6f;
        if (!(std::fabs(c[0]) <= kMaxCenter) || !(std::fabs(c[1]) <= kMaxCenter) ||
            !(std::fabs(c[2]) <= kMaxCenter)) {
            continue;
        }

        float colour[4] = { 1, 1, 1, 1 };
        if (src.hasColour) {
            for (int k = 0; k < 4; ++k) colour[k] = s.colour[(size_t)i * 4 + k];
        }
        const float alpha = colour[3] * fx.color[3];
        // The engine collapses particles at or below 5% opacity.
        if (!(alpha > 0.05f)) continue;

        const float radius = src.hasRadii ? s.radius[i] : 1.0f;
        const float size   = src.hasSizes ? s.size[i] : 1.0f;
        const float half = radius * size * sizeMul;
        if (!(half > 0.0f) || !std::isfinite(half)) continue;

        float right[3] = { camRight[0], camRight[1], camRight[2] };
        float up[3]    = { camUp[0], camUp[1], camUp[2] };
        float aspect = baseAspect;
        if (velocityAligned || speedToAspect) {
            float vel[3];
            for (int k = 0; k < 3; ++k) {
                vel[k] = s.velocity[(size_t)i * 3 + 0] * src.rot[0][k] +
                         s.velocity[(size_t)i * 3 + 1] * src.rot[1][k] +
                         s.velocity[(size_t)i * 3 + 2] * src.rot[2][k];
            }
            if (speedToAspect) {
                const float speed = std::sqrt(Dot(vel, vel));
                float t = (speed - src.speed1) / (src.speed2 - src.speed1);
                t = std::clamp(t, 0.0f, 1.0f);
                const float a2 = (std::isfinite(src.aspect2) && src.aspect2 > 0.01f) ? src.aspect2 : baseAspect;
                aspect = baseAspect + (a2 - baseAspect) * t;
            }
            if (velocityAligned) {
                // Up along the velocity projected onto the view plane.
                const float along = Dot(vel, camFwd);
                float pv[3] = { vel[0] - camFwd[0] * along, vel[1] - camFwd[1] * along,
                                vel[2] - camFwd[2] * along };
                if (Normalize(pv)) {
                    up[0] = pv[0]; up[1] = pv[1]; up[2] = pv[2];
                    Cross(up, camFwd, right);
                    Normalize(right);
                }
            }
        }
        if (src.hasRotation && !velocityAligned) {
            const float ang = s.angle[i];
            if (std::isfinite(ang) && ang != 0.0f) {
                const float cs = std::cos(ang), sn = std::sin(ang);
                float r2[3], u2[3];
                for (int k = 0; k < 3; ++k) {
                    r2[k] = right[k] * cs + up[k] * sn;
                    u2[k] = up[k] * cs - right[k] * sn;
                }
                std::memcpy(right, r2, sizeof(r2));
                std::memcpy(up, u2, sizeof(u2));
            }
        }
        // Aspect is engine data (speed-to-aspect interpolates two of them):
        // keep it to a sane band so a stray value cannot turn a drop into a
        // sky-wide sliver.
        // The aspect is width over height (Gamebryo): below 1 the quad is a streak
        // along its up axis, the velocity for velocity-aligned systems. Sparks
        // author 0.5; the flamer's jet goes from 1 to 0.25 with speed.
        aspect = std::isfinite(aspect) ? std::clamp(aspect, 1.0f / 16.0f, 16.0f) : 1.0f;
        float hx = half * aspect;
        float hy = half;
        if (halfCap > 0.0f && (hx > halfCap || hy > halfCap)) {
            ++oversized;
            oversizedMax = (std::max)(oversizedMax, (std::max)(hx, hy));
            hx = (std::min)(hx, halfCap);
            hy = (std::min)(hy, halfCap);
        }

        // UV rect: subtexture (atlas / flipbook frame), then the material's
        // UV scale and offset.
        float u0 = 0.0f, v0 = 0.0f, uw = 1.0f, vh = 1.0f;
        if (subCount) {
            const float ageRatio = src.hasVelocity ? s.ageRatio[i] : 0.0f;
            const uint32_t frame = SelectFrame(src.hasTexIndex,
                                               src.hasTexIndex ? s.texIndex[i] : 0,
                                               ageRatio, subCount);
            const float* rct = &s.subtex[(size_t)frame * 4];
            u0 = rct[0]; uw = rct[1];
            v0 = rct[2]; vh = rct[3];
        }

        // The band of the particle's own palette row: the engine's row is the
        // particle's grey (its colour modifier's ramp) times the base green.
        uint32_t band = 0;
        if (banded) {
            const float grey = std::clamp(colour[1], 0.0f, 1.0f);
            const float row = (g_config.effectsPaletteRowGamma == 1.0f
                                   ? grey : std::pow(grey, g_config.effectsPaletteRowGamma)) * bands.baseGreen;
            const float t = (row - bands.rowStart) / (bands.rowEnd - bands.rowStart);
            band = (uint32_t)std::clamp((int)(t * (float)bands.bands), 0, (int)bands.bands - 1);
        }

        float cr = std::clamp(colour[0], 0.0f, 1.0f), cg = std::clamp(colour[1], 0.0f, 1.0f),
              cb = std::clamp(colour[2], 0.0f, 1.0f);
        if (palette) {
            cr = cg = cb = 1.0f;
        } else {
            cr *= fx.color[0]; cg *= fx.color[1]; cb *= fx.color[2];
        }
        // Multiplicative smoke goes out as alpha blend (Effects::
        // IsMultiplicativeBlend): the darkening it applies is alpha x
        // (1 - tint), so a white particle stays invisible.
        float outAlpha = alpha;
        if (!alphaCurve.empty()) {
            // The palette's alpha row v = the particle alpha, read linearly
            // between the curve's samples at (k + 0.5) / count.
            const int count = (int)alphaCurve.size();
            const float f = std::clamp(alpha, 0.0f, 1.0f) * count - 0.5f;
            const int k0 = std::clamp((int)std::floor(f), 0, count - 1);
            const int k1 = (std::min)(k0 + 1, count - 1);
            const float w = std::clamp(f - (float)k0, 0.0f, 1.0f);
            outAlpha = alphaCurve[k0] + (alphaCurve[k1] - alphaCurve[k0]) * w;
        }
        if (src.multiplicative && !palette) {
            outAlpha *= 1.0f - std::clamp(0.2126f * cr + 0.7152f * cg + 0.0722f * cb, 0.0f, 1.0f);
        }
        const uint32_t packed = ((uint32_t)ToByte(outAlpha) << 24) | ((uint32_t)ToByte(cr) << 16) |
                                ((uint32_t)ToByte(cg) << 8) | (uint32_t)ToByte(cb);

        static const float kCorner[4][2] = { { -1, -1 }, { 1, -1 }, { 1, 1 }, { -1, 1 } };
        static const float kUv[4][2]     = { {  0,  1 }, { 1,  1 }, { 1, 0 }, {  0, 0 } };
        for (int q = 0; q < 4; ++q) {
            remixapi_HardcodedVertex v = {};
            for (int k = 0; k < 3; ++k) {
                v.position[k] = c[k] + right[k] * (kCorner[q][0] * hx) + up[k] * (kCorner[q][1] * hy);
                v.normal[k] = -camFwd[k];
            }
            const float u = u0 + kUv[q][0] * uw;
            const float vv = v0 + kUv[q][1] * vh;
            // A flipbook frame is the particle's whole UV: the material's UV
            // scale and offset apply only to systems without subtextures.
            // explosionnuke01.nif's fireball systems (SmokePuffsBrightNuke_d,
            // 4x4 frames) carry UV scales of 5 to 8; applied on top of the
            // frame they drew a grid of the whole sheet per particle, where
            // the game draws one puff.
            v.texcoord[0] = subCount ? u : u * fx.uvScale[0] + fx.uvOffset[0];
            v.texcoord[1] = subCount ? vv : vv * fx.uvScale[1] + fx.uvOffset[1];
            if (banded) {
                // Into the band: kept off its edges so filtering stays in the band.
                v.texcoord[1] = ((float)band + std::clamp(v.texcoord[1], 0.002f, 0.998f)) / (float)bands.bands;
            }
            v.color = packed;
            quads.push_back(v);
        }
        ++emitted;
    }

    g_statSystems.fetch_add(1, std::memory_order_relaxed);
    g_statParticles.fetch_add(emitted, std::memory_order_relaxed);

    if (oversized) {
        static std::atomic<int> sOversizedLogs{0};
        if (sOversizedLogs.fetch_add(1, std::memory_order_relaxed) < 32) {
            _MESSAGE("FO4RemixPlugin: [Effects] oversized particle key=0x%llX tex=\"%s\" count=%u/%u "
                     "maxHalf=%.0f cap=%.0f flags=0x%04X aspect=%.3f aspect2=%.3f speed=%.1f..%.1f "
                     "scale=%.2f origin=(%.0f,%.0f,%.0f)",
                     (unsigned long long)key, fx.textureName, oversized, n, oversizedMax, halfCap,
                     (unsigned)src.aspectFlags, src.aspect, src.aspect2, src.speed1, src.speed2,
                     worldScale, src.pos[0], src.pos[1], src.pos[2]);
        }
    }

    if (g_config.effectsLog) {
        static std::atomic<int> sLogs{0};
        static std::mutex s_seenMx;
        static std::unordered_set<void*> s_seen;
        bool first = false;
        {
            std::lock_guard<std::mutex> lk(s_seenMx);
            first = s_seen.size() < 4096 && s_seen.insert(fx.material).second;
        }
        if (first && sLogs.fetch_add(1, std::memory_order_relaxed) < 64) {
            char sub[192] = "";
            // With no live particles nothing was copied, so the scratch rects are another system's.
            if (subCount && n) {
                const float* r0 = s.subtex.data();
                const float* r1 = subCount > 1 ? r0 + 4 : r0;
                std::snprintf(sub, sizeof(sub),
                              " subtex=%u index=%d age0=%.2f [0]=(%.3f,%.3f,%.3f,%.3f) [1]=(%.3f,%.3f,%.3f,%.3f)",
                              subCount, src.hasTexIndex ? 1 : 0,
                              (n && src.hasVelocity) ? s.ageRatio[0] : -1.0f,
                              r0[0], r0[1], r0[2], r0[3], r1[0], r1[1], r1[2], r1[3]);
            }
            _MESSAGE("FO4RemixPlugin: [Effects] particles key=0x%llX tex=\"%s\" palette=%d vm=%d "
                     "mult=%d active=%u max=%u drawn=%u flags=0x%04X aspect=%.2f vel=%d scale=%.2f "
                     "half0=%.2f colour=(%.2f,%.2f,%.2f,%.2f)x%.2f%s",
                     (unsigned long long)key, fx.textureName, palette ? 1 : 0, (int)viewModel,
                     src.multiplicative ? 1 : 0,
                     (unsigned)src.active, (unsigned)src.maxCount, emitted,
                     (unsigned)src.aspectFlags, baseAspect, src.hasVelocity ? 1 : 0, worldScale,
                     n ? (src.hasRadii ? s.radius[0] : 1.0f) * (src.hasSizes ? s.size[0] : 1.0f) : 0.0f,
                     fx.color[0], fx.color[1], fx.color[2], fx.color[3], fx.scale, sub);
        }
    }

    // Palette particles: a capped trace of the particle colours the engine
    // picks the palette row from (age, then RGBA of a few particles).
    if (g_config.effectsLog && palette && src.hasColour && n > 0 && (frame % 8) == 0) {
        static std::atomic<int> s_palTrace{0};
        if (s_palTrace.fetch_add(1, std::memory_order_relaxed) < 80) {
            char buf[256] = "";
            int len = 0;
            for (uint32_t i = 0; i < n && i < 4 && len < 200; ++i) {
                len += std::snprintf(buf + len, sizeof(buf) - len, " [%.2f](%.2f,%.2f,%.2f,%.2f)",
                                     src.hasVelocity ? s.ageRatio[i] : -1.0f,
                                     s.colour[(size_t)i * 4 + 0], s.colour[(size_t)i * 4 + 1],
                                     s.colour[(size_t)i * 4 + 2], s.colour[(size_t)i * 4 + 3]);
            }
            _MESSAGE("FO4RemixPlugin: [Effects] palette colours key=0x%llX tex=\"%s\" n=%u%s",
                     (unsigned long long)key, fx.textureName, n, buf);
        }
    }

    std::lock_guard<std::mutex> lk(g_particleMx);
    auto it = g_particles.find(key);
    if (it == g_particles.end() || it->second.claimed != frame) return;  // forgotten meanwhile
    // Published only on success: a failed capture leaves the previous frame,
    // which the renderer ages out.
    it->second.frame = frame;
    it->second.viewModel = viewModel;
    it->second.quads.swap(quads);
}

bool Effects::TakeParticles(uint64_t key, uint64_t& inOutFrame, uint32_t capacity,
                            std::vector<remixapi_HardcodedVertex>& outQuads) {
    std::lock_guard<std::mutex> lk(g_particleMx);
    auto it = g_particles.find(key);
    if (it == g_particles.end() || it->second.frame <= inOutFrame) return false;
    inOutFrame = it->second.frame;
    const size_t maxVerts = (size_t)capacity * 4;
    const auto& q = it->second.quads;
    outQuads.assign(q.begin(), q.begin() + (std::min)(q.size(), maxVerts));
    return true;
}

uint64_t Effects::LastCaptureFrame(uint64_t key) {
    std::lock_guard<std::mutex> lk(g_particleMx);
    auto it = g_particles.find(key);
    return it == g_particles.end() ? 0 : it->second.frame;
}

void Effects::ForgetParticles(uint64_t key) {
    std::lock_guard<std::mutex> lk(g_particleMx);
    g_particles.erase(key);
    g_paletteBands.erase(key);
    g_paletteAlpha.erase(key);
}

void Effects::SetPaletteAlpha(uint64_t key, const float* rowAlpha, uint32_t count) {
    std::lock_guard<std::mutex> lk(g_particleMx);
    if (!rowAlpha || count == 0) {
        g_paletteAlpha.erase(key);
        return;
    }
    g_paletteAlpha[key].assign(rowAlpha, rowAlpha + count);
}

void Effects::SetPaletteBands(uint64_t key, uint64_t madeHash, uint32_t bands, float rowStart,
                              float rowEnd, float baseGreen) {
    std::lock_guard<std::mutex> lk(g_particleMx);
    if (bands < 2 || !(rowEnd > rowStart)) {
        g_paletteBands.erase(key);
        return;
    }
    g_paletteBands[key] = { madeHash, bands, rowStart, rowEnd, baseGreen };
}

void Effects::MarkPaletteBandsMade(uint64_t madeHash) {
    std::lock_guard<std::mutex> lk(g_particleMx);
    g_paletteBandsMade.insert(madeHash);
}

void Effects::ClearParticles() {
    std::lock_guard<std::mutex> lk(g_particleMx);
    g_particles.clear();
    g_paletteBands.clear();
    g_paletteAlpha.clear();
}

Effects::Stats Effects::ConsumeStats() {
    Stats s;
    s.systemsCaptured   = g_statSystems.exchange(0, std::memory_order_relaxed);
    s.particlesCaptured = g_statParticles.exchange(0, std::memory_order_relaxed);
    s.particlesDropped  = g_statDropped.exchange(0, std::memory_order_relaxed);
    s.captureFaults     = g_statFaults.exchange(0, std::memory_order_relaxed);
    return s;
}
