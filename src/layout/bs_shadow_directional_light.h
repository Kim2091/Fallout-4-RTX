#pragma once

// Field offsets, Fallout4.exe 1.11.191: BSShadowDirectionalLight (from the crash dump).

#include <cstdint>

namespace Layout {
namespace BSShadowDirectionalLight {
constexpr uintptr_t kMapCount      = 0x190;  // u32 shadow-map count
constexpr uintptr_t kMaps          = 0x198;  // ShadowMapData array
constexpr uintptr_t kMapStride     = 0xF0;  // bytes per ShadowMapData
constexpr uintptr_t kCascadeCamera = 0x40;  // ShadowMapData: cascade camera
}  // namespace BSShadowDirectionalLight
}  // namespace Layout
