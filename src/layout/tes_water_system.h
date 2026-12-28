#pragma once

// Field offsets, Fallout4.exe 1.11.191: TESWaterSystem (GameAddr::TESWaterSystemSingleton; UpdateAndRender 0x1407EC140).

#include <cstdint>

namespace Layout {
namespace TESWaterSystem {
constexpr uintptr_t kActive = 0xA8;  // u8
constexpr uintptr_t kBelow  = 0xB1;  // u8: camera below the surface
constexpr uintptr_t kHeight = 0xB8;  // float: surface height, written while below
}  // namespace TESWaterSystem
}  // namespace Layout
