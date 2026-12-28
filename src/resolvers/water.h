#pragma once

#include <cstdint>

struct ID3D11Device;
namespace SemanticCapture { struct DrawableState; }

namespace Resolvers {
namespace Water {

    // Try to resolve a captured-but-not-yet-submitted DrawableState into a
    // Remix mesh submission for water-shader drawables.
    //
    // Submits a translucent AnimatedWater surface (synthetic 1x1 diffuse,
    // spNormalMap01 as the normal map, absorption from the water type's colours and fog depth) with
    // world-space planar UVs sized from the water form's layer 1 UV scale.
    // Skips wading/displacement quads; tags LOD water as an LOD chunk that
    // follows the engine's per-cell segment state (shadow re-resolved when
    // it changes). See the research notes.
    bool TryResolve(SemanticCapture::DrawableState& state,
                    uint64_t hash,
                    ID3D11Device* device);

    // Game thread, once per SemanticCapture::Tick: pushes the water form's
    // layer animation to the runtime's animated-water options when it
    // changed ([Water] SyncAnimation / AnimationSpeed).
    void Tick();

    // Game thread, once per SemanticCapture::Tick ([Water] UnderwaterMedium):
    // decides whether the camera is below the water surface (engine
    // TESWaterSystem state + camera height, with hysteresis) and queues the
    // Remix camera medium / rtx.underwater.* only when that changes.
    void UnderwaterTick();

}  // namespace Water
}  // namespace Resolvers
