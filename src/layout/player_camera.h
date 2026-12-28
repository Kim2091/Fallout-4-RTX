#pragma once

// Field offsets, Fallout4.exe 1.11.191: PlayerCamera and FirstPersonState.
// FirstPersonState::Update 0x14101FFC0 and GetTranslation 0x141020B20 read
// and write these.

#include <cstdint>

namespace Layout {
namespace PlayerCamera {
constexpr uintptr_t kCurrentState     = 0x28;  // TESCameraState* (IsInState 0x14102B090)
// cameraStates[]: one TESCameraState* per state, slot 0 = FirstPersonState
// (filled by 0x141024F50; slot 4 = IronSightsState at +0x100).
constexpr uintptr_t kFirstPersonState = 0xE0;
constexpr int       kStateCount       = 13;
// cameraStates[1], the idle camera (AutoVanityState). Entered by the idle
// event handler (PlayerCamera's sink at +0x48, vtable slot 1: 1.11.240 RVA
// 0x1026500, 1.10.163 RVA 0x1249C90) and left by its non-idle event.
constexpr uintptr_t kAutoVanityState   = 0xE8;
// uint8: 1 = the idle event may start the idle camera. The handler reads it
// as sink + 0x15C and returns when it is 0. The game sets it to
// !bDisableAutoVanityMode:Camera when the camera is made, changes its state or
// loads. Checked on 1.11.240 and 1.10.163 only.
constexpr uintptr_t kAutoVanityAllowed = 0x1A4;
}  // namespace PlayerCamera

namespace FirstPersonState {
constexpr uintptr_t kCamera   = 0x18;  // PlayerCamera* owning the state
constexpr uintptr_t kNiCamera = 0x50;  // NiCamera under the 1P "Camera" bone (or the bone)
constexpr uintptr_t kAdsBlend = 0x78;  // float 0..1: aim-down-sights blend
}  // namespace FirstPersonState
}  // namespace Layout
