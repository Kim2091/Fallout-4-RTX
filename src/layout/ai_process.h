#pragma once

// Field offsets, Fallout4.exe 1.11.191: AIProcess and its equipped-item list.
// AIProcess::GetCurrentWeapon 0x140CF2BC0 walks these.

#include <cstdint>

namespace Layout {
namespace AIProcess {
constexpr uintptr_t kMiddleHigh = 0x08;  // MiddleHighProcessData*
}  // namespace AIProcess

namespace MiddleHighProcessData {
constexpr uintptr_t kEquippedItems     = 0x288;  // EquippedItem* (BSTArray data)
constexpr uintptr_t kEquippedItemCount = 0x298;  // u32
}  // namespace MiddleHighProcessData

namespace EquippedItem {
constexpr uintptr_t kSize       = 0x28;
constexpr uintptr_t kForm       = 0x00;  // TESForm* (BGSObjectInstance::object)
constexpr uintptr_t kInstance   = 0x08;  // TBO_InstanceData* (BGSObjectInstance::instanceData)
constexpr uintptr_t kEquipIndex = 0x18;  // u32 BGSEquipIndex
}  // namespace EquippedItem
}  // namespace Layout
