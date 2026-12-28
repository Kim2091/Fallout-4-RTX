#pragma once

// Field offsets, Fallout4.exe 1.11.240: Sun (Sky +0x80; recorded hour by hour, 2026-12-02).

#include <cstdint>

namespace Layout {
namespace Sun {
constexpr uintptr_t kRoot = 0x08;  // NiNode*: its local translate is the sun's place in the sky (sky-local x east, y north, z up)
}  // namespace Sun
}  // namespace Layout
