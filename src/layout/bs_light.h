#pragma once

// Field offsets, Fallout4.exe 1.11.191: BSLight (ctor 0x1421F5380; ShadowSceneNode::AddLight 0x1421B1650 fills the
// shape and the spot cone). The class says whether the light casts shadows: BSLight (none), BSShadowFrustumLight
// (shadow spot), BSShadowParabolicLight (shadow omni and hemi).

#include <cstdint>

namespace Layout {
namespace BSLight {
constexpr uintptr_t kFalloffExponent = 0xA0;   // float, LIGH DATA falloff exponent
constexpr uintptr_t kSpotCosHalf     = 0xA4;   // float cos(cone half-angle), shape kShapeSpot only
constexpr uintptr_t kNiLight         = 0xB8;   // NiPointer<NiLight> (SetLight, vtable 0x14290BDC8 slot 2)
constexpr uintptr_t kGoboTexture     = 0x158;  // NiPointer<NiTexture>: the projected (gobo) texture, or null
constexpr uintptr_t kIsPointLight    = 0x170;  // u8: the NiLight is a NiPointLight
constexpr uintptr_t kDisabled        = 0x17C;  // u8: the per-frame update (0x1421F5820) marks the light not-drawn
constexpr uintptr_t kShape           = 0x180;  // u32 light shape, values below
constexpr uintptr_t kParabolicMaps   = 0x190;  // u32 BSShadowParabolicLight only: 1 = hemi, 2 = omni

constexpr uint32_t kShapeOmni = 2;  // omni, shadowed or not
constexpr uint32_t kShapeHemi = 3;  // shadow hemi: omni emission, one paraboloid shadow map
constexpr uint32_t kShapeArea = 5;  // set from reference extra data; most likely an area light
constexpr uint32_t kShapeSpot = 6;  // spot: cone around NiLight world rotation row 0, half-angle acos(kSpotCosHalf)
}  // namespace BSLight
}  // namespace Layout
