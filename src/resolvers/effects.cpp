#include "effects.h"

#include "lighting_static.h"   // Resolvers::Trace
#include "../bs_extraction.h"
#include "../config.h"
#include "../weather_bridge.h"
#include "../alpha_census.h"  // [Diagnostics] material census
#include "../effects.h"
#include "../remix_api.h"
#include "../remix_renderer.h"
#include "../semantic_capture.h"
#include "../texture_alpha_scale.h"
#include "f4se/BSGeometry.h"
#include "f4se/NiTypes.h"
#include "f4se/NiTextures.h"   // NiTexture (class key must match bs_extraction.cpp)
#include "f4se/PluginAPI.h"      // _MESSAGE

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <memory>

namespace {

// Shared 1x1 white albedo for untextured effects (same hash as the effect
// emitters' synthetic white, so the renderer keeps one handle).
constexpr uint64_t kWhiteTextureHash = 0xEFFEC7E1A1717E00ULL;

void SetPending() {
    Resolvers::Trace::SetStep(Resolvers::Trace::kPendingDefer);
}

}  // namespace

bool Resolvers::Particles::TryResolveParticles(SemanticCapture::DrawableState& state,
                                               uint64_t key, ID3D11Device* device) {
    if (state.submittedToRemix) return true;
    Resolvers::Trace::SetStep(Resolvers::Trace::kEntered);
    if (!g_config.effectsEnabled || !g_config.effectsParticles) return false;
    void* geometry = state.geometry;
    if (!geometry || !state.property) return false;
    if (::Effects::GeometryType(geometry) != ::Effects::kGeomTypeParticles) return false;

    ::Effects::FxInfo fx;
    if (!::Effects::ClassifyFx(state.property, /*isParticles=*/true, nullptr, /*full=*/true, &fx)) {
        return false;
    }
    const uint32_t capacity = ::Effects::ParticleCapacity(geometry);
    if (capacity == 0) return false;
    Resolvers::Trace::SetStep(Resolvers::Trace::kCastOK);

    ExtractedMesh mesh{};
    mesh.hash = key;
    mesh.isEffect = true;
    mesh.isParticleSystem = true;
    mesh.particleCapacity = capacity;
    mesh.isTwoSided = true;
    mesh.ignoreOpacityMicromap = true;

    // Placeholder geometry until the first captured frame: every vertex at
    // the system's origin (zero-area quads with a tight bound -- a vertex at
    // the world origin would stretch the BLAS across the map).
    const float* xf = reinterpret_cast<const float*>(reinterpret_cast<uintptr_t>(geometry) + 0xA0);
    remixapi_HardcodedVertex seed = {};
    seed.position[0] = xf[0];
    seed.position[1] = xf[1];
    seed.position[2] = xf[2];
    seed.normal[2] = 1.0f;
    seed.color = 0x00FFFFFFu;
    mesh.vertices.assign((size_t)capacity * 4, seed);
    mesh.indices.resize((size_t)capacity * 6);
    for (uint32_t q = 0; q < capacity; ++q) {
        const uint32_t b = q * 4;
        uint32_t* ix = &mesh.indices[(size_t)q * 6];
        ix[0] = b; ix[1] = b + 1; ix[2] = b + 2;
        ix[3] = b; ix[4] = b + 2; ix[5] = b + 3;
    }
    // Vertices are Beth-space positions (world, or the synthetic 1st-person
    // space); the instance transform is the plain Beth->Remix mirror.
    // (Raw bytes: NiPoint3's constructor is not linked into the plugin.)
    alignas(16) float identityRaw[sizeof(NiTransform) / sizeof(float)] = {};
    identityRaw[0] = identityRaw[5] = identityRaw[10] = 1.0f;  // rot rows (3 x float4)
    identityRaw[15] = 1.0f;                                     // scale (+0x3C)
    SemanticCapture::BuildRemixTransform(*reinterpret_cast<const NiTransform*>(identityRaw),
                                         mesh.worldTransform);

    BsExtraction::ExtractAlphaState(static_cast<BSGeometry*>(geometry), mesh);
    // Multiplicative smoke (p_Exhaust): plain alpha blend, opacity = texture
    // alpha x vertex alpha, the capture scaling the vertex alpha by
    // 1 - tint luminance (Effects::IsMultiplicativeBlend). The runtime's own
    // multiplicative mode ignores alpha and drew near-opaque black cards.
    const bool multiplicative = mesh.alphaBlendEnabled &&
        ::Effects::IsMultiplicativeBlend(mesh.srcColorBlendFactor, mesh.dstColorBlendFactor);
    if (multiplicative) {
        mesh.srcColorBlendFactor = 6;  // VK_BLEND_FACTOR_SRC_ALPHA
        mesh.dstColorBlendFactor = 7;  // VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA
    }
    // Particle opacity is the particle colour's alpha (fade in/out over its
    // life) times the texture's.
    mesh.vertexAlphaModulate = mesh.alphaBlendEnabled || mesh.alphaTestEnabled;
    mesh.wrapU = mesh.wrapV = true;
    if (g_config.honorTextureClamp && fx.clampMode <= 3) {
        mesh.wrapU = (fx.clampMode & 2u) != 0;
        mesh.wrapV = (fx.clampMode & 1u) != 0;
    }
    if (g_config.viewModelEnabled) {
        if (!state.isViewModel && SemanticCapture::IsViewModelGeometry(geometry)) {
            state.isViewModel = true;
        }
        mesh.isViewModel = state.isViewModel;
    }
    // [Effects] SmokeInReflections: the player's own effects (under the
    // player's 3D root) are left out of the traced copy for reflections.
    // Read once per resolve, like the view model tag.
    {
        const uintptr_t player = BsExtraction::GetPlayerRefPtr();
        mesh.playerOwned = !mesh.isViewModel && player != 0 &&
                           SemanticCapture::FindActorOwner(geometry) == player;
    }

    // ---- Textures ----
    // Tint travels in the vertex colour (per particle); only the palette
    // remap is baked into the texture.
    NiTexture* paletteLut = nullptr;
    float paletteRowV = 0.0f;
    uint32_t tint = 0xFFFFFFu;
    if (fx.baseTexture && fx.paletteTexture) {
        // The engine picks each particle's palette row from its colour (a
        // grey its colour modifier ramps over the particle's life: 0.27 ->
        // 1.0 -> 0.13 for a molotov's fire) times the base colour's green.
        // One baked row stands for all of them: the visible life's typical
        // grey, 0.65. The base green alone (1, the last row) made fire
        // FireFlame's blue bottom row: dark blue smoke instead of flames.
        constexpr float kTypicalParticleGrey = 0.65f;
        const float v = std::clamp(fx.color[1] * kTypicalParticleGrey, 0.0f, 1.0f);
        uint32_t pal = 0xFFFFFFu;
        const int st = BsExtraction::SampleLookupColor(fx.paletteTexture, device, 0.75f, v, pal);
        if (st == 1) { SetPending(); return false; }
        if (st == 0) {
            tint = pal;
            paletteLut = fx.paletteTexture;
            paletteRowV = v;
        }
    }
    // [Effects] PaletteAlpha: the palette's alpha replaces the opacity (see
    // BsExtraction::FitPaletteAlpha). The texture takes the ramp on its
    // alpha, the capture the curve on the particle alpha.
    BsExtraction::PaletteAlphaFit alphaFit;
    uint32_t alphaRamp = 0;
    if (paletteLut && fx.paletteAlpha && g_config.effectsPaletteAlpha &&
        (mesh.alphaTestEnabled || mesh.alphaBlendEnabled) &&
        BsExtraction::FitPaletteAlpha(paletteLut, alphaFit)) {
        alphaRamp = TextureAlphaScale::PackRamp(alphaFit.rampLow, alphaFit.rampHigh);
    }
    const TexturePostProcess pp = (mesh.alphaTestEnabled || mesh.alphaBlendEnabled)
        ? TexturePostProcess::DiffuseAlphaFromLuminance : TexturePostProcess::None;
    TextureSupply newTextures;
    if (fx.baseTexture) {
        bool pending = false;
        mesh.diffuseTextureHash = BsExtraction::ExtractMaterialTexture(
            fx.baseTexture, "diffuse", device, newTextures, pp, 0, 0, tint, paletteLut,
            paletteRowV, &pending, /*supplyPixels=*/false, /*paletteHairShade=*/false, alphaRamp);
        if (pending) { SetPending(); return false; }
        if (mesh.diffuseTextureHash == 0) return false;
        mesh.diffuseTextureHash = BsExtraction::ExtractMaterialTexture(
            fx.baseTexture, "diffuse", device, newTextures, pp, 0, 0, tint, paletteLut,
            paletteRowV, nullptr, /*supplyPixels=*/true, /*paletteHairShade=*/false, alphaRamp);
    } else {
        auto white = std::make_shared<ExtractedTexture>();
        white->width      = 1;
        white->height     = 1;
        white->dxgiFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
        white->pixels     = { 255, 255, 255, 255 };
        white->hash       = kWhiteTextureHash;
        newTextures.push_back(std::move(white));
        mesh.diffuseTextureHash = kWhiteTextureHash;
    }
    if (mesh.diffuseTextureHash == 0) return false;

    // [Effects] PaletteRowBands: the runtime makes the palette albedo as bands
    // of rows over the whole palette, and the capture moves each particle into
    // the band of its own row (Effects::SetPaletteBands).
    if (paletteLut && g_config.effectsPaletteRowBands > 1 && RemixAPI::SupportsMappedPaletteBands()) {
        mesh.paletteBands = g_config.effectsPaletteRowBands;
        mesh.paletteRowStart = 0.0f;
        mesh.paletteRowEnd = 1.0f;
        ::Effects::SetPaletteBands(key, ::Effects::PaletteBandsHash(mesh.diffuseTextureHash, mesh.paletteBands),
                                   mesh.paletteBands, mesh.paletteRowStart, mesh.paletteRowEnd,
                                   std::clamp(fx.color[1], 0.0f, 1.0f));
    } else {
        // Drops the bands of an earlier resolve, such as after PaletteRowBands changed while playing.
        ::Effects::SetPaletteBands(key, 0, 0, 0.0f, 0.0f, 0.0f);
    }

    if (alphaFit.ok) {
        ::Effects::SetPaletteAlpha(key, alphaFit.rowAlpha, BsExtraction::PaletteAlphaFit::kRows);
    } else {
        ::Effects::SetPaletteAlpha(key, nullptr, 0);
    }

    // Emission as for effect meshes (Effects::ComputeFxEmission).
    const ::Effects::FxEmission em = ::Effects::ComputeFxEmission(
        fx, mesh.alphaBlendEnabled, mesh.srcColorBlendFactor, mesh.dstColorBlendFactor);
    mesh.emissiveTextureHash = (em.intensity > 0.0f && fx.baseTexture) ? mesh.diffuseTextureHash : 0;
    mesh.emissiveColorR = em.color[0];
    mesh.emissiveColorG = em.color[1];
    mesh.emissiveColorB = em.color[2];
    mesh.emissiveIntensity = em.intensity;
    // [Effects] SkyLitParticles: the runtime lights particles from its froxel
    // radiance cache, which holds the sun and lamps but not the sky, so
    // outdoor smoke under an overcast sky (chimney and stack smoke, lighting
    // influence 0.1..0.3) drew near-black against the bright sky, and every
    // faint quad edge showed as a dark straight-edged sheet. Outdoors, lit
    // (not additive) particles take the sky's light too.
    mesh.skyLitParticle = g_config.effectsSkyLitParticles && mesh.alphaBlendEnabled &&
                          !em.litAdditive && em.intensity <= 0.0f && fx.lightingInfluence > 0.0f &&
                          !mesh.isViewModel && BsExtraction::GetPlayerInteriorState() == 0;
    if (em.litAdditive) {
        constexpr uint32_t kSrcColor = 2, kInvSrcColor = 3;
        mesh.srcColorBlendFactor = kSrcColor;
        mesh.dstColorBlendFactor = kInvSrcColor;
    }

    mesh.softDepth = fx.softDepth;

    const bool vm = mesh.isViewModel;
    const bool blend = mesh.alphaBlendEnabled;
    const uint32_t src = mesh.srcColorBlendFactor, dst = mesh.dstColorBlendFactor;
    const float emissive = mesh.emissiveIntensity;
    const bool skyLit = mesh.skyLitParticle;
    Resolvers::Trace::SetStep(Resolvers::Trace::kSubmitStart);
    if (g_config.alphaCensus) {
        AlphaCensus::MaterialInfo ci;
        ci.shaderClass = "BSEffectShaderProperty";
        ci.property = state.property;
        ci.geometry = geometry;
        ci.diffuse = fx.baseTexture;
        ci.diffuseName = fx.textureName;
        ci.effectShader = true;
        ci.particle = true;
        ci.variant = "particle system";
        const AlphaCensus::Range r{ 0, (uint32_t)(mesh.indices.size() / 3), 1 };
        AlphaCensus::NoteMaterial(key, ci, mesh, &r, 1);
    }
    if (RemixRenderer::QueueDrawable(key, std::move(mesh), std::move(newTextures)) !=
        RemixRenderer::SubmitStatus::kQueued) {
        Resolvers::Trace::SetStep(Resolvers::Trace::kSubmitFailed);
        return false;
    }
    Resolvers::Trace::SetStep(Resolvers::Trace::kSubmitOK);
    state.submittedToRemix = true;
    ++state.submitSerial;
    // Band stored only once the submit is queued (a failed one stays stale).
    state.fxDaylightBand = em.daylightDependent ? (int8_t)WeatherBridge::DaylightBand() : (int8_t)-1;
    state.meshHash = key;
    state.isEffectFx = true;

    if (g_config.effectsLog) {
        static std::atomic<int> sLogs{0};
        if (sLogs.fetch_add(1, std::memory_order_relaxed) < 96) {
            _MESSAGE("FO4RemixPlugin: [Effects] particle system submit key=0x%llX texture=\"%s\" "
                     "palette=%d capacity=%u blend=%d %u/%u mult=%d vm=%d colour=(%.2f,%.2f,%.2f,%.2f)x%.2f "
                     "lit=%.2f emissive=%.2f skyLit=%d flags=%016llX",
                     (unsigned long long)key, fx.textureName, paletteLut ? 1 : 0, capacity,
                     blend ? 1 : 0, src, dst, multiplicative ? 1 : 0, vm ? 1 : 0, fx.color[0], fx.color[1], fx.color[2],
                     fx.color[3], fx.scale, fx.lightingInfluence, emissive, skyLit ? 1 : 0,
                     (unsigned long long)fx.propFlags);
        }
    }
    return true;
}
