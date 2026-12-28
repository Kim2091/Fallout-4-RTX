#include "guest_menus.h"

#include "config.h"
#include "interface3d_capture.h"
#include "raster_suppress.h"
#include "screen_menu_capture.h"
#include "f4se/PluginAPI.h"  // _MESSAGE

#include <d3d11.h>
#include <windows.h>
#include <wrl/client.h>

#include <cstring>
#include <mutex>

using Microsoft::WRL::ComPtr;

namespace GuestMenus {

static_assert(kZero == D3D11_BLEND_ZERO && kOne == D3D11_BLEND_ONE && kSrcAlpha == D3D11_BLEND_SRC_ALPHA &&
              kInvSrcAlpha == D3D11_BLEND_INV_SRC_ALPHA);

namespace {

thread_local int t_presentDepth = 0;
thread_local int t_runs = 0;

std::mutex g_lock;  // guests may draw on a device and thread of their own
Callers g_callers;

size_t ImageSize(HMODULE module) {
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(module);
    if (!dos || dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(reinterpret_cast<const uint8_t*>(module) + dos->e_lfanew);
    return nt->Signature == IMAGE_NT_SIGNATURE ? nt->OptionalHeader.SizeOfImage : 0;
}

HMODULE ModuleAt(const void* address) {
    HMODULE m = nullptr;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<const char*>(address), &m);
    return m;
}

// Whether the game's program file asks for this library itself. Fallout 4 has NVIDIA's libraries draw its ambient occlusion
// and god rays: those draws are the game's.
bool GameUses(HMODULE module) {
    const uint8_t* const base = reinterpret_cast<const uint8_t*>(GetModuleHandleA(nullptr));
    const auto* const nt =
        reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return false;
    for (const auto* d = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); d->Name; ++d) {
        if (GetModuleHandleA(reinterpret_cast<const char*>(base + d->Name)) == module) return true;
    }
    return false;
}

// g_lock held.
Callers::Entry* Lookup(ID3D11DeviceContext* ctx, uintptr_t caller) {
    if (Callers::Entry* known = g_callers.Find(caller)) return known;
    const HMODULE module = ModuleAt(reinterpret_cast<void*>(caller));
    if (!module) return nullptr;  // generated code: the game's calls through somebody's hook
    static const int s_here = 0;
    // The plugin itself and the DLL the context lives in are no guests.
    const bool own = module == ModuleAt(&s_here) || module == ModuleAt(*reinterpret_cast<void**>(ctx)) ||
                     GameUses(module);
    const uintptr_t begin = reinterpret_cast<uintptr_t>(module);
    return g_callers.Add(begin, begin + ImageSize(module), own ? Callers::Kind::Game : Callers::Kind::Guest);
}

// One log line per module: the first thing it was seen doing. g_lock held.
void Name(Callers::Entry& e, const char* what) {
    if (e.named) return;
    e.named = true;
    char path[MAX_PATH] = {};
    GetModuleFileNameA(reinterpret_cast<HMODULE>(e.begin), path, MAX_PATH);
    const char* slash = std::strrchr(path, '\\');
    _MESSAGE("FO4RemixPlugin: [OtherMenus] %s %s", slash ? slash + 1 : path, what);
}

// Whether the call is a guest's own. A call inside a movie marks its module as one that passes on the game's.
bool Classify(ID3D11DeviceContext* ctx, uintptr_t caller) {
    const bool gameContext = ctx == RasterSuppress::GameContext();
    const bool inMovie = gameContext && (RasterSuppress::InScaleformScene() || Interface3DCapture::RedirectActive() ||
                                         ScreenMenuCapture::ScopeActive());
    std::lock_guard<std::mutex> lock(g_lock);
    Callers::Entry* const e = Lookup(ctx, caller);
    if (!e || e->kind != Callers::Kind::Guest) return false;
    if (InPresent()) {
        Name(*e, "draws while the picture is handed to the screen: let through");
    } else if (inMovie) {
        Callers::NoteDuringMovie(*e);
        Name(*e, "passes on the game's draws: not taken for a mod's own");
        return false;
    }
    return true;
}

void NameMenu(uintptr_t caller) {
    std::lock_guard<std::mutex> lock(g_lock);
    if (Callers::Entry* const e = g_callers.Find(caller)) {
        Name(*e, "draws a menu of its own: shown on top of the Remix picture");
    }
}

// `state` with alpha factors that suit the plugin's picture, null when it can stay.
ID3D11BlendState* ForPicture(ID3D11DeviceContext* ctx, ID3D11BlendState* state, const D3D11_BLEND_DESC& desc) {
    struct Made { ComPtr<ID3D11BlendState> from, to; };
    static Made s_made[16];
    static size_t s_next = 0;
    for (const Made& m : s_made) {
        if (m.from.Get() == state) return m.to.Get();
    }
    D3D11_BLEND_DESC d = desc;
    d.IndependentBlendEnable = FALSE;
    auto& rt = d.RenderTarget[0];
    uint32_t src = rt.SrcBlendAlpha, dest = rt.DestBlendAlpha;
    const bool change = AlphaFor(rt.DestBlend, rt.SrcBlendAlpha, rt.DestBlendAlpha, src, dest);
    ComPtr<ID3D11BlendState> to;
    if (change || rt.BlendOpAlpha != D3D11_BLEND_OP_ADD || !(rt.RenderTargetWriteMask & D3D11_COLOR_WRITE_ENABLE_ALPHA)) {
        rt.SrcBlendAlpha = (D3D11_BLEND)src;
        rt.DestBlendAlpha = (D3D11_BLEND)dest;
        rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
        rt.RenderTargetWriteMask |= D3D11_COLOR_WRITE_ENABLE_ALPHA;
        ComPtr<ID3D11Device> dev;
        ctx->GetDevice(&dev);
        if (dev) dev->CreateBlendState(&d, &to);
    }
    Made& m = s_made[s_next++ % 16];
    m.from = state;
    m.to = to;
    return m.to.Get();
}

}  // namespace

uintptr_t DrawScope::s_gameBegin = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
size_t DrawScope::s_gameSize = ImageSize(GetModuleHandleA(nullptr));

void DrawScope::Enter(ID3D11DeviceContext* ctx, uintptr_t caller) {
    if (!g_config.otherMenus || RasterSuppress::InPluginDraw() || !Classify(ctx, caller) || InPresent()) return;
    if (ctx != RasterSuppress::GameContext() || !ScreenMenuCapture::OnFinishedPicture(ctx)) {
        m_runs = true;
        ++t_runs;
        return;
    }
    if (!ScreenMenuCapture::WantedForGuests()) return;  // the player sees the game's own picture

    ComPtr<ID3D11BlendState> state;
    UINT mask = 0;
    ctx->OMGetBlendState(&state, m_factor, &mask);
    if (!state) return;
    D3D11_BLEND_DESC desc = {};
    state->GetDesc(&desc);
    if (!desc.RenderTarget[0].BlendEnable) return;  // a full-screen effect replaces the picture, a menu blends onto it
    if (!ScreenMenuCapture::BeginGuest(ctx)) return;
    m_ctx = ctx;
    m_mask = mask;
    if (ID3D11BlendState* const fit = ForPicture(ctx, state.Get(), desc)) {
        m_blend = state.Detach();
        ctx->OMSetBlendState(fit, m_factor, m_mask);
    }
    NameMenu(caller);
}

void DrawScope::Leave() {
    if (m_runs) {
        --t_runs;
        return;
    }
    if (m_blend) {
        m_ctx->OMSetBlendState(m_blend, m_factor, m_mask);
        m_blend->Release();
    }
    ScreenMenuCapture::EndGuest(m_ctx);
}

bool GuestDrawRuns() { return t_runs > 0; }

bool FromGuest(ID3D11DeviceContext* ctx, void* caller) {
    const uintptr_t at = reinterpret_cast<uintptr_t>(caller);
    if (at - DrawScope::s_gameBegin < DrawScope::s_gameSize) return false;
    return g_config.otherMenus && !RasterSuppress::InPluginDraw() && Classify(ctx, at);
}

PresentScope::PresentScope() { ++t_presentDepth; }
PresentScope::~PresentScope() { --t_presentDepth; }
bool InPresent() { return t_presentDepth > 0; }

}  // namespace GuestMenus
