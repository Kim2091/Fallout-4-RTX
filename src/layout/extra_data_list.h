#pragma once

// Field offsets, Fallout4.exe 1.11.191: ExtraDataList / BSExtraData (the engine's GetByType, 0x1402A0030, walks
// the same chain).

#include <cstdint>

namespace Layout {
namespace ExtraDataList {
constexpr uintptr_t kHead = 0x08;  // BaseExtraList head: first BSExtraData*
}  // namespace ExtraDataList
namespace BSExtraData {
constexpr uintptr_t kNext     = 0x08;  // BSExtraData*
constexpr uintptr_t kType     = 0x12;  // u8
constexpr uintptr_t kPayload  = 0x18;  // first field (ExtraLight: NiPointer<NiLight>)
constexpr uintptr_t kPayload2 = 0x1C;  // second float (ExtraLightData: fade delta)
}  // namespace BSExtraData
// ExtraLight (type 0x29, 0x30 bytes; ctor 0x1402A3150, get 0x14027F8C0).
namespace ExtraLight {
constexpr uintptr_t kNiLight     = 0x18;  // NiPointer<NiLight>
constexpr uintptr_t kBSLight     = 0x20;  // NiPointer<BSLight>
constexpr uintptr_t kWantDimmer  = 0x28;  // float, 1.0 by default
}  // namespace ExtraLight
}  // namespace Layout
