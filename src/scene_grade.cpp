#include "scene_grade.h"

#include "config.h"
#include "game_addresses.h"
#include "layout/sky.h"
#include "remix_renderer.h"
#include "weather_bridge.h"

#include "f4se/PluginAPI.h"  // _MESSAGE

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace {
    constexpr int kSkyModeFull = 3;

    struct Rgb {
        float r = 1.0f, g = 1.0f, b = 1.0f;
    };

    // The Sky's live, blended sunlight colour (by night the moonlight the game lights the world with). Interiors and
    // the sky-less modes return false.
    bool ReadSunlightGuarded(Rgb* out) {
        __try {
            const uintptr_t skyPP = GameAddr::Addr(GameAddr::SkySingleton);
            if (!skyPP) return false;
            const uintptr_t sky = *reinterpret_cast<const uintptr_t*>(skyPP);
            if (!sky) return false;
            if (*reinterpret_cast<const int*>(sky + Layout::Sky::kMode) != kSkyModeFull) return false;
            const float* c = reinterpret_cast<const float*>(sky + Layout::Sky::kColors + 12 * Layout::Sky::kColorSunlight);
            *out = Rgb{ c[0], c[1], c[2] };
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // The game's colours are authored as display (sRGB) values; the moon's colour is a linear factor. Measured on
    // the foggy Sanctuary night (deploy/fo4-scene-colors-20261210/FINDINGS.md): the raster's surfaces are as blue
    // as the decoded colour, not the raw one.
    float SrgbToLinear(float c) {
        if (!std::isfinite(c) || c <= 0.0f) return 0.0f;
        if (c > 1.0f) return std::pow(c, 2.2f);
        return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
    }

    float Luminance(const Rgb& c) {
        return 0.2126f * c.r + 0.7152f * c.g + 0.0722f * c.b;
    }

    // ---------------------------------------------------------- moonlight --
    // The game's night light colour as the moon's colour, at the moon's own brightness (luminance 1): auto exposure
    // already sets how bright the night reads. It fades in as the sun sinks from 6 to 21 degrees below the horizon
    // (on the plugin's sun path, 19:40 to 21:00 and back at 5:00 to 6:20): the game's light holds its night colour
    // from the end of the climate's sunset window (21:00) to the start of its sunrise window (5:00), and before that
    // it is the sunset or sunrise colour, which is not the moon's (at 6:00 the game's sunrise light is orange, and a
    // moon tinted by it turned the dawn orange). Interiors and menus keep the last value.
    void PushMoonlightColor() {
        static Rgb   s_sent{ -1.0f, -1.0f, -1.0f };
        static ULONGLONG s_lastLog = 0;
        // Above 1 the moon goes past the game's colour (up to 2): with the game's own colour the night came out about
        // half as blue as the raster, which lights every term (ambient, fog, sky) with that blue (see the weather doc).
        const float strength = (std::min)((std::max)(g_config.weatherMoonlightColor, 0.0f), 2.0f);

        Rgb tint;  // white
        Rgb game;
        bool fromGame = false;
        if (strength > 0.0f) {
            const float elevation = WeatherBridge::SunElevationDegrees();
            if (!std::isfinite(elevation) || !ReadSunlightGuarded(&game)) {
                return;
            }
            const Rgb lin{ SrgbToLinear(game.r), SrgbToLinear(game.g), SrgbToLinear(game.b) };
            const float lum = Luminance(lin);
            const float night = (std::min)((std::max)((-elevation - 6.0f) / 15.0f, 0.0f), 1.0f);
            const float w = strength * night;
            if (lum > 1e-5f && std::isfinite(lum) && w > 0.0f) {
                tint.r = 1.0f + (lin.r / lum - 1.0f) * w;
                tint.g = 1.0f + (lin.g / lum - 1.0f) * w;
                tint.b = 1.0f + (lin.b / lum - 1.0f) * w;
                tint.r = (std::min)((std::max)(tint.r, 0.02f), 4.0f);
                tint.g = (std::min)((std::max)(tint.g, 0.02f), 4.0f);
                tint.b = (std::min)((std::max)(tint.b, 0.02f), 4.0f);
                fromGame = true;
            }
        }

        constexpr float kStep = 0.005f;
        if (std::fabs(tint.r - s_sent.r) < kStep && std::fabs(tint.g - s_sent.g) < kStep &&
            std::fabs(tint.b - s_sent.b) < kStep) {
            return;
        }
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%.3f, %.3f, %.3f", tint.r, tint.g, tint.b);
        RemixRenderer::QueueConfigVariable("rtx.atmosphere.moon0.color", buf);
        s_sent = tint;
        // It drifts every frame through dusk and dawn: logged at most every 5 s.
        const ULONGLONG now = GetTickCount64();
        if (g_config.weatherLog && now - s_lastLog >= 5000) {
            s_lastLog = now;
            if (fromGame) {
                _MESSAGE("FO4RemixPlugin: [SceneGrade] moon colour %s (game sunlight %.3f %.3f %.3f, sun %.1f deg)",
                         buf, game.r, game.g, game.b, WeatherBridge::SunElevationDegrees());
            } else {
                _MESSAGE("FO4RemixPlugin: [SceneGrade] moon colour %s (day, or MoonlightColor 0)", buf);
            }
        }
    }
}

void SceneGrade::PushOncePerFrame() {
    PushMoonlightColor();
}
