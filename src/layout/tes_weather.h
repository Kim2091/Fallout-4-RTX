#pragma once

// Field offsets, Fallout4.exe 1.11.191: TESWeather (TESWeather::Load, vtable slot 9, 0x14056CFC0).

#include <cstdint>

namespace Layout {
namespace TESWeather {
constexpr uintptr_t kData = 0xA6C;  // DATA (20 bytes); classification flag byte at +0xA77
}  // namespace TESWeather
}  // namespace Layout
