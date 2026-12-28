#pragma once

// Field offsets, Fallout4.exe 1.11.191: NiAVObject (F4SE NiObjects.h).

#include <cstdint>

namespace Layout {
namespace NiAVObject {
constexpr uintptr_t kName           = 0x10;  // BSFixedString m_name (NiObjectNET)
constexpr uintptr_t kParent         = 0x28;  // NiNode* m_parent
constexpr uintptr_t kLocalTranslate = 0x60;  // NiPoint3 local translate
constexpr uintptr_t kWorldRotate    = 0x70;  // NiMatrix43 world rotation (rows of 0x10)
constexpr uintptr_t kWorldTranslate = 0xA0;  // NiPoint3 world translate
constexpr uintptr_t kWorldScale     = 0xAC;  // float world scale
constexpr uintptr_t kFlags          = 0x108;  // u64: bit 0 app-culled, bit 14 top fade node
}  // namespace NiAVObject
}  // namespace Layout
