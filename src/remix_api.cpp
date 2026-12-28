#include "remix_api.h"

#include "config.h"
#include "host_settings.h"
#include "f4se_common/f4se_version.h"
#include "f4se/PluginAPI.h"
#include <d3d9.h>
#include <atomic>
#include <cstdio>
#include <type_traits>

#include "perf_log.h"
#include "plant_look.h"
#include "report/fault_report.h"

static remixapi_Interface g_remixInterface = {};
static HMODULE g_remixDll = nullptr;
static bool g_initialized = false;
static PFN_remixapi_PrepareD3D11Texture g_prepareTexture = nullptr;
static PFN_remixapi_PrepareD3D11TextureEx g_prepareTextureEx = nullptr;
static PFN_remixapi_ImportD3D11Texture g_importTexture = nullptr;
static PFN_remixapi_ImportD3D11TextureEx g_importTextureEx = nullptr;
static PFN_remixapi_ReleaseD3D11Texture g_releaseTexture = nullptr;
static PFN_remixapi_ReplaceD3D11TextureEx g_replaceTextureEx = nullptr;
static uint32_t g_specGlossMaterialVersion = 0;
static uint32_t g_albedoTintMaterialVersion = 0;
static uint32_t g_dielectricSpecularRevision = 0;
static uint32_t g_specularOcclusionRevision = 0;
static uint32_t g_openPbrRevision = 0;
static uint32_t g_waterWavesRevision = 0;  // remixapi_MaterialInfoTranslucentAnimatedNormalEXT ([Water] CalmWaves)
static uint32_t g_instanceWindRevision = 0;  // remixapi_InstanceInfoWindEXT ([Foliage] Wind*)
static uint32_t g_instanceMaterialOverrideVersion = 0;
static PFN_remixapi_GetMemoryPressure g_getMemoryPressure = nullptr;
static PFN_remixapi_DrawParticleBatch g_drawParticleBatch = nullptr;
static uint32_t g_instanceSoftEdgeRevision = 0;       // remixapi_InstanceInfoSoftEdgeEXT ([Effects] SoftDepth)
static uint32_t g_instanceRayVisibilityRevision = 0;  // remixapi_InstanceInfoRayVisibilityEXT ([Effects] SmokeInReflections)
static PFN_remixapi_RenderD3D11 g_renderD3D11 = nullptr;
static PFN_remixapi_DrawScreenOverlayD3D11 g_drawScreenOverlayD3D11 = nullptr;
static PFN_remixapi_DrawScreenOverlayD3D11Ex g_drawScreenOverlayD3D11Ex = nullptr;
static RemixAPI::RetainedApi g_retained = {};
static bool g_retainedSupported = false;
static bool g_nativeD3D11 = false;
static HWND g_remixWindow = nullptr;
static uint64_t g_acceptedApiVersion = 0;
static bool g_vnextMeshes = false;
static bool g_vnextTextures = false;
// QueryStructSupport revisions of the material mapping and of the made
// albedo's description, asked once with the texture detection.
static uint32_t g_mappingRevision = 0;
static uint32_t g_mappingAlbedoRevision = 0;
// QueryFormatSupport answers for the VkValue texture formats, asked once.
struct TextureFormatAnswer { uint32_t vkFormat; bool supported; };
static TextureFormatAnswer g_textureFormats[] = {
    { RemixAPI::VkValue::kBc1RgbaUnorm, false }, { RemixAPI::VkValue::kBc1RgbaSrgb, false },
    { RemixAPI::VkValue::kBc2Unorm, false },     { RemixAPI::VkValue::kBc2Srgb, false },
    { RemixAPI::VkValue::kBc4Unorm, false },
};

// [Diagnostics] PerfLogging: counting thunks around the Remix API. Each slot is
// replaced by a thunk that calls the original and, while perf logging is on,
// books the call's count and duration by type (one relaxed load otherwise).
namespace {
template <PerfLog::Api A, typename Fn> struct ApiThunk;
template <PerfLog::Api A, typename R, typename... Args>
struct ApiThunk<A, R(REMIXAPI_CALL*)(Args...)> {
    static inline R(REMIXAPI_CALL* orig)(Args...) = nullptr;
    static R REMIXAPI_CALL Call(Args... args) {
        if (!PerfLog::Enabled()) return orig(args...);
        const uint64_t t0 = PerfLog::NowNs();
        if constexpr (std::is_void_v<R>) {
            orig(args...);
            PerfLog::CountApi(A, PerfLog::NowNs() - t0, 1);
        } else {
            R r = orig(args...);
            PerfLog::CountApi(A, PerfLog::NowNs() - t0, 1);
            return r;
        }
    }
};
template <PerfLog::Api A, typename Fn> void WrapApi(Fn& slot) {
    if (!slot || ApiThunk<A, Fn>::orig) return;
    ApiThunk<A, Fn>::orig = slot;
    slot = &ApiThunk<A, Fn>::Call;
}

PFN_remixapi_UpdateRetainedInstances  s_origUpdateMany = nullptr;
PFN_remixapi_DestroyRetainedInstances s_origDestroyMany = nullptr;
remixapi_ErrorCode REMIXAPI_CALL UpdateManyThunk(const remixapi_RetainedInstanceUpdate* updates, uint32_t count) {
    if (!PerfLog::Enabled()) return s_origUpdateMany(updates, count);
    const uint64_t t0 = PerfLog::NowNs();
    const remixapi_ErrorCode r = s_origUpdateMany(updates, count);
    PerfLog::CountApi(PerfLog::Api::UpdateRetainedBatch, PerfLog::NowNs() - t0, count);
    return r;
}
remixapi_ErrorCode REMIXAPI_CALL DestroyManyThunk(const uint64_t* handles, uint32_t count) {
    if (!PerfLog::Enabled()) return s_origDestroyMany(handles, count);
    const uint64_t t0 = PerfLog::NowNs();
    const remixapi_ErrorCode r = s_origDestroyMany(handles, count);
    PerfLog::CountApi(PerfLog::Api::DestroyRetained, PerfLog::NowNs() - t0, count);
    return r;
}
}  // namespace

static void WrapRemixApiForPerfLog() {
    using PerfLog::Api;
    remixapi_Interface& i = g_remixInterface;
    WrapApi<Api::DrawInstance>(i.DrawInstance);
    WrapApi<Api::CreateMesh>(i.CreateMesh);
    WrapApi<Api::CreateMesh>(i.CreateMeshBatched);
    WrapApi<Api::DestroyMesh>(i.DestroyMesh);
    WrapApi<Api::CreateMaterial>(i.CreateMaterial);
    WrapApi<Api::DestroyMaterial>(i.DestroyMaterial);
    WrapApi<Api::CreateTexture>(i.CreateTexture);
    WrapApi<Api::DestroyTexture>(i.DestroyTexture);
    WrapApi<Api::CreateLight>(i.CreateLight);
    WrapApi<Api::DestroyLight>(i.DestroyLight);
    WrapApi<Api::DrawLightInstance>(i.DrawLightInstance);
    WrapApi<Api::SetupCamera>(i.SetupCamera);
    WrapApi<Api::SetConfigVariable>(i.SetConfigVariable);
    WrapApi<Api::CreateMeshFromBuffers>(i.CreateMeshFromBuffers);
    WrapApi<Api::CreateBufferFromData>(i.CreateBufferFromData);
    WrapApi<Api::ReleaseBuffer>(i.ReleaseBuffer);
    WrapApi<Api::PrepareD3D11Texture>(g_prepareTexture);
    WrapApi<Api::PrepareD3D11Texture>(g_prepareTextureEx);
    WrapApi<Api::ImportD3D11Texture>(g_importTexture);
    WrapApi<Api::ImportD3D11Texture>(g_importTextureEx);
    WrapApi<Api::ReleaseD3D11Texture>(g_releaseTexture);
    WrapApi<Api::ReplaceD3D11Texture>(g_replaceTextureEx);
    WrapApi<Api::RenderD3D11>(g_renderD3D11);
    WrapApi<Api::DrawScreenOverlayD3D11>(g_drawScreenOverlayD3D11);
    WrapApi<Api::DrawScreenOverlayD3D11>(g_drawScreenOverlayD3D11Ex);
    WrapApi<Api::CreateRetained>(g_retained.create);
    WrapApi<Api::UpdateRetained>(g_retained.update);
    WrapApi<Api::DrawRetained>(g_retained.draw);
    if (g_retained.updateMany && !s_origUpdateMany) {
        s_origUpdateMany = g_retained.updateMany;
        g_retained.updateMany = &UpdateManyThunk;
    }
    if (g_retained.destroyMany && !s_origDestroyMany) {
        s_origDestroyMany = g_retained.destroyMany;
        g_retained.destroyMany = &DestroyManyThunk;
    }
}
static IDirect3D9Ex* g_d3d9 = nullptr;
static IDirect3DDevice9Ex* g_d3d9Device = nullptr;

// True while the Remix dev menu is open, i.e. while the output window should
// accept input instead of passing it through to the game beneath. Read by the
// window proc on every WM_NCHITTEST (any thread), written by WindowManager.
static std::atomic<bool> g_remixWindowInteractive { false };

void RemixAPI::SetRemixWindowInteractive(bool interactive) {
    g_remixWindowInteractive.store(interactive, std::memory_order_relaxed);
}

const RemixAPI::RetainedApi* RemixAPI::GetRetainedApi() {
    return (g_initialized && g_retainedSupported) ? &g_retained : nullptr;
}

bool RemixAPI::SupportsD3D11Import() {
    return g_initialized && g_prepareTexture && g_importTexture && g_releaseTexture;
}

bool RemixAPI::SupportsD3D11TextureReplace() {
    return SupportsD3D11Import() && g_importTextureEx && g_replaceTextureEx;
}

remixapi_ErrorCode RemixAPI::ReplaceD3D11Texture(void* token, remixapi_TextureHandle handle,
                                                 uint32_t encoding) {
    if (!SupportsD3D11TextureReplace()) return REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
    return g_replaceTextureEx(token, handle, encoding);
}

bool RemixAPI::SupportsD3D11ImportMipCap() {
    return SupportsD3D11Import() && g_prepareTextureEx;
}

std::shared_ptr<void> RemixAPI::PrepareD3D11Texture(void* texture, uint32_t format,
                                                    uint32_t maxDimension) {
    if (!SupportsD3D11Import()) return {};
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
            reinterpret_cast<LPCWSTR>(g_releaseTexture), &module)) return {};
    remixapi_D3D11TextureToken token = nullptr;
    // An older runtime without the Ex export imports the full chain.
    const remixapi_ErrorCode status = (maxDimension > 0 && g_prepareTextureEx)
        ? g_prepareTextureEx(texture, format, maxDimension, &token)
        : g_prepareTexture(texture, format, &token);
    if (status != REMIXAPI_ERROR_CODE_SUCCESS || !token) {
        FreeLibrary(module);
        return {};
    }
    return std::shared_ptr<void>(token, [release = g_releaseTexture, module](void* p) {
        release(p);
        FreeLibrary(module);
    });
}

bool RemixAPI::SupportsGpuScreenOverlay() {
    return g_initialized && g_nativeD3D11 && g_drawScreenOverlayD3D11;
}

bool RemixAPI::SupportsGpuScreenOverlayAlphaCutoff() {
    return SupportsGpuScreenOverlay() && g_drawScreenOverlayD3D11Ex;
}

remixapi_ErrorCode RemixAPI::DrawScreenOverlayD3D11(const remixapi_ScreenOverlayLayerD3D11* layers,
                                                    uint32_t count, const float* alphaCutoffs) {
    if (!SupportsGpuScreenOverlay()) return REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
    if (alphaCutoffs) {
        if (!g_drawScreenOverlayD3D11Ex) return REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
        return g_drawScreenOverlayD3D11Ex(layers, count, alphaCutoffs);
    }
    return g_drawScreenOverlayD3D11(layers, count);
}

bool RemixAPI::SupportsSpecGlossMaterials() {
    return g_initialized && g_specGlossMaterialVersion >= 1;
}

bool RemixAPI::SupportsSpecRoughness() {
    return g_initialized && g_specGlossMaterialVersion >= 2;
}

bool RemixAPI::SupportsMaterialAlbedoTint() {
    return g_initialized && g_albedoTintMaterialVersion >= 1;
}

bool RemixAPI::SupportsDielectricSpecular() {
    return g_initialized && g_dielectricSpecularRevision >= 1;
}

bool RemixAPI::SupportsDielectricSpecularDirectOnly() {
    return g_initialized && g_dielectricSpecularRevision >= 2;
}

bool RemixAPI::SupportsSpecularOcclusion() {
    return g_initialized && g_specularOcclusionRevision >= 1;
}

uint32_t RemixAPI::OpenPbrRevision() {
    return g_initialized ? g_openPbrRevision : 0;
}

bool RemixAPI::SupportsWaterWaves() {
    return g_initialized && g_waterWavesRevision >= 1;
}

uint32_t RemixAPI::InstanceWindRevision() {
    return g_initialized ? g_instanceWindRevision : 0;
}

bool RemixAPI::SupportsInstanceWind() { return InstanceWindRevision() >= 1; }

bool RemixAPI::SupportsInstanceWindGrass() { return InstanceWindRevision() >= 2; }

bool RemixAPI::GrazingFollowsMaterialActive() {
    return g_config.specularFollowsMaterial && g_config.dielectricSpecular && SupportsDielectricSpecular();
}

bool RemixAPI::SpecularOcclusionActive() {
    return g_config.specularOcclusion && SupportsSpecularOcclusion() && GrazingFollowsMaterialActive();
}

bool RemixAPI::SupportsInstanceMaterialOverride() {
    return g_initialized && g_instanceMaterialOverrideVersion >= 1;
}

bool RemixAPI::SupportsMemoryPressure() {
    return g_initialized && g_getMemoryPressure;
}

bool RemixAPI::SupportsParticleBatches() {
    return g_initialized && g_drawParticleBatch;
}

bool RemixAPI::SupportsSoftEdge() {
    return g_initialized && g_instanceSoftEdgeRevision >= 1;
}

bool RemixAPI::SupportsSecondaryRaysOnly() {
    return g_initialized && g_instanceRayVisibilityRevision >= 1;
}

bool RemixAPI::DrawParticleBatch(const remixapi_ParticleBatchInfo& info) {
    if (!SupportsParticleBatches()) return false;
    return g_drawParticleBatch(&info) == REMIXAPI_ERROR_CODE_SUCCESS;
}

bool RemixAPI::GetMemoryPressure(remixapi_MemoryPressureInfo* out) {
    if (!out || !SupportsMemoryPressure()) return false;
    *out = {};
    out->structSize = sizeof(remixapi_MemoryPressureInfo);
    return g_getMemoryPressure(out) == REMIXAPI_ERROR_CODE_SUCCESS;
}

bool RemixAPI::SupportsD3D11ImportEncodings() {
    return SupportsD3D11Import() && g_importTextureEx;
}

remixapi_ErrorCode RemixAPI::ImportD3D11Texture(void* token, uint64_t hash, uint32_t encoding,
                                             remixapi_TextureHandle* handle) {
    if (!SupportsD3D11Import()) return REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
    if (g_importTextureEx) return g_importTextureEx(token, hash, encoding, handle);
    return encoding == REMIXAPI_TEXTURE_ENCODING_NONE ? g_importTexture(token, hash, handle)
                                                      : REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
}

// Output-window proc. Two jobs, both tied to the window being a CHILD of the
// game window rather than a floating popup:
//
//   WM_NCHITTEST -- returning HTTRANSPARENT hands the hit test to the parent,
//     so clicks land on the game exactly as if the child were not there. This
//     is what makes a full-client-area child invisible to input, and it is the
//     ONLY thing that decides where a click goes: a child is never activated
//     and never topmost, so there is no window state to flip.
//   WM_SETCURSOR -- hide the OS arrow while passing through, so it cannot
//     float over the path-traced view during gameplay. Interactive frames fall
//     through so the runtime's ImGui hook can set its own cursor.
//
// WM_CLOSE is swallowed: the child has no chrome, but destroying it would take
// the runtime's swapchain window out from under it.
static LRESULT CALLBACK RemixOutputWindowProc(HWND hwnd, UINT msg,
                                              WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_NCHITTEST:
        if (!g_remixWindowInteractive.load(std::memory_order_relaxed)) {
            return HTTRANSPARENT;
        }
        break;
    case WM_SETCURSOR:
        if (!g_remixWindowInteractive.load(std::memory_order_relaxed)) {
            SetCursor(nullptr);
            return TRUE;
        }
        break;
    case WM_CLOSE:
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// The Remix output surface is a CHILD of the game window filling its client
// area -- not a second top-level window.
//
// It used to be a WS_OVERLAPPEDWINDOW that WindowManager converted into a
// topmost WS_POPUP and re-positioned over the game's client rect every frame.
// That is a second window in every sense that matters: its own taskbar
// presence to suppress, its own activation to dodge, its own Z-order to keep
// winning, and screen-space glue that only holds while the render thread is
// running -- dragging the game's title bar enters a modal loop that stops it,
// and the path-traced output stays where the game window used to be.
//
// A child has none of that. The window manager moves it, shows it, hides it
// and destroys it with the parent; it is clipped to the parent's client area;
// it cannot be activated, cannot appear in the taskbar, and has no place in
// the top-level Z order. Only its SIZE can drift, when the game's client area
// changes, which WindowManager::Tick re-fits in parent client coordinates.
static HWND CreateRemixWindow(HWND parent, int width, int height) {
    HINSTANCE hInst = GetModuleHandleW(nullptr);

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = RemixOutputWindowProc;
    wc.hInstance = hInst;
    wc.lpszClassName = L"FO4RemixWindow";
    RegisterClassExW(&wc);

    // Size to the parent's client area. The width/height the caller derived
    // from the swapchain are the fallback for a parent that has no client
    // rect yet.
    int w = width, h = height;
    RECT parentClient = {};
    if (parent && GetClientRect(parent, &parentClient)) {
        const int pw = parentClient.right - parentClient.left;
        const int ph = parentClient.bottom - parentClient.top;
        if (pw > 0 && ph > 0) { w = pw; h = ph; }
    }

    HWND hwnd = CreateWindowExW(
        WS_EX_NOPARENTNOTIFY,
        wc.lpszClassName,
        L"Fallout 4 - RTX Remix",
        WS_CHILD | WS_CLIPSIBLINGS,
        0, 0, w, h,
        parent, nullptr, hInst, nullptr);

    return hwnd;
}

// Loads the runtime and initializes it with the newest API version it accepts.
// A runtime rejects a newer minor with INCOMPATIBLE_VERSION before it writes
// anything, so the versions are tried from the header's down: each older 1.x
// minor, then 0.1000.1, the version Remix Plus runtimes from before the 1.x
// line accept (their interface table is the 1.0 table). The slots that the
// accepted version does not know stay null.
static remixapi_ErrorCode LoadAndInitializeNewestVersion(uint64_t* outVersion) {
    PFN_remixapi_InitializeLibrary initializeLibrary = nullptr;
    PlantLook::Apply();  // before Remix looks at its mods
    remixapi_ErrorCode status = remixapi_lib_loadRemixDll(L"d3d9.dll", &g_remixDll, &initializeLibrary);
    if (status != REMIXAPI_ERROR_CODE_SUCCESS) return status;

    uint64_t versions[REMIXAPI_VERSION_MINOR + 2] = {};
    uint32_t versionCount = 0;
    for (int minor = REMIXAPI_VERSION_MINOR; minor >= 0; --minor) {
        versions[versionCount++] = REMIXAPI_VERSION_MAKE(REMIXAPI_VERSION_MAJOR, (uint64_t)minor,
                                                         minor == REMIXAPI_VERSION_MINOR ? REMIXAPI_VERSION_PATCH : 0);
    }
    versions[versionCount++] = REMIXAPI_VERSION_MAKE(0, 1000, 1);

    for (uint32_t i = 0; i < versionCount; ++i) {
        g_remixInterface = {};
        status = remixapi_lib_initializeWithVersion(initializeLibrary, versions[i], &g_remixInterface);
        if (status == REMIXAPI_ERROR_CODE_SUCCESS) {
            *outVersion = versions[i];
            return status;
        }
        if (status != REMIXAPI_ERROR_CODE_INCOMPATIBLE_VERSION) break;
    }
    FreeLibrary(g_remixDll);
    g_remixDll = nullptr;
    g_remixInterface = {};
    return status;
}

static void LogApiVersion(const char* what, uint64_t v) {
    _MESSAGE("FO4RemixPlugin: [RemixApi] %s %u.%u.%u", what,
             (unsigned)REMIXAPI_VERSION_GET_MAJOR(v), (unsigned)REMIXAPI_VERSION_GET_MINOR(v),
             (unsigned)REMIXAPI_VERSION_GET_PATCH(v));
}

// Detection for the v-next static mesh path (design R3): an accepted 1.2+
// version, the slots it needs, the root struct on CreateMeshFromBuffers, and
// every format the engine layout uses. Any miss keeps the CreateMesh path.
static bool DetectVNextMeshes() {
    const remixapi_Interface& i = g_remixInterface;
    if (REMIXAPI_VERSION_GET_MAJOR(g_acceptedApiVersion) != 1 ||
        REMIXAPI_VERSION_GET_MINOR(g_acceptedApiVersion) < 2) {
        _MESSAGE("FO4RemixPlugin: [VNext] meshes from buffers: off (API version before 1.2)");
        return false;
    }
    if (!i.QueryStructSupport || !i.QueryFormatSupport || !i.CreateBufferFromData ||
        !i.ReleaseBuffer || !i.CreateMeshFromBuffers) {
        _MESSAGE("FO4RemixPlugin: [VNext] meshes from buffers: off (slots missing: query=%d formats=%d "
                 "data=%d release=%d mesh=%d)",
                 i.QueryStructSupport != nullptr, i.QueryFormatSupport != nullptr,
                 i.CreateBufferFromData != nullptr, i.ReleaseBuffer != nullptr,
                 i.CreateMeshFromBuffers != nullptr);
        return false;
    }
    uint32_t revision = 0;
    if (i.QueryStructSupport(REMIXAPI_FUNCTION_CREATE_MESH_FROM_BUFFERS, REMIXAPI_STRUCT_TYPE_MESH_DESC_INFO,
                             &revision) != REMIXAPI_ERROR_CODE_SUCCESS || revision < 1) {
        _MESSAGE("FO4RemixPlugin: [VNext] meshes from buffers: off (MeshDescInfo revision %u)", revision);
        return false;
    }
    struct FormatUse { uint32_t use; uint32_t format; const char* name; };
    const FormatUse needed[] = {
        { REMIXAPI_FORMAT_USE_VERTEX_BASE + REMIXAPI_VERTEX_SEMANTIC_POSITION,
          RemixAPI::VkValue::kR16G16B16A16Sfloat, "position half4" },
        { REMIXAPI_FORMAT_USE_VERTEX_BASE + REMIXAPI_VERTEX_SEMANTIC_POSITION,
          RemixAPI::VkValue::kR32G32B32Sfloat, "position float3" },
        { REMIXAPI_FORMAT_USE_VERTEX_BASE + REMIXAPI_VERTEX_SEMANTIC_NORMAL,
          RemixAPI::VkValue::kR8G8B8A8Unorm, "normal unorm8x4" },
        { REMIXAPI_FORMAT_USE_VERTEX_BASE + REMIXAPI_VERTEX_SEMANTIC_TEXCOORD0,
          RemixAPI::VkValue::kR16G16Sfloat, "texcoord half2" },
        { REMIXAPI_FORMAT_USE_VERTEX_BASE + REMIXAPI_VERTEX_SEMANTIC_COLOR0,
          RemixAPI::VkValue::kR8G8B8A8Unorm, "color unorm8x4" },
        { REMIXAPI_FORMAT_USE_INDEX, RemixAPI::VkValue::kIndexUint16, "index uint16" },
        { REMIXAPI_FORMAT_USE_INDEX, RemixAPI::VkValue::kIndexUint32, "index uint32" },
    };
    for (const FormatUse& f : needed) {
        remixapi_Bool supported = 0;
        if (i.QueryFormatSupport(f.use, f.format, &supported) != REMIXAPI_ERROR_CODE_SUCCESS || !supported) {
            _MESSAGE("FO4RemixPlugin: [VNext] meshes from buffers: off (format %s not supported)", f.name);
            return false;
        }
    }
    _MESSAGE("FO4RemixPlugin: [VNext] meshes from buffers: available (VNextMeshes=%d)",
             g_config.vnextMeshes ? 1 : 0);
    return true;
}

// Detection for textures as the engine stores them (design 7.3 and 7.5): an
// accepted 1.6+ version (the first that forwards remixapi_TextureInfoHostImportEXT
// and answers REMIXAPI_FORMAT_USE_TEXTURE), the slots, and the answer for each
// BC format the plugin would hand over. Formats the runtime refuses keep the
// CPU decode. The material description and instance tint revisions are logged
// for reference. The material mapping and the made albedo's description
// (API 1.7) let the runtime make the albedos of palette, luminance-alpha and
// floor bakes on the GPU (the research notes, section 3).
static bool DetectVNextTextures() {
    const remixapi_Interface& i = g_remixInterface;
    for (TextureFormatAnswer& f : g_textureFormats) f.supported = false;
    g_mappingRevision = 0;
    g_mappingAlbedoRevision = 0;
    if (REMIXAPI_VERSION_GET_MAJOR(g_acceptedApiVersion) != 1 ||
        REMIXAPI_VERSION_GET_MINOR(g_acceptedApiVersion) < 6) {
        _MESSAGE("FO4RemixPlugin: [VNext] textures as stored: off (API version before 1.6)");
        return false;
    }
    if (!i.QueryFormatSupport || !i.QueryStructSupport || !i.CreateTexture) {
        _MESSAGE("FO4RemixPlugin: [VNext] textures as stored: off (slots missing: formats=%d query=%d "
                 "texture=%d)",
                 i.QueryFormatSupport != nullptr, i.QueryStructSupport != nullptr, i.CreateTexture != nullptr);
        return false;
    }
    char list[128] = "";
    size_t used = 0;
    for (TextureFormatAnswer& f : g_textureFormats) {
        remixapi_Bool supported = 0;
        if (i.QueryFormatSupport(REMIXAPI_FORMAT_USE_TEXTURE, f.vkFormat, &supported) !=
            REMIXAPI_ERROR_CODE_SUCCESS) {
            _MESSAGE("FO4RemixPlugin: [VNext] textures as stored: off (REMIXAPI_FORMAT_USE_TEXTURE refused)");
            for (TextureFormatAnswer& g : g_textureFormats) g.supported = false;
            return false;
        }
        f.supported = supported != 0;
        if (used < sizeof(list)) {
            const int n = snprintf(list + used, sizeof(list) - used, "%s%u=%d", used ? " " : "",
                                   f.vkFormat, f.supported ? 1 : 0);
            if (n > 0) used += (size_t)n;
        }
    }
    uint32_t mappingRevision = 0, albedoRevision = 0, tintRevision = 0;
    if (i.QueryStructSupport(REMIXAPI_FUNCTION_CREATE_MATERIAL, REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_MAPPING_EXT,
                             &mappingRevision) != REMIXAPI_ERROR_CODE_SUCCESS) {
        mappingRevision = 0;
    }
    if (i.QueryStructSupport(REMIXAPI_FUNCTION_CREATE_MATERIAL, REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_MAPPING_ALBEDO_EXT,
                             &albedoRevision) != REMIXAPI_ERROR_CODE_SUCCESS) {
        albedoRevision = 0;
    }
    g_mappingRevision = mappingRevision;
    g_mappingAlbedoRevision = albedoRevision;
    if (i.QueryStructSupport(REMIXAPI_FUNCTION_DESCRIBE_INSTANCES, REMIXAPI_STRUCT_TYPE_INSTANCE_TINT_EXT,
                             &tintRevision) != REMIXAPI_ERROR_CODE_SUCCESS) {
        tintRevision = 0;
    }
    _MESSAGE("FO4RemixPlugin: [VNext] textures as stored: available (VNextTextures=%d; VkFormat=supported: %s; "
             "material mapping rev %u, made albedo rev %u -> mapped albedos %s%s; instance tint rev %u, not used)",
             g_config.vnextTextures ? 1 : 0, list, mappingRevision, albedoRevision,
             mappingRevision >= 1 && albedoRevision >= 1 ? "on" : "off",
             mappingRevision >= 2 && albedoRevision >= 1 ? " with max(R,G,B) alpha" : "", tintRevision);
    return true;
}

uint64_t RemixAPI::AcceptedApiVersion() { return g_initialized ? g_acceptedApiVersion : 0; }

bool RemixAPI::RuntimeHasVNextMeshes() { return g_initialized && g_vnextMeshes; }

bool RemixAPI::UseVNextMeshes() { return RuntimeHasVNextMeshes() && g_config.vnextMeshes; }

bool RemixAPI::RuntimeHasVNextTextures() { return g_initialized && g_vnextTextures; }

bool RemixAPI::UseVNextTextures() { return RuntimeHasVNextTextures() && g_config.vnextTextures; }

bool RemixAPI::SupportsMappedAlbedo() {
    return RuntimeHasVNextTextures() && g_mappingRevision >= 1 && g_mappingAlbedoRevision >= 1;
}

bool RemixAPI::SupportsMappedMaxRgbAlpha() { return SupportsMappedAlbedo() && g_mappingRevision >= 2; }

bool RemixAPI::SupportsMappedPaletteBands() { return SupportsMappedAlbedo() && g_mappingAlbedoRevision >= 2; }

bool RemixAPI::SupportsSkyLitParticles() {
    static int s_version = -1;
    if (s_version < 0) {
        if (!g_initialized || !g_remixDll) return false;
        using PFN = uint32_t(REMIXAPI_PTR*)(void);
        const PFN get = reinterpret_cast<PFN>(GetProcAddress(g_remixDll, "remixapi_GetSkyLitParticleMaterialVersion"));
        s_version = get ? (int)get() : 0;
        _MESSAGE("FO4RemixPlugin: [Effects] sky-lit particle materials: runtime version %d%s", s_version,
                 s_version >= 1 ? "" : " -- outdoor smoke is lit without the sky");
    }
    return s_version >= 1;
}

bool RemixAPI::SupportsTextureVkFormat(uint32_t vkFormat) {
    if (!RuntimeHasVNextTextures()) return false;
    for (const TextureFormatAnswer& f : g_textureFormats) {
        if (f.vkFormat == vkFormat) return f.supported;
    }
    return false;
}

bool RemixAPI::Initialize(HWND gameWindow, uint32_t width, uint32_t height, void* nativeDevice) {
    if (g_initialized) return true;

    remixapi_ErrorCode status = LoadAndInitializeNewestVersion(&g_acceptedApiVersion);

    if (status != REMIXAPI_ERROR_CODE_SUCCESS) {
        _MESSAGE("FO4RemixPlugin: loading and initializing the Remix library failed (error %d)", status);
        Report::FaultReport::RuntimeLoadFailed(static_cast<int>(status));
        g_acceptedApiVersion = 0;
        return false;
    }
    _MESSAGE("FO4RemixPlugin: Remix library loaded and initialized");
    LogApiVersion("header version", REMIXAPI_VERSION_MAKE(REMIXAPI_VERSION_MAJOR, REMIXAPI_VERSION_MINOR,
                                                          REMIXAPI_VERSION_PATCH));
    LogApiVersion("runtime accepted version", g_acceptedApiVersion);
    g_vnextMeshes = DetectVNextMeshes();
    g_vnextTextures = DetectVNextTextures();
    g_prepareTexture = reinterpret_cast<PFN_remixapi_PrepareD3D11Texture>(
        GetProcAddress(g_remixDll, "remixapi_PrepareD3D11Texture"));
    g_prepareTextureEx = reinterpret_cast<PFN_remixapi_PrepareD3D11TextureEx>(
        GetProcAddress(g_remixDll, "remixapi_PrepareD3D11TextureEx"));
    g_importTexture = reinterpret_cast<PFN_remixapi_ImportD3D11Texture>(
        GetProcAddress(g_remixDll, "remixapi_ImportD3D11Texture"));
    g_releaseTexture = reinterpret_cast<PFN_remixapi_ReleaseD3D11Texture>(
        GetProcAddress(g_remixDll, "remixapi_ReleaseD3D11Texture"));
    g_importTextureEx = reinterpret_cast<PFN_remixapi_ImportD3D11TextureEx>(
        GetProcAddress(g_remixDll, "remixapi_ImportD3D11TextureEx"));
    g_replaceTextureEx = reinterpret_cast<PFN_remixapi_ReplaceD3D11TextureEx>(
        GetProcAddress(g_remixDll, "remixapi_ReplaceD3D11TextureEx"));
    _MESSAGE("FO4RemixPlugin: [GpuImport] D3D11 import exports=%d encodings=%d materialMaps=%d "
             "replaceInPlace=%d (InPlaceTextureUpgrade=%d)",
             g_prepareTexture && g_importTexture && g_releaseTexture,
             g_importTextureEx != nullptr, g_config.gpuImportMaterialMaps ? 1 : 0,
             g_replaceTextureEx != nullptr, g_config.inPlaceTextureUpgrade ? 1 : 0);
    {
        auto getVersion = reinterpret_cast<PFN_remixapi_GetSpecGlossMaterialVersion>(
            GetProcAddress(g_remixDll, "remixapi_GetSpecGlossMaterialVersion"));
        g_specGlossMaterialVersion = getVersion ? getVersion() : 0;
        _MESSAGE("FO4RemixPlugin: [Materials] runtime spec/gloss material version=%u (SpecGlossNative=%d)",
                 g_specGlossMaterialVersion, g_config.specGlossNative ? 1 : 0);
    }
    {
        auto getVersion = reinterpret_cast<PFN_remixapi_GetMaterialAlbedoTintVersion>(
            GetProcAddress(g_remixDll, "remixapi_GetMaterialAlbedoTintVersion"));
        g_albedoTintMaterialVersion = getVersion ? getVersion() : 0;
        _MESSAGE("FO4RemixPlugin: [Materials] runtime albedo tint material version=%u (GpuTint=%d)",
                 g_albedoTintMaterialVersion, g_config.gpuTint ? 1 : 0);
    }
    {
        uint32_t revision = 0;
        if (!g_remixInterface.QueryStructSupport ||
            g_remixInterface.QueryStructSupport(REMIXAPI_FUNCTION_CREATE_MATERIAL,
                static_cast<remixapi_StructType>(kStructTypeMaterialInfoDielectricSpecularEXT), &revision) !=
                REMIXAPI_ERROR_CODE_SUCCESS) {
            revision = 0;
        }
        g_dielectricSpecularRevision = revision;
        _MESSAGE("FO4RemixPlugin: [Materials] runtime dielectric specular revision=%u (DielectricSpecular=%d scale=%.3f)",
                 revision, g_config.dielectricSpecular ? 1 : 0, g_config.dielectricSpecularScale);
    }
    {
        uint32_t revision = 0;
        if (!g_remixInterface.QueryStructSupport ||
            g_remixInterface.QueryStructSupport(REMIXAPI_FUNCTION_CREATE_MATERIAL,
                static_cast<remixapi_StructType>(kStructTypeMaterialInfoSpecularOcclusionEXT), &revision) !=
                REMIXAPI_ERROR_CODE_SUCCESS) {
            revision = 0;
        }
        g_specularOcclusionRevision = revision;
        _MESSAGE("FO4RemixPlugin: [Materials] runtime specular occlusion revision=%u (SpecularOcclusion=%d "
                 "terrain=%.2f foliage=%.2f other=%.2f)",
                 revision, g_config.specularOcclusion ? 1 : 0, g_config.specularOcclusionTerrain,
                 g_config.specularOcclusionFoliage, g_config.specularOcclusionOther);
    }
    {
        uint32_t revision = 0;
        if (!g_remixInterface.QueryStructSupport ||
            g_remixInterface.QueryStructSupport(REMIXAPI_FUNCTION_CREATE_MATERIAL,
                static_cast<remixapi_StructType>(kStructTypeMaterialInfoOpenPbrEXT), &revision) !=
                REMIXAPI_ERROR_CODE_SUCCESS) {
            revision = 0;
        }
        g_openPbrRevision = revision;
        _MESSAGE("FO4RemixPlugin: [Materials] runtime OpenPBR revision=%u (MaterialTable=%d: %s)",
                 revision, g_config.materialTable ? 1 : 0,
                 revision >= 5 ? "coat, fuzz, coat ramp, metal tint, film IOR" :
                 revision == 4 ? "coat, fuzz, coat ramp" :
                 revision == 3 ? "coat, fuzz (no coat ramp: coat.noramp values)" :
                 revision == 2 ? "coat only" :
                 revision == 1 ? "opt-in and specular only" : "not supported, nothing sent");
    }
    {
        uint32_t revision = 0;
        if (!g_remixInterface.QueryStructSupport ||
            g_remixInterface.QueryStructSupport(REMIXAPI_FUNCTION_CREATE_MATERIAL,
                REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_TRANSLUCENT_ANIMATED_NORMAL_EXT, &revision) !=
                REMIXAPI_ERROR_CODE_SUCCESS) {
            revision = 0;
        }
        g_waterWavesRevision = revision;
        _MESSAGE("FO4RemixPlugin: [Water] runtime water waves revision=%u (CalmWaves=%d: %s)", revision,
                 g_config.waterCalmWaves ? 1 : 0,
                 revision >= 1 ? "strength and drift per water" : "not supported, the game's wave pictures stay");
    }
    {
        // [Foliage] WindAnimation / WindGrass: nothing is sent unless the
        // runtime reports the struct (revision 1 trees, 2 grass).
        uint32_t revision = 0;
        if (!g_remixInterface.QueryStructSupport ||
            g_remixInterface.QueryStructSupport(REMIXAPI_FUNCTION_DRAW_INSTANCE,
                static_cast<remixapi_StructType>(FoliageWind::kStructType), &revision) !=
                REMIXAPI_ERROR_CODE_SUCCESS) {
            revision = 0;
        }
        g_instanceWindRevision = revision;
        _MESSAGE("FO4RemixPlugin: [WindAnim] runtime instance wind revision=%u (WindAnimation=%d WindGrass=%d: %s)",
                 revision, g_config.windAnimation ? 1 : 0, g_config.windGrass ? 1 : 0,
                 revision >= 2 ? "trees and grass" : revision == 1 ? "trees only" : "not supported, nothing sent");
    }
    {
        auto getVersion = reinterpret_cast<PFN_remixapi_GetInstanceMaterialOverrideVersion>(
            GetProcAddress(g_remixDll, "remixapi_GetInstanceMaterialOverrideVersion"));
        g_instanceMaterialOverrideVersion = getVersion ? getVersion() : 0;
        _MESSAGE("FO4RemixPlugin: [Materials] runtime instance material override version=%u "
                 "(PerInstanceMaterial=%d)",
                 g_instanceMaterialOverrideVersion, g_config.perInstanceMaterial ? 1 : 0);
    }
    g_getMemoryPressure = reinterpret_cast<PFN_remixapi_GetMemoryPressure>(
        GetProcAddress(g_remixDll, "remixapi_GetMemoryPressure"));
    g_drawParticleBatch = reinterpret_cast<PFN_remixapi_DrawParticleBatch>(
        GetProcAddress(g_remixDll, "remixapi_DrawParticleBatch"));
    _MESSAGE("FO4RemixPlugin: [Effects] runtime particle batches export=%d (RasterSmoke=%d%s)",
             g_drawParticleBatch != nullptr, g_config.effectsRasterSmoke ? 1 : 0,
             g_drawParticleBatch ? "" : ": smoke and dust stay path traced");
    {
        // [Effects] SmokeInReflections: a traced copy only secondary rays see.
        // Nothing is sent unless the runtime reports the struct (an older one
        // would show the copy to camera rays too, next to the raster one).
        uint32_t revision = 0;
        if (!g_remixInterface.QueryStructSupport ||
            g_remixInterface.QueryStructSupport(REMIXAPI_FUNCTION_DRAW_INSTANCE,
                REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_RAY_VISIBILITY_EXT, &revision) !=
                REMIXAPI_ERROR_CODE_SUCCESS) {
            revision = 0;
        }
        g_instanceRayVisibilityRevision = revision;
        const bool usable = revision >= 1 && g_drawParticleBatch != nullptr;
        _MESSAGE("FO4RemixPlugin: [Effects] runtime secondary-rays-only instances revision=%u "
                 "(SmokeInReflections=%d RasterSmoke=%d: %s)",
                 revision, g_config.effectsSmokeInReflections ? 1 : 0, g_config.effectsRasterSmoke ? 1 : 0,
                 usable ? "raster smoke also traced for reflections when both are on"
                        : "not supported, raster smoke stays out of reflections");
        revision = 0;
        if (!g_remixInterface.QueryStructSupport ||
            g_remixInterface.QueryStructSupport(REMIXAPI_FUNCTION_DRAW_INSTANCE,
                REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_SOFT_EDGE_EXT, &revision) != REMIXAPI_ERROR_CODE_SUCCESS) {
            revision = 0;
        }
        g_instanceSoftEdgeRevision = revision;
        _MESSAGE("FO4RemixPlugin: [Effects] mist fades out over the game's own distance: %s (SoftDepth=%d)",
                 revision >= 1 ? "yes" : "no, needs a newer runtime", g_config.effectsSoftDepth ? 1 : 0);
    }
    _MESSAGE("FO4RemixPlugin: [MemPressure] runtime memory pressure export=%d (RespondToMemoryPressure=%d)",
             g_getMemoryPressure != nullptr, g_config.respondToMemoryPressure ? 1 : 0);

    g_retained.create = reinterpret_cast<PFN_remixapi_CreateRetainedInstance>(
        GetProcAddress(g_remixDll, "remixapi_CreateRetainedInstance"));
    g_retained.update = reinterpret_cast<PFN_remixapi_UpdateRetainedInstance>(
        GetProcAddress(g_remixDll, "remixapi_UpdateRetainedInstance"));
    g_retained.updateMany = reinterpret_cast<PFN_remixapi_UpdateRetainedInstances>(
        GetProcAddress(g_remixDll, "remixapi_UpdateRetainedInstances"));
    g_retained.destroyMany = reinterpret_cast<PFN_remixapi_DestroyRetainedInstances>(
        GetProcAddress(g_remixDll, "remixapi_DestroyRetainedInstances"));
    g_retained.draw = reinterpret_cast<PFN_remixapi_DrawRetainedInstances>(
        GetProcAddress(g_remixDll, "remixapi_DrawRetainedInstances"));
    g_retainedSupported = g_retained.create && g_retained.update &&
        g_retained.updateMany && g_retained.destroyMany && g_retained.draw;
    _MESSAGE("FO4RemixPlugin: [Retained] retained-instance exports=%d",
             g_retainedSupported ? 1 : 0);

    if (nativeDevice) {
        auto registerDevice = reinterpret_cast<PFN_remixapi_RegisterD3D11Device>(
            GetProcAddress(g_remixDll, "remixapi_RegisterD3D11Device"));
        g_renderD3D11 = reinterpret_cast<PFN_remixapi_RenderD3D11>(
            GetProcAddress(g_remixDll, "remixapi_RenderD3D11"));
        if (!registerDevice || !g_renderD3D11 ||
            registerDevice(nativeDevice) != REMIXAPI_ERROR_CODE_SUCCESS) {
            _MESSAGE("FO4RemixPlugin: [NativeD3D11] registration failed; keeping native raster output");
            FreeLibrary(g_remixDll);
            g_remixDll = nullptr;
            g_renderD3D11 = nullptr;
            return false;
        }
        g_nativeD3D11 = true;
        g_initialized = true;
        g_drawScreenOverlayD3D11 = reinterpret_cast<PFN_remixapi_DrawScreenOverlayD3D11>(
            GetProcAddress(g_remixDll, "remixapi_DrawScreenOverlayD3D11"));
        g_drawScreenOverlayD3D11Ex = reinterpret_cast<PFN_remixapi_DrawScreenOverlayD3D11Ex>(
            GetProcAddress(g_remixDll, "remixapi_DrawScreenOverlayD3D11Ex"));
        _MESSAGE("FO4RemixPlugin: [GpuHud] DrawScreenOverlayD3D11 export=%d Ex(alpha cutoff)=%d (GpuHudOverlay=%d)",
                 g_drawScreenOverlayD3D11 != nullptr, g_drawScreenOverlayD3D11Ex != nullptr,
                 g_config.gpuHudOverlay ? 1 : 0);
        WrapRemixApiForPerfLog();
        _MESSAGE("FO4RemixPlugin: [NativeD3D11] game device registered; no D3D9 device or child window");
        HostSettings::Register(g_remixDll);
        return true;
    }

    // Child of the game window, filling its client area (see CreateRemixWindow).
    g_remixWindow = CreateRemixWindow(gameWindow, width, height);
    if (!g_remixWindow) {
        _MESSAGE("FO4RemixPlugin: ERROR - Failed to create Remix window");
        FreeLibrary(g_remixDll);
        g_remixDll = nullptr;
        return false;
    }
    _MESSAGE("FO4RemixPlugin: Remix window created (HWND=%p, gameHwnd=%p)",
             g_remixWindow, gameWindow);

    // Preferred path: explicitly create + register a D3D9 device through Remix's
    // dxvk extension. This skips Startup()'s default-init flow that spawns the
    // dev-menu overlay window -- whose RegisterRawInputDevices(keyboard, mouse)
    // would otherwise replace the game's own raw-input registrations (Win32
    // last-call-wins) and kill in-game input. Falls back to Startup() if the
    // dxvk extension isn't available or any setup step fails.
    bool deviceRegistered = false;
    if (g_remixInterface.dxvk_CreateD3D9) {
        status = g_remixInterface.dxvk_CreateD3D9(FALSE, &g_d3d9);
        if (status == REMIXAPI_ERROR_CODE_SUCCESS && g_d3d9) {
            D3DPRESENT_PARAMETERS pp = {};
            pp.BackBufferWidth = width;
            pp.BackBufferHeight = height;
            pp.BackBufferFormat = D3DFMT_A8R8G8B8;
            pp.BackBufferCount = 1;
            pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
            pp.hDeviceWindow = g_remixWindow;
            pp.Windowed = TRUE;
            pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;

            // D3DCREATE_MULTITHREADED is LOAD-BEARING (2026-07-12): dxvk's
            // D3D9DeviceLock -- the lock remixapi_Present holds across its
            // flush and fork_hooks::createTexture takes around its EmitCs --
            // compiles to a NO-OP without this flag. With it absent, a
            // game-thread create could interleave with the Remix thread's
            // Present flush mid CS-chunk swap (m_csChunk momentarily null:
            // the AV at dxvk_cs.h:171 that killed four sessions tonight).
            HRESULT hr = g_d3d9->CreateDeviceEx(
                D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, g_remixWindow,
                D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_MULTITHREADED,
                &pp, nullptr, &g_d3d9Device);

            if (SUCCEEDED(hr) && g_d3d9Device) {
                status = g_remixInterface.dxvk_RegisterD3D9Device(g_d3d9Device);
                if (status == REMIXAPI_ERROR_CODE_SUCCESS) {
                    _MESSAGE("FO4RemixPlugin: D3D9 device explicitly created and registered (Startup() bypassed)");
                    deviceRegistered = true;
                } else {
                    _MESSAGE("FO4RemixPlugin: dxvk_RegisterD3D9Device failed (error %d) -- falling back to Startup()", status);
                    g_d3d9Device->Release(); g_d3d9Device = nullptr;
                    g_d3d9->Release();       g_d3d9       = nullptr;
                }
            } else {
                _MESSAGE("FO4RemixPlugin: CreateDeviceEx failed (HRESULT=0x%08X) -- falling back to Startup()", (unsigned)hr);
                if (g_d3d9) { g_d3d9->Release(); g_d3d9 = nullptr; }
            }
        } else {
            _MESSAGE("FO4RemixPlugin: dxvk_CreateD3D9 failed (error %d) -- falling back to Startup()", status);
        }
    } else {
        _MESSAGE("FO4RemixPlugin: dxvk_CreateD3D9 not present in this runtime -- falling back to Startup()");
    }

    if (!deviceRegistered) {
        remixapi_StartupInfo startupInfo = {};
        startupInfo.sType = REMIXAPI_STRUCT_TYPE_STARTUP_INFO;
        startupInfo.hwnd = g_remixWindow;
        startupInfo.disableSrgbConversionForOutput = 0;
        startupInfo.forceNoVkSwapchain = 0;
        startupInfo.editorModeEnabled = 0;

        status = g_remixInterface.Startup(&startupInfo);
        if (status != REMIXAPI_ERROR_CODE_SUCCESS) {
            _MESSAGE("FO4RemixPlugin: Startup failed (error %d)", status);
            DestroyWindow(g_remixWindow);
            g_remixWindow = nullptr;
            FreeLibrary(g_remixDll);
            g_remixDll = nullptr;
            return false;
        }
    }
    _MESSAGE("FO4RemixPlugin: Remix Startup complete (%s)",
             deviceRegistered ? "via dxvk_RegisterD3D9Device" : "via Startup()");

    g_initialized = true;
    HostSettings::Register(g_remixDll);
    return true;
}

void RemixAPI::Shutdown() {
    if (!g_initialized) return;

    // Stop window callbacks from reaching the registered D3D9 device while
    // Shutdown destroys it. This child and its original proc belong to us.
    if (g_remixWindow && IsWindow(g_remixWindow)) {
        SetWindowLongPtrW(g_remixWindow, GWLP_WNDPROC,
                         reinterpret_cast<LONG_PTR>(RemixOutputWindowProc));
    }

    // Host-settings entry points live in the DLL freed below.
    HostSettings::Shutdown();

    if (g_remixInterface.Shutdown) {
        g_remixInterface.Shutdown();
        // The runtime drains registered D3D9 reference counts during Shutdown.
        g_d3d9Device = nullptr;
        g_d3d9 = nullptr;
    }
    if (g_d3d9Device) { g_d3d9Device->Release(); g_d3d9Device = nullptr; }
    if (g_d3d9)       { g_d3d9->Release();       g_d3d9       = nullptr; }
    if (g_remixWindow) {
        DestroyWindow(g_remixWindow);
        g_remixWindow = nullptr;
    }
    if (g_remixDll) {
        FreeLibrary(g_remixDll);
        g_remixDll = nullptr;
    }
    g_initialized = false;
    g_nativeD3D11 = false;
    g_renderD3D11 = nullptr;
    g_drawScreenOverlayD3D11 = nullptr;
    g_retained = {};
    g_retainedSupported = false;
    g_importTextureEx = nullptr;
    g_drawParticleBatch = nullptr;
    g_instanceRayVisibilityRevision = 0;
    g_instanceSoftEdgeRevision = 0;
    g_acceptedApiVersion = 0;
    g_vnextMeshes = false;
    g_vnextTextures = false;
    g_mappingRevision = 0;
    g_mappingAlbedoRevision = 0;
}

remixapi_Interface* RemixAPI::GetInterface() {
    return g_initialized ? &g_remixInterface : nullptr;
}

HWND RemixAPI::GetRemixWindow() {
    return g_initialized ? g_remixWindow : nullptr;
}

bool RemixAPI::IsInitialized() {
    return g_initialized;
}

void RemixAPI::RestoreLegacyKeyboardInput() {
    if (!g_config.restoreLegacyInput) return;

    static bool s_done = false;
    if (s_done) return;

    RAWINPUTDEVICE rid = {};
    rid.usUsagePage = 0x01;     // Generic Desktop
    rid.usUsage     = 0x06;     // Keyboard
    rid.dwFlags     = RIDEV_REMOVE;
    rid.hwndTarget  = nullptr;  // Required to be NULL when RIDEV_REMOVE is set

    if (RegisterRawInputDevices(&rid, 1, sizeof(RAWINPUTDEVICE))) {
        _MESSAGE("FO4RemixPlugin: Restored legacy keyboard input (Remix dev-menu hotkeys disabled)");
        s_done = true;
    }
    // If it returns FALSE the registration may not be in place yet; leave
    // s_done=false so the next call retries. Caller (present hook) is
    // expected to invoke this on a delayed cadence (~2s) until it sticks.
}

void RemixAPI::RebindRawInputToGameWindow(HWND gameWindow) {
    if (!gameWindow) return;

    // Re-register every call (idempotent + cheap, microseconds). Multiple
    // actors in the runtime register raw input at different times -- the
    // overlay window thread spawns separately from Remix Startup and runs
    // its own RegisterRawInputDevices(RIDEV_INPUTSINK) on the overlay HWND.
    // A one-shot rebind here loses to whichever actor registers last.
    // Re-registering on every Present guarantees we eventually win and stay
    // won (no runtime code re-registers in a loop).
    RAWINPUTDEVICE rid[2] = {};
    // Keyboard
    rid[0].usUsagePage = 0x01;
    rid[0].usUsage     = 0x06;
    rid[0].dwFlags     = 0;
    rid[0].hwndTarget  = gameWindow;
    // Mouse
    rid[1].usUsagePage = 0x01;
    rid[1].usUsage     = 0x02;
    rid[1].dwFlags     = 0;
    rid[1].hwndTarget  = gameWindow;

    BOOL ok = RegisterRawInputDevices(rid, 2, sizeof(RAWINPUTDEVICE));

    // Throttled logging: first success, then any change in success/error state.
    static bool s_loggedSuccess = false;
    static DWORD s_lastErr = 0;
    if (ok) {
        if (!s_loggedSuccess) {
            _MESSAGE("FO4RemixPlugin: Re-bound raw input (kbd+mouse) to game HWND %p", gameWindow);
            s_loggedSuccess = true;
            s_lastErr = 0;
        }
    } else {
        DWORD err = GetLastError();
        if (err != s_lastErr) {
            _MESSAGE("FO4RemixPlugin: RebindRawInputToGameWindow failed (GetLastError=%lu)", err);
            s_lastErr = err;
        }
    }
}

bool RemixAPI::IsNativeD3D11() { return g_initialized && g_nativeD3D11; }

static std::atomic<bool> g_renderedFrame{false};

remixapi_ErrorCode RemixAPI::RenderD3D11(void* target, bool sceneReady) {
    const remixapi_ErrorCode r = g_renderD3D11 && g_initialized
        ? g_renderD3D11(target, sceneReady ? 1 : 0)
        : REMIXAPI_ERROR_CODE_NOT_INITIALIZED;
    if (sceneReady && r == REMIXAPI_ERROR_CODE_SUCCESS) {
        g_renderedFrame.store(true, std::memory_order_relaxed);
    }
    return r;
}

bool RemixAPI::ConsumeRenderedFrame() {
    return g_renderedFrame.exchange(false, std::memory_order_relaxed);
}
