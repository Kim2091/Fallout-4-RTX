#pragma once

// Field offsets, Fallout4.exe 1.11.191: NiCamera.

#include <cstdint>

namespace Layout {
namespace NiCamera {
constexpr uintptr_t kFrustum = 0x160;  // NiFrustum: float left, right, top, bottom, near, far
constexpr uintptr_t kFrustumOrtho = 0x178;  // uint8 (NiFrustum::bOrtho)
constexpr uintptr_t kPort = 0x184;  // NiRect<float> viewport: left, right, top, bottom (0..1, y up)
}  // namespace NiCamera
}  // namespace Layout
