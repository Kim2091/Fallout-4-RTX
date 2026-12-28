#include "game_side_patches.h"

#include "config.h"
#include "game_addresses.h"
#include "game_setting_overrides.h"
#include "hook_chain_game.h"
#include "idle_camera_hold.h"
#include "mesh_lod_distance.h"
#include "layout/bs_shadow_directional_light.h"
#include "raster_suppress.h"
#include "f4se/PluginAPI.h"  // _MESSAGE

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <intrin.h>  // _ReturnAddress

#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <unordered_set>
#include <vector>

// Targets (Fallout4.exe 1.11.191 addresses; the research notes
// and kb.h "Per-frame render passes").
//
// Sun shadows. The per-frame driver (0x140C38910) passes "the sun casts
// shadows this frame" to a one-instruction setter (SetShadowsEnabledThisFrame,
// 0x1421F2B90) that stores it in a byte (0x142F8CAB4). Every reader of that
// byte gates shadow work on it: the deferred shadow pass (0x1421ED4C0) runs
// the sun's Setup (vslot +0x70), its cascade caster cull (0x1422488F0), the
// cascade renders, the focus-shadow renders and the god-ray volume only when
// it is set; the job-path cull (0x1421EB4F0 / 0x1421EB530 / 0x1421EB5A0) and
// the visibility query's shadow pass (0x1421AA470) read it too. When it is 0
// the pass calls the sun's vslot +0x78 instead, which only sets each
// cascade's fade (+0xC8) to 0.01. That is the path every interior without
// sun shadows takes each frame. The setter detour passes 0 while scene
// suppression is live and [GameSide] SkipSunShadows is on, so the engine
// takes that path; when suppression ends the next frame's Setup rebuilds
// the cascades before anything reads them, as on leaving an interior.
//
// Shadow-light Setup (vslot +0x70, bool(light, camera)) has two callers that
// honor a false return, which is the engine's own "this light casts nothing
// this frame" path: the next light, with no active-light registration
// (0x1421B3110), caster accumulation (vslot +0x48) or map render
// (vslot +0x50). They are ShadowSceneNode's lights loop (0x1421BC3C0) and
// the shadow-light loop inside the deferred shadow pass (0x1421ED4C0, the
// call at +0x2B17, `test al, al; je next`), which is where local lights are
// set up in practice. A false return from either skips that light's
// fitting, cull, accumulation and draws together. (Skipping only the map
// render at 0x142247A00 is NOT safe: it is also where the light's
// per-frame reference array at +0x1B8 is released.)
//
// The deferred shadow pass also calls the sun's Setup (+0xD2B) WITHOUT
// checking the result and then runs the cascade cull 0x1422488F0, which
// reads each cascade's camera (ShadowMapData+0x40). Those cameras are null
// until the real Setup has run once, so a false return there crashed the
// first world frame after a load (Fallout4.exe+0x16CF5B7, dump 2026-09-23),
// and once the cameras exist it only freezes them: the cull and the
// cascade renders still run. The sun's Setup is therefore skipped from the
// deferred pass only when its ready check passes, and the sun's saving comes
// from the setter detour above, which keeps that call from being made.
//
// God rays. Godrays_ApplyLighting (0x142212AB0) is the NV god-ray
// composite into the scene HDR target; one caller (SceneRender
// 0x1421F26AB), returns void, sets and restores its own state. The HDR
// target is discarded under SuppressGameRaster.

namespace GameSidePatches {
namespace {

using Fn4 = uint64_t (__fastcall*)(uint64_t, uint64_t, uint64_t, uint64_t);

enum Id : int {
    kSunShadowSetup = 0,
    kParabolicShadowSetup,
    kFrustumShadowSetup,
    kGodraysApply,
    kRainRoofMap,
    kDeferredDecals,
    kSao,
    kHbao,
    kCount
};

struct Target {
    const char* name;
    const char* feature;      // what stays off when the hook cannot be installed
    GameAddr::Id id;           // prologue checked at startup (game_addresses.h)
    uint64_t    skipReturn;   // value returned when skipped (bool false / void)
    GameAddr::Id caller;      // always skip when called from this function (kAnyCaller = any)
    GameAddr::Id caller2;     // ... or from this one (kNoCaller = none)
    bool (*readyForSkip)(uint64_t self);  // else skip only if this passes (null = never)
    bool PluginConfig::* key;
    void*       detour;
    Fn4         original;
    bool        hooked;
    std::atomic<uint64_t> skipped;
    std::atomic<uint64_t> passed;
};

template <int N> uint64_t __fastcall Detour(uint64_t, uint64_t, uint64_t, uint64_t);

// The two callers that honor a false Setup return: ShadowSceneNode's lights
// loop, and the deferred shadow pass (its shadow-light loop; its sun call
// ignores the result, so the sun target does not list it).
constexpr GameAddr::Id kLightsLoop   = GameAddr::ShadowSceneNode_LightsLoop;
constexpr GameAddr::Id kDeferredPass = GameAddr::Renderer_DeferredShadowsPass;
constexpr GameAddr::Id kAnyCaller    = GameAddr::kCount;
constexpr GameAddr::Id kNoCaller     = static_cast<GameAddr::Id>(GameAddr::kCount + 1);

// BSShadowDirectionalLight: +0x190 shadow-map count, +0x198 ShadowMapData
// array (0xF0 bytes each), entry +0x40 cascade camera (from the crash dump).
// 0x1422488F0 reads every cascade camera after Setup, so a skip is safe
// only once they all exist, i.e. the real Setup has run for this light.
bool SunCascadesReady(uint64_t self) {
    __try {
        using namespace Layout::BSShadowDirectionalLight;
        const uint8_t* light = reinterpret_cast<const uint8_t*>(self);
        const uint32_t count = *reinterpret_cast<const uint32_t*>(light + kMapCount);
        const uint8_t* maps  = *reinterpret_cast<uint8_t* const*>(light + kMaps);
        if (count == 0 || count > 8 || !maps) return false;
        for (uint32_t i = 0; i < count; ++i)
            if (!*reinterpret_cast<void* const*>(maps + i * kMapStride + kCascadeCamera)) return false;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

Target g_targets[kCount] = {
    { "BSShadowDirectionalLight::Setup (vslot +0x70)", "[GameSide] SkipSunShadows", GameAddr::BSShadowDirectionalLight_Setup,
      0, kLightsLoop, kNoCaller, &SunCascadesReady, &PluginConfig::gameSideSkipSunShadows, (void*)&Detour<kSunShadowSetup>, nullptr, false, {0}, {0} },
    { "BSShadowParabolicLight::Setup (vslot +0x70)", "[GameSide] SkipLocalShadows (point lights)", GameAddr::BSShadowParabolicLight_Setup,
      0, kLightsLoop, kDeferredPass, nullptr, &PluginConfig::gameSideSkipLocalShadows, (void*)&Detour<kParabolicShadowSetup>, nullptr, false, {0}, {0} },
    { "BSShadowFrustumLight::Setup (vslot +0x70)", "[GameSide] SkipLocalShadows (spot lights)", GameAddr::BSShadowFrustumLight_Setup,
      0, kLightsLoop, kDeferredPass, nullptr, &PluginConfig::gameSideSkipLocalShadows, (void*)&Detour<kFrustumShadowSetup>, nullptr, false, {0}, {0} },
    { "Godrays_ApplyLighting", "[GameSide] SkipGodraysApply", GameAddr::Godrays_ApplyLighting,
      0, kAnyCaller, kNoCaller, nullptr, &PluginConfig::gameSideSkipGodraysApply, (void*)&Detour<kGodraysApply>, nullptr, false, {0}, {0} },
    { "Precipitation::RenderOcclusionMap", "[GameSide] SkipRainRoofMap (depth picture)", GameAddr::Precipitation_RenderOcclusionMap,
      0, kAnyCaller, kNoCaller, nullptr, &PluginConfig::gameSideSkipRainRoofMap, (void*)&Detour<kRainRoofMap>, nullptr, false, {0}, {0} },
    // All three take nothing and return nothing. The decal pass only reads the list of visible decals; the list it
    // builds from that is its own.
    { "Renderer::DeferredDecals", "[GameSide] SkipDecalPass", GameAddr::Renderer_DeferredDecals,
      0, kAnyCaller, kNoCaller, nullptr, &PluginConfig::gameSideSkipDecalPass, (void*)&Detour<kDeferredDecals>, nullptr, false, {0}, {0} },
    { "ImagespaceSAO", "[GameSide] SkipAmbientOcclusion (the game's own)", GameAddr::Imagespace_SAO,
      0, kAnyCaller, kNoCaller, nullptr, &PluginConfig::gameSideSkipAmbientOcclusion, (void*)&Detour<kSao>, nullptr, false, {0}, {0} },
    { "NvidiaHBAO", "[GameSide] SkipAmbientOcclusion (NVIDIA's)", GameAddr::Imagespace_HBAO,
      0, kAnyCaller, kNoCaller, nullptr, &PluginConfig::gameSideSkipAmbientOcclusion, (void*)&Detour<kHbao>, nullptr, false, {0}, {0} },
};

uintptr_t g_base = 0;

// RVA of the function containing `ret`, resolved through .pdata and any
// chained unwind info (MSVC splits large functions into fragments whose
// entries chain back to the primary one). 0 when it cannot be resolved.
uint32_t OwningFunctionRva(uintptr_t ret) {
    DWORD64 imageBase = 0;
    PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(ret, &imageBase, nullptr);
    if (!rf || imageBase != g_base) return 0;
    for (int guard = 0; guard < 8; ++guard) {
        const uint8_t* ui = reinterpret_cast<const uint8_t*>(imageBase + rf->UnwindData);
        if (!((ui[0] >> 3) & UNW_FLAG_CHAININFO)) break;
        const uint32_t codes = (ui[2] + 1u) & ~1u;  // unwind codes, padded to even
        rf = reinterpret_cast<PRUNTIME_FUNCTION>(const_cast<uint8_t*>(ui) + 4 + codes * 2);
    }
    return rf->BeginAddress;
}

// Every target takes at most four integer/pointer arguments (verified at
// the call sites), so forwarding rcx/rdx/r8/r9 passes them through intact.
// True when the function that holds `ret` is one of t's callers.
bool FromListedCaller(const Target& t, uintptr_t ret) {
    if (t.caller == kAnyCaller) return true;
    const uint32_t fn = OwningFunctionRva(ret);
    if (fn == 0) return false;
    return fn == GameAddr::Rva(t.caller) ||
           (t.caller2 != kNoCaller && fn == GameAddr::Rva(t.caller2));
}

template <int N>
uint64_t __fastcall Detour(uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
    Target& t = g_targets[N];
    if (g_config.*(t.key) && RasterSuppress::SceneSuppressionActive() &&
        (FromListedCaller(t, reinterpret_cast<uintptr_t>(_ReturnAddress())) ||
         (t.readyForSkip && t.readyForSkip(a)))) {
        t.skipped.fetch_add(1, std::memory_order_relaxed);
        return t.skipReturn;
    }
    t.passed.fetch_add(1, std::memory_order_relaxed);
    return t.original(a, b, c, d);
}

// ---------------------------------------------------------------------------
// "Shadows enabled this frame" setter ([GameSide] SkipSunShadows; see the
// block comment at the top). The setter takes the flag in cl and stores it;
// the detour passes 0 instead of a set flag while suppression is live.
// ---------------------------------------------------------------------------
using SetFlagFn = void (__fastcall*)(uint64_t);

SetFlagFn             g_setFlagOriginal = nullptr;
bool                  g_setFlagHooked   = false;
std::atomic<uint64_t> g_flagForced{0};
std::atomic<uint64_t> g_flagPassed{0};

void __fastcall SetShadowsEnabledDetour(uint64_t flag) {
    if ((flag & 0xFF) && g_config.gameSideSkipSunShadows && RasterSuppress::SceneSuppressionActive()) {
        g_flagForced.fetch_add(1, std::memory_order_relaxed);
        flag &= ~uint64_t(0xFF);
    } else {
        g_flagPassed.fetch_add(1, std::memory_order_relaxed);
    }
    g_setFlagOriginal(flag);
}

void InstallShadowFlagHook() {
    const GameAddr::Id id = GameAddr::SetShadowsEnabledThisFrame;
    if (!GameAddr::Addr(id)) {
        _MESSAGE("FO4RemixPlugin: [GameSide] SKIP SetShadowsEnabledThisFrame (RVA 0x%08X): failed the "
                 "address check; SkipSunShadows skips only the sun's Setup", GameAddr::Rva(id));
        return;
    }
    void* original = nullptr;
    if (!HookChain::HookEntry(id, reinterpret_cast<void*>(&SetShadowsEnabledDetour), &original,
                              { "GameSide", "SetShadowsEnabledThisFrame",
                                "[GameSide] SkipSunShadows (shadows-enabled flag)" })) {
        _MESSAGE("FO4RemixPlugin: [GameSide] hook FAILED for SetShadowsEnabledThisFrame (RVA 0x%08X); "
                 "SkipSunShadows skips only the sun's Setup", GameAddr::Rva(id));
        return;
    }
    g_setFlagOriginal = reinterpret_cast<SetFlagFn>(original);
    g_setFlagHooked = true;
    _MESSAGE("FO4RemixPlugin: [GameSide] hooked SetShadowsEnabledThisFrame (RVA 0x%08X)", GameAddr::Rva(id));
}

// ---------------------------------------------------------------------------
// "Rain query wanted this frame" setter ([GameSide] SkipRainRoofMap). The same
// kind of function, called once per frame before the visibility query
// (DrawWorld_PreRender). With 0 the query leaves out its second pass along the
// rain's direction, which the game thread waits for. The map's render itself is
// the target kRainRoofMap above. The next frame without the skip makes both anew.
// ---------------------------------------------------------------------------
SetFlagFn             g_setRainOriginal = nullptr;
std::atomic<uint64_t> g_rainForced{0};

void __fastcall SetRainQueryDetour(uint64_t flag) {
    if ((flag & 0xFF) && g_config.gameSideSkipRainRoofMap && RasterSuppress::SceneSuppressionActive()) {
        g_rainForced.fetch_add(1, std::memory_order_relaxed);
        flag &= ~uint64_t(0xFF);
    }
    g_setRainOriginal(flag);
}

void InstallRainQueryHook() {
    const GameAddr::Id id = GameAddr::SetRainQueryThisFrame;
    if (!GameAddr::Addr(id)) {
        _MESSAGE("FO4RemixPlugin: [GameSide] SKIP SetRainQueryThisFrame (RVA 0x%08X): failed the address check", GameAddr::Rva(id));
        return;
    }
    void* original = nullptr;
    if (!HookChain::HookEntry(id, reinterpret_cast<void*>(&SetRainQueryDetour), &original,
                              { "GameSide", "SetRainQueryThisFrame", "[GameSide] SkipRainRoofMap (visibility query)" })) {
        _MESSAGE("FO4RemixPlugin: [GameSide] hook FAILED for SetRainQueryThisFrame (RVA 0x%08X)", GameAddr::Rva(id));
        return;
    }
    g_setRainOriginal = reinterpret_cast<SetFlagFn>(original);
    _MESSAGE("FO4RemixPlugin: [GameSide] hooked SetRainQueryThisFrame (RVA 0x%08X)", GameAddr::Rva(id));
}

// ---------------------------------------------------------------------------
// [GameSide] FastVisibleLookup. The visibility query names objects by a number
// whose top byte (the plugin) is not reliable, so for every visible object of a
// plugin the game tries each top byte from 1 to the highest one ever registered.
// One object of any light plugin makes that 254 table lookups per object. Only
// PreCulledObjects_Register fills the table: a top byte it never saw cannot be
// found, and Get3DForID answers null for it here without asking.
// ---------------------------------------------------------------------------
using Get3DFn = void* (__fastcall*)(uint32_t);

Fn4                   g_registerOriginal = nullptr;
Get3DFn               g_get3DOriginal = nullptr;
std::atomic<bool>     g_numberUsed[256] = {};
std::atomic<uint32_t> g_numbersUsed{0};
std::atomic<uint64_t> g_lookupsAnswered{0};  // written by the game thread, a lost count does not matter
std::atomic<uint64_t> g_lookupsAsked{0};
uint32_t              g_numbersLogged = 0;

uint64_t __fastcall RegisterDetour(uint64_t id, uint64_t object, uint64_t c, uint64_t d) {
    std::atomic<bool>& used = g_numberUsed[(id >> 24) & 0xFF];
    if (!used.load(std::memory_order_relaxed) && !used.exchange(true)) g_numbersUsed.fetch_add(1, std::memory_order_relaxed);
    return g_registerOriginal(id, object, c, d);
}

void* __fastcall Get3DForIDDetour(uint32_t id) {
    if (!g_numberUsed[id >> 24].load(std::memory_order_acquire) && g_config.gameSideFastVisibleLookup) {
        g_lookupsAnswered.store(g_lookupsAnswered.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
        return nullptr;
    }
    g_lookupsAsked.store(g_lookupsAsked.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    return g_get3DOriginal(id);
}

void InstallVisibleLookupHooks() {
    const uintptr_t highest = GameAddr::Addr(GameAddr::PreCulledObjects_MaxPluginNumber);
    if (!highest || !GameAddr::Addr(GameAddr::PreCulledObjects_Register) ||
        !GameAddr::Addr(GameAddr::PreCulledObjects_Get3DForID)) {
        _MESSAGE("FO4RemixPlugin: [GameSide] SKIP FastVisibleLookup: failed the address check");
        return;
    }
    // The register hook goes in first, and only while the table is still empty.
    void* original = nullptr;
    if (*reinterpret_cast<const volatile uint8_t*>(highest) != 0 ||
        !HookChain::HookEntry(GameAddr::PreCulledObjects_Register, reinterpret_cast<void*>(&RegisterDetour), &original,
                              { "GameSide", "PreCulledObjects_Register", "[GameSide] FastVisibleLookup (numbers in use)" })) {
        _MESSAGE("FO4RemixPlugin: [GameSide] FastVisibleLookup is off: objects are registered already, or the hook failed");
        return;
    }
    g_registerOriginal = reinterpret_cast<Fn4>(original);
    original = nullptr;
    if (!HookChain::HookEntry(GameAddr::PreCulledObjects_Get3DForID, reinterpret_cast<void*>(&Get3DForIDDetour), &original,
                              { "GameSide", "PreCulledObjects_Get3DForID", "[GameSide] FastVisibleLookup (lookup)" })) {
        _MESSAGE("FO4RemixPlugin: [GameSide] FastVisibleLookup is off: the lookup hook failed");
        return;
    }
    g_get3DOriginal = reinterpret_cast<Get3DFn>(original);
    _MESSAGE("FO4RemixPlugin: [GameSide] FastVisibleLookup=%d: hooked PreCulledObjects_Register and _Get3DForID",
             g_config.gameSideFastVisibleLookup ? 1 : 0);
}

void LogVisibleLookup() {
    const uint32_t used = g_numbersUsed.load(std::memory_order_relaxed);
    const uint64_t answered = g_lookupsAnswered.exchange(0, std::memory_order_relaxed);
    const uint64_t asked = g_lookupsAsked.exchange(0, std::memory_order_relaxed);
    if (used == g_numbersLogged || !g_get3DOriginal) return;
    g_numbersLogged = used;
    _MESSAGE("FO4RemixPlugin: [GameSide] FastVisibleLookup: %u plugin numbers in use, highest %u; last 300 frames: %llu "
             "lookups answered at once, %llu asked", used,
             (unsigned)*reinterpret_cast<const volatile uint8_t*>(GameAddr::Addr(GameAddr::PreCulledObjects_MaxPluginNumber)),
             (unsigned long long)answered, (unsigned long long)asked);
}

uint32_t g_presents = 0;

// ---------------------------------------------------------------------------
// Texture-array slice upload guard ([GameSide] GuardTextureArrayUploads).
//
// TextureArray_UploadSlice(BSRenderData* rd, const uint8_t* data, uint32_t
// dataSize, uint32_t slice) runs on the texture-loader thread. It reads the
// ID3D11Texture2D at rd+0x08, calls GetDesc and issues one UpdateSubresource
// per mip, with the row pitch taken from the array's format, not the
// slice's. It returns true; the caller ignores the result. The guard covers
// two failures of it:
//   - The render data was released on the main thread while the slice load
//     was queued (face-gen composite restart): rd+0x08 is null. The guard
//     pins rd's reference count (rd+0x34, increment only while non-zero)
//     for the duration of the upload and drops the pin through
//     RenderData_Release, so the texture cannot be freed mid-upload.
//   - The slice's file has another format than the array, so the engine
//     reads past the end of the data. A BC1 slice in a BC2/BC3 array is
//     expanded to the array's 16-byte blocks; any other short slice is
//     skipped and the array keeps its old contents.
// ---------------------------------------------------------------------------

using UploadSliceFn = bool (__fastcall*)(uint8_t* rd, const uint8_t* data, uint32_t size, uint32_t slice);
using ReleaseFn     = void (__fastcall*)(uintptr_t owner, uint8_t* rd);

constexpr uint32_t kRdResource = 0x08;  // ID3D11Texture2D*
constexpr uint32_t kRdRefCount = 0x34;  // reference count (lock xadd in RenderData_Release)

UploadSliceFn g_uploadOriginal = nullptr;
ReleaseFn     g_release        = nullptr;
uintptr_t     g_releaseOwner   = 0;     // RenderTargetManager, the owner every release call passes

std::atomic<uint64_t> g_guardUploads{0};
std::atomic<uint64_t> g_guardExpanded{0};
std::atomic<uint64_t> g_guardSkippedShort{0};
std::atomic<uint64_t> g_guardSkippedReleased{0};
uint64_t g_guardLogged[4] = {};  // totals at the last periodic line

std::mutex                   g_guardLogMutex;
std::unordered_set<uint64_t> g_guardLoggedKeys;
constexpr size_t             kMaxLoggedKeys = 4096;

// True the first time `key` is seen (bounded; later keys are not logged).
bool FirstTime(uint64_t key) {
    std::lock_guard<std::mutex> lock(g_guardLogMutex);
    if (g_guardLoggedKeys.size() >= kMaxLoggedKeys) return false;
    return g_guardLoggedKeys.insert(key).second;
}

// Increments rd's reference count unless it is already zero.
// 1 = pinned, 0 = released, -1 = unreadable.
int TryPin(uint8_t* rd) {
    __try {
        volatile LONG* rc = reinterpret_cast<volatile LONG*>(rd + kRdRefCount);
        LONG v = *rc;
        while (v > 0) {
            const LONG prev = InterlockedCompareExchange(rc, v + 1, v);
            if (prev == v) return 1;
            v = prev;
        }
        return 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

// Reads the array's description. 1 = ok, 0 = no texture, -1 = unreadable.
int ReadDesc(uint8_t* rd, D3D11_TEXTURE2D_DESC* desc) {
    __try {
        ID3D11Texture2D* tex = *reinterpret_cast<ID3D11Texture2D* const*>(rd + kRdResource);
        if (!tex) return 0;
        tex->GetDesc(desc);
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

// FNV-1a over the first bytes of the slice data, as a per-texture log key.
uint64_t DataKey(const uint8_t* data, uint32_t size) {
    uint64_t h = 1469598103934665603ull ^ size;
    __try {
        const uint32_t n = size < 256 ? size : 256;
        for (uint32_t i = 0; i < n; ++i) h = (h ^ data[i]) * 1099511628211ull;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return h;
}

uint32_t BitsPerPixel(uint32_t f) {
    switch (f) {
    case 1: case 2: case 3: case 4: return 128;
    case 5: case 6: case 7: case 8: return 96;
    case 9: case 10: case 11: case 12: case 13: case 14: case 15: case 16: case 17: case 18:
    case 19: case 20: case 21: case 22: return 64;
    case 23: case 24: case 25: case 26: case 27: case 28: case 29: case 30: case 31: case 32:
    case 33: case 34: case 35: case 36: case 37: case 38: case 39: case 40: case 41: case 42:
    case 43: case 44: case 45: case 46: case 47: case 67: case 87: case 88: case 89: case 90:
    case 91: case 92: case 93: return 32;
    case 48: case 49: case 50: case 51: case 52: case 53: case 54: case 55: case 56: case 57:
    case 58: case 59: case 85: case 86: case 115: return 16;
    case 60: case 61: case 62: case 63: case 64: case 65: return 8;
    case 66: return 1;
    default: return 0;
    }
}

// Block size in bytes for a BC format, 0 otherwise.
uint32_t BlockBytes(uint32_t f) {
    if ((f >= 70 && f <= 72) || (f >= 79 && f <= 81)) return 8;    // BC1, BC4
    if ((f >= 73 && f <= 78) || (f >= 82 && f <= 84) || (f >= 94 && f <= 99)) return 16;
    return 0;
}

// Bytes the engine passes to UpdateSubresource for one mip (row pitch times
// rows, computed the way TextureArray_UploadSlice computes them). 0 = a
// format the guard does not know.
uint32_t MipBytes(uint32_t fmt, uint32_t w, uint32_t h) {
    if (w == 0) w = 1;
    if (h == 0) h = 1;
    if (fmt == 68 || fmt == 69) return ((w + 1) / 2) * 4 * h;  // R8G8_B8G8 / G8R8_G8B8
    if (const uint32_t bb = BlockBytes(fmt)) {
        return ((w + 3) / 4) * bb * ((h + 3) / 4);
    }
    const uint32_t bpp = BitsPerPixel(fmt);
    return bpp ? ((bpp * w + 7) / 8) * h : 0;
}

// Replays the engine's read pointer over every face and mip and returns
// whether every read stays inside [data, data + size). The engine rewinds
// to the start of the data whenever the running offset reaches its end.
bool UploadFits(const D3D11_TEXTURE2D_DESC& d, uint32_t size) {
    const uint32_t faces = (d.MiscFlags & D3D11_RESOURCE_MISC_TEXTURECUBE) ? 6 : 1;
    uint64_t ptr = 0, off = 0;
    for (uint32_t face = 0; face < faces; ++face) {
        uint32_t w = d.Width, h = d.Height;
        for (uint32_t mip = 0; mip < d.MipLevels; ++mip, w >>= 1, h >>= 1) {
            const uint32_t bytes = MipBytes(d.Format, w, h);
            if (bytes == 0) return true;  // unknown format: leave it to the engine
            if (ptr + bytes > size) return false;
            const uint64_t sum = off + bytes;
            if (sum >= size) { ptr = 0; off = 0; } else { off = sum; }
            ptr += bytes;
        }
    }
    return true;
}

// Size of a BC1 chain of `mips` levels starting at w x h.
uint64_t Bc1ChainBytes(uint32_t w, uint32_t h, uint32_t mips) {
    uint64_t total = 0;
    for (uint32_t m = 0; m < mips; ++m, w >>= 1, h >>= 1) total += MipBytes(71, w, h);
    return total;
}

// Expands one BC1 block to a BC2 (explicit alpha) or BC3 (interpolated
// alpha) block. Opaque blocks get alpha 255; in a three-colour block the
// transparent index 3 gets alpha 0. The colour block is copied as is, so a
// three-colour block's index 2 decodes as the 2:1 blend instead of the
// midpoint.
void ExpandBc1Block(const uint8_t* src, uint8_t* dst, bool bc2) {
    const uint16_t c0 = (uint16_t)(src[0] | (src[1] << 8));
    const uint16_t c1 = (uint16_t)(src[2] | (src[3] << 8));
    const uint32_t idx = (uint32_t)src[4] | ((uint32_t)src[5] << 8) |
                         ((uint32_t)src[6] << 16) | ((uint32_t)src[7] << 24);
    uint32_t transparent = 0;  // bit per pixel
    if (c0 <= c1)
        for (int p = 0; p < 16; ++p)
            if (((idx >> (p * 2)) & 3) == 3) transparent |= 1u << p;
    if (bc2) {
        uint64_t a = ~0ull;
        for (int p = 0; p < 16; ++p)
            if (transparent & (1u << p)) a &= ~(0xFull << (p * 4));
        std::memcpy(dst, &a, 8);
    } else {
        // a0 = 255, a1 = 0; 3-bit index 0 selects a0 and 1 selects a1.
        uint64_t bits = 0;
        for (int p = 0; p < 16; ++p)
            if (transparent & (1u << p)) bits |= 1ull << (p * 3);
        dst[0] = 0xFF;
        dst[1] = transparent ? 0x00 : 0xFF;
        for (int i = 0; i < 6; ++i) dst[2 + i] = (uint8_t)(bits >> (i * 8));
    }
    std::memcpy(dst + 8, src, 8);
}

// Builds the array's mips from a BC1 chain into `out`. False if the data
// cannot be read.
bool ExpandBc1Chain(const uint8_t* data, const D3D11_TEXTURE2D_DESC& d, bool bc2,
                    std::vector<uint8_t>& out) {
    __try {
        uint8_t* dst = out.data();
        const uint8_t* src = data;
        uint32_t w = d.Width, h = d.Height;
        for (uint32_t m = 0; m < d.MipLevels; ++m, w >>= 1, h >>= 1) {
            const uint32_t blocks = MipBytes(71, w, h) / 8;
            for (uint32_t b = 0; b < blocks; ++b, src += 8, dst += 16) ExpandBc1Block(src, dst, bc2);
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

const char* kGuardTag = "FO4RemixPlugin: [TexGuard]";

// Uploads the slice, expands it or skips it (see the block comment above).
// Called with rd pinned or the pin unavailable.
void GuardedUpload(uint8_t* rd, const uint8_t* data, uint32_t size, uint32_t slice) {
    D3D11_TEXTURE2D_DESC d = {};
    const int desc = ReadDesc(rd, &d);
    if (desc != 1) {
        const uint64_t n = g_guardSkippedReleased.fetch_add(1, std::memory_order_relaxed) + 1;
        if (FirstTime(0x5E1EA5ED00000000ull | (uint32_t)desc))
            _MESSAGE("%s skipped a slice upload into a %s texture array (slice %u); %llu so far",
                     kGuardTag, desc == 0 ? "released" : "unreadable", slice, (unsigned long long)n);
        return;
    }
    const bool cube = (d.MiscFlags & D3D11_RESOURCE_MISC_TEXTURECUBE) != 0;
    if (!data || (!cube && slice >= d.ArraySize)) {
        const uint64_t n = g_guardSkippedShort.fetch_add(1, std::memory_order_relaxed) + 1;
        if (FirstTime(0x51CE000000000000ull ^ ((uint64_t)d.Format << 32) ^ slice))
            _MESSAGE("%s skipped slice %u of a %ux%u fmt %u array of %u: %s; %llu skipped so far",
                     kGuardTag, slice, d.Width, d.Height, (unsigned)d.Format, d.ArraySize,
                     data ? "slice out of range" : "no data", (unsigned long long)n);
        return;
    }
    if (UploadFits(d, size)) {
        g_uploadOriginal(rd, data, size, slice);
        return;
    }

    const bool to16 = d.Format >= 73 && d.Format <= 78;  // BC2, BC3
    uint32_t bc1Mips = 0;
    if (to16 && !cube)
        for (uint32_t k = d.MipLevels; k <= 16 && !bc1Mips; ++k)
            if (Bc1ChainBytes(d.Width, d.Height, k) == size) bc1Mips = k;

    const uint64_t key = DataKey(data, size);
    if (bc1Mips) {
        static thread_local std::vector<uint8_t> s_buf;
        const uint64_t need = Bc1ChainBytes(d.Width, d.Height, d.MipLevels) * 2;
        if (s_buf.size() < need) s_buf.resize((size_t)need);
        const bool bc2 = d.Format <= 75;
        if (ExpandBc1Chain(data, d, bc2, s_buf)) {
            const uint64_t n = g_guardExpanded.fetch_add(1, std::memory_order_relaxed) + 1;
            if (FirstTime(key))
                _MESSAGE("%s expanded a BC1 slice (%u bytes, %u mips) to %s for slice %u of a %ux%u "
                         "%u-mip array (key %016llX); %llu expanded so far",
                         kGuardTag, size, bc1Mips, bc2 ? "BC2" : "BC3", slice, d.Width, d.Height,
                         d.MipLevels, (unsigned long long)key, (unsigned long long)n);
            g_uploadOriginal(rd, s_buf.data(), (uint32_t)need, slice);
            return;
        }
    }
    const uint64_t n = g_guardSkippedShort.fetch_add(1, std::memory_order_relaxed) + 1;
    if (FirstTime(key))
        _MESSAGE("%s skipped a %u-byte slice too short for slice %u of a %ux%u fmt %u %u-mip "
                 "array (key %016llX); %llu skipped so far",
                 kGuardTag, size, slice, d.Width, d.Height, (unsigned)d.Format, d.MipLevels,
                 (unsigned long long)key, (unsigned long long)n);
}

bool __fastcall UploadSliceDetour(uint8_t* rd, const uint8_t* data, uint32_t size, uint32_t slice) {
    if (!g_config.gameSideGuardTextureArrayUploads) return g_uploadOriginal(rd, data, size, slice);
    g_guardUploads.fetch_add(1, std::memory_order_relaxed);
    if (!rd) {
        g_guardSkippedReleased.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    if (!g_release || !g_releaseOwner) {
        GuardedUpload(rd, data, size, slice);
        return true;
    }
    const int pin = TryPin(rd);
    if (pin != 1) {
        const uint64_t n = g_guardSkippedReleased.fetch_add(1, std::memory_order_relaxed) + 1;
        if (FirstTime(0x5E1EA5ED10000000ull | (uint32_t)(pin + 1)))
            _MESSAGE("%s skipped a slice upload into a %s texture array (slice %u); %llu so far",
                     kGuardTag, pin == 0 ? "released" : "unreadable", slice, (unsigned long long)n);
        return true;
    }
    GuardedUpload(rd, data, size, slice);
    g_release(g_releaseOwner, rd);
    return true;
}

void InstallUploadGuard() {
    uint8_t* addr = reinterpret_cast<uint8_t*>(GameAddr::Addr(GameAddr::TextureArray_UploadSlice));
    if (!addr) {
        _MESSAGE("%s SKIP TextureArray_UploadSlice (RVA 0x%08X): failed the address check",
                 kGuardTag, GameAddr::Rva(GameAddr::TextureArray_UploadSlice));
        return;
    }
    g_release      = reinterpret_cast<ReleaseFn>(GameAddr::Addr(GameAddr::RenderData_Release));
    g_releaseOwner = GameAddr::Addr(GameAddr::RenderTargetManager);
    void* original = nullptr;
    if (!HookChain::HookEntry(GameAddr::TextureArray_UploadSlice, reinterpret_cast<void*>(&UploadSliceDetour),
                              &original, { "GameSide", "TextureArray_UploadSlice",
                                           "[GameSide] GuardTextureArrayUploads" })) {
        _MESSAGE("%s hook FAILED for TextureArray_UploadSlice (RVA 0x%08X)",
                 kGuardTag, GameAddr::Rva(GameAddr::TextureArray_UploadSlice));
        return;
    }
    g_uploadOriginal = reinterpret_cast<UploadSliceFn>(original);
    _MESSAGE("%s hooked TextureArray_UploadSlice (RVA 0x%08X), reference pin %s; "
             "GuardTextureArrayUploads=%d",
             kGuardTag, GameAddr::Rva(GameAddr::TextureArray_UploadSlice),
             g_release && g_releaseOwner ? "on" : "off (release or owner unavailable)",
             g_config.gameSideGuardTextureArrayUploads ? 1 : 0);
}

}  // namespace

void Install() {
    static bool s_done = false;
    if (s_done) return;
    s_done = true;

    HMODULE hMod = GetModuleHandleA("Fallout4.exe");
    if (!hMod) {
        _MESSAGE("FO4RemixPlugin: [GameSide] Fallout4.exe module not found; no patches");
        return;
    }
    const uintptr_t base = reinterpret_cast<uintptr_t>(hMod);
    g_base = base;
    // Confirm the caller filter resolves; if .pdata disagrees, the skips
    // would silently never fire, so say so.
    for (const GameAddr::Id caller : { kLightsLoop, kDeferredPass }) {
        const uint32_t rva = GameAddr::Rva(caller);
        if (OwningFunctionRva(base + rva + 0x10) != rva)
            _MESSAGE("FO4RemixPlugin: [GameSide] WARNING: shadow Setup caller %s (0x%08X) not found "
                     "in .pdata; shadow skips from it will pass through",
                     GameAddr::Info(caller).name, rva);
    }
    for (Target& t : g_targets) {
        uint8_t* addr = reinterpret_cast<uint8_t*>(GameAddr::Addr(t.id));
        if (!addr) {
            _MESSAGE("FO4RemixPlugin: [GameSide] SKIP %s (RVA 0x%08X): failed the address check",
                     t.name, GameAddr::Rva(t.id));
            continue;
        }
        void* original = nullptr;
        if (!HookChain::HookEntry(t.id, t.detour, &original, { "GameSide", t.name, t.feature })) {
            _MESSAGE("FO4RemixPlugin: [GameSide] hook FAILED for %s (RVA 0x%08X)",
                     t.name, GameAddr::Rva(t.id));
            continue;
        }
        t.original = reinterpret_cast<Fn4>(original);
        t.hooked = true;
        _MESSAGE("FO4RemixPlugin: [GameSide] hooked %s (RVA 0x%08X)", t.name, GameAddr::Rva(t.id));
    }
    InstallShadowFlagHook();
    InstallRainQueryHook();
    InstallVisibleLookupHooks();
    _MESSAGE("FO4RemixPlugin: [GameSide] SkipSunShadows=%d SkipLocalShadows=%d "
             "SkipGodraysApply=%d SkipRainRoofMap=%d SkipDecalPass=%d SkipAmbientOcclusion=%d (skips apply only while scene suppression is live)",
             g_config.gameSideSkipSunShadows, g_config.gameSideSkipLocalShadows,
             g_config.gameSideSkipGodraysApply, g_config.gameSideSkipRainRoofMap,
             g_config.gameSideSkipDecalPass, g_config.gameSideSkipAmbientOcclusion);
    InstallUploadGuard();
    GameSettingOverrides::Install();
    MeshLodDistance::Install();
}

void OnPresent() {
    GameSettingOverrides::OnPresent();
    MeshLodDistance::OnPresent();
    IdleCameraHold::OnPresent();
    if (++g_presents < 300) return;
    g_presents = 0;
    LogVisibleLookup();
    const uint64_t guard[4] = {
        g_guardUploads.load(std::memory_order_relaxed), g_guardExpanded.load(std::memory_order_relaxed),
        g_guardSkippedShort.load(std::memory_order_relaxed),
        g_guardSkippedReleased.load(std::memory_order_relaxed)};
    if (guard[1] != g_guardLogged[1] || guard[2] != g_guardLogged[2] || guard[3] != g_guardLogged[3]) {
        _MESSAGE("%s (total) uploads=%llu expandedBc1=%llu skippedShort=%llu skippedReleased=%llu",
                 kGuardTag, (unsigned long long)guard[0], (unsigned long long)guard[1],
                 (unsigned long long)guard[2], (unsigned long long)guard[3]);
        std::memcpy(g_guardLogged, guard, sizeof(guard));
    }
    uint64_t s[kCount], p[kCount];
    bool any = g_setFlagHooked;
    for (int i = 0; i < kCount; ++i) {
        s[i] = g_targets[i].skipped.exchange(0, std::memory_order_relaxed);
        p[i] = g_targets[i].passed.exchange(0, std::memory_order_relaxed);
        any |= g_targets[i].hooked;
    }
    const uint64_t flagForced = g_flagForced.exchange(0, std::memory_order_relaxed);
    const uint64_t flagPassed = g_flagPassed.exchange(0, std::memory_order_relaxed);
    const GameSettingOverrides::Status ov = GameSettingOverrides::GetStatus();
    if (!any && ov.enabled == 0) return;
    _MESSAGE("FO4RemixPlugin: [GameSide] (since last) sunShadowFlag forced=%llu passed=%llu | "
             "sunShadow skipped=%llu passed=%llu | "
             "localShadow skipped=%llu passed=%llu | godraysApply skipped=%llu passed=%llu | "
             "rainRoofMap query=%llu skipped=%llu passed=%llu | "
             "decalPass skipped=%llu passed=%llu | ambientOcclusion skipped=%llu passed=%llu | "
             "overrides live=%u/%u prefWrites=%llu | active=%d",
             (unsigned long long)flagForced, (unsigned long long)flagPassed,
             (unsigned long long)s[kSunShadowSetup], (unsigned long long)p[kSunShadowSetup],
             (unsigned long long)(s[kParabolicShadowSetup] + s[kFrustumShadowSetup]),
             (unsigned long long)(p[kParabolicShadowSetup] + p[kFrustumShadowSetup]),
             (unsigned long long)s[kGodraysApply], (unsigned long long)p[kGodraysApply],
             (unsigned long long)g_rainForced.exchange(0, std::memory_order_relaxed),
             (unsigned long long)s[kRainRoofMap], (unsigned long long)p[kRainRoofMap],
             (unsigned long long)s[kDeferredDecals], (unsigned long long)p[kDeferredDecals],
             (unsigned long long)(s[kSao] + s[kHbao]), (unsigned long long)(p[kSao] + p[kHbao]),
             ov.live, ov.enabled, (unsigned long long)ov.guardedWrites,
             RasterSuppress::SceneSuppressionActive() ? 1 : 0);
}

}  // namespace GameSidePatches
