#pragma once

// The light path from a placed light to the Remix light the plugin sends:
// ExtractedLight (what the game thread read), LightRecord (the derived Remix
// values) and the remixapi structs. Pure code with no game memory access, so
// tools/cell_viewer's host sends lights exactly as the plugin does.

#include "config.h"
#include "fill_lights.h"
#include "fixture_lights.h"
#include "light_rules.h"
#include "remix/remix_c.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

// Placed light extracted from a cell's LIGH-based references. Revived
// 2026-07-07 (retired with the cell pipeline in phase 1B): with the
// Vault-111 walls fixed, sealed interiors lost the skybox light that had
// been leaking through the holes -- placed lights are the actual
// illumination source and must reach Remix as analytical lights.
struct ExtractedLight {
    uint64_t hash;          // stable ID from the REFR formID
    float position[3];      // world position (Beth X/Y already swapped)
    float color[3];         // LIGH DATA colour, 0..1 per channel (no fade applied)
    float fade;             // effective fade: LIGH FNAM + the ref's XLIG fade delta
    float radius;           // effective FO4 falloff radius: LIGH radius + the ref's XRDS delta
    bool isSpotLight;       // the engine draws a cone (BSLight shape spot; docs/LIGHTS.md)
    float spotDirection[3]; // spot axis, the light node's world rotation row 0 (X/Y swapped)
    float spotFOV;          // full cone angle, degrees
    float spotSoftness;     // cone edge softness (LightRules::SpotSoftness)
    // Light type as the engine built it (docs/LIGHTS.md): the BSLight shape
    // (Layout::BSLight::kShape*, 0 = no BSLight read), whether the light casts
    // shadows in the game, and where the spot axis came from.
    uint32_t engineShape = 0;
    bool     castsShadow = false;
    uint8_t  dirSource = 0;     // 0 = none, 1 = the live light node, 2 = the reference's Euler angles
    // The gobo (projected) texture path the game uses for this light, empty
    // when it has none. [Lights] Gobos sends it with spot lights.
    std::string goboTexture;
    // The light node's world rotation row 2 (local +Z, X/Y swapped like
    // spotDirection): the top of the gobo image. Zero when it was not read.
    float goboUp[3] = {};
    // Identity for the [LightAudit] lines (renderer side logs the submitted
    // Remix values against these).
    uint32_t refrFormID;
    uint32_t baseFormID;
    uint32_t lighFlags;
    // Position source (2026-09-24 light audit 2): 0 = the REFR's position,
    // 1 = the reference's live NiLight world translate, 2 = a light from the
    // engine's ShadowSceneNode list with no LIGH reference (addon-node /
    // NIF lights on workshop objects). liveLight = that NiLight (game
    // memory; dereferenced only on the game thread while heldRef holds a
    // reference on it -- BsExtraction::HoldLightRefs).
    uint8_t   posSource;
    bool      heldRef;
    uintptr_t liveLight;
    // Engine-list follow (2026-09-26, lights-4): the per-frame follow pass
    // re-reads an engine-list light's dimmer and culled state too. A light the
    // engine switched off (explosion / muzzle flash faded to 0, node culled,
    // light detached) is suppressed -- the renderer drops it -- instead of
    // lingering at its sampled brightness until the next poll.
    bool      suppressed;
    // [Replacements] StableLightKeys: the light's asset name and its key
    // (asset_keys.h); 0 and empty when the light has no stable name.
    uint64_t    assetKey = 0;
    std::string assetName;
    // [Lights] FixtureLights: the fixture's emitters and axes, resolved on the
    // game thread with the setting off too. Empty for any other light.
    FixtureLights::Placement fixture;
    // [Lights] FillLights: what a placed light without a fixture is to the
    // cover test (FillLights::ClassifyPlaced). None for every other light.
    FillLights::Class fillClass = FillLights::Class::None;
    // [Lights] WindowLights: the light's emittance region and the window that
    // covers it (window_lights_data.inc), or kNone. windowLight marks a window's
    // own rect light, whose emitter is sent whatever FixtureLights says.
    static constexpr uint32_t kNone = 0xFFFFFFFFu;
    uint32_t windowRegion = kNone;
    uint32_t windowIndex = kNone;
    bool     windowLight = false;
    // The all-round light the player carries (Pip-Boy, power armour helmet): its
    // share in fog is scaled by [Lights] PlayerLightHaze.
    bool     playerLight = false;
    // [Lights] Flicker (light_rules.h): how the game changes the light by itself, and
    // the brightness it has now as a share of fade. flickerLive: the follow pass
    // re-reads that share. atRest: the light stays at its parent node, without
    // the movement of the flicker.
    LightRules::Motion motion = LightRules::Motion::Steady;
    float    flickerAmplitude = 0.0f;
    float    flickerFade = 0.0f;   // what the game's brightness is a share of
    float    flicker = 1.0f;
    bool     flickerLive = false;
    bool     atRest = false;
    // The light's own falloff numbers (LightRules::Falloff); 0, 1, 2 = the usual curve.
    float    falloff[3] = { 0.0f, 1.0f, 2.0f };
};


// Live light records (2026-07-18, BetaRT recipe). Beyond the handle,
// each record keeps the DERIVED params last submitted (post config
// multipliers, camera-proximity flags resolved) so a snapshot can be
// diffed against what the runtime actually has. A changed light is
// updated in place via UpdateLightDefinition on the SAME handle+hash --
// the runtime's persistent RTXDI reservoirs survive, so no re-seed
// boiling -- with destroy+recreate as the fallback when the entry point
// is missing or the update fails. Remix thread only.
struct LightRecord {
    remixapi_LightHandle handle = nullptr;
    float position[3] = {};
    float radius = 0.0f;
    float radiance[3] = {};
    bool  isSpot = false;
    float spotDirection[3] = {};
    float spotConeAngle = 0.0f;
    float spotSoftness = 0.0f;
    bool  ignoreViewModel = false;  // near-camera flag, re-evaluated per snapshot
    float volumetricScale = 1.0f;   // [Lights] VolumetricScale
    // [Lights] FixtureLights: position, radius and the fields below are the
    // emitter's. A rect's sides are size, a cylinder's length is size[1].
    bool  atFixture = false;
    FixtureLights::Shape shape = FixtureLights::Shape::Sphere;
    float size[2] = {};
    float xAxis[3] = {};
    float yAxis[3] = {};
    float axis[3] = {};  // a disk's or rect's direction, a cylinder's long axis
    // [Replacements] StableLightKeys: chained as remixapi_AssetKeyEXT with
    // the light hash as its alias. 0 = no key.
    uint64_t    assetKey = 0;
    uint64_t    assetAlias = 0;
    std::string assetName;
    // [Lights] Gobos: the hash the gobo texture is uploaded under (GoboTextureHash),
    // 0 = no gobo. goboPath is the texture to upload under it.
    uint64_t    goboHash = 0;
    std::string goboPath;
    float       goboUp[3] = {};
    float       goboRotation = 0.0f;

    bool SameAs(const LightRecord& o) const {
        return volumetricScale == o.volumetricScale && assetKey == o.assetKey
            && goboHash == o.goboHash && goboRotation == o.goboRotation
            && std::memcmp(goboUp, o.goboUp, sizeof(goboUp)) == 0
            && position[0] == o.position[0] && position[1] == o.position[1]
            && position[2] == o.position[2] && radius == o.radius
            && radiance[0] == o.radiance[0] && radiance[1] == o.radiance[1]
            && radiance[2] == o.radiance[2] && isSpot == o.isSpot
            && spotDirection[0] == o.spotDirection[0]
            && spotDirection[1] == o.spotDirection[1]
            && spotDirection[2] == o.spotDirection[2]
            && spotConeAngle == o.spotConeAngle && spotSoftness == o.spotSoftness
            && shape == o.shape && atFixture == o.atFixture
            && std::memcmp(size, o.size, sizeof(size)) == 0
            && std::memcmp(xAxis, o.xAxis, sizeof(xAxis)) == 0
            && std::memcmp(yAxis, o.yAxis, sizeof(yAxis)) == 0
            && std::memcmp(axis, o.axis, sizeof(axis)) == 0
            && ignoreViewModel == o.ignoreViewModel;
    }
};


// The shape struct a light's info chains: a record is one of the four shapes.
// A spot sphere with a gobo also chains gobo.
struct LightShapeInfo {
    union {
        remixapi_LightInfoSphereEXT   sphere;
        remixapi_LightInfoDiskEXT     disk;
        remixapi_LightInfoRectEXT     rect;
        remixapi_LightInfoCylinderEXT cylinder;
    };
    remixapi_LightInfoGoboEXT gobo;
};

// [Lights] Gobos: the hash a gobo texture is uploaded and named under, from its
// path in any case and either slash. Never 0.
inline uint64_t GoboTextureHash(const std::string& path) {
    std::string key = "fo4rtx-gobo|";
    for (const char ch : path) {
        key += ch == '/' ? '\\' : (char)std::tolower((unsigned char)ch);
    }
    const uint64_t hash = FnvHash(key.c_str());
    return hash ? hash : 1;
}

// The number of Remix lights one extracted light becomes: its fixture's or
// window's emitters, else one.
inline uint32_t EmitterCount(const ExtractedLight& light, const PluginConfig& cfg) {
    const uint32_t n = (cfg.lightsFixtureLights || light.windowLight) ? light.fixture.Count() : 0;
    return n ? n : 1;
}

// Derives the submitted params for one extracted light: config multipliers,
// spot shaping, the fixture's emitter emitterIndex, and the near-camera
// ignoreViewModel flag (a light within arm's reach must not let the 1P arms/
// weapon shadow the whole scene). camPos is the camera in the same swapped
// space as light.position, or null when there is no camera. The handle and
// the asset key fields are left as they are. facePos is the player's face in
// light.position's space while the character editor is open, else null.
inline void DeriveLightRecord(const ExtractedLight& light, uint32_t emitterIndex, const PluginConfig& cfg,
                              const float* camPos, LightRecord& rec, const float* facePos = nullptr) {
    rec.position[0] = light.position[0];
    rec.position[1] = light.position[1];
    rec.position[2] = light.position[2];
    // Emitter size, not falloff: FO4's radius is the falloff
    // range; a small emitter sphere scaled from it keeps shadows
    // soft in proportion (0.025 = the retired pipeline's tuning).
    rec.radius = (std::max)(light.radius * 0.025f *
                            cfg.lightRadius, 0.5f);
    // Near-field cap ([Lights] NearFieldBoostMax, light audit 3,
    // 2026-09-24). The engine's window peaks at fade x colour at
    // d = 0 (1/w = 1.78x the match point at MatchFraction 0.5);
    // an inverse-square sphere of radius r reaches (d_m / r)^2 x
    // the match point at its surface -- 400x at the default
    // 0.025 x radius. Placed lights often sit against geometry:
    // Diamond City's street lamps (ResidentialStreetLamp01, 320
    // units tall) carry their light at +153 units, 5-11 units
    // from the pole (ESM refs 000A8E30..000A8E60), so the pole
    // got a blown-out hotspot halfway up. Growing the emitter to
    // d_m / sqrt(boost), capped at MaxEmitterRadius so a light
    // near a wall does not poke through it, bounds that ratio;
    // engine-matched radiance is recomputed from the new radius,
    // so the far field is unchanged.
    if (cfg.lightsIntensityMode == 1 && cfg.lightsNearFieldBoostMax > 0.0f) {
        const float dMatch = cfg.lightsMatchFraction * light.radius;
        float rNear = dMatch / std::sqrt(cfg.lightsNearFieldBoostMax);
        rNear = (std::min)(rNear, cfg.lightsMaxEmitterRadius);
        rec.radius = (std::max)(rec.radius, rNear);
    }
    // Radiance (2026-09-24 light audit). FO4 lights a surface
    // with fade x colour x window(d / radius): a light's peak is
    // set by fade alone, the radius only sets its reach. A sphere
    // of radiance L and radius r gives irradiance L * pi * (r/d)^2.
    //   Legacy (0): L = fade x 0.1 x radius, with r ~ radius --
    //     flux grew with radius^3, so at the same distance a
    //     1024-unit fill light came out 64x a 256-unit one of the
    //     same fade, and at a proportional distance 4x.
    //   Engine-matched (1): L makes the sphere's irradiance at
    //     d = MatchFraction x radius equal fade x colour x
    //     window(MatchFraction), window(x) = (1 - x^2)^2. The
    //     constant keeps a fade-1, 256-unit light (the vanilla
    //     default) at its legacy brightness: 25.6 / (0.5625*400).
    float intensity;
    if (cfg.lightsIntensityMode == 0) {
        intensity = light.fade * 0.1f * light.radius;
    } else {
        constexpr float kEngineMatchScale = 0.1138f;
        const float f = cfg.lightsMatchFraction;
        const float w = (1.0f - f * f) * (1.0f - f * f);
        const float dOverR = (f * light.radius) / rec.radius;
        intensity = kEngineMatchScale * light.fade * w * dOverR * dOverR;
        intensity *= LightRules::FalloffGain(light.falloff, f);
    }
    intensity *= light.flicker;
    float r = light.color[0] * intensity, g = light.color[1] * intensity,
          b = light.color[2] * intensity;
    const float cs = cfg.lightColorStrength;
    if (cs < 1.0f) {
        const float avg = (r + g + b) / 3.0f;
        r = avg + (r - avg) * cs;
        g = avg + (g - avg) * cs;
        b = avg + (b - avg) * cs;
    }
    rec.radiance[0] = r * cfg.lightIntensity;
    rec.radiance[1] = g * cfg.lightIntensity;
    rec.radiance[2] = b * cfg.lightIntensity;
    rec.isSpot = light.isSpotLight && light.spotFOV > 0.0f;
    // [Lights] GoboEmitterRadius: a gobo is a projected image, and a wide emitter
    // blurs it. A smaller sphere with radiance scaled by the area ratio sends the
    // same power, so the light is as bright away from the emitter.
    const float goboRadius = cfg.lightsGoboEmitterRadius;
    if (cfg.lightsGobos && rec.isSpot && !light.goboTexture.empty() && goboRadius > 0.0f &&
        rec.radius > goboRadius) {
        const float area = (rec.radius / goboRadius) * (rec.radius / goboRadius);
        rec.radiance[0] *= area;
        rec.radiance[1] *= area;
        rec.radiance[2] *= area;
        rec.radius = goboRadius;
    }
    if (rec.isSpot) {
        rec.spotDirection[0] = light.spotDirection[0];
        rec.spotDirection[1] = light.spotDirection[1];
        rec.spotDirection[2] = light.spotDirection[2];
        // FO4 FOV is the full cone angle.
        rec.spotConeAngle = light.spotFOV * 0.5f;
        rec.spotSoftness  = light.spotSoftness;
    } else {
        rec.spotDirection[0] = rec.spotDirection[1] = rec.spotDirection[2] = 0.0f;
        rec.spotConeAngle = 0.0f;
        rec.spotSoftness  = 0.0f;
    }
    // [Lights] FixtureLights: the fixture's emitter replaces the sphere
    // derived above, so it follows that sphere's color, fade and
    // multipliers. A spot's emitters are spheres with its cone. A window
    // light's rect is its emitter.
    const FixtureLights::Part* part = nullptr;
    const FixtureLights::Emitter* emitter =
        (cfg.lightsFixtureLights || light.windowLight) ? light.fixture.Get(emitterIndex, &part) : nullptr;
    if (emitter) {
        const FixtureLights::Derived d =
            FixtureLights::Derive(*emitter, *part, rec.radius);
        for (int k = 0; k < 3; ++k) {
            rec.position[k] = d.center[k];
            rec.radiance[k] *= d.radianceScale;
        }
        rec.radius = d.size[0];
        rec.shape = d.shape;
        rec.atFixture = true;
        if (d.shape != FixtureLights::Shape::Sphere) {
            std::memcpy(rec.size, d.size, sizeof(rec.size));
            std::memcpy(rec.xAxis, d.xAxis, sizeof(rec.xAxis));
            std::memcpy(rec.yAxis, d.yAxis, sizeof(rec.yAxis));
            std::memcpy(rec.axis, d.axis, sizeof(rec.axis));
        }
    }
    // [Lights] EditorFaceMatch. Inside the match point an inverse-square light
    // outgrows the game's window, and the editor's mirror has lights of fade 40
    // at 0.3 x their radius: the faces burned out. The light keeps the game's
    // brightness at the face instead of at the match point.
    if (facePos && cfg.lightsEditorFaceMatch && cfg.lightsIntensityMode == 1 && light.radius > 0.0f) {
        const float dx = rec.position[0] - facePos[0];
        const float dy = rec.position[1] - facePos[1];
        const float dz = rec.position[2] - facePos[2];
        const float f = cfg.lightsMatchFraction;
        const float x = (std::max)(std::sqrt(dx * dx + dy * dy + dz * dz), rec.radius) / light.radius;
        if (x < f) {
            const float wMatch = (1.0f - f * f) * (1.0f - f * f);
            const float wFace = (1.0f - x * x) * (1.0f - x * x);
            const float scale = wFace * x * x / (wMatch * f * f);
            for (int k = 0; k < 3; ++k) rec.radiance[k] *= (std::min)(scale, 1.0f);
        }
    }
    rec.ignoreViewModel = false;
    const float nearVMUnits = cfg.lightsNearCameraIgnoreVMUnits;
    if (nearVMUnits > 0.0f && camPos) {
        // Measured to the submitted emitter.
        const float dx = rec.position[0] - camPos[0];
        const float dy = rec.position[1] - camPos[1];
        const float dz = rec.position[2] - camPos[2];
        rec.ignoreViewModel =
            (dx * dx + dy * dy + dz * dz) < nearVMUnits * nearVMUnits;
    }
    rec.volumetricScale = cfg.lightsVolumetricScale * (light.playerLight ? cfg.lightsPlayerLightHaze : 1.0f);
    // [Lights] Gobos: only a spot sphere has the shaping axis a gobo projects along.
    rec.goboHash = 0;
    rec.goboPath.clear();
    std::memset(rec.goboUp, 0, sizeof(rec.goboUp));
    rec.goboRotation = 0.0f;
    if (cfg.lightsGobos && rec.isSpot && rec.shape == FixtureLights::Shape::Sphere && !light.goboTexture.empty()) {
        rec.goboHash = GoboTextureHash(light.goboTexture);
        rec.goboPath = light.goboTexture;
        std::memcpy(rec.goboUp, light.goboUp, sizeof(rec.goboUp));
        rec.goboRotation = cfg.lightsGoboRotation;
    }
}

// Fills the remixapi structs from a derived light record. shape and assetKey
// must outlive the call (info.pNext chains them), and so must rec (assetKey
// points at its alias). Records stay in FO4 units / world space; the [Output]
// transform is applied here: a point p goes out as p x scale - origin.
inline void FillLightInfo(uint64_t lhash, const LightRecord& rec, float scale, const double origin[3],
                          remixapi_LightInfo& info, LightShapeInfo& shape, remixapi_AssetKeyEXT& assetKey) {
    // [Output]: position rebased + scaled, emitter radius scaled.
    // Radiance is left alone: radius and distances scale together, so
    // the irradiance a surface receives is unchanged.
    float posOut[3];
    for (int k = 0; k < 3; ++k) posOut[k] = (float)((double)rec.position[k] * scale - origin[k]);
    void* shapeExt;
    if (rec.shape == FixtureLights::Shape::Disk) {
        remixapi_LightInfoDiskEXT& disk = shape.disk;
        disk = {};
        disk.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO_DISK_EXT;
        disk.position = { posOut[0], posOut[1], posOut[2] };
        disk.xAxis = { rec.xAxis[0], rec.xAxis[1], rec.xAxis[2] };
        disk.yAxis = { rec.yAxis[0], rec.yAxis[1], rec.yAxis[2] };
        // The disk emits only along direction.
        disk.direction = { rec.axis[0], rec.axis[1], rec.axis[2] };
        disk.xRadius = disk.yRadius = rec.radius * scale;
        disk.volumetricRadianceScale = rec.volumetricScale;
        shapeExt = &disk;
    } else if (rec.shape == FixtureLights::Shape::Rect) {
        remixapi_LightInfoRectEXT& rect = shape.rect;
        rect = {};
        rect.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO_RECT_EXT;
        rect.position = { posOut[0], posOut[1], posOut[2] };
        rect.xAxis = { rec.xAxis[0], rec.xAxis[1], rec.xAxis[2] };
        rect.yAxis = { rec.yAxis[0], rec.yAxis[1], rec.yAxis[2] };
        // The rect emits only along direction. The sizes are full sides.
        rect.direction = { rec.axis[0], rec.axis[1], rec.axis[2] };
        rect.xSize = rec.size[0] * scale;
        rect.ySize = rec.size[1] * scale;
        rect.volumetricRadianceScale = rec.volumetricScale;
        shapeExt = &rect;
    } else if (rec.shape == FixtureLights::Shape::Cylinder) {
        remixapi_LightInfoCylinderEXT& cylinder = shape.cylinder;
        cylinder = {};
        cylinder.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO_CYLINDER_EXT;
        cylinder.position = { posOut[0], posOut[1], posOut[2] };
        cylinder.radius = rec.radius * scale;
        cylinder.axis = { rec.axis[0], rec.axis[1], rec.axis[2] };
        cylinder.axisLength = rec.size[1] * scale;
        cylinder.volumetricRadianceScale = rec.volumetricScale;
        shapeExt = &cylinder;
    } else {
        remixapi_LightInfoSphereEXT& sphere = shape.sphere;
        sphere = {};
        sphere.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO_SPHERE_EXT;
        sphere.position = { posOut[0], posOut[1], posOut[2] };
        sphere.radius = rec.radius * scale;
        sphere.volumetricRadianceScale = rec.volumetricScale;
        if (rec.isSpot) {
            sphere.shaping_hasvalue = true;
            sphere.shaping_value.direction = { rec.spotDirection[0],
                                               rec.spotDirection[1],
                                               rec.spotDirection[2] };
            sphere.shaping_value.coneAngleDegrees = rec.spotConeAngle;
            sphere.shaping_value.coneSoftness = rec.spotSoftness;
            sphere.shaping_value.focusExponent = 0.0f;
            if (rec.goboHash != 0) {
                // The field of view stays 0, twice the cone angle, as the engine projects it.
                remixapi_LightInfoGoboEXT& gobo = shape.gobo;
                gobo = {};
                gobo.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO_GOBO_EXT;
                gobo.bodySize = uint32_t(sizeof(gobo) - offsetof(remixapi_LightInfoGoboEXT, bodySize));
                gobo.revision = 1;
                gobo.textureHash = rec.goboHash;
                gobo.up = { rec.goboUp[0], rec.goboUp[1], rec.goboUp[2] };
                gobo.rotationDegrees = rec.goboRotation;
                gobo.wrapMode = REMIXAPI_LIGHT_GOBO_WRAP_CLAMP;
                sphere.pNext = &gobo;
            }
        }
        shapeExt = &sphere;
    }
    info = {};
    info.sType = REMIXAPI_STRUCT_TYPE_LIGHT_INFO;
    info.pNext = shapeExt;
    info.hash = lhash;
    assetKey = {};
    if (rec.assetKey != 0) {
        // [Replacements] StableLightKeys: replacements are looked up by the
        // key, then the alias (the light hash), then the hash.
        assetKey.sType = REMIXAPI_STRUCT_TYPE_ASSET_KEY_EXT;
        assetKey.pNext = shapeExt;
        assetKey.key = rec.assetKey;
        assetKey.aliases_values = &rec.assetAlias;
        assetKey.aliases_count = rec.assetAlias != 0 ? 1u : 0u;
        assetKey.assetName = rec.assetName.c_str();
        info.pNext = &assetKey;
    }
    info.radiance = { rec.radiance[0], rec.radiance[1], rec.radiance[2] };
    // Dynamic (lights-4, 2026-09-26): the runtime puts a
    // non-dynamic light "to sleep" after numFramesToKeepLights/2
    // (= 50) definition updates and then silently ignores every
    // further UpdateLightDefinition (rtx_fork_light.cpp
    // updateLightStaticSleep: isStaticCount counts updates, not
    // unchanged frames). Every update this plugin sends is a real
    // change, so any light that moved 50 times -- the Pip-Boy
    // light after ~1-3 s of walking, lights on actors and moving
    // objects -- froze where it was. Dynamic lights always take
    // the update; nothing else in the runtime reads the flag for
    // API lights (external lights are not garbage-collected by it).
    info.isDynamic = true;
    info.ignoreViewModel = rec.ignoreViewModel;
}
