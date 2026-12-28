#pragma once

// Field offsets, Fallout4.exe 1.11.191: BSFixedString pool entry.

#include <cstdint>

namespace Layout {
namespace BSFixedString {
constexpr uintptr_t kEntryState    = 0x08;    // u32: refcount and flags
constexpr uintptr_t kEntryExternal = 0x10;    // Entry* holding the characters when kStateExternal is set
constexpr uintptr_t kEntryChars    = 0x18;    // characters of a pool entry
constexpr uint32_t  kStateExternal = 0x4000;  // the characters live in the kEntryExternal entry
constexpr uint32_t  kStateWide     = 0x8000;  // the characters are UTF-16
}  // namespace BSFixedString
}  // namespace Layout
