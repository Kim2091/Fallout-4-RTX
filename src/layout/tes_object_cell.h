#pragma once

// Field offsets, Fallout4.exe 1.11.191: TESObjectCELL.

#include <cstdint>

namespace Layout {
namespace TESObjectCELL {
constexpr uintptr_t kFlags      = 0x40;  // u16: 0x0001 interior
constexpr uintptr_t kCellState  = 0x44;  // u8: 8 = attached (end of 0x1404D00B0)
constexpr uintptr_t kLand       = 0x58;  // TESObjectLAND*
constexpr uintptr_t kObjectList = 0x70;  // tArray<TESObjectREFR*>
constexpr uintptr_t kWorldSpace = 0xC8;  // TESWorldSpace*
constexpr uintptr_t kLoadedData = 0xD0;  // loaded-cell data (null while unloaded)
}  // namespace TESObjectCELL

// The cell's loaded data (TESObjectCELL +0xD0). Same in 1.11.240 and 1.10.163:
// the portal-graph getter is `mov rax,[rcx+0xD0]; test; mov rax,[rax+0x1B8]`
// (1.11.240 RVA 0x4D9E40, 1.10.163 GOG RVA 0x3C2980).
namespace LoadedCellData {
constexpr uintptr_t kPortalGraph = 0x1B8;  // BSPortalGraph* (rooms and portals; interiors with room markers)
}  // namespace LoadedCellData
}  // namespace Layout
