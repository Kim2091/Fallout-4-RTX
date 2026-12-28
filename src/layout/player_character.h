#pragma once

// Field offsets, Fallout4.exe 1.11.191: PlayerCharacter. F4SE GameReferences.h pins the neighbours (playerEquipData
// 0xB70 / tints 0xD00 STATIC_ASSERTs).

#include <cstdint>

namespace Layout {
namespace PlayerCharacter {
constexpr uintptr_t kFirstPersonSkeleton = 0xB78;  // NiNode*
// Actor fields the 1st-person camera reads (FirstPersonState::GetTranslation 0x141020B20).
constexpr uintptr_t kActorStateFlags = 0x134;  // u32; (low byte & 0xE) > 5 = weapon drawn
constexpr uintptr_t kCurrentProcess  = 0x300;  // AIProcess*
}  // namespace PlayerCharacter
}  // namespace Layout
