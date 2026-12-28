#pragma once

// Field offsets, Fallout4.exe 1.11.240 and 1.10.163 (both checked 2026-12-19,
// constructor 0x17D0950 / GOG 0x1CBC450, destructor 0x17D0AC0 / GOG 0x1CBC5B0):
// BSPortalGraph, the interior room/portal culling graph of a cell
// (LoadedCellData::kPortalGraph).
//
// A room-marker reference becomes a BSMultiBoundRoom (TESObjectCELL attach,
// 1.11.240 0x4E9370 -> room ctor 0x17B86E0 -> AddRoom 0x17D0E60, which appends
// to the array at +0x40). References inside a room are attached as children of
// the room node (parent picked by 0x4EC690), and the rooms are not attached
// under the cell root: the scene walk from the cell container never reaches
// them, only this list does. Portal-marker references get a BSPortalSharedNode
// for the geometry between two rooms, attached under the "Shared Portal
// Geometry" node at +0x70.

#include <cstdint>

namespace Layout {
namespace BSPortalGraph {
constexpr uintptr_t kRooms       = 0x40;  // BSTArray<BSMultiBoundRoom*>: data pointer
constexpr uintptr_t kRoomCount   = 0x50;  // u32 size of that array
constexpr uintptr_t kSharedNode  = 0x70;  // NiNode* "Shared Portal Geometry" (children: BSPortalSharedNode)
constexpr uintptr_t kCellFormId  = 0xC0;  // u32 form id of the owning cell
}  // namespace BSPortalGraph
}  // namespace Layout
