#pragma once

// Field offsets, Fallout4.exe 1.11.191: Render-target bookkeeping the face-customization finish uses
// (GameAddr::RenderTargetSlotOwner / RenderTargetManager): the owner maps a
// target id through its slot table; the manager holds the textures.
//
// Per version: before Next-Gen the owner's slot table sits 0x30 earlier
// (1.10.163: LockTextureType 0x141D329B0 and GetRenderData 0x141D32910 index
// +0xDC4). The manager offsets are the same in every version.

#include "game_addresses.h"

#include <cstdint>

namespace Layout {
namespace RenderTargetManager {
inline uintptr_t SlotTable() { return GameAddr::PreNextGen() ? 0xDC4 : 0xDF4; }  // owner: uint32 slot per target id
constexpr uintptr_t kTextureBase  = 0xA68;  // manager: ID3D11Texture2D* of slot 0
constexpr uintptr_t kTargetStride = 0x30;  // manager: bytes per slot
}  // namespace RenderTargetManager
}  // namespace Layout
