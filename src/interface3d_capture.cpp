#include "interface3d_capture.h"

#include "bs_extraction.h"
#include "config.h"
#include "game_addresses.h"
#include "hook_chain_game.h"
#include "layout/bs_fixed_string.h"
#include "layout/interface3d_renderer.h"
#include "layout/ni_av_object.h"
#include "layout/render_target_manager.h"
#include "present_hook.h"
#include "raster_suppress.h"  // PluginDrawScope
#include "window_manager.h"
#include "f4se/PluginAPI.h"   // _MESSAGE

#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdio>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace Interface3DCapture {
namespace {

// Interface3D::Renderer main-screen render (GameAddr::Interface3D_MainScreenRender).
// void (Renderer* self, int targetId); targetId 0 = swapchain backbuffer, any
// other id = an engine render target (1 = the main scene target, which the
// world frame's pre pass passes for renderers such as the lockpicking lock).
// For a target other than 0x3C/0x3D the render binds depth target 1 and, by
// default, clears it to 1.0 before it draws.
// Prologue (mov [rsp+18h],rbp / push rdi / sub rsp,60h / cmp qword [rcx+80h],0)
// checked at startup.
// Renderer::name (BSFixedString; pool entry, characters at +0x18).
constexpr uintptr_t kRendererNameOff = Layout::Interface3DRenderer::kName;
constexpr uintptr_t kPoolEntryCharsOff = Layout::BSFixedString::kEntryChars;

using MainScreenFn = void(__fastcall*)(void* renderer, int targetId);
MainScreenFn g_original = nullptr;
bool g_hooked = false;

thread_local bool t_redirect = false;

// Each captured pass is converted into premultiplied RGBA and blended over the
// frame's layer (ONE, INV_SRC_ALPHA), in draw order.
//
// PSColor: the backbuffer's alpha is never meaningful (the engine writes
// whatever its blend states leave there and DXGI ignores it), so coverage is
// rebuilt from color: the HUD glass is bright glyphs on black.
//
// PSDepth: a pass into an engine target draws solid 3D objects against the
// depth buffer it cleared first, so a pixel is covered exactly where its depth
// is below the clear value, and covered pixels are opaque.
constexpr char kShaderSrc[] = R"HLSL(
Texture2D<float4> gSrc : register(t0);
Texture2D<float>  gDepth : register(t1);
float4 VSMain(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}
float4 PSColor(float4 pos : SV_Position) : SV_Target {
    float3 c = gSrc.Load(int3(pos.xy, 0)).rgb;
    return float4(c, max(c.r, max(c.g, c.b)));
}
float4 PSDepth(float4 pos : SV_Position) : SV_Target {
    if (gDepth.Load(int3(pos.xy, 0)) >= 1.0) discard;
    return float4(gSrc.Load(int3(pos.xy, 0)).rgb, 1.0);
}
)HLSL";

using PFN_D3DCompile = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*,
                                        ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT,
                                        ID3DBlob**, ID3DBlob**);

struct State {
    // Targets (render thread only).
    ID3D11Device* device = nullptr;  // identity only
    uint32_t w = 0, h = 0;
    ComPtr<ID3D11Texture2D>          rawTex;   // redirect target of one pass
    ComPtr<ID3D11RenderTargetView>   rawRtv;
    ComPtr<ID3D11ShaderResourceView> rawSrv;
    ComPtr<ID3D11Texture2D>          outTex;   // the frame's layer handed to the overlay
    ComPtr<ID3D11RenderTargetView>   outRtv;
    // The frame's latest screen-model pass (Kind::ScreenModel), held until a
    // later one shows it was overwritten.
    ComPtr<ID3D11Texture2D>          pendTex;
    ComPtr<ID3D11RenderTargetView>   pendRtv;
    ComPtr<ID3D11ShaderResourceView> pendSrv;
    uint64_t pendFrame = 0;  // frame the held pass belongs to (0 = none)
    bool targetsFailed = false;

    // Conversion pipeline.
    bool pipeTried = false, pipeOk = false;
    ComPtr<ID3D11VertexShader>    vs;
    ComPtr<ID3D11PixelShader>     psColor;
    ComPtr<ID3D11PixelShader>     psDepth;
    ComPtr<ID3D11BlendState>      blendOver;
    ComPtr<ID3DDeviceContextState> ctxState;

    // Shader view of the depth buffer an engine-target pass drew against,
    // cached per texture (identity only). depthFailed: that texture has no
    // usable shader view.
    ID3D11Resource* depthRes = nullptr;
    ComPtr<ID3D11ShaderResourceView> depthSrv;
    bool depthFailed = false;

    // Per-frame bookkeeping.
    uint64_t frame = 1;
    uint64_t outClearedFrame = 0;  // frame the layer was last cleared

    // The running pass: the texture whose binds it redirects (identity only;
    // the backbuffer for target 0, else the engine render target), whether its
    // redirect target was cleared (= it bound that texture), and the depth
    // view it bound with it.
    ID3D11Texture2D* scopeTarget = nullptr;
    ID3D11RenderTargetView* scopeRtv = nullptr;  // where its binds go
    bool scopeScreenModel = false;               // the pass is Kind::ScreenModel
    bool scopeCleared = false;
    ComPtr<ID3D11DepthStencilView> scopeDsv;

    // Active substitution: the engine's requested binding, restored on exit.
    bool subActive = false;
    UINT savedNum = 0;
    ComPtr<ID3D11RenderTargetView> saved[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
    ComPtr<ID3D11DepthStencilView> savedDsv;

    // Stats for the periodic log.
    uint32_t scopes = 0, substitutions = 0, layers = 0, depthCovered = 0;
    uint32_t screenOverwritten = 0, screenLeft = 0;
    bool loggedFirst = false;
};
State g_s;

bool NameIs(const char* name, const char* want) {
    return name && std::strcmp(name, want) == 0;
}

// What a captured pass is, which decides how it reaches the layer.
enum class Kind {
    // A backbuffer pass composited as it is.
    Direct,
    // A backbuffer pass of a screen model that shows the interface target (the
    // target the overlay already composites). Screen models draw in turn into
    // that one target, so only a pass a later screen model overwrote holds
    // pixels the target no longer has (the Power Armor HUD under the normal
    // HUD). The last one is the interface target itself and is not composited.
    ScreenModel,
    // A pass into an engine render target: solid 3D, coverage from depth.
    Scene,
};

const char* KindName(Kind k) {
    switch (k) {
    case Kind::Direct:      return "composited";
    case Kind::ScreenModel: return "screen model of the interface target";
    case Kind::Scene:       return "3D in an engine target";
    }
    return "?";
}

// Renderer mode fields, readable where ScreenFieldsKnown() (its version list).
struct Fields {
    uint32_t mode = 0, sizeClass = 0;
};

bool ReadFields(void* renderer, Fields* f) {
    if (!Layout::Interface3DRenderer::ScreenFieldsKnown()) return false;
    __try {
        const uintptr_t r = reinterpret_cast<uintptr_t>(renderer);
        f->mode = *reinterpret_cast<const uint32_t*>(r + Layout::Interface3DRenderer::kMode);
        f->sizeClass = *reinterpret_cast<const uint32_t*>(r + Layout::Interface3DRenderer::kSizeClass);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Logs a renderer's pass that is not captured, once per name and target id.
void LogSkipOnce(const char* name, int targetId, const char* why) {
    static char s_seen[16][72] = {};
    static int s_count = 0;
    char key[72];
    snprintf(key, sizeof(key), "%s@%d", name, targetId);
    for (int i = 0; i < s_count; ++i) {
        if (std::strcmp(s_seen[i], key) == 0) return;
    }
    if (s_count == 16) return;
    strncpy_s(s_seen[s_count++], key, _TRUNCATE);
    _MESSAGE("FO4RemixPlugin: [I3DCapture] not capturing renderer \"%s\" (targetId %d): %s", name,
             targetId, why);
}

// Logs each renderer name and target id the first time its main-screen pass
// is captured, with how it reaches the layer and its mode fields.
void LogRendererOnce(const char* name, int targetId, Kind kind, bool known, const Fields& f) {
    static char s_seen[24][72] = {};
    static int s_count = 0;
    char key[72];
    snprintf(key, sizeof(key), "%s@%d", name, targetId);
    for (int i = 0; i < s_count; ++i) {
        if (std::strcmp(s_seen[i], key) == 0) return;
    }
    if (s_count == 24) return;
    strncpy_s(s_seen[s_count++], key, _TRUNCATE);
    char fields[48] = "mode fields unknown on this version";
    if (known) snprintf(fields, sizeof(fields), "+0x60=%u +0x68=%u", f.mode, f.sizeClass);
    _MESSAGE("FO4RemixPlugin: [I3DCapture] capturing the main-screen pass of renderer \"%s\" "
             "(targetId %d: %s; %s; %s)", name, targetId,
             targetId == 0 ? "backbuffer" : "engine render target", KindName(kind), fields);
}

// Texture of an engine render target id, or nullptr when the id is out of
// range, the render-target addresses failed their check, or the read faults.
ID3D11Texture2D* EngineTarget(int targetId) {
    const uintptr_t owner = GameAddr::Addr(GameAddr::RenderTargetSlotOwner);
    const uintptr_t mgr   = GameAddr::Addr(GameAddr::RenderTargetManager);
    if (!owner || !mgr || targetId <= 0 || targetId >= 0x100) return nullptr;
    const uintptr_t slotTable = owner + Layout::RenderTargetManager::SlotTable();
    __try {
        const uint32_t slot = *reinterpret_cast<const uint32_t*>(slotTable + (uintptr_t)targetId * 4);
        if (slot >= 0x100) return nullptr;
        return *reinterpret_cast<ID3D11Texture2D* const*>(
            mgr + Layout::RenderTargetManager::kTextureBase +
            (uintptr_t)slot * Layout::RenderTargetManager::kTargetStride);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

// The capture target stands in for an engine target only when the engine's
// depth buffer for it fits: same size, single-sampled. Logged once per id.
bool EngineTargetFits(ID3D11Texture2D* target, int targetId) {
    D3D11_TEXTURE2D_DESC d = {};
    target->GetDesc(&d);
    if (d.Width == g_s.w && d.Height == g_s.h && d.SampleDesc.Count == 1) return true;
    static int s_logged[8] = {};
    static int s_count = 0;
    for (int i = 0; i < s_count; ++i) {
        if (s_logged[i] == targetId) return false;
    }
    if (s_count < 8) {
        s_logged[s_count++] = targetId;
        _MESSAGE("FO4RemixPlugin: [I3DCapture] engine target %d is %ux%u x%u, the capture target "
                 "%ux%u: passes into it are not captured", targetId, d.Width, d.Height,
                 d.SampleDesc.Count, g_s.w, g_s.h);
    }
    return false;
}

// Renderer name, or nullptr when unreadable.
const char* RendererName(void* renderer) {
    __try {
        const uintptr_t entry =
            *reinterpret_cast<const uintptr_t*>(reinterpret_cast<uintptr_t>(renderer) + kRendererNameOff);
        if (!entry) return nullptr;
        const char* s = reinterpret_cast<const char*>(entry + kPoolEntryCharsOff);
        volatile char probe = s[0];  // fault here, not in strcmp
        (void)probe;
        return s;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

// The renderer has geometry for its main-screen render to draw.
bool HasMainGeometry(void* renderer) {
    __try {
        return *reinterpret_cast<void* const*>(reinterpret_cast<uintptr_t>(renderer) +
                                               Layout::Interface3DRenderer::kMainGeometry) != nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool Wanted(void* renderer, int targetId, Kind* kind) {
    if (!renderer || !HasMainGeometry(renderer)) return false;
    if (!g_config.interface3dCapture && !g_config.interface3dCaptureRain) return false;
    // Only while the overlay is what the player sees: with the Remix output
    // hidden (loading, Remix not ready) the backbuffer IS the visible frame.
    if (!g_config.hudOverlayEnabled || !g_config.overlayMultiLayer) return false;
    if (!WindowManager::IsOutputVisible()) return false;
    const char* name = RendererName(renderer);
    if (!name) return false;
    const bool wanted = NameIs(name, "HUDRainRenderer") ? g_config.interface3dCaptureRain
                                                         : g_config.interface3dCapture;
    if (!wanted) return false;
    Fields f;
    const bool known = ReadFields(renderer, &f);
    if (targetId != 0) {
        // Into an engine target only 3D drawn into the frame is captured. A
        // screen model there is a background behind menus (the loading-screen
        // model), which must not cover the world.
        if (!known) {
            LogSkipOnce(name, targetId, "engine-target passes need the renderer mode, known for "
                        "game 1.10.163, 1.10.984, 1.11.191 and 1.11.240 only");
            return false;
        }
        if (f.mode == Layout::Interface3DRenderer::kModePooledMenu) {
            LogSkipOnce(name, targetId, "a pooled menu target on its screen geometry "
                        "(MenuScreenProjector draws its screen)");
            return false;
        }
        if (f.mode != Layout::Interface3DRenderer::kModeObject3D) {
            LogSkipOnce(name, targetId, "a screen model drawn into an engine target (a background)");
            return false;
        }
        *kind = Kind::Scene;
    } else {
        // Without the mode fields every backbuffer pass is taken for a screen
        // model of the interface target.
        const bool screenModel = !known ||
            (f.mode != Layout::Interface3DRenderer::kModeObject3D &&
             f.mode != Layout::Interface3DRenderer::kModePooledMenu &&
             f.sizeClass == Layout::Interface3DRenderer::kSizeClassInterface);
        *kind = screenModel ? Kind::ScreenModel : Kind::Direct;
    }
    LogRendererOnce(name, targetId, *kind, known, f);
    return true;
}

bool EnsureTargets(ID3D11Texture2D* backbuffer) {
    D3D11_TEXTURE2D_DESC bd = {};
    backbuffer->GetDesc(&bd);
    ComPtr<ID3D11Device> dev;
    backbuffer->GetDevice(&dev);
    if (!dev) return false;
    if (g_s.rawTex && g_s.device == dev.Get() && g_s.w == bd.Width && g_s.h == bd.Height) {
        return true;
    }
    if (g_s.targetsFailed && g_s.device == dev.Get() && g_s.w == bd.Width && g_s.h == bd.Height) {
        return false;
    }
    g_s.rawTex.Reset(); g_s.rawRtv.Reset(); g_s.rawSrv.Reset();
    g_s.outTex.Reset(); g_s.outRtv.Reset();
    g_s.pendTex.Reset(); g_s.pendRtv.Reset(); g_s.pendSrv.Reset();
    g_s.pendFrame = 0;
    g_s.depthRes = nullptr; g_s.depthSrv.Reset(); g_s.depthFailed = false;
    g_s.device = dev.Get();
    g_s.w = bd.Width;
    g_s.h = bd.Height;
    g_s.targetsFailed = true;
    if (g_s.pipeTried && !g_s.pipeOk) return false;

    D3D11_TEXTURE2D_DESC td = {};
    td.Width = bd.Width;
    td.Height = bd.Height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &g_s.rawTex)) ||
        FAILED(dev->CreateRenderTargetView(g_s.rawTex.Get(), nullptr, &g_s.rawRtv)) ||
        FAILED(dev->CreateShaderResourceView(g_s.rawTex.Get(), nullptr, &g_s.rawSrv)) ||
        FAILED(dev->CreateTexture2D(&td, nullptr, &g_s.outTex)) ||
        FAILED(dev->CreateRenderTargetView(g_s.outTex.Get(), nullptr, &g_s.outRtv)) ||
        FAILED(dev->CreateTexture2D(&td, nullptr, &g_s.pendTex)) ||
        FAILED(dev->CreateRenderTargetView(g_s.pendTex.Get(), nullptr, &g_s.pendRtv)) ||
        FAILED(dev->CreateShaderResourceView(g_s.pendTex.Get(), nullptr, &g_s.pendSrv))) {
        _MESSAGE("FO4RemixPlugin: [I3DCapture] target creation failed (%ux%u)", bd.Width, bd.Height);
        g_s.rawTex.Reset(); g_s.rawRtv.Reset(); g_s.rawSrv.Reset();
        g_s.outTex.Reset(); g_s.outRtv.Reset();
        g_s.pendTex.Reset(); g_s.pendRtv.Reset(); g_s.pendSrv.Reset();
        return false;
    }
    g_s.targetsFailed = false;
    _MESSAGE("FO4RemixPlugin: [I3DCapture] capture targets %ux%u created (backbuffer fmt=%u)",
             bd.Width, bd.Height, (unsigned)bd.Format);
    return true;
}

bool EnsurePipeline(ID3D11Device* device) {
    if (g_s.pipeTried) return g_s.pipeOk;
    g_s.pipeTried = true;
    HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll");
    auto compile = dc ? reinterpret_cast<PFN_D3DCompile>(GetProcAddress(dc, "D3DCompile")) : nullptr;
    if (!compile) {
        _MESSAGE("FO4RemixPlugin: [I3DCapture] D3DCompile unavailable -- Interface3D capture off");
        return false;
    }
    ComPtr<ID3DBlob> vsb, pscb, psdb, err;
    auto build = [&](const char* entry, const char* profile, ComPtr<ID3DBlob>& out) {
        return SUCCEEDED(compile(kShaderSrc, sizeof(kShaderSrc) - 1, "fo4remix_i3d_layer", nullptr,
                                 nullptr, entry, profile, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &out,
                                 &err));
    };
    if (!build("VSMain", "vs_5_0", vsb) || !build("PSColor", "ps_5_0", pscb) ||
        !build("PSDepth", "ps_5_0", psdb)) {
        _MESSAGE("FO4RemixPlugin: [I3DCapture] shader compile failed: %s",
                 err ? (const char*)err->GetBufferPointer() : "?");
        return false;
    }
    D3D11_BLEND_DESC bdesc = {};
    bdesc.RenderTarget[0].BlendEnable = TRUE;
    bdesc.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
    bdesc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bdesc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bdesc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    bdesc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    bdesc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bdesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(device->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &g_s.vs)) ||
        FAILED(device->CreatePixelShader(pscb->GetBufferPointer(), pscb->GetBufferSize(), nullptr,
                                         &g_s.psColor)) ||
        FAILED(device->CreatePixelShader(psdb->GetBufferPointer(), psdb->GetBufferSize(), nullptr,
                                         &g_s.psDepth)) ||
        FAILED(device->CreateBlendState(&bdesc, &g_s.blendOver))) {
        _MESSAGE("FO4RemixPlugin: [I3DCapture] shader creation failed");
        return false;
    }
    // Private context state: the pass swaps it in and the engine's bindings
    // come back untouched (same scheme as the terrain layer bake).
    ComPtr<ID3D11Device1> dev1;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dev1)))) {
        _MESSAGE("FO4RemixPlugin: [I3DCapture] no ID3D11Device1 -- Interface3D capture off");
        return false;
    }
    const D3D_FEATURE_LEVEL fl = device->GetFeatureLevel();
    D3D_FEATURE_LEVEL chosen = fl;
    if (FAILED(dev1->CreateDeviceContextState(0, &fl, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device),
                                              &chosen, &g_s.ctxState))) {
        _MESSAGE("FO4RemixPlugin: [I3DCapture] CreateDeviceContextState failed -- Interface3D capture off");
        return false;
    }
    g_s.pipeOk = true;
    return true;
}

// Shader view format for a depth view format, or UNKNOWN.
DXGI_FORMAT DepthReadFormat(DXGI_FORMAT dsvFormat) {
    switch (dsvFormat) {
    case DXGI_FORMAT_D24_UNORM_S8_UINT:    return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_D32_FLOAT:            return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_D16_UNORM:            return DXGI_FORMAT_R16_UNORM;
    default:                               return DXGI_FORMAT_UNKNOWN;
    }
}

// Shader view of the depth buffer behind `dsv`, or nullptr when it has none
// the coverage pass can read (logged once per texture).
ID3D11ShaderResourceView* DepthView(ID3D11DepthStencilView* dsv) {
    if (!dsv) return nullptr;
    ComPtr<ID3D11Resource> res;
    dsv->GetResource(&res);
    if (!res) return nullptr;
    if (res.Get() == g_s.depthRes) return g_s.depthFailed ? nullptr : g_s.depthSrv.Get();
    g_s.depthRes = res.Get();
    g_s.depthSrv.Reset();
    g_s.depthFailed = true;
    D3D11_DEPTH_STENCIL_VIEW_DESC vd = {};
    dsv->GetDesc(&vd);
    ComPtr<ID3D11Texture2D> tex;
    D3D11_TEXTURE2D_DESC td = {};
    if (SUCCEEDED(res.As(&tex))) tex->GetDesc(&td);
    const DXGI_FORMAT fmt = DepthReadFormat(vd.Format);
    const char* why = nullptr;
    if (!tex) {
        why = "not a 2D texture";
    } else if (vd.ViewDimension != D3D11_DSV_DIMENSION_TEXTURE2D || td.SampleDesc.Count != 1) {
        why = "not a single-sampled 2D view";
    } else if (td.Width != g_s.w || td.Height != g_s.h) {
        why = "a different size";
    } else if (!(td.BindFlags & D3D11_BIND_SHADER_RESOURCE)) {
        why = "not shader-readable";
    } else if (fmt == DXGI_FORMAT_UNKNOWN) {
        why = "an unknown depth format";
    }
    if (!why) {
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.Format = fmt;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MostDetailedMip = vd.Texture2D.MipSlice;
        sd.Texture2D.MipLevels = 1;
        ComPtr<ID3D11Device> dev;
        res->GetDevice(&dev);
        if (!dev || FAILED(dev->CreateShaderResourceView(res.Get(), &sd, &g_s.depthSrv))) {
            why = "refused a shader view";
        }
    }
    if (why) {
        g_s.depthSrv.Reset();
        _MESSAGE("FO4RemixPlugin: [I3DCapture] depth buffer %p (fmt=%u %ux%u) is %s: engine-target "
                 "passes take their coverage from color", (void*)res.Get(), (unsigned)vd.Format,
                 td.Width, td.Height, why);
        return nullptr;
    }
    g_s.depthFailed = false;
    _MESSAGE("FO4RemixPlugin: [I3DCapture] engine-target passes take their coverage from depth "
             "buffer %p (fmt=%u %ux%u)", (void*)res.Get(), (unsigned)vd.Format, td.Width, td.Height);
    return g_s.depthSrv.Get();
}

// Blends a captured pass (`src`) over the frame's layer: coverage from
// `depth` when given, else from color. The frame's first contribution clears
// the layer, and every contribution adds the layer to the frame's UI layers.
bool Contribute(ID3D11DeviceContext* ctx, ID3D11ShaderResourceView* src,
                ID3D11ShaderResourceView* depth) {
    ComPtr<ID3D11DeviceContext1> ctx1;
    if (FAILED(ctx->QueryInterface(IID_PPV_ARGS(&ctx1)))) return false;
    RasterSuppress::PluginDrawScope pluginDraw;
    ComPtr<ID3DDeviceContextState> prev;
    ctx1->SwapDeviceContextState(g_s.ctxState.Get(), &prev);
    ctx1->ClearState();
    if (g_s.outClearedFrame != g_s.frame) {
        g_s.outClearedFrame = g_s.frame;
        const float zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        ctx1->ClearRenderTargetView(g_s.outRtv.Get(), zero);
    }
    ID3D11RenderTargetView* rtv = g_s.outRtv.Get();
    ctx1->OMSetRenderTargets(1, &rtv, nullptr);
    ctx1->OMSetBlendState(g_s.blendOver.Get(), nullptr, 0xFFFFFFFFu);
    D3D11_VIEWPORT vp = { 0.0f, 0.0f, (float)g_s.w, (float)g_s.h, 0.0f, 1.0f };
    ctx1->RSSetViewports(1, &vp);
    ctx1->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx1->VSSetShader(g_s.vs.Get(), nullptr, 0);
    ctx1->PSSetShader(depth ? g_s.psDepth.Get() : g_s.psColor.Get(), nullptr, 0);
    ID3D11ShaderResourceView* srvs[2] = { src, depth };
    ctx1->PSSetShaderResources(0, 2, srvs);
    ctx1->Draw(3, 0);
    ID3D11ShaderResourceView* nullSrvs[2] = {};
    ctx1->PSSetShaderResources(0, 2, nullSrvs);
    ID3D11RenderTargetView* nullRtv = nullptr;
    ctx1->OMSetRenderTargets(1, &nullRtv, nullptr);
    ctx1->SwapDeviceContextState(prev.Get(), nullptr);
    PresentHook::AddCapturedUiLayer(g_s.outTex.Get());
    ++g_s.layers;
    return true;
}

// The held screen-model pass of this frame was overwritten by a later one, so
// the interface target no longer shows it: composite it.
void CommitHeldScreenModel(ID3D11DeviceContext* ctx) {
    if (g_s.pendFrame != g_s.frame) return;
    g_s.pendFrame = 0;
    if (Contribute(ctx, g_s.pendSrv.Get(), nullptr)) ++g_s.screenOverwritten;
}

bool IsTexture(ID3D11View* view, ID3D11Texture2D* tex) {
    if (!view || !tex) return false;
    ID3D11Resource* res = nullptr;
    view->GetResource(&res);
    const bool same = res && static_cast<void*>(res) == static_cast<void*>(tex);
    if (res) res->Release();
    return same;
}

// ---- Interface 3D kept out of the world ([Overlay] KeepInterface3DOutOfWorld) ----
// Depth of main-screen renders running on this thread.
thread_local int t_passDepth = 0;

// Main geometry of the renderers whose main-screen render ran recently, kept
// only while that node is a scene-graph root (no parent). One slot per node;
// a slot is reused once it has gone stale.
struct UiRoot {
    std::atomic<uintptr_t> node{0};
    std::atomic<uint64_t> frame{0};
};
constexpr int kMaxUiRoots = 16;
// A root counts this many frames after its renderer last ran: the resolver
// runs after the frame's main-screen renders, and a HUD hidden for a moment
// (a menu over it) does not let a pending HUD shape through.
constexpr uint64_t kRootFreshFrames = 120;
UiRoot g_uiRoots[kMaxUiRoots];
std::atomic<uint64_t> g_uiFrame{1};       // Present count
std::atomic<uint64_t> g_uiNotedFrame{0};  // frame a root was last noted
std::atomic<uint32_t> g_keptPass{0}, g_keptRoot{0};  // since the last periodic log

// Root of the scene graph the renderer's main geometry hangs in (the main
// geometry itself when it has no parent). 0 when there is none, the read
// faults, or the chain passes through the world's ShadowSceneNode or the
// player's first-person skeleton (`*inWorld` set): a renderer drawing a world
// node must not take the world with it.
uintptr_t MainGeometryRoot(void* renderer, uintptr_t ssn, uintptr_t fp, bool* inWorld) {
    *inWorld = false;
    __try {
        uintptr_t node = *reinterpret_cast<const uintptr_t*>(
            reinterpret_cast<uintptr_t>(renderer) + Layout::Interface3DRenderer::kMainGeometry);
        for (int hop = 0; hop < 64 && node; ++hop) {
            if ((ssn && node == ssn) || (fp && node == fp)) {
                *inWorld = true;
                return 0;
            }
            const uintptr_t parent =
                *reinterpret_cast<const uintptr_t*>(node + Layout::NiAVObject::kParent);
            if (!parent) return node;
            node = parent;
        }
        return 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

uintptr_t ReadPtr(uintptr_t pp) {
    if (!pp) return 0;
    __try {
        return *reinterpret_cast<const uintptr_t*>(pp);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

void NoteRoot(void* renderer) {
    bool inWorld = false;
    const uintptr_t node = MainGeometryRoot(
        renderer, ReadPtr(GameAddr::Addr(GameAddr::ShadowSceneNodeSingleton)),
        BsExtraction::GetPlayerFirstPersonRootPtr(), &inWorld);
    if (!node) {
        if (inWorld) {
            static std::atomic<int> s_logs{0};
            if (s_logs.fetch_add(1, std::memory_order_relaxed) < 8) {
                const char* name = RendererName(renderer);
                _MESSAGE("FO4RemixPlugin: [I3DCapture] renderer \"%s\": main geometry hangs in the "
                         "world or first-person scene graph; only its main-screen pass is kept out "
                         "of the world", name ? name : "?");
            }
        }
        return;
    }
    const uint64_t now = g_uiFrame.load(std::memory_order_relaxed);
    g_uiNotedFrame.store(now, std::memory_order_relaxed);
    int freeSlot = -1;
    for (int i = 0; i < kMaxUiRoots; ++i) {
        const uintptr_t n = g_uiRoots[i].node.load(std::memory_order_acquire);
        if (n == node) {
            g_uiRoots[i].frame.store(now, std::memory_order_release);
            return;
        }
        if (freeSlot < 0 && (n == 0 || now - g_uiRoots[i].frame.load(std::memory_order_relaxed) >
                                           kRootFreshFrames)) {
            freeSlot = i;
        }
    }
    if (freeSlot < 0) return;
    // Frame first, so a reader that sees the node never sees a stale frame.
    g_uiRoots[freeSlot].frame.store(now, std::memory_order_release);
    g_uiRoots[freeSlot].node.store(node, std::memory_order_release);
    static std::atomic<int> s_logs{0};
    if (s_logs.fetch_add(1, std::memory_order_relaxed) < 16) {
        const char* name = RendererName(renderer);
        _MESSAGE("FO4RemixPlugin: [I3DCapture] renderer \"%s\" root %p kept out of the world "
                 "(KeepInterface3DOutOfWorld=%d)", name ? name : "?", (void*)node,
                 g_config.keepInterface3DOutOfWorld ? 1 : 0);
    }
}

// Root of `geometry`'s scene graph (the last node with no parent), 0 when the
// walk faults or runs past 64 hops.
uintptr_t SceneRootOf(const void* geometry) {
    __try {
        uintptr_t node = reinterpret_cast<uintptr_t>(geometry);
        for (int hop = 0; hop < 64 && node; ++hop) {
            const uintptr_t parent =
                *reinterpret_cast<const uintptr_t*>(node + Layout::NiAVObject::kParent);
            if (!parent) return node;
            node = parent;
        }
        return 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

void __fastcall hkMainScreenRenderCapture(void* renderer, int targetId);

// Every main-screen render: note the renderer's root and mark the pass, then
// the capture (which decides on its own whether to redirect).
void __fastcall hkMainScreenRender(void* renderer, int targetId) {
    if (renderer) NoteRoot(renderer);
    ++t_passDepth;
    hkMainScreenRenderCapture(renderer, targetId);
    --t_passDepth;
}

void __fastcall hkMainScreenRenderCapture(void* renderer, int targetId) {
    Kind kind = Kind::Direct;
    if (!Wanted(renderer, targetId, &kind)) {
        g_original(renderer, targetId);
        return;
    }
    ID3D11Texture2D* bb = PresentHook::CurrentBackbuffer();
    if (!bb || !EnsureTargets(bb)) {
        g_original(renderer, targetId);
        return;
    }
    ID3D11Texture2D* target = bb;
    if (targetId != 0) {
        target = EngineTarget(targetId);
        if (!target || !EngineTargetFits(target, targetId)) {
            g_original(renderer, targetId);
            return;
        }
    }
    ComPtr<ID3D11Device> dev;
    bb->GetDevice(&dev);
    ComPtr<ID3D11DeviceContext> ctx;
    if (dev) dev->GetImmediateContext(&ctx);
    if (!ctx || !EnsurePipeline(dev.Get())) {
        g_original(renderer, targetId);
        return;
    }
    ++g_s.scopes;
    g_s.scopeTarget = target;
    g_s.scopeScreenModel = kind == Kind::ScreenModel;
    g_s.scopeRtv = kind == Kind::ScreenModel ? g_s.pendRtv.Get() : g_s.rawRtv.Get();
    g_s.scopeCleared = false;
    g_s.scopeDsv.Reset();
    t_redirect = true;
    g_s.subActive = false;

    // The engine's target manager only re-binds on change: if the target is
    // already bound, rebind it through the hook so it gets substituted.
    {
        ID3D11RenderTargetView* cur[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
        ID3D11DepthStencilView* curDsv = nullptr;
        ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, cur, &curDsv);
        UINT n = 0;
        bool bbBound = false;
        for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
            if (!cur[i]) continue;
            n = i + 1;
            bbBound |= IsTexture(cur[i], target);
        }
        if (bbBound) ctx->OMSetRenderTargets(n, cur, curDsv);
        for (auto* v : cur) if (v) v->Release();
        if (curDsv) curDsv->Release();
    }

    g_original(renderer, targetId);

    t_redirect = false;
    g_s.scopeTarget = nullptr;
    g_s.scopeRtv = nullptr;
    if (g_s.subActive) {
        // Put the binding the engine believes is current back in place
        // (through the hook, so UI/suppression tracking sees it).
        ID3D11RenderTargetView* views[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
        for (UINT i = 0; i < g_s.savedNum; ++i) views[i] = g_s.saved[i].Get();
        ctx->OMSetRenderTargets(g_s.savedNum, views, g_s.savedDsv.Get());
        g_s.subActive = false;
        for (auto& v : g_s.saved) v.Reset();
        g_s.savedDsv.Reset();
    }
    // Only a pass whose raw target was cleared (= a substituted bind happened)
    // has anything to show.
    if (!g_s.scopeCleared) return;
    if (kind == Kind::ScreenModel) {
        g_s.pendFrame = g_s.frame;
        return;
    }
    ID3D11ShaderResourceView* depth = kind == Kind::Scene ? DepthView(g_s.scopeDsv.Get()) : nullptr;
    g_s.scopeDsv.Reset();
    if (!Contribute(ctx.Get(), g_s.rawSrv.Get(), depth)) return;
    if (depth) ++g_s.depthCovered;
    if (!g_s.loggedFirst) {
        g_s.loggedFirst = true;
        const char* name = RendererName(renderer);
        _MESSAGE("FO4RemixPlugin: [I3DCapture] first capture: renderer '%s' main-screen pass "
                 "(targetId %d) redirected, composited as UI layer %p (%ux%u)",
                 name ? name : "?", targetId, (void*)g_s.outTex.Get(), g_s.w, g_s.h);
    }
}

}  // namespace

void Install() {
    static bool s_done = false;
    if (s_done) return;
    s_done = true;
    HMODULE hMod = GetModuleHandleA("Fallout4.exe");
    if (!hMod) return;
    uint8_t* addr = reinterpret_cast<uint8_t*>(GameAddr::Addr(GameAddr::Interface3D_MainScreenRender));
    if (!addr) {
        _MESSAGE("FO4RemixPlugin: [I3DCapture] SKIP: the Interface3D main-screen render (RVA 0x%08X) "
                 "failed the address check; Power Armor HUD capture off",
                 (unsigned)GameAddr::Rva(GameAddr::Interface3D_MainScreenRender));
        return;
    }
    void* original = nullptr;
    if (!HookChain::HookEntry(GameAddr::Interface3D_MainScreenRender, reinterpret_cast<void*>(&hkMainScreenRender),
                              &original, { "I3DCapture", "Interface3D_MainScreenRender",
                                           "[Overlay] Interface3DCapture (Power Armor HUD)" })) {
        _MESSAGE("FO4RemixPlugin: [I3DCapture] hook FAILED (RVA 0x%08X)", (unsigned)GameAddr::Rva(GameAddr::Interface3D_MainScreenRender));
        return;
    }
    g_original = reinterpret_cast<MainScreenFn>(original);
    g_hooked = true;
    _MESSAGE("FO4RemixPlugin: [I3DCapture] hooked Interface3D main-screen render (RVA 0x%08X); "
             "Interface3DCapture=%d Interface3DCaptureRain=%d",
             (unsigned)GameAddr::Rva(GameAddr::Interface3D_MainScreenRender), g_config.interface3dCapture ? 1 : 0,
             g_config.interface3dCaptureRain ? 1 : 0);
}

bool RedirectActive() { return t_redirect; }

bool InterfacePassActive() {
    return t_passDepth > 0 && g_config.keepInterface3DOutOfWorld;
}

bool IsInterfaceGeometry(const void* geometry) {
    if (!geometry || !g_config.keepInterface3DOutOfWorld) return false;
    const uint64_t now = g_uiFrame.load(std::memory_order_relaxed);
    if (now - g_uiNotedFrame.load(std::memory_order_relaxed) > kRootFreshFrames) return false;
    const uintptr_t root = SceneRootOf(geometry);
    if (!root) return false;
    for (int i = 0; i < kMaxUiRoots; ++i) {
        if (g_uiRoots[i].node.load(std::memory_order_acquire) != root) continue;
        return now - g_uiRoots[i].frame.load(std::memory_order_acquire) <= kRootFreshFrames;
    }
    return false;
}

void NoteKeptOut(bool byRoot) {
    (byRoot ? g_keptRoot : g_keptPass).fetch_add(1, std::memory_order_relaxed);
}

ID3D11RenderTargetView* const* Substitute(ID3D11DeviceContext* ctx, UINT numViews,
                                          ID3D11RenderTargetView* const* rtvs,
                                          ID3D11DepthStencilView* dsv,
                                          ID3D11Texture2D* backbuffer,
                                          ID3D11RenderTargetView** scratch) {
    // The scope's own target when it redirects an engine render target.
    ID3D11Texture2D* target = g_s.scopeTarget ? g_s.scopeTarget : backbuffer;
    if (!t_redirect || !rtvs || numViews == 0 || numViews > D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT ||
        !target || !g_s.scopeRtv) {
        g_s.subActive = false;
        return rtvs;
    }
    bool found = false;
    for (UINT i = 0; i < numViews; ++i) {
        if (IsTexture(rtvs[i], target)) {
            scratch[i] = g_s.scopeRtv;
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
    if (dsv) g_s.scopeDsv = dsv;
    ++g_s.substitutions;
    if (!g_s.scopeCleared) {
        // A screen-model pass that draws overwrites the interface target, so
        // the one held before it is composited first. Each pass starts from a
        // transparent target.
        if (g_s.scopeScreenModel) CommitHeldScreenModel(ctx);
        g_s.scopeCleared = true;
        RasterSuppress::PluginDrawScope pluginDraw;  // not an engine UI clear
        const float zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        ctx->ClearRenderTargetView(g_s.scopeRtv, zero);
    }
    return scratch;
}

void OnPresent() {
    // A screen-model pass still held is the interface target's own content.
    if (g_s.pendFrame == g_s.frame) ++g_s.screenLeft;
    g_s.pendFrame = 0;
    ++g_s.frame;
    g_uiFrame.fetch_add(1, std::memory_order_relaxed);
    if (g_hooked && (g_s.frame % 600) == 0) {
        const uint32_t pass = g_keptPass.exchange(0, std::memory_order_relaxed);
        const uint32_t root = g_keptRoot.exchange(0, std::memory_order_relaxed);
        if (pass + root != 0) {
            _MESSAGE("FO4RemixPlugin: [I3DCapture] last 600 frames: kept out of the world %u "
                     "interface draw(s) inside a main-screen pass, %u shape(s) by their root",
                     pass, root);
        }
    }
    if (!g_hooked || (g_s.frame % 600) != 0 || g_s.scopes == 0) return;
    _MESSAGE("FO4RemixPlugin: [I3DCapture] last 600 frames: %u captured pass(es), %u redirected "
             "bind(s), %u pass(es) composited (%u with depth coverage, %u overwritten screen-model "
             "pass(es)), %u last screen-model pass(es) left to the interface target", g_s.scopes,
             g_s.substitutions, g_s.layers, g_s.depthCovered, g_s.screenOverwritten, g_s.screenLeft);
    g_s.scopes = g_s.substitutions = g_s.layers = g_s.depthCovered = 0;
    g_s.screenOverwritten = g_s.screenLeft = 0;
}

}  // namespace Interface3DCapture
