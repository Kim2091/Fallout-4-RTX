#include "weather_bridge.h"
#include "bs_extraction.h"
#include "config.h"
#include "exposure_step.h"
#include "game_addresses.h"
#include "imagespace_bridge.h"
#include "layout/moon.h"
#include "layout/ni_av_object.h"
#include "layout/shadow_scene_node.h"
#include "layout/sky.h"
#include "layout/sun.h"
#include "layout/tes_form.h"
#include "layout/tes_weather.h"
#include "light_rules.h"
#include "loading_menu_watch.h"
#include "remix_renderer.h"
#include "window_lights_game.h"

#include "f4se/GameForms.h"
#include "f4se/PluginAPI.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>

namespace {
    constexpr float kPi = 3.14159265358979323846f;

    // Bethesda-hardcoded TES4-record formID for the GameHour TESGlobal.
    // Same value across TES4/Skyrim/FO4; cannot be removed or replaced by
    // mods because the engine reads it from a fixed slot at startup.
    constexpr UInt32 kGameHourFormID = 0x00000038;

    // ---- Fallout4.exe 1.11.191 layouts (the research notes) ----
    // Sky singleton pointer (GameAddr::SkySingleton): Sky::GetSingleton
    // (0x1402F2410) reads and lazily creates it; we only read it, so a null
    // means "no sky yet".
    // Papyrus Weather natives: GetCurrentWeather reads +0x48, GetOutgoingWeather
    // +0x50, GetCurrentWeatherTransition +0x360 (float, 1 = fully current),
    // GetSkyMode +0x36C (3 = full exterior sky).
    constexpr uintptr_t kSkyCurrentWeather  = Layout::Sky::kCurrentWeather;
    constexpr uintptr_t kSkyOutgoingWeather = Layout::Sky::kOutgoingWeather;
    constexpr uintptr_t kSkyTransitionPct   = Layout::Sky::kTransitionPct;
    constexpr uintptr_t kSkyMode            = Layout::Sky::kMode;
    constexpr int       kSkyModeFull        = 3;
    // TESWeather::Load (vtable slot 9, 0x14056CFC0): DATA (20 bytes) is copied
    // to +0xA6C (Papyrus GetClassification tests the flag byte at +0xA77).
    // TESForm::formID is at +0x14.
    constexpr uintptr_t kFormId             = Layout::TESForm::kFormID;
    constexpr uintptr_t kWeatherData        = Layout::TESWeather::kData;

    // DATA byte index of the classification flags.
    constexpr int kDataFlags          = 11;
    // Classification flags, tested in the game's order (GetClassification).
    constexpr uint8_t kFlagPleasant = 0x01;
    constexpr uint8_t kFlagCloudy   = 0x02;
    constexpr uint8_t kFlagRainy    = 0x04;
    constexpr uint8_t kFlagSnow     = 0x08;  // set on the Glowing Sea fog and rad storm weathers

    // Queued, never pushed into the runtime from here: the Remix API is
    // owned by the Remix thread. Historically the direct path also blocked
    // on a frame-long API mutex and starved this game-thread call for 20+
    // seconds at a time (observed 2026-07-02: gameFrames=0 perf windows; the
    // user-visible "game freezes until I alt-tab" symptom). That mutex is
    // gone, but the hand-off stays -- it is a microsecond map insert, and
    // OnFrame applies it on the thread that owns the API.
    // Failure logging (key missing in fork) happens at the drain site.
    void PushFloat(const char* key, float value) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%.4f", value);
        RemixRenderer::QueueConfigVariable(key, buf);
    }

    // ------------------------------------------------------ sky directions --
    //
    // A direction in the game's sky (sky-local: x east, y north, z up) as the
    // runtime's sun / moon rotation, in degrees. The chain:
    //   - NUMOS (renderer.cpp, atmosphere args) turns rotation r and elevation e
    //     into the Y-up direction (cos e sin r, sin e, cos e cos r); with
    //     rtx.zUp = True (rtx.conf) it goes back to the world by swapping its y
    //     and z: Remix world (cos e sin r, cos e cos r, sin e). Rotation 0 is
    //     Remix +Y, 90 is Remix +X.
    //   - The plugin's Remix world is the game's with X and Y swapped (camera.cpp:
    //     Remix X = game Y, north; Remix Y = game X, east).
    // So rotation 0 is game east, 90 north, 180 west, 270 south, and
    // r = atan2(north, east). [GameSky] SunSource=0 keeps the plugin's old
    // atan2(east, north) (a compass bearing), which mirrors the sky about the
    // north-east line: the noon sun in the south showed in the west, the
    // morning sun in the east showed in the north. A mirror, not a turn: the
    // error was about 90 deg in bearing at the 13:00 peak, about 4 deg at 16:00
    // and nearly opposite at 10:00.
    // [GameSky] SunRotationOffset turns the result clockwise seen from above
    // (compass degrees: east toward south). Rotation runs counter-clockwise in
    // the plugin's mirrored world, so it is subtracted; under SunSource=0 the
    // old bearing is clockwise in the game's axes and it is added.
    float RemixRotationDeg(float east, float north) {
        const bool legacy = g_config.gameSkySunSource <= 0;
        const float rad = legacy ? std::atan2(east, north) : std::atan2(north, east);
        const float offset = legacy ? g_config.gameSkySunRotationOffset : -g_config.gameSkySunRotationOffset;
        float deg = std::fmod(rad * (180.0f / kPi) + offset, 360.0f);
        if (deg < 0.0f) deg += 360.0f;
        return deg;
    }

    // ------------------------------------------------------- the game's sun --
    //
    // Counts WeatherBridge::SignalWorldChange calls (worldspace / interior
    // changes, loads, new game): the sun's handover snaps across them.
    std::atomic<uint32_t> g_sunWorldEpoch { 0 };
    //
    // The game's sun object (Sky +0x80) places its root node in the sky every
    // frame (local translate, sky-local x east, y north, z up); the game lights
    // the world from there. Recorded hour by hour on 1.11.240 (2026-12-02): by
    // day it runs the path the modelled sun below follows; at night the game
    // parks it near the horizon, so it is used by day only.
    struct GameSunState {
        int   mode = 0;          // Sky mode (3 = full exterior sky)
        bool  present = false;   // a sun object with a root node
        bool  culled = false;    // its root node is app-culled (logged only)
        float pos[3] = {};       // sky-local place
    };

    bool ReadGameSunGuarded(GameSunState* st) {
        __try {
            const uintptr_t skyPP = GameAddr::Addr(GameAddr::SkySingleton);
            if (!skyPP) return false;
            const uintptr_t sky = *reinterpret_cast<const uintptr_t*>(skyPP);
            if (!sky) return false;
            st->mode = *reinterpret_cast<const int*>(sky + kSkyMode);
            const uintptr_t sun = *reinterpret_cast<const uintptr_t*>(sky + Layout::Sky::kSun);
            if (!sun) return true;
            const uintptr_t node = *reinterpret_cast<const uintptr_t*>(sun + Layout::Sun::kRoot);
            if (!node) return true;
            st->present = true;
            st->culled = (*reinterpret_cast<const uint64_t*>(node + Layout::NiAVObject::kFlags) & 1u) != 0;
            for (int i = 0; i < 3; ++i) {
                st->pos[i] = *reinterpret_cast<const float*>(node + Layout::NiAVObject::kLocalTranslate + 4 * i);
            }
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    float ElevationDeg(const float dir[3]) {
        return std::atan2(dir[2], std::sqrt(dir[0] * dir[0] + dir[1] * dir[1])) * (180.0f / kPi);
    }

    // 0 at or below lo, 1 at or above hi, smooth in between.
    float SmoothRamp(float x, float lo, float hi) {
        const float t = (std::min)((std::max)((x - lo) / (hi - lo), 0.0f), 1.0f);
        return t * t * (3.0f - 2.0f * t);
    }

    // The modelled sun path: the game's sun object recorded hour by hour on
    // 1.11.240 (2026-12-02). By day a straight-sided path:
    // east to west at a steady rate, up to a peak at 13:00 and down again,
    // offset to the south; it crosses the horizon at 7:00 and 19:00 (the
    // middles of that climate's sunrise 5:00-9:00 and sunset 17:00-21:00
    // windows) and peaks at about 62 deg (35 deg at 10:00, 10 at 18:00). At
    // night the game parks its sun near the horizon; here the path continues
    // below it, mirrored, so the night has a deep sun.
    constexpr float kPathPeakHour   = 13.0f;
    constexpr float kPathHalfDay    = 6.0f;     // peak to horizon, hours
    constexpr float kPathPeakHeight = 600.0f;   // sky-local units at the peak
    constexpr float kPathSouth      = -325.0f;  // the path's constant y
    constexpr float kPathRate       = kPathPeakHeight / kPathHalfDay;

    // The path's sky-local place at a game hour (any real number; wrapped).
    void ModelSunPlace(float hour, float out[3]) {
        const float h = std::fmod(std::fmod(hour, 24.0f) + 24.0f, 24.0f);
        const float d = std::fmod(h - kPathPeakHour + 36.0f, 24.0f) - 12.0f;  // -12..12 hours from the peak
        const float ad = std::fabs(d);
        out[0] = ad <= kPathHalfDay ? -d * kPathRate : -std::copysign(2.0f * kPathHalfDay - ad, d) * kPathRate;
        out[1] = kPathSouth;
        out[2] = kPathPeakHeight - ad * kPathRate;
    }

    void ModelSunDir(float hour, float out[3]) {
        ModelSunPlace(hour, out);
        const float len = std::sqrt(out[0] * out[0] + out[1] * out[1] + out[2] * out[2]);  // >= 325
        for (int i = 0; i < 3; ++i) out[i] /= len;
    }

    // The day-side hour at which the path stands at an elevation, on the morning
    // (east) or afternoon side. Elevation falls steadily from the peak to the
    // horizon, so a bisection over the hours from the peak finds it.
    float ModelHourAtElevation(float elevationDeg, bool morning) {
        float lo = 0.0f, hi = kPathHalfDay;
        for (int i = 0; i < 24; ++i) {
            const float mid = 0.5f * (lo + hi);
            const float sx = mid * kPathRate;
            const float e = std::atan2(kPathPeakHeight - mid * kPathRate, std::sqrt(sx * sx + kPathSouth * kPathSouth)) *
                            (180.0f / kPi);
            if (e > elevationDeg) lo = mid; else hi = mid;
        }
        const float fromPeak = 0.5f * (lo + hi);
        return kPathPeakHour + (morning ? -fromPeak : fromPeak);
    }

    // The sun's direction (unit, sky-local) at a game hour. [GameSky]
    // SunSource=2 takes the game's sun by day ([GameSky] Enabled=0 turns that
    // off: it acts as SunSource=1, the path alone).
    //
    // The game's sun counts when it is read at a plausible place in the full
    // exterior sky and is not parked: the plugin compares its place every
    // 0.05 game hours, and a sun that did not move while the clock ran is the
    // game's parked night sun. Until the first comparison (after a load or a
    // door) it also needs the path to be less than 6 deg below the horizon.
    // Its share of the direction is a ramp on its own height, 0 at the horizon
    // to 1 at 3 deg up: the game decides when the sun rises and sets, in any
    // climate, not a fixed clock. (The plugin does not read the climate's
    // sunrise and sunset hours: no layout for them is known on these game
    // versions, so this keys on the sun the game draws instead.)
    //
    // The night path is anchored to the game's sun: while the game's sun owns
    // the direction (share 1, 3 deg up or more), the path is shifted in time so
    // it stands at the game's sun's height on the same side of the sky (tau,
    // hours, held at +-6). At dusk tau freezes as the game's sun sinks through
    // 3 deg, so the path takes over from where the game's sun was and goes
    // down at the fitted rate: no climb back up and no early set in a climate
    // whose sunset is not 19:00. At dawn the shifted path may come up before
    // the game's sun (a later sunrise): while the game's sun is read and below
    // 3 deg, a rising path is held 1 deg below the horizon until the game's sun
    // rises and the ramp hands over. A sunrise earlier than the path's blends
    // from the path below the horizon to the game's sun over its first 3 deg.
    // tau goes back to 0 on a world change (another climate).
    //
    // The share moves at most 1 per second, so a share that jumps without a
    // cut (the read failing for a moment, the parked test) glides. Across a
    // cut nothing on screen is continuous, so the share snaps to its target:
    // the full exterior sky coming or going (doors, loads), a world change, or
    // the clock jumping by more than a quarter hour (wait, sleep, set gamehour).
    void ResolveSunDirection(float hour, float out[3]) {
        static float s_share = -1.0f;  // the game sun's share; < 0 before the first call
        static std::chrono::steady_clock::time_point s_last;
        static int s_loggedState = -1;
        static int s_fullSky = -1;
        static uint32_t s_epoch = 0;
        static float s_hour = NAN;
        static float s_tau = 0.0f;           // the path's time shift, hours
        static int s_moving = -1;            // the game's sun: -1 not known yet, 0 parked, 1 moving
        static float s_motionHour = NAN;     // the hour and place it was last compared at
        static float s_motionPos[3] = {};
        static float s_lastGame[3] = {};     // the last plausible game sun direction
        static bool s_haveGame = false;

        GameSunState gs;
        const bool read = g_config.gameSkySunSource >= 2 && g_config.gameSkyEnabled && ReadGameSunGuarded(&gs);
        const int fullSky = (read && gs.mode == kSkyModeFull) ? 1 : 0;

        // Cuts: sky mode, world, clock jump.
        const uint32_t epoch = g_sunWorldEpoch.load(std::memory_order_relaxed);
        float hourStep = 0.0f;
        if (std::isfinite(s_hour) && std::isfinite(hour)) {
            hourStep = std::fabs(hour - s_hour);
            if (hourStep > 12.0f) hourStep = 24.0f - hourStep;  // across midnight
        }
        const bool worldChanged = epoch != s_epoch;
        const bool cut = fullSky != s_fullSky || worldChanged || hourStep > 0.25f;
        if (worldChanged) {
            s_tau = 0.0f;
            s_haveGame = false;
        }
        if (fullSky != s_fullSky || worldChanged) {
            s_moving = -1;
            s_motionHour = NAN;
        }
        s_fullSky = fullSky;
        s_epoch = epoch;
        s_hour = hour;

        // The game's sun: a plausible place only. The recorded path runs
        // 325..690 units from the sky's centre, so anything outside 100..5000
        // (or not finite) is a wrong offset or a stale object: no sun.
        constexpr float kMinSunDistance = 100.0f, kMaxSunDistance = 5000.0f;
        float game[3] = {};
        bool plausible = false;
        if (fullSky && gs.present) {
            const float len = std::sqrt(gs.pos[0] * gs.pos[0] + gs.pos[1] * gs.pos[1] + gs.pos[2] * gs.pos[2]);
            if (std::isfinite(len) && len >= kMinSunDistance && len <= kMaxSunDistance) {
                plausible = true;
                for (int i = 0; i < 3; ++i) game[i] = gs.pos[i] / len;
                for (int i = 0; i < 3; ++i) s_lastGame[i] = game[i];
                s_haveGame = true;
            }
        }
        const float gameElevation = plausible ? ElevationDeg(game) : -90.0f;

        // Parked or moving: the path moves about 5 units in 0.05 game hours.
        if (plausible) {
            if (!std::isfinite(s_motionHour)) {
                s_motionHour = hour;
                for (int i = 0; i < 3; ++i) s_motionPos[i] = gs.pos[i];
            } else {
                float dh = std::fabs(hour - s_motionHour);
                if (dh > 12.0f) dh = 24.0f - dh;
                if (dh >= 0.05f) {
                    const float dx = gs.pos[0] - s_motionPos[0], dy = gs.pos[1] - s_motionPos[1], dz = gs.pos[2] - s_motionPos[2];
                    s_moving = std::sqrt(dx * dx + dy * dy + dz * dz) > 0.5f ? 1 : 0;
                    s_motionHour = hour;
                    for (int i = 0; i < 3; ++i) s_motionPos[i] = gs.pos[i];
                }
            }
        }

        float model[3];
        ModelSunDir(hour + s_tau, model);
        const bool accepted = plausible && s_moving != 0 && (s_moving == 1 || ElevationDeg(model) > -6.0f);
        const float target = accepted ? SmoothRamp(gameElevation, 0.0f, 3.0f) : 0.0f;

        // Below the horizon the game's sun object does not go down: it turns at
        // the horizon and climbs back up on the same side, a mirror image of the
        // path (measured 2026-12-10 on 1.11.240 with the clock stopped: 19:00
        // +0.6, 19:30 +3.8, 19:45 +6.3, 20:00 +8.9, 21:00 +20.6, 21:30 +27.1 deg
        // in the west; 5:30 +14.4, 6:00 +8.8, 6:30 +3.8, 7:00 +0.6 in the east),
        // while the game lights the world as a sun under the horizon (dark blue
        // twilight). Taken as it is, the Remix sun rose again after sunset. So
        // while the path (anchored to the game's sun) is below the horizon the
        // object's height is mirrored: the sun goes down as deep as the game's
        // clock says (-6.3 deg at 19:45 against the path's -6.9). The flip
        // fades in over the path's first 2 deg down, where the object stands
        // within a degree of the horizon, so it never jumps.
        const float below = SmoothRamp(-ElevationDeg(model), 0.0f, 2.0f);
        if (plausible && below > 0.0f) {
            game[2] *= 1.0f - 2.0f * below;
            const float len = std::sqrt(game[0] * game[0] + game[1] * game[1] + game[2] * game[2]);
            if (len > 1e-4f) {
                for (int i = 0; i < 3; ++i) game[i] /= len;
            }
            for (int i = 0; i < 3; ++i) s_lastGame[i] = game[i];
        }

        constexpr float kHandoverPerSecond = 1.0f;
        const auto now = std::chrono::steady_clock::now();
        if (s_share < 0.0f || cut) {
            s_share = target;
        } else {
            const float dt = (std::min)((std::max)(std::chrono::duration<float>(now - s_last).count(), 0.0f), 0.25f);
            const float step = dt * kHandoverPerSecond;
            s_share += (std::min)((std::max)(target - s_share, -step), step);
        }
        s_last = now;

        // Anchor the path to the game's sun while the game's sun owns the
        // direction (the path's weight is then at most 0.001, so the shift
        // never shows as a step).
        if (accepted && below <= 0.0f && target >= 1.0f && s_share >= 0.999f) {
            const float equivalent = ModelHourAtElevation(gameElevation, game[0] > 0.0f);
            float tau = std::fmod(equivalent - hour + 36.0f, 24.0f) - 12.0f;  // -12..12
            s_tau = (std::min)((std::max)(tau, -6.0f), 6.0f);
            ModelSunDir(hour + s_tau, model);
        }

        // Dawn hold: the game's sun is read and not up yet, the path is rising.
        constexpr float kHoldElevationDeg = -1.0f;
        if (plausible && gameElevation < 3.0f && ElevationDeg(model) > kHoldElevationDeg) {
            float ahead[3];
            ModelSunDir(hour + s_tau + 0.01f, ahead);
            if (ElevationDeg(ahead) > ElevationDeg(model)) {
                const float flat = std::sqrt(model[0] * model[0] + model[1] * model[1]);  // > 0: y is never 0
                const float e = kHoldElevationDeg * (kPi / 180.0f);
                model[0] = model[0] / flat * std::cos(e);
                model[1] = model[1] / flat * std::cos(e);
                model[2] = std::sin(e);
            }
        }

        // A share still gliding down after the read failed blends from the last
        // place the game's sun was seen (a cut has already snapped it to 0).
        const float w = s_share;
        const float* gameOrModel = plausible ? game : (s_haveGame ? s_lastGame : model);
        float v[3];
        for (int i = 0; i < 3; ++i) v[i] = model[i] * (1.0f - w) + gameOrModel[i] * w;
        const float vlen = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
        const float* pick = w >= 0.5f ? gameOrModel : model;
        for (int i = 0; i < 3; ++i) out[i] = vlen > 1e-4f ? v[i] / vlen : pick[i];

        // Log each change between the modelled sun (0), a blend (1) and the game's sun (2).
        const int state = w <= 0.0f ? 0 : (w >= 1.0f ? 2 : 1);
        if (g_config.weatherLog && state != s_loggedState) {
            s_loggedState = state;
            const float dot = model[0] * game[0] + model[1] * game[1] + model[2] * game[2];
            const float apart = plausible ? std::acos((std::min)((std::max)(dot, -1.0f), 1.0f)) * (180.0f / kPi) : -1.0f;
            _MESSAGE("FO4RemixPlugin: [Sky] sun from %s (share %.2f) at %.2f h: game sun read=%d mode=%d present=%d "
                     "culled=%d moving=%d pos=(%.0f, %.0f, %.0f) elevation=%.1f; path tau=%+.2f h elevation=%.1f; "
                     "%.1f deg apart",
                     state == 0 ? "the modelled path" : (state == 2 ? "the game" : "a blend"), w, hour,
                     read ? 1 : 0, gs.mode, gs.present ? 1 : 0, gs.culled ? 1 : 0, s_moving,
                     gs.pos[0], gs.pos[1], gs.pos[2], gameElevation, s_tau, ElevationDeg(model), apart);
        }
    }

    // ---------------------------------------------------------------- sun --

    // Returns the sun elevation in degrees (the one pushed; PushGameSky fades the
    // exposure bias with it), or NaN until GameHour resolves.
    // The hour PushTimeOfDay last read, or NaN.
    std::atomic<float> g_gameHour { NAN };
    std::atomic<float> g_daylight { 0.0f };

    bool ReadSunlightGuarded(int* mode, float rgb[3]) {
        __try {
            const uintptr_t skyPP = GameAddr::Addr(GameAddr::SkySingleton);
            if (!skyPP) return false;
            const uintptr_t sky = *reinterpret_cast<const uintptr_t*>(skyPP);
            if (!sky) return false;
            *mode = *reinterpret_cast<const int*>(sky + Layout::Sky::kMode);
            for (int i = 0; i < 3; ++i) {
                rgb[i] = *reinterpret_cast<const float*>(sky + Layout::Sky::kSunlightColor + 4 * i);
            }
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // Quarter steps keep effect materials from being remade at every small change.
    void UpdateDaylight() {
        int mode = 0;
        float rgb[3] = {};
        float level = 0.0f;
        if (ReadSunlightGuarded(&mode, rgb) && mode == 3) {
            const float lum = 0.2126f * rgb[0] + 0.7152f * rgb[1] + 0.0722f * rgb[2];
            if (std::isfinite(lum)) level = std::round(std::clamp(lum, 0.0f, 1.0f) * 4.0f) / 4.0f;
        }
        g_daylight.store(level, std::memory_order_relaxed);
    }
    std::atomic<float> g_sunElevation { NAN };

    float PushTimeOfDay() {
        // GameHour pointer is cached after first successful lookup. TESGlobal
        // pointers are stable for the plugin's lifetime, so the cache never
        // invalidates. Pre-cache the lookup retries every frame until the form
        // database is ready.
        static TESGlobal* cachedGameHour = nullptr;
        if (!cachedGameHour) {
            // F4SE's LookupFormByID, through the address table (the SDK's
            // RelocAddr is 1.11.191-only and not linked).
            static const GameAddr::Function<_LookupFormByID> lookupFormByID(GameAddr::LookupFormByID);
            TESForm* form = lookupFormByID(kGameHourFormID);
            if (!form || form->formType != kFormType_GLOB) {
                return NAN;
            }
            cachedGameHour = static_cast<TESGlobal*>(form);
        }

        // GameHour runs 0..24. The sun follows the game's own sun object
        // (Sky +0x80): by day the live object ([GameSky] SunSource=2), and the
        // path fitted to it (ModelSunPlace) at night or with SunSource=1;
        // ResolveSunDirection hands over between them.
        const float hour = cachedGameHour->value;
        g_gameHour.store(hour, std::memory_order_relaxed);
        float place[3];
        ModelSunPlace(hour, place);
        float sunElevation = ElevationDeg(place);
        float sunRotation = RemixRotationDeg(place[0], place[1]);
        if (g_config.gameSkySunSource >= 1) {
            float dir[3];
            ResolveSunDirection(hour, dir);
            sunElevation = ElevationDeg(dir);
            sunRotation = RemixRotationDeg(dir[0], dir[1]);
        }

        // Only push when the sun actually moved (0.05 deg: a re-push every few
        // hundred ms at default timescale, invisible against the 0.5 deg disk).
        static float s_lastElevation = -1000.0f;
        static float s_lastRotation  = -1000.0f;
        constexpr float kMinDeltaDeg = 0.05f;
        if (std::fabs(sunElevation - s_lastElevation) >= kMinDeltaDeg ||
            std::fabs(sunRotation  - s_lastRotation)  >= kMinDeltaDeg) {
            static int s_jumpLogs = 0;
            if (std::fabs(sunElevation - s_lastElevation) >= 5.0f && s_jumpLogs < 32) {
                ++s_jumpLogs;
                _MESSAGE("FO4RemixPlugin: [Sky] sun hour=%.2f elevation=%.1f rotation=%.1f",
                         hour, sunElevation, sunRotation);
            }
            s_lastElevation = sunElevation;
            s_lastRotation  = sunRotation;
            PushFloat("rtx.atmosphere.sunElevation", sunElevation);
            PushFloat("rtx.atmosphere.sunRotation",  sunRotation);
        }
        g_sunElevation.store(sunElevation, std::memory_order_relaxed);
        return sunElevation;
    }

    // --------------------------------------------------------------- moon --
    //
    // Fallout 4's own moon, pushed as NUMOS game moon 0 (and the real-date moon
    // turned off), so the night sky has the moon the game shows: where it is and
    // which phase. Static RE of Fallout4.exe 1.11.191:
    //   Sky +0x90 / +0x98: Moon* "Masser" / "Secunda" (built by 0x1406BF630 when
    //     the climate's moon flags, byte +0x85 bits 7 / 6, ask for them; FO4's one
    //     moon is Masser).
    //   Moon +0x08: its root NiNode. Moon::Update (0x1406B6730, vtable slot 2)
    //     writes the moon's place in the sky into the node's local translation
    //     (+0x60 x, +0x64 y, +0x68 z: an arc from the hour and the climate's
    //     sunrise / sunset, overhead at midnight) and app-culls the node (flags
    //     +0x108 bit 0, NiAVObject::SetAppCulled) while the moon is faded out.
    //   0x1431E6918 (int): the phase index the moon's texture is picked by,
    //     (GameDaysPassed % (8 x phase length)) / phase length (0x1406B58E0), in
    //     the texture order 0 full, 1 three_wan, 2 half_wan, 3 one_wan, 4 new,
    //     5 one_wax, 6 half_wax, 7 three_wax (Moon ctor 0x1406B5950).
    constexpr uintptr_t kSkyMasser          = Layout::Sky::kMasser;
    constexpr uintptr_t kSkySecunda         = Layout::Sky::kSecunda;
    constexpr uintptr_t kMoonRoot           = Layout::Moon::kRoot;
    constexpr uintptr_t kNodeLocalTranslate = Layout::NiAVObject::kLocalTranslate;
    constexpr uintptr_t kNodeFlags          = 0x108;

    struct MoonState {
        bool  sky = false;       // a sky and its mode were read
        int   mode = 0;
        bool  present = false;   // the climate has a moon
        bool  visible = false;   // the game draws it (not faded out)
        float pos[3] = {};       // its place, sky-local (x east, y north, z up)
        int   phaseIndex = -1;
    };

    bool ReadMoonGuarded(MoonState* st) {
        __try {
            const uintptr_t skyPP = GameAddr::Addr(GameAddr::SkySingleton);
            if (!skyPP) return false;
            const uintptr_t sky = *reinterpret_cast<const uintptr_t*>(skyPP);
            if (!sky) return false;
            st->sky  = true;
            st->mode = *reinterpret_cast<const int*>(sky + kSkyMode);
            uintptr_t moon = *reinterpret_cast<const uintptr_t*>(sky + kSkyMasser);
            if (!moon) moon = *reinterpret_cast<const uintptr_t*>(sky + kSkySecunda);
            if (!moon) return true;
            const uintptr_t node = *reinterpret_cast<const uintptr_t*>(moon + kMoonRoot);
            if (!node) return true;
            st->present = true;
            st->visible = (*reinterpret_cast<const uint64_t*>(node + kNodeFlags) & 1u) == 0;
            for (int i = 0; i < 3; ++i) {
                st->pos[i] = *reinterpret_cast<const float*>(node + kNodeLocalTranslate + 4 * i);
            }
            st->phaseIndex = *reinterpret_cast<const int*>(GameAddr::Addr(GameAddr::MoonPhaseIndex));
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // The game's moon, every frame: direction (NUMOS elevation / rotation, as
    // the sun: RemixRotationDeg) and phase as a
    // place in the lunar cycle (0 new, 0.5 full). The phase is taken only while
    // the game has the moon faded out, as the game swaps its texture, so the
    // moonlight never steps mid-night. Interiors and menus hold the last push.
    void PushMoon() {
        MoonState ms;
        if (!ReadMoonGuarded(&ms) || !ms.sky || ms.mode != kSkyModeFull) {
            return;
        }

        static bool  s_realMoonOff = false;
        static int   s_enabled = -1;
        static float s_elevation = -1000.0f, s_rotation = -1000.0f, s_phase = -2.0f;
        static int   s_phaseIndex = -1;

        if (!s_realMoonOff) {
            RemixRenderer::QueueConfigVariable("rtx.atmosphere.realMoonEnabled", "False");
            s_realMoonOff = true;
            _MESSAGE("FO4RemixPlugin: [Sky] driving the moon from the game (realMoonEnabled off)");
        }

        const float len = std::sqrt(ms.pos[0] * ms.pos[0] + ms.pos[1] * ms.pos[1] + ms.pos[2] * ms.pos[2]);
        const bool valid = ms.present && len > 1e-6f && std::isfinite(len);
        // The game fades the moon out under rain and overcast. Remix's clouds dim
        // it themselves, so with [Weather] MoonThroughClouds the moon keeps
        // lighting the night while it is above the horizon; without it the
        // night under clouds is lit by starlight alone (near black).
        const bool aboveHorizon = valid && ms.pos[2] > 0.0f;
        const int enabled = (valid && (ms.visible || (g_config.weatherMoonThroughClouds && aboveHorizon))) ? 1 : 0;

        if (valid && ms.phaseIndex >= 0 && ms.phaseIndex < 8 && (!ms.visible || s_phaseIndex < 0)) {
            s_phaseIndex = ms.phaseIndex;
        }
        if (enabled) {
            const float elevation = std::atan2(ms.pos[2], std::sqrt(ms.pos[0] * ms.pos[0] + ms.pos[1] * ms.pos[1])) * (180.0f / kPi);
            const float rotation = RemixRotationDeg(ms.pos[0], ms.pos[1]);
            constexpr float kMinDeltaDeg = 0.05f;
            if (std::fabs(elevation - s_elevation) >= kMinDeltaDeg || std::fabs(rotation - s_rotation) >= kMinDeltaDeg) {
                s_elevation = elevation;
                s_rotation = rotation;
                PushFloat("rtx.atmosphere.moon0.elevation", elevation);
                PushFloat("rtx.atmosphere.moon0.rotation", rotation);
            }
            // Texture index (0 full ... 4 new ... 7 three-quarter waxing) to the cycle.
            // Remix's moonlight follows the phase (the game's night light does not); MoonPhases=0 keeps it full.
            const float phase = (g_config.weatherMoonPhases && s_phaseIndex >= 0)
                ? std::fmod(0.5f + float(s_phaseIndex) / 8.0f, 1.0f) : 0.5f;
            if (phase != s_phase) {
                s_phase = phase;
                PushFloat("rtx.atmosphere.moon0.phase", phase);
                if (g_config.weatherLog) {
                    _MESSAGE("FO4RemixPlugin: [Sky] moon phase index %d -> cycle %.3f", s_phaseIndex, phase);
                }
            }
        }
        if (enabled != s_enabled) {
            s_enabled = enabled;
            RemixRenderer::QueueConfigVariable("rtx.atmosphere.moon0.enabled", enabled ? "True" : "False");
            if (g_config.weatherLog) {
                _MESSAGE("FO4RemixPlugin: [Sky] moon %s (present=%d elevation=%.1f rotation=%.1f)",
                         enabled ? "shown" : "hidden", ms.present ? 1 : 0, s_elevation, s_rotation);
            }
        }
    }

    // ------------------------------------------------------------ weather --

    struct WeatherRecord {
        uint32_t formId = 0;
        uint8_t  data[20] = {};
    };

    struct SkyState {
        int           mode = 0;
        float         transition = 1.0f;
        bool          hasCurrent = false;
        bool          hasOutgoing = false;
        WeatherRecord current;
        WeatherRecord outgoing;
    };

    bool ReadWeatherGuarded(uintptr_t weather, WeatherRecord* out) {
        __try {
            out->formId = *reinterpret_cast<const uint32_t*>(weather + kFormId);
            for (int i = 0; i < 20; ++i) {
                out->data[i] = *reinterpret_cast<const uint8_t*>(weather + kWeatherData + i);
            }
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool ReadSkyGuarded(SkyState* st) {
        __try {
            const uintptr_t skyPP = GameAddr::Addr(GameAddr::SkySingleton);
            if (!skyPP) return false;
            const uintptr_t sky = *reinterpret_cast<const uintptr_t*>(skyPP);
            if (!sky) return false;
            st->mode       = *reinterpret_cast<const int*>(sky + kSkyMode);
            st->transition = *reinterpret_cast<const float*>(sky + kSkyTransitionPct);
            const uintptr_t cur = *reinterpret_cast<const uintptr_t*>(sky + kSkyCurrentWeather);
            const uintptr_t out = *reinterpret_cast<const uintptr_t*>(sky + kSkyOutgoingWeather);
            st->hasCurrent  = cur && ReadWeatherGuarded(cur, &st->current);
            st->hasOutgoing = out && out != cur && ReadWeatherGuarded(out, &st->outgoing);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // One weather's contribution. Every field blends linearly between the
    // outgoing and current weather, and the "leave alone" states are encoded
    // so that blending stays meaningful (fog carries a weight, not a sentinel).
    struct WeatherParams {
        float coverage = 0.5f;
        float density = 1.0f;
        float haze = 1.0f;
        float air = 1.0f;
        float airTint[3] = { 1, 1, 1 };
        float aerosolTint[3] = { 1, 1, 1 };
        float cloudTint[3] = { 1, 1, 1 };
        float sun = 1.0f;
        float sunTint[3] = { 1, 1, 1 };
        float wind = 1.0f;
        float lightning = 0.0f;
        float lightningColor[3] = { 1, 1, 1 };
        float fogWeight = 0.0f;      // 1 = this weather sets the volumetric fog
        float fogExtinction = 0.0f;  // 1 / distance in game units, valid when fogWeight > 0
        float fogTint[3] = { 1, 1, 1 };
        float precipitation = 0.0f;
    };

    // The game's own class of a weather (DATA flags, in GetClassification's order).
    const char* ClassToken(uint8_t flags) {
        if (flags & kFlagPleasant) return "pleasant";
        if (flags & kFlagCloudy)   return "cloudy";
        if (flags & kFlagRainy)    return "rainy";
        if (flags & kFlagSnow)     return "snow";
        return "unclassified";
    }

    // EditorIDs of the Fallout4.esm weathers (load index 00) the shipped presets
    // bind to. FO4 keeps no EditorIDs at runtime, so any other weather is
    // reported by FormID and class only.
    struct KnownWeather { uint32_t id; const char* name; };
    constexpr KnownWeather kKnownWeathers[] = {
        { 0x000F1033, "CommonwealthGSOvercast" },
        { 0x001BD481, "CommonwealthGSFoggy" },
        { 0x002392A4, "GSFoggyBackup" },
        { 0x0024A3C1, "VRWorkshopShared_CommonwealthGSOvercastNoHazard" },
        { 0x001C3D5E, "CommonwealthGSRadstorm" },
        { 0x002392A3, "GSRadstormBackup" },
        { 0x00222394, "GSRadstormOld" },
        { 0x0024A3C0, "VRWorkshopShared_CommonwealthGSRadstormNoHazard" },
        { 0x0002B52A, "CommonwealthClear" },
        { 0x001C8556, "CommonwealthOvercast" },
        { 0x001CA7E4, "CommonwealthRain" },
        { 0x001C3473, "CommonwealthFoggy" },
        { 0x001CC186, "CommonwealthMisty" },
        { 0x001F61A1, "CommonwealthDusty" },
    };

    const char* KnownWeatherName(uint32_t id) {
        for (const KnownWeather& k : kKnownWeathers) {
            if (k.id == id) return k.name;
        }
        return nullptr;
    }

    // What the runtime's weather presets bind to (rtx.weather.gameWeather): the
    // FormID, the EditorID when known and the class, most specific first. A
    // preset bound to a class covers every weather no preset names.
    std::string WeatherIds(const WeatherRecord& w) {
        char buf[192];
        const char* name = KnownWeatherName(w.formId);
        std::snprintf(buf, sizeof(buf), "%08X%s%s, %s", w.formId, name ? ", " : "", name ? name : "",
                      ClassToken(w.data[kDataFlags]));
        return buf;
    }

    struct BridgeState {
        bool        published = false;  // the runtime holds a reported weather
        std::string current, outgoing;
        float       blend = -2.0f;      // never a reported value, so the first report always goes out
    };
    BridgeState g_state;

    void Publish(const std::string& current, const std::string& outgoing, float blend) {
        if (current != g_state.current) {
            RemixRenderer::QueueConfigVariable("rtx.weather.gameWeather", current.c_str());
        }
        if (outgoing != g_state.outgoing) {
            RemixRenderer::QueueConfigVariable("rtx.weather.gameWeatherOutgoing", outgoing.c_str());
        }
        if (blend != g_state.blend) {
            PushFloat("rtx.weather.gameWeatherBlend", blend);
        }
        g_state.current = current;
        g_state.outgoing = outgoing;
        g_state.blend = blend;
    }

    void Deactivate() {
        if (g_state.published) {
            Publish(std::string(), std::string(), -1.0f);
            _MESSAGE("FO4RemixPlugin: [Weather] no longer reporting the game weather");
        }
        g_state = BridgeState{};
    }

    // Reports the current and outgoing weather and the game's own transition
    // between them. How each weather looks is the runtime's business: its
    // weather preset files (rtx-remix/weather/*.conf, edited in the Remix menu
    // under Sky > Weather) bind to these ids.
    void PushWeather() {
        if (!g_config.weatherEnabled) {
            Deactivate();
            return;
        }

        SkyState sky;
        if (!ReadSkyGuarded(&sky) || !sky.hasCurrent || sky.mode != kSkyModeFull) {
            // Interiors / menus: hold what the runtime has, so leaving an
            // interior does not flash another weather.
            return;
        }

        const float t = (std::min)((std::max)(sky.transition, 0.0f), 1.0f);
        const std::string current = WeatherIds(sky.current);
        const std::string outgoing = sky.hasOutgoing ? WeatherIds(sky.outgoing) : std::string();
        // The game's blend while it transitions (1/256 steps, so a slow blend
        // does not queue a value every frame); -1 once it has settled.
        const float blend = (sky.hasOutgoing && t < 1.0f) ? std::round(t * 256.0f) / 256.0f : -1.0f;

        if (g_config.weatherLog && (current != g_state.current || outgoing != g_state.outgoing)) {
            _MESSAGE("FO4RemixPlugin: [Weather] current=%s outgoing=%s transition=%.2f",
                     current.c_str(), outgoing.empty() ? "-" : outgoing.c_str(), t);
        }
        Publish(current, outgoing, blend);
        g_state.published = true;
    }
}

namespace {
    // [Weather] RuntimePrecipitation: the game values the runtime's rain and snow read
    // (documentation/RemixPrecipAPI.md in the runtime). __precip.scale is 0 wherever the
    // sky is not fully drawn (interiors, menus), so no rain falls there. __precip.wind is
    // the weather's wind speed (DATA byte 0, blended like the weather) along the
    // weather's wind direction (DATA byte 17, x 360 / 256 degrees clockwise from north,
    // as an object's heading), in metres per second, in the plugin's Remix axes (Beth X
    // and Y swapped). __precip.timeScale is 0 while a menu pauses the game.
    void PushPrecipitation() {
        static float s_scale = -1.0f;
        static std::string s_wind;
        static int s_paused = -1;
        if (!g_config.weatherRuntimePrecipitation) {
            if (s_scale >= 0.0f) {
                RemixRenderer::QueueGameValue("__precip.scale", "1");
                RemixRenderer::QueueGameValue("__precip.wind", "0 0 0");
                RemixRenderer::QueueGameValue("__precip.timeScale", "1");
                s_scale = -1.0f;
                s_wind.clear();
                s_paused = -1;
            }
            return;
        }

        const int paused = LoadingMenuWatch::GamePaused() ? 1 : 0;
        if (paused != s_paused) {
            RemixRenderer::QueueGameValue("__precip.timeScale", paused ? "0" : "1");
            s_paused = paused;
            if (g_config.weatherLog) {
                _MESSAGE("FO4RemixPlugin: [Weather] precipitation time scale %d (game %s)", paused ? 0 : 1,
                         paused ? "paused" : "running");
            }
        }

        SkyState sky;
        const bool skyOk = ReadSkyGuarded(&sky) && sky.hasCurrent;
        const float scale = skyOk && sky.mode == kSkyModeFull ? 1.0f : 0.0f;
        if (scale != s_scale) {
            RemixRenderer::QueueGameValue("__precip.scale", scale > 0.0f ? "1" : "0");
            s_scale = scale;
        }
        if (!skyOk) return;

        const float t = (std::min)((std::max)(sky.transition, 0.0f), 1.0f);
        float speed = sky.current.data[0] / 255.0f;
        if (sky.hasOutgoing) speed = sky.outgoing.data[0] / 255.0f * (1.0f - t) + speed * t;
        const float wind = speed * g_config.weatherPrecipitationWind;
        const float heading = sky.current.data[17] * (6.2831853f / 256.0f);
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%.1f %.1f 0", wind * std::cos(heading), wind * std::sin(heading));
        if (s_wind != buf) {
            RemixRenderer::QueueGameValue("__precip.wind", buf);
            s_wind = buf;
            if (g_config.weatherLog) {
                _MESSAGE("FO4RemixPlugin: [Weather] precipitation wind %s m/s (speed byte %u, direction byte %u)",
                         buf, (unsigned)sky.current.data[0], (unsigned)sky.current.data[17]);
            }
        }
    }
}

namespace {
    bool ReadWorldWetnessGuarded(float* out) {
        __try {
            const uintptr_t global = GameAddr::Addr(GameAddr::ShadowSceneNodeSingleton);
            if (!global) return false;
            const uintptr_t node = *reinterpret_cast<const uintptr_t*>(global);
            if (!node) return false;
            *out = *reinterpret_cast<const float*>(node + Layout::ShadowSceneNode::kWorldWetness);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // [Weather] WetSurfaces: the game raises its world wetness while it rains and lowers it afterwards. The runtime
    // wets what the sky reaches by that value (documentation/Wetness.md in the runtime). The game has done the
    // timing already, so the runtime follows within a second.
    void PushWetness() {
        static float s_sent = -1.0f;  // below 0: the runtime's wetness is not ours
        if (!g_config.weatherWetSurfaces) {
            if (s_sent >= 0.0f) {
                RemixRenderer::QueueGameValue("__precip.wetness", "0");
                RemixRenderer::QueueConfigVariable("rtx.wetness.enable", "False");
                s_sent = -1.0f;
            }
            return;
        }
        float wetness = 0.0f;
        if (!ReadWorldWetnessGuarded(&wetness) || !std::isfinite(wetness)) return;
        // Steps of 1/50, so a shower queues a value about every second.
        wetness = std::round((std::min)((std::max)(wetness, 0.0f), 1.0f) * 50.0f) / 50.0f;
        if (wetness == s_sent) return;
        if (s_sent < 0.0f) {
            RemixRenderer::QueueConfigVariable("rtx.wetness.enable", "True");
            RemixRenderer::QueueConfigVariable("rtx.wetness.wetSeconds", "1");
            RemixRenderer::QueueConfigVariable("rtx.wetness.drySeconds", "1");
        }
        if (g_config.weatherLog && (s_sent <= 0.0f) != (wetness <= 0.0f)) {
            _MESSAGE("FO4RemixPlugin: [Weather] world wetness %.2f", wetness);
        }
        char buf[16];
        std::snprintf(buf, sizeof(buf), "%.2f", wetness);
        RemixRenderer::QueueGameValue("__precip.wetness", buf);
        s_sent = wetness;
    }
}

void WeatherBridge::SignalWorldChange(const char* reason) {
    static std::atomic<uint32_t> s_count{ 0 };
    const uint32_t count = s_count.fetch_add(1, std::memory_order_relaxed) + 1;
    g_sunWorldEpoch.fetch_add(1, std::memory_order_relaxed);
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%u", count);
    RemixRenderer::QueueConfigVariable("rtx.skyProvider.worldChangeCount", buf);
    _MESSAGE("FO4RemixPlugin: [Sky] world change %u (%s)", count, reason ? reason : "?");
}

namespace {
    // The older single-file preset file (FO4RemixWeatherPresets.ini next to the plugin ini), when the
    // user has one: the runtime converts its presets into rtx-remix/weather/*.conf once
    // (rtx.weather.legacyPresetFile). Its hand-tuned looks (Glowing Sea, rad storm) come back that way.
    void PublishLegacyPresetFile() {
        static bool s_done = false;
        if (s_done || !g_config.weatherEnabled) {
            return;
        }
        s_done = true;
        const std::string ini = GetPluginIniPath();
        const size_t slash = ini.find_last_of("\\/");
        if (slash == std::string::npos) {
            return;
        }
        const std::string path = ini.substr(0, slash + 1) + "FO4RemixWeatherPresets.ini";
        if (!std::ifstream(path).good()) {
            return;
        }
        RemixRenderer::QueueConfigVariable("rtx.weather.legacyPresetFile", path.c_str());
        _MESSAGE("FO4RemixPlugin: [Weather] older preset file %s handed to the runtime for conversion", path.c_str());
    }

    // A change of worldspace or interior that no loading screen announced (scripted moves, some mods).
    // Loading screens signal on their own; a change across one signals twice, which is harmless.
    void WatchPlayerWorld() {
        static uintptr_t s_world = 0;
        const uintptr_t world = BsExtraction::GetPlayerWorldIdentity();
        if (world == 0) {
            return;  // no player or cell (main menu, mid-load): keep the last known world
        }
        if (s_world != 0 && world != s_world) {
            WeatherBridge::SignalWorldChange("worldspace or interior changed");
        }
        s_world = world;
    }
}

namespace {
    // Whether the player stands in an interior cell (__sky.interior, "1" or "0"). The runtime holds the last
    // exterior weather indoors (PushWeather), so the weather's own switches cannot tell it the sky is gone:
    // with this it turns off what has no place indoors (NUMOS cloud layer 2, the ground measurement).
    // Unknown (main menu, mid-load) keeps the last value.
    void PushInterior() {
        static int s_sent = -1;
        const int state = BsExtraction::GetPlayerInteriorState();
        if (state < 0 || state == s_sent) {
            return;
        }
        RemixRenderer::QueueGameValue("__sky.interior", state ? "1" : "0");
        if (g_config.weatherLog) {
            _MESSAGE("FO4RemixPlugin: [Sky] interior=%d", state);
        }
        s_sent = state;
    }
}

namespace {
    std::atomic<uint32_t> g_strikes{ 0 };

    bool ReadLightningGuarded(int* mode, uint32_t* time) {
        __try {
            const uintptr_t skyPP = GameAddr::Addr(GameAddr::SkySingleton);
            if (!skyPP) return false;
            const uintptr_t sky = *reinterpret_cast<const uintptr_t*>(skyPP);
            if (!sky) return false;
            *mode = *reinterpret_cast<const int*>(sky + kSkyMode);
            *time = *reinterpret_cast<const uint32_t*>(sky + Layout::Sky::kLightningTime);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // The game's lightning: each strike stamps the Sky's lightning time and
    // flashes its sky. The runtime's sky (NUMOS) flashes its clouds at the
    // same moment; without a position from the game it places the strike as
    // it places its own.
    void PushLightning() {
        static uint32_t s_last = 0;
        static bool s_seen = false;
        int mode = 0;
        uint32_t time = 0;
        if (!g_config.weatherEnabled || !ReadLightningGuarded(&mode, &time)) return;
        const bool strike = s_seen && time != s_last && mode == kSkyModeFull;
        s_last = time;
        s_seen = true;
        if (!strike) return;
        g_strikes.fetch_add(1, std::memory_order_relaxed);
        RemixRenderer::ReportLightningStrike(nullptr);
    }
}

namespace {
    // ----------------------------------------------------------- game sky --
    // The Sky's live look as NUMOS settings (the research notes, "Live game sky").

    struct Rgb {
        float r = 0.0f, g = 0.0f, b = 0.0f;
    };

    struct GameSkyLook {
        float fogNear = 0.0f, fogFar = 0.0f, fogPower = 1.0f, fogMax = 1.0f;
        Rgb   fogFarColor, ambient, sunlight;
        float flash = 0.0f;  // the game's lightning flash: 1 at a strike, back to 0 in about 0.25 s
    };

    Rgb ReadColor(uintptr_t sky, int index) {
        const float* c = reinterpret_cast<const float*>(sky + Layout::Sky::kColors + 12 * index);
        return Rgb{ c[0], c[1], c[2] };
    }

    bool ReadGameSkyGuarded(GameSkyLook* look, int* mode) {
        __try {
            const uintptr_t skyPP = GameAddr::Addr(GameAddr::SkySingleton);
            if (!skyPP) return false;
            const uintptr_t sky = *reinterpret_cast<const uintptr_t*>(skyPP);
            if (!sky) return false;
            *mode = *reinterpret_cast<const int*>(sky + kSkyMode);
            look->fogNear  = *reinterpret_cast<const float*>(sky + Layout::Sky::kFogNear);
            look->fogFar   = *reinterpret_cast<const float*>(sky + Layout::Sky::kFogFar);
            look->fogPower = *reinterpret_cast<const float*>(sky + Layout::Sky::kFogPower);
            look->fogMax   = *reinterpret_cast<const float*>(sky + Layout::Sky::kFogMax);
            look->fogFarColor = ReadColor(sky, Layout::Sky::kColorFogFar);
            look->ambient     = ReadColor(sky, Layout::Sky::kColorAmbient);
            look->sunlight    = ReadColor(sky, Layout::Sky::kColorSunlight);
            look->flash       = *reinterpret_cast<const float*>(sky + Layout::Sky::kLightningFlash);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    float Luminance(const Rgb& c) {
        return 0.2126f * c.r + 0.7152f * c.g + 0.0722f * c.b;
    }

    bool Finite(float v) {
        return std::isfinite(v) != 0;
    }

    // The NUMOS settings for one Sky look, as "key=value;..." (the runtime's __sky.settings).
    std::string GameSkySettings(const GameSkyLook& s) {
        std::string out;
        char buf[160];
        const float upm = g_config.gameSkyUnitsPerMeter;

        // FO4 fog: max * ((d - near) / (far - near))^power. NUMOS height fog is exponential, so it is
        // matched where the game's curve reaches half its height, d50: there the game's fog covers max / 2 of
        // the image, so NUMOS lets 1 - max / 2 through: sigma = -ln(1 - max / 2) / d50, and the visibility
        // (2% contrast, Koschmieder) is 3.912 / sigma. The game has no fog before `near`, which becomes
        // the clear zone.
        // Real air is never perfectly clear: MaxVisibilityMeters limits how clear a weather can get (also one without
        // any fog), and MaxClearZoneMeters how far from the camera the haze may start.
        const bool gameFog = Finite(s.fogNear) && Finite(s.fogFar) && Finite(s.fogPower)
            && s.fogFar > s.fogNear && s.fogPower > 0.0f && s.fogMax > 0.0f;
        const float maxVisibility = g_config.gameSkyMaxVisibilityMeters;
        if (g_config.gameSkyFog && (gameFog || maxVisibility > 0.0f)) {
            float visibility = maxVisibility;
            float clearZone = 0.0f;
            if (gameFog) {
                const float d50 = s.fogNear + std::pow(0.5f, 1.0f / s.fogPower) * (s.fogFar - s.fogNear);
                const float halfOpacity = (std::min)(0.5f * s.fogMax, 0.5f);
                visibility = 3.912f * (d50 / upm) / -std::log(1.0f - halfOpacity);
                if (maxVisibility > 0.0f) visibility = (std::min)(visibility, maxVisibility);
                clearZone = (std::max)(s.fogNear, 0.0f) / upm;
            }
            if (g_config.gameSkyMaxClearZoneMeters >= 0.0f) {
                clearZone = (std::min)(clearZone, g_config.gameSkyMaxClearZoneMeters);
            }
            std::snprintf(buf, sizeof(buf), "fogVisibilityMeters=%.0f;fogNearFadeMeters=%.1f;",
                          (std::max)(visibility, 1.0f), clearZone);
            out += buf;
            // The game's fog is a distance fog on the ground and the things on it: its sky is drawn in its own
            // colours, not fogged. NUMOS's height fog also fogs the sky along the view, so with the presets'
            // 100 m thick fog a clear day's 3 km fog turned the sky grey-white. A thin layer keeps the fog at
            // eye level and off the sky (FogHeightMeters, default 15 m; 0 = the presets' own height).
            if (g_config.gameSkyFogHeightMeters > 0.0f) {
                std::snprintf(buf, sizeof(buf), "fogBaseHeightMeters=0;fogHeightFalloffMeters=%.1f;",
                              g_config.gameSkyFogHeightMeters);
                out += buf;
            }
            // A preset's own haze and ground fog would stack on the game's fog (a rad storm preset's x35
            // aerosol and ground cloud layer made an opaque wall), and its haze world scale would rescale
            // the fog distances: those keys go back to the user's rtx.conf values.
            std::string keys = g_config.gameSkyPresetKeysToBase;
            size_t start = 0;
            while (start <= keys.size()) {
                const size_t comma = keys.find(',', start);
                std::string key = keys.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
                key.erase(0, key.find_first_not_of(" \t"));
                key.erase(key.find_last_not_of(" \t") + 1);
                if (!key.empty()) {
                    out += key + "=base;";
                }
                if (comma == std::string::npos) break;
                start = comma + 1;
            }
        }

        // The game's fog colour is lit fog: its far colour carries the sunlight and ambient light the
        // game bakes into it. NUMOS lights the fog itself, so the tint is that colour divided by the
        // light that reaches it, with the brightest channel at 1.
        if (g_config.gameSkyFogColor) {
            const Rgb light{ s.sunlight.r + s.ambient.r, s.sunlight.g + s.ambient.g, s.sunlight.b + s.ambient.b };
            const float r = s.fogFarColor.r / (std::max)(light.r, 0.02f);
            const float g = s.fogFarColor.g / (std::max)(light.g, 0.02f);
            const float b = s.fogFarColor.b / (std::max)(light.b, 0.02f);
            const float m = (std::max)((std::max)(r, g), b);
            if (Finite(m) && m > 1e-4f) {
                std::snprintf(buf, sizeof(buf), "fogTint=%.3f, %.3f, %.3f;", r / m, g / m, b / m);
                out += buf;
            }
        }

        // Sunlight: the game's sunlight on the ground relative to a clear noon (219 grey, 0.859) as NUMOS's
        // sunGroundColor, which replaces the air's transmittance for the sun on surfaces: overcast dims it and
        // an evening sun is as orange and as bright as the game draws it, while the sky stays physical.
        if (g_config.gameSkySunlight) {
            constexpr float kClearNoon = 219.0f / 255.0f;
            const Rgb& c = s.sunlight;
            if (Finite(Luminance(c)) && Luminance(c) > 0.0f) {
                // sunGroundColor needs NUMOS 34c11e9; a runtime without it skips the key, so the factor on
                // sunIlluminance stays the default ([GameSky] SunGroundColor).
                std::snprintf(buf, sizeof(buf),
                              g_config.gameSkySunGroundColor ? "sunGroundColor=%.3f, %.3f, %.3f;"
                                                             : "sunIlluminance*=%.3f, %.3f, %.3f;",
                              LightRules::SunShare(c.r, kClearNoon, g_config.gameSkySunlightGameCurve),
                              LightRules::SunShare(c.g, kClearNoon, g_config.gameSkySunlightGameCurve),
                              LightRules::SunShare(c.b, kClearNoon, g_config.gameSkySunlightGameCurve));
                out += buf;
            }
        }
        return out;
    }

    // Twilight lift, in stops, by sun elevation ([GameSky] TwilightExposure). Fallout 4 keeps its evening and
    // morning bright long after the sun is down: its frame at 19:45 (sun -6.3 deg) is a bright blue hour, and it
    // only settles at its night brightness at about 22:00. Remix's sky is physical there and the halo meter's
    // night compensation treats the twilight as night, so the Remix frame was up to 4 stops darker for the hours
    // around each sunset and sunrise. Measured at Sanctuary in clear weather with the clock stopped (2026-12-10,
    // deploy/fo4-scene-colors-20261210, run 20261210-085214-s5; stops = 2.2 x log2 of the raster's mean sRGB over
    // Remix's): -3.8 deg (19:30, 6:30) 0.4 to 0.8, -6.3 (19:45) 2.7, -14.5 (20:30, 5:30) 3.9 to 4.2, -20.6
    // (21:00) 2.4, -27.1 (21:30) 1.6. The table follows those and is 0 at the horizon and from -46 (23:00) on,
    // where the night's own exposure takes over. The sun stays where the game's sun is; only the exposure
    // follows the game.
    float TwilightLiftStops(float elevationDeg) {
        static constexpr float kE[] = { 0.0f, -3.8f, -6.3f, -10.0f, -14.5f, -20.6f, -27.1f, -36.0f, -46.0f };
        static constexpr float kStops[] = { 0.0f, 0.0f, 1.7f, 3.7f, 3.4f, 2.4f, 1.95f, 1.0f, 0.0f };
        if (!(elevationDeg < 0.0f)) return 0.0f;
        for (size_t i = 1; i < std::size(kE); ++i) {
            if (elevationDeg >= kE[i]) {
                const float t = (kE[i - 1] - elevationDeg) / (kE[i - 1] - kE[i]);
                return kStops[i - 1] + (kStops[i] - kStops[i - 1]) * t;
            }
        }
        return 0.0f;
    }

    // How much of the runtime's night dimming applies: its meter darkens every dim scene like a night, interiors
    // too, and the game shows those at normal brightness.
    void SendNightDimming(float amount) {
        static float s_sent = NAN;
        if (!(std::fabs(amount - s_sent) < 0.005f)) {
            char buf[32];
            std::snprintf(buf, sizeof(buf), "%.2f", amount);
            RemixRenderer::QueueGameValue("__sky.nightCompensation", buf);
            s_sent = amount;
            _MESSAGE("FO4RemixPlugin: [GameSky] night dimming x%.2f", amount);
        }
    }

    void SendExposureBias(float bias) {
        static float s_sent = NAN;
        if (!(std::fabs(bias - s_sent) < 0.02f)) {
            char buf[32];
            std::snprintf(buf, sizeof(buf), "%.2f", bias);
            RemixRenderer::QueueGameValue("__sky.exposureBias", buf);
            s_sent = bias;
        }
    }

    // The game's image under its own light, relative to a clear noon (sunlight 219 grey + ambient 93 grey), as an
    // exposure bias: auto exposure would otherwise meter an overcast day as bright as a sunny one. The game's
    // tonemap is steeper than Remix's around mid grey, so the light ratio is scaled (ExposureStrength). By day
    // only: the halo meter's night compensation already darkens the night. Never brightens past a clear noon by
    // much. Weathers the game brightens again with its sunlight scale keep part of that (exposure_step.h). Below the horizon the twilight lift (TwilightExposure) brings the game's bright dusk and dawn.
    void PushExposureBias(const GameSkyLook& s, float sunElevation) {
        float bias = 0.0f;
        if (g_config.gameSkyExposure && Finite(sunElevation)) {
            const float light = Luminance(s.sunlight) + Luminance(s.ambient);
            const float day = (std::min)((std::max)(sunElevation / 10.0f, 0.0f), 1.0f);
            const float scale = ImageSpaceBridge::SunlightScale();
            bias = day * ExposureStep::ByDay(light, g_config.gameSkyExposureStrength, scale);
            static float s_loggedScale = NAN, s_loggedBias = NAN;
            if (g_config.weatherLog && !(std::fabs(scale - s_loggedScale) < 1.0f && std::fabs(bias - s_loggedBias) < 0.25f)) {
                s_loggedScale = scale;
                s_loggedBias = bias;
                _MESSAGE("FO4RemixPlugin: [GameSky] exposure %.2f stops (light %.2f, sunlight scale %.1f)", bias, light, scale);
            }
            bias += g_config.gameSkyTwilightExposure * TwilightLiftStops(sunElevation);
        }
        SendExposureBias(bias);
    }

    // An interior the game shows no sky in (its cell lacks Show Sky) and that has no open window: daylight there
    // can only come through gaps in the model, or through a shell the game never draws from inside.
    bool InClosedInterior() {
        if (!g_config.gameSkyClosedInteriors || BsExtraction::GetPlayerInteriorState() != 1 ||
            BsExtraction::GetPlayerCellShowsSky() != 0) {
            return false;
        }
        return WindowLights::OpenWindowsIn(BsExtraction::GetPlayerCellPtr()) == 0;  // -1: not counted yet
    }

    // Sun, moon and stars off (NUMOS settings, laid after the game's own sky settings).
    constexpr const char* kNoDaylight = "sunIlluminance*=0, 0, 0;nightGainStops=0;moonlightGainStops=-16;starGainStops=-16;";

    void PushGameSky(float sunElevation) {
        static std::string s_published, s_look;
        static bool s_active = false;
        static bool s_closed = false;
        if (!g_config.gameSkyEnabled) {
            if (s_active) {
                RemixRenderer::QueueGameValue("__sky.settings", "");
                s_published.clear();
                s_look.clear();
                s_active = false;
                s_closed = false;
                _MESSAGE("FO4RemixPlugin: [GameSky] no longer reporting the game's sky");
            }
            return;
        }
        GameSkyLook look;
        int mode = 0;
        const bool closed = InClosedInterior();
        if (closed != s_closed) {
            s_closed = closed;
            RemixRenderer::QueueGameValue("__sky.settings", (s_look + (closed ? kNoDaylight : "")).c_str());
            s_published = s_look;
            s_active = true;
            _MESSAGE("FO4RemixPlugin: [GameSky] %s", closed
                     ? "closed interior (the game shows no sky here and no window is open): no sun, moon or sky light"
                     : "sun and sky light back on");
        }
        // Interiors get their own exposure (InteriorExposure), not the one of the time of day outside.
        const bool interior = BsExtraction::GetPlayerInteriorState() == 1;
        if (interior) {
            SendExposureBias(g_config.gameSkyInteriorExposure);
        }
        SendNightDimming(interior ? g_config.gameSkyInteriorNightDimming : 1.0f);
        // Interiors and the sky-less modes keep the last exterior look, so leaving one does not flash.
        if (!ReadGameSkyGuarded(&look, &mode) || mode != kSkyModeFull) {
            return;
        }
        // A strike brightens the game's own sunlight, ambient and fog colour for a quarter of a second. Passed on,
        // that made the runtime's sun several times brighter and whited out the sky and all the fog, on top of the
        // flash the strike already gives the runtime's clouds (PushLightning). The colours from before the strike
        // stay until it is over, for at most kFlashHoldMs.
        static Rgb s_calmFog, s_calmAmbient, s_calmSunlight;
        static bool s_haveCalm = false;
        static ULONGLONG s_calmAt = 0;
        constexpr ULONGLONG kFlashHoldMs = 1500;
        const ULONGLONG tick = GetTickCount64();
        const bool flashing = Finite(look.flash) && look.flash > 0.001f && look.flash <= 4.0f;
        if (flashing && s_haveCalm && tick - s_calmAt < kFlashHoldMs) {
            look.fogFarColor = s_calmFog;
            look.ambient = s_calmAmbient;
            look.sunlight = s_calmSunlight;
        } else if (!flashing) {
            s_calmFog = look.fogFarColor;
            s_calmAmbient = look.ambient;
            s_calmSunlight = look.sunlight;
            s_calmAt = tick;
            s_haveCalm = true;
        }
        // The exposure bias also follows the sun and the settings with the sky unchanged (the clock stopped, a
        // setting changed live); it sends only when its value moves.
        if (!interior) {
            PushExposureBias(look, sunElevation);
        }
        const std::string text = GameSkySettings(look);
        if (text == s_published) {
            return;
        }
        s_look = text;
        RemixRenderer::QueueGameValue("__sky.settings", (text + (s_closed ? kNoDaylight : "")).c_str());
        // The values drift every frame through a transition or the day: logged at most every 5 s.
        static ULONGLONG s_lastLog = 0;
        const ULONGLONG now = GetTickCount64();
        if (g_config.weatherLog && (!s_active || now - s_lastLog >= 5000)) {
            _MESSAGE("FO4RemixPlugin: [GameSky] fog near=%.0f far=%.0f power=%.3f max=%.2f -> %s",
                     look.fogNear, look.fogFar, look.fogPower, look.fogMax, text.c_str());
            s_lastLog = now;
        }
        s_published = text;
        s_active = true;
    }
}

void WeatherBridge::PushOncePerFrame() {
    PublishLegacyPresetFile();
    WatchPlayerWorld();
    PushInterior();
    const float sunElevation = PushTimeOfDay();
    UpdateDaylight();
    PushMoon();
    PushWeather();
    PushGameSky(sunElevation);
    PushLightning();
    PushPrecipitation();
    PushWetness();
}

uint32_t WeatherBridge::LightningStrikes() {
    return g_strikes.load(std::memory_order_relaxed);
}

float WeatherBridge::GameHour() {
    return g_gameHour.load(std::memory_order_relaxed);
}

float WeatherBridge::DaylightLevel() {
    return g_daylight.load(std::memory_order_relaxed);
}

int WeatherBridge::DaylightBand() {
    const float d = std::clamp(g_daylight.load(std::memory_order_relaxed), 0.0f, 1.0f);
    return (int)std::lround(d * 8.0f);
}

float WeatherBridge::SunElevationDegrees() {
    return g_sunElevation.load(std::memory_order_relaxed);
}

std::string WeatherBridge::CurrentWeather() {
    return g_state.current;
}
