#pragma once

// Field offsets, Fallout4.exe 1.11.191: ShadowSceneNode (GameAddr::ShadowSceneNodeSingleton). Both arrays are
// BSTArray<BSLight*> (bs_tarray.h); getters 0x1421B40F0 / 0x1421B4110.

#include <cstdint>

namespace Layout {
namespace ShadowSceneNode {
constexpr uintptr_t kLights       = 0x158;  // non-shadow lights
constexpr uintptr_t kShadowLights = 0x170;  // shadow lights
// Written each frame by Precipitation::Update (1.10.163 0x649480, 1.10.984 0x663E00, 1.11.240 0x6B7A50; the same offsets).
constexpr uintptr_t kWorldWetness = 0x2F8;  // float 0..1: +0.03 per second in rain, -0.02 after it
}  // namespace ShadowSceneNode
}  // namespace Layout
