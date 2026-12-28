#include "window_manager.h"
#include "config.h"
#include "remix_api.h"
#include "remix/remix_c.h"
#include "loading_menu_watch.h"  // WorldActive: the raster gate's "game frame wanted" evidence
#include "remix_renderer.h"      // QueueConfigVariable: rtx.enableRaytracing for the raster view
#include "fo4_diagnostics.h"     // CurrentFrameIndex: the [RasterView] frame number

#include <atomic>
#include <cstdio>
#include <cstring>

namespace {

HWND g_remixHwnd = nullptr;
HWND g_gameHwnd  = nullptr;

bool g_interactive = false;   // output window currently accepts input
std::atomic<bool> g_outputVisible{false};

// ---- Raster gate state (Remix thread; see window_manager.h) ----
struct FrameReport {
    bool reported  = false;  // ReportFrame ran since BeginFrame
    bool camera    = false;
    bool scene     = false;  // at least one scene mesh drawn / held
    bool presentOk = false;
};
FrameReport g_frame;
bool     g_gateRemix = false;     // current mode: true = Remix output, raster suppressed
uint64_t g_gateTick = 0;
uint64_t g_gateFlips = 0;
// Published copies for the Statistics panel (read on the game thread).
// The reason is always a string literal.
std::atomic<const char*> g_gateReasonPub{"no-frame-yet"};
std::atomic<bool>        g_gateRemixPub{false};
std::atomic<bool>        g_holdingPub{false};
std::atomic<uint64_t>    g_gateFlipsPub{0};
// Latched frames without a scene mesh: the old gate would have shown the game
// frame for each of them. Logged at the start and end of every streak.
bool     g_holding = false;
uint64_t g_holdStart = 0;
uint64_t g_holdStreaks = 0;
// Legacy mode (RasterGateLatch=0) can flip every frame: rate-limited there.
uint64_t g_legacyLastLog = 0;
uint64_t g_legacyUnlogged = 0;
bool     g_legacyLogged = false;

// ---- Raster view state (Remix thread unless noted; see window_manager.h) ----
enum class View : uint8_t {
    Remix,     // the Remix output, as without the raster view
    ToRaster,  // suppression off, Remix output still up (handover)
    Raster,    // the game's frame; gate held in game mode, ray tracing off
    ToRemix,   // ray tracing queued back on, gate still held in game mode
};
// Frames the Remix output stays up after a switch to the raster view while
// the game's full frame already renders under it. Covers the engine building
// the next frame's shadow setup and pass lists before Tick, and gives the
// game's TAA and eye adaptation a few real frames of history.
constexpr uint32_t kRasterHandoverTicks = 3;
View     g_view = View::Remix;
uint32_t g_viewTicks = 0;           // Ticks since the current transition began
uint64_t g_viewSwitches = 0;
bool     g_historyResetPending = false;
bool     g_rasterKeyWasDown = false;
uint32_t g_ignoreLogged = 0;        // one bit per ignore reason, logged once each
// Any thread.
std::atomic<bool>        g_rasterViewPub{false};   // View != Remix
std::atomic<const char*> g_toggleRequest{nullptr}; // pending request's source

const char* ViewName(View v) {
    switch (v) {
        case View::ToRaster: return "raster(handover)";
        case View::Raster:   return "raster";
        case View::ToRemix:  return "remix(returning)";
        default:             return "remix";
    }
}

bool SceneReady(const FrameReport& f) {
    return f.reported && f.camera && f.scene && f.presentOk;
}

void LogGate(bool remix, const char* reason) {
    const bool worldActive = LoadingMenuWatch::WorldActive();
    _MESSAGE("FO4RemixPlugin: [RasterGate] mode=%s reason=%s | tick=%llu flips=%llu "
             "frame(reported=%d camera=%d scene=%d presentOk=%d) worldActive=%d menuSink=%d "
             "pipboy=%d latch=%d",
             remix ? "remix" : "game", reason, (unsigned long long)g_gateTick,
             (unsigned long long)g_gateFlips, g_frame.reported ? 1 : 0, g_frame.camera ? 1 : 0,
             g_frame.scene ? 1 : 0, g_frame.presentOk ? 1 : 0, worldActive ? 1 : 0,
             LoadingMenuWatch::Installed() ? 1 : 0, LoadingMenuWatch::PipboyOpen() ? 1 : 0,
             g_config.rasterGateLatch ? 1 : 0);
}

void EndHold(const char* why) {
    if (!g_holding) return;
    g_holding = false;
    const uint64_t frames = g_gateTick - g_holdStart;
    if (g_holdStreaks <= 100 || g_holdStreaks % 100 == 0) {
        _MESSAGE("FO4RemixPlugin: [RasterGate] mode=remix hold ended (%s) after %llu frames "
                 "without a scene mesh (streak #%llu)",
                 why, (unsigned long long)frames, (unsigned long long)g_holdStreaks);
    }
}

// Once per frame, after the frame's report. Returns the new mode.
bool EvaluateGate() {
    ++g_gateTick;
    const bool ready = SceneReady(g_frame);

    // Raster view: the game's frame is what the player sees, whatever the
    // Remix frame reports.
    if (g_view == View::Raster || g_view == View::ToRemix) {
        EndHold("raster view");
        if (g_gateRemix) {
            g_gateRemix = false;
            ++g_gateFlips;
            LogGate(false, "raster-view");
            g_gateReasonPub.store("raster-view", std::memory_order_relaxed);
        }
        return false;
    }

    if (!g_config.rasterGateLatch) {
        // Legacy: the output follows this frame's scene-ready bit.
        EndHold("latch off");
        if (ready != g_gateRemix) {
            ++g_gateFlips;
            if (!g_legacyLogged || g_gateTick - g_legacyLastLog >= 120) {
                char reason[96];
                snprintf(reason, sizeof(reason), "legacy-scene-ready=%d (%llu unlogged flips)",
                         ready ? 1 : 0, (unsigned long long)g_legacyUnlogged);
                g_gateRemix = ready;
                LogGate(ready, reason);
                g_gateReasonPub.store(ready ? "legacy: scene-ready frame" : "legacy: frame not scene-ready",
                                      std::memory_order_relaxed);
                g_legacyLogged = true;
                g_legacyLastLog = g_gateTick;
                g_legacyUnlogged = 0;
            } else {
                ++g_legacyUnlogged;
            }
        }
        g_gateRemix = ready;
        return g_gateRemix;
    }

    // No menu sink = no evidence about loads/main menu: treat the world as
    // active, so the gate degrades to "first valid frame latches on".
    const bool worldActive = !LoadingMenuWatch::Installed() || LoadingMenuWatch::WorldActive();

    if (!g_gateRemix) {
        // Entry needs a real Remix frame: camera, scene, successful submit,
        // inside the world.
        if (ready && worldActive && !LoadingMenuWatch::GameFrameMenuOpen()) {
            g_gateRemix = true;
            ++g_gateFlips;
            LogGate(true, "remix-frame-valid");
            g_gateReasonPub.store("remix-frame-valid", std::memory_order_relaxed);
        }
        return g_gateRemix;
    }

    // Latched on: only positive evidence hands the screen back to the game.
    const char* exitReason = nullptr;
    if (!g_frame.reported)       exitReason = "frame-failed(exception-or-no-report)";
    else if (!g_frame.presentOk) exitReason = "remix-submit-failed";
    else if (!g_frame.camera)    exitReason = "no-player-camera";
    else if (!worldActive)       exitReason = "world-inactive(loading-or-main-menu)";
    // Videos (2026-12-02, found by the automated New Game route): a
    // PlayBinkMenu video is not in the Remix frame; the player saw the
    // bathroom instead of the intro video.
    else if (LoadingMenuWatch::VideoOpen())     exitReason = "video(PlayBinkMenu)";
    if (exitReason) {
        EndHold(exitReason);
        g_gateRemix = false;
        ++g_gateFlips;
        LogGate(false, exitReason);
        g_gateReasonPub.store(exitReason, std::memory_order_relaxed);
        return false;
    }
    if (!g_frame.scene) {
        // The old gate flipped to the game frame here (VATS, resolve gate,
        // load reset...). Hold the Remix output; log the streak.
        if (!g_holding) {
            g_holding = true;
            g_holdStart = g_gateTick;
            ++g_holdStreaks;
            if (g_holdStreaks <= 100 || g_holdStreaks % 100 == 0) {
                LogGate(true, "held-no-scene-mesh(latched; old gate would show the game frame)");
            }
        }
    } else {
        EndHold("scene back");
    }
    return true;
}

std::atomic<bool> g_menuOpen{false};
bool g_hotkeyWasDown = false;

// ---------------------------------------------------------------------------
// Startup handoff diagnostics (BetaRT describeWindow port). One line per
// window naming class/title/pid/tid/root/owner -- the exact facts needed
// when "game started but input goes nowhere" reports come in (Discord and
// other foreground thieves included).
// ---------------------------------------------------------------------------
void DescribeWindow(HWND w, char* buf, size_t n) {
    if (!w) { snprintf(buf, n, "<null>"); return; }
    if (!IsWindow(w)) { snprintf(buf, n, "%p invalid", (void*)w); return; }
    char cls[96] = "", title[128] = "";
    GetClassNameA(w, cls, (int)sizeof(cls));
    GetWindowTextA(w, title, (int)sizeof(title));
    DWORD pid = 0;
    const DWORD tid = GetWindowThreadProcessId(w, &pid);
    const HWND root  = GetAncestor(w, GA_ROOT);
    const HWND owner = GetWindow(w, GW_OWNER);
    snprintf(buf, n, "%p class='%s' title='%s' pid=%lu tid=%lu root=%p owner=%p",
             (void*)w, cls, title, pid, tid,
             (root != w ? (void*)root : nullptr), (void*)owner);
}

void LogHandoff(const char* phase) {
    char game[320], remix[320], fore[320];
    DescribeWindow(g_gameHwnd, game, sizeof(game));
    DescribeWindow(g_remixHwnd, remix, sizeof(remix));
    DescribeWindow(GetForegroundWindow(), fore, sizeof(fore));
    _MESSAGE("FO4RemixPlugin: [Window] handoff %s:\n"
             "  game       = %s\n"
             "  remix      = %s\n"
             "  foreground = %s",
             phase, game, remix, fore);
}

// Re-fit the output window to the game's client area.
//
// A child already MOVES with its parent -- only its size can drift, when the
// game's client area changes (resolution change, borderless/window toggle,
// DPI move). Everything here is in the parent's CLIENT coordinates: no
// screen-space conversion, so there is no rounding to disagree about under
// display scaling, which is what the old two-ClientToScreen glue got wrong by
// a pixel.
void RefitToParentClient() {
    RECT parentClient = {};
    if (!GetClientRect(g_gameHwnd, &parentClient)) return;

    const int clientWidth  = parentClient.right - parentClient.left;
    const int clientHeight = parentClient.bottom - parentClient.top;
    if (clientWidth <= 0 || clientHeight <= 0) return;

    RECT childWindow = {};
    if (!GetWindowRect(g_remixHwnd, &childWindow)) return;
    POINT topLeft { childWindow.left, childWindow.top };
    if (!ScreenToClient(g_gameHwnd, &topLeft)) return;

    if (topLeft.x == 0 && topLeft.y == 0 &&
        (childWindow.right - childWindow.left) == clientWidth &&
        (childWindow.bottom - childWindow.top) == clientHeight) {
        return;  // already correct; don't churn SetWindowPos every frame
    }

    SetWindowPos(g_remixHwnd, nullptr, 0, 0, clientWidth, clientHeight,
                 SWP_NOACTIVATE | SWP_NOZORDER);
}

// The output window is a child, so it cannot be activated and is never
// topmost: there is no window state to flip. What decides whether a click
// reaches the Remix UI or the game underneath is the interactive flag the
// window proc reads on every WM_NCHITTEST. All that is left here is which
// window inside the already-active game window holds keyboard focus.
void SetInteractive(bool on) {
    if (!g_remixHwnd) return;
    g_interactive = on;
    RemixAPI::SetRemixWindowInteractive(on);
    SetFocus(on ? g_remixHwnd : g_gameHwnd);
    _MESSAGE("FO4RemixPlugin: [Window] menu %s -> output window input %s",
             on ? "open" : "closed", on ? "enabled" : "released");
}

// True when the game window (or a child of it, i.e. ours) is foreground.
bool ProcessHasForeground() {
    const HWND fore = GetForegroundWindow();
    if (!fore) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(fore, &pid);
    return pid == GetCurrentProcessId();
}

// ---- Raster view (see window_manager.h) ----
enum IgnoreReason : uint32_t {
    kIgnoreNotNative = 1u << 0,
    kIgnoreWorld     = 1u << 1,
    kIgnoreNoRemix   = 1u << 2,
    kIgnoreSwitching = 1u << 3,
};

void LogIgnored(uint32_t reasonBit, const char* source, const char* why) {
    if (g_ignoreLogged & reasonBit) return;
    g_ignoreLogged |= reasonBit;
    _MESSAGE("FO4RemixPlugin: [RasterView] %s ignored: %s (logged once)", source, why);
}

void LogSwitch(const char* source) {
    ++g_viewSwitches;
    _MESSAGE("FO4RemixPlugin: [RasterView] mode=%s source=%s frame=%llu switch=%llu",
             ViewName(g_view), source, (unsigned long long)Diagnostics::CurrentFrameIndex(),
             (unsigned long long)g_viewSwitches);
}

// Starts a switch from a stable view, or says why it cannot.
void StartSwitch(const char* source) {
    if (!RemixAPI::IsNativeD3D11()) {
        LogIgnored(kIgnoreNotNative, source, "needs the native D3D11 output");
        return;
    }
    if (g_view == View::ToRaster || g_view == View::ToRemix) {
        LogIgnored(kIgnoreSwitching, source, "a switch was still in progress");
        return;
    }
    if (g_view == View::Raster) {
        // Back to Remix is allowed anywhere: the gate's own checks decide
        // when the Remix output shows again.
        g_view = View::ToRemix;
        g_viewTicks = 0;
        RemixRenderer::QueueConfigVariable("rtx.enableRaytracing", "True");
        LogSwitch(source);
        return;
    }
    if (LoadingMenuWatch::Installed() &&
        (!LoadingMenuWatch::WorldActive() || LoadingMenuWatch::LoadingOpen())) {
        LogIgnored(kIgnoreWorld, source,
                   "outside the world (loading screen or main menu show the game's frame already)");
        return;
    }
    if (!g_gateRemix) {
        LogIgnored(kIgnoreNoRemix, source,
                   "the Remix view is not up (raster gate in game mode; see [RasterGate])");
        return;
    }
    g_view = View::ToRaster;
    g_viewTicks = 0;
    g_rasterViewPub.store(true, std::memory_order_relaxed);
    LogSwitch(source);
}

// Once per Tick, before the gate: advances a transition, then takes a new
// request (hotkey or dev menu), so a switch started here counts from the
// next Tick.
void TickRasterView() {
    if (g_view == View::ToRaster) {
        ++g_viewTicks;
        if (g_viewTicks == kRasterHandoverTicks) {
            RemixRenderer::QueueConfigVariable("rtx.enableRaytracing", "False");
        } else if (g_viewTicks > kRasterHandoverTicks) {
            g_view = View::Raster;
        }
    } else if (g_view == View::ToRemix) {
        g_view = View::Remix;
        g_historyResetPending = true;
        g_rasterViewPub.store(false, std::memory_order_relaxed);
    }

    if (g_config.windowRasterToggleHotkey != 0) {
        const bool down =
            (GetAsyncKeyState((int)g_config.windowRasterToggleHotkey) & 0x8000) != 0;
        if (down && !g_rasterKeyWasDown && ProcessHasForeground()) {
            g_toggleRequest.store("hotkey", std::memory_order_relaxed);
        }
        g_rasterKeyWasDown = down;
    }
    if (const char* source = g_toggleRequest.exchange(nullptr, std::memory_order_relaxed)) {
        StartSwitch(source);
    }
}

}  // namespace

namespace WindowManager {

void Init(HWND remixHwnd, HWND gameHwnd) {
    g_remixHwnd = remixHwnd;
    g_gameHwnd  = gameHwnd;
    if (RemixAPI::IsNativeD3D11()) {
        g_gateRemix = false;
        g_outputVisible.store(false, std::memory_order_release);
        // The Remix view needs ray tracing on, and the raster view turns it
        // off in the runtime's user layer, which the dev menu's settings save
        // writes to user.conf. Start every session with it on.
        RemixRenderer::QueueConfigVariable("rtx.enableRaytracing", "True");
        _MESSAGE("FO4RemixPlugin: [Window] native D3D11 output uses the game swapchain "
                 "(raster view hotkey=0x%02X; rtx.enableRaytracing set True)",
                 g_config.windowRasterToggleHotkey);
        return;
    }
    if (!g_remixHwnd) return;

    LogHandoff("startup");
    RemixAPI::SetRemixWindowInteractive(false);
    g_gateRemix = false;
    g_outputVisible.store(false, std::memory_order_release);
    ShowWindow(g_remixHwnd, SW_HIDE);

    // Clip the parent's own painting to exclude our child. The game's
    // swapchain still presents -- it has to, it is what paces the game
    // thread -- but with the whole client area clipped out there is nothing
    // left of that present to composite.
    if (g_gameHwnd && IsWindow(g_gameHwnd)) {
        LONG_PTR style = GetWindowLongPtrW(g_gameHwnd, GWL_STYLE);
        if (!(style & WS_CLIPCHILDREN)) {
            SetWindowLongPtrW(g_gameHwnd, GWL_STYLE, style | WS_CLIPCHILDREN);
        }
    }

    RefitToParentClient();
    _MESSAGE("FO4RemixPlugin: [Window] output window is a child of the game "
             "window (single-window mode)");
}

void Tick(remixapi_Interface* api) {
    if (!RemixAPI::IsNativeD3D11() && (!g_remixHwnd || !IsWindow(g_remixHwnd))) return;

    // ---- Menu state + hotkey ----
    bool open = g_menuOpen.load(std::memory_order_relaxed);
    if (api && api->GetUIState) {
        open = api->GetUIState() != REMIXAPI_UI_STATE_NONE;
    }
    if (api && api->SetUIState && g_config.windowMenuHotkey != 0) {
        const bool down =
            (GetAsyncKeyState((int)g_config.windowMenuHotkey) & 0x8000) != 0;
        if (down && !g_hotkeyWasDown && ProcessHasForeground()) {
            const remixapi_UIState next =
                open ? REMIXAPI_UI_STATE_NONE : REMIXAPI_UI_STATE_ADVANCED;
            api->SetUIState(next);
            open = next != REMIXAPI_UI_STATE_NONE;
            _MESSAGE("FO4RemixPlugin: [Window] menu hotkey -> %s",
                     open ? "open" : "closed");
        }
        g_hotkeyWasDown = down;
    }
    g_menuOpen.store(open, std::memory_order_relaxed);

    // ---- Raster view: hotkey, dev menu requests, transitions ----
    TickRasterView();

    // ---- Raster gate: the one remix-vs-game decision per frame ----
    const bool remixMode = EvaluateGate();
    g_gateRemixPub.store(remixMode, std::memory_order_relaxed);
    g_holdingPub.store(g_holding, std::memory_order_relaxed);
    g_gateFlipsPub.store(g_gateFlips, std::memory_order_relaxed);

    if (RemixAPI::IsNativeD3D11()) {
        // On the native path "output hidden" means the game's own frame is
        // what the player sees. EvaluateGate logs every flip ([RasterGate]).
        g_outputVisible.store(remixMode, std::memory_order_release);
        return;
    }

    // ---- Size follows the game's client area ----
    // Keep native menus visible until a scene has been submitted. The
    // explicit Remix menu may still be opened over the native output.
    RefitToParentClient();
    const bool visible = remixMode || open;
    if (visible != g_outputVisible.load(std::memory_order_relaxed)) {
        ShowWindow(g_remixHwnd, visible ? SW_SHOWNOACTIVATE : SW_HIDE);
        g_outputVisible.store(visible, std::memory_order_release);
        _MESSAGE("FO4RemixPlugin: [Window] output=%s rasterGate=%d menu=%d",
                 visible ? "remix" : "native", remixMode ? 1 : 0, open);
    }

    // ---- Interactivity follows the menu ----
    if (open != g_interactive) {
        SetInteractive(open);
    }
}

bool IsMenuOpen() {
    return g_menuOpen.load(std::memory_order_relaxed);
}

void BeginFrame() {
    g_frame = FrameReport{};
}

void ReportFrame(bool cameraValid, bool hasScene, bool presentOk) {
    g_frame.reported  = true;
    g_frame.camera    = cameraValid;
    g_frame.scene     = hasScene;
    g_frame.presentOk = presentOk;
}

bool RemixLatched() {
    return g_config.rasterGateLatch && g_gateRemix;
}

bool RemixMode() {
    return g_gateRemixPub.load(std::memory_order_relaxed);
}

bool IsOutputVisible() {
    return g_outputVisible.load(std::memory_order_acquire);
}

GateStatus GetGateStatus() {
    GateStatus s;
    s.remix   = g_gateRemixPub.load(std::memory_order_relaxed);
    s.holding = g_holdingPub.load(std::memory_order_relaxed);
    s.latch   = g_config.rasterGateLatch;
    s.flips   = g_gateFlipsPub.load(std::memory_order_relaxed);
    s.reason  = g_gateReasonPub.load(std::memory_order_relaxed);
    return s;
}

void RequestRasterViewToggle(const char* source) {
    g_toggleRequest.store(source ? source : "request", std::memory_order_relaxed);
}

bool RasterViewRequested() {
    return g_rasterViewPub.load(std::memory_order_relaxed);
}

bool ConsumeHistoryReset() {
    const bool r = g_historyResetPending;
    g_historyResetPending = false;
    return r;
}

void Shutdown() {
    RemixAPI::SetRemixWindowInteractive(false);
    g_remixHwnd = nullptr;
    g_gameHwnd = nullptr;
    g_interactive = false;
    g_gateRemix = false;
    g_gateRemixPub.store(false, std::memory_order_relaxed);
    g_holding = false;
    g_frame = FrameReport{};
    g_outputVisible.store(false, std::memory_order_release);
    g_menuOpen.store(false, std::memory_order_relaxed);
    g_view = View::Remix;
    g_viewTicks = 0;
    g_historyResetPending = false;
    g_rasterViewPub.store(false, std::memory_order_relaxed);
    g_toggleRequest.store(nullptr, std::memory_order_relaxed);
}

}  // namespace WindowManager
