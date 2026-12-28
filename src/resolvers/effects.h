#pragma once

#include <cstdint>

struct ID3D11Device;
namespace SemanticCapture { struct DrawableState; }

namespace Resolvers {
namespace Particles {

    // [Effects] Particles: resolve a NiParticles drawable (ResolverKind::
    // Particles) into a particle-system mesh -- one private mesh of
    // capacity quads (Effects::ParticleCapacity), the effect material's base
    // texture (palette-remapped for grayscale-to-palette colour) and the
    // engine's blend state -- and queue it. The quads themselves arrive each
    // frame from Effects::CaptureParticles; the renderer refreshes the mesh.
    // Returns true when submitted (or already submitted). Game thread, under
    // Tick's resolver guard.
    bool TryResolveParticles(SemanticCapture::DrawableState& state, uint64_t key,
                             ID3D11Device* device);

}  // namespace Particles
}  // namespace Resolvers
