#pragma once

// Field offsets, Fallout4.exe 1.11.191: NiParticlesData (LoadBinary 0x1416F3320, dtor
// 0x1416F4940, builder 0x14182EEB0), reached from NiParticles (a BSGeometry, type 1).

#include <cstdint>

namespace Layout {
namespace NiParticlesData {
constexpr uintptr_t kMaxCount       = 0x12;  // u16 max particles
constexpr uintptr_t kActiveCount    = 0x14;  // u16 active particles
constexpr uintptr_t kPositions      = 0x38;  // float3* (system local)
constexpr uintptr_t kColors         = 0x40;  // NiColorA* (optional)
constexpr uintptr_t kRadii          = 0x48;  // float*
constexpr uintptr_t kSizes          = 0x50;  // float*
constexpr uintptr_t kRotationAngles = 0x58;  // float* radians (optional)
constexpr uintptr_t kSubtexRects    = 0x68;  // float4*
constexpr uintptr_t kSubtexIndices  = 0x70;  // u8* per particle
constexpr uintptr_t kSubtexCount    = 0x78;  // u32
constexpr uintptr_t kAspect         = 0x7C;  // float aspect ratio
constexpr uintptr_t kAspect2        = 0x80;  // float speed-to-aspect aspect 2
constexpr uintptr_t kSpeed1         = 0x84;  // float
constexpr uintptr_t kSpeed2         = 0x88;  // float
constexpr uintptr_t kAspectFlags    = 0x8C;  // u16: 0x1 velocity-aligned, 0x100 speed-to-aspect
constexpr uintptr_t kParticleInfo   = 0x90;  // NiPSysData only: 32-byte records, fields below
namespace ParticleInfo {
constexpr uintptr_t kAge      = 0x0C;  // float
constexpr uintptr_t kLifespan = 0x10;  // float
}  // namespace ParticleInfo
}  // namespace NiParticlesData
namespace NiParticles {
constexpr uintptr_t kData = 0x160;  // NiParticlesData*
}  // namespace NiParticles
}  // namespace Layout
