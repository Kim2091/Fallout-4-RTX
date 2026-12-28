#include "plugin_stats.h"

#include "bs_extraction.h"
#include "config.h"
#include "glass.h"
#include "host_settings.h"
#include "loading_menu_watch.h"
#include "material_layers.h"
#include "mesh_override.h"
#include "present_hook.h"
#include "raster_suppress.h"
#include "window_manager.h"
#include "f4se/PluginAPI.h"  // _MESSAGE

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>

namespace PluginStats {

namespace {

// Executed scene draws per frame (window average) above which the game's
// raster counts as running. A suppressed frame forwards a few stray draws at
// most (occlusion proxies are counted separately as exceptions); the game's
// world pass is thousands.
constexpr double kRasterOnDraws = 20.0;
// Depth-bound draws per frame (scene + UI phase) above which the raster counts
// as running even with few scene-phase draws: the world pass executing inside
// a UI phase that never closed. Menus' own 3D (item viewer) stays well below.
constexpr double kRasterOnDepthDraws = 300.0;
// Row refresh / measurement window.
constexpr double kWindowMs = 500.0;
// [RasterStat] WARNING: at most once per this many seconds while it persists.
constexpr double kWarnRepeatSec = 30.0;

struct RowDef { const char* key; const char* label; const char* tip; };
const RowDef kRows[kRowCount] = {
    { "FO4.Stats.Raster", "Game raster",
      "MEASURED, not the setting: whether the game's own D3D11 scene render reached the driver. "
      "Counted at the draw hooks' forward sites; ON when the draws executed outside the UI phase "
      "average more than 20 per frame over the last 0.5 s, whatever SuppressGameRaster says -- or "
      "when more than 300 executed draws per frame have a depth buffer bound (the world pass running "
      "inside a UI phase that never closed). "
      "The ms figure is the GPU time from the first executed scene draw to the UI phase "
      "(D3D11 timestamp queries, [Diagnostics] StatsRasterGpuTiming). While it is ON in the world "
      "with the Remix output shown, the log gets '[RasterStat] WARNING game raster running under Remix'." },
    { "FO4.Stats.RasterDraws", "Game draws / frame",
      "Per-frame averages. executed = scene draws forwarded to the driver (outside the UI phase); "
      "suppressed = scene draws swallowed; UI = draws in the UI phase (Scaleform, always forwarded); "
      "exceptions = forwarded on purpose (occlusion-query proxies, runtime FaceGen composite, "
      "Power Armor HUD capture, UI dump); with depth = scene + UI-phase draws executed with a depth "
      "buffer bound (world geometry and shadows do, Scaleform does not). Before the UI render target "
      "is detected every draw counts as scene." },
    { "FO4.Stats.RasterCompute", "Game compute / frame",
      "Compute dispatches per frame: executed outside the UI phase, suppressed, and inside the UI "
      "phase. 'not hooked' = the Dispatch hooks are not installed (they install with Suppress game "
      "raster or this panel)." },
    { "FO4.Stats.RasterComposite", "Backbuffer composite",
      "The engine's final composite onto the swapchain backbuffer (hidden behind the Remix output). "
      "RAN = its draws executed; suppressed = swallowed by Suppress backbuffer composite." },
    { "FO4.Stats.RasterGate", "Raster gate",
      "The per-frame Remix-vs-game decision (window_manager). Remix frame = the player sees the path "
      "tracer and raster suppression may run; game frame = the game's own frame is shown (loading, "
      "main menu, no camera, failed submit). The reason is why it last switched ([RasterGate] lines). "
      "holding = latched on through frames without a scene mesh." },
    { "FO4.Stats.RasterSettings", "Raster settings",
      "The suppression toggles as configured, and whether the UI render target is detected "
      "(suppression is dormant until it is). Compare with the measured rows above." },
    { "FO4.Stats.Frame", "Frame time",
      "Present-to-present time of the game's frames over the last 0.5 s: average, fps, worst frame." },
    { "FO4.Stats.PluginCpu", "Plugin CPU / frame",
      "Plugin work on the game thread inside hkPresent before the game's Present (resolve tick, "
      "captures, Remix submission). 'Remix OnFrame' is the Remix scene submission, 'render' the "
      "RenderD3D11 / Present call inside it. [GamePresent] / [PluginPerf] log the same numbers." },
    { "FO4.Stats.PresentWait", "Inside game Present",
      "Time spent inside the game's own Present: D3D11 frame-latency / GPU wait, or vsync." },
    { "FO4.Stats.Resolve", "Resolve",
      "SemanticCapture resolve loop: average and worst ms per tick, and how often it hit "
      "[Performance] ResolveBudgetMs and deferred the rest ([ResolveBudget] lines)." },
    { "FO4.Stats.Submission", "Remix submission / frame",
      "Per Remix frame: DrawInstance calls and the instances in them, retained registrations "
      "re-emitted, and static buckets the runtime replays without a call (held). Failed draws "
      "are shown when there are any." },
    { "FO4.Stats.Scene", "Scene",
      "Tracked drawables, buckets built this frame, and retained registrations alive in the runtime. "
      "Glass: shapes resolved as translucent glass since startup ([Materials] TranslucentGlass)." },
    { "FO4.Stats.Lod", "LOD chunks",
      "[Culling] LodEngineResidency: LOD chunks tracked, shown, and hidden because the engine hid them." },
    { "FO4.Stats.MeshOverrides", "Mesh overrides",
      "[Foliage] mesh overrides since startup: requests served by model path, fingerprint and shape "
      "name, misses, pending waits, and override meshes loaded / failed." },
    { "FO4.Stats.Vram", "VRAM",
      "Process-wide local video memory (DXGI, the game's D3D11 and Remix's Vulkan together) against "
      "the OS budget, and the Remix runtime's own allocated / used bytes. Sampled every ~60 frames." },
    { "FO4.Stats.Textures", "Texture upgrades",
      "In-place texture upgrades since startup ([TexUpgrade]): replaced of queued, dropped, failed, "
      "and fallback re-resolves. queued - replaced - dropped is roughly what is still in flight." },
    { "FO4.Stats.MaterialTable", "Material table",
      "[Materials] MaterialTable: rules and files read, the runtime's OpenPBR revision, and distinct materials "
      "classified since startup by source (rule, [material] override, smoothness fallback, none, hard exclusion), "
      "how many got a coat or a fuzz, and the largest classes." },
};

// ---- Inputs (written by other threads) ----
std::mutex g_inMutex;
struct RemixAcc {
    uint32_t frames = 0;
    uint64_t drawCalls = 0, drawInstances = 0, retainedEmitted = 0, drawFailed = 0;
    double   onFrameMs = 0.0, onFrameMax = 0.0, renderMs = 0.0;
    RemixFrame last;
    uint32_t resolveTicks = 0, budgetHits = 0;
    double   resolveMs = 0.0, resolveMax = 0.0, budgetMs = 0.0;
};
RemixAcc g_in;
std::atomic<uint64_t> g_remixAllocMiB{0}, g_remixUsedMiB{0};
// The last Remix frame, for the session report (kept whether or not the panel is on).
std::mutex g_latestMutex;
RemixFrame g_latest;
std::atomic<uint64_t> g_budgetHitsTotal{0};

// ---- Game-thread window ----
struct Window {
    uint32_t frames = 0;
    uint64_t sceneExec = 0, sceneSupp = 0, uiExec = 0, exceptExec = 0;
    uint64_t compExec = 0, compSupp = 0, dispExec = 0, dispSupp = 0, dispUi = 0, depthExec = 0;
    uint32_t presents = 0;
    double   frameMs = 0.0, frameMax = 0.0, hookMs = 0.0, hookMax = 0.0, presentMs = 0.0;
};
Window g_win;
RasterSuppress::FrameStats g_lastRaster;
std::chrono::steady_clock::time_point g_winStart{};

// Raster verdict + warning state.
uint32_t g_onWindows = 0;      // consecutive windows ON in the world under Remix
bool     g_warned = false;     // a warning is outstanding (logs the clear once)
std::chrono::steady_clock::time_point g_lastWarn{};

double Avg(uint64_t sum, uint32_t n) { return n ? (double)sum / (double)n : 0.0; }

void SetRow(int row, const char* text) { HostSettings::SetStatRow(row, text); }

void UpdateRows(const Window& w, const RemixAcc& r, double rasterDraws, bool rasterOn, bool insideUi) {
    char buf[512];
    const RasterSuppress::FrameStats& f = g_lastRaster;
    const uint32_t n = w.frames;

    // Game raster
    if (!f.drawHooks) {
        snprintf(buf, sizeof(buf), "UNMEASURED (draw hooks not installed)");
    } else if (rasterOn) {
        char gpu[48] = "";
        if (f.sceneGpuMs >= 0.0f) snprintf(gpu, sizeof(gpu), ", %.2f ms GPU", f.sceneGpuMs);
        const bool shown = WindowManager::IsOutputVisible();
        snprintf(buf, sizeof(buf), "ON - %.0f draws/frame%s%s%s", rasterDraws, gpu,
                 insideUi ? " (inside the UI phase)" : "",
                 shown ? " (UNDER THE REMIX OUTPUT)" : " (game frame shown)");
    } else {
        snprintf(buf, sizeof(buf), "OFF (%.0f scene draws/frame)", rasterDraws);
    }
    SetRow(kRowRaster, buf);

    snprintf(buf, sizeof(buf), "executed %.1f | suppressed %.1f | UI %.1f | exceptions %.1f | with depth %.1f%s",
             Avg(w.sceneExec, n), Avg(w.sceneSupp, n), Avg(w.uiExec, n), Avg(w.exceptExec, n),
             Avg(w.depthExec, n),
             f.uiRtKnown ? "" : " (UI RT unknown: all count as scene)");
    SetRow(kRowRasterDraws, buf);

    if (!f.computeHooks) snprintf(buf, sizeof(buf), "not hooked");
    else snprintf(buf, sizeof(buf), "executed %.1f | suppressed %.1f | UI %.1f",
                  Avg(w.dispExec, n), Avg(w.dispSupp, n), Avg(w.dispUi, n));
    SetRow(kRowRasterCompute, buf);

    if (w.compExec) snprintf(buf, sizeof(buf), "RAN (%.1f draws/frame)", Avg(w.compExec, n));
    else if (w.compSupp) snprintf(buf, sizeof(buf), "suppressed (%.1f draws/frame)", Avg(w.compSupp, n));
    else snprintf(buf, sizeof(buf), "not seen");
    SetRow(kRowRasterComposite, buf);

    const WindowManager::GateStatus g = WindowManager::GetGateStatus();
    snprintf(buf, sizeof(buf), "%s (%s) | latch %s%s | %llu flips",
             g.remix ? "Remix frame" : "game frame", g.reason ? g.reason : "?",
             g.latch ? "on" : "off", g.holding ? " | holding (no scene mesh)" : "",
             (unsigned long long)g.flips);
    SetRow(kRowRasterGate, buf);

    snprintf(buf, sizeof(buf), "SuppressGameRaster=%d Compute=%d Composite=%d | UI RT %s | output %s",
             g_config.suppressGameRaster ? 1 : 0, g_config.suppressGameCompute ? 1 : 0,
             g_config.suppressBackbufferComposite ? 1 : 0, f.uiRtKnown ? "detected" : "NOT detected",
             WindowManager::IsOutputVisible() ? "Remix" : "game");
    SetRow(kRowRasterSettings, buf);

    const double frameAvg = w.presents ? w.frameMs / w.presents : 0.0;
    snprintf(buf, sizeof(buf), "%.2f ms avg (%.1f fps) | worst %.2f ms", frameAvg,
             frameAvg > 0.0 ? 1000.0 / frameAvg : 0.0, w.frameMax);
    SetRow(kRowFrame, buf);

    snprintf(buf, sizeof(buf), "%.2f ms avg, max %.2f ms | Remix OnFrame %.2f ms (max %.2f), render %.2f ms",
             w.presents ? w.hookMs / w.presents : 0.0, w.hookMax,
             r.frames ? r.onFrameMs / r.frames : 0.0, r.onFrameMax,
             r.frames ? r.renderMs / r.frames : 0.0);
    SetRow(kRowPluginCpu, buf);

    snprintf(buf, sizeof(buf), "%.2f ms avg", w.presents ? w.presentMs / w.presents : 0.0);
    SetRow(kRowPresentWait, buf);

    snprintf(buf, sizeof(buf), "%.2f ms/tick avg, max %.2f | budget %.1f ms hit %u of %u ticks (%llu total)",
             r.resolveTicks ? r.resolveMs / r.resolveTicks : 0.0, r.resolveMax, r.budgetMs,
             r.budgetHits, r.resolveTicks,
             (unsigned long long)g_budgetHitsTotal.load(std::memory_order_relaxed));
    SetRow(kRowResolve, buf);

    if (r.frames) {
        char failed[48] = "";
        if (r.drawFailed) snprintf(failed, sizeof(failed), " | FAILED %.1f", Avg(r.drawFailed, r.frames));
        snprintf(buf, sizeof(buf), "%.0f draw calls, %.0f instances | retained re-emitted %.0f | held static %zu%s",
                 Avg(r.drawCalls, r.frames), Avg(r.drawInstances, r.frames),
                 Avg(r.retainedEmitted, r.frames), r.last.heldStatic, failed);
    } else {
        snprintf(buf, sizeof(buf), "no Remix frame in the last 0.5 s");
    }
    SetRow(kRowSubmission, buf);

    snprintf(buf, sizeof(buf), "drawables %zu | buckets %zu | retained registered %zu | glass %llu",
             r.last.drawables, r.last.buckets, r.last.retainedRegistered,
             (unsigned long long)Glass::ClassifiedCount());
    SetRow(kRowScene, buf);

    if (r.last.lodEngine) {
        snprintf(buf, sizeof(buf), "tracked %llu | shown %zu | hidden by engine %zu",
                 (unsigned long long)r.last.lodTracked, r.last.lodShown, r.last.lodHidden);
    } else {
        snprintf(buf, sizeof(buf), "LodEngineResidency off");
    }
    SetRow(kRowLod, buf);

    if (g_config.foliageMeshOverrides) {
        MeshOverride::Counters m = MeshOverride::GetCounters();
        snprintf(buf, sizeof(buf), "path %llu | fp %llu | seg %llu (+%llu dropped) | miss %llu | pending waits %llu | "
                 "loaded %u, failed %u",
                 (unsigned long long)m.path, (unsigned long long)m.fp, (unsigned long long)m.seg,
                 (unsigned long long)m.segDropped,
                 (unsigned long long)m.miss, (unsigned long long)m.pending, m.loaded, m.failed);
    } else {
        snprintf(buf, sizeof(buf), "off ([Foliage] mesh overrides)");
    }
    SetRow(kRowMeshOverrides, buf);

    uint64_t used = 0, budget = 0;
    PresentHook::GetVramBudgetSnapshot(&used, &budget);
    snprintf(buf, sizeof(buf), "process %llu / %llu MiB (%.0f%%) | Remix allocated %llu, used %llu MiB",
             (unsigned long long)used, (unsigned long long)budget,
             budget ? 100.0 * (double)used / (double)budget : 0.0,
             (unsigned long long)g_remixAllocMiB.load(std::memory_order_relaxed),
             (unsigned long long)g_remixUsedMiB.load(std::memory_order_relaxed));
    SetRow(kRowVram, buf);

    BsExtraction::InPlaceTextureCounters t = BsExtraction::GetInPlaceTextureCounters();
    snprintf(buf, sizeof(buf), "replaced %llu of %llu queued | dropped %llu | failed %llu | fallbacks %llu%s",
             (unsigned long long)t.replaced, (unsigned long long)t.queued, (unsigned long long)t.dropped,
             (unsigned long long)t.failed, (unsigned long long)t.fallbacks,
             BsExtraction::InPlaceTextureUpgradeActive() ? "" : " (in-place inactive)");
    SetRow(kRowTextures, buf);

    SetRow(kRowMaterialTable, MaterialLayers::StatsText().c_str());
}

}  // namespace

const char* RowKey(int row)     { return row >= 0 && row < kRowCount ? kRows[row].key : ""; }
const char* RowLabel(int row)   { return row >= 0 && row < kRowCount ? kRows[row].label : ""; }
const char* RowTooltip(int row) { return row >= 0 && row < kRowCount ? kRows[row].tip : ""; }

void NotePresent(double frameMs, double hookMs, double presentMs) {
    if (!g_config.statsPanel) return;
    Window& w = g_win;
    ++w.presents;
    w.frameMs += frameMs;
    w.frameMax = (std::max)(w.frameMax, frameMs);
    w.hookMs += hookMs;
    w.hookMax = (std::max)(w.hookMax, hookMs);
    w.presentMs += presentMs;
}

void NoteRemixFrame(const RemixFrame& f) {
    {
        std::lock_guard<std::mutex> lock(g_latestMutex);
        g_latest = f;
    }
    if (!g_config.statsPanel) return;
    std::lock_guard<std::mutex> lock(g_inMutex);
    ++g_in.frames;
    g_in.drawCalls += f.drawCalls;
    g_in.drawInstances += f.drawInstances;
    g_in.retainedEmitted += f.retainedEmitted;
    g_in.drawFailed += f.drawFailed;
    g_in.onFrameMs += f.onFrameMs;
    g_in.onFrameMax = (std::max)(g_in.onFrameMax, f.onFrameMs);
    g_in.renderMs += f.renderMs;
    g_in.last = f;
}

RemixFrame LatestRemixFrame() {
    std::lock_guard<std::mutex> lock(g_latestMutex);
    return g_latest;
}

void NoteRemixVram(uint64_t allocatedMiB, uint64_t usedMiB) {
    g_remixAllocMiB.store(allocatedMiB, std::memory_order_relaxed);
    g_remixUsedMiB.store(usedMiB, std::memory_order_relaxed);
}

void RemixVramMiB(uint64_t& allocatedMiB, uint64_t& usedMiB) {
    allocatedMiB = g_remixAllocMiB.load(std::memory_order_relaxed);
    usedMiB = g_remixUsedMiB.load(std::memory_order_relaxed);
}

void NoteResolveTick(double spentMs, double budgetMs, bool budgetHit) {
    if (budgetHit) g_budgetHitsTotal.fetch_add(1, std::memory_order_relaxed);
    if (!g_config.statsPanel) return;
    std::lock_guard<std::mutex> lock(g_inMutex);
    ++g_in.resolveTicks;
    g_in.resolveMs += spentMs;
    g_in.resolveMax = (std::max)(g_in.resolveMax, spentMs);
    g_in.budgetMs = budgetMs;
    if (budgetHit) ++g_in.budgetHits;
}

void Tick() {
    if (!g_config.statsPanel) return;
    const RasterSuppress::FrameStats f = RasterSuppress::LastFrameStats();
    g_lastRaster = f;
    Window& w = g_win;
    ++w.frames;
    w.sceneExec += f.sceneExecuted;
    w.sceneSupp += f.sceneSuppressed;
    w.uiExec += f.uiExecuted;
    w.exceptExec += f.exceptionExecuted;
    w.compExec += f.compositeExecuted;
    w.compSupp += f.compositeSuppressed;
    w.dispExec += f.dispatchExecuted;
    w.dispSupp += f.dispatchSuppressed;
    w.dispUi += f.dispatchUi;
    w.depthExec += f.depthExecuted;

    const auto now = std::chrono::steady_clock::now();
    if (g_winStart.time_since_epoch().count() == 0) g_winStart = now;
    if (std::chrono::duration<double, std::milli>(now - g_winStart).count() < kWindowMs) return;
    g_winStart = now;

    const Window win = w;
    w = Window{};
    RemixAcc remix;
    {
        std::lock_guard<std::mutex> lock(g_inMutex);
        remix = g_in;
        const RemixFrame last = g_in.last;
        const double budget = g_in.budgetMs;
        g_in = RemixAcc{};
        g_in.last = last;        // latest snapshot survives an empty window
        g_in.budgetMs = budget;
    }

    // ---- Raster verdict: measured executed scene draws, not the setting ----
    const double sceneAvg = Avg(win.sceneExec, win.frames);
    const double depthAvg = Avg(win.depthExec, win.frames);
    const bool insideUi = sceneAvg <= kRasterOnDraws && depthAvg > kRasterOnDepthDraws;
    const bool rasterOn = f.drawHooks && (sceneAvg > kRasterOnDraws || insideUi);
    const double rasterDraws = insideUi ? depthAvg : sceneAvg;
    const bool worldActive = !LoadingMenuWatch::Installed() || LoadingMenuWatch::WorldActive();
    // The raster view's handover runs the game's raster under Remix on purpose.
    const bool underRemix = rasterOn && worldActive && WindowManager::IsOutputVisible() &&
                            !WindowManager::RasterViewRequested();
    // Two consecutive windows (1 s) so a gate flip's transition frames never warn.
    g_onWindows = underRemix ? g_onWindows + 1 : 0;
    if (g_onWindows >= 2) {
        const double sinceWarn = std::chrono::duration<double>(now - g_lastWarn).count();
        if (!g_warned || sinceWarn >= kWarnRepeatSec) {
            g_warned = true;
            g_lastWarn = now;
            char gpu[40] = "";
            if (f.sceneGpuMs >= 0.0f) snprintf(gpu, sizeof(gpu), " (%.2f ms GPU)", f.sceneGpuMs);
            _MESSAGE("FO4RemixPlugin: [RasterStat] WARNING game raster running under Remix: %.0f draws/frame%s | "
                     "scene=%.0f depth=%.0f%s suppressed=%.0f ui=%.0f dispatch=%.0f composite=%.1f | "
                     "SuppressGameRaster=%d uiRT=%d gate=%s",
                     rasterDraws, gpu, sceneAvg, depthAvg, insideUi ? " (inside UI phase)" : "", Avg(win.sceneSupp, win.frames), Avg(win.uiExec, win.frames),
                     Avg(win.dispExec, win.frames), Avg(win.compExec, win.frames),
                     g_config.suppressGameRaster ? 1 : 0, f.uiRtKnown ? 1 : 0,
                     WindowManager::GetGateStatus().reason);
        }
    } else if (g_warned && !underRemix) {
        g_warned = false;
        _MESSAGE("FO4RemixPlugin: [RasterStat] game raster no longer running under Remix (%.0f scene draws/frame)",
                 rasterDraws);
    }

    // Row text only matters while someone can see it.
    if (WindowManager::IsMenuOpen()) UpdateRows(win, remix, rasterDraws, rasterOn, insideUi);
}

}  // namespace PluginStats
