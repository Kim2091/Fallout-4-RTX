#include "screen_menu_capture.h"

#include "config.h"
#include "draw_capture.h"     // Hooked(): whether draws are seen at all
#include "game_addresses.h"
#include "hook_chain_game.h"
#include "loading_menu_watch.h"
#include "present_hook.h"
#include "raster_suppress.h"  // PluginDrawScope, IsUiRT
#include "window_manager.h"
#include "f4se/PluginAPI.h"   // _MESSAGE

#include <wrl/client.h>

#include <cstdint>

using Microsoft::WRL::ComPtr;

namespace ScreenMenuCapture {
namespace {

// UI screen-space menu pass (GameAddr::UI_ScreenSpaceMenuPass).
// void (UI* self); draws every advanced menu whose vfunc +0x38 accepts pass 2.
using PassFn = void(__fastcall*)(void* ui);
PassFn g_original = nullptr;
bool g_hooked = false;

thread_local bool t_scope = false;       // inside the hooked pass, redirect armed
thread_local bool t_redirected = false;  // a backbuffer bind was redirected in it

struct State {
    // Capture target (render thread only).
    ID3D11Device* device = nullptr;  // identity only
    uint32_t w = 0, h = 0;
    ComPtr<ID3D11Texture2D>        tex;
    ComPtr<ID3D11RenderTargetView> rtv;
    bool targetFailed = false;

    // Per-frame bookkeeping.
    uint64_t frame = 1;
    uint64_t clearedFrame = 0;   // frame the target was last cleared
    uint64_t drawnFrame = 0;     // frame a draw last went into the redirect
    uint64_t layerFrame = 0;     // frame the target was last added as a UI layer
    uint32_t drawsThisFrame = 0;

    // Active substitution: the engine's requested binding, restored on exit.
    bool subActive = false;
    UINT savedNum = 0;
    ComPtr<ID3D11RenderTargetView> saved[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
    ComPtr<ID3D11DepthStencilView> savedDsv;

    // Start/stop lines.
    bool capturing = false;
    uint64_t captureFrames = 0;
    uint32_t transitionLogs = 0;

    // Stats for the periodic log.
    uint32_t passes = 0, redirectedPasses = 0, otherTargetPasses = 0;
    uint32_t substitutions = 0, draws = 0, layers = 0;
};
State g_s;

constexpr uint32_t kMaxTransitionLogs = 100;

bool IsTexture(ID3D11View* view, ID3D11Texture2D* tex) {
    if (!view || !tex) return false;
    ID3D11Resource* res = nullptr;
    view->GetResource(&res);
    const bool same = res && static_cast<void*>(res) == static_cast<void*>(tex);
    if (res) res->Release();
    return same;
}

// Only while the overlay is what the player sees: with the Remix output
// hidden (loading screens, Remix not ready) the backbuffer IS the visible
// frame and the menus must keep drawing into it.
bool PictureHidden() {
    if (!g_config.hudOverlayEnabled || !g_config.overlayMultiLayer) return false;
    return WindowManager::IsOutputVisible();
}

bool Wanted() { return g_config.screenSpaceMenuCapture && PictureHidden(); }

bool EnsureTarget(ID3D11Texture2D* backbuffer) {
    D3D11_TEXTURE2D_DESC bd = {};
    backbuffer->GetDesc(&bd);
    ComPtr<ID3D11Device> dev;
    backbuffer->GetDevice(&dev);
    if (!dev) return false;
    const bool same = g_s.device == dev.Get() && g_s.w == bd.Width && g_s.h == bd.Height;
    if (same && g_s.tex) return true;
    if (same && g_s.targetFailed) return false;
    g_s.tex.Reset();
    g_s.rtv.Reset();
    g_s.device = dev.Get();
    g_s.w = bd.Width;
    g_s.h = bd.Height;
    g_s.targetFailed = true;

    // RGBA8 like every Scaleform target, so the overlay treats it the same
    // way (premultiplied: Scaleform blends onto transparent black).
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = bd.Width;
    td.Height = bd.Height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &g_s.tex)) ||
        FAILED(dev->CreateRenderTargetView(g_s.tex.Get(), nullptr, &g_s.rtv))) {
        _MESSAGE("FO4RemixPlugin: [ScreenMenu] capture target creation failed (%ux%u)",
                 bd.Width, bd.Height);
        g_s.tex.Reset();
        g_s.rtv.Reset();
        return false;
    }
    g_s.targetFailed = false;
    _MESSAGE("FO4RemixPlugin: [ScreenMenu] capture target %ux%u created (backbuffer fmt=%u)",
             bd.Width, bd.Height, (unsigned)bd.Format);
    return true;
}

void ClearIfNewFrame(ID3D11DeviceContext* ctx) {
    if (g_s.clearedFrame == g_s.frame) return;
    g_s.clearedFrame = g_s.frame;
    RasterSuppress::PluginDrawScope pluginDraw;  // not an engine UI clear
    const float zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    ctx->ClearRenderTargetView(g_s.rtv.Get(), zero);
}

void LogStart(ID3D11DeviceContext* ctx) {
    if (g_s.transitionLogs >= kMaxTransitionLogs) return;
    ++g_s.transitionLogs;
    D3D11_VIEWPORT vp = {};
    UINT nvp = 1;
    ctx->RSGetViewports(&nvp, &vp);
    _MESSAGE("FO4RemixPlugin: [ScreenMenu] capture started: %u draw(s) redirected from the "
             "backbuffer to %p (%ux%u), viewport %.0fx%.0f at (%.0f,%.0f); cursorMenu=%d "
             "pipboy=%d console=%d; composited as the top UI layer",
             g_s.drawsThisFrame, (void*)g_s.tex.Get(), g_s.w, g_s.h, nvp ? vp.Width : 0.0f,
             nvp ? vp.Height : 0.0f, nvp ? vp.TopLeftX : 0.0f, nvp ? vp.TopLeftY : 0.0f,
             LoadingMenuWatch::CursorOpen() ? 1 : 0, LoadingMenuWatch::PipboyOpen() ? 1 : 0,
             LoadingMenuWatch::ConsoleOpen() ? 1 : 0);
    if (g_s.transitionLogs == kMaxTransitionLogs) {
        _MESSAGE("FO4RemixPlugin: [ScreenMenu] start/stop lines capped; the periodic line "
                 "keeps counting");
    }
}

// Puts the engine's binding back and, when something was drawn, adds the capture target to the frame's UI layers.
void Leave(ID3D11DeviceContext* ctx, bool pass) {
    t_scope = false;
    const bool redirected = t_redirected;
    t_redirected = false;
    if (g_s.subActive) {
        // Put the binding the engine believes is current back in place
        // (through the hook, so UI and suppression tracking see it).
        ID3D11RenderTargetView* views[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
        for (UINT i = 0; i < g_s.savedNum; ++i) views[i] = g_s.saved[i].Get();
        ctx->OMSetRenderTargets(g_s.savedNum, views, g_s.savedDsv.Get());
        g_s.subActive = false;
        for (auto& v : g_s.saved) v.Reset();
        g_s.savedDsv.Reset();
    }
    if (!redirected) return;
    if (pass) ++g_s.redirectedPasses;
    // Without the draw hooks no draw is seen: a redirected pass then counts
    // as drawn.
    if (!DrawCapture::Hooked()) g_s.drawnFrame = g_s.frame;
    if (g_s.drawnFrame != g_s.frame) return;
    PresentHook::AddCapturedUiLayer(g_s.tex.Get(), /*onTop=*/true);
    if (g_s.layerFrame != g_s.frame) {
        g_s.layerFrame = g_s.frame;
        ++g_s.layers;
        if (!g_s.capturing) {
            g_s.capturing = true;
            g_s.captureFrames = 0;
            LogStart(ctx);
        }
    }
}

void __fastcall hkScreenSpaceMenuPass(void* ui) {
    if (!Wanted()) {
        g_original(ui);
        return;
    }
    ID3D11Texture2D* bb = PresentHook::CurrentBackbuffer();
    // The main menu draws its UI straight into the backbuffer, which is then
    // the UI render target the overlay already captures.
    if (!bb || RasterSuppress::IsUiRT(bb) || !EnsureTarget(bb)) {
        g_original(ui);
        return;
    }
    ComPtr<ID3D11Device> dev;
    bb->GetDevice(&dev);
    ComPtr<ID3D11DeviceContext> ctx;
    if (dev) dev->GetImmediateContext(&ctx);
    if (!ctx) {
        g_original(ui);
        return;
    }
    ++g_s.passes;

    ID3D11RenderTargetView* cur[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* curDsv = nullptr;
    ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, cur, &curDsv);
    UINT n = 0;
    for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
        if (cur[i]) n = i + 1;
    }
    const bool slot0Backbuffer = IsTexture(cur[0], bb);
    // Another target in slot 0: the menus draw where they always do.
    if (cur[0] && !slot0Backbuffer) {
        for (auto* v : cur) if (v) v->Release();
        if (curDsv) curDsv->Release();
        ++g_s.otherTargetPasses;
        g_original(ui);
        return;
    }

    t_scope = true;
    t_redirected = false;
    g_s.subActive = false;
    // The engine's target manager binds only on change: with the backbuffer
    // already bound, rebind it through the hook so it gets substituted.
    if (slot0Backbuffer) ctx->OMSetRenderTargets(n, cur, curDsv);
    for (auto* v : cur) if (v) v->Release();
    if (curDsv) curDsv->Release();

    g_original(ui);
    Leave(ctx.Get(), /*pass=*/true);
}

}  // namespace

void Install() {
    static bool s_done = false;
    if (s_done) return;
    s_done = true;
    if (!GameAddr::Addr(GameAddr::UI_ScreenSpaceMenuPass)) {
        _MESSAGE("FO4RemixPlugin: [ScreenMenu] SKIP: the UI screen-space menu pass (RVA 0x%08X) "
                 "failed the address check; screen-space menu capture off",
                 (unsigned)GameAddr::Rva(GameAddr::UI_ScreenSpaceMenuPass));
        return;
    }
    void* original = nullptr;
    if (!HookChain::HookEntry(GameAddr::UI_ScreenSpaceMenuPass,
                              reinterpret_cast<void*>(&hkScreenSpaceMenuPass), &original,
                              { "ScreenMenu", "UI_ScreenSpaceMenuPass",
                                "[Overlay] ScreenSpaceMenuCapture (mouse cursor)" })) {
        _MESSAGE("FO4RemixPlugin: [ScreenMenu] hook FAILED (RVA 0x%08X)",
                 (unsigned)GameAddr::Rva(GameAddr::UI_ScreenSpaceMenuPass));
        return;
    }
    g_original = reinterpret_cast<PassFn>(original);
    g_hooked = true;
    _MESSAGE("FO4RemixPlugin: [ScreenMenu] hooked the UI screen-space menu pass (RVA 0x%08X); "
             "ScreenSpaceMenuCapture=%d",
             (unsigned)GameAddr::Rva(GameAddr::UI_ScreenSpaceMenuPass),
             g_config.screenSpaceMenuCapture ? 1 : 0);
}

bool ScopeActive() { return t_scope; }

bool RedirectActive() { return t_redirected; }

bool WantedForGuests() { return PictureHidden(); }

bool OnFinishedPicture(ID3D11DeviceContext* ctx) {
    ID3D11Texture2D* const bb = PresentHook::CurrentBackbuffer();
    if (!bb || RasterSuppress::IsUiRT(bb)) return false;
    ComPtr<ID3D11RenderTargetView> view;
    ctx->OMGetRenderTargets(1, &view, nullptr);
    return IsTexture(view.Get(), bb);
}

bool BeginGuest(ID3D11DeviceContext* ctx) {
    ID3D11Texture2D* const bb = PresentHook::CurrentBackbuffer();
    if (t_scope || !bb || !EnsureTarget(bb)) return false;
    ID3D11RenderTargetView* cur[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* curDsv = nullptr;
    ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, cur, &curDsv);
    UINT n = 0;
    for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
        if (cur[i]) n = i + 1;
    }
    t_scope = true;
    t_redirected = false;
    g_s.subActive = false;
    ctx->OMSetRenderTargets(n, cur, curDsv);  // through the hook, which puts the capture target in
    for (auto* v : cur) if (v) v->Release();
    if (curDsv) curDsv->Release();
    if (!t_redirected) t_scope = false;
    return t_redirected;
}

void EndGuest(ID3D11DeviceContext* ctx) { Leave(ctx, /*pass=*/false); }

ID3D11RenderTargetView* const* Substitute(ID3D11DeviceContext* ctx, UINT numViews,
                                          ID3D11RenderTargetView* const* rtvs,
                                          ID3D11DepthStencilView* dsv,
                                          ID3D11Texture2D* backbuffer,
                                          ID3D11RenderTargetView** scratch) {
    if (!t_scope || !rtvs || numViews == 0 || numViews > D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT ||
        !backbuffer || !g_s.rtv) {
        g_s.subActive = false;
        return rtvs;
    }
    bool found = false;
    for (UINT i = 0; i < numViews; ++i) {
        if (IsTexture(rtvs[i], backbuffer)) {
            scratch[i] = g_s.rtv.Get();
            found = true;
        } else {
            scratch[i] = rtvs[i];
        }
    }
    if (!found) {
        g_s.subActive = false;
        return rtvs;
    }
    g_s.subActive = true;
    g_s.savedNum = numViews;
    for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
        g_s.saved[i] = i < numViews ? rtvs[i] : nullptr;
    }
    g_s.savedDsv = dsv;
    t_redirected = true;
    ++g_s.substitutions;
    ClearIfNewFrame(ctx);
    return scratch;
}

void NoteDraw() {
    if (!t_redirected) return;
    g_s.drawnFrame = g_s.frame;
    ++g_s.drawsThisFrame;
    ++g_s.draws;
}

void OnPresent() {
    if (!g_hooked && !g_s.tex) return;
    const bool layerThisFrame = g_s.layerFrame == g_s.frame;
    if (layerThisFrame) {
        ++g_s.captureFrames;
    } else if (g_s.capturing) {
        g_s.capturing = false;
        if (g_s.transitionLogs < kMaxTransitionLogs) {
            ++g_s.transitionLogs;
            _MESSAGE("FO4RemixPlugin: [ScreenMenu] capture stopped after %llu frame(s); "
                     "cursorMenu=%d pipboy=%d console=%d",
                     (unsigned long long)g_s.captureFrames,
                     LoadingMenuWatch::CursorOpen() ? 1 : 0,
                     LoadingMenuWatch::PipboyOpen() ? 1 : 0,
                     LoadingMenuWatch::ConsoleOpen() ? 1 : 0);
        }
    }
    g_s.drawsThisFrame = 0;
    ++g_s.frame;
    if ((g_s.frame % 600) != 0 || g_s.passes == 0) return;
    _MESSAGE("FO4RemixPlugin: [ScreenMenu] last 600 frames: %u pass(es) redirected of %u "
             "checked (%u left alone: another target in slot 0), %u bind(s) redirected, "
             "%u draw(s), %u frame(s) composited",
             g_s.redirectedPasses, g_s.passes, g_s.otherTargetPasses, g_s.substitutions,
             g_s.draws, g_s.layers);
    g_s.passes = g_s.redirectedPasses = g_s.otherTargetPasses = 0;
    g_s.substitutions = g_s.draws = g_s.layers = 0;
}

}  // namespace ScreenMenuCapture
