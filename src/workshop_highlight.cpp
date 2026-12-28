#include "workshop_highlight.h"

#include "config.h"
#include "game_addresses.h"
#include "interface3d_capture.h"
#include "layout/render_target_manager.h"
#include "loading_menu_watch.h"
#include "present_hook.h"
#include "raster_suppress.h"  // PluginDrawScope
#include "window_manager.h"
#include "f4se/PluginAPI.h"   // _MESSAGE

#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <cstdint>

using Microsoft::WRL::ComPtr;

namespace WorkshopHighlight {
namespace {

constexpr int kMaskTargetId = 0x0F;
// Frames the feature stays on after the WorkshopMenu closes: the game may draw
// the helper for a few more.
constexpr uint32_t kLingerFrames = 30;
// Frames in a row with the helper drawn and no highlight pass before giving up.
constexpr uint32_t kMaxMisses = 30;

// The pass works in linear light (its colour is set as sRGB ^ 2.2); the overlay
// takes display values, premultiplied. Coverage from colour, as for the other
// captured passes (interface3d_capture.cpp).
constexpr char kShaderSrc[] = R"HLSL(
Texture2D<float4> gSrc : register(t0);
float4 VSMain(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}
float4 PSMain(float4 pos : SV_Position) : SV_Target {
    float3 c = pow(saturate(gSrc.Load(int3(pos.xy, 0)).rgb), 1.0 / 2.2);
    return float4(c, max(c.r, max(c.g, c.b)));
}
)HLSL";

using PFN_D3DCompile = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*,
                                        ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT,
                                        ID3DBlob**, ID3DBlob**);

struct State {
    // Gate, set at Present for the next frame.
    bool     active = false;
    bool     menuOpen = false;
    uint32_t linger = 0;
    bool     gaveUp = false;       // until the WorkshopMenu opens again
    uint32_t misses = 0;
    ID3D11Texture2D* mask = nullptr;  // identity only, re-read every frame

    // This frame.
    bool maskBound = false;
    bool maskDrawn = false;
    bool captured = false;

    // Resources, created at the first highlight.
    ID3D11Device* device = nullptr;  // identity only
    bool     failed = false;         // creation failed: off for the session
    uint32_t w = 0, h = 0;
    ComPtr<ID3D11ShaderResourceView> blackSrv;
    ComPtr<ID3D11BlendState>         opaque;
    ComPtr<ID3D11VertexShader>       vs;
    ComPtr<ID3D11PixelShader>        ps;
    ComPtr<ID3DDeviceContextState>   ctxState;
    ComPtr<ID3D11RenderTargetView>   rawRtv;   // what the game's pass draws
    ComPtr<ID3D11ShaderResourceView> rawSrv;
    ComPtr<ID3D11Texture2D>          outTex;   // the UI layer
    ComPtr<ID3D11RenderTargetView>   outRtv;
};
State g_s;

ID3D11Texture2D* ReadMaskTarget() {
    const uintptr_t owner = GameAddr::Addr(GameAddr::RenderTargetSlotOwner);
    const uintptr_t mgr   = GameAddr::Addr(GameAddr::RenderTargetManager);
    if (!owner || !mgr) return nullptr;
    const uintptr_t slotTable = owner + Layout::RenderTargetManager::SlotTable();
    __try {
        const uint32_t slot = *reinterpret_cast<const uint32_t*>(slotTable + (uintptr_t)kMaskTargetId * 4);
        if (slot >= 0x100) return nullptr;
        return *reinterpret_cast<ID3D11Texture2D* const*>(
            mgr + Layout::RenderTargetManager::kTextureBase +
            (uintptr_t)slot * Layout::RenderTargetManager::kTargetStride);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

bool IsTexture(ID3D11View* view, ID3D11Texture2D* tex) {
    if (!view || !tex) return false;
    ComPtr<ID3D11Resource> res;
    view->GetResource(&res);
    return static_cast<void*>(res.Get()) == static_cast<void*>(tex);
}

bool CreatePipeline(ID3D11Device* dev) {
    HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll");
    auto compile = dc ? reinterpret_cast<PFN_D3DCompile>(GetProcAddress(dc, "D3DCompile")) : nullptr;
    if (!compile) return false;
    ComPtr<ID3DBlob> vsb, psb, err;
    if (FAILED(compile(kShaderSrc, sizeof(kShaderSrc) - 1, "fo4remix_workshop_highlight", nullptr, nullptr,
                       "VSMain", "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vsb, &err)) ||
        FAILED(compile(kShaderSrc, sizeof(kShaderSrc) - 1, "fo4remix_workshop_highlight", nullptr, nullptr,
                       "PSMain", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &psb, &err))) {
        return false;
    }
    D3D11_TEXTURE2D_DESC bt = {};
    bt.Width = bt.Height = 1;
    bt.MipLevels = bt.ArraySize = 1;
    bt.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    bt.SampleDesc.Count = 1;
    bt.Usage = D3D11_USAGE_IMMUTABLE;
    bt.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    const uint32_t zero = 0;
    D3D11_SUBRESOURCE_DATA init = { &zero, sizeof(zero), 0 };
    ComPtr<ID3D11Texture2D> black;
    D3D11_BLEND_DESC bd = {};
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    ComPtr<ID3D11Device1> dev1;
    const D3D_FEATURE_LEVEL fl = dev->GetFeatureLevel();
    D3D_FEATURE_LEVEL chosen = fl;
    return SUCCEEDED(dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &g_s.vs)) &&
           SUCCEEDED(dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &g_s.ps)) &&
           SUCCEEDED(dev->CreateTexture2D(&bt, &init, &black)) &&
           SUCCEEDED(dev->CreateShaderResourceView(black.Get(), nullptr, &g_s.blackSrv)) &&
           SUCCEEDED(dev->CreateBlendState(&bd, &g_s.opaque)) &&
           SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&dev1))) &&
           SUCCEEDED(dev1->CreateDeviceContextState(0, &fl, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device),
                                                    &chosen, &g_s.ctxState));
}

bool CreateTargets(ID3D11Device* dev, uint32_t w, uint32_t h) {
    g_s.rawRtv.Reset(); g_s.rawSrv.Reset(); g_s.outTex.Reset(); g_s.outRtv.Reset();
    g_s.w = g_s.h = 0;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = w;
    td.Height = h;
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R11G11B10_FLOAT;  // linear light
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> raw;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &raw)) ||
        FAILED(dev->CreateRenderTargetView(raw.Get(), nullptr, &g_s.rawRtv)) ||
        FAILED(dev->CreateShaderResourceView(raw.Get(), nullptr, &g_s.rawSrv))) {
        return false;
    }
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;  // what the overlay takes
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &g_s.outTex)) ||
        FAILED(dev->CreateRenderTargetView(g_s.outTex.Get(), nullptr, &g_s.outRtv))) {
        return false;
    }
    g_s.w = w;
    g_s.h = h;
    return true;
}

bool EnsureResources(ID3D11DeviceContext* ctx, uint32_t w, uint32_t h) {
    if (g_s.failed) return false;
    ComPtr<ID3D11Device> dev;
    ctx->GetDevice(&dev);
    if (!dev) return false;
    bool ok = true;
    if (g_s.device != dev.Get()) {
        g_s.device = dev.Get();
        g_s.blackSrv.Reset(); g_s.opaque.Reset(); g_s.vs.Reset(); g_s.ps.Reset(); g_s.ctxState.Reset();
        g_s.w = g_s.h = 0;
        ok = CreatePipeline(dev.Get());
    }
    if (ok && (g_s.w != w || g_s.h != h)) ok = CreateTargets(dev.Get(), w, h);
    if (!ok) {
        g_s.failed = true;
        _MESSAGE("FO4RemixPlugin: [WorkshopHighlight] shaders or targets (%ux%u) could not be created: off", w, h);
    }
    return ok;
}

// Linear highlight -> display-referred premultiplied layer.
bool Convert(ID3D11DeviceContext* ctx) {
    ComPtr<ID3D11DeviceContext1> ctx1;
    if (FAILED(ctx->QueryInterface(IID_PPV_ARGS(&ctx1)))) return false;
    ComPtr<ID3DDeviceContextState> prev;
    ctx1->SwapDeviceContextState(g_s.ctxState.Get(), &prev);
    ctx1->ClearState();
    ID3D11RenderTargetView* rtv = g_s.outRtv.Get();
    ctx1->OMSetRenderTargets(1, &rtv, nullptr);
    const D3D11_VIEWPORT vp = { 0.0f, 0.0f, (float)g_s.w, (float)g_s.h, 0.0f, 1.0f };
    ctx1->RSSetViewports(1, &vp);
    ctx1->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx1->VSSetShader(g_s.vs.Get(), nullptr, 0);
    ctx1->PSSetShader(g_s.ps.Get(), nullptr, 0);
    ID3D11ShaderResourceView* srv = g_s.rawSrv.Get();
    ctx1->PSSetShaderResources(0, 1, &srv);
    ctx1->Draw(3, 0);
    ctx1->ClearState();
    ctx1->SwapDeviceContextState(prev.Get(), nullptr);
    return true;
}

}  // namespace

void OnPresent() {
    State& s = g_s;
    // The frame that just ended.
    if (s.active && s.maskDrawn) {
        if (s.captured) {
            s.misses = 0;
        } else if (++s.misses >= kMaxMisses) {
            s.gaveUp = true;
            _MESSAGE("FO4RemixPlugin: [WorkshopHighlight] the game's highlight pass was not found in %u frames: off "
                     "until the workshop is opened again", s.misses);
        }
    }
    s.maskDrawn = s.captured = false;

    const bool open = LoadingMenuWatch::IsMenuOpen("WorkshopMenu");
    if (open && !s.menuOpen) {
        s.gaveUp = false;
        s.misses = 0;
    }
    s.menuOpen = open;
    if (open) s.linger = kLingerFrames;
    else if (s.linger > 0) --s.linger;

    s.active = s.linger > 0 && !s.gaveUp && !s.failed && g_config.workshopHighlight &&
               g_config.hudOverlayEnabled && g_config.overlayMultiLayer && WindowManager::IsOutputVisible();
    s.mask = s.active ? ReadMaskTarget() : nullptr;
    if (!s.mask) s.active = s.maskBound = false;
}

bool IsMask(ID3D11Texture2D* tex) { return g_s.active && tex == g_s.mask; }

void NotifyRenderTargets(UINT numViews, ID3D11RenderTargetView* const* rtvs) {
    if (!g_s.active) return;
    g_s.maskBound = rtvs && numViews > 0 && IsTexture(rtvs[0], g_s.mask);
    if (g_s.maskBound) g_s.maskDrawn = true;
}

bool MaskBound() { return g_s.maskBound; }

void OnDraw(ID3D11DeviceContext* ctx, bool indexed, UINT count, UINT start, INT baseVertex) {
    State& s = g_s;
    if (!s.active || !s.maskDrawn || s.maskBound || s.captured) return;
    if (RasterSuppress::InPluginDraw() || Interface3DCapture::RedirectActive()) return;
    if (ctx->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) return;

    // ISVatsTarget: texture 0 = the picture so far, texture 1 = the helper.
    ComPtr<ID3D11ShaderResourceView> picture, helper;
    ctx->PSGetShaderResources(1, 1, &helper);
    if (!IsTexture(helper.Get(), s.mask)) return;
    ctx->PSGetShaderResources(0, 1, &picture);
    if (!picture || IsTexture(picture.Get(), s.mask)) return;

    // Its output covers the window like the helper does.
    ID3D11RenderTargetView* views[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ComPtr<ID3D11DepthStencilView> dsv;
    ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, views, &dsv);
    UINT numViews = 0;
    for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) if (views[i]) numViews = i + 1;
    D3D11_TEXTURE2D_DESC md = {}, od = {};
    s.mask->GetDesc(&md);
    if (views[0]) {
        ComPtr<ID3D11Resource> res;
        ComPtr<ID3D11Texture2D> tex;
        views[0]->GetResource(&res);
        if (res && SUCCEEDED(res.As(&tex))) tex->GetDesc(&od);
    }
    if (md.Width == od.Width && md.Height == od.Height && EnsureResources(ctx, md.Width, md.Height)) {
        RasterSuppress::PluginDrawScope pluginDraw;
        ComPtr<ID3D11BlendState> blend;
        float factor[4] = {};
        UINT sampleMask = 0;
        ctx->OMGetBlendState(&blend, factor, &sampleMask);
        ID3D11RenderTargetView* raw = s.rawRtv.Get();
        ID3D11ShaderResourceView* black = s.blackSrv.Get();
        const float zero[4] = {};
        ctx->ClearRenderTargetView(raw, zero);
        ctx->OMSetRenderTargets(1, &raw, nullptr);
        ctx->OMSetBlendState(s.opaque.Get(), nullptr, 0xFFFFFFFFu);
        ctx->PSSetShaderResources(0, 1, &black);
        if (indexed) ctx->DrawIndexed(count, start, baseVertex);
        else ctx->Draw(count, start);
        // The game's state back.
        ID3D11ShaderResourceView* pic = picture.Get();
        ctx->OMSetRenderTargets(numViews, views, dsv.Get());
        ctx->OMSetBlendState(blend.Get(), factor, sampleMask);
        ctx->PSSetShaderResources(0, 1, &pic);
        s.captured = Convert(ctx);
    }
    for (auto* v : views) if (v) v->Release();
    if (!s.captured) return;
    PresentHook::AddCapturedUiLayer(s.outTex.Get());
    static bool s_logged = false;
    if (!s_logged) {
        s_logged = true;
        _MESSAGE("FO4RemixPlugin: [WorkshopHighlight] first highlight: helper target %p, the game's pass drawn into "
                 "UI layer %p (%ux%u)", (void*)s.mask, (void*)s.outTex.Get(), s.w, s.h);
    }
}

}  // namespace WorkshopHighlight
