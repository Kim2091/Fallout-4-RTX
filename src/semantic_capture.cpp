#include "distortion_volumes.h"
#include "perf_log.h"
#include "alpha_census.h"  // [Diagnostics] AlphaCensus readback pump
#include "plugin_stats.h"  // Statistics panel: resolve tick time / budget hits
#include "semantic_capture.h"
#include "weather_bridge.h"
#include "bs_extraction.h"     // GetMaterialDiffuseResidentWidth (tex re-capture poll)
#include "config.h"
#include "draw_capture.h"
#include "fo4_diagnostics.h"
#include "resolvers/lighting_static.h"
#include "resolvers/water.h"
#include "resolvers/effects.h"
#include "effects.h"          // [Effects] particle capture
#include "present_hook.h"     // GetVramBudgetSnapshot (pressure force-eviction)
#include "remix_renderer.h"
#include "projected_decals.h"
#include "remix_api.h"        // GetMemoryPressure (runtime VRAM budget)
#include "skinned_meshes.h"
#include "resolve_timing.h"
#include "camera.h"
#include "terrain_bake.h"     // [Terrain] bake self-test poll
#include "interface3d_capture.h"  // [Overlay] KeepInterface3DOutOfWorld
#include "removed_rules.h"    // Removed objects: hide/keep decision

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <xmmintrin.h>   // _mm_prefetch ([Culling] LodFastWalk)

#include "f4se/PluginAPI.h"  // _MESSAGE
#include "f4se/NiTypes.h"    // NiTransform, NiMatrix33, NiPoint3
#include "f4se/NiObjects.h"  // NiAVObject (skinned-visibility name read)
#include "f4se/GameForms.h"  // kFormType_ACHR (rigid actor-attachment tag)
#include "game_addresses.h"  // LOD roots, TES, uGridsToLoad, hook targets
#include "layout/ai_process.h"
#include "layout/bs_portal_graph.h"
#include "layout/bs_fade_node.h"
#include "layout/bs_shader_property.h"
#include "layout/bs_sub_index_tri_shape.h"
#include "layout/ni_av_object.h"
#include "layout/player_camera.h"
#include "layout/player_character.h"
#include "layout/tes.h"
#include "layout/tes_form.h"
#include "layout/tes_object_cell.h"
#include "layout/tes_object_refr.h"
#include "layout/tes_object_weap.h"
#include "hook_chain_game.h"
#include "loading_menu_watch.h"  // [Experimental] ElideRetainedStatics gate
#include "foliage_wind_capture.h"  // [Foliage] WindAnimation
#include "raster_suppress.h"     // [Experimental] ElideRetainedStatics gate
#include "seed_walk_rules.h"     // [Culling] SeedNearby walk rules (rooms, culled subtrees)

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <new>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

// Case-insensitive substring test (no shlwapi dependency). Used by the
// skinned-visibility diagnostic to match head/hair/hat drawable names.
bool NameHasCI(const char* hay, const char* needle) {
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

// -------- TTL + sweep cadence (Skyrim defaults) --------
// Drawable eviction TTL. The engine does NOT re-fire GetRenderPasses every
// frame for cached static draws -- distant statics typically fire on
// visibility/cell-page-in events, not per-frame. A short TTL races that
// cadence: distant geometry submits once, then ages out and the mesh handle
// is destroyed before the engine re-fires for it, leaving the world looking
// "empty in the distance" after the first camera rotation.
//
// 18000 frames = 5 minutes at 60fps -- effectively unbounded for normal play
// but a backstop for multi-hour sessions so the SemCapture map and the
// Remix-side handle caches don't grow forever.
//
// TODO: replace with VRAM-pressured force-eviction (oldest lastDrawnFrame
// first) so the LRU material/texture sweeps actually have something to
// reclaim under memory pressure.
constexpr uint64_t kTTLFrames           = 18000;
constexpr uint32_t kSweepPeriodFrames   = 60;

// -------- PassKey: 64-bit FNV-1a hash of (geo*, prop*, mat*) --------
using PassKey = uint64_t;

PassKey ComputePassKey(const void* geo, const void* prop, const void* mat) {
    constexpr uint64_t kFnvOffset = 0xCBF29CE484222325ULL;
    constexpr uint64_t kFnvPrime  = 0x100000001B3ULL;
    uint64_t h = kFnvOffset;
    const uintptr_t inputs[3] = {
        reinterpret_cast<uintptr_t>(geo),
        reinterpret_cast<uintptr_t>(prop),
        reinterpret_cast<uintptr_t>(mat),
    };
    for (int i = 0; i < 3; ++i) {
        const uint8_t* p = reinterpret_cast<const uint8_t*>(&inputs[i]);
        for (int b = 0; b < 8; ++b) {
            h ^= p[b];
            h *= kFnvPrime;
        }
    }
    return h;
}

// -------- BuildRemixTransform -- shared by resolvers --------
// Defined here so resolvers link against semantic_capture.obj rather than
// pulling in the full bs_extraction.obj.

} // namespace (close anonymous so we define in SemanticCapture:: scope)

void SemanticCapture::BuildRemixTransform(const NiTransform& xf, float out[3][4]) {
    // Conventions (2026-07-03, anchored by the empirically-correct camera
    // path in camera.cpp, which feeds Remix right/forward/up = P * (rot
    // row i) where P is the Beth->Remix X/Y swap):
    //   - Engine matrices are ROW-VECTOR: world = v * M + t; the rows of M
    //     are the world-space images of the local axes.
    //   - remixapi transforms are COLUMN-VECTOR row-major 3x4.
    //   - The plugin's Remix world is the Beth world mirrored through P.
    // A drawable must therefore render as P*(v*M + t):
    //   out_linear = P * M^T  ->  out[r][c] = M[c][perm(r)], perm = (1,0,2)
    //   out_t      = P * t
    // Until 2026-07-03 this computed M[r][perm(c)] -- the TRANSPOSE of the
    // correct linear part. Identical for identity rotations (the bulk of
    // world geometry, P*I == I*P, which kept it invisible), but any
    // Z-rotated object rendered at -theta instead of theta: user-visible as
    // "Bethesda-placed objects have incorrect transforms" (rotated refs --
    // light poles, cars, furniture), and, once the merge-instance expansion
    // landed, as road/hedge pieces "rotated 90 degrees" (diagonal +-45 deg
    // pieces negated = 90 apart). Both variants are reflections (det -1),
    // so the triangle-winding flip in ParseShapeGeometry stays required and
    // unchanged.
    const float scale = xf.scale;
    out[0][0] = xf.rot.data[0][1] * scale;
    out[0][1] = xf.rot.data[1][1] * scale;
    out[0][2] = xf.rot.data[2][1] * scale;
    out[1][0] = xf.rot.data[0][0] * scale;
    out[1][1] = xf.rot.data[1][0] * scale;
    out[1][2] = xf.rot.data[2][0] * scale;
    out[2][0] = xf.rot.data[0][2] * scale;
    out[2][1] = xf.rot.data[1][2] * scale;
    out[2][2] = xf.rot.data[2][2] * scale;
    out[0][3] = xf.pos.y;
    out[1][3] = xf.pos.x;
    out[2][3] = xf.pos.z;
}

namespace { // reopen anonymous namespace

// -------- Detour signature (from Phase 0 disasm + live trace) --------
typedef void* (__fastcall *GetRenderPasses_t)(void* self,
                                              void* geometry,
                                              uint32_t technique,
                                              void* arg4);

// -------- File-scope shared state --------
// Per-hook-target state. One entry per registered shader property class.
// Populated by Install(); read by detours to call the original via the
// matching original-fn pointer.
struct HookTarget {
    GameAddr::Id             id;
    LPVOID                   address;        // resolved, set in Install
    GetRenderPasses_t        original;       // set by HookChain::HookEntry
    LPVOID                   detour;         // function pointer
    SemanticCapture::ResolverKind kind;
};

// Forward declarations -- actual detour functions defined below.
void* __fastcall DetourGetRenderPasses_Lighting(void* self, void* geometry,
                                                uint32_t technique, void* arg4);
void* __fastcall DetourGetRenderPasses_Water(void* self, void* geometry,
                                             uint32_t technique, void* arg4);
void* __fastcall DetourGetRenderPasses_Effect(void* self, void* geometry,
                                              uint32_t technique, void* arg4);

// Hook target registry. Static array, initialised in Install(); ordered so the
// detour functions can index into it by their compile-time constant.
// BSEffectShaderProperty::GetRenderPasses (2026-09-24): vtable 0x1428F9B20
// slot 43, the slot holding the lighting (0x142172540) and water
// (0x1421D15A0) targets in their vtables; same signature (rcx self, rdx
// geometry, r8d technique, r9). Always installed; the detour passes straight
// through unless [Emissive] EffectEmitters or [Effects] Enabled is on.
constexpr size_t kHookTargetCount = 3;
static HookTarget g_hookTargets[kHookTargetCount] = {
    { GameAddr::BSLightingShaderProperty_GetRenderPasses, nullptr, nullptr,
      reinterpret_cast<LPVOID>(&DetourGetRenderPasses_Lighting),
      SemanticCapture::ResolverKind::Lighting },
    { GameAddr::BSWaterShaderProperty_GetRenderPasses, nullptr, nullptr,
      reinterpret_cast<LPVOID>(&DetourGetRenderPasses_Water),
      SemanticCapture::ResolverKind::Water },
    { GameAddr::BSEffectShaderProperty_GetRenderPasses, nullptr, nullptr,
      reinterpret_cast<LPVOID>(&DetourGetRenderPasses_Effect),
      SemanticCapture::ResolverKind::Effect },
};

std::atomic<bool>     g_installed{false};
std::atomic<uint64_t> g_totalFires{0};

// -------- Perf counters (cumulative; consumers diff across windows) --------
// fireNs measures ONLY our detour body, not the engine's original
// GetRenderPasses. tickNs measures the whole Tick (resolve loop + sweep).
// All relaxed: these are statistics, not synchronization.
std::atomic<uint64_t> g_fireNs{0};
std::atomic<uint64_t> g_tickCount{0};
std::atomic<uint64_t> g_tickNs{0};

PerfLog::TimedMutex g_drawableMutex{ PerfLog::Lock::Drawable };  // [Diagnostics] PerfLogging: contended waits timed
std::unordered_map<PassKey, SemanticCapture::DrawableState> g_drawableMap;

// Keys whose liveWorldTransform changed since the last DrainDirtyPoses.
// Guarded by g_drawableMutex; deduped via DrawableState::poseDirty.
std::vector<PassKey> g_dirtyPoses;

// Keys of drawables the lighting resolver tagged as worldspace LOD chunks
// (DrawableState::isLODChunk). Guarded by g_drawableMutex. Maintained by the
// Tick resolve loop (insert), the TTL sweep and ClearDrawableMap (erase), so
// the LOD walks visit the chunks only, not the whole map.
std::unordered_set<PassKey> g_lodChunkKeys;
// LOD entries erased (engine destroyed / swept); read-and-reset by
// SnapshotLodChunks for the [LodResidency] line.
std::atomic<uint64_t> g_lodDestroyed{0};

// Keys of submitted SKINNED drawables (DrawableState::isSkinnedActor); same
// lifecycle/locking as g_lodChunkKeys. Tick refreshes each one's live
// app-culled flag through this index (O(#skinned) ~ a dozen entries), and
// SnapshotSkinnedCulled feeds OnFrame's hidden-geometry skip.
std::unordered_set<PassKey> g_skinnedKeys;

// Submitted drawables with DrawableState::standInPicture. Tick only, under g_drawableMutex.
std::unordered_set<PassKey> g_standInKeys;

// Keys of submitted VIEWMODEL drawables (DrawableState::isViewModel); same
// lifecycle/locking. SnapshotViewModelStale walks it for OnFrame's
// hidden-1P-object skip (lowered weapon while the Pip-Boy is up, etc.).
std::unordered_set<PassKey> g_viewModelKeys;

// Keys of submitted visual effects (DrawableState::isEffectFx); same
// lifecycle/locking. SnapshotEffectStale walks it for OnFrame's
// draw-only-while-the-engine-draws gate.
std::unordered_set<PassKey> g_effectKeys;
// The animated-alpha subset of g_effectKeys (SnapshotEffectAlpha).
std::unordered_set<PassKey> g_animAlphaKeys;

// [Emissive] LiveEmission: the submitted lighting shapes whose shader property
// has a controller; same lifecycle/locking. The capture hook records the live
// emissive in g_sightFx, UpdateEmissiveWatchLocked compares it once per tick.
// Values are PackHalf4(r, g, b, scale) | 1, 0 = none yet.
struct EmissiveWatch {
    uint64_t pending  = 0;   // live when the resolve in progress read the material
    uint64_t handled  = 0;   // what the submitted material was built with
    uint64_t seen     = 0;   // last live value that differed from the one before
    uint64_t seenMs   = 0;   // when it did
    uint64_t startMs  = 0;   // last rebuild requested
    uint32_t streak   = 0;   // rebuilds in a row that never saw it settle
};
std::unordered_map<PassKey, EmissiveWatch> g_emissiveWatch;

// Keys of submitted RIGID drawables attached to an actor skeleton
// (DrawableState::actorAttached); same lifecycle/locking. Tick re-reads their
// world transforms right after the bone read ([Skinning]
// SyncRigidAttachments). Rigid view-model parts are refreshed from
// g_viewModelKeys in the same pass.
std::unordered_set<PassKey> g_actorRigidKeys;

// Per-Tick counters for the [RigidSync] summary line (game thread only).
uint64_t g_rigidSyncRead    = 0;  // transforms re-read
uint64_t g_rigidSyncMoved   = 0;  // ... of which changed and were queued
uint64_t g_rigidSyncFailed  = 0;  // guarded read failed / implausible
uint64_t g_rigidSyncHeld    = 0;  // not re-read: owner's bones not sent this tick
uint64_t g_rigidSyncMovedWithBones  = 0;  // moved, owner sent a bone set this tick
uint64_t g_rigidSyncMovedBonesStill = 0;  // moved, owner's bones read unchanged (suspect)
uint64_t g_rigidSyncMovedNoBones    = 0;  // moved, owner had no drawn skinned part
uint64_t g_rigidSyncMovedNoOwner    = 0;  // moved, no owner key (untracked)
uint64_t g_rigidSyncOwnerSplit      = 0;  // owners with parts sent AND skipped on one tick
uint64_t g_rigidSyncMismatchTicks   = 0;  // ticks with bonesStill or ownerSplit > 0

// [AnimSync] ordering probe (2026-09-23): thread ids that fire
// GetRenderPasses (first 8 distinct), fires that land while Tick runs, and
// Tick-side drift counters (camera / bone moved between the Tick read and
// the end of Tick, i.e. while hkPresent was running).
std::atomic<uint32_t> g_fireTids[8] = {};
std::atomic<bool>     g_inTick{false};
std::atomic<uint64_t> g_firesDuringTick{0};
uint64_t g_rigidSyncTicks   = 0;
uint64_t g_rigidSyncNs      = 0;

// Keys parked because the runtime's VRAM budget asked the host to release
// content ([Performance] RespondToMemoryPressure). They are un-parked by the
// runtime's level and by distance only, never by view. Guarded by
// g_drawableMutex; stale keys are dropped by the sweep.
std::unordered_set<PassKey> g_memParkedKeys;
// [Culling] ReleaseUnloadedFrames: entries parked because the engine unloaded them
// (cell left the loaded grid, reference disabled or 3D unloaded) while it keeps the
// geometry alive in its cell buffer.
std::unordered_set<PassKey> g_unloadedParkedKeys;

// ---- [Performance] IncrementalResolveScan (plugin CPU pass 2026-09-23) ----
// The resolve loop's phase A used to walk all ~19k map entries every tick
// (2.8 ms in run 19) to find the few dozen with work. An entry can only have
// work in a tick when (a) it is in the HOT set -- unsubmitted, a cell anchor
// still to classify, a face, a pending segment rebuild, a live
// texture, the Pip-Boy screen, or behind the material re-resolve generation
// -- or (b) one of its staggered polls is due: ((frame ^ key) & 127) == 0 or
// ((frame ^ key) & 63) == 0, i.e. key & 63 == frame & 63. (b) is covered by
// visiting the two wheel slots (frame & 63) and (frame & 63) | 64 of a
// 128-slot wheel keyed by key & 127. Each wheel visit also re-evaluates the
// entry's hot need, so any key whose state changed unnoticed is picked up
// within 64 ticks. Every path that makes an entry hot marks it; a full scan
// runs on the first tick, when switched on, when the material generation or
// the cell-residency switch changes. All under g_drawableMutex.
constexpr uint32_t kScanSlots = 128;
std::unordered_set<PassKey> g_scanWheel[kScanSlots];  // every key, by key & 127
std::unordered_set<PassKey> g_scanHot;
uint32_t g_scanUnknownBySlot[kScanSlots] = {};        // cell-unknown counts (rolling)
bool     g_scanFullPending = true;

inline uint32_t ScanSlot(PassKey k) { return static_cast<uint32_t>(k & (kScanSlots - 1)); }
// Caller holds g_drawableMutex. A new map entry (unsubmitted: hot).
inline void ScanTrackLocked(PassKey k) {
    g_scanWheel[ScanSlot(k)].insert(k);
    g_scanHot.insert(k);
}
inline void ScanForgetLocked(PassKey k) {
    g_scanWheel[ScanSlot(k)].erase(k);
    g_scanHot.erase(k);
}
inline void ScanMarkHotLocked(PassKey k) { g_scanHot.insert(k); }
void ScanClearLocked() {
    for (auto& w : g_scanWheel) w.clear();
    g_scanHot.clear();
    std::memset(g_scanUnknownBySlot, 0, sizeof(g_scanUnknownBySlot));
    g_scanFullPending = true;
}

// ---- [Culling] LodFastWalk / [Performance] FastLodSnapshots ----
// Cached (key, state*) list of g_lodChunkKeys. DrawableState lives in a
// node-based map, so the pointer is stable until the entry is erased, and
// every erase and insert of g_lodChunkKeys marks the list dirty. Rebuilt on
// the next use (under g_drawableMutex). Saves one hash lookup per chunk in
// each of the three per-frame chunk walks.
struct LodChunkRef { PassKey key; SemanticCapture::DrawableState* st; };
std::vector<LodChunkRef> g_lodChunkList;
bool g_lodChunkListDirty = true;
uint64_t g_lodChunkListOrder = 0;  // bumped on every rebuild (SnapshotLodChunks order token)
const std::vector<LodChunkRef>& LodChunkListLocked() {
    if (g_lodChunkListDirty) {
        ++g_lodChunkListOrder;
        g_lodChunkList.clear();
        g_lodChunkList.reserve(g_lodChunkKeys.size());
        for (const PassKey k : g_lodChunkKeys) {
            auto it = g_drawableMap.find(k);
            if (it != g_drawableMap.end()) g_lodChunkList.push_back({ k, &it->second });
        }
        g_lodChunkListDirty = false;
    }
    return g_lodChunkList;
}

// ===========================================================================
// Redesign phase 2: sighting table ([SemanticCapture] FastSightings).
// the research notes, D3.
// ===========================================================================
// ~1000 capture fires per frame, almost all "same object, same transform,
// seen again". Each took g_drawableMutex and walked into a ~300-byte
// DrawableState (1.4-1.6 ms per frame, measured 2026-09-22), while Tick holds
// the same lock across every resolver call. The hot fields of a tracked
// object also live here, in a fixed open-addressing table the hook probes
// without a lock:
//   - key: the PassKey; 0 = empty, kSightTombstone = erased. Written only
//     under g_drawableMutex (insert, erase and rebuild are serialized), read
//     lock-free.
//   - lastSeen / flags: relaxed stores from any fire. Staleness of a frame is
//     harmless for every reader.
//   - rawXf + xfSeq: the engine's raw world transform as of the last LOCKED
//     fire, under a seqlock (odd = being written). A fire whose live raw
//     transform equals it has nothing else to report and returns.
// A slot erased and re-used between a reader's probe and its store can take
// one stale lastSeen/flags store; the new owner's next fire corrects it.
// Everything else in DrawableState stays authoritative and is written only
// by the locked path; lastSeenFrame / lastFlags are read through
// SeenFrame() / SeenFlags().
constexpr uint32_t kSightCapacity  = 1u << 15;   // 32768 slots x 128 B = 4 MiB
constexpr uint32_t kSightMask      = kSightCapacity - 1;
constexpr uint32_t kSightMaxProbe  = 64;
constexpr uint32_t kNoSightSlot    = 0xFFFFFFFFu;
constexpr uint64_t kSightTombstone = 1;

// [Effects] LiveMeshes: four floats as IEEE halves (non-finite -> 0), and
// back. Bit 0 of the first half is the caller's to use as a valid flag.
static uint16_t FloatToHalfBits(float f) {
    if (!(f == f) || f > 65504.0f || f < -65504.0f) f = 0.0f;
    uint32_t x;
    std::memcpy(&x, &f, 4);
    const uint32_t sign = (x >> 16) & 0x8000u;
    const int32_t  exp  = (int32_t)((x >> 23) & 0xFF) - 127 + 15;
    uint32_t mant = x & 0x7FFFFFu;
    if (exp <= 0) return (uint16_t)sign;  // flush tiny values to zero
    if (exp >= 31) return (uint16_t)(sign | 0x7BFFu);
    mant += 0x1000u;  // round to nearest
    if (mant & 0x800000u) {
        mant = 0;
        if (exp + 1 >= 31) return (uint16_t)(sign | 0x7BFFu);
        return (uint16_t)(sign | ((uint32_t)(exp + 1) << 10));
    }
    return (uint16_t)(sign | ((uint32_t)exp << 10) | (mant >> 13));
}
static uint64_t PackHalf4(float a, float b, float c, float d) {
    return (uint64_t)FloatToHalfBits(a) | ((uint64_t)FloatToHalfBits(b) << 16) |
           ((uint64_t)FloatToHalfBits(c) << 32) | ((uint64_t)FloatToHalfBits(d) << 48);
}
static void UnpackHalf4(uint64_t v, float& a, float& b, float& c, float& d) {
    a = HalfToFloat((uint16_t)(v & 0xFFFFu));
    b = HalfToFloat((uint16_t)((v >> 16) & 0xFFFFu));
    c = HalfToFloat((uint16_t)((v >> 32) & 0xFFFFu));
    d = HalfToFloat((uint16_t)((v >> 48) & 0xFFFFu));
}

struct alignas(64) Sighting {
    std::atomic<uint64_t> key{0};
    std::atomic<uint64_t> lastSeen{0};
    std::atomic<uint64_t> flags{0};
    std::atomic<uint32_t> xfSeq{0};   // 0 = never written; odd = being written
    // [LodPass] diagnostic: the technique id and 4th argument of the last
    // GetRenderPasses fire (which pass drew it). Relaxed, diagnostic only.
    std::atomic<uint32_t> lastTech{0};
    std::atomic<uint64_t> lastArg4{0};
    // [Effects] AnimatedAlpha: live alpha state of the last fire (packed as
    // SnapshotEffectAlpha documents; 0 = none).
    std::atomic<uint32_t> alphaLive{0};
    // [Experimental] ElideRetainedStatics: xfFrame = low 32 bits of the frame
    // rawXf last changed; elide = 1 while the sweep holds the object eligible
    // (RefreshElideLocked). Both written under g_drawableMutex.
    std::atomic<uint32_t> xfFrame{0};
    std::atomic<uint8_t>  elide{0};
    uint8_t               rawXf[sizeof(NiTransform)] = {};
};
static_assert(sizeof(NiTransform) == 0x40, "NiTransform is 0x40 bytes on FO4");
static_assert(sizeof(Sighting) == 128, "the sighting table is sized for 128-byte slots");

Sighting* g_sight            = nullptr;  // allocated once in Install, never freed
// [Effects] LiveMeshes: live effect material values of a slot's last fire,
// four halves each (SnapshotEffectLive): base colour rgb + scale, UV offset
// + scale, falloff. color 0 = none recorded. Parallel to g_sight (the
// sighting slot stays 128 bytes). Lighting shapes with a controller keep
// their live emissive in color ([Emissive] LiveEmission).
struct SightFx {
    std::atomic<uint64_t> color{0};
    std::atomic<uint64_t> uv{0};
    std::atomic<uint64_t> falloff{0};
};
SightFx* g_sightFx = nullptr;  // allocated with g_sight, never freed
uint32_t  g_sightLive        = 0;        // under g_drawableMutex
uint32_t  g_sightTombstones  = 0;        // under g_drawableMutex
std::atomic<uint64_t> g_fastFires{0};    // weighted: counted on timed fires only
std::atomic<uint64_t> g_slowFires{0};

inline uint32_t SightHome(uint64_t key) {
    return static_cast<uint32_t>((key * 0x9E3779B97F4A7C15ull) >> 49) & kSightMask;
}

// Lock-free probe. kNoSightSlot when absent.
inline uint32_t SightFind(uint64_t key) {
    Sighting* t = g_sight;
    if (!t || key <= kSightTombstone) return kNoSightSlot;
    uint32_t i = SightHome(key);
    for (uint32_t n = 0; n < kSightMaxProbe; ++n, i = (i + 1) & kSightMask) {
        const uint64_t k = t[i].key.load(std::memory_order_acquire);
        if (k == key) return i;
        if (k == 0) return kNoSightSlot;
    }
    return kNoSightSlot;
}

// Caller holds g_drawableMutex. kNoSightSlot when the probe window is full;
// that entry then simply never takes the fast path.
uint32_t SightInsertLocked(uint64_t key, uint64_t seen, uint64_t flags) {
    Sighting* t = g_sight;
    if (!t || key <= kSightTombstone) return kNoSightSlot;
    uint32_t i = SightHome(key);
    uint32_t freeSlot = kNoSightSlot;
    for (uint32_t n = 0; n < kSightMaxProbe; ++n, i = (i + 1) & kSightMask) {
        const uint64_t k = t[i].key.load(std::memory_order_relaxed);
        if (k == key) return i;
        if (k == kSightTombstone) {
            if (freeSlot == kNoSightSlot) freeSlot = i;
            continue;
        }
        if (k == 0) {
            if (freeSlot == kNoSightSlot) freeSlot = i;
            break;
        }
    }
    if (freeSlot == kNoSightSlot) return kNoSightSlot;
    Sighting& s = t[freeSlot];
    if (s.key.load(std::memory_order_relaxed) == kSightTombstone) --g_sightTombstones;
    s.lastSeen.store(seen, std::memory_order_relaxed);
    s.flags.store(flags, std::memory_order_relaxed);
    s.xfSeq.store(0, std::memory_order_relaxed);
    s.alphaLive.store(0, std::memory_order_relaxed);
    if (g_sightFx) g_sightFx[freeSlot].color.store(0, std::memory_order_relaxed);
    s.elide.store(0, std::memory_order_relaxed);
    s.key.store(key, std::memory_order_release);   // publish last
    ++g_sightLive;
    return freeSlot;
}

// Caller holds g_drawableMutex.
void SightEraseLocked(uint32_t slot) {
    if (!g_sight || slot == kNoSightSlot) return;
    Sighting& s = g_sight[slot];
    if (s.key.load(std::memory_order_relaxed) <= kSightTombstone) return;
    s.elide.store(0, std::memory_order_relaxed);
    s.key.store(kSightTombstone, std::memory_order_release);
    --g_sightLive;
    ++g_sightTombstones;
}

// Caller holds g_drawableMutex, so writers are serialized; readers retry via
// the sequence number. `frame` is recorded as xfFrame when the bytes differ
// from the slot's (or the slot had none).
void SightWriteXfLocked(uint32_t slot, const void* raw, uint64_t frame) {
    Sighting& s = g_sight[slot];
    const uint32_t q = s.xfSeq.load(std::memory_order_relaxed);
    if (q == 0 || std::memcmp(s.rawXf, raw, sizeof(s.rawXf)) != 0) {
        s.xfFrame.store(static_cast<uint32_t>(frame), std::memory_order_relaxed);
    }
    s.xfSeq.store(q + 1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    std::memcpy(s.rawXf, raw, sizeof(s.rawXf));
    s.xfSeq.store(q + 2, std::memory_order_release);
}

// Caller holds g_drawableMutex. Empties the table (world reset).
void SightClearLocked() {
    if (!g_sight) return;
    for (uint32_t i = 0; i < kSightCapacity; ++i) {
        g_sight[i].key.store(0, std::memory_order_release);
    }
    g_sightLive = 0;
    g_sightTombstones = 0;
}

inline uint64_t SeenFrame(const SemanticCapture::DrawableState& st) {
    if (st.sightSlot != kNoSightSlot && g_sight) {
        const uint64_t f = g_sight[st.sightSlot].lastSeen.load(std::memory_order_relaxed);
        return f > st.lastSeenFrame ? f : st.lastSeenFrame;
    }
    return st.lastSeenFrame;
}

inline uint64_t SeenFlags(const SemanticCapture::DrawableState& st) {
    if (st.sightSlot != kNoSightSlot && g_sight) {
        return g_sight[st.sightSlot].flags.load(std::memory_order_relaxed);
    }
    return st.lastFlags;
}

// Caller holds g_drawableMutex. Keeps an entry inside the resolve freshness
// window (upgrade and re-resolve paths) in both places a reader may look.
inline void TouchSeen(SemanticCapture::DrawableState& st, uint64_t frame) {
    st.lastSeenFrame = frame;
    if (st.sightSlot != kNoSightSlot && g_sight) {
        g_sight[st.sightSlot].lastSeen.store(frame, std::memory_order_relaxed);
    }
}

// Caller holds g_drawableMutex. Re-packs the table once tombstones pile up
// (they lengthen every probe). Entries that found no slot at insert get one
// now if there is room; their transform seqlock starts at 0, so their next
// fire takes the locked path and fills it.
void SightRebuildLocked() {
    if (!g_sight) return;
    struct Saved {
        SemanticCapture::DrawableState* st;
        uint64_t key, seen, flags;
        uint64_t emissive;
        uint32_t seq, xfFrame;
        uint8_t  elide;
        uint8_t  raw[sizeof(NiTransform)];
    };
    std::vector<Saved> saved;
    saved.reserve(g_drawableMap.size());
    for (auto& [key, st] : g_drawableMap) {
        Saved v{};
        v.st = &st;
        v.key = key;
        if (st.sightSlot != kNoSightSlot) {
            Sighting& s = g_sight[st.sightSlot];
            v.seen  = s.lastSeen.load(std::memory_order_relaxed);
            v.flags = s.flags.load(std::memory_order_relaxed);
            v.seq   = s.xfSeq.load(std::memory_order_relaxed);
            v.xfFrame = s.xfFrame.load(std::memory_order_relaxed);
            v.elide = s.elide.load(std::memory_order_relaxed);
            if (st.emissiveAnimated && g_sightFx) {
                v.emissive = g_sightFx[st.sightSlot].color.load(std::memory_order_relaxed);
            }
            std::memcpy(v.raw, s.rawXf, sizeof(v.raw));
        } else {
            v.seen  = st.lastSeenFrame;
            v.flags = st.lastFlags;
        }
        saved.push_back(v);
    }
    SightClearLocked();
    for (const Saved& v : saved) {
        const uint32_t slot = SightInsertLocked(v.key, v.seen, v.flags);
        v.st->sightSlot = slot;
        if (slot != kNoSightSlot && v.emissive && g_sightFx) {
            g_sightFx[slot].color.store(v.emissive, std::memory_order_relaxed);
        }
        if (slot != kNoSightSlot && v.seq != 0 && (v.seq & 1u) == 0) {
            SightWriteXfLocked(slot, v.raw, v.xfFrame);
            g_sight[slot].elide.store(v.elide, std::memory_order_relaxed);
        }
    }
}

// ---- [Emissive] LiveEmission ----
// Caller holds g_drawableMutex. 0 = no fire recorded one.
uint64_t LiveEmissiveLocked(const SemanticCapture::DrawableState& st) {
    if (!st.emissiveAnimated || st.sightSlot == kNoSightSlot || !g_sightFx) return 0;
    return g_sightFx[st.sightSlot].color.load(std::memory_order_relaxed);
}

// A visible difference in colour x scale: 5 %, or 0.02 near black.
bool EmissiveDiffers(uint64_t a, uint64_t b) {
    if (a == b) return false;
    float ca[4], cb[4];
    UnpackHalf4(a, ca[0], ca[1], ca[2], ca[3]);
    UnpackHalf4(b, cb[0], cb[1], cb[2], cb[3]);
    for (int i = 0; i < 3; ++i) {
        const float x = ca[i] * ca[3], y = cb[i] * cb[3];
        const float limit = (std::max)(0.02f, 0.05f * (std::max)(std::fabs(x), std::fabs(y)));
        if (std::fabs(x - y) > limit) return true;
    }
    return false;
}

// Once per tick, before the resolve scan; caller holds g_drawableMutex. Marks
// the entries whose emissive left the submitted one: at once after a quiet
// time, then at most every 250 ms while it keeps moving (a lamp flickering
// on), again when it has been steady for 100 ms, and every second for one that
// never settles.
void UpdateEmissiveWatchLocked(uint64_t nowMs) {
    constexpr uint64_t kSteadyMs = 100, kMovingMs = 250, kEndlessMs = 1000;
    constexpr uint32_t kEndlessStreak = 16;
    if (!g_config.emissiveLive) return;
    for (auto& [key, w] : g_emissiveWatch) {
        const auto it = g_drawableMap.find(key);
        if (it == g_drawableMap.end()) continue;
        SemanticCapture::DrawableState& st = it->second;
        const uint64_t live = LiveEmissiveLocked(st);
        if (live == 0) continue;
        if (w.seen == 0 || EmissiveDiffers(live, w.seen)) {
            w.seen = live;
            w.seenMs = nowMs;
        }
        if (!st.submittedToRemix || st.materialRefreshActive || st.emissiveDue) continue;
        const bool steady = nowMs - w.seenMs >= kSteadyMs;
        if (!EmissiveDiffers(live, w.handled)) {
            if (steady) w.streak = 0;
            continue;
        }
        if (!steady && nowMs - w.startMs < (w.streak >= kEndlessStreak ? kEndlessMs : kMovingMs)) {
            continue;
        }
        w.streak = steady ? 0 : w.streak + 1;
        w.startMs = nowMs;
        st.emissiveDue = true;
        ScanMarkHotLocked(key);
        static int sLogs = 0;
        if (sLogs < 40) {
            ++sLogs;
            float o[4], n[4];
            UnpackHalf4(w.handled, o[0], o[1], o[2], o[3]);
            UnpackHalf4(live, n[0], n[1], n[2], n[3]);
            _MESSAGE("FO4RemixPlugin: [Emissive] #%d key=0x%llX hash=0x%llX emissive "
                     "(%.2f %.2f %.2f)x%.2f -> (%.2f %.2f %.2f)x%.2f%s",
                     sLogs, (unsigned long long)key, (unsigned long long)st.meshHash,
                     o[0], o[1], o[2], o[3], n[0], n[1], n[2], n[3],
                     steady ? "" : " (still changing)");
        }
    }
}

// Caller holds g_drawableMutex. The refresh ended without a new material:
// the value it was for counts as done, so it is not retried every tick.
void EmissiveGiveUpLocked(PassKey key, SemanticCapture::DrawableState& st) {
    if (!st.emissiveDue) return;
    st.emissiveDue = false;
    const auto it = g_emissiveWatch.find(key);
    if (it != g_emissiveWatch.end()) it->second.handled = it->second.pending;
}

// ---- [Experimental] ElideRetainedStatics: eligibility ----
// Which drawables may have their engine passes elided (the fire side is
// ElideVerdict, next to the capture detour). Only full-detail lighting
// statics of an attached exterior cell that Remix already holds: submitted,
// not parked, anchored to their cell root (which leaves out LOD, actors and
// their attachments, the first-person view model, water and anything outside
// the world's cell container, such as Interface3D scenes), and none of the
// kinds whose plugin features read the engine's draws or need its per-pass
// state: merge-instanced shapes (DrawCapture chunk captures), live-texture
// screens, effects, animated alpha, grass, terrain, FaceGen and segment
// refreshes.
bool ElideEligibleLocked(const SemanticCapture::DrawableState& st) {
    return st.resolverKind == SemanticCapture::ResolverKind::Lighting &&
           st.submittedToRemix && !st.pressureParked && !st.crashBlacklisted &&
           st.cellAnchor != 0 && st.cellResidency == 1 &&
           st.mergeLeafKind == 0 && !st.mergeCaptureUpgradePending &&
           st.extraMeshHashes.empty() &&
           !st.isLODChunk && !st.lodSeeded && st.chunkKind == 0 &&
           !st.isSkinnedActor && !st.actorAttached && st.animOwner == 0 &&
           !st.engineCulled && !st.isViewModel && !st.isPipboyScreen &&
           !st.hasLiveTexture && !st.liveTexRefreshInFlight && !st.shadowResolveRequested &&
           !st.isEffectFx && !st.animatedAlpha && !st.isGrass && !st.grassRebuildPending &&
           !st.terrainBaked && !st.watchVertices && !st.faceGenRefreshPending &&
           !st.segRefreshPending;
}

// Caller holds g_drawableMutex. Withdraws elision at once (release for a
// re-resolve, park, cell detach); two later sweeps re-admit the entry.
void ElideRevokeLocked(SemanticCapture::DrawableState& st) {
    st.elideCandidate = false;
    if (st.sightSlot != kNoSightSlot && g_sight) {
        g_sight[st.sightSlot].elide.store(0, std::memory_order_relaxed);
    }
}

// Sweep, caller holds g_drawableMutex. An entry is elided once it was
// eligible on two sweeps in a row, so its retained registration has had a
// sweep period to land. With the switch off the first sweep clears every
// flag, then the walk stops.
uint32_t g_elideEligibleN = 0;   // eligible at the last sweep
uint32_t g_elideActiveN   = 0;   // of those, elided
bool     g_elideFlagsSet  = false;
void RefreshElideLocked() {
    const bool on = g_config.elideRetainedStatics && g_sight;
    if (!on && !g_elideFlagsSet) return;
    uint32_t eligibleN = 0, activeN = 0;
    for (auto& [key, st] : g_drawableMap) {
        const bool eligible = on && ElideEligibleLocked(st);
        const bool active = eligible && st.elideCandidate;
        st.elideCandidate = eligible;
        if (st.sightSlot != kNoSightSlot && g_sight) {
            g_sight[st.sightSlot].elide.store(active ? 1 : 0, std::memory_order_relaxed);
        }
        eligibleN += eligible ? 1u : 0u;
        activeN += active ? 1u : 0u;
    }
    g_elideFlagsSet = on;
    g_elideEligibleN = eligibleN;
    g_elideActiveN = activeN;
}

// ===========================================================================
// Redesign phase 1: engine-owned lifetime ([SemanticCapture] EngineLifetime).
// the research notes, D1/D2.
// ===========================================================================
// BSGeometry::~BSGeometry, the non-deleting destructor every BSGeometry
// subclass chains into (static analysis 2026-09-22, FO4 1.11.191). By the
// time it runs the subclass destructor has already released pRendererData
// (+0x148 is null), so identity is the BSGeometry pointer itself. The first
// 15 bytes are four whole instructions with no rip-relative operand
// (mov [rsp+10h],rbx / mov [rsp+18h],rsi / push rdi / sub rsp,20h); the
// startup address check (GameAddr::BSGeometry_Dtor) compares them, so a
// different build is never patched.
typedef void (__fastcall *GeometryDtor_t)(void* self);
GeometryDtor_t    g_origGeometryDtor = nullptr;
LPVOID            g_addrGeometryDtor = nullptr;
std::atomic<bool> g_lifetimeHooked{false};

// Leaf lock: never held across an engine, D3D or Remix call, and never
// taken before g_drawableMutex by a thread that then takes g_drawableMutex
// (order: g_drawableMutex -> g_deathMutex).
// Heap-allocated and never freed: the engine can destroy geometry during
// process teardown, after this module's static destructors would have run.
std::mutex&                g_deathMutex = *new std::mutex;
std::unordered_set<void*>& g_trackedGeo = *new std::unordered_set<void*>;  // geometries some entry was created for
std::vector<void*>&        g_deadGeo    = *new std::vector<void*>;         // destroyed, not yet drained by Tick
std::unordered_set<void*>& g_deadGeoSet = *new std::unordered_set<void*>;  // same, for lookups
std::atomic<size_t>       g_trackedCount{0}; // mirror of g_trackedGeo.size()
std::atomic<uint32_t>     g_deadPending{0};  // mirror of g_deadGeo.size()

// Geometry the render thread is resolving right now, and that thread's id.
// A destructor for exactly this geometry on another thread waits (bounded)
// for the resolve to finish, so the resolver never reads a freed object.
std::atomic<void*> g_resolvingGeometry{nullptr};
std::atomic<DWORD> g_tickThreadId{0};
constexpr ULONGLONG kResolveWaitCapMs = 250;

std::atomic<uint64_t> g_lifetimeDeaths{0};       // tracked geometries destroyed
std::atomic<uint64_t> g_lifetimeEvicted{0};      // entries released by a death
std::atomic<uint64_t> g_lifetimeWaits{0};        // destructors that waited on a resolve
std::atomic<uint64_t> g_lifetimeWaitTimeouts{0};
std::atomic<uint64_t> g_lifetimeSkippedFires{0}; // fires on dead, undrained geometry
std::atomic<uint64_t> g_lifetimeSkippedResolves{0};
std::atomic<uint64_t> g_lifetimeRecycled{0};     // landscape quadrants reused for another cell

// Landscape quadrants are pooled by the engine. Cell unload keeps the
// BSTriShape (LoadedLandData free list 0x1431E2908, Unload 0x1404B8420); the
// next cell's build (TESObjectLAND_BuildQuadMesh 0x1404BE5B0) swaps new
// renderer data (+0x148) and a new shader property onto the same object and
// moves it to the new cell. The destructor never runs, so the death drain
// alone would keep the old cell's mesh on the entry and move it to the new
// cell with the next pose. A quadrant is identified by its renderer data and
// world position as last seen; a change of either is the old quadrant's death.
// Guarded by g_deathMutex.
constexpr uint64_t kDescLandData = 1ull << 51;  // BSGeometry::vertexDesc landscape-data flag
constexpr uintptr_t kOffRendererData = 0x148;   // BSGeometry::pRendererData
constexpr uintptr_t kOffVertexDesc   = 0x150;   // BSGeometry::vertexDesc
struct LandQuadIdentity {
    void* rendererData = nullptr;
    float pos[3] = {};
};
std::unordered_map<void*, LandQuadIdentity>& g_landQuadIds =
    *new std::unordered_map<void*, LandQuadIdentity>;

// Caller holds g_drawableMutex (lock order drawable -> death). True when the
// quadrant `geo` now holds another cell's geometry than it did at its last
// fire: the geometry is then queued like a destroyed one, so Tick erases
// every entry made for it and the next fire starts a fresh one.
bool LandQuadRecycledLocked(void* geo, void* rendererData, const float pos[3]) {
    if (!geo || !rendererData) return false;
    std::lock_guard<std::mutex> lk(g_deathMutex);
    auto [it, inserted] = g_landQuadIds.try_emplace(geo);
    LandQuadIdentity& id = it->second;
    if (!inserted) {
        constexpr float kMoveTolerance = 1.0f;  // quadrants are 2048 units apart
        const bool same = id.rendererData == rendererData &&
                          std::fabs(id.pos[0] - pos[0]) <= kMoveTolerance &&
                          std::fabs(id.pos[1] - pos[1]) <= kMoveTolerance &&
                          std::fabs(id.pos[2] - pos[2]) <= kMoveTolerance;
        if (same) return false;
    }
    const LandQuadIdentity before = id;
    id.rendererData = rendererData;
    std::memcpy(id.pos, pos, sizeof(id.pos));
    if (inserted) return false;

    const uint64_t n = g_lifetimeRecycled.fetch_add(1, std::memory_order_relaxed);
    if (n < 32) {
        _MESSAGE("FO4RemixPlugin: [Lifetime] landscape quadrant %p reused for another cell: "
                 "renderer data %p -> %p, position (%.0f,%.0f,%.0f) -> (%.0f,%.0f,%.0f), "
                 "cell (%d,%d) -> (%d,%d); its entries are released and it resolves anew",
                 geo, before.rendererData, rendererData, before.pos[0], before.pos[1],
                 before.pos[2], pos[0], pos[1], pos[2],
                 (int)std::floor(before.pos[0] / 4096.0f), (int)std::floor(before.pos[1] / 4096.0f),
                 (int)std::floor(pos[0] / 4096.0f), (int)std::floor(pos[1] / 4096.0f));
    }
    // Queued as a death. It stays alive, so it is no longer tracked: the
    // fresh entry tracks it again, and its real destructor then drains it.
    if (g_trackedGeo.erase(geo) != 0) {
        g_trackedCount.store(g_trackedGeo.size(), std::memory_order_relaxed);
    }
    if (g_deadGeoSet.insert(geo).second) {
        g_deadGeo.push_back(geo);
        g_deadPending.store(static_cast<uint32_t>(g_deadGeo.size()), std::memory_order_seq_cst);
    }
    return true;
}

// Landscape quadrants seen by the fire hook (identities held).
size_t LandQuadCount() {
    std::lock_guard<std::mutex> lk(g_deathMutex);
    return g_landQuadIds.size();
}

// Called from the destructor detour on whatever thread frees the geometry.
void OnGeometryDestroyed(void* geo) {
    if (g_trackedCount.load(std::memory_order_relaxed) == 0) return;
    {
        std::lock_guard<std::mutex> lk(g_deathMutex);
        g_landQuadIds.erase(geo);
        if (g_trackedGeo.erase(geo) == 0) return;
        g_trackedCount.store(g_trackedGeo.size(), std::memory_order_relaxed);
        if (g_deadGeoSet.insert(geo).second) {
            g_deadGeo.push_back(geo);
            // seq_cst, not release: this store and the g_resolvingGeometry
            // load below pair with BeginResolveGeometry's store/load in the
            // opposite order (Dekker). A release store could sit in the store
            // buffer past our load, and both sides would miss each other.
            g_deadPending.store(static_cast<uint32_t>(g_deadGeo.size()),
                                std::memory_order_seq_cst);
        }
    }
    g_lifetimeDeaths.fetch_add(1, std::memory_order_relaxed);
    // Marked dead first, then wait: a resolve that starts after the mark
    // sees it (BeginResolveGeometry) and skips; one that started before it
    // published g_resolvingGeometry before checking, so we see it here.
    if (g_resolvingGeometry.load(std::memory_order_seq_cst) == geo &&
        GetCurrentThreadId() != g_tickThreadId.load(std::memory_order_relaxed)) {
        g_lifetimeWaits.fetch_add(1, std::memory_order_relaxed);
        const ULONGLONG t0 = GetTickCount64();
        while (g_resolvingGeometry.load(std::memory_order_seq_cst) == geo) {
            if (GetTickCount64() - t0 > kResolveWaitCapMs) {
                g_lifetimeWaitTimeouts.fetch_add(1, std::memory_order_relaxed);
                break;
            }
            SwitchToThread();
        }
    }
}

void __fastcall DetourGeometryDtor(void* self) {
    if (self && g_config.engineLifetime) {
        OnGeometryDestroyed(self);
    }
    g_origGeometryDtor(self);
}

// Caller holds g_drawableMutex (lock order drawable -> death).
void TrackGeometryLocked(void* geo) {
    if (!geo || !g_lifetimeHooked.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lk(g_deathMutex);
    g_trackedGeo.insert(geo);
    g_trackedCount.store(g_trackedGeo.size(), std::memory_order_relaxed);
}

// Caller holds g_drawableMutex. True if `geo` was destroyed and Tick has not
// drained it yet: its address may already belong to a new object.
bool IsGeometryDeadPendingLocked(void* geo) {
    if (!geo || g_deadPending.load(std::memory_order_acquire) == 0) return false;
    std::lock_guard<std::mutex> lk(g_deathMutex);
    return g_deadGeoSet.count(geo) != 0;
}

// Render thread, around each resolver call. False = the geometry is already
// dead; do not resolve it.
bool BeginResolveGeometry(void* geo) {
    if (!geo || !g_lifetimeHooked.load(std::memory_order_relaxed)) return true;
    g_resolvingGeometry.store(geo, std::memory_order_seq_cst);
    bool dead = false;
    if (g_deadPending.load(std::memory_order_seq_cst) != 0) {
        std::lock_guard<std::mutex> lk(g_deathMutex);
        dead = g_deadGeoSet.count(geo) != 0;
    }
    if (dead) {
        g_resolvingGeometry.store(nullptr, std::memory_order_seq_cst);
        g_lifetimeSkippedResolves.fetch_add(1, std::memory_order_relaxed);
    }
    return !dead;
}

void EndResolveGeometry() {
    g_resolvingGeometry.store(nullptr, std::memory_order_seq_cst);
}

static int CallReleaseDrawableGuarded(uint64_t meshHash, unsigned long* outExceptionCode);
// [Culling] LodEngineResidency cell anchors (defined with the LOD residency,
// in the nested unnamed namespace opened there).
namespace {
void ForgetCellAnchorLocked(const SemanticCapture::DrawableState& st, PassKey key);
}

// Caller holds g_drawableMutex. Release one entry's Remix-side resources and
// erase it from the map and every side index. Shared by the death drain, the
// TTL loop and the VRAM-pressure pass.
std::unordered_map<PassKey, SemanticCapture::DrawableState>::iterator
EraseEntryLocked(std::unordered_map<PassKey, SemanticCapture::DrawableState>::iterator it,
                 const char* why) {
    SemanticCapture::DrawableState& st = it->second;
    // Not gated on submittedToRemix: a failed submit or replace clears it
    // (or re-arms a rebuild) while a drawable under meshHash can still be
    // live, and releasing a hash with no drawable is a no-op.
    if (st.meshHash != 0) {
        unsigned long excCode = 0;
        if (CallReleaseDrawableGuarded(st.meshHash, &excCode) != 0) {
            _MESSAGE("FO4RemixPlugin: [%s] CRASH CAUGHT in ReleaseDrawable "
                     "hash=0x%llX exception=0x%08lX -- continuing eviction; "
                     "Remix-side handles may leak",
                     why, (unsigned long long)st.meshHash, excCode);
        }
        // Merge-instanced extras share the base drawable's lifecycle.
        for (uint64_t xh : st.extraMeshHashes) {
            if (CallReleaseDrawableGuarded(xh, &excCode) != 0) {
                _MESSAGE("FO4RemixPlugin: [%s] CRASH CAUGHT in ReleaseDrawable "
                         "(instance extra) hash=0x%llX exception=0x%08lX",
                         why, (unsigned long long)xh, excCode);
            }
        }
    }
    if (g_lodChunkKeys.erase(it->first) != 0) {
        g_lodDestroyed.fetch_add(1, std::memory_order_relaxed);
        g_lodChunkListDirty = true;
    }
    ScanForgetLocked(it->first);
    ForgetCellAnchorLocked(st, it->first);
    g_skinnedKeys.erase(it->first);
    g_standInKeys.erase(it->first);
    g_unloadedParkedKeys.erase(it->first);
    g_viewModelKeys.erase(it->first);
    g_actorRigidKeys.erase(it->first);
    g_animAlphaKeys.erase(it->first);
    g_emissiveWatch.erase(it->first);
    if (g_effectKeys.erase(it->first) != 0 ||
        st.resolverKind == SemanticCapture::ResolverKind::Particles) {
        Effects::ForgetParticles(it->first);
    }
    // Free any DrawCapture watch keyed to this drawable: after this erase
    // nothing will ever poll it again, and a stranded upgrade-hunt watch
    // would pin a slot and keep the bind scan hot (cell-churn staleness).
    DrawCapture::Drop(it->first);
    // An async parse snapshotted for this entry must not reach the next
    // object that recycles the key.
    BsExtraction::ForgetMeshParse(it->first);
    SightEraseLocked(st.sightSlot);
    // g_trackedGeo is left alone: another entry may share the geometry, and
    // a stale address there only means its eventual death drains nothing.
    return g_drawableMap.erase(it);
}

// Render thread, top of Tick ([Materials] FaceGenRuntimeTextures). Heads whose
// runtime-generated face textures the engine finished since the last tick: a
// submitted one is re-resolved by the poll loop (its keys now carry the
// completion stamp), a pending one retries at once instead of waiting out its
// backoff. One pass over the map, only on ticks with finishes.
void DrainFaceGenFinished() {
    static std::vector<void*> s_finished;
    if (!BsExtraction::TakeFaceGenFinished(s_finished)) return;
    if (!g_config.faceGenRuntimeTextures) return;
    std::unordered_set<void*> geos(s_finished.begin(), s_finished.end());
    std::lock_guard<PerfLog::TimedMutex> lock(g_drawableMutex);
    uint32_t flagged = 0, retried = 0;
    for (auto& [key, st] : g_drawableMap) {
        if (!st.geometry || geos.count(st.geometry) == 0) continue;
        if (st.submittedToRemix) {
            st.faceGenRefreshPending = true;
            ScanMarkHotLocked(key);
            ++flagged;
        } else {
            st.resolveAttempts = 0;
            st.nextRetryFrame = 0;
            ++retried;
        }
    }
    static std::atomic<int> sLogs{0};
    if (sLogs.fetch_add(1, std::memory_order_relaxed) < 64) {
        _MESSAGE("FO4RemixPlugin: [FaceGenRT] %zu finished head geometr%s: %u submitted head(s) "
                 "queued for re-resolve, %u pending retried now",
                 geos.size(), geos.size() == 1 ? "y" : "ies", flagged, retried);
    }
}

// Render thread, top of Tick. Releases every entry whose geometry the engine
// destroyed since the last drain. One pass over the map per drain; drains
// only happen on frames with deaths.
void DrainDeadGeometry() {
    if (g_deadPending.load(std::memory_order_acquire) == 0) return;
    std::lock_guard<PerfLog::TimedMutex> lock(g_drawableMutex);
    std::unordered_set<void*> dead;
    {
        std::lock_guard<std::mutex> lk(g_deathMutex);
        dead.swap(g_deadGeoSet);
        g_deadGeo.clear();
        g_deadPending.store(0, std::memory_order_release);
    }
    // Both locks were taken in order and the entries are erased before
    // g_drawableMutex is released, so no fire can bind a re-used address to
    // an entry of the dead object in between.
    uint64_t evicted = 0;
    for (auto it = g_drawableMap.begin(); it != g_drawableMap.end();) {
        if (it->second.geometry && dead.count(it->second.geometry)) {
            it = EraseEntryLocked(it, "Lifetime");
            ++evicted;
        } else {
            ++it;
        }
    }
    g_lifetimeEvicted.fetch_add(evicted, std::memory_order_relaxed);
}

// SEH-guarded qword read for the live NiAVObject flags refresh: geometry
// pointers can go stale between the engine freeing an actor and the TTL
// sweep evicting the entry. POD-only locals (SEH + C++ unwinding conflict).
static bool PeekQwordGuarded(uintptr_t src, uint64_t* out) {
    __try {
        *out = *reinterpret_cast<const volatile uint64_t*>(src);
        return true;
    } __except (1) {
        return false;
    }
}

// SEH-guarded copy of a NiAVObject's m_name for the skinned-visibility
// diagnostic: g_skinnedKeys entries survive up to kTTLFrames after the
// actor's geometry is freed (despawn without a load screen), and the name
// walk dereferences both the object and its StringCache entry. POD-only
// locals (SEH + C++ unwinding conflict).
static bool PeekNameGuarded(void* geometry, char* out, size_t cap) {
    __try {
        const char* nm = static_cast<NiAVObject*>(geometry)->m_name.c_str();
        if (!nm) return false;
        size_t i = 0;
        for (; i + 1 < cap && nm[i]; ++i) out[i] = nm[i];
        out[i] = 0;
        return true;
    } __except (1) {
        return false;
    }
}

// ===========================================================================
// Redesign phase 7: residency from the engine's load state, not its draws.
// ===========================================================================
// "Stopped firing GetRenderPasses" means hidden OR culled OR occluded
// (previs); only the first may drop geometry from the ray-traced scene.
// These reads give the engine's own load/attach state instead.
// Fallout4.exe 1.11.191, static analysis 2026-09-22 (project from a
// byte-identical copy of the exe):
//   NiAVObject +0x28 parent, +0x108 flags: bit0 app-culled (SetAppCulled,
//     vfunc +0x168 = 0x1416C81A0; BSCullingProcess::Process 0x1417E1680
//     only reads it), bit14 kFlagTopFadeNode.
//   TopFadeNode +0x110 = owning TESObjectREFR*: TESObjectREFR::Set3D
//     (0x14050C5A0) stores it at 0x14050D1EB, zeroes it when 3D is unset.
//   TESObjectREFR +0x10 form flags (0x20 deleted, 0x800 disabled; tested as
//     & 0x820 at 0x1407CA0D0), +0xB8 parentCell (F4SE STATIC_ASSERT),
//     +0xF0 loadedData -> +0x08 root node (Get3D 0x14050D9D0).
//   TESObjectCELL +0x44 u8 cellState: 8 = attached (set at the end of
//     0x1404D00B0; the engine's LOD code tests == 8).
namespace {
constexpr uint64_t  kNiFlagAppCulled       = 1ull;
constexpr uint64_t  kNiFlagTopFadeNode     = 1ull << 14;
constexpr uintptr_t kOffNiParent           = Layout::NiAVObject::kParent;
constexpr uintptr_t kOffNiFlags            = Layout::NiAVObject::kFlags;
constexpr uintptr_t kOffWorldPos           = Layout::NiAVObject::kWorldTranslate;
constexpr uintptr_t kOffFadeNodeOwner      = Layout::BSFadeNode::kOwnerRef;
constexpr uintptr_t kOffRefrFormFlags      = Layout::TESForm::kFormFlags;
constexpr uintptr_t kOffRefrParentCell     = Layout::TESObjectREFR::kParentCell;
constexpr uintptr_t kOffRefrLoadedData     = Layout::TESObjectREFR::kLoadedData;
constexpr uintptr_t kOffLoadedRoot         = Layout::LoadedData::kRootNode;
constexpr uintptr_t kOffCellState          = Layout::TESObjectCELL::kCellState;
constexpr uint8_t   kCellStateAttached     = 8;
constexpr uint64_t  kFormDisabledOrDeleted = 0x820;

enum : uint8_t { kResUnknown = 0, kResResident = 1, kResGone = 2 };

// Why ClassifySkinnedOwner said kResGone. Disabled/deleted and unloaded 3D
// are the engine removing the object; a detached cell is the engine
// unloading its area; app-cull on the path is a hide that the engine also
// uses for view culling (interior LOD roots, the per-cell visibility table),
// so it does not prove the object left the scene.
enum : uint8_t {
    kGoneNone = 0, kGoneDisabled = 1, kGoneUnloaded3D = 2, kGoneAppCulled = 3, kGoneCellDetached = 4,
};

// A skinned part counts as drawn within this many frames (OnFrame's
// kSkinnedStaleAgeFrames and Tick's bone-read skip use the same 4).
constexpr uint64_t kResidencyDrawnAge = 4;

std::atomic<uint64_t> g_resOwnerFlips{0};   // engineResidency changes
std::atomic<uint64_t> g_resPartFlips{0};    // held hidden/shown verdict changes
std::atomic<uint64_t> g_resHeldStale{0};    // stale parts kept by engine state
std::atomic<uint64_t> g_resDropped{0};      // stale parts dropped: owner gone
std::atomic<uint64_t> g_resResident{0};     // last refresh: resident parts
std::atomic<uint64_t> g_resGone{0};         // last refresh: gone parts
std::atomic<uint64_t> g_resUnknown{0};      // last refresh: unknown parts

// Classifies a skinned leaf by its owning reference. POD-only (the peeks
// are SEH-guarded; engine pointers can be mid-teardown).
uint8_t ClassifySkinnedOwner(uintptr_t leaf, uintptr_t player, uintptr_t* outOwner,
                             uint8_t* outGone = nullptr) {
    *outOwner = 0;
    uint8_t goneScratch = kGoneNone;
    uint8_t& gone = outGone ? *outGone : goneScratch;
    gone = kGoneNone;
    uintptr_t node = leaf;
    uintptr_t fade = 0;
    uint64_t  refr = 0;
    bool pathCulled = false;
    for (int hop = 0; hop < 48 && node; ++hop) {
        uint64_t fl = 0;
        if (!PeekQwordGuarded(node + kOffNiFlags, &fl)) return kResUnknown;
        if (fl & kNiFlagAppCulled) pathCulled = true;
        if (fl & kNiFlagTopFadeNode) {
            uint64_t owner = 0;
            if (!PeekQwordGuarded(node + kOffFadeNodeOwner, &owner)) return kResUnknown;
            if (owner) { fade = node; refr = owner; break; }
        }
        uint64_t parent = 0;
        if (!PeekQwordGuarded(node + kOffNiParent, &parent)) return kResUnknown;
        node = static_cast<uintptr_t>(parent);
    }
    if (!refr) return kResUnknown;       // detached part or no refr root
    *outOwner = static_cast<uintptr_t>(refr);
    if (static_cast<uintptr_t>(refr) == player) return kResUnknown;  // 1P/3P body: stale logic
    uint64_t formFlags = 0, loaded = 0, root = 0, cell = 0;
    if (!PeekQwordGuarded(refr + kOffRefrFormFlags, &formFlags)) return kResUnknown;
    if (formFlags & kFormDisabledOrDeleted) { gone = kGoneDisabled; return kResGone; }
    if (!PeekQwordGuarded(refr + kOffRefrLoadedData, &loaded)) return kResUnknown;
    if (!loaded) { gone = kGoneUnloaded3D; return kResGone; }  // 3D unloaded
    if (!PeekQwordGuarded(loaded + kOffLoadedRoot, &root)) return kResUnknown;
    if (!root) { gone = kGoneUnloaded3D; return kResGone; }
    if (static_cast<uintptr_t>(root) != fade) return kResUnknown;  // not the refr's own root
    if (pathCulled) { gone = kGoneAppCulled; return kResGone; }  // hide on the part or the actor
    if (!PeekQwordGuarded(refr + kOffRefrParentCell, &cell) || !cell) return kResUnknown;
    uint64_t cellWord = 0;
    if (!PeekQwordGuarded(cell + kOffCellState, &cellWord)) return kResUnknown;
    if (static_cast<uint8_t>(cellWord & 0xFF) == kCellStateAttached) return kResResident;
    gone = kGoneCellDetached;
    return kResGone;
}

// Tick (game thread), g_drawableMutex held. Refreshes engineResidency for
// every skinned part and, per owner that is drawn this frame, each part's
// held hidden verdict.
void RefreshSkinnedResidencyLocked(uint64_t currentFrame) {
    if (!g_config.skinnedResidencyFromEngine) {
        for (const PassKey key : g_skinnedKeys) {
            auto it = g_drawableMap.find(key);
            if (it == g_drawableMap.end()) continue;
            it->second.engineResidency     = kResUnknown;
            it->second.residencyOwner      = 0;
            it->second.residencyHeldHidden = false;
        }
        return;
    }
    const uintptr_t player = BsExtraction::GetPlayerRefPtr();
    static std::unordered_map<uintptr_t, uint64_t> s_ownerNewestSeen;
    s_ownerNewestSeen.clear();
    uint64_t flips = 0, resident = 0, gone = 0, unknown = 0;
    for (const PassKey key : g_skinnedKeys) {
        auto it = g_drawableMap.find(key);
        if (it == g_drawableMap.end()) continue;
        SemanticCapture::DrawableState& st = it->second;
        uintptr_t owner = 0;
        uint8_t res = kResUnknown;
        // View-model parts keep their own (1st-person) handling.
        if (st.geometry && !st.isViewModel && !IsGeometryDeadPendingLocked(st.geometry)) {
            res = ClassifySkinnedOwner(reinterpret_cast<uintptr_t>(st.geometry), player, &owner);
        }
        if (res != st.engineResidency) ++flips;
        if (res != kResResident) st.residencyHeldHidden = false;
        st.engineResidency = res;
        st.residencyOwner  = owner;
        if (res == kResResident) {
            ++resident;
            uint64_t& newest = s_ownerNewestSeen[owner];
            newest = (std::max)(newest, SeenFrame(st));
        } else if (res == kResGone) {
            ++gone;
        } else {
            ++unknown;
        }
    }
    uint64_t partFlips = 0;
    for (const PassKey key : g_skinnedKeys) {
        auto it = g_drawableMap.find(key);
        if (it == g_drawableMap.end()) continue;
        SemanticCapture::DrawableState& st = it->second;
        if (st.engineResidency != kResResident) continue;
        auto oIt = s_ownerNewestSeen.find(st.residencyOwner);
        if (oIt == s_ownerNewestSeen.end()) continue;
        const uint64_t ownerAge = currentFrame > oIt->second ? currentFrame - oIt->second : 0;
        if (ownerAge > kResidencyDrawnAge) continue;  // actor culled/occluded: hold
        const uint64_t seen = SeenFrame(st);
        const uint64_t age  = currentFrame > seen ? currentFrame - seen : 0;
        const bool hidden = age > kResidencyDrawnAge;  // actor drawn, this part not
        if (hidden != st.residencyHeldHidden) ++partFlips;
        st.residencyHeldHidden = hidden;
    }
    g_resOwnerFlips.fetch_add(flips, std::memory_order_relaxed);
    g_resPartFlips.fetch_add(partFlips, std::memory_order_relaxed);
    g_resResident.store(resident, std::memory_order_relaxed);
    g_resGone.store(gone, std::memory_order_relaxed);
    g_resUnknown.store(unknown, std::memory_order_relaxed);
}
// ---- LOD chunks ([Culling] LodChunkResidencyFromEngine) ----
// How the engine hides worldspace LOD (static analysis, same build):
//   - Level switches attach/detach whole chunk nodes: terrain upgrade/
//     downgrade (BGSQueuedTerrainUpgrade 0x1407DC830 / Downgrade
//     0x1407DCA70) detach the "chunk" node (0x1407D0730: its +0x28 parent
//     goes null); object-LOD blocks detach their root (0x1407C2A10).
//   - Object LOD hides per cell by BSSubIndexTriShape segment once the cell
//     is attached (state 8) and its fade-in deadline passed (0x1407DB1B0).
//     The leaf stays attached, not app-culled, and GetRenderPasses still
//     fires for it; only its draw (0x14221B310) is skipped when no segment
//     is left. So the draw-based stale filter never saw this hide.
//   - Object-LOD leaves with "ToggleRefID" extra data are app-culled from
//     their enable parent (0x1407C2F60): a gameplay toggle.
//   - App-cull on the terrain leaf and the object block root comes from the
//     precomputed per-cell visibility table (0x1407D0BD0 / 0x1407D9FF0), i.e.
//     occlusion from the player's cell: ignored here on purpose.
//   - Interiors (and worldspaces without LOD) app-cull the two LOD roots
//     (*0x14325E0C8 terrain, *0x14325E0D0 objects; 0x1407D7A80 /
//     0x1407D8BD0) and leave the chunks alive.
//   - Terrain under loaded cells is not hidden at all (dropped in the vertex
//     shader, inferred), so the loaded grid is computed here: TES
//     (*0x1432D2048) +0x48/+0x4C s32 centre cell (0x7FFFFFFF = none),
//     uGridsToLoad u32 at 0x142ED2680, rectangle minX = cx - (g >> 1) ..
//     minX + g - 1 (as 0x1407D9A50), GridCellArray (TES+0x18) +0x10 dim,
//     +0x18 flat TESObjectCELL* array; a cell counts once state == 8.
struct ChunkResidencyStats {
    uint64_t hidden = 0, detached = 0, toggled = 0, segHidden = 0, gridCovered = 0,
             lodRootHidden = 0, unknownSeg = 0, appCulled = 0, heldForReplacement = 0,
             segRefresh = 0, partialSeg = 0, loadedArea = 0, loadedAreaCut = 0,
             interior = 0, moved = 0;
};
std::atomic<uint64_t> g_chunkFlips{0};          // debounced verdict changes
std::atomic<uint64_t> g_chunkRawSuppressed{0};  // raw changes undone inside the hysteresis
std::atomic<uint64_t> g_lodSeeded{0};           // entries created by the LOD tree walk
ChunkResidencyStats   g_chunkStats;             // last refresh (g_drawableMutex)

GameAddr::Global<uintptr_t> s_terrainLodRoot(GameAddr::TerrainLodRoot);
GameAddr::Global<uintptr_t> s_objectLodRoot(GameAddr::ObjectLodRoot);
GameAddr::Global<uintptr_t> s_tesSingleton(GameAddr::TESSingleton);
GameAddr::Global<uint32_t>  s_uGridsToLoad(GameAddr::uGridsToLoad);
// Per-level roots (Terrain_GetLevelRoot 0x1407D7200 / Objects_GetLevelRoot
// 0x1407D7240): levels 4/8/16/32 at consecutive qwords.
GameAddr::Global<uintptr_t> s_terrainLevelRoots(GameAddr::TerrainLevelRoots);
GameAddr::Global<uintptr_t> s_objectLevelRoots(GameAddr::ObjectLevelRoots);
// "WaterLOD": parent of every terrain chunk's LOD "Water" node (TES+0x30).
GameAddr::Global<uintptr_t> s_waterLodRoot(GameAddr::WaterLodRoot);

// Why the engine hides a chunk ([Culling] LodEngineResidency).
enum LodHideReason : uint8_t {
    kLodShown = 0, kLodRootHidden, kLodAppCulled, kLodDetached, kLodToggled,
    kLodSegHidden, kLodGridCovered, kLodLoadedArea,
    kLodInterior,  // [Culling] InteriorHidesLod: the player is in an interior
};

// layout/bs_sub_index_tri_shape.h
constexpr uintptr_t kOffSegData      = Layout::BSSubIndexTriShape::kSegData;
constexpr uintptr_t kOffDynSegData   = Layout::BSSubIndexTriShape::kDynSegData;
constexpr uintptr_t kOffSegIndexMap  = Layout::BSSubIndexTriShape::SegmentData::kIndexMap;
constexpr uintptr_t kOffSegRecords   = Layout::BSSubIndexTriShape::SegmentData::kRecords;
constexpr uintptr_t kOffSegTopCount  = Layout::BSSubIndexTriShape::SegmentData::kTopCount;
constexpr uintptr_t kOffSegTotal     = Layout::BSSubIndexTriShape::SegmentData::kTotal;
constexpr uintptr_t kOffSegUnsegmented = Layout::BSSubIndexTriShape::SegmentData::kUnsegmented;
constexpr uint32_t  kSegRecordSize   = Layout::BSSubIndexTriShape::SegmentData::kRecordSize;

bool PeekDwordGuarded(uintptr_t src, uint32_t* out) {
    uint64_t q = 0;
    if (!PeekQwordGuarded(src, &q)) return false;
    *out = static_cast<uint32_t>(q & 0xFFFFFFFFu);
    return true;
}

// 1 = every non-empty top-level segment of this object-LOD leaf is hidden
// (the engine hid every cell it covers), 0 = something is shown or it is
// not segmented, -1 = unreadable.
int ObjectLodSegmentsAllHidden(uintptr_t leaf) {
    uint64_t seg = 0;
    if (!PeekQwordGuarded(leaf + kOffSegData, &seg)) return -1;
    if (!seg) return 0;
    uint64_t w = 0;
    if (!PeekQwordGuarded(seg + kOffSegUnsegmented, &w)) return -1;
    if (w & 0xFF) return 0;  // drawn as one range, segments ignored
    uint32_t top = 0, total = 0;
    uint64_t recs = 0, map = 0, mapArr = 0;
    if (!PeekDwordGuarded(seg + kOffSegTopCount, &top) ||
        !PeekDwordGuarded(seg + kOffSegTotal, &total) ||
        !PeekQwordGuarded(seg + kOffSegRecords, &recs) ||
        !PeekQwordGuarded(seg + kOffSegIndexMap, &map)) return -1;
    if (top == 0 || !recs || top > 4096 || total > 65536 || top > total) return top == 0 ? 0 : -1;
    if (map && !PeekQwordGuarded(map + 0x18, &mapArr)) return -1;
    bool anyNonEmpty = false;
    for (uint32_t i = 0; i < top; ++i) {
        uint32_t r = i;
        if (map) {
            if (!mapArr || !PeekDwordGuarded(mapArr + 4ull * i, &r)) return -1;
            if (r >= total) return -1;
        }
        const uintptr_t R = static_cast<uintptr_t>(recs) + static_cast<uintptr_t>(r) * kSegRecordSize;
        uint32_t numTris = 0, hideWord = 0;
        if (!PeekDwordGuarded(R + 0x04, &numTris) || !PeekDwordGuarded(R + 0x10, &hideWord))
            return -1;
        if (numTris == 0) continue;
        anyNonEmpty = true;
        if ((hideWord & 0xFF) == 0) return 0;  // a shown segment
    }
    return anyNonEmpty ? 1 : 0;
}

// Full per-cell state of an object-LOD leaf ([Culling] LodEngineResidency):
// same walk, over every top-level segment. Returns as above (1 all hidden,
// 0 not, -1 unreadable); *sig = signature of the hidden non-empty segments
// (0 = none hidden); `visible` (optional) gets the shown ones' index ranges
// (firstIndex in index-buffer units, triangle count).
int ObjectLodSegmentState(uintptr_t leaf, uint64_t* sig,
                          std::vector<std::pair<uint32_t, uint32_t>>* visible) {
    *sig = 0;
    uint64_t seg = 0;
    if (!PeekQwordGuarded(leaf + kOffSegData, &seg)) return -1;
    if (!seg) return 0;
    uint64_t w = 0;
    if (!PeekQwordGuarded(seg + kOffSegUnsegmented, &w)) return -1;
    if (w & 0xFF) return 0;
    uint32_t top = 0, total = 0;
    uint64_t recs = 0, map = 0, mapArr = 0;
    if (!PeekDwordGuarded(seg + kOffSegTopCount, &top) ||
        !PeekDwordGuarded(seg + kOffSegTotal, &total) ||
        !PeekQwordGuarded(seg + kOffSegRecords, &recs) ||
        !PeekQwordGuarded(seg + kOffSegIndexMap, &map)) return -1;
    if (top == 0 || !recs || top > 4096 || total > 65536 || top > total) return top == 0 ? 0 : -1;
    if (map && !PeekQwordGuarded(map + 0x18, &mapArr)) return -1;
    bool anyNonEmpty = false, anyShown = false;
    uint64_t h = 0xCBF29CE484222325ULL;
    bool anyHidden = false;
    uint64_t hiddenCount = 0;
    for (uint32_t i = 0; i < top; ++i) {
        uint32_t r = i;
        if (map) {
            if (!mapArr || !PeekDwordGuarded(mapArr + 4ull * i, &r)) return -1;
            if (r >= total) return -1;
        }
        const uintptr_t R = static_cast<uintptr_t>(recs) + static_cast<uintptr_t>(r) * kSegRecordSize;
        uint32_t first = 0, numTris = 0, hideWord = 0;
        if (!PeekDwordGuarded(R + 0x00, &first) || !PeekDwordGuarded(R + 0x04, &numTris) ||
            !PeekDwordGuarded(R + 0x10, &hideWord))
            return -1;
        if (numTris == 0) continue;
        anyNonEmpty = true;
        if ((hideWord & 0xFF) == 0) {
            anyShown = true;
            if (visible) visible->emplace_back(first, numTris);
        } else {
            anyHidden = true;
            ++hiddenCount;
            h ^= i + 1;
            h *= 0x100000001B3ULL;
        }
    }
    // Top 16 bits: the hidden count (SegHiddenCount), so a caller can tell
    // more hidden from fewer; the rest identifies the set.
    if (anyHidden) *sig = (h & 0x0000FFFFFFFFFFFFULL) | ((hiddenCount & 0xFFFF) << 48);
    return (anyNonEmpty && !anyShown) ? 1 : 0;
}

// Loaded-grid rectangle in Beth units, valid only when every grid cell is
// attached (state 8). Refreshed once per Tick.
struct LoadedGrid {
    bool  valid = false;
    float minX = 0, minY = 0, maxX = 0, maxY = 0;
};
LoadedGrid g_loadedGrid;
uintptr_t g_lastWorldspace = 0;     // TES+0xD8 (see CheckWorldspaceLocked)
uint32_t  g_worldspaceFormId = 0;
uintptr_t g_lastInteriorCell = 0;   // TES+0x58, 0 outside (see CheckWorldspaceLocked)
bool      g_worldStateKnown = false;  // the two above have been read once
bool      g_inInterior = false;     // refreshed each Tick by CheckWorldspaceLocked
uint64_t  g_worldEpoch = 0;         // bumped on every worldspace / interior change

LoadedGrid ReadLoadedGrid() {
    LoadedGrid g;
    uintptr_t* ppTes = reinterpret_cast<uintptr_t*>(s_tesSingleton.GetPtr());
    if (!ppTes || !*ppTes) return g;
    const uintptr_t tes = *ppTes;
    uint32_t cx = 0, cy = 0;
    uint64_t interiorCell = 0;
    if (!PeekDwordGuarded(tes + Layout::TES::kCenterCellX, &cx) || !PeekDwordGuarded(tes + Layout::TES::kCenterCellY, &cy) ||
        !PeekQwordGuarded(tes + Layout::TES::kInteriorCell, &interiorCell)) return g;
    if (interiorCell || cx == 0x7FFFFFFFu || cy == 0x7FFFFFFFu) return g;
    uint32_t grids = 0;
    if (!PeekDwordGuarded(reinterpret_cast<uintptr_t>(s_uGridsToLoad.GetPtr()), &grids)) return g;
    if (grids < 3 || grids > 11) return g;
    // Every grid cell attached, else nothing counts as covered yet.
    uint64_t gridArr = 0, cells = 0;
    uint32_t dim = 0;
    if (!PeekQwordGuarded(tes + Layout::TES::kGridCells, &gridArr) || !gridArr ||
        !PeekDwordGuarded(gridArr + 0x10, &dim) || dim != grids ||
        !PeekQwordGuarded(gridArr + 0x18, &cells) || !cells) return g;
    for (uint32_t i = 0; i < dim * dim; ++i) {
        uint64_t cell = 0, stateWord = 0;
        if (!PeekQwordGuarded(cells + 8ull * i, &cell) || !cell) return g;
        if (!PeekQwordGuarded(cell + kOffCellState, &stateWord)) return g;
        if (static_cast<uint8_t>(stateWord & 0xFF) != kCellStateAttached) return g;
    }
    const int32_t minCX = static_cast<int32_t>(cx) - static_cast<int32_t>(grids >> 1);
    const int32_t minCY = static_cast<int32_t>(cy) - static_cast<int32_t>(grids >> 1);
    constexpr float kCell = 4096.0f;
    g.minX = minCX * kCell;
    g.minY = minCY * kCell;
    g.maxX = (minCX + static_cast<int32_t>(grids)) * kCell;
    g.maxY = (minCY + static_cast<int32_t>(grids)) * kCell;
    // The LOD-land shader's margin (see ReadLodLandDropRect).
    constexpr float kShaderMargin = 15.0f;
    g.minX += kShaderMargin; g.minY += kShaderMargin;
    g.maxX -= kShaderMargin; g.maxY -= kShaderMargin;
    g.valid = true;
    return g;
}

// The engine's own LOD-land drop rectangle (kb.h follow-up 2026-09-23):
// Shader_SetHighDetailRange 0x14217BB70 writes float4 {centreX, centreY,
// halfX, halfY} (world units) to 0x143E475E4 from the terrain update, and
// the LODLand vertex shader drops every vertex within half - 15 of the
// centre; 0x1408358E0 zeroes it (interiors, other worldspaces). That is the
// exact area whose LOD land the engine does not show, so it is read first;
// the grid computation above is the fallback when it is unreadable, zero or
// not sane. Zero is never read as "covers nothing" on its own: in interiors
// the LOD roots are app-culled and every chunk is hidden by that anyway.
GameAddr::Global<float> s_lodLandDropRect(GameAddr::LodLandDropRect);
uint64_t g_dropRectFromEngine = 0, g_dropRectFallback = 0;  // cumulative counts

LoadedGrid ReadLodLandDropRectInner();
LoadedGrid ReadLodLandDropRect() {
    // One log line whenever the source changes (engine global <-> fallback).
    static int s_lastSource = -1;
    const uint64_t before = g_dropRectFromEngine;
    LoadedGrid g = ReadLodLandDropRectInner();
    const int source = g_dropRectFromEngine != before ? 1 : 0;
    if (source != s_lastSource) {
        s_lastSource = source;
        _MESSAGE("FO4RemixPlugin: [LodResidency] LOD-land drop rect from %s: valid=%d "
                 "x[%.0f..%.0f] y[%.0f..%.0f]",
                 source ? "engine (0x143E475E4)" : "grid fallback", g.valid ? 1 : 0,
                 g.minX, g.maxX, g.minY, g.maxY);
    }
    return g;
}

LoadedGrid ReadLodLandDropRectInner() {
    LoadedGrid g;
    const uintptr_t p = reinterpret_cast<uintptr_t>(s_lodLandDropRect.GetPtr());
    uint64_t a = 0, b = 0;
    if (p && PeekQwordGuarded(p, &a) && PeekQwordGuarded(p + 8, &b)) {
        float v[4];
        std::memcpy(&v[0], &a, 8);
        std::memcpy(&v[2], &b, 8);
        constexpr float kShaderMargin = 15.0f;
        const bool sane = std::isfinite(v[0]) && std::isfinite(v[1]) &&
                          std::isfinite(v[2]) && std::isfinite(v[3]) &&
                          std::fabs(v[0]) < 4.0e6f && std::fabs(v[1]) < 4.0e6f &&
                          v[2] >= 4096.0f && v[2] <= 4096.0f * 16.0f &&
                          v[3] >= 4096.0f && v[3] <= 4096.0f * 16.0f;
        if (sane) {
            g.minX = v[0] - (v[2] - kShaderMargin);
            g.maxX = v[0] + (v[2] - kShaderMargin);
            g.minY = v[1] - (v[3] - kShaderMargin);
            g.maxY = v[1] + (v[3] - kShaderMargin);
            g.valid = true;
            ++g_dropRectFromEngine;
            return g;
        }
    }
    ++g_dropRectFallback;
    return ReadLoadedGrid();
}

// The chunk's whole footprint lies inside the LOD-land drop rectangle (its
// land is drawn at full detail). The rectangle is the shader's, 15 units in
// from the cell borders, so the chunk's border vertices sit just outside
// it: the tolerance covers that and float origins.
bool TerrainFootprintAttached(float originX, float originY, float extent) {
    if (!g_loadedGrid.valid) return false;
    constexpr float kEps = 64.0f + 15.0f;
    return originX >= g_loadedGrid.minX - kEps && originY >= g_loadedGrid.minY - kEps &&
           originX + extent <= g_loadedGrid.maxX + kEps &&
           originY + extent <= g_loadedGrid.maxY + kEps;
}

// Partial overlap of a terrain chunk with the attached grid: signature of
// the cut (top 16 bits = overlapped cell count, so more covered compares
// greater; 0 = no cut) and the grid rect. See SemanticCapture::TerrainLodCut.
uint64_t TerrainCutSignature(float originX, float originY, float extent, float rect[4]) {
    if (!g_loadedGrid.valid || !(extent > 0.0f)) return 0;
    const float x0 = (std::max)(originX, g_loadedGrid.minX);
    const float y0 = (std::max)(originY, g_loadedGrid.minY);
    const float x1 = (std::min)(originX + extent, g_loadedGrid.maxX);
    const float y1 = (std::min)(originY + extent, g_loadedGrid.maxY);
    if (!(x1 > x0 + 1.0f && y1 > y0 + 1.0f)) return 0;  // no overlap
    rect[0] = g_loadedGrid.minX; rect[1] = g_loadedGrid.minY;
    rect[2] = g_loadedGrid.maxX; rect[3] = g_loadedGrid.maxY;
    const uint64_t cells = (uint64_t)(((x1 - x0) / 4096.0f) + 0.5f) *
                           (uint64_t)(((y1 - y0) / 4096.0f) + 0.5f);
    uint64_t h = 0xCBF29CE484222325ULL;
    for (int i = 0; i < 4; ++i) {
        const int32_t v = static_cast<int32_t>(rect[i]);
        h ^= static_cast<uint32_t>(v);
        h *= 0x100000001B3ULL;
    }
    return (h & 0x0000FFFFFFFFFFFFULL) | ((cells & 0xFFFF) << 48) | (1ULL << 47);
}

bool LodRootAppCulled(const GameAddr::Global<uintptr_t>& root, bool* known) {
    uintptr_t* pp = reinterpret_cast<uintptr_t*>(root.GetPtr());
    uint64_t fl = 0;
    if (!pp || !*pp || !PeekQwordGuarded(*pp + kOffNiFlags, &fl)) { *known = false; return false; }
    *known = true;
    return (fl & kNiFlagAppCulled) != 0;
}

// Raw engine verdict for one chunk: true = the engine does not show it.
bool ChunkEngineHiddenRaw(const SemanticCapture::DrawableState& st, bool terrainRootCulled,
                          bool objectRootCulled, ChunkResidencyStats& s) {
    const uintptr_t leaf = reinterpret_cast<uintptr_t>(st.geometry);
    if ((st.chunkKind == 1 && terrainRootCulled) || (st.chunkKind == 2 && objectRootCulled)) {
        ++s.lodRootHidden;  // interior / no LOD in this worldspace
        return true;
    }
    // Still attached to the LOD tree as first seen: leaf -> parent1 ->
    // parent2 -> (level node), unchanged and non-null.
    uint64_t p1 = 0, p2 = 0, p3 = 0;
    if (!PeekQwordGuarded(leaf + kOffNiParent, &p1)) return st.chunkRawHidden;
    if (!p1 || reinterpret_cast<void*>(p1) != st.parent1) { ++s.detached; return true; }
    if (!PeekQwordGuarded(p1 + kOffNiParent, &p2)) return st.chunkRawHidden;
    if (!p2 || reinterpret_cast<void*>(p2) != st.parent2) { ++s.detached; return true; }
    if (!PeekQwordGuarded(p2 + kOffNiParent, &p3)) return st.chunkRawHidden;
    if (!p3) { ++s.detached; return true; }
    if (st.chunkKind == 2) {
        uint64_t fl = 0;
        if (PeekQwordGuarded(leaf + kOffNiFlags, &fl) && (fl & kNiFlagAppCulled)) {
            ++s.toggled;
            return true;
        }
        const int seg = ObjectLodSegmentsAllHidden(leaf);
        if (seg > 0) { ++s.segHidden; return true; }
        if (seg < 0) ++s.unknownSeg;
    } else if (st.chunkKind == 1 && st.chunkExtent > 0.0f) {
        if (TerrainFootprintAttached(st.chunkOriginX, st.chunkOriginY, st.chunkExtent)) {
            ++s.gridCovered;
            return true;
        }
    }
    return false;
}

// ---- [Culling] LodEngineResidency (2026-09-23) ----
// The LOD roots every chunk hangs under: the terrain and object LOD roots,
// their four level roots each, and the TES LOD root. A chunk whose parent
// chain ends (parent null) without passing one of them is detached from the
// LOD tree (level switch, block detach); an app-cull bit anywhere on the
// chain, the roots included, is the engine hiding it (interior / no-LOD
// worldspace on the roots, the per-cell visibility table on the terrain
// leaf and the object block root, ToggleRefID enable parents on object
// leaves). Refreshed once per Tick.
//
// LOD water (2026-09-27): the terrain chunks' "Water" nodes do NOT hang under
// the terrain LOD tree. They are attached under one "WaterLOD" NiNode
// (*0x1432D2000, TES+0x30; created at 0x140C329C1 and attached as a child of
// *0x1432D1FF0, the world root, at 0x140C32A41), so leaf -> "Water" ->
// "WaterLOD" -> world root never passes a terrain root and every LOD water
// shape read as "detached": hidden, so no distant water was ever drawn. The
// WaterLOD node is a root here too.
struct LodRoots {
    uintptr_t node[12] = {};
    int       count    = 0;
    uintptr_t terrain  = 0, objects = 0;
    bool Has(uintptr_t n) const {
        for (int i = 0; i < count; ++i) if (node[i] == n) return true;
        return false;
    }
    bool IsTop(uintptr_t n) const { return n == terrain || n == objects; }
};

LodRoots ReadLodRoots() {
    LodRoots r;
    auto add = [&r](uintptr_t n) { if (n && r.count < 12 && !r.Has(n)) r.node[r.count++] = n; };
    auto read = [](void* p) -> uintptr_t {
        uint64_t v = 0;
        return (p && PeekQwordGuarded(reinterpret_cast<uintptr_t>(p), &v)) ? static_cast<uintptr_t>(v) : 0;
    };
    r.terrain = read(s_terrainLodRoot.GetPtr());
    r.objects = read(s_objectLodRoot.GetPtr());
    add(r.terrain);
    add(r.objects);
    uintptr_t tl = reinterpret_cast<uintptr_t>(s_terrainLevelRoots.GetPtr());
    uintptr_t ol = reinterpret_cast<uintptr_t>(s_objectLevelRoots.GetPtr());
    for (int i = 0; i < 4; ++i) {
        if (tl) add(read(reinterpret_cast<void*>(tl + 8ull * i)));
        if (ol) add(read(reinterpret_cast<void*>(ol + 8ull * i)));
    }
    const uintptr_t tes = read(s_tesSingleton.GetPtr());
    if (tes) add(read(reinterpret_cast<void*>(tes + Layout::TES::kLodRootNode)));
    add(read(s_waterLodRoot.GetPtr()));  // "WaterLOD" (see above)
    return r;
}

bool g_lodRootsTrusted = false;  // some chunk's chain has passed a LOD root

// Walk leaf -> top. False = unreadable (keep the last verdict).
struct LodChainRead {
    bool reachedLod   = false;  // passed a LOD root
    bool culled       = false;  // app-cull bit somewhere on the chain
    bool culledAtRoot = false;  // ... on a LOD root or above it
    bool leafCulled   = false;  // ... on the leaf itself
};
bool ReadLodChain(uintptr_t leaf, const LodRoots& roots, LodChainRead* out) {
    uintptr_t node = leaf;
    bool aboveRoot = false;
    for (int hop = 0; hop < 32 && node; ++hop) {
        uint64_t fl = 0, parent = 0;
        if (!PeekQwordGuarded(node + kOffNiFlags, &fl) ||
            !PeekQwordGuarded(node + kOffNiParent, &parent)) return false;
        if (roots.Has(node)) { out->reachedLod = true; aboveRoot = true; }
        if (fl & kNiFlagAppCulled) {
            out->culled = true;
            if (aboveRoot) out->culledAtRoot = true;
            if (hop == 0) out->leafCulled = true;
        }
        node = static_cast<uintptr_t>(parent);
    }
    return node == 0;  // no top within 32 hops (a cycle mid-update): unreadable
}

// Raw engine verdict with its reason ([Culling] LodEngineResidency). True =
// the engine does not show the chunk. Unreadable: the last raw verdict.
// ---- Loaded-area cut ([Culling] LodCoverLoadedArea) ----
// Object LOD that the engine draws over loaded cells without hiding any of
// its per-cell segments (child worldspaces never hide them) sits on top of
// the full-detail objects there. In raster it is buried in them; a path
// tracer shows it. The Remix mesh of such a block leaves out the triangles
// whose world-XY centroid lies inside the loaded-area rectangle
// (g_loadedGrid), and a block whose bound lies wholly inside it is hidden.
// A block with some segment hidden is the engine's own per-cell cover and
// follows its segments instead.
//
// g_loadedGrid is the engine's LOD-land drop rectangle while that is fresh.
// Where the engine publishes none, or a stale one, while cells are attached,
// cover mode (g_coverMode) puts the loaded cell area itself there: TES
// centre +- uGridsToLoad/2 cells, once any cell of the grid is attached.
// Terrain LOD then follows the same rectangle (hidden when inside, cut when
// partly inside).
bool g_coverMode = false;

bool ReadGridRectAnyAttached(LoadedGrid* out) {
    *out = LoadedGrid{};
    uintptr_t* ppTes = reinterpret_cast<uintptr_t*>(s_tesSingleton.GetPtr());
    if (!ppTes || !*ppTes) return false;
    const uintptr_t tes = *ppTes;
    uint32_t cx = 0, cy = 0;
    uint64_t interiorCell = 0;
    if (!PeekDwordGuarded(tes + Layout::TES::kCenterCellX, &cx) || !PeekDwordGuarded(tes + Layout::TES::kCenterCellY, &cy) ||
        !PeekQwordGuarded(tes + Layout::TES::kInteriorCell, &interiorCell)) return false;
    if (interiorCell || cx == 0x7FFFFFFFu || cy == 0x7FFFFFFFu) return false;
    uint32_t grids = 0;
    if (!PeekDwordGuarded(reinterpret_cast<uintptr_t>(s_uGridsToLoad.GetPtr()), &grids)) return false;
    if (grids < 3 || grids > 11) return false;
    uint64_t gridArr = 0, cells = 0;
    uint32_t dim = 0;
    if (!PeekQwordGuarded(tes + Layout::TES::kGridCells, &gridArr) || !gridArr ||
        !PeekDwordGuarded(gridArr + 0x10, &dim) || dim != grids ||
        !PeekQwordGuarded(gridArr + 0x18, &cells) || !cells) return false;
    bool any = false;
    for (uint32_t i = 0; i < dim * dim && !any; ++i) {
        uint64_t cell = 0, stateWord = 0;
        if (!PeekQwordGuarded(cells + 8ull * i, &cell) || !cell) continue;
        if (!PeekQwordGuarded(cell + kOffCellState, &stateWord)) continue;
        if (static_cast<uint8_t>(stateWord & 0xFF) == kCellStateAttached) any = true;
    }
    if (!any) return false;
    const int32_t minCX = static_cast<int32_t>(cx) - static_cast<int32_t>(grids >> 1);
    const int32_t minCY = static_cast<int32_t>(cy) - static_cast<int32_t>(grids >> 1);
    constexpr float kCell = 4096.0f;
    out->minX = minCX * kCell;
    out->minY = minCY * kCell;
    out->maxX = (minCX + static_cast<int32_t>(grids)) * kCell;
    out->maxY = (minCY + static_cast<int32_t>(grids)) * kCell;
    out->valid = true;
    return true;
}

// Object LOD block against g_loadedGrid, from its live world bound
// (NiAVObject +0xB0: centre xyz, radius; Beth units). Returns the cut
// signature (0 = no overlap, no rectangle or LodCoverLoadedArea off; top 16
// bits = overlapped area in quarter cells, so more covered compares greater)
// and the rectangle. *inside = the bound's footprint lies wholly inside it.
uint64_t ObjectLodCutSignature(uintptr_t leaf, float rect[4], bool* inside) {
    *inside = false;
    if (!g_config.cullingLodCoverLoadedArea || !g_loadedGrid.valid || !leaf) return 0;
    uint64_t q0 = 0, q1 = 0;
    if (!PeekQwordGuarded(leaf + 0xB0, &q0) || !PeekQwordGuarded(leaf + 0xB8, &q1)) return 0;
    float b[4];
    std::memcpy(&b[0], &q0, 8);
    std::memcpy(&b[2], &q1, 8);
    if (!std::isfinite(b[0]) || !std::isfinite(b[1]) || !std::isfinite(b[3]) ||
        !(b[3] > 0.0f) || b[3] > 1.0e6f) return 0;
    const LoadedGrid& r = g_loadedGrid;
    const float x0 = b[0] - b[3], x1 = b[0] + b[3];
    const float y0 = b[1] - b[3], y1 = b[1] + b[3];
    const float ix = (std::min)(x1, r.maxX) - (std::max)(x0, r.minX);
    const float iy = (std::min)(y1, r.maxY) - (std::max)(y0, r.minY);
    if (!(ix > 1.0f && iy > 1.0f)) return 0;
    *inside = x0 >= r.minX && x1 <= r.maxX && y0 >= r.minY && y1 <= r.maxY;
    rect[0] = r.minX; rect[1] = r.minY;
    rect[2] = r.maxX; rect[3] = r.maxY;
    uint64_t area = static_cast<uint64_t>(ix * iy / (2048.0f * 2048.0f) + 0.5f);
    if (area > 0xFFFF) area = 0xFFFF;
    uint64_t h = 0xCBF29CE484222325ULL;
    for (int i = 0; i < 4; ++i) {
        h ^= static_cast<uint32_t>(static_cast<int32_t>(rect[i]));
        h *= 0x100000001B3ULL;
    }
    return (h & 0x00007FFFFFFFFFFFULL) | (1ULL << 47) | (area << 48);
}

// ---- [Culling] LodFastWalk (plugin CPU pass 2026-09-23) ----
// The old walk read every node from each chunk's leaf to the top (two
// guarded reads per node) for each of ~3000 chunks, then re-read the first
// three parent links. Chunks share almost all of their ancestors, so within
// one refresh each node is read once and its chain summary (length, a LOD
// root on or above it, an app-cull on or above it, an app-cull at or above
// its lowest LOD root) is kept in a per-tick table; a chunk costs its leaf
// read plus the few ancestors no other chunk reached first. The parent links
// come from the same reads. Verdicts are those of ReadLodChain: same reads,
// taken once per node per tick instead of once per chunk.
struct LodWalkMemo {
    enum : uint8_t { kHasRoot = 1, kCulledAny = 2, kCulledAtRoot = 4 };
    struct Slot {
        uintptr_t node;
        uintptr_t parent;
        uint32_t  stamp;
        uint8_t   len;    // nodes from this one to the top, inclusive
        uint8_t   flags;
    };
    struct Suffix {
        bool      ok = false;
        uintptr_t parent = 0;
        uint8_t   len = 0;
        uint8_t   flags = 0;
    };
    static constexpr uint32_t kCap = 1u << 14;   // 16384 slots, 384 KiB
    static constexpr uint32_t kProbe = 32;
    Slot*    slots = nullptr;
    uint32_t stamp = 0;
    uint64_t nodeReads = 0;
    uint64_t segRecords = 0;  // segment records read this tick

    void Begin() {
        if (!slots) slots = new Slot[kCap]();
        if (++stamp == 0) {
            std::memset(slots, 0, sizeof(Slot) * kCap);
            stamp = 1;
        }
        nodeReads = 0;
        segRecords = 0;
    }
    static uint32_t Home(uintptr_t n) {
        return static_cast<uint32_t>((static_cast<uint64_t>(n) * 0x9E3779B97F4A7C15ull) >> 50) &
               (kCap - 1);
    }
    void Prefetch(uintptr_t n) const {
        if (slots) _mm_prefetch(reinterpret_cast<const char*>(&slots[Home(n)]), _MM_HINT_T0);
    }
    const Slot* Find(uintptr_t n) const {
        uint32_t i = Home(n);
        for (uint32_t k = 0; k < kProbe; ++k, i = (i + 1) & (kCap - 1)) {
            const Slot& sl = slots[i];
            if (sl.stamp != stamp) return nullptr;       // empty this tick
            if (sl.node == n) return &sl;
        }
        return nullptr;
    }
    void Insert(uintptr_t n, uintptr_t parent, uint8_t len, uint8_t flags) {
        uint32_t i = Home(n);
        for (uint32_t k = 0; k < kProbe; ++k, i = (i + 1) & (kCap - 1)) {
            Slot& sl = slots[i];
            if (sl.stamp != stamp) {
                sl = Slot{ n, parent, stamp, len, flags };
                return;
            }
            if (sl.node == n) return;
        }
        // Probe window full: not cached; the next chunk reads it again.
    }

    // Chain summary from node n (non-null) to the top. ok = false when a read
    // failed or there is no top within 33 nodes (a cycle mid-update); nothing
    // of that walk is cached then.
    Suffix Of(uintptr_t n, const LodRoots& roots) {
        struct Rec { uintptr_t node, parent; uint64_t fl; };
        Rec stack[34];
        uint32_t depth = 0;
        Suffix r;
        r.ok = true;
        uintptr_t cur = n;
        for (;;) {
            if (cur == 0) break;  // base: the empty suffix
            if (const Slot* sl = Find(cur)) {
                r.parent = sl->parent;
                r.len = sl->len;
                r.flags = sl->flags;
                break;
            }
            if (depth >= 33) return Suffix{};
            uint64_t fl = 0, parent = 0;
            ++nodeReads;
            if (!PeekQwordGuarded(cur + kOffNiFlags, &fl) ||
                !PeekQwordGuarded(cur + kOffNiParent, &parent)) return Suffix{};
            stack[depth++] = { cur, static_cast<uintptr_t>(parent), fl };
            cur = static_cast<uintptr_t>(parent);
        }
        while (depth > 0) {
            const Rec& e = stack[--depth];
            const bool isRoot = roots.Has(e.node);
            uint8_t fl = r.flags;
            if (isRoot) fl |= kHasRoot;
            if (e.fl & kNiFlagAppCulled) fl |= kCulledAny;
            // ReadLodChain: an app-cull counts "at root" from the first
            // (lowest) LOD root on the chain upwards.
            if (isRoot) fl = static_cast<uint8_t>((fl & ~kCulledAtRoot) |
                                                  ((fl & kCulledAny) ? kCulledAtRoot : 0));
            const uint32_t len = static_cast<uint32_t>(r.len) + 1;
            r.len = static_cast<uint8_t>(len > 255 ? 255 : len);
            r.flags = fl;
            r.parent = e.parent;
            Insert(e.node, e.parent, r.len, r.flags);
        }
        return r;
    }

    // ReadLodChain(leaf) plus the leaf -> p1 -> p2 -> p3 links from the same
    // reads. False = unreadable (as ReadLodChain).
    bool ReadChain(uintptr_t leaf, const LodRoots& roots, LodChainRead* out,
                   uint64_t* p1, uint64_t* p2, uint64_t* p3) {
        uint64_t fl = 0, parent = 0;
        ++nodeReads;
        if (!PeekQwordGuarded(leaf + kOffNiFlags, &fl) ||
            !PeekQwordGuarded(leaf + kOffNiParent, &parent)) return false;
        Suffix up;
        up.ok = true;
        if (parent) {
            up = Of(static_cast<uintptr_t>(parent), roots);
            if (!up.ok) return false;
        }
        if (static_cast<uint32_t>(up.len) + 1 > 32) return false;  // no top within 32 hops
        const bool isRoot = roots.Has(leaf);
        const bool leafCulled = (fl & kNiFlagAppCulled) != 0;
        out->reachedLod   = isRoot || (up.flags & kHasRoot) != 0;
        out->culled       = leafCulled || (up.flags & kCulledAny) != 0;
        out->culledAtRoot = isRoot ? out->culled : (up.flags & kCulledAtRoot) != 0;
        out->leafCulled   = leafCulled;
        *p1 = parent;
        *p2 = parent ? up.parent : 0;
        *p3 = 0;
        if (*p2) {
            if (const Slot* sl = Find(static_cast<uintptr_t>(*p2))) {
                *p3 = sl->parent;
            } else {
                uint64_t v = 0;
                if (PeekQwordGuarded(static_cast<uintptr_t>(*p2) + kOffNiParent, &v)) *p3 = v;
            }
        }
        return true;
    }
};
LodWalkMemo g_lodWalkMemo;

// ObjectLodSegmentState(leaf, sig, nullptr) read in place under one guard.
// Only the header, the top-level index map and the records the map names are
// touched, and the records eight entries ahead are prefetched. *faulted is set
// when a read faults; the caller then takes the per-field walk.
int ObjectLodSegmentStateInPlace(uintptr_t leaf, uint64_t* sig, uint64_t* records,
                                 bool* faulted) {
    *sig = 0;
    *faulted = false;
    __try {
        const uint64_t seg = *reinterpret_cast<const volatile uint64_t*>(leaf + kOffSegData);
        if (!seg) return 0;
        if (*reinterpret_cast<const volatile uint8_t*>(seg + kOffSegUnsegmented)) return 0;
        const uint32_t top   = *reinterpret_cast<const volatile uint32_t*>(seg + kOffSegTopCount);
        const uint32_t total = *reinterpret_cast<const volatile uint32_t*>(seg + kOffSegTotal);
        const uint64_t recs  = *reinterpret_cast<const volatile uint64_t*>(seg + kOffSegRecords);
        const uint64_t map   = *reinterpret_cast<const volatile uint64_t*>(seg + kOffSegIndexMap);
        if (top == 0 || !recs || top > 4096 || total > 65536 || top > total) return top == 0 ? 0 : -1;
        const volatile uint32_t* mapArr = nullptr;
        if (map) {
            mapArr = *reinterpret_cast<const volatile uint32_t* const volatile*>(map + 0x18);
            if (!mapArr) return -1;
        }
        *records += top;
        bool anyNonEmpty = false, anyShown = false, anyHidden = false;
        uint64_t h = 0xCBF29CE484222325ULL;
        uint64_t hiddenCount = 0;
        for (uint32_t i = 0; i < top; ++i) {
            if (mapArr && i + 8 < top) {
                const uint32_t ra = mapArr[i + 8];
                if (ra < total) {
                    const char* P = reinterpret_cast<const char*>(recs) +
                                    static_cast<size_t>(ra) * kSegRecordSize;
                    _mm_prefetch(P + 0x04, _MM_HINT_T0);
                    _mm_prefetch(P + 0x10, _MM_HINT_T0);
                }
            }
            const uint32_t r = mapArr ? mapArr[i] : i;
            if (r >= total) return -1;
            const uintptr_t R = static_cast<uintptr_t>(recs) + static_cast<uintptr_t>(r) * kSegRecordSize;
            const uint32_t numTris = *reinterpret_cast<const volatile uint32_t*>(R + 0x04);
            if (numTris == 0) continue;
            anyNonEmpty = true;
            if (*reinterpret_cast<const volatile uint8_t*>(R + 0x10) == 0) {
                anyShown = true;
            } else {
                anyHidden = true;
                ++hiddenCount;
                h ^= i + 1;
                h *= 0x100000001B3ULL;
            }
        }
        if (anyHidden) *sig = (h & 0x0000FFFFFFFFFFFFULL) | ((hiddenCount & 0xFFFF) << 48);
        return (anyNonEmpty && !anyShown) ? 1 : 0;
    } __except (1) {
        *faulted = true;
        return -1;
    }
}

int ObjectLodSegmentStateFast(uintptr_t leaf, uint64_t* sig, uint64_t* records) {
    bool faulted = false;
    const int r = ObjectLodSegmentStateInPlace(leaf, sig, records, &faulted);
    return faulted ? ObjectLodSegmentState(leaf, sig, nullptr) : r;
}

// [Culling] LodFastWalk prefetch pipeline. Each stage reads lines an earlier
// stage pulled into the cache and prefetches the next dependent ones (parent
// node and its walk-table slot, segment header, index map, first records), so
// the misses of several chunks overlap. Hints only: the verdict pass reads
// everything again itself, and a fault here is ignored.
void LodWarmParentAndSeg(uintptr_t leaf, const LodWalkMemo* memo, bool segmented) {
    __try {
        const uint64_t parent = *reinterpret_cast<const volatile uint64_t*>(leaf + kOffNiParent);
        if (parent) {
            _mm_prefetch(reinterpret_cast<const char*>(parent + kOffNiParent), _MM_HINT_T0);
            _mm_prefetch(reinterpret_cast<const char*>(parent + kOffNiFlags), _MM_HINT_T0);
            if (memo) memo->Prefetch(static_cast<uintptr_t>(parent));
        }
        if (segmented) {
            const uint64_t seg = *reinterpret_cast<const volatile uint64_t*>(leaf + kOffSegData);
            if (seg) {
                _mm_prefetch(reinterpret_cast<const char*>(seg + kOffSegIndexMap), _MM_HINT_T0);
                _mm_prefetch(reinterpret_cast<const char*>(seg + kOffSegUnsegmented), _MM_HINT_T0);
            }
        }
    } __except (1) {
    }
}

void LodWarmSegTables(uintptr_t leaf, bool mapStage) {
    __try {
        const uint64_t seg = *reinterpret_cast<const volatile uint64_t*>(leaf + kOffSegData);
        if (!seg) return;
        const uint64_t recs = *reinterpret_cast<const volatile uint64_t*>(seg + kOffSegRecords);
        const uint64_t map  = *reinterpret_cast<const volatile uint64_t*>(seg + kOffSegIndexMap);
        if (!mapStage) {
            if (map) _mm_prefetch(reinterpret_cast<const char*>(map + 0x18), _MM_HINT_T0);
            else if (recs) _mm_prefetch(reinterpret_cast<const char*>(recs), _MM_HINT_T0);
            return;
        }
        if (!map || !recs) return;
        const uint64_t mapArr = *reinterpret_cast<const volatile uint64_t*>(map + 0x18);
        if (mapArr) _mm_prefetch(reinterpret_cast<const char*>(mapArr), _MM_HINT_T0);
    } __except (1) {
    }
}

bool LodEngineHiddenRaw(const SemanticCapture::DrawableState& st, const LodRoots& roots,
                        ChunkResidencyStats& s, uint8_t* reason, uint64_t* segSig,
                        LodWalkMemo* memo = nullptr) {
    const uintptr_t leaf = reinterpret_cast<uintptr_t>(st.geometry);
    *segSig = st.segMaskLive;
    LodChainRead c;
    uint64_t p1 = 0, p2 = 0, p3 = 0;
    if (memo) {
        if (!memo->ReadChain(leaf, roots, &c, &p1, &p2, &p3)) {
            *reason = st.chunkHideReason;
            return st.chunkRawHidden;
        }
    } else if (!ReadLodChain(leaf, roots, &c)) {
        *reason = st.chunkHideReason;
        return st.chunkRawHidden;
    }
    if (c.culledAtRoot) { ++s.lodRootHidden; *reason = kLodRootHidden; return true; }
    if (c.culled) {
        if (st.chunkKind == 2 && c.leafCulled) { ++s.toggled; *reason = kLodToggled; }
        else { ++s.appCulled; *reason = kLodAppCulled; }
        return true;
    }
    // Detached: the leaf -> parent1 -> parent2 -> level links the resolver
    // saw are gone (the phase-7 test), or the chain ends without passing a
    // LOD root. The root test only counts once some chunk has been seen to
    // reach a root (g_lodRootsTrusted), so a wrong root address can never
    // hide every chunk.
    bool linksGone = true;
    if (memo) {
        linksGone = !(p1 && reinterpret_cast<void*>(p1) == st.parent1 &&
                      p2 && reinterpret_cast<void*>(p2) == st.parent2 && p3);
    } else if (PeekQwordGuarded(leaf + kOffNiParent, &p1) && p1 &&
        reinterpret_cast<void*>(p1) == st.parent1 &&
        PeekQwordGuarded(p1 + kOffNiParent, &p2) && p2 &&
        reinterpret_cast<void*>(p2) == st.parent2 &&
        PeekQwordGuarded(p2 + kOffNiParent, &p3) && p3) {
        linksGone = false;
    }
    if (c.reachedLod) g_lodRootsTrusted = true;
    if (linksGone || (!c.reachedLod && g_lodRootsTrusted)) {
        ++s.detached;
        *reason = kLodDetached;
        return true;
    }
    // Object LOD the loaded-area cut applies to: unsegmented, or segmented
    // with every segment readable and none hidden.
    bool objectCut = st.chunkKind == 2 && !st.chunkSegmented;
    if (st.chunkKind == 2 && st.chunkSegmented) {
        uint64_t sig = 0;
        const int seg = memo ? ObjectLodSegmentStateFast(leaf, &sig, &memo->segRecords)
                             : ObjectLodSegmentState(leaf, &sig, nullptr);
        if (seg >= 0) *segSig = sig;
        if (seg > 0) { ++s.segHidden; *reason = kLodSegHidden; return true; }
        if (seg < 0) ++s.unknownSeg;
        objectCut = seg == 0 && sig == 0;
    } else if (st.chunkKind == 1 && st.chunkExtent > 0.0f) {
        if (TerrainFootprintAttached(st.chunkOriginX, st.chunkOriginY, st.chunkExtent)) {
            ++s.gridCovered;
            *reason = kLodGridCovered;
            return true;
        }
        // Partly under the attached grid: cut, not hidden.
        float rect[4];
        *segSig = TerrainCutSignature(st.chunkOriginX, st.chunkOriginY, st.chunkExtent, rect);
    }
    // Loaded-area cut ([Culling] LodCoverLoadedArea). The signature goes in
    // segSig, so a changed rectangle rebuilds the block and leaving it
    // rebuilds it whole. Hidden whole while the rectangle covers it: its
    // bound lies inside, or the cut Remix has left nothing (that mesh went
    // in whole). A block hidden this way stays hidden until the rebuild for
    // a new cut is in, so its whole mesh never shows in between.
    if (objectCut) {
        float rect[4];
        bool inside = false;
        const uint64_t cut = ObjectLodCutSignature(leaf, rect, &inside);
        *segSig = cut;
        const bool cutEmpty = st.lodCutEmpty && st.segMaskSubmitted != 0;
        const bool cutPending = st.chunkRawHidden && st.chunkHideReason == kLodLoadedArea &&
                                st.segMaskSubmitted != cut;
        if (cut != 0 && (inside || cutEmpty || cutPending)) {
            ++s.loadedArea;
            *reason = kLodLoadedArea;
            return true;
        }
        if (cut != 0) ++s.loadedAreaCut;
    }
    *reason = kLodShown;
    return false;
}

// ---- Full-detail cell residency ([Culling] LodEngineResidency) ----
// A detached cell (8 -> 5 -> 4, Cell_Detach 0x1404D6B00) keeps its
// references' 3D in the cell buffer: nothing is destroyed, so the
// destructor hook never fires, but the engine no longer draws them -- and it
// shows the cell's object LOD again. Drawing those statics anyway puts full
// detail and LOD in the same place.
// Engine facts (kb.h follow-up 2026-09-23, static): every exterior cell's 3D
// root (cell+0xD0 loadedData -> +0x1C0, a BSMultiBoundNode) is attached by
// Cell_Attach3D under ONE container node, TES+0x20 ("ObjectLODRoot"), and
// Cell_Detach does container->DetachChild(cellRoot): the root's parent goes
// null, nothing is app-culled, the root stays alive in loadedData. The
// cell's precombined meshes are released on detach (the destructor hook
// takes those) and rebuilt on attach. So each full-detail drawable gets an
// ANCHOR once, while attached: the ancestor whose parent is the container
// (its cell root). Each Tick re-reads only the anchors (a few hundred): an
// anchor whose parent is no longer the container (null after a detach) or
// that is app-culled has left the world, and every drawable under it is
// hidden in the same frame; shown again when it is re-attached. A drawable
// whose chain never meets the container (interiors, actors' own roots) has
// no anchor and is always shown, as before.
struct CellAnchor {
    uintptr_t parent   = 0;      // parent link when classified (the container)
    bool      attached = true;
    uint64_t  since    = 0;      // frame of the last flip
    std::unordered_set<PassKey> keys;
};
std::unordered_map<uintptr_t, CellAnchor> g_cellAnchors;
struct CellFlip { PassKey key; bool hidden; uint64_t frame; };
std::vector<CellFlip> g_cellFlips;        // Tick -> OnFrame (g_drawableMutex)
bool                  g_cellFlipReset = false;  // OnFrame drops every hidden key
uintptr_t             g_cellContainer = 0;      // TES+0x20, refreshed each Tick
uint64_t g_cellAttachedN = 0, g_cellDetachedN = 0, g_cellUnknownN = 0;
std::atomic<uint64_t> g_cellFlipCount{0};

void QueueCellFlipLocked(const SemanticCapture::DrawableState& st, PassKey key,
                         bool hidden, uint64_t frame) {
    g_cellFlips.push_back({ key, hidden, frame });
    for (uint64_t xh : st.extraMeshHashes) g_cellFlips.push_back({ xh, hidden, frame });
}

// Refreshed each Tick: the node exterior cell roots are attached under.
void ReadCellContainer() {
    g_cellContainer = 0;
    uint64_t tes = 0, node = 0;
    void* pp = s_tesSingleton.GetPtr();
    if (!pp || !PeekQwordGuarded(reinterpret_cast<uintptr_t>(pp), &tes) || !tes) return;
    if (!PeekQwordGuarded(tes + Layout::TES::kCellContainer, &node)) return;
    g_cellContainer = static_cast<uintptr_t>(node);
}

// Caller holds g_drawableMutex. 1 = anchored, 0 = not in the world now
// (retry later), -1 = no anchor (unknown for good).
int ClassifyCellAnchorLocked(SemanticCapture::DrawableState& st, PassKey key) {
    if (!g_cellContainer) return 0;
    uintptr_t node = reinterpret_cast<uintptr_t>(st.geometry);
    for (int hop = 0; hop < 48 && node; ++hop) {
        uint64_t parent = 0, fl = 0;
        if (!PeekQwordGuarded(node + kOffNiParent, &parent) ||
            !PeekQwordGuarded(node + kOffNiFlags, &fl)) return 0;
        if (!parent) return 0;  // chain ends outside the world: detached now
        if (fl & kNiFlagAppCulled) return 0;  // hidden right now: classify later
        if (static_cast<uintptr_t>(parent) == g_cellContainer) {
            if (hop == 0) return -1;  // the leaf hangs off the container itself
            CellAnchor& a = g_cellAnchors[node];
            if (a.keys.empty()) {
                a.parent   = static_cast<uintptr_t>(parent);
                a.attached = true;
            }
            a.keys.insert(key);
            st.cellAnchor    = node;
            st.cellResidency = a.attached ? 1 : 2;
            return 1;
        }
        node = static_cast<uintptr_t>(parent);
    }
    return -1;  // reached the top without meeting the container
}

// Caller holds g_drawableMutex. Drop an erased entry from its anchor, and
// from OnFrame's hidden set if it was hidden (its hash may come back).
void ForgetCellAnchorLocked(const SemanticCapture::DrawableState& st, PassKey key) {
    // A removed object hidden outside a detached cell (its hash may come back).
    if (st.sceneGone && st.cellResidency != 2) QueueCellFlipLocked(st, key, false, 0);
    if (!st.cellAnchor) return;
    auto it = g_cellAnchors.find(st.cellAnchor);
    if (it != g_cellAnchors.end()) {
        it->second.keys.erase(key);
        if (it->second.keys.empty()) g_cellAnchors.erase(it);
    }
    if (st.cellResidency == 2) QueueCellFlipLocked(st, key, false, 0);
}

// Tick (game thread), g_drawableMutex held.
bool CellResidencyOn() {
    return g_config.cullingLodEngineResidency && g_config.cullingFullDetailFollowsCell;
}

void RefreshCellResidencyLocked(uint64_t currentFrame) {
    if (!CellResidencyOn()) {
        if (!g_cellAnchors.empty()) {
            // Switched off live: show everything it hid, forget the anchors.
            for (auto& [anchor, a] : g_cellAnchors) {
                for (const PassKey key : a.keys) {
                    auto it = g_drawableMap.find(key);
                    if (it == g_drawableMap.end()) continue;
                    it->second.cellAnchor = 0;
                    it->second.cellResidency = 0;
                    it->second.cellAnchorTries = 0;
                }
            }
            g_cellAnchors.clear();
            g_cellFlipReset = true;
            // The reset shows the removed objects too: re-checked from scratch.
            for (auto& [key, st] : g_drawableMap) st.sceneGone = false;
        }
        return;
    }
    ReadCellContainer();
    uint64_t attachedN = 0, detachedN = 0, flips = 0;
    for (auto& [anchor, a] : g_cellAnchors) {
        uint64_t parent = 0, fl = 0;
        if (!PeekQwordGuarded(anchor + kOffNiParent, &parent) ||
            !PeekQwordGuarded(anchor + kOffNiFlags, &fl)) {
            continue;  // unreadable: hold
        }
        const bool attached = static_cast<uintptr_t>(parent) == a.parent &&
                              (fl & kNiFlagAppCulled) == 0;
        if (attached != a.attached) {
            a.attached = attached;
            a.since = currentFrame;
            ++flips;
            for (const PassKey key : a.keys) {
                auto it = g_drawableMap.find(key);
                if (it == g_drawableMap.end()) continue;
                SemanticCapture::DrawableState& st = it->second;
                st.cellResidency = attached ? 1 : 2;
                if (!attached) {
                    st.cellHideFrame = currentFrame;
                    ElideRevokeLocked(st);
                }
                // A removed object stays hidden when its cell comes back.
                if (attached && st.sceneGone) continue;
                QueueCellFlipLocked(st, key, !attached, currentFrame);
            }
        }
        (attached ? attachedN : detachedN) += a.keys.size();
    }
    g_cellAttachedN = attachedN;
    g_cellDetachedN = detachedN;
    if (flips) g_cellFlipCount.fetch_add(flips, std::memory_order_relaxed);
}

// ---- Removed objects ([SemanticCapture] EngineLifetime, 2026-12-05) ----
// A reference the engine disables or deletes (a workshop scrap, a script's
// Disable()) leaves the scene graph, but its geometry is not always destroyed
// then, so the destructor hook does not fire. A full-detail static has no
// other removal signal: it stops firing GetRenderPasses, which for a static
// also means culled or occluded (previs, rooms), and its retained instance
// stays. So a submitted object that the engine has not drawn for a few frames
// is checked against the reference that owned its model while it was drawn
// (src/removed_rules.h): disabled/deleted, 3D unset or unloaded = hidden
// (through the cell flip set, so the same frame's emission leaves it out);
// shown again if it is drawn again. Since 2026-12-20 the shape of the parent
// chain is not a removal signal: culling leaves it unchanged, and model roots
// the engine draws from its own lists (precombined meshes, interior rooms)
// have no parent while fully in the scene, which hid them on every camera
// turn. A chain that ends at the object's cell anchor is the cell detaching:
// the cell residency handles that.
std::atomic<uint64_t> g_sceneGoneHides{0}, g_sceneGoneShows{0};
// Hides by reason (RemovedRules::Reason), and entries the old chain-shape rule
// would have hidden that the new rule keeps (each counted once).
std::atomic<uint64_t> g_sceneHidesBy[static_cast<int>(RemovedRules::Reason::Count)] = {};
std::atomic<uint64_t> g_sceneOldRuleKept{0};

struct SceneRead {
    RemovedRules::Facts facts;
    bool     topIsParentlessModelRoot = false;  // the old rule's chain test
    bool     ownerFlagsKnown          = false;  // ownerNow's form flags read (old rule)
    uint32_t ownerFlags               = 0;
};

// Guarded engine reads for RemovedRules::Decide. The recorded reference is
// never dereferenced: only the owner the live model root names now, which is
// alive while it owns that root.
void ReadSceneFactsLocked(const SemanticCapture::DrawableState& st, bool drawnRecently, SceneRead* out) {
    RemovedRules::Facts& f = out->facts;
    f.drawnRecently = drawnRecently;
    f.modelDrawn = st.sceneModel;
    f.refDrawn = st.sceneRef;
    uintptr_t node = reinterpret_cast<uintptr_t>(st.geometry);
    for (int hop = 0; hop < 64 && node; ++hop) {
        uint64_t fl = 0, parent = 0;
        if (!PeekQwordGuarded(node + kOffNiFlags, &fl) ||
            !PeekQwordGuarded(node + kOffNiParent, &parent)) {
            f.chainReadable = false;
            return;
        }
        const bool modelRoot = (fl & kNiFlagTopFadeNode) != 0;
        if (modelRoot && !f.modelNow) {
            uint64_t owner = 0;
            if (!PeekQwordGuarded(node + kOffFadeNodeOwner, &owner)) {
                f.chainReadable = false;
                return;
            }
            f.modelNow = node;
            f.ownerNow = static_cast<uintptr_t>(owner);
        }
        if (!parent) {
            if (st.cellAnchor && node == st.cellAnchor) f.reachedCellAnchor = true;
            else out->topIsParentlessModelRoot = modelRoot;
            break;
        }
        node = static_cast<uintptr_t>(parent);
    }
    if (!f.ownerNow || drawnRecently) return;
    uint64_t formWord = 0;
    if (PeekQwordGuarded(f.ownerNow + kOffRefrFormFlags, &formWord)) {
        out->ownerFlagsKnown = true;
        out->ownerFlags = static_cast<uint32_t>(formWord);
    }
    const uintptr_t ref = f.modelDrawn ? f.refDrawn : f.ownerNow;
    if (f.ownerNow != ref) return;
    uint64_t loaded = 0, root = 0;
    f.refReadable = out->ownerFlagsKnown &&
                    PeekQwordGuarded(f.ownerNow + kOffRefrLoadedData, &loaded) &&
                    (!loaded || PeekQwordGuarded(loaded + kOffLoadedRoot, &root));
    f.formFlags = out->ownerFlags;
    f.loadedData = static_cast<uintptr_t>(loaded);
    f.loadedRoot = static_cast<uintptr_t>(root);
}

// Tick (scan), g_drawableMutex held.
void RefreshSceneAttachLocked(PassKey key, SemanticCapture::DrawableState& st, uint64_t frame) {
    using RemovedRules::Reason;
    using RemovedRules::Verdict;
    const uint64_t seen = SeenFrame(st);
    const bool drawn = frame <= seen + kResidencyDrawnAge;
    SceneRead rd;
    ReadSceneFactsLocked(st, drawn, &rd);
    const Reason reason = RemovedRules::Decide(rd.facts);
    const Verdict verdict = RemovedRules::VerdictOf(reason);
    if (reason == Reason::Drawn && rd.facts.chainReadable) {
        // Record the model root and its owner while the engine draws it.
        st.sceneModel = rd.facts.modelNow;
        st.sceneRef = rd.facts.ownerNow;
    }
    bool gone = st.sceneGone;
    if (verdict == Verdict::Removed) gone = true;
    else if (verdict == Verdict::Keep) gone = false;
    // Hold: unchanged.
    const uint64_t age = frame > seen ? frame - seen : 0;
    if (!drawn && !gone && !st.sceneOldRuleCounted &&
        RemovedRules::OldRuleWouldHide(rd.topIsParentlessModelRoot, rd.ownerFlagsKnown, rd.ownerFlags)) {
        // The rule before 2026-12-20 hid this one; say once per entry why it
        // stays now, so a tester log shows what the false hides were.
        st.sceneOldRuleCounted = true;
        const uint64_t n = g_sceneOldRuleKept.fetch_add(1, std::memory_order_relaxed);
        if (n < 32 || (n & (n - 1)) == 0) {
            char name[96] = "";
            PeekNameGuarded(st.geometry, name, sizeof(name));
            _MESSAGE("FO4RemixPlugin: [Removed] keep #%llu shape=\"%s\" hash=0x%llX reason=%s "
                     "(%s; the old rule hid it: %s, owner %s, last drawn %llu frames ago)",
                     (unsigned long long)n, name, (unsigned long long)st.meshHash,
                     RemovedRules::ReasonName(reason), RemovedRules::ReasonText(reason),
                     rd.topIsParentlessModelRoot ? "model root with no parent" : "owner flagged",
                     rd.facts.ownerNow ? "set" : "none", (unsigned long long)age);
        }
    }
    if (gone == st.sceneGone) return;
    st.sceneGone = gone;
    if (gone) {
        ElideRevokeLocked(st);
        g_sceneGoneHides.fetch_add(1, std::memory_order_relaxed);
        g_sceneHidesBy[static_cast<int>(reason)].fetch_add(1, std::memory_order_relaxed);
    } else {
        g_sceneGoneShows.fetch_add(1, std::memory_order_relaxed);
    }
    // While its cell is detached the entry is hidden anyway; the cell's
    // re-attach flip checks sceneGone.
    if (st.cellResidency != 2) QueueCellFlipLocked(st, key, gone, frame);
    static std::atomic<int> sLogs{0};
    const int n = sLogs.fetch_add(1, std::memory_order_relaxed);
    if (n < 64 || (n & (n - 1)) == 0) {
        char name[96] = "";
        PeekNameGuarded(st.geometry, name, sizeof(name));
        _MESSAGE("FO4RemixPlugin: [Removed] #%d %s shape=\"%s\" hash=0x%llX reason=%s (%s, last drawn %llu frames ago)",
                 n, gone ? "hide" : "show", name, (unsigned long long)st.meshHash,
                 RemovedRules::ReasonName(reason), RemovedRules::ReasonText(reason),
                 (unsigned long long)age);
    }
}

// "disabled=1,deleted=0,..." for the [Lifetime] line: hides by reason.
void SceneHidesByText(char* out, size_t cap) {
    size_t used = 0;
    out[0] = '\0';
    for (int i = 0; i < static_cast<int>(RemovedRules::Reason::Count) && used + 1 < cap; ++i) {
        const auto r = static_cast<RemovedRules::Reason>(i);
        if (RemovedRules::VerdictOf(r) != RemovedRules::Verdict::Removed) continue;
        const int w = std::snprintf(out + used, cap - used, "%s%s=%llu", used ? "," : "",
                                    RemovedRules::ReasonName(r),
                                    (unsigned long long)g_sceneHidesBy[i].load(std::memory_order_relaxed));
        if (w < 0) break;
        used += (static_cast<size_t>(w) < cap - used) ? static_cast<size_t>(w) : cap - used - 1;
    }
}

// Make-before-break ([Culling] LodReplacementHoldFrames). Beth-space (x, y)
// of drawables that are being drawn by the engine but not yet submitted to
// Remix -- the full-detail objects of a cell that just attached, the child
// chunks of a level switch. Built by the resolve loop's phase A (one tick
// old when the LOD refresh reads it); empty when phase A did not run.
std::vector<std::pair<float, float>> g_lodPendingXY;

bool ReplacementPendingIn(const SemanticCapture::DrawableState& st) {
    if (!(st.chunkExtent > 0.0f)) return false;
    const float x0 = st.chunkOriginX, y0 = st.chunkOriginY;
    const float x1 = x0 + st.chunkExtent, y1 = y0 + st.chunkExtent;
    for (const auto& p : g_lodPendingXY) {
        if (p.first >= x0 && p.first <= x1 && p.second >= y0 && p.second <= y1) return true;
    }
    return false;
}

// ---- Worldspace change ([Culling] LodEngineResidency) ----
// TES+0xD8 = current worldspace (kb.h). LOD belongs to one worldspace's LOD
// tree; entries seen under the previous one are released the tick the
// worldspace changes (normally a load screen already reset everything; this
// covers a change without one). Logged with FormIDs either way.

uint32_t FormIdOf(uintptr_t form) {
    uint32_t id = 0;
    if (form) PeekDwordGuarded(form + 0x14, &id);
    return id;
}

// Interiors ([Culling] InteriorHidesLod): TES+0x58 is the interior cell, 0
// outside. Every interior is its own frame of reference; an interior that
// shows an exterior-LOD backdrop has the engine draw the worldspace's LOD tree
// moved and rotated into that frame (Museum of Freedom: about 137 degrees,
// 6050 units down, under a depth-cleared node). Entries resolved there carry
// that transform in their footprint and cut, so entering or leaving an
// interior releases them like a worldspace change.
void CheckWorldspaceLocked(uint64_t currentFrame) {
    uint64_t tes = 0, ws = 0, interior = 0;
    void* pp = s_tesSingleton.GetPtr();
    if (!pp || !PeekQwordGuarded(reinterpret_cast<uintptr_t>(pp), &tes) || !tes) return;
    if (!PeekQwordGuarded(tes + Layout::TES::kWorldSpace, &ws) || !PeekQwordGuarded(tes + Layout::TES::kInteriorCell, &interior)) return;
    const uintptr_t w = static_cast<uintptr_t>(ws);
    const uintptr_t cell = static_cast<uintptr_t>(interior);
    g_inInterior = cell != 0;
    const bool wsChanged   = w != g_lastWorldspace;
    const bool cellChanged = cell != g_lastInteriorCell;
    if (!wsChanged && !(cellChanged && g_config.cullingInteriorHidesLod)) {
        g_lastInteriorCell = cell;
        g_worldStateKnown = true;
        return;
    }
    const uint32_t oldId = g_worldspaceFormId;
    const uint32_t newId = FormIdOf(w);
    const uint32_t oldCellId = FormIdOf(g_lastInteriorCell);
    const uint32_t newCellId = FormIdOf(cell);
    size_t released = 0;
    if (g_worldStateKnown && (g_lastWorldspace != 0 || cellChanged) &&
        g_config.cullingLodEngineResidency) {
        static std::vector<PassKey> s_doomed;
        s_doomed.clear();
        for (auto& [key, st] : g_drawableMap) {
            if (st.isLODChunk || st.lodSeeded) s_doomed.push_back(key);
        }
        for (const PassKey key : s_doomed) {
            auto it = g_drawableMap.find(key);
            if (it != g_drawableMap.end()) {
                EraseEntryLocked(it, wsChanged ? "WorldspaceChange" : "InteriorChange");
                ++released;
            }
        }
    }
    if (wsChanged) {
        _MESSAGE("FO4RemixPlugin: [LodResidency] worldspace %08X -> %08X (interior=%d) at frame %llu: "
                 "released %zu LOD entries of the previous worldspace",
                 oldId, newId, interior ? 1 : 0, (unsigned long long)currentFrame, released);
    } else {
        _MESSAGE("FO4RemixPlugin: [LodResidency] interior cell %08X -> %08X (worldspace %08X) at "
                 "frame %llu: released %zu LOD entries; LOD %s",
                 oldCellId, newCellId, newId, (unsigned long long)currentFrame, released,
                 cell ? "hidden while inside (InteriorHidesLod)" : "follows the engine again");
    }
    g_lastWorldspace = w;
    g_worldspaceFormId = newId;
    g_lastInteriorCell = cell;
    g_worldStateKnown = true;
    ++g_worldEpoch;
}

// Tick (game thread), g_drawableMutex held.
void RefreshLodChunkResidencyLocked(uint64_t currentFrame) {
    const bool lodEngine = g_config.cullingLodEngineResidency;
    if (!lodEngine && !g_config.cullingLodChunkResidencyFromEngine) return;
    bool terrainKnown = false, objectKnown = false;
    const bool terrainRootCulled = LodRootAppCulled(s_terrainLodRoot, &terrainKnown);
    const bool objectRootCulled  = LodRootAppCulled(s_objectLodRoot, &objectKnown);
    if (!terrainKnown && !objectKnown) return;  // no LOD system yet: hold every verdict
    const uint64_t engineRectBefore = g_dropRectFromEngine;
    g_loadedGrid = lodEngine ? ReadLodLandDropRect() : ReadLoadedGrid();
    {
        bool engineRect = g_dropRectFromEngine != engineRectBefore;
        const LoadedGrid engineRead = g_loadedGrid;
        LoadedGrid gridRect;
        const bool haveGrid = ReadGridRectAnyAttached(&gridRect);
        // The engine only rewrites the rectangle from the terrain update, so
        // in a child worldspace without terrain LOD it keeps the parent
        // worldspace's value: plausible, but not around the loaded cells. The
        // engine centres it on the loaded grid, so a rectangle that does not
        // contain the grid's centre is stale.
        bool stale = false;
        if (engineRect && haveGrid) {
            const float gx = 0.5f * (gridRect.minX + gridRect.maxX);
            const float gy = 0.5f * (gridRect.minY + gridRect.maxY);
            stale = !(gx > g_loadedGrid.minX && gx < g_loadedGrid.maxX &&
                      gy > g_loadedGrid.minY && gy < g_loadedGrid.maxY);
        }
        if (stale) {
            engineRect = false;
            g_loadedGrid = LoadedGrid{};
        }
        const bool cover = lodEngine && g_config.cullingLodCoverLoadedArea && !engineRect &&
                           haveGrid;
        if (cover) g_loadedGrid = gridRect;
        // One line per worldspace and whenever an input of the decision
        // changes (rectangle moves capped at 256 lines).
        if (lodEngine) {
            struct Inputs {
                uint32_t ws; int engine; int32_t e[4]; bool grid; int32_t g[4]; bool cover;
            };
            const int engineState = stale ? 2 : (engineRect ? 1 : 0);
            Inputs now{ g_worldspaceFormId, engineState,
                        { (int32_t)engineRead.minX, (int32_t)engineRead.maxX,
                          (int32_t)engineRead.minY, (int32_t)engineRead.maxY },
                        haveGrid,
                        { (int32_t)gridRect.minX, (int32_t)gridRect.maxX,
                          (int32_t)gridRect.minY, (int32_t)gridRect.maxY },
                        cover };
            if (engineState == 0) for (int32_t& v : now.e) v = 0;
            static Inputs s_last{ 0xFFFFFFFFu, -1, {}, false, {}, false };
            static int s_moveLogs = 0;
            const bool stateChanged = now.ws != s_last.ws || now.engine != s_last.engine ||
                                      now.grid != s_last.grid || now.cover != s_last.cover;
            const bool rectMoved = std::memcmp(now.e, s_last.e, sizeof(now.e)) != 0 ||
                                   std::memcmp(now.g, s_last.g, sizeof(now.g)) != 0;
            if (stateChanged || (rectMoved && s_moveLogs < 256)) {
                if (!stateChanged) ++s_moveLogs;
                _MESSAGE("FO4RemixPlugin: [LodResidency] loaded-area decision (worldspace %08X): "
                         "engineRect=%s x[%d..%d] y[%d..%d] haveGrid=%d x[%d..%d] y[%d..%d] "
                         "-> cover %s, cut rect %s",
                         now.ws, engineState == 2 ? "stale" : engineState == 1 ? "present" : "absent",
                         now.e[0], now.e[1], now.e[2], now.e[3], haveGrid ? 1 : 0,
                         now.g[0], now.g[1], now.g[2], now.g[3], cover ? "ON" : "OFF",
                         !g_config.cullingLodCoverLoadedArea ? "off (LodCoverLoadedArea=0)"
                             : !g_loadedGrid.valid ? "none"
                             : cover ? "grid" : engineRect ? "engine" : "grid fallback");
            }
            s_last = now;
        }
        g_coverMode = cover;
    }
    const LodRoots roots = lodEngine ? ReadLodRoots() : LodRoots{};
    ChunkResidencyStats s;
    // The engine's state is authoritative under LodEngineResidency: no
    // hysteresis, the verdict applies the frame it is read. The only hold is
    // make-before-break, bounded by LodReplacementHoldFrames.
    const uint64_t hold = lodEngine ? 0 : g_config.cullingLodChunkResidencyHysteresisFrames;
    const uint64_t replaceCap = lodEngine ? g_config.cullingLodReplacementHoldFrames : 0;
    uint64_t flips = 0, suppressed = 0;
    // [Culling] LodFastWalk: cached chunk list, shared ancestor reads,
    // prefetch. Same verdicts as the per-key walk below it.
    const bool fastWalk = lodEngine && g_config.cullingLodFastWalk;
    // Every 1800 ticks (Diagnostics on) the old walk re-derives each fast
    // verdict and the [PluginCpu] line reports any difference.
    const bool verifyWalk = fastWalk && g_config.diagEnabled && (currentFrame % 1800) == 450;
    uint64_t verifyN = 0, verifyBad = 0;
    LodWalkMemo* memo = nullptr;
    if (fastWalk) {
        g_lodWalkMemo.Begin();
        memo = &g_lodWalkMemo;
    }
    // [Culling] InteriorHidesLod / LodFollowsMoves (see CheckWorldspaceLocked,
    // which refreshed g_inInterior this Tick).
    const bool interiorHides = g_config.cullingInteriorHidesLod && g_inInterior;
    const bool followMoves = lodEngine && g_config.cullingLodFollowsMoves && !g_inInterior;
    static std::vector<PassKey> s_moved;
    static int s_movedLogs = 0;
    s_moved.clear();
    // A leaf that keeps moving is not a moved LOD tree: after a few rebuilds
    // per world it is left as it is (no rebuild loop).
    constexpr uint8_t kMaxMovesPerKey = 3;
    static std::unordered_map<PassKey, uint8_t> s_moveCounts;
    static uint64_t s_moveEpoch = ~0ull;
    if (s_moveEpoch != g_worldEpoch) {
        s_moveCounts.clear();
        s_moveEpoch = g_worldEpoch;
    }
    static std::vector<LodChunkRef> s_slowList;
    const std::vector<LodChunkRef>* list = nullptr;
    if (fastWalk) {
        list = &LodChunkListLocked();
    } else {
        s_slowList.clear();
        for (const PassKey key : g_lodChunkKeys) {
            auto it = g_drawableMap.find(key);
            if (it == g_drawableMap.end()) continue;
            s_slowList.push_back({ key, &it->second });
        }
        list = &s_slowList;
    }
    const size_t chunkN = list->size();
    for (size_t ci = 0; ci < chunkN; ++ci) {
        if (fastWalk) {
            // Prefetch pipeline, one dependent level per stage: the entry 12
            // ahead, the leaf lines 8 ahead, the parent node and segment
            // header 6 ahead, the index map or first records 4 ahead, the map
            // array 2 ahead. A prefetch never faults, whatever the address.
            if (ci + 12 < chunkN) {
                const SemanticCapture::DrawableState* e = (*list)[ci + 12].st;
                _mm_prefetch(reinterpret_cast<const char*>(&e->resolverKind), _MM_HINT_T0);
                _mm_prefetch(reinterpret_cast<const char*>(&e->geometry), _MM_HINT_T0);
                _mm_prefetch(reinterpret_cast<const char*>(&e->parent1), _MM_HINT_T0);
                _mm_prefetch(reinterpret_cast<const char*>(&e->submittedToRemix), _MM_HINT_T0);
                _mm_prefetch(reinterpret_cast<const char*>(&e->chunkRawHidden), _MM_HINT_T0);
                _mm_prefetch(reinterpret_cast<const char*>(&e->segMaskLive), _MM_HINT_T0);
            }
            if (ci + 8 < chunkN) {
                const SemanticCapture::DrawableState* e = (*list)[ci + 8].st;
                const char* g = static_cast<const char*>(e->geometry);
                if (g && e->chunkKind != 0) {
                    _mm_prefetch(g + kOffNiParent, _MM_HINT_T0);
                    _mm_prefetch(g + kOffNiFlags, _MM_HINT_T0);
                    _mm_prefetch(g + 0xB0, _MM_HINT_T0);  // NiBound
                    if (e->chunkSegmented) _mm_prefetch(g + kOffSegData, _MM_HINT_T0);
                }
            }
            auto warm = [&](size_t ahead, int stage) {
                if (ci + ahead >= chunkN) return;
                const SemanticCapture::DrawableState* e = (*list)[ci + ahead].st;
                const uintptr_t g = reinterpret_cast<uintptr_t>(e->geometry);
                if (!g || e->chunkKind == 0) return;
                const bool segmented = e->chunkKind == 2 && e->chunkSegmented;
                if (stage == 0) LodWarmParentAndSeg(g, memo, segmented);
                else if (segmented) LodWarmSegTables(g, stage == 2);
            };
            warm(6, 0);
            warm(4, 1);
            warm(2, 2);
        }
        const PassKey key = (*list)[ci].key;
        SemanticCapture::DrawableState& st = *(*list)[ci].st;
        if (!st.geometry || st.chunkKind == 0 || IsGeometryDeadPendingLocked(st.geometry)) continue;
        uint8_t reason = kLodShown;
        uint64_t segSig = st.segMaskLive;
        // [Culling] LodFollowsMoves: the leaf is no longer where its mesh,
        // footprint and cut were built (the engine moved the LOD tree, e.g.
        // out of an interior's backdrop frame). Released after the walk and
        // re-resolved where it is now. Interiors move it on purpose (hidden
        // there anyway), so only exteriors count.
        if (followMoves && st.lodResolvedPosValid) {
            uint64_t q0 = 0, q1 = 0;
            const uintptr_t leaf = reinterpret_cast<uintptr_t>(st.geometry);
            if (PeekQwordGuarded(leaf + kOffWorldPos, &q0) &&
                PeekQwordGuarded(leaf + kOffWorldPos + 8, &q1)) {
                float p[4];
                std::memcpy(&p[0], &q0, 8);
                std::memcpy(&p[2], &q1, 8);
                constexpr float kMoveEps = 1.0f;
                if (std::isfinite(p[0]) && std::isfinite(p[1]) && std::isfinite(p[2]) &&
                    (std::fabs(p[0] - st.lodResolvedPos[0]) > kMoveEps ||
                     std::fabs(p[1] - st.lodResolvedPos[1]) > kMoveEps ||
                     std::fabs(p[2] - st.lodResolvedPos[2]) > kMoveEps) &&
                    s_moveCounts[key] < kMaxMovesPerKey) {
                    ++s_moveCounts[key];
                    if (s_moved.size() < 4 && s_movedLogs < 64) {
                        ++s_movedLogs;
                        _MESSAGE("FO4RemixPlugin: [LodResidency] moved key=%016llX kind=%u "
                                 "built at (%.0f,%.0f,%.0f), now at (%.0f,%.0f,%.0f): re-resolving",
                                 (unsigned long long)key, (unsigned)st.chunkKind,
                                 st.lodResolvedPos[0], st.lodResolvedPos[1], st.lodResolvedPos[2],
                                 p[0], p[1], p[2]);
                    }
                    s_moved.push_back(key);
                    ++s.moved;
                    continue;
                }
            }
        }
        bool raw = false;
        if (interiorHides) {
            // [Culling] InteriorHidesLod: no worldspace LOD in an interior
            // (an exterior-LOD backdrop is drawn behind everything in raster
            // and would cut through the rooms ray traced). A gameplay hide:
            // applied at once, no replacement hold.
            raw = true;
            reason = kLodInterior;
            ++s.interior;
        } else {
            raw = lodEngine
                ? LodEngineHiddenRaw(st, roots, s, &reason, &segSig, memo)
                : ChunkEngineHiddenRaw(st, terrainRootCulled, objectRootCulled, s);
        }
        if (verifyWalk && !interiorHides) {
            // Self-check: the old per-chunk walk must agree.
            ChunkResidencyStats scratch;
            uint8_t reason2 = kLodShown;
            uint64_t segSig2 = st.segMaskLive;
            const bool raw2 = LodEngineHiddenRaw(st, roots, scratch, &reason2, &segSig2, nullptr);
            ++verifyN;
            if (raw2 != raw || (raw && reason2 != reason) || segSig2 != segSig) {
                if (++verifyBad <= 3) {
                    _MESSAGE("FO4RemixPlugin: [PluginCpu] LOD walk verify MISMATCH key=%016llX "
                             "fast=%d/%u/%016llX old=%d/%u/%016llX",
                             (unsigned long long)key, raw ? 1 : 0, (unsigned)reason,
                             (unsigned long long)segSig, raw2 ? 1 : 0, (unsigned)reason2,
                             (unsigned long long)segSig2);
                }
            }
        }
        // LOD water hangs under "WaterLOD", not the terrain root, so the
        // chain walk cannot see TerrainLOD_HideAll (interiors, no-LOD
        // worldspaces) hide it: follow the terrain root's cull.
        if (!raw && terrainRootCulled &&
            st.resolverKind == SemanticCapture::ResolverKind::Water) {
            raw = true;
            reason = kLodRootHidden;
            ++s.lodRootHidden;
        }
        // Object LOD partly under attached cells: the engine hides those
        // cells' segments and draws the rest. The Remix mesh follows by a
        // shadow re-resolve that drops the hidden cells' triangles (see
        // LodSegmentVisibleRanges); held like a hide while what replaces
        // them is still resolving, at most replaceCap frames. Terrain cuts
        // and the loaded-area cut of object LOD rebuild the same way.
        if (lodEngine) {
            if (segSig != st.segMaskLive) {
                st.segMaskLive  = segSig;
                st.segMaskSince = currentFrame;
            }
            const bool partialKind = st.chunkSegmented || st.chunkKind == 2 ||
                                     (st.chunkKind == 1 && st.chunkExtent > 0.0f);
            // A block hidden by the loaded-area cut is rebuilt while hidden:
            // it shows again only once the mesh carries the new cut.
            const bool wantRefresh = (!raw || reason == kLodLoadedArea) &&
                                     st.submittedToRemix && partialKind &&
                                     st.segMaskLive != st.segMaskSubmitted;
            // Only a cell going away waits; segments coming back never do.
            const bool moreHidden = (st.segMaskLive >> 48) > (st.segMaskSubmitted >> 48);
            if (wantRefresh && moreHidden && !st.segRefreshPending && replaceCap > 0 &&
                currentFrame - st.segMaskSince < replaceCap && ReplacementPendingIn(st)) {
                ++s.heldForReplacement;  // wait for the full-detail cell
            } else {
                st.segRefreshPending = wantRefresh;
                if (wantRefresh) ScanMarkHotLocked(key);
            }
            if (st.segRefreshPending) ++s.segRefresh;
            if (!raw && st.segMaskLive != 0) ++s.partialSeg;
        }
        if (raw != st.chunkRawHidden) {
            // A raw change back to the applied verdict inside the hold was a flicker.
            if (raw == st.chunkEngineHidden) ++suppressed;
            st.chunkRawHidden = raw;
            st.chunkRawSince  = currentFrame;
        }
        if (raw) st.chunkHideReason = reason;
        if (!st.chunkRawHidden) st.chunkHeldForReplacement = false;
        if (st.chunkEngineHidden != st.chunkRawHidden &&
            currentFrame - st.chunkRawSince >= hold) {
            // Make-before-break: a chunk the engine replaced (level switch,
            // full-detail cell attached) stays until what replaces it is in
            // the Remix scene, at most replaceCap frames. The engine swaps
            // atomically; the plugin's replacement lags by its resolve.
            // Gameplay hides (app-cull, interiors) never wait.
            const bool replaceable = st.chunkRawHidden &&
                (reason == kLodDetached || reason == kLodSegHidden || reason == kLodGridCovered ||
                 reason == kLodLoadedArea);
            if (replaceable && replaceCap > 0 &&
                currentFrame - st.chunkRawSince < replaceCap && ReplacementPendingIn(st)) {
                st.chunkHeldForReplacement = true;
                ++s.heldForReplacement;
            } else {
                st.chunkEngineHidden = st.chunkRawHidden;
                st.chunkHeldForReplacement = false;
                if (st.chunkEngineHidden) st.chunkHideFrame = st.chunkRawSince;
                ++flips;
            }
        }
        if (st.chunkEngineHidden) ++s.hidden;
    }
    // Moved entries go after the walk (erasing invalidates the cached list).
    // Fires and the LOD tree walk bring them back, built where they are now.
    if (!s_moved.empty()) {
        static uint64_t s_movedTotal = 0, s_movedLogFrame = 0;
        s_movedTotal += s_moved.size();
        size_t released = 0;
        for (const PassKey key : s_moved) {
            auto it = g_drawableMap.find(key);
            if (it != g_drawableMap.end()) { EraseEntryLocked(it, "LodMoved"); ++released; }
        }
        if (s_movedLogFrame == 0 || currentFrame - s_movedLogFrame >= 600) {
            s_movedLogFrame = currentFrame;
            _MESSAGE("FO4RemixPlugin: [LodResidency] moved: released %zu LOD entries whose node "
                     "moved since their mesh was built (total %llu) at frame %llu",
                     released, (unsigned long long)s_movedTotal,
                     (unsigned long long)currentFrame);
        }
    }
    g_chunkStats = s;
    if (memo) {
        PerfLog::AddCount(PerfLog::Count::LodNodeReads, memo->nodeReads);
        PerfLog::AddCount(PerfLog::Count::LodSegRecords, memo->segRecords);
    }
    if (verifyWalk) {
        _MESSAGE("FO4RemixPlugin: [PluginCpu] LOD walk verify: chunks=%llu mismatches=%llu "
                 "fastNodeReads=%llu",
                 (unsigned long long)verifyN, (unsigned long long)verifyBad,
                 (unsigned long long)(memo ? memo->nodeReads : 0));
    }
    g_chunkFlips.fetch_add(flips, std::memory_order_relaxed);
    g_chunkRawSuppressed.fetch_add(suppressed, std::memory_order_relaxed);
}
} // namespace

// -------- Sweep cadence counter (Tick() rate-limits via this) --------
std::atomic<uint32_t> g_sweepCounter{0};

// -------- Load-screen resolve gate (see SetLoadingScreenActive) --------
// Set on the F4SE messaging thread, read on the render thread in Tick.
std::atomic<bool>     g_loadingScreenActive{false};
std::atomic<uint64_t> g_loadingScreenSinceFrame{0};
constexpr uint64_t    kLoadingGateFailsafeFrames = 3600;  // ~60s: clear a stuck flag

// -------- Resolve retry backoff --------
// Attempts 1-8 retry next frame, then the delay doubles per attempt:
// 2, 4, 8, ... capped at 512 frames. The tight window covers the async
// texture pipeline's normal latency: GPU readback lands in ~2-3 ticks and
// the worker-thread decode (2026-07-09) adds a few more -- backing off
// before both stages finish would add whole backoff delays to every
// texture-heavy drawable's pop-in.
constexpr uint64_t kMaxRetryDelayFrames   = 512;
constexpr uint64_t kCrashRetryDelayFrames = 120;
// Crash-catch count at which a key stops being retried until the next
// load-screen exit (see the blacklist notes in attemptResolve). 5 catches
// at the 120-frame backoff means >=10s of persistent faulting -- well past
// any transient mid-load race.
constexpr uint32_t kResolverCrashBlacklistCount = 5;

static uint64_t RetryDelayFrames(uint32_t attempts) {
    if (attempts <= 8) return 1;
    const uint32_t shift = (attempts - 8u < 10u) ? (attempts - 8u) : 10u;
    const uint64_t delay = 1ull << shift;
    return delay < kMaxRetryDelayFrames ? delay : kMaxRetryDelayFrames;
}

// -------- [ViewModel] first-person pipeline diagnostic (2026-07-18) --------
// User report: 1st-person arms/weapon are COMPLETELY INVISIBLE in the Remix
// window, yet the log proves the capture pipeline sees *1stPerson shapes at
// least once (skin registrations at load). This walks the player's
// 1st-person scene graph (PlayerCharacter::firstPersonSkeleton) once every
// ~2s on the game thread and cross-references every BSTriShape leaf against
// g_drawableMap, answering per shape: does the hook still fire for it
// (lastSeen age), did it resolve+submit, is it engine-app-culled (leaf flag
// or anywhere on the ancestor path), does it have live bones queued, and
// where is it in Beth world space relative to the player. One summary line
// per pass; leaf detail dumped on the first populated pass, then whenever
// the leaf count changes (weapon draw/holster) and every 10th pass.

// SEH-guarded bulk read (engine pointers can be mid-teardown). POD-only.
static bool PeekBytesGuarded(uintptr_t src, void* dst, size_t n) {
    __try {
        memcpy(dst, reinterpret_cast<const void*>(src), n);
        return true;
    } __except (1) {
        return false;
    }
}

struct VmLeaf {
    void*    geom       = nullptr;
    uint64_t flags      = 0;      // NiAVObject flags qword; bit0 = app-culled
    float    pos[3]     = {};     // m_worldTransform.pos (Beth coords)
    bool     culledPath = false;  // any ANCESTOR carried the app-culled bit
    bool     hasSkin    = false;  // +0x140 skinInstance non-null
    char     cls[48]    = {};
    char     name[64]   = {};
};

// Breadth-first walk of the 1P subtree. Ordinary C++ (vectors fine) -- every
// engine deref goes through the guarded peeks above, and class/name reads go
// through the already-guarded RTTI/name helpers.
static void WalkFpSubtree(uintptr_t root, std::vector<VmLeaf>& outLeaves,
                          uint32_t& outNodes) {
    struct QEntry { uintptr_t obj; bool culledPath; };
    constexpr size_t   kMaxNodes    = 1024;
    constexpr uint32_t kMaxChildren = 4096;
    std::vector<QEntry> queue;
    queue.reserve(64);
    queue.push_back({root, false});
    size_t head = 0;
    outNodes = 0;
    while (head < queue.size() && outNodes < kMaxNodes) {
        const QEntry qe = queue[head++];
        if (!qe.obj) continue;
        ++outNodes;

        uint64_t flags = 0;
        PeekQwordGuarded(qe.obj + 0x108, &flags);
        const bool culledHere = (flags & 1ull) != 0;

        char cls[48] = {};
        SemanticCapture::GetLeafClassName(reinterpret_cast<void*>(qe.obj),
                                          cls, sizeof(cls));

        if (std::strstr(cls, "TriShape")) {
            VmLeaf leaf;
            leaf.geom       = reinterpret_cast<void*>(qe.obj);
            leaf.flags      = flags;
            leaf.culledPath = qe.culledPath;
            std::memcpy(leaf.cls, cls, sizeof(leaf.cls));
            // NiTransform at +0x70: NiMatrix43 (0x30) then NiPoint3 pos.
            PeekBytesGuarded(qe.obj + 0x70 + 0x30, leaf.pos, sizeof(leaf.pos));
            uintptr_t skin = 0;
            PeekBytesGuarded(qe.obj + 0x140, &skin, sizeof(skin));
            leaf.hasSkin = skin != 0;
            PeekNameGuarded(leaf.geom, leaf.name, sizeof(leaf.name));
            outLeaves.push_back(leaf);
            continue;  // BSTriShape has no children worth walking
        }

        // Recurse into anything node-like (NiNode/BSFadeNode/
        // BSFlattenedBoneTree/...). NiNode::m_children NiTArray at +0x120:
        // m_data +0x128, m_emptyRunStart +0x132 (sparse -- skip nulls).
        if (std::strstr(cls, "Node") || std::strstr(cls, "Tree")) {
            uintptr_t data = 0;
            uint16_t emptyRunStart = 0;
            if (PeekBytesGuarded(qe.obj + 0x128, &data, sizeof(data)) && data &&
                PeekBytesGuarded(qe.obj + 0x132, &emptyRunStart,
                                 sizeof(emptyRunStart)) &&
                emptyRunStart <= kMaxChildren) {
                for (uint16_t i = 0; i < emptyRunStart; ++i) {
                    uintptr_t child = 0;
                    if (PeekBytesGuarded(data + (uintptr_t)i * 8, &child,
                                         sizeof(child)) && child) {
                        queue.push_back({child, qe.culledPath || culledHere});
                    }
                }
            }
        }
    }
}

// ---- [ViewModel] anchor tracking (2026-07-18) ----
// Diag pass 1-40 (this session's log) proved the full 1P pipeline works --
// capture fires every frame, resolves submit, bones queue -- but the whole
// graph lives in a synthetic origin-local space (body z~3, Pip-Boy z~89,
// weapon z~100 while the player stood at (-79683,90060,7827)), so the arms
// rendered at the map origin. The 1P skeleton's "Camera" bone marks the eye
// position in that space; Tick tracks it here and OnFrame adds
// delta = realCameraPos - camBonePos to every viewmodel translation.
// The mapping is a PURE TRANSLATION: the synthetic space is world-axis-
// aligned (the weapon sits along the real camera yaw in synthetic coords;
// aim/pitch is baked into the bone poses by the engine's animation).
std::mutex g_vmAnchorMx;
struct {
    bool active = false;
    SemanticCapture::ViewModelAnchor xf = {};
    // Diagnostics for the [ViewModel] pass line: the Camera bone and the
    // first-person NiCamera positions the anchor was built from.
    float bonePos[3] = {};
    float niCamPos[3] = {};
    bool  niCamOk = false;
} g_vmAnchor;

// ---- Pip-Boy screen feed state (2026-07-18 v2) ----
// See semantic_capture.h. Game-render-thread only (hkPresent publishes, Tick
// schedules, resolver consumes -- one thread); g_pipboyScreenKey is also
// read by feedWanted alongside the drawable map. Definitions of the API
// functions live near ClearDrawableMap below.
uint64_t g_pipboyScreenKey = 0;   // PassKey of the tagged Screen:0
uint64_t g_pipboyFeedSeq   = 0;
std::shared_ptr<const ExtractedTexture> g_pipboyFeedTex;

// POD mirror of NiTransform for the guarded bulk read (rot NiMatrix43
// [3][4], pos, scale) -- same layout skinned_meshes.cpp anchors on.
struct VmPodXf {
    float rot[3][4];
    float pos[3];
    float scale;
};
static_assert(sizeof(VmPodXf) == 0x40, "must mirror NiTransform layout");
static uintptr_t g_vmCachedRoot      = 0;  // fpRoot the cached bone belongs to
static uintptr_t g_vmCamBone         = 0;  // cached camera bone (NiNode*)
static uint32_t  g_vmRevalidateTick  = 0;
static bool      g_vmNoCamBoneLogged = false;

// BFS the 1P subtree for the camera bone: exact name "Camera" preferred,
// first name containing "camera" (CI) as fallback. Bounded like the diag
// walk; every deref guarded.
static uintptr_t FindFpCameraBone(uintptr_t root) {
    constexpr size_t   kMaxNodes    = 1024;
    constexpr uint32_t kMaxChildren = 4096;
    std::vector<uintptr_t> queue;
    queue.reserve(64);
    queue.push_back(root);
    size_t head = 0, visited = 0;
    uintptr_t partial = 0;
    while (head < queue.size() && visited < kMaxNodes) {
        const uintptr_t obj = queue[head++];
        if (!obj) continue;
        ++visited;

        char name[64] = {};
        if (PeekNameGuarded(reinterpret_cast<void*>(obj), name, sizeof(name)) &&
            name[0]) {
            if (_stricmp(name, "Camera") == 0) return obj;
            if (!partial && NameHasCI(name, "camera")) partial = obj;
        }

        char cls[48] = {};
        SemanticCapture::GetLeafClassName(reinterpret_cast<void*>(obj),
                                          cls, sizeof(cls));
        if (std::strstr(cls, "Node") || std::strstr(cls, "Tree")) {
            uintptr_t data = 0;
            uint16_t emptyRunStart = 0;
            if (PeekBytesGuarded(obj + 0x128, &data, sizeof(data)) && data &&
                PeekBytesGuarded(obj + 0x132, &emptyRunStart,
                                 sizeof(emptyRunStart)) &&
                emptyRunStart <= kMaxChildren) {
                for (uint16_t i = 0; i < emptyRunStart; ++i) {
                    uintptr_t child = 0;
                    if (PeekBytesGuarded(data + (uintptr_t)i * 8, &child,
                                         sizeof(child)) && child) {
                        queue.push_back(child);
                    }
                }
            }
        }
    }
    return partial;
}

// ---- Render-time frame snapshot ([Skinning] BoneSource=1, 2026-09-23) ----
// Run 17 proved the engine rewrites bones and the camera WHILE hkPresent
// runs ([AnimSync] bone movedDuringTick 230/1069, camera 160/1800) but never
// builds render passes then (firesDuringTick=0): Present overlaps the next
// frame's update, and the render passes of a frame are built after its
// update and before its Present. So the state the game drew is exactly what
// the GetRenderPasses detour sees. The first fire of each frame latches the
// camera and the 1P camera bone here; skinned shapes snapshot their bones
// (SkinnedMeshes::CaptureAtRender); rigid parts keep their fire-time pose.
std::atomic<uint64_t> g_renderSnapFrame{UINT64_MAX};
std::mutex g_renderCamBoneMx;
uintptr_t  g_renderCamBonePtr   = 0;
VmPodXf    g_renderCamBoneXf    = {};
uint64_t   g_renderCamBoneFrame = 0;
bool       g_renderCamBoneValid = false;

// The first-person camera the engine renders from: FirstPersonState's
// NiCamera world transform (+0x50) and ADS blend (+0x78), the inputs of
// FirstPersonState::GetTranslation (1.11.191 0x141020B20).
struct FirstPersonCameraSample {
    uintptr_t niCam = 0;
    VmPodXf   niCamXf = {};
    bool      niCamOk = false;
    float     blend = 0.0f;
    bool      blendOk = false;
};
FirstPersonCameraSample g_renderFpCam = {};  // under g_renderCamBoneMx

// PlayerCamera cameraStates[0], the FirstPersonState (1.11.191: global
// 0x1430DBD58, state setup 0x141024F50). 0 when unavailable.
static uintptr_t PeekFirstPersonState() {
    static const GameAddr::Global<uintptr_t> s_playerCamera(GameAddr::PlayerCameraSingleton);
    const uintptr_t* ppCam = s_playerCamera.GetPtr();
    uintptr_t cam = 0, state = 0;
    if (!ppCam || !PeekBytesGuarded(reinterpret_cast<uintptr_t>(ppCam), &cam, sizeof(cam)) ||
        !cam ||
        !PeekBytesGuarded(cam + Layout::PlayerCamera::kFirstPersonState, &state, sizeof(state))) {
        return 0;
    }
    return state;
}

static FirstPersonCameraSample ReadFirstPersonCamera() {
    FirstPersonCameraSample s;
    const uintptr_t state = PeekFirstPersonState();
    if (!state) return s;
    float blend = 0.0f;
    if (PeekBytesGuarded(state + Layout::FirstPersonState::kAdsBlend, &blend, sizeof(blend)) &&
        std::isfinite(blend)) {
        s.blend = std::clamp(blend, 0.0f, 1.0f);
        s.blendOk = true;
    }
    if (PeekBytesGuarded(state + Layout::FirstPersonState::kNiCamera, &s.niCam, sizeof(s.niCam)) &&
        s.niCam &&
        PeekBytesGuarded(s.niCam + Layout::NiAVObject::kWorldRotate, &s.niCamXf, sizeof(s.niCamXf))) {
        bool ok = true;
        for (int r = 0; ok && r < 3; ++r) {
            ok = std::isfinite(s.niCamXf.pos[r]) && std::fabs(s.niCamXf.pos[r]) < 1.0e7f;
            for (int c = 0; ok && c < 3; ++c) {
                ok = s.niCamXf.rot[r][c] > -4.0f && s.niCamXf.rot[r][c] < 4.0f;
            }
        }
        s.niCamOk = ok;
    }
    return s;
}

static void CaptureRenderFrameSnapshot(uint64_t frame) {
    Camera::LatchRender(frame);
    const uintptr_t bonePtr = g_vmCamBone;  // written by Tick; a stale value only fails the read
    VmPodXf xf = {};
    const bool ok = bonePtr && PeekBytesGuarded(bonePtr + 0x70, &xf, sizeof(xf));
    const FirstPersonCameraSample fp = ReadFirstPersonCamera();
    std::lock_guard<std::mutex> lk(g_renderCamBoneMx);
    g_renderCamBonePtr   = bonePtr;
    g_renderCamBoneXf    = xf;
    g_renderCamBoneFrame = frame;
    g_renderCamBoneValid = ok;
    g_renderFpCam        = fp;
}

// The first-person camera as of the last rendered frame, if the snapshot
// belongs to the frame this Present shows.
static bool TakeRenderFirstPersonCamera(uint64_t curFrame, FirstPersonCameraSample& out) {
    std::lock_guard<std::mutex> lk(g_renderCamBoneMx);
    if (g_renderCamBoneFrame + 1 < curFrame) return false;
    out = g_renderFpCam;
    return out.niCamOk || out.blendOk;
}

// The 1P camera bone as of the last rendered frame, if it is the bone the
// anchor tracks and the snapshot belongs to the frame this Present shows.
static bool TakeRenderCamBone(uintptr_t bonePtr, uint64_t curFrame, VmPodXf& out) {
    std::lock_guard<std::mutex> lk(g_renderCamBoneMx);
    if (!g_renderCamBoneValid || g_renderCamBonePtr != bonePtr ||
        g_renderCamBoneFrame + 1 < curFrame) {
        return false;
    }
    out = g_renderCamBoneXf;
    return true;
}

// ---- 1P skeleton NiCamera frustum (2026-09-26) ----
// skeleton.nif (1st person): "Camera" NiNode -> unnamed NiNode -> NiCamera
// driven by a BSFrustumFOVController. Found under the tracked camera bone
// (two levels, guarded), cached per bone, frustum read each Tick. NiCamera
// frustum at +0x160 (camera.cpp: left, right, top, bottom, near, far).
static uintptr_t g_vmFpCamBoneOf = 0;   // camera bone the cache belongs to
static uintptr_t g_vmFpNiCamera  = 0;
static float     g_vmFpTanX = 0.0f, g_vmFpTanY = 0.0f;  // under g_vmAnchorMx
static bool      g_vmFpFrustumOk = false;               // under g_vmAnchorMx

static uintptr_t FindNiCameraUnder(uintptr_t node, int depth) {
    if (!node || depth > 2) return 0;
    uintptr_t data = 0;
    uint16_t count = 0;
    if (!PeekBytesGuarded(node + 0x128, &data, sizeof(data)) || !data ||
        !PeekBytesGuarded(node + 0x132, &count, sizeof(count)) || count > 64) {
        return 0;
    }
    for (uint16_t i = 0; i < count; ++i) {
        uintptr_t child = 0;
        if (!PeekBytesGuarded(data + (uintptr_t)i * 8, &child, sizeof(child)) || !child) continue;
        char cls[48] = {};
        SemanticCapture::GetLeafClassName(reinterpret_cast<void*>(child), cls, sizeof(cls));
        if (std::strcmp(cls, "NiCamera") == 0) return child;
        if (std::strstr(cls, "Node")) {
            if (const uintptr_t found = FindNiCameraUnder(child, depth + 1)) return found;
        }
    }
    return 0;
}

static void UpdateFirstPersonCameraFrustum(uintptr_t camBone) {
    bool ok = false;
    float tx = 0.0f, ty = 0.0f;
    if (camBone) {
        if (g_vmFpCamBoneOf != camBone) {
            g_vmFpCamBoneOf = camBone;
            g_vmFpNiCamera = FindNiCameraUnder(camBone, 0);
            _MESSAGE("FO4RemixPlugin: [ViewModel] 1P skeleton NiCamera %p under camera bone %p",
                     (void*)g_vmFpNiCamera, (void*)camBone);
        }
        float fr[6] = {};
        if (g_vmFpNiCamera && PeekBytesGuarded(g_vmFpNiCamera + 0x160, fr, sizeof(fr))) {
            tx = (fr[1] - fr[0]) * 0.5f;
            ty = (fr[2] - fr[3]) * 0.5f;
            // Unit-distance slopes: 0.05..10 covers ~6..169 degrees.
            ok = tx > 0.05f && tx < 10.0f && ty > 0.05f && ty < 10.0f && fr[4] > 0.0f;
        }
    } else {
        g_vmFpCamBoneOf = 0;
        g_vmFpNiCamera = 0;
    }
    std::lock_guard<std::mutex> lk(g_vmAnchorMx);
    g_vmFpTanX = tx;
    g_vmFpTanY = ty;
    g_vmFpFrustumOk = ok;
}

// ---- Aim-down-sights camera offset ([ViewModel] SightOffset) ----
// FirstPersonState::GetTranslation (0x141020B20) puts the game camera at the
// world position of the 1P NiCamera plus the weapon's zoom-data camera offset
// times the ADS blend, while the weapon is drawn. The offset's x, y and z run
// along the NiCamera's world rows. FirstPersonState::Update (0x14101FFC0)
// moves the blend toward 1 while aiming and toward 0 otherwise. The zoom data
// is the equipped weapon instance's, or the WEAP form's when the weapon has
// no instance data. The weapon is the equipped item with equip index 0, the
// default weapon slot. The view model is drawn from that camera, so its
// anchor moves by the same offset.
namespace {
struct SightOffset {
    const char* reject = nullptr;  // why no offset applies; null when one does
    // Raw reads, for the diagnostics line.
    uintptr_t cam = 0, state = 0, owner = 0, niCam = 0, current = 0;
    int       currentIndex = -1;   // cameraStates slot of currentState, -1 = none
    uint32_t  flags = 0;           // Actor +0x134
    float     blend = 0.0f;        // ADS blend
    uint32_t  zoomFormId = 0;
    float     local[3] = {};       // zoom-data camera offset
    float     synth[3] = {};       // applied offset in the 1P space
};

bool PeekU32(uintptr_t addr, uint32_t& v) {
    return PeekBytesGuarded(addr, &v, sizeof(v));
}

bool PeekPtr(uintptr_t addr, uintptr_t& v) {
    v = 0;
    return PeekBytesGuarded(addr, &v, sizeof(v)) && v != 0;
}

// The equipped weapon's zoom data, as GetTranslation picks it: the instance
// data's when the weapon has instance data, else the form's.
uintptr_t FindWeaponZoomData(uintptr_t player, const char*& reject) {
    uintptr_t process = 0, middleHigh = 0, items = 0;
    uint32_t count = 0;
    if (!PeekPtr(player + Layout::PlayerCharacter::kCurrentProcess, process) ||
        !PeekPtr(process + Layout::AIProcess::kMiddleHigh, middleHigh) ||
        !PeekPtr(middleHigh + Layout::MiddleHighProcessData::kEquippedItems, items) ||
        !PeekU32(middleHigh + Layout::MiddleHighProcessData::kEquippedItemCount, count) ||
        count > 64) {
        reject = "no equipped-item list";
        return 0;
    }
    for (uint32_t i = 0; i < count; ++i) {
        const uintptr_t item = items + (uintptr_t)i * Layout::EquippedItem::kSize;
        uint32_t index = UINT32_MAX;
        if (!PeekU32(item + Layout::EquippedItem::kEquipIndex, index) || index != 0) continue;
        uintptr_t form = 0;
        uint8_t type = 0;
        if (!PeekPtr(item + Layout::EquippedItem::kForm, form) ||
            !PeekBytesGuarded(form + Layout::TESForm::kFormType, &type, sizeof(type)) ||
            type != Layout::TESObjectWEAP::kFormType) {
            reject = "no weapon in the default slot";
            return 0;
        }
        uintptr_t instance = 0, zoom = 0;
        if (PeekPtr(item + Layout::EquippedItem::kInstance, instance)) {
            PeekPtr(instance + Layout::WeaponInstanceData::kZoomData, zoom);
        } else {
            PeekPtr(form + Layout::TESObjectWEAP::kZoomData, zoom);
        }
        if (!zoom) reject = "weapon has no zoom data";
        return zoom;
    }
    reject = "nothing equipped in the default slot";
    return 0;
}

// Addresses (1.11.191): g_playerCamera 0x1430DBD58 (PlayerCamera ctor
// 0x141024A50 stores it). cameraStates[] at +0xE0, one pointer per state;
// slot 0 holds the FirstPersonState the state setup 0x141024F50 allocates
// (owner at +0x18, NiCamera at +0x50, blend at +0x78, which
// FirstPersonState::Update 0x14101FFC0 ramps). currentState at +0x28
// (PlayerCamera::IsInState 0x14102B090 compares it with cameraStates[i]).
// The weapon-drawn test is GetTranslation's ((Actor+0x134 & 0xE) > 5).
bool ReadSightOffset(SightOffset& out, const FirstPersonCameraSample& fp) {
    static const GameAddr::Global<uintptr_t> s_playerCamera(GameAddr::PlayerCameraSingleton);
    const uintptr_t* ppCam = s_playerCamera.GetPtr();
    if (!ppCam || !PeekPtr(reinterpret_cast<uintptr_t>(ppCam), out.cam)) {
        out.reject = "no PlayerCamera";
        return false;
    }
    PeekPtr(out.cam + Layout::PlayerCamera::kCurrentState, out.current);
    for (int i = 0; out.current && i < Layout::PlayerCamera::kStateCount; ++i) {
        uintptr_t slot = 0;
        if (PeekPtr(out.cam + Layout::PlayerCamera::kFirstPersonState + (uintptr_t)i * 8, slot) &&
            slot == out.current) {
            out.currentIndex = i;
            break;
        }
    }
    if (!PeekPtr(out.cam + Layout::PlayerCamera::kFirstPersonState, out.state)) {
        out.reject = "no first-person state";
        return false;
    }
    PeekPtr(out.state + Layout::FirstPersonState::kCamera, out.owner);
    out.niCam = fp.niCam;
    if (!fp.blendOk) {
        out.reject = "bad ADS blend";
        return false;
    }
    out.blend = fp.blend;
    const uintptr_t player = BsExtraction::GetPlayerRefPtr();
    const bool flagsOk =
        player && PeekU32(player + Layout::PlayerCharacter::kActorStateFlags, out.flags);
    if (out.owner != out.cam) {
        out.reject = "first-person state owner is not the PlayerCamera";
        return false;
    }
    if (!out.niCam || !fp.niCamOk) {
        out.reject = "no first-person NiCamera";
        return false;
    }
    if (out.blend <= 0.0f) {
        out.reject = "not aiming";
        return false;
    }
    if (!flagsOk) {
        out.reject = "no player";
        return false;
    }
    if ((out.flags & 0xEu) <= 5u) {
        out.reject = "weapon not drawn";
        return false;
    }
    const uintptr_t zoom = FindWeaponZoomData(player, out.reject);
    if (!zoom) return false;
    float off[3] = {};
    if (!PeekU32(zoom + Layout::TESForm::kFormID, out.zoomFormId) ||
        !PeekBytesGuarded(zoom + Layout::BGSZoomData::kCameraOffset, off, sizeof(off))) {
        out.reject = "unreadable zoom data";
        return false;
    }
    for (int k = 0; k < 3; ++k) out.local[k] = off[k];
    for (float v : off) {
        if (!std::isfinite(v) || std::fabs(v) > 64.0f) {
            out.reject = "implausible zoom offset";
            return false;
        }
    }
    const VmPodXf& xf = fp.niCamXf;
    for (int k = 0; k < 3; ++k) {
        out.synth[k] = out.blend * (off[0] * xf.rot[0][k] + off[1] * xf.rot[1][k] +
                                    off[2] * xf.rot[2][k]);
    }
    return true;
}

// Moves the anchor by the sight offset. Logs every change of outcome (the
// reject reason, or applied) with the raw reads, and the first applied
// sample of each aim; at most 32 lines a session together.
void ApplySightOffset(SemanticCapture::ViewModelAnchor& anchor,
                      const FirstPersonCameraSample& fp) {
    static const char* s_lastReject = "";
    static bool s_aiming = false;
    static int s_logs = 0;
    SightOffset so;
    const bool applied = ReadSightOffset(so, fp);
    if (applied) {
        for (int k = 0; k < 3; ++k) anchor.pos[k] += so.synth[k];
    }
    const char* outcome = applied ? "applied" : (so.reject ? so.reject : "?");
    const bool aimStart = applied && !s_aiming;
    s_aiming = so.blend > 0.0f;
    if ((outcome == s_lastReject && !aimStart) || s_logs >= 32) return;
    s_lastReject = outcome;
    ++s_logs;
    if (applied) {
        _MESSAGE("FO4RemixPlugin: [ViewModel] ads anchor=camera bone + sight offset "
                 "zoom=%08X offset=(%.2f,%.2f,%.2f) blend=%.2f applied=(%.2f,%.2f,%.2f) "
                 "state=%d flags=%08X",
                 so.zoomFormId, so.local[0], so.local[1], so.local[2], so.blend,
                 so.synth[0], so.synth[1], so.synth[2], so.currentIndex, so.flags);
    } else {
        _MESSAGE("FO4RemixPlugin: [ViewModel] ads anchor=camera bone, no sight offset (%s) "
                 "cam=%p state=%p owner=%p niCam=%p current=%p(slot %d) blend=%.3f "
                 "flags=%08X zoom=%08X offset=(%.2f,%.2f,%.2f)",
                 outcome, (void*)so.cam, (void*)so.state, (void*)so.owner, (void*)so.niCam,
                 (void*)so.current, so.currentIndex, so.blend, so.flags, so.zoomFormId,
                 so.local[0], so.local[1], so.local[2]);
    }
}
}  // namespace

// Once per Tick (game thread): refresh the anchor snapshot OnFrame reads.
static void UpdateViewModelAnchor() {
    const uintptr_t fpRoot = BsExtraction::GetPlayerFirstPersonRootPtr();
    bool active = false;
    SemanticCapture::ViewModelAnchor anchor = {};
    if (fpRoot) {
        uint64_t rootFlags = 0;
        const bool flagsOk = PeekQwordGuarded(fpRoot + 0x108, &rootFlags);
        // Root app-culled = the engine is not showing the 1P graph
        // (3rd person, furniture, scenes) -> viewmodel hidden.
        if (flagsOk && (rootFlags & 1ull) == 0) {
            bool needSearch = g_vmCamBone == 0 || g_vmCachedRoot != fpRoot;
            // Periodic revalidation: the cached pointer could be recycled
            // into a different object without the root changing.
            if (!needSearch && ++g_vmRevalidateTick >= 300) {
                g_vmRevalidateTick = 0;
                char nm[64] = {};
                if (!PeekNameGuarded(reinterpret_cast<void*>(g_vmCamBone),
                                     nm, sizeof(nm)) ||
                    !NameHasCI(nm, "camera")) {
                    needSearch = true;
                }
            }
            if (needSearch) {
                g_vmCamBone = FindFpCameraBone(fpRoot);
                g_vmCachedRoot = fpRoot;
                if (g_vmCamBone) {
                    char nm[64] = {};
                    PeekNameGuarded(reinterpret_cast<void*>(g_vmCamBone),
                                    nm, sizeof(nm));
                    _MESSAGE("FO4RemixPlugin: [ViewModel] camera bone \"%s\" "
                             "at %p under fpRoot=%p",
                             nm, (void*)g_vmCamBone, (void*)fpRoot);
                } else if (!g_vmNoCamBoneLogged) {
                    g_vmNoCamBoneLogged = true;
                    _MESSAGE("FO4RemixPlugin: [ViewModel] no camera bone found "
                             "in the 1P skeleton -- viewmodel stays hidden "
                             "(modded skeleton without a Camera node?)");
                }
            }
            VmPodXf bone = {};
            // BoneSource=1: the camera bone as the game rendered it (same
            // snapshot moment as the latched camera and the 1P bones).
            const bool fromRender = g_config.skinnedBoneSource == 1 && g_vmCamBone &&
                TakeRenderCamBone(g_vmCamBone, Diagnostics::CurrentFrameIndex(), bone);
            if (g_vmCamBone &&
                (fromRender ||
                 PeekBytesGuarded(g_vmCamBone + 0x70, &bone, sizeof(bone)))) {
                // Plausibility gate: a recycled pointer usually fails long
                // before a garbage matrix reaches the composed transform.
                bool ok = bone.scale > 1.0e-4f && bone.scale < 1.0e3f;
                for (int r = 0; ok && r < 3; ++r) {
                    for (int c = 0; c < 3; ++c) {
                        if (!(bone.rot[r][c] > -4.0f && bone.rot[r][c] < 4.0f)) {
                            ok = false;
                            break;
                        }
                    }
                    if (!(bone.pos[r] > -1.0e7f && bone.pos[r] < 1.0e7f)) ok = false;
                }
                if (ok) {
                    for (int r = 0; r < 3; ++r) {
                        for (int c = 0; c < 3; ++c) {
                            anchor.rot[r][c] = bone.rot[r][c];
                        }
                        anchor.pos[r] = bone.pos[r];
                    }
                    anchor.scale = bone.scale;
                    active = true;
                } else {
                    g_vmCamBone = 0;  // recycled object -> re-search next tick
                }
            } else {
                g_vmCamBone = 0;  // stale pointer -> re-search next tick
            }
        }
    }
    UpdateFirstPersonCameraFrustum(active ? g_vmCamBone : 0);
    const float bonePos[3] = { anchor.pos[0], anchor.pos[1], anchor.pos[2] };
    FirstPersonCameraSample fp;
    if (active) {
        // BoneSource=1: the camera as the game rendered it, like the bone.
        if (g_config.skinnedBoneSource != 1 ||
            !TakeRenderFirstPersonCamera(Diagnostics::CurrentFrameIndex(), fp)) {
            fp = ReadFirstPersonCamera();
        }
        anchor.adsBlend = fp.blendOk ? fp.blend : 0.0f;
        // GetTranslation places the game camera at the NiCamera, not at the
        // bone. The rotation stays the bone's (the BoneConventionFix basis).
        if (g_config.viewModelAnchorNiCamera && fp.niCamOk) {
            for (int k = 0; k < 3; ++k) anchor.pos[k] = fp.niCamXf.pos[k];
        }
        if (g_config.viewModelSightOffset) ApplySightOffset(anchor, fp);
    }
    std::lock_guard<std::mutex> lk(g_vmAnchorMx);
    g_vmAnchor.active = active;
    g_vmAnchor.xf = anchor;
    g_vmAnchor.niCamOk = active && fp.niCamOk;
    for (int k = 0; k < 3; ++k) {
        g_vmAnchor.bonePos[k] = bonePos[k];
        g_vmAnchor.niCamPos[k] = fp.niCamXf.pos[k];
    }
}

// [ViewModel] rigid-part pose freshness (2026-07-18 lag report): rigid 1P
// transforms used to update only at GetRenderPasses fire time -- that is
// state from the frame being RENDERED, while the camera snapshot hkPresent
// takes reads the LIVE cameraNode, which the engine's overlapped main-
// thread update may already have advanced to the next frame. Net effect:
// the weapon/Pip-Boy (rigid) trailed the camera by up to a frame while the
// arms (bones read at Tick) did not. Re-read every rigid viewmodel
// transform HERE, at the same moment the camera and anchor reads happen,
// so all camera-glued state is sampled together. ~40 guarded reads/tick.
static void RefreshViewModelRigidPoses() {
    std::lock_guard<PerfLog::TimedMutex> lock(g_drawableMutex);
    for (const PassKey key : g_viewModelKeys) {
        auto it = g_drawableMap.find(key);
        if (it == g_drawableMap.end()) continue;
        SemanticCapture::DrawableState& st = it->second;
        if (st.isSkinnedActor || !st.geometry) continue;
        VmPodXf xf = {};
        if (!PeekBytesGuarded(reinterpret_cast<uintptr_t>(st.geometry) + 0x70,
                              &xf, sizeof(xf))) {
            continue;
        }
        float live[3][4];
        SemanticCapture::BuildRemixTransform(
            *reinterpret_cast<const NiTransform*>(&xf), live);
        if (!st.liveTransformValid ||
            std::memcmp(st.liveWorldTransform, live, sizeof(live)) != 0) {
            std::memcpy(st.liveWorldTransform, live, sizeof(live));
            st.liveTransformValid = true;
            if (!st.poseDirty) {
                st.poseDirty = true;
                g_dirtyPoses.push_back(key);
            }
        }
    }
}

// ---- Rigid attachment pose sync (2026-09-23, [Skinning] SyncRigidAttachments) ----
// Skinned parts get their bone world transforms read in Tick (hkPresent),
// but a rigid part hanging off the same skeleton -- rigid hair, the NPC's
// weapon and its mods, a helmet -- got its pose only from the GetRenderPasses
// fire, i.e. the moment the engine RENDERED the frame. FO4 overlaps its main-
// thread update with rendering, so at Present the bones can already hold a
// later (or a partially advanced) pose than the one the fire captured, and
// the gap varies frame to frame: the part runs ahead of / behind the body.
// This pass re-reads every such part's NiAVObject world transform in the
// same Tick pass as the bone read, so body and attachments are sampled
// together, and TickOwnsPose() stops the fire hook from overwriting it.
// Cost: one guarded 64-byte read + BuildRemixTransform + memcmp per part.
//
// True when Tick (not the fire hook) owns this entry's live pose. Only for
// submitted rigid parts: before submit nothing reads the pose for placement,
// and the fire hook keeps it current for the sweep's distance probe.
inline bool TickOwnsPose(const SemanticCapture::DrawableState& st) {
    if (!g_config.skinnedSyncRigidAttachments || !g_config.skinningEnabled) return false;
    // BoneSource=1: the fire-time pose IS the render-time sample the bones
    // and camera are taken from; the fire keeps ownership.
    if (g_config.skinnedBoneSource == 1) return false;
    if (!st.submittedToRemix || st.isSkinnedActor) return false;
    return st.actorAttached || (st.isViewModel && g_config.viewModelEnabled);
}

// Caller holds g_drawableMutex. -1 = not read (skipped / failed), 0 = read
// and unchanged, 1 = moved (queued for OnFrame).
static int RefreshRigidPoseLocked(PassKey key, SemanticCapture::DrawableState& st) {
    if (st.isSkinnedActor || !st.geometry || !st.submittedToRemix) return -1;
    if (IsGeometryDeadPendingLocked(st.geometry)) return -1;
    VmPodXf xf = {};
    if (!PeekBytesGuarded(reinterpret_cast<uintptr_t>(st.geometry) + 0x70,
                          &xf, sizeof(xf))) {
        ++g_rigidSyncFailed;
        return -1;
    }
    // Plausibility gate (same bounds as the bone read): a recycled address
    // must not fling the part across the map.
    bool ok = xf.scale > 1.0e-4f && xf.scale < 1.0e3f;
    for (int r = 0; ok && r < 3; ++r) {
        if (!(xf.pos[r] > -1.0e7f && xf.pos[r] < 1.0e7f)) ok = false;
        for (int c = 0; ok && c < 3; ++c) {
            if (!(xf.rot[r][c] > -4.0f && xf.rot[r][c] < 4.0f)) ok = false;
        }
    }
    if (!ok) {
        ++g_rigidSyncFailed;
        return -1;
    }
    ++g_rigidSyncRead;
    float live[3][4];
    SemanticCapture::BuildRemixTransform(*reinterpret_cast<const NiTransform*>(&xf), live);
    // Bitwise: an unchanged part costs nothing downstream; any change, however
    // small, is queued (OnFrame skips the deadband for these parts).
    if (st.liveTransformValid &&
        std::memcmp(st.liveWorldTransform, live, sizeof(live)) == 0) {
        return 0;
    }
    std::memcpy(st.liveWorldTransform, live, sizeof(live));
    st.liveTransformValid = true;
    ++g_rigidSyncMoved;
    if (!st.poseDirty) {
        st.poseDirty = true;
        g_dirtyPoses.push_back(key);
    }
    return 1;
}

// Tick, immediately after SkinnedMeshes::UpdateAndQueue. Every key, every
// tick: no throttle, no stale/visibility skip (a part the engine stopped
// drawing still shows in reflections and must follow its actor), no cache.
//
// Per-owner hold (2026-09-23 follow-up): ownerStatus is what
// SkinnedMeshes::UpdateAndQueue did with each owner's drawn skinned parts
// this tick. When an owner's bones were throttled, held (residency interval)
// or failed to read, its attachments are NOT re-read either -- they keep
// last tick's pose, exactly like the body -- so body and attachments always
// come from the same tick. The window counters make any remaining mismatch
// visible in the [RigidSync] line.
static void RefreshRigidAttachmentPoses(
        bool includeViewModel,
        const std::unordered_map<uintptr_t, uint8_t>& ownerStatus) {
    const auto t0 = std::chrono::steady_clock::now();
    size_t actorParts = 0, vmParts = 0;
    bool tickMismatch = false;
    // Owners with some parts sent and others skipped/failed on one tick
    // (should be 0: throttle verdicts are per owner now).
    for (const auto& [owner, f] : ownerStatus) {
        if ((f & SkinnedMeshes::kOwnerSent) &&
            (f & (SkinnedMeshes::kOwnerSkipped | SkinnedMeshes::kOwnerFailed))) {
            ++g_rigidSyncOwnerSplit;
            tickMismatch = true;
        }
    }
    auto refresh = [&](PassKey key, SemanticCapture::DrawableState& st) {
        const uintptr_t owner = st.animOwner;
        uint8_t f = 0;
        bool known = false;
        if (owner != 0) {
            auto sIt = ownerStatus.find(owner);
            if (sIt != ownerStatus.end()) { f = sIt->second; known = true; }
        }
        if (f & (SkinnedMeshes::kOwnerSkipped | SkinnedMeshes::kOwnerFailed)) {
            ++g_rigidSyncHeld;  // body kept last tick's bones: keep this too
            return;
        }
        if (RefreshRigidPoseLocked(key, st) != 1) return;
        if (owner == 0) {
            ++g_rigidSyncMovedNoOwner;
        } else if (f & SkinnedMeshes::kOwnerSent) {
            ++g_rigidSyncMovedWithBones;
        } else if (known) {
            // Bones read, identical to the last set, yet the attachment moved.
            ++g_rigidSyncMovedBonesStill;
            tickMismatch = true;
        } else {
            // No drawn skinned part for this owner this tick.
            ++g_rigidSyncMovedNoBones;
        }
    };
    {
        std::lock_guard<PerfLog::TimedMutex> lock(g_drawableMutex);
        actorParts = g_actorRigidKeys.size();
        vmParts = includeViewModel ? g_viewModelKeys.size() : 0;
        for (const PassKey key : g_actorRigidKeys) {
            auto it = g_drawableMap.find(key);
            if (it == g_drawableMap.end()) continue;
            refresh(key, it->second);
        }
        if (includeViewModel) {
            for (const PassKey key : g_viewModelKeys) {
                auto it = g_drawableMap.find(key);
                if (it == g_drawableMap.end()) continue;
                if (it->second.actorAttached) continue;  // done above
                refresh(key, it->second);
            }
        }
    }
    if (tickMismatch) ++g_rigidSyncMismatchTicks;
    g_rigidSyncNs += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - t0).count();
    if (++g_rigidSyncTicks >= 1800) {
        const double t = (double)g_rigidSyncTicks;
        _MESSAGE("FO4RemixPlugin: [RigidSync] per tick over %llu: parts=%zu+%zuvm read=%.1f "
                 "moved=%.1f failed=%.2f held=%.1f | moved with: bones=%.1f bonesStill=%.2f "
                 "noBones=%.2f noOwner=%.2f | ownerSplit=%llu mismatchTicks=%llu cost=%.1fus",
                 (unsigned long long)g_rigidSyncTicks, actorParts, vmParts,
                 g_rigidSyncRead / t, g_rigidSyncMoved / t, g_rigidSyncFailed / t,
                 g_rigidSyncHeld / t, g_rigidSyncMovedWithBones / t,
                 g_rigidSyncMovedBonesStill / t, g_rigidSyncMovedNoBones / t,
                 g_rigidSyncMovedNoOwner / t,
                 (unsigned long long)g_rigidSyncOwnerSplit,
                 (unsigned long long)g_rigidSyncMismatchTicks,
                 g_rigidSyncNs / t / 1000.0);
        g_rigidSyncRead = g_rigidSyncMoved = g_rigidSyncFailed = 0;
        g_rigidSyncHeld = g_rigidSyncMovedWithBones = g_rigidSyncMovedBonesStill = 0;
        g_rigidSyncMovedNoBones = g_rigidSyncMovedNoOwner = 0;
        g_rigidSyncOwnerSplit = g_rigidSyncMismatchTicks = 0;
        g_rigidSyncTicks = g_rigidSyncNs = 0;
    }
}

// [AnimSync] end-of-Tick probe (runs from Tick's scope guard, i.e. just
// before OnFrame). Answers "is the engine mutating the scene graph while
// hkPresent runs?": if the camera or a moving bone read early in Tick has
// already changed by the end of Tick, reads taken at different points of
// Present come from different engine frames -- the latched camera keeps
// the view in step with the bones, and this line says how often it had to.
static void AnimSyncProbeTick() {
    static uint64_t s_ticks = 0, s_camLatched = 0, s_camDrift = 0,
                    s_boneProbed = 0, s_boneDrift = 0, s_firesDuringTickLast = 0;
    static float s_camMaxPos = 0.0f, s_camMaxRot = 0.0f, s_boneMax = 0.0f;
    ++s_ticks;
    float p = 0.0f, r = 0.0f;
    if (Camera::LatchDrift(p, r)) {
        ++s_camLatched;
        if (p > 0.0f || r > 0.0f) {
            ++s_camDrift;
            s_camMaxPos = (std::max)(s_camMaxPos, p);
            s_camMaxRot = (std::max)(s_camMaxRot, r);
        }
    }
    float b = 0.0f;
    if (SkinnedMeshes::ProbeBoneDrift(b)) {
        ++s_boneProbed;
        if (b > 0.0f) {
            ++s_boneDrift;
            s_boneMax = (std::max)(s_boneMax, b);
        }
    }
    if (s_ticks >= 1800) {
        const uint64_t firesDuring = g_firesDuringTick.load(std::memory_order_relaxed);
        char tids[160] = {};
        size_t used = 0;
        for (const auto& slot : g_fireTids) {
            const uint32_t t = slot.load(std::memory_order_relaxed);
            if (!t || used + 12 >= sizeof(tids)) continue;
            used += (size_t)snprintf(tids + used, sizeof(tids) - used, "%s%u",
                                     used ? "," : "", t);
        }
        _MESSAGE("FO4RemixPlugin: [AnimSync] over %llu ticks: camera latched=%llu "
                 "movedDuringTick=%llu (max %.2f units, %.4f rot) | bone probed=%llu "
                 "movedDuringTick=%llu (max %.2f units) | firesDuringTick=%llu | "
                 "tickThread=%lu fireThreads=%s | LatchWithBones=%d",
                 (unsigned long long)s_ticks, (unsigned long long)s_camLatched,
                 (unsigned long long)s_camDrift, s_camMaxPos, s_camMaxRot,
                 (unsigned long long)s_boneProbed, (unsigned long long)s_boneDrift, s_boneMax,
                 (unsigned long long)(firesDuring - s_firesDuringTickLast),
                 (unsigned long)GetCurrentThreadId(), used ? tids : "none",
                 g_config.cameraLatchWithBones ? 1 : 0);
        s_firesDuringTickLast = firesDuring;
        s_ticks = s_camLatched = s_camDrift = s_boneProbed = s_boneDrift = 0;
        s_camMaxPos = s_camMaxRot = s_boneMax = 0.0f;
    }
}

static void ViewModelDiagTick(uint64_t currentFrame) {
    constexpr uint32_t kPeriodTicks   = 120;  // ~2s
    constexpr uint32_t kMaxPasses     = 90;
    constexpr uint32_t kMaxDetailLines = 240;
    static uint32_t s_sinceLast   = kPeriodTicks;  // first eligible tick logs
    static uint32_t s_passes      = 0;
    static uint32_t s_detailLines = 0;
    static uint32_t s_lastLeafCount = UINT32_MAX;
    static bool     s_noRootLogged  = false;

    if (s_passes >= kMaxPasses) return;
    if (++s_sinceLast < kPeriodTicks) return;
    s_sinceLast = 0;

    const uintptr_t fpRoot = BsExtraction::GetPlayerFirstPersonRootPtr();
    if (!fpRoot) {
        if (!s_noRootLogged) {
            s_noRootLogged = true;
            _MESSAGE("FO4RemixPlugin: [ViewModel] firstPersonSkeleton unavailable "
                     "(main menu?) -- will keep polling silently");
        }
        return;
    }
    ++s_passes;

    uint64_t rootFlags = 0;
    PeekQwordGuarded(fpRoot + 0x108, &rootFlags);
    float rootPos[3] = {};
    PeekBytesGuarded(fpRoot + 0x70 + 0x30, rootPos, sizeof(rootPos));

    static std::vector<VmLeaf> leaves;
    leaves.clear();
    uint32_t nodes = 0;
    WalkFpSubtree(fpRoot, leaves, nodes);

    // Cross-reference against the capture map by geometry pointer.
    struct MapInfo {
        uint64_t key = 0;
        uint32_t fireCount = 0;
        uint64_t lastSeenFrame = 0;
        int      lastGate = 0;
        bool     submitted = false;
        bool     engineCulled = false;
        bool     isSkinnedActor = false;
        bool     isViewModel = false;
    };
    std::unordered_map<void*, MapInfo> geomToInfo;
    {
        std::lock_guard<PerfLog::TimedMutex> lock(g_drawableMutex);
        geomToInfo.reserve(g_drawableMap.size());
        for (const auto& [key, st] : g_drawableMap) {
            if (!st.geometry) continue;
            MapInfo mi;
            mi.key            = key;
            mi.fireCount      = st.fireCount;
            mi.lastSeenFrame  = SeenFrame(st);
            mi.lastGate       = st.lastFailedResolverStep;
            mi.submitted      = st.submittedToRemix;
            mi.engineCulled   = st.engineCulled;
            mi.isSkinnedActor = st.isSkinnedActor;
            mi.isViewModel    = st.isViewModel;
            geomToInfo[st.geometry] = mi;
        }
    }

    uint32_t inMap = 0, fresh = 0, submitted = 0, culledLeaf = 0,
             culledPath = 0, withBones = 0, tagged = 0;
    for (const VmLeaf& leaf : leaves) {
        if (leaf.flags & 1ull) ++culledLeaf;
        if (leaf.culledPath) ++culledPath;
        auto it = geomToInfo.find(leaf.geom);
        if (it == geomToInfo.end()) continue;
        ++inMap;
        const MapInfo& mi = it->second;
        if (currentFrame - mi.lastSeenFrame <= 2) ++fresh;
        if (mi.submitted) ++submitted;
        if (mi.isViewModel) ++tagged;
        if (SkinnedMeshes::HasEntry(mi.key)) ++withBones;
    }

    float playerPos[3] = {};
    BsExtraction::GetPlayerPosition(playerPos[0], playerPos[1], playerPos[2]);

    bool vmActive = false;
    SemanticCapture::ViewModelAnchor vmXf = {};
    float vmBonePos[3] = {}, vmNiCamPos[3] = {};
    bool vmNiCamOk = false;
    {
        std::lock_guard<std::mutex> lk(g_vmAnchorMx);
        vmActive = g_vmAnchor.active;
        vmXf = g_vmAnchor.xf;
        vmNiCamOk = g_vmAnchor.niCamOk;
        for (int k = 0; k < 3; ++k) {
            vmBonePos[k] = g_vmAnchor.bonePos[k];
            vmNiCamPos[k] = g_vmAnchor.niCamPos[k];
        }
    }

    _MESSAGE("FO4RemixPlugin: [ViewModel] pass=%u fpRoot=%p rootCulled=%d "
             "rootPos=(%.0f,%.0f,%.0f) playerPos=(%.0f,%.0f,%.0f) nodes=%u "
             "tris=%u inMap=%u fresh=%u submitted=%u tagged=%u bones=%u "
             "culledLeaf=%u culledPath=%u vmActive=%d camBone=%p "
             "camBonePos=(%.3f,%.3f,%.3f) niCamPos=(%.3f,%.3f,%.3f)%s "
             "anchorPos=(%.3f,%.3f,%.3f) blend=%.2f",
             s_passes, (void*)fpRoot, (int)(rootFlags & 1ull),
             rootPos[0], rootPos[1], rootPos[2],
             playerPos[0], playerPos[1], playerPos[2],
             nodes, (uint32_t)leaves.size(), inMap, fresh, submitted, tagged,
             withBones, culledLeaf, culledPath,
             vmActive ? 1 : 0, (void*)g_vmCamBone,
             vmBonePos[0], vmBonePos[1], vmBonePos[2],
             vmNiCamPos[0], vmNiCamPos[1], vmNiCamPos[2], vmNiCamOk ? "" : " (none)",
             vmXf.pos[0], vmXf.pos[1], vmXf.pos[2], vmXf.adsBlend);

    // SYNCHRONIZED camera-bone vs cameraNode rotation dump (every 10th
    // pass): same-frame samples so the constant convention twist between
    // the two bases can be read directly off one line (async [Camera] lines
    // made the 2026-07-18 twist derivation needlessly indirect).
    if ((s_passes % 10) == 1) {
        const CameraState camNow = Camera::Get();
        _MESSAGE("FO4RemixPlugin: [ViewModel]   sync boneRot=[%.3f %.3f %.3f | "
                 "%.3f %.3f %.3f | %.3f %.3f %.3f] s=%.3f "
                 "camRawRot=[%.3f %.3f %.3f | %.3f %.3f %.3f | %.3f %.3f %.3f]",
                 vmXf.rot[0][0], vmXf.rot[0][1], vmXf.rot[0][2],
                 vmXf.rot[1][0], vmXf.rot[1][1], vmXf.rot[1][2],
                 vmXf.rot[2][0], vmXf.rot[2][1], vmXf.rot[2][2],
                 vmXf.scale,
                 camNow.rawRot[0][0], camNow.rawRot[0][1], camNow.rawRot[0][2],
                 camNow.rawRot[1][0], camNow.rawRot[1][1], camNow.rawRot[1][2],
                 camNow.rawRot[2][0], camNow.rawRot[2][1], camNow.rawRot[2][2]);
    }

    const bool dumpDetail =
        (uint32_t)leaves.size() != s_lastLeafCount || (s_passes % 10) == 1;
    s_lastLeafCount = (uint32_t)leaves.size();
    if (!dumpDetail) return;
    for (const VmLeaf& leaf : leaves) {
        if (s_detailLines >= kMaxDetailLines) break;
        ++s_detailLines;
        auto it = geomToInfo.find(leaf.geom);
        if (it == geomToInfo.end()) {
            _MESSAGE("FO4RemixPlugin: [ViewModel]   geom=%p \"%s\" cls=%s "
                     "culled=%d path=%d skin=%d pos=(%.1f,%.1f,%.1f) "
                     "NOT-IN-MAP",
                     leaf.geom, leaf.name, leaf.cls,
                     (int)(leaf.flags & 1ull), leaf.culledPath ? 1 : 0,
                     leaf.hasSkin ? 1 : 0,
                     leaf.pos[0], leaf.pos[1], leaf.pos[2]);
            continue;
        }
        const MapInfo& mi = it->second;
        _MESSAGE("FO4RemixPlugin: [ViewModel]   geom=%p \"%s\" cls=%s "
                 "culled=%d path=%d skin=%d pos=(%.1f,%.1f,%.1f) "
                 "MAP{vm=%d fires=%u age=%llu sub=%d gate=%s engCull=%d "
                 "skinActor=%d bones=%d}",
                 leaf.geom, leaf.name, leaf.cls,
                 (int)(leaf.flags & 1ull), leaf.culledPath ? 1 : 0,
                 leaf.hasSkin ? 1 : 0,
                 leaf.pos[0], leaf.pos[1], leaf.pos[2],
                 mi.isViewModel ? 1 : 0,
                 mi.fireCount,
                 (unsigned long long)(currentFrame - mi.lastSeenFrame),
                 mi.submitted ? 1 : 0,
                 Resolvers::Trace::StepName(mi.lastGate),
                 mi.engineCulled ? 1 : 0,
                 mi.isSkinnedActor ? 1 : 0,
                 SkinnedMeshes::HasEntry(mi.key) ? 1 : 0);
    }
}

// Resolver exception fence. A C++ exception is implemented as SEH on MSVC;
// letting the outer __except catch 0xE06D7363 bypasses /EHsc unwinding and can
// strand mutex lock_guards owned by the resolver. Catch C++ exceptions in an
// ordinary C++ frame first, then use the tiny outer SEH frame only for true
// access violations and similar faults.
static constexpr unsigned long kMsvcCppExceptionCode = 0xE06D7363UL;

static int CallResolverCxxGuarded(SemanticCapture::DrawableState* state,
                                  uint64_t key,
                                  ID3D11Device* device,
                                  unsigned long* outExceptionCode) {
    try {
        switch (state->resolverKind) {
            case SemanticCapture::ResolverKind::Lighting:
            case SemanticCapture::ResolverKind::Effect:
                Resolvers::Lighting::TryResolveStatic(*state, key, device);
                break;
            case SemanticCapture::ResolverKind::Water:
                Resolvers::Water::TryResolve(*state, key, device);
                break;
            case SemanticCapture::ResolverKind::Particles:
                Resolvers::Particles::TryResolveParticles(*state, key, device);
                break;
        }
        return 0;
    } catch (const std::exception& e) {
        static std::atomic<int> sCxxLogs{0};
        const int n = sCxxLogs.fetch_add(1, std::memory_order_relaxed);
        if (n < 16) {
            _MESSAGE("FO4RemixPlugin: [Resolver] C++ exception #%d key=0x%llX what=%s",
                     n, (unsigned long long)key, e.what());
        }
        *outExceptionCode = kMsvcCppExceptionCode;
        return 2;
    } catch (...) {
        static std::atomic<int> sCxxLogs{0};
        const int n = sCxxLogs.fetch_add(1, std::memory_order_relaxed);
        if (n < 16) {
            _MESSAGE("FO4RemixPlugin: [Resolver] unknown C++ exception #%d key=0x%llX",
                     n, (unsigned long long)key);
        }
        *outExceptionCode = kMsvcCppExceptionCode;
        return 2;
    }
}

static int CallResolverGuarded(SemanticCapture::DrawableState* state,
                               uint64_t key,
                               ID3D11Device* device,
                               unsigned long* outExceptionCode) {
    __try {
        return CallResolverCxxGuarded(state, key, device, outExceptionCode);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *outExceptionCode = GetExceptionCode();
        return 1;
    }
}

// SEH wrapper for ReleaseDrawable. ReleaseDrawable internally takes a
// std::lock_guard, so we cannot put __try inside it (C2712). Instead the
// caller wraps the entire call. Returns 0 on normal completion, 1 if SEH
// was caught with *outExceptionCode filled.
static int CallReleaseDrawableCxxGuarded(uint64_t meshHash,
                                         unsigned long* outExceptionCode) {
    try {
        RemixRenderer::ReleaseDrawable(meshHash);
        return 0;
    } catch (const std::exception& e) {
        static std::atomic<int> sCxxLogs{0};
        const int n = sCxxLogs.fetch_add(1, std::memory_order_relaxed);
        if (n < 16) {
            _MESSAGE("FO4RemixPlugin: [ReleaseDrawable] C++ exception #%d "
                     "hash=0x%llX what=%s", n,
                     (unsigned long long)meshHash, e.what());
        }
        *outExceptionCode = kMsvcCppExceptionCode;
        return 2;
    } catch (...) {
        *outExceptionCode = kMsvcCppExceptionCode;
        return 2;
    }
}

static int CallReleaseDrawableGuarded(uint64_t meshHash,
                                      unsigned long* outExceptionCode) {
    __try {
        return CallReleaseDrawableCxxGuarded(meshHash, outExceptionCode);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *outExceptionCode = GetExceptionCode();
        return 1;
    }
}

// [ResolveSlow]: one line per resolve attempt (or upgrade poll) that held the
// game thread longer than [Performance] ResolveSlowLogMs, with the per-step
// breakdown collected by ResolveTiming. Ends the timing window. First 300
// lines, then every 20th, so a long session still shows the late pattern.
static void FinishResolveTiming(uint64_t key, bool poll, bool crashed) {
    ResolveTiming::State& t = ResolveTiming::Get();
    if (!t.active) return;
    const double ms = ResolveTiming::AttemptMs();
    t.active = false;
    const float thr = g_config.resolveSlowLogMs;
    if (thr <= 0.0f || ms < (double)thr) return;
    static uint64_t sSlow = 0;
    const uint64_t n = sSlow++;
    if (n >= 300 && (n % 20) != 0) return;
    char steps[400];
    ResolveTiming::FormatSteps(steps, sizeof(steps));
    _MESSAGE("FO4RemixPlugin: [ResolveSlow] #%llu %.1fms %s key=0x%llX%s shape=\"%s\" "
             "diffuse=\"%s\" |%s other=%.2f",
             (unsigned long long)n, ms, poll ? "poll" : "attempt",
             (unsigned long long)key, crashed ? " CRASHED" : "",
             t.shape, t.diffuse, steps, ResolveTiming::UnattributedMs(ms));
}

// -------- Parent-chain RTTI diagnostic --------
// Set in Install() once the module handle is resolved; read from the
// GetRenderPasses detour to walk vtable->COL->TypeDescriptor and recover
// MSVC mangled class names. kParentChainLogCap caps log volume; first N
// fires get a chain + matrix dump.
uintptr_t              g_moduleBase        = 0;
constexpr size_t       kParentChainDepth   = 6;
constexpr uint64_t     kParentChainLogCap  = 200;
std::atomic<uint64_t>  g_parentChainLogs{0};

// Walk geometry's NiAVObject::m_parent chain (offset +0x28) up to kDepth
// levels, recovering each level's class name via MSVC RTTI: vtable[-1] -> COL
// -> typedescriptor RVA -> module_base + RVA + 0x10 = mangled name. Strips
// the ".?AV"/".?AU" prefix and trims at "@@" so "BSTriShape" prints clean.
// Logs the leaf's m_worldTransform alongside the chain. SEH-guarded since
// every step dereferences an engine pointer that could race with scene-graph
// mutation; on a fault the chain entry stops and we keep what we got.
static int LogParentChainGuarded(uint64_t logN, void* geometry,
                                 uintptr_t modBase, unsigned long* outExc) {
    __try {
        char names[kParentChainDepth][96];
        for (size_t i = 0; i < kParentChainDepth; ++i) names[i][0] = '\0';

        void* obj = geometry;
        for (size_t i = 0; i < kParentChainDepth; ++i) {
            if (!obj) {
                continue;
            }
            void* vtable = *reinterpret_cast<void**>(obj);
            if (vtable) {
                void* col = *reinterpret_cast<void**>(
                    reinterpret_cast<uintptr_t>(vtable) - 8);
                if (col) {
                    uint32_t typeRva = *reinterpret_cast<uint32_t*>(
                        reinterpret_cast<uintptr_t>(col) + 0x0C);
                    const char* mangled = reinterpret_cast<const char*>(
                        modBase + typeRva + 0x10);
                    const char* p = mangled;
                    if (p[0] == '.' && p[1] == '?' && p[2] == 'A') p += 4;
                    size_t k = 0;
                    while (k < 95 && p[k] != '\0' && p[k] != '@') {
                        names[i][k] = p[k];
                        ++k;
                    }
                    names[i][k] = '\0';
                } else {
                    names[i][0] = '?'; names[i][1] = '\0';
                }
            } else {
                names[i][0] = '?'; names[i][1] = '\0';
            }
            obj = *reinterpret_cast<void**>(
                reinterpret_cast<uintptr_t>(obj) + 0x28);
        }

        const NiTransform* xf = reinterpret_cast<const NiTransform*>(
            reinterpret_cast<uintptr_t>(geometry) + 0x70);
        _MESSAGE("FO4RemixPlugin: [ParentChain] #%llu geom=%p "
                 "pos=(%.1f, %.1f, %.1f) "
                 "rot=[%.4f %.4f %.4f | %.4f %.4f %.4f | %.4f %.4f %.4f] s=%.4f "
                 "chain=[%s | %s | %s | %s | %s | %s]",
                 (unsigned long long)logN, geometry,
                 xf->pos.x, xf->pos.y, xf->pos.z,
                 xf->rot.data[0][0], xf->rot.data[0][1], xf->rot.data[0][2],
                 xf->rot.data[1][0], xf->rot.data[1][1], xf->rot.data[1][2],
                 xf->rot.data[2][0], xf->rot.data[2][1], xf->rot.data[2][2],
                 xf->scale,
                 names[0], names[1], names[2], names[3], names[4], names[5]);
        return 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *outExc = GetExceptionCode();
        return 1;
    }
}

// SEH-guarded leaf class name lookup. Same vtable->COL->TypeDescriptor walk
// as the parent-chain logger, but for a single object. Writes empty string
// on null input, "?" on fault.
static int GetLeafClassNameGuarded(void* obj, uintptr_t modBase,
                                   char* out, size_t outSize) {
    __try {
        if (!obj) {
            out[0] = '\0';
            return 0;
        }
        void* vtable = *reinterpret_cast<void**>(obj);
        if (!vtable) {
            out[0] = '?'; out[1] = '\0';
            return 0;
        }
        void* col = *reinterpret_cast<void**>(
            reinterpret_cast<uintptr_t>(vtable) - 8);
        if (!col) {
            out[0] = '?'; out[1] = '\0';
            return 0;
        }
        uint32_t typeRva = *reinterpret_cast<uint32_t*>(
            reinterpret_cast<uintptr_t>(col) + 0x0C);
        const char* mangled = reinterpret_cast<const char*>(
            modBase + typeRva + 0x10);
        const char* p = mangled;
        if (p[0] == '.' && p[1] == '?' && p[2] == 'A') p += 4;
        size_t k = 0;
        while (k + 1 < outSize && p[k] != '\0' && p[k] != '@') {
            out[k] = p[k];
            ++k;
        }
        out[k] = '\0';
        return 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        if (outSize > 0) {
            out[0] = '?';
            if (outSize > 1) out[1] = '\0';
        }
        return 1;
    }
}

} // close anonymous namespace before exporting public function

void SemanticCapture::GetLeafClassName(void* obj, char* out, size_t outSize) {
    if (outSize == 0 || !out) return;
    out[0] = '\0';
    GetLeafClassNameGuarded(obj, g_moduleBase, out, outSize);
}

bool SemanticCapture::GetViewModelAnchor(ViewModelAnchor& out) {
    std::lock_guard<std::mutex> lk(g_vmAnchorMx);
    out = g_vmAnchor.xf;
    return g_vmAnchor.active;
}

bool SemanticCapture::GetFirstPersonCameraFrustum(float& tanHalfX, float& tanHalfY) {
    std::lock_guard<std::mutex> lk(g_vmAnchorMx);
    tanHalfX = g_vmFpTanX;
    tanHalfY = g_vmFpTanY;
    return g_vmFpFrustumOk && g_vmAnchor.active;
}

bool SemanticCapture::IsViewModelGeometry(void* geometry) {
    if (!geometry) return false;
    const uintptr_t fpRoot = BsExtraction::GetPlayerFirstPersonRootPtr();
    if (!fpRoot) return false;
    uintptr_t obj = reinterpret_cast<uintptr_t>(geometry);
    for (int i = 0; i < 64 && obj; ++i) {
        if (obj == fpRoot) return true;
        uintptr_t parent = 0;
        if (!PeekBytesGuarded(obj + 0x28, &parent, sizeof(parent))) return false;
        obj = parent;
    }
    return false;
}

// Same TopFadeNode-owner walk ClassifySkinnedOwner uses for residency: the
// first TopFadeNode with a non-null owner (+0x110) on the way up is the 3D
// root of the reference the geometry belongs to. TESForm::formType is the
// byte at +0x1A (F4SE GameForms.h). Every read is guarded: a resolver can
// run against an actor mid-teardown.
uintptr_t SemanticCapture::FindActorOwner(void* geometry) {
    if (!geometry) return 0;
    uintptr_t node = reinterpret_cast<uintptr_t>(geometry);
    for (int hop = 0; hop < 48 && node; ++hop) {
        uint64_t fl = 0;
        if (!PeekQwordGuarded(node + kOffNiFlags, &fl)) return 0;
        if (fl & kNiFlagTopFadeNode) {
            uint64_t owner = 0;
            if (!PeekQwordGuarded(node + kOffFadeNodeOwner, &owner)) return 0;
            if (owner) {
                uint8_t formType = 0;
                if (!PeekBytesGuarded(static_cast<uintptr_t>(owner) + 0x1A,
                                      &formType, sizeof(formType))) {
                    return 0;
                }
                return formType == static_cast<uint8_t>(kFormType_ACHR)
                    ? static_cast<uintptr_t>(owner) : 0;
            }
        }
        uint64_t parent = 0;
        if (!PeekQwordGuarded(node + kOffNiParent, &parent)) return 0;
        node = static_cast<uintptr_t>(parent);
    }
    return 0;
}

bool SemanticCapture::IsActorAttachedGeometry(void* geometry) {
    return FindActorOwner(geometry) != 0;
}

uint8_t SemanticCapture::ClassifyLodTree(void* geometry) {
    if (!geometry) return 0;
    const LodRoots roots = ReadLodRoots();
    if (roots.count == 0) return 0;
    // Exterior cell roots hang under TES+0x20 (kb.h follow-up 2026-09-23);
    // reaching it first means full detail (precombined meshes included),
    // whatever sits above it.
    uint64_t tes = 0, cellContainer = 0;
    if (void* pp = s_tesSingleton.GetPtr()) {
        if (PeekQwordGuarded(reinterpret_cast<uintptr_t>(pp), &tes) && tes) {
            PeekQwordGuarded(tes + Layout::TES::kCellContainer, &cellContainer);
        }
    }
    uintptr_t node = reinterpret_cast<uintptr_t>(geometry);
    for (int hop = 0; hop < 32 && node; ++hop) {
        if (cellContainer && node == static_cast<uintptr_t>(cellContainer)) return 0;
        if (node == roots.terrain) return 1;
        if (node == roots.objects) return 2;
        if (roots.Has(node)) {
            // A level root: which family (they are consecutive qwords).
            for (int i = 0; i < 4; ++i) {
                uint64_t t = 0, o = 0;
                const uintptr_t tl = reinterpret_cast<uintptr_t>(s_terrainLevelRoots.GetPtr());
                const uintptr_t ol = reinterpret_cast<uintptr_t>(s_objectLevelRoots.GetPtr());
                if (tl && PeekQwordGuarded(tl + 8ull * i, &t) && t == node) return 1;
                if (ol && PeekQwordGuarded(ol + 8ull * i, &o) && o == node) return 2;
            }
        }
        uint64_t parent = 0;
        if (!PeekQwordGuarded(node + kOffNiParent, &parent)) return 0;
        node = static_cast<uintptr_t>(parent);
    }
    return 0;
}

bool SemanticCapture::IsUnderCellContainer(void* geometry) {
    if (!geometry) return false;
    uint64_t tes = 0, cellContainer = 0;
    void* pp = s_tesSingleton.GetPtr();
    if (!pp || !PeekQwordGuarded(reinterpret_cast<uintptr_t>(pp), &tes) || !tes ||
        !PeekQwordGuarded(tes + Layout::TES::kCellContainer, &cellContainer) || !cellContainer) {
        return false;
    }
    uintptr_t node = reinterpret_cast<uintptr_t>(geometry);
    for (int hop = 0; hop < 48 && node; ++hop) {
        if (node == static_cast<uintptr_t>(cellContainer)) return hop > 0;
        uint64_t parent = 0;
        if (!PeekQwordGuarded(node + kOffNiParent, &parent)) return false;
        node = static_cast<uintptr_t>(parent);
    }
    return false;
}

uintptr_t SemanticCapture::ActorSegDataOffset(void* obj) {
    if (!obj) return 0;
    char cls[64] = {};
    GetLeafClassName(obj, cls, sizeof(cls));
    if (std::strcmp(cls, "BSSubIndexTriShape") == 0) return kOffSegData;
    // FaceGen head parts are converted to BSDynamicTriShape
    // (CreateDynamicTriShape 0x141831770) and keep their segment data:
    // new->vfunc+0x1E0(old->vfunc+0x1D8()), which on BSDynamicTriShape
    // (0x1416E5550 / 0x1416E5570) reads/writes +0x188. Unsegmented dynamic
    // shapes hold null there.
    if (g_config.faceGenSegments && std::strcmp(cls, "BSDynamicTriShape") == 0)
        return kOffDynSegData;
    return 0;
}

bool SemanticCapture::IsSubIndexTriShape(void* obj) {
    if (!obj) return false;
    char cls[64] = {};
    GetLeafClassName(obj, cls, sizeof(cls));
    return std::strcmp(cls, "BSSubIndexTriShape") == 0;
}

uint64_t SemanticCapture::TerrainLodCut(const DrawableState& st, float rect[4]) {
    if (st.chunkKind != 1 || !(st.chunkExtent > 0.0f)) return 0;
    return TerrainCutSignature(st.chunkOriginX, st.chunkOriginY, st.chunkExtent, rect);
}

uint64_t SemanticCapture::ObjectLodCut(const DrawableState& st, void* leaf, float rect[4]) {
    if (st.chunkKind != 2) return 0;
    bool inside = false;
    return ObjectLodCutSignature(reinterpret_cast<uintptr_t>(leaf), rect, &inside);
}

bool SemanticCapture::CutTrianglesInRect(const NiTransform& xf, ExtractedMesh& mesh,
                                         const float rect[4]) {
    std::vector<uint32_t> kept;
    kept.reserve(mesh.indices.size());
    for (size_t t = 0; t + 2 < mesh.indices.size(); t += 3) {
        float cx = 0.0f, cy = 0.0f;
        bool bad = false;
        for (int k = 0; k < 3; ++k) {
            const uint32_t vi = mesh.indices[t + k];
            if (vi >= mesh.vertices.size()) { bad = true; break; }
            const float* p = mesh.vertices[vi].position;
            cx += (p[0] * xf.rot.data[0][0] + p[1] * xf.rot.data[1][0] +
                   p[2] * xf.rot.data[2][0]) * xf.scale;
            cy += (p[0] * xf.rot.data[0][1] + p[1] * xf.rot.data[1][1] +
                   p[2] * xf.rot.data[2][1]) * xf.scale;
        }
        if (bad) continue;
        cx = cx / 3.0f + xf.pos.x;
        cy = cy / 3.0f + xf.pos.y;
        if (!(cx > rect[0] && cx < rect[2] && cy > rect[1] && cy < rect[3])) {
            kept.insert(kept.end(), mesh.indices.begin() + t, mesh.indices.begin() + t + 3);
        }
    }
    if (kept.empty()) return false;
    mesh.indices.swap(kept);
    return true;
}

uint64_t SemanticCapture::LodSegmentVisibleRanges(
        void* leaf, std::vector<std::pair<uint32_t, uint32_t>>& visible) {
    visible.clear();
    if (!leaf) return 0;
    uint64_t sig = 0;
    const int st = ObjectLodSegmentState(reinterpret_cast<uintptr_t>(leaf), &sig, &visible);
    if (st < 0) { visible.clear(); return 0; }  // unreadable: draw it whole
    return sig;
}

// [Skinning] DismemberSegments. Segment data layout (kb.h, 2026-09-22
// follow-up; the record fields are the ones the LOD residency code reads
// live): +0x18 records[0x14] {+0 firstIndex (index units), +4 numTris,
// +8 parentRecord (-1 = top), +0xC childCount, +0x10 u8 hideCount},
// +0x20 drawRanges ptr {u32 firstIndex, u32 numTris}, +0x28 u32 rangeCount,
// +0x30 u32 numRecords, +0x3C u8 dirty, +0x3D u8 unsegmented.
bool SemanticCapture::ActorSegmentState(void* shape, uint32_t numTriangles,
        std::vector<std::pair<uint32_t, uint32_t>>* visible,
        uint64_t* sig, ActorSegInfo* info) {
    if (visible) visible->clear();
    *sig = 0;
    ActorSegInfo local;
    ActorSegInfo& I = info ? *info : local;
    I = ActorSegInfo{};
    if (!shape || numTriangles == 0 || numTriangles > 0x100000u) return false;
    const uintptr_t leaf = reinterpret_cast<uintptr_t>(shape);
    const uintptr_t segOff = ActorSegDataOffset(shape);
    if (!segOff) return false;
    uint64_t seg = 0;
    if (!PeekQwordGuarded(leaf + segOff, &seg) || !seg) return false;
    uint64_t tail = 0;  // +0x38..+0x3F: alias top, dirty (+0x3C), unsegmented (+0x3D)
    if (!PeekQwordGuarded(seg + 0x38, &tail)) return false;
    if ((tail >> 40) & 0xFF) return false;  // drawn whole by the engine
    I.dirty = ((tail >> 32) & 0xFF) != 0;
    uint32_t total = 0;
    uint64_t recs = 0;
    if (!PeekDwordGuarded(seg + kOffSegTotal, &total) ||
        !PeekQwordGuarded(seg + kOffSegRecords, &recs)) return false;
    if (total == 0 || total > 4096 || !recs) return false;
    I.records = total;

    struct Rec { uint32_t first, tris, parent; uint8_t hide; };
    static thread_local std::vector<Rec> s_recs;
    s_recs.resize(total);
    const uint64_t totalIdx = (uint64_t)numTriangles * 3u;
    for (uint32_t j = 0; j < total; ++j) {
        const uintptr_t R = static_cast<uintptr_t>(recs) + static_cast<uintptr_t>(j) * kSegRecordSize;
        uint32_t first = 0, tris = 0, parent = 0, hideWord = 0;
        if (!PeekDwordGuarded(R + 0x00, &first) || !PeekDwordGuarded(R + 0x04, &tris) ||
            !PeekDwordGuarded(R + 0x08, &parent) || !PeekDwordGuarded(R + 0x10, &hideWord))
            return false;
        // Layout sanity: a record outside this shape's index buffer means the
        // offsets do not describe this object -- draw it whole.
        if (tris != 0 && (first % 3 != 0 || first + (uint64_t)tris * 3u > totalIdx)) return false;
        s_recs[j] = { first, tris, parent, static_cast<uint8_t>(hideWord & 0xFF) };
    }

    // Unit check: top-level segments partition the index buffer, so in index
    // units they never overlap. Read as triangle counts (the wrong unit)
    // contiguous segments would overlap almost everywhere -- draw it whole.
    static thread_local std::vector<uint8_t> s_hidden;
    s_hidden.assign(numTriangles, 0);
    for (uint32_t j = 0; j < total; ++j) {
        const Rec& r = s_recs[j];
        if (r.tris == 0 || r.parent < total) continue;
        uint8_t* p = s_hidden.data() + r.first / 3;
        if (std::memchr(p, 1, r.tris)) return false;
        std::memset(p, 1, r.tris);
    }
    // Shown mask from the records, by the engine's own rule
    // (BSSegData_RebuildDrawRanges 0x1416C3920 / AppendRecordRanges
    // 0x1416C3A40, static analysis 2026-09-23): a record with hideCount 0
    // and triangles draws its WHOLE range (its children are not visited);
    // otherwise each child is tried the same way. HideSegment on a
    // sub-segment also hides its parent, so a hidden gore cap (sub-segment
    // IDs 100..102, hidden by BipedAnim_SetupGeomSegments 0x14035E080 on
    // every intact actor) turns its parent into "draw the shown children".
    // Triangles no emitted record covers are not drawn (as the engine).
    static thread_local std::vector<uint8_t> s_recShown;
    static thread_local std::vector<std::vector<uint32_t>> s_children;
    s_recShown.assign(numTriangles, 0);
    if (s_children.size() < total) s_children.resize(total);
    for (uint32_t j = 0; j < total; ++j) s_children[j].clear();
    for (uint32_t j = 0; j < total; ++j) {
        const uint32_t p = s_recs[j].parent;
        if (p < total && p != j) s_children[p].push_back(j);
    }
    {
        static thread_local std::vector<std::pair<uint32_t, uint8_t>> s_stack;  // (record, depth)
        s_stack.clear();
        for (uint32_t j = 0; j < total; ++j) {
            if (s_recs[j].parent < total) continue;  // top-level only
            s_stack.emplace_back(j, 0);
        }
        while (!s_stack.empty()) {
            const auto [r, depth] = s_stack.back();
            s_stack.pop_back();
            const Rec& rec = s_recs[r];
            if (rec.hide == 0 && rec.tris != 0) {
                std::memset(s_recShown.data() + rec.first / 3, 1, rec.tris);
                continue;
            }
            if (depth >= 4) continue;  // defensive: FO4 segments are 2 levels
            for (const uint32_t c : s_children[r]) s_stack.emplace_back(c, (uint8_t)(depth + 1));
        }
    }
    for (uint32_t j = 0; j < total; ++j) {
        if (s_recs[j].tris != 0 && s_recs[j].hide != 0) {
            ++I.hiddenRecords;
            I.hiddenTris += s_recs[j].tris;
        }
    }

    // The engine's own draw ranges (+0x20 {firstIndex, numTris}, +0x28
    // count; AddDrawRange 0x1416C3AC0): exactly what it draws, used when
    // built (not dirty). A difference from the record walk is logged
    // (engineMismatch) and the engine's ranges win.
    static thread_local std::vector<std::pair<uint32_t, uint32_t>> s_eng;
    s_eng.clear();
    if (!I.dirty) {
        uint64_t rp = 0;
        uint32_t rc = 0;
        if (PeekQwordGuarded(seg + 0x20, &rp) && PeekDwordGuarded(seg + 0x28, &rc) &&
            rp && rc > 0 && rc <= total + 64) {
            bool ok = true;
            for (uint32_t k = 0; k < rc && ok; ++k) {
                uint32_t f = 0, t = 0;
                if (!PeekDwordGuarded(static_cast<uintptr_t>(rp) + 8ull * k, &f) ||
                    !PeekDwordGuarded(static_cast<uintptr_t>(rp) + 8ull * k + 4, &t) ||
                    f % 3 != 0 || f + (uint64_t)t * 3u > totalIdx) {
                    ok = false;
                    break;
                }
                if (t) s_eng.emplace_back(f, t);
            }
            if (!ok) s_eng.clear();
            I.engineRanges = ok ? rc : 0;
        }
    }

    // Shown triangle mask -> merged ranges.
    static thread_local std::vector<uint8_t> s_shown;
    if (!s_eng.empty()) {
        I.usedEngine = true;
        s_shown.assign(numTriangles, 0);
        for (const auto& e : s_eng) std::memset(s_shown.data() + e.first / 3, 1, e.second);
        I.engineMismatch = std::memcmp(s_shown.data(), s_recShown.data(), numTriangles) != 0;
    } else {
        s_shown.swap(s_recShown);
    }
    uint64_t h = 0xCBF29CE484222325ULL;
    uint32_t shown = 0;
    for (uint32_t t = 0; t < numTriangles;) {
        if (!s_shown[t]) { ++t; continue; }
        uint32_t e = t;
        while (e < numTriangles && s_shown[e]) ++e;
        if (visible) visible->emplace_back(t * 3u, e - t);
        h = (h ^ t) * 0x100000001B3ULL;
        h = (h ^ e) * 0x100000001B3ULL;
        shown += e - t;
        t = e;
    }
    I.shownTris = shown;
    if (shown == numTriangles) {
        if (visible) visible->clear();
        return true;  // *sig stays 0: everything shown
    }
    *sig = h | 1ULL;
    return true;
}

void SemanticCapture::DescribeActorPart(void* shape, char* out, size_t outSize) {
    if (!out || outSize == 0) return;
    out[0] = '\0';
    if (!shape) return;
    size_t n = 0;
    auto put = [&](const char* fmt, auto... args) {
        if (n + 1 >= outSize) return;
        const int w = std::snprintf(out + n, outSize - n, fmt, args...);
        if (w > 0) n = (std::min)(outSize - 1, n + static_cast<size_t>(w));
    };
    const uintptr_t leaf = reinterpret_cast<uintptr_t>(shape);
    char cls[64] = "";
    GetLeafClassName(shape, cls, sizeof(cls));
    put("cls=%s", cls);
    // Segment data (BSSubIndexTriShape only).
    if (const uintptr_t segOff = ActorSegDataOffset(shape)) {
        uint64_t seg = 0;
        if (!PeekQwordGuarded(leaf + segOff, &seg)) {
            put(" seg=unreadable");
        } else if (!seg) {
            put(" seg=none");
        } else {
            uint64_t tail = 0;
            uint32_t total = 0, rc = 0;
            uint64_t recs = 0, rp = 0;
            PeekQwordGuarded(seg + 0x38, &tail);
            PeekDwordGuarded(seg + kOffSegTotal, &total);
            PeekQwordGuarded(seg + kOffSegRecords, &recs);
            PeekQwordGuarded(seg + 0x20, &rp);
            PeekDwordGuarded(seg + 0x28, &rc);
            put(" seg{unsegmented=%u dirty=%u records=%u", (unsigned)((tail >> 40) & 0xFF),
                (unsigned)((tail >> 32) & 0xFF), total);
            for (uint32_t j = 0; recs && j < total && j < 24; ++j) {
                const uintptr_t R = static_cast<uintptr_t>(recs) + j * kSegRecordSize;
                uint32_t first = 0, tris = 0, parent = 0, kids = 0, hide = 0;
                if (!PeekDwordGuarded(R + 0x00, &first) || !PeekDwordGuarded(R + 0x04, &tris) ||
                    !PeekDwordGuarded(R + 0x08, &parent) || !PeekDwordGuarded(R + 0x0C, &kids) ||
                    !PeekDwordGuarded(R + 0x10, &hide)) break;
                put(" [%u t%u+%u p%d k%u h%u]", j, first / 3, tris,
                    parent == 0xFFFFFFFFu ? -1 : (int)parent, kids, hide & 0xFF);
            }
            put(" ranges=%u:", rc);
            for (uint32_t k = 0; rp && k < rc && k < 8; ++k) {
                uint32_t f = 0, t = 0;
                if (!PeekDwordGuarded(static_cast<uintptr_t>(rp) + 8ull * k, &f) ||
                    !PeekDwordGuarded(static_cast<uintptr_t>(rp) + 8ull * k + 4, &t)) break;
                put(" t%u+%u", f / 3, t);
            }
            put("}");
        }
    }
    // App-culled bits up the chain (part first), stopping at the fade node.
    put(" chain:");
    uintptr_t node = leaf;
    for (int hop = 0; hop < 10 && node; ++hop) {
        uint64_t fl = 0;
        if (!PeekQwordGuarded(node + kOffNiFlags, &fl)) { put(" ?"); break; }
        char nm[48] = "";
        PeekNameGuarded(reinterpret_cast<void*>(node), nm, sizeof(nm));
        put(" \"%s\"%s", nm, (fl & kNiFlagAppCulled) ? "(CULLED)" : "");
        if (hop > 0 && (fl & kNiFlagTopFadeNode)) break;
        uint64_t parent = 0;
        if (!PeekQwordGuarded(node + kOffNiParent, &parent)) break;
        node = static_cast<uintptr_t>(parent);
    }
}

bool SemanticCapture::IsNpcNearPlayer(uintptr_t actor, float maxDist, float* outDist) {
    if (outDist) *outDist = -1.0f;
    if (!actor) return false;
    // TESObjectREFR +0xE0 baseForm, +0xD0 pos (F4SE GameReferences.h).
    uint64_t base = 0;
    uint8_t type = 0;
    if (!PeekQwordGuarded(actor + 0xE0, &base) || !base) return false;
    if (!PeekBytesGuarded(static_cast<uintptr_t>(base) + 0x1A, &type, 1) ||
        type != static_cast<uint8_t>(kFormType_NPC_)) return false;
    uint64_t xy = 0;
    uint32_t zBits = 0;
    if (!PeekQwordGuarded(actor + 0xD0, &xy) || !PeekDwordGuarded(actor + 0xD8, &zBits))
        return false;
    float p[3];
    const uint32_t xBits = static_cast<uint32_t>(xy), yBits = static_cast<uint32_t>(xy >> 32);
    std::memcpy(&p[0], &xBits, 4);
    std::memcpy(&p[1], &yBits, 4);
    std::memcpy(&p[2], &zBits, 4);
    float pl[3] = {};
    BsExtraction::GetPlayerPosition(pl[0], pl[1], pl[2]);
    const float dx = p[0] - pl[0], dy = p[1] - pl[1], dz = p[2] - pl[2];
    const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (!(d == d)) return false;
    if (outDist) *outDist = d;
    return d > 1.0f && d <= maxDist;  // > 1: not the player itself
}

int SemanticCapture::ReadNpcHairColor(uintptr_t actor, float* rowIndex, uint32_t* rgb,
                                      uint32_t* formId) {
    *rowIndex = -1.0f;
    *rgb = 0;
    *formId = 0;
    if (!actor) return 0;
    // TESObjectREFR +0xE0 baseForm (F4SE GameReferences.h); TESNPC +0x248
    // headData (GameObjects.h) -> +0x00 BGSColorForm* hairColor; colour form
    // +0x30 = union { u32 rgb | float remappingIndex } (GameForms.h).
    uint64_t base = 0, head = 0, clr = 0;
    uint8_t type = 0;
    if (!PeekQwordGuarded(actor + 0xE0, &base) || !base) return 0;
    if (!PeekBytesGuarded(static_cast<uintptr_t>(base) + 0x1A, &type, 1) ||
        type != static_cast<uint8_t>(kFormType_NPC_)) return 0;
    if (!PeekQwordGuarded(static_cast<uintptr_t>(base) + 0x248, &head) || !head) return 0;
    if (!PeekQwordGuarded(static_cast<uintptr_t>(head), &clr) || !clr) return 0;
    if (!PeekBytesGuarded(static_cast<uintptr_t>(clr) + 0x1A, &type, 1) ||
        type != static_cast<uint8_t>(kFormType_CLFM)) return 0;
    uint32_t id = 0, raw = 0;
    if (!PeekDwordGuarded(static_cast<uintptr_t>(clr) + 0x14, &id) ||
        !PeekDwordGuarded(static_cast<uintptr_t>(clr) + 0x30, &raw)) return 0;
    *formId = id;
    // Flags +0x40 bit 1 = remappable index (PrepareHeadPartForShaders
    // 0x1406EE750 tests exactly this before copying +0x30 into fLookupScale).
    uint8_t flags = 0;
    if (!PeekBytesGuarded(static_cast<uintptr_t>(clr) + 0x40, &flags, 1)) return 0;
    if (flags & 2) {
        float f = 0.0f;
        std::memcpy(&f, &raw, sizeof(f));
        *rowIndex = f;
        return 1;
    }
    // Plain colour: byte order r, g, b in memory (F4SE channels struct). The
    // engine ignores it for hair (no RGB path in PrepareHeadPartForShaders).
    const uint32_t r = raw & 0xFF, g = (raw >> 8) & 0xFF, b = (raw >> 16) & 0xFF;
    *rgb = (r << 16) | (g << 8) | b;
    return 2;
}

namespace { // reopen anonymous namespace

// ---- [Experimental] ElideRetainedStatics: the fire side ----
// While the game's raster is suppressed, a static the plugin already holds
// retained in Remix needs nothing from the engine's passes. Its lighting
// fire then returns an empty pass list instead of calling the original, so
// the engine accumulates, sorts and issues nothing for it, in the main pass
// and in every later pass of the frame that reuses the list.
//
// The empty list is the engine's own result for a faded-out object:
// BSLightingShaderProperty::GetRenderPasses, for techniques 0x12 and 0x18,
// clears the pass list at property +0x38 (RenderPassList_Clear) and returns
// it. Techniques 0 and 0x15 build a different list (+0xB0) and pass through;
// every other technique returns +0x38 as it stands, which an elided fire
// left empty. The next fire that is not elided finds the list empty and
// builds it again, as after a fade-in.
//
// The detour still runs on every fire: the sighting, flags and transform
// check are recorded exactly as before, and a fire whose transform differs
// takes the locked path and the original. Eligibility per drawable comes
// from the sweep (ElideEligibleLocked); the checks per fire are the gate,
// the technique, the property flags, a settle time after the last move and
// a heartbeat that lets the engine build each object's passes every
// kElideHeartbeatFrames frames.
typedef void (__fastcall *RenderPassListClear_t)(void* list);
RenderPassListClear_t g_passListClear = nullptr;   // Install, when the address check passed

constexpr uintptr_t kOffPropFlags    = 0x30;  // BSShaderProperty flags (qword)
constexpr uintptr_t kOffPropPassList = 0x38;  // pass list of techniques 0x12 / 0x18
constexpr uint32_t  kElideSettleFrames    = 120;  // frames since the last move
constexpr uint32_t  kElideHeartbeatFrames = 64;   // one built frame in this many

// Property flags (BSShaderProperty flag bits) whose fires always build their
// passes: the ones GetRenderPasses gives their own fade or technique path,
// and the classes the plugin captures from engine state elsewhere.
constexpr uint64_t kElideExcludedPropFlags =
    (1ull << 1)  |                 // skinned
    (1ull << 2)  | (1ull << 15) |  // temp refraction, refraction (own fade path)
    (1ull << 14) |                 // multi-texture landscape
    (1ull << 20) |                 // local map clear (own technique 0x12 path)
    (1ull << 26) | (1ull << 27) |  // decal, dynamic decal (own fade path)
    (1ull << 33) | (1ull << 34) | (1ull << 46) |  // LOD landscape, LOD objects, LOD land blend
    (1ull << 55) | (1ull << 60);   // menu screen, Pip-Boy screen

// Why a lighting fire built its passes while the gate was open.
enum ElidePass : uint8_t {
    kElidePassLocked,      // new or moved object, or the fast path was off for the fire
    kElidePassTechnique,   // technique other than 0x12 / 0x18
    kElidePassIneligible,  // not elided by the sweep (not retained, not anchored, excluded kind)
    kElidePassFlags,       // excluded property flag or landscape geometry
    kElidePassUnsettled,   // moved within kElideSettleFrames
    kElidePassHeartbeat,
    kElidePassMenu,        // suppression ended or a menu opened since the last Tick
    kElidePassCount
};
constexpr uint8_t kElideYes = 0xFF;

std::atomic<bool>     g_elideGate{false};   // RefreshElideGate, once per Tick
const char*           g_elideOffReason = "switch";  // Tick thread
std::atomic<uint64_t> g_elided{0};
std::atomic<uint64_t> g_elidePassed[kElidePassCount];
uint64_t              g_elideLiveTicks = 0;  // Tick thread

// Once per Tick: the conditions that hold for a whole frame.
void RefreshElideGate() {
    const char* off = nullptr;
    if (!g_config.elideRetainedStatics) {
        off = "switch";
    } else if (!g_passListClear) {
        off = "address";
    } else if (!g_config.fastSightings || !g_sight) {
        off = "FastSightings";
    } else if (!g_config.retainedInstances || !g_config.dirtyDrivenScene ||
               !g_config.cullingKeepRetained || !RemixAPI::GetRetainedApi()) {
        off = "retained-scene";
    } else if (!CellResidencyOn()) {
        off = "cell-residency";
    } else if (!LoadingMenuWatch::Installed() || !LoadingMenuWatch::WorldActive() ||
               LoadingMenuWatch::LoadingOpen()) {
        off = "world";
    } else if (!RasterSuppress::SceneSuppressionActive()) {
        off = "suppression";
    }
    g_elideOffReason = off ? off : "";
    g_elideGate.store(off == nullptr, std::memory_order_relaxed);
    if (!off) ++g_elideLiveTicks;
}

// A lighting fire whose raw transform matched its sighting: kElideYes, or
// the ElidePass that builds its passes. The suppression and menu checks are
// repeated here so a menu that opens between Ticks gets the engine's passes
// on its first frame.
inline uint8_t ElideVerdict(const Sighting& s, PassKey key, const void* self,
                            uint32_t technique, uint64_t now, bool landscape) {
    if (technique != 0x12 && technique != 0x18) return kElidePassTechnique;
    if (s.elide.load(std::memory_order_relaxed) == 0 ||
        s.key.load(std::memory_order_relaxed) != key) {
        return kElidePassIneligible;
    }
    const uint64_t propFlags = *reinterpret_cast<const uint64_t*>(
        reinterpret_cast<uintptr_t>(self) + kOffPropFlags);
    if (landscape || (propFlags & kElideExcludedPropFlags) != 0) return kElidePassFlags;
    const uint32_t frame = static_cast<uint32_t>(now);
    if (frame - s.xfFrame.load(std::memory_order_relaxed) < kElideSettleFrames) {
        return kElidePassUnsettled;
    }
    if ((frame + static_cast<uint32_t>(key >> 40)) % kElideHeartbeatFrames == 0) {
        return kElidePassHeartbeat;
    }
    if (!RasterSuppress::SceneSuppressionActive() || LoadingMenuWatch::PipboyOpen() ||
        LoadingMenuWatch::CursorOpen()) {
        return kElidePassMenu;
    }
    return kElideYes;
}

// The engine's empty result for techniques 0x12 / 0x18 (see above).
inline void* ElidePasses(void* self) {
    void* list = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(self) + kOffPropPassList);
    g_passListClear(list);
    return list;
}

// Shared detour body. The per-target wrappers above pass their compile-time
// resolver kind; the body uses it to tag the DrawableState and to call
// through the right original-fn pointer for the tail call.
static void* DetourGetRenderPassesShared(void* self,
                                         void* geometry,
                                         uint32_t technique,
                                         void* arg4,
                                         SemanticCapture::ResolverKind kind,
                                         GetRenderPasses_t original) {
    // [AnimSync] ordering probe: which threads fire, and do fires land while
    // Tick (hkPresent) is running -- i.e. is the engine building the next
    // frame concurrently with Present? One relaxed load per fire.
    {
        static thread_local bool t_registered = false;
        if (!t_registered) {
            t_registered = true;
            const uint32_t tid = GetCurrentThreadId();
            for (auto& slot : g_fireTids) {
                uint32_t expect = 0;
                if (slot.compare_exchange_strong(expect, tid, std::memory_order_relaxed)) break;
            }
        }
        if (g_inTick.load(std::memory_order_relaxed)) {
            g_firesDuringTick.fetch_add(1, std::memory_order_relaxed);
        }
    }
    // Self-timing: one fire in 16 is timed and weighted x16 (redesign phase
    // 2). Timing every fire was two steady_clock reads per engine draw.
    const uint64_t fireN = g_totalFires.fetch_add(1, std::memory_order_relaxed);
    const bool timed = (fireN & 15u) == 0;
    std::chrono::steady_clock::time_point tFire0;
    if (timed) tFire0 = std::chrono::steady_clock::now();
    auto finishTiming = [&]() {
        if (!timed) return;
        g_fireNs.fetch_add(16ull * (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - tFire0).count(), std::memory_order_relaxed);
    };

    // Material lives at [self + 0x58] for ALL BSShaderProperty subclasses
    // (Lighting / Water / Effect) -- the slot is inherited from the base
    // class. F4SE NiProperties.h:108-136 confirms layout. Previous code
    // read +0x48 (which is BSFadeNode* pFadeNode); see findings doc
    // 2026-04-29-bswatershaderproperty-re.md for the bug analysis.
    void* material = nullptr;
    if (self) {
        material = *reinterpret_cast<void**>(
            reinterpret_cast<uintptr_t>(self) + 0x58);
    }

    const PassKey key = ComputePassKey(geometry, self, material);
    const uint64_t now = Diagnostics::CurrentFrameIndex();

    // Snapshot live NiAVObject::flags (offset 0x108 -- verified against
    // f4se NiObjects.h) and the raw world transform (m_worldTransform at
    // +0x70). Safe to read here: the engine is mid-call into GetRenderPasses
    // on this geometry, so the object is live. The engine has already
    // evaluated scene-graph controllers (animated statics: doors, gates), so
    // the transform is the current pose.
    uint64_t niFlags = 0;
    alignas(16) uint8_t liveRaw[sizeof(NiTransform)] = {};
    if (geometry) {
        niFlags = *reinterpret_cast<uint64_t*>(
            reinterpret_cast<uintptr_t>(geometry) + 0x108);
        std::memcpy(liveRaw, reinterpret_cast<const void*>(
            reinterpret_cast<uintptr_t>(geometry) + 0x70), sizeof(liveRaw));
    }
    // Landscape quadrant: its renderer data, for the reuse check on the
    // locked path (see LandQuadRecycledLocked).
    void* landRendererData = nullptr;
    if (geometry) {
        const uintptr_t g = reinterpret_cast<uintptr_t>(geometry);
        if (*reinterpret_cast<const uint64_t*>(g + kOffVertexDesc) & kDescLandData) {
            landRendererData = *reinterpret_cast<void* const*>(g + kOffRendererData);
        }
    }
    // [Effects] AnimatedAlpha: an NiAlphaProperty (BSGeometry +0x130) with a
    // controller (NiObjectNET +0x18) has its threshold (+0x2A) animated;
    // record it with the shader property's alpha (+0x28). Two loads for
    // geometry without one.
    uint32_t alphaLive = 0;
    uint64_t fxColorLive = 0, fxUvLive = 0, fxFalloffLive = 0;
    if (geometry && self && g_config.effectsEnabled && g_config.effectsAnimatedAlpha) {
        const uintptr_t ap = *reinterpret_cast<const uintptr_t*>(
            reinterpret_cast<uintptr_t>(geometry) + 0x130);
        if (ap && *reinterpret_cast<const uintptr_t*>(ap + 0x18)) {
            float pa = *reinterpret_cast<const float*>(reinterpret_cast<uintptr_t>(self) + 0x28);
            pa = (pa >= 0.0f) ? (pa <= 1.0f ? pa : 1.0f) : 0.0f;  // also maps NaN to 0
            alphaLive = 0x80000000u | *reinterpret_cast<const uint8_t*>(ap + 0x2A) |
                        ((uint32_t)(pa * 255.0f + 0.5f) << 8);
        }
        // Animated effect shader (a controller on the property): the effect
        // shader multiplies the material alpha (base colour alpha) and the
        // property alpha into its output, and controllers fade either. The
        // threshold is the alpha property's, animated or not.
        if (kind == SemanticCapture::ResolverKind::Effect && material &&
            *reinterpret_cast<const uintptr_t*>(reinterpret_cast<uintptr_t>(self) +
                                                Layout::NiObjectNET::kController)) {
            float a = *reinterpret_cast<const float*>(reinterpret_cast<uintptr_t>(self) +
                                                      Layout::BSShaderProperty::kAlpha) *
                      *reinterpret_cast<const float*>(reinterpret_cast<uintptr_t>(material) +
                                                      Layout::BSEffectShaderMaterial::kBaseColorAlpha);
            a = (a >= 0.0f) ? (a <= 1.0f ? a : 1.0f) : 0.0f;  // also maps NaN to 0
            const uint32_t ref = ap ? *reinterpret_cast<const uint8_t*>(ap + 0x2A) : 0u;
            alphaLive = 0x80000000u | ref | ((uint32_t)(a * 255.0f + 0.5f) << 8);
            // [Effects] LiveMeshes: the colour, emissive multiple, UV and
            // falloff the same controllers animate.
            if (g_config.effectsLiveMeshes) {
                const uintptr_t m = reinterpret_cast<uintptr_t>(material);
                auto f = [m](uintptr_t off) { return *reinterpret_cast<const float*>(m + off); };
                namespace EM = Layout::BSEffectShaderMaterial;
                fxColorLive = PackHalf4(f(EM::kBaseColor), f(EM::kBaseColor + 4),
                                        f(EM::kBaseColor + 8), f(EM::kBaseColorScale)) | 1ull;
                fxUvLive = PackHalf4(f(EM::kTexCoordOffset), f(EM::kTexCoordOffset + 4),
                                     f(EM::kTexCoordScale), f(EM::kTexCoordScale + 4));
                fxFalloffLive = PackHalf4(f(EM::kFalloff), f(EM::kFalloff + 4),
                                          f(EM::kFalloff + 8), f(EM::kFalloff + 12));
            }
        }
    }

    // [Emissive] LiveEmission: the emissive colour and multiple that a
    // controller on the lighting property animates (a lamp's power state) or
    // that follow the region's weather and hour (stadium floodlights).
    // Two loads for properties without either. Recorded whatever the setting says,
    // so it can be switched on while playing.
    uint64_t emissiveLive = 0;
    if (kind == SemanticCapture::ResolverKind::Lighting && self) {
        const uintptr_t p = reinterpret_cast<uintptr_t>(self);
        if (*reinterpret_cast<const uintptr_t*>(p + Layout::NiObjectNET::kController) ||
            (*reinterpret_cast<const uint64_t*>(p + Layout::BSShaderProperty::kFlags) &
             Layout::BSLightingShaderProperty::kExternalEmittance)) {
            const float* c = *reinterpret_cast<const float* const*>(
                p + Layout::BSLightingShaderProperty::kEmissiveColor);
            if (c) {
                emissiveLive = PackHalf4(c[0], c[1], c[2],
                    *reinterpret_cast<const float*>(
                        p + Layout::BSLightingShaderProperty::kEmitColorScale)) | 1ull;
            }
        }
    }

    // ---- Render-time frame snapshot ([Skinning] BoneSource) ----
    // The first render pass of a frame latches the camera + 1P camera bone;
    // every skinned shape snapshots its bones once per frame (later shadow /
    // extra passes of the same frame are dropped inside). Taken whatever
    // BoneSource says, so [BoneCadence] can compare both sources.
    if (geometry && g_config.skinningEnabled) {
        uint64_t prevSnap = g_renderSnapFrame.load(std::memory_order_relaxed);
        if (prevSnap != now &&
            g_renderSnapFrame.compare_exchange_strong(prevSnap, now,
                                                      std::memory_order_relaxed)) {
            CaptureRenderFrameSnapshot(now);
        }
        // BSGeometry::vertexDesc (+0x150), kFlag_Skinned = bit 50 (F4SE
        // BSGeometry.h). The geometry is live for the duration of the call.
        const uint64_t vertexDesc = *reinterpret_cast<const uint64_t*>(
            reinterpret_cast<uintptr_t>(geometry) + 0x150);
        if (vertexDesc & (1ull << 50)) {
            SkinnedMeshes::CaptureAtRender(key, now);
        }
    }

    // ---- Fast path (redesign phase 2) ----
    // Known object, raw transform identical to the last locked fire: only
    // the sighting needs recording. Skipped while a destroyed geometry is
    // waiting to be drained, so a re-used address always meets the locked
    // path's dead check.
    if (geometry && g_config.fastSightings &&
        g_deadPending.load(std::memory_order_relaxed) == 0) {
        const uint32_t slot = SightFind(key);
        if (slot != kNoSightSlot) {
            Sighting& s = g_sight[slot];
            const uint32_t q1 = s.xfSeq.load(std::memory_order_acquire);
            if (q1 != 0 && (q1 & 1u) == 0 &&
                std::memcmp(s.rawXf, liveRaw, sizeof(liveRaw)) == 0) {
                std::atomic_thread_fence(std::memory_order_acquire);
                if (s.xfSeq.load(std::memory_order_relaxed) == q1) {
                    s.lastSeen.store(now, std::memory_order_relaxed);
                    s.flags.store(niFlags, std::memory_order_relaxed);
                    s.lastTech.store(technique, std::memory_order_relaxed);
                    s.lastArg4.store(reinterpret_cast<uint64_t>(arg4), std::memory_order_relaxed);
                    if (alphaLive) s.alphaLive.store(alphaLive, std::memory_order_relaxed);
                    if (fxColorLive && g_sightFx) {
                        SightFx& fx = g_sightFx[slot];
                        fx.uv.store(fxUvLive, std::memory_order_relaxed);
                        fx.falloff.store(fxFalloffLive, std::memory_order_relaxed);
                        fx.color.store(fxColorLive, std::memory_order_relaxed);
                    }
                    if (emissiveLive && g_sightFx) {
                        g_sightFx[slot].color.store(emissiveLive, std::memory_order_relaxed);
                    }
                    if (timed) g_fastFires.fetch_add(16, std::memory_order_relaxed);
                    if (kind == SemanticCapture::ResolverKind::Lighting && self &&
                        g_elideGate.load(std::memory_order_relaxed)) {
                        const uint8_t verdict = ElideVerdict(s, key, self, technique, now,
                                                             landRendererData != nullptr);
                        if (verdict == kElideYes) {
                            g_elided.fetch_add(1, std::memory_order_relaxed);
                            finishTiming();
                            return ElidePasses(self);
                        }
                        g_elidePassed[verdict].fetch_add(1, std::memory_order_relaxed);
                    }
                    finishTiming();
                    return original(self, geometry, technique, arg4);
                }
            }
        }
    }

    // ---- Locked path: new object, moved object, or fast path off ----
    // Converted to Remix row-major 3x4 via BuildRemixTransform (Beth X/Y
    // swap built in).
    const NiTransform& worldXf = *reinterpret_cast<const NiTransform*>(liveRaw);
    float liveXf[3][4] = {};
    const bool liveXfValid = geometry != nullptr;
    if (liveXfValid) {
        SemanticCapture::BuildRemixTransform(worldXf, liveXf);
    }
    const float capturedPosX = worldXf.pos.x;
    const float capturedPosY = worldXf.pos.y;

    // Parent-chain RTTI diag (capped). One line per qualifying fire up to
    // kParentChainLogCap. Position filter skips player-attached meshes
    // (Pip-Boy, body parts, weapons) whose m_worldTransform has small
    // local-space coords -- those flood the budget during loading and char
    // creation before the user reaches the dock area we want to inspect.
    constexpr float kFarFromOriginThreshold = 5000.0f;
    const bool farFromOrigin =
        capturedPosX >  kFarFromOriginThreshold ||
        capturedPosX < -kFarFromOriginThreshold ||
        capturedPosY >  kFarFromOriginThreshold ||
        capturedPosY < -kFarFromOriginThreshold;
    if (geometry && g_moduleBase && farFromOrigin &&
        g_parentChainLogs.load(std::memory_order_relaxed) < kParentChainLogCap) {
        const uint64_t logN = g_parentChainLogs.fetch_add(1, std::memory_order_relaxed);
        // Re-check after the increment: two threads can pass the pre-check
        // simultaneously; only tickets below the cap may log.
        if (logN < kParentChainLogCap) {
            unsigned long exc = 0;
            LogParentChainGuarded(logN, geometry, g_moduleBase, &exc);
        }
    }

    {
        std::lock_guard<PerfLog::TimedMutex> lock(g_drawableMutex);
        // Engine-owned lifetime (redesign phase 1): this address belonged to
        // a geometry the engine destroyed this frame, and Tick has not yet
        // released that object's entry. Recording now would bind the new
        // object to the old entry (old mesh, new pose). Skip one frame; the
        // next fire after the drain creates a fresh entry.
        if (IsGeometryDeadPendingLocked(geometry)) {
            g_lifetimeSkippedFires.fetch_add(1, std::memory_order_relaxed);
        } else if (landRendererData &&
                   LandQuadRecycledLocked(geometry, landRendererData, &worldXf.pos.x)) {
            // A pooled landscape quadrant now showing another cell: same
            // as a death, skipped until Tick has released its old entries.
            g_lifetimeSkippedFires.fetch_add(1, std::memory_order_relaxed);
        } else if (geometry && g_drawableMap.find(key) == g_drawableMap.end() &&
                   Interface3DCapture::IsInterfaceGeometry(geometry)) {
            // A new shape in an Interface3D renderer's own scene graph (the
            // HUD glass and shadow quads), registered outside its
            // main-screen pass: never a world drawable.
            Interface3DCapture::NoteKeptOut(/*byRoot=*/true);
        } else {
            auto& state = g_drawableMap[key];  // inserts default-constructed if new
            if (state.firstSeenFrame == 0) {
                state.firstSeenFrame = now;
                state.geometry = geometry;
                state.property = self;
                state.material = material;
                state.initialFlags = niFlags;
                // Parent chain two levels up (NiAVObject::m_parent at +0x28),
                // read once: only first sight ever stored it. The LOD-or-
                // similar marker may sit on a grouping parent rather than on
                // the leaf shape.
                if (geometry) {
                    void* p1 = *reinterpret_cast<void**>(
                        reinterpret_cast<uintptr_t>(geometry) + 0x28);
                    state.parent1 = p1;
                    if (p1) {
                        state.parent2 = *reinterpret_cast<void**>(
                            reinterpret_cast<uintptr_t>(p1) + 0x28);
                    }
                }
                state.resolverKind = kind;  // tag once on first-seen
                state.sightSlot = SightInsertLocked(key, now, niFlags);
                TrackGeometryLocked(geometry);
                ScanTrackLocked(key);
            }
            state.lastSeenFrame      = now;
            state.lastFlags          = niFlags;
            state.fireCount         += 1;
            state.lastTechniqueFlags = technique;
            if (state.sightSlot != kNoSightSlot) {
                Sighting& s = g_sight[state.sightSlot];
                s.lastSeen.store(now, std::memory_order_relaxed);
                s.flags.store(niFlags, std::memory_order_relaxed);
                s.lastTech.store(technique, std::memory_order_relaxed);
                s.lastArg4.store(reinterpret_cast<uint64_t>(arg4), std::memory_order_relaxed);
                if (alphaLive) s.alphaLive.store(alphaLive, std::memory_order_relaxed);
                if (fxColorLive && g_sightFx) {
                    SightFx& fx = g_sightFx[state.sightSlot];
                    fx.uv.store(fxUvLive, std::memory_order_relaxed);
                    fx.falloff.store(fxFalloffLive, std::memory_order_relaxed);
                    fx.color.store(fxColorLive, std::memory_order_relaxed);
                }
                if (emissiveLive && g_sightFx) {
                    state.emissiveAnimated = true;
                    g_sightFx[state.sightSlot].color.store(emissiveLive, std::memory_order_relaxed);
                }
                // The fast path compares against the raw transform of the
                // last locked fire. Kept current even while the fast path is
                // off, so switching it on can never compare against a pose
                // older than the one DrawableState holds.
                if (liveXfValid) {
                    SightWriteXfLocked(state.sightSlot, liveRaw, now);
                }
            }
            // [Skinning] SyncRigidAttachments: a rigid actor attachment's
            // pose is Tick's (read with the bones); the fire-time one is from
            // an earlier moment of the engine's frame and would make the part
            // alternate between the two samples.
            if (liveXfValid && !TickOwnsPose(state)) {
                // Store + queue only on actual change (bitwise). Static geometry
                // re-fires with an identical transform and costs one memcmp;
                // animating objects (doors, gates) differ every frame and get
                // queued for OnFrame's DrainDirtyPoses.
                const bool changed = !state.liveTransformValid ||
                    std::memcmp(state.liveWorldTransform, liveXf, sizeof(liveXf)) != 0;
                if (changed) {
                    std::memcpy(state.liveWorldTransform, liveXf, sizeof(liveXf));
                    state.liveTransformValid = true;
                    if (!state.poseDirty) {
                        state.poseDirty = true;
                        g_dirtyPoses.push_back(key);
                    }
                }
            }
        }
    }

    if (timed) g_slowFires.fetch_add(16, std::memory_order_relaxed);
    if (kind == SemanticCapture::ResolverKind::Lighting &&
        g_elideGate.load(std::memory_order_relaxed)) {
        g_elidePassed[kElidePassLocked].fetch_add(1, std::memory_order_relaxed);
    }
    finishTiming();
    return original(self, geometry, technique, arg4);
}

// An Interface3D renderer's own draw (HUD glass quad, menu background, the
// lockpicking lock): straight to the engine, never a world drawable.
static inline bool InterfaceDraw() {
    if (!Interface3DCapture::InterfacePassActive()) return false;
    Interface3DCapture::NoteKeptOut(/*byRoot=*/false);
    return true;
}

// Per-target wrappers. Each captures its kind as a compile-time constant
// and calls through with the matching original-fn pointer from g_hookTargets.
void* __fastcall DetourGetRenderPasses_Lighting(void* self, void* geometry,
                                                uint32_t technique, void* arg4) {
    if (InterfaceDraw()) return g_hookTargets[0].original(self, geometry, technique, arg4);

    if (g_config.effectsDistortion) {
        DistortionVolumes::Note(self, geometry, Diagnostics::CurrentFrameIndex());
    }
    return DetourGetRenderPassesShared(self, geometry, technique, arg4,
                                       SemanticCapture::ResolverKind::Lighting,
                                       g_hookTargets[0].original);
}

void* __fastcall DetourGetRenderPasses_Water(void* self, void* geometry,
                                             uint32_t technique, void* arg4) {
    if (InterfaceDraw()) return g_hookTargets[1].original(self, geometry, technique, arg4);
    return DetourGetRenderPassesShared(self, geometry, technique, arg4,
                                       SemanticCapture::ResolverKind::Water,
                                       g_hookTargets[1].original);
}

// Visual effects ([Effects]): effect-shader BSTriShapes become effect
// drawables (lighting resolver, effect branch) and NiParticles systems
// become particle drawables whose quads are captured here, every frame the
// engine draws them. Anything the classification rejects (refraction,
// membrane overlays, fake volumetrics) and other geometry types (strip
// particles, lines) go straight to the engine.
// `sightReticle`: a first-person sight reticle (Effects::IsViewModelReticle),
// drawn whatever [Effects] Enabled and Meshes say.
static void* EffectFxFire(void* self, void* geometry, uint32_t technique, void* arg4,
                          GetRenderPasses_t original, const char* shapeName,
                          bool sightReticle = false) {
    const uint8_t type = Effects::GeometryType(geometry);
    const EffectGeometry::Take take = EffectGeometry::ForType(type);
    const bool particles = take == EffectGeometry::Take::Particles;
    // BSSubIndexTriShape (actor and armor parts) only as actor glass: the
    // Protectron's canopy is one; its other effect shapes are membranes.
    const bool actorGlassOnly = take == EffectGeometry::Take::ActorGlassOnly;
    const bool triShape = take == EffectGeometry::Take::Mesh || actorGlassOnly;
    if (particles ? (!g_config.effectsParticles || sightReticle)
                  : (!triShape || (!g_config.effectsMeshes && !sightReticle))) {
        return original(self, geometry, technique, arg4);
    }
    Effects::FxInfo fx;
    if (!Effects::ClassifyFx(self, particles, shapeName, /*full=*/false, &fx, geometry) ||
        (actorGlassOnly && !fx.actorGlassOnly)) {
        if (actorGlassOnly && !fx.reject) fx.reject = "BSSubIndexTriShape that is not actor glass";
        if (g_config.effectsLog) {
            static std::atomic<int> sRejectLogs{0};
            static std::mutex s_mx;
            static std::unordered_set<void*> s_seen;
            bool first = false;
            {
                std::lock_guard<std::mutex> lk(s_mx);
                first = s_seen.size() < 4096 && s_seen.insert(self).second;
            }
            if (first && sRejectLogs.fetch_add(1, std::memory_order_relaxed) < 64) {
                _MESSAGE("FO4RemixPlugin: [Effects] skip shape=\"%s\" type=%u texture=\"%s\" "
                         "flags=%016llX -- %s",
                         shapeName ? shapeName : "", (unsigned)type, fx.textureName,
                         (unsigned long long)fx.propFlags, fx.reject ? fx.reject : "?");
            }
        }
        return original(self, geometry, technique, arg4);
    }
    if (particles) {
        void* material = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(self) + 0x58);
        Effects::CaptureParticles(ComputePassKey(geometry, self, material), self, geometry,
                                  Diagnostics::CurrentFrameIndex());
    }
    return DetourGetRenderPassesShared(self, geometry, technique, arg4,
                                       particles ? SemanticCapture::ResolverKind::Particles
                                                 : SemanticCapture::ResolverKind::Effect,
                                       original);
}

// Effect-shader geometry. Light sources ([Emissive] EffectEmitters) and
// visual effects ([Effects]) become drawables; everything else goes
// straight to the engine without touching the drawable map. The engine is
// mid-call on this property, so its fields are live.
void* __fastcall DetourGetRenderPasses_Effect(void* self, void* geometry,
                                              uint32_t technique, void* arg4) {
    GetRenderPasses_t original = g_hookTargets[2].original;
    if (!geometry || !self || InterfaceDraw()) return original(self, geometry, technique, arg4);
    const char* shapeName = static_cast<NiAVObject*>(geometry)->m_name.c_str();
    // First-person sight reticles are visual effects even with [Effects] off
    // (and never retained emitters).
    if (!g_config.effectsEnabled && Effects::IsViewModelReticle(self, geometry, shapeName)) {
        return EffectFxFire(self, geometry, technique, arg4, original, shapeName,
                            /*sightReticle=*/true);
    }
    if (!g_config.effectEmitters && !g_config.effectsEnabled) {
        return original(self, geometry, technique, arg4);
    }
    BsExtraction::EffectEmitterInfo info;
    if (!g_config.effectEmitters ||
        !BsExtraction::ClassifyEffectEmitter(self, /*full=*/false, &info, shapeName)) {
        if (g_config.effectsEnabled) {
            return EffectFxFire(self, geometry, technique, arg4, original, shapeName);
        }
        return original(self, geometry, technique, arg4);
    }
    static std::atomic<int> sLogs{0};
    if (sLogs.load(std::memory_order_relaxed) < 48) {
        // Once per property (a static tube re-fires every frame).
        static std::mutex s_mx;
        static std::unordered_set<void*> s_seen;
        bool first = false;
        {
            std::lock_guard<std::mutex> lk(s_mx);
            first = s_seen.size() < 4096 && s_seen.insert(self).second;
        }
        if (first && sLogs.fetch_add(1, std::memory_order_relaxed) < 48) {
            const char* gn = shapeName;
            _MESSAGE("FO4RemixPlugin: [EffectEmitter] candidate shape=\"%s\" texture=\"%s\"%s "
                     "colour=(%.2f,%.2f,%.2f) scale=%.2f propFlags=%016llX",
                     gn ? gn : "", info.textureName, info.texture ? "" : " (emits base colour)",
                     info.color[0], info.color[1], info.color[2], info.scale,
                     (unsigned long long)info.propFlags);
        }
    }
    return DetourGetRenderPassesShared(self, geometry, technique, arg4,
                                       SemanticCapture::ResolverKind::Effect,
                                       original);
}

}  // namespace

bool SemanticCapture::Install() {
    if (!g_config.semanticCaptureEnabled) {
        _MESSAGE("FO4RemixPlugin: [SemCapture] disabled by config");
        return false;
    }
    if (g_installed.load()) return true;

    HMODULE hMod = GetModuleHandleA("Fallout4.exe");
    if (!hMod) {
        _MESSAGE("FO4RemixPlugin: [SemCapture] ERROR: GetModuleHandle(Fallout4.exe) failed");
        return false;
    }
    g_moduleBase = reinterpret_cast<uintptr_t>(hMod);

    // [Materials] FaceGenRuntimeTextures: the engine's face-customization
    // finish, so generated face textures are captured once finished.
    // Installed regardless of the setting (it only records), so the setting
    // can be switched on live.
    BsExtraction::InstallFaceGenRtHook(g_moduleBase);

    // Sighting table (redesign phase 2): allocated unconditionally (4 MiB)
    // so FastSightings can be switched on live, and before the capture hooks
    // so no fire ever sees it half-built.
    if (!g_sight) {
        g_sight = new (std::nothrow) Sighting[kSightCapacity];
        g_sightFx = new (std::nothrow) SightFx[kSightCapacity];
        if (!g_sight) {
            _MESSAGE("FO4RemixPlugin: [Sightings] table allocation failed -- "
                     "every fire takes the locked path");
        }
    }

    // Engine-owned lifetime (redesign phase 1). Installed before the capture
    // hooks so every geometry the capture ever records is covered. Only when
    // the startup address check passed: the RVA is for 1.11.191, and a
    // mismatch means the bytes belong to something else.
    if (g_config.engineLifetime && !g_addrGeometryDtor) {
        LPVOID addr = reinterpret_cast<LPVOID>(GameAddr::Addr(GameAddr::BSGeometry_Dtor));
        if (!addr) {
            _MESSAGE("FO4RemixPlugin: [Lifetime] ~BSGeometry failed the address check (RVA 0x%llX) "
                     "-- not hooked, TTL lifetime stays",
                     (unsigned long long)GameAddr::Rva(GameAddr::BSGeometry_Dtor));
        } else if (!HookChain::HookEntry(GameAddr::BSGeometry_Dtor, reinterpret_cast<void*>(&DetourGeometryDtor),
                                         reinterpret_cast<void**>(&g_origGeometryDtor),
                                         { "Lifetime", "BSGeometry_Dtor", "[SemanticCapture] EngineLifetime" })) {
            _MESSAGE("FO4RemixPlugin: [Lifetime] ~BSGeometry not hooked -- TTL lifetime stays");
        } else {
            g_addrGeometryDtor = addr;
            g_lifetimeHooked.store(true);
            _MESSAGE("FO4RemixPlugin: [Lifetime] hooked ~BSGeometry at RVA 0x%llX: drawables now "
                     "live exactly as long as their engine geometry",
                     (unsigned long long)GameAddr::Rva(GameAddr::BSGeometry_Dtor));
        }
    }

    size_t installedCount = 0;
    for (size_t i = 0; i < kHookTargetCount; ++i) {
        HookTarget& t = g_hookTargets[i];
        t.address = reinterpret_cast<LPVOID>(GameAddr::Addr(t.id));
        if (!t.address) {
            _MESSAGE("FO4RemixPlugin: [SemCapture] target %zu kind=%d skipped: failed the address "
                     "check (RVA 0x%llX)", i, (int)t.kind, (unsigned long long)GameAddr::Rva(t.id));
            continue;
        }
        const HookChain::Hook h = {
            "SemCapture", GameAddr::Info(t.id).name,
            t.kind == SemanticCapture::ResolverKind::Water    ? "[Water] water capture"
            : t.kind == SemanticCapture::ResolverKind::Effect ? "[Effects] effect capture"
                                                              : "lit-geometry capture (the world scene)" };
        if (!HookChain::HookEntry(t.id, t.detour, reinterpret_cast<void**>(&t.original), h)) {
            _MESSAGE("FO4RemixPlugin: [SemCapture] ERROR: target %zu (RVA 0x%llX) not hooked",
                     i, (unsigned long long)GameAddr::Rva(t.id));
            t.address = nullptr;
            continue;
        }
        ++installedCount;
        _MESSAGE("FO4RemixPlugin: [SemCapture] installed target %zu kind=%d at VA 0x%llX (RVA 0x%llX)",
                 i, (int)t.kind,
                 (unsigned long long)reinterpret_cast<uintptr_t>(t.address),
                 (unsigned long long)GameAddr::Rva(t.id));
    }

    if (installedCount == 0) {
        _MESSAGE("FO4RemixPlugin: [SemCapture] FATAL: zero hooks installed; aborting");
        return false;
    }

    // [Experimental] ElideRetainedStatics: the engine's pass-list clear,
    // called, never hooked. Null when the address check failed (the feature
    // stays off; RefreshElideGate reports "address").
    g_passListClear = reinterpret_cast<RenderPassListClear_t>(
        GameAddr::Addr(GameAddr::RenderPassList_Clear));

    // [Foliage] WindAnimation / WindGrass: decode the game's wind inputs once,
    // at startup rather than in the first tree's resolve (it scans the exe).
    if (g_config.windAnimation || g_config.windGrass) FoliageWindCapture::Install();

    g_installed.store(true);
    return true;
}

// Material re-resolve generation (host-settings "Re-resolve materials"
// button). Bumped from any thread; Tick compares each submitted entry's
// materialReresolveGen against it.
// ---- [Culling] LodEngineResidency: LOD tree walk (seeding) ----
// Capture only learns about geometry when the engine draws it, so attached
// LOD behind the camera since the load was not in Remix at all (missing from
// reflections, and resolving -- popping in -- the moment the camera turned to
// it). This walk finds every attached, unhidden LOD leaf with a lighting
// property under the terrain and object LOD roots and creates its entry as
// a first fire would, so the resolver loads it before it is looked at. It
// also keeps unresolved seeded entries inside the resolve retry window.
// Every kLodSeedPeriod ticks; bounded by node and seed caps.
namespace {
constexpr uint32_t kLodSeedPeriod   = 30;
constexpr size_t   kLodSeedMaxNodes = 40000;
constexpr size_t   kLodSeedMaxNew   = 512;

// vtable -> 0 other, 1 node, 2 geometry, 3 lighting shader property
// (RTTI read once per class). Game thread only.
std::unordered_map<uintptr_t, uint8_t> g_seedVtblKind;

uint8_t SeedClassOf(uintptr_t obj) {
    uint64_t vtbl = 0;
    if (!PeekQwordGuarded(obj, &vtbl) || !vtbl) return 0;
    auto it = g_seedVtblKind.find(static_cast<uintptr_t>(vtbl));
    if (it != g_seedVtblKind.end()) return it->second;
    char cls[64] = {};
    SemanticCapture::GetLeafClassName(reinterpret_cast<void*>(obj), cls, sizeof(cls));
    // Rooms (BSMultiBoundRoom) are nodes too: SeedWalk::NodeKindOfClass.
    const uint8_t kind = SeedWalk::NodeKindOfClass(cls);
    if (cls[0]) g_seedVtblKind.emplace(static_cast<uintptr_t>(vtbl), kind);
    return kind;
}

struct SeedLeaf {
    uintptr_t geo = 0, prop = 0, mat = 0, p1 = 0, p2 = 0;
    uint64_t  flags = 0;
    alignas(16) uint8_t xf[sizeof(NiTransform)] = {};
};

// Engine reads only (guarded); no lock held.
void CollectLodLeaves(uintptr_t root, std::vector<SeedLeaf>& out, size_t& nodes) {
    static std::vector<uintptr_t> queue;
    queue.clear();
    queue.push_back(root);
    size_t head = 0;
    while (head < queue.size() && nodes < kLodSeedMaxNodes) {
        const uintptr_t obj = queue[head++];
        ++nodes;
        uint64_t fl = 0;
        if (!PeekQwordGuarded(obj + kOffNiFlags, &fl)) continue;
        if (fl & kNiFlagAppCulled) continue;  // hidden subtree: nothing to show
        const uint8_t kind = SeedClassOf(obj);
        if (kind == 2) {
            uint64_t prop = 0, mat = 0, p1 = 0, p2 = 0;
            if (!PeekQwordGuarded(obj + 0x138, &prop) || !prop) continue;
            if (SeedClassOf(static_cast<uintptr_t>(prop)) != 3) continue;
            if (!PeekQwordGuarded(prop + 0x58, &mat) || !mat) continue;
            if (!PeekQwordGuarded(obj + kOffNiParent, &p1) || !p1) continue;
            PeekQwordGuarded(p1 + kOffNiParent, &p2);
            SeedLeaf leaf;
            leaf.geo = obj;
            leaf.prop = static_cast<uintptr_t>(prop);
            leaf.mat = static_cast<uintptr_t>(mat);
            leaf.p1 = static_cast<uintptr_t>(p1);
            leaf.p2 = static_cast<uintptr_t>(p2);
            leaf.flags = fl;
            if (!PeekBytesGuarded(obj + 0x70, leaf.xf, sizeof(leaf.xf))) continue;
            out.push_back(leaf);
            continue;
        }
        if (kind != 1) continue;
        uint64_t data = 0, end = 0;
        if (!PeekQwordGuarded(obj + 0x128, &data) || !data) continue;
        if (!PeekQwordGuarded(obj + 0x130, &end)) continue;
        const uint32_t n = static_cast<uint32_t>((end >> 16) & 0xFFFF);  // u16 at +0x132
        for (uint32_t i = 0; i < n && i < 4096; ++i) {
            uint64_t child = 0;
            if (PeekQwordGuarded(data + 8ull * i, &child) && child) {
                queue.push_back(static_cast<uintptr_t>(child));
            }
        }
    }
}
} // namespace

static void SeedLodTree(uint64_t currentFrame) {
    uint64_t troot = 0, oroot = 0;
    void* tp = s_terrainLodRoot.GetPtr();
    void* op = s_objectLodRoot.GetPtr();
    if (tp) PeekQwordGuarded(reinterpret_cast<uintptr_t>(tp), &troot);
    if (op) PeekQwordGuarded(reinterpret_cast<uintptr_t>(op), &oroot);
    if (!troot && !oroot) return;
    // [Culling] InteriorHidesLod: nothing to find in an interior (an
    // exterior-LOD backdrop there is hidden; see CheckWorldspaceLocked).
    if (g_config.cullingInteriorHidesLod && g_inInterior) return;
    static std::vector<SeedLeaf> leaves;
    leaves.clear();
    size_t nodes = 0;
    if (troot) CollectLodLeaves(static_cast<uintptr_t>(troot), leaves, nodes);
    if (oroot) CollectLodLeaves(static_cast<uintptr_t>(oroot), leaves, nodes);
    if (leaves.empty()) return;

    size_t created = 0;
    std::lock_guard<PerfLog::TimedMutex> lock(g_drawableMutex);
    for (const SeedLeaf& lf : leaves) {
        void* geo = reinterpret_cast<void*>(lf.geo);
        const PassKey key = ComputePassKey(geo, reinterpret_cast<void*>(lf.prop),
                                           reinterpret_cast<void*>(lf.mat));
        auto it = g_drawableMap.find(key);
        if (it != g_drawableMap.end()) {
            // Still attached and unhidden but not in Remix yet: keep it
            // inside the retry window (nothing fires for it off screen).
            SemanticCapture::DrawableState& st = it->second;
            // (Not TouchSeen: SeenFrame must stay the engine's draws only --
            // OnFrame's not-drawn gate reads it.)
            if (st.lodSeeded && !st.submittedToRemix) st.resolveWindowFrame = currentFrame;
            continue;
        }
        if (created >= kLodSeedMaxNew) continue;
        if (IsGeometryDeadPendingLocked(geo)) continue;
        SemanticCapture::DrawableState& state = g_drawableMap[key];
        state.firstSeenFrame = currentFrame;
        state.geometry       = geo;
        state.property       = reinterpret_cast<void*>(lf.prop);
        state.material       = reinterpret_cast<void*>(lf.mat);
        state.initialFlags   = lf.flags;
        state.parent1        = reinterpret_cast<void*>(lf.p1);
        state.parent2        = reinterpret_cast<void*>(lf.p2);
        state.resolverKind   = SemanticCapture::ResolverKind::Lighting;
        state.lodSeeded      = true;
        // Seen = 0: the engine has not drawn it. OnFrame keeps a never-drawn
        // chunk hidden ([Culling] LodNotDrawnFrames); resolveWindowFrame
        // keeps it resolvable meanwhile.
        state.sightSlot      = SightInsertLocked(key, 0, lf.flags);
        state.resolveWindowFrame = currentFrame;
        TrackGeometryLocked(geo);
        ScanTrackLocked(key);
        state.lastSeenFrame  = 0;
        state.lastFlags      = lf.flags;
        SemanticCapture::BuildRemixTransform(*reinterpret_cast<const NiTransform*>(lf.xf),
                                             state.liveWorldTransform);
        state.liveTransformValid = true;
        if (state.sightSlot != kNoSightSlot) SightWriteXfLocked(state.sightSlot, lf.xf, currentFrame);
        ++created;
    }
    if (created) g_lodSeeded.fetch_add(created, std::memory_order_relaxed);
}

// [LodPass] diagnostic, every 300 ticks: which pass fired for LOD chunks the
// plugin shows and the engine drew in the last 4 frames, against the same
// histogram for ordinary statics (the main scene pass dominates those). Key =
// (technique id, 4th argument of GetRenderPasses). If the LOD fires sit on
// keys the statics do not use, they come from a non-main pass (shadow,
// reflection, occlusion) and "drawn" should exclude them.
static void LogLodPassHistogram(uint64_t currentFrame) {
    if (!g_sight) return;
    struct K { uint32_t tech; uint64_t arg; bool operator==(const K& o) const {
        return tech == o.tech && arg == o.arg; } };
    struct H { size_t operator()(const K& k) const {
        return std::hash<uint64_t>{}(k.arg ^ (uint64_t(k.tech) * 0x9E3779B97F4A7C15ull)); } };
    std::unordered_map<K, uint32_t, H> lod, stat;
    uint32_t lodN = 0, statN = 0;
    {
        std::lock_guard<PerfLog::TimedMutex> lock(g_drawableMutex);
        for (const auto& [key, st] : g_drawableMap) {
            if (!st.submittedToRemix || st.sightSlot == kNoSightSlot) continue;
            const uint64_t seen = SeenFrame(st);
            if (seen == 0 || currentFrame > seen + 4) continue;
            if (st.isSkinnedActor || st.isViewModel) continue;
            if (st.isLODChunk && st.chunkEngineHidden) continue;
            const Sighting& sg = g_sight[st.sightSlot];
            const K k{ sg.lastTech.load(std::memory_order_relaxed),
                       sg.lastArg4.load(std::memory_order_relaxed) };
            if (st.isLODChunk) { ++lod[k]; ++lodN; } else { ++stat[k]; ++statN; }
        }
    }
    auto top = [](const std::unordered_map<K, uint32_t, H>& m, char* out, size_t cap) {
        std::vector<std::pair<uint32_t, K>> v;
        for (const auto& kv : m) v.push_back({ kv.second, kv.first });
        std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        size_t o = 0;
        out[0] = 0;
        for (size_t i = 0; i < v.size() && i < 6 && o < cap; ++i) {
            o += std::snprintf(out + o, cap - o, " %u@tech=%08X/arg4=%llX", v[i].first,
                               v[i].second.tech, (unsigned long long)v[i].second.arg);
        }
    };
    char a[640], b[640];
    top(lod, a, sizeof(a));
    top(stat, b, sizeof(b));
    _MESSAGE("FO4RemixPlugin: [LodPass] worldspace=%08X drawn-in-4-frames LOD shown=%u:%s | statics=%u:%s",
             g_worldspaceFormId, lodN, a, statN, b);
}

// ---- [Diagnostics] NearbyDumpRadius: missing-geometry probe (2026-09-23) ----
// Diamond City (run11/run14/run15): large full-detail surfaces -- stall
// walls, sign backings, metal panels -- are absent from the Remix scene (the
// sky shows through) while their small neighbours (bolts, letters) render.
// The periodic counters cannot say which stage lost them. This walks the
// loaded cells' scene graph (TES+0x20, every attached cell root hangs under
// it) around the player and logs every shape the engine has not hidden with
// the plugin's view of it:
//   NOT_CAPTURED  no capture entry: the render-pass hook never fired for it
//                 (prop= names the shader property class; only lighting and
//                 water properties are hooked)
//   PENDING       captured, not submitted (gate= last resolver step)
//   LOD_HIDDEN    captured, tagged as a LOD chunk, hidden by the LOD rules
//   CELL_HIDDEN   hidden with its cell ([Culling] FullDetailFollowsCell)
//   SUBMITTED     in the Remix scene as far as the plugin knows
// Largest shapes first, capped per dump. Engine reads only (guarded).
namespace {
struct NearbyLeaf {
    uintptr_t geo = 0, prop = 0, p1 = 0, p2 = 0;
    float     bound[4] = {};  // world centre xyz, radius (Beth units)
    float     dist = 0.0f;
    uint8_t   via = 0;        // kViaRoom / kViaCulled bits
};
constexpr uint8_t kViaRoom   = 1;  // found under a room of the interior's portal graph
constexpr uint8_t kViaCulled = 2;  // below an app-culled room / portal-shared node

// A node class that shows only some of its children (a switch, damage stages,
// debris). RTTI read once per class. Game thread only.
bool ShowsSomeChildren(uintptr_t obj) {
    static std::unordered_map<uintptr_t, bool> s_byVtbl;
    uint64_t vtbl = 0;
    if (!PeekQwordGuarded(obj, &vtbl) || !vtbl) return true;
    auto it = s_byVtbl.find(static_cast<uintptr_t>(vtbl));
    if (it != s_byVtbl.end()) return it->second;
    char cls[64] = {};
    SemanticCapture::GetLeafClassName(reinterpret_cast<void*>(obj), cls, sizeof(cls));
    bool some = false;
    for (const char* part : { "Switch", "NiLODNode", "Range", "Blast", "Damage", "Debris" }) {
        some = some || std::strstr(cls, part) != nullptr;
    }
    if (cls[0]) s_byVtbl.emplace(static_cast<uintptr_t>(vtbl), some);
    return some;
}

// Below such a node? Walks up to the scene graph's top.
bool BelowPartlyShownNode(uintptr_t node) {
    for (int hop = 0; node && hop < 48; ++hop) {
        if (ShowsSomeChildren(node)) return true;
        uint64_t parent = 0;
        if (!PeekQwordGuarded(node + kOffNiParent, &parent)) return true;
        node = static_cast<uintptr_t>(parent);
    }
    return false;
}

// How one walk treats app-culled nodes and distance.
struct NearbyWalkOpts {
    float radius      = 0.0f;   // prune subtrees farther than this; <= 0 = no distance limit
    bool  unskipRooms = false;  // interior + [Culling] SeedInteriorRooms: walk culled rooms
    uint8_t rootVia   = 0;      // via bits for everything under the root
    bool  rootForced  = false;  // walk the root even when app-culled (a room from the graph)
};

// What a walk saw: nodes, and every app-culled node by reason.
struct NearbyWalkStats {
    size_t nodes = 0;
    size_t roomsSeen = 0;           // BSMultiBoundRoom nodes met in the walk
    SeedWalk::CulledStats culled;
};

// Why an app-culled node is culled (SeedWalk::ClassifyCulled), engine reads
// guarded. Called only for culled nodes, so the name/class reads stay rare.
SeedWalk::Culled ClassifyCulledNode(uintptr_t obj, uint64_t fl, bool unskipRooms,
                                    char* cls, size_t clsCap) {
    SeedWalk::CulledFacts f;
    cls[0] = '\0';
    // Class name read once per vtable (exteriors can hold thousands of
    // culled nodes per walk). Game thread only.
    struct ClsName { char s[48]; };
    static std::unordered_map<uintptr_t, ClsName> s_clsByVtbl;
    uint64_t vtbl = 0;
    if (PeekQwordGuarded(obj, &vtbl) && vtbl) {
        auto cit = s_clsByVtbl.find(static_cast<uintptr_t>(vtbl));
        if (cit == s_clsByVtbl.end()) {
            ClsName n{};
            SemanticCapture::GetLeafClassName(reinterpret_cast<void*>(obj), n.s, sizeof(n.s));
            if (n.s[0]) cit = s_clsByVtbl.emplace(static_cast<uintptr_t>(vtbl), n).first;
        }
        if (cit != s_clsByVtbl.end()) std::snprintf(cls, clsCap, "%s", cit->second.s);
    }
    char name[64] = {};
    PeekNameGuarded(reinterpret_cast<void*>(obj), name, sizeof(name));
    f.cls = cls;
    f.name = name;
    f.unskipRooms = unskipRooms;
    if (fl & kNiFlagTopFadeNode) {
        uint64_t owner = 0, formFlags = 0;
        if (PeekQwordGuarded(obj + kOffFadeNodeOwner, &owner) && owner &&
            PeekQwordGuarded(static_cast<uintptr_t>(owner) + kOffRefrFormFlags, &formFlags)) {
            f.ownerDisabled = (formFlags & kFormDisabledOrDeleted) != 0;
        }
    }
    uint64_t parent = 0;
    if (PeekQwordGuarded(obj + kOffNiParent, &parent) && parent) {
        f.parentShowsSome = ShowsSomeChildren(static_cast<uintptr_t>(parent));
    }
    return SeedWalk::ClassifyCulled(f);
}

// Whether this node is the model of a reference that is disabled or deleted
// (a holiday decoration out of season, a quest's later state). The game does
// not always mark the model's node as culled then, it just never draws it.
bool OwnerSwitchedOff(uintptr_t obj, uint64_t fl) {
    if (!(fl & kNiFlagTopFadeNode)) return false;
    uint64_t owner = 0, formFlags = 0;
    if (!PeekQwordGuarded(obj + kOffFadeNodeOwner, &owner) || !owner ||
        !PeekQwordGuarded(static_cast<uintptr_t>(owner) + kOffRefrFormFlags, &formFlags) ||
        !(formFlags & kFormDisabledOrDeleted)) {
        return false;
    }
    static std::unordered_set<uint32_t> s_logged;  // game thread only
    uint64_t idWord = 0;
    if (s_logged.size() < 48 && PeekQwordGuarded(static_cast<uintptr_t>(owner) + Layout::TESForm::kFormID, &idWord) &&
        s_logged.insert(static_cast<uint32_t>(idWord)).second) {
        char name[64] = {};
        PeekNameGuarded(reinterpret_cast<void*>(obj), name, sizeof(name));
        _MESSAGE("FO4RemixPlugin: [SeedNearby] left out: reference %08X \"%s\" is switched off in the game (flags %08X)",
                 static_cast<uint32_t>(idWord), name, static_cast<uint32_t>(formFlags));
    }
    return true;
}

constexpr size_t kNearbyMaxNodes = 200000;

void CollectNearbyLeaves(uintptr_t root, const float player[3], const NearbyWalkOpts& opt,
                         std::vector<NearbyLeaf>& out, NearbyWalkStats& st) {
    struct Item { uintptr_t obj; uint8_t via; };
    static std::vector<Item> queue;
    queue.clear();
    queue.push_back({ root, opt.rootVia });
    size_t head = 0;
    while (head < queue.size() && st.nodes < kNearbyMaxNodes) {
        const Item it = queue[head++];
        const uintptr_t obj = it.obj;
        uint8_t via = it.via;
        ++st.nodes;
        uint64_t fl = 0;
        if (!PeekQwordGuarded(obj + kOffNiFlags, &fl)) continue;
        const bool forcedRoot = opt.rootForced && head == 1;
        if ((fl & kNiFlagAppCulled) && !forcedRoot) {
            // Hidden: walk it only when the engine culls it for visibility
            // (an interior room or portal-shared node); anything hidden on
            // purpose stays out. Counted by reason for the log.
            char cls[64];
            const SeedWalk::Culled why = ClassifyCulledNode(obj, fl, opt.unskipRooms, cls, sizeof(cls));
            st.culled.Add(why, cls);
            if (why != SeedWalk::Culled::WalkRoom) continue;
            via |= kViaCulled;
        } else if ((fl & kNiFlagAppCulled) && forcedRoot) {
            st.culled.Add(SeedWalk::Culled::WalkRoom, nullptr);
            via |= kViaCulled;
        } else if (OwnerSwitchedOff(obj, fl)) {
            st.culled.Add(SeedWalk::Culled::SkipDisabled, nullptr);
            continue;
        }
        // Node bounds are world bounds of the whole subtree: prune subtrees
        // that cannot reach the sphere around the player.
        uint64_t q0 = 0, q1 = 0;
        float b[4] = {};
        if (PeekQwordGuarded(obj + 0xB0, &q0) && PeekQwordGuarded(obj + 0xB8, &q1)) {
            std::memcpy(&b[0], &q0, 8);
            std::memcpy(&b[2], &q1, 8);
        }
        const bool boundOk = std::isfinite(b[0]) && std::isfinite(b[1]) && std::isfinite(b[2]) &&
                             std::isfinite(b[3]) && b[3] > 0.0f && b[3] < 1.0e7f;
        float dist = 0.0f;
        if (boundOk) {
            const float dx = b[0] - player[0], dy = b[1] - player[1], dz = b[2] - player[2];
            dist = std::sqrt(dx * dx + dy * dy + dz * dz);
            // Never the root itself: its bound can be stale right after a jump, and the walk would find nothing.
            if (head > 1 && opt.radius > 0.0f && dist - b[3] > opt.radius) continue;
        }
        const uint8_t kind = SeedClassOf(obj);
        if (kind == 2) {
            NearbyLeaf leaf;
            leaf.geo = obj;
            uint64_t prop = 0, p1 = 0, p2 = 0;
            PeekQwordGuarded(obj + 0x138, &prop);
            PeekQwordGuarded(obj + kOffNiParent, &p1);
            if (p1) PeekQwordGuarded(p1 + kOffNiParent, &p2);
            leaf.prop = static_cast<uintptr_t>(prop);
            leaf.p1 = static_cast<uintptr_t>(p1);
            leaf.p2 = static_cast<uintptr_t>(p2);
            std::memcpy(leaf.bound, b, sizeof(b));
            leaf.dist = dist;
            leaf.via = via;
            out.push_back(leaf);
            continue;
        }
        if (kind != 1) continue;
        {
            // Rooms seen by this walk (the cell-root walk normally meets
            // none: rooms are not attached under the cell root).
            static std::unordered_map<uintptr_t, bool> s_roomVtbl;
            uint64_t vtbl = 0;
            if (PeekQwordGuarded(obj, &vtbl) && vtbl) {
                auto rv = s_roomVtbl.find(static_cast<uintptr_t>(vtbl));
                if (rv == s_roomVtbl.end()) {
                    char cls[64] = {};
                    SemanticCapture::GetLeafClassName(reinterpret_cast<void*>(obj), cls, sizeof(cls));
                    rv = s_roomVtbl.emplace(static_cast<uintptr_t>(vtbl), SeedWalk::IsRoomClass(cls)).first;
                }
                if (rv->second) ++st.roomsSeen;
            }
        }
        uint64_t data = 0, end = 0;
        if (!PeekQwordGuarded(obj + 0x128, &data) || !data) continue;
        if (!PeekQwordGuarded(obj + 0x130, &end)) continue;
        const uint32_t n = static_cast<uint32_t>((end >> 16) & 0xFFFF);  // u16 at +0x132
        for (uint32_t i = 0; i < n && i < 4096; ++i) {
            uint64_t child = 0;
            if (PeekQwordGuarded(data + 8ull * i, &child) && child) {
                queue.push_back({ static_cast<uintptr_t>(child), via });
            }
        }
    }
}

// The interior's portal graph (rooms and portals), or 0. Engine reads
// guarded; the graph and its node are checked by RTTI class so a wrong
// offset reads as "no graph" instead of walking garbage.
struct PortalGraphRead {
    uintptr_t cell = 0, graph = 0, roomsData = 0, sharedNode = 0;
    uint32_t  roomCount = 0, cellFormId = 0;
    bool      layoutBad = false;  // a graph pointer was there but its class was not BSPortalGraph
};
PortalGraphRead ReadInteriorPortalGraph(uintptr_t tes) {
    PortalGraphRead r;
    uint64_t cell = 0, loaded = 0, graph = 0;
    if (!tes || !PeekQwordGuarded(tes + Layout::TES::kInteriorCell, &cell) || !cell) return r;
    r.cell = static_cast<uintptr_t>(cell);
    if (!PeekQwordGuarded(cell + Layout::TESObjectCELL::kLoadedData, &loaded) || !loaded) return r;
    if (!PeekQwordGuarded(loaded + Layout::LoadedCellData::kPortalGraph, &graph) || !graph) return r;
    char cls[64] = {};
    SemanticCapture::GetLeafClassName(reinterpret_cast<void*>(graph), cls, sizeof(cls));
    if (std::strcmp(cls, "BSPortalGraph") != 0) { r.layoutBad = true; return r; }
    r.graph = static_cast<uintptr_t>(graph);
    uint64_t data = 0, countWord = 0, shared = 0, idWord = 0;
    if (PeekQwordGuarded(graph + Layout::BSPortalGraph::kRooms, &data) &&
        PeekQwordGuarded(graph + Layout::BSPortalGraph::kRoomCount, &countWord)) {
        const uint32_t n = static_cast<uint32_t>(countWord & 0xFFFFFFFFu);
        if (data && n > 0 && n <= 4096) {
            r.roomsData = static_cast<uintptr_t>(data);
            r.roomCount = n;
        }
    }
    if (PeekQwordGuarded(graph + Layout::BSPortalGraph::kSharedNode, &shared) && shared) {
        r.sharedNode = static_cast<uintptr_t>(shared);
    }
    if (PeekQwordGuarded(graph + Layout::BSPortalGraph::kCellFormId, &idWord)) {
        r.cellFormId = static_cast<uint32_t>(idWord & 0xFFFFFFFFu);
    }
    return r;
}

const char* LodReasonName(uint8_t r) {
    switch (r) {
        case kLodShown:        return "shown";
        case kLodRootHidden:   return "rootHidden";
        case kLodAppCulled:    return "appCulled";
        case kLodToggled:      return "toggled";
        case kLodDetached:     return "detached";
        case kLodSegHidden:    return "segHidden";
        case kLodGridCovered:  return "gridCovered";
        case kLodLoadedArea:   return "loadedArea";
        case kLodInterior:     return "interior";
        default:               return "other";
    }
}
} // namespace

static void DumpNearby(uint64_t currentFrame) {
    const float radius = g_config.nearbyDumpRadius;
    if (!(radius > 0.0f)) return;
    uint64_t tes = 0, container = 0;
    void* pp = s_tesSingleton.GetPtr();
    if (!pp || !PeekQwordGuarded(reinterpret_cast<uintptr_t>(pp), &tes) || !tes ||
        !PeekQwordGuarded(tes + Layout::TES::kCellContainer, &container) || !container) {
        _MESSAGE("FO4RemixPlugin: [Nearby] frame %llu: no cell container (TES+0x20) -- skipped",
                 (unsigned long long)currentFrame);
        return;
    }
    float player[3] = {};
    BsExtraction::GetPlayerPosition(player[0], player[1], player[2]);

    static std::vector<NearbyLeaf> leaves;
    leaves.clear();
    NearbyWalkStats ws;
    NearbyWalkOpts opt;
    opt.radius = radius;
    CollectNearbyLeaves(static_cast<uintptr_t>(container), player, opt, leaves, ws);
    // The interior's rooms are not under the cell root: walk them too, culled
    // or not ([Culling] SeedInteriorRooms decides only what the seed adds).
    uint32_t dumpRooms = 0;
    {
        const PortalGraphRead pg = ReadInteriorPortalGraph(static_cast<uintptr_t>(tes));
        NearbyWalkOpts ro = opt;
        ro.unskipRooms = true;
        ro.rootForced = true;
        ro.rootVia = kViaRoom;
        for (uint32_t i = 0; i < pg.roomCount; ++i) {
            uint64_t room = 0;
            if (!PeekQwordGuarded(pg.roomsData + 8ull * i, &room) || !room) continue;
            CollectNearbyLeaves(static_cast<uintptr_t>(room), player, ro, leaves, ws);
            ++dumpRooms;
        }
        if (pg.sharedNode) {
            CollectNearbyLeaves(pg.sharedNode, player, ro, leaves, ws);
        }
    }
    const size_t nodes = ws.nodes;
    const uint32_t culledSkipped = ws.culled.Skipped();
    std::sort(leaves.begin(), leaves.end(),
              [](const NearbyLeaf& a, const NearbyLeaf& b) { return a.bound[3] > b.bound[3]; });

    struct Info {
        PassKey  key = 0;
        const SemanticCapture::DrawableState* st = nullptr;
    };
    uint32_t nNot = 0, nPend = 0, nLod = 0, nCell = 0, nSub = 0, nOther = 0;
    constexpr uint32_t kMaxLines = 300;
    uint32_t lines = 0;
    std::lock_guard<PerfLog::TimedMutex> lock(g_drawableMutex);
    std::unordered_map<void*, std::vector<Info>> byGeo;
    byGeo.reserve(g_drawableMap.size());
    for (const auto& [key, st] : g_drawableMap) {
        if (st.geometry) byGeo[st.geometry].push_back({ key, &st });
    }
    _MESSAGE("FO4RemixPlugin: [Nearby] ---- frame %llu worldspace %08X player=(%.0f,%.0f,%.0f) "
             "radius=%.0f: %zu shapes (%zu nodes walked, %u rooms, %u hidden subtrees skipped: "
             "disabled=%u switchChild=%u marker=%u other=%u; %u culled rooms walked), "
             "largest first ----",
             (unsigned long long)currentFrame, g_worldspaceFormId, player[0], player[1], player[2],
             radius, leaves.size(), nodes, dumpRooms, culledSkipped,
             ws.culled.Of(SeedWalk::Culled::SkipDisabled), ws.culled.Of(SeedWalk::Culled::SkipSwitch),
             ws.culled.Of(SeedWalk::Culled::SkipMarker), ws.culled.Of(SeedWalk::Culled::SkipOther),
             ws.culled.Of(SeedWalk::Culled::WalkRoom));
    for (const NearbyLeaf& lf : leaves) {
        char name[64] = {}, n1[48] = {}, n2[48] = {}, cls[48] = {}, pcls[48] = {};
        PeekNameGuarded(reinterpret_cast<void*>(lf.geo), name, sizeof(name));
        if (lf.p1) PeekNameGuarded(reinterpret_cast<void*>(lf.p1), n1, sizeof(n1));
        if (lf.p2) PeekNameGuarded(reinterpret_cast<void*>(lf.p2), n2, sizeof(n2));
        SemanticCapture::GetLeafClassName(reinterpret_cast<void*>(lf.geo), cls, sizeof(cls));
        if (lf.prop) {
            SemanticCapture::GetLeafClassName(reinterpret_cast<void*>(lf.prop), pcls, sizeof(pcls));
        }
        auto it = byGeo.find(reinterpret_cast<void*>(lf.geo));
        const char* verdict = "NOT_CAPTURED";
        char detail[320] = {};
        if (it == byGeo.end()) {
            ++nNot;
        } else {
            // Worst verdict across this geometry's entries (one per pass key).
            int rank = -1;
            size_t o = 0;
            for (const Info& in : it->second) {
                const SemanticCapture::DrawableState& st = *in.st;
                const char* v;
                int r;
                if (st.isLODChunk && st.chunkEngineHidden)          { v = "LOD_HIDDEN";  r = 4; }
                else if (st.cellResidency == 2)                     { v = "CELL_HIDDEN"; r = 3; }
                else if (!st.submittedToRemix)                      { v = "PENDING";     r = 2; }
                else                                                { v = "SUBMITTED";   r = 1; }
                if (r > rank) { rank = r; verdict = v; }
                const uint64_t seen = SeenFrame(st);
                if (o < sizeof(detail)) {
                    o += std::snprintf(detail + o, sizeof(detail) - o,
                        " {key=%016llX sub=%d gate=%d tries=%u lod=%d kind=%u seeded=%d "
                        "hid=%d why=%s cell=%u seenAgo=%lld fires=%u park=%d bl=%d}",
                        (unsigned long long)in.key, st.submittedToRemix ? 1 : 0,
                        st.lastFailedResolverStep, st.resolveAttempts,
                        st.isLODChunk ? 1 : 0, (unsigned)st.chunkKind, st.lodSeeded ? 1 : 0,
                        st.chunkEngineHidden ? 1 : 0, LodReasonName(st.chunkHideReason),
                        (unsigned)st.cellResidency,
                        seen ? (long long)(currentFrame - seen) : -1LL,
                        st.fireCount, st.pressureParked ? 1 : 0, st.crashBlacklisted ? 1 : 0);
                }
            }
            if (rank == 4) ++nLod;
            else if (rank == 3) ++nCell;
            else if (rank == 2) ++nPend;
            else if (rank == 1) ++nSub;
            else ++nOther;
        }
        if (lines < kMaxLines) {
            ++lines;
            _MESSAGE("FO4RemixPlugin: [Nearby] %-12s r=%.0f d=%.0f c=(%.0f,%.0f,%.0f) geo=%p "
                     "\"%s\" cls=%s prop=%s p1=\"%s\" p2=\"%s\"%s%s",
                     verdict, lf.bound[3], lf.dist, lf.bound[0], lf.bound[1], lf.bound[2],
                     reinterpret_cast<void*>(lf.geo), name, cls, pcls[0] ? pcls : "-",
                     n1, n2, (lf.via & kViaCulled) ? " room(culled)" : (lf.via & kViaRoom) ? " room" : "",
                     detail);
        }
    }
    _MESSAGE("FO4RemixPlugin: [Nearby] ---- summary: notCaptured=%u pending=%u lodHidden=%u "
             "cellHidden=%u submitted=%u other=%u (%u lines) ----",
             nNot, nPend, nLod, nCell, nSub, nOther, lines);
}

// ---- [Culling] SeedNearby: objects the engine has not drawn yet ----
// Capture learns about geometry when the engine draws it, so right after a
// load the walls behind the player were not in Remix: sun and sky came in
// through them until the camera had turned all the way round. This walks the
// loaded cells' scene graph around the player and creates the missing entries
// as a first fire would. An entry counts as drawn once, at its creation: from
// then on it follows the rules of an object the player looked away from.
// Left to the engine's draws: skinned shapes and actors' attachments (their
// poses are taken at render time), landscape quadrants (pooled), water and
// effects, and everything below a node that shows only some of its children.
namespace {
constexpr uint32_t kNearSeedMinFrames = 15;      // between two walks
constexpr uint32_t kNearSeedPeriod    = 120;     // standing still
constexpr float    kNearSeedMoveUnits = 512.0f;  // or after moving this far
constexpr size_t   kNearSeedMaxNew    = 1024;    // entries per walk
constexpr uint64_t kDescSkinned       = 1ull << 50;  // BSGeometry::vertexDesc kFlag_Skinned
// Interior room pass ([Culling] SeedInteriorRooms): rooms walked per call
// until either budget is used; the rest follow on the next calls.
constexpr size_t   kRoomNodesPerCall  = 12000;
constexpr double   kRoomMsPerCall     = 2.0;
// Bumped by ClearDrawableMap (every loading screen). A reload into the same
// interior keeps the cell pointer (the walk's world identity) and can give
// the portal graph its old address, so without this the room pass believed
// the rooms were already walked and waited out its 600-frame repeat while
// the scene had just been emptied.
std::atomic<uint32_t> g_seedResetGen{0};

// " BSFadeNode=12 NiNode=3" for the most common "other" culled classes.
void FormatCulledClasses(const SeedWalk::CulledStats& c, char* out, size_t cap) {
    size_t o = 0;
    out[0] = '\0';
    bool used[SeedWalk::CulledStats::kClasses] = {};
    for (int k = 0; k < 4 && o < cap; ++k) {
        int best = -1;
        for (int i = 0; i < SeedWalk::CulledStats::kClasses; ++i) {
            if (!used[i] && c.otherN[i] && (best < 0 || c.otherN[i] > c.otherN[best])) best = i;
        }
        if (best < 0) break;
        used[best] = true;
        o += std::snprintf(out + o, cap - o, " %s=%u", c.otherCls[best], c.otherN[best]);
    }
}
} // namespace

static void SeedNearby(uint64_t currentFrame) {
    const float radius = g_config.cullingSeedNearbyRadius;
    if (!(radius > 0.0f)) return;
    static uint64_t  s_lastFrame = 0;      // any walk (rooms included)
    static uint64_t  s_lastMainFrame = 0;  // the walk from the cell container
    static float     s_lastPos[3] = {};
    static uintptr_t s_lastWorld = 0;
    static bool      s_more = false;  // the last walk stopped at its cap
    static SeedWalk::RoomPass s_roomPass;
    static uintptr_t s_noGraphCell = 0;    // interior already logged as "no rooms"
    static bool      s_layoutWarned = false;
    static uint32_t  s_roomsUnderRoot = 0; // rooms the last container walk met (expected 0)
    static uint32_t  s_resetGen = 0;
    if (const uint32_t gen = g_seedResetGen.load(std::memory_order_relaxed); gen != s_resetGen) {
        // The scene was cleared: walk everything again at once (main walk and
        // a fresh room pass), whatever the last walks before it did.
        s_resetGen = gen;
        s_lastFrame = 0;
        s_lastMainFrame = 0;
        s_more = false;
        s_roomPass.Reset(0);
        static std::atomic<int> s_resetLogs{0};
        if (s_resetLogs.fetch_add(1, std::memory_order_relaxed) < 16) {
            _MESSAGE("FO4RemixPlugin: [SeedNearby] scene cleared by a loading screen: "
                     "the walks start over on the next frame");
        }
    }
    if (s_lastFrame != 0 && currentFrame < s_lastFrame + kNearSeedMinFrames) return;
    const uintptr_t world = BsExtraction::GetPlayerWorldIdentity();
    if (!world) return;
    float player[3] = {};
    BsExtraction::GetPlayerPosition(player[0], player[1], player[2]);
    uint64_t tes = 0, container = 0;
    void* pp = s_tesSingleton.GetPtr();
    if (!pp || !PeekQwordGuarded(reinterpret_cast<uintptr_t>(pp), &tes) || !tes ||
        !PeekQwordGuarded(tes + Layout::TES::kCellContainer, &container) || !container) {
        return;
    }
    uint64_t interiorCell = 0;
    PeekQwordGuarded(tes + Layout::TES::kInteriorCell, &interiorCell);
    const bool inInterior = interiorCell != 0;

    // Interiors with room markers: the rooms hang off the cell's portal graph,
    // not under the cell root, so the container walk never meets them.
    PortalGraphRead pg;
    if (inInterior && g_config.cullingSeedInteriorRooms) {
        pg = ReadInteriorPortalGraph(static_cast<uintptr_t>(tes));
        if (pg.layoutBad && !s_layoutWarned) {
            s_layoutWarned = true;
            _MESSAGE("FO4RemixPlugin: [SeedRooms] the cell's portal graph has an unexpected class: "
                     "room walk skipped for this session (game version layout?)");
        }
        if (!pg.graph && pg.cell && pg.cell != s_noGraphCell) {
            s_noGraphCell = pg.cell;
            _MESSAGE("FO4RemixPlugin: [SeedRooms] interior has no rooms or portals (no portal graph): "
                     "the walk around the player covers it");
        }
    }
    // A new cell or worldspace starts the room pass over (a reloaded cell can
    // reuse the old graph's address).
    if (world != s_lastWorld) s_roomPass.Reset(0);
    const bool roomDue = pg.graph && pg.roomCount > 0 && s_roomPass.Due(pg.graph, currentFrame);

    const float mx = player[0] - s_lastPos[0], my = player[1] - s_lastPos[1], mz = player[2] - s_lastPos[2];
    const bool moved = mx * mx + my * my + mz * mz > kNearSeedMoveUnits * kNearSeedMoveUnits;
    const bool mainDue = s_lastMainFrame == 0 || s_more || moved || world != s_lastWorld ||
                         currentFrame >= s_lastMainFrame + kNearSeedPeriod;
    if (!mainDue && !roomDue) return;
    const bool newWorld = world != s_lastWorld;
    s_lastFrame = currentFrame;

    const auto t0 = std::chrono::steady_clock::now();
    static std::vector<NearbyLeaf> leaves;
    leaves.clear();
    // Interiors ([Culling] SeedInteriorWholeCell): the whole cell, not just
    // the sphere around the player. The node cap still bounds a huge cell.
    const bool wholeCell = inInterior && g_config.cullingSeedInteriorWholeCell;
    NearbyWalkStats ws;
    if (mainDue) {
        s_lastMainFrame = currentFrame;
        s_lastWorld = world;
        std::memcpy(s_lastPos, player, sizeof(s_lastPos));
        NearbyWalkOpts opt;
        opt.radius = wholeCell ? 0.0f : radius;
        opt.unskipRooms = inInterior && g_config.cullingSeedInteriorRooms;
        CollectNearbyLeaves(static_cast<uintptr_t>(container), player, opt, leaves, ws);
        s_roomsUnderRoot = static_cast<uint32_t>(ws.roomsSeen);
    }
    const size_t mainShapes = leaves.size();

    // One slice of the room pass.
    NearbyWalkStats rs;
    uint32_t roomFirst = 0, roomsWalked = 0, roomsCulled = 0, sharedWalked = 0;
    if (roomDue) {
        if (s_roomPass.graph != pg.graph) s_roomPass.Reset(pg.graph);
        roomFirst = s_roomPass.cursor < pg.roomCount ? s_roomPass.cursor : 0;
        if (roomFirst != s_roomPass.cursor) s_roomPass.cursor = 0;  // the list shrank
        NearbyWalkOpts ro;
        ro.radius = wholeCell ? 0.0f : radius;
        ro.unskipRooms = true;
        ro.rootForced = true;   // the room itself, culled or not
        ro.rootVia = kViaRoom;
        if (roomFirst == 0 && pg.sharedNode) {
            CollectNearbyLeaves(pg.sharedNode, player, ro, leaves, rs);
            sharedWalked = 1;
        }
        for (uint32_t i = roomFirst; i < pg.roomCount; ++i) {
            if (roomsWalked > 0) {
                const double ms = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - t0).count();
                if (rs.nodes >= kRoomNodesPerCall || ms >= kRoomMsPerCall) break;
            }
            ++roomsWalked;
            uint64_t room = 0, rfl = 0;
            if (!PeekQwordGuarded(pg.roomsData + 8ull * i, &room) || !room) continue;
            if (PeekQwordGuarded(room + kOffNiFlags, &rfl) && (rfl & kNiFlagAppCulled)) ++roomsCulled;
            CollectNearbyLeaves(static_cast<uintptr_t>(room), player, ro, leaves, rs);
        }
    }

    size_t created = 0, waiting = 0, createdRoom = 0, createdCulled = 0;
    uint32_t skipSkinned = 0, skipActor = 0, skipPartly = 0, skipOther = 0;
    bool capHit = false;
    {
        std::lock_guard<PerfLog::TimedMutex> lock(g_drawableMutex);
        for (const NearbyLeaf& lf : leaves) {
            uint64_t mat = 0;
            if (!lf.prop || !lf.p1 || SeedClassOf(lf.prop) != 3 ||
                !PeekQwordGuarded(lf.prop + 0x58, &mat) || !mat) {
                ++skipOther;
                continue;
            }
            void* geo = reinterpret_cast<void*>(lf.geo);
            const PassKey key = ComputePassKey(geo, reinterpret_cast<void*>(lf.prop),
                                               reinterpret_cast<void*>(mat));
            auto it = g_drawableMap.find(key);
            if (it != g_drawableMap.end()) {
                SemanticCapture::DrawableState& st = it->second;
                // Still loaded but not in Remix: nothing fires for it off
                // screen, so keep it inside the resolve retry window. Also one
                // the game has drawn before: it may have been released with its
                // cell, or run out of tries while the area loaded.
                if (!st.submittedToRemix && !st.pressureParked && !st.crashBlacklisted) {
                    st.resolveWindowFrame = currentFrame;
                    ++waiting;
                }
                continue;
            }
            uint64_t desc = 0, flags = 0;
            alignas(16) uint8_t xf[sizeof(NiTransform)] = {};
            if (!PeekQwordGuarded(lf.geo + kOffVertexDesc, &desc) || (desc & kDescLandData) ||
                !PeekQwordGuarded(lf.geo + kOffNiFlags, &flags) ||
                !PeekBytesGuarded(lf.geo + 0x70, xf, sizeof(xf))) {
                ++skipOther;
                continue;
            }
            if (desc & kDescSkinned) { ++skipSkinned; continue; }
            if (BelowPartlyShownNode(lf.p1)) { ++skipPartly; continue; }
            if (SemanticCapture::IsActorAttachedGeometry(geo)) { ++skipActor; continue; }
            if (IsGeometryDeadPendingLocked(geo)) continue;
            if (created >= kNearSeedMaxNew) { capHit = true; break; }
            SemanticCapture::DrawableState& state = g_drawableMap[key];
            state.firstSeenFrame = currentFrame;
            state.geometry       = geo;
            state.property       = reinterpret_cast<void*>(lf.prop);
            state.material       = reinterpret_cast<void*>(mat);
            state.initialFlags   = flags;
            state.parent1        = reinterpret_cast<void*>(lf.p1);
            state.parent2        = reinterpret_cast<void*>(lf.p2);
            state.resolverKind   = SemanticCapture::ResolverKind::Lighting;
            state.nearSeeded     = true;
            state.sightSlot      = SightInsertLocked(key, currentFrame, flags);
            state.lastSeenFrame  = currentFrame;
            state.resolveWindowFrame = currentFrame;
            state.lastFlags      = flags;
            TrackGeometryLocked(geo);
            ScanTrackLocked(key);
            SemanticCapture::BuildRemixTransform(*reinterpret_cast<const NiTransform*>(xf),
                                                 state.liveWorldTransform);
            state.liveTransformValid = true;
            if (state.sightSlot != kNoSightSlot) SightWriteXfLocked(state.sightSlot, xf, currentFrame);
            ++created;
            if (lf.via & kViaRoom) ++createdRoom;
            if (lf.via & kViaCulled) ++createdCulled;
        }
    }
    // A capped walk goes again soon; a capped room slice is walked again
    // (what it already added is found in the map and skipped).
    s_more = capHit;
    bool passDone = false;
    if (roomDue && !capHit) {
        const uint32_t before = s_roomPass.passes;
        s_roomPass.Advance(roomsWalked, pg.roomCount, currentFrame);
        passDone = s_roomPass.passes != before;
    }
    const double ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - t0).count();
    if (mainDue && (created > createdRoom || newWorld)) {
        char top[200];
        FormatCulledClasses(ws.culled, top, sizeof(top));
        _MESSAGE("FO4RemixPlugin: [SeedNearby] %zu objects the game has not drawn yet added within %s "
                 "(%zu shapes, %zu nodes, %zu waiting; left to the game: %u skinned, %u on actors, %u partly shown, "
                 "%u other; hidden subtrees skipped: %u disabled, %u switch children, %u markers, %u rooms (off), "
                 "%u other%s%s; %u culled rooms walked)%s, %.2f ms",
                 created - createdRoom, wholeCell ? "the interior" : "the radius", mainShapes, ws.nodes, waiting,
                 skipSkinned, skipActor, skipPartly, skipOther,
                 ws.culled.Of(SeedWalk::Culled::SkipDisabled), ws.culled.Of(SeedWalk::Culled::SkipSwitch),
                 ws.culled.Of(SeedWalk::Culled::SkipMarker), ws.culled.Of(SeedWalk::Culled::SkipRoomOff),
                 ws.culled.Of(SeedWalk::Culled::SkipOther), top[0] ? ":" : "", top,
                 ws.culled.Of(SeedWalk::Culled::WalkRoom),
                 capHit ? ", more next time" : "", ms);
    }
    if (roomDue && (createdRoom > 0 || passDone || (roomFirst == 0 && s_roomPass.passes == 0))) {
        char top[200];
        FormatCulledClasses(rs.culled, top, sizeof(top));
        _MESSAGE("FO4RemixPlugin: [SeedRooms] interior %08X: rooms %u-%u of %u walked (%u culled by the game; "
                 "%u rooms met under the cell root), %u shared portal node; %zu shapes, %zu nodes, %zu added "
                 "(%zu from culled rooms); hidden below rooms skipped: %u disabled, %u switch children, %u markers, "
                 "%u other%s%s; %s, %.2f ms",
                 pg.cellFormId, roomsWalked ? roomFirst + 1 : 0, roomFirst + roomsWalked, pg.roomCount, roomsCulled,
                 s_roomsUnderRoot, sharedWalked, leaves.size() - mainShapes, rs.nodes,
                 createdRoom, createdCulled,
                 rs.culled.Of(SeedWalk::Culled::SkipDisabled), rs.culled.Of(SeedWalk::Culled::SkipSwitch),
                 rs.culled.Of(SeedWalk::Culled::SkipMarker), rs.culled.Of(SeedWalk::Culled::SkipOther),
                 top[0] ? ":" : "", top,
                 capHit ? "capped, this slice again next time"
                        : passDone ? "pass done" : "more rooms next time",
                 ms);
    }
}

static std::atomic<uint32_t> g_materialReresolveGen{0};
// In-place material re-resolves that queued their rebuild / were given up
// (Tick, game thread; reported by RequestMaterialReresolve).
static std::atomic<uint32_t> g_materialRefreshLanded{0};
static std::atomic<uint32_t> g_materialRefreshGivenUp{0};
// Rebuilds the resolver rejected under the new settings (released instead).
static std::atomic<uint32_t> g_materialRefreshReleased{0};

void SemanticCapture::Tick(ID3D11Device* device) {
    if (!g_installed.load()) return;

    // RAII so every return path accumulates. tickCount also serves as the
    // game-frame counter for normalizing fires/frame (Tick runs once per
    // hkPresent).
    g_tickCount.fetch_add(1, std::memory_order_relaxed);
    struct TickNsGuard {
        std::chrono::steady_clock::time_point t0;
        ~TickNsGuard() {
            g_tickNs.fetch_add((uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - t0).count(), std::memory_order_relaxed);
        }
    } tickGuard{ std::chrono::steady_clock::now() };
    // [AnimSync]: flag Tick as running (fires landing now are counted) and
    // run the drift probe on every exit path, right before OnFrame.
    g_inTick.store(true, std::memory_order_relaxed);
    struct AnimSyncGuard {
        ~AnimSyncGuard() {
            AnimSyncProbeTick();
            g_inTick.store(false, std::memory_order_relaxed);
        }
    } animSyncGuard;
    // [Diagnostics] PerfLogging: consecutive Tick phases; whatever follows the last mark is the sweep.
    PerfLog::PhaseClock perfClock(PerfLog::Phase::TickSweep);

    // Note: g_sweepCounter (atomic, relaxed) interleaves with g_drawableMutex
    // (mutex). Single-caller invariant holds today (only hkPresent calls Tick).
    // If multiple callers ever appeared, the sweep cadence would jitter by a
    // frame but no data race occurs; the map access is mutex-serialized.

    // Single read of the frame index, shared by the resolve-loop freshness
    // gate and the eviction sweep below. Keeps the two reads consistent.
    const uint64_t currentFrame = Diagnostics::CurrentFrameIndex();

    // [Experimental] ElideRetainedStatics: the frame-wide conditions.
    RefreshElideGate();

    // [Diagnostics] AlphaCensus: readback issue/poll + log cadence (a flag
    // check when off). Same thread as the resolver's own readbacks.
    AlphaCensus::Tick(device, currentFrame);

    // Engine-owned lifetime (redesign phase 1): release everything whose
    // geometry the engine destroyed since the last tick, before anything
    // below can touch those pointers. Runs during load screens too -- that
    // is when most geometry dies.
    g_tickThreadId.store(GetCurrentThreadId(), std::memory_order_relaxed);
    DrainDeadGeometry();
    DrainFaceGenFinished();
    Resolvers::Water::Tick();  // [Water] SyncAnimation push (cheap no-op when unchanged)
    Resolvers::Water::UnderwaterTick();  // [Water] UnderwaterMedium (queues only on change)

    // VRAM gate: skip resolves if we're close to the device budget. dxvk-remix
    // is observed to throw C++ exceptions out of CreateX calls under VRAM
    // pressure, and those throws corrupt its internal Vulkan command queue.
    // Threshold: [Performance] ResolveVramGatePct of the driver budget (0 = off).
    //
    // Eviction below this gate STILL runs -- eviction frees handles, which
    // is exactly what we want when VRAM is tight.
    //
    // 2026-09-26 (run 35, "original renderer takes over" + "map unloads"):
    // the gate used to compare DXVK's ALLOCATED bytes with the budget.
    // Allocated counts whole allocator chunks and a chunk is only returned
    // once completely empty, so it never goes down in practice (run 35:
    // allocated stuck at 11676 MiB with only ~8 GiB used, 3.6 GiB free
    // inside chunks, 0 empty chunks). Once it crossed 90% of a budget that
    // had shrunk from 15.2 to 12.7 GiB, every resolve stopped for the rest
    // of the process: new cells never appeared, and after a save load
    // NOTHING resolved -- 0 drawables, so the Remix output was hidden and
    // the game's own raster frame showed. Silent, too: nothing was logged.
    // The gate now measures what new allocations cannot reuse: the driver's
    // process usage minus DXVK's free space inside its chunks (falls back
    // to used bytes without the driver figure), and logs every flip.
    //
    // 2026-12-11 (alpha-1.3 VRAM leak, matches dxvk-remix f317ef23b5d):
    // free space inside chunks is mostly holes too small to reuse, so
    // crediting all of it overstates the room left. When the runtime's
    // budget publishes usage minus its USABLE free space
    // (remixapi_GetMemoryPressure usageBytes, gaps of 1 MiB or more), the
    // larger of that and our own figure is used. Driver usage alone does
    // not close the gate: it can stay at the budget for a long time while
    // the free space is still usable, and nothing new would appear.
    //
    // 2026-12-25 (a list of 1900 mods, 4K textures, 16 GB card): the runtime
    // makes room by itself from 90, 94 and 97% on, but only in frames it
    // draws. The gate closed at 90% behind a loading screen, so nothing was
    // resolved, nothing was drawn, no room was made: the game's own picture
    // for good. It closes at 100% now, and until the picture has been up for
    // 30 seconds a further 15% later.
    bool vramOk = true;
    if (g_config.resolveVramGatePct > 0) {
        RemixRenderer::VramStats vs{};
        if (RemixRenderer::GetVramStats(&vs) && vs.driverBudgetBytes > 0) {
            const uint64_t slack = vs.totalAllocatedBytes > vs.totalUsedBytes
                ? vs.totalAllocatedBytes - vs.totalUsedBytes : 0;
            uint64_t pressure = vs.totalUsedBytes;
            if (vs.driverAllocatedBytes > 0) {
                pressure = vs.driverAllocatedBytes > slack ? vs.driverAllocatedBytes - slack : 0;
            }
            remixapi_MemoryPressureInfo memInfo {};
            if (RemixAPI::GetMemoryPressure(&memInfo) && memInfo.budgetBytes > 0) {
                pressure = (std::max)(pressure, memInfo.usageBytes);
            }
            static ULONGLONG s_withoutPictureAt = GetTickCount64();
            const ULONGLONG nowMs = GetTickCount64();
            if (!RasterSuppress::SceneSuppressionActive()) s_withoutPictureAt = nowMs;
            uint32_t gatePct = (std::min)(g_config.resolveVramGatePct, 200u);
            if (nowMs - s_withoutPictureAt < 30000) gatePct += 15;
            const uint64_t threshold = (vs.driverBudgetBytes / 100) * gatePct;
            vramOk = pressure <= threshold;
            static bool s_prevVramOk = true;
            static uint64_t s_gatedSinceFrame = 0;
            if (vramOk != s_prevVramOk) {
                if (!vramOk) s_gatedSinceFrame = currentFrame;
                _MESSAGE("FO4RemixPlugin: [SemCapture] VRAM resolve gate %s: pressure=%llu MiB "
                         "(driver %llu - chunk slack %llu, runtime %llu) threshold=%llu MiB (%u%% of budget %llu MiB) "
                         "dxvk allocated=%llu used=%llu MiB%s",
                         vramOk ? "OFF (resolves resume)" : "ON (resolves paused)",
                         (unsigned long long)(pressure >> 20),
                         (unsigned long long)(vs.driverAllocatedBytes >> 20),
                         (unsigned long long)(slack >> 20),
                         (unsigned long long)(memInfo.usageBytes >> 20),
                         (unsigned long long)(threshold >> 20), gatePct,
                         (unsigned long long)(vs.driverBudgetBytes >> 20),
                         (unsigned long long)(vs.totalAllocatedBytes >> 20),
                         (unsigned long long)(vs.totalUsedBytes >> 20),
                         vramOk ? "" : " -- new geometry will not appear until it clears");
                s_prevVramOk = vramOk;
            } else if (!vramOk && currentFrame - s_gatedSinceFrame >= 1800 &&
                       (currentFrame - s_gatedSinceFrame) % 1800 == 0) {
                _MESSAGE("FO4RemixPlugin: [SemCapture] VRAM resolve gate still ON after %llu frames: "
                         "pressure=%llu MiB threshold=%llu MiB",
                         (unsigned long long)(currentFrame - s_gatedSinceFrame),
                         (unsigned long long)(pressure >> 20),
                         (unsigned long long)(threshold >> 20));
            }
        }
    }

    // Load-screen gate: never resolve against a world the engine is still
    // building/freeing on its loader thread (see SetLoadingScreenActive).
    // Fires accumulate in g_drawableMap during the load; the first post-load
    // tick resolves them against stable engine state. Failsafe: if
    // PostLoadGame never arrives (load aborted to menu), clear after ~60s so
    // the resolve loop can't stay off for the rest of the session.
    bool loadingGate = g_loadingScreenActive.load(std::memory_order_relaxed);
    if (loadingGate) {
        const uint64_t since = g_loadingScreenSinceFrame.load(std::memory_order_relaxed);
        if (currentFrame > since + kLoadingGateFailsafeFrames) {
            _MESSAGE("FO4RemixPlugin: [SemCapture] loading gate stuck for %llu frames "
                     "(no PostLoadGame?) -- failsafe clear",
                     (unsigned long long)(currentFrame - since));
            g_loadingScreenActive.store(false, std::memory_order_relaxed);
            loadingGate = false;
        }
    }

    // Crash-blacklist pardon (2026-07-21): the gate's falling edge is the
    // one moment a blacklisted key can legitimately become resolvable again
    // -- the engine rebuilds the world behind load screens and reuses the
    // exact pointer values the PassKeys are derived from. Pardoning here
    // keeps the blacklist from ever permanently killing a drawable across
    // loads (the failure mode that ruled out a permanent blacklist; see the
    // notes above attemptResolve).
    {
        static bool s_prevLoadingGate = false;
        if (s_prevLoadingGate && !loadingGate) {
            uint32_t pardoned = 0;
            std::lock_guard<PerfLog::TimedMutex> lock(g_drawableMutex);
            for (auto& [key, st] : g_drawableMap) {
                if (st.crashBlacklisted) ++pardoned;
                st.crashBlacklisted  = false;
                st.resolveCrashCount = 0;
            }
            if (pardoned) {
                _MESSAGE("FO4RemixPlugin: [Resolver] load-screen exit -- "
                         "pardoned %u crash-blacklisted keys", pardoned);
            }
        }
        s_prevLoadingGate = loadingGate;
    }
    perfClock.Mark(PerfLog::Phase::TickDrain);

    // ---- Skinned bone updates (2026-07-08) ----
    // Once per Tick (== once per game frame), read every registered skinned
    // drawable's live bone world transforms, compose bind->world matrices,
    // and queue them to the renderer for the per-instance bones ext. Gated
    // off during load screens: the loader thread is tearing down the very
    // skeletons the registry points into (the reads are SEH-guarded, but a
    // half-freed skeleton can read as plausible garbage).
    bool rigidPosesSynced = false;
    if (!loadingGate && g_config.skinningEnabled) {
        // Perf (2026-07-20): elide bone reads/composes for drawables the
        // renderer will skip anyway. Same culled+stale predicates OnFrame
        // uses for its skinnedHidden skip (kSkinnedStaleAgeFrames=4 there);
        // in a loaded urban cell this removes the vast majority of the
        // per-Tick skeleton work (e.g. 350 of 367 actors engine-hidden).
        // Engine residency first (phase 7): SnapshotSkinnedStale reads it.
        {
            std::lock_guard<PerfLog::TimedMutex> lock(g_drawableMutex);
            RefreshSkinnedResidencyLocked(currentFrame);
        }
        static std::unordered_set<uint64_t> s_skinnedHidden;
        static std::unordered_set<uint64_t> s_skinnedHeld;
        s_skinnedHidden.clear();
        s_skinnedHeld.clear();
        SnapshotSkinnedCulled(s_skinnedHidden);
        SnapshotSkinnedStale(currentFrame, 4, s_skinnedHidden, &s_skinnedHeld);
        // Actors kept only by engine residency (culled/occluded, not drawn)
        // update their bones every ResidencyHeldUpdateInterval ticks: they
        // only show in shadows/reflections. Applied inside UpdateAndQueue,
        // phased by OWNER (it used to be per part, key >> 7, so one actor's
        // parts updated on different ticks from each other and from its
        // attachments).
        const uint32_t heldInterval = g_config.skinnedResidencyHeldUpdateInterval;
        perfClock.Mark(PerfLog::Phase::TickSkinResidency);
        static std::unordered_map<uintptr_t, uint8_t> s_ownerStatus;
        s_ownerStatus.clear();
        SkinnedMeshes::UpdateAndQueue(&s_skinnedHidden, &s_skinnedHeld, heldInterval,
                                      &s_ownerStatus);
        // [Skinning] SyncRigidAttachments ("fix E"): rigid parts on those
        // skeletons (and rigid 1P parts) are re-read right here, in the same
        // pass and from the same game state as the bones just queued; an
        // owner whose bones were not sent this tick keeps its attachments
        // where they were too.
        if (g_config.skinnedBoneSource == 1) {
            // Render-time sampling: rigid parts (actor attachments and 1P)
            // keep the pose their own render pass captured -- the same
            // engine moment as the bone snapshots. No Present-time re-read.
            rigidPosesSynced = true;
        } else if (g_config.skinnedSyncRigidAttachments) {
            RefreshRigidAttachmentPoses(g_config.viewModelEnabled, s_ownerStatus);
            rigidPosesSynced = true;
        }
        // [Camera] LatchWithBones: the camera Remix renders this frame is
        // sampled here, next to the bones and attachments, not when OnFrame
        // starts after the resolve loop (Camera::Get serves this sample for
        // the rest of the frame).
        Camera::Latch();
        perfClock.Mark(PerfLog::Phase::TickSkinning);
    }

    // LOD-chunk residency from the engine's LOD state (phase 7), and under
    // [Culling] LodEngineResidency the full-detail cell residency and the
    // periodic LOD tree walk that finds attached LOD not drawn yet.
    if (!loadingGate) {
        {
            std::lock_guard<PerfLog::TimedMutex> lock(g_drawableMutex);
            CheckWorldspaceLocked(currentFrame);
            {
                PerfLog::Scope perfScope(PerfLog::Phase::TickLodResidency);
                RefreshLodChunkResidencyLocked(currentFrame);
            }
            {
                PerfLog::Scope perfScope(PerfLog::Phase::TickLodCells);
                RefreshCellResidencyLocked(currentFrame);
            }
        }
        PerfLog::Scope perfSeedScope(PerfLog::Phase::TickLodSeed);
        if (g_config.cullingLodEngineResidency && (currentFrame % kLodSeedPeriod) == 0) {
            SeedLodTree(currentFrame);
        }
        SeedNearby(currentFrame);
        if (g_config.cullingLodEngineResidency && (currentFrame % 300) == 150) {
            LogLodPassHistogram(currentFrame);
        }
        if (g_config.nearbyDumpRadius > 0.0f && g_config.nearbyDumpIntervalFrames > 0 &&
            (currentFrame % g_config.nearbyDumpIntervalFrames) ==
                (75 % g_config.nearbyDumpIntervalFrames)) {
            DumpNearby(currentFrame);
        }
    }
    perfClock.Mark(PerfLog::Phase::TickLodChunks);

    // [ViewModel] anchor refresh (every tick; OnFrame consumes the snapshot)
    // + pipeline probe (rate-limited + capped inside; ~2s cadence).
    if (!loadingGate) {
        if (g_config.viewModelEnabled) {
            UpdateViewModelAnchor();
            // Already re-read with the bones above when rigid sync ran.
            // BoneSource=1: 1P rigid parts keep their render-time pose.
            if (!rigidPosesSynced && g_config.skinnedBoneSource != 1) {
                RefreshViewModelRigidPoses();
            }
        }
        ViewModelDiagTick(currentFrame);
    }
    perfClock.Mark(PerfLog::Phase::TickViewModel);

    // ---- Resolve loop: every call, attempt one resolve per unsubmitted drawable ----
    // Skyrim's pattern: cheap when state.submittedToRemix is true (early exit).
    if (loadingGate) {
        // Skip resolve loop; eviction sweep below still runs.
        g_lodPendingXY.clear();  // nothing resolves: no replacement to wait for
    } else if (!vramOk) {
        Resolvers::Trace::SetStep(Resolvers::Trace::kSubmit_GateVram);
        // Skip resolve loop; eviction sweep below still runs.
        g_lodPendingXY.clear();
    } else {
        // ---- Budgeted resolve loop (2026-07-09 hitching fix) ----
        // Two problems with the old single-pass loop, both proven by the
        // 2026-07-09 session log:
        //   (1) Unbounded burst: a cell attach makes hundreds of drawables
        //       resolvable in the same tick, and each resolve pays mesh
        //       parse + CPU BC-decompress of every texture mip + Remix
        //       handle creation -- ALL on the game render thread inside
        //       hkPresent. Measured 12.6ms AVERAGE tick over a 610-frame
        //       streaming window (idle: 9us); the "hitching when camera
        //       moves / new geometry loads" report.
        //   (2) Whole-burst mutex hold: g_drawableMutex was held across the
        //       entire loop, so the engine's GetRenderPasses fires AND the
        //       Remix thread's snapshot calls stalled behind the burst
        //       (OnFrame snap phase: 1us idle -> 23ms avg in that window).
        // Fix: phase A collects due keys under a brief lock (pure map scan,
        // no engine/D3D work); phase B re-locks PER KEY and stops once
        // ResolveBudgetMs is spent, resuming next tick. New geometry
        // resolves before upgrade polls (holes beat sharpening). Entries
        // stay due until processed, so the backlog self-drains: submitted
        // entries leave the due set, failures schedule their own backoff.
        //
        // (The 2026-07-01 COUNT cap of 4 starved streaming because it also
        // counted near-free Pending polls; a TIME budget lets dozens of
        // cheap polls through and only defers the expensive decodes.)
        double budgetMs = (double)g_config.resolveBudgetMs;
        const auto tResolve0 = std::chrono::steady_clock::now();
        auto resolveElapsedMs = [&tResolve0]() {
            return std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - tResolve0).count();
        };

        // ---- Runtime-congestion pacing (2026-07-17 hang dump) ----
        // The runtime's ingest is NOT free-flowing: every CreateTexture /
        // CreateMesh becomes CS-chunk payload, and when a burst outruns the
        // CS thread's drain rate the queue's backpressure blocks the Remix
        // present thread inside FlushCsChunk WHILE IT HOLDS the device
        // spinlock -- and this thread then spins unboundedly trying to enter
        // its next create call (dump-proven 3-thread convoy: CS thread
        // waiting on GPU-side command-list recycling, present thread parked
        // in FlushCsChunk holding devLock, game thread in
        // RecursiveSpinlock::lock under SubmitDrawable). Two layers:
        //   (1) byte cap per tick (MaxUploadMiBPerTick) keeps the CS queue
        //       shallow so the backpressure stall never forms;
        //   (2) if a single attempt still stalls (devLock convoy already in
        //       progress), stop feeding the runtime for a cooldown window
        //       so the pipeline can drain.
        // The supply-pass zero-copy (5b5b956) removed ~20ms of memcpy per
        // supplying attempt that had been rate-limiting exactly this path.
        static uint64_t s_congestedUntilFrame = 0;

        // Reconcile Remix-thread submit failures (2026-09-22). Handle
        // creation moved off this thread, so a failed create no longer
        // surfaces as a return value here -- it arrives as a hash. Clear the
        // owning entry's submittedToRemix so the resolver re-drives it, which
        // is exactly what the old synchronous kFailed return caused the
        // resolver call site to do.
        {
            static std::vector<uint64_t> s_failedSubmits;
            RemixRenderer::TakeFailedSubmits(s_failedSubmits);
            ProjectedDecals::NoteFailedSubmits(s_failedSubmits);
            if (!s_failedSubmits.empty()) {
                std::lock_guard<PerfLog::TimedMutex> lock(g_drawableMutex);
                for (uint64_t failedHash : s_failedSubmits) {
                    for (auto& [key, st] : g_drawableMap) {
                        if (!st.submittedToRemix) continue;
                        const bool owns =
                            st.meshHash == failedHash ||
                            std::find(st.extraMeshHashes.begin(),
                                      st.extraMeshHashes.end(),
                                      failedHash) != st.extraMeshHashes.end();
                        if (owns) {
                            st.submittedToRemix = false;
                            ElideRevokeLocked(st);
                            ScanMarkHotLocked(key);
                            break;
                        }
                    }
                }
                static std::atomic<int> sFailLogs{0};
                const int n = sFailLogs.fetch_add(1, std::memory_order_relaxed);
                if (n < 12) {
                    _MESSAGE("FO4RemixPlugin: [SubmitQueue] %zu deferred submit(s) "
                             "failed on the Remix thread; re-driving their resolvers",
                             s_failedSubmits.size());
                }
            }
            // A material re-resolve's forced replacement failed with the
            // live drawable kept (old material). Tick marked the generation
            // current when the submit was queued: re-arm the rebuild instead
            // (a few times per generation), the owner stays submitted.
            static std::vector<uint64_t> s_failedReplaces;
            RemixRenderer::TakeFailedReplaces(s_failedReplaces);
            ProjectedDecals::NoteFailedSubmits(s_failedReplaces);
            if (!s_failedReplaces.empty()) {
                constexpr uint8_t kMaxMaterialRefreshFailures = 3;
                const uint32_t gen = g_materialReresolveGen.load(std::memory_order_relaxed);
                const uint64_t nowMs = GetTickCount64();
                std::lock_guard<PerfLog::TimedMutex> lock(g_drawableMutex);
                for (uint64_t failedHash : s_failedReplaces) {
                    for (auto& [key, st] : g_drawableMap) {
                        if (!st.submittedToRemix) continue;
                        const bool owns =
                            st.meshHash == failedHash ||
                            std::find(st.extraMeshHashes.begin(),
                                      st.extraMeshHashes.end(),
                                      failedHash) != st.extraMeshHashes.end();
                        if (!owns) continue;
                        if (st.materialRefreshActive) break;  // already re-armed
                        if (st.materialRefreshGen != gen) st.materialRefreshFailures = 0;
                        const bool retry = st.materialRefreshFailures < kMaxMaterialRefreshFailures;
                        if (retry) {
                            ++st.materialRefreshFailures;
                            st.materialRefreshActive = true;
                            st.materialRefreshGen = gen;
                            st.materialRefreshStartMs = nowMs;
                            st.materialRefreshStep = 0;
                            ScanMarkHotLocked(key);
                        }
                        static std::atomic<int> sReplaceFailLogs{0};
                        if (sReplaceFailLogs.fetch_add(1, std::memory_order_relaxed) < 24) {
                            _MESSAGE("FO4RemixPlugin: [Reresolve] key=0x%llX hash=0x%llX "
                                     "rebuild failed on the Remix thread (%u of %u); %s",
                                     (unsigned long long)key, (unsigned long long)failedHash,
                                     (unsigned)st.materialRefreshFailures,
                                     (unsigned)kMaxMaterialRefreshFailures,
                                     retry ? "retrying" : "keeping its current material");
                        }
                        break;
                    }
                }
            }
        }

        const size_t uploadCapBytes = (size_t)g_config.maxUploadMiBPerTick * 1024u * 1024u;
        RemixRenderer::ResetUploadBytesTick();
        auto uploadCapHit = [&]() {
            return uploadCapBytes != 0 &&
                   RemixRenderer::UploadBytesTick() >= uploadCapBytes;
        };
        constexpr double  kCongestedAttemptMs   = 150.0;
        constexpr uint64_t kCongestionCooldownFrames = 60;

        // Phase A: collect due keys. Cheap predicates only -- the lock is
        // held for a linear map scan (sub-ms), not the resolve work.
        // static + clear(): Tick is single-threaded on the game thread, so
        // reusing capacity avoids two heap allocations per Tick during
        // streaming.
        static std::vector<PassKey> dueNew;    // unsubmitted, inside window, retry-due
        static std::vector<PassKey> duePolls;  // submitted, upgrade-poll slot hit
        // (rank, key) staging for the nearest-in-view-first sort below.
        static std::vector<std::pair<float, PassKey>> dueRanked;
        // Material re-resolve (submitted entries, see Phase B):
        //  - refreshes in flight, polled every tick outside the start cap;
        //  - (rank, key) of entries due to start one; the nearest
        //    kMaxMaterialReresolvesPerTick are admitted;
        //  - other poll reasons, admitted after both in scan order.
        static std::vector<PassKey> dueRefreshInFlight;
        static std::vector<std::pair<float, PassKey>> dueRefreshRanked;
        static std::vector<PassKey> dueOtherPolls;
        dueNew.clear();
        duePolls.clear();
        dueRanked.clear();
        dueRefreshInFlight.clear();
        dueRefreshRanked.clear();
        dueOtherPolls.clear();
        // Camera snapshot for the priority ranking (engine reads on the same
        // thread hkPresent already calls Camera::Get from).
        const CameraState resolveCam = Camera::Get();
        uint32_t facesSent = 0;  // [Skinning] FacesPerTick
        double   faceNeutralWaitUs = 0.0;
        // New in-place material re-resolves started per tick (in-flight
        // ones are polled outside the cap).
        constexpr int kMaxMaterialReresolvesPerTick = 8;
        // Time one in-place material re-resolve may wait on async work
        // (texture decodes, mesh parses, merge captures) before the drawn
        // material is kept: past DrawCapture's 4 s capture deadline, so a
        // cluster capture gets its full window.
        constexpr uint64_t kMaterialRefreshTimeoutMs = 6000;
        const uint64_t tickNowMs = GetTickCount64();
        const uint32_t materialGen =
            g_materialReresolveGen.load(std::memory_order_relaxed);
        // Submitted entries still due for (or rebuilding under) the current
        // re-resolve generation, counted by the scan: zero ends the
        // generation (its completion log, after Phase B).
        uint64_t refreshOutstanding = 0;
        // Effects whose emission follows the daylight are re-resolved, under
        // the same per-tick cap, when the daylight band they were built under
        // changes (DrawableState::fxDaylightBand).
        const int daylightBand = WeatherBridge::DaylightBand();
        auto daylightStale = [daylightBand](const SemanticCapture::DrawableState& st) {
            return st.fxDaylightBand >= 0 && st.fxDaylightBand != daylightBand;
        };
        // Due for an in-place material re-resolve, or one is in flight.
        auto refreshDue = [&](const SemanticCapture::DrawableState& st) {
            return st.materialRefreshActive || st.materialReresolveGen != materialGen ||
                   daylightStale(st) || st.emissiveDue || st.standInDue || st.skinGeometryDue;
        };
        const bool collectPending = g_config.cullingLodEngineResidency &&
                                    g_config.cullingLodReplacementHoldFrames > 0;
        {
            std::lock_guard<PerfLog::TimedMutex> lock(g_drawableMutex);
            g_lodPendingXY.clear();
            UpdateEmissiveWatchLocked(tickNowMs);
            // Rank for the nearest-in-view-first sorts below: behind-the-
            // camera geometry pays a large offset so the visible field
            // always comes first; distance orders within each class;
            // unknown transforms sort to the very back.
            auto rankOf = [&resolveCam](const SemanticCapture::DrawableState& state) {
                float rank = 1.0e18f;
                if (resolveCam.valid && state.liveTransformValid) {
                    const float dx =
                        state.liveWorldTransform[0][3] - resolveCam.position[0];
                    const float dy =
                        state.liveWorldTransform[1][3] - resolveCam.position[1];
                    const float dz =
                        state.liveWorldTransform[2][3] - resolveCam.position[2];
                    const float facing = dx * resolveCam.forward[0] +
                                         dy * resolveCam.forward[1] +
                                         dz * resolveCam.forward[2];
                    rank = dx * dx + dy * dy + dz * dz +
                           (facing < 0.0f ? 1.0e12f : 0.0f);
                }
                return rank;
            };
            const bool cellOn = CellResidencyOn();
            uint32_t cellBudget = 256;     // anchor classifications per tick
            // One entry of the old full-map scan (continue -> return).
            auto scanOne = [&](const PassKey key, SemanticCapture::DrawableState& state) {
                if (state.submittedToRemix) {
                    // [Culling] FullDetailFollowsCell: anchor full-detail
                    // statics to their cell's 3D root once (see
                    // ClassifyCellAnchorLocked). Skinned, first-person, actor
                    // attachments, LOD and water keep their own rules.
                    // Removed objects: a static whose reference left the
                    // scene while its geometry lives on (workshop scrap).
                    // Every entry comes round on the scan wheel (64 ticks).
                    if (g_config.engineLifetime && state.geometry &&
                        !state.isLODChunk && !state.lodSeeded && !state.isSkinnedActor &&
                        !state.isViewModel && !state.actorAttached &&
                        state.resolverKind != SemanticCapture::ResolverKind::Water &&
                        state.resolverKind != SemanticCapture::ResolverKind::Particles &&
                        !IsGeometryDeadPendingLocked(state.geometry)) {
                        RefreshSceneAttachLocked(key, state, currentFrame);
                    }
                    if (cellOn && state.cellAnchor == 0 && state.geometry &&
                        !state.isLODChunk && !state.lodSeeded && !state.isSkinnedActor &&
                        !state.isViewModel && !state.actorAttached &&
                        state.resolverKind != SemanticCapture::ResolverKind::Water) {
                        if (state.cellAnchorTries < 8 && cellBudget > 0) {
                            --cellBudget;
                            const int r = ClassifyCellAnchorLocked(state, key);
                            if (r < 0) state.cellAnchorTries = 255;
                            else if (r == 0) ++state.cellAnchorTries;
                        }
                    }
                    // Faces: has the game moved their vertices? Each has its turn once in
                    // FaceEveryTicks ticks, spread by its key; one that waits for
                    // its finished expression is looked at on every tick.
                    const uint32_t faceEvery = (std::max)(1u, g_config.faceEveryTicks);
                    const bool faceTurn = state.faceNeutralReads != 0 || (currentFrame + (uint32_t)key) % faceEvery == 0;
                    if (state.watchVertices && faceTurn && g_config.liveFaces &&
                        facesSent < g_config.facesPerTick && state.geometry &&
                        !IsGeometryDeadPendingLocked(state.geometry)) {
                        static std::vector<uint8_t> s_faceRaw;  // the copy, its memory kept
                        // Each animation update first writes the neutral face
                        // into the live buffer, unlocks it, and then writes the
                        // finished expression. A read in between made faces
                        // snap back to neutral for a frame or more. Such a read
                        // waits a moment for the second write; if it does not
                        // come, the last pose stays and the next ticks look
                        // again. A neutral face that lasts is shown.
                        constexpr uint8_t kNeutralReadsToShow = 8;
                        constexpr double  kNeutralWaitUs = 200.0;  // per tick, all faces
                        static uint64_t s_neutralWaited = 0, s_neutralHeld = 0,
                                        s_neutralShown = 0, s_writeLocked = 0, s_poses = 0;
                        auto readFace = [&](uint32_t& verts, uint64_t& fp) {
                            if (BsExtraction::DynamicVerticesLocked(state.geometry)) return false;
                            if (!BsExtraction::CopyLivePositions(state.geometry, s_faceRaw, verts)) return false;
                            // Locked now: the copy may be half written.
                            if (BsExtraction::DynamicVerticesLocked(state.geometry)) return false;
                            fp = BsExtraction::LivePositionsNumber(s_faceRaw);
                            return true;
                        };
                        uint32_t liveVerts = 0;
                        uint64_t fp = 0;
                        if (!readFace(liveVerts, fp)) {
                            ++s_writeLocked;
                        } else if (state.sentVertices == 0) {
                            state.sentVertices = fp;
                        } else if (fp == state.sentVertices) {
                            state.faceNeutralReads = 0;
                        } else {
                            bool rawWhole = true;  // s_faceRaw is a complete copy of fp
                            bool neutral = BsExtraction::IsNeutralFacePose(
                                state.geometry, s_faceRaw, liveVerts);
                            if (neutral && faceNeutralWaitUs < kNeutralWaitUs) {
                                LARGE_INTEGER freq, t0, t1;
                                QueryPerformanceFrequency(&freq);
                                QueryPerformanceCounter(&t0);
                                double us = 0.0;
                                do {
                                    for (int spin = 0; spin < 64; ++spin) YieldProcessor();
                                    uint32_t v = 0;
                                    uint64_t f = 0;
                                    rawWhole = readFace(v, f);
                                    if (rawWhole && f != fp) {
                                        liveVerts = v;
                                        fp = f;
                                        neutral = BsExtraction::IsNeutralFacePose(
                                            state.geometry, s_faceRaw, liveVerts);
                                        if (!neutral) ++s_neutralWaited;
                                    }
                                    QueryPerformanceCounter(&t1);
                                    us = (double)(t1.QuadPart - t0.QuadPart) * 1.0e6 /
                                         (double)freq.QuadPart;
                                } while (neutral && faceNeutralWaitUs + us < kNeutralWaitUs);
                                faceNeutralWaitUs += us;
                            }
                            bool show = fp != state.sentVertices;
                            if (!neutral) {
                                state.faceNeutralReads = 0;
                            } else if (show && state.faceNeutralReads + 1 < kNeutralReadsToShow) {
                                ++state.faceNeutralReads;
                                ++s_neutralHeld;
                                show = false;
                            } else {
                                state.faceNeutralReads = 0;
                                if (show) ++s_neutralShown;
                            }
                            std::vector<float> xyz;
                            if (show && rawWhole && BsExtraction::UnpackLivePositions(s_faceRaw, liveVerts, xyz)) {
                                RemixRenderer::QueueShapePositions(state.meshHash, std::move(xyz));
                                state.sentVertices = fp;
                                ++facesSent;
                                ++s_poses;
                            }
                        }
                        static uint64_t s_faceLogMs = 0, s_faceLogPoses = 0;
                        const uint64_t nowMs = GetTickCount64();
                        if (s_poses != s_faceLogPoses && nowMs >= s_faceLogMs + 60000) {
                            s_faceLogMs = nowMs;
                            s_faceLogPoses = s_poses;
                            _MESSAGE("FO4RemixPlugin: [Faces] poses shown=%llu; neutral reads: "
                                     "finished while waiting=%llu held back=%llu shown=%llu; "
                                     "skipped while written=%llu",
                                     (unsigned long long)s_poses, (unsigned long long)s_neutralWaited,
                                     (unsigned long long)s_neutralHeld, (unsigned long long)s_neutralShown,
                                     (unsigned long long)s_writeLocked);
                        }
                    }

                    const bool otherPollDue =
                        // Object LOD whose per-cell segment state changed
                        // ([Culling] LodEngineResidency): shadow re-resolve.
                        (state.segRefreshPending && g_config.cullingLodEngineResidency) ||
                        // Head whose generated face textures the engine
                        // finished after it submitted ([FaceGenRT]).
                        state.faceGenRefreshPending ||
                        // Actor part with dismemberment segments: re-read
                        // its shown set every 16 ticks (staggered).
                        (state.actorSegmented && g_config.skinnedDismemberSegments &&
                         ((currentFrame ^ key) & 15) == 0) ||
                        // Engine grass: placement streams changed (cells
                        // added/dropped grass) or the player left the area
                        // the trimmed placement list was built for.
                        (state.isGrass && g_config.grassInstances &&
                         (state.grassRebuildPending || ((currentFrame ^ key) & 31) == 0)) ||
                        // [Terrain] re-bake check (layers streamed in).
                        (state.terrainBaked && g_config.terrainBlendLayers &&
                         ((currentFrame ^ key) & 127) == 0) ||
                        (state.mergeCaptureUpgradePending &&
                         ((currentFrame ^ key) & 63) == 0) ||
                        ((g_config.textureUpgradeOnApproach ||
                          BsExtraction::InPlaceTextureUpgradeActive()) &&
                         state.submittedDiffuseWidth != 0 &&
                         ((currentFrame ^ key) & 127) == 0) ||
                        // Live-RT texture refresh (Pip-Boy screen): due on
                        // its period tick, and on EVERY tick while a shadow
                        // refresh is in flight (the async readback/decode
                        // needs the polls; each is a cheap pending probe).
                        (g_config.viewModelScreenRefreshFrames != 0 &&
                         state.hasLiveTexture &&
                         (state.liveTexRefreshInFlight ||
                          (currentFrame %
                           g_config.viewModelScreenRefreshFrames) == 0)) ||
                        // Pip-Boy screen feed: a newer feed texture was
                        // published than the one the submitted material names.
                        (state.isPipboyScreen && g_pipboyFeedTex &&
                         state.pipboyFeedSeqSubmitted != g_pipboyFeedSeq);
                    // Host-settings material re-resolve request. Phase B
                    // starts at most kMaxMaterialReresolvesPerTick per tick,
                    // so admit only that many entries due to start one: a
                    // settings change used to put every submitted drawable
                    // in duePolls (3814 in one logged tick) for the loop to
                    // skip all but 8, every tick until the backlog drained.
                    // The rest stay due for later ticks. Starts are admitted
                    // nearest-in-view first (after the scan): in scan order
                    // the objects in front of the player were as likely to
                    // be rebuilt last as first. Refreshes in flight are
                    // admitted every tick and do not take a start slot, so
                    // a few stuck on a capture cannot stall the queue.
                    bool reresolveDue = refreshDue(state);
                    if (reresolveDue && g_config.viewModelScreenRefreshFrames != 0 &&
                        state.hasLiveTexture) {
                        // Phase B always takes the live-texture branch for
                        // these, never this one; their next live refresh
                        // rebuilds them with the current settings. Kept due,
                        // they (the nearest objects there are) would hold a
                        // re-resolve slot every tick.
                        state.materialReresolveGen = materialGen;
                        state.materialRefreshActive = false;
                        EmissiveGiveUpLocked(key, state);
                        state.standInDue = false;
                        state.skinGeometryDue = false;
                        reresolveDue = false;
                    }
                    if (reresolveDue) ++refreshOutstanding;
                    if (reresolveDue && state.materialRefreshActive) {
                        dueRefreshInFlight.push_back(key);
                    } else if (otherPollDue) {
                        dueOtherPolls.push_back(key);
                    } else if (reresolveDue && currentFrame >= state.nextRetryFrame) {
                        // (A resolver crash backoff holds the start.)
                        dueRefreshRanked.push_back({ rankOf(state), key });
                    }
                    return;
                }
                // Not submitted: its next resolve reads the current config,
                // so it is already current with any re-resolve request.
                state.materialReresolveGen = materialGen;
                state.materialRefreshActive = false;
                state.emissiveDue = false;
                state.standInDue = false;
                state.skinGeometryDue = false;
                // Freshness gate (widened 2026-07-02, was age > 1). The
                // engine fires GetRenderPasses roughly once per cell ATTACH
                // -- passes are cached afterwards. Loading a save into a
                // different area fires the destination cell's geometry
                // DURING the load screen, when extraction fails (texture
                // rendererData/resources not backed yet); with a 2-frame
                // window those drawables aged out before becoming
                // resolvable and, since the engine never re-fires cached
                // passes, the player's own cell stayed permanently empty
                // while later-attaching neighbor cells appeared. The async
                // texture readback (Pending on first attempt) needs the
                // wider window for the same reason.
                //
                // Pointer-safety: the old tight gate was a pre-filter
                // against dereferencing freed BSGeometry (parse_start AVs).
                // Entries whose cell detaches inside the window are caught
                // by the CallResolverGuarded SEH backstop below -- bounded
                // risk, and the window is ini-tunable ([SemanticCapture]
                // ResolveRetryWindowFrames).
                //
                // VRAM-pressure parked (2026-07-20): resources deliberately
                // released while the entry sits far behind the camera; the
                // sweep un-parks it on re-entering the view (or when
                // pressure clears), which re-admits it here.
                if (state.pressureParked) return;
                // Crash-blacklisted: proven to fault through the SEH guard
                // repeatedly; skipped until the load-screen pardon below.
                if (state.crashBlacklisted) return;
                const uint64_t seen = (std::max)(SeenFrame(state), state.resolveWindowFrame);
                const uint64_t age = (currentFrame > seen) ? (currentFrame - seen) : 0;
                // Make-before-break input ([Culling] LodReplacementHoldFrames):
                // drawn by the engine right now, still inside the fast retry
                // stage, not in Remix yet.
                const uint64_t drawnSeen = SeenFrame(state);
                if (collectPending && drawnSeen != 0 && currentFrame <= drawnSeen + 4 &&
                    state.liveTransformValid &&
                    state.resolveAttempts <= 8) {
                    g_lodPendingXY.emplace_back(state.liveWorldTransform[1][3],
                                                state.liveWorldTransform[0][3]);
                }
                if (age > g_config.resolveRetryWindowFrames) return;
                // Backoff gate: a prior failure scheduled this entry's next
                // attempt; skip until due. See DrawableState::resolveAttempts.
                if (currentFrame < state.nextRetryFrame) return;
                dueRanked.push_back({ rankOf(state), key });
            };
            // Counted after scanOne (which may have just classified it), as
            // the old scan did.
            auto isCellUnknown = [&](const SemanticCapture::DrawableState& state) {
                return state.submittedToRemix && cellOn && state.cellAnchor == 0 &&
                       state.geometry && !state.isLODChunk && !state.lodSeeded &&
                       !state.isSkinnedActor && !state.isViewModel && !state.actorAttached &&
                       state.resolverKind != SemanticCapture::ResolverKind::Water;
            };
            // Can this entry have work on a tick other than its poll slots?
            auto needsHot = [&](const SemanticCapture::DrawableState& state) {
                if (!state.submittedToRemix) return true;
                if (isCellUnknown(state) && state.cellAnchorTries < 8) return true;
                return state.watchVertices || state.segRefreshPending ||
                       state.faceGenRefreshPending ||
                       (state.actorSegmented && g_config.skinnedDismemberSegments) ||
                       state.hasLiveTexture || state.isPipboyScreen ||
                       refreshDue(state);
            };
            const bool incremental = g_config.incrementalResolveScan;
            static bool     s_scanPrevIncremental = false;
            static uint32_t s_scanGen = 0;
            static int      s_scanDaylightBand = -1;
            static bool     s_scanCellOn = false;
            if (incremental && (!s_scanPrevIncremental || s_scanGen != materialGen ||
                                s_scanDaylightBand != daylightBand ||
                                s_scanCellOn != cellOn)) {
                g_scanFullPending = true;
            }
            s_scanPrevIncremental = incremental;
            s_scanGen = materialGen;
            s_scanDaylightBand = daylightBand;
            s_scanCellOn = cellOn;
            uint64_t scanVisited = 0;
            if (!incremental || g_scanFullPending) {
                // Full scan (the old path; also rebuilds the hot set).
                std::memset(g_scanUnknownBySlot, 0, sizeof(g_scanUnknownBySlot));
                if (incremental) g_scanHot.clear();
                size_t wheelKeys = 0;
                for (const auto& w : g_scanWheel) wheelKeys += w.size();
                const bool rebuildWheel = incremental && wheelKeys != g_drawableMap.size();
                if (rebuildWheel) for (auto& w : g_scanWheel) w.clear();
                for (auto& [key, state] : g_drawableMap) {
                    scanOne(key, state);
                    if (isCellUnknown(state)) ++g_scanUnknownBySlot[ScanSlot(key)];
                    if (incremental && needsHot(state)) g_scanHot.insert(key);
                    if (rebuildWheel) g_scanWheel[ScanSlot(key)].insert(key);
                }
                scanVisited = g_drawableMap.size();
                g_scanFullPending = false;
            } else {
                // Hot entries, then the two poll slots due this tick.
                static std::vector<PassKey> s_hotSnap, s_hotDrop, s_hotAdd, s_wheelStale;
                s_hotSnap.assign(g_scanHot.begin(), g_scanHot.end());
                s_hotDrop.clear();
                s_hotAdd.clear();
                for (const PassKey key : s_hotSnap) {
                    auto it = g_drawableMap.find(key);
                    if (it == g_drawableMap.end()) { s_hotDrop.push_back(key); continue; }
                    scanOne(key, it->second);
                    ++scanVisited;
                    if (!needsHot(it->second)) s_hotDrop.push_back(key);
                }
                const uint32_t slotA = static_cast<uint32_t>(currentFrame & 63u);
                const uint32_t slots[2] = { slotA, slotA | 64u };
                for (const uint32_t slot : slots) {
                    uint32_t unknownN = 0;
                    s_wheelStale.clear();
                    for (const PassKey key : g_scanWheel[slot]) {
                        auto it = g_drawableMap.find(key);
                        if (it == g_drawableMap.end()) { s_wheelStale.push_back(key); continue; }
                        SemanticCapture::DrawableState& state = it->second;
                        if (g_scanHot.count(key) == 0) {  // hot ones were visited above
                            scanOne(key, state);
                            ++scanVisited;
                            if (needsHot(state)) s_hotAdd.push_back(key);
                        }
                        if (isCellUnknown(state)) ++unknownN;
                    }
                    for (const PassKey key : s_wheelStale) g_scanWheel[slot].erase(key);
                    g_scanUnknownBySlot[slot] = unknownN;
                }
                for (const PassKey key : s_hotDrop) g_scanHot.erase(key);
                for (const PassKey key : s_hotAdd) g_scanHot.insert(key);
                // Self-check every 1800 ticks (Diagnostics on): an entry
                // that needs the hot set but is not in it is a missed mark
                // (the wheel would still reach it within 64 ticks). Logged,
                // and repaired.
                if (g_config.diagEnabled && (currentFrame % 1800) == 900) {
                    uint64_t missed = 0, wheelMissing = 0;
                    for (auto& [key, state] : g_drawableMap) {
                        if (g_scanWheel[ScanSlot(key)].insert(key).second) ++wheelMissing;
                        if (g_scanHot.count(key) || !needsHot(state)) continue;
                        if (++missed <= 3) {
                            _MESSAGE("FO4RemixPlugin: [PluginCpu] scan verify: key=%016llX not hot "
                                     "(submitted=%d cellAnchor=%d tries=%u face=%d seg=%d live=%d "
                                     "pip=%d genBehind=%d)",
                                     (unsigned long long)key, state.submittedToRemix ? 1 : 0,
                                     state.cellAnchor ? 1 : 0, (unsigned)state.cellAnchorTries,
                                     state.watchVertices ? 1 : 0, state.segRefreshPending ? 1 : 0,
                                     state.hasLiveTexture ? 1 : 0, state.isPipboyScreen ? 1 : 0,
                                     state.materialReresolveGen != materialGen ? 1 : 0);
                        }
                        g_scanHot.insert(key);
                    }
                    size_t wheelKeys = 0;
                    for (const auto& w : g_scanWheel) wheelKeys += w.size();
                    _MESSAGE("FO4RemixPlugin: [PluginCpu] scan verify: entries=%zu wheel=%zu hot=%zu "
                             "missedHot=%llu wheelMissing=%llu visitedThisTick=%llu",
                             g_drawableMap.size(), wheelKeys, g_scanHot.size(),
                             (unsigned long long)missed, (unsigned long long)wheelMissing,
                             (unsigned long long)scanVisited);
                }
            }
            uint64_t cellUnknown = 0;
            for (const uint32_t n : g_scanUnknownBySlot) cellUnknown += n;
            PerfLog::AddCount(PerfLog::Count::ScanVisited, scanVisited);
            g_cellUnknownN = cellUnknown;
        }

        const double phaseAMs = resolveElapsedMs();  // [ResolveBudget] breakdown

        // Nearest-in-view-first (2026-07-13). dueNew used to be map
        // iteration order -- effectively random -- so a streaming burst
        // filled in geometry BEHIND the player at the same rate as what the
        // camera was pointed at. The expensive part of the burst (big merge
        // submits at 10-35ms each) is a fixed total cost either way; paying
        // it for on-screen objects first changes how "loaded" the scene
        // FEELS by an order of magnitude.
        std::sort(dueRanked.begin(), dueRanked.end(),
                  [](const std::pair<float, PassKey>& a,
                     const std::pair<float, PassKey>& b) {
                      return a.first < b.first;
                  });
        for (const auto& rk : dueRanked) dueNew.push_back(rk.second);
        // Poll order: material re-resolves in flight, then the nearest few
        // new starts, then the other poll reasons in scan order.
        duePolls.insert(duePolls.end(), dueRefreshInFlight.begin(), dueRefreshInFlight.end());
        {
            const size_t n = (std::min)(dueRefreshRanked.size(),
                                        static_cast<size_t>(kMaxMaterialReresolvesPerTick));
            std::partial_sort(dueRefreshRanked.begin(), dueRefreshRanked.begin() + n,
                              dueRefreshRanked.end(),
                              [](const std::pair<float, PassKey>& a,
                                 const std::pair<float, PassKey>& b) {
                                  return a.first < b.first;
                              });
            for (size_t i = 0; i < n; ++i) duePolls.push_back(dueRefreshRanked[i].second);
        }
        duePolls.insert(duePolls.end(), dueOtherPolls.begin(), dueOtherPolls.end());

        // Burst budget (2026-07-13): with the merge readbacks and texture
        // decodes async, a typical attempt costs ~0.1ms and the fixed
        // budget became the throughput ceiling exactly when a deep backlog
        // is waiting (fresh cell attach, a 360 look-around). Triple the
        // budget while the backlog is deep -- a few extra ms of frame time
        // during bursts (still far under the 20-45ms the old blocking
        // readbacks cost per tick) in exchange for draining ~3x faster.
        // Back to the ini value the moment the queue shrinks.
        if (budgetMs > 0.0 && dueNew.size() > 150) {
            budgetMs *= 3.0;
        }

        // Overrun-debt carry-over (2026-07-20): the budget check runs
        // between items only, so the LAST admitted item can run unbounded
        // (logged: 57.7ms spent on a 3.0ms budget — one merge submit stuck
        // in the runtime's CS-backpressure convoy). The overshoot can't be
        // prevented mid-item; repay it instead: while debt remains, skip
        // the resolve phase entirely and retire one budget quantum per
        // tick, amortizing a spike into several quiet ticks instead of
        // letting back-to-back monster items pile onto consecutive frames.
        static double s_budgetDebtMs = 0.0;
        bool debtCooldown = false;
        if (budgetMs > 0.0 && s_budgetDebtMs > 0.0) {
            s_budgetDebtMs -= budgetMs;
            if (s_budgetDebtMs > 0.0) {
                debtCooldown = true;
            } else {
                s_budgetDebtMs = 0.0;
            }
        }

        // Gates + resolver call + retry bookkeeping for one entry. Caller
        // holds g_drawableMutex; `state` is the live map entry for `key`.
        // Returns true when the resolver actually ran (counts against the
        // time budget implicitly -- the clock, not a count, is the limit).
        //
        // SEH-guarded: stale geometry pointers (freed while the entry sat
        // inside the retry window) can dereference freed memory. Catch the
        // AV and back off HARD. Blacklist rules (2026-07-21): an UNBOUNDED
        // permanent skip is off the table -- the engine reuses those exact
        // pointer values when it rebuilds the world (same PassKey), so a
        // permanent skip turned one transient mid-load race into "this
        // drawable can never render again this session" (the missing-
        // destination-cell-after-load report). But the opposite failure is
        // real too: a persistently-dead key kept firing and re-faulted
        // through the guard every 120-frame backoff for the whole session
        // (field: CRASH CAUGHT #200 with the same key as #100). Compromise:
        // after kResolverCrashBlacklistCount catches (>=10s of persistent
        // faulting) the key is blacklisted, and ALL blacklists are pardoned
        // when a load screen ends -- world rebuilds happen behind loads, so
        // that is exactly when a reused pointer value can become valid
        // again. If the geometry stays dead, its fires stop and the
        // retry-window gate retires the entry naturally.
        auto attemptResolve = [&](PassKey key,
                                  SemanticCapture::DrawableState& state) -> bool {
            // Re-check the gates under the lock: the fire hook / a poll
            // release may have touched the entry between phase A and now.
            const uint64_t seen = (std::max)(SeenFrame(state), state.resolveWindowFrame);
            const uint64_t age = (currentFrame > seen) ? (currentFrame - seen) : 0;
            if (age > g_config.resolveRetryWindowFrames) return false;
            if (currentFrame < state.nextRetryFrame) return false;

            // Engine-owned lifetime: publish the geometry being resolved so a
            // destructor for it on another thread waits for us, and skip it
            // if the engine already destroyed it (drained next tick).
            if (!BeginResolveGeometry(state.geometry)) return false;
            // A poll already opened the window (its release is part of the
            // same stall); a fresh attempt opens its own.
            const bool pollTimed = ResolveTiming::Get().active;
            if (!pollTimed) ResolveTiming::BeginAttempt(g_config.resolveSlowLogMs > 0.0f);
            // [Emissive] LiveEmission: the emissive this attempt reads. A
            // cached earlier pass already read it.
            if (state.emissiveAnimated && !state.resolveCache) {
                const uint64_t live = LiveEmissiveLocked(state);
                if (live) g_emissiveWatch[key].pending = live;
            }
            const uint32_t emissiveSerial = state.submitSerial;
            unsigned long excCode = 0;
            const bool crashed = CallResolverGuarded(&state, key, device, &excCode) != 0;
            FinishResolveTiming(key, pollTimed, crashed);
            EndResolveGeometry();
            if (crashed) {
                static std::atomic<uint64_t> sCrashLogs{0};
                const uint64_t n = sCrashLogs.fetch_add(1, std::memory_order_relaxed);
                if (n < 50 || (n % 50) == 0) {
                    const int lastStep = Resolvers::Trace::LastStep();
                    const uint64_t lastHash = Resolvers::Trace::LastHash();
                    _MESSAGE("FO4RemixPlugin: [Resolver] CRASH CAUGHT #%llu key=0x%llX "
                             "trace_hash=0x%llX step=%s exception=0x%08lX "
                             "geo=%p prop=%p mat=%p -- backing off %llu frames",
                             (unsigned long long)n,
                             (unsigned long long)key,
                             (unsigned long long)lastHash,
                             Resolvers::Trace::StepName(lastStep),
                             excCode,
                             state.geometry, state.property, state.material,
                             (unsigned long long)kCrashRetryDelayFrames);
                }
                state.resolveAttempts++;
                state.nextRetryFrame = currentFrame + kCrashRetryDelayFrames;
                if (++state.resolveCrashCount >= kResolverCrashBlacklistCount &&
                    !state.crashBlacklisted) {
                    state.crashBlacklisted = true;
                    static std::atomic<int> sBlacklistLogs{0};
                    const int bn = sBlacklistLogs.fetch_add(1, std::memory_order_relaxed);
                    if (bn < 40) {
                        _MESSAGE("FO4RemixPlugin: [Resolver] #%d key=0x%llX "
                                 "blacklisted after %u crashes -- skipping "
                                 "until next load-screen exit",
                                 bn, (unsigned long long)key,
                                 (unsigned)state.resolveCrashCount);
                    }
                }
            }

            // Snapshot the gate that rejected this drawable so the periodic
            // stats can break `pending` down by reason, and schedule the
            // next retry (crashes already scheduled theirs above).
            if (!state.submittedToRemix) {
                state.lastFailedResolverStep =
                    Resolvers::Trace::LastStep();
                if (!crashed) {
                    if (state.lastFailedResolverStep ==
                        Resolvers::Trace::kPendingDefer) {
                        // Async work in flight (texture decode, slice
                        // readback, draw capture) -- completion is
                        // expected, so poll fast and do NOT climb the
                        // exponential backoff. Pre-2026-07-13 a decoded
                        // texture could sit for up to 512 frames waiting
                        // for its drawable's next backoff slot: the
                        // "takes forever to FINISH loading" tail. Attempt
                        // count is left alone so the phase-1 cache stays
                        // alive across the whole wait.
                        state.nextRetryFrame = currentFrame + 2;
                    } else {
                        state.resolveAttempts++;
                        state.nextRetryFrame =
                            currentFrame + RetryDelayFrames(state.resolveAttempts);
                    }
                }
            } else {
                // Side indexes over submitted entries only -- unsubmitted
                // drawables never reach OnFrame's draw set. Idempotent
                // across retries.
                if (state.isLODChunk && g_lodChunkKeys.insert(key).second) {
                    g_lodChunkListDirty = true;
                }
                if (state.isSkinnedActor) g_skinnedKeys.insert(key);
                if (state.standInPicture) g_standInKeys.insert(key);
                if (state.isViewModel)    g_viewModelKeys.insert(key);
                if (state.isEffectFx)     g_effectKeys.insert(key);
                if (state.isEffectFx && state.animatedAlpha) g_animAlphaKeys.insert(key);
                if (state.emissiveAnimated && state.submitSerial != emissiveSerial) {
                    // Built with the pending value. Bodies, grass and live
                    // screens have their own refresh paths.
                    if (state.isSkinnedActor || state.isGrass || state.hasLiveTexture ||
                        state.isPipboyScreen) {
                        state.emissiveAnimated = false;
                        g_emissiveWatch.erase(key);
                    } else if (const auto w = g_emissiveWatch.find(key); w != g_emissiveWatch.end()) {
                        w->second.handled = w->second.pending;
                    }
                    state.emissiveDue = false;
                }
                if (state.actorAttached && !state.isSkinnedActor &&
                    g_actorRigidKeys.insert(key).second) {
                    // New in the sync set: the submitted placement came from
                    // the resolver's own read, so force the first Tick
                    // re-read through to OnFrame even if it matches the last
                    // fire-time pose.
                    state.liveTransformValid = false;
                }
            }
            return true;
        };

        // Phase B: process new geometry first, then upgrade polls, locking
        // per key so hook fires and OnFrame snapshots interleave between
        // items instead of stalling for the whole burst. The budget check
        // runs between items only -- a release+re-resolve pair is never
        // split -- and always lets the first item through so one expensive
        // resolve can't stall the queue forever.
        size_t attempted = 0;
        bool   budgetHit = false;
        bool   congestionTripped = false;
        int    upgradesThisTick = 0;  // texture re-capture storm cap
        int    inPlaceReplacesThisTick = 0; // in-place texture replace cap (prepares)
        constexpr int kMaxInPlaceReplacesPerTick = 32;
        const bool inPlaceActive = BsExtraction::InPlaceTextureUpgradeActive();
        BsExtraction::LogInPlaceTextureStats();  // doubling cadence; cheap
        // [Materials] TextureStreamUpgrade: own per-frame byte/time budget,
        // outside the resolve budget; texture-only, never touches drawables.
        if (g_config.textureStreamUpgrade) BsExtraction::TickTextureStreamUpgrades();
        int    reresolvesThisTick = 0; // host-settings material re-resolve cap
        int    segRebuildsThisTick = 0; // object-LOD segment rebuild cap
        constexpr int kMaxSegRebuildsPerTick = 4;
        int    dismemberRebuildsThisTick = 0; // actor segment rebuild cap
        constexpr int kMaxDismemberRebuildsPerTick = 4;
        int    grassRebuildsThisTick = 0; // engine grass placement rebuild cap
        constexpr int kMaxGrassRebuildsPerTick = 2;
        int    terrainRebakesThisTick = 0; // [Terrain] re-bake cap (1 per tick)
        bool   liveGenBumped = false; // one generation bump per trigger tick
        int    faceGenRefreshesThisTick = 0; // [FaceGenRT] head re-resolve cap
        constexpr int kMaxFaceGenRefreshesPerTick = 4;

        const bool congestedCooldown = currentFrame < s_congestedUntilFrame;
        if (!congestedCooldown && !debtCooldown)
        for (const PassKey key : dueNew) {
            if ((budgetMs > 0.0 && attempted > 0 && resolveElapsedMs() >= budgetMs) ||
                uploadCapHit()) {
                budgetHit = true;
                break;
            }
            std::lock_guard<PerfLog::TimedMutex> lock(g_drawableMutex);
            auto it = g_drawableMap.find(key);
            if (it == g_drawableMap.end()) continue;      // evicted meanwhile
            if (it->second.submittedToRemix) continue;    // resolved meanwhile
            ScanMarkHotLocked(key);  // re-evaluated by the next scan
            const double tAttempt0 = resolveElapsedMs();
            if (attemptResolve(key, it->second)) ++attempted;
            if (resolveElapsedMs() - tAttempt0 >= kCongestedAttemptMs) {
                // One attempt stalled way past any honest CPU cost: it sat
                // in a runtime lock convoy. Feeding more creates now only
                // deepens the CS backlog the convoy is waiting out.
                s_congestedUntilFrame = currentFrame + kCongestionCooldownFrames;
                congestionTripped = true;
                budgetHit = true;
                break;
            }
        }

        const double newEndMs = resolveElapsedMs();
        if (!congestedCooldown && !congestionTripped && !debtCooldown)
        for (const PassKey key : duePolls) {
            if (budgetHit ||
                (budgetMs > 0.0 && attempted > 0 && resolveElapsedMs() >= budgetMs) ||
                uploadCapHit()) {
                budgetHit = true;
                break;
            }
            std::lock_guard<PerfLog::TimedMutex> lock(g_drawableMutex);
            auto it = g_drawableMap.find(key);
            if (it == g_drawableMap.end()) continue;
            auto& state = it->second;
            if (!state.submittedToRemix) continue;  // released meanwhile
            ResolveTiming::BeginAttempt(g_config.resolveSlowLogMs > 0.0f);

            bool doReresolve = false;
            bool doShadowResolve = false;
            bool materialRefresh = false;  // in-place material re-resolve (below)
            bool refreshStart = false;     // ... started on this poll

            // In-place texture upgrade poll ([Materials] InPlaceTextureUpgrade,
            // redesign phase 3): every GPU import of this lighting material
            // whose NiTexture now has a different resource behind it (the
            // streamer swapped in a larger or smaller mip set) is re-pointed
            // in place on the Remix thread. Same handle, same material: the
            // drawable stays submitted and every other user of the texture
            // updates with it. Bounded prepares per tick; the rest are caught
            // on their next 128-frame slot.
            bool diffuseInPlace = false;
            // TextureStreamUpgrade scans every tracked texture itself.
            if (inPlaceActive && !g_config.textureStreamUpgrade &&
                state.submittedDiffuseWidth != 0 &&
                ((currentFrame ^ key) & 127) == 0) {
                diffuseInPlace = BsExtraction::RefreshImportedTextures(
                    state.material, kMaxInPlaceReplacesPerTick, &inPlaceReplacesThisTick);
            }

            // Merge capture upgrade poll (2026-07-04): this merge shape
            // submitted with a fallback partition because the engine
            // wasn't drawing its cluster while the watch was armed.
            // Keep a background watch alive (~1 Hz per drawable) and,
            // the moment a capture lands (the cluster became visible),
            // release the fallback and re-resolve: Query finds the
            // completed watch and the exact baked geometry replaces
            // the fallback via the normal resolve path.
            // Durable churn cap: DrawCapture's per-watch budgets reset when
            // a watch slot is recycled under pressure, so a shape whose
            // bakes never validate could release/re-resolve forever. This
            // counter lives with the drawable and counts EVERY upgrade
            // release (success or failed bake).
            constexpr uint32_t kMaxMergeUpgradeReleases = 12;
            if (state.mergeCaptureUpgradePending &&
                state.mergeUpgradeReleases < kMaxMergeUpgradeReleases &&
                ((currentFrame ^ key) & 63) == 0 &&
                DrawCapture::EnsureWatch(state.mergeWatchBuf,
                                         state.mergeWatchSrv, key,
                                         state.mergeWatchRecordCount,
                                         state.mergeWatchSegTris)) {
                unsigned long excCode = 0;
                if (CallReleaseDrawableGuarded(state.meshHash, &excCode) != 0) {
                    _MESSAGE("FO4RemixPlugin: [MergeUpgrade] CRASH CAUGHT in "
                             "ReleaseDrawable hash=0x%llX exception=0x%08lX",
                             (unsigned long long)state.meshHash, excCode);
                }
                for (uint64_t xh : state.extraMeshHashes) {
                    if (CallReleaseDrawableGuarded(xh, &excCode) != 0) {
                        _MESSAGE("FO4RemixPlugin: [MergeUpgrade] CRASH CAUGHT in "
                                 "ReleaseDrawable extra=0x%llX exception=0x%08lX",
                                 (unsigned long long)xh, excCode);
                    }
                }
                state.extraMeshHashes.clear();
                state.submittedToRemix = false;
                ElideRevokeLocked(state);
                state.resolveAttempts = 0;
                state.nextRetryFrame = 0;
                // The capture landing means the engine drew this cluster
                // within the hunt window -- but DrawableState holds only
                // RAW pointers (no NiPointer refs), so the re-resolve must
                // treat them as potentially stale; the resolver SEH guard
                // is the only net. Touch lastSeenFrame so the freshness
                // gate doesn't retire the re-resolve of a long-ago-
                // attached shape.
                TouchSeen(state, currentFrame);
                // The resolver re-sets this if it has to fall back again.
                state.mergeCaptureUpgradePending = false;
                ++state.mergeUpgradeReleases;
                static std::atomic<int> sUpgradeLogs{0};
                const int un = sUpgradeLogs.fetch_add(1, std::memory_order_relaxed);
                if (un < 40) {
                    _MESSAGE("FO4RemixPlugin: [MergeUpgrade] #%d hash=0x%llX capture "
                             "landed -> re-resolving with engine draws",
                             un, (unsigned long long)key);
                }
                doReresolve = true;
            }
            // Texture re-capture-on-approach poll (2026-07-08): the plugin
            // captured this lighting drawable's textures at whatever mip FO4
            // had streamed when it first resolved (often reduced at distance;
            // the name-keyed texture cache then locked that blurry version
            // for the session -> "blobby", washed-out detail, flat NPC skin).
            // Poll the LIVE diffuse resolution ~every 128 frames (staggered
            // by key). When the engine has since streamed a STRICTLY larger
            // mip in (player approached), release + re-resolve: the
            // resolution-folded texture hash yields a fresh full-res texture
            // + material via the normal resolve path. Only upgrades (never
            // downgrades), so walking away can't blur a sharp capture; once
            // at the streamed max, live == submitted and it stops firing.
            // submittedDiffuseWidth is 0 for non-lighting drawables (water),
            // so this branch never touches them. Capped at 1 upgrade per
            // Tick on top of the time budget (each re-resolve is a full
            // resolver re-run — mesh re-extract + full-res RGBA mip chains;
            // at the old cap of 3 the sustained upgrade storm alone held
            // Tick at ~30ms+ during streaming, and the uncapped storm was
            // the 2026-07-08/09 fail-fast crashes). Skipped drawables
            // re-qualify on their next 128-frame slot, so the backlog still
            // drains — just spread across more ticks.
            else if (g_config.textureUpgradeOnApproach &&
                     state.submittedDiffuseWidth != 0 &&
                     (diffuseInPlace || upgradesThisTick < 1) &&
                     ((currentFrame ^ key) & 127) == 0) {
                const uint32_t liveW =
                    BsExtraction::GetMaterialDiffuseResidentWidth(state.material);
                if (liveW > (uint32_t)state.submittedDiffuseWidth && diffuseInPlace) {
                    // The in-place refresh above already re-pointed (or
                    // confirmed) the diffuse handle at the live resource:
                    // nothing to release or re-resolve.
                    state.submittedDiffuseWidth = (uint16_t)(std::min)(liveW, 0xFFFFu);
                } else if (liveW > (uint32_t)state.submittedDiffuseWidth) {
                    if (inPlaceActive) BsExtraction::NoteTexUpgradeFallback();
                    unsigned long excCode = 0;
                    if (CallReleaseDrawableGuarded(state.meshHash, &excCode) != 0) {
                        _MESSAGE("FO4RemixPlugin: [TexUpgrade] CRASH CAUGHT in "
                                 "ReleaseDrawable hash=0x%llX exception=0x%08lX",
                                 (unsigned long long)state.meshHash, excCode);
                    }
                    for (uint64_t xh : state.extraMeshHashes) {
                        if (CallReleaseDrawableGuarded(xh, &excCode) != 0) {
                            _MESSAGE("FO4RemixPlugin: [TexUpgrade] CRASH CAUGHT in "
                                     "ReleaseDrawable extra=0x%llX exception=0x%08lX",
                                     (unsigned long long)xh, excCode);
                        }
                    }
                    state.extraMeshHashes.clear();
                    state.submittedToRemix = false;
                    ElideRevokeLocked(state);
                    state.resolveAttempts = 0;
                    state.nextRetryFrame = 0;
                    TouchSeen(state, currentFrame);
                    ++upgradesThisTick;
                    static std::atomic<int> sTexUpLogs{0};
                    const int tn = sTexUpLogs.fetch_add(1, std::memory_order_relaxed);
                    if (tn < 60) {
                        _MESSAGE("FO4RemixPlugin: [TexUpgrade] #%d hash=0x%llX diffuse "
                                 "%upx -> %upx streamed in, re-resolving",
                                 tn, (unsigned long long)key,
                                 (unsigned)state.submittedDiffuseWidth, liveW);
                    }
                    doReresolve = true;
                }
            }

            // Object LOD per-cell segments ([Culling] LodEngineResidency): the
            // engine hid or re-showed some of this block's cells. SHADOW
            // re-resolve: the block stays drawn as it was while the resolver
            // rebuilds it from the shown segments only, then swaps in place.
            // Kept due (segRefreshPending) until the rebuilt mesh is in.
            else if (g_config.cullingLodEngineResidency && state.segRefreshPending &&
                     segRebuildsThisTick < kMaxSegRebuildsPerTick) {
                ++segRebuildsThisTick;
                state.resolveWindowFrame = currentFrame;  // off screen it is not firing
                state.nextRetryFrame = 0;
                state.shadowResolveRequested = true;
                doShadowResolve = true;
            }
            // Live-RT texture refresh (2026-07-18 Pip-Boy screen): SHADOW
            // re-resolve. Unlike the release-first upgrade paths above, the
            // drawable STAYS submitted and rendering while the new texture
            // generation runs the async readback+decode pipeline; when the
            // resolver finally reaches SubmitDrawable, the instance's
            // handles are replaced in place (no gap = no screen flicker).
            // One generation bump per trigger tick serves every live-RT
            // drawable; the in-flight pipeline works against a stable hash
            // until the next period. Attempts are bounded per cycle -- a
            // permanently failing capture (format drop) gives up until the
            // next period tick instead of spinning every tick forever.
            else if (g_config.viewModelScreenRefreshFrames != 0 &&
                     state.hasLiveTexture) {
                constexpr uint8_t kMaxLiveTexAttemptsPerCycle = 64;
                if (!state.liveTexRefreshInFlight &&
                    (currentFrame % g_config.viewModelScreenRefreshFrames) == 0 &&
                    currentFrame - SeenFrame(state) <= 4) {
                    // Engine is drawing it (Pip-Boy raised): start a cycle.
                    if (!liveGenBumped) {
                        liveGenBumped = true;
                        BsExtraction::BumpLiveTextureGeneration();
                    }
                    state.liveTexRefreshInFlight = true;
                    state.liveTexRefreshAttempts = 0;
                }
                if (state.liveTexRefreshInFlight) {
                    if (++state.liveTexRefreshAttempts >
                        kMaxLiveTexAttemptsPerCycle) {
                        state.liveTexRefreshInFlight = false;
                    } else {
                        // Open the resolver's shadow door (2026-07-18 v2):
                        // TryResolveStatic early-returns on submitted
                        // entries, so without this flag every shadow
                        // attempt was a silent no-op and the 0c0c9e7
                        // live-refresh never actually ran.
                        state.shadowResolveRequested = true;
                        doShadowResolve = true;
                    }
                }
            }
            // Pip-Boy screen feed: a newer feed texture was published than
            // the one the submitted material names (first publish, or the
            // feed ring was rebuilt). Shadow re-resolve exactly like the
            // live-RT path above -- the drawable stays submitted and
            // rendering; the resolver overrides its diffuse/emissive with
            // the feed texture and SubmitDrawable swaps the handles in
            // place. Frame updates never get here: PipboyScreenFeed
            // re-points the feed texture itself.
            else if (state.isPipboyScreen && g_pipboyFeedTex &&
                     state.pipboyFeedSeqSubmitted != g_pipboyFeedSeq &&
                     currentFrame - SeenFrame(state) <= 4) {
                state.shadowResolveRequested = true;
                doShadowResolve = true;
            }
            // [Terrain] BlendLayers: re-bake a quadrant whose layer textures
            // the engine has since streamed in sharper (the bake sampled what
            // was resident when the cell loaded -- often the streamer's 64px
            // mips), or send it back to layer 0 when the bake self-test found
            // that bake draws do not run. Release + re-resolve, one per tick.
            else if (state.terrainBaked && g_config.terrainBlendLayers && state.material &&
                     ((currentFrame ^ key) & 127) == 0 && terrainRebakesThisTick < 1) {
                TerrainBake::PollSelfTest(device);
                const bool selfTestFailed = TerrainBake::SelfTestState() < 0;
                const uint32_t resNow = selfTestFailed
                    ? 0u : Resolvers::TerrainLayerResidency(state.material);
                if (selfTestFailed || resNow > state.terrainLayerRes) {
                    unsigned long excCode = 0;
                    if (CallReleaseDrawableGuarded(state.meshHash, &excCode) != 0) {
                        _MESSAGE("FO4RemixPlugin: [Terrain] CRASH CAUGHT in ReleaseDrawable "
                                 "hash=0x%llX exception=0x%08lX",
                                 (unsigned long long)state.meshHash, excCode);
                    }
                    for (uint64_t xh : state.extraMeshHashes) {
                        CallReleaseDrawableGuarded(xh, &excCode);
                    }
                    state.extraMeshHashes.clear();
                    state.submittedToRemix = false;
                    ElideRevokeLocked(state);
                    state.resolveAttempts = 0;
                    state.nextRetryFrame = 0;
                    TouchSeen(state, currentFrame);
                    ++terrainRebakesThisTick;
                    static std::atomic<int> sTerrainRebakeLogs{0};
                    if (sTerrainRebakeLogs.fetch_add(1, std::memory_order_relaxed) < 48) {
                        _MESSAGE("FO4RemixPlugin: [Terrain] key=0x%llX re-baking (%s: layer "
                                 "residency %u -> %u)",
                                 (unsigned long long)key,
                                 selfTestFailed ? "bake self-test failed, back to layer 0"
                                                : "layers streamed in sharper",
                                 state.terrainLayerRes, resNow);
                    }
                    doReresolve = true;
                }
            }
            // Engine grass ([Grass] ExpandInstances): update the placement
            // list when the block's streams change (cells finished or dropped
            // their grass) or when the player has moved away from a trimmed
            // list: for a list kept in cells ([Grass] TrimCellSize), when the
            // cells it would keep now differ; otherwise after a quarter of the
            // kept set's reach (grassKeptRadius; at least 256 units, at most a
            // quarter of MaxDistance) from where it was built. A submitted
            // list is replaced in place (Resolvers::UpdateGrassPlacements):
            // the mesh and its runtime instance stay. Anything else releases
            // and re-resolves, with the new placements read back BEFORE the
            // release so the re-resolve completes in the same tick and the
            // grass never drops out. While readbacks are in flight the old
            // list stays (grassRebuildPending, polled every tick). At most
            // kMaxGrassRebuildsPerTick per tick.
            else if (state.isGrass && g_config.grassInstances && state.geometry &&
                     (state.grassRebuildPending || ((currentFrame ^ key) & 31) == 0) &&
                     grassRebuildsThisTick < kMaxGrassRebuildsPerTick) {
                const uint64_t sigNow = Resolvers::GrassSignatureOf(state.geometry);
                bool moved = false;
                if (state.grassCellSize > 0.0f) {
                    moved = Resolvers::GrassCellsChanged(state);
                } else if (state.grassTrimmed) {
                    float p[3] = {};
                    BsExtraction::GetPlayerPosition(p[0], p[1], p[2]);
                    const float reach = state.grassKeptRadius > 0.0f
                        ? (std::min)(state.grassKeptRadius, g_config.grassMaxDistance)
                        : g_config.grassMaxDistance;
                    const float lim = (std::max)(256.0f, reach * 0.25f);
                    const float dx = p[0] - state.grassRef[0], dy = p[1] - state.grassRef[1];
                    moved = dx * dx + dy * dy > lim * lim;
                }
                const bool streamsChanged = sigNow != 0 && sigNow != state.grassSig;
                const bool due = streamsChanged || moved;
                bool ready = true;
                bool updated = false;
                if (due && state.submittedToRemix && state.extraMeshHashes.empty()) {
                    Resolvers::GrassUpdateInfo gi;
                    const Resolvers::GrassUpdate gu = Resolvers::UpdateGrassPlacements(state, &gi);
                    ready = gu != Resolvers::GrassUpdate::kPending;
                    updated = gu == Resolvers::GrassUpdate::kUpdated;
                    if (updated) {
                        ++grassRebuildsThisTick;
                        static std::atomic<int> sGrassUpdateLogs{0};
                        if (sGrassUpdateLogs.fetch_add(1, std::memory_order_relaxed) < 64) {
                            _MESSAGE("FO4RemixPlugin: [Grass] key=0x%llX updated in place (%s): "
                                     "placements=%u (beyond MaxDistance %u, over cap %u) "
                                     "cells=%u (+%u -%u)",
                                     (unsigned long long)key,
                                     streamsChanged ? "placement streams changed"
                                                    : "player moved away from the trimmed set",
                                     gi.kept, gi.outOfRange, gi.capped, gi.cells,
                                     gi.cellsAdded, gi.cellsDropped);
                        }
                    }
                } else if (due) {
                    ready = Resolvers::GrassPlacementsReady(state.geometry);
                }
                state.grassRebuildPending = due && !ready;
                if (due && ready && !updated) {
                    unsigned long excCode = 0;
                    if (CallReleaseDrawableGuarded(state.meshHash, &excCode) != 0) {
                        _MESSAGE("FO4RemixPlugin: [Grass] CRASH CAUGHT in ReleaseDrawable "
                                 "hash=0x%llX exception=0x%08lX",
                                 (unsigned long long)state.meshHash, excCode);
                    }
                    for (uint64_t xh : state.extraMeshHashes) {
                        CallReleaseDrawableGuarded(xh, &excCode);
                    }
                    state.extraMeshHashes.clear();
                    state.submittedToRemix = false;
                    ElideRevokeLocked(state);
                    state.resolveAttempts = 0;
                    state.nextRetryFrame = 0;
                    TouchSeen(state, currentFrame);
                    ++grassRebuildsThisTick;
                    static std::atomic<int> sGrassRebuildLogs{0};
                    if (sGrassRebuildLogs.fetch_add(1, std::memory_order_relaxed) < 48) {
                        _MESSAGE("FO4RemixPlugin: [Grass] key=0x%llX rebuilding (%s)",
                                 (unsigned long long)key,
                                 moved ? "player moved away from the trimmed set"
                                       : "placement streams changed");
                    }
                    doReresolve = true;
                }
            }
            // Dismemberment ([Skinning] DismemberSegments): the engine
            // changed which segments of this actor part it draws (a limb was
            // severed, or a cap shown). Release + re-resolve, like the
            // texture upgrade: the resolver bakes the new shown ranges.
            // Skipped while the engine's ranges are dirty (mid-rebuild).
            else if (g_config.skinnedDismemberSegments && state.actorSegmented &&
                     state.geometry && ((currentFrame ^ key) & 15) == 0 &&
                     dismemberRebuildsThisTick < kMaxDismemberRebuildsPerTick) {
                uint64_t liveSig = 0;
                ActorSegInfo si;
                const bool ok = ActorSegmentState(state.geometry, state.actorSegTris,
                                                  nullptr, &liveSig, &si);
                if (ok && !si.dirty && liveSig != state.actorSegSig) {
                    unsigned long excCode = 0;
                    if (CallReleaseDrawableGuarded(state.meshHash, &excCode) != 0) {
                        _MESSAGE("FO4RemixPlugin: [Dismember] CRASH CAUGHT in "
                                 "ReleaseDrawable hash=0x%llX exception=0x%08lX",
                                 (unsigned long long)state.meshHash, excCode);
                    }
                    for (uint64_t xh : state.extraMeshHashes) {
                        CallReleaseDrawableGuarded(xh, &excCode);
                    }
                    state.extraMeshHashes.clear();
                    state.submittedToRemix = false;
                    ElideRevokeLocked(state);
                    state.resolveAttempts = 0;
                    state.nextRetryFrame = 0;
                    TouchSeen(state, currentFrame);
                    ++dismemberRebuildsThisTick;
                    static std::atomic<int> sDismemberLogs{0};
                    if (sDismemberLogs.fetch_add(1, std::memory_order_relaxed) < 64) {
                        _MESSAGE("FO4RemixPlugin: [Dismember] key=0x%llX shown segments changed "
                                 "(sig %016llX -> %016llX, hiddenRecords=%u hiddenTris=%u "
                                 "shownTris=%u/%u engineRanges=%u) -- rebuilding",
                                 (unsigned long long)key,
                                 (unsigned long long)state.actorSegSig,
                                 (unsigned long long)liveSig, si.hiddenRecords,
                                 si.hiddenTris, si.shownTris, state.actorSegTris,
                                 si.engineRanges);
                    }
                    doReresolve = true;
                }
            }
            // [Materials] FaceGenRuntimeTextures: the engine finished or
            // rewrote this head's runtime-generated face textures after it
            // submitted (DrainFaceGenFinished). Release-first like the
            // material re-resolve: the new keys carry the completion stamp,
            // so the resolve imports the finished pixels. A few per tick.
            else if (state.faceGenRefreshPending &&
                     faceGenRefreshesThisTick < kMaxFaceGenRefreshesPerTick) {
                unsigned long excCode = 0;
                if (CallReleaseDrawableGuarded(state.meshHash, &excCode) != 0) {
                    _MESSAGE("FO4RemixPlugin: [FaceGenRT] CRASH CAUGHT in "
                             "ReleaseDrawable hash=0x%llX exception=0x%08lX",
                             (unsigned long long)state.meshHash, excCode);
                }
                for (uint64_t xh : state.extraMeshHashes) {
                    CallReleaseDrawableGuarded(xh, &excCode);
                }
                state.extraMeshHashes.clear();
                state.submittedToRemix = false;
                ElideRevokeLocked(state);
                state.resolveAttempts = 0;
                state.nextRetryFrame = 0;
                TouchSeen(state, currentFrame);
                state.faceGenRefreshPending = false;
                ++faceGenRefreshesThisTick;
                static std::atomic<int> sFaceGenLogs{0};
                if (sFaceGenLogs.fetch_add(1, std::memory_order_relaxed) < 64) {
                    _MESSAGE("FO4RemixPlugin: [FaceGenRT] re-resolving head key=0x%llX geom=%p "
                             "with the engine-finished face textures",
                             (unsigned long long)key, state.geometry);
                }
                doReresolve = true;
            }
            // Host-settings material re-resolve (and daylight-dependent
            // effects): rebuilt IN PLACE. The drawable stays submitted and
            // drawn while the resolver rebuilds it under a
            // RemixRenderer::ForceReplaceScope (see the call below); the
            // Remix thread then makes the new material/mesh handles and
            // releases the old instance's references after, so a material
            // still used elsewhere lives on and one no longer used is parked
            // for the deferred destroy drain only once nothing names it.
            // A refresh stays in flight (materialRefreshActive) until the
            // resolver queued its submit (submitSerial moved), rejected the
            // object under the new settings (released as before, see the
            // tail), crashed, or kMaterialRefreshTimeoutMs passed waiting on
            // decodes / parses / captures (the drawn material is kept).
            // This used to release first and re-resolve: the object
            // vanished until the async resolve finished, and a resolve that
            // then failed or fell out of the retry window left it gone.
            // Particles have no shadow resolve and keep that path.
            // New starts are capped per tick on top of the time budget (the
            // rest drain on later ticks); refreshes in flight are not.
            else if (refreshDue(state) &&
                     (state.materialRefreshActive ||
                      reresolvesThisTick < kMaxMaterialReresolvesPerTick)) {
                if (state.resolverKind != SemanticCapture::ResolverKind::Particles) {
                    if (!state.materialRefreshActive ||
                        state.materialRefreshGen != materialGen) {
                        // New start, or a newer press while one is in
                        // flight: (re)start under the current settings.
                        if (!state.materialRefreshActive) {
                            ++reresolvesThisTick;
                            refreshStart = true;
                        }
                        if (state.materialRefreshGen != materialGen) {
                            state.materialRefreshFailures = 0;
                        }
                        state.materialRefreshActive = true;
                        state.materialRefreshGen = materialGen;
                        state.materialRefreshStartMs = tickNowMs;
                        state.materialRefreshStep = 0;
                        // A phase-1 cache stashed before this press holds
                        // the old settings.
                        state.resolveCache.reset();
                        // A merge capture needs the engine to draw the cluster.
                        ElideRevokeLocked(state);
                    }
                    // Off screen it is not firing: keep the age gate open.
                    state.resolveWindowFrame = currentFrame;
                    state.shadowResolveRequested = true;
                    materialRefresh = true;
                    doShadowResolve = true;
                } else {
                    ++reresolvesThisTick;
                    unsigned long excCode = 0;
                    if (CallReleaseDrawableGuarded(state.meshHash, &excCode) != 0) {
                        _MESSAGE("FO4RemixPlugin: [Reresolve] CRASH CAUGHT in "
                                 "ReleaseDrawable hash=0x%llX exception=0x%08lX",
                                 (unsigned long long)state.meshHash, excCode);
                    }
                    for (uint64_t xh : state.extraMeshHashes) {
                        if (CallReleaseDrawableGuarded(xh, &excCode) != 0) {
                            _MESSAGE("FO4RemixPlugin: [Reresolve] CRASH CAUGHT in "
                                     "ReleaseDrawable extra=0x%llX exception=0x%08lX",
                                     (unsigned long long)xh, excCode);
                        }
                    }
                    state.extraMeshHashes.clear();
                    state.submittedToRemix = false;
                    ElideRevokeLocked(state);
                    state.resolveAttempts = 0;
                    state.nextRetryFrame = 0;
                    TouchSeen(state, currentFrame);
                    state.materialReresolveGen = materialGen;
                    doReresolve = true;
                }
            }

            if (!doReresolve && !doShadowResolve) {
                FinishResolveTiming(key, /*poll=*/true, /*crashed=*/false);
                continue;
            }
            // Resolve immediately with the upgraded input -- same lock hold
            // as the release above, so the handle gap is one resolve, never
            // a budget-break away.
            ScanMarkHotLocked(key);  // released or rebuilding: re-evaluated next scan
            if (!materialRefresh) {
                if (attemptResolve(key, state)) ++attempted;
                FinishResolveTiming(key, /*poll=*/true, /*crashed=*/false);  // gated-out attempts
                continue;
            }
            // In-place material re-resolve: every submit the resolver queues
            // in this call (the drawable, merge instances, terrain layer
            // draws) replaces its live drawable even with unchanged textures.
            // The extra hashes (merge instances, layer draws) are taken out
            // for the call: a rebuild that lists none (plain path) leaves
            // the list empty, one that lists some assigns its own.
            static std::vector<uint64_t> s_refreshOldExtras;
            s_refreshOldExtras.clear();
            s_refreshOldExtras.swap(state.extraMeshHashes);
            const uint32_t serialBefore = state.submitSerial;
            const uint8_t  crashesBefore = state.resolveCrashCount;
            bool ran = false;
            {
                RemixRenderer::ForceReplaceScope forceReplace;
                ran = attemptResolve(key, state);
                if (ran) ++attempted;
            }
            FinishResolveTiming(key, /*poll=*/true, /*crashed=*/false);  // gated-out attempts
            // The resolver clears the request when it runs; a gated call
            // must not leave it set for some later, unrelated resolve.
            state.shadowResolveRequested = false;
            const bool refreshLanded = state.submitSerial != serialBefore;
            const bool refreshCrashed = state.resolveCrashCount != crashesBefore;
            // Why it did not land: read right after this entry's own call
            // (the trace is global). The steps SubmitDrawable writes on the
            // Remix thread and the per-tick gates are not a rejection.
            bool refreshRejected = false;
            if (ran && !refreshLanded && !refreshCrashed) {
                const int step = Resolvers::Trace::LastStep();
                state.materialRefreshStep = static_cast<uint8_t>(step);
                refreshRejected =
                    step != Resolvers::Trace::kPendingDefer &&
                    step != Resolvers::Trace::kSubmitOK &&
                    step != Resolvers::Trace::kSubmitFailed &&
                    !(step >= Resolvers::Trace::kSubmit_BeforeTextureCreate &&
                      step <= Resolvers::Trace::kSubmit_GateBudget);
            }
            auto releaseExtra = [](uint64_t xh) {
                unsigned long excCode = 0;
                if (CallReleaseDrawableGuarded(xh, &excCode) != 0) {
                    _MESSAGE("FO4RemixPlugin: [Reresolve] CRASH CAUGHT in "
                             "ReleaseDrawable extra=0x%llX exception=0x%08lX",
                             (unsigned long long)xh, excCode);
                }
            };
            if (refreshRejected) {
                // The resolver no longer draws this object with the current
                // settings (refraction skip, cornea, eye wet overlay, ...):
                // the old release path, so it is not left drawn with the
                // old material. Releasing a hash twice is a no-op.
                unsigned long excCode = 0;
                if (CallReleaseDrawableGuarded(state.meshHash, &excCode) != 0) {
                    _MESSAGE("FO4RemixPlugin: [Reresolve] CRASH CAUGHT in "
                             "ReleaseDrawable hash=0x%llX exception=0x%08lX",
                             (unsigned long long)state.meshHash, excCode);
                }
                for (uint64_t xh : s_refreshOldExtras) {
                    if (xh != state.meshHash) releaseExtra(xh);
                }
                for (uint64_t xh : state.extraMeshHashes) {
                    if (xh != state.meshHash) releaseExtra(xh);
                }
                state.extraMeshHashes.clear();
                state.submittedToRemix = false;
                ElideRevokeLocked(state);
                state.resolveAttempts = 0;
                state.nextRetryFrame = 0;
                TouchSeen(state, currentFrame);
                state.materialReresolveGen = materialGen;
                state.materialRefreshActive = false;
                state.standInDue = false;
                state.skinGeometryDue = false;
                g_materialRefreshReleased.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            if (!refreshLanded && state.extraMeshHashes.empty()) {
                // Nothing queued: the drawn extras stay tracked.
                state.extraMeshHashes.swap(s_refreshOldExtras);
            } else {
                // Extras the rebuild no longer lists are tracked by nothing
                // else now: release them (the listed ones were replaced in
                // place).
                for (uint64_t xh : s_refreshOldExtras) {
                    if (xh == state.meshHash ||
                        std::find(state.extraMeshHashes.begin(), state.extraMeshHashes.end(), xh) !=
                            state.extraMeshHashes.end()) {
                        continue;
                    }
                    releaseExtra(xh);
                }
            }
            if (refreshLanded) {
                state.materialReresolveGen = materialGen;
                state.materialRefreshActive = false;
                g_materialRefreshLanded.fetch_add(1, std::memory_order_relaxed);
            } else if (!ran && refreshStart) {
                // Gated before the resolver ran: not started, the slot is
                // given back and it is admitted again on a later tick.
                state.materialRefreshActive = false;
                --reresolvesThisTick;
            } else if (refreshCrashed ||
                       tickNowMs - state.materialRefreshStartMs >= kMaterialRefreshTimeoutMs) {
                // Crashed, or still pending past the time limit: keep what
                // is drawn.
                state.materialReresolveGen = materialGen;
                if (daylightStale(state)) state.fxDaylightBand = static_cast<int8_t>(daylightBand);
                EmissiveGiveUpLocked(key, state);
                state.materialRefreshActive = false;
                state.standInDue = false;
                state.skinGeometryDue = false;  // the next look at the body finds it again
                state.resolveCache.reset();
                const uint32_t n = g_materialRefreshGivenUp.fetch_add(1, std::memory_order_relaxed) + 1;
                if (n <= 32 || (n & (n - 1)) == 0) {
                    _MESSAGE("FO4RemixPlugin: [Reresolve] #%u key=0x%llX not rebuilt: %s "
                             "(after %llu ms, last step %s); keeping its current material",
                             n, (unsigned long long)key,
                             refreshCrashed ? "resolver crashed" : "still pending",
                             (unsigned long long)(tickNowMs - state.materialRefreshStartMs),
                             Resolvers::Trace::StepName(state.materialRefreshStep));
                }
            }
        }
        const double pollEndMs = resolveElapsedMs();
        // [Reresolve] one line when a re-resolve generation drains: no
        // submitted entry is due for it or rebuilding under it any more
        // (refreshOutstanding, counted by this tick's scan). The counts are
        // the outcomes since the press, so a newer press resets them.
        {
            static uint32_t s_trackGen = 0, s_doneGen = 0;
            static uint32_t s_landed0 = 0, s_released0 = 0, s_givenUp0 = 0;
            static uint64_t s_genStartFrame = 0;
            const uint32_t landedNow   = g_materialRefreshLanded.load(std::memory_order_relaxed);
            const uint32_t releasedNow = g_materialRefreshReleased.load(std::memory_order_relaxed);
            const uint32_t givenUpNow  = g_materialRefreshGivenUp.load(std::memory_order_relaxed);
            if (materialGen != s_trackGen) {
                s_trackGen = materialGen;
                s_landed0 = landedNow;
                s_released0 = releasedNow;
                s_givenUp0 = givenUpNow;
                s_genStartFrame = currentFrame;
            }
            if (materialGen != 0 && s_doneGen != materialGen && refreshOutstanding == 0) {
                s_doneGen = materialGen;
                _MESSAGE("FO4RemixPlugin: [Reresolve] gen %u complete: rebuilt %u, released %u, "
                         "gave up %u (%llu frames)",
                         materialGen, landedNow - s_landed0, releasedNow - s_released0,
                         givenUpNow - s_givenUp0,
                         (unsigned long long)(currentFrame - s_genStartFrame));
            }
        }
        PerfLog::AddPhaseMs(PerfLog::Phase::TickResolveScan, phaseAMs);
        PerfLog::AddPhaseMs(PerfLog::Phase::TickResolveNew, newEndMs - phaseAMs);
        PerfLog::AddPhaseMs(PerfLog::Phase::TickResolvePolls, pollEndMs - newEndMs);
        PerfLog::AddCount(PerfLog::Count::ResolveAttempts, attempted);
        // One fence per tick behind every readback copy queued above.
        // [Performance] ReadbackFenceAfterPresent (default on) moves it to
        // right after the game's Present (present_hook.cpp): mid-frame the
        // event-query End() forces a DXVK flush that can block this thread
        // on CS back-pressure for a whole GPU frame.
        if (!g_config.readbackFenceAfterPresent) {
            BsExtraction::FlushReadbackFence(device);
        }

        // Spike/budget diagnostic (rate-limited): one line whenever the
        // resolve phase ran long or deferred work, so hitching reports can
        // be checked against exactly what this tick did.
        const double spentMs = resolveElapsedMs();
        PluginStats::NoteResolveTick(spentMs, budgetMs, budgetHit);  // Statistics panel
        // Accrue overrun debt (see debtCooldown above). Only genuine
        // overruns (2x budget) accrue — the routine "hit at 3.1ms on a
        // 3.0ms budget" case is the budget working as designed. Congestion
        // trips are excluded: their own 60-tick cooldown already pauses
        // resolves, and stacking debt on top would double-punish. Capped at
        // 8 quanta so one monster item costs at most ~8 quiet ticks.
        if (budgetMs > 0.0 && !congestionTripped && spentMs > budgetMs * 2.0) {
            s_budgetDebtMs = (std::min)(spentMs - budgetMs, budgetMs * 8.0);
        }
        if (congestionTripped) {
            static std::atomic<int> sCongestLogs{0};
            const int n = sCongestLogs.fetch_add(1, std::memory_order_relaxed);
            if (n < 40) {
                _MESSAGE("FO4RemixPlugin: [ResolveBudget] CONGESTED #%d -- attempt "
                         "stalled %.0fms+ in the runtime (CS backpressure convoy); "
                         "pausing resolves for %llu ticks (uploadMiB=%.1f)",
                         n, kCongestedAttemptMs,
                         (unsigned long long)kCongestionCooldownFrames,
                         RemixRenderer::UploadBytesTick() / (1024.0 * 1024.0));
            }
        }
        if (budgetHit || spentMs > 8.0) {
            static uint64_t s_lastSpikeLogFrame = 0;
            if (currentFrame - s_lastSpikeLogFrame >= 120) {
                s_lastSpikeLogFrame = currentFrame;
                _MESSAGE("FO4RemixPlugin: [ResolveBudget] tick spent %.1fms "
                         "(budget %.1fms%s) attempted=%zu dueNew=%zu duePolls=%zu "
                         "phaseA=%.1fms new=%.1fms polls=%.1fms uploadMiB=%.1f%s",
                         spentMs, budgetMs, budgetHit ? ", HIT -- deferring rest" : "",
                         attempted, dueNew.size(), duePolls.size(),
                         phaseAMs, newEndMs - phaseAMs, pollEndMs - newEndMs,
                         RemixRenderer::UploadBytesTick() / (1024.0 * 1024.0),
                         congestedCooldown ? " [cooldown]" : "");
            }
        }
    }

    perfClock.Mark(PerfLog::Phase::TickResolve);

    // ---- [Skinning] HideAppCulledParts (2026-09-23) ----
    // engineCulled from the part's own app-culled bit (flags +0x108 bit 0),
    // re-read every 8 ticks per key (staggered); OnFrame skips the draw and
    // keeps the handle. Off: every verdict is cleared once.
    {
        static bool s_appCullWasOn = false;
        const bool on = g_config.skinnedHideAppCulledParts;
        if (on || s_appCullWasOn) {
            std::lock_guard<PerfLog::TimedMutex> lock(g_drawableMutex);
            for (const PassKey key : g_skinnedKeys) {
                auto it = g_drawableMap.find(key);
                if (it == g_drawableMap.end()) continue;
                SemanticCapture::DrawableState& st = it->second;
                if (!on) { st.engineCulled = false; continue; }
                if (!st.geometry || ((currentFrame ^ key) & 7) != 0) continue;
                // The part itself or a node between it and the actor's 3D
                // root (a cap/gore sub-node); the root's own bit is the whole
                // actor, which the residency logic owns.
                bool culled = false, readOk = true;
                uintptr_t node = reinterpret_cast<uintptr_t>(st.geometry);
                for (int hop = 0; hop < 8 && node; ++hop) {
                    uint64_t fl = 0;
                    if (!PeekQwordGuarded(node + kOffNiFlags, &fl)) { readOk = false; break; }
                    if (hop > 0 && (fl & kNiFlagTopFadeNode)) break;
                    if (fl & 1ULL) { culled = true; break; }
                    uint64_t parent = 0;
                    if (!PeekQwordGuarded(node + kOffNiParent, &parent)) { readOk = false; break; }
                    node = static_cast<uintptr_t>(parent);
                }
                if (!readOk && !culled) continue;  // stale pointer: keep the last verdict
                if (culled != st.engineCulled) {
                    st.engineCulled = culled;
                    static std::atomic<int> sAppCullLogs{0};
                    if (sAppCullLogs.fetch_add(1, std::memory_order_relaxed) < 48) {
                        char nm[96] = "";
                        PeekNameGuarded(st.geometry, nm, sizeof(nm));
                        _MESSAGE("FO4RemixPlugin: [Dismember] app-culled %s \"%s\" key=0x%llX",
                                 culled ? "HIDE" : "SHOW", nm, (unsigned long long)key);
                    }
                }
            }
        }
        s_appCullWasOn = on;
    }

    // ---- Pictures that came late ----
    // Drawn in plain grey so far, as the game had no picture for them; again once it has.
    if ((currentFrame & 63) == 0 && !g_standInKeys.empty()) {
        std::lock_guard<PerfLog::TimedMutex> lock(g_drawableMutex);
        for (auto it = g_standInKeys.begin(); it != g_standInKeys.end();) {
            const auto found = g_drawableMap.find(*it);
            if (found == g_drawableMap.end() || !found->second.standInPicture) {
                it = g_standInKeys.erase(it);
                continue;
            }
            SemanticCapture::DrawableState& st = found->second;
            if (st.submittedToRemix && !st.standInDue && !st.materialRefreshActive && st.geometry && st.material &&
                !IsGeometryDeadPendingLocked(st.geometry) && BsExtraction::MaterialHasPicture(st.material)) {
                st.standInDue = true;
                ScanMarkHotLocked(*it);
                it = g_standInKeys.erase(it);
                continue;
            }
            ++it;
        }
    }

    // ---- [Skinning] FollowBodyChanges ----
    // A mod gave a living body other vertices (body sliders, weight, breasts and the like): the same shape, property and
    // material, so nothing else notices. Each part is looked at every 16 ticks, in turn; the rebuild goes in place through
    // refreshDue above, the nearest first.
    if (g_config.skinnedFollowBodyChanges) {
        std::lock_guard<PerfLog::TimedMutex> lock(g_drawableMutex);
        for (const PassKey key : g_skinnedKeys) {
            if (((currentFrame ^ key) & 15) != 0) continue;
            const auto it = g_drawableMap.find(key);
            if (it == g_drawableMap.end()) continue;
            SemanticCapture::DrawableState& st = it->second;
            // Faces have a watch of their own (watchVertices): they move all the time.
            if (!st.submittedToRemix || !st.geometry || st.skinGeometrySig == 0 || st.skinGeometryDue ||
                st.watchVertices || st.materialRefreshActive || IsGeometryDeadPendingLocked(st.geometry)) {
                continue;
            }
            const uint64_t live = BsExtraction::SkinGeometrySignature(static_cast<const BSTriShape*>(st.geometry));
            if (live == 0 || live == st.skinGeometrySig) continue;
            st.skinGeometryDue = true;
            ScanMarkHotLocked(key);
            static uint32_t s_changes = 0;
            if (++s_changes <= 32 || (s_changes & (s_changes - 1)) == 0) {
                char nm[96] = "";
                PeekNameGuarded(st.geometry, nm, sizeof(nm));
                _MESSAGE("FO4RemixPlugin: [Skinning] #%u \"%s\" key=0x%llX has other vertices than the ones drawn: "
                         "made again", s_changes, nm, (unsigned long long)key);
            }
        }
    }

    perfClock.Mark(PerfLog::Phase::TickDiag);

    // ---- Sweep cadence: every kSweepPeriodFrames calls ----
    const uint32_t counter = g_sweepCounter.fetch_add(1, std::memory_order_relaxed) + 1;
    if (counter < kSweepPeriodFrames) return;
    g_sweepCounter.store(0, std::memory_order_relaxed);

    // Reap orphaned async texture decodes on the same cadence (enqueue-time
    // sweeping alone can't run once a streaming burst ends). Async mesh
    // parses sweep inside SweepTextureQueues; merge-chunk bakes here.
    BsExtraction::SweepTextureQueues();
    Resolvers::SweepAsyncBakes(currentFrame);

    const uint64_t now = currentFrame;
    uint32_t evicted = 0;
    uint32_t unseenKept = 0;  // past the time limit but still loaded
    uint32_t submittedCount = 0;
    uint32_t pendingCount = 0;
    uint32_t parkedCount = 0;
    uint32_t blacklistedCount = 0;
    size_t   unique  = 0;
    size_t   distinctGeoPtrs = 0;
    size_t   entriesWithGeo = 0;

    // Per-gate breakdown of pending entries. Mirrors the resolver's
    // Trace::Step enum -- each non-submitted drawable lands in exactly one
    // bucket according to its lastFailedResolverStep.
    uint32_t pendNotResolved   = 0;  // step==kIdle (resolver freshness gate skipped it)
    uint32_t pendNotTriShape   = 0;  // step==kEntered (cast or BSTriShape check failed)
    uint32_t pendSkinned       = 0;  // step==kSkinSkipped
    uint32_t pendLod           = 0;  // step==kLODSkipped (kFlagIsMeshLOD filter)
    uint32_t pendParseFailed   = 0;  // step==kParseStart (ParseShapeGeometry returned false)
    uint32_t pendExtentReject  = 0;  // step==kExtentRejected
    uint32_t pendNoMaterial    = 0;  // step==kBuildMeshOK (mat fetch returned null)
    uint32_t pendLandscape     = 0;  // step==kLandscapeSkipped
    uint32_t pendNoDiffuse     = 0;  // step==kMaterialFetched (diffuseTextureHash==0)
    uint32_t pendSubmitFailed  = 0;  // step==kSubmitFailed
    uint32_t pendOther         = 0;

    {
        std::lock_guard<PerfLog::TimedMutex> lock(g_drawableMutex);

        // Release one entry's Remix-side resources and erase it from the map
        // (+ every side index). Returns the next iterator. Shared by the TTL
        // loop and the VRAM-pressure pass below (and by the lifetime drain).
        auto evictEntry = [&](auto it) { return EraseEntryLocked(it, "Sweep"); };

        // ---- VRAM-pressure reclamation (2026-07-20, tiered rework) ----
        // The frame-based TTL below (kTTLFrames = 18000, ~5 min @60fps and
        // longer as fps degrades) never fires on a cross-country run:
        // Sanctuary->Concord pinned ~10K drawables -> materials -> textures
        // until process VRAM hit the driver budget (13.5/14.7 GiB) and fps
        // collapsed to 1.
        //
        // Tier 1 (ForceEvictViewPct, softer threshold): PARK submitted
        //   drawables that sit behind the camera beyond
        //   ForceEvictBehindDistance, furthest first -- release their Remix
        //   resources but KEEP the map entry flagged pressureParked. They
        //   are usually still firing (the engine renders a wide radius), so
        //   a full erase would re-create -> re-resolve -> re-park every
        //   sweep: a texture-upload churn loop. The resolver skips parked
        //   entries; the un-park pass below re-admits them when they enter
        //   the front hemisphere / close range or when pressure clears
        //   (5%-point hysteresis).
        // Tier 2 (ForceEvictVramPct, harder threshold, the FALLBACK): the
        //   original oldest-lastSeen hard eviction, for entries that are
        //   not classifiable by view (no live transform) or when tier 1
        //   alone cannot get usage back under control.
        // Runs before the TTL loop so the status counters below reflect
        // the post-reclamation map.
        uint32_t pressureParkedNow = 0, pressureUnparked = 0, pressureEvicted = 0;
        {
            uint64_t vramUsedMiB = 0, vramBudgetMiB = 0;
            const bool haveVram =
                PresentHook::GetVramBudgetSnapshot(&vramUsedMiB, &vramBudgetMiB);
            const auto overPct = [&](uint32_t pct) {
                return pct > 0 && haveVram &&
                       vramUsedMiB * 100u > static_cast<uint64_t>(pct) * vramBudgetMiB;
            };
            const uint32_t viewPct   = g_config.cullingForceEvictViewPct;
            const uint32_t oldestPct = g_config.cullingForceEvictVramPct;

            const CameraState cam = Camera::Get();
            const float minDist = g_config.cullingForceEvictBehindDistance;
            const float alwaysDist = g_config.cullingForceEvictAlwaysBehindDistance;
            // [Culling] LodEngineResidency: LOD follows the engine only, never
            // parked for being behind the camera.
            const float lodDist = g_config.cullingLodEngineResidency
                ? 0.0f : g_config.cullingForceEvictLodBehindDistance;
            const float minDist2 = minDist * minDist;
            const float alwaysDist2 = alwaysDist * alwaysDist;
            const float lodDist2 = lodDist * lodDist;
            // Un-park distance hysteresis: a parked entry comes back only once
            // it is 10% inside the distance it was parked at. Without it an
            // entry near the always-tier radius parked and un-parked on
            // alternate sweeps as the player moved (seen in the log as
            // parked=11 / unparked=11 pairs), each cycle a release,
            // re-resolve and re-upload.
            constexpr float kUnparkDist2Scale = 0.81f;  // (0.9 * dist)^2
            const float minUnpark2 = minDist2 * kUnparkDist2Scale;
            const float alwaysUnpark2 = alwaysDist2 * kUnparkDist2Scale;
            // LOD chunks are multi-cell meshes and the map has no per-entry
            // extent, so their behind test needs the chunk ORIGIN a fixed
            // slack past the camera plane (a plain hemisphere test despawns
            // chunks whose far edge still reaches peripheral view). Un-park
            // at half the slack for hysteresis.
            constexpr float kLodBehindSlackPark   = 20000.0f;  // ~5 cells
            constexpr float kLodBehindSlackUnpark = 10000.0f;

            // Camera-relative probe. Both liveWorldTransform and CameraState
            // are Remix coords.
            struct ViewProbe { bool valid; float proj; float d2; };
            const auto probe = [&](const SemanticCapture::DrawableState& st) -> ViewProbe {
                if (!cam.valid || !st.liveTransformValid) return { false, 0.0f, 0.0f };
                const float dx = st.liveWorldTransform[0][3] - cam.position[0];
                const float dy = st.liveWorldTransform[1][3] - cam.position[1];
                const float dz = st.liveWorldTransform[2][3] - cam.position[2];
                const float proj = dx * cam.forward[0] + dy * cam.forward[1] +
                                   dz * cam.forward[2];
                return { true, proj, dx * dx + dy * dy + dz * dz };
            };
            // Park classification, with an angular hysteresis margin: PARK
            // requires ~6 degrees past the 90-degree plane (proj < -0.1*dist,
            // tested squared), while un-park triggers on any front-hemisphere
            // reading (proj >= 0) -- otherwise an object sitting exactly
            // abeam would flap park/release every sweep as the camera
            // jitters, churning resolve + texture uploads.
            //   0 = not parkable, 1 = pressure tier (behind + minDist),
            //   2 = always tier (behind + alwaysDist, no VRAM gate).
            const auto parkClass = [&](const ViewProbe& p) -> int {
                if (!p.valid) return 0;
                if (p.proj >= 0.0f || p.proj * p.proj < 0.01f * p.d2) return 0;
                if (alwaysDist > 0.0f && p.d2 > alwaysDist2) return 2;
                if (p.d2 > minDist2) return 1;
                return 0;
            };

            // Un-park pass first: camera turned around, entry got close, or
            // (pressure tier only) usage dropped below (viewPct - 5). The
            // always tier holds parked regardless of pressure while the
            // entry stays behind + ultra-far. The resolver's nearest-in-
            // view-first ranking then restores what the player is actually
            // looking at before the rest.
            const uint32_t clearPct = (viewPct > 5) ? (viewPct - 5) : viewPct;
            // Back from parked. The game draws an object only while it is in view, so one that comes back off screen was last
            // drawn long ago and the resolver would never try it (ResolveRetryWindowFrames): its window starts anew here.
            const auto unpark = [now](PassKey key, SemanticCapture::DrawableState& st) {
                st.pressureParked = false;
                st.resolveWindowFrame = now;
                ScanMarkHotLocked(key);
            };
            const bool pressureCleared = !overPct(clearPct);
            for (auto& [key, st] : g_drawableMap) {
                if (!st.pressureParked) continue;
                if (g_memParkedKeys.count(key) != 0) continue;  // runtime-budget parks: own rule below
                if (g_unloadedParkedKeys.count(key) != 0) continue;  // unloaded parks: own rule below
                const ViewProbe p = probe(st);
                bool stayParked = p.valid && p.proj < 0.0f &&
                    ((alwaysDist > 0.0f && p.d2 > alwaysUnpark2) ||
                     (!pressureCleared && p.d2 > minUnpark2));
                // LOD tier holds parked (no VRAM gate) while the chunk
                // origin stays behind by the un-park slack.
                if (!stayParked && p.valid && lodDist > 0.0f &&
                    p.proj < -kLodBehindSlackUnpark && p.d2 > lodDist2 &&
                    g_lodChunkKeys.count(key) != 0) {
                    stayParked = true;
                }
                if (!stayParked) {
                    unpark(key, st);
                    ++pressureUnparked;
                }
            }

            // Release one submitted entry's Remix resources and keep it in the
            // map flagged pressureParked (the resolver skips it until un-parked).
            const auto parkEntry = [&](auto mapIt) {
                auto& st = mapIt->second;
                unsigned long excCode = 0;
                if (st.meshHash != 0) {
                    if (CallReleaseDrawableGuarded(st.meshHash, &excCode) != 0) {
                        _MESSAGE("FO4RemixPlugin: [Sweep] CRASH CAUGHT in "
                                 "ReleaseDrawable (park) hash=0x%llX exception=0x%08lX",
                                 (unsigned long long)st.meshHash, excCode);
                    }
                    for (uint64_t xh : st.extraMeshHashes) {
                        if (CallReleaseDrawableGuarded(xh, &excCode) != 0) {
                            _MESSAGE("FO4RemixPlugin: [Sweep] CRASH CAUGHT in "
                                     "ReleaseDrawable (park extra) hash=0x%llX "
                                     "exception=0x%08lX",
                                     (unsigned long long)xh, excCode);
                        }
                    }
                }
                st.extraMeshHashes.clear();
                st.textureHashes.clear();
                st.meshHash              = 0;
                st.materialHash          = 0;
                st.submittedToRemix      = false;
                ElideRevokeLocked(st);
                st.submittedDiffuseWidth = 0;
                st.lastFailedResolverStep = 0;
                st.resolveAttempts       = 0;
                st.nextRetryFrame        = 0;
                st.pressureParked        = true;
                ScanMarkHotLocked(mapIt->first);
                DrawCapture::Drop(mapIt->first);
            };

            // ---- Runtime-owned VRAM budget (2026-09-22, [Performance]
            // RespondToMemoryPressure) ----
            // The runtime measures device-local usage for the whole process,
            // spends its own levers first (idle BLAS/scratch, OMM cache, texture
            // budgets, import resolution) and only then sets requestHostRelease.
            // The response parks submitted drawables beyond
            // MemoryPressureMinDistance, furthest first, MemoryPressureBatch per
            // sweep, by distance only (never by view, so turning around does not
            // churn). They stay parked while the runtime reports any pressure
            // and come back once it reports none, or when the player gets within
            // 90% of the park distance.
            uint32_t memParkedNow = 0, memUnparked = 0;
            size_t memCandidates = 0;
            remixapi_MemoryPressureInfo memInfo {};
            const bool haveMemInfo = g_config.respondToMemoryPressure &&
                                     RemixAPI::GetMemoryPressure(&memInfo);
            {
                const float memMin = g_config.memoryPressureMinDistance;
                const float memMin2 = memMin * memMin;
                const float memUnpark2 = memMin2 * kUnparkDist2Scale;
                for (auto it = g_memParkedKeys.begin(); it != g_memParkedKeys.end();) {
                    auto mapIt = g_drawableMap.find(*it);
                    if (mapIt == g_drawableMap.end() || !mapIt->second.pressureParked) {
                        it = g_memParkedKeys.erase(it);
                        continue;
                    }
                    const ViewProbe p = probe(mapIt->second);
                    const bool hold = haveMemInfo &&
                        memInfo.level >= REMIXAPI_MEMORY_PRESSURE_ELEVATED &&
                        (!p.valid || p.d2 > memUnpark2);
                    if (!hold) {
                        unpark(mapIt->first, mapIt->second);
                        ++memUnparked;
                        it = g_memParkedKeys.erase(it);
                        continue;
                    }
                    ++it;
                }
                if (haveMemInfo && memInfo.requestHostRelease) {
                    std::vector<std::pair<float, PassKey>> byDist;  // (dist2, key)
                    byDist.reserve(256);
                    for (const auto& [key, st] : g_drawableMap) {
                        if (!st.submittedToRemix || st.pressureParked) continue;
                        if (g_viewModelKeys.count(key)) continue;
                        if (key == g_pipboyScreenKey) continue;
                        if (st.hasLiveTexture) continue;
                        if (g_skinnedKeys.count(key)) continue;
                        const ViewProbe p = probe(st);
                        if (!p.valid || p.d2 <= memMin2) continue;
                        byDist.emplace_back(p.d2, key);
                    }
                    memCandidates = byDist.size();
                    const size_t take = (std::min)(
                        static_cast<size_t>((std::max)(g_config.memoryPressureBatch, 1u)), byDist.size());
                    if (take > 0) {
                        std::partial_sort(
                            byDist.begin(), byDist.begin() + take, byDist.end(),
                            [](const std::pair<float, PassKey>& a,
                               const std::pair<float, PassKey>& b) {
                                return a.first > b.first;  // furthest first
                            });
                        for (size_t i = 0; i < take; ++i) {
                            auto mapIt = g_drawableMap.find(byDist[i].second);
                            if (mapIt == g_drawableMap.end()) continue;
                            parkEntry(mapIt);
                            g_memParkedKeys.insert(mapIt->first);
                            ++memParkedNow;
                        }
                    }
                }
                if (memParkedNow || memUnparked) {
                    _MESSAGE("FO4RemixPlugin: [MemPressure] runtime level=%u requestRelease=%u "
                             "usage=%llu/%llu MiB toRelease=%llu MiB | parked=%u (candidates=%zu, "
                             ">%.0f units) unparked=%u holding=%zu",
                             memInfo.level, memInfo.requestHostRelease,
                             (unsigned long long)(memInfo.usageBytes >> 20),
                             (unsigned long long)(memInfo.budgetBytes >> 20),
                             (unsigned long long)(memInfo.bytesToRelease >> 20),
                             memParkedNow, memCandidates, memMin, memUnparked,
                             g_memParkedKeys.size());
                }
            }

            uint32_t cap = g_config.cullingForceEvictPerSweep;
            if (cap == 0) cap = 512;
            size_t viewCandidates = 0;

            // Park pass: the always tier (behind + ultra-far) collects with
            // no VRAM gate; the pressure tier (behind + minDist) only while
            // over the view threshold. Furthest first either way.
            const bool viewPressure = overPct(viewPct);
            if (viewPressure || alwaysDist > 0.0f || lodDist > 0.0f) {
                std::vector<std::pair<float, PassKey>> byDist;  // (dist2, key)
                byDist.reserve(256);
                for (const auto& [key, st] : g_drawableMap) {
                    if (!st.submittedToRemix || st.pressureParked) continue;
                    // Never park the always-near / special-lifecycle sets:
                    // view models, the Pip-Boy screen, live-RT textures, and
                    // skinned actors (they move on their own; their VRAM
                    // share is small next to the static mass).
                    if (g_viewModelKeys.count(key)) continue;
                    if (key == g_pipboyScreenKey) continue;
                    if (st.hasLiveTexture) continue;
                    if (g_skinnedKeys.count(key)) continue;
                    const ViewProbe p = probe(st);
                    int cls = parkClass(p);
                    // Tier 3: worldspace LOD chunk, behind by the full park
                    // slack, beyond lodDist -- no VRAM gate.
                    if (cls != 2 && p.valid && lodDist > 0.0f &&
                        p.proj < -kLodBehindSlackPark && p.d2 > lodDist2 &&
                        g_lodChunkKeys.count(key) != 0) {
                        cls = 3;
                    }
                    if (cls == 0) continue;
                    if (cls == 1 && !viewPressure) continue;
                    byDist.emplace_back(p.d2, key);
                }
                viewCandidates = byDist.size();
                const size_t take = (std::min)(static_cast<size_t>(cap), byDist.size());
                if (take > 0) {
                    std::partial_sort(
                        byDist.begin(), byDist.begin() + take, byDist.end(),
                        [](const std::pair<float, PassKey>& a,
                           const std::pair<float, PassKey>& b) {
                            return a.first > b.first;  // furthest first
                        });
                    for (size_t i = 0; i < take; ++i) {
                        auto mapIt = g_drawableMap.find(byDist[i].second);
                        if (mapIt == g_drawableMap.end()) continue;
                        parkEntry(mapIt);
                        ++pressureParkedNow;
                    }
                }
            }

            // Tier 2 fallback: oldest-lastSeen hard eviction. Parked entries
            // are skipped (they hold no Remix resources; erasing them would
            // just re-admit the churn loop tier 1 exists to prevent).
            if (overPct(oldestPct) && pressureParkedNow < cap) {
                constexpr uint64_t kPressureMinAgeFrames = 300;  // ~5s @60fps
                std::vector<std::pair<uint64_t, PassKey>> byAge;  // (lastSeen, key)
                byAge.reserve(g_drawableMap.size());
                for (const auto& [key, st] : g_drawableMap) {
                    if (st.pressureParked) continue;
                    const uint64_t age = (now > SeenFrame(st))
                        ? (now - SeenFrame(st)) : 0;
                    if (age < kPressureMinAgeFrames) continue;
                    byAge.emplace_back(SeenFrame(st), key);
                }
                const size_t take = (std::min)(
                    static_cast<size_t>(cap - pressureParkedNow), byAge.size());
                if (take > 0) {
                    std::partial_sort(byAge.begin(), byAge.begin() + take, byAge.end());
                    for (size_t i = 0; i < take; ++i) {
                        auto mapIt = g_drawableMap.find(byAge[i].second);
                        if (mapIt == g_drawableMap.end()) continue;
                        evictEntry(mapIt);
                        ++pressureEvicted;
                    }
                }
            }

            // ---- Unloaded content ([Culling] ReleaseUnloadedFrames) ----
            // The engine keeps the 3D of cells that left the loaded grid in its cell
            // buffer, so the destructor hook never fires for them and their drawables,
            // materials and texture imports stayed in Remix. An entry the engine has
            // not drawn for ReleaseUnloadedFrames is released (parked) when its
            // reference's cell is no longer attached, the reference is disabled or
            // unloaded its 3D, or, for geometry without an owning reference
            // (precombines), its node no longer hangs under the world's
            // ShadowSceneNode. It comes back when the engine draws it again or its
            // cell is attached again. Off-screen objects of attached cells are never
            // released, so ray tracing keeps everything around the player.
            //
            // Interiors ([Culling] InteriorKeepUntilUnload): an interior is one cell
            // that never streams, and the engine view-culls it by rooms, portals and
            // previs, which hang geometry under room nodes outside the world root and
            // app-cull nodes without unloading anything. So in an interior only the
            // engine's unload states release: reference disabled or deleted, 3D
            // unloaded, or its cell no longer attached. App-cull and the world-root
            // fallback keep the object; what the interior holds is bounded by that
            // cell and is released by the destructor hook and the loading-screen
            // reset when the cell unloads.
            uint32_t unloadedParked = 0, unloadedUnparked = 0;
            uint32_t goneDisabled = 0, goneUnloaded3D = 0, goneAppCulled = 0,
                     goneCellDetached = 0, goneNotUnderRoot = 0, keptInterior = 0;
            if (g_config.cullingReleaseUnloadedFrames > 0) {
                const uint64_t minUnseen = g_config.cullingReleaseUnloadedFrames;
                const auto unseenFor = [&](const SemanticCapture::DrawableState& st) -> uint64_t {
                    const uint64_t seen = SeenFrame(st);
                    return now > seen ? now - seen : 0;
                };
                const uintptr_t player = BsExtraction::GetPlayerRefPtr();
                bool inInterior = false;
                if (const uintptr_t* ppTes = reinterpret_cast<const uintptr_t*>(s_tesSingleton.GetPtr());
                    ppTes && *ppTes) {
                    uint64_t interiorCell = 0;
                    if (PeekQwordGuarded(*ppTes + Layout::TES::kInteriorCell, &interiorCell)) {
                        inInterior = interiorCell != 0;
                    }
                }
                const bool interiorKeep = inInterior && g_config.cullingInteriorKeepUntilUnload;
                uint64_t worldRoot = 0;
                if (const uintptr_t ssnPP = GameAddr::Addr(GameAddr::ShadowSceneNodeSingleton)) {
                    PeekQwordGuarded(ssnPP, &worldRoot);
                }
                const auto underWorld = [&](const void* geo) -> int {  // 1 yes, 0 no, -1 unknown
                    if (!worldRoot || !geo) return -1;
                    uintptr_t node = reinterpret_cast<uintptr_t>(geo);
                    for (int hop = 0; hop < 64 && node; ++hop) {
                        if (node == static_cast<uintptr_t>(worldRoot)) return 1;
                        uint64_t parent = 0;
                        if (!PeekQwordGuarded(node + kOffNiParent, &parent)) return -1;
                        node = static_cast<uintptr_t>(parent);
                    }
                    return node ? -1 : 0;
                };
                // The world-root fallback is trusted only while nearly every entry the
                // engine drew this sweep hangs under the root.
                uint32_t seenChecked = 0, seenUnder = 0;
                for (const auto& [key, st] : g_drawableMap) {
                    if (seenChecked >= 64) break;
                    if (!st.submittedToRemix || !st.geometry || unseenFor(st) > 2) continue;
                    if (g_viewModelKeys.count(key) || g_skinnedKeys.count(key)) continue;
                    ++seenChecked;
                    if (underWorld(st.geometry) == 1) ++seenUnder;
                }
                const bool rootTrusted = seenChecked >= 16 && seenUnder * 10 >= seenChecked * 9;

                // 0 resident, 1 unloaded, 2 unknown. *why gets the release reason
                // (kGone*, or kGoneNotUnderRoot for the world-root fallback).
                constexpr uint8_t kGoneNotUnderRoot = 0xFF;
                const auto classify = [&](const SemanticCapture::DrawableState& st,
                                          uint8_t* why) -> int {
                    *why = kGoneNone;
                    if (!st.geometry || IsGeometryDeadPendingLocked(st.geometry)) return 2;
                    uintptr_t owner = 0;
                    uint8_t gone = kGoneNone;
                    const uint8_t res = ClassifySkinnedOwner(reinterpret_cast<uintptr_t>(st.geometry),
                                                             player, &owner, &gone);
                    if (res == kResGone) {
                        // View culling in an interior app-culls without unloading.
                        if (interiorKeep && gone == kGoneAppCulled) { *why = gone; return 0; }
                        *why = gone;
                        return 1;
                    }
                    if (res == kResResident) return 0;
                    if (owner == 0 && rootTrusted) {
                        const int under = underWorld(st.geometry);
                        if (under == 0) {
                            // Interior rooms are drawn from outside the world root.
                            if (interiorKeep) { *why = kGoneNotUnderRoot; return 2; }
                            *why = kGoneNotUnderRoot;
                            return 1;
                        }
                        if (under == 1) return 0;
                    }
                    return 2;
                };

                for (auto it = g_unloadedParkedKeys.begin(); it != g_unloadedParkedKeys.end();) {
                    auto mapIt = g_drawableMap.find(*it);
                    if (mapIt == g_drawableMap.end() || !mapIt->second.pressureParked) {
                        it = g_unloadedParkedKeys.erase(it);
                        continue;
                    }
                    SemanticCapture::DrawableState& st = mapIt->second;
                    const bool drawnAgain = unseenFor(st) <= kSweepPeriodFrames;
                    uint8_t why = kGoneNone;
                    if (drawnAgain || classify(st, &why) == 0 ||
                        (interiorKeep && why == kGoneNotUnderRoot)) {
                        unpark(mapIt->first, st);
                        ++unloadedUnparked;
                        it = g_unloadedParkedKeys.erase(it);
                        continue;
                    }
                    ++it;
                }

                for (auto mapIt = g_drawableMap.begin(); mapIt != g_drawableMap.end(); ++mapIt) {
                    const PassKey key = mapIt->first;
                    const SemanticCapture::DrawableState& st = mapIt->second;
                    if (!st.submittedToRemix || st.pressureParked) continue;
                    if (unseenFor(st) < minUnseen) continue;
                    if (g_viewModelKeys.count(key) || key == g_pipboyScreenKey || st.hasLiveTexture) continue;
                    if (g_skinnedKeys.count(key)) continue;   // skinned residency has its own rule
                    if (g_lodChunkKeys.count(key) || st.isLODChunk || st.lodSeeded) continue;  // LOD residency
                    uint8_t why = kGoneNone;
                    const int verdict = classify(st, &why);
                    if (verdict != 1) {
                        if (why != kGoneNone) ++keptInterior;
                        continue;
                    }
                    switch (why) {
                    case kGoneDisabled:     ++goneDisabled;     break;
                    case kGoneUnloaded3D:   ++goneUnloaded3D;   break;
                    case kGoneAppCulled:    ++goneAppCulled;    break;
                    case kGoneCellDetached: ++goneCellDetached; break;
                    case kGoneNotUnderRoot: ++goneNotUnderRoot; break;
                    default: break;
                    }
                    parkEntry(mapIt);
                    g_unloadedParkedKeys.insert(key);
                    ++unloadedParked;
                }

                static uint64_t s_unloadedLogFrame = 0;
                if ((unloadedParked || unloadedUnparked) && now - s_unloadedLogFrame >= 600) {
                    s_unloadedLogFrame = now;
                    _MESSAGE("FO4RemixPlugin: [Unloaded] released %u, restored %u, holding %zu "
                             "(world-root fallback %s: %u/%u drawn entries under it) "
                             "why[disabled=%u 3dUnloaded=%u appCulled=%u cellDetached=%u "
                             "notUnderRoot=%u] interior=%d keptInInterior=%u",
                             unloadedParked, unloadedUnparked, g_unloadedParkedKeys.size(),
                             rootTrusted ? "on" : "off", seenUnder, seenChecked,
                             goneDisabled, goneUnloaded3D, goneAppCulled, goneCellDetached,
                             goneNotUnderRoot, inInterior ? 1 : 0, keptInterior);
                }
            }

            // No drain request any more (2026-09-22). This existed because
            // DeferHandleDestroyToLoad held parked handles -- and their VRAM
            // -- until a load screen, so on a long no-load wander the sweep
            // parked thousands of drawables while the driver budget climbed,
            // the 90% resolve gate closed, and no new geometry could load
            // for the rest of the session. OnFrame now drains on a flat
            // 30-frame cadence, so parked handles come back within half a
            // second whether or not anyone asks.

            if (pressureParkedNow || pressureUnparked || pressureEvicted ||
                overPct(viewPct)) {
                _MESSAGE("FO4RemixPlugin: [SemCapture] PRESSURE vram=%llu/%llu MiB "
                         "parked=%u (viewCandidates=%zu, >%u%%) unparked=%u "
                         "evictedOldest=%u (>%u%%) pendingDestroys=%zu",
                         (unsigned long long)vramUsedMiB,
                         (unsigned long long)vramBudgetMiB,
                         pressureParkedNow, viewCandidates, viewPct,
                         pressureUnparked, pressureEvicted, oldestPct,
                         RemixRenderer::PendingDestroyCount());
            }
        }
        evicted += pressureEvicted;

        // With engine-owned lifetime the destructor releases what the engine
        // frees; the sighting TTL only backstops a geometry class the hook
        // might miss, so it stretches 4x (~20 minutes at 60 fps) instead of
        // pruning loaded-but-unseen objects every 5 minutes.
        const uint64_t ttlFrames =
            (g_lifetimeHooked.load(std::memory_order_relaxed) && g_config.engineLifetime)
                ? kTTLFrames * 4 : kTTLFrames;
        // [Culling] LodEngineResidency: a LOD chunk lives exactly as long as
        // the engine keeps its geometry (the destructor hook releases it);
        // one merely out of view for 20 minutes is still attached.
        const bool lodTtlExempt = g_config.cullingLodEngineResidency &&
            g_lifetimeHooked.load(std::memory_order_relaxed) && g_config.engineLifetime;
        // Loaded objects stay however long the engine has not drawn them (RemovedRules::KeepsUnseen). Until 2026-12-28 they went after
        // ttlFrames, about 10 minutes at 115 fps: a lamp behind the player went out while they stood in its room.
        const bool lifetimeOwned = g_lifetimeHooked.load(std::memory_order_relaxed) && g_config.engineLifetime;
        const auto keepsUnseen = [&](const SemanticCapture::DrawableState& st) {
            RemovedRules::UnseenFacts f;
            f.destructorHooked = lifetimeOwned;
            f.hasGeometry = st.geometry != nullptr;
            f.pooledOrMoving = st.isSkinnedActor || st.isViewModel || st.isGrass || st.animatedAlpha ||
                               st.resolverKind == SemanticCapture::ResolverKind::Particles;
            f.removed = st.sceneGone;
            f.cellDetached = st.cellResidency == 2;
            return RemovedRules::KeepsUnseen(f);
        };
        for (auto it = g_drawableMap.begin(); it != g_drawableMap.end();) {
            const uint64_t age = (now > SeenFrame(it->second))
                ? (now - SeenFrame(it->second)) : 0;
            const bool unseenLong = age > ttlFrames;
            const bool keptLoaded = unseenLong && keepsUnseen(it->second);
            if (keptLoaded) ++unseenKept;
            if (unseenLong && !keptLoaded &&
                !(lodTtlExempt && (it->second.isLODChunk || it->second.lodSeeded))) {
                it = evictEntry(it);
                ++evicted;
            } else {
                if (it->second.pressureParked) {
                    // Parked entries hold no Remix resources and are
                    // resolver-skipped -- counting them as "pending" would
                    // skew the per-gate breakdown (they'd all land in
                    // notResolved).
                    ++parkedCount;
                } else if (it->second.submittedToRemix) {
                    ++submittedCount;
                } else if (it->second.crashBlacklisted) {
                    // Resolver-skipped until the load-screen pardon; keeping
                    // them out of "pending" keeps the per-gate breakdown
                    // honest (they'd all pile into one stale bucket).
                    ++blacklistedCount;
                } else {
                    ++pendingCount;
                    using Resolvers::Trace::Step;
                    switch (it->second.lastFailedResolverStep) {
                        case Step::kIdle:              ++pendNotResolved;  break;
                        case Step::kEntered:           ++pendNotTriShape;  break;
                        case Step::kSkinSkipped:       ++pendSkinned;      break;
                        case Step::kLODSkipped:        ++pendLod;          break;
                        case Step::kParseStart:        ++pendParseFailed;  break;
                        case Step::kExtentRejected:    ++pendExtentReject; break;
                        case Step::kBuildMeshOK:       ++pendNoMaterial;   break;
                        case Step::kLandscapeSkipped:  ++pendLandscape;    break;
                        case Step::kMaterialFetched:   ++pendNoDiffuse;    break;
                        case Step::kSubmitFailed:      ++pendSubmitFailed; break;
                        default:                       ++pendOther;        break;
                    }
                }
                ++it;
            }
        }
        unique = g_drawableMap.size();

        // Re-pack the sighting table once erased slots make up an eighth of
        // it; tombstones lengthen every lock-free probe.
        if (g_sightTombstones > kSightCapacity / 8) {
            SightRebuildLocked();
        }

        // [Experimental] ElideRetainedStatics: per-entry eligibility, after
        // the eviction and the re-pack so every live slot gets its flag.
        RefreshElideLocked();

        // Geometry-pointer dedup count: how many map entries share a
        // geometry pointer. >0 means the same BSGeometry is being submitted
        // under multiple PassKeys (different property/material variants),
        // which would render N times -- a candidate cause for the "two
        // versions of the same object" overlap symptom. Diagnostic-only
        // (feeds the log line below), so skipped when diagnostics are off.
        if (g_config.diagEnabled) {
            std::unordered_set<void*> distinct;
            distinct.reserve(g_drawableMap.size());
            for (const auto& [k, st] : g_drawableMap) {
                if (st.geometry) {
                    distinct.insert(st.geometry);
                    ++entriesWithGeo;
                }
            }
            distinctGeoPtrs = distinct.size();
        }
    }

    const size_t geoDups = (entriesWithGeo > distinctGeoPtrs)
        ? (entriesWithGeo - distinctGeoPtrs) : 0;
    _MESSAGE("FO4RemixPlugin: [SemCapture] uniqueDrawables=%zu totalFires=%llu "
             "evictedThisSweep=%u unseenKept=%u submitted=%u pending=%u parked=%u "
             "blacklisted=%u distinctGeoPtrs=%zu entriesWithGeo=%zu geoDups=%zu",
             unique,
             (unsigned long long)g_totalFires.load(std::memory_order_relaxed),
             evicted, unseenKept, submittedCount, pendingCount, parkedCount,
             blacklistedCount, distinctGeoPtrs, entriesWithGeo, geoDups);

    _MESSAGE("FO4RemixPlugin: [SemCapture] pendingByGate "
             "notResolved=%u notTriShape=%u skinned=%u lod=%u "
             "parseFailed=%u extentRejected=%u noMaterial=%u "
             "landscape=%u noDiffuse=%u submitFailed=%u other=%u",
             pendNotResolved, pendNotTriShape, pendSkinned, pendLod,
             pendParseFailed, pendExtentReject, pendNoMaterial,
             pendLandscape, pendNoDiffuse, pendSubmitFailed, pendOther);

    // Redesign phases 1-2 (cumulative counters). fast/slow are estimated
    // from the 1-in-16 timed fires.
    // [Experimental] ElideRetainedStatics: lighting fires per frame the gate
    // was open since the last line (elided, and why the rest built passes),
    // and the sweep's eligible / elided entry counts.
    char elideText[384] = "";
    if (g_config.elideRetainedStatics || g_elideFlagsSet) {
        static uint64_t s_lastTicks = 0, s_lastElided = 0;
        static uint64_t s_lastPassed[kElidePassCount] = {};
        const uint64_t ticks = g_elideLiveTicks - s_lastTicks;
        s_lastTicks = g_elideLiveTicks;
        const uint64_t elidedTotal = g_elided.load(std::memory_order_relaxed);
        const uint64_t elided = elidedTotal - s_lastElided;
        s_lastElided = elidedTotal;
        double passed[kElidePassCount] = {};
        double passedSum = 0.0;
        const double perFrame = ticks ? 1.0 / static_cast<double>(ticks) : 0.0;
        for (int i = 0; i < kElidePassCount; ++i) {
            const uint64_t total = g_elidePassed[i].load(std::memory_order_relaxed);
            passed[i] = static_cast<double>(total - s_lastPassed[i]) * perFrame;
            s_lastPassed[i] = total;
            passedSum += passed[i];
        }
        snprintf(elideText, sizeof(elideText),
                 " | [Elide] on=%d gate=%s%s liveFrames=%llu/%u elided/f=%.0f passed/f=%.0f "
                 "(locked=%.0f technique=%.0f ineligible=%.0f flags=%.0f unsettled=%.0f "
                 "heartbeat=%.0f menu=%.0f) eligible=%u elidedEntries=%u",
                 g_config.elideRetainedStatics ? 1 : 0,
                 g_elideOffReason[0] ? "off:" : "open", g_elideOffReason,
                 (unsigned long long)ticks, kSweepPeriodFrames,
                 static_cast<double>(elided) * perFrame, passedSum,
                 passed[kElidePassLocked], passed[kElidePassTechnique],
                 passed[kElidePassIneligible], passed[kElidePassFlags],
                 passed[kElidePassUnsettled], passed[kElidePassHeartbeat],
                 passed[kElidePassMenu], g_elideEligibleN, g_elideActiveN);
    }
    if (g_lifetimeHooked.load(std::memory_order_relaxed) || g_config.fastSightings) {
        char removedBy[160];
        SceneHidesByText(removedBy, sizeof(removedBy));
        _MESSAGE("FO4RemixPlugin: [Lifetime] hooked=%d on=%d deaths=%llu evicted=%llu "
                 "waits=%llu waitTimeouts=%llu skippedFires=%llu skippedResolves=%llu "
                 "landQuads=%zu landQuadsReused=%llu tracked=%zu removedHides=%llu removedShows=%llu removedBy=[%s] oldRuleKept=%llu | [Sightings] on=%d live=%u tombstones=%u fast~%llu slow~%llu%s",
                 g_lifetimeHooked.load(std::memory_order_relaxed) ? 1 : 0,
                 g_config.engineLifetime ? 1 : 0,
                 (unsigned long long)g_lifetimeDeaths.load(std::memory_order_relaxed),
                 (unsigned long long)g_lifetimeEvicted.load(std::memory_order_relaxed),
                 (unsigned long long)g_lifetimeWaits.load(std::memory_order_relaxed),
                 (unsigned long long)g_lifetimeWaitTimeouts.load(std::memory_order_relaxed),
                 (unsigned long long)g_lifetimeSkippedFires.load(std::memory_order_relaxed),
                 (unsigned long long)g_lifetimeSkippedResolves.load(std::memory_order_relaxed),
                 LandQuadCount(),
                 (unsigned long long)g_lifetimeRecycled.load(std::memory_order_relaxed),
                 g_trackedCount.load(std::memory_order_relaxed),
                 (unsigned long long)g_sceneGoneHides.load(std::memory_order_relaxed),
                 (unsigned long long)g_sceneGoneShows.load(std::memory_order_relaxed),
                 removedBy,
                 (unsigned long long)g_sceneOldRuleKept.load(std::memory_order_relaxed),
                 g_config.fastSightings ? 1 : 0, g_sightLive, g_sightTombstones,
                 (unsigned long long)g_fastFires.load(std::memory_order_relaxed),
                 (unsigned long long)g_slowFires.load(std::memory_order_relaxed), elideText);
    }
}

bool SemanticCapture::LoadingScreenActive() { return g_loadingScreenActive.load(std::memory_order_relaxed); }

uint32_t SemanticCapture::MaterialReresolveCount() { return g_materialReresolveGen.load(std::memory_order_relaxed); }

void SemanticCapture::SetLoadingScreenActive(bool active) {
    if (active) {
        g_loadingScreenSinceFrame.store(Diagnostics::CurrentFrameIndex(),
                                        std::memory_order_relaxed);
    }
    g_loadingScreenActive.store(active, std::memory_order_relaxed);
    _MESSAGE("FO4RemixPlugin: [SemCapture] loading gate %s",
             active ? "ON (resolves suspended)" : "OFF (resolves resumed)");
}

// ---------------------------------------------------------------------------
// Pip-Boy screen feed (2026-07-18 v2). See semantic_capture.h. All state is
// game-render-thread only (hkPresent publishes, Tick schedules, the resolver
// consumes -- one thread), except g_pipboyScreenKey which feedWanted reads
// alongside the drawable map under g_drawableMutex.
// ---------------------------------------------------------------------------
void SemanticCapture::SetPipboyScreenFeedTexture(std::shared_ptr<const ExtractedTexture> tex) {
    if (!tex) return;
    ++g_pipboyFeedSeq;
    g_pipboyFeedTex = std::move(tex);
}

uint64_t SemanticCapture::PipboyScreenFeedSeq() {
    return g_pipboyFeedSeq;
}

std::shared_ptr<const ExtractedTexture> SemanticCapture::GetPipboyScreenFeedTexture() {
    return g_pipboyFeedTex;
}

void SemanticCapture::RegisterPipboyScreenDrawable(uint64_t key) {
    if (g_pipboyScreenKey != key) {
        g_pipboyScreenKey = key;
        _MESSAGE("FO4RemixPlugin: [PipFeed] Screen:0 drawable registered key=0x%llX",
                 (unsigned long long)key);
    }
}

bool SemanticCapture::PipboyScreenFeedWanted() {
    if (!g_config.pipboyScreenFeed || g_pipboyScreenKey == 0) return false;
    // Viewmodel must be live (arm on screen). Terminals cull the 1P root;
    // Power Armor never registers a Screen:0 -- both keep the full-screen
    // composite fallback.
    {
        std::lock_guard<std::mutex> lk(g_vmAnchorMx);
        if (!g_vmAnchor.active) return false;
    }
    const uint64_t now = Diagnostics::CurrentFrameIndex();
    std::lock_guard<PerfLog::TimedMutex> lock(g_drawableMutex);
    auto it = g_drawableMap.find(g_pipboyScreenKey);
    if (it == g_drawableMap.end()) return false;
    const auto& st = it->second;
    if (!st.submittedToRemix) return false;
    const uint64_t age = (now > SeenFrame(st)) ? (now - SeenFrame(st)) : 0;
    return age <= 30;
}

void SemanticCapture::RequestMaterialReresolve() {
    const uint32_t gen = g_materialReresolveGen.fetch_add(1, std::memory_order_relaxed) + 1;
    _MESSAGE("FO4RemixPlugin: [Reresolve] material re-resolve requested (gen %u; in-place rebuilds "
             "so far: %u queued, %u released (rejected), %u kept their material)", gen,
             g_materialRefreshLanded.load(std::memory_order_relaxed),
             g_materialRefreshReleased.load(std::memory_order_relaxed),
             g_materialRefreshGivenUp.load(std::memory_order_relaxed));
}

void SemanticCapture::ClearDrawableMap() {
    ProjectedDecals::Reset();
    std::lock_guard<PerfLog::TimedMutex> lock(g_drawableMutex);
    g_seedResetGen.fetch_add(1, std::memory_order_relaxed);

    const size_t totalCount = g_drawableMap.size();
    size_t submittedCount = 0;

    // Release Remix-side handles for every submitted entry first -- the map
    // clear below only drops our records; it doesn't know about g_drawables
    // / g_meshCache / g_materialCache / g_textureHandles.
    for (auto& [key, state] : g_drawableMap) {
        if (state.submittedToRemix && state.meshHash != 0) {
            unsigned long excCode = 0;
            if (CallReleaseDrawableGuarded(state.meshHash, &excCode) != 0) {
                _MESSAGE("FO4RemixPlugin: [Reload] CRASH CAUGHT in ReleaseDrawable "
                         "hash=0x%llX exception=0x%08lX -- continuing wipe",
                         (unsigned long long)state.meshHash, excCode);
            }
            // Merge-instanced extras share the base drawable's lifecycle.
            for (uint64_t xh : state.extraMeshHashes) {
                if (CallReleaseDrawableGuarded(xh, &excCode) != 0) {
                    _MESSAGE("FO4RemixPlugin: [Reload] CRASH CAUGHT in ReleaseDrawable "
                             "(instance extra) hash=0x%llX exception=0x%08lX",
                             (unsigned long long)xh, excCode);
                }
            }
            ++submittedCount;
        }
    }

    // DrawableState holds RAW engine pointers only (no NiPointer members),
    // so this clear releases no engine refs -- it just drops our records.
    // The engine owns the BSGeometry lifetimes outright.
    g_drawableMap.clear();
    g_dirtyPoses.clear();
    g_lodChunkKeys.clear();
    g_lodChunkListDirty = true;
    ScanClearLocked();
    g_cellAnchors.clear();
    g_cellFlips.clear();
    g_cellFlipReset = true;   // OnFrame drops its hidden set
    g_lodPendingXY.clear();
    g_memParkedKeys.clear();
    g_skinnedKeys.clear();
    g_standInKeys.clear();
    g_viewModelKeys.clear();
    g_actorRigidKeys.clear();
    g_effectKeys.clear();
    g_animAlphaKeys.clear();
    g_emissiveWatch.clear();
    Effects::ClearParticles();
    SightClearLocked();
    {
        // Every entry is gone, so nothing is tracked and nothing pending
        // needs draining (lock order drawable -> death).
        std::lock_guard<std::mutex> lk(g_deathMutex);
        g_trackedGeo.clear();
        g_deadGeo.clear();
        g_deadGeoSet.clear();
        g_landQuadIds.clear();
        g_trackedCount.store(0, std::memory_order_relaxed);
        g_deadPending.store(0, std::memory_order_release);
    }

    // Pip-Boy screen feed: the tagged drawable is gone with the map, and a
    // stale fed frame from the outgoing world must not survive the load.
    g_pipboyScreenKey = 0;
    g_pipboyFeedSeq = 0;
    g_pipboyFeedTex.reset();

    // Async merge-readback slices are keyed by buffer identity; the
    // destination world recycles those addresses, so stale entries could
    // serve old-world bytes to a new-world bake. Same reasoning for the
    // async parse/bake result maps (keyed by pointer-derived PassKeys):
    // bump their generations so nothing from the outgoing world can
    // rendezvous with a recycled key in the destination world.
    Resolvers::ResetSliceCache();
    Resolvers::ResetAsyncBakes();
    BsExtraction::ResetMeshParseQueues();
    AlphaCensus::OnWorldReset();  // drawable keys recycle across the swap

    _MESSAGE("FO4RemixPlugin: [Reload] cleared %zu drawables (%zu submitted) on PreLoadGame",
             totalCount, submittedCount);
}

void SemanticCapture::SnapshotActiveDrawables(uint64_t currentFrame,
                                              uint64_t maxAge,
                                              std::unordered_set<uint64_t>& out,
                                              ActiveFlagStats* stats,
                                              std::unordered_map<uint64_t, std::array<float, 12>>* livePoses) {
    std::lock_guard<PerfLog::TimedMutex> lock(g_drawableMutex);
    out.reserve(g_drawableMap.size());
    if (livePoses) livePoses->reserve(g_drawableMap.size());
    for (const auto& [hash, state] : g_drawableMap) {
        if (!state.submittedToRemix) continue;
        const uint64_t age = (currentFrame > SeenFrame(state))
            ? (currentFrame - SeenFrame(state)) : 0;
        if (age > maxAge) continue;
        out.insert(hash);
        if (livePoses && state.liveTransformValid) {
            std::array<float, 12> pose;
            for (int r = 0; r < 3; ++r) {
                for (int c = 0; c < 4; ++c) {
                    pose[r * 4 + c] = state.liveWorldTransform[r][c];
                }
            }
            livePoses->emplace(hash, pose);
        }
        if (stats) {
            const uint64_t f = SeenFlags(state);
            ++stats->total;
            if (f & (1ULL << 12)) ++stats->isLod;
            if (f & (1ULL << 37)) ++stats->fadedIn;
            if (f & (1ULL << 39)) ++stats->notVisible;
            if (f & (1ULL << 36)) ++stats->lodFadingOut;
            if (f & (1ULL << 38)) ++stats->forcedFadeOut;
        }
    }
}

void SemanticCapture::SnapshotSkinnedCulled(std::unordered_set<uint64_t>& out) {
    std::lock_guard<PerfLog::TimedMutex> lock(g_drawableMutex);
    for (const PassKey key : g_skinnedKeys) {
        auto it = g_drawableMap.find(key);
        if (it == g_drawableMap.end()) continue;
        if (it->second.engineCulled ||
            (it->second.actorSegAllHidden && g_config.skinnedDismemberSegments)) {
            out.insert(key);
        }
    }
}

void SemanticCapture::SnapshotViewModelStale(uint64_t currentFrame,
                                             uint64_t maxAge,
                                             std::unordered_set<uint64_t>& out) {
    std::lock_guard<PerfLog::TimedMutex> lock(g_drawableMutex);
    for (const PassKey key : g_viewModelKeys) {
        auto it = g_drawableMap.find(key);
        if (it == g_drawableMap.end()) continue;
        const uint64_t seen = SeenFrame(it->second);
        const uint64_t age = (currentFrame > seen) ? (currentFrame - seen) : 0;
        if (age > maxAge) out.insert(key);
    }
}

void SemanticCapture::SnapshotEffectStale(uint64_t currentFrame, uint64_t maxAge, bool all,
                                          std::unordered_set<uint64_t>& out) {
    std::lock_guard<PerfLog::TimedMutex> lock(g_drawableMutex);
    for (const PassKey key : g_effectKeys) {
        auto it = g_drawableMap.find(key);
        if (all && (it == g_drawableMap.end() || !it->second.isViewModel)) {
            out.insert(key);
            continue;
        }
        if (it == g_drawableMap.end()) continue;
        const uint64_t seen = SeenFrame(it->second);
        const uint64_t age = (currentFrame > seen) ? (currentFrame - seen) : 0;
        if (age > maxAge) out.insert(key);
    }
}

void SemanticCapture::SnapshotEffectAlpha(std::unordered_map<uint64_t, uint32_t>& out) {
    std::lock_guard<PerfLog::TimedMutex> lock(g_drawableMutex);
    for (const PassKey key : g_animAlphaKeys) {
        auto it = g_drawableMap.find(key);
        if (it == g_drawableMap.end() || it->second.sightSlot == kNoSightSlot) continue;
        const uint32_t a = g_sight[it->second.sightSlot].alphaLive.load(std::memory_order_relaxed);
        if (a & 0x80000000u) out[key] = a;
    }
}

void SemanticCapture::SnapshotEffectLive(std::unordered_map<uint64_t, EffectLive>& out) {
    std::lock_guard<PerfLog::TimedMutex> lock(g_drawableMutex);
    for (const PassKey key : g_animAlphaKeys) {
        auto it = g_drawableMap.find(key);
        if (it == g_drawableMap.end() || it->second.sightSlot == kNoSightSlot) continue;
        if (!g_sightFx) return;
        const SightFx& s = g_sightFx[it->second.sightSlot];
        const uint64_t c = s.color.load(std::memory_order_relaxed);
        if (!c) continue;
        EffectLive e;
        UnpackHalf4(c & ~1ull, e.color[0], e.color[1], e.color[2], e.scale);
        UnpackHalf4(s.uv.load(std::memory_order_relaxed), e.uvOffset[0], e.uvOffset[1],
                    e.uvScale[0], e.uvScale[1]);
        UnpackHalf4(s.falloff.load(std::memory_order_relaxed), e.falloff[0], e.falloff[1],
                    e.falloff[2], e.falloff[3]);
        out[key] = e;
    }
}

// [Skinning] StaleHideOnScreenOnly: the engine stops issuing render passes
// for an actor both when it really hides it (the 3rd-person body in first
// person, despawns, suppressed parts) and when its own view culling skips
// it. Only the first may drop the actor from the ray-traced scene: dropping
// the second removed every actor behind the camera from shadows and
// reflections and made the runtime rebuild its instance and BLAS on the
// turn back. A stale actor therefore counts as hidden only when it is near
// the camera or inside the view cone; off screen it keeps drawing (and its
// bones keep updating, at the throttle's off-screen rate).
namespace {
struct StaleView {
    bool  active = false;
    float camPos[3] = {};   // Beth space
    float camFwd[3] = {};
    float nearSq = 0.0f;
    float coneHalf = 0.0f;
};
StaleView BuildStaleView() {
    StaleView v;
    if (!g_config.skinnedStaleOnScreenOnly) return v;
    const CameraState cam = Camera::Get();
    if (!cam.valid) return v;
    for (int k = 0; k < 3; ++k) {
        v.camPos[k] = cam.rawPos[k];
        v.camFwd[k] = cam.rawRot[1][k];
    }
    constexpr float kNear = 512.0f;
    v.nearSq = kNear * kNear;
    const float kDegToRad = 3.14159265358979323846f / 180.0f;
    const float fovY = (cam.fovY > 1.0f && cam.fovY < 179.0f) ? cam.fovY : 90.0f;
    const float aspect = cam.aspectRatio > 0.01f ? cam.aspectRatio : (16.0f / 9.0f);
    const float tanV = tanf(0.5f * fovY * kDegToRad);
    v.coneHalf = atanf(tanV * sqrtf(1.0f + aspect * aspect)) + 10.0f * kDegToRad;
    v.active = true;
    return v;
}
std::atomic<uint64_t> g_staleSkinnedHidden{0}, g_staleSkinnedKept{0}, g_staleCalls{0};
// The player's 3rd-person root (TESObjectREFR loadedData root) carries the
// app-culled bit. Guarded reads; false when anything is unreadable.
bool PlayerThirdPersonRootCulled(uintptr_t player) {
    if (!player) return false;
    uint64_t loaded = 0, root = 0, fl = 0;
    if (!PeekQwordGuarded(player + kOffRefrLoadedData, &loaded) || !loaded) return false;
    if (!PeekQwordGuarded(loaded + kOffLoadedRoot, &root) || !root) return false;
    if (!PeekQwordGuarded(root + kOffNiFlags, &fl)) return false;
    return (fl & kNiFlagAppCulled) != 0;
}

// While the engine shows the 1st-person graph the player's 3rd-person parts
// are not drawn in the view, so a missed frame is a hide, not view culling.
struct PlayerHide {
    uintptr_t player = 0;
    uint64_t  age = 0;       // 0 = off
    bool      rootCulled = false;
    bool Hides(const SemanticCapture::DrawableState& st, uint64_t partAge) const {
        return age != 0 && player != 0 && st.animOwner == player && !st.isViewModel &&
               (rootCulled || partAge > age);
    }
    bool Owns(const SemanticCapture::DrawableState& st) const {
        return age != 0 && player != 0 && st.animOwner == player && !st.isViewModel;
    }
};
PlayerHide BuildPlayerHide(uint64_t playerHideAge) {
    PlayerHide h;
    if (playerHideAge == 0) return h;
    h.player = BsExtraction::GetPlayerRefPtr();
    if (!h.player) return h;
    h.age = playerHideAge;
    h.rootCulled = PlayerThirdPersonRootCulled(h.player);
    return h;
}
std::atomic<uint64_t> g_playerPartsHidden{0};
} // namespace

void SemanticCapture::SnapshotSkinnedStale(uint64_t currentFrame,
                                           uint64_t maxAge,
                                           std::unordered_set<uint64_t>& out,
                                           std::unordered_set<uint64_t>* heldOut,
                                           uint64_t playerHideAge) {
    const StaleView view = BuildStaleView();
    const PlayerHide playerHide = BuildPlayerHide(playerHideAge);
    uint64_t hidden = 0, kept = 0, heldByEngine = 0, droppedByEngine = 0;
    std::lock_guard<PerfLog::TimedMutex> lock(g_drawableMutex);
    for (const PassKey key : g_skinnedKeys) {
        auto it = g_drawableMap.find(key);
        if (it == g_drawableMap.end()) continue;
        const DrawableState& st = it->second;
        const uint64_t seen = SeenFrame(st);
        const uint64_t age = (currentFrame > seen) ? (currentFrame - seen) : 0;
        if (playerHide.Owns(st)) {
            if (playerHide.Hides(st, age)) {
                ++hidden;
                g_playerPartsHidden.fetch_add(1, std::memory_order_relaxed);
                out.insert(key);
            }
            continue;
        }
        if (age <= maxAge) continue;
        // [Skinning] ResidencyFromEngine: a loaded, enabled actor in an
        // attached cell keeps each part's last verdict taken while it was
        // drawn; an unloaded/disabled/detached one drops even off screen.
        if (g_config.skinnedResidencyFromEngine && st.engineResidency != kResUnknown) {
            if (st.engineResidency == kResResident && !st.residencyHeldHidden) {
                ++heldByEngine;
                if (heldOut) heldOut->insert(key);
                continue;
            }
            if (st.engineResidency == kResGone) ++droppedByEngine;
            ++hidden;
            out.insert(key);
            continue;
        }
        if (view.active) {
            // Live root bone, else the shape's live position while the
            // engine owns the geometry (lifetime hook on and not dying),
            // else the pose of the last fire. Lock order g_drawableMutex ->
            // skinned registry, as in the release path.
            float pos[3];
            bool havePos = SkinnedMeshes::GetRootBonePos(key, pos);
            if (!havePos && g_config.engineLifetime && st.geometry &&
                !IsGeometryDeadPendingLocked(st.geometry)) {
                havePos = PeekBytesGuarded(reinterpret_cast<uintptr_t>(st.geometry) + 0xA0,
                                           pos, sizeof(pos));
            }
            if (!havePos && st.liveTransformValid) {
                pos[0] = st.liveWorldTransform[1][3];  // Remix (y, x, z) -> Beth
                pos[1] = st.liveWorldTransform[0][3];
                pos[2] = st.liveWorldTransform[2][3];
                havePos = true;
            }
            if (havePos && std::isfinite(pos[0]) && std::isfinite(pos[1]) &&
                std::isfinite(pos[2])) {
                const float d[3] = { pos[0] - view.camPos[0], pos[1] - view.camPos[1],
                                     pos[2] - view.camPos[2] };
                const float distSq = d[0] * d[0] + d[1] * d[1] + d[2] * d[2];
                if (distSq > view.nearSq) {
                    constexpr float kActorRadius = 128.0f;
                    const float dist = sqrtf(distSq);
                    const float limit = view.coneHalf +
                        asinf((std::min)(1.0f, kActorRadius / dist));
                    const float cosAng = (d[0] * view.camFwd[0] + d[1] * view.camFwd[1] +
                                          d[2] * view.camFwd[2]) / dist;
                    if (limit < 3.14159265f && cosAng < cosf(limit)) {
                        ++kept;  // off screen: the engine's view culling, not a hide
                        continue;
                    }
                }
            }
        }
        ++hidden;
        out.insert(key);
    }
    g_staleSkinnedHidden.fetch_add(hidden, std::memory_order_relaxed);
    g_staleSkinnedKept.fetch_add(kept, std::memory_order_relaxed);
    g_resHeldStale.fetch_add(heldByEngine, std::memory_order_relaxed);
    g_resDropped.fetch_add(droppedByEngine, std::memory_order_relaxed);
    const uint64_t calls = g_staleCalls.fetch_add(1, std::memory_order_relaxed) + 1;
    if (calls % 3600 == 0) {
        const uint64_t h = g_staleSkinnedHidden.exchange(0, std::memory_order_relaxed);
        const uint64_t k = g_staleSkinnedKept.exchange(0, std::memory_order_relaxed);
        const uint64_t he = g_resHeldStale.exchange(0, std::memory_order_relaxed);
        const uint64_t de = g_resDropped.exchange(0, std::memory_order_relaxed);
        const uint64_t of = g_resOwnerFlips.exchange(0, std::memory_order_relaxed);
        const uint64_t pf = g_resPartFlips.exchange(0, std::memory_order_relaxed);
        const uint64_t ph = g_playerPartsHidden.exchange(0, std::memory_order_relaxed);
        _MESSAGE("FO4RemixPlugin: [SkinnedStale] per call over 3600: hidden=%.1f "
                 "(player 3P parts in 1st person=%.1f) "
                 "keptOffscreen=%.1f heldByEngine=%.1f droppedByEngine=%.1f "
                 "(StaleHideOnScreenOnly=%d ResidencyFromEngine=%d) parts now: "
                 "resident=%llu gone=%llu unknown=%llu; flips over interval: "
                 "residency=%llu heldVerdict=%llu",
                 (double)h / 3600.0, (double)ph / 3600.0, (double)k / 3600.0,
                 (double)he / 3600.0, (double)de / 3600.0,
                 g_config.skinnedStaleOnScreenOnly ? 1 : 0,
                 g_config.skinnedResidencyFromEngine ? 1 : 0,
                 (unsigned long long)g_resResident.load(std::memory_order_relaxed),
                 (unsigned long long)g_resGone.load(std::memory_order_relaxed),
                 (unsigned long long)g_resUnknown.load(std::memory_order_relaxed),
                 (unsigned long long)of, (unsigned long long)pf);
    }
}

void SemanticCapture::SnapshotActorRigidStale(uint64_t currentFrame, uint64_t maxAge,
                                              uint64_t playerHideAge,
                                              const std::unordered_set<uint64_t>& skinnedHidden,
                                              std::unordered_set<uint64_t>& out) {
    const PlayerHide playerHide = BuildPlayerHide(playerHideAge);
    // Per owner: bit 0 = a skinned part drew within maxAge, bit 1 = a stale
    // skinned part is hidden, bit 2 = a stale skinned part is kept (off
    // screen or held by residency).
    static std::unordered_map<uintptr_t, uint8_t> s_owners;
    s_owners.clear();
    std::lock_guard<PerfLog::TimedMutex> lock(g_drawableMutex);
    if (g_actorRigidKeys.empty()) return;
    for (const PassKey key : g_skinnedKeys) {
        auto it = g_drawableMap.find(key);
        if (it == g_drawableMap.end()) continue;
        const DrawableState& st = it->second;
        if (st.animOwner == 0 || st.isViewModel) continue;
        const uint64_t seen = SeenFrame(st);
        const uint64_t age = (currentFrame > seen) ? (currentFrame - seen) : 0;
        uint8_t& f = s_owners[st.animOwner];
        if (age <= maxAge) f |= 1;
        else f |= skinnedHidden.count(key) ? 2 : 4;
    }
    for (const PassKey key : g_actorRigidKeys) {
        auto it = g_drawableMap.find(key);
        if (it == g_drawableMap.end()) continue;
        const DrawableState& st = it->second;
        if (st.isViewModel || st.animOwner == 0) continue;
        const uint64_t seen = SeenFrame(st);
        const uint64_t age = (currentFrame > seen) ? (currentFrame - seen) : 0;
        if (playerHide.Owns(st)) {
            if (playerHide.Hides(st, age)) out.insert(key);
            continue;
        }
        if (age <= maxAge) continue;
        // Owner drawn without this part, or owner hidden as a whole.
        auto oIt = s_owners.find(st.animOwner);
        if (oIt == s_owners.end()) continue;
        const uint8_t f = oIt->second;
        if ((f & 1) || f == 2) out.insert(key);
    }
}

namespace {
void FillLodCountersLocked(SemanticCapture::LodChunkResidencyCounters* counters);
}

uint64_t SemanticCapture::SnapshotLodChunks(uint64_t currentFrame, std::vector<LodChunkSnap>& out,
                                            uint64_t* order, bool withHidden,
                                            LodChunkResidencyCounters* counters, bool fast) {
    std::lock_guard<PerfLog::TimedMutex> lock(g_drawableMutex);
    out.clear();
    auto one = [&](PassKey key, const DrawableState& st) {
        // Never drawn by the engine (seeded by the LOD tree walk): max age.
        const uint64_t seen = SeenFrame(st);
        LodChunkSnap& s = out.emplace_back();
        s.key       = key;
        s.age       = seen == 0 ? UINT64_MAX : (currentFrame > seen ? currentFrame - seen : 0);
        s.hidden    = withHidden && st.chunkEngineHidden;
        s.hideFrame = st.chunkHideFrame;
    };
    if (fast) {
        const std::vector<LodChunkRef>& list = LodChunkListLocked();
        *order = g_lodChunkListOrder;
        const size_t n = list.size();
        out.reserve(n);
        for (size_t i = 0; i < n; ++i) {
            if (i + 8 < n) {
                const DrawableState* e = list[i + 8].st;
                _mm_prefetch(reinterpret_cast<const char*>(&e->sightSlot), _MM_HINT_T0);
                _mm_prefetch(reinterpret_cast<const char*>(&e->chunkEngineHidden), _MM_HINT_T0);
                _mm_prefetch(reinterpret_cast<const char*>(&e->chunkHideFrame), _MM_HINT_T0);
            }
            if (i + 4 < n && g_sight) {
                // The sighting slot of the entry 4 ahead (its entry is cached by now).
                const uint32_t slot = list[i + 4].st->sightSlot;
                if (slot != kNoSightSlot) {
                    _mm_prefetch(reinterpret_cast<const char*>(&g_sight[slot]), _MM_HINT_T0);
                }
            }
            one(list[i].key, *list[i].st);
        }
    } else {
        static uint64_t s_slowOrder = 0;
        *order = (1ull << 63) | ++s_slowOrder;
        out.reserve(g_lodChunkKeys.size());
        for (const PassKey key : g_lodChunkKeys) {
            auto it = g_drawableMap.find(key);
            if (it == g_drawableMap.end()) continue;
            one(key, it->second);
        }
    }
    if (counters) FillLodCountersLocked(counters);
    return g_totalFires.load(std::memory_order_relaxed);
}

namespace {
void FillLodCountersLocked(SemanticCapture::LodChunkResidencyCounters* counters) {
    if (counters) {
        counters->hidden        = g_chunkStats.hidden;
        counters->detached      = g_chunkStats.detached;
        counters->toggled       = g_chunkStats.toggled;
        counters->segHidden     = g_chunkStats.segHidden;
        counters->gridCovered   = g_chunkStats.gridCovered;
        counters->lodRootHidden = g_chunkStats.lodRootHidden;
        counters->unknownSeg    = g_chunkStats.unknownSeg;
        counters->gridValid     = g_loadedGrid.valid;
        counters->flips         = g_chunkFlips.exchange(0, std::memory_order_relaxed);
        counters->suppressed    = g_chunkRawSuppressed.exchange(0, std::memory_order_relaxed);
        counters->appCulled     = g_chunkStats.appCulled;
        counters->heldForReplacement = g_chunkStats.heldForReplacement;
        counters->segRefresh    = g_chunkStats.segRefresh;
        counters->worldspace    = g_worldspaceFormId;
        counters->loadedArea    = g_chunkStats.loadedArea;
        counters->loadedAreaCut = g_chunkStats.loadedAreaCut;
        counters->coverMode     = g_coverMode;
        counters->partialSeg    = g_chunkStats.partialSeg;
        counters->seeded        = g_lodSeeded.exchange(0, std::memory_order_relaxed);
        counters->destroyed     = g_lodDestroyed.exchange(0, std::memory_order_relaxed);
        counters->tracked       = g_lodChunkKeys.size();
    }
}
} // namespace

void SemanticCapture::TakeCellFlips(std::vector<CellFlipOut>& out, bool* reset,
                                    CellResidencyCounters* counters) {
    out.clear();
    std::lock_guard<PerfLog::TimedMutex> lock(g_drawableMutex);
    if (reset) *reset = g_cellFlipReset;
    g_cellFlipReset = false;
    out.reserve(g_cellFlips.size());
    for (const CellFlip& f : g_cellFlips) out.push_back({ f.key, f.hidden, f.frame });
    g_cellFlips.clear();
    if (counters) {
        counters->attached       = g_cellAttachedN;
        counters->detached       = g_cellDetachedN;
        counters->unknown        = g_cellUnknownN;
        counters->flips          = g_cellFlipCount.exchange(0, std::memory_order_relaxed);
        counters->worldRootKnown = g_cellContainer != 0;
    }
}


void SemanticCapture::DrainDirtyPoses(std::unordered_map<uint64_t, std::array<float, 12>>& out) {
    std::lock_guard<PerfLog::TimedMutex> lock(g_drawableMutex);
    for (const PassKey key : g_dirtyPoses) {
        auto it = g_drawableMap.find(key);
        if (it == g_drawableMap.end()) continue;  // evicted while queued
        DrawableState& state = it->second;
        state.poseDirty = false;
        std::array<float, 12> pose;
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 4; ++c) {
                pose[r * 4 + c] = state.liveWorldTransform[r][c];
            }
        }
        out.emplace(key, pose);
    }
    g_dirtyPoses.clear();
}

SemanticCapture::PerfCounters SemanticCapture::GetPerfCounters() {
    PerfCounters c;
    c.fires  = g_totalFires.load(std::memory_order_relaxed);
    c.fireNs = g_fireNs.load(std::memory_order_relaxed);
    c.ticks  = g_tickCount.load(std::memory_order_relaxed);
    c.tickNs = g_tickNs.load(std::memory_order_relaxed);
    return c;
}
