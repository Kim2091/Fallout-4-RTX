#pragma once

// Field offsets, Fallout4.exe 1.11.191: TESObjectWEAP, its instance data and
// BGSZoomData. The zoom accessors 0x1404786A0 / 0x1404787D0 read the zoom
// data from the instance first and from the form otherwise.

#include <cstdint>

namespace Layout {
namespace TESObjectWEAP {
constexpr uint8_t   kFormType = 0x2B;   // TESForm::formType of a WEAP
constexpr uintptr_t kZoomData = 0x228;  // BGSZoomData* (form default)
}  // namespace TESObjectWEAP

namespace WeaponInstanceData {
constexpr uintptr_t kZoomData = 0x90;  // BGSZoomData* (with mods applied)
}  // namespace WeaponInstanceData

namespace BGSZoomData {
constexpr uintptr_t kFovMult      = 0x20;  // float
constexpr uintptr_t kCameraOffset = 0x2C;  // float x, y, z in the 1P NiCamera's axes
}  // namespace BGSZoomData
}  // namespace Layout
