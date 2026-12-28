#pragma once

// Field offsets, Fallout4.exe 1.11.191: TESObjectLAND.

#include <cstdint>

namespace Layout {
namespace TESObjectLAND {
constexpr uintptr_t kQuadrants = 0x40;  // BSMultiBoundNode*[4]
}  // namespace TESObjectLAND
}  // namespace Layout
