#pragma once

// Field offsets, Fallout4.exe 1.11.191: BSSubIndexTriShape / BSDynamicTriShape segment data.

#include <cstdint>

namespace Layout {
namespace BSSubIndexTriShape {
constexpr uintptr_t kSegData    = 0x170;  // BSSubIndexTriShape segment data*
constexpr uintptr_t kDynSegData = 0x188;  // BSDynamicTriShape (FaceGen) segment data*
namespace SegmentData {
constexpr uintptr_t kIndexMap    = 0x10;  // ptr; +0x18 u32[] top-level -> record
constexpr uintptr_t kRecords     = 0x18;  // 0x14-byte records
constexpr uintptr_t kTopCount    = 0x2C;  // u32
constexpr uintptr_t kTotal       = 0x30;  // u32
constexpr uintptr_t kUnsegmented = 0x3D;  // u8
constexpr uint32_t  kRecordSize  = 0x14;  // +0x04 numTris, +0x10 u8 hideCount
}  // namespace SegmentData
}  // namespace BSSubIndexTriShape
}  // namespace Layout
