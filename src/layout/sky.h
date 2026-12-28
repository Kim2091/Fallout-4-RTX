#pragma once

// Field offsets, Fallout4.exe 1.11.191: Sky (GameAddr::SkySingleton; the research notes).

#include <cstdint>

namespace Layout {
namespace Sky {
constexpr uintptr_t kCurrentWeather  = 0x48;  // TESWeather* (Papyrus GetCurrentWeather)
constexpr uintptr_t kOutgoingWeather = 0x50;  // TESWeather* (GetOutgoingWeather)
constexpr uintptr_t kSun             = 0x80;  // Sun* (1.11.240, the sun-path recording of 2026-12-02)
constexpr uintptr_t kMasser          = 0x90;  // Moon*
constexpr uintptr_t kSecunda         = 0x98;  // Moon*
constexpr uintptr_t kTransitionPct   = 0x360;  // float, 1 = fully current
constexpr uintptr_t kMode            = 0x36C;  // int, 3 = full exterior sky
// The weather's sunlight colour for the hour (NiColor; 1.11.240, recorded
// 2026-12-02 through a day: white at midday, orange and dim at 8:00 and 19:00,
// 0 from 20:00).
constexpr uintptr_t kSunlightColor   = 0xE4;
// Lightning (1.11.240, found 2026-12-02 by recording the Sky object every
// 5 ms through a rad storm: 3 strikes in 75 s, nothing else moved with them).
constexpr uintptr_t kLightningFlash  = 0x378;  // float: 1 at a strike, back to 0 in ~0.25 s
constexpr uintptr_t kLightningTime   = 0x380;  // u32: the game's time of the last strike
// The live, blended look (1.11.240, found 2026-12-02 from a dump_sky recording
// through Clear, Foggy, Overcast and Dusty at 12:00 and 18:30, matched against
// the weathers' NAM0 and FNAM records). The values follow the time of day and
// the weather transition; far fog colours carry the engine's 1.4 HDR scale.
constexpr uintptr_t kColors          = 0xA8;   // NiColor[19], NAM0 order (kColor*)
constexpr uintptr_t kFogNear         = 0x328;  // float, game units: fog starts
constexpr uintptr_t kFogFar          = 0x32C;  // float, game units: fog reaches its max
constexpr uintptr_t kFogPower        = 0x34C;  // float: fog = max * ((d - near) / (far - near))^power
constexpr uintptr_t kFogMax          = 0x350;  // float: the fog's opacity cap
constexpr int kColorFogNear  = 1;
constexpr int kColorAmbient  = 3;
constexpr int kColorSunlight = 4;
constexpr int kColorFogFar   = 12;
}  // namespace Sky
}  // namespace Layout
