#pragma once

// Field offsets, Fallout4.exe 1.11.191: NiNode (NiTArray of children at +0x120, as asset_keys.cpp walks it).

#include <cstdint>

namespace Layout {
namespace NiNode {
constexpr uintptr_t kChildData  = 0x128;  // NiAVObject**
constexpr uintptr_t kChildCount = 0x132;  // u16 first empty slot
}  // namespace NiNode
}  // namespace Layout
