#pragma once

// Field offsets, Fallout4.exe 1.11.191: BSFadeNode.

#include <cstdint>

namespace Layout {
namespace BSFadeNode {
constexpr uintptr_t kOwnerRef = 0x110;  // TESObjectREFR* on a ref's root
}  // namespace BSFadeNode
}  // namespace Layout
