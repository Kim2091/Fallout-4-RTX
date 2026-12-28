#pragma once

// ---------------------------------------------------------------------------
// Effect-shader geometry ([Effects], 2026-09-26).
//
// Fallout 4 draws weapon effects, fire, explosions, smoke and sparks with
// BSEffectShaderProperty on two kinds of geometry:
//
//   - BSTriShape (geometry type 3): muzzle-flash meshes, beams and tracers,
//     flame cards, explosion shells. Static vertex data, animated through
//     the node transform (scale pops, spins) and material controllers.
//     These go through the lighting resolver's effect branch like any other
//     shape; the renderer draws them per frame, only while the engine draws
//     them.
//
//   - NiParticles / NiParticleSystem (geometry type 1): CPU-simulated
//     particles. The engine rebuilds four camera-facing vertices per live
//     particle into a dynamic vertex buffer every frame (BSBatchRenderer
//     dispatch 0x142217570 case 1 -> builder 0x14182EEB0). This module
//     reproduces that expansion from the same NiParticlesData arrays at
//     GetRenderPasses time and hands the quads to the renderer, which
//     refreshes one mesh per system (remixapi_MeshInfoRefreshGeometryEXT).
//
// NiParticlesData layout (1.11.191, LoadBinary 0x1416F3320, dtor
// 0x1416F4940, builder 0x14182EEB0; constants in layout/ni_particles_data.h):
//   +0x12 u16  max particles        +0x14 u16  active particles
//   +0x30 quat rotations (unused)   +0x38 float3 positions (system local)
//   +0x40 NiColorA colours (opt)    +0x48 float radii   +0x50 float sizes
//   +0x58 float rotation angles (opt, radians)
//   +0x68 float4 subtexture rects   +0x70 u8 subtexture index per particle
//   +0x78 u32 subtexture count      +0x7C aspect ratio
//   +0x80 speed-to-aspect aspect 2  +0x84 speed 1  +0x88 speed 2
//   +0x8C u16 aspect flags (0x1 velocity-aligned, 0x100 speed-to-aspect)
//   +0x90 NiPSysData particle info, 32 B: velocity float3, +0xC age,
//         +0x10 lifespan
// World position = (p * rotRows) * scale + translate, from the geometry's
// world transform (+0x70 rows, +0xA0 translate, +0xAC scale) -- the builder
// applies it as a row vector.
// ---------------------------------------------------------------------------

#include "config.h"
#include "effect_geometry_type.h"
#include "remix/remix_c.h"

#include <cstdint>
#include <vector>

class NiTexture;

namespace Effects {

    // BSGeometry +0x158: the renderer's geometry-type switch
    // (1 = NiParticles, 2 = BSStripParticleSystem, 3 = BSTriShape,
    // 4 = BSDynamicTriShape, 8 = BSSubIndexTriShape; effect_geometry_type.h).
    constexpr uint8_t kGeomTypeParticles = EffectGeometry::kParticles;
    constexpr uint8_t kGeomTypeTriShape  = EffectGeometry::kTriShape;
    constexpr uint8_t kGeomTypeDynamicTriShape = EffectGeometry::kDynamicTriShape;
    constexpr uint8_t kGeomTypeSubIndexTriShape = EffectGeometry::kSubIndexTriShape;
    // Raw read of the type byte. The caller guarantees the geometry is live
    // (inside the engine's GetRenderPasses call, or under a resolver's SEH).
    uint8_t GeometryType(const void* geometry);

    // What an effect-shader property draws, read from its
    // BSEffectShaderMaterial. Classification only reads fields; textures
    // are extracted by the resolvers.
    struct FxInfo {
        void*       material = nullptr;      // BSEffectShaderMaterial*
        uint64_t    propFlags = 0;           // merged SLSF1 | SLSF2 << 32
        NiTexture*  baseTexture = nullptr;   // null: untextured / flat white utility
        NiTexture*  paletteTexture = nullptr;// grayscale-to-palette colour LUT, if used
        const char* textureName = "";
        float       color[4] = { 1, 1, 1, 1 };  // base colour (gamma), alpha x property alpha
        float       scale = 1.0f;            // base colour scale (linear HDR)
        float       lightingInfluence = 1.0f;// 0 = self-lit, 1 = fully lit
        uint8_t     clampMode = 3;           // Gamebryo TexClampMode (3 = wrap both)
        float       uvOffset[2] = { 0, 0 };
        float       uvScale[2]  = { 1, 1 };
        bool        sightReticle = false;    // IsViewModelReticle
        // An effect mesh with a decal flag (SLSF1 Decal or Dynamic_Decal):
        // a card laid on a surface, e.g. the streaks on building walls.
        float       softDepth = 0.0f;    // Soft Falloff Depth in units with the Soft_Effect flag, 0 = not soft
        bool        surfaceDecal = false;
        // View-angle falloff (SLSF1 Use_Falloff; BSEffectShaderMaterial
        // +0x38..+0x44, uploaded by BSEffectShader::SetupMaterial
        // 0x14221DB40): opacity goes from startOpacity at |N.V| = start to
        // stopOpacity at |N.V| = stop (cosines).
        bool        hasFalloff = false;
        float       falloff[4] = { 1, 1, 1, 1 };  // start, stop, startOpacity, stopOpacity
        // A skinned shape on an actor let through only because its names
        // say glass: the resolver drops it unless it classifies as glass.
        bool        actorGlassOnly = false;
        // SLSF1 GreyscaleToPalette_Alpha (bit 5) with a palette: the opacity
        // is the palette's alpha at (texture alpha, vertex alpha x alpha).
        bool        paletteAlpha = false;
        const char* reject = nullptr;
    };
    // Effect geometry the path tracer should draw. Rejects refraction
    // (distortion cards), skinned effect overlays (membrane shaders: an
    // additive copy of an actor's skin, coplanar with it; glass-named,
    // env-mapped actor parts pass as actorGlassOnly) and -- with
    // [Effects] SkipFakeLightMeshes -- geometry that only fakes light
    // (FakeLightMeshReason). `full` adds the RTTI check that the material is
    // a BSEffectShaderMaterial (resolver side; the render-thread hook skips
    // it). `geometry` (optional) lets weapon effects be recognized by their
    // nodes' names.
    bool ClassifyFx(void* property, bool isParticles, const char* shapeName, bool full,
                    FxInfo* out, const void* geometry = nullptr);

    // Whether a base texture is one of the sky's falling rain or snow sheets,
    // which [Weather] RuntimePrecipitation leaves to the runtime's particles.
    bool IsPrecipitation(const char* textureName);

    // Why an effect-shader shape only fakes light, or null when it does
    // not. Path tracing and volumetrics make the real light, so these are
    // not submitted ([Effects] SkipFakeLightMeshes); the rules are listed at
    // the definition. Weapon effects (laser, plasma, tracers, muzzle
    // flashes) are never fake light. `geometry` (optional) is the shape,
    // whose first ancestors are checked for weapon names too.
    const char* FakeLightMeshReason(const char* shapeName, const char* textureName,
                                    uint64_t propFlags, bool isParticles,
                                    const void* geometry);

    // Logs a dropped fake-light shape once per property ([Effects] Log,
    // at most 64 lines a session). Thread-safe.
    void NoteFakeLightDrop(const void* property, const char* shapeName,
                           const char* textureName, uint64_t propFlags, const char* why);

    // Texture or shape names of weapon / projectile effects (laser, plasma,
    // muzzle, tracer, bolt, projectile, beam): never a static light source.
    bool IsWeaponEffectName(const char* name);

    // The shape or one of its first three ancestors has a weapon effect name.
    bool IsWeaponEffectNode(const void* geometry);

    // A sight reticle on the first-person weapon (reflex dot, tritium dot):
    // an effect-shader shape under the 1P skeleton whose shape or base
    // texture name has "reticle", "reflexdot" or "tritiumdot". It is a real
    // visible emissive surface, so it is drawn with [Effects] off and never
    // counts as fake light. False while [ViewModel] Enabled is off.
    // `property` is the shape's effect shader property; the caller keeps
    // the geometry live.
    bool IsViewModelReticle(void* property, void* geometry, const char* shapeName);

    // A sight's glass or lens surface by shape name ("glass" or "lens"),
    // the depth [ViewModel] ReticleOnSight pulls a reticle onto.
    bool IsSightGlassName(const char* shapeName);

    // Additive blend (dst factor ONE): the runtime translates these to an
    // emissive blend, which is how fire, muzzle flashes and sparks glow.
    bool IsAdditiveBlend(uint32_t vkSrc, uint32_t vkDst);

    // Multiplicative blend (ZERO / SRC_COLOR or DST_COLOR / ZERO): dark
    // smoke such as p_Exhaust (NiAlphaProperty 0x1043). The engine's effect
    // shader fades the colour toward white by alpha, so the framebuffer is
    // scaled by lerp(1, colour, alpha). The runtime's multiplicative blend
    // ignores alpha and uses opacity = 1 - luminance(albedo), which made the
    // particle quads (dark tint x a texture that is dark grey outside the
    // puff too) near-opaque black cards. Particles are submitted as plain
    // alpha blend instead, with the opacity scaled by 1 - luminance(tint)
    // (a white multiplicative particle changes nothing in the engine).
    bool IsMultiplicativeBlend(uint32_t vkSrc, uint32_t vkDst);

    // Material emission for a visual effect.
    //  - Additive: the runtime's emissive blend override supplies the glow
    //    (albedo x rtx.emissiveBlendOverrideEmissiveIntensity) and replaces
    //    whatever the material says; the material carries base colour scale
    //    x [Effects] EmissiveIntensity so rtx.emissiveBlendOverrideScaleBy-
    //    Material can keep each effect's own brightness.
    //  - Self-lit and boosted (lighting influence < 0.5 and scale > 1:
    //    holograms, force fields; or an unlit share, scale x (1 - influence),
    //    of 1 or more: explosion fireballs): base colour x scale x
    //    (1 - influence) x [Effects] EmissiveIntensity.
    //  - Otherwise none: smoke and dust are lit surfaces.
    //  - None either for a blended, non-additive surface decal at a scale of
    //    1 or less: the stains and streaks on walls are dirt, not lamps
    //    ([Materials] DecalStripEmissive).
    // Colour is linear (the base colour is authored gamma); a textured
    // effect emits its texture and the runtime ignores the colour.
    struct FxEmission {
        float color[3] = { 0, 0, 0 };
        float intensity = 0.0f;
        // Additive in the game but with nothing to emit now (a lit effect at
        // night): drawn as a lit blended surface instead (colour opacity).
        bool litAdditive = false;
        // The result follows WeatherBridge::DaylightLevel (the lit share of an
        // additive effect, or a lit effect's share above white): the drawable
        // records the DaylightBand it was built under and Tick re-resolves it
        // when the band changes, so smoke lit at noon does not glow all night.
        bool daylightDependent = false;
    };
    FxEmission ComputeFxEmission(const FxInfo& fx, bool blendEnabled, uint32_t vkSrc,
                                 uint32_t vkDst);

    // ---- Particle systems ----
    // Mesh capacity for a particle system: its own maximum, capped by
    // [Effects] MaxParticles, rounded up to 16. Game thread, live geometry.
    uint32_t ParticleCapacity(const void* geometry);

    // Engine render threads, inside BSEffectShaderProperty::GetRenderPasses
    // (the particle update has already run for the frame). Expands the live
    // particles of `geometry` into camera-facing quads, once per frame per
    // key. Quads are in the geometry's world space (Beth axes; the synthetic
    // 1st-person space for view-model systems) with the base colour tint and
    // material UV transform applied; the renderer places them with the plain
    // Beth->Remix mirror.
    void CaptureParticles(uint64_t key, void* property, void* geometry, uint64_t frame);

    // Remix thread. The newest captured quads for `key` if they are newer
    // than `inOutFrame` (updated). `outQuads` receives 4 vertices per
    // particle, at most `capacity` particles.
    bool TakeParticles(uint64_t key, uint64_t& inOutFrame, uint32_t capacity,
                       std::vector<remixapi_HardcodedVertex>& outQuads);

    // Frame of the newest capture for `key` (0 = none). Remix thread.
    uint64_t LastCaptureFrame(uint64_t key);

    // The drawable for `key` was released (engine destroyed the geometry,
    // world reset): drop its capture.
    void ForgetParticles(uint64_t key);
    void ClearParticles();

    // [Effects] PaletteRowBands: per-particle palette rows. The resolver
    // registers a palette system whose made albedo (madeHash) it asked for as
    // `bands` bands of rows from rowStart to rowEnd; the submit marks a made
    // albedo once the runtime makes it that way. The capture then moves each
    // particle's UVs into the band of its row (grey x baseGreen, the engine's
    // pick). Systems without both stay on the one baked row.
    void SetPaletteBands(uint64_t key, uint64_t madeHash, uint32_t bands, float rowStart,
                         float rowEnd, float baseGreen);
    void MarkPaletteBandsMade(uint64_t madeHash);
    // [Effects] PaletteAlpha: the particle alpha's curve for `key`, `count`
    // samples at (k + 0.5) / count (BsExtraction::PaletteAlphaFit::rowAlpha).
    // The texture carries the ramp. Null clears it.
    void SetPaletteAlpha(uint64_t key, const float* rowAlpha, uint32_t count);
    // The hash a palette albedo made as `bands` bands is registered under.
    inline uint64_t PaletteBandsHash(uint64_t diffuseHash, uint32_t bands) {
        return FnvHashCombine(diffuseHash, 0x50414C4241000000ull | bands);  // "PALBA"
    }

    // Counters for the periodic [Effects] line (read and reset).
    struct Stats {
        uint64_t systemsCaptured = 0;   // captures this window
        uint64_t particlesCaptured = 0;
        uint64_t particlesDropped = 0;  // over capacity / MaxParticles
        uint64_t captureFaults = 0;     // guarded reads that faulted
    };
    Stats ConsumeStats();
}
