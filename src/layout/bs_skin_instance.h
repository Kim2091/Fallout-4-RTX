#pragma once

// Field offsets, Fallout4.exe 1.11.191: BSSkin::Instance and BSSkin::BoneData (F4SE BSSkin.h, STATIC_ASSERT-anchored).

#include <cstdint>

namespace Layout {
namespace BSSkinInstance {
constexpr uintptr_t kBones           = 0x10;  // tArray (count at +0x20)
constexpr uintptr_t kWorldTransforms = 0x28;  // tArray (count at +0x38)
constexpr uintptr_t kBoneData        = 0x40;  // BSSkin::BoneData*
// Per-bone axis scales (F4SE unk50): float4 {on, y, z, pad} per
// worldTransforms entry, or null. Written by the actor's body-weight pass
// (RACE bone scale modifiers, BSMS) and folded into the bone palette by the
// renderer: when on > 0.5 the bone's world rotation rows are scaled by
// scale * {on, y, z}. 1.11.240: writer 0x1416D8570, palette 0x14182E2E4.
constexpr uintptr_t kAxisScales      = 0x50;
namespace BoneData {
constexpr uintptr_t kTransforms  = 0x10;  // tArray (count at +0x20)
constexpr uintptr_t kEntryStride = 0x50;  // NiBound 0x10, then NiTransform 0x40
constexpr uintptr_t kEntryXf     = 0x10;  // NiTransform within an entry
}  // namespace BoneData
}  // namespace BSSkinInstance
}  // namespace Layout
