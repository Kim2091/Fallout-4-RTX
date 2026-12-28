#pragma once

// Field offsets, Fallout4.exe 1.11.191: NiAlphaProperty.

#include <cstdint>

namespace Layout {
namespace NiAlphaProperty {
constexpr uintptr_t kFlags = 0x28;  // u16: src blend (>> 1) & 0xF, dst (>> 5) & 0xF
}  // namespace NiAlphaProperty
}  // namespace Layout
