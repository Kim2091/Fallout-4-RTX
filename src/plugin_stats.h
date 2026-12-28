#pragma once

#include <cstddef>
#include <cstdint>

// ---------------------------------------------------------------------------
// Statistics panel (2026-09-28, [Diagnostics] StatsPanel).
//
// A read-only "Statistics" section at the top of the Remix dev menu's Host
// Settings tab, refreshed twice a second while the menu is open. Every row
// is a host-settings ENUM registered READ_ONLY with a single label that holds
// the row's text; re-registering an existing key replaces its label in place
// (remixapi_RegisterHostSetting contract), so the runtime needs no change.
//
// The headline row is the game-raster indicator: it reports what the draw
// hooks actually FORWARDED to the driver (RasterSuppress::LastFrameStats),
// not what SuppressGameRaster says. It reads ON whenever the executed scene
// draws (outside the UI phase) average more than a small threshold, and a
// rate-limited
//   [RasterStat] WARNING game raster running under Remix: N draws/frame
// line is logged while that happens in the world with the Remix output shown.
//
// Collection reuses counters the plugin already keeps; the per-frame cost is
// a handful of adds. Text formatting and row updates only run while the menu
// is open.
// ---------------------------------------------------------------------------
namespace PluginStats {

    enum Row : int {
        kRowRaster = 0,
        kRowRasterDraws,
        kRowRasterCompute,
        kRowRasterComposite,
        kRowRasterGate,
        kRowRasterSettings,
        kRowFrame,
        kRowPluginCpu,
        kRowPresentWait,
        kRowResolve,
        kRowSubmission,
        kRowScene,
        kRowLod,
        kRowMeshOverrides,
        kRowVram,
        kRowTextures,
        kRowMaterialTable,
        kRowCount
    };
    const char* RowKey(int row);
    const char* RowLabel(int row);
    const char* RowTooltip(int row);

    // Game thread, every Present (hkPresent's timing): present-to-present,
    // plugin work in hkPresent before the game's Present, time inside it.
    void NotePresent(double frameMs, double hookMs, double presentMs);

    // RemixRenderer::OnFrame, once per Remix frame (any single thread).
    struct RemixFrame {
        uint32_t drawCalls = 0;         // DrawInstance calls that succeeded
        uint32_t drawInstances = 0;     // instances in them (GPU-instanced batches count each)
        uint32_t retainedEmitted = 0;   // retained registrations re-emitted this frame
        uint32_t drawFailed = 0;        // DrawInstance faults / errors
        size_t   drawables = 0;
        size_t   buckets = 0;
        size_t   retainedRegistered = 0;
        size_t   heldStatic = 0;        // dirty-driven static buckets replayed by the runtime
        uint64_t lodTracked = 0;
        size_t   lodShown = 0;
        size_t   lodHidden = 0;
        bool     lodEngine = false;     // [Culling] LodEngineResidency
        double   onFrameMs = 0.0;       // whole OnFrame
        double   renderMs = 0.0;        // RemixAPI::RenderD3D11 / Present inside it
        uint32_t lights = 0;            // Remix lights alive
    };
    void NoteRemixFrame(const RemixFrame& f);
    // The last frame NoteRemixFrame saw (zeros before the first), any thread.
    RemixFrame LatestRemixFrame();
    // Remix-side VRAM (remixapi GetVramStats), when sampled.
    void NoteRemixVram(uint64_t allocatedMiB, uint64_t usedMiB);
    // The last sampled Remix VRAM (0 before the first sample).
    void RemixVramMiB(uint64_t& allocatedMiB, uint64_t& usedMiB);
    // SemanticCapture::Tick's resolve loop, once per tick.
    void NoteResolveTick(double spentMs, double budgetMs, bool budgetHit);

    // Game thread, once per Present after RasterSuppress::NotifyFrameEnd.
    void Tick();
}
