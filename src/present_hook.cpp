#include "present_hook.h"
#include "alpha_census.h"
#include "bs_extraction.h"
#include "fill_lights_game.h"
#include "fixture_lights_game.h"
#include "config.h"
#include "draw_capture.h"
#include "raster_suppress.h"
#include "game_side_patches.h"
#include "guest_menus.h"
#include "hook_chain.h"
#include "hook_chain_probe.h"
#include "interface3d_capture.h"
#include "menu_screen_projector.h"
#include "pipboy_screen_feed.h"
#include "plant_look.h"
#include "screen_menu_capture.h"
#include "fo4_diagnostics.h"
#include "host_settings.h"
#include "plugin_stats.h"
#include "report/report.h"
#include "remix_api.h"
#include "remix_renderer.h"
#include "projected_decals.h"
#include "camera.h"
#include "semantic_capture.h"
#include "scene_grade.h"
#include "weather_bridge.h"
#include "game_lut.h"
#include "imagespace_bridge.h"
#include "lens_flares.h"
#include "loading_menu_watch.h"
#include "window_lights_game.h"
#include "window_manager.h"
#include "workshop_highlight.h"
#include "fo4_tracy.h"
#include "perf_log.h"

#include <d3d11.h>
#include <dxgi.h>
#include <dxgi1_4.h>   // IDXGIAdapter3::QueryVideoMemoryInfo ([VRAM] log)
#include <atomic>
#include <chrono>
#include <mutex>
#include <vector>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

// Latest process-local adapter memory reading, published by the [VRAM]
// telemetry block in HookedPresent (~every 60 frames) and consumed by
// SemanticCapture::Tick's pressure force-eviction via
// PresentHook::GetVramBudgetSnapshot (2026-07-20). Zero until first query.
// Swapchain backbuffer identity, refreshed each Present and read by the
// OM hook to spot the engine's final composite. Raw pointer for comparison
// only -- never dereferenced, and re-read every frame so a resize that
// recreates the buffers cannot leave a stale match.
static std::atomic<ID3D11Texture2D*> g_backbufferTex{nullptr};

bool PresentHook::BackbufferMayBeUiRT() {
    return LoadingMenuWatch::MainMenuOpen() && !LoadingMenuWatch::LoadingOpen();
}

// True when tex is the swapchain backbuffer and the backbuffer may not be
// the UI RT right now (see BackbufferMayBeUiRT).
static bool IsExcludedBackbuffer(ID3D11Texture2D* tex) {
    return tex && tex == g_backbufferTex.load(std::memory_order_relaxed) &&
           !PresentHook::BackbufferMayBeUiRT();
}

static std::atomic<uint64_t> g_vramUsedMiB{0};
static std::atomic<uint64_t> g_vramBudgetMiB{0};

bool PresentHook::GetVramBudgetSnapshot(uint64_t* usedMiB, uint64_t* budgetMiB) {
    const uint64_t used   = g_vramUsedMiB.load(std::memory_order_relaxed);
    const uint64_t budget = g_vramBudgetMiB.load(std::memory_order_relaxed);
    if (usedMiB)   *usedMiB   = used;
    if (budgetMiB) *budgetMiB = budget;
    return budget != 0;
}

#include "f4se_common/f4se_version.h"
#include "f4se/PluginAPI.h"

typedef HRESULT(STDMETHODCALLTYPE* PFN_Present)(IDXGISwapChain*, UINT, UINT);
static PFN_Present g_originalPresent = nullptr;

// Game readiness — set by F4SE message handler in main.cpp
extern std::atomic<bool> g_gameDataReady;

// UI RT detection uses two hooks together:
//   ClearRTV: records R8G8B8A8_UNORM candidates cleared with {0,0,0,0}
//   OMSetRTs: checks if a sole-bound RT was a ClearRTV candidate
// The intersection uniquely identifies the UI RT — GBuffer R8G8B8A8_UNORM
// targets are only MRT-bound (never sole). The backbuffer is cleared to opaque
// black and sole-bound during loads, so it counts only at the main menu
// (PresentHook::BackbufferMayBeUiRT).
typedef void (STDMETHODCALLTYPE* PFN_OMSetRenderTargets)(
    ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*);
static PFN_OMSetRenderTargets g_originalOMSetRTs = nullptr;
typedef void (STDMETHODCALLTYPE* PFN_ClearRenderTargetView)(
    ID3D11DeviceContext*, ID3D11RenderTargetView*, const FLOAT[4]);
static PFN_ClearRenderTargetView g_originalClearRTV = nullptr;

// ---------------------------------------------------------------------------
// Grouped state objects — replaces scattered file-scope globals
// ---------------------------------------------------------------------------

// Remix lifecycle. Everything runs on the game's render thread inside
// hkPresent: the game's D3D11 device is the Remix device, so there is no
// separate Remix thread, window, or camera hand-off any more.
static struct RemixState {
    bool                     initAttempted = false;
    std::atomic<bool>        ready { false };
    uint32_t                 gameWidth = 1280;
    uint32_t                 gameHeight = 720;
    HWND                     gameHwnd = nullptr;
} g_remix;

// UI readback ring. Captures map with DO_NOT_WAIT so the game thread never
// blocks on the GPU. With a single staging texture that relied on the copy
// queued last present being finished by this one; since Remix's path
// tracing runs in the game's own command stream the GPU sits more than a
// frame behind, the map failed nearly every present and the overlay froze
// until something (Pip-Boy, menus) slowed the frame down. Three slots let
// each capture map the newest copy the GPU has finished while newer ones
// are still in flight. Render thread only.
struct StagingRing {
    static constexpr int kSlots = 3;
    ID3D11Texture2D* tex[kSlots] = {};
    uint64_t         queued[kSlots] = {};   // present stamp of a pending copy; 0 = free
    // Event query ended right after each slot's copy ([Performance]
    // FenceOverlayReadback). Under DXVK a Map on a copy the GPU has not
    // finished synchronizes with the CS thread even with DO_NOT_WAIT, which
    // can hold the render thread for a whole frame; the slot is only mapped
    // once its query has signaled (polled with DONOTFLUSH). Null = unfenced.
    ID3D11Query*     done[kSlots] = {};

    bool Create(ID3D11Device* device, const D3D11_TEXTURE2D_DESC& desc) {
        Release();
        for (auto& t : tex) {
            if (FAILED(device->CreateTexture2D(&desc, nullptr, &t))) {
                Release();
                return false;
            }
        }
        D3D11_QUERY_DESC qd = {};
        qd.Query = D3D11_QUERY_EVENT;
        for (auto& q : done) {
            if (FAILED(device->CreateQuery(&qd, &q))) q = nullptr;
        }
        return true;
    }
    void Release() {
        for (int i = 0; i < kSlots; ++i) {
            if (tex[i]) tex[i]->Release();
            tex[i] = nullptr;
            if (done[i]) done[i]->Release();
            done[i] = nullptr;
            queued[i] = 0;
        }
    }
    bool CopyFinished(ID3D11DeviceContext* ctx, int s) const {
        if (!g_config.fenceOverlayReadback || !done[s]) return true;
        return ctx->GetData(done[s], nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK;
    }
    bool Valid() const { return tex[0] != nullptr; }
    void DropPending() { for (auto& q : queued) q = 0; }

    // Maps the newest finished copy and drops any older pending ones.
    // Returns the mapped slot (Unmap it before queueing), or -1.
    int MapNewest(ID3D11DeviceContext* ctx, D3D11_MAPPED_SUBRESOURCE* out) {
        int order[kSlots];
        int n = 0;
        for (int i = 0; i < kSlots; ++i) if (queued[i]) order[n++] = i;
        std::sort(order, order + n, [&](int a, int b) { return queued[a] > queued[b]; });
        for (int k = 0; k < n; ++k) {
            const int s = order[k];
            if (!CopyFinished(ctx, s)) continue;
            if (SUCCEEDED(ctx->Map(tex[s], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, out))) {
                const uint64_t stamp = queued[s];
                for (auto& q : queued) if (q && q <= stamp) q = 0;
                return s;
            }
        }
        return -1;
    }
    // Queues a copy into a free slot; false when every slot is still in flight.
    bool Queue(ID3D11DeviceContext* ctx, ID3D11Resource* src, uint64_t presentIdx) {
        for (int i = 0; i < kSlots; ++i) {
            if (!queued[i]) {
                ctx->CopyResource(tex[i], src);
                if (done[i]) ctx->End(done[i]);
                queued[i] = presentIdx + 1;
                return true;
            }
        }
        return false;
    }
};

// Overlay capture from game UI render target
static struct OverlayCapture {
    StagingRing              staging;
    uint32_t                 stagingWidth = 0;
    uint32_t                 stagingHeight = 0;
    DXGI_FORMAT              stagingFormat = DXGI_FORMAT_UNKNOWN;

    std::mutex               mutex;
    std::vector<uint8_t>     pixels;
    uint32_t                 width = 0;
    uint32_t                 height = 0;
    DXGI_FORMAT              dxgiFormat = DXGI_FORMAT_UNKNOWN;
    std::atomic<bool>        ready { false };
} g_overlay;

// UI render target detection state
static struct UIDetectionState {
    ID3D11Texture2D*         renderTarget = nullptr;
    bool                     locked = false;
    std::atomic<bool>        clearedThisFrame { false };
    std::atomic<bool>        drawnThisFrame { false };
    bool                     contextHooked = false;

    // STICKY bound state (2026-07-11 save-picker freeze fix). drawnThisFrame
    // only fires on OMSetRenderTargets EVENTS; in pure-UI modes (main-menu
    // popups) the engine can leave the UI RT bound across many frames with
    // no rebind, so event-only tracking read as "not drawn" and the capture
    // below froze on the last frame before the popup. Set on a matching
    // bind, cleared on any other bind. Same-render-thread ordering.
    std::atomic<bool>        currentlyBound { false };

    // Liveness stamp (present index of the last matching bind/clear) driving
    // the stale-lock auto-unlock: if the engine switches or recreates its
    // interface RT (load transitions), a permanent lock would freeze the
    // overlay forever AND -- under raster suppression -- swallow every draw
    // to the NEW UI RT. After kUiStaleUnlockFrames without activity the lock
    // drops, suppression goes dormant (RasterSuppress::NotifyUiRT(null)),
    // and detection re-runs to find the current RT.
    std::atomic<uint64_t>    lastActivityPresent { 0 };

    static constexpr int     kMaxClearCandidates = 8;
    ID3D11Texture2D*         clearCandidates[kMaxClearCandidates] = {};
    int                      clearCandidateCount = 0;
    int                      presentCallCount = 0;
} g_ui;

// ---------------------------------------------------------------------------
// Multi-layer UI capture (2026-07-18). FO4's Scaleform UI is NOT one
// surface: the HUD/interface RT, the main menu, the Pip-Boy, and terminals
// each composite into their OWN render target, so the single locked-RT
// capture only ever shipped the HUD layer (user: "only VATS and the main
// game ui work; pause menu partially"). Every Scaleform target shares one
// fingerprint -- an R8G8B8A8 DEFAULT-usage texture cleared to TRANSPARENT
// BLACK at the start of its UI pass, then sole-bound and drawn. Track the
// frame's ordered set of such layers (clear order == Scaleform render
// order, bottom-most first); the Present capture composites them all into
// the one overlay image DrawScreenOverlay ships. All state is owned by the
// game render thread like g_ui above.
// ---------------------------------------------------------------------------
static struct MultiLayerUI {
    static constexpr int kMaxLayers = 8;
    struct Layer {
        ID3D11Texture2D* tex = nullptr;   // AddRef'd for the frame
        uint32_t         w = 0, h = 0;
        bool             bound = false;   // sole-bound at least once this frame
        // Composited above the interface RT (screen-space menu capture: the
        // mouse cursor draws over everything).
        bool             top = false;
        // [Overlay] PipboyUseFinalTarget: a same-sized, non-layer target
        // sole-bound AFTER this layer in the same frame (run 36: the Pip-Boy
        // renderer's second 876x700 target, one draw). AddRef'd for the frame.
        ID3D11Texture2D* finalTex = nullptr;
    };
    Layer layers[kMaxLayers];
    // Source a panel layer is presented from: its final target when
    // PipboyUseFinalTarget is on and one was drawn this frame.
    static ID3D11Texture2D* Source(const Layer& L);
    int   count = 0;

    // Per-SOURCE staging pool (2026-07-20: keyed by source texture identity,
    // not size — the map-first capture holds one queued copy per source
    // across frames, and two same-sized layers, e.g. HUD + a screen-sized
    // menu, must not overwrite each other's pending copy). `src` is an
    // identity compare only, no ref held; a recycled pointer at worst reads
    // one stale frame before the next copy refreshes it.
    struct Staging {
        StagingRing      ring;
        ID3D11Texture2D* src = nullptr;
        uint32_t         w = 0, h = 0;
        uint64_t         lastUse = 0;          // present index, for eviction
    };
    Staging stagings[kMaxLayers];

    // Screen-sized premultiplied composite scratch.
    std::vector<uint8_t> composite;

    // Pip-Boy screen feed source (2026-07-18 v2): identity of the layer
    // whose pixels are being routed onto the Screen:0 mesh (see
    // PipboyScreenFeed). Identity compare only -- no ref held. Cleared on
    // the load reset with the rest of the state.
    ID3D11Texture2D* pipboyFeedLayer = nullptr;

    // Diag: signature of the last logged layer set ([UILayer] on change).
    uint64_t lastLogSig = 0;
    int      logCount = 0;

    void ReleaseFrameLayers() {
        for (int i = 0; i < count; ++i) {
            if (layers[i].tex) layers[i].tex->Release();
            if (layers[i].finalTex) layers[i].finalTex->Release();
            layers[i] = {};
        }
        count = 0;
    }
    void ReleaseStagings() {
        for (auto& s : stagings) {
            s.ring.Release();
            s = {};
        }
    }
} g_uiLayers;

ID3D11Texture2D* MultiLayerUI::Source(const Layer& L) {
    return (g_config.pipboyUseFinalTarget && L.finalTex) ? L.finalTex : L.tex;
}

// Fetch (or create) the staging slot for a source layer texture. Keyed by
// source identity; a size change for the same source recreates the staging
// (and drops any pending copy). When the pool is full the least-recently
// used slot is evicted. Render thread only.
static MultiLayerUI::Staging* GetLayerStaging(ID3D11Device* device,
                                              ID3D11Texture2D* src,
                                              uint32_t w, uint32_t h,
                                              uint64_t presentIdx) {
    int freeSlot = -1;
    int lruSlot = -1;
    uint64_t lruStamp = UINT64_MAX;
    MultiLayerUI::Staging* found = nullptr;
    for (int i = 0; i < MultiLayerUI::kMaxLayers; ++i) {
        auto& s = g_uiLayers.stagings[i];
        const bool live = s.ring.Valid();
        if (live && s.src == src) { found = &s; break; }
        if (!live && freeSlot < 0) freeSlot = i;
        if (live && s.lastUse < lruStamp) { lruStamp = s.lastUse; lruSlot = i; }
    }
    if (found) {
        if (found->w == w && found->h == h) {
            found->lastUse = presentIdx;
            return found;
        }
        found->ring.Release();
        *found = {};                        // size changed: rebuild below
    }
    MultiLayerUI::Staging* slot = found;
    if (!slot) {
        if (freeSlot >= 0) {
            slot = &g_uiLayers.stagings[freeSlot];
        } else if (lruSlot >= 0) {
            slot = &g_uiLayers.stagings[lruSlot];
            slot->ring.Release();
            *slot = {};
        } else {
            return nullptr;
        }
    }
    D3D11_TEXTURE2D_DESC d = {};
    d.Width = w;
    d.Height = h;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_STAGING;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (!slot->ring.Create(device, d)) return nullptr;
    slot->src = src;
    slot->w = w;
    slot->h = h;
    slot->lastUse = presentIdx;
    return slot;
}

// On-screen size of a panel layer: the largest size that fits the screen with
// the layer's aspect ratio (shown centered).
static void PanelSize(uint32_t sw, uint32_t sh, uint32_t dw, uint32_t dh,
                      uint32_t& tw, uint32_t& th) {
    const float fit = (std::min)((float)dw / sw, (float)dh / sh);
    tw = (std::max)(1u, (uint32_t)(sw * fit));
    th = (std::max)(1u, (uint32_t)(sh * fit));
}

// Blend one mapped premultiplied-alpha layer into the screen-sized
// premultiplied composite. Screen-sized layers blend 1:1; other sizes
// (the 876x700 menu target when no screen mesh shows it) are sized by
// PanelSize, centered, bilinear (premultiplied space is the correct domain
// for filtering).
static void BlendLayerIntoComposite(const uint8_t* src, uint32_t srcPitch,
                                    uint32_t sw, uint32_t sh,
                                    uint8_t* dst, uint32_t dw, uint32_t dh) {
    auto blendPx = [](uint8_t* d, const uint8_t* s) {
        const uint32_t a = s[3];
        if (a == 0) return;
        const uint32_t ia = 255u - a;
        d[0] = (uint8_t)(s[0] + (d[0] * ia + 127u) / 255u);
        d[1] = (uint8_t)(s[1] + (d[1] * ia + 127u) / 255u);
        d[2] = (uint8_t)(s[2] + (d[2] * ia + 127u) / 255u);
        d[3] = (uint8_t)(a + (d[3] * ia + 127u) / 255u);
    };
    if (sw == dw && sh == dh) {
        for (uint32_t y = 0; y < sh; ++y) {
            const uint8_t* srow = src + (size_t)y * srcPitch;
            uint8_t* drow = dst + (size_t)y * dw * 4;
            for (uint32_t x = 0; x < sw; ++x) {
                blendPx(drow + x * 4, srow + x * 4);
            }
        }
        return;
    }
    uint32_t tw, th;
    PanelSize(sw, sh, dw, dh, tw, th);
    // Signed, so a panel larger than the screen is cropped, not wrapped.
    const int64_t ox = ((int64_t)dw - tw) / 2;
    const int64_t oy = ((int64_t)dh - th) / 2;
    const uint32_t x0 = ox < 0 ? (uint32_t)-ox : 0u;
    const uint32_t y0 = oy < 0 ? (uint32_t)-oy : 0u;
    const uint32_t x1 = (uint32_t)(std::min)((int64_t)tw, (int64_t)dw - ox);
    const uint32_t y1 = (uint32_t)(std::min)((int64_t)th, (int64_t)dh - oy);
    for (uint32_t y = y0; y < y1; ++y) {
        const float syf = (y + 0.5f) * sh / th - 0.5f;
        const int32_t sy0 = (std::max)(0, (int32_t)syf);
        const int32_t sy1 = (std::min)((int32_t)sh - 1, sy0 + 1);
        const float fy = syf - sy0;
        const uint8_t* r0 = src + (size_t)sy0 * srcPitch;
        const uint8_t* r1 = src + (size_t)sy1 * srcPitch;
        uint8_t* drow = dst + (size_t)(oy + y) * dw * 4;
        for (uint32_t x = x0; x < x1; ++x) {
            const float sxf = (x + 0.5f) * sw / tw - 0.5f;
            const int32_t sx0 = (std::max)(0, (int32_t)sxf);
            const int32_t sx1 = (std::min)((int32_t)sw - 1, sx0 + 1);
            const float fx = sxf - sx0;
            uint8_t px[4];
            for (int c = 0; c < 4; ++c) {
                const float top = r0[sx0 * 4 + c] * (1.0f - fx) + r0[sx1 * 4 + c] * fx;
                const float bot = r1[sx0 * 4 + c] * (1.0f - fx) + r1[sx1 * 4 + c] * fx;
                px[c] = (uint8_t)(top * (1.0f - fy) + bot * fy + 0.5f);
            }
            blendPx(drow + (size_t)(ox + x) * 4, px);
        }
    }
}

// ---------------------------------------------------------------------------
// UI glow A/B ([Overlay] UiAlphaMode / UiAlphaCutoff / UiGamma). Converts a
// premultiplied UI image (the Scaleform RT, or the multi-layer composite)
// into the straight-alpha image DrawScreenOverlay composites.
//   UiAlphaMode 0: un-premultiply -> the runtime re-weights by alpha, so the
//     result equals a premultiplied-over composite (Scaleform-correct).
//   UiAlphaMode 1: pass colour through as if it were straight -> the runtime
//     weights it by alpha again (a^2 falloff on glow and soft edges).
// Cutoff drops faint pixels; gamma re-encodes straight colour. Mode 0 with
// no cutoff/gamma is bit-identical to the old inline loops.
// ---------------------------------------------------------------------------
// Alpha cutoff the CPU pass applies: drops a <= cut (8-bit). 0 = off.
static uint32_t UiAlphaCutoff8() {
    return (uint32_t)(g_config.overlayUiAlphaCutoff * 255.0f + 0.5f);
}

// Gamma is CPU-only. The cutoff also runs on the GPU path when the runtime
// exports DrawScreenOverlayD3D11Ex; older runtimes need the CPU pass for it.
static bool UiNeedsCpuOnlyProcessing() {
    return g_config.overlayUiGamma != 0 ||
           (UiAlphaCutoff8() != 0 && !RemixAPI::SupportsGpuScreenOverlayAlphaCutoff());
}

static void ConvertUiPixels(const uint8_t* src, uint32_t srcPitch,
                            uint8_t* dst, uint32_t w, uint32_t h) {
    const bool straight = g_config.overlayUiAlphaMode == 1;
    const uint32_t gamma = g_config.overlayUiGamma;
    const uint32_t cut = UiAlphaCutoff8();
    static uint8_t lut[256];
    static uint32_t lutGamma = 0xFFFFFFFFu;
    if (gamma != 0 && lutGamma != gamma) {
        for (int i = 0; i < 256; ++i) {
            const float c = i / 255.0f;
            float o;
            if (gamma == 1) {
                o = c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
            } else {
                o = c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f;
            }
            lut[i] = (uint8_t)(std::min)(255.0f, (std::max)(0.0f, o * 255.0f + 0.5f));
        }
        lutGamma = gamma;
    }
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t* s = src + (size_t)y * srcPitch;
        uint8_t* d = dst + (size_t)y * w * 4;
        for (uint32_t x = 0; x < w; ++x, s += 4, d += 4) {
            const uint8_t a = s[3];
            if (cut && a <= cut) {
                d[0] = d[1] = d[2] = d[3] = 0;
                continue;
            }
            if (!straight && a > 0 && a < 255) {
                d[0] = (uint8_t)(std::min)(255u, (uint32_t)s[0] * 255u / a);
                d[1] = (uint8_t)(std::min)(255u, (uint32_t)s[1] * 255u / a);
                d[2] = (uint8_t)(std::min)(255u, (uint32_t)s[2] * 255u / a);
            } else {
                d[0] = s[0];
                d[1] = s[1];
                d[2] = s[2];
            }
            if (gamma != 0) {
                d[0] = lut[d[0]];
                d[1] = lut[d[1]];
                d[2] = lut[d[2]];
            }
            d[3] = a;
        }
    }
}

// Is recorded UI layer `tex` dropped by [Overlay] UiSkipLayerMask? Index =
// clear order this frame, as the [UILayer] log numbers it.
static bool UiLayerSkipped(ID3D11Texture2D* tex) {
    const uint32_t mask = g_config.overlayUiSkipLayerMask;
    if (!mask || !tex) return false;
    for (int i = 0; i < g_uiLayers.count && i < 32; ++i) {
        if (g_uiLayers.layers[i].tex == tex) return ((mask >> i) & 1u) != 0;
    }
    return false;
}

// ---------------------------------------------------------------------------
// GPU HUD overlay ([Performance] GpuHudOverlay). The UI render targets go to
// the runtime as textures (remixapi_DrawScreenOverlayD3D11): it copies them on
// the GPU, in the game's own command stream, and composites them itself. No
// staging ring, no Map, no CPU blend or un-premultiply. The runtime keeps
// compositing the last copied set until the next call, which is what the CPU
// path's persistent lastOverlay does on frames with no capture. Render thread
// only. The CPU capture stays as the fallback whenever the call is refused.
// ---------------------------------------------------------------------------
static struct GpuHudState {
    bool live = false;       // the runtime holds a layer set we submitted
    int  failLogs = 0;
} g_gpuHud;

// Destination of a layer on screen, as fractions of the output. Mirrors
// BlendLayerIntoComposite exactly: screen-sized layers cover the screen,
// others are sized by PanelSize, centered.
static void LayerDestRect(uint32_t sw, uint32_t sh, uint32_t dw, uint32_t dh, float out[4]) {
    if (sw == dw && sh == dh) {
        out[0] = 0.0f; out[1] = 0.0f; out[2] = 1.0f; out[3] = 1.0f;
        return;
    }
    uint32_t tw, th;
    PanelSize(sw, sh, dw, dh, tw, th);
    out[0] = (float)(((int64_t)dw - tw) / 2) / dw;
    out[1] = (float)(((int64_t)dh - th) / 2) / dh;
    out[2] = (float)tw / dw;
    out[3] = (float)th / dh;
}

// Submits the frame's UI layers (bottom-first, premultiplied: Scaleform draws
// SrcAlpha/InvSrcAlpha onto transparent black). False = use the CPU capture;
// any set the runtime still holds is cleared so the two never stack.
static bool SubmitGpuHud(const remixapi_ScreenOverlayLayerD3D11* layers, uint32_t count) {
    // [Overlay] UiAlphaCutoff on the GPU: the same 8-bit threshold the CPU
    // pass uses (drop a <= cut), placed half a step above cut/255 so the
    // sampled UNORM alpha compares exactly. UiNeedsCpuOnlyProcessing keeps
    // this path off when the runtime lacks the Ex export.
    const uint32_t cut = UiAlphaCutoff8();
    float cutoffs[REMIXAPI_SCREEN_OVERLAY_MAX_LAYERS] = {};
    const bool useCutoff = cut != 0 && RemixAPI::SupportsGpuScreenOverlayAlphaCutoff() &&
                           count <= REMIXAPI_SCREEN_OVERLAY_MAX_LAYERS;
    if (useCutoff) {
        for (uint32_t i = 0; i < count; ++i) cutoffs[i] = ((float)cut + 0.5f) / 255.0f;
    }
    const remixapi_ErrorCode r =
        RemixAPI::DrawScreenOverlayD3D11(layers, count, useCutoff ? cutoffs : nullptr);
    if (r == REMIXAPI_ERROR_CODE_SUCCESS) {
        if (!g_gpuHud.live) {
            _MESSAGE("FO4RemixPlugin: [GpuHud] GPU overlay active (%u layer(s))", count);
        }
        g_gpuHud.live = true;
        return true;
    }
    if (g_gpuHud.live || g_gpuHud.failLogs < 5) {
        ++g_gpuHud.failLogs;
        _MESSAGE("FO4RemixPlugin: [GpuHud] DrawScreenOverlayD3D11 failed (%d); using the CPU capture",
                 (int)r);
    }
    if (g_gpuHud.live) {
        RemixAPI::DrawScreenOverlayD3D11(nullptr, 0);
        g_gpuHud.live = false;
    }
    return false;
}

// GPU layer flags for [Overlay] UiAlphaMode: 0 = premultiplied, 1 = straight
// (the runtime then weights colour by alpha again).
static uint32_t UiGpuLayerFlags() {
    return g_config.overlayUiAlphaMode == 1 ? 0u : (uint32_t)REMIXAPI_SCREEN_OVERLAY_LAYER_PREMULTIPLIED;
}

// Hidden-UI clear ([Overlay] UiHiddenClearFrames, console `tm`). The runtime
// keeps compositing the last GPU layer set until replaced, and the Present
// block below resubmits the last CPU image every frame, so when the game
// stops drawing UI the last HUD froze on screen. Render thread only.
static struct UiHiddenState {
    uint32_t quietFrames = 0;
    bool     cleared = false;       // overlay emptied for this hidden episode
    bool     dropCpuImage = false;  // consumed by the Present block
    bool     skipCleared = false;   // UiSkipLayerMask emptied it (log once)
} g_uiHidden;

static void ClearUiOverlay(const char* why) {
    if (g_gpuHud.live) {
        RemixAPI::DrawScreenOverlayD3D11(nullptr, 0);
        g_gpuHud.live = false;
    }
    {
        std::lock_guard<std::mutex> lock(g_overlay.mutex);
        g_overlay.ready = false;
    }
    g_uiHidden.dropCpuImage = true;
    g_uiHidden.cleared = true;
    _MESSAGE("FO4RemixPlugin: [UIHidden] overlay cleared (%s)", why);
}

// Present-call index for the UI liveness stamps above (game render thread).
static std::atomic<uint64_t> g_presentIndex{0};
// PreLoadGame reset request (F4SE messaging thread -> render thread).
// The g_ui fields (renderTarget COM pointer, locked, candidate list) are
// owned by the render thread: hkClearRenderTargetView / hkOMSetRenderTargets
// / the capture block all read them with no lock, so the reset must run ON
// that thread (top of hkPresent), not on the message thread -- a cross-
// thread Release()+null raced the in-flight frame's GetDesc/CopyResource
// (use-after-free on every unlucky save load).
static std::atomic<bool> g_uiResetRequested{false};
// Set with g_uiResetRequested when the reset re-detects a backbuffer lock
// outside the main menu (the leak backstop), so the reset line names it.
static std::atomic<bool> g_uiResetForBackbuffer{false};
// A target other than the backbuffer was detected during this frame.
// Render thread only, like g_ui; cleared at every Present.
static bool g_uiOtherDetectedThisFrame = false;
// ~5s at 60fps. Loading screens keep their tips/spinner UI on the same RT,
// so a live RT never goes quiet this long; a switched/dead RT does.
static constexpr uint64_t kUiStaleUnlockFrames = 300;

// Previous interface RT, kept referenced across a load reset / stale unlock
// ([Performance] UiRelockOnPreviousRT). The reference pins the pointer, so a
// later bind of the same pointer really is the same texture. Render thread
// only, like g_ui.
static ID3D11Texture2D* g_uiRelockHint = nullptr;
// Only an RT that was bound while the Remix output was up (gameplay HUD)
// becomes a hint: the main-menu RT is locked before the first load and must
// never be re-locked as the gameplay interface RT.
static bool g_uiRtSeenInGameplay = false;
static void SetUiRelockHint(ID3D11Texture2D* tex) {
    // The backbuffer is never the gameplay interface RT.
    if (tex && tex == g_backbufferTex.load(std::memory_order_relaxed)) tex = nullptr;
    if (tex) tex->AddRef();
    // Before the release: RasterSuppress may be keying on the old hint
    // (leak self-heal adoption) and moves off it here.
    RasterSuppress::NotifyRelockHint(tex);
    if (g_uiRelockHint) g_uiRelockHint->Release();
    g_uiRelockHint = tex;
}
// The locked RT is going away: turn it into the relock hint, or keep the hint
// there is. The main menu draws into the backbuffer, so a backbuffer lock (or
// a gameplay RT not bound again since the last reset) says nothing new about
// the interface RT. Dropping the hint there lost the HUD, dialogue and
// character-creation menus for good after New Game: the engine clears the
// interface RT once when the main menu closes and never again.
static void RetireUiRtToHint(ID3D11Texture2D* rt) {
    if (rt && (rt == g_backbufferTex.load(std::memory_order_relaxed) || rt == g_uiRelockHint)) return;
    SetUiRelockHint(g_uiRtSeenInGameplay ? rt : nullptr);
}
// Locked on the backbuffer although the main menu is gone.
static bool BackbufferLockIsStale() {
    return g_ui.locked && g_ui.renderTarget &&
           g_ui.renderTarget == g_backbufferTex.load(std::memory_order_relaxed) &&
           !PresentHook::BackbufferMayBeUiRT();
}
// Presents in a row with the Remix output visible but suppression dormant
// for want of a UI RT (the game rasterizes its whole frame meanwhile).
static uint64_t g_suppressDormantPresents = 0;


// ---------------------------------------------------------------------------
// Main-menu RT diagnostic (opt-in, [Logging] LogMainMenuRT). Field-verified:
// with every capture hook live and Remix ready, sitting at the FO4 main menu
// produced ZERO "UI RT detected"/[UILayer] records and fwdUI=0 -- nothing the
// menu renders matches the Scaleform fingerprint (transparent-black clear of
// a full-screen R8G8B8A8_UNORM DEFAULT RT), so the overlay ships nothing and,
// with drawables=0, Remix outputs black => the menu is invisible. This logs
// what the menu ACTUALLY does -- every RT clear (its real color/format/usage/
// size) and every sole-bound RT -- while no UI RT is locked yet (exactly the
// main-menu / pre-detection window; auto-silent once gameplay locks the RT).
// Render-thread only, like g_ui; dedup by signature, hard line cap.
// ---------------------------------------------------------------------------
static struct MainMenuRtDiag {
    static constexpr int kMaxSigs  = 256;
    static constexpr int kMaxLines = 120;
    uint64_t sigs[kMaxSigs] = {};
    int      sigCount = 0;
    int      lines = 0;
    bool     announced = false;

    bool Seen(uint64_t sig) {
        for (int i = 0; i < sigCount; ++i) if (sigs[i] == sig) return true;
        if (sigCount < kMaxSigs) sigs[sigCount++] = sig;
        return false;
    }
} g_mmDiag;

static void MainMenuRtDiag_Clear(ID3D11RenderTargetView* rtv, const FLOAT color[4]) {
    if (g_mmDiag.lines >= MainMenuRtDiag::kMaxLines || !rtv) return;
    if (!g_mmDiag.announced) {
        g_mmDiag.announced = true;
        _MESSAGE("FO4RemixPlugin: [MainMenuRT] diag active (no UI RT locked); game=%ux%u",
                 g_remix.gameWidth, g_remix.gameHeight);
    }
    ID3D11Resource* res = nullptr;
    rtv->GetResource(&res);
    if (!res) return;
    ID3D11Texture2D* tex = nullptr;
    if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&tex))) {
        D3D11_TEXTURE2D_DESC d;
        tex->GetDesc(&d);
        // Quantize color so per-frame float jitter doesn't defeat dedup.
        auto q = [](float c){ int v = (int)(c * 255.0f + 0.5f); return v < 0 ? 0 : (v > 255 ? 255 : v); };
        uint64_t sig = (uint64_t)(uintptr_t)tex;
        sig = sig * 131 + d.Format;
        sig = sig * 131 + (((uint64_t)q(color[0]) << 24) | ((uint64_t)q(color[1]) << 16) |
                           ((uint64_t)q(color[2]) << 8) | (uint64_t)q(color[3]));
        if (!g_mmDiag.Seen(sig)) {
            ++g_mmDiag.lines;
            _MESSAGE("FO4RemixPlugin: [MainMenuRT] CLEAR tex=%p %ux%u fmt=%u usage=%u bind=0x%X clr=(%.3f,%.3f,%.3f,%.3f)",
                     (void*)tex, d.Width, d.Height, (unsigned)d.Format,
                     (unsigned)d.Usage, (unsigned)d.BindFlags,
                     color[0], color[1], color[2], color[3]);
        }
        tex->Release();
    }
    res->Release();
}

static void MainMenuRtDiag_OM(UINT numViews, ID3D11RenderTargetView* const* ppRTVs,
                              ID3D11DepthStencilView* pDSV) {
    if (g_mmDiag.lines >= MainMenuRtDiag::kMaxLines || numViews == 0 || !ppRTVs || !ppRTVs[0]) return;
    ID3D11Resource* res = nullptr;
    ppRTVs[0]->GetResource(&res);
    if (!res) return;
    ID3D11Texture2D* tex = nullptr;
    if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&tex))) {
        D3D11_TEXTURE2D_DESC d;
        tex->GetDesc(&d);
        uint64_t sig = 0xB1ull ^ ((uint64_t)(uintptr_t)tex * 131 + numViews * 7 + (pDSV ? 1u : 0u));
        sig = sig * 131 + d.Format;
        if (!g_mmDiag.Seen(sig)) {
            ++g_mmDiag.lines;
            _MESSAGE("FO4RemixPlugin: [MainMenuRT] OMSET rt0=%p %ux%u fmt=%u usage=%u bind=0x%X numViews=%u dsv=%d",
                     (void*)tex, d.Width, d.Height, (unsigned)d.Format,
                     (unsigned)d.Usage, (unsigned)d.BindFlags, numViews, pDSV ? 1 : 0);
        }
        tex->Release();
    }
    res->Release();
}

// ClearRTV hook — Phase 1 of detection: records R8G8B8A8_UNORM candidates.
// Once locked, just sets the active flag when the known UI RT is cleared.
static void STDMETHODCALLTYPE hkClearRenderTargetView(
    ID3D11DeviceContext* context,
    ID3D11RenderTargetView* rtv,
    const FLOAT color[4])
{
    // The plugin's own clears (terrain layer bake targets) are not UI candidates, nor are those of a mod's own device.
    if (RasterSuppress::InPluginDraw() || RasterSuppress::OtherDevice(context)) {
        g_originalClearRTV(context, rtv, color);
        return;
    }
    if (g_config.logMainMenuRT && !g_ui.locked) {
        MainMenuRtDiag_Clear(rtv, color);
    }
    if (RasterSuppress::CensusArmed() && rtv) {   // [Logging] UiDrawCensus
        ID3D11Resource* cres = nullptr;
        rtv->GetResource(&cres);
        if (cres) {
            ID3D11Texture2D* ct = nullptr;
            if (SUCCEEDED(cres->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&ct)) && ct) {
                RasterSuppress::CensusNoteClear(ct, color);
                ct->Release();
            }
            cres->Release();
        }
    }
    // A Scaleform target is cleared to pure black at the start of its UI
    // pass. HUD/loading/Pip-Boy/terminals use TRANSPARENT black {0,0,0,0};
    // the FO4 MAIN MENU uses OPAQUE black {0,0,0,1} (field-verified: its
    // full-screen R8G8B8A8_UNORM RT clears to alpha=1), which the old
    // transparent-only gate rejected -- so the menu was never detected,
    // never had its draws forwarded (fwdUI=0), and rendered black. Accept
    // opaque black for DETECTION only while no UI RT is locked yet (the
    // menu / pre-detection window) and only when captureMainMenu is on, so a
    // gameplay scene/post buffer cleared to opaque black is never mistaken
    // for the UI RT (by gameplay the transparent HUD/loading RT is already
    // locked). Tracking a locked RT's own clear accepts either alpha.
    const bool blackRGB = color[0] == 0.0f && color[1] == 0.0f && color[2] == 0.0f;
    const bool transpBlack = blackRGB && color[3] == 0.0f;
    const bool opaqueBlack = blackRGB && color[3] == 1.0f;
    const bool acceptForDetect =
        transpBlack || (opaqueBlack && g_config.captureMainMenu && !g_ui.locked);
    if (transpBlack || opaqueBlack) {
        ID3D11Resource* resource = nullptr;
        rtv->GetResource(&resource);
        if (resource) {
            ID3D11Texture2D* tex = nullptr;
            if (SUCCEEDED(resource->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&tex))) {
                // Loads clear the backbuffer to opaque black and sole-bind
                // it, which matches the main-menu fingerprint. Outside the
                // main menu it is never a UI layer or a UI RT candidate.
                // Neither is the workshop highlight's helper target, whose
                // clear looks the same (workshop_highlight.h).
                const bool detectTex = acceptForDetect && !IsExcludedBackbuffer(tex) &&
                                       !WorkshopHighlight::IsMask(tex);
                // Multi-layer UI tracking: a black clear of an R8G8B8A8
                // DEFAULT-usage surface is the start-of-pass signature of
                // EVERY Scaleform target (interface RT, main menu, Pip-Boy
                // 876x700, terminals). Record the frame's layers in clear
                // order for the Present composite. The size floor rejects
                // small FX scratch buffers; the ceiling is the D3D11 texture
                // limit.
                if (g_config.overlayMultiLayer && detectTex &&
                    g_uiLayers.count < MultiLayerUI::kMaxLayers) {
                    bool known = false;
                    for (int i = 0; i < g_uiLayers.count; ++i) {
                        if (g_uiLayers.layers[i].tex == tex) { known = true; break; }
                    }
                    if (!known) {
                        D3D11_TEXTURE2D_DESC ld;
                        tex->GetDesc(&ld);
                        if (ld.Format == DXGI_FORMAT_R8G8B8A8_UNORM &&
                            ld.Usage == D3D11_USAGE_DEFAULT &&
                            ld.SampleDesc.Count == 1 &&
                            ld.Width >= 256 && ld.Height >= 256 &&
                            ld.Width <= D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION &&
                            ld.Height <= D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION) {
                            auto& L = g_uiLayers.layers[g_uiLayers.count++];
                            L.tex = tex;
                            L.tex->AddRef();
                            L.w = ld.Width;
                            L.h = ld.Height;
                            L.bound = false;
                        }
                    }
                }
                if (g_ui.locked) {
                    // The locked UI RT's own start-of-frame clear -- either
                    // alpha (the menu RT clears opaque). Marks the RT live so
                    // the capture doesn't force-clear + ghost.
                    if (tex == g_ui.renderTarget) {
                        g_ui.clearedThisFrame = true;
                        g_ui.lastActivityPresent.store(
                            g_presentIndex.load(std::memory_order_relaxed),
                            std::memory_order_relaxed);
                    }
                }
                // A stale backbuffer lock keeps detecting: the interface RT's
                // only clear may come while it is still held.
                if (detectTex && (!g_ui.locked || BackbufferLockIsStale())) {
                    // Detection phase: add matching textures to per-frame candidate list
                    D3D11_TEXTURE2D_DESC desc;
                    tex->GetDesc(&desc);
                    if (desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM &&
                        desc.Width == g_remix.gameWidth && desc.Height == g_remix.gameHeight &&
                        desc.Usage == D3D11_USAGE_DEFAULT &&
                        g_ui.clearCandidateCount < g_ui.kMaxClearCandidates) {
                        // Avoid duplicates
                        bool already = false;
                        for (int i = 0; i < g_ui.clearCandidateCount; i++) {
                            if (g_ui.clearCandidates[i] == tex) { already = true; break; }
                        }
                        if (!already) {
                            g_ui.clearCandidates[g_ui.clearCandidateCount++] = tex;
                        }
                    }
                }
                tex->Release();
            }
            resource->Release();
        }
    }
    g_originalClearRTV(context, rtv, color);
}

// OMSetRenderTargets hook — Phase 2 of detection: if a sole-bound RT was also
// a ClearRTV candidate, it's the UI RT (GBuffer targets are MRT-only,
// backbuffer is never ClearRTV'd with {0,0,0,0}).
static void STDMETHODCALLTYPE hkOMSetRenderTargets(
    ID3D11DeviceContext* context,
    UINT numViews,
    ID3D11RenderTargetView* const* ppRTVs,
    ID3D11DepthStencilView* pDSV)
{
    // The plugin's own binds (terrain layer bake) are not engine UI state, nor are those of a mod's own device.
    if (RasterSuppress::InPluginDraw() || RasterSuppress::OtherDevice(context)) {
        RasterSuppress::EnterOmSetRenderTargets();
        g_originalOMSetRTs(context, numViews, ppRTVs, pDSV);
        RasterSuppress::LeaveOmSetRenderTargets();
        return;
    }
    // Interface3D capture: inside a captured renderer's main-screen pass the
    // backbuffer binds go to the capture target instead (the tracking below
    // then sees the substituted views, so they never read as the composite).
    ID3D11RenderTargetView* i3dViews[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
    if (Interface3DCapture::RedirectActive()) {
        ppRTVs = Interface3DCapture::Substitute(context, numViews, ppRTVs, pDSV,
                                                g_backbufferTex.load(std::memory_order_relaxed),
                                                i3dViews);
    } else if (ScreenMenuCapture::ScopeActive()) {
        // Screen-space menu pass: the same substitution into its own target.
        ppRTVs = ScreenMenuCapture::Substitute(context, numViews, ppRTVs, pDSV,
                                               g_backbufferTex.load(std::memory_order_relaxed),
                                               i3dViews);
    }
    if (g_config.logMainMenuRT && !g_ui.locked) {
        MainMenuRtDiag_OM(numViews, ppRTVs, pDSV);
    }
    // Raster suppression tracks whether the UI RT is the CURRENT color
    // target. The UI is always sole-bound (the detection below depends on
    // it), so any other bind -- MRT, depth-only, none -- flips this false.
    bool uiBoundNow = false;
    bool uiLayerBound = false;
    // Final-composite detection for raster suppression: is any bound color
    // target the swapchain backbuffer? Checked across ALL views, unlike the
    // UI-RT detection below, which depends on the UI being sole-bound.
    bool backbufferBound = false;
    if (ID3D11Texture2D* bb = g_backbufferTex.load(std::memory_order_relaxed)) {
        for (UINT i = 0; ppRTVs && i < numViews && !backbufferBound; ++i) {
            if (!ppRTVs[i]) continue;
            ID3D11Resource* res = nullptr;
            ppRTVs[i]->GetResource(&res);
            if (!res) continue;
            ID3D11Texture2D* t = nullptr;
            if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&t))) {
                backbufferBound = (t == bb);
                t->Release();
            }
            res->Release();
        }
    }
    if (numViews == 1 && ppRTVs && ppRTVs[0]) {
        ID3D11Resource* resource = nullptr;
        ppRTVs[0]->GetResource(&resource);
        if (resource) {
            ID3D11Texture2D* tex = nullptr;
            if (SUCCEEDED(resource->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&tex))) {
                // Multi-layer UI tracking: mark recorded layers that
                // actually get bound (draw evidence for the composite), and
                // treat the bind as a UI-phase opener -- menus whose draws
                // never touch the locked RT (main menu, Pip-Boy, terminals)
                // must forward under raster suppression too.
                if (g_config.overlayMultiLayer) {
                    bool isLayer = false;
                    for (int i = 0; i < g_uiLayers.count; ++i) {
                        if (g_uiLayers.layers[i].tex == tex) {
                            g_uiLayers.layers[i].bound = true;
                            uiLayerBound = true;
                            isLayer = true;
                            break;
                        }
                    }
                    // [Overlay] PipboyUseFinalTarget: the first same-sized
                    // non-layer target bound after a (non-screen-sized) panel
                    // layer this frame becomes that layer's final target.
                    if (!isLayer && g_config.pipboyUseFinalTarget && tex != g_ui.renderTarget) {
                        D3D11_TEXTURE2D_DESC fd = {};
                        bool haveDesc = false;
                        for (int i = 0; i < g_uiLayers.count; ++i) {
                            auto& L = g_uiLayers.layers[i];
                            if (!L.bound || L.top || L.finalTex ||
                                (L.w == g_remix.gameWidth && L.h == g_remix.gameHeight)) continue;
                            if (!haveDesc) { tex->GetDesc(&fd); haveDesc = true; }
                            if (fd.Width == L.w && fd.Height == L.h && fd.SampleDesc.Count == 1 &&
                                (fd.Format == DXGI_FORMAT_R8G8B8A8_UNORM ||
                                 fd.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)) {
                                L.finalTex = tex;
                                L.finalTex->AddRef();
                                static int s_finalLogs = 0;
                                if (s_finalLogs < 8) {
                                    ++s_finalLogs;
                                    _MESSAGE("FO4RemixPlugin: [UILayer] final target %p (%ux%u) follows layer %p "
                                             "(PipboyUseFinalTarget)", (void*)tex, fd.Width, fd.Height,
                                             (void*)L.tex);
                                }
                                break;
                            }
                        }
                    }
                }
                if (BackbufferLockIsStale() && tex != g_ui.renderTarget) {
                    // New Game resets detection while the main menu is still
                    // open, so the backbuffer locks again. Hand over as soon
                    // as the interface RT shows up (cleared this frame, or
                    // known from earlier in the session).
                    bool handOver = false;
                    for (int i = 0; i < g_ui.clearCandidateCount && !handOver; i++) {
                        handOver = g_ui.clearCandidates[i] == tex;
                    }
                    if (!handOver && g_config.uiRelockOnPreviousRT && tex == g_uiRelockHint) {
                        D3D11_TEXTURE2D_DESC hd;
                        tex->GetDesc(&hd);
                        handOver = hd.Width == g_remix.gameWidth && hd.Height == g_remix.gameHeight;
                    }
                    if (handOver) {
                        _MESSAGE("FO4RemixPlugin: [UIRT] main menu closed: UI moves from the "
                                 "backbuffer %p to %p", (void*)g_ui.renderTarget, (void*)tex);
                        g_ui.renderTarget->Release();
                        g_ui.renderTarget = nullptr;
                        g_ui.locked = false;   // the detection below locks tex
                    }
                }
                if (g_ui.locked) {
                    if (tex == g_ui.renderTarget) {
                        // If the game didn't clear the RT this frame, do it ourselves
                        // to prevent stale content from prior frames causing ghosting.
                        if (!g_ui.clearedThisFrame) {
                            float clearColor[4] = {0, 0, 0, 0};
                            g_originalClearRTV(context, ppRTVs[0], clearColor);
                            g_ui.clearedThisFrame = true;
                        }
                        g_ui.drawnThisFrame = true;
                        g_ui.lastActivityPresent.store(
                            g_presentIndex.load(std::memory_order_relaxed),
                            std::memory_order_relaxed);
                        uiBoundNow = true;
                        if (WindowManager::IsOutputVisible()) g_uiRtSeenInGameplay = true;
                    }
                } else {
                    // Check if this sole-bound RT is a ClearRTV candidate
                    bool candidate = false;
                    for (int i = 0; i < g_ui.clearCandidateCount; i++) {
                        if (g_ui.clearCandidates[i] == tex) { candidate = true; break; }
                    }
                    // [Performance] UiRelockOnPreviousRT: the previous
                    // interface RT bound again counts as detected even
                    // without this frame's clear. The engine rarely clears
                    // it in gameplay, so after a load reset clear-based
                    // detection could wait minutes (run 35: ~7 min of full
                    // game raster under the path tracer after a door load,
                    // until a pause menu cleared it). Same size check as the
                    // clear candidates (a resolution change must not re-lock
                    // the old RT).
                    bool hint = false;
                    if (!candidate && g_config.uiRelockOnPreviousRT &&
                        g_uiRelockHint && tex == g_uiRelockHint) {
                        D3D11_TEXTURE2D_DESC hd;
                        tex->GetDesc(&hd);
                        hint = hd.Width == g_remix.gameWidth && hd.Height == g_remix.gameHeight;
                    }
                    // The backbuffer is a candidate only at the main menu,
                    // and never replaces another target detected this frame.
                    const bool isBackbuffer =
                        tex == g_backbufferTex.load(std::memory_order_relaxed);
                    if (isBackbuffer &&
                        (IsExcludedBackbuffer(tex) || g_uiOtherDetectedThisFrame)) {
                        candidate = false;
                        hint = false;
                    }
                    if ((candidate || hint) && !isBackbuffer) {
                        g_uiOtherDetectedThisFrame = true;
                    }
                    if (candidate || hint) {
                        if (g_ui.renderTarget != tex) {
                            if (g_ui.renderTarget) g_ui.renderTarget->Release();
                            g_ui.renderTarget = tex;
                            g_ui.renderTarget->AddRef();
                            g_uiRtSeenInGameplay = hint;  // a re-lock is the gameplay RT
                            _MESSAGE("FO4RemixPlugin: UI RT detected (%s): tex=%p",
                                     candidate ? "cleared + sole-bound"
                                               : "previous RT bound again, UiRelockOnPreviousRT",
                                     tex);
                            RasterSuppress::NotifyUiRT(g_ui.renderTarget);
                        }
                        if (hint) {
                            // Not cleared by the engine this frame: clear it
                            // like the locked path does, so stale content
                            // cannot ghost into the overlay capture.
                            float clearColor[4] = {0, 0, 0, 0};
                            g_originalClearRTV(context, ppRTVs[0], clearColor);
                        }
                        if (g_uiRelockHint && g_uiRelockHint != tex && !isBackbuffer) {
                            SetUiRelockHint(nullptr);  // a different RT locked
                        }
                        g_ui.clearedThisFrame = true;
                        g_ui.drawnThisFrame = true;
                        g_ui.lastActivityPresent.store(
                            g_presentIndex.load(std::memory_order_relaxed),
                            std::memory_order_relaxed);
                        uiBoundNow = true;
                    }
                }
                // While the overlay lock re-detects after a stale unlock,
                // suppression keeps keying on the last known UI RT, so its
                // binds must still open the UI phase.
                if (!uiBoundNow && RasterSuppress::IsUiRT(tex)) {
                    uiLayerBound = true;
                }
                // [Performance] RasterSuppressFailSafe with no UI RT known:
                // a bind with the Scaleform target fingerprint opens the
                // weak UI phase (depth-less draws forward until Present).
                if (!uiBoundNow && !uiLayerBound && !pDSV && !backbufferBound &&
                    RasterSuppress::WantsFingerprint()) {
                    D3D11_TEXTURE2D_DESC fd = {};
                    tex->GetDesc(&fd);
                    if ((fd.Format == DXGI_FORMAT_R8G8B8A8_UNORM ||
                         fd.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) &&
                        fd.Usage == D3D11_USAGE_DEFAULT && fd.SampleDesc.Count == 1 &&
                        fd.Width >= 256 && fd.Height >= 256) {
                        RasterSuppress::NotifyFingerprintBind();
                    }
                }
                tex->Release();
            }
            resource->Release();
        }
    }
    g_ui.currentlyBound.store(uiBoundNow, std::memory_order_relaxed);
    RasterSuppress::NotifyTargetBound(uiBoundNow || uiLayerBound, backbufferBound);
    RasterSuppress::NotifyDepthBound(pDSV != nullptr);
    RasterSuppress::NotifyRenderTargets(numViews, ppRTVs);
    if (RasterSuppress::CensusArmed()) {   // [Logging] UiDrawCensus
        ID3D11Texture2D* t0 = nullptr;
        if (ppRTVs && numViews > 0 && ppRTVs[0]) {
            ID3D11Resource* r0 = nullptr;
            ppRTVs[0]->GetResource(&r0);
            if (r0) {
                r0->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&t0);
                r0->Release();
            }
        }
        RasterSuppress::CensusNoteBind(t0, numViews, backbufferBound);
        if (t0) t0->Release();
    }
    RasterSuppress::EnterOmSetRenderTargets();
    g_originalOMSetRTs(context, numViews, ppRTVs, pDSV);
    RasterSuppress::LeaveOmSetRenderTargets();
}

// [GamePresent] frame pacing (every 300 presents): where the game thread's frame time goes
// between our work in hkPresent and the game's own Present. With the game's D3D11 device
// being the Remix device, a long original-Present time is the D3D11 frame-latency wait on
// the GPU (or vsync), so it separates GPU backpressure from game/plugin CPU time.
static struct GamePresentTiming {
    std::chrono::steady_clock::time_point last{};
    uint64_t frames = 0;
    double frameMs = 0.0, frameMsMax = 0.0, hookMs = 0.0, presentMs = 0.0;
    UINT syncInterval = 0;
} g_presentTiming;

static void NoteGamePresentTiming(std::chrono::steady_clock::time_point tEnter,
                                  std::chrono::steady_clock::time_point tOrig,
                                  std::chrono::steady_clock::time_point tExit,
                                  UINT syncInterval) {
    using ms = std::chrono::duration<double, std::milli>;
    auto& t = g_presentTiming;
    if (t.last.time_since_epoch().count() != 0) {
        const double frame = ms(tEnter - t.last).count();
        t.frameMs += frame;
        t.frameMsMax = (std::max)(t.frameMsMax, frame);
        t.hookMs += ms(tOrig - tEnter).count();
        t.presentMs += ms(tExit - tOrig).count();
        PerfLog::EndFrame(frame, ms(tOrig - tEnter).count(), ms(tExit - tOrig).count());  // [Diagnostics] PerfLogging
        PluginStats::NotePresent(frame, ms(tOrig - tEnter).count(), ms(tExit - tOrig).count());
        Report::OnPresent(frame, ms(tOrig - tEnter).count(), ms(tExit - tOrig).count());  // [SessionReport]
        t.syncInterval = syncInterval;
        if (++t.frames == 300) {
            const double n = (double)t.frames;
            _MESSAGE("FO4RemixPlugin: [GamePresent] over %llu presents: frame avg %.2f ms (%.1f fps) worst %.2f ms | "
                     "plugin work in hkPresent %.2f ms | inside game Present %.2f ms (D3D11 frame-latency/GPU wait or vsync; syncInterval=%u) | "
                     "rest of game frame %.2f ms",
                     (unsigned long long)t.frames, t.frameMs / n, 1000.0 * n / (std::max)(t.frameMs, 0.001), t.frameMsMax,
                     t.hookMs / n, t.presentMs / n, t.syncInterval,
                     (t.frameMs - t.hookMs - t.presentMs) / n);
            t.frames = 0;
            t.frameMs = t.frameMsMax = t.hookMs = t.presentMs = 0.0;
        }
    }
    t.last = tEnter;
}

static HRESULT STDMETHODCALLTYPE hkPresentInner(IDXGISwapChain* swapChain, UINT syncInterval, UINT flags,
                                                std::chrono::steady_clock::time_point& tOrig);

// ---------------------------------------------------------------------------
// Present guard ([Performance] RasterSuppressFailSafe, native D3D11 only,
// 2026-10-11). Remix writes its frame into the game's backbuffer only when
// RenderD3D11 runs with sceneReady (remix_renderer: cam.valid && (meshes ||
// latched)). On a frame whose game raster was suppressed and that Remix did
// not render (no camera, frame exception, submit failure), the backbuffer
// holds neither frame -- the suppressed game composite's leftovers or an
// older swapchain image. Clear it to black instead of presenting that. The
// gate hands the screen back to the game on the following frame when the
// cause persists (no camera / failed submit), and the game's raster is no
// longer suppressed then, so loading screens and menus show as before.
// ---------------------------------------------------------------------------
static struct PresentGuard {
    uint64_t rendered = 0;   // frames Remix wrote
    uint64_t cleared = 0;    // frames cleared by the guard
    bool     rtvFailedLogged = false;
} g_presentGuard;

static void PresentGuardClear(ID3D11Texture2D* backbuffer) {
    ID3D11Device* dev = nullptr;
    backbuffer->GetDevice(&dev);
    if (!dev) return;
    ID3D11DeviceContext* ctx = nullptr;
    dev->GetImmediateContext(&ctx);
    D3D11_TEXTURE2D_DESC d = {};
    backbuffer->GetDesc(&d);
    // Typeless swapchain formats need an explicit view format.
    D3D11_RENDER_TARGET_VIEW_DESC rd = {};
    rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    const D3D11_RENDER_TARGET_VIEW_DESC* prd = nullptr;
    switch (d.Format) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:    rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;    prd = &rd; break;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:    rd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;    prd = &rd; break;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: rd.Format = DXGI_FORMAT_R10G10B10A2_UNORM; prd = &rd; break;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: rd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; prd = &rd; break;
        default: break;
    }
    ID3D11RenderTargetView* rtv = nullptr;
    if (ctx && SUCCEEDED(dev->CreateRenderTargetView(backbuffer, prd, &rtv)) && rtv) {
        const float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
        {
            RasterSuppress::PluginDrawScope scope;  // not a UI-detection clear
            ctx->ClearRenderTargetView(rtv, black);
        }
        rtv->Release();
        const uint64_t n = ++g_presentGuard.cleared;
        if (n <= 8 || n % 300 == 0) {
            _MESSAGE("FO4RemixPlugin: [RasterSuppress] present guard: Remix did not render a frame "
                     "whose game raster was suppressed -- backbuffer cleared instead of presenting "
                     "it (%llu cleared, %llu rendered so far; gate=%s)",
                     (unsigned long long)n, (unsigned long long)g_presentGuard.rendered,
                     WindowManager::GetGateStatus().reason);
        }
    } else if (!g_presentGuard.rtvFailedLogged) {
        g_presentGuard.rtvFailedLogged = true;
        _MESSAGE("FO4RemixPlugin: [RasterSuppress] present guard: cannot create a view of the "
                 "backbuffer (format %u); unrendered frames are presented as they are",
                 (unsigned)d.Format);
    }
    if (ctx) ctx->Release();
    dev->Release();
}

// ---------------------------------------------------------------------------
// [Logging] UiDrawCensus (2026-09-26, "no cursor in the Pip-Boy"). The
// Pip-Boy's cursor is the separate CursorMenu (PipboyMenu::RefreshCursor at
// 0x140AE6CB0 toggles the menu's kUsesCursor flag; with a mouse the menu also
// sets kAssignCursorToRenderer, 0x10000, in its constructor at 0x140AE4009),
// so where its sprite is rasterized is not known. When a PipboyMenu or
// CursorMenu opens (then every 1800 presents while the Pip-Boy stays open)
// two frames of per-render-target clears/draws are logged. Capped at 24
// frames per session. Render thread only.
// ---------------------------------------------------------------------------
static bool IsRecordedUiLayer(ID3D11Texture2D* tex) {
    if (!tex) return false;
    for (int i = 0; i < g_uiLayers.count; ++i) {
        if (g_uiLayers.layers[i].tex == tex) return true;
    }
    return false;
}

ID3D11Texture2D* PresentHook::CurrentBackbuffer() {
    return g_backbufferTex.load(std::memory_order_relaxed);
}

// Interface3D and screen-space menu capture: the redirected image joins this
// frame's layers as a bound layer (dropped with the rest at the end of the
// frame). A top layer composites above the interface RT.
void PresentHook::AddCapturedUiLayer(ID3D11Texture2D* tex, bool onTop) {
    if (!tex || !g_config.overlayMultiLayer) return;
    for (int i = 0; i < g_uiLayers.count; ++i) {
        if (g_uiLayers.layers[i].tex == tex) {
            g_uiLayers.layers[i].bound = true;
            g_uiLayers.layers[i].top |= onTop;
            return;
        }
    }
    if (g_uiLayers.count >= MultiLayerUI::kMaxLayers) {
        static bool s_fullWarned = false;
        if (!s_fullWarned) {
            s_fullWarned = true;
            _MESSAGE("FO4RemixPlugin: [UILayer] WARNING: %d layers already recorded this frame; "
                     "captured layer %p dropped", MultiLayerUI::kMaxLayers, (void*)tex);
        }
        return;
    }
    D3D11_TEXTURE2D_DESC d = {};
    tex->GetDesc(&d);
    static bool s_sizeWarned = false;
    if (!s_sizeWarned && (d.Width != g_remix.gameWidth || d.Height != g_remix.gameHeight)) {
        s_sizeWarned = true;
        _MESSAGE("FO4RemixPlugin: [UILayer] WARNING: captured layer %ux%u != game %ux%u; it "
                 "composites as a fitted panel, not full screen",
                 d.Width, d.Height, g_remix.gameWidth, g_remix.gameHeight);
    }
    auto& L = g_uiLayers.layers[g_uiLayers.count++];
    L.tex = tex;
    L.tex->AddRef();
    L.w = d.Width;
    L.h = d.Height;
    L.bound = true;
    L.top = onTop;
}

// ---------------------------------------------------------------------------
// "Dump UI render targets" host action (2026-09-26 run 36 follow-up). The
// census says WHERE draws go; this shows WHAT the targets hold. For one frame
// every game draw is forwarded (RasterSuppress forward-all), then each 8-bit
// RGBA target of 256x256+ that got a clear or a single-target bind is copied,
// mapped (blocking, once) and written as a 32-bit BMP next to the plugin, with
// a [UIDump] line giving its coverage (pixels with alpha > 0) and bbox. Aimed
// at the missing Pip-Boy cursor and the missing Power Armor HUD. Render
// thread only; capped at 24 files per session.
// ---------------------------------------------------------------------------
static std::atomic<bool> g_uiDumpRequested{false};

void PresentHook::RequestUiTargetDump() {
    g_uiDumpRequested.store(true, std::memory_order_relaxed);
    _MESSAGE("FO4RemixPlugin: [UIDump] requested: next frame forwards every draw and writes targets");
}

static bool UiDumpDirectory(char* out, size_t outSize) {
    HMODULE self = nullptr;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCSTR>(&UiDumpDirectory), &self)) {
        return false;
    }
    char path[MAX_PATH] = {};
    if (!GetModuleFileNameA(self, path, MAX_PATH)) return false;
    char* slash = strrchr(path, '\\');
    if (!slash) return false;
    slash[1] = '\0';
    snprintf(out, outSize, "%sFO4RemixUiDump", path);
    CreateDirectoryA(out, nullptr);
    return true;
}

static void WriteUiTargetDump(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Texture2D* tex,
                              uint64_t presentIdx, int index, int* filesLeft) {
    D3D11_TEXTURE2D_DESC d = {};
    tex->GetDesc(&d);
    const bool bgra = d.Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
                      d.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
                      d.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS;
    D3D11_TEXTURE2D_DESC sd = d;
    sd.MipLevels = 1;
    sd.ArraySize = 1;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    sd.MiscFlags = 0;
    ID3D11Texture2D* st = nullptr;
    if (FAILED(dev->CreateTexture2D(&sd, nullptr, &st)) || !st) {
        _MESSAGE("FO4RemixPlugin: [UIDump] #%d %p: staging create failed", index, (void*)tex);
        return;
    }
    ctx->CopySubresourceRegion(st, 0, 0, 0, 0, tex, 0, nullptr);
    D3D11_MAPPED_SUBRESOURCE m = {};
    if (FAILED(ctx->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
        _MESSAGE("FO4RemixPlugin: [UIDump] #%d %p: map failed", index, (void*)tex);
        st->Release();
        return;
    }
    // Coverage summary: the log alone often answers it (an empty target, a
    // cursor-sized blob, a full-screen opaque image).
    uint64_t covered = 0;
    uint32_t x0 = d.Width, y0 = d.Height, x1 = 0, y1 = 0;
    for (uint32_t y = 0; y < d.Height; ++y) {
        const uint8_t* row = static_cast<const uint8_t*>(m.pData) + (size_t)y * m.RowPitch;
        for (uint32_t x = 0; x < d.Width; ++x) {
            if (row[x * 4 + 3]) {
                ++covered;
                if (x < x0) x0 = x;
                if (y < y0) y0 = y;
                if (x > x1) x1 = x;
                if (y > y1) y1 = y;
            }
        }
    }
    char dir[MAX_PATH] = {};
    char file[MAX_PATH + 64] = {};
    bool written = false;
    if (*filesLeft > 0 && UiDumpDirectory(dir, sizeof(dir))) {
        snprintf(file, sizeof(file), "%s\\p%llu_%d_%ux%u_%p.bmp", dir,
                 (unsigned long long)presentIdx, index, d.Width, d.Height, (void*)tex);
        if (FILE* f = fopen(file, "wb")) {
            const uint32_t imgBytes = d.Width * d.Height * 4;
            uint8_t hdr[54] = {};
            auto put32 = [&](int o, uint32_t v) { memcpy(hdr + o, &v, 4); };
            hdr[0] = 'B'; hdr[1] = 'M';
            put32(2, 54 + imgBytes);
            put32(10, 54);
            put32(14, 40);
            put32(18, d.Width);
            put32(22, (uint32_t)(-(int32_t)d.Height));  // top-down
            hdr[26] = 1; hdr[28] = 32;
            put32(34, imgBytes);
            fwrite(hdr, 1, sizeof(hdr), f);
            std::vector<uint8_t> row(d.Width * 4);
            for (uint32_t y = 0; y < d.Height; ++y) {
                const uint8_t* src = static_cast<const uint8_t*>(m.pData) + (size_t)y * m.RowPitch;
                for (uint32_t x = 0; x < d.Width; ++x) {
                    const uint8_t* s = src + x * 4;
                    uint8_t* o = row.data() + x * 4;
                    o[0] = bgra ? s[0] : s[2];
                    o[1] = s[1];
                    o[2] = bgra ? s[2] : s[0];
                    o[3] = s[3];
                }
                fwrite(row.data(), 1, row.size(), f);
            }
            fclose(f);
            written = true;
            --*filesLeft;
        }
    }
    ctx->Unmap(st, 0);
    st->Release();
    _MESSAGE("FO4RemixPlugin: [UIDump] #%d tex=%p %ux%u fmt=%u covered=%llu (%.2f%%) bbox=(%u,%u)-(%u,%u)%s%s%s -> %s",
             index, (void*)tex, d.Width, d.Height, (unsigned)d.Format,
             (unsigned long long)covered, 100.0 * (double)covered / (double)((uint64_t)d.Width * d.Height),
             covered ? x0 : 0, covered ? y0 : 0, covered ? x1 : 0, covered ? y1 : 0,
             tex == g_ui.renderTarget ? " lockedUiRT" : "",
             IsRecordedUiLayer(tex) ? " layer" : "",
             RasterSuppress::IsUiRT(tex) ? " suppressionUiRT" : "",
             written ? file : "(not written: cap reached or no directory)");
}

static void UiCensusTick(uint64_t presentIdx, IDXGISwapChain* swapChain) {
    static bool     s_dumpActive = false;
    static int      s_dumpFilesLeft = 24;
    static unsigned s_lastEpisode = 0;
    static uint64_t s_armAt = 0;
    static uint64_t s_lastArm = 0;
    static int      s_framesLogged = 0;
    constexpr int   kMaxFrames = 24;
    if (RasterSuppress::CensusArmed()) {
        const bool wasDump = s_dumpActive;
        if (s_dumpActive) {
            s_dumpActive = false;
            ID3D11Texture2D* targets[10] = {};
            const int n = RasterSuppress::CensusTakeDumpTargets(targets, 10);
            ID3D11Device* dev = nullptr;
            swapChain->GetDevice(__uuidof(ID3D11Device), (void**)&dev);
            ID3D11DeviceContext* ctx = nullptr;
            if (dev) dev->GetImmediateContext(&ctx);
            _MESSAGE("FO4RemixPlugin: [UIDump] present=%llu: %d target(s) (full game raster this frame)",
                     (unsigned long long)presentIdx, n);
            for (int i = 0; i < n; ++i) {
                if (dev && ctx) WriteUiTargetDump(dev, ctx, targets[i], presentIdx, i, &s_dumpFilesLeft);
                targets[i]->Release();
            }
            if (ctx) ctx->Release();
            if (dev) dev->Release();
        }
        float tx = 0.0f, ty = 0.0f;
        const bool fr = SemanticCapture::GetFirstPersonCameraFrustum(tx, ty);
        char header[256];
        snprintf(header, sizeof(header),
                 "menus pipboy=%d cursor=%d console=%d | 1P NiCamera %s hFov=%.1f vFov=%.1f | "
                 "PipboyPresentation=%u lockedRT=%p layers=%d",
                 LoadingMenuWatch::PipboyOpen() ? 1 : 0, LoadingMenuWatch::CursorOpen() ? 1 : 0,
                 LoadingMenuWatch::ConsoleOpen() ? 1 : 0, fr ? "live" : "n/a",
                 fr ? 2.0f * std::atan(tx) * 57.29578f : 0.0f,
                 fr ? 2.0f * std::atan(ty) * 57.29578f : 0.0f,
                 g_config.pipboyPresentation, (void*)g_ui.renderTarget, g_uiLayers.count);
        RasterSuppress::CensusFrameEnd(presentIdx, header, &IsRecordedUiLayer);
        if (!wasDump) ++s_framesLogged;
        return;
    }
    // Host action "Dump UI render targets": one frame, full raster, dump.
    // Not counted against the census cap (the user asked for it).
    if (g_uiDumpRequested.exchange(false, std::memory_order_relaxed)) {
        s_dumpActive = true;
        RasterSuppress::CensusArm(1, true);
        return;
    }
    if (!g_config.logUiDrawCensus || s_framesLogged >= kMaxFrames) return;
    const unsigned ep = LoadingMenuWatch::CursorMenuEpisode();
    if (ep != s_lastEpisode) {
        s_lastEpisode = ep;
        s_armAt = presentIdx + 30;   // let the menu draw a few frames first
    } else if (!s_armAt && LoadingMenuWatch::PipboyOpen() && presentIdx - s_lastArm >= 1800) {
        s_armAt = presentIdx;
    }
    if (s_armAt && presentIdx >= s_armAt) {
        s_armAt = 0;
        s_lastArm = presentIdx;
        RasterSuppress::CensusArm((std::min)(2, kMaxFrames - s_framesLogged));
    }
}

// Mods with a browser or a window of their own present too, through the same function. Only the game's picture is ours. Told by
// the window (the game's class is "Fallout4"), not by the swap chain: a mod may put another swap chain behind the game's.
static bool PresentsTheGame(IDXGISwapChain* swapChain) {
    static IDXGISwapChain* s_game = nullptr;
    if (swapChain == s_game) return true;
    DXGI_SWAP_CHAIN_DESC desc = {};
    if (FAILED(swapChain->GetDesc(&desc)) || !desc.OutputWindow) return true;
    char cls[64] = {};
    GetClassNameA(desc.OutputWindow, cls, (int)sizeof(cls));
    if (_stricmp(cls, "Fallout4") == 0) {
        s_game = swapChain;
        return true;
    }
    // Not the game's window. Without a game window in this process the class is not what we take it for.
    HWND game = nullptr;
    while ((game = FindWindowExA(nullptr, game, "Fallout4", nullptr)) != nullptr) {
        DWORD process = 0;
        GetWindowThreadProcessId(game, &process);
        if (process == GetCurrentProcessId()) break;
    }
    if (!game) return true;
    static HWND s_named[4] = {};
    for (HWND& known : s_named) {
        if (known == desc.OutputWindow) break;
        if (known) continue;
        known = desc.OutputWindow;
        _MESSAGE("FO4RemixPlugin: [Present] a window of another program part (class '%s', %ux%u) shows its own picture: left alone",
                 cls, desc.BufferDesc.Width, desc.BufferDesc.Height);
        break;
    }
    return false;
}

static HRESULT STDMETHODCALLTYPE hkPresent(IDXGISwapChain* swapChain, UINT syncInterval, UINT flags) {
    if (!PresentsTheGame(swapChain)) return g_originalPresent(swapChain, syncInterval, flags);
    const auto tEnter = std::chrono::steady_clock::now();
    auto tOrig = tEnter;
    const HRESULT hr = hkPresentInner(swapChain, syncInterval, flags, tOrig);
    if (!(flags & DXGI_PRESENT_TEST)) {
        NoteGamePresentTiming(tEnter, tOrig, std::chrono::steady_clock::now(), syncInterval);
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE hkPresentInner(IDXGISwapChain* swapChain, UINT syncInterval, UINT flags,
                                                std::chrono::steady_clock::time_point& tOrig) {
    FO4_TRACY_SCOPE("hkPresent");
    const uint64_t perfHookStartNs = PerfLog::Enabled() ? PerfLog::NowNs() : 0;
    const uint64_t frameIndex = Diagnostics::Tick();
    const uint64_t presentIdx =
        g_presentIndex.fetch_add(1, std::memory_order_relaxed) + 1;
    if (flags & DXGI_PRESENT_TEST) {
        return g_originalPresent(swapChain, syncInterval, flags);
    }
    // Frame boundary for raster suppression's UI-phase tracking: the phase
    // resets here unless the UI RT is still bound (sticky pure-UI menus).
    RasterSuppress::NotifyFrameEnd();
    GameSidePatches::OnPresent();  // [GameSide] counters, every 300 frames
    Interface3DCapture::OnPresent();  // [I3DCapture] frame counter + log
    MenuScreenProjector::OnPresent(); // [MenuProj] frame's tags dropped + log
    ScreenMenuCapture::OnPresent();   // [ScreenMenu] frame counter + log
    WorkshopHighlight::OnPresent();   // [WorkshopHighlight] on only while the workshop is open
    PlantLook::OnPresent();           // [PlantLook] a look changed in the menu
    HookChain::OnPresent();  // [HookChain] hooked sites rechecked, every 600 frames
    HookChainProbe::OnPresent();  // [HookChainTest], off by default

    // Republish the backbuffer identity every frame so the OM hook can spot
    // the engine's final composite. Re-read rather than cached at init: a
    // resolution change recreates the buffers, and a stale pointer would
    // either stop matching (composite comes back) or, worse, match a
    // recycled allocation that is now something else.
    {
        ID3D11Texture2D* backbuffer = nullptr;
        if (SUCCEEDED(swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D),
                                           (void**)&backbuffer)) && backbuffer) {
            // Comparison identity only -- released immediately, never
            // dereferenced. The swapchain holds the real reference.
            g_backbufferTex.store(backbuffer, std::memory_order_relaxed);
            RasterSuppress::NotifyBackbuffer(backbuffer);
            backbuffer->Release();
        }
    }
    if (Diagnostics::ShouldEmitPeriodic(frameIndex)) {
        const auto gs = Diagnostics::SnapshotGameState();
        Diagnostics::EmitPeriodic(frameIndex, gs);
    }

    // Override Remix's RIDEV_NOLEGACY keyboard registration once the overlay
    // thread has had time to set it up (~1s after init). Internally idempotent:
    // returns immediately after the first successful RIDEV_REMOVE.
    if (frameIndex > 60) {
        RemixAPI::RestoreLegacyKeyboardInput();
    }

    // Once the Remix thread has finished init (g_remix.ready is set right
    // after Remix Startup / dxvk_RegisterD3D9Device returns), re-bind
    // raw-input keyboard+mouse to the game HWND. Win32 raw-input is
    // process-wide last-call-wins per device class; firing AFTER the
    // runtime's overlay-HWND registration lets us reclaim input for FO4.
    // Frame-number gating is unreliable -- new runtime builds can finish
    // init at very different frame counts.  Idempotent (returns after first
    // successful registration).
    // Paused while the Remix dev menu is open (2026-07-18): the menu owns
    // input then, and re-claiming raw input mid-menu would stomp whatever
    // the runtime's input path registered. Resumes the moment it closes.
    if (g_remix.ready && g_remix.gameHwnd && !WindowManager::IsMenuOpen()) {
        RemixAPI::RebindRawInputToGameWindow(g_remix.gameHwnd);
    }

    g_ui.presentCallCount++;

    // Deferred PreLoadGame reset (see g_uiResetRequested): drop the UI RT
    // detection state on the thread that owns it.
    //
    // 2026-10-11 (renderer show-through): suppression is NOT put dormant
    // here any more when the previous RT was the gameplay interface RT; it
    // keeps keying on that RT (pinned by the relock hint) until detection
    // locks one, like the stale-unlock path below. Nulling it left the
    // game's whole raster running under the path tracer whenever nothing
    // re-detected the RT after the load: with the HUD hidden (console `tm`)
    // and a console `coc` load nothing binds or clears the interface RT, so
    // one session ran ~43,500 presents of full game raster (500-4200
    // draws/frame, up to 260 ms GPU) until the next load or a menu. The
    // load screen is unaffected: the raster gate hands the screen to the
    // game while the world is inactive, and suppression is off then. The
    // main-menu RT (never seen in gameplay) still goes dormant.
    if (g_uiResetRequested.exchange(false, std::memory_order_acq_rel)) {
        RasterSuppress::NotifyTargetBound(false, false);
        // Multi-layer UI: the load tears down/recreates the engine's UI
        // surfaces; drop the frame layers AND the size-keyed staging pool.
        g_uiLayers.ReleaseFrameLayers();
        g_uiLayers.ReleaseStagings();
        g_uiLayers.pipboyFeedLayer = nullptr;
        g_overlay.staging.DropPending();
        BsExtraction::ClearLiveRTScreenSources();
        if (g_ui.renderTarget) {
            // UiRelockOnPreviousRT (gameplay RTs only; drops an older hint)
            RetireUiRtToHint(g_ui.renderTarget);
            g_ui.renderTarget->Release();
            g_ui.renderTarget = nullptr;
        }
        g_ui.locked = false;
        g_ui.currentlyBound.store(false, std::memory_order_relaxed);
        g_ui.clearCandidateCount = 0;
        g_ui.clearedThisFrame = false;
        g_ui.drawnThisFrame = false;
        g_ui.lastActivityPresent.store(presentIdx, std::memory_order_relaxed);
        // The hint holds a reference, so the pointer suppression keys on
        // cannot be recycled into an unrelated texture meanwhile.
        RasterSuppress::NotifyUiRT(g_uiRelockHint);
        _MESSAGE("FO4RemixPlugin: [UIRT] reset (%s): re-detecting; suppression %s",
                 g_uiResetForBackbuffer.exchange(false, std::memory_order_relaxed)
                     ? "backbuffer locked outside the main menu" : "save game load",
                 g_uiRelockHint ? "keeps the previous gameplay UI RT" : "dormant until detection");
    }
    g_uiOtherDetectedThisFrame = false;

    // Dormant-suppression watchdog (2026-09-26, cheap: three loads): the
    // Remix output is up but no UI RT is known, so every scene draw of the
    // game still executes. Logged once after 600 presents, then every 3600.
    if (g_config.suppressGameRaster && WindowManager::IsOutputVisible() &&
        !RasterSuppress::SceneSuppressionActive()) {
        ++g_suppressDormantPresents;
        if (g_suppressDormantPresents == 600 ||
            (g_suppressDormantPresents > 600 && g_suppressDormantPresents % 3600 == 0)) {
            _MESSAGE("FO4RemixPlugin: [UIRT] raster suppression DORMANT for %llu presents: Remix "
                     "output visible but no UI RT detected (candidates this frame=%d, relock "
                     "hint=%p, UiRelockOnPreviousRT=%d) -- the game renders its full frame",
                     (unsigned long long)g_suppressDormantPresents, g_ui.clearCandidateCount,
                     (void*)g_uiRelockHint, g_config.uiRelockOnPreviousRT ? 1 : 0);
        }
    } else {
        if (g_suppressDormantPresents >= 600) {
            _MESSAGE("FO4RemixPlugin: [UIRT] raster suppression active again after %llu dormant presents",
                     (unsigned long long)g_suppressDormantPresents);
        }
        g_suppressDormantPresents = 0;
    }

    // Reset per-frame ClearRTV candidate list for next frame's detection
    g_ui.clearCandidateCount = 0;

    // Register the game's device with Remix on the first Present (one attempt).
    if (!g_remix.initAttempted) {
        // Query game swap chain for resolution
        DXGI_SWAP_CHAIN_DESC scDesc = {};
        if (SUCCEEDED(swapChain->GetDesc(&scDesc)) && scDesc.BufferDesc.Width > 0) {
            g_remix.gameWidth = scDesc.BufferDesc.Width;
            g_remix.gameHeight = scDesc.BufferDesc.Height;
            g_remix.gameHwnd = scDesc.OutputWindow;
            _MESSAGE("FO4RemixPlugin: Game resolution: %ux%u (gameHwnd=%p)",
                     g_remix.gameWidth, g_remix.gameHeight, g_remix.gameHwnd);
        }
        g_remix.initAttempted = true;
        ID3D11Device* nativeDevice = nullptr;
        swapChain->GetDevice(__uuidof(ID3D11Device), (void**)&nativeDevice);
        if (nativeDevice && RemixAPI::Initialize(g_remix.gameHwnd,
                g_remix.gameWidth, g_remix.gameHeight, nativeDevice)) {
            g_remix.ready = RemixRenderer::Init();
            WindowManager::Init(nullptr, g_remix.gameHwnd);
        }
        if (nativeDevice) nativeDevice->Release();
        _MESSAGE("FO4RemixPlugin: [NativeD3D11] render-thread initialization ready=%d", g_remix.ready.load());
    }

    // Push time-of-day to Remix's atmosphere config keys. Game-data gate is
    // load-bearing: LookupFormByID returns null until the form DB is ready.
    // Same gate as the semantic-capture tick below.
    if (g_remix.ready && g_gameDataReady) {
        WeatherBridge::PushOncePerFrame();
        ImageSpaceBridge::PushOncePerFrame();
        GameLut::PushOncePerFrame();
        SceneGrade::PushOncePerFrame();
        PipboyScreenFeed::PushGlowExposureOncePerFrame();
    }

    // Hook OMSetRenderTargets + ClearRenderTargetView on first opportunity.
    // Only when a consumer exists: the HUD overlay needs them to find the UI
    // render target for capture, and raster suppression needs the same
    // detection (plus per-bind tracking) to keep UI draws executing. With
    // neither feature on, hkOMSetRenderTargets on every bind is pure overhead.
    if (!g_ui.contextHooked &&
        (g_config.hudOverlayEnabled || g_config.suppressGameRaster || g_config.statsPanel)) {
        ID3D11Device* hookDevice = nullptr;
        swapChain->GetDevice(__uuidof(ID3D11Device), (void**)&hookDevice);
        if (hookDevice) {
            ID3D11DeviceContext* hookCtx = nullptr;
            hookDevice->GetImmediateContext(&hookCtx);
            if (hookCtx) {
                void** ctxVtable = *reinterpret_cast<void***>(hookCtx);

                // OMSetRenderTargets (vtable index 33) — primary UI RT detection
                void* omSetRTsAddr = ctxVtable[33];
                bool omHooked = HookChain::HookEntry(
                    omSetRTsAddr, reinterpret_cast<void*>(&hkOMSetRenderTargets),
                    reinterpret_cast<void**>(&g_originalOMSetRTs),
                    { "Present", "OMSetRenderTargets", "UI render-target detection (HUD overlay, raster suppression)" });

                // ClearRenderTargetView (vtable index 50) — sets clearedThisFrame flag
                void* clearRTVAddr = ctxVtable[50];
                bool clearHooked = HookChain::HookEntry(
                    clearRTVAddr, reinterpret_cast<void*>(&hkClearRenderTargetView),
                    reinterpret_cast<void**>(&g_originalClearRTV),
                    { "Present", "ClearRenderTargetView", "UI render-target clear tracking" });

                if (omHooked && clearHooked) {
                    g_ui.contextHooked = true;
                    _MESSAGE("FO4RemixPlugin: OMSetRenderTargets hooked at %p, ClearRTV hooked at %p",
                             omSetRTsAddr, clearRTVAddr);
                } else if (omHooked) {
                    g_ui.contextHooked = true;
                    _MESSAGE("FO4RemixPlugin: OMSetRenderTargets hooked at %p (ClearRTV hook failed)", omSetRTsAddr);
                }
                hookCtx->Release();
            }
            hookDevice->Release();
        }
    }

    // Merge-instanced draw capture: hook DrawIndexedInstanced so the static
    // resolver can reuse the engine's own per-sub-model draw parameters for
    // BSMergeInstancedTriShape partitioning (see draw_capture.h). Idle cost
    // once hooked is one relaxed atomic load per draw call. Raster
    // suppression rides the same context hooks (its gates live inside the
    // draw detours), so it also forces the install.
    // Statistics panel: the draw/dispatch hooks are what measure whether the
    // game's raster runs, so they install with it even while suppression is off.
    if ((g_config.mergeInstanceExpansion && g_config.mergeInstanceDrawCapture) ||
        g_config.suppressGameRaster || g_config.statsPanel) {
        if (!DrawCapture::Hooked()) {
            ID3D11Device* dcDev = nullptr;
            swapChain->GetDevice(__uuidof(ID3D11Device), (void**)&dcDev);
            if (dcDev) {
                ID3D11DeviceContext* dcCtx = nullptr;
                dcDev->GetImmediateContext(&dcCtx);
                if (dcCtx) {
                    DrawCapture::InstallHook(dcCtx);
                    if (g_config.suppressGameRaster || g_config.statsPanel) {
                        RasterSuppress::InstallContextHooks(dcCtx);
                    }
                    dcCtx->Release();
                }
                dcDev->Release();
            }
        }
        DrawCapture::OnPresent();
    }

    // Stale-lock auto-unlock (2026-07-11 save-picker freeze). If the engine
    // switches or recreates its interface RT (load transitions do), the
    // locked pointer goes quiet: no matching binds, no matching clears. A
    // permanent lock then freezes the overlay on its last captured frame
    // forever -- and under raster suppression ALSO swallows every draw to
    // the new UI RT, so the real UI never even rasterizes. Drop the lock,
    // put suppression dormant (all draws forward while unlocked), and let
    // the detection phase re-run; it re-locks within a few frames of the
    // new RT's clear+sole-bind pattern.
    //
    // 2026-09-22: suppression no longer goes dormant here. Opening the Remix
    // menu left the HUD RT quiet for 300 presents, the unlock put
    // suppression to sleep, re-detection never re-locked, and the game's
    // whole raster frame ran under the path tracer for the rest of the
    // session (fps sank until unplayable). Detection needs only clears and
    // binds, which suppression never swallows, so suppression keeps keying
    // on the last known UI RT until a new one locks. The Remix menu being
    // open also no longer counts as quiet time.
    if (g_ui.locked && WindowManager::IsMenuOpen()) {
        g_ui.lastActivityPresent.store(presentIdx, std::memory_order_relaxed);
    }
    // [Performance] UiKeepLockWhileHidden (2026-09-26, console `tm`): while
    // the overlay sits in its hidden-clear state no UI layer at all is drawn
    // or bound, so the RT is quiet because the UI is hidden, not because the
    // engine switched RTs. Unlocking here lost the HUD for good after `tm`:
    // the engine binds the interface RT again without clearing it, and clear
    // detection never fired until a pause menu (run 35: unlock at 4925, no
    // re-detection until 23695). A real RT switch still unlocks: the new RT's
    // clear+bind ends the hidden state and the quiet timer runs again.
    if (g_ui.locked && g_config.uiKeepLockWhileHidden && g_uiHidden.cleared) {
        g_ui.lastActivityPresent.store(presentIdx, std::memory_order_relaxed);
    }
    if (g_ui.locked &&
        presentIdx - g_ui.lastActivityPresent.load(std::memory_order_relaxed) >
            kUiStaleUnlockFrames) {
        _MESSAGE("FO4RemixPlugin: [UIRT] locked RT %p quiet for %llu presents -- "
                 "unlocking, re-detecting (suppression %s)",
                 g_ui.renderTarget,
                 (unsigned long long)kUiStaleUnlockFrames,
                 g_uiRtSeenInGameplay ? "keeps the last UI RT" : "drops the non-gameplay UI RT");
        if (g_ui.renderTarget) {
            // UiRelockOnPreviousRT (gameplay RTs only; drops an older hint)
            RetireUiRtToHint(g_ui.renderTarget);
            g_ui.renderTarget->Release();
        }
        // Suppression keys on the hint, which holds a reference. Keying on
        // g_ui.renderTarget itself (as before) left RasterSuppress holding
        // the pointer just released whenever the RT was not a gameplay RT
        // (no hint taken): a recycled allocation could then match it.
        RasterSuppress::NotifyUiRT(g_uiRelockHint);
        g_ui.renderTarget = nullptr;
        g_ui.locked = false;
        g_ui.currentlyBound.store(false, std::memory_order_relaxed);
        g_ui.clearCandidateCount = 0;   // stale pointers must not false-match
        g_ui.clearedThisFrame = false;
        g_ui.drawnThisFrame = false;
        g_ui.lastActivityPresent.store(presentIdx, std::memory_order_relaxed);
    }

    // Capture UI render target for screen overlay (isolated UI without 3D scene).
    // Require the RT to be zeroed this frame (ClearRTV or our force-clear --
    // stale accumulated content would ghost) AND either a bind EVENT
    // (drawnThisFrame) or a STICKY bind (currentlyBound): pure-UI modes such
    // as main-menu popups leave the UI RT bound across frames with no
    // OMSetRenderTargets traffic, and requiring a per-frame bind event froze
    // the capture on the popup's first frame.
    bool uiCleared = g_ui.clearedThisFrame.exchange(false);
    bool uiDrawn = g_ui.drawnThisFrame.exchange(false);
    bool uiActiveThisFrame =
        uiCleared && (uiDrawn || g_ui.currentlyBound.load(std::memory_order_relaxed));

    // ---- Multi-layer UI capture (2026-07-18, reworked same day) ----
    // Composite = recorded Scaleform layers (clear order, bottom-most
    // first) with the LOCKED interface RT blended LAST on top. The locked
    // RT must NOT come from the recorded-layer list: the engine frequently
    // skips its transparent clear (that is why the legacy path force-
    // clears it on bind), so clear-event recording misses it -- v1 of this
    // block dropped the entire in-game HUD whenever any other layer was
    // present, and with no captures replacing the overlay the loading
    // screen stuck on screen forever. The locked RT rides its own
    // uiActiveThisFrame machinery (force-clear + sticky bind) instead.
    bool multiLayerCaptured = false;
    const bool lockedRtActive =
        g_ui.renderTarget != nullptr && uiActiveThisFrame;
    // Composite only when a non-interface layer is actually in play (menu /
    // Pip-Boy / terminal / load screen). Plain HUD frames -- the vast
    // majority -- keep the legacy single-RT path below and its exact perf
    // profile (no zero-fill + blend + re-un-premultiply passes).
    // ---- Pip-Boy screen feed capture (2026-07-18 v2) ----
    // While the 1P Pip-Boy screen mesh is live (SemanticCapture gate:
    // Screen:0 registered + submitted + firing, viewmodel active), route
    // the Pip-Boy Scaleform layer's pixels onto the MESH instead of the
    // full-screen composite. Candidate = a bound panel layer that is
    // neither the interface RT nor screen-sized (876x700 in the field
    // log). Fed every frame on the GPU (PipboyScreenFeed): tinted into a
    // ring texture and re-pointed in place, with no readback and no
    // re-resolve. Without the runtime support the feed is off and the layer
    // composites as a panel.
    // [Overlay] PipboyPresentation 1 (panel only) turns the feed off here:
    // the Pip-Boy layer then composites as a panel, and the wrist mesh keeps
    // its own screen texture -- the UI shows once instead of twice.
    // Only while the Pip-Boy menu is open: terminals draw into the same pooled
    // 876x700 target, and their UI must not go to the wrist.
    const bool pipFeedWanted =
        g_config.overlayMultiLayer && g_config.pipboyScreenFeed &&
        g_config.pipboyPresentation != 1 &&
        g_remix.ready && PipboyScreenFeed::Available() &&
        LoadingMenuWatch::PipboyOpen() && SemanticCapture::PipboyScreenFeedWanted();
    PipboyScreenFeed::OnPresent();
    if (pipFeedWanted) {
        const MultiLayerUI::Layer* cand = nullptr;
        for (int i = 0; i < g_uiLayers.count; ++i) {
            const auto& L = g_uiLayers.layers[i];
            if (!L.tex || !L.bound || L.top) continue;
            if (L.tex == g_ui.renderTarget) continue;
            if (L.w == g_remix.gameWidth && L.h == g_remix.gameHeight) continue;
            cand = &L;
            break;
        }
        if (cand) {
            ID3D11Device* fdev = nullptr;
            swapChain->GetDevice(__uuidof(ID3D11Device), (void**)&fdev);
            if (fdev) {
                ID3D11DeviceContext* fctx = nullptr;
                fdev->GetImmediateContext(&fctx);
                if (fctx) {
                    const bool fed = PipboyScreenFeed::Update(fdev, fctx, MultiLayerUI::Source(*cand));
                    g_uiLayers.pipboyFeedLayer = fed ? cand->tex : nullptr;
                    fctx->Release();
                }
                fdev->Release();
            }
        }
    }

    // The pooled menu target (the first panel layer, the feed's rule) of a
    // menu the game shows on a screen mesh: MenuScreenProjector draws the
    // mesh's tagged shapes with the game's camera into a window-sized layer.
    // The menu layer leaves the composite only on a frame the projection put
    // at least one triangle on screen; on any other frame it composites as a
    // panel, so the UI is never shown nowhere. Not while the wrist feed shows
    // the Pip-Boy, and not for the Pip-Boy with PipboyPresentation 1 (panel).
    const MultiLayerUI::Layer* menuLayer = nullptr;
    for (int i = 0; i < g_uiLayers.count; ++i) {
        const auto& L = g_uiLayers.layers[i];
        if (!L.tex || !L.bound || L.top) continue;
        if (L.tex == g_ui.renderTarget) continue;
        if (L.w == g_remix.gameWidth && L.h == g_remix.gameHeight) continue;
        menuLayer = &L;
        break;
    }
    ID3D11Texture2D* projectedLayer = nullptr;
    if (menuLayer && g_config.hudOverlayEnabled && g_config.overlayMultiLayer && g_remix.ready &&
        WindowManager::IsOutputVisible() &&
        !(pipFeedWanted && menuLayer->tex == g_uiLayers.pipboyFeedLayer) &&
        !(g_config.pipboyPresentation == 1 && LoadingMenuWatch::PipboyOpen())) {
        ID3D11Device* pdev = nullptr;
        swapChain->GetDevice(__uuidof(ID3D11Device), (void**)&pdev);
        if (pdev) {
            ID3D11DeviceContext* pctx = nullptr;
            pdev->GetImmediateContext(&pctx);
            if (pctx) {
                ID3D11Texture2D* menuTex = menuLayer->tex;
                if (MenuScreenProjector::Draw(pdev, pctx, MultiLayerUI::Source(*menuLayer),
                                              g_remix.gameWidth, g_remix.gameHeight)) {
                    projectedLayer = menuTex;
                }
                pctx->Release();
            }
            pdev->Release();
        }
    }

    // Layers left out of the composite because they present on a mesh:
    // RT-backed material sources (scopes, RT screens), the wrist-fed Pip-Boy
    // layer (PipboyPresentation 2; 0 shows it on the wrist and as a panel),
    // and the menu layer MenuScreenProjector put on screen this frame.
    // Excluded layers stay recorded and bound-tracked: their Scaleform draws
    // must keep executing under raster suppression or the mesh capture goes
    // stale. Every other layer composites: screen-sized ones 1:1, the rest as
    // the centered aspect-fit panel, so the UI is never presented nowhere.
    auto LayerExcluded = [&](ID3D11Texture2D* tex) -> bool {
        if (g_config.viewModelScreenRefreshFrames != 0 &&
            BsExtraction::IsLiveRTScreenSource(tex)) return true;
        if (projectedLayer && tex == projectedLayer) return true;
        return pipFeedWanted && tex == g_uiLayers.pipboyFeedLayer &&
               g_config.pipboyPresentation == 2;
    };
    int otherBoundLayers = 0;
    bool anyUiLayerBound = false;   // hidden-UI detection: raw, ignores UiSkipLayerMask
    for (int i = 0; i < g_uiLayers.count; ++i) {
        const auto& L = g_uiLayers.layers[i];
        if (L.tex && L.bound && L.tex != g_ui.renderTarget && !LayerExcluded(L.tex)) {
            anyUiLayerBound = true;
            if (!UiLayerSkipped(L.tex)) ++otherBoundLayers;
        }
    }
    // [Overlay] UiSkipLayerMask may drop the interface RT itself.
    const bool lockedSkipped = UiLayerSkipped(g_ui.renderTarget);
    // Diag: log the layer set when it changes ([UILayer], capped). Outside
    // the composite gate on purpose: when every non-interface layer is a
    // live-screen exclusion (Pip-Boy raised, nothing else) the composite
    // never engages, and these lines are the only field evidence the
    // exclusion actually matched (live=1).
    if (g_config.overlayMultiLayer && g_uiLayers.count > 0) {
        uint64_t sig = 0x9E3779B97F4A7C15ull * (uint64_t)(g_uiLayers.count + 1);
        for (int i = 0; i < g_uiLayers.count; ++i) {
            sig ^= (uint64_t)(uintptr_t)g_uiLayers.layers[i].tex +
                   (g_uiLayers.layers[i].bound ? 1u : 0u) + i * 0x1000193u;
        }
        if (sig != g_uiLayers.lastLogSig && g_uiLayers.logCount < 60) {
            g_uiLayers.lastLogSig = sig;
            ++g_uiLayers.logCount;
            for (int i = 0; i < g_uiLayers.count; ++i) {
                const auto& L = g_uiLayers.layers[i];
                _MESSAGE("FO4RemixPlugin: [UILayer] #%d tex=%p %ux%u bound=%d excluded=%d top=%d",
                         i, (void*)L.tex, L.w, L.h, L.bound ? 1 : 0,
                         LayerExcluded(L.tex) ? 1 : 0, L.top ? 1 : 0);
            }
        }
    }
    // UiAlphaCutoff / UiGamma are CPU-only pixel passes: bypass the GPU path
    // while either is set (drop the GPU set so the two never stack).
    const bool gpuHudWanted = g_config.hudOverlayEnabled && g_config.gpuHudOverlay &&
                              g_remix.ready && RemixAPI::SupportsGpuScreenOverlay() &&
                              !UiNeedsCpuOnlyProcessing();
    if (!gpuHudWanted && g_gpuHud.live) {
        RemixAPI::DrawScreenOverlayD3D11(nullptr, 0);
        g_gpuHud.live = false;
    }

    // Hidden-UI clear (console `tm`, [Overlay] UiHiddenClearFrames). No UI
    // activity = the interface RT neither bound this frame nor still bound
    // from an earlier one (sticky pure-UI menus), and no other Scaleform
    // layer bound. A skipped clear alone does not count as quiet: the force-
    // clear-on-bind covers that, and a merely-cleared-but-unbound RT is empty
    // anyway. Several consecutive quiet presents are required so a single
    // frame the engine skips the UI pass never flickers the HUD. The Remix
    // menu being open is not quiet time (the game UI goes idle under it).
    {
        const bool anyUiActivity = uiDrawn ||
            g_ui.currentlyBound.load(std::memory_order_relaxed) || anyUiLayerBound;
        const uint32_t n = g_config.overlayUiHiddenClearFrames;
        if (!g_config.hudOverlayEnabled || n == 0 || anyUiActivity ||
            WindowManager::IsMenuOpen()) {
            g_uiHidden.quietFrames = 0;
            if (anyUiActivity) g_uiHidden.cleared = false;
        } else if (++g_uiHidden.quietFrames >= n && !g_uiHidden.cleared) {
            ClearUiOverlay("no UI drawn");
        }
    }
    if (g_config.hudOverlayEnabled && g_config.overlayMultiLayer &&
        g_remix.ready && otherBoundLayers > 0) {
        ID3D11Device* device = nullptr;
        swapChain->GetDevice(__uuidof(ID3D11Device), (void**)&device);
        if (device) {
            ID3D11DeviceContext* context = nullptr;
            device->GetImmediateContext(&context);
            if (context) {
                const uint32_t dw = g_remix.gameWidth;
                const uint32_t dh = g_remix.gameHeight;
                // Map-first capture (2026-07-20): each layer's staging holds
                // the copy queued LAST frame; map it with DO_NOT_WAIT and
                // queue this frame's copy afterwards, so the game thread
                // never drains the GPU pipeline (the old per-layer
                // copy-then-map pattern cost one full GPU sync PER LAYER
                // per frame). The composite only builds when EVERY layer
                // mapped — a partial set would drop a layer for a frame
                // (visible flicker); keeping the previous overlay one more
                // frame is invisible. Miss cases: a layer's first frame
                // (nothing queued yet) or the GPU still chewing last
                // frame's copy.
                struct CapLayer {
                    ID3D11Texture2D*         tex;
                    uint32_t                 w, h;
                    MultiLayerUI::Staging*   st;
                    int                      slot;      // mapped ring slot, -1 if none
                    D3D11_MAPPED_SUBRESOURCE m;
                };
                CapLayer caps[MultiLayerUI::kMaxLayers + 1];
                int capCount = 0;
                for (int i = 0; i < g_uiLayers.count; ++i) {
                    const auto& L = g_uiLayers.layers[i];
                    if (!L.tex || !L.bound) continue;
                    if (L.tex == g_ui.renderTarget) continue;  // blended last below
                    if (L.top) continue;                       // above the interface RT
                    if (UiLayerSkipped(L.tex)) continue;       // [Overlay] UiSkipLayerMask
                    if (LayerExcluded(L.tex)) continue;        // presents on a mesh
                    caps[capCount++] = { MultiLayerUI::Source(L), L.w, L.h, nullptr, -1, {} };
                }
                // Interface RT on top: HUD, subtitles, notifications draw
                // over any panel layer (Pip-Boy, terminal).
                if (lockedRtActive && !lockedSkipped) {
                    D3D11_TEXTURE2D_DESC ld;
                    g_ui.renderTarget->GetDesc(&ld);
                    caps[capCount++] = { g_ui.renderTarget, ld.Width, ld.Height, nullptr, -1, {} };
                }
                // Top layers (screen-space menus: the mouse cursor) over all.
                for (int i = 0; i < g_uiLayers.count; ++i) {
                    const auto& L = g_uiLayers.layers[i];
                    if (!L.tex || !L.bound || !L.top) continue;
                    if (UiLayerSkipped(L.tex) || LayerExcluded(L.tex)) continue;
                    caps[capCount++] = { L.tex, L.w, L.h, nullptr, -1, {} };
                }
                bool gpuDone = false;
                if (gpuHudWanted && capCount > 0 &&
                    capCount <= (int)REMIXAPI_SCREEN_OVERLAY_MAX_LAYERS) {
                    remixapi_ScreenOverlayLayerD3D11 gl[MultiLayerUI::kMaxLayers + 1] = {};
                    for (int i = 0; i < capCount; ++i) {
                        gl[i].texture2D = caps[i].tex;
                        gl[i].flags = UiGpuLayerFlags();
                        gl[i].opacity = 1.0f;
                        LayerDestRect(caps[i].w, caps[i].h, dw, dh, gl[i].rect);
                    }
                    gpuDone = SubmitGpuHud(gl, (uint32_t)capCount);
                }
                if (gpuDone) {
                    multiLayerCaptured = true;
                    if (!g_ui.locked && lockedRtActive) {
                        g_ui.locked = true;
                        _MESSAGE("FO4RemixPlugin: UI RT locked at %p (multi-layer, GPU)",
                                 g_ui.renderTarget);
                    }
                } else {
                    bool allMapped = capCount > 0;
                    for (int i = 0; i < capCount; ++i) {
                        auto& c = caps[i];
                        c.st = GetLayerStaging(device, c.tex, c.w, c.h, presentIdx);
                        if (c.st) c.slot = c.st->ring.MapNewest(context, &c.m);
                        if (c.slot < 0) {
                            allMapped = false;
                        }
                    }
                    int blended = 0;
                    auto& comp = g_uiLayers.composite;
                    if (allMapped) {
                        comp.assign((size_t)dw * dh * 4, 0);
                        for (int i = 0; i < capCount; ++i) {
                            const auto& c = caps[i];
                            BlendLayerIntoComposite(
                                static_cast<const uint8_t*>(c.m.pData),
                                c.m.RowPitch, c.w, c.h, comp.data(), dw, dh);
                            ++blended;
                        }
                    }
                    for (int i = 0; i < capCount; ++i) {
                        if (caps[i].slot >= 0) context->Unmap(caps[i].st->ring.tex[caps[i].slot], 0);
                    }
                    // Queue this frame's copies (also primes first-frame layers).
                    for (int i = 0; i < capCount; ++i) {
                        if (caps[i].st) caps[i].st->ring.Queue(context, caps[i].tex, presentIdx);
                    }
                    if (blended > 0) {
                        std::lock_guard<std::mutex> lock(g_overlay.mutex);
                        g_overlay.pixels.resize((size_t)dw * dh * 4);
                        ConvertUiPixels(comp.data(), dw * 4, g_overlay.pixels.data(), dw, dh);
                        g_overlay.width = dw;
                        g_overlay.height = dh;
                        g_overlay.dxgiFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
                        g_overlay.ready = true;
                        multiLayerCaptured = true;
                        // Same post-first-capture lock as the legacy path: the
                        // locked state arms the on-bind force-clear (the engine
                        // frequently skips the interface RT's clear) and the
                        // stale-unlock lifecycle.
                        if (!g_ui.locked && lockedRtActive) {
                            g_ui.locked = true;
                            _MESSAGE("FO4RemixPlugin: UI RT locked at %p (multi-layer)",
                                     g_ui.renderTarget);
                        }
                    }
                }
                context->Release();
            }
            device->Release();
        }
    }

    // Gate on hudOverlayEnabled: without it this block ran the full capture
    // every frame — CopyResource + Map(READ) on a just-copied staging texture
    // (a forced CPU<->GPU pipeline stall on the game's render thread) plus a
    // ~1M-pixel un-premultiply pass — only for OnFrame to discard the result
    // because submission is gated on the same flag.
    // UiSkipLayerMask dropping the interface RT: empty the overlay once
    // instead of leaving its last image up.
    if (!multiLayerCaptured && lockedSkipped && uiActiveThisFrame) {
        if (!g_uiHidden.skipCleared) {
            ClearUiOverlay("interface RT skipped by UiSkipLayerMask");
            g_uiHidden.skipCleared = true;
        }
    } else if (!lockedSkipped) {
        g_uiHidden.skipCleared = false;
    }
    if (!multiLayerCaptured && !lockedSkipped &&
        g_config.hudOverlayEnabled && g_remix.ready && g_ui.renderTarget && uiActiveThisFrame) {
        ID3D11Device* device = nullptr;
        swapChain->GetDevice(__uuidof(ID3D11Device), (void**)&device);
        if (device) {
            ID3D11DeviceContext* context = nullptr;
            device->GetImmediateContext(&context);

            // GPU path: one full-screen premultiplied layer, stretched like
            // the CPU image. The staging ring below is skipped entirely.
            bool gpuDone = false;
            if (context && gpuHudWanted) {
                remixapi_ScreenOverlayLayerD3D11 layer = {};
                layer.texture2D = g_ui.renderTarget;
                layer.flags = UiGpuLayerFlags();
                layer.opacity = 1.0f;
                gpuDone = SubmitGpuHud(&layer, 1);
                if (gpuDone && !g_ui.locked) {
                    g_ui.locked = true;
                    _MESSAGE("FO4RemixPlugin: UI RT locked at %p (GPU)", g_ui.renderTarget);
                }
            }

            if (context && !gpuDone) {
                D3D11_TEXTURE2D_DESC uiDesc;
                g_ui.renderTarget->GetDesc(&uiDesc);

                // Create/recreate staging texture if dimensions or format changed
                if (!g_overlay.staging.Valid() || g_overlay.stagingWidth != uiDesc.Width ||
                    g_overlay.stagingHeight != uiDesc.Height || g_overlay.stagingFormat != uiDesc.Format) {
                    g_overlay.staging.Release();

                    D3D11_TEXTURE2D_DESC stagingDesc = {};
                    stagingDesc.Width = uiDesc.Width;
                    stagingDesc.Height = uiDesc.Height;
                    stagingDesc.MipLevels = 1;
                    stagingDesc.ArraySize = 1;
                    stagingDesc.Format = uiDesc.Format;
                    stagingDesc.SampleDesc.Count = 1;
                    stagingDesc.Usage = D3D11_USAGE_STAGING;
                    stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

                    if (g_overlay.staging.Create(device, stagingDesc)) {
                        g_overlay.stagingWidth = uiDesc.Width;
                        g_overlay.stagingHeight = uiDesc.Height;
                        g_overlay.stagingFormat = uiDesc.Format;
                        _MESSAGE("FO4RemixPlugin: Created UI overlay staging ring %ux%u fmt=%u",
                                 g_overlay.stagingWidth, g_overlay.stagingHeight, (unsigned)g_overlay.stagingFormat);
                    } else {
                        _MESSAGE("FO4RemixPlugin: Failed to create UI overlay staging ring");
                    }
                }

                if (g_overlay.staging.Valid()) {
                    // Map-first: read the newest queued copy the GPU has
                    // finished (DO_NOT_WAIT, see StagingRing), then queue
                    // this frame's copy.
                    D3D11_MAPPED_SUBRESOURCE mapped;
                    const int slot = g_overlay.staging.MapNewest(context, &mapped);
                    HRESULT hr = slot >= 0 ? S_OK : DXGI_ERROR_WAS_STILL_DRAWING;
                    if (SUCCEEDED(hr)) {
                        uint32_t w = g_overlay.stagingWidth;
                        uint32_t h = g_overlay.stagingHeight;
                        uint32_t rowBytes = w * 4;

                        std::lock_guard<std::mutex> lock(g_overlay.mutex);
                        g_overlay.pixels.resize(rowBytes * h);

                        // Copy pixels and un-premultiply alpha.
                        // The UI RT uses SrcAlpha/1-SrcAlpha blending onto a (0,0,0,0) background,
                        // so RGB values are premultiplied. DrawScreenOverlay expects straight alpha.
                        // [Overlay] UiAlphaMode/UiAlphaCutoff/UiGamma apply here.
                        ConvertUiPixels(static_cast<const uint8_t*>(mapped.pData), mapped.RowPitch,
                                        g_overlay.pixels.data(), w, h);

                        g_overlay.width = w;
                        g_overlay.height = h;
                        g_overlay.dxgiFormat = uiDesc.Format;
                        g_overlay.ready = true;

                        context->Unmap(g_overlay.staging.tex[slot], 0);

                        // Lock the RT pointer after first successful capture —
                        // stops re-detection from picking the wrong RT on future frames
                        if (!g_ui.locked) {
                            g_ui.locked = true;
                            _MESSAGE("FO4RemixPlugin: UI RT locked at %p (%ux%u)",
                                     g_ui.renderTarget, w, h);
                        }
                    }

                    // Queue this frame's copy for a later capture frame's
                    // non-blocking map (also primes the very first frame).
                    g_overlay.staging.Queue(context, g_ui.renderTarget, presentIdx);
                }
            }
            if (context) context->Release();
            device->Release();
        }
    }

    // [Logging] UiDrawCensus: log/arm while this frame's layers are known.
    UiCensusTick(presentIdx, swapChain);

    // Multi-layer UI: drop this frame's layer refs (recorded fresh each
    // frame by the ClearRTV hook; the staging pool persists).
    g_uiLayers.ReleaseFrameLayers();

    // Remix menu Host Settings: apply changed values before this frame's
    // resolve/cull work reads them. One generation load when nothing moved.
    if (perfHookStartNs) {
        PerfLog::AddPhaseNs(PerfLog::Phase::HookPre, PerfLog::NowNs() - perfHookStartNs);
    }
    if (g_remix.ready) {
        PerfLog::Scope perfScope(PerfLog::Phase::HostPoll);
        HostSettings::Poll();
    }
    // Statistics panel + [RasterStat] warning: this frame's measured raster
    // activity (published by NotifyFrameEnd above) and the other counters.
    PluginStats::Tick();

    // Phase 1B: tick the semantic-capture resolve loop + TTL sweep.
    // Called from hkPresent (game thread) so we have the D3D11 device for
    // texture readbacks. Mirrors Skyrim's EndFrame call site exactly.
    // Internally rate-limits resolve work; resolver cost is bounded per call.
    if (g_remix.ready && g_gameDataReady) {
        FO4_TRACY_SCOPE("SemanticCapture::Tick");
        PerfLog::Scope perfScope(PerfLog::Phase::Tick);
        ID3D11Device* semanticDevice = nullptr;
        swapChain->GetDevice(__uuidof(ID3D11Device), (void**)&semanticDevice);
        if (semanticDevice) {
            SemanticCapture::Tick(semanticDevice);
            ProjectedDecals::Tick(semanticDevice, SemanticCapture::LoadingScreenActive());
            semanticDevice->Release();
        }
    }

    // Phase 1B: cell orchestration retired. Geometry capture is now event-driven
    // via semantic_capture (BSLightingShaderProperty render-pass hook). Terrain
    // regresses until a later phase revives it on an event-driven path.

    // Placed lights (revived 2026-07-07; became visible the moment the
    // Vault-111 walls sealed and skybox leakage stopped lighting interiors).
    // Poll the loaded cells' LIGH refs here on the game thread -- every 60
    // frames, or immediately when the player's cell changes -- and queue a
    // full snapshot; RemixRenderer::OnFrame diffs and applies it on the
    // Remix thread. Extraction cost is a flat object-list walk per loaded
    // cell, trivial at this cadence.
    // 2026-09-24 light audit 2: the snapshot also takes the engine's own light
    // list (addon-node / NIF lights with no LIGH reference) and positions
    // from the live NiLights; s_heldLights keeps a reference on each of
    // those so the per-frame follow pass below can re-read their world
    // position safely until the next full poll releases them.
    static std::vector<ExtractedLight> s_heldLights;
    if (g_remix.ready && g_gameDataReady && g_config.lightsEnabled) {
        static uint32_t s_lightPollCounter = 60;
        static uint32_t s_followCounter = 0;
        static uintptr_t s_lastLightCell = 0;
        PerfLog::Scope perfScope(PerfLog::Phase::LightsPoll);
        const uintptr_t cellNow = BsExtraction::GetPlayerCellPtr();
        ++s_lightPollCounter;
        const bool dumpNow = BsExtraction::TakeLightDumpRequest();
        if (cellNow && (dumpNow || s_lightPollCounter >= 60 || cellNow != s_lastLightCell)) {
            s_lightPollCounter = 0;
            s_followCounter = 0;
            s_lastLightCell = cellNow;
            std::vector<ExtractedLight> lights;
            std::vector<uintptr_t> cells;
            FixtureLights::BeginPoll();
            for (const auto& ci : BsExtraction::GetLoadedCells()) {
                auto cellLights = BsExtraction::ExtractCellLights(ci.cellPtr);
                lights.insert(lights.end(), cellLights.begin(), cellLights.end());
                cells.push_back(ci.cellPtr);
            }
            BsExtraction::AppendEngineListLights(lights);
            WindowLights::Apply(lights, cells);
            FillLights::Apply(lights);
            // Hold the new set before releasing the old one: a light in both
            // never drops to zero in between.
            if (g_config.lightsFollowIntervalFrames > 0) BsExtraction::HoldLightRefs(lights);
            BsExtraction::ReleaseLightRefs(s_heldLights);
            if (dumpNow) BsExtraction::DumpLights(lights);
            s_heldLights = lights;
            RemixRenderer::QueueLights(std::move(lights));
        } else if (g_config.lightsFollowIntervalFrames > 0) {
            // [Lights] TransientLights: every frame, the snapshot takes the
            // lights the engine added since and drops the ones it removed.
            bool changed = BsExtraction::UpdateEngineListLights(s_heldLights);
            if (!s_heldLights.empty() && ++s_followCounter >= g_config.lightsFollowIntervalFrames) {
                s_followCounter = 0;
                std::vector<ExtractedLight> moved;
                if (BsExtraction::RefreshLiveLightPositions(s_heldLights, g_config.lightsFollowMinMoveUnits, &moved)) {
                    changed = true;
                }
                // Most frames only a few lights flicker or move: those are sent alone.
                if (!changed && !moved.empty()) RemixRenderer::QueueLightChanges(std::move(moved));
            }
            if (changed) RemixRenderer::QueueLights(std::vector<ExtractedLight>(s_heldLights));
        }
    } else if (!s_heldLights.empty()) {
        BsExtraction::ReleaseLightRefs(s_heldLights);
        s_heldLights.clear();
    }
    if (g_remix.ready && g_gameDataReady) LensFlares::Update(s_heldLights);

    // [VRAM] telemetry: process-wide adapter usage (DXGI -- covers the game's
    // D3D11 AND dxvk-remix's Vulkan, same process) plus the raster-suppression
    // counters. This is the A/B instrument for the modded-texture budget
    // fight: with SuppressGameRaster on, "used" should fall well below
    // "budget" as WDDM demotes unreferenced game textures; suppressed/fwd
    // counters prove the kill switch is live.
    // 2026-07-20: the query now runs every ~60 frames (was 300, log-only) and
    // publishes the reading to g_vramUsed/BudgetMiB -- the pressure signal for
    // SemanticCapture::Tick's force-eviction (GetVramBudgetSnapshot). The log
    // line keeps its ~300-frame cadence.
    {
        PerfLog::Scope perfScope(PerfLog::Phase::VramQuery);
        static uint32_t s_vramQueryCounter = 0;
        static uint32_t s_vramLogCounter = 0;
        static IDXGIAdapter3* s_adapter3 = nullptr;
        static bool s_adapterTried = false;
        ++s_vramLogCounter;
        if (++s_vramQueryCounter >= 60) {
            s_vramQueryCounter = 0;
            if (!s_adapterTried) {
                s_adapterTried = true;
                ID3D11Device* dev = nullptr;
                swapChain->GetDevice(__uuidof(ID3D11Device), (void**)&dev);
                if (dev) {
                    IDXGIDevice* dxgiDev = nullptr;
                    if (SUCCEEDED(dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgiDev))) {
                        IDXGIAdapter* adapter = nullptr;
                        if (SUCCEEDED(dxgiDev->GetAdapter(&adapter))) {
                            adapter->QueryInterface(__uuidof(IDXGIAdapter3), (void**)&s_adapter3);
                            adapter->Release();
                        }
                        dxgiDev->Release();
                    }
                    dev->Release();
                }
                if (!s_adapter3) {
                    _MESSAGE("FO4RemixPlugin: [VRAM] IDXGIAdapter3 unavailable; no budget telemetry");
                }
            }
            if (s_adapter3) {
                DXGI_QUERY_VIDEO_MEMORY_INFO local = {};
                if (SUCCEEDED(s_adapter3->QueryVideoMemoryInfo(
                        0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local))) {
                    g_vramUsedMiB.store(local.CurrentUsage >> 20,
                                        std::memory_order_relaxed);
                    g_vramBudgetMiB.store(local.Budget >> 20,
                                          std::memory_order_relaxed);
                    if (s_vramLogCounter >= 300) {
                        s_vramLogCounter = 0;
                        uint64_t suppressed = 0, fwdUi = 0, fwdQuery = 0, suppComposite = 0;
                        RasterSuppress::ConsumeStats(&suppressed, &fwdUi, &fwdQuery,
                                                     &suppComposite);
                        _MESSAGE("FO4RemixPlugin: [VRAM] process local used=%llu MiB "
                                 "budget=%llu MiB | raster suppress=%d drawsSuppressed=%llu "
                                 "fwdUI=%llu fwdQuery=%llu composite=%llu (since last)",
                                 (unsigned long long)(local.CurrentUsage >> 20),
                                 (unsigned long long)(local.Budget >> 20),
                                 g_config.suppressGameRaster ? 1 : 0,
                                 (unsigned long long)suppressed,
                                 (unsigned long long)fwdUi,
                                 (unsigned long long)fwdQuery,
                                 (unsigned long long)suppComposite);
                        uint64_t dispSupp = 0, dispFwd = 0, cmdLists = 0, uavBinds = 0;
                        RasterSuppress::ConsumeExtraStats(&dispSupp, &dispFwd, &cmdLists,
                                                          &uavBinds);
                        _MESSAGE("FO4RemixPlugin: [VRAM] raster suppress compute=%d "
                                 "dispatchSuppressed=%llu dispatchForwarded=%llu "
                                 "commandLists=%llu directUavRtvBinds=%llu (since last)",
                                 g_config.suppressGameCompute ? 1 : 0,
                                 (unsigned long long)dispSupp, (unsigned long long)dispFwd,
                                 (unsigned long long)cmdLists, (unsigned long long)uavBinds);
                        RasterSuppress::LogPeriodic();
                    }
                }
            }
        }
    }

    if (g_remix.ready && RemixAPI::IsNativeD3D11()) {
        ID3D11Texture2D* backbuffer = nullptr;
        if (SUCCEEDED(swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&backbuffer))) {
            static OverlayData lastOverlay;
            if (g_uiHidden.dropCpuImage) {
                // Hidden-UI clear / skipped interface RT: stop resubmitting
                // the last CPU image.
                g_uiHidden.dropCpuImage = false;
                lastOverlay.valid = false;
                std::vector<uint8_t>().swap(lastOverlay.pixels);
            }
            if (g_gpuHud.live && lastOverlay.valid) {
                // The runtime composites the GPU layers; resubmitting the
                // last CPU image would stack a stale copy under them.
                lastOverlay.valid = false;
                std::vector<uint8_t>().swap(lastOverlay.pixels);
            }
            if (g_overlay.ready) {
                std::lock_guard<std::mutex> lock(g_overlay.mutex);
                lastOverlay.pixels.swap(g_overlay.pixels);
                lastOverlay.width = g_overlay.width;
                lastOverlay.height = g_overlay.height;
                lastOverlay.dxgiFormat = static_cast<uint32_t>(g_overlay.dxgiFormat);
                lastOverlay.valid = true;
                g_overlay.ready = false;
            }
            WindowManager::BeginFrame();
            // Present guard: whether this frame's game raster was suppressed.
            // Read before OnFrame/Tick, which can move the gate.
            // Latched only: legacy RasterGateLatch=0 flips per frame by design.
            const bool rasterSuppressedThisFrame =
                RasterSuppress::SceneSuppressionActive() && WindowManager::RemixLatched();
            RemixAPI::ConsumeRenderedFrame();  // drop any stale flag
            try {
                PerfLog::Scope perfScope(PerfLog::Phase::OnFrame);
                RemixRenderer::OnFrame(Camera::Get(), lastOverlay, backbuffer);
            } catch (const std::exception& e) {
                _MESSAGE("FO4RemixPlugin: [NativeD3D11] frame exception: %s", e.what());
                RemixAPI::RenderD3D11(backbuffer, false);
            }
            if (RemixAPI::ConsumeRenderedFrame()) {
                ++g_presentGuard.rendered;
            } else if (rasterSuppressedThisFrame && g_config.rasterSuppressFailSafe) {
                PresentGuardClear(backbuffer);
            }
            backbuffer->Release();
            PerfLog::Scope perfScope(PerfLog::Phase::WindowTick);
            WindowManager::Tick(RemixAPI::GetInterface());
        }
    }
    tOrig = std::chrono::steady_clock::now();
    HRESULT presentHr;
    {
        const GuestMenus::PresentScope overlays;  // Steam and others draw in there
        presentHr = g_originalPresent(swapChain, syncInterval, flags);
    }

    // [Performance] ReadbackFenceAfterPresent: end this frame's texture-
    // readback event query here, right after Present flushed the context.
    // DXVK's End() on an event query calls FlushImplicit(strong); just after
    // a flush that is a no-op, so the query rides the next frame's first
    // flush instead of forcing a mid-frame one that blocks on CS
    // back-pressure (run8: 19-25 ms tick.resolve stalls).
    if (g_config.readbackFenceAfterPresent && g_remix.ready && g_gameDataReady) {
        ID3D11Device* fenceDevice = nullptr;
        swapChain->GetDevice(__uuidof(ID3D11Device), (void**)&fenceDevice);
        if (fenceDevice) {
            BsExtraction::FlushReadbackFence(fenceDevice);
            fenceDevice->Release();
        }
    }
    return presentHr;
}

bool PresentHook::Install() {
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"FO4RemixDummy";
    RegisterClassExW(&wc);

    HWND dummyHwnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPED,
                                      0, 0, 1, 1, nullptr, nullptr, wc.hInstance, nullptr);
    if (!dummyHwnd) {
        _MESSAGE("FO4RemixPlugin: ERROR - Failed to create dummy window");
        return false;
    }

    DXGI_SWAP_CHAIN_DESC sd = {};
    sd.BufferCount = 1;
    sd.BufferDesc.Width = 1;
    sd.BufferDesc.Height = 1;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = dummyHwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;

    ID3D11Device* dummyDevice = nullptr;
    IDXGISwapChain* dummySwapChain = nullptr;
    ID3D11DeviceContext* dummyContext = nullptr;

    HRESULT hr = D3D11CreateDeviceAndSwapChain(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
        nullptr, 0, D3D11_SDK_VERSION,
        &sd, &dummySwapChain, &dummyDevice, nullptr, &dummyContext);

    if (FAILED(hr)) {
        _MESSAGE("FO4RemixPlugin: ERROR - D3D11CreateDeviceAndSwapChain failed (0x%08X)", hr);
        DestroyWindow(dummyHwnd);
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
        return false;
    }

    void** vtable = *reinterpret_cast<void***>(dummySwapChain);
    void* presentAddr = vtable[8];

    dummyContext->Release();
    dummySwapChain->Release();
    dummyDevice->Release();
    DestroyWindow(dummyHwnd);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);

    // Overlays (Steam, RTSS, Discord, ReShade) may have hooked Present
    // already; the plugin's hook goes in front and calls through.
    if (!HookChain::HookEntry(presentAddr, reinterpret_cast<void*>(&hkPresent),
                              reinterpret_cast<void**>(&g_originalPresent),
                              { "Present", "IDXGISwapChain::Present", "the whole plugin (no frame hook)" })) {
        _MESSAGE("FO4RemixPlugin: ERROR - Present hook failed");
        return false;
    }

    _MESSAGE("FO4RemixPlugin: Present hooked at %p", presentAddr);
    return true;
}

void PresentHook::ResetExtractionState() {
    // Called on the F4SE messaging (game) thread. The UI RT detection state
    // is render-thread-owned; request the reset and let hkPresent perform
    // it (see g_uiResetRequested).
    _MESSAGE("FO4RemixPlugin: Resetting extraction state (save game load)");
    g_uiResetRequested.store(true, std::memory_order_release);
}

void PresentHook::RequestUiRedetectBackbuffer() {
    g_uiResetForBackbuffer.store(true, std::memory_order_relaxed);
    g_uiResetRequested.store(true, std::memory_order_release);
}


// Hooks stay in place: another module may have chained after them
// (docs/hook-compat.md).
void PresentHook::Uninstall() {
    BsExtraction::StopTextureConversionWorkers();
    BsExtraction::StopMeshWorkers();
    AlphaCensus::Shutdown();
    if (RemixAPI::IsNativeD3D11()) {
        WindowManager::Shutdown();
        RemixRenderer::Shutdown();
        RemixAPI::Shutdown();
        g_remix.ready = false;
    }
    if (g_ui.renderTarget) {
        g_ui.renderTarget->Release();
        g_ui.renderTarget = nullptr;
    }
    SetUiRelockHint(nullptr);
    g_overlay.staging.Release();
}
