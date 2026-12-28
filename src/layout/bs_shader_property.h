#pragma once

// Field offsets, Fallout4.exe 1.11.191: BSShaderProperty (F4SE NiProperties.h).

#include <cstdint>

namespace Layout {
namespace BSShaderProperty {
constexpr uintptr_t kAlpha    = 0x28;  // float
constexpr uintptr_t kFlags    = 0x30;  // u64
constexpr uintptr_t kMaterial = 0x58;  // BSShaderMaterial*
}  // namespace BSShaderProperty
namespace NiObjectNET {
constexpr uintptr_t kController = 0x18;  // NiTimeController* (first of the chain)
}  // namespace NiObjectNET
namespace BSLightingShaderProperty {
// What the game's emissive controllers write (F4SE NiProperties.h).
constexpr uintptr_t kEmissiveColor  = 0xB8;  // NiColor*
// The template the material file names ("template/MetalTemplate_Wet.bgsm"), empty without one. Virtual slot 52 returns this
// address in 1.10.163 and in 1.11.240.
constexpr uintptr_t kRootName       = 0xC0;  // BSFixedString
constexpr uintptr_t kEmitColorScale = 0xC8;  // float
// Bit of BSShaderProperty::kFlags: the emissive colour is that of the
// region's weather for the hour (BGSM "External Emittance").
constexpr uint64_t  kExternalEmittance = 1ull << 29;
}  // namespace BSLightingShaderProperty
namespace BSEffectShaderMaterial {
// kBaseColor (NiColorA) at +0x48; its alpha is the material alpha the
// effect shader multiplies into its output (F4SE NiMaterials.h). Effect
// controllers animate it ("Alpha Transparency", variable 5).
constexpr uintptr_t kBaseColorAlpha = 0x54;  // float
// The rest of what effect controllers animate (BSShaderMaterial /
// BSEffectShaderMaterial in F4SE NiMaterials.h).
constexpr uintptr_t kTexCoordOffset = 0x0C;  // NiPoint2 (U, V offset)
constexpr uintptr_t kTexCoordScale  = 0x1C;  // NiPoint2 (U, V scale)
constexpr uintptr_t kFalloff        = 0x38;  // 4 floats: start, stop angle cosines, opacities
constexpr uintptr_t kBaseColor      = 0x48;  // NiColorA
constexpr uintptr_t kBaseColorScale = 0x84;  // float (emissive multiple)
}  // namespace BSEffectShaderMaterial
}  // namespace Layout
