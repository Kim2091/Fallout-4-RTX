#pragma once

#include "remix/remix_c.h"
#include "foliage_wind_math.h"  // remixapi_InstanceInfoWindEXT (API 1.15)
#include <cstddef>
#include <memory>

// remixapi_MaterialInfoDielectricSpecularEXT (Remix API 1.10). Defined here because
// the vendored remix_c.h predates it. A flat struct: the body from bodySize on is
// 24 bytes. The runtime reads it only while rtx.hostImport.enableMaterialDielectricSpecular
// is on.
constexpr uint32_t kStructTypeMaterialInfoDielectricSpecularEXT = 0x4E561008u;
// Revision 2: the F0 lights highlights only; sampled reflections use at most 0.04.
constexpr uint32_t kDielectricSpecularFlagDirectOnly = 1u;
struct MaterialInfoDielectricSpecularEXT {
    remixapi_StructType sType;
    void*               pNext;
    uint32_t            bodySize;
    uint32_t            revision;
    remixapi_Float3D    dielectricSpecular;
    uint32_t            flags;      // revision 2: kDielectricSpecularFlagDirectOnly

};

// remixapi_MaterialInfoSpecularOcclusionEXT (Remix API 1.11), defined here for
// the same reason. A flat struct: the body from bodySize on is 24 bytes. Zero
// fields mean 1. The runtime reads it only while rtx.specularOcclusion.enable is on.
constexpr uint32_t kStructTypeMaterialInfoSpecularOcclusionEXT = 0x4E561009u;
struct MaterialInfoSpecularOcclusionEXT {
    remixapi_StructType sType;
    void*               pNext;
    uint32_t            bodySize;
    uint32_t            revision;
    float               occlusionConstant;
    float               strength;
    uint32_t            flags;
    uint32_t            reserved;
};

// remixapi_MaterialInfoOpenPbrEXT (Remix API 1.12 to 1.14), defined here for the
// same reason, with the revision 5 layout. A flat struct: the body from bodySize
// on is 88 bytes for revisions 1 to 3, 112 for revision 4 (coat-weight sources:
// texture and roughness ramp) and 120 for revision 5 (thinFilmIor; with the
// specular flag, specularColor also tints the Fresnel of metals). The runtime
// reads a field group only with its flag and from a body that holds it, so the
// sender fills the struct once and sends the body size of the runtime's
// revision (MaterialLayers::FillOpenPbr, [Materials] MaterialTable).
constexpr uint32_t kStructTypeMaterialInfoOpenPbrEXT = 0x4E56100Au;
constexpr uint32_t kOpenPbrFlagUseNewBsdf = 1u;
constexpr uint32_t kOpenPbrFlagSpecular   = 2u;
constexpr uint32_t kOpenPbrFlagCoat       = 4u;
constexpr uint32_t kOpenPbrFlagFuzz       = 8u;
struct MaterialInfoOpenPbrEXT {
    remixapi_StructType sType;
    void*               pNext;
    uint32_t            bodySize;
    uint32_t            revision;
    uint32_t            flags;
    float               diffuseRoughness;
    float               specularWeight;
    remixapi_Float3D    specularColor;
    float               specularIor;
    float               coatWeight;
    remixapi_Float3D    coatColor;
    float               coatRoughness;
    float               coatIor;
    float               coatDarkening;
    float               fuzzWeight;
    remixapi_Float3D    fuzzColor;
    float               fuzzRoughness;
    uint32_t            reserved;
    // Revision 4.
    uint64_t            coatWeightTexture;
    uint32_t            coatWeightTextureChannel;
    float               coatRoughnessRampMin;
    float               coatRoughnessRampMax;
    uint32_t            reserved1;
    // Revision 5.
    float               thinFilmIor;
    uint32_t            reserved2;
};
static_assert(sizeof(MaterialInfoOpenPbrEXT) - offsetof(MaterialInfoOpenPbrEXT, bodySize) == 120,
              "OpenPBR revision 5 body");
static_assert(offsetof(MaterialInfoOpenPbrEXT, coatWeightTexture) - offsetof(MaterialInfoOpenPbrEXT, bodySize) == 88,
              "OpenPBR revision 1-3 body");
static_assert(offsetof(MaterialInfoOpenPbrEXT, thinFilmIor) - offsetof(MaterialInfoOpenPbrEXT, bodySize) == 112,
              "OpenPBR revision 4 body");

namespace RemixAPI {
    bool Initialize(HWND gameWindow, uint32_t width = 1280, uint32_t height = 720, void* nativeDevice = nullptr);
    void Shutdown();
    remixapi_Interface* GetInterface();
    bool IsInitialized();
    bool IsNativeD3D11();
    remixapi_ErrorCode RenderD3D11(void* target, bool sceneReady);
    // Whether a RenderD3D11 call with sceneReady succeeded since the last
    // call (i.e. Remix wrote this frame into the backbuffer). Resets.
    bool ConsumeRenderedFrame();

    // Retained instances: register a draw once, replay the table with one
    // call per frame, report changes in one batched call. Null when the
    // loaded runtime predates them.
    struct RetainedApi {
        PFN_remixapi_CreateRetainedInstance   create;
        PFN_remixapi_UpdateRetainedInstance   update;
        PFN_remixapi_UpdateRetainedInstances  updateMany;
        PFN_remixapi_DestroyRetainedInstances destroyMany;
        PFN_remixapi_DrawRetainedInstances    draw;
    };
    const RetainedApi* GetRetainedApi();

    bool SupportsD3D11Import();
    // The runtime can decode REMIXAPI_TEXTURE_ENCODING_* on import.
    bool SupportsD3D11ImportEncodings();
    // The runtime understands remixapi_MaterialInfoOpaqueSpecGlossEXT.
    bool SupportsSpecGlossMaterials();
    // Revision 2: remixapi_MaterialInfoOpaqueSpecRoughnessEXT (gloss scale +
    // per-texel roughness from the _s red channel).
    bool SupportsSpecRoughness();
    // The runtime understands remixapi_MaterialInfoOpaqueAlbedoTintEXT.
    bool SupportsMaterialAlbedoTint();
    // The runtime reads the dielectric F0 struct below (QueryStructSupport revision 1).
    bool SupportsDielectricSpecular();
    // Revision 2: the highlights-only flag.
    bool SupportsDielectricSpecularDirectOnly();
    bool SupportsSpecularOcclusion();
    // The MaterialInfoOpenPbrEXT revision the runtime reads (QueryStructSupport,
    // asked once at Initialize). 0 = none: the struct is not sent.
    uint32_t OpenPbrRevision();
    // The runtime takes wave strength, motion and second wave size per water material ([Water] CalmWaves).
    bool SupportsWaterWaves();
    // [Materials] SpecularFollowsMaterial is in effect: the plugin keeps
    // rtx.opaqueMaterial.grazingFollowsBaseReflectivity on.
    bool GrazingFollowsMaterialActive();
    // [Materials] SpecularOcclusion is in effect. It needs
    // GrazingFollowsMaterialActive(): the runtime forces the grazing option on
    // for every material while rtx.specularOcclusion.enable is on, so without
    // SpecularFollowsMaterial class "other" would change too.
    bool SpecularOcclusionActive();
    // The runtime understands remixapi_InstanceInfoMaterialOverrideEXT
    // ([Materials] PerInstanceMaterial).
    bool SupportsInstanceMaterialOverride();
    // remixapi_InstanceInfoWindEXT on DrawInstance (API 1.15): the revision the
    // runtime reports (0 = not supported). 1: trees ([Foliage] WindAnimation);
    // 2: grass too ([Foliage] WindGrass).
    uint32_t InstanceWindRevision();
    bool SupportsInstanceWind();
    bool SupportsInstanceWindGrass();
    // The runtime's VRAM budget state (remixapi_GetMemoryPressure, [Performance]
    // RespondToMemoryPressure). False when the export is missing or the call fails.
    bool SupportsMemoryPressure();
    bool GetMemoryPressure(remixapi_MemoryPressureInfo* out);
    // maxDimension > 0 asks the runtime to import only the mips whose longest
    // side fits (remixapi_PrepareD3D11TextureEx); ignored by a runtime without
    // that export (see SupportsD3D11ImportMipCap).
    bool SupportsD3D11ImportMipCap();
    std::shared_ptr<void> PrepareD3D11Texture(void* texture, uint32_t format,
                                              uint32_t maxDimension = 0);
    remixapi_ErrorCode ImportD3D11Texture(void* token, uint64_t hash, uint32_t encoding,
                                        remixapi_TextureHandle* handle);
    // The runtime can re-point an imported handle at a new D3D11 texture in
    // place (remixapi_ReplaceD3D11TextureEx). Remix thread only, like Import.
    bool SupportsD3D11TextureReplace();
    remixapi_ErrorCode ReplaceD3D11Texture(void* token, remixapi_TextureHandle handle,
                                           uint32_t encoding);

    // VkFormat / VkIndexType values of the engine vertex layout that the
    // v-next mesh path describes (remixapi_VertexAttribute::format), and the
    // texture formats remixapi_Format has no value for, which CreateTexture
    // takes through remixapi_TextureInfoHostImportEXT::vkFormat.
    namespace VkValue {
        constexpr uint32_t kR8G8B8A8Unorm      = 37;   // normals (scale 2, bias -1), colors
        constexpr uint32_t kR16G16Sfloat       = 83;   // texture coordinates
        constexpr uint32_t kR16G16B16A16Sfloat = 97;   // half-precision positions
        constexpr uint32_t kR32G32B32Sfloat    = 106;  // full-precision positions
        constexpr uint32_t kIndexUint16        = 0;
        constexpr uint32_t kIndexUint32        = 1;
        constexpr uint32_t kTriangleList       = 3;
        constexpr uint32_t kBc1RgbaUnorm       = 133;  // BC1 with its 1-bit alpha
        constexpr uint32_t kBc1RgbaSrgb        = 134;
        constexpr uint32_t kBc2Unorm           = 135;
        constexpr uint32_t kBc2Srgb            = 136;
        constexpr uint32_t kBc4Unorm           = 139;
    }

    // The API version the runtime accepted at Initialize (REMIXAPI_VERSION_MAKE
    // value): the header's 1.x version, an older 1.x minor, or 0.1000.1 on a
    // Remix Plus runtime that predates the 1.x line. 0 before Initialize.
    uint64_t AcceptedApiVersion();
    // The runtime has the v-next mesh path for the plugin's static meshes:
    // API 1.2+ slots (CreateBufferFromData, CreateMeshFromBuffers,
    // ReleaseBuffer), MeshDescInfo on CreateMeshFromBuffers, and the engine's
    // vertex and index formats. Independent of [Performance] VNextMeshes.
    bool RuntimeHasVNextMeshes();
    // RuntimeHasVNextMeshes() and [Performance] VNextMeshes is on.
    bool UseVNextMeshes();

    // The runtime takes textures as the engine stores them (API 1.6+):
    // CreateTexture reads remixapi_TextureInfoHostImportEXT (vkFormat and
    // encoding) and QueryFormatSupport answers REMIXAPI_FORMAT_USE_TEXTURE.
    // Independent of [Performance] VNextTextures.
    bool RuntimeHasVNextTextures();
    // RuntimeHasVNextTextures() and [Performance] VNextTextures is on.
    bool UseVNextTextures();
    // The runtime samples this VkFormat as it is (QueryFormatSupport with
    // REMIXAPI_FORMAT_USE_TEXTURE, asked once at Initialize). Only the
    // VkValue texture formats are asked; any other value returns false.
    bool SupportsTextureVkFormat(uint32_t vkFormat);
    // RuntimeHasVNextTextures() and the runtime makes a material's albedo on
    // the GPU under the plugin's hash, with the engine's palette lookup
    // (remixapi_MaterialInfoMappingEXT + remixapi_MaterialInfoMappingAlbedoEXT,
    // API 1.7). Independent of [Performance] VNextTextures.
    bool SupportsMappedAlbedo();
    // SupportsMappedAlbedo() and the mapping takes the opacity from the
    // brightest channel (REMIXAPI_ALPHA_SOURCE_ALBEDO_MAX_RGB, mapping revision 2).
    bool SupportsMappedMaxRgbAlpha();
    // SupportsMappedAlbedo() and the made albedo can hold bands of palette
    // rows (remixapi_MaterialInfoMappingAlbedoEXT revision 2, API 1.9).
    bool SupportsMappedPaletteBands();
    // The runtime lights particles of a sky-lit particle material with the
    // sky provider's light too (remixapi_MaterialInfoOpaqueSkyLitParticleEXT,
    // API 1.14, sType 0x4E56000D; remixapi_GetSkyLitParticleMaterialVersion).
    bool SupportsSkyLitParticles();
    // The runtime draws host particle batches in its raster particle pass
    // (remixapi_DrawParticleBatch, API 1.17, found by name). [Effects]
    // RasterSmoke falls back to path-traced particles without it.
    bool SupportsParticleBatches();
    // False when the export is missing or the runtime rejects the batch.
    bool DrawParticleBatch(const remixapi_ParticleBatchInfo& info);
    // The runtime reads remixapi_InstanceInfoRayVisibilityEXT on DrawInstance
    // (API 1.17, QueryStructSupport): an instance camera rays skip.
    // [Effects] SmokeInReflections sends nothing without it.
    bool SupportsSecondaryRaysOnly();
    // The runtime reads remixapi_InstanceInfoSoftEdgeEXT on DrawInstance (API 1.23, QueryStructSupport): how far before
    // the surface behind it one see-through sheet fades out ([Effects] SoftDepth).
    bool SupportsSoftEdge();

    // GPU screen overlay: the runtime copies the given UI render targets on
    // the GPU and keeps compositing them until the next call (count 0
    // clears). False / GENERAL_FAILURE when the runtime lacks the export.
    bool SupportsGpuScreenOverlay();
    // The runtime exports remixapi_DrawScreenOverlayD3D11Ex (per-layer alpha
    // cutoff, [Overlay] UiAlphaCutoff on the GPU path).
    bool SupportsGpuScreenOverlayAlphaCutoff();
    // alphaCutoffs: null, or count entries (needs SupportsGpuScreenOverlayAlphaCutoff).
    remixapi_ErrorCode DrawScreenOverlayD3D11(const remixapi_ScreenOverlayLayerD3D11* layers,
                                              uint32_t count, const float* alphaCutoffs = nullptr);

    // The plugin-created output window the runtime presents into (null until
    // Initialize succeeds). A WS_CHILD of the game window filling its client
    // area, so there is only ever one window on screen.
    HWND GetRemixWindow();

    // Whether the output window accepts input (dev menu open) or passes it
    // through to the game beneath. A child window is never activated and never
    // topmost, so this flag -- read by the window proc on every WM_NCHITTEST
    // -- is the only thing deciding where a click lands. Any thread.
    void SetRemixWindowInteractive(bool interactive);

    // Override Remix's overlay-thread RegisterRawInputDevices(RIDEV_NOLEGACY)
    // for keyboard. Remix's dev-menu window registers raw input with NOLEGACY
    // on its overlay thread, which suppresses WM_KEYDOWN/UP for the entire
    // process -- including the game window. We RIDEV_REMOVE that registration
    // (process-wide, last-write-wins) so the game keyboard works again.
    // No-op if g_config.restoreLegacyInput is false. Safe to call repeatedly;
    // RIDEV_REMOVE on an already-removed device is a no-op return.
    void RestoreLegacyKeyboardInput();

    // Re-bind raw-input keyboard+mouse to the game window after Remix init.
    // Win32 raw-input is process-wide last-call-wins per device class: when
    // Remix registers raw input on its dev-menu overlay HWND, it replaces
    // FO4's prior registration on the game HWND, killing in-game input.
    // We re-register on the game HWND (no flags) to claim ownership back.
    // Trade-off: Remix dev-menu hotkeys stop receiving raw input.
    // Safe to call every frame -- internally throttled and microseconds-cheap.
    // Repeated calls are required because the runtime's overlay thread can
    // re-register raw input AFTER our first rebind; we keep claiming until
    // it sticks and stays.
    void RebindRawInputToGameWindow(HWND gameWindow);
}
