#pragma once

// Field offsets, Fallout4.exe 1.11.191: TESObjectREFR (F4SE GameReferences.h STATIC_ASSERTs where noted), and the
// LoadedData block it points at.

#include <cstdint>

namespace Layout {
namespace TESObjectREFR {
constexpr uintptr_t kParentCell    = 0xB8;  // TESObjectCELL* (F4SE STATIC_ASSERT)
constexpr uintptr_t kRotation      = 0xC0;  // Euler radians (3 floats)
constexpr uintptr_t kPosition      = 0xD0;  // NiPoint3 (3 floats)
constexpr uintptr_t kBaseForm      = 0xE0;  // TESForm*
constexpr uintptr_t kLoadedData    = 0xF0;  // LoadedData* (unkF0)
constexpr uintptr_t kExtraDataList = 0x100;  // ExtraDataList*
constexpr uintptr_t kScale         = 0x108;  // u16, hundredths (read as such at 0x1404FF547)
}  // namespace TESObjectREFR
namespace LoadedData {
constexpr uintptr_t kRootNode = 0x08;  // NiNode* (Get3D 0x14050D9D0)
}  // namespace LoadedData
}  // namespace Layout
