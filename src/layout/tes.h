#pragma once

// Field offsets, Fallout4.exe 1.11.191: TES (GameAddr::TESSingleton).

#include <cstdint>

namespace Layout {
namespace TES {
constexpr uintptr_t kGridCells     = 0x18;  // GridCellArray*
constexpr uintptr_t kCellContainer = 0x20;  // NiNode every attached exterior cell root hangs under
constexpr uintptr_t kLodRootNode   = 0x28;  // node read as a LOD root (ReadLodRoots)
constexpr uintptr_t kCenterCellX   = 0x48;  // s32 centre cell (0x7FFFFFFF = none)
constexpr uintptr_t kCenterCellY   = 0x4C;  // s32
constexpr uintptr_t kInteriorCell  = 0x58;  // TESObjectCELL* while in an interior
constexpr uintptr_t kWorldSpace    = 0xD8;  // TESWorldSpace* (current worldspace)
}  // namespace TES
}  // namespace Layout
