#include "config.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "f4se/PluginAPI.h" // _MESSAGE

PluginConfig g_config = {};

// Path LoadConfig read from; host settings write menu changes back to it.
static char g_configPath[MAX_PATH] = {};

const char* GetPluginIniPath() {
    return g_configPath;
}

static bool GetIniBool(const char* section, const char* key, bool def, const char* path) {
    // GetPrivateProfileIntA parses NUMBERS only -- the string "true" reads
    // as 0. That silently disabled every "= true" line in the shipped ini
    // (GlowMapsEnabled, EmissiveColorEnabled, and the 2026-07-08 [Skinning]
    // Enabled flip that made the skinning revival look dead). Read the
    // string and accept the word forms plus numerics.
    char buf[32] = {};
    GetPrivateProfileStringA(section, key, "", buf, sizeof(buf), path);
    if (buf[0] == '\0') return def;
    if (_stricmp(buf, "true") == 0 || _stricmp(buf, "yes") == 0 ||
        _stricmp(buf, "on") == 0)
        return true;
    if (_stricmp(buf, "false") == 0 || _stricmp(buf, "no") == 0 ||
        _stricmp(buf, "off") == 0)
        return false;
    return atoi(buf) != 0;
}

static float GetIniFloat(const char* section, const char* key, float def, const char* path) {
    char buf[64];
    GetPrivateProfileStringA(section, key, "", buf, sizeof(buf), path);
    if (buf[0] == '\0') return def;
    return (float)atof(buf);
}

static int GetIniInt(const char* section, const char* key, int def, const char* path) {
    return GetPrivateProfileIntA(section, key, def, path);
}

// Unsigned ini read. A negative value used to be cast straight to uint32_t
// and wrap to ~4.29e9 (e.g. LodChunkStaleFrames=-1 silently became
// "effectively disabled" instead of an error) -- treat it as a typo and
// fall back to the default, loudly.
static uint32_t GetIniUInt(const char* section, const char* key, uint32_t def, const char* path) {
    const int v = GetPrivateProfileIntA(section, key, (int)def, path);
    if (v < 0) {
        _MESSAGE("FO4RemixPlugin: Config - [%s] %s=%d is negative; using default %u",
                 section, key, v, def);
        return def;
    }
    return (uint32_t)v;
}

// Range-clamped float ini read for keys with a documented [lo, hi] domain.
// Out-of-range values (typos like "=10" on a 0..1 knob) fed straight into
// material/light math before; clamp and log instead.
static float GetIniFloatClamped(const char* section, const char* key, float def,
                                float lo, float hi, const char* path) {
    float v = GetIniFloat(section, key, def, path);
    if (v < lo || v > hi) {
        const float c = v < lo ? lo : hi;
        _MESSAGE("FO4RemixPlugin: Config - [%s] %s=%.3f outside [%.3f, %.3f]; clamped to %.3f",
                 section, key, v, lo, hi, c);
        v = c;
    }
    return v;
}

void LoadConfig() {
    // Build path: same directory as the DLL. On failure every key silently
    // falls back to its code default, which looks like a mysteriously
    // misconfigured session -- say so in the log.
    char dllPath[MAX_PATH] = {};
    HMODULE hm = nullptr;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCSTR)&LoadConfig, &hm) ||
        !GetModuleFileNameA(hm, dllPath, MAX_PATH)) {
        _MESSAGE("FO4RemixPlugin: WARNING - could not resolve plugin DLL path "
                 "(err=%lu); ALL config keys fall back to code defaults",
                 GetLastError());
        dllPath[0] = '\0';
    }

    // Replace .dll with .ini
    char* dot = strrchr(dllPath, '.');
    if (dot) strcpy(dot, ".ini");
    else strcat(dllPath, ".ini");

    LoadConfigFrom(dllPath);
}

void LoadConfigFrom(const char* iniPath) {
    // The key readers below take the ini path as dllPath.
    const char* const dllPath = iniPath;
    _MESSAGE("FO4RemixPlugin: Loading config from %s", dllPath);
    if (dllPath[0]) strncpy_s(g_configPath, dllPath, _TRUNCATE);

    // [Logging]
    g_config.logShapeInfo   = GetIniBool("Logging", "LogShapeInfo",   false, dllPath);
    g_config.logRejections  = GetIniBool("Logging", "LogRejections",  false, dllPath);
    g_config.logTextures    = GetIniBool("Logging", "LogTextures",    false, dllPath);
    g_config.logLights      = GetIniBool("Logging", "LogLights",      false, dllPath);
    g_config.logMainMenuRT  = GetIniBool("Logging", "LogMainMenuRT",  false, dllPath);
    g_config.logUiDrawCensus = GetIniBool("Logging", "UiDrawCensus",  false, dllPath);

    // [Limits] MaxExtent retired 2026-07-10: the key was documented as a
    // shape-extent reject threshold but never consumed -- the resolvers use
    // a hard 1e6 NaN/garbage backstop. Wiring the shipped 10000 default in
    // would have started rejecting huge-local-extent LOD chunks, so the key
    // is dropped instead of silently changing behavior.

    // [Lights]
    g_config.lightsEnabled     = GetIniBool("Lights",  "Enabled",       true,  dllPath);
    g_config.lightIntensity    = GetIniFloatClamped("Lights", "Intensity", 1.0f, 0.0f, 1000.0f, dllPath);
    g_config.lightRadius       = GetIniFloatClamped("Lights", "RadiusMultiplier", 1.0f, 0.0f, 1000.0f, dllPath);
    g_config.lightColorStrength = GetIniFloatClamped("Lights", "ColorStrength", 1.0f, 0.0f, 1.0f, dllPath);
    g_config.lightsLinearColor = GetIniBool("Lights", "LinearColor", true, dllPath);
    g_config.lightsLiveUpdate  = GetIniBool("Lights", "LiveUpdate", true, dllPath);
    g_config.lightsNearCameraIgnoreVMUnits =
        GetIniFloatClamped("Lights", "NearCameraIgnoreViewModelUnits", 150.0f, 0.0f, 10000.0f, dllPath);
    g_config.lightsDrawEachFrame = GetIniBool("Lights", "DrawEachFrame", false, dllPath);
    g_config.lightsIntensityMode = GetIniUInt("Lights", "IntensityMode", 1, dllPath);
    if (g_config.lightsIntensityMode > 1) g_config.lightsIntensityMode = 1;
    g_config.lightsMatchFraction =
        GetIniFloatClamped("Lights", "MatchFraction", 0.5f, 0.05f, 0.95f, dllPath);
    g_config.lightsUseRefOverrides   = GetIniBool("Lights", "UseRefOverrides", true, dllPath);
    g_config.lightsSpotShaping       = GetIniBool("Lights", "SpotShaping", true, dllPath);
    g_config.lightsHonourEngineState = GetIniBool("Lights", "HonourEngineState", true, dllPath);
    g_config.lightAuditMax           = GetIniUInt("Logging", "LightAuditMax", 0, dllPath);
    g_config.lightsUseLiveWorldPosition = GetIniBool("Lights", "UseLiveWorldPosition", true, dllPath);
    g_config.lightsEngineLightList   = GetIniBool("Lights", "EngineLightList", true, dllPath);
    g_config.lightsTransientLights   = GetIniBool("Lights", "TransientLights", true, dllPath);
    g_config.lightsFollowIntervalFrames = GetIniUInt("Lights", "FollowIntervalFrames", 1, dllPath);
    g_config.lightsFollowMinMoveUnits =
        GetIniFloatClamped("Lights", "FollowMinMoveUnits", 1.0f, 0.0f, 1000.0f, dllPath);
    g_config.lightsNearFieldBoostMax =
        GetIniFloatClamped("Lights", "NearFieldBoostMax", 64.0f, 0.0f, 100000.0f, dllPath);
    g_config.lightsMaxEmitterRadius =
        GetIniFloatClamped("Lights", "MaxEmitterRadius", 24.0f, 0.5f, 4096.0f, dllPath);
    g_config.lightsEditorFaceMatch = GetIniBool("Lights", "EditorFaceMatch", true, dllPath);
    _MESSAGE("FO4RemixPlugin: Lights - NearFieldBoostMax=%.1f MaxEmitterRadius=%.1f",
             g_config.lightsNearFieldBoostMax, g_config.lightsMaxEmitterRadius);
    g_config.lightsEngineListSanity = GetIniBool("Lights", "EngineListSanity", true, dllPath);
    g_config.lightsEngineListMaxDistance =
        GetIniFloatClamped("Lights", "EngineListMaxDistance", 16384.0f, 0.0f, 1.0e6f, dllPath);
    g_config.lightsFollowFadeRatio =
        GetIniFloatClamped("Lights", "FollowFadeRatio", 1.5f, 0.0f, 100.0f, dllPath);
    g_config.lightsFlicker = GetIniBool("Lights", "Flicker", true, dllPath);
    _MESSAGE("FO4RemixPlugin: Lights - Flicker=%d", g_config.lightsFlicker ? 1 : 0);
    g_config.lightsVolumetricScale =
        GetIniFloatClamped("Lights", "VolumetricScale", 1.0f, 0.0f, 100.0f, dllPath);
    g_config.lightsPlayerLightHaze =
        GetIniFloatClamped("Lights", "PlayerLightHaze", 0.0f, 0.0f, 100.0f, dllPath);
    g_config.lightsFixtureLights = GetIniBool("Lights", "FixtureLights", true, dllPath);
    _MESSAGE("FO4RemixPlugin: Lights - FixtureLights=%d", g_config.lightsFixtureLights ? 1 : 0);
    g_config.lightsFillLights = GetIniUInt("Lights", "FillLights", 1, dllPath);
    if (g_config.lightsFillLights > 2) g_config.lightsFillLights = 1;
    g_config.lightsFillLightMaxFade =
        GetIniFloatClamped("Lights", "FillLightMaxFade", 2.0f, 0.0f, 100.0f, dllPath);
    g_config.lightsFillLightCoverUnits =
        GetIniFloatClamped("Lights", "FillLightCoverUnits", 256.0f, 0.0f, 1024.0f, dllPath);
    _MESSAGE("FO4RemixPlugin: Lights - FillLights=%u FillLightMaxFade=%.2f FillLightCoverUnits=%.0f",
             g_config.lightsFillLights, g_config.lightsFillLightMaxFade, g_config.lightsFillLightCoverUnits);
    g_config.lightsWindowLights = GetIniUInt("Lights", "WindowLights", 1, dllPath);
    if (g_config.lightsWindowLights > 1) g_config.lightsWindowLights = 1;
    g_config.lightsWindowOpenPanes = GetIniBool("Lights", "WindowOpenPanes", true, dllPath);
    g_config.lightsWindowGlass = GetIniBool("Lights", "WindowGlass", true, dllPath);
    g_config.lightsWindowLightIntensity =
        GetIniFloatClamped("Lights", "WindowLightIntensity", 1.0f, 0.0f, 100.0f, dllPath);
    g_config.lightsWindowPaneGlow = GetIniFloatClamped("Lights", "WindowPaneGlow", 0.25f, 0.0f, 10.0f, dllPath);
    g_config.lightsWindowGlassDirt = GetIniBool("Lights", "WindowGlassDirt", true, dllPath);
    g_config.lightsWindowGlassHaze = GetIniFloatClamped("Lights", "WindowGlassHaze", 0.001f, 0.0f, 0.1f, dllPath);
    g_config.lightsEmittanceRegions = GetIniBool("Lights", "EmittanceRegions", true, dllPath);
    g_config.lightsGobos = GetIniBool("Lights", "Gobos", true, dllPath);
    g_config.lightsGoboRotation = GetIniFloatClamped("Lights", "GoboRotation", 0.0f, -360.0f, 360.0f, dllPath);
    g_config.lightsGoboEmitterRadius = GetIniFloatClamped("Lights", "GoboEmitterRadius", 1.0f, 0.0f, 64.0f, dllPath);
    _MESSAGE("FO4RemixPlugin: Lights - Gobos=%d GoboRotation=%.1f GoboEmitterRadius=%.2f", g_config.lightsGobos ? 1 : 0,
             g_config.lightsGoboRotation, g_config.lightsGoboEmitterRadius);
    _MESSAGE("FO4RemixPlugin: Lights - WindowLights=%u WindowOpenPanes=%d WindowGlass=%d "
             "WindowLightIntensity=%.2f WindowPaneGlow=%.2f WindowGlassDirt=%d WindowGlassHaze=%.4f "
             "EmittanceRegions=%d",
             g_config.lightsWindowLights, g_config.lightsWindowOpenPanes ? 1 : 0, g_config.lightsWindowGlass ? 1 : 0,
             g_config.lightsWindowLightIntensity, g_config.lightsWindowPaneGlow,
             g_config.lightsWindowGlassDirt ? 1 : 0, g_config.lightsWindowGlassHaze,
             g_config.lightsEmittanceRegions ? 1 : 0);
    _MESSAGE("FO4RemixPlugin: Lights - EngineListSanity=%d EngineListMaxDistance=%.0f "
             "FollowFadeRatio=%.2f VolumetricScale=%.2f",
             g_config.lightsEngineListSanity ? 1 : 0, g_config.lightsEngineListMaxDistance,
             g_config.lightsFollowFadeRatio, g_config.lightsVolumetricScale);
    _MESSAGE("FO4RemixPlugin: Lights - UseLiveWorldPosition=%d EngineLightList=%d "
             "FollowIntervalFrames=%u FollowMinMoveUnits=%.1f",
             g_config.lightsUseLiveWorldPosition ? 1 : 0, g_config.lightsEngineLightList ? 1 : 0,
             g_config.lightsFollowIntervalFrames, g_config.lightsFollowMinMoveUnits);
    _MESSAGE("FO4RemixPlugin: Lights - IntensityMode=%u MatchFraction=%.2f UseRefOverrides=%d "
             "SpotShaping=%d HonourEngineState=%d LightAuditMax=%u",
             g_config.lightsIntensityMode, g_config.lightsMatchFraction,
             g_config.lightsUseRefOverrides ? 1 : 0, g_config.lightsSpotShaping ? 1 : 0,
             g_config.lightsHonourEngineState ? 1 : 0, g_config.lightAuditMax);
    _MESSAGE("FO4RemixPlugin: Lights - LiveUpdate=%d NearCameraIgnoreViewModelUnits=%.0f "
             "DrawEachFrame=%d",
             g_config.lightsLiveUpdate, g_config.lightsNearCameraIgnoreVMUnits,
             g_config.lightsDrawEachFrame ? 1 : 0);

    // [Skinning]
    g_config.skinningEnabled = GetIniBool("Skinning", "Enabled", true, dllPath);
    g_config.liveFaces      = GetIniBool("Skinning", "LiveFaces", true, dllPath);
    g_config.faceEveryTicks = GetIniUInt("Skinning", "FaceEveryTicks", 2, dllPath);
    g_config.facesPerTick   = GetIniUInt("Skinning", "FacesPerTick", 8, dllPath);
    g_config.skinnedOffscreenUpdateInterval =
        GetIniUInt("Skinning", "OffscreenUpdateInterval", 2, dllPath);
    g_config.skinnedFarUpdateDistance =
        GetIniFloatClamped("Skinning", "FarUpdateDistance", 6000.0f, 0.0f, 1000000.0f, dllPath);
    g_config.skinnedFarUpdateInterval =
        GetIniUInt("Skinning", "FarUpdateInterval", 2, dllPath);
    g_config.skinnedThrottleKeepRadius =
        GetIniFloatClamped("Skinning", "ThrottleKeepRadius", 1024.0f, 0.0f, 1000000.0f, dllPath);
    g_config.skinnedStaleOnScreenOnly =
        GetIniBool("Skinning", "StaleHideOnScreenOnly", true, dllPath);
    g_config.skinnedResidencyFromEngine =
        GetIniBool("Skinning", "ResidencyFromEngine", true, dllPath);
    g_config.skinnedResidencyHeldUpdateInterval =
        GetIniUInt("Skinning", "ResidencyHeldUpdateInterval", 4, dllPath);
    if (g_config.skinnedResidencyHeldUpdateInterval < 1)
        g_config.skinnedResidencyHeldUpdateInterval = 1;
    g_config.skinnedSyncRigidAttachments =
        GetIniBool("Skinning", "SyncRigidAttachments", true, dllPath);
    g_config.skinnedBoneSource = GetIniUInt("Skinning", "BoneSource", 1, dllPath);
    if (g_config.skinnedBoneSource > 1) g_config.skinnedBoneSource = 1;
    g_config.skinnedDismemberSegments =
        GetIniBool("Skinning", "DismemberSegments", true, dllPath);
    g_config.skinnedFollowBodyChanges = GetIniBool("Skinning", "FollowBodyChanges", true, dllPath);
    g_config.skinnedHideAppCulledParts =
        GetIniBool("Skinning", "HideAppCulledParts", true, dllPath);
    g_config.faceGenSegments =
        GetIniBool("Skinning", "FaceGenSegments", true, dllPath);
    g_config.skinnedBoneGuard = GetIniBool("Skinning", "BoneGuard", true, dllPath);
    g_config.skinnedBoneGuardFactor =
        GetIniFloatClamped("Skinning", "BoneGuardFactor", 8.0f, 2.0f, 1000.0f, dllPath);
    _MESSAGE("FO4RemixPlugin: Skinning - BoneGuard=%d BoneGuardFactor=%.1f",
             g_config.skinnedBoneGuard ? 1 : 0, g_config.skinnedBoneGuardFactor);
    g_config.skinnedRebindWait = GetIniBool("Skinning", "RebindWait", true, dllPath);
    _MESSAGE("FO4RemixPlugin: Skinning - RebindWait=%d", g_config.skinnedRebindWait ? 1 : 0);
    g_config.skinnedBoneAxisScales = GetIniBool("Skinning", "BodyWeight", true, dllPath);
    _MESSAGE("FO4RemixPlugin: Skinning - BodyWeight=%d", g_config.skinnedBoneAxisScales ? 1 : 0);
    _MESSAGE("FO4RemixPlugin: Skinning - FaceGenSegments=%d", g_config.faceGenSegments ? 1 : 0);
    _MESSAGE("FO4RemixPlugin: Skinning - DismemberSegments=%d FollowBodyChanges=%d HideAppCulledParts=%d",
             g_config.skinnedDismemberSegments ? 1 : 0, g_config.skinnedFollowBodyChanges ? 1 : 0,
             g_config.skinnedHideAppCulledParts ? 1 : 0);
    _MESSAGE("FO4RemixPlugin: Skinning - BoneSource=%u (1 = render-time snapshot, 0 = Present)",
             g_config.skinnedBoneSource);
    _MESSAGE("FO4RemixPlugin: Skinning - OffscreenUpdateInterval=%u FarUpdateDistance=%.0f "
             "FarUpdateInterval=%u ThrottleKeepRadius=%.0f StaleHideOnScreenOnly=%d "
             "ResidencyFromEngine=%d ResidencyHeldUpdateInterval=%u SyncRigidAttachments=%d",
             g_config.skinnedOffscreenUpdateInterval, g_config.skinnedFarUpdateDistance,
             g_config.skinnedFarUpdateInterval, g_config.skinnedThrottleKeepRadius,
             g_config.skinnedStaleOnScreenOnly ? 1 : 0,
             g_config.skinnedResidencyFromEngine ? 1 : 0,
             g_config.skinnedResidencyHeldUpdateInterval,
             g_config.skinnedSyncRigidAttachments ? 1 : 0);

    g_config.viewModelEnabled = GetIniBool("ViewModel", "Enabled", true, dllPath);
    g_config.viewModelBoneConventionFix =
        GetIniBool("ViewModel", "BoneConventionFix", true, dllPath);
    g_config.viewModelSeparateCamera = GetIniBool("ViewModel", "SeparateCamera", true, dllPath);
    g_config.viewModelSightOffset = GetIniBool("ViewModel", "SightOffset", true, dllPath);
    g_config.viewModelAnchorNiCamera = GetIniBool("ViewModel", "AnchorNiCamera", true, dllPath);
    g_config.viewModelReticleOnSight = GetIniBool("ViewModel", "ReticleOnSight", true, dllPath);
    g_config.viewModelFovOverride =
        GetIniFloatClamped("ViewModel", "FovOverride", 0.0f, 0.0f, 179.0f, dllPath);
    g_config.viewModelCategoryTag = GetIniBool("ViewModel", "CategoryTag", true, dllPath);
    g_config.viewModelScreenRefreshFrames =
        GetIniUInt("ViewModel", "ScreenRefreshFrames", 12, dllPath);
    g_config.pipboyScreenFeed = GetIniBool("ViewModel", "PipboyScreenFeed", true, dllPath);
    g_config.pipboyScreenTintR =
        GetIniFloatClamped("ViewModel", "PipboyScreenTintR", 0.08f, 0.0f, 1.0f, dllPath);
    g_config.pipboyScreenTintG =
        GetIniFloatClamped("ViewModel", "PipboyScreenTintG", 1.00f, 0.0f, 1.0f, dllPath);
    g_config.pipboyScreenTintB =
        GetIniFloatClamped("ViewModel", "PipboyScreenTintB", 0.09f, 0.0f, 1.0f, dllPath);
    g_config.pipboyScreenEmissiveScale =
        GetIniFloatClamped("ViewModel", "PipboyScreenEmissiveScale", 1.5f, 0.0f, 100.0f, dllPath);
    g_config.viewModelGlowFollowsExposure = GetIniBool("ViewModel", "GlowFollowsExposure", true, dllPath);
    g_config.viewModelGlowReferenceExposure =
        GetIniFloatClamped("ViewModel", "GlowReferenceExposure", 1.15f, 0.01f, 64.0f, dllPath);
    g_config.pipboyPresentation = GetIniUInt("Overlay", "PipboyPresentation", 2, dllPath);
    if (g_config.pipboyPresentation > 2) g_config.pipboyPresentation = 2;
    g_config.pipboyUseFinalTarget = GetIniBool("Overlay", "PipboyUseFinalTarget", true, dllPath);
    g_config.interface3dCapture = GetIniBool("Overlay", "Interface3DCapture", true, dllPath);
    g_config.interface3dCaptureRain = GetIniBool("Overlay", "Interface3DCaptureRain", false, dllPath);
    g_config.keepInterface3DOutOfWorld = GetIniBool("Overlay", "KeepInterface3DOutOfWorld", true, dllPath);
    g_config.workshopHighlight = GetIniBool("Overlay", "WorkshopHighlight", true, dllPath);
    g_config.menuScreenProjector = GetIniBool("Overlay", "MenuScreenProjector", true, dllPath);
    g_config.screenSpaceMenuCapture = GetIniBool("Overlay", "ScreenSpaceMenuCapture", true, dllPath);
    g_config.otherMenus = GetIniBool("Overlay", "OtherMenus", true, dllPath);
    g_config.overlayMultiLayer = GetIniBool("Overlay", "MultiLayerCapture", true, dllPath);
    g_config.captureMainMenu   = GetIniBool("Overlay", "CaptureMainMenu",   true, dllPath);
    _MESSAGE("FO4RemixPlugin: Overlay - MultiLayerCapture=%d CaptureMainMenu=%d "
             "PipboyPresentation=%u (0 both, 1 panel, 2 follow game) MenuScreenProjector=%d",
             g_config.overlayMultiLayer, g_config.captureMainMenu, g_config.pipboyPresentation,
             g_config.menuScreenProjector);
    g_config.overlayUiAlphaMode = GetIniUInt("Overlay", "UiAlphaMode", 0, dllPath);
    if (g_config.overlayUiAlphaMode > 1) g_config.overlayUiAlphaMode = 1;
    g_config.overlayUiAlphaCutoff =
        GetIniFloatClamped("Overlay", "UiAlphaCutoff", 0.005f, 0.0f, 1.0f, dllPath);
    g_config.overlayUiGamma = GetIniUInt("Overlay", "UiGamma", 0, dllPath);
    if (g_config.overlayUiGamma > 2) g_config.overlayUiGamma = 2;
    g_config.overlayUiSkipLayerMask = GetIniUInt("Overlay", "UiSkipLayerMask", 0, dllPath) & 0xFFu;
    g_config.overlayUiHiddenClearFrames = GetIniUInt("Overlay", "UiHiddenClearFrames", 4, dllPath);
    if (g_config.overlayUiHiddenClearFrames > 600) g_config.overlayUiHiddenClearFrames = 600;
    _MESSAGE("FO4RemixPlugin: Overlay - UiAlphaMode=%u UiAlphaCutoff=%.3f UiGamma=%u "
             "UiSkipLayerMask=0x%X UiHiddenClearFrames=%u",
             g_config.overlayUiAlphaMode, g_config.overlayUiAlphaCutoff, g_config.overlayUiGamma,
             g_config.overlayUiSkipLayerMask, g_config.overlayUiHiddenClearFrames);
    _MESSAGE("FO4RemixPlugin: ViewModel - SeparateCamera=%d SightOffset=%d AnchorNiCamera=%d "
             "ReticleOnSight=%d FovOverride=%.1f CategoryTag=%d ScreenRefreshFrames=%u "
             "PipboyScreenFeed=%d tint=(%.2f,%.2f,%.2f) emissive=%.1f GlowFollowsExposure=%d "
             "GlowReferenceExposure=%.2f",
             g_config.viewModelSeparateCamera, g_config.viewModelSightOffset,
             g_config.viewModelAnchorNiCamera, g_config.viewModelReticleOnSight,
             g_config.viewModelFovOverride,
             g_config.viewModelCategoryTag, g_config.viewModelScreenRefreshFrames,
             g_config.pipboyScreenFeed, g_config.pipboyScreenTintR,
             g_config.pipboyScreenTintG, g_config.pipboyScreenTintB,
             g_config.pipboyScreenEmissiveScale, g_config.viewModelGlowFollowsExposure,
             g_config.viewModelGlowReferenceExposure);

    // [Emissive]
    g_config.emissiveGlowMapsEnabled = GetIniBool("Emissive", "GlowMapsEnabled", true, dllPath);
    g_config.glowMapEngineEmit       = GetIniBool("Emissive", "GlowMapEngineEmit", true, dllPath);
    g_config.glowMapColor            = GetIniBool("Emissive", "GlowMapColor", true, dllPath);
    g_config.skipFaintGlow           = GetIniBool("Emissive", "SkipFaintGlow", true, dllPath);
    g_config.honorTextureClamp       = GetIniBool("Materials", "HonorTextureClamp", true, dllPath);
    g_config.solidShapes             = GetIniBool("Materials", "SolidShapes", true, dllPath);
    g_config.opaqueWithoutHoles      = GetIniBool("Materials", "OpaqueWithoutHoles", true, dllPath);
    _MESSAGE("FO4RemixPlugin: Emissive - GlowMapEngineEmit=%d GlowMapColor=%d | Materials - HonorTextureClamp=%d",
             g_config.glowMapEngineEmit ? 1 : 0, g_config.glowMapColor ? 1 : 0, g_config.honorTextureClamp ? 1 : 0);
    g_config.emissiveColorEnabled    = GetIniBool("Emissive", "EmissiveColorEnabled", true, dllPath);
    g_config.emissiveIntensity       = GetIniFloatClamped("Emissive", "Intensity", 1.0f, 0.0f, 1000.0f, dllPath);
    g_config.emissiveLive            = GetIniBool("Emissive", "LiveEmission", true, dllPath);
    g_config.logEmissive             = GetIniBool("Emissive", "LogEmissive", false, dllPath);
    g_config.effectEmitters          = GetIniBool("Emissive", "EffectEmitters", true, dllPath);
    g_config.effectEmitterMinStrength =
        GetIniFloatClamped("Emissive", "EffectEmitterMinStrength", 1.2f, 0.0f, 1000.0f, dllPath);
    g_config.effectEmitterIntensity  =
        GetIniFloatClamped("Emissive", "EffectEmitterIntensity", 1.0f, 0.0f, 1000.0f, dllPath);
    g_config.effectEmitterSkipSprites =
        GetIniBool("Emissive", "EffectEmitterSkipSprites", true, dllPath);
    _MESSAGE("FO4RemixPlugin: Emissive - EffectEmitters=%d MinStrength=%.2f Intensity=%.2f "
             "SkipSprites=%d",
             g_config.effectEmitters ? 1 : 0, g_config.effectEmitterMinStrength,
             g_config.effectEmitterIntensity, g_config.effectEmitterSkipSprites ? 1 : 0);

    // [Effects]
    g_config.effectsEnabled   = GetIniBool("Effects", "Enabled", true, dllPath);
    g_config.effectsMeshes    = GetIniBool("Effects", "Meshes", true, dllPath);
    g_config.effectsParticles = GetIniBool("Effects", "Particles", true, dllPath);
    g_config.effectsMaxParticles = GetIniUInt("Effects", "MaxParticles", 2048, dllPath);
    g_config.effectsCheapParticleUpdates = GetIniBool("Effects", "CheapParticleUpdates", true, dllPath);
    if (g_config.effectsMaxParticles < 16)   g_config.effectsMaxParticles = 16;
    if (g_config.effectsMaxParticles > 8192) g_config.effectsMaxParticles = 8192;
    // SkipFakeVolumetrics is the key's old name; it only sets the default.
    g_config.effectsSkipFakeLightMeshes =
        GetIniBool("Effects", "SkipFakeLightMeshes",
                   GetIniBool("Effects", "SkipFakeVolumetrics", true, dllPath), dllPath);
    g_config.effectsEmissiveIntensity =
        GetIniFloatClamped("Effects", "EmissiveIntensity", 1.0f, 0.0f, 1000.0f, dllPath);
    g_config.effectsParticleSize =
        GetIniFloatClamped("Effects", "ParticleSize", 1.0f, 0.05f, 20.0f, dllPath);
    g_config.effectsMaxParticleHalfSize =
        GetIniFloatClamped("Effects", "MaxParticleHalfSize", 2048.0f, 0.0f, 1000000.0f, dllPath);
    g_config.effectsRainSceneParticles = GetIniBool("Effects", "RainSceneParticles", true, dllPath);
    g_config.effectsLensFlares = GetIniBool("Effects", "LensFlares", true, dllPath);
    g_config.effectsLensFlareStrength =
        GetIniFloatClamped("Effects", "LensFlareStrength", 0.35f, 0.0f, 4.0f, dllPath);
    g_config.effectsPaletteRowBands = (uint32_t)GetIniFloatClamped("Effects", "PaletteRowBands", 16.0f, 0.0f, 64.0f, dllPath);
    g_config.effectsPaletteRowGamma = GetIniFloatClamped("Effects", "PaletteRowGamma", 1.0f, 0.1f, 4.0f, dllPath);
    g_config.effectsPaletteAlpha = GetIniBool("Effects", "PaletteAlpha", true, dllPath);
    g_config.effectsPaletteVertexRows = GetIniBool("Effects", "PaletteVertexRows", true, dllPath);
    g_config.effectsGlowSheets = GetIniBool("Effects", "GlowSheets", true, dllPath);
    g_config.effectsLitSheets = GetIniBool("Effects", "LitSheets", false, dllPath);
    g_config.effectsSkyLitParticles = GetIniBool("Effects", "SkyLitParticles", true, dllPath);
    g_config.effectsRasterSmoke = GetIniBool("Effects", "RasterSmoke", true, dllPath);
    g_config.effectsSmokeInReflections = GetIniBool("Effects", "SmokeInReflections", true, dllPath);
    g_config.effectsSoftDepth = GetIniBool("Effects", "SoftDepth", true, dllPath);
    _MESSAGE("FO4RemixPlugin: Effects - MaxParticleHalfSize=%.0f RainSceneParticles=%d PaletteRowBands=%u",
             g_config.effectsMaxParticleHalfSize, g_config.effectsRainSceneParticles ? 1 : 0,
             g_config.effectsPaletteRowBands);
    g_config.effectsLog = GetIniBool("Effects", "Log", true, dllPath);
    g_config.effectsSkipRefraction = GetIniBool("Effects", "SkipRefraction", true, dllPath);
    g_config.effectsAnimatedAlpha  = GetIniBool("Effects", "AnimatedAlpha", true, dllPath);
    g_config.effectsFalloffShells  = GetIniBool("Effects", "FalloffShells", true, dllPath);
    g_config.effectsLiveMeshes     = GetIniBool("Effects", "LiveMeshes", true, dllPath);
    g_config.effectsImageSpaceValues = GetIniBool("Effects", "ImageSpaceValues", true, dllPath);
    g_config.effectsSkipBelowPixels = (std::max)(0.0f, GetIniFloat("Effects", "SkipBelowPixels", 0.5f, dllPath));
    g_config.effectsRadialBlur = GetIniBool("Effects", "RadialBlur", true, dllPath);
    g_config.effectsColourTables = GetIniBool("Effects", "ColourTables", true, dllPath);
    g_config.effectsColourTableStrength =
        GetIniFloatClamped("Effects", "ColourTableStrength", 0.5f, 0.0f, 1.0f, dllPath);
    g_config.effectsColourTableBrightness =
        GetIniFloatClamped("Effects", "ColourTableBrightness", 0.25f, 0.0f, 1.0f, dllPath);
    _MESSAGE("FO4RemixPlugin: Effects - ColourTables=%d ColourTableStrength=%.2f ColourTableBrightness=%.2f",
             g_config.effectsColourTables ? 1 : 0, g_config.effectsColourTableStrength,
             g_config.effectsColourTableBrightness);
    g_config.effectsLoadingFade = GetIniUInt("Effects", "LoadingFade", 1, dllPath);
    if (g_config.effectsLoadingFade > 2) g_config.effectsLoadingFade = 1;
    g_config.effectsLoadingFadeSeconds =
        GetIniFloatClamped("Effects", "LoadingFadeSeconds", 0.4f, 0.05f, 3.0f, dllPath);
    _MESSAGE("FO4RemixPlugin: Effects - LoadingFade=%u LoadingFadeSeconds=%.2f", g_config.effectsLoadingFade,
             g_config.effectsLoadingFadeSeconds);
    g_config.effectsDistortion = GetIniBool("Effects", "Distortion", true, dllPath);
    g_config.effectsDistortionStrength =
        GetIniFloatClamped("Effects", "DistortionStrength", 1.0f, 0.0f, 10.0f, dllPath);
    GetPrivateProfileStringA("Effects", "SkipShapes", "", g_config.effectsSkipShapes,
                             sizeof(g_config.effectsSkipShapes), dllPath);
    if (g_config.effectsSkipShapes[0]) {
        _MESSAGE("FO4RemixPlugin: Effects - SkipShapes=\"%s\"", g_config.effectsSkipShapes);
    }
    _MESSAGE("FO4RemixPlugin: Effects - Enabled=%d Meshes=%d Particles=%d MaxParticles=%u "
             "CheapParticleUpdates=%d SkipFakeLightMeshes=%d EmissiveIntensity=%.2f ParticleSize=%.2f Log=%d",
             g_config.effectsEnabled ? 1 : 0, g_config.effectsMeshes ? 1 : 0,
             g_config.effectsParticles ? 1 : 0, g_config.effectsMaxParticles,
             g_config.effectsCheapParticleUpdates ? 1 : 0,
             g_config.effectsSkipFakeLightMeshes ? 1 : 0, g_config.effectsEmissiveIntensity,
             g_config.effectsParticleSize, g_config.effectsLog ? 1 : 0);
    _MESSAGE("FO4RemixPlugin: Effects - SkipRefraction=%d AnimatedAlpha=%d FalloffShells=%d "
             "LiveMeshes=%d SkipBelowPixels=%.2f",
             g_config.effectsSkipRefraction ? 1 : 0, g_config.effectsAnimatedAlpha ? 1 : 0,
             g_config.effectsFalloffShells ? 1 : 0, g_config.effectsLiveMeshes ? 1 : 0, g_config.effectsSkipBelowPixels);

    // [SessionReport]
    g_config.sessionArchive       = GetIniBool("SessionReport", "Archive", true, dllPath);
    g_config.sessionReporter      = GetIniBool("SessionReport", "Reporter", true, dllPath);
    g_config.sessionArchiveKeep   = GetIniInt("SessionReport", "ArchiveKeep", 20, dllPath);
    if (g_config.sessionArchiveKeep < 1) g_config.sessionArchiveKeep = 1;
    g_config.sessionScrubUserName = GetIniBool("SessionReport", "ScrubUserName", true, dllPath);
    g_config.sessionSnapshots     = GetIniBool("SessionReport", "Snapshots", true, dllPath);
    g_config.sessionHangSeconds   = GetIniUInt("SessionReport", "HangSeconds", 15, dllPath);
    GetPrivateProfileStringA("SessionReport", "MarkKey", "F11", g_config.sessionMarkKey,
                             sizeof(g_config.sessionMarkKey), dllPath);
    g_config.sessionCrashLog      = GetIniBool("SessionReport", "CrashLog", true, dllPath);
    GetPrivateProfileStringA("SessionReport", "DebugCrashKey", "", g_config.sessionDebugCrashKey,
                             sizeof(g_config.sessionDebugCrashKey), dllPath);
    GetPrivateProfileStringA("SessionReport", "DebugHangKey", "", g_config.sessionDebugHangKey,
                             sizeof(g_config.sessionDebugHangKey), dllPath);

    // [Diagnostics]
    g_config.diagEnabled =GetIniBool("Diagnostics", "Enabled", true, dllPath);
    g_config.bucketTransformDump = GetIniUInt("Diagnostics", "BucketTransformDump", 0, dllPath);
    g_config.perfLogging = GetIniBool("Diagnostics", "PerfLogging", false, dllPath);
    g_config.perfLogIntervalFrames = GetIniUInt("Diagnostics", "PerfLogIntervalFrames", 300, dllPath);
    if (g_config.perfLogIntervalFrames < 10) g_config.perfLogIntervalFrames = 10;
    g_config.perfSpikeMs = GetIniFloatClamped("Diagnostics", "PerfSpikeMs", 50.0f, 1.0f, 100000.0f, dllPath);
    g_config.perfHookSpikeMs = GetIniFloatClamped("Diagnostics", "PerfHookSpikeMs", 10.0f, 0.0f, 100000.0f, dllPath);
    g_config.statusActiveStats = GetIniBool("Diagnostics", "StatusActiveStats", false, dllPath);
    _MESSAGE("FO4RemixPlugin: Diagnostics - Enabled=%d BucketTransformDump=%u PerfLogging=%d "
             "PerfLogIntervalFrames=%u PerfSpikeMs=%.1f PerfHookSpikeMs=%.1f StatusActiveStats=%d",
             g_config.diagEnabled, g_config.bucketTransformDump, g_config.perfLogging ? 1 : 0,
             g_config.perfLogIntervalFrames, g_config.perfSpikeMs, g_config.perfHookSpikeMs,
             g_config.statusActiveStats ? 1 : 0);
    g_config.statsPanel = GetIniBool("Diagnostics", "StatsPanel", true, dllPath);
    g_config.statsRasterGpuTiming = GetIniBool("Diagnostics", "StatsRasterGpuTiming", true, dllPath);
    _MESSAGE("FO4RemixPlugin: Diagnostics - StatsPanel=%d StatsRasterGpuTiming=%d",
             g_config.statsPanel ? 1 : 0, g_config.statsRasterGpuTiming ? 1 : 0);
    g_config.nearbyDumpRadius = GetIniFloatClamped("Diagnostics", "NearbyDumpRadius", 0.0f, 0.0f, 65536.0f, dllPath);
    g_config.nearbyDumpIntervalFrames = GetIniUInt("Diagnostics", "NearbyDumpIntervalFrames", 600, dllPath);
    if (g_config.nearbyDumpIntervalFrames < 30) g_config.nearbyDumpIntervalFrames = 30;
    _MESSAGE("FO4RemixPlugin: Diagnostics - NearbyDumpRadius=%.0f NearbyDumpIntervalFrames=%u",
             g_config.nearbyDumpRadius, g_config.nearbyDumpIntervalFrames);
    g_config.alphaCensus = GetIniBool("Diagnostics", "AlphaCensus", false, dllPath);
    _MESSAGE("FO4RemixPlugin: Diagnostics - AlphaCensus=%d", g_config.alphaCensus ? 1 : 0);
    g_config.hookChainTest = GetIniUInt("Diagnostics", "HookChainTest", 0, dllPath);
    GetPrivateProfileStringA("Diagnostics", "HookChainTestSite", "Godrays_ApplyLighting", g_config.hookChainTestSite,
                             sizeof(g_config.hookChainTestSite), dllPath);
    if (g_config.hookChainTest)
        _MESSAGE("FO4RemixPlugin: Diagnostics - HookChainTest=%u HookChainTestSite=%s", g_config.hookChainTest,
                 g_config.hookChainTestSite);

    // [SemanticCapture]
    g_config.semanticCaptureEnabled = GetIniBool("SemanticCapture", "Enabled", true, dllPath);
    g_config.resolveRetryWindowFrames = GetIniUInt("SemanticCapture", "ResolveRetryWindowFrames", 600, dllPath);
    g_config.engineLifetime = GetIniBool("SemanticCapture", "EngineLifetime", true, dllPath);
    g_config.fastSightings  = GetIniBool("SemanticCapture", "FastSightings", true, dllPath);
    _MESSAGE("FO4RemixPlugin: SemanticCapture - Enabled=%d ResolveRetryWindowFrames=%u "
             "EngineLifetime=%d FastSightings=%d",
             g_config.semanticCaptureEnabled, g_config.resolveRetryWindowFrames,
             g_config.engineLifetime, g_config.fastSightings);

    // [Culling]
    g_config.cullingTextureLRUGraceFrames  = GetIniUInt("Culling", "TextureLRUGraceFrames",  600, dllPath);
    g_config.cullingTextureLRUSweepPeriod  = GetIniUInt("Culling", "TextureLRUSweepPeriod",  60,  dllPath);
    g_config.cullingTextureBudgetMiB       = GetIniUInt("Culling", "TextureBudgetMiB",       0,   dllPath);
    g_config.cullingMaterialLRUGraceFrames = GetIniUInt("Culling", "MaterialLRUGraceFrames", 600, dllPath);
    g_config.cullingLodChunkStaleFrames    = GetIniUInt("Culling", "LodChunkStaleFrames",    30,  dllPath);
    g_config.cullingLodChunkStaleOnScreenOnly =
        GetIniBool("Culling", "LodChunkStaleOnScreenOnly", true, dllPath);
    g_config.cullingLodChunkResidencyFromEngine =
        GetIniBool("Culling", "LodChunkResidencyFromEngine", false, dllPath);
    g_config.cullingLodChunkResidencyHysteresisFrames =
        GetIniUInt("Culling", "LodChunkResidencyHysteresisFrames", 10, dllPath);
    if (g_config.cullingLodChunkResidencyHysteresisFrames > 600)
        g_config.cullingLodChunkResidencyHysteresisFrames = 600;
    _MESSAGE("FO4RemixPlugin: Culling - LodChunkStaleOnScreenOnly=%d "
             "LodChunkResidencyFromEngine=%d LodChunkResidencyHysteresisFrames=%u",
             g_config.cullingLodChunkStaleOnScreenOnly ? 1 : 0,
             g_config.cullingLodChunkResidencyFromEngine ? 1 : 0,
             g_config.cullingLodChunkResidencyHysteresisFrames);
    g_config.cullingLodChunkFarExtentRatio = GetIniFloat("Culling", "LodChunkFarExtentRatio", 0.0f, dllPath);
    g_config.cullingLodEngineResidency =
        GetIniBool("Culling", "LodEngineResidency", true, dllPath);
    g_config.cullingLodReplacementHoldFrames =
        GetIniUInt("Culling", "LodReplacementHoldFrames", 90, dllPath);
    if (g_config.cullingLodReplacementHoldFrames > 600)
        g_config.cullingLodReplacementHoldFrames = 600;
    g_config.cullingFullDetailFollowsCell =
        GetIniBool("Culling", "FullDetailFollowsCell", true, dllPath);
    g_config.cullingLodNotDrawnFrames =
        GetIniUInt("Culling", "LodNotDrawnFrames", 10, dllPath);
    if (g_config.cullingLodNotDrawnFrames > 600) g_config.cullingLodNotDrawnFrames = 600;
    g_config.cullingLodCoverLoadedArea =
        GetIniBool("Culling", "LodCoverLoadedArea", true, dllPath);
    _MESSAGE("FO4RemixPlugin: Culling - LodNotDrawnFrames=%u LodCoverLoadedArea=%d",
             g_config.cullingLodNotDrawnFrames, g_config.cullingLodCoverLoadedArea ? 1 : 0);
    g_config.cullingInteriorHidesLod =
        GetIniBool("Culling", "InteriorHidesLod", true, dllPath);
    g_config.cullingLodFollowsMoves =
        GetIniBool("Culling", "LodFollowsMoves", true, dllPath);
    _MESSAGE("FO4RemixPlugin: Culling - InteriorHidesLod=%d LodFollowsMoves=%d",
             g_config.cullingInteriorHidesLod ? 1 : 0, g_config.cullingLodFollowsMoves ? 1 : 0);
    _MESSAGE("FO4RemixPlugin: Culling - LodEngineResidency=%d LodReplacementHoldFrames=%u "
             "FullDetailFollowsCell=%d",
             g_config.cullingLodEngineResidency ? 1 : 0,
             g_config.cullingLodReplacementHoldFrames,
             g_config.cullingFullDetailFollowsCell ? 1 : 0);
    g_config.cullingForceEvictVramPct      = GetIniUInt("Culling", "ForceEvictVramPct",      0,  dllPath);
    g_config.cullingReleaseUnloadedFrames  = GetIniUInt("Culling", "ReleaseUnloadedFrames",  600, dllPath);
    g_config.cullingInteriorKeepUntilUnload = GetIniBool("Culling", "InteriorKeepUntilUnload", true, dllPath);
    _MESSAGE("FO4RemixPlugin: Culling - ReleaseUnloadedFrames=%u InteriorKeepUntilUnload=%d",
             g_config.cullingReleaseUnloadedFrames, g_config.cullingInteriorKeepUntilUnload ? 1 : 0);
    g_config.cullingSeedNearbyRadius = GetIniFloatClamped("Culling", "SeedNearbyRadius", 6000.0f, 0.0f, 65536.0f, dllPath);
    g_config.cullingSeedInteriorRooms = GetIniBool("Culling", "SeedInteriorRooms", true, dllPath);
    g_config.cullingSeedInteriorWholeCell = GetIniBool("Culling", "SeedInteriorWholeCell", true, dllPath);
    _MESSAGE("FO4RemixPlugin: Culling - SeedNearbyRadius=%.0f SeedInteriorRooms=%d SeedInteriorWholeCell=%d",
             g_config.cullingSeedNearbyRadius, g_config.cullingSeedInteriorRooms ? 1 : 0,
             g_config.cullingSeedInteriorWholeCell ? 1 : 0);
    g_config.cullingForceEvictPerSweep     = GetIniUInt("Culling", "ForceEvictPerSweep",     512, dllPath);
    g_config.cullingForceEvictViewPct      = GetIniUInt("Culling", "ForceEvictViewPct",      0,  dllPath);
    g_config.cullingForceEvictBehindDistance = GetIniFloat("Culling", "ForceEvictBehindDistance", 8000.0f, dllPath);
    g_config.cullingForceEvictAlwaysBehindDistance = GetIniFloat("Culling", "ForceEvictAlwaysBehindDistance", 0.0f, dllPath);
    g_config.cullingForceEvictLodBehindDistance = GetIniFloat("Culling", "ForceEvictLodBehindDistance", 0.0f, dllPath);
    g_config.cullingFrustumEnabled      = GetIniBool("Culling",  "FrustumCull",          true,    dllPath);
    g_config.cullingFrustumKeepRadius   = GetIniFloat("Culling", "FrustumKeepRadius",    4096.0f, dllPath);
    g_config.cullingFrustumFovMarginDeg = GetIniFloat("Culling", "FrustumFovMarginDeg",  12.0f,   dllPath);
    g_config.cullingFrustumLodChunks    = GetIniBool("Culling",  "FrustumCullLodChunks", false,   dllPath);
    g_config.cullingOcclusionEnabled       = GetIniBool("Culling", "OcclusionCull",           true, dllPath);
    g_config.cullingOcclusionStaleFrames   = GetIniUInt("Culling", "OcclusionStaleFrames",    30,   dllPath);
    g_config.cullingOcclusionMinSceneDraws = GetIniUInt("Culling", "OcclusionMinSceneDraws",  500,  dllPath);
    g_config.cullingHzbEnabled         = GetIniBool("Culling",  "HzbCull",               false,    dllPath);
    g_config.cullingHzbWidth           = GetIniUInt("Culling",  "HzbWidth",              256,      dllPath);
    g_config.cullingHzbHeight          = GetIniUInt("Culling",  "HzbHeight",             144,      dllPath);
    g_config.cullingHzbKeepRadius      = GetIniFloat("Culling", "HzbKeepRadius",         1024.0f,  dllPath);
    g_config.cullingHzbOccluderMinSize = GetIniFloat("Culling", "HzbOccluderMinSize",    512.0f,   dllPath);
    g_config.cullingHzbCullDelayFrames = GetIniUInt("Culling",  "HzbCullDelayFrames",    10,       dllPath);
    g_config.cullingHzbDepthMargin     = GetIniFloat("Culling", "HzbDepthMargin",        0.002f,   dllPath);
    g_config.cullingHzbOccluderMinAge  = GetIniUInt("Culling",  "HzbOccluderMinAgeFrames", 30,     dllPath);
    g_config.cullingHzbMaxOccluders    = GetIniUInt("Culling",  "HzbMaxOccluders",       256,      dllPath);
    g_config.cullingHzbMaxTris         = GetIniUInt("Culling",  "HzbMaxTris",            200000,   dllPath);
    g_config.cullingHzbRebuildInterval = GetIniUInt("Culling",  "HzbRebuildInterval",    2,        dllPath);
    _MESSAGE("FO4RemixPlugin: Culling(HZB) - HzbCull=%d Width=%u Height=%u KeepRadius=%.0f OccluderMinSize=%.0f CullDelayFrames=%u DepthMargin=%.4f OccluderMinAgeFrames=%u MaxOccluders=%u MaxTris=%u RebuildInterval=%u",
             g_config.cullingHzbEnabled,
             g_config.cullingHzbWidth,
             g_config.cullingHzbHeight,
             g_config.cullingHzbKeepRadius,
             g_config.cullingHzbOccluderMinSize,
             g_config.cullingHzbCullDelayFrames,
             g_config.cullingHzbDepthMargin,
             g_config.cullingHzbOccluderMinAge,
             g_config.cullingHzbMaxOccluders,
             g_config.cullingHzbMaxTris,
             g_config.cullingHzbRebuildInterval);
    _MESSAGE("FO4RemixPlugin: Culling - TextureLRUGraceFrames=%u TextureLRUSweepPeriod=%u TextureBudgetMiB=%u MaterialLRUGraceFrames=%u LodChunkStaleFrames=%u LodChunkFarExtentRatio=%.1f ForceEvictVramPct=%u ForceEvictPerSweep=%u ForceEvictViewPct=%u ForceEvictBehindDistance=%.0f ForceEvictAlwaysBehindDistance=%.0f ForceEvictLodBehindDistance=%.0f FrustumCull=%d FrustumKeepRadius=%.0f FrustumFovMarginDeg=%.1f FrustumCullLodChunks=%d OcclusionCull=%d OcclusionStaleFrames=%u OcclusionMinSceneDraws=%u",
             g_config.cullingTextureLRUGraceFrames,
             g_config.cullingTextureLRUSweepPeriod,
             g_config.cullingTextureBudgetMiB,
             g_config.cullingMaterialLRUGraceFrames,
             g_config.cullingLodChunkStaleFrames,
             g_config.cullingLodChunkFarExtentRatio,
             g_config.cullingForceEvictVramPct,
             g_config.cullingForceEvictPerSweep,
             g_config.cullingForceEvictViewPct,
             g_config.cullingForceEvictBehindDistance,
             g_config.cullingForceEvictAlwaysBehindDistance,
             g_config.cullingForceEvictLodBehindDistance,
             g_config.cullingFrustumEnabled,
             g_config.cullingFrustumKeepRadius,
             g_config.cullingFrustumFovMarginDeg,
             g_config.cullingFrustumLodChunks,
             g_config.cullingOcclusionEnabled,
             g_config.cullingOcclusionStaleFrames,
             g_config.cullingOcclusionMinSceneDraws);

    // [Materials]
    g_config.metalConversionEnabled = GetIniBool("Materials", "MetalConversionEnabled", true, dllPath);
    g_config.wetFilmOverlays        = GetIniBool("Materials", "WetFilmOverlays",        true, dllPath);
    g_config.eyeWetOverlay          = GetIniBool("Materials", "EyeWetOverlay",          false, dllPath);
    g_config.metalMetallicEnabled   = GetIniBool("Materials", "MetalMetallicEnabled",   false, dllPath);
    g_config.metalRoughnessEnabled  = GetIniBool("Materials", "MetalRoughnessEnabled",  false, dllPath);
    g_config.metalMetallic          = GetIniFloatClamped("Materials", "MetalMetallic",       0.85f, 0.0f, 1.0f, dllPath);
    g_config.metalAlbedoLumFloor    = GetIniFloatClamped("Materials", "MetalAlbedoLumFloor", 0.0f, 0.0f, 1.0f, dllPath);
    g_config.metalMinRoughness      = GetIniFloatClamped("Materials", "MetalMinRoughness",   0.15f, 0.0f, 1.0f, dllPath);
    g_config.roughnessMapsEnabled   = GetIniBool("Materials",  "RoughnessMapsEnabled",  true,  dllPath);
    g_config.roughnessMapFloor      = GetIniFloatClamped("Materials", "RoughnessMapFloor",   0.15f, 0.0f, 1.0f, dllPath);
    g_config.specAwareRoughness     = GetIniBool("Materials", "SpecAwareRoughness",     true, dllPath);
    g_config.specAwareLevelThreshold = GetIniFloatClamped("Materials", "SpecAwareLevelThreshold", 0.5f, 0.0f, 4.0f, dllPath);
    g_config.specAwareRoughMax      = GetIniFloatClamped("Materials", "SpecAwareRoughMax",   1.0f, 0.0f, 1.0f, dllPath);
    g_config.specAwareCurve         = GetIniFloatClamped("Materials", "SpecAwareCurve",      1.0f, 0.1f, 8.0f, dllPath);
    g_config.specAwarePerTexel      = GetIniBool("Materials", "SpecAwarePerTexel",      true,  dllPath);
    g_config.specAwareGlossExponent = GetIniFloatClamped("Materials", "SpecAwareGlossExponent", 1.0f, 0.5f, 3.0f, dllPath);
    g_config.decalMaterialKey       = GetIniBool("Materials", "DecalMaterialKey",       true,  dllPath);
    g_config.ignoreDefaultSpecMap   = GetIniBool("Materials", "IgnoreDefaultSpecMap",   true,  dllPath);
    g_config.noSpecMapRoughness     = GetIniFloatClamped("Materials", "NoSpecMapRoughness",  0.8f, 0.0f, 1.0f, dllPath);
    g_config.lodLandRough           = GetIniBool("Materials", "LodLandRough",           true,  dllPath);
    g_config.lodLandRoughness       = GetIniFloatClamped("Materials", "LodLandRoughness",    0.9f, 0.0f, 1.0f, dllPath);
    _MESSAGE("FO4RemixPlugin: Materials - SpecAwareRoughness=%d threshold=%.2f roughMax=%.2f curve=%.2f "
             "IgnoreDefaultSpecMap=%d NoSpecMapRoughness=%.2f LodLandRough=%d LodLandRoughness=%.2f",
             g_config.specAwareRoughness ? 1 : 0, g_config.specAwareLevelThreshold,
             g_config.specAwareRoughMax, g_config.specAwareCurve,
             g_config.ignoreDefaultSpecMap ? 1 : 0, g_config.noSpecMapRoughness,
             g_config.lodLandRough ? 1 : 0, g_config.lodLandRoughness);
    g_config.textureUpgradeOnApproach = GetIniBool("Materials", "TextureUpgradeOnApproach", false, dllPath);
    g_config.inPlaceTextureUpgrade  = GetIniBool("Materials", "InPlaceTextureUpgrade",  true, dllPath);
    g_config.textureStreamUpgrade    = GetIniBool("Materials", "TextureStreamUpgrade", true, dllPath);
    g_config.textureStreamUpgradeMiB = GetIniUInt("Materials", "TextureStreamUpgradeMiB", 16, dllPath);
    g_config.textureStreamUpgradeMs  = GetIniFloatClamped("Materials", "TextureStreamUpgradeMs", 0.5f, 0.05f, 10.0f, dllPath);
    g_config.textureStreamReleaseFrames = GetIniUInt("Materials", "TextureStreamReleaseFrames", 300, dllPath);
    g_config.keepSharpCutouts = GetIniBool("Materials", "KeepSharpCutouts", true, dllPath);
    _MESSAGE("FO4RemixPlugin: Materials - TextureStreamUpgrade=%d MiB/frame=%u ms/frame=%.2f releaseFrames=%u",
             g_config.textureStreamUpgrade ? 1 : 0, g_config.textureStreamUpgradeMiB,
             g_config.textureStreamUpgradeMs, g_config.textureStreamReleaseFrames);
    g_config.perInstanceMaterial    = GetIniBool("Materials", "PerInstanceMaterial",    false, dllPath);
    g_config.specGlossNative        = GetIniBool("Materials", "SpecGlossNative",        true,  dllPath);
    g_config.specMapLegacyChannels  = GetIniBool("Materials", "SpecMapLegacyChannels",  false, dllPath);
    g_config.gpuTint                = GetIniBool("Materials", "GpuTint",                true,  dllPath);
    g_config.skinTintGain           = GetIniFloatClamped("Materials", "SkinTintGain", 2.0f, 0.25f, 4.0f, dllPath);
    g_config.skinTintSoftLight      = GetIniBool("Materials", "SkinTintSoftLight", true, dllPath);
    g_config.dielectricSpecular     = GetIniBool("Materials", "DielectricSpecular", true, dllPath);
    g_config.dielectricSpecularScale = GetIniFloatClamped("Materials", "DielectricSpecularScale", 0.18f, 0.0f, 1.0f, dllPath);
    g_config.dielectricSpecularDirectOnly = GetIniBool("Materials", "DielectricSpecularDirectOnly", true, dllPath);
    g_config.specularFollowsMaterial = GetIniBool("Materials", "SpecularFollowsMaterial", true, dllPath);
    g_config.specularFollowsMaterialTerrainFloor = GetIniFloatClamped("Materials", "SpecularFollowsMaterialTerrainFloor", 0.25f, 0.0f, 1.0f, dllPath);
    g_config.specularOcclusion        = GetIniBool("Materials", "SpecularOcclusion", true, dllPath);
    g_config.specularOcclusionTerrain = GetIniFloatClamped("Materials", "SpecularOcclusionTerrain", 0.6f, 0.0f, 1.0f, dllPath);
    g_config.specularOcclusionFoliage = GetIniFloatClamped("Materials", "SpecularOcclusionFoliage", 0.8f, 0.0f, 1.0f, dllPath);
    g_config.specularOcclusionOther   = GetIniFloatClamped("Materials", "SpecularOcclusionOther", 1.0f, 0.0f, 1.0f, dllPath);
    g_config.materialTable            = GetIniBool("Materials", "MaterialTable", true, dllPath);
    g_config.materialTableFallback    = GetIniBool("Materials", "MaterialTableFallback", true, dllPath);
    g_config.materialTableLog         = GetIniBool("Materials", "MaterialTableLog", false, dllPath);
    g_config.surfaceLayers            = GetIniBool("Materials", "SurfaceLayers", true, dllPath);
    g_config.diffuseRoughness         = GetIniFloatClamped("Materials", "DiffuseRoughness", 1.0f, 0.0f, 1.0f, dllPath);
    g_config.hairColorFromNpc       = GetIniBool("Materials", "HairColorFromNpc",       true,  dllPath);
    g_config.decalFix               = GetIniBool("Materials", "DecalFix",               true, dllPath);
    g_config.projectedDecals        = GetIniBool("Decals", "Enabled", true, dllPath);
    g_config.projectedDecalsMax     = (std::clamp)(GetIniUInt("Decals", "MaxShown", 1500, dllPath), 50u, 8000u);
    g_config.decalDynamicFlag       = GetIniBool("Materials", "DecalDynamicFlag",       true,  dllPath);
    g_config.decalAlphaTestBlend    = GetIniBool("Materials", "DecalAlphaTestBlend",    true,  dllPath);
    g_config.decalBlendRemap        = GetIniBool("Materials", "DecalBlendRemap",        true,  dllPath);
    g_config.decalStripEmissive     = GetIniBool("Materials", "DecalStripEmissive",     true,  dllPath);
    g_config.decalVertexAlpha       = GetIniBool("Materials", "DecalVertexAlpha",       true,  dllPath);
    g_config.decalSolidSurfaces     = GetIniBool("Materials", "DecalSolidSurfaces",     true,  dllPath);
    g_config.separatePlates         = GetIniBool("Materials", "SeparatePlates",         true,  dllPath);
    g_config.paletteVertexAlpha     = GetIniBool("Materials", "PaletteVertexAlpha",     true,  dllPath);
    g_config.paletteRowsPerPart     = GetIniBool("Materials", "PaletteRowsPerPart",     true,  dllPath);
    g_config.litVertexAlpha         = GetIniBool("Materials", "LitVertexAlpha",         true,  dllPath);
    GetPrivateProfileStringA("Materials", "LitVertexAlphaMaterials", "fallenleaves", g_config.litVertexAlphaMaterials,
                             sizeof(g_config.litVertexAlphaMaterials), dllPath);
    g_config.hairBlendShade         = GetIniBool("Materials", "HairBlendShade",         true,  dllPath);
    g_config.hairCards              = GetIniBool("Materials", "HairCards",              true,  dllPath);
    g_config.translucentGlass       = GetIniBool("Materials", "TranslucentGlass",       true, dllPath);
    g_config.glassOpacityMax        = GetIniFloatClamped("Glass", "OpacityMax",      0.85f, 0.0f, 1.0f, dllPath);
    g_config.glassOpacityMaxNamed   = GetIniFloatClamped("Glass", "OpacityMaxNamed", 0.95f, 0.0f, 1.0f, dllPath);
    g_config.glassEmitMaxAdditive   = GetIniFloatClamped("Glass", "EmitMaxAdditive", 1.2f,  0.0f, 100.0f, dllPath);
    g_config.glassEmitMaxBlend      = GetIniFloatClamped("Glass", "EmitMaxBlend",    1.5f,  0.0f, 100.0f, dllPath);
    g_config.glassCutoutMax         = GetIniFloatClamped("Glass", "CutoutMax",       0.10f, 0.0f, 1.0f, dllPath);
    g_config.glassIor               = GetIniFloatClamped("Glass", "Ior",             1.5f,  1.0f, 3.0f, dllPath);
    g_config.glassLog               = GetIniBool("Glass", "Log", false, dllPath);
    g_config.glassDirtyTextures     = GetIniBool("Glass", "DirtyTextures", true, dllPath);
    g_config.glassDirtLayer         = GetIniBool("Glass", "DirtLayer", true, dllPath);
    g_config.glassDirtStrength      = GetIniFloatClamped("Glass", "DirtStrength",    1.0f,  0.0f, 8.0f, dllPath);
    _MESSAGE("FO4RemixPlugin: Glass - TranslucentGlass=%d OpacityMax=%.2f OpacityMaxNamed=%.2f "
             "EmitMaxAdditive=%.2f EmitMaxBlend=%.2f CutoutMax=%.2f Ior=%.2f Log=%d DirtyTextures=%d DirtLayer=%d "
             "DirtStrength=%.2f",
             g_config.translucentGlass ? 1 : 0, g_config.glassOpacityMax, g_config.glassOpacityMaxNamed,
             g_config.glassEmitMaxAdditive, g_config.glassEmitMaxBlend, g_config.glassCutoutMax,
             g_config.glassIor, g_config.glassLog ? 1 : 0, g_config.glassDirtyTextures ? 1 : 0,
             g_config.glassDirtLayer ? 1 : 0, g_config.glassDirtStrength);
    g_config.faceGenRuntimeTextures = GetIniBool("Materials", "FaceGenRuntimeTextures", true,  dllPath);
    g_config.materialUvTransform = GetIniBool("Materials", "MaterialUvTransform", true, dllPath);
    _MESSAGE("FO4RemixPlugin: Materials - MaterialUvTransform=%d", g_config.materialUvTransform ? 1 : 0);
    _MESSAGE("FO4RemixPlugin: Materials - FaceGenRuntimeTextures=%d",
             g_config.faceGenRuntimeTextures ? 1 : 0);
    _MESSAGE("FO4RemixPlugin: Materials - DecalFix parts: DynamicFlag=%d AlphaTestBlend=%d BlendRemap=%d "
             "StripEmissive=%d VertexAlpha=%d | DecalSolidSurfaces=%d",
             g_config.decalDynamicFlag ? 1 : 0, g_config.decalAlphaTestBlend ? 1 : 0,
             g_config.decalBlendRemap ? 1 : 0, g_config.decalStripEmissive ? 1 : 0,
             g_config.decalVertexAlpha ? 1 : 0, g_config.decalSolidSurfaces ? 1 : 0);
    // [Skin] (2026-09-26, the research notes)
    g_config.skinEnabled            = GetIniBool("Skin", "Enabled",          false, dllPath);
    g_config.skinSeamFix            = GetIniBool("Skin", "SeamFix",          true,  dllPath);
    g_config.skinIncludeCreatures   = GetIniBool("Skin", "IncludeCreatures", true,  dllPath);
    g_config.skinCornea             = GetIniBool("Skin", "Cornea",           true,  dllPath);
    g_config.skinRadiusMultiplier   = GetIniFloatClamped("Skin", "RadiusMultiplier", 1.0f,  0.0f, 20.0f,  dllPath);
    g_config.skinRadiusScale        = GetIniFloatClamped("Skin", "SkinRadiusScale",  15.4f, 0.0f, 500.0f, dllPath);
    g_config.skinFleshRadiusScale   = GetIniFloatClamped("Skin", "FleshRadiusScale", 4.2f,  0.0f, 500.0f, dllPath);
    g_config.skinEyeRadiusScale     = GetIniFloatClamped("Skin", "EyeRadiusScale",   1.05f, 0.0f, 500.0f, dllPath);
    g_config.skinRadiusColor[0]     = GetIniFloatClamped("Skin", "RadiusColorR",     1.0f,  0.0f, 1.0f,   dllPath);
    g_config.skinRadiusColor[1]     = GetIniFloatClamped("Skin", "RadiusColorG",     0.4f,  0.0f, 1.0f,   dllPath);
    g_config.skinRadiusColor[2]     = GetIniFloatClamped("Skin", "RadiusColorB",     0.2f,  0.0f, 1.0f,   dllPath);
    g_config.skinMaxSampleRadius    = GetIniFloatClamped("Skin", "MaxSampleRadius",  0.142857f, 0.0f, 1.0f, dllPath);
    g_config.skinCorneaThickness    = GetIniFloatClamped("Skin", "CorneaThickness",  0.028f, 0.0f, 10.0f, dllPath);
    g_config.skinCorneaIor          = GetIniFloatClamped("Skin", "CorneaIor",        1.4f,  1.0f, 3.0f,   dllPath);
    _MESSAGE("FO4RemixPlugin: Skin - Enabled=%d SeamFix=%d IncludeCreatures=%d Cornea=%d "
             "RadiusMultiplier=%.2f Skin=%.2f Flesh=%.2f Eye=%.2f RadiusColor=(%.2f,%.2f,%.2f) "
             "MaxSampleRadius=%.4f CorneaThickness=%.3f CorneaIor=%.2f",
             g_config.skinEnabled ? 1 : 0, g_config.skinSeamFix ? 1 : 0,
             g_config.skinIncludeCreatures ? 1 : 0, g_config.skinCornea ? 1 : 0,
             g_config.skinRadiusMultiplier, g_config.skinRadiusScale,
             g_config.skinFleshRadiusScale, g_config.skinEyeRadiusScale,
             g_config.skinRadiusColor[0], g_config.skinRadiusColor[1], g_config.skinRadiusColor[2],
             g_config.skinMaxSampleRadius, g_config.skinCorneaThickness, g_config.skinCorneaIor);
    // [Displacement] (heightmaps.h)
    g_config.heightmapsEnabled      = GetIniBool("Displacement", "Enabled",       true,  dllPath);
    g_config.heightmapSidecars      = GetIniBool("Displacement", "Sidecars",      true,  dllPath);
    g_config.heightmapMaterialSlots = GetIniBool("Displacement", "MaterialSlots", true,  dllPath);
    g_config.heightmapLogMaterials  = GetIniBool("Displacement", "LogMaterials",  false, dllPath);
    g_config.displaceIn             = GetIniFloatClamped("Displacement", "DisplaceIn",  0.05f, 0.0f, 1.0f, dllPath);
    g_config.displaceOut            = GetIniFloatClamped("Displacement", "DisplaceOut", 0.0f,  0.0f, 1.0f, dllPath);
    _MESSAGE("FO4RemixPlugin: Displacement - Enabled=%d Sidecars=%d MaterialSlots=%d LogMaterials=%d "
             "DisplaceIn=%.3f DisplaceOut=%.3f",
             g_config.heightmapsEnabled ? 1 : 0, g_config.heightmapSidecars ? 1 : 0,
             g_config.heightmapMaterialSlots ? 1 : 0, g_config.heightmapLogMaterials ? 1 : 0,
             g_config.displaceIn, g_config.displaceOut);
    _MESSAGE("FO4RemixPlugin: Materials - HairColorFromNpc=%d DecalFix=%d PaletteVertexAlpha=%d "
             "LitVertexAlpha=%d HairBlendShade=%d HairCards=%d",
             g_config.hairColorFromNpc ? 1 : 0, g_config.decalFix ? 1 : 0,
             g_config.paletteVertexAlpha ? 1 : 0, g_config.litVertexAlpha ? 1 : 0,
             g_config.hairBlendShade ? 1 : 0, g_config.hairCards ? 1 : 0);
    _MESSAGE("FO4RemixPlugin: Materials - MaterialTable=%d MaterialTableFallback=%d MaterialTableLog=%d SurfaceLayers=%d "
             "DiffuseRoughness=%.2f",
             g_config.materialTable ? 1 : 0, g_config.materialTableFallback ? 1 : 0,
             g_config.materialTableLog ? 1 : 0, g_config.surfaceLayers ? 1 : 0, g_config.diffuseRoughness);
    g_config.specMetalMode          = GetIniUInt("Materials", "SpecMetalMode", 1, dllPath);
    if (g_config.specMetalMode > 2) g_config.specMetalMode = 2;
    g_config.paletteGloss           = GetIniUInt("Materials", "PaletteGloss", 1, dllPath);
    if (g_config.paletteGloss > 2) g_config.paletteGloss = 2;
    _MESSAGE("FO4RemixPlugin: Materials - PaletteGloss=%u PaletteRowsPerPart=%d", g_config.paletteGloss,
             g_config.paletteRowsPerPart ? 1 : 0);
    g_config.specMetalStrength      = GetIniFloatClamped("Materials", "SpecMetalStrength",      1.0f,  0.0f, 1.0f, dllPath);
    g_config.specMetalLow           = GetIniFloatClamped("Materials", "SpecMetalLow",           0.33f, 0.0f, 1.0f, dllPath);
    g_config.specMetalHigh          = GetIniFloatClamped("Materials", "SpecMetalHigh",          0.67f, 0.0f, 1.0f, dllPath);
    if (g_config.specMetalHigh < g_config.specMetalLow + 0.07f)
        g_config.specMetalHigh = (std::min)(1.0f, g_config.specMetalLow + 0.07f);
    g_config.specMetalAlbedoLumMax  = GetIniFloatClamped("Materials", "SpecMetalAlbedoLumMax",  0.6f,  0.0f, 1.0f, dllPath);
    g_config.specMetalUseSpecColor  = GetIniBool("Materials", "SpecMetalUseSpecColor",  true,  dllPath);
    g_config.specMetalEnvScale      = GetIniBool("Materials", "SpecMetalEnvScale", true, dllPath);
    g_config.specMetalTintSaturation = GetIniFloatClamped("Materials", "SpecMetalTintSaturation", 0.25f, 0.0f, 1.0f, dllPath);
    _MESSAGE("FO4RemixPlugin: Materials - SpecMetalEnvScale=%d SpecMetalTintSaturation=%.2f",
             g_config.specMetalEnvScale ? 1 : 0, g_config.specMetalTintSaturation);
    g_config.specMetalSkipDielectricEnv = GetIniBool("Materials", "SpecMetalSkipDielectricEnv", true, dllPath);
    g_config.specMetalDirtGlossLow  = GetIniFloatClamped("Materials", "SpecMetalDirtGlossLow",  0.0f,  0.0f, 1.0f, dllPath);
    g_config.specMetalDirtGlossHigh = GetIniFloatClamped("Materials", "SpecMetalDirtGlossHigh", 0.0f,  0.0f, 1.0f, dllPath);
    _MESSAGE("FO4RemixPlugin: Materials - SpecMetalDirtGlossLow=%.2f SpecMetalDirtGlossHigh=%.2f (%s)",
             g_config.specMetalDirtGlossLow, g_config.specMetalDirtGlossHigh,
             g_config.specMetalDirtGlossHigh > g_config.specMetalDirtGlossLow ? "on" : "off");
    _MESSAGE("FO4RemixPlugin: Materials - SpecGlossNative=%d SpecMapLegacyChannels=%d GpuTint=%d SpecMetalMode=%u "
             "Strength=%.2f Low=%.2f High=%.2f AlbedoLumMax=%.2f UseSpecColor=%d SkipDielectricEnv=%d SkinTintGain=%.2f SkinTintSoftLight=%d",
             g_config.specGlossNative ? 1 : 0, g_config.specMapLegacyChannels ? 1 : 0,
             g_config.gpuTint ? 1 : 0,
             g_config.specMetalMode, g_config.specMetalStrength, g_config.specMetalLow,
             g_config.specMetalHigh, g_config.specMetalAlbedoLumMax,
             g_config.specMetalUseSpecColor ? 1 : 0, g_config.specMetalSkipDielectricEnv ? 1 : 0,
             g_config.skinTintGain, g_config.skinTintSoftLight ? 1 : 0);
    g_config.maxTextureDimension = GetIniUInt("Materials", "MaxTextureDimension", 2048, dllPath);
    g_config.diskTextureCache    = GetIniBool("Materials", "DiskTextureCache", true, dllPath);
    g_config.diskTextureCacheGiB = GetIniUInt("Materials", "DiskTextureCacheGiB", 8, dllPath);
    _MESSAGE("FO4RemixPlugin: Materials - MaxTextureDimension=%u DiskTextureCache=%d (cap %u GiB)",
             g_config.maxTextureDimension, g_config.diskTextureCache ? 1 : 0,
             g_config.diskTextureCacheGiB);
    _MESSAGE("FO4RemixPlugin: Materials - MetalConversionEnabled=%d MetalMetallicEnabled=%d MetalRoughnessEnabled=%d MetalMetallic=%.2f MetalAlbedoLumFloor=%.2f MetalMinRoughness=%.2f RoughnessMapsEnabled=%d RoughnessMapFloor=%.2f TextureUpgradeOnApproach=%d InPlaceTextureUpgrade=%d PerInstanceMaterial=%d",
             g_config.metalConversionEnabled, g_config.metalMetallicEnabled,
             g_config.metalRoughnessEnabled, g_config.metalMetallic,
             g_config.metalAlbedoLumFloor, g_config.metalMinRoughness,
             g_config.roughnessMapsEnabled, g_config.roughnessMapFloor,
             g_config.textureUpgradeOnApproach, g_config.inPlaceTextureUpgrade ? 1 : 0,
             g_config.perInstanceMaterial ? 1 : 0);

    // [Camera]
    g_config.cameraFovFromFrustum = GetIniBool("Camera", "FovFromFrustum", true, dllPath);
    g_config.cameraLatchWithBones = GetIniBool("Camera", "LatchWithBones", true, dllPath);
    _MESSAGE("FO4RemixPlugin: Camera - FovFromFrustum=%d LatchWithBones=%d",
             g_config.cameraFovFromFrustum, g_config.cameraLatchWithBones ? 1 : 0);

    // [Output]
    g_config.outputScaleEnabled = GetIniBool("Output", "ScaleEnabled", false, dllPath);
    g_config.outputUnitScale =
        GetIniFloatClamped("Output", "UnitScale", 1.428571f, 0.001f, 1000.0f, dllPath);
    g_config.outputSetSceneScale = GetIniBool("Output", "SetSceneScale", true, dllPath);
    GetPrivateProfileStringA("Output", "ScaledConfigVars",
        "rtx.fallbackLightRadius=100,rtx.mergedBucketCellSize=4096",
        g_config.outputScaledConfigVars, sizeof(g_config.outputScaledConfigVars), dllPath);
    g_config.outputMinNearPlane =
        GetIniFloatClamped("Output", "MinNearPlane", 0.0f, 0.0f, 1000.0f, dllPath);
    _MESSAGE("FO4RemixPlugin: Output - MinNearPlane=%.2f", g_config.outputMinNearPlane);
    _MESSAGE("FO4RemixPlugin: Output - ScaleEnabled=%d UnitScale=%.6f SetSceneScale=%d "
             "ScaledConfigVars=\"%s\"",
             g_config.outputScaleEnabled ? 1 : 0, g_config.outputUnitScale,
             g_config.outputSetSceneScale ? 1 : 0, g_config.outputScaledConfigVars);

    // [Overlay]
    g_config.hudOverlayEnabled  = GetIniBool("Overlay", "HudOverlayEnabled",  true, dllPath);
    g_config.restoreLegacyInput = GetIniBool("Overlay", "RestoreLegacyInput", false, dllPath);
    _MESSAGE("FO4RemixPlugin: Overlay - HudOverlayEnabled=%d RestoreLegacyInput=%d",
             g_config.hudOverlayEnabled, g_config.restoreLegacyInput);

    // [Performance]
    g_config.skipMissingIniFiles = GetIniBool("Performance", "SkipMissingIniFiles", true, dllPath);
    g_config.maxOpenFiles = GetIniInt("Performance", "MaxOpenFiles", 8192, dllPath);
    g_config.gpuInstancingEnabled = GetIniBool("Performance", "GpuInstancing", true, dllPath);
    g_config.batchedMirrorBase = GetIniBool("Performance", "BatchedMirrorBase", true, dllPath);
    g_config.maxPendingTextureReadbacks = GetIniUInt("Performance", "MaxPendingTextureReadbacks", 256, dllPath);
    g_config.resolveBudgetMs = GetIniFloatClamped("Performance", "ResolveBudgetMs", 3.0f, 0.0f, 1000.0f, dllPath);
    g_config.resolveSlowLogMs = GetIniFloatClamped("Performance", "ResolveSlowLogMs", 5.0f, 0.0f, 1000.0f, dllPath);
    g_config.decodeWorkerPercent = GetIniUInt("Performance", "DecodeWorkerPercent", 25, dllPath);
    if (g_config.decodeWorkerPercent < 1)   g_config.decodeWorkerPercent = 1;
    if (g_config.decodeWorkerPercent > 100) g_config.decodeWorkerPercent = 100;
    g_config.decodeWorkerMax = GetIniUInt("Performance", "DecodeWorkerMax", 4, dllPath);
    g_config.asyncMeshParse = GetIniBool("Performance", "AsyncMeshParse", true, dllPath);
    g_config.vnextMeshes = GetIniBool("Performance", "VNextMeshes", true, dllPath);
    g_config.vnextTextures = GetIniBool("Performance", "VNextTextures", true, dllPath);
    g_config.cpuTextureCacheMiB = GetIniUInt("Performance", "CpuTextureCacheMiB", 1024, dllPath);
    g_config.maxUploadMiBPerTick = GetIniUInt("Performance", "MaxUploadMiBPerTick", 48, dllPath);
    g_config.suppressGameRaster = GetIniBool("Performance", "SuppressGameRaster", true, dllPath);
    g_config.suppressGameCompute = GetIniBool("Performance", "SuppressGameCompute", true, dllPath);
    g_config.rasterSuppressFailSafe = GetIniBool("Performance", "RasterSuppressFailSafe", true, dllPath);
    g_config.suppressBackbufferComposite = GetIniBool("Performance", "SuppressBackbufferComposite", true, dllPath);
    g_config.uiRelockOnPreviousRT = GetIniBool("Performance", "UiRelockOnPreviousRT", true, dllPath);
    g_config.rasterGateLatch = GetIniBool("Performance", "RasterGateLatch", true, dllPath);
    g_config.uiKeepLockWhileHidden = GetIniBool("Performance", "UiKeepLockWhileHidden", true, dllPath);
    g_config.retainedInstances = GetIniBool("Performance", "RetainedInstances", true, dllPath);
    g_config.retainSkinned = GetIniBool("Performance", "RetainSkinned", false, dllPath);
    g_config.dirtyDrivenScene = GetIniBool("Performance", "DirtyDrivenScene", true, dllPath);
    g_config.dirtySceneVerifyFrames = GetIniUInt("Performance", "DirtySceneVerifyFrames", 1800, dllPath);
    g_config.dirtySceneVerifySlices = GetIniUInt("Performance", "DirtySceneVerifySlices", 30, dllPath);
    if (g_config.dirtySceneVerifySlices < 1)   g_config.dirtySceneVerifySlices = 1;
    if (g_config.dirtySceneVerifySlices > 600) g_config.dirtySceneVerifySlices = 600;
    g_config.sceneOpsBudgetMs =
        GetIniFloatClamped("Performance", "SceneOpsBudgetMs", 4.0f, 0.0f, 1000.0f, dllPath);
    g_config.readbackFenceAfterPresent =
        GetIniBool("Performance", "ReadbackFenceAfterPresent", true, dllPath);
    _MESSAGE("FO4RemixPlugin: FramePacing - DirtySceneVerifySlices=%u SceneOpsBudgetMs=%.1f "
             "ReadbackFenceAfterPresent=%d",
             g_config.dirtySceneVerifySlices, g_config.sceneOpsBudgetMs,
             g_config.readbackFenceAfterPresent ? 1 : 0);
    g_config.incrementalResolveScan =
        GetIniBool("Performance", "IncrementalResolveScan", true, dllPath);
    g_config.cullingLodFastWalk = GetIniBool("Culling", "LodFastWalk", true, dllPath);
    g_config.fastLodSnapshots = GetIniBool("Performance", "FastLodSnapshots", true, dllPath);
    g_config.retainedIncrementalBookkeeping =
        GetIniBool("Performance", "RetainedIncrementalBookkeeping", true, dllPath);
    g_config.lruStampFrames = GetIniUInt("Performance", "LruStampFrames", 16, dllPath);
    if (g_config.lruStampFrames < 1)  g_config.lruStampFrames = 1;
    if (g_config.lruStampFrames > 60) g_config.lruStampFrames = 60;
    g_config.skinnedRenderCaptureUnlocked =
        GetIniBool("Skinning", "RenderCaptureUnlocked", true, dllPath);
    _MESSAGE("FO4RemixPlugin: PluginCpu - IncrementalResolveScan=%d LodFastWalk=%d "
             "FastLodSnapshots=%d RetainedIncrementalBookkeeping=%d LruStampFrames=%u "
             "RenderCaptureUnlocked=%d",
             g_config.incrementalResolveScan ? 1 : 0, g_config.cullingLodFastWalk ? 1 : 0,
             g_config.fastLodSnapshots ? 1 : 0,
             g_config.retainedIncrementalBookkeeping ? 1 : 0, g_config.lruStampFrames,
             g_config.skinnedRenderCaptureUnlocked ? 1 : 0);
    g_config.retainedDestroyBatchFrames =
        GetIniUInt("Performance", "RetainedDestroyBatchFrames", 30, dllPath);
    if (g_config.retainedDestroyBatchFrames > 600) g_config.retainedDestroyBatchFrames = 600;
    g_config.poseDeadband =
        GetIniFloatClamped("Performance", "PoseDeadband", 0.01f, 0.0f, 16.0f, dllPath);
    g_config.readbackStagingPoolMiB =
        GetIniUInt("Performance", "ReadbackStagingPoolMiB", 64, dllPath);
    if (g_config.readbackStagingPoolMiB > 4096) g_config.readbackStagingPoolMiB = 4096;
    g_config.fenceOverlayReadback =
        GetIniBool("Performance", "FenceOverlayReadback", true, dllPath);
    _MESSAGE("FO4RemixPlugin: Performance - ReadbackStagingPoolMiB=%u FenceOverlayReadback=%d",
             g_config.readbackStagingPoolMiB, g_config.fenceOverlayReadback ? 1 : 0);
    g_config.respondToMemoryPressure =
        GetIniBool("Performance", "RespondToMemoryPressure", true, dllPath);
    g_config.memoryPressureMinDistance =
        GetIniFloatClamped("Performance", "MemoryPressureMinDistance", 12288.0f, 0.0f, 1000000.0f, dllPath);
    g_config.memoryPressureBatch = GetIniUInt("Performance", "MemoryPressureBatch", 128, dllPath);
    if (g_config.memoryPressureBatch < 1) g_config.memoryPressureBatch = 1;
    if (g_config.memoryPressureBatch > 4096) g_config.memoryPressureBatch = 4096;
    g_config.resolveVramGatePct = GetIniUInt("Performance", "ResolveVramGatePct", 100, dllPath);
    if (g_config.resolveVramGatePct > 200) g_config.resolveVramGatePct = 200;
    _MESSAGE("FO4RemixPlugin: Performance - RespondToMemoryPressure=%d MemoryPressureMinDistance=%.0f "
             "MemoryPressureBatch=%u ResolveVramGatePct=%u",
             g_config.respondToMemoryPressure ? 1 : 0, g_config.memoryPressureMinDistance,
             g_config.memoryPressureBatch, g_config.resolveVramGatePct);
    g_config.cullingKeepRetained = GetIniBool("Culling", "KeepRetainedWhenCulled", true, dllPath);
    g_config.resetOnLoadingMenu = GetIniBool("Performance", "ResetOnLoadingMenu", true, dllPath);
    g_config.vertexColorsEnabled = GetIniBool("Materials", "VertexColors", true, dllPath);
    g_config.gpuImportMaterialMaps = GetIniBool("Performance", "GpuImportMaterialMaps", true, dllPath);
    g_config.gpuHudOverlay = GetIniBool("Performance", "GpuHudOverlay", true, dllPath);
    _MESSAGE("FO4RemixPlugin: Performance - GpuInstancing=%d BatchedMirrorBase=%d MaxPendingTextureReadbacks=%u ResolveBudgetMs=%.1f DecodeWorkerPercent=%u DecodeWorkerMax=%u AsyncMeshParse=%d CpuTextureCacheMiB=%u MaxUploadMiBPerTick=%u SuppressGameRaster=%d RasterSuppressFailSafe=%d",
             g_config.gpuInstancingEnabled, g_config.batchedMirrorBase,
             g_config.maxPendingTextureReadbacks,
             g_config.resolveBudgetMs, g_config.decodeWorkerPercent,
             g_config.decodeWorkerMax, g_config.asyncMeshParse,
             g_config.cpuTextureCacheMiB,
             g_config.maxUploadMiBPerTick, g_config.suppressGameRaster,
             g_config.rasterSuppressFailSafe);
    _MESSAGE("FO4RemixPlugin: Performance - SuppressBackbufferComposite=%d GpuHudOverlay=%d "
             "RetainedDestroyBatchFrames=%u PoseDeadband=%.4f VNextMeshes=%d VNextTextures=%d",
             g_config.suppressBackbufferComposite, g_config.gpuHudOverlay,
             g_config.retainedDestroyBatchFrames, g_config.poseDeadband,
             g_config.vnextMeshes ? 1 : 0, g_config.vnextTextures ? 1 : 0);
    if (g_config.suppressGameRaster && !g_config.hudOverlayEnabled) {
        _MESSAGE("FO4RemixPlugin: WARNING - SuppressGameRaster=1 with "
                 "HudOverlayEnabled=0: no UI will be visible anywhere. The "
                 "Remix output covers the game window's whole client area, "
                 "so the HUD overlay is the only path the UI has to the "
                 "screen.");
    }

    // [Window]
    // MenuHotkey accepts hex ("0x77") or decimal; GetPrivateProfileIntA
    // parses decimal only, so read the string and strtoul(base 0).
    {
        char hk[32] = {};
        GetPrivateProfileStringA("Window", "MenuHotkey", "0x77", hk, sizeof(hk), dllPath);
        g_config.windowMenuHotkey = (uint32_t)strtoul(hk, nullptr, 0);
        GetPrivateProfileStringA("Window", "RasterToggleHotkey", "0x79", hk, sizeof(hk), dllPath);
        g_config.windowRasterToggleHotkey = (uint32_t)strtoul(hk, nullptr, 0);
    }
    _MESSAGE("FO4RemixPlugin: Window - single-window (child) MenuHotkey=0x%02X "
             "RasterToggleHotkey=0x%02X",
             g_config.windowMenuHotkey, g_config.windowRasterToggleHotkey);

    // [GameSide] -- engine-side render-pass skips (game_side_patches.cpp).
    g_config.gameSideSkipSunShadows   = GetIniBool("GameSide", "SkipSunShadows",   true, dllPath);
    g_config.gameSideSkipLocalShadows = GetIniBool("GameSide", "SkipLocalShadows", true, dllPath);
    g_config.gameSideSkipGodraysApply = GetIniBool("GameSide", "SkipGodraysApply", true, dllPath);
    g_config.gameSideSkipRainRoofMap = GetIniBool("GameSide", "SkipRainRoofMap", true, dllPath);
    g_config.gameSideSkipDecalPass   = GetIniBool("GameSide", "SkipDecalPass",   true, dllPath);
    g_config.gameSideSkipAmbientOcclusion = GetIniBool("GameSide", "SkipAmbientOcclusion", true, dllPath);
    g_config.gameSideFastVisibleLookup = GetIniBool("GameSide", "FastVisibleLookup", true, dllPath);
    g_config.gameSideGuardTextureArrayUploads =
        GetIniBool("GameSide", "GuardTextureArrayUploads", true, dllPath);

    // [GameSideOverrides] -- in-memory game setting overrides (game_setting_overrides.cpp).
    g_config.gsoNoFocusShadows = GetIniBool("GameSideOverrides", "NoFocusShadows", false, dllPath);
    g_config.gsoNoWaterDisplacements =
        GetIniBool("GameSideOverrides", "NoWaterDisplacements", false, dllPath);
    g_config.gsoNoDepthOfField = GetIniBool("GameSideOverrides", "NoDepthOfField", false, dllPath);
    g_config.gsoNoRadialBlur   = GetIniBool("GameSideOverrides", "NoRadialBlur", false, dllPath);
    g_config.gsoNoPrecipitationOcclusion =
        GetIniBool("GameSideOverrides", "NoPrecipitationOcclusion", false, dllPath);
    g_config.gsoMeshLodDistanceScale =
        GetIniFloatClamped("GameSideOverrides", "MeshLodDistanceScale", 4.0f, 1.0f, 20.0f, dllPath);

    // [AddressCheck] -- startup address verification (game_addresses.cpp).
    g_config.addrCheckVerifyBytes = GetIniBool("AddressCheck", "VerifyBytes", true, dllPath);

    // [Water] (the research notes)
    g_config.waterWorldUVs       = GetIniBool("Water", "WorldSpaceUVs", true, dllPath);
    g_config.waterUvTileSize     = GetIniFloatClamped("Water", "UvTileSize", 0.0f, 0.0f, 65536.0f, dllPath);
    g_config.waterSyncAnimation  = GetIniBool("Water", "SyncAnimation", true, dllPath);
    g_config.waterAnimationSpeed = GetIniFloatClamped("Water", "AnimationSpeed", 1.0f, 0.0f, 20.0f, dllPath);
    g_config.waterLodResidency   = GetIniBool("Water", "LodWaterResidency", true, dllPath);
    g_config.waterSkipDisplacement = GetIniBool("Water", "SkipDisplacementQuads", true, dllPath);
    g_config.waterClarity        = GetIniFloatClamped("Water", "Clarity", 1.0f, 0.1f, 20.0f, dllPath);
    g_config.waterCalmWaves      = GetIniBool("Water", "CalmWaves", true, dllPath);
    g_config.waterWaveStrength   = GetIniFloatClamped("Water", "WaveStrength", 1.0f, 0.0f, 8.0f, dllPath);
    _MESSAGE("FO4RemixPlugin: Water - WorldSpaceUVs=%d UvTileSize=%.1f SyncAnimation=%d "
             "AnimationSpeed=%.2f LodWaterResidency=%d SkipDisplacementQuads=%d Clarity=%.2f CalmWaves=%d WaveStrength=%.2f",
             g_config.waterWorldUVs ? 1 : 0, g_config.waterUvTileSize,
             g_config.waterSyncAnimation ? 1 : 0, g_config.waterAnimationSpeed,
             g_config.waterLodResidency ? 1 : 0, g_config.waterSkipDisplacement ? 1 : 0,
             g_config.waterClarity, g_config.waterCalmWaves ? 1 : 0, g_config.waterWaveStrength);
    g_config.waterUnderwaterMedium   = GetIniBool("Water", "UnderwaterMedium", true, dllPath);
    g_config.waterUnderwaterColor[0] = GetIniFloatClamped("Water", "UnderwaterColorR", 0.12f, 0.0f, 1.0f, dllPath);
    g_config.waterUnderwaterColor[1] = GetIniFloatClamped("Water", "UnderwaterColorG", 0.30f, 0.0f, 1.0f, dllPath);
    g_config.waterUnderwaterColor[2] = GetIniFloatClamped("Water", "UnderwaterColorB", 0.55f, 0.0f, 1.0f, dllPath);
    g_config.waterUnderwaterDistance = GetIniFloatClamped("Water", "UnderwaterDistance", 105.0f, 1.0f, 100000.0f, dllPath);
    _MESSAGE("FO4RemixPlugin: Water - UnderwaterMedium=%d UnderwaterColor=(%.2f,%.2f,%.2f) "
             "UnderwaterDistance=%.1f",
             g_config.waterUnderwaterMedium ? 1 : 0, g_config.waterUnderwaterColor[0],
             g_config.waterUnderwaterColor[1], g_config.waterUnderwaterColor[2],
             g_config.waterUnderwaterDistance);

    // [Weather] (the research notes). The sky's scale is Remix config (rtx.atmosphere.*), not pushed.
    g_config.weatherEnabled       = GetIniBool("Weather", "Enabled", true, dllPath);
    g_config.weatherLog              = GetIniBool("Weather", "Log", true, dllPath);
    g_config.weatherRuntimePrecipitation = GetIniBool("Weather", "RuntimePrecipitation", false, dllPath);
    g_config.weatherWetSurfaces = GetIniBool("Weather", "WetSurfaces", false, dllPath);
    _MESSAGE("FO4RemixPlugin: Weather WetSurfaces=%d", g_config.weatherWetSurfaces ? 1 : 0);
    g_config.weatherMoonThroughClouds = GetIniBool("Weather", "MoonThroughClouds", true, dllPath);
    g_config.weatherMoonPhases = GetIniBool("Weather", "MoonPhases", false, dllPath);
    g_config.weatherPrecipitationWind = GetIniFloatClamped("Weather", "PrecipitationWind", 3.0f, 0.0f, 50.0f, dllPath);
    g_config.weatherMoonlightColor   = GetIniFloat("Weather", "MoonlightColor", 1.6f, dllPath);

    _MESSAGE("FO4RemixPlugin: Weather Enabled=%d (reports the game weather to the runtime's weather presets) "
             "RuntimePrecipitation=%d PrecipitationWind=%.1f MoonlightColor=%.2f",
             g_config.weatherEnabled, g_config.weatherRuntimePrecipitation ? 1 : 0,
             g_config.weatherPrecipitationWind, g_config.weatherMoonlightColor);

    // [GameSky]
    g_config.gameSkyEnabled       = GetIniBool("GameSky", "Enabled", true, dllPath);
    g_config.gameSkyFog           = GetIniBool("GameSky", "Fog", true, dllPath);
    g_config.gameSkyFogColor      = GetIniBool("GameSky", "FogColor", true, dllPath);
    g_config.gameSkySunlight      = GetIniBool("GameSky", "Sunlight", true, dllPath);
    g_config.gameSkySunlightGameCurve = GetIniBool("GameSky", "SunlightGameCurve", false, dllPath);
    _MESSAGE("FO4RemixPlugin: GameSky SunlightGameCurve=%d", g_config.gameSkySunlightGameCurve ? 1 : 0);
    g_config.gameSkySunGroundColor = GetIniBool("GameSky", "SunGroundColor", false, dllPath);
    g_config.gameSkyClosedInteriors = GetIniBool("GameSky", "ClosedInteriors", true, dllPath);
    g_config.gameSkyExposure      = GetIniBool("GameSky", "Exposure", true, dllPath);
    g_config.gameSkyExposureStrength = GetIniFloatClamped("GameSky", "ExposureStrength", 2.0f, 0.0f, 4.0f, dllPath);
    g_config.gameSkyTwilightExposure = GetIniFloatClamped("GameSky", "TwilightExposure", 1.0f, 0.0f, 2.0f, dllPath);
    g_config.gameSkyInteriorExposure = GetIniFloatClamped("GameSky", "InteriorExposure", 0.0f, -4.0f, 6.0f, dllPath);
    g_config.gameSkyInteriorNightDimming = GetIniFloatClamped("GameSky", "InteriorNightDimming", 0.25f, 0.0f, 1.0f, dllPath);
    g_config.gameSkyUnitsPerMeter = GetIniFloatClamped("GameSky", "UnitsPerMeter", 70.0f, 1.0f, 10000.0f, dllPath);
    g_config.gameSkyFogHeightMeters = GetIniFloatClamped("GameSky", "FogHeightMeters", 15.0f, 0.0f, 1000.0f, dllPath);
    g_config.gameSkyMaxVisibilityMeters = GetIniFloatClamped("GameSky", "MaxVisibilityMeters", 3000.0f, 0.0f, 100000.0f, dllPath);
    g_config.gameSkyMaxClearZoneMeters = GetIniFloatClamped("GameSky", "MaxClearZoneMeters", 5.0f, -1.0f, 1000.0f, dllPath);
    g_config.gameSkySunSource     = GetIniInt("GameSky", "SunSource", 2, dllPath);
    if (g_config.gameSkySunSource < 0 || g_config.gameSkySunSource > 2) {
        _MESSAGE("FO4RemixPlugin: Config - [GameSky] SunSource=%d outside 0..2; using 2", g_config.gameSkySunSource);
        g_config.gameSkySunSource = 2;
    }
    g_config.gameSkySunRotationOffset = GetIniFloatClamped("GameSky", "SunRotationOffset", 0.0f, -360.0f, 360.0f, dllPath);
    _MESSAGE("FO4RemixPlugin: GameSky SunSource=%d SunRotationOffset=%.1f",
             g_config.gameSkySunSource, g_config.gameSkySunRotationOffset);
    GetPrivateProfileStringA("GameSky", "PresetKeysToBase", "hazeWorldScale,aerosolDensity,aerosolTint,cloudLayer2Enable,fogAlbedo",
                             g_config.gameSkyPresetKeysToBase, sizeof(g_config.gameSkyPresetKeysToBase), dllPath);
    _MESSAGE("FO4RemixPlugin: GameSky Enabled=%d Fog=%d FogColor=%d Sunlight=%d SunGroundColor=%d UnitsPerMeter=%.1f",
             g_config.gameSkyEnabled, g_config.gameSkyFog, g_config.gameSkyFogColor, g_config.gameSkySunlight,
             g_config.gameSkySunGroundColor ? 1 : 0, g_config.gameSkyUnitsPerMeter);

    // [Precombines]
    g_config.mergeInstanceExpansion = GetIniBool("Precombines", "MergeInstanceExpansion", true, dllPath);
    g_config.mergeInstanceRowVector = GetIniBool("Precombines", "MergeInstanceRowVector", true, dllPath);
    g_config.mergeInstanceConjugate = GetIniBool("Precombines", "MergeInstanceConjugate", false, dllPath);
    g_config.mergeInstanceDrawCapture = GetIniBool("Precombines", "MergeInstanceDrawCapture", true, dllPath);
    g_config.mergeTwoSided = GetIniBool("Precombines", "MergeTwoSided", true, dllPath);
    g_config.mergeShareSubMeshes = GetIniBool("Precombines", "MergeShareSubMeshes", false, dllPath);
    _MESSAGE("FO4RemixPlugin: Precombines - MergeInstanceExpansion=%d MergeInstanceRowVector=%d "
             "MergeInstanceConjugate=%d MergeInstanceDrawCapture=%d MergeTwoSided=%d "
             "MergeShareSubMeshes=%d",
             g_config.mergeInstanceExpansion, g_config.mergeInstanceRowVector,
             g_config.mergeInstanceConjugate, g_config.mergeInstanceDrawCapture,
             g_config.mergeTwoSided, g_config.mergeShareSubMeshes);

    // [Experimental]
    g_config.elideRetainedStatics = GetIniBool("Experimental", "ElideRetainedStatics", true, dllPath);
    _MESSAGE("FO4RemixPlugin: Experimental - ElideRetainedStatics=%d",
             g_config.elideRetainedStatics ? 1 : 0);

    // [Grass] / [Terrain]
    g_config.grassInstances            = GetIniBool("Grass", "ExpandInstances", true, dllPath);
    g_config.leafLight                 = GetIniFloatClamped("Foliage", "LeafLight", 1.0f, 0.0f, 3.0f, dllPath);
    g_config.grassMaxInstancesPerShape = GetIniUInt("Grass", "MaxInstancesPerShape", 4096, dllPath);
    g_config.grassMaxDistance          = GetIniFloatClamped("Grass", "MaxDistance", 8192.0f, 0.0f,
                                                            1.0e6f, dllPath);
    g_config.grassTrimCellSize         = GetIniFloatClamped("Grass", "TrimCellSize", 1024.0f, 0.0f,
                                                            65536.0f, dllPath);
    g_config.foliageMeshOverrides     = GetIniBool("Foliage", "MeshOverrides", false, dllPath);
    _MESSAGE("FO4RemixPlugin: Foliage - MeshOverrides=%d", g_config.foliageMeshOverrides ? 1 : 0);
    g_config.windAnimation      = GetIniBool("Foliage", "WindAnimation", false, dllPath);
    g_config.windRadius         = GetIniFloatClamped("Foliage", "WindRadius", WIND_RADIUS_DEFAULT, 0.0f, 100000.0f, dllPath);
    g_config.windMaxTrees       = GetIniUInt("Foliage", "WindMaxTrees", WIND_MAX_TREES_DEFAULT, dllPath);
    if (g_config.windMaxTrees > 1024) g_config.windMaxTrees = 1024;
    g_config.windGrass          = GetIniBool("Foliage", "WindGrass", false, dllPath);
    g_config.windGrassAmplitude = GetIniFloatClamped("Foliage", "WindGrassAmplitude", 1.0f, 0.0f, 10.0f, dllPath);
    g_config.plantLook          = GetIniUInt("Foliage", "PlantLook", 0, dllPath);
    if (g_config.plantLook > 3) g_config.plantLook = 0;
    _MESSAGE("FO4RemixPlugin: Foliage - WindAnimation=%d WindRadius=%.0f WindMaxTrees=%u WindGrass=%d "
             "WindGrassAmplitude=%.2f",
             g_config.windAnimation ? 1 : 0, g_config.windRadius, g_config.windMaxTrees,
             g_config.windGrass ? 1 : 0, g_config.windGrassAmplitude);
    g_config.stableMeshKeys     = GetIniBool("Replacements", "StableMeshKeys",     true,  dllPath);
    g_config.stableMaterialKeys = GetIniBool("Replacements", "StableMaterialKeys", true,  dllPath);
    g_config.stableLightKeys    = GetIniBool("Replacements", "StableLightKeys",    true,  dllPath);
    g_config.logAssetKeys       = GetIniBool("Replacements", "LogAssetKeys",       false, dllPath);
    g_config.splitPlacedShapes  = GetIniBool("Replacements", "SplitPlacedShapes",  true,  dllPath);
    _MESSAGE("FO4RemixPlugin: Replacements - StableMeshKeys=%d StableMaterialKeys=%d StableLightKeys=%d "
             "LogAssetKeys=%d SplitPlacedShapes=%d", g_config.stableMeshKeys ? 1 : 0, g_config.stableMaterialKeys ? 1 : 0,
             g_config.stableLightKeys ? 1 : 0, g_config.logAssetKeys ? 1 : 0,
             g_config.splitPlacedShapes ? 1 : 0);
    g_config.terrainBlendLayers        = GetIniBool("Terrain", "BlendLayers", true, dllPath);
    g_config.terrainBakeSize           = GetIniUInt("Terrain", "BakeSize", 512, dllPath);
    if (g_config.terrainBakeSize < 128)  g_config.terrainBakeSize = 128;
    if (g_config.terrainBakeSize > 4096) g_config.terrainBakeSize = 4096;
    g_config.terrainBakeSizeNear       = GetIniUInt("Terrain", "BakeSizeNear", 1024, dllPath);
    if (g_config.terrainBakeSizeNear > 4096) g_config.terrainBakeSizeNear = 4096;
    g_config.terrainBakeNearRadius     = GetIniFloatClamped("Terrain", "BakeNearRadius", 4096.0f,
                                                            0.0f, 1.0e6f, dllPath);
    g_config.terrainLayerMode          = GetIniUInt("Terrain", "LayerMode", 1, dllPath);
    if (g_config.terrainLayerMode > 1) g_config.terrainLayerMode = 1;
    g_config.terrainLayerMinAlpha      = GetIniFloatClamped("Terrain", "LayerMinAlpha", 0.02f,
                                                            0.0f, 1.0f, dllPath);
    _MESSAGE("FO4RemixPlugin: Grass - ExpandInstances=%d MaxInstancesPerShape=%u MaxDistance=%.0f "
             "TrimCellSize=%.0f | Terrain - BlendLayers=%d LayerMode=%u LayerMinAlpha=%.3f BakeSize=%u BakeSizeNear=%u "
             "BakeNearRadius=%.0f",
             g_config.grassInstances ? 1 : 0, g_config.grassMaxInstancesPerShape,
             g_config.grassMaxDistance, g_config.grassTrimCellSize,
             g_config.terrainBlendLayers ? 1 : 0,
             g_config.terrainLayerMode, g_config.terrainLayerMinAlpha,
             g_config.terrainBakeSize, g_config.terrainBakeSizeNear,
             g_config.terrainBakeNearRadius);

    _MESSAGE("FO4RemixPlugin: Config loaded - LogShapeInfo=%d LogRejections=%d "
             "LogTextures=%d LogLights=%d",
             g_config.logShapeInfo, g_config.logRejections,
             g_config.logTextures, g_config.logLights);
    _MESSAGE("FO4RemixPlugin: Lights - Enabled=%d Intensity=%.2f RadiusMul=%.2f ColorStrength=%.2f",
             g_config.lightsEnabled, g_config.lightIntensity,
             g_config.lightRadius, g_config.lightColorStrength);
    _MESSAGE("FO4RemixPlugin: [Skinning] Enabled=%d", g_config.skinningEnabled ? 1 : 0);
    _MESSAGE("FO4RemixPlugin: [Faces] LiveFaces=%d, each every %u ticks, up to %u per tick",
             g_config.liveFaces ? 1 : 0, g_config.faceEveryTicks, g_config.facesPerTick);
    _MESSAGE("FO4RemixPlugin: ViewModel - Enabled=%d BoneConventionFix=%d",
             g_config.viewModelEnabled, g_config.viewModelBoneConventionFix);
    _MESSAGE("FO4RemixPlugin: Emissive - GlowMaps=%d EmissiveColor=%d Intensity=%.2f LogEmissive=%d",
             g_config.emissiveGlowMapsEnabled, g_config.emissiveColorEnabled,
             g_config.emissiveIntensity, g_config.logEmissive);
}
