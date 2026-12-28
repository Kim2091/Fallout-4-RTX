#pragma once

// Field offsets, Fallout4.exe 1.11.191: BSGeometry (F4SE BSGeometry.h).

#include <cstdint>

namespace Layout {
namespace BSGeometry {
constexpr uintptr_t kModelBound     = 0x120;  // NiBound: center, radius (LoadBinary 0x1416D4980 reads it here)
constexpr uintptr_t kAlphaProperty  = 0x130;  // NiAlphaProperty*
constexpr uintptr_t kShaderProperty = 0x138;  // BSShaderProperty*
constexpr uintptr_t kSkinInstance   = 0x140;  // BSSkin::Instance*
constexpr uintptr_t kGeometryType   = 0x158;  // u8: 1 NiParticles, 2 BSStripParticleSystem, 3 BSTriShape, 4 BSDynamicTriShape, 5 BSMergeInstancedTriShape, 8 BSSubIndexTriShape (effect_geometry_type.h)
}  // namespace BSGeometry
namespace BSTriShape {
constexpr uintptr_t kNumTriangles = 0x160;  // u32
constexpr uintptr_t kNumVertices  = 0x164;  // u16
}  // namespace BSTriShape
}  // namespace Layout
