#pragma once

// Window manager (2026-09-22, single-window rework).
//
// There is ONE window. The Remix output surface is a WS_CHILD of the game
// window filling its client area, created in remix_api.cpp. The engine keeps
// running behind it (raster, or live-UI-over-stale-scene with
// SuppressGameRaster) and the path-traced output is what the player sees.
//
// This used to be a genuine second top-level window: a WS_OVERLAPPEDWINDOW
// converted into a topmost WS_POPUP and re-positioned over the game's client
// rect from this file every frame, with a taskbar entry to suppress,
// activation to dodge, Z-order to keep winning, and show/hide bookkeeping to
// follow the game's foreground state. A child needs none of that -- the
// window manager moves, shows, hides and destroys it with the parent, and it
// is clipped to the parent's client area. Only its SIZE can drift, when the
// game's client area changes, which Tick re-fits in parent client
// coordinates.
//
// Input: the child answers WM_NCHITTEST with HTTRANSPARENT while the dev menu
// is closed, so clicks land on the game as though it were not there. There is
// no window state to flip -- a child is never activated and never topmost --
// so opening the menu only moves keyboard focus.
//
// Independent of that, Tick polls a configurable hotkey ([Window]
// MenuHotkey, default F8) that toggles the dev menu via SetUIState --
// reachable even with [Overlay] RestoreLegacyInput=1, whose trade-off was
// losing the runtime's own raw-input menu hotkeys. A second hotkey ([Window]
// RasterToggleHotkey, default F10) switches to the game's raster view and
// back (see "Raster view" below).
//
// Threading: Init/Tick/Shutdown run on the Remix thread, which owns the
// output window. IsMenuOpen is readable from any thread.

#include <Windows.h>
#include <cstdint>

typedef struct remixapi_Interface remixapi_Interface;

namespace WindowManager {
    // Remix thread. Call once after RemixAPI::Initialize succeeded; logs the
    // startup window-handoff diagnostic (game/remix/foreground windows).
    void Init(HWND remixHwnd, HWND gameHwnd);

    // Remix thread, once per frame loop iteration. Keeps the child sized to
    // the game's client area, syncs interactivity with GetUIState, and
    // services the menu-toggle hotkey. Null api degrades to the size re-fit.
    void Tick(remixapi_Interface* api);

    // True while the Remix dev menu is open. Any thread. present_hook uses
    // this to pause the per-present raw-input rebind so the menu's input
    // path isn't stomped while the user is in it.
    bool IsMenuOpen();

    // ---- Raster gate (2026-09-28, [Performance] RasterGateLatch) ----
    // One decision, made once per frame in Tick, says whether the player sees
    // the Remix frame (and the game's raster is suppressed) or the game's own
    // frame. It used to be "this frame had a camera, at least one scene mesh
    // and a successful submit", re-evaluated every frame: any state that left
    // a single frame without a scene mesh (resolve gate, load reset, VATS,
    // menus...) handed the screen back to the game and switched its full
    // raster on. With the latch, a valid Remix frame inside the world turns
    // the Remix output on and it STAYS on until there is positive evidence
    // the game frame is wanted: the world is not active (loading screen, main
    // menu), no player camera, or the Remix submit failed / threw. Every flip
    // logs `[RasterGate] mode=remix|game reason=...`.
    //
    // Remix thread, before the frame's Remix work: forget the last report, so
    // a frame that throws before reporting reads as a failed frame.
    void BeginFrame();
    // Remix thread, after the Remix submit: what this frame produced.
    void ReportFrame(bool cameraValid, bool hasScene, bool presentOk);
    // Remix thread: the gate holds the Remix output latched on, so this
    // frame's raster was suppressed on that basis and Remix must render the
    // frame even when it has no scene mesh (otherwise the player would see a
    // stale backbuffer). False in legacy mode (RasterGateLatch=0).
    bool RemixLatched();
    // Any thread: the gate's current mode is Remix (a valid Remix frame in
    // the world, not yet handed back to the game). Cheap: one relaxed load.
    // RasterSuppressFailSafe arms scene suppression on it.
    bool RemixMode();
    // Any thread: suppress native rendering only while Remix covers it.
    bool IsOutputVisible();

    // Any thread: the raster gate's current decision for the Statistics
    // panel. reason = why it last switched (a [RasterGate] reason).
    struct GateStatus {
        bool        remix = false;    // Remix frame shown, raster suppression allowed
        bool        holding = false;  // latched through frames without a scene mesh
        bool        latch = false;    // [Performance] RasterGateLatch
        uint64_t    flips = 0;
        const char* reason = "";
    };
    GateStatus GetGateStatus();

    // ---- Raster view ([Window] RasterToggleHotkey, dev menu button) ----
    // Switches what the player sees between the Remix output and the game's
    // own raster frame, for before/after comparisons. Native D3D11 output
    // only. The switch drives the raster gate and the runtime's
    // rtx.enableRaytracing; the plugin keeps submitting the scene, so the
    // retained scene stays current and coming back needs no re-capture.
    //
    // To the raster view: scene suppression and everything gated on it
    // (GameSide skips, GameSideOverrides, ElideRetainedStatics) turn off at
    // once, while the Remix output stays up for kRasterHandoverTicks frames
    // so the game's shadows, pass lists and temporal history are rebuilt
    // under it. Then rtx.enableRaytracing=False is queued, and on the next
    // Tick the gate hands the screen to the game. The runtime applies an
    // option at the end of its frame, so the first frame without path
    // tracing is the one after the gate's switch. With ray tracing off the
    // runtime still runs its per-frame scene bookkeeping but no path tracing,
    // no screen overlay and no blit, so the backbuffer keeps the game's frame
    // with its own HUD.
    //
    // Back to Remix: rtx.enableRaytracing=True is queued; one Tick later the
    // gate may latch the Remix output again, and the first camera sent after
    // that carries HISTORY_INVALID so the denoisers and upscaler restart
    // instead of reprojecting the frames from before the raster view.
    //
    // A request is ignored, with one log line per reason, outside the world
    // (loading screens, the main menu), while the Remix view is not up, and
    // while a switch is still in progress. Every switch logs one
    // `[RasterView]` line.
    //
    // Any thread: queue a switch; Tick applies it. `source` is a string
    // literal for the log.
    void RequestRasterViewToggle(const char* source);
    // Any thread: true from a switch to the raster view until the return to
    // Remix is complete. Scene suppression is off while it is set. One
    // relaxed load.
    bool RasterViewRequested();
    // Remix thread: true once after the return to Remix, for the first
    // frame with a valid camera (the camera's HISTORY_INVALID event).
    bool ConsumeHistoryReset();

    void Shutdown();
}
