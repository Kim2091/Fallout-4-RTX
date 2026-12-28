#include "pipboy_screen_feed.h"

#include "bs_extraction.h"    // ExtractedTexture
#include "config.h"
#include "raster_suppress.h"  // PluginDrawScope
#include "remix_api.h"
#include "remix_renderer.h"
#include "semantic_capture.h"
#include "f4se/PluginAPI.h"   // _MESSAGE

#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>

using Microsoft::WRL::ComPtr;

namespace PipboyScreenFeed {
namespace {

// Hash of the screen texture the Screen:0 material names.
constexpr uint64_t kFeedHash = 0xF0F0B0B0500EEDull;
// sourceIdentity of the published texture. The handle keeps it, so a submit
// of the published texture never re-points the handle at an older frame.
constexpr uint64_t kFeedIdentity = 0x50B0F0EDull;
// Ring textures. The texture written this frame is never the one the hash
// names, and the one before it has had a frame to leave the GPU queue.
constexpr int kRingSize = 3;
constexpr uint64_t kStatsPeriodPresents = 600;

// Premultiplied Scaleform pixels over opaque black are the premultiplied
// RGB; the tint is the screen color the engine applies when it paints the
// layer onto the mesh.
constexpr char kShaderSrc[] = R"HLSL(
Texture2D<float4> gSrc : register(t0);
cbuffer Tint : register(b0) { float4 gTint; };
float4 VSMain(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}
float4 PSMain(float4 pos : SV_Position) : SV_Target {
    return float4(gSrc.Load(int3(pos.xy, 0)).rgb * gTint.rgb, 1.0);
}
)HLSL";

using PFN_D3DCompile = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*,
                                        ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT,
                                        ID3DBlob**, ID3DBlob**);

struct State {
    // Pipeline (render thread only).
    bool pipeTried = false, pipeOk = false;
    ComPtr<ID3D11VertexShader>     vs;
    ComPtr<ID3D11PixelShader>      ps;
    ComPtr<ID3D11Buffer>           cb;
    ComPtr<ID3DDeviceContextState> ctxState;
    float cbTint[3] = { -1.0f, -1.0f, -1.0f };

    // Targets for one source size.
    ID3D11Device* device = nullptr;  // identity only
    uint32_t w = 0, h = 0;
    ComPtr<ID3D11Texture2D>          srcCopy;  // the layer, sampled by the pass
    ComPtr<ID3D11ShaderResourceView> srcSrv;
    ComPtr<ID3D11Texture2D>          outTex;   // pass output
    ComPtr<ID3D11RenderTargetView>   outRtv;
    ComPtr<ID3D11Texture2D>          ring[kRingSize];   // shader-only DEFAULT
    std::shared_ptr<void>            tokens[kRingSize]; // prepared once each
    int next = 0;
    bool targetsFailed = false;

    // The published screen texture (holds a token of the current ring).
    std::shared_ptr<const ExtractedTexture> published;

    // Set when the runtime refuses a replace: the feed is off for the session.
    bool refused = false;
    bool loggedFirstReplace = false;
    DXGI_FORMAT loggedBadFormat = DXGI_FORMAT_UNKNOWN;

    // Counters since the last stats line.
    uint64_t presents = 0, passes = 0, replaced = 0, noHandle = 0;
};
State g_s;

bool IsRgba8(DXGI_FORMAT f) {
    return f == DXGI_FORMAT_R8G8B8A8_TYPELESS || f == DXGI_FORMAT_R8G8B8A8_UNORM ||
           f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
}

bool EnsurePipeline(ID3D11Device* device) {
    if (g_s.pipeTried) return g_s.pipeOk;
    g_s.pipeTried = true;
    HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll");
    auto compile = dc ? reinterpret_cast<PFN_D3DCompile>(GetProcAddress(dc, "D3DCompile")) : nullptr;
    if (!compile) {
        _MESSAGE("FO4RemixPlugin: [PipFeed] D3DCompile unavailable -- wrist screen feed off");
        return false;
    }
    ComPtr<ID3DBlob> vsb, psb, err;
    if (FAILED(compile(kShaderSrc, sizeof(kShaderSrc) - 1, "fo4remix_pipboy_feed", nullptr, nullptr,
                       "VSMain", "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vsb, &err)) ||
        FAILED(compile(kShaderSrc, sizeof(kShaderSrc) - 1, "fo4remix_pipboy_feed", nullptr, nullptr,
                       "PSMain", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &psb, &err))) {
        _MESSAGE("FO4RemixPlugin: [PipFeed] shader compile failed: %s -- wrist screen feed off",
                 err ? (const char*)err->GetBufferPointer() : "?");
        return false;
    }
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = 16;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (FAILED(device->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &g_s.vs)) ||
        FAILED(device->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &g_s.ps)) ||
        FAILED(device->CreateBuffer(&bd, nullptr, &g_s.cb))) {
        _MESSAGE("FO4RemixPlugin: [PipFeed] shader creation failed -- wrist screen feed off");
        return false;
    }
    // Private context state: the pass swaps it in and the engine's bindings
    // come back untouched.
    ComPtr<ID3D11Device1> dev1;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dev1)))) {
        _MESSAGE("FO4RemixPlugin: [PipFeed] no ID3D11Device1 -- wrist screen feed off");
        return false;
    }
    const D3D_FEATURE_LEVEL fl = device->GetFeatureLevel();
    D3D_FEATURE_LEVEL chosen = fl;
    if (FAILED(dev1->CreateDeviceContextState(0, &fl, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device),
                                              &chosen, &g_s.ctxState))) {
        _MESSAGE("FO4RemixPlugin: [PipFeed] CreateDeviceContextState failed -- wrist screen feed off");
        return false;
    }
    g_s.pipeOk = true;
    return true;
}

void ReleaseTargets() {
    g_s.srcCopy.Reset(); g_s.srcSrv.Reset();
    g_s.outTex.Reset(); g_s.outRtv.Reset();
    for (int i = 0; i < kRingSize; ++i) {
        g_s.ring[i].Reset();
        g_s.tokens[i].reset();
    }
    g_s.published.reset();
    g_s.next = 0;
}

bool EnsureTargets(ID3D11Device* device, uint32_t w, uint32_t h) {
    if (g_s.device == device && g_s.w == w && g_s.h == h) {
        return !g_s.targetsFailed;
    }
    ReleaseTargets();
    g_s.device = device;
    g_s.w = w;
    g_s.h = h;
    g_s.targetsFailed = true;

    D3D11_TEXTURE2D_DESC td = {};
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    bool ok = SUCCEEDED(device->CreateTexture2D(&td, nullptr, &g_s.srcCopy)) &&
              SUCCEEDED(device->CreateShaderResourceView(g_s.srcCopy.Get(), nullptr, &g_s.srcSrv));
    // Prepare accepts only shader-only images, so the pass renders into its
    // own target and the result is copied into the ring.
    for (int i = 0; ok && i < kRingSize; ++i) {
        ok = SUCCEEDED(device->CreateTexture2D(&td, nullptr, &g_s.ring[i]));
        if (ok) {
            g_s.tokens[i] = RemixAPI::PrepareD3D11Texture(g_s.ring[i].Get(), td.Format, 0);
            ok = g_s.tokens[i] != nullptr;
        }
    }
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ok = ok && SUCCEEDED(device->CreateTexture2D(&td, nullptr, &g_s.outTex)) &&
         SUCCEEDED(device->CreateRenderTargetView(g_s.outTex.Get(), nullptr, &g_s.outRtv));
    if (!ok) {
        _MESSAGE("FO4RemixPlugin: [PipFeed] feed textures %ux%u could not be created or prepared "
                 "-- wrist screen keeps its own texture", w, h);
        ReleaseTargets();
        return false;
    }
    g_s.targetsFailed = false;
    _MESSAGE("FO4RemixPlugin: [PipFeed] GPU feed ready: %ux%u, ring of %d, texture hash=0x%llX "
             "(re-pointed in place every frame)", w, h, kRingSize, (unsigned long long)kFeedHash);
    return true;
}

// source -> srcCopy -> tinted pass -> outTex -> ring[slot].
bool RunPass(ID3D11DeviceContext* ctx, ID3D11Texture2D* source, int slot) {
    ComPtr<ID3D11DeviceContext1> ctx1;
    if (FAILED(ctx->QueryInterface(IID_PPV_ARGS(&ctx1)))) return false;
    RasterSuppress::PluginDrawScope pluginDraw;
    ctx->CopyResource(g_s.srcCopy.Get(), source);

    const float tint[3] = { g_config.pipboyScreenTintR, g_config.pipboyScreenTintG,
                            g_config.pipboyScreenTintB };
    if (tint[0] != g_s.cbTint[0] || tint[1] != g_s.cbTint[1] || tint[2] != g_s.cbTint[2]) {
        const float cb[4] = { tint[0], tint[1], tint[2], 1.0f };
        ctx->UpdateSubresource(g_s.cb.Get(), 0, nullptr, cb, 0, 0);
        g_s.cbTint[0] = tint[0];
        g_s.cbTint[1] = tint[1];
        g_s.cbTint[2] = tint[2];
    }

    ComPtr<ID3DDeviceContextState> prev;
    ctx1->SwapDeviceContextState(g_s.ctxState.Get(), &prev);
    ctx1->ClearState();
    ID3D11RenderTargetView* rtv = g_s.outRtv.Get();
    ctx1->OMSetRenderTargets(1, &rtv, nullptr);
    D3D11_VIEWPORT vp = { 0.0f, 0.0f, (float)g_s.w, (float)g_s.h, 0.0f, 1.0f };
    ctx1->RSSetViewports(1, &vp);
    ctx1->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx1->VSSetShader(g_s.vs.Get(), nullptr, 0);
    ctx1->PSSetShader(g_s.ps.Get(), nullptr, 0);
    ID3D11Buffer* cb = g_s.cb.Get();
    ctx1->PSSetConstantBuffers(0, 1, &cb);
    ID3D11ShaderResourceView* srv = g_s.srcSrv.Get();
    ctx1->PSSetShaderResources(0, 1, &srv);
    ctx1->Draw(3, 0);
    ID3D11ShaderResourceView* nullSrv = nullptr;
    ctx1->PSSetShaderResources(0, 1, &nullSrv);
    ID3D11RenderTargetView* nullRtv = nullptr;
    ctx1->OMSetRenderTargets(1, &nullRtv, nullptr);
    ctx1->SwapDeviceContextState(prev.Get(), nullptr);

    ctx->CopyResource(g_s.ring[slot].Get(), g_s.outTex.Get());
    return true;
}

void Publish(int slot) {
    auto tex = std::make_shared<ExtractedTexture>();
    tex->hash = kFeedHash;
    tex->gpuTexture = g_s.tokens[slot];
    tex->importEncoding = 0;
    tex->sourceIdentity = kFeedIdentity;
    tex->width = g_s.w;
    tex->height = g_s.h;
    tex->dxgiFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    tex->mipLevels = 1;
    g_s.published = tex;
    SemanticCapture::SetPipboyScreenFeedTexture(std::move(tex));
}

}  // namespace

bool Available() {
    return RemixAPI::IsNativeD3D11() && RemixAPI::SupportsD3D11TextureReplace() &&
           !g_s.refused && !(g_s.pipeTried && !g_s.pipeOk);
}

bool Update(ID3D11Device* device, ID3D11DeviceContext* ctx, ID3D11Texture2D* source) {
    if (!device || !ctx || !source || !Available() || !EnsurePipeline(device)) return false;
    D3D11_TEXTURE2D_DESC sd = {};
    source->GetDesc(&sd);
    if (!IsRgba8(sd.Format) || sd.SampleDesc.Count != 1 || sd.ArraySize != 1 || sd.MipLevels != 1) {
        if (g_s.loggedBadFormat != sd.Format) {
            g_s.loggedBadFormat = sd.Format;
            _MESSAGE("FO4RemixPlugin: [PipFeed] Pip-Boy layer %ux%u fmt=%u samples=%u mips=%u is not "
                     "a single-sample RGBA8 target -- not fed", sd.Width, sd.Height,
                     (unsigned)sd.Format, sd.SampleDesc.Count, sd.MipLevels);
        }
        return false;
    }
    if (!EnsureTargets(device, sd.Width, sd.Height)) return false;

    const int slot = g_s.next;
    if (!RunPass(ctx, source, slot)) return false;
    g_s.next = (slot + 1) % kRingSize;
    ++g_s.passes;

    // First frame, a rebuilt ring, or a load cleared the published texture.
    if (!g_s.published || SemanticCapture::GetPipboyScreenFeedTexture() != g_s.published) {
        Publish(slot);
    }

    switch (RemixRenderer::ReplaceLiveTexture(kFeedHash, g_s.tokens[slot].get(), 0)) {
    case RemixRenderer::LiveReplaceResult::kReplaced:
        ++g_s.replaced;
        if (!g_s.loggedFirstReplace) {
            g_s.loggedFirstReplace = true;
            _MESSAGE("FO4RemixPlugin: [PipFeed] wrist screen texture re-pointed in place "
                     "(first update; slot %d)", slot);
        }
        break;
    case RemixRenderer::LiveReplaceResult::kNoHandle:
        // The material has not imported the texture yet, or released it.
        ++g_s.noHandle;
        break;
    case RemixRenderer::LiveReplaceResult::kRefused:
        g_s.refused = true;
        _MESSAGE("FO4RemixPlugin: [PipFeed] runtime refused remixapi_ReplaceD3D11TextureEx "
                 "(rtx.hostImport.enableInPlaceTextureReplace off?) -- wrist screen feed off "
                 "for this session; the Pip-Boy shows as a panel");
        return false;
    }
    return true;
}

void OnPresent() {
    if (g_s.passes == 0 && g_s.presents == 0) return;
    if (++g_s.presents < kStatsPeriodPresents) return;
    if (g_s.passes > 0) {
        _MESSAGE("FO4RemixPlugin: [PipFeed] %llu updates in %llu presents: %llu re-pointed in place, "
                 "%llu before the material took the texture",
                 (unsigned long long)g_s.passes, (unsigned long long)g_s.presents,
                 (unsigned long long)g_s.replaced, (unsigned long long)g_s.noHandle);
    }
    g_s.presents = g_s.passes = g_s.replaced = g_s.noHandle = 0;
}

void PushGlowExposureOncePerFrame() {
    // 0 = nothing sent yet, 1 = sent off, 2 = sent on.
    static int s_sentState = 0;
    static float s_sentReference = -1.0f;
    const bool on = g_config.viewModelGlowFollowsExposure;
    if (!on) {
        if (s_sentState == 2) {
            RemixRenderer::QueueConfigVariable("rtx.hostCalibration.exposureRelativeViewModelEmissive", "False");
            s_sentState = 1;
            _MESSAGE("FO4RemixPlugin: [PipFeed] view model glow follows the exposure: off");
        }
        return;
    }
    const float reference = g_config.viewModelGlowReferenceExposure;
    if (s_sentState != 2) {
        RemixRenderer::QueueConfigVariable("rtx.hostCalibration.exposureRelativeViewModelEmissive", "True");
        s_sentState = 2;
        s_sentReference = -1.0f;
    }
    if (std::fabs(reference - s_sentReference) < 1e-4f) return;
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.4f", reference);
    RemixRenderer::QueueConfigVariable("rtx.hostCalibration.viewModelEmissiveReferenceExposure", buf);
    s_sentReference = reference;
    _MESSAGE("FO4RemixPlugin: [PipFeed] view model glow follows the exposure: on, reference exposure %s", buf);
}

}  // namespace PipboyScreenFeed
