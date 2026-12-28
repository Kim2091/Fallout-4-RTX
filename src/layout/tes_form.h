#pragma once

// Field offsets, Fallout4.exe 1.11.191: TESForm (F4SE GameForms.h).

#include <cstdint>

namespace Layout {
namespace TESForm {
constexpr uintptr_t kFormFlags = 0x10;  // u32: 0x20 deleted, 0x800 disabled
constexpr uintptr_t kFormID    = 0x14;  // u32
constexpr uintptr_t kFormType  = 0x1A;  // u8
}  // namespace TESForm
}  // namespace Layout
