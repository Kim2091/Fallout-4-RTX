#pragma once

// Field offsets, Fallout4.exe 1.11.191: TESObjectLIGH (ctor 0x1404533F1, Load 0x1404539B0): DATA at +0x148, FNAM fade
// at +0x180, NAM0 gobo texture (TESTexture) at +0x190.

#include <cstdint>

namespace Layout {
namespace TESObjectLIGH {
constexpr uintptr_t kData     = 0x148;  // DATA block, fields below
constexpr uintptr_t kFade     = 0x180;  // float FNAM fade
constexpr uintptr_t kGoboPath = 0x198;  // BSFixedString: the NAM0 gobo texture path (TESTexture at +0x190)
namespace Data {
constexpr uintptr_t kRadius  = 0x04;
constexpr uintptr_t kColor   = 0x08;
constexpr uintptr_t kFlags   = 0x0C;
constexpr uintptr_t kFalloff = 0x10;  // falloff exponent
constexpr uintptr_t kFov     = 0x14;  // float full cone angle, degrees (Load sets 0 to 90)
// Flicker and pulse (light_rules.h). Checked in 1.10.163, 1.10.984 and 1.11.240.
constexpr uintptr_t kFlickerIntensity = 0x20;  // float amplitude of the brightness
constexpr uintptr_t kFlickerMovement  = 0x24;  // float amplitude of the movement, game units
// Falloff numbers: constant, scale, exponent (light_rules.h). Load gives older, shorter records 0, 1, 2. The generator
// copies them to NiPointLight +0x170. Checked in 1.10.163, 1.10.984 and 1.11.240.
constexpr uintptr_t kFalloffNumbers = 0x28;  // float[3]
}  // namespace Data
// DATA flags. The generator (0x140454550) picks the BSLight shape and class from them.
namespace Flags {
constexpr uint32_t kOffByDefault  = 0x20;
constexpr uint32_t kShadowSpot    = 0x400;   // BSShadowFrustumLight, shape spot (FOV >= 180: parabolic)
constexpr uint32_t kShadowHemi    = 0x800;   // BSShadowParabolicLight with one map, shape hemi
constexpr uint32_t kShadowOmni    = 0x1000;  // BSShadowParabolicLight with two maps, shape omni
constexpr uint32_t kNonShadowSpot = 0x4000;  // BSLight, shape spot
}  // namespace Flags
}  // namespace TESObjectLIGH
}  // namespace Layout
