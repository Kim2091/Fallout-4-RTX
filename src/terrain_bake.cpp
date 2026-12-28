#include "terrain_bake.h"

#include "bs_extraction.h"    // ReadbackFenceTicket / Reached
#include "raster_suppress.h"  // PluginDrawScope
#include "f4se/PluginAPI.h"  // _MESSAGE

#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace TerrainBake {

namespace {

// Shaders. The vertex shader places each quadrant vertex at its bake-space
// position; the pixel shader samples every layer at the tiled UV the engine
// uses and blends with the interpolated weights, as the landscape pixel
// shader does (see terrain_bake.h):
//   - albedo: each layer decoded to linear (an sRGB view already is; a
//     UNORM view holds gamma bytes, decoded here the way the plugin reads
//     every other albedo), blended, re-encoded to gamma once. Handed to
//     Remix as UNORM like every other albedo the plugin imports.
//   - normal: each layer's xy decoded and z rebuilt, blended, normalized,
//     re-expressed in the bake's planar tangent frame (gNormalMap), stored
//     unsigned in RGB.
//   - _s: RG blended as stored (R spec, G gloss), like the engine.
// Weights are used as the engine uses them (no renormalization); a pixel no
// layer covers keeps layer 0.
const char kShaderSrc[] = R"HLSL(
struct VSIn {
    float2 bake : POSITION;
    float2 uv   : TEXCOORD0;
    float4 w    : TEXCOORD1;
};
struct PSIn {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
    float4 w   : TEXCOORD1;
};
PSIn VSMain(VSIn i) {
    PSIn o;
    o.pos = float4(i.bake.x * 2.0 - 1.0, 1.0 - i.bake.y * 2.0, 0.0, 1.0);
    o.uv = i.uv;
    o.w = i.w;
    return o;
}
cbuffer Params : register(b0) {
    uint4  gFlags;      // per layer: bit0 = present, bit1 = diffuse view is sRGB,
                        //            bit2 = has normal, bit3 = has smooth/spec
    float4 gNormalMap;  // n_bake.xy = float2(dot(m.xy, n.xy), dot(m.zw, n.xy))
    float4 gSpec;       // x = _s red of a layer without _s, y = lowest _s red
};
Texture2D gDiffuse[4] : register(t0);
Texture2D gNormal[4]  : register(t4);
Texture2D gSmooth[4]  : register(t8);
SamplerState gSamp : register(s0);

float3 GammaToLinear(float3 c) {
    c = saturate(c);
    float3 lo = c / 12.92;
    float3 hi = pow((c + 0.055) / 1.055, 2.4);
    return lerp(hi, lo, step(c, 0.04045));
}
float3 LinearToGamma(float3 c) {
    c = saturate(c);
    float3 lo = c * 12.92;
    float3 hi = 1.055 * pow(c, 1.0 / 2.4) - 0.055;
    return lerp(hi, lo, step(c, 0.0031308));
}

struct PSOut {
    float4 albedo : SV_Target0;
    float4 normal : SV_Target1;
    float4 smooth : SV_Target2;
};

PSOut PSMain(PSIn i) {
    float w[4] = { i.w.x, i.w.y, i.w.z, i.w.w };
    uint f[4] = { gFlags.x, gFlags.y, gFlags.z, gFlags.w };
    float sum = 0.0;
    [unroll] for (int k = 0; k < 4; ++k) {
        w[k] = (f[k] & 1u) ? max(w[k], 0.0) : 0.0;
        sum += w[k];
    }
    if (sum <= 1e-4) { w[0] = 1.0; }
    float3 albedo = 0.0;
    float3 n = 0.0;
    float2 sm = 0.0;
    [unroll] for (int k = 0; k < 4; ++k) {
        float wk = w[k];
        if (wk > 0.0) {
            float3 d = gDiffuse[k].Sample(gSamp, i.uv).rgb;
            if ((f[k] & 2u) == 0u) d = GammaToLinear(d);
            albedo += d * wk;
            float3 nk = float3(0.0, 0.0, 1.0);
            if (f[k] & 4u) {
                float2 xy = gNormal[k].Sample(gSamp, i.uv).rg * 2.0 - 1.0;
                nk = float3(xy, sqrt(saturate(1.0 - dot(xy, xy))));
            }
            n += nk * wk;
            if (f[k] & 8u) sm += gSmooth[k].Sample(gSamp, i.uv).rg * wk;
            else sm.r += gSpec.x * wk;
        }
    }
    n = normalize(float3(n.xy, max(n.z, 1e-4)));
    float2 nb = float2(dot(gNormalMap.xy, n.xy), dot(gNormalMap.zw, n.xy));
    PSOut o;
    // Alpha 1 over the clear's 0: the self-test's proof that the draw ran.
    o.albedo = float4(LinearToGamma(albedo), 1.0);
    o.normal = float4(saturate(float3(nb, n.z) * 0.5 + 0.5), 1.0);
    o.smooth = float4(saturate(float2(max(sm.r, gSpec.y), sm.g)), 0.0, 1.0);
    return o;
}
)HLSL";

struct Params {
    uint32_t flags[4];
    float    normalMap[4];
    float    spec[4];
};

struct Pipeline {
    bool tried = false;
    bool ok = false;
    ID3D11Device* device = nullptr;  // identity only
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader>  ps;
    ComPtr<ID3D11InputLayout>  layout;
    ComPtr<ID3D11SamplerState> sampler;
    ComPtr<ID3D11RasterizerState> raster;
    ComPtr<ID3D11BlendState> blend;
    ComPtr<ID3D11DepthStencilState> depth;
    ComPtr<ID3D11Buffer> cb;
    ComPtr<ID3DDeviceContextState> ctxState;
};
Pipeline g_pipe;

// Session self-test (see SelfTestState).
struct SelfTest {
    int state = 0;                              // 0 unknown, 1 ok, -1 draws dropped
    ComPtr<ID3D11Texture2D> staging;            // 1x1 copy of a bake's last albedo mip
    uint64_t ticket = 0;                        // readback fence ticket for the copy
    uint32_t attempts = 0;
};
SelfTest g_selfTest;

using PFN_D3DCompile = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*,
                                        ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT,
                                        ID3DBlob**, ID3DBlob**);

bool Compile(PFN_D3DCompile fn, const char* entry, const char* target, ComPtr<ID3DBlob>& out) {
    ComPtr<ID3DBlob> err;
    const HRESULT hr = fn(kShaderSrc, sizeof(kShaderSrc) - 1, "fo4remix_terrain_bake", nullptr,
                          nullptr, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
                          &out, &err);
    if (FAILED(hr)) {
        _MESSAGE("FO4RemixPlugin: [Terrain] shader %s compile failed hr=0x%08X %s", entry,
                 (unsigned)hr, err ? (const char*)err->GetBufferPointer() : "");
        return false;
    }
    return true;
}

bool InitPipeline(ID3D11Device* device) {
    if (g_pipe.tried && g_pipe.device == device) return g_pipe.ok;
    g_pipe = Pipeline{};
    g_pipe.tried = true;
    g_pipe.device = device;

    HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll");
    if (!dc) {
        _MESSAGE("FO4RemixPlugin: [Terrain] d3dcompiler_47.dll not found -- layer bake off");
        return false;
    }
    auto compile = reinterpret_cast<PFN_D3DCompile>(GetProcAddress(dc, "D3DCompile"));
    if (!compile) {
        _MESSAGE("FO4RemixPlugin: [Terrain] D3DCompile missing -- layer bake off");
        return false;
    }
    ComPtr<ID3DBlob> vsb, psb;
    if (!Compile(compile, "VSMain", "vs_5_0", vsb) || !Compile(compile, "PSMain", "ps_5_0", psb)) {
        return false;
    }
    if (FAILED(device->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(),
                                          nullptr, &g_pipe.vs)) ||
        FAILED(device->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(),
                                         nullptr, &g_pipe.ps))) {
        _MESSAGE("FO4RemixPlugin: [Terrain] shader creation failed -- layer bake off");
        return false;
    }
    const D3D11_INPUT_ELEMENT_DESC il[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT,       0, offsetof(Vertex, bake),
          D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,       0, offsetof(Vertex, uv),
          D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 1, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, offsetof(Vertex, w),
          D3D11_INPUT_PER_VERTEX_DATA, 0 },
    };
    if (FAILED(device->CreateInputLayout(il, 3, vsb->GetBufferPointer(), vsb->GetBufferSize(),
                                         &g_pipe.layout))) {
        _MESSAGE("FO4RemixPlugin: [Terrain] input layout failed -- layer bake off");
        return false;
    }
    D3D11_SAMPLER_DESC sd = {};
    sd.Filter = D3D11_FILTER_ANISOTROPIC;
    sd.MaxAnisotropy = 8;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    D3D11_RASTERIZER_DESC rd = {};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = FALSE;
    D3D11_BLEND_DESC bd = {};
    for (int k = 0; k < 3; ++k)
        bd.RenderTarget[k].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    bd.IndependentBlendEnable = FALSE;
    D3D11_DEPTH_STENCIL_DESC dd = {};
    dd.DepthEnable = FALSE;
    dd.StencilEnable = FALSE;
    D3D11_BUFFER_DESC cbd = {};
    cbd.ByteWidth = sizeof(Params);
    cbd.Usage = D3D11_USAGE_DEFAULT;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (FAILED(device->CreateSamplerState(&sd, &g_pipe.sampler)) ||
        FAILED(device->CreateRasterizerState(&rd, &g_pipe.raster)) ||
        FAILED(device->CreateBlendState(&bd, &g_pipe.blend)) ||
        FAILED(device->CreateDepthStencilState(&dd, &g_pipe.depth)) ||
        FAILED(device->CreateBuffer(&cbd, nullptr, &g_pipe.cb))) {
        _MESSAGE("FO4RemixPlugin: [Terrain] state creation failed -- layer bake off");
        return false;
    }
    // A private context state: the bake swaps it in, sets what it needs and
    // swaps the game's state back, so nothing the engine bound is disturbed.
    ComPtr<ID3D11Device1> dev1;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dev1)))) {
        _MESSAGE("FO4RemixPlugin: [Terrain] no ID3D11Device1 -- layer bake off");
        return false;
    }
    const D3D_FEATURE_LEVEL fl = device->GetFeatureLevel();
    D3D_FEATURE_LEVEL chosen = fl;
    if (FAILED(dev1->CreateDeviceContextState(0, &fl, 1, D3D11_SDK_VERSION,
                                              __uuidof(ID3D11Device), &chosen,
                                              &g_pipe.ctxState))) {
        _MESSAGE("FO4RemixPlugin: [Terrain] CreateDeviceContextState failed -- layer bake off");
        return false;
    }
    g_pipe.ok = true;
    _MESSAGE("FO4RemixPlugin: [Terrain] layer bake pipeline ready");
    return true;
}

bool MakeTarget(ID3D11Device* device, uint32_t size, ComPtr<ID3D11Texture2D>& tex,
                ComPtr<ID3D11RenderTargetView>& rtv, ComPtr<ID3D11ShaderResourceView>& srv) {
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = td.Height = size;
    td.MipLevels = 0;  // full chain
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    td.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
    if (FAILED(device->CreateTexture2D(&td, nullptr, &tex))) return false;
    D3D11_RENDER_TARGET_VIEW_DESC rv = {};
    rv.Format = td.Format;
    rv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    rv.Texture2D.MipSlice = 0;
    if (FAILED(device->CreateRenderTargetView(tex.Get(), &rv, &rtv))) return false;
    if (FAILED(device->CreateShaderResourceView(tex.Get(), nullptr, &srv))) return false;
    return true;
}

// The final image the runtime imports: shader-resource only, no misc flags
// (the import path's requirement), same mip chain.
bool MakeFinal(ID3D11Device* device, ID3D11Texture2D* src, ComPtr<ID3D11Texture2D>& out) {
    D3D11_TEXTURE2D_DESC td = {};
    src->GetDesc(&td);
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    td.MiscFlags = 0;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.CPUAccessFlags = 0;
    return SUCCEEDED(device->CreateTexture2D(&td, nullptr, &out));
}

bool IsSrgb(ID3D11ShaderResourceView* v) {
    if (!v) return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC d = {};
    v->GetDesc(&d);
    switch (d.Format) {
    case DXGI_FORMAT_BC1_UNORM_SRGB: case DXGI_FORMAT_BC2_UNORM_SRGB:
    case DXGI_FORMAT_BC3_UNORM_SRGB: case DXGI_FORMAT_BC7_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        return true;
    default:
        return false;
    }
}

}  // namespace

bool Bake(ID3D11Device* device, const Request& req, Result& out) {
    if (!device || req.vertices.empty() || req.indices.empty() || req.layerCount == 0) {
        return false;
    }
    if (g_selfTest.state < 0) return false;  // draws do not land: keep layer 0
    if (!InitPipeline(device)) return false;
    const uint32_t size = req.size < 64 ? 64 : (req.size > 4096 ? 4096 : req.size);

    ComPtr<ID3D11Texture2D> rt[3];
    ComPtr<ID3D11RenderTargetView> rtv[3];
    ComPtr<ID3D11ShaderResourceView> rsrv[3];
    for (int k = 0; k < 3; ++k) {
        if (!MakeTarget(device, size, rt[k], rtv[k], rsrv[k])) {
            _MESSAGE("FO4RemixPlugin: [Terrain] bake target creation failed (%u)", size);
            return false;
        }
    }
    D3D11_BUFFER_DESC vbd = {};
    vbd.ByteWidth = (UINT)(req.vertices.size() * sizeof(Vertex));
    vbd.Usage = D3D11_USAGE_IMMUTABLE;
    vbd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    D3D11_SUBRESOURCE_DATA vsd = { req.vertices.data(), 0, 0 };
    D3D11_BUFFER_DESC ibd = {};
    ibd.ByteWidth = (UINT)(req.indices.size() * sizeof(uint32_t));
    ibd.Usage = D3D11_USAGE_IMMUTABLE;
    ibd.BindFlags = D3D11_BIND_INDEX_BUFFER;
    D3D11_SUBRESOURCE_DATA isd = { req.indices.data(), 0, 0 };
    ComPtr<ID3D11Buffer> vb, ib;
    if (FAILED(device->CreateBuffer(&vbd, &vsd, &vb)) ||
        FAILED(device->CreateBuffer(&ibd, &isd, &ib))) {
        return false;
    }

    Params params = {};
    std::memcpy(params.normalMap, req.normalMap, sizeof(params.normalMap));
    params.spec[0] = req.specMissingLevel;
    params.spec[1] = req.specFloor;
    ID3D11ShaderResourceView* srvs[12] = {};
    for (uint32_t k = 0; k < req.layerCount && k < kMaxLayers; ++k) {
        const Layer& L = req.layers[k];
        if (!L.diffuse) continue;
        params.flags[k] = 1u | (IsSrgb(L.diffuse) ? 2u : 0u) |
                          (L.normal ? 4u : 0u) | (L.smoothSpec ? 8u : 0u);
        srvs[k] = L.diffuse;
        srvs[4 + k] = L.normal;
        srvs[8 + k] = L.smoothSpec;
    }

    ComPtr<ID3D11DeviceContext> ctx;
    device->GetImmediateContext(&ctx);
    ComPtr<ID3D11DeviceContext1> ctx1;
    if (FAILED(ctx.As(&ctx1))) return false;

    // Everything below goes through the game's hooked immediate context: keep
    // RasterSuppress from swallowing the draw and the UI-RT tracking from
    // reading these binds/clears as engine state.
    RasterSuppress::PluginDrawScope pluginDraw;

    ComPtr<ID3DDeviceContextState> prev;
    ctx1->SwapDeviceContextState(g_pipe.ctxState.Get(), &prev);

    ctx1->ClearState();
    ctx1->UpdateSubresource(g_pipe.cb.Get(), 0, nullptr, &params, 0, 0);
    const UINT stride = sizeof(Vertex), offset = 0;
    ID3D11Buffer* vbs[1] = { vb.Get() };
    ctx1->IASetVertexBuffers(0, 1, vbs, &stride, &offset);
    ctx1->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R32_UINT, 0);
    ctx1->IASetInputLayout(g_pipe.layout.Get());
    ctx1->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx1->VSSetShader(g_pipe.vs.Get(), nullptr, 0);
    ctx1->PSSetShader(g_pipe.ps.Get(), nullptr, 0);
    ID3D11Buffer* cbs[1] = { g_pipe.cb.Get() };
    ctx1->PSSetConstantBuffers(0, 1, cbs);
    ctx1->PSSetShaderResources(0, 12, srvs);
    ID3D11SamplerState* ss[1] = { g_pipe.sampler.Get() };
    ctx1->PSSetSamplers(0, 1, ss);
    ctx1->RSSetState(g_pipe.raster.Get());
    const float bf[4] = { 0, 0, 0, 0 };
    ctx1->OMSetBlendState(g_pipe.blend.Get(), bf, 0xFFFFFFFFu);
    ctx1->OMSetDepthStencilState(g_pipe.depth.Get(), 0);
    D3D11_VIEWPORT vp = { 0.0f, 0.0f, (float)size, (float)size, 0.0f, 1.0f };
    ctx1->RSSetViewports(1, &vp);
    ID3D11RenderTargetView* rtvs[3] = { rtv[0].Get(), rtv[1].Get(), rtv[2].Get() };
    // Albedo alpha 0: the self-test sentinel (the pixel shader writes 1).
    const float clr0[4] = { 0.5f, 0.5f, 0.5f, 0.0f };
    const float clr1[4] = { 0.5f, 0.5f, 1.0f, 1.0f };
    const float clr2[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    ctx1->ClearRenderTargetView(rtvs[0], clr0);
    ctx1->ClearRenderTargetView(rtvs[1], clr1);
    ctx1->ClearRenderTargetView(rtvs[2], clr2);
    ctx1->OMSetRenderTargets(3, rtvs, nullptr);
    ctx1->DrawIndexed((UINT)req.indices.size(), 0, 0);
    ctx1->OMSetRenderTargets(0, nullptr, nullptr);
    ID3D11ShaderResourceView* nulls[12] = {};
    ctx1->PSSetShaderResources(0, 12, nulls);
    for (int k = 0; k < 3; ++k) ctx1->GenerateMips(rsrv[k].Get());

    ComPtr<ID3D11Texture2D> fin[3];
    bool ok = true;
    for (int k = 0; k < 3 && ok; ++k) {
        ok = MakeFinal(device, rt[k].Get(), fin[k]);
        if (ok) ctx1->CopyResource(fin[k].Get(), rt[k].Get());
    }

    // Self-test: the first bake of the session copies its 1x1 albedo mip to
    // a staging texture; PollSelfTest reads it once the fence passes.
    if (ok && g_selfTest.state == 0 && !g_selfTest.staging) {
        D3D11_TEXTURE2D_DESC sd = {};
        sd.Width = sd.Height = 1;
        sd.MipLevels = 1;
        sd.ArraySize = 1;
        sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        D3D11_TEXTURE2D_DESC fd = {};
        fin[0]->GetDesc(&fd);
        if (SUCCEEDED(device->CreateTexture2D(&sd, nullptr, &g_selfTest.staging))) {
            ctx1->CopySubresourceRegion(g_selfTest.staging.Get(), 0, 0, 0, 0, fin[0].Get(),
                                        fd.MipLevels - 1, nullptr);
            g_selfTest.ticket = BsExtraction::ReadbackFenceTicket(device);
            ++g_selfTest.attempts;
        }
    }

    ctx1->SwapDeviceContextState(prev.Get(), nullptr);
    if (!ok) return false;

    D3D11_TEXTURE2D_DESC td = {};
    fin[0]->GetDesc(&td);
    out.albedo = fin[0];
    out.normal = fin[1];
    out.smoothSpec = fin[2];
    out.mipLevels = td.MipLevels;
    // RGBA8 with a full mip chain (x 4/3), three images.
    out.bytes = (uint64_t)size * size * 4ull * 4ull / 3ull * 3ull;
    return true;
}

int SelfTestState() { return g_selfTest.state; }

void PollSelfTest(ID3D11Device* device) {
    if (g_selfTest.state != 0 || !g_selfTest.staging || !device) return;
    if (!BsExtraction::ReadbackFenceReached(device, g_selfTest.ticket)) return;
    ComPtr<ID3D11DeviceContext> ctx;
    device->GetImmediateContext(&ctx);
    D3D11_MAPPED_SUBRESOURCE ms = {};
    const HRESULT hr = ctx->Map(g_selfTest.staging.Get(), 0, D3D11_MAP_READ,
                                D3D11_MAP_FLAG_DO_NOT_WAIT, &ms);
    if (hr == DXGI_ERROR_WAS_STILL_DRAWING) return;
    if (FAILED(hr)) {
        // Could not read it: try again with the next bake.
        g_selfTest.staging.Reset();
        return;
    }
    const uint8_t* p = static_cast<const uint8_t*>(ms.pData);
    const uint8_t r = p[0], g = p[1], b = p[2], a = p[3];
    ctx->Unmap(g_selfTest.staging.Get(), 0);
    g_selfTest.staging.Reset();
    // The whole target is covered, so the 1x1 mip's alpha is ~255 when the
    // draw ran and exactly the clear's 0 when it did not.
    g_selfTest.state = a >= 128 ? 1 : -1;
    _MESSAGE("FO4RemixPlugin: [Terrain] bake self-test: 1x1 albedo mip = (%u,%u,%u,%u) -> %s",
             r, g, b, a,
             g_selfTest.state > 0
                 ? "the bake draw reaches the GPU"
                 : "the bake draw did NOT run (only the clear) -- layer blending off for "
                   "this session, quadrants keep their first layer");
}

void Shutdown() {
    g_pipe = Pipeline{};
    g_selfTest = SelfTest{};
}

}  // namespace TerrainBake
