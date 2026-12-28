#pragma once

// Field offsets, Fallout4.exe 1.11.191: NiSpotLight (0x1B0 bytes; UpdateWorldData 0x1416F5D50, LoadBinary
// 0x1416F5A80). Only NIF files create these; ShadowSceneNode::AddLight accepts only NiPointLight and
// NiDirectionalLight, so a NiSpotLight is never lit by the engine. Placed and addon-node spot lights are
// NiPointLights whose BSLight has shape BSLight::kShapeSpot (bs_light.h).

#include <cstdint>

namespace Layout {
namespace NiSpotLight {
constexpr uintptr_t kWorldDirection = 0x190;  // float3: a copy of world rotation row 0 (not normalized)
constexpr uintptr_t kOuterAngle     = 0x19C;  // float, raw NIF value (unit unknown)
constexpr uintptr_t kInnerAngle     = 0x1A0;  // float, raw NIF value
constexpr uintptr_t kExponent       = 0x1A4;  // float, ctor default 1.0
}  // namespace NiSpotLight
}  // namespace Layout
