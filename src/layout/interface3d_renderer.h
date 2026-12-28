#pragma once

// Field offsets, Fallout4.exe 1.11.191: Interface3D::Renderer.
// kMainGeometry is confirmed in every supported version by the main-screen
// render's checked prologue (cmp qword [rcx+80h], 0). Every other field is known for
// 1.10.984, 1.11.191 and 1.11.240, whose renderer code is the same once addresses are masked,
// and for 1.10.163, whose renderer code (another compiler) reads and writes every one of
// them at the same offsets (docs/game-versions.md, ScreenFieldsKnown).

#include "game_addresses.h"

#include <cstdint>

namespace Layout {
namespace Interface3DRenderer {
// uint32: 0 = 3D drawn into the frame (menu 3D such as the lockpicking lock),
// 1 = menu on a pooled Pip-Boy/terminal target, 2/3 = a screen model (HUD glass
// quad, loading-screen model) textured with the menu target.
constexpr uint32_t kModeObject3D = 0, kModePooledMenu = 1;
constexpr uintptr_t kMode = 0x60;
constexpr uintptr_t kSizeClass = 0x68;           // uint32: menu target size; 1 = the interface target
constexpr uint32_t kSizeClassInterface = 1;
constexpr uintptr_t kScreenGeometryMode = 0x6C;  // uint8: 1 = the target is painted onto kScreenGeometry
constexpr uintptr_t kScreenGeometry = 0x78;      // geometry in the world the menu is painted onto
constexpr uintptr_t kMainGeometry = 0x80;  // node the main-screen render draws (null: it returns at once)
constexpr uintptr_t kUseFarCamera = 0x58;      // uint8: the main-screen render uses kCameraNativeFar
constexpr uintptr_t kScreenShapes = 0x90;      // BSTArray<BSGeometry*>: the shapes tagged as the menu's screen
constexpr uintptr_t kScreenShapeCount = 0xA0;  // uint32: entries of kScreenShapes
constexpr uintptr_t kCameraNative = 0x1B0;     // NiCamera* "UI Camera (Native)"
constexpr uintptr_t kCameraNativeFar = 0x1B8;  // NiCamera* "UI Camera (Native/Far)"
constexpr uintptr_t kName = 0x208;  // BSFixedString (pool entry)
constexpr uint32_t kVersion1_10_163 = 0x010A0A30, kVersion1_10_984 = 0x010A3D80,
                   kVersion1_11_191 = 0x010B0BF0, kVersion1_11_240 = 0x010B0F00;  // GameVersion() packing
inline bool ScreenFieldsKnown() {
    const uint32_t v = GameAddr::GameVersion();
    return v == kVersion1_10_163 || v == kVersion1_10_984 || v == kVersion1_11_191 || v == kVersion1_11_240;
}
// The versions ScreenFieldsKnown() accepts, for log lines.
constexpr const char* kScreenFieldsVersions = "1.10.163, 1.10.984, 1.11.191 and 1.11.240";
}  // namespace Interface3DRenderer
}  // namespace Layout
