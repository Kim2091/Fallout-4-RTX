#pragma once

// Which effect-shader geometry the [Effects] capture hook takes, by the
// renderer's geometry-type byte (BSGeometry +0x158, Layout::BSGeometry::
// kGeometryType). Header-only and engine-free, so tests/glass can check it.
//
// Type values, from the constructors' `mov byte [this+158h], N` in
// Fallout4.exe 1.11.240 (BSTriShape 0x16D9F93: 3, BSDynamicTriShape
// 0x16E4CCE: 4, BSSubIndexTriShape 0x17E6182: 8) and
// the research notes (BSMergeInstancedTriShape: 5).

#include <cstdint>

namespace EffectGeometry {

    constexpr uint8_t kParticles        = 1;  // NiParticles / NiParticleSystem
    constexpr uint8_t kStripParticles   = 2;  // BSStripParticleSystem
    constexpr uint8_t kTriShape         = 3;  // BSTriShape
    constexpr uint8_t kDynamicTriShape  = 4;  // BSDynamicTriShape (FaceGen)
    constexpr uint8_t kMergeInstanced   = 5;  // BSMergeInstancedTriShape (precombines)
    constexpr uint8_t kSubIndexTriShape = 8;  // BSSubIndexTriShape (actor and armor parts)

    enum class Take : uint8_t {
        No,              // straight to the engine
        Particles,       // a particle system
        Mesh,            // an effect mesh, any classification
        ActorGlassOnly,  // an effect mesh only if it is a glass actor part
    };

    // BSSubIndexTriShape is how actor and armor parts load (the Protectron's
    // canopy, Mr. Handy's lenses, helmet visors). Its other effect shapes are
    // membrane overlays, so it is taken only as actor glass
    // (Effects::FxInfo::actorGlassOnly).
    constexpr Take ForType(uint8_t type) {
        return type == kParticles ? Take::Particles
             : (type == kTriShape || type == kDynamicTriShape) ? Take::Mesh
             : type == kSubIndexTriShape ? Take::ActorGlassOnly
             : Take::No;
    }

}  // namespace EffectGeometry
