#pragma once

// Field offsets, Fallout4.exe 1.11.191: GridCellArray (TES +0x18).

#include <cstdint>

namespace Layout {
namespace GridCellArray {
constexpr uintptr_t kDimension = 0x10;  // int32 (= uGridsToLoad)
constexpr uintptr_t kCells     = 0x18;  // TESObjectCELL** (flat dim*dim)
}  // namespace GridCellArray
}  // namespace Layout
