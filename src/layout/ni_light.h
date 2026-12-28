#pragma once

// Field offsets, Fallout4.exe 1.11.191: NiLight (ctor 0x1416D95B0).

#include <cstdint>

namespace Layout {
namespace NiLight {
constexpr uintptr_t kDiffuse = 0x12C;  // NiColor (LIGH colour / 255)
constexpr uintptr_t kRadius  = 0x138;  // float
constexpr uintptr_t kFade    = 0x144;  // float dimmer (the generator's base fade + XLIG delta)
constexpr uintptr_t kFalloffNumbers = 0x170;  // NiPointLight only, float[3]: constant, scale, exponent (light_rules.h)
}  // namespace NiLight
}  // namespace Layout
