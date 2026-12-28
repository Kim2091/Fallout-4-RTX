#pragma once

#include <d3d11.h>
#include <cstdint>

// ---------------------------------------------------------------------------
// Game-raster suppression (2026-07-11).
//
// The game's own D3D11 rendering runs alongside the Remix path tracer even
// though its output is never what the player looks at. With texture mods
// installed (the "normal person's load order" target), the game's raster
// pass keeps every streamed texture referenced on the GPU timeline, so WDDM
// can never demote them -- game VRAM directly starves dxvk-remix's budget --
// and the rasterization itself competes for GPU time with path tracing.
//
// The fix suppresses draw execution at the D3D11 hook layer: the ENGINE
// still runs its full CPU render loop (it must -- see the dependency list),
// our detours observe every call as before, but scene draws are not
// forwarded to the driver. Textures the GPU never references become
// demotable, and the raster GPU cost disappears.
//
// What must keep working, and why this is the right layer:
//   - BSShaderProperty::GetRenderPasses detours: CPU pass building,
//     untouched by GPU execution.
//   - DrawCapture chunk captures: need the engine to ISSUE DrawIndexed with
//     the record SRVs bound. Suppressing at the hook's forward site (after
//     observation) preserves them exactly; patching the engine's render
//     loop would not.
//   - Texture readbacks (CopySubresourceRegion + Map): copies are never
//     suppressed, only draws.
//   - HUD overlay: draws whose render target is the detected UI RT are
//     FORWARDED, so the overlay capture keeps real content.
//   - Occlusion-query scopes (Begin/End of D3D11_QUERY_OCCLUSION[_PREDICATE]):
//     draws inside them are FORWARDED so any engine visibility feedback
//     stays truthful (the proxy geometry is a trivial GPU cost).
//
// Enabled by [Performance] SuppressGameRaster (default 1). It arms once the
// UI render target has been detected (present_hook's detection) or, with
// [Performance] RasterSuppressFailSafe (default 1), whenever the raster gate
// is in Remix mode -- boot, the main menu and loading screens are never in
// Remix mode, so they are never affected. Without a known UI RT the UI comes
// from the Scaleform HAL scene scope and fingerprint binds (below).
// ---------------------------------------------------------------------------
namespace RasterSuppress {

// present_hook publishes the detected UI render target once detection locks
// (and again if it ever re-detects). Null = unknown; suppression is dormant.
void NotifyUiRT(ID3D11Texture2D* tex);

// Whether `tex` is the UI render target suppression currently keys on.
// present_hook's OM hook uses it while the overlay lock is re-detecting, so
// binds of the last known UI RT still open the UI phase.
bool IsUiRT(ID3D11Texture2D* tex);

// present_hook publishes the swapchain's backbuffer texture. Draws that
// target it are the engine's FINAL COMPOSITE -- the thing that used to keep
// the game window's own UI live and readable. Since the Remix output became
// a child window covering the game's entire client area (2026-09-22),
// nothing looks at that backbuffer any more: the UI reaches the player
// through the HUD overlay, captured from the UI render target directly, not
// from here. Publishing the backbuffer lets ShouldSuppress swallow the
// composite too. Null = unknown; composite suppression stays dormant.
void NotifyBackbuffer(ID3D11Texture2D* tex);

// present_hook's OMSetRenderTargets hook reports, on every bind, whether the
// UI RT and/or the backbuffer is the current color target. Single-render-
// thread ordering is assumed, same as DrawCapture's bind tracking.
//
// The first uiBound=true of a frame also opens the frame's UI PHASE: from
// that point until the frame ends, EVERY draw is forwarded. Scaleform
// rasterizes glyphs, filters, and modal elements through intermediate
// render targets that are not the final UI RT (first field test: the
// main-menu save-picker never appeared because its new glyphs/elements
// were suppressed); the engine renders the scene strictly before the UI,
// so phase-forwarding executes all of that UI plumbing -- plus the final
// backbuffer composite, which keeps the game window's UI live -- while
// scene passes, shadows, and post (all pre-UI) stay suppressed.
void NotifyTargetBound(bool uiBound, bool backbufferBound);

// Every render-target bind (both OM hooks): notes whether one of the engine's
// face-customization targets (runtime FaceGen composite) is bound. Draws are
// never suppressed while it is -- their output becomes NPC face textures.
void NotifyRenderTargets(UINT numViews, ID3D11RenderTargetView* const* rtvs);
bool FaceCustomizationTargetBound();

// present_hook calls this once per Present (frame boundary). The UI phase
// carries over into the next frame while the UI RT is STILL bound (pure-UI
// menus never rebind); otherwise it resets until the next UI bind.
void NotifyFrameEnd();

// draw_capture's Begin/End hooks report occlusion-query scopes. Cheap: the
// query-type inspection only runs when suppression is enabled.
void NotifyQueryBegin(ID3D11Asynchronous* async);
void NotifyQueryEnd(ID3D11Asynchronous* async);

// ---- Scaleform HAL scene scope ([Performance] RasterSuppressFailSafe) ----
// A UI signal that needs no render-target detection. Every Scaleform draw
// (HUD, menus, Pip-Boy movie, glyph cache, filters) is issued between
// Scaleform::Render::HAL::BeginScene and EndScene. Fallout4.exe 1.11.191
// has two D3D1x HAL classes; both override BeginScene/EndScene as thin
// wrappers around the base (static analysis 2026-10-11):
//   base HAL::BeginScene 0x141D20CF0 (vtable 0x14276A390 slot 27; the
//     string "Scaleform::Render::HAL::BeginScene" 0x14276A718 is its
//     checkState name), base HAL::EndScene 0x141D219A0 (slot 28; checks
//     HS_InFrame|HS_InScene = 6). The base functions have exactly two
//     callers each, the overrides below:
//   D3D1x HAL A (vtable 0x1427230B8): BeginScene 0x141B484D0, EndScene 0x141B4ABC0
//   D3D1x HAL B (vtable 0x1427233B8): BeginScene 0x141B48510, EndScene 0x141B4ABF0
// Hooked by RVA from the module base (ASLR) after a 16-byte prologue check,
// like game_side_patches. The scope opens at override BeginScene entry and
// closes when override EndScene returns (its trailing render-queue flush
// stays inside); Present closes a scope left open. Draws and dispatches
// inside the scope are forwarded when RasterSuppressFailSafe is on.
void InstallScaleformHooks();
bool InScaleformScene();

// ---- Fingerprint bind (RasterSuppressFailSafe, UI RT unknown) ----
// While no UI RT is known, present_hook's OM hook reports binds that look
// like a Scaleform target (one sole-bound R8G8B8A8 DEFAULT colour target of
// 256x256+, no depth-stencil, not the backbuffer). That opens a weak UI
// phase until Present in which only depth-less draws forward.
bool UiRtKnown();
bool WantsFingerprint();   // cheap: whether the OM hook should test binds
void NotifyFingerprintBind();

// ---- Leak detection + self-heal (always on, render thread, at Present) ----
// PublishFrameStats checks every frame whether the game's scene executes
// while the raster gate holds the Remix output: more than 64 scene draws, or
// more than 256 depth draws inside a UI phase, for 30 frames in a row. Then,
// with RasterSuppressFailSafe on, it heals in two stages: (1) no UI RT known
// and a previous gameplay UI RT exists -> key on that RT; (2) otherwise, or
// if the leak persists, STRICT mode: the UI phase forwards only depth-less
// draws (Scaleform scope and exceptions unchanged). Each stage logs one
// "[RasterSuppress] LEAK ..." line with the [GameSide] skip state; strict
// mode ends when the gate leaves Remix mode. With the key off the leak is
// only logged. present_hook passes the relock hint it holds a reference to
// (null when dropped).
void NotifyRelockHint(ID3D11Texture2D* tex);

// Third [VRAM] line (every 300 frames, present_hook): fail-safe state and
// the Scaleform scope counters since the last call.
void LogPeriodic();

// Per-draw decision, called by every draw hook before its forward call.
// True = swallow the draw. Also owns the stats counters.
bool ShouldSuppress();

// The plugin's own GPU work on the game's immediate context (the [Terrain]
// layer bake) goes through the same hooked context entry points. Inside a
// PluginDrawScope on the current thread nothing is suppressed and the
// render-target bind tracking ignores the plugin's binds (they are not the
// engine's UI / backbuffer state, and the engine's own binds come back with
// its restored context state, which no hook sees). Without it the bake's
// DrawIndexed was swallowed: only its clears ran, so every baked terrain
// texture came out as the flat clear colour (run 23: captured bakes are
// uniformly 127,127,127 -- "white" terrain).
bool InPluginDraw();
// The hooks sit in functions every device's context shares. True for a context of a device that is not the game's (a mod's
// browser, a video): nothing it does says anything about the game's picture. Any thread.
bool OtherDevice(ID3D11DeviceContext* ctx);

// The context the game draws with. Null before the hooks are in.
ID3D11DeviceContext* GameContext();
class PluginDrawScope {
public:
    PluginDrawScope();
    ~PluginDrawScope();
    PluginDrawScope(const PluginDrawScope&) = delete;
    PluginDrawScope& operator=(const PluginDrawScope&) = delete;
};

// Scene suppression is live: SuppressGameRaster on, the Remix output is
// what the player sees, and the UI RT is known -- or, with
// RasterSuppressFailSafe, the raster gate is in Remix mode. No counters
// touched. game_side_patches gates its engine-side skips on this, so boot,
// menus and loading screens render exactly as without the patches.
bool SceneSuppressionActive();

// Drain the since-last-call counters for the periodic [VRAM] log line.
void ConsumeStats(uint64_t* suppressed, uint64_t* forwardedUi,
                  uint64_t* forwardedQuery, uint64_t* suppressedComposite);

// Hooks for the rest of the scene's GPU work (2026-09-22). Draws alone
// left the game's compute passes (lighting, AO, god rays, post) running
// under the path tracer; Dispatch/DispatchIndirect now follow the same
// rules as draws ([Performance] SuppressGameCompute). Render targets bound
// through OMSetRenderTargetsAndUnorderedAccessViews directly (dxvk's
// OMSetRenderTargets forwards to it; those calls are skipped) now feed the
// bind tracking too, and ExecuteCommandList calls are counted. Installed
// on the immediate context; dxvk's context methods live in the shared
// base class, so the patched bodies cover deferred contexts as well.
// Clears are left alone: dxvk folds them into render-pass load ops.
void InstallContextHooks(ID3D11DeviceContext* ctx);

// present_hook's OMSetRenderTargets detour brackets its forward call with
// these, so the nested OMSetRenderTargetsAndUnorderedAccessViews call dxvk
// makes is not tracked twice.
void EnterOmSetRenderTargets();
void LeaveOmSetRenderTargets();

// Second [VRAM] line: compute suppression, plus how often the engine used
// the entry points the draw hooks never saw.
void ConsumeExtraStats(uint64_t* dispatchSuppressed, uint64_t* dispatchForwarded,
                       uint64_t* commandLists, uint64_t* directUavRtvBinds);

// ---- Measured raster activity (Statistics panel, 2026-09-28) ----
// What actually reached the driver last frame, counted at the draw and
// dispatch hooks' forward sites -- independent of SuppressGameRaster, which
// only decides; these say what executed. Classified by the same UI-phase /
// backbuffer tracking the suppression gates use (present_hook's OM hook runs
// whenever the HUD overlay, suppression or the Statistics panel is on).
// The plugin's own GPU work (PluginDrawScope) is not counted.
struct FrameStats {
    uint32_t sceneExecuted = 0;      // draws forwarded outside the UI phase (the game's world raster)
    uint32_t sceneSuppressed = 0;    // scene draws swallowed
    uint32_t uiExecuted = 0;         // draws forwarded inside the UI phase (Scaleform plumbing)
    uint32_t exceptionExecuted = 0;  // forwarded by an exception: occlusion scope, FaceGen composite, Interface3D
    uint32_t compositeExecuted = 0;  // draws onto the swapchain backbuffer (the engine's final composite)
    uint32_t compositeSuppressed = 0;
    uint32_t dispatchExecuted = 0;   // compute dispatches forwarded outside the UI phase
    uint32_t dispatchSuppressed = 0;
    uint32_t dispatchUi = 0;         // compute forwarded inside the UI phase
    uint32_t depthExecuted = 0;      // scene + UI-phase draws forwarded with a depth buffer bound
    uint32_t uiDepthExecuted = 0;    // of those, inside the UI phase (leak signal: sticky phase)
    float    sceneGpuMs = -1.0f;     // GPU ms, first scene draw -> UI phase (latest resolved frame); <0 = none
    bool     drawHooks = false;      // draw hooks installed (else nothing is measured)
    bool     computeHooks = false;   // Dispatch hooks installed
    bool     uiRtKnown = false;      // UI render target detected (else every draw reads as scene)
};
// present_hook: the frame that just ended (published by NotifyFrameEnd, so
// call it after that, on the same thread).
FrameStats LastFrameStats();
// Both OM hooks: whether the engine's bind has a depth-stencil view.
void NotifyDepthBound(bool bound);

// ---- UI draw census ([Logging] UiDrawCensus, 2026-09-26) ----
// Diagnostic for the missing Pip-Boy cursor: while armed, every clear and
// every draw is attributed to the render target bound at the time, with the
// suppression verdict. Render thread only (same ordering assumption as the
// bind tracking). Idle cost: one relaxed load per draw / bind / clear.
bool CensusArmed();
// present_hook: arm for `frames` presents (0 disarms). `dump` (the host
// action "Dump UI render targets") additionally forwards EVERY draw while
// armed -- the game's full raster runs for those frames, so the targets hold
// what vanilla would show -- and collects the 8-bit RGBA single-bound targets
// of 256x256+ that get a clear or a bind, for CensusTakeDumpTargets.
void CensusArm(int frames, bool dump = false);
// Hands over the collected dump targets (AddRef'd; the caller releases) and
// empties the list. Call before CensusFrameEnd on the last armed frame.
int CensusTakeDumpTargets(ID3D11Texture2D** out, int maxCount);
// present_hook's OM hook / ClearRTV hook, only while armed. `tex` may be
// null (no RT0); `numViews` is the bound RTV count.
void CensusNoteBind(ID3D11Texture2D* tex, unsigned numViews, bool backbuffer);
void CensusNoteClear(ID3D11Texture2D* tex, const float color[4]);
// Frame boundary: logs the recorded frame as [UICensus] lines (tagging the
// RTs present_hook knows: `isLayer` says whether a texture was a recorded
// Scaleform layer this frame), then counts the armed frames down.
void CensusFrameEnd(uint64_t presentIdx, const char* header,
                    bool (*isLayer)(ID3D11Texture2D*));

}  // namespace RasterSuppress
