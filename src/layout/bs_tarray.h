#pragma once

// Field offsets, Fallout4.exe 1.11.191: BSTArray<T> / tArray<T>: data, capacity, size.

#include <cstdint>

namespace Layout {
namespace BSTArray {
constexpr uintptr_t kData = 0x00;  // T*
constexpr uintptr_t kSize = 0x10;  // u32
}  // namespace BSTArray
}  // namespace Layout
