#include "raster_suppress.h"
#include "config.h"
#include "game_addresses.h"
#include "guest_menus.h"
#include "hook_chain_game.h"
#include "layout/render_target_manager.h"
#include "draw_capture.h"  // Hooked(): whether the draw counters measure anything
#include "interface3d_capture.h"
#include "present_hook.h"
#include "screen_menu_capture.h"
#include "window_manager.h"
#include "workshop_highlight.h"
#include "f4se/PluginAPI.h"  // _MESSAGE


#include <atomic>
#include <intrin.h>  // _ReturnAddress
#include <cstdio>
#include <cstring>
#include <windows.h>  // GetCurrentThreadId (census thread gate)

#pragma intrinsic(_ReturnAddress)

namespace RasterSuppress {

// All state is written on the game's render thread (OM binds, query scopes,
// draw calls are same-thread ordered -- the assumption DrawCapture's bind
// tracking already relies on); atomics make the reads safe from anywhere.
static std::atomic<ID3D11Texture2D*> g_uiRT{nullptr};
static std::atomic<ID3D11Texture2D*> g_backbuffer{nullptr};
static std::atomic<bool>             g_uiBound{false};
static std::atomic<bool>             g_backbufferBound{false};
// Frame's UI phase: set on the first UI-RT bind, cleared at Present unless
// the UI RT is still bound (sticky pure-UI menus). While true, everything
// forwards -- the engine's UI plumbing (glyph atlases, Scaleform filters,
// composite) runs through targets that are not the UI RT itself.
static std::atomic<bool>             g_uiPhase{false};
static std::atomic<int>              g_occlusionDepth{0};

// Scaleform HAL scene scope (see InstallScaleformHooks). Render thread.
static std::atomic<bool>             g_sfScope{false};
static std::atomic<uint64_t>         g_sfScenes{0};        // BeginScene calls (log)
static std::atomic<uint64_t>         g_sfForwarded{0};     // draws/dispatches forwarded by the scope
static std::atomic<uint64_t>         g_sfLeftOpen{0};      // scopes still open at Present

// Weak UI phase (RasterSuppressFailSafe, UI RT unknown): opened by a bind
// with the Scaleform target fingerprint (see NotifyFingerprintBind). Only
// draws with no depth buffer bound forward inside it, so a false match can
// let through full-screen post quads, never world geometry. Not carried
// across Present.
static std::atomic<bool>             g_weakUiPhase{false};
static std::atomic<uint64_t>         g_weakPhaseOpens{0};  // log

// Leak self-heal (see raster_suppress.h). Render thread writes.
static std::atomic<bool>             g_strict{false};      // UI phase: depth-less draws only
static std::atomic<ID3D11Texture2D*> g_relockHint{nullptr}; // present_hook holds the reference
static std::atomic<bool>             g_uiRtAdopted{false};  // g_uiRT is the adopted hint

static std::atomic<uint64_t> g_suppressed{0};
static std::atomic<uint64_t> g_forwardedUi{0};
static std::atomic<uint64_t> g_forwardedQuery{0};
static std::atomic<uint64_t> g_suppressedComposite{0};

void NotifyUiRT(ID3D11Texture2D* tex) {
    g_uiRtAdopted.store(false, std::memory_order_relaxed);
    g_uiRT.store(tex, std::memory_order_release);
}

void NotifyRelockHint(ID3D11Texture2D* tex) {
    ID3D11Texture2D* old = g_relockHint.exchange(tex, std::memory_order_acq_rel);
    // An adopted hint is about to lose its reference: follow the new hint
    // (or none) so suppression never compares against a freed texture.
    if (old != tex && g_uiRtAdopted.load(std::memory_order_relaxed) &&
        g_uiRT.load(std::memory_order_acquire) == old) {
        g_uiRT.store(tex, std::memory_order_release);
        if (!tex) g_uiRtAdopted.store(false, std::memory_order_relaxed);
    }
}

bool IsUiRT(ID3D11Texture2D* tex) {
    return tex && tex == g_uiRT.load(std::memory_order_acquire);
}

void NotifyBackbuffer(ID3D11Texture2D* tex) {
    g_backbuffer.store(tex, std::memory_order_release);
}

// Scene suppression armed (defined below, next to SceneSuppressionActive).
static bool Armed();
// Leak detection + self-heal, once per Present (defined below).
static void CheckLeak(const FrameStats& f);

// Statistics panel: closes the scene GPU-time bracket (defined below).
static void SceneTimingEnd();
static void PublishFrameStats();

void NotifyTargetBound(bool uiBound, bool backbufferBound) {
    g_uiBound.store(uiBound, std::memory_order_relaxed);
    g_backbufferBound.store(backbufferBound, std::memory_order_relaxed);
    if (uiBound) {
        // The scene is over once the UI phase opens: close the GPU bracket.
        if (!g_uiPhase.load(std::memory_order_relaxed)) SceneTimingEnd();
        g_uiPhase.store(true, std::memory_order_relaxed);
    }
}

void NotifyFrameEnd() {
    PublishFrameStats();
    // A Scaleform scene never spans Present; one still open means an EndScene
    // the hooks did not see. Close it so it cannot forward the next frame's
    // scene.
    if (g_sfScope.exchange(false, std::memory_order_relaxed)) {
        const uint64_t n = g_sfLeftOpen.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 8 || n % 1000 == 0) {
            _MESSAGE("FO4RemixPlugin: [RasterSuppress] Scaleform scene scope still open at "
                     "Present (%llu so far) -- closed", (unsigned long long)n);
        }
    }
    // Carry the phase across the boundary while the UI RT stays bound:
    // static popups/menus can go many frames without a single rebind, and
    // their glyph/filter updates must keep forwarding.
    g_uiPhase.store(g_uiBound.load(std::memory_order_relaxed),
                    std::memory_order_relaxed);
    g_weakUiPhase.store(false, std::memory_order_relaxed);
}

bool UiRtKnown() {
    return g_uiRT.load(std::memory_order_acquire) != nullptr;
}

bool WantsFingerprint() {
    return g_config.rasterSuppressFailSafe && g_config.suppressGameRaster &&
           g_uiRT.load(std::memory_order_acquire) == nullptr;
}

void NotifyFingerprintBind() {
    if (!g_weakUiPhase.exchange(true, std::memory_order_relaxed)) {
        g_weakPhaseOpens.fetch_add(1, std::memory_order_relaxed);
    }
}

// Only occlusion queries open a forward-scope: their results are derived
// from draws we would otherwise swallow, and a 0-samples answer reads as
// "occluded" to the engine. Timestamp/event/statistics queries measure the
// timeline itself and stay accurate without any draws.
static bool IsOcclusionQuery(ID3D11Asynchronous* async) {
    if (!async) return false;
    ID3D11Query* q = nullptr;
    if (FAILED(async->QueryInterface(__uuidof(ID3D11Query), (void**)&q)) || !q) {
        return false;
    }
    D3D11_QUERY_DESC desc = {};
    q->GetDesc(&desc);
    q->Release();
    return desc.Query == D3D11_QUERY_OCCLUSION ||
           desc.Query == D3D11_QUERY_OCCLUSION_PREDICATE;
}

void NotifyQueryBegin(ID3D11Asynchronous* async) {
    if (!g_config.suppressGameRaster) return;
    if (IsOcclusionQuery(async)) {
        g_occlusionDepth.fetch_add(1, std::memory_order_relaxed);
    }
}

void NotifyQueryEnd(ID3D11Asynchronous* async) {
    if (!g_config.suppressGameRaster) return;
    if (IsOcclusionQuery(async)) {
        // Floor at zero: an End without a seen Begin (hook installed
        // mid-scope) must not wedge the counter negative.
        int cur = g_occlusionDepth.load(std::memory_order_relaxed);
        while (cur > 0 &&
               !g_occlusionDepth.compare_exchange_weak(
                   cur, cur - 1, std::memory_order_relaxed)) {
        }
    }
}

// ---- Scaleform HAL scene scope (2026-10-11, see raster_suppress.h) ----
namespace {
using SfSceneFn = bool(__fastcall*)(void* hal);

struct SfHook {
    const char* name;
    GameAddr::Id id;           // prologue checked at startup (game_addresses.h)
    void*       detour;
    SfSceneFn   original;
    bool        hooked;
};

template <int N> bool __fastcall SfBeginDetour(void* hal);
template <int N> bool __fastcall SfEndDetour(void* hal);

// Fallout4.exe 1.11.191. Each is: push rbx / sub rsp,20h / mov rbx,rcx /
// call <base HAL::BeginScene|EndScene> / test al,al -- the call displacement
// is part of the bytes the startup address check compares, so a different
// build cannot match.
constexpr const char* kSfFeatureA = "[Performance] RasterSuppressFailSafe UI scope (Scaleform HAL A)";
constexpr const char* kSfFeatureB = "[Performance] RasterSuppressFailSafe UI scope (Scaleform HAL B)";

SfHook g_sfHooks[4] = {
    { "D3D1x HAL A BeginScene", GameAddr::ScaleformHalA_BeginScene,
      (void*)&SfBeginDetour<0>, nullptr, false },
    { "D3D1x HAL B BeginScene", GameAddr::ScaleformHalB_BeginScene,
      (void*)&SfBeginDetour<1>, nullptr, false },
    { "D3D1x HAL A EndScene", GameAddr::ScaleformHalA_EndScene,
      (void*)&SfEndDetour<2>, nullptr, false },
    { "D3D1x HAL B EndScene", GameAddr::ScaleformHalB_EndScene,
      (void*)&SfEndDetour<3>, nullptr, false },
};

// Per HAL class (A = 0, B = 1): both its BeginScene and EndScene are hooked.
// A detour of a class without its pair only calls through.
std::atomic<bool> g_sfPairOk[2] = {};

template <int N> bool __fastcall SfBeginDetour(void* hal) {
    if (!g_sfPairOk[N & 1].load(std::memory_order_relaxed)) return g_sfHooks[N].original(hal);
    // Open before the call: BeginScene sets up state only, but nothing the
    // HAL issues from here on is the world scene.
    g_sfScope.store(true, std::memory_order_relaxed);
    g_sfScenes.fetch_add(1, std::memory_order_relaxed);
    const bool ok = g_sfHooks[N].original(hal);
    if (!ok) g_sfScope.store(false, std::memory_order_relaxed);  // not in a frame: no scene
    return ok;
}

template <int N> bool __fastcall SfEndDetour(void* hal) {
    const bool ok = g_sfHooks[N].original(hal);
    if (!g_sfPairOk[N & 1].load(std::memory_order_relaxed)) return ok;
    g_sfScope.store(false, std::memory_order_relaxed);
    return ok;
}
}  // namespace

void InstallScaleformHooks() {
    static bool s_done = false;
    if (s_done) return;
    s_done = true;
    HMODULE hMod = GetModuleHandleA("Fallout4.exe");
    if (!hMod) {
        _MESSAGE("FO4RemixPlugin: [RasterSuppress] Fallout4.exe not found; no Scaleform scope");
        return;
    }
    // A Begin without its End (or the reverse) would leave the scope stuck
    // open or never open: each class's pair is checked before either is
    // hooked, and a pair that ends up half hooked stays pass-through.
    int ok = 0;
    for (int c = 0; c < 2; ++c) {
        SfHook* pair[2] = { &g_sfHooks[c], &g_sfHooks[c + 2] };
        const HookChain::Hook hooks[2] = {
            { "RasterSuppress", pair[0]->name, c == 0 ? kSfFeatureA : kSfFeatureB },
            { "RasterSuppress", pair[1]->name, c == 0 ? kSfFeatureA : kSfFeatureB },
        };
        bool usable = true;
        for (int k = 0; k < 2; ++k) {
            if (GameAddr::Addr(pair[k]->id)) continue;
            _MESSAGE("FO4RemixPlugin: [RasterSuppress] SKIP %s (RVA 0x%08X): failed the address check",
                     pair[k]->name, GameAddr::Rva(pair[k]->id));
            usable = false;
        }
        usable = usable && HookChain::Hookable(pair[0]->id, hooks[0]) && HookChain::Hookable(pair[1]->id, hooks[1]);
        for (int k = 0; usable && k < 2; ++k) {
            void* original = nullptr;
            if (!HookChain::HookEntry(pair[k]->id, pair[k]->detour, &original, hooks[k])) {
                _MESSAGE("FO4RemixPlugin: [RasterSuppress] hook FAILED for %s (RVA 0x%08X)", pair[k]->name,
                         GameAddr::Rva(pair[k]->id));
                break;
            }
            pair[k]->original = reinterpret_cast<SfSceneFn>(original);
            pair[k]->hooked = true;
            ++ok;
        }
        g_sfPairOk[c].store(pair[0]->hooked && pair[1]->hooked, std::memory_order_relaxed);
    }
    _MESSAGE("FO4RemixPlugin: [RasterSuppress] Scaleform scene scope hooks: %d/4 installed "
             "(HAL A %s, HAL B %s)", ok, g_sfPairOk[0].load() ? "ok" : "MISSING",
             g_sfPairOk[1].load() ? "ok" : "MISSING");
}

bool InScaleformScene() {
    return g_sfScope.load(std::memory_order_relaxed);
}

void LogPeriodic() {
    const uint64_t scenes = g_sfScenes.exchange(0, std::memory_order_relaxed);
    const uint64_t fwd = g_sfForwarded.exchange(0, std::memory_order_relaxed);
    const uint64_t weak = g_weakPhaseOpens.exchange(0, std::memory_order_relaxed);
    _MESSAGE("FO4RemixPlugin: [VRAM] raster suppress failSafe=%d armed=%d uiRT=%d gateRemix=%d | "
             "Scaleform scenes=%llu scopeForwarded=%llu leftOpenTotal=%llu | weakUiPhases=%llu "
             "(since last)",
             g_config.rasterSuppressFailSafe ? 1 : 0, Armed() ? 1 : 0,
             g_uiRT.load(std::memory_order_acquire) ? 1 : 0, WindowManager::RemixMode() ? 1 : 0,
             (unsigned long long)scenes, (unsigned long long)fwd,
             (unsigned long long)g_sfLeftOpen.load(std::memory_order_relaxed),
             (unsigned long long)weak);
}

// Whether scene suppression is armed. Old behaviour: the Remix output is
// visible and the UI RT is known. RasterSuppressFailSafe: also whenever the
// raster gate is in Remix mode, UI RT or not -- the UI then comes from the
// Scaleform scope and fingerprint binds, so the worst case of a missed UI
// signal is a missing HUD element, never the world raster. Never while the
// raster view is requested ([Window] RasterToggleHotkey): the game renders
// its full frame then.
static bool Armed() {
    if (!g_config.suppressGameRaster || !WindowManager::IsOutputVisible()) return false;
    if (WindowManager::RasterViewRequested()) return false;
    if (g_uiRT.load(std::memory_order_acquire)) return true;
    return g_config.rasterSuppressFailSafe && WindowManager::RemixMode();
}

bool SceneSuppressionActive() {
    return Armed();
}

static thread_local int t_pluginDrawDepth = 0;

bool InPluginDraw() { return t_pluginDrawDepth > 0; }
PluginDrawScope::PluginDrawScope() { ++t_pluginDrawDepth; }
PluginDrawScope::~PluginDrawScope() { --t_pluginDrawDepth; }

// ---- UI draw census state (see raster_suppress.h) ----
namespace {
struct CensusEntry {
    ID3D11Texture2D* tex = nullptr;   // identity only, no reference held
    uint32_t w = 0, h = 0, fmt = 0;
    uint32_t views = 0;
    uint32_t fwd = 0, supp = 0, clears = 0;
    bool     backbuffer = false;
    float    clr[4] = {};
};
constexpr int kCensusMax = 24;
std::atomic<int> g_censusFrames{0};
CensusEntry      g_census[kCensusMax];
int              g_censusCount = 0;
int              g_censusCur = -1;       // entry of the bound RT0, -1 = none
uint32_t         g_censusNoTarget[2] = {};  // draws with no RT0: fwd, supp
uint32_t         g_censusOverflow = 0;
// The census tables are plain arrays: only the thread that armed it (the
// render thread, in hkPresent) records, even if a hook fires elsewhere.
std::atomic<DWORD> g_censusThread{0};
// "Dump UI render targets": forward everything while armed, collect targets.
std::atomic<bool> g_censusForwardAll{false};
constexpr int     kDumpMax = 10;
ID3D11Texture2D*  g_dumpTargets[kDumpMax] = {};   // AddRef'd
int               g_dumpCount = 0;

void DumpCollect(ID3D11Texture2D* tex) {
    if (!tex || !g_censusForwardAll.load(std::memory_order_relaxed) || g_dumpCount >= kDumpMax) return;
    for (int i = 0; i < g_dumpCount; ++i) if (g_dumpTargets[i] == tex) return;
    if (tex == g_backbuffer.load(std::memory_order_acquire)) return;
    D3D11_TEXTURE2D_DESC d = {};
    tex->GetDesc(&d);
    const bool rgba8 = d.Format == DXGI_FORMAT_R8G8B8A8_UNORM || d.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
                       d.Format == DXGI_FORMAT_B8G8R8A8_UNORM || d.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
                       d.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS || d.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS;
    if (!rgba8 || d.Width < 256 || d.Height < 256 || d.SampleDesc.Count != 1) return;
    tex->AddRef();
    g_dumpTargets[g_dumpCount++] = tex;
}
bool CensusThread() {
    return GetCurrentThreadId() == g_censusThread.load(std::memory_order_relaxed);
}

int CensusFind(ID3D11Texture2D* tex, bool create) {
    for (int i = 0; i < g_censusCount; ++i) {
        if (g_census[i].tex == tex) return i;
    }
    if (!create) return -1;
    if (g_censusCount >= kCensusMax) { ++g_censusOverflow; return -1; }
    CensusEntry& e = g_census[g_censusCount];
    e = {};
    e.tex = tex;
    if (tex) {
        D3D11_TEXTURE2D_DESC d = {};
        tex->GetDesc(&d);
        e.w = d.Width; e.h = d.Height; e.fmt = (uint32_t)d.Format;
    }
    return g_censusCount++;
}
}  // namespace

bool CensusArmed() { return g_censusFrames.load(std::memory_order_relaxed) > 0; }

void CensusArm(int frames, bool dump) {
    for (int i = 0; i < g_dumpCount; ++i) { if (g_dumpTargets[i]) g_dumpTargets[i]->Release(); g_dumpTargets[i] = nullptr; }
    g_dumpCount = 0;
    g_censusForwardAll.store(dump && frames > 0, std::memory_order_relaxed);
    g_censusCount = 0;
    g_censusCur = -1;
    g_censusNoTarget[0] = g_censusNoTarget[1] = 0;
    g_censusOverflow = 0;
    g_censusThread.store(GetCurrentThreadId(), std::memory_order_relaxed);
    g_censusFrames.store(frames, std::memory_order_relaxed);
}

void CensusNoteBind(ID3D11Texture2D* tex, unsigned numViews, bool backbuffer) {
    if (t_pluginDrawDepth > 0 || !CensusThread()) return;
    if (!tex) { g_censusCur = -1; return; }
    g_censusCur = CensusFind(tex, true);
    if (numViews == 1) DumpCollect(tex);
    if (g_censusCur >= 0) {
        g_census[g_censusCur].views = numViews;
        g_census[g_censusCur].backbuffer |= backbuffer;
    }
}

void CensusNoteClear(ID3D11Texture2D* tex, const float color[4]) {
    if (t_pluginDrawDepth > 0 || !tex || !CensusThread()) return;
    DumpCollect(tex);
    const int i = CensusFind(tex, true);
    if (i < 0) return;
    ++g_census[i].clears;
    for (int c = 0; c < 4; ++c) g_census[i].clr[c] = color[c];
}

void CensusFrameEnd(uint64_t presentIdx, const char* header,
                    bool (*isLayer)(ID3D11Texture2D*)) {
    int left = g_censusFrames.load(std::memory_order_relaxed);
    if (left <= 0) return;
    _MESSAGE("FO4RemixPlugin: [UICensus] present=%llu %s | targets=%d overflow=%u "
             "noRT0 draws fwd=%u supp=%u | uiPhase=%d uiRT=%p",
             (unsigned long long)presentIdx, header ? header : "", g_censusCount,
             g_censusOverflow, g_censusNoTarget[0], g_censusNoTarget[1],
             g_uiPhase.load(std::memory_order_relaxed) ? 1 : 0,
             (void*)g_uiRT.load(std::memory_order_acquire));
    for (int i = 0; i < g_censusCount; ++i) {
        const CensusEntry& e = g_census[i];
        if (e.fwd == 0 && e.supp == 0 && e.clears == 0) continue;
        _MESSAGE("FO4RemixPlugin: [UICensus]   #%d rt=%p %ux%u fmt=%u views=%u draws fwd=%u "
                 "supp=%u clears=%u clr=(%.2f,%.2f,%.2f,%.2f)%s%s%s",
                 i, (void*)e.tex, e.w, e.h, e.fmt, e.views, e.fwd, e.supp, e.clears,
                 e.clr[0], e.clr[1], e.clr[2], e.clr[3],
                 e.backbuffer ? " BACKBUFFER" : "",
                 IsUiRT(e.tex) ? " uiRT" : "",
                 (isLayer && isLayer(e.tex)) ? " layer" : "");
    }
    // Next frame starts empty; the bound target carries over (no rebind).
    // Copied, not re-described: no reference is held, so GetDesc on it here
    // could touch a released texture.
    const bool carry = g_censusCur >= 0;
    CensusEntry cur = carry ? g_census[g_censusCur] : CensusEntry{};
    g_censusCount = 0;
    g_censusCur = -1;
    g_censusNoTarget[0] = g_censusNoTarget[1] = 0;
    g_censusOverflow = 0;
    g_censusFrames.store(left - 1, std::memory_order_relaxed);
    if (left - 1 <= 0) g_censusForwardAll.store(false, std::memory_order_relaxed);
    if (left - 1 > 0 && carry) {
        cur.fwd = cur.supp = cur.clears = 0;
        g_census[0] = cur;
        g_censusCount = 1;
        g_censusCur = 0;
    }
}

int CensusTakeDumpTargets(ID3D11Texture2D** out, int maxCount) {
    int n = 0;
    for (int i = 0; i < g_dumpCount; ++i) {
        if (n < maxCount && out) out[n++] = g_dumpTargets[i];
        else if (g_dumpTargets[i]) g_dumpTargets[i]->Release();
        g_dumpTargets[i] = nullptr;
    }
    g_dumpCount = 0;
    return n;
}

// ---- Face-customization targets are never suppressed (2026-09-28) ----
// NPCs without baked FaceGen files get their face textures composited at
// runtime: BSFaceCustomizationShader draws into render targets 0x10/0x11/0x12
// (diffuse / normals / smoothspec), the finish (0x1406F3DF0) GenerateMips
// them and CopyResource's them into the NiTextures "FaceCustomizationDiffuse"
// etc. Those composite draws are ordinary scene-phase draws, so
// SuppressGameRaster swallowed them: the targets kept their clear, and every
// runtime face reached Remix as an empty (black diffuse, zero normal) texture
// -- the black/navy faces (Lucy Abernathy, Nick, generated settlers) while
// baked-face NPCs (FaceCustomization\*.dds files) were fine. Any draw while
// one of the three targets is bound is now forwarded.
//
// Fallout4.exe 1.11.191: the finish calls 0x14183A650 with rcx = the target
// manager singleton (RVA 0x2F42710), which maps the target id through its
// uint32 table at +0xDF4 (+0xDC4 before Next-Gen) and tail-calls 0x1418225E0
// with the renderer data (RVA 0x3A0F400); that reads the target's
// ID3D11Texture2D* at +0xA68 + slot * 0x30 (GetDesc'd there as the copy
// source).
static constexpr uintptr_t kTargetTextureOff   = Layout::RenderTargetManager::kTextureBase;
static constexpr uintptr_t kTargetStride       = Layout::RenderTargetManager::kTargetStride;
static constexpr uint32_t  kFaceCustTargetFirst = 0x10;
static constexpr uint32_t  kFaceCustTargetCount = 3;

static std::atomic<bool>     g_faceCustBound{false};
static std::atomic<uint64_t> g_forwardedFaceCust{0};

static bool ReadFaceCustTargets(ID3D11Texture2D** out) {
    const uintptr_t owner = GameAddr::Addr(GameAddr::RenderTargetSlotOwner);
    const uintptr_t mgr   = GameAddr::Addr(GameAddr::RenderTargetManager);
    if (!owner || !mgr) return false;
    const uintptr_t slotTable = owner + Layout::RenderTargetManager::SlotTable();
    __try {
        for (uint32_t i = 0; i < kFaceCustTargetCount; ++i) {
            const uint32_t slot = *reinterpret_cast<const uint32_t*>(
                slotTable + (kFaceCustTargetFirst + i) * 4);
            out[i] = slot < 0x100
                ? *reinterpret_cast<ID3D11Texture2D* const*>(
                      mgr + kTargetTextureOff + (uintptr_t)slot * kTargetStride)
                : nullptr;
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void NotifyRenderTargets(UINT numViews, ID3D11RenderTargetView* const* rtvs) {
    WorkshopHighlight::NotifyRenderTargets(numViews, rtvs);
    if (!g_config.suppressGameRaster) {
        g_faceCustBound.store(false, std::memory_order_relaxed);
        return;
    }
    bool bound = false;
    ID3D11Texture2D* targets[kFaceCustTargetCount] = {};
    if (rtvs && numViews > 0 && numViews <= D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT &&
        ReadFaceCustTargets(targets)) {
        for (UINT i = 0; i < numViews && !bound; ++i) {
            if (!rtvs[i]) continue;
            ID3D11Resource* res = nullptr;
            rtvs[i]->GetResource(&res);
            if (!res) continue;
            for (uint32_t k = 0; k < kFaceCustTargetCount; ++k) {
                if (targets[k] && static_cast<void*>(res) == static_cast<void*>(targets[k])) {
                    bound = true;
                    break;
                }
            }
            res->Release();
        }
    }
    const bool was = g_faceCustBound.exchange(bound, std::memory_order_relaxed);
    if (bound && !was) {
        static std::atomic<int> sLogs{0};
        if (sLogs.fetch_add(1, std::memory_order_relaxed) < 8) {
            _MESSAGE("FO4RemixPlugin: [RasterSuppress] face-customization target bound -- "
                     "forwarding its composite draws (runtime FaceGen textures)");
        }
    }
}

bool FaceCustomizationTargetBound() {
    return g_faceCustBound.load(std::memory_order_relaxed);
}

// ---- Measured raster activity (Statistics panel, 2026-09-28) ----
// Per-frame counters of what the hooks FORWARDED or swallowed, drained into
// g_lastFrame at every Present. Unlike g_suppressed & co. (only counted
// while suppression is on, drained by the [VRAM] log) these count on every
// path, so a raster that runs because a setting is off -- or because a gate
// is dormant -- shows up. One relaxed RMW per draw.
namespace {
std::atomic<uint32_t> g_fSceneExec{0}, g_fSceneSupp{0}, g_fUiExec{0}, g_fExceptExec{0};
std::atomic<uint32_t> g_fCompositeExec{0}, g_fCompositeSupp{0};
std::atomic<uint32_t> g_fDispExec{0}, g_fDispSupp{0}, g_fDispUi{0};
std::atomic<uint32_t> g_fDepthExec{0}, g_fUiDepthExec{0};
std::atomic<bool>     g_depthBound{false};
std::atomic<bool>     g_computeHooked{false};
FrameStats            g_lastFrame;  // render thread (NotifyFrameEnd / LastFrameStats)

// Scene GPU time: a TIMESTAMP pair on the immediate context around the
// frame's executed scene draws -- opened just before the first one, closed
// when the UI phase opens (or at Present). Only issued on the render thread
// and only when a scene draw actually executes, so a suppressed raster costs
// nothing here. Results are read back non-blocking a few frames later.
struct TsSet {
    ID3D11Query* disjoint = nullptr;
    ID3D11Query* t0 = nullptr;
    ID3D11Query* t1 = nullptr;
    bool     pending = false;
    uint32_t age = 0;
};
constexpr int kTsSets = 4;
TsSet                 g_ts[kTsSets];
int                   g_tsNext = 0;
int                   g_tsOpen = -1;
bool                  g_tsCreateTried = false;
bool                  g_tsOk = false;
ID3D11DeviceContext*  g_tsCtx = nullptr;   // immediate context, AddRef'd
ID3D11Device*         g_gameDevice = nullptr;  // its device, never released
std::atomic<DWORD>    g_renderThread{0};
std::atomic<bool>     g_tsBeganThisFrame{false};
float                 g_sceneGpuMs = -1.0f;
uint32_t              g_tsFramesSinceResult = 0;

bool OnRenderThread() {
    const DWORD t = g_renderThread.load(std::memory_order_relaxed);
    return t != 0 && t == GetCurrentThreadId();
}

bool TsCreate() {
    if (g_tsCreateTried) return g_tsOk;
    g_tsCreateTried = true;
    if (!g_tsCtx) return false;
    ID3D11Device* dev = nullptr;
    g_tsCtx->GetDevice(&dev);
    if (!dev) return false;
    bool ok = true;
    for (TsSet& s : g_ts) {
        D3D11_QUERY_DESC dj = { D3D11_QUERY_TIMESTAMP_DISJOINT, 0 };
        D3D11_QUERY_DESC ts = { D3D11_QUERY_TIMESTAMP, 0 };
        ok = ok && SUCCEEDED(dev->CreateQuery(&dj, &s.disjoint)) &&
             SUCCEEDED(dev->CreateQuery(&ts, &s.t0)) && SUCCEEDED(dev->CreateQuery(&ts, &s.t1));
    }
    dev->Release();
    g_tsOk = ok;
    _MESSAGE("FO4RemixPlugin: [RasterStat] scene GPU timing %s", ok ? "ready" : "unavailable (CreateQuery failed)");
    return ok;
}

void SceneTimingBegin() {
    if (g_tsBeganThisFrame.load(std::memory_order_relaxed) || !OnRenderThread()) return;
    g_tsBeganThisFrame.store(true, std::memory_order_relaxed);
    if (!g_config.statsPanel || !g_config.statsRasterGpuTiming || !TsCreate()) return;
    TsSet& s = g_ts[g_tsNext];
    if (s.pending) return;  // ring full: skip this frame
    g_tsCtx->Begin(s.disjoint);
    g_tsCtx->End(s.t0);
    g_tsOpen = g_tsNext;
}

void PollSceneTiming() {
    bool any = false;
    for (TsSet& s : g_ts) {
        if (!s.pending) continue;
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj = {};
        UINT64 a = 0, b = 0;
        if (g_tsCtx->GetData(s.disjoint, &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
            g_tsCtx->GetData(s.t0, &a, sizeof(a), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
            g_tsCtx->GetData(s.t1, &b, sizeof(b), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK) {
            s.pending = false;
            if (!dj.Disjoint && dj.Frequency > 0 && b >= a) {
                g_sceneGpuMs = (float)((double)(b - a) * 1000.0 / (double)dj.Frequency);
                any = true;
            }
        } else if (++s.age > 120) {
            s.pending = false;  // never resolved: recycle (Begin restarts a query)
        }
    }
    if (any) g_tsFramesSinceResult = 0;
    else if (++g_tsFramesSinceResult > 60) g_sceneGpuMs = -1.0f;  // no scene raster lately
}

void CountDraw(bool suppressed) {
    if (t_pluginDrawDepth > 0) return;
    ID3D11Texture2D* bb = g_backbuffer.load(std::memory_order_acquire);
    const bool composite = bb && g_backbufferBound.load(std::memory_order_relaxed) &&
                           bb != g_uiRT.load(std::memory_order_acquire);
    if (suppressed) {
        (composite ? g_fCompositeSupp : g_fSceneSupp).fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (GuestMenus::InPresent() || GuestMenus::GuestDrawRuns()) {  // another mod's own work
        g_fExceptExec.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (composite) { g_fCompositeExec.fetch_add(1, std::memory_order_relaxed); return; }
    // Scaleform draws are UI by construction (they may bind a stencil buffer
    // for masks, so they never count as depth draws).
    if (g_config.rasterSuppressFailSafe && g_sfScope.load(std::memory_order_relaxed)) {
        g_fUiExec.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    // Phase-independent cross-check: world geometry and shadows draw with a
    // depth buffer, Scaleform does not. Catches a scene that executes inside
    // a UI phase that never closed (sticky UI-RT bind). Exceptions (occlusion
    // proxies draw with depth) are left out.
    if (g_uiPhase.load(std::memory_order_relaxed)) {
        g_fUiExec.fetch_add(1, std::memory_order_relaxed);
        if (g_depthBound.load(std::memory_order_relaxed)) {
            g_fDepthExec.fetch_add(1, std::memory_order_relaxed);
            g_fUiDepthExec.fetch_add(1, std::memory_order_relaxed);
        }
        return;
    }
    if (g_config.rasterSuppressFailSafe && g_weakUiPhase.load(std::memory_order_relaxed) &&
        !g_depthBound.load(std::memory_order_relaxed)) {
        g_fUiExec.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (g_occlusionDepth.load(std::memory_order_relaxed) > 0 ||
        g_faceCustBound.load(std::memory_order_relaxed) ||
        WorkshopHighlight::MaskBound() ||
        g_censusForwardAll.load(std::memory_order_relaxed) ||
        Interface3DCapture::RedirectActive() ||
        ScreenMenuCapture::RedirectActive()) {
        g_fExceptExec.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    g_fSceneExec.fetch_add(1, std::memory_order_relaxed);
    if (g_depthBound.load(std::memory_order_relaxed)) g_fDepthExec.fetch_add(1, std::memory_order_relaxed);
    SceneTimingBegin();
}

void CountDispatch(bool suppressed) {
    if (t_pluginDrawDepth > 0) return;
    if (suppressed) g_fDispSupp.fetch_add(1, std::memory_order_relaxed);
    else if (g_uiPhase.load(std::memory_order_relaxed) ||
             (g_config.rasterSuppressFailSafe && g_sfScope.load(std::memory_order_relaxed)))
        g_fDispUi.fetch_add(1, std::memory_order_relaxed);
    else g_fDispExec.fetch_add(1, std::memory_order_relaxed);
}
}  // namespace

static void SceneTimingEnd() {
    if (g_tsOpen < 0 || !OnRenderThread()) return;
    TsSet& s = g_ts[g_tsOpen];
    g_tsCtx->End(s.t1);
    g_tsCtx->End(s.disjoint);
    s.pending = true;
    s.age = 0;
    g_tsOpen = -1;
    g_tsNext = (g_tsNext + 1) % kTsSets;
}

static void PublishFrameStats() {
    // Present runs on the render thread: it owns the timing queries.
    g_renderThread.store(GetCurrentThreadId(), std::memory_order_relaxed);
    SceneTimingEnd();  // a frame without a UI phase closes here
    if (g_tsOk) PollSceneTiming();
    g_tsBeganThisFrame.store(false, std::memory_order_relaxed);

    FrameStats f;
    f.sceneExecuted       = g_fSceneExec.exchange(0, std::memory_order_relaxed);
    f.sceneSuppressed     = g_fSceneSupp.exchange(0, std::memory_order_relaxed);
    f.uiExecuted          = g_fUiExec.exchange(0, std::memory_order_relaxed);
    f.exceptionExecuted   = g_fExceptExec.exchange(0, std::memory_order_relaxed);
    f.compositeExecuted   = g_fCompositeExec.exchange(0, std::memory_order_relaxed);
    f.compositeSuppressed = g_fCompositeSupp.exchange(0, std::memory_order_relaxed);
    f.dispatchExecuted    = g_fDispExec.exchange(0, std::memory_order_relaxed);
    f.dispatchSuppressed  = g_fDispSupp.exchange(0, std::memory_order_relaxed);
    f.dispatchUi          = g_fDispUi.exchange(0, std::memory_order_relaxed);
    f.depthExecuted       = g_fDepthExec.exchange(0, std::memory_order_relaxed);
    f.uiDepthExecuted     = g_fUiDepthExec.exchange(0, std::memory_order_relaxed);
    f.sceneGpuMs          = g_sceneGpuMs;
    f.drawHooks           = DrawCapture::Hooked();
    f.computeHooks        = g_computeHooked.load(std::memory_order_relaxed);
    f.uiRtKnown           = g_uiRT.load(std::memory_order_acquire) != nullptr;
    g_lastFrame = f;

    // Fail-safe arming without a UI RT: say so on every change, so a log
    // shows when the UI is coming from the Scaleform scope / fingerprint
    // binds alone (the case that used to be "suppression DORMANT").
    static bool s_noUiArmed = false;
    static uint32_t s_noUiLogs = 0;
    const bool noUiArmed = g_config.rasterSuppressFailSafe && !f.uiRtKnown && Armed();
    if (noUiArmed != s_noUiArmed) {
        s_noUiArmed = noUiArmed;
        if (++s_noUiLogs <= 200) {
            _MESSAGE("FO4RemixPlugin: [RasterSuppress] %s",
                     noUiArmed ? "armed by the Remix gate with no UI RT known: scene suppressed, "
                                 "UI from the Scaleform scope + fingerprint binds"
                               : "no longer armed without a UI RT (UI RT known or gate left Remix)");
        }
    }

    CheckLeak(f);
}

// ---- Leak detection + self-heal (2026-10-11, see raster_suppress.h) ----
// Runs once per Present. Cost: a few loads and compares.
static void CheckLeak(const FrameStats& f) {
    constexpr uint32_t kLeakSceneDraws   = 64;   // per frame, outside any UI signal
    constexpr uint32_t kLeakUiDepthDraws = 256;  // per frame, depth draws in a UI phase
    constexpr uint32_t kLeakFrames       = 30;   // consecutive frames before acting
    static uint32_t s_leakFrames = 0;
    static int      s_stage = 0;          // 0 none, 1 adopted hint, 2 strict
    static bool     s_leaking = false;    // a LEAK line went out and the leak has not stopped
    static uint64_t s_frame = 0;
    static uint64_t s_lastLog = 0;
    ++s_frame;

    // The raster view's handover renders the game's frame under the Remix
    // output on purpose; it is not a leak.
    const bool latched = g_config.suppressGameRaster && f.drawHooks &&
                         WindowManager::IsOutputVisible() && WindowManager::RemixMode() &&
                         !WindowManager::RasterViewRequested();
    if (!latched) {
        if (s_stage != 0 || g_strict.load(std::memory_order_relaxed)) {
            _MESSAGE("FO4RemixPlugin: [RasterSuppress] self-heal cleared (gate left Remix mode or raster view%s)",
                     g_strict.load(std::memory_order_relaxed) ? "; strict mode off" : "");
        }
        g_strict.store(false, std::memory_order_relaxed);
        s_stage = 0;
        s_leakFrames = 0;
        s_leaking = false;
        return;
    }

    const bool leakNow = f.sceneExecuted > kLeakSceneDraws || f.uiDepthExecuted > kLeakUiDepthDraws;
    if (!leakNow) {
        if (s_leaking) {
            _MESSAGE("FO4RemixPlugin: [RasterSuppress] leak stopped (stage=%s): scene=%u "
                     "uiPhaseDepth=%u draws this frame",
                     s_stage == 2 ? "strict" : s_stage == 1 ? "adopted UI RT" : "none",
                     f.sceneExecuted, f.uiDepthExecuted);
            s_leaking = false;
        }
        s_leakFrames = 0;
        return;
    }
    if (++s_leakFrames < kLeakFrames) return;
    s_leakFrames = 0;

    char skips[128];
    snprintf(skips, sizeof(skips), "GameSide skips active=%d (sun=%d local=%d godrays=%d)",
             Armed() ? 1 : 0, g_config.gameSideSkipSunShadows ? 1 : 0,
             g_config.gameSideSkipLocalShadows ? 1 : 0, g_config.gameSideSkipGodraysApply ? 1 : 0);
    ID3D11Texture2D* uiRT = g_uiRT.load(std::memory_order_acquire);
    ID3D11Texture2D* hint = g_relockHint.load(std::memory_order_acquire);
    const char* action = nullptr;
    char adopted[96] = "";
    const int prevStage = s_stage;
    // A UI RT that is the backbuffer outside the main menu keeps the UI
    // phase open through Present. The lock is dropped and detection runs
    // again, at most once per kRedetectFrames.
    constexpr uint64_t kRedetectFrames = 600;
    static uint64_t s_lastRedetect = 0;
    if (uiRT && uiRT == g_backbuffer.load(std::memory_order_acquire) &&
        !PresentHook::BackbufferMayBeUiRT() &&
        (s_lastRedetect == 0 || s_frame - s_lastRedetect >= kRedetectFrames)) {
        s_lastRedetect = s_frame;
        _MESSAGE("FO4RemixPlugin: [UIRT] locked target is the backbuffer outside the main menu: "
                 "re-detecting (scene=%u uiPhaseDepth=%u draws/frame)",
                 f.sceneExecuted, f.uiDepthExecuted);
        PresentHook::RequestUiRedetectBackbuffer();
        return;
    }
    if (!g_config.rasterSuppressFailSafe) {
        action = "not healed (RasterSuppressFailSafe=0)";
    } else if (s_stage == 0 && !uiRT && hint) {
        g_uiRtAdopted.store(true, std::memory_order_relaxed);
        g_uiRT.store(hint, std::memory_order_release);
        s_stage = 1;
        snprintf(adopted, sizeof(adopted), "self-heal: suppression keys on the previous gameplay UI RT %p",
                 (void*)hint);
        action = adopted;
    } else if (s_stage < 2) {
        g_strict.store(true, std::memory_order_relaxed);
        s_stage = 2;
        action = "self-heal: STRICT mode (UI phase forwards depth-less draws only) until the gate leaves Remix";
    } else {
        action = "persists in strict mode (exceptions or unarmed path; see the counters)";
    }
    // One line per stage; a leak that stays in the same stage repeats every
    // ~3600 frames.
    if (s_stage != prevStage || !s_leaking || s_frame - s_lastLog >= 3600) {
        _MESSAGE("FO4RemixPlugin: [RasterSuppress] LEAK: game raster executing under Remix for %u "
                 "frames: scene=%u uiPhaseDepth=%u draws/frame (sceneGpu=%.2f ms) | uiRT=%d hint=%d "
                 "armed=%d failSafe=%d -> %s | %s",
                 kLeakFrames, f.sceneExecuted, f.uiDepthExecuted, f.sceneGpuMs, uiRT ? 1 : 0,
                 hint ? 1 : 0, Armed() ? 1 : 0, g_config.rasterSuppressFailSafe ? 1 : 0, action, skips);
        s_lastLog = s_frame;
    }
    s_leaking = true;
}

FrameStats LastFrameStats() {
    return g_lastFrame;
}

void NotifyDepthBound(bool bound) {
    if (t_pluginDrawDepth > 0) return;
    g_depthBound.store(bound, std::memory_order_relaxed);
}

static bool ShouldSuppressImpl();

bool ShouldSuppress() {
    if (t_pluginDrawDepth == 0 && ScreenMenuCapture::RedirectActive()) {
        ScreenMenuCapture::NoteDraw();  // [ScreenMenu] the capture target got a draw
    }
    const bool r = ShouldSuppressImpl();
    CountDraw(r);
    if (g_censusFrames.load(std::memory_order_relaxed) > 0 && t_pluginDrawDepth == 0 &&
        CensusThread()) {
        if (g_censusCur >= 0) {
            if (r) ++g_census[g_censusCur].supp; else ++g_census[g_censusCur].fwd;
        } else {
            ++g_censusNoTarget[r ? 1 : 0];
        }
    }
    return r;
}

static bool ShouldSuppressImpl() {
    if (!g_config.suppressGameRaster) return false;
    // "Dump UI render targets" frame: the game's full raster runs.
    if (g_censusForwardAll.load(std::memory_order_relaxed)) return false;
    if (t_pluginDrawDepth > 0) return false;  // the plugin's own GPU work
    if (GuestMenus::InPresent() || GuestMenus::GuestDrawRuns()) return false;  // another program's or mod's own work
    // Captured Interface3D main-screen pass (Power Armor HUD): its draws land
    // in the capture target, which becomes a UI layer.
    if (Interface3DCapture::RedirectActive()) return false;
    // Screen-space menu pass redirected off the backbuffer (mouse cursor):
    // its draws land in the capture target, the topmost UI layer.
    if (ScreenMenuCapture::RedirectActive()) return false;
    // Runtime FaceGen composite: its output becomes NPC face textures.
    if (g_faceCustBound.load(std::memory_order_relaxed)) {
        g_forwardedFaceCust.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    // The workshop highlight's helper target: the game's highlight pass, which
    // the plugin captures, reads it.
    if (WorkshopHighlight::MaskBound()) return false;
    // Old behaviour: dormant until the UI RT is known (suppressing before
    // detection would leave no readable UI during boot, and detection needs
    // a few drawn+cleared frames to lock). That dormancy is what let the
    // whole world raster run under the path tracer after a load with the
    // HUD hidden (2026-10-11). RasterSuppressFailSafe also arms on the
    // raster gate's Remix mode, which boot, the main menu and loading
    // screens never reach, so they render exactly as before.
    if (!Armed()) return false;
    // Final composite onto the swapchain backbuffer. Checked BEFORE the UI
    // phase, because the composite happens inside it -- it is the last thing
    // the UI phase exists to forward. With the Remix output a child window
    // over the whole client area, that backbuffer is never seen, and the HUD
    // overlay takes its UI straight from the UI render target, which the UI
    // phase still forwards. So the composite is pure waste: full-screen
    // blended quads every frame into a surface nobody reads.
    //
    // The engine does read it back for save thumbnails, which is why this is
    // its own key rather than folded into SuppressGameRaster -- set
    // SuppressBackbufferComposite=0 if thumbnails matter more.
    // Not when the backbuffer IS the UI RT: the main menu draws its UI
    // straight into it (run 37: menu UI suppressed once effects made the
    // Remix output visible there).
    if (g_config.suppressBackbufferComposite &&
        g_backbuffer.load(std::memory_order_acquire) &&
        g_backbufferBound.load(std::memory_order_relaxed) &&
        g_backbuffer.load(std::memory_order_acquire) != g_uiRT.load(std::memory_order_acquire)) {
        g_suppressedComposite.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    // Scaleform HAL scene scope: UI by construction, no detection needed.
    if (g_config.rasterSuppressFailSafe && g_sfScope.load(std::memory_order_relaxed)) {
        g_sfForwarded.fetch_add(1, std::memory_order_relaxed);
        g_forwardedUi.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    // uiPhase subsumes uiBound (a UI bind opens the phase); checking the
    // phase alone keeps the per-draw fast path to two relaxed loads.
    // Strict mode (leak self-heal): the phase forwards depth-less draws only.
    if (g_uiPhase.load(std::memory_order_relaxed) &&
        !(g_strict.load(std::memory_order_relaxed) && g_depthBound.load(std::memory_order_relaxed))) {
        g_forwardedUi.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    // Weak UI phase (UI RT unknown): depth-less draws only.
    if (g_config.rasterSuppressFailSafe && g_weakUiPhase.load(std::memory_order_relaxed) &&
        !g_depthBound.load(std::memory_order_relaxed)) {
        g_forwardedUi.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (g_occlusionDepth.load(std::memory_order_relaxed) > 0) {
        g_forwardedQuery.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    g_suppressed.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void ConsumeStats(uint64_t* suppressed, uint64_t* forwardedUi,
                  uint64_t* forwardedQuery, uint64_t* suppressedComposite) {
    if (suppressed)     *suppressed     = g_suppressed.exchange(0, std::memory_order_relaxed);
    if (forwardedUi)    *forwardedUi    = g_forwardedUi.exchange(0, std::memory_order_relaxed);
    if (forwardedQuery) *forwardedQuery = g_forwardedQuery.exchange(0, std::memory_order_relaxed);
    if (suppressedComposite) {
        *suppressedComposite = g_suppressedComposite.exchange(0, std::memory_order_relaxed);
    }
}

// ---- Compute, direct UAV-variant binds, command lists (2026-09-22) ----

static std::atomic<uint64_t> g_dispatchSuppressed{0};
static std::atomic<uint64_t> g_dispatchForwarded{0};
static std::atomic<uint64_t> g_commandLists{0};
static std::atomic<uint64_t> g_directUavRtvBinds{0};
static thread_local int      t_omSetDepth = 0;

typedef void (STDMETHODCALLTYPE* PFN_Dispatch)(ID3D11DeviceContext*, UINT, UINT, UINT);
typedef void (STDMETHODCALLTYPE* PFN_DispatchIndirect)(ID3D11DeviceContext*, ID3D11Buffer*, UINT);
typedef void (STDMETHODCALLTYPE* PFN_ExecuteCommandList)(ID3D11DeviceContext*, ID3D11CommandList*, BOOL);
typedef void (STDMETHODCALLTYPE* PFN_OMSetRTsAndUAVs)(
    ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*,
    UINT, UINT, ID3D11UnorderedAccessView* const*, const UINT*);

static PFN_Dispatch           g_originalDispatch = nullptr;
static PFN_DispatchIndirect   g_originalDispatchIndirect = nullptr;
static PFN_ExecuteCommandList g_originalExecuteCommandList = nullptr;
static PFN_OMSetRTsAndUAVs    g_originalOMSetRTsAndUAVs = nullptr;

// Same gates as ShouldSuppress for draws, minus the backbuffer composite
// (compute does not write the bound render target).
static bool ShouldSuppressCompute(ID3D11DeviceContext* ctx, void* caller) {
    if (!g_config.suppressGameRaster || !g_config.suppressGameCompute || OtherDevice(ctx)) return false;
    if (g_censusForwardAll.load(std::memory_order_relaxed)) return false;  // UI dump frame
    if (t_pluginDrawDepth > 0 || GuestMenus::InPresent()) return false;
    if (g_faceCustBound.load(std::memory_order_relaxed)) return false;
    if (!Armed()) return false;
    // The weak UI phase does not forward compute: Scaleform does not use it.
    // Neither does the UI phase in strict mode.
    if ((g_uiPhase.load(std::memory_order_relaxed) && !g_strict.load(std::memory_order_relaxed)) ||
        (g_config.rasterSuppressFailSafe && g_sfScope.load(std::memory_order_relaxed)) ||
        g_occlusionDepth.load(std::memory_order_relaxed) > 0 || GuestMenus::FromGuest(ctx, caller)) {
        g_dispatchForwarded.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    g_dispatchSuppressed.fetch_add(1, std::memory_order_relaxed);
    return true;
}

static void STDMETHODCALLTYPE hkDispatch(ID3D11DeviceContext* ctx, UINT x, UINT y, UINT z) {
    const bool suppress = ShouldSuppressCompute(ctx, _ReturnAddress());
    CountDispatch(suppress);
    if (suppress) return;
    g_originalDispatch(ctx, x, y, z);
}

static void STDMETHODCALLTYPE hkDispatchIndirect(ID3D11DeviceContext* ctx,
                                                 ID3D11Buffer* args, UINT offset) {
    const bool suppress = ShouldSuppressCompute(ctx, _ReturnAddress());
    CountDispatch(suppress);
    if (suppress) return;
    g_originalDispatchIndirect(ctx, args, offset);
}

static void STDMETHODCALLTYPE hkExecuteCommandList(ID3D11DeviceContext* ctx,
                                                   ID3D11CommandList* list, BOOL restore) {
    g_commandLists.fetch_add(1, std::memory_order_relaxed);
    g_originalExecuteCommandList(ctx, list, restore);
}

static bool ViewIsTexture(ID3D11View* view, ID3D11Texture2D* tex) {
    if (!view || !tex) return false;
    ID3D11Resource* res = nullptr;
    view->GetResource(&res);
    const bool same = res && static_cast<void*>(res) == static_cast<void*>(tex);
    if (res) res->Release();
    return same;
}

// A direct call (not dxvk's own forward from OMSetRenderTargets) that binds
// render targets: update the UI / backbuffer tracking the draw gates read.
// Multi-layer UI targets are only known to present_hook, so a layer bound
// this way does not open the UI phase; the log counter shows whether the
// engine uses this path at all.
static void STDMETHODCALLTYPE hkOMSetRTsAndUAVs(
    ID3D11DeviceContext* ctx, UINT numRTVs, ID3D11RenderTargetView* const* rtvs,
    ID3D11DepthStencilView* dsv, UINT uavStart, UINT numUAVs,
    ID3D11UnorderedAccessView* const* uavs, const UINT* counts)
{
    if (t_omSetDepth == 0 && t_pluginDrawDepth == 0 &&
        numRTVs != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL && !OtherDevice(ctx)) {
        g_directUavRtvBinds.fetch_add(1, std::memory_order_relaxed);
        ID3D11Texture2D* ui = g_uiRT.load(std::memory_order_acquire);
        ID3D11Texture2D* bb = g_backbuffer.load(std::memory_order_acquire);
        bool uiBound = false, bbBound = false;
        for (UINT i = 0; rtvs && i < numRTVs; ++i) {
            if (!rtvs[i]) continue;
            if (numRTVs == 1 && ViewIsTexture(rtvs[i], ui)) uiBound = true;
            if (ViewIsTexture(rtvs[i], bb)) bbBound = true;
        }
        NotifyTargetBound(uiBound, bbBound);
        NotifyDepthBound(dsv != nullptr);
        NotifyRenderTargets(numRTVs, rtvs);
        if (CensusArmed()) {
            ID3D11Texture2D* t0 = nullptr;
            if (rtvs && numRTVs > 0 && rtvs[0]) {
                ID3D11Resource* res = nullptr;
                rtvs[0]->GetResource(&res);
                if (res) {
                    res->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&t0);
                    res->Release();
                }
            }
            CensusNoteBind(t0, numRTVs, bbBound);
            if (t0) t0->Release();
        }
    }
    g_originalOMSetRTsAndUAVs(ctx, numRTVs, rtvs, dsv, uavStart, numUAVs, uavs, counts);
}

void EnterOmSetRenderTargets() { ++t_omSetDepth; }
void LeaveOmSetRenderTargets() { --t_omSetDepth; }

ID3D11DeviceContext* GameContext() { return g_tsCtx; }

bool OtherDevice(ID3D11DeviceContext* ctx) {
    if (ctx == g_tsCtx || !g_gameDevice || !ctx) return false;
    ID3D11Device* device = nullptr;
    ctx->GetDevice(&device);
    const bool other = device && device != g_gameDevice;
    if (device) device->Release();
    return other;
}

void InstallContextHooks(ID3D11DeviceContext* ctx) {
    static bool s_installed = false;
    if (s_installed || !ctx) return;
    s_installed = true;
    ctx->GetDevice(&g_gameDevice);
    // Statistics panel: the scene GPU-time queries go on this (immediate) context.
    ctx->AddRef();
    g_tsCtx = ctx;
    void** vtbl = *reinterpret_cast<void***>(ctx);
    struct Hook { int slot; void* detour; void** original; const char* name; const char* feature; };
    const Hook hooks[] = {
        { 34, (void*)&hkOMSetRTsAndUAVs,    (void**)&g_originalOMSetRTsAndUAVs,    "OMSetRenderTargetsAndUnorderedAccessViews",
          "[Performance] SuppressGameRaster render-target tracking (UAV binds)" },
        { 41, (void*)&hkDispatch,           (void**)&g_originalDispatch,           "Dispatch",
          "[Performance] SuppressGameCompute (Dispatch)" },
        { 42, (void*)&hkDispatchIndirect,   (void**)&g_originalDispatchIndirect,   "DispatchIndirect",
          "[Performance] SuppressGameCompute (DispatchIndirect)" },
        { 58, (void*)&hkExecuteCommandList, (void**)&g_originalExecuteCommandList, "ExecuteCommandList",
          "[Diagnostics] StatsPanel command-list count" },
    };
    for (const Hook& h : hooks) {
        const bool ok = HookChain::HookEntry(vtbl[h.slot], h.detour, h.original,
                                             { "RasterSuppress", h.name, h.feature });
        if (ok && h.slot == 41) g_computeHooked.store(true, std::memory_order_relaxed);
        _MESSAGE("FO4RemixPlugin: [RasterSuppress] %s hook %s", h.name, ok ? "installed" : "FAILED");
    }
}

void ConsumeExtraStats(uint64_t* dispatchSuppressed, uint64_t* dispatchForwarded,
                       uint64_t* commandLists, uint64_t* directUavRtvBinds) {
    if (dispatchSuppressed) *dispatchSuppressed = g_dispatchSuppressed.exchange(0, std::memory_order_relaxed);
    if (dispatchForwarded)  *dispatchForwarded  = g_dispatchForwarded.exchange(0, std::memory_order_relaxed);
    if (commandLists)       *commandLists       = g_commandLists.exchange(0, std::memory_order_relaxed);
    if (directUavRtvBinds)  *directUavRtvBinds  = g_directUavRtvBinds.exchange(0, std::memory_order_relaxed);
}

}  // namespace RasterSuppress
