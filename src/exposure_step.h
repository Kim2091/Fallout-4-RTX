#pragma once

#include <algorithm>
#include <cmath>

// How many stops a dull day darkens the picture ([GameSky] Exposure). Pure functions, tested in tests/exposure_step.
namespace ExposureStep {
    // The game's sunlight + ambient on a clear noon (219 grey + 93 grey).
    constexpr float kClearNoon = 219.0f / 255.0f + 93.0f / 255.0f;

    // The sunlight scale of the overcast ImageSpace. Weathers up to here need no correction.
    constexpr float kOvercastSunlightScale = 6.5f;

    // The game lights some weathers faintly and brightens them again with the sunlight scale of their ImageSpace:
    // the rad storm has half the light of a clear day and a scale of 12, dark skies have 17 (rain 1, clear 4.5,
    // overcast 6.5). The light alone made the Glowing Sea two stops too dark. The share taken back is capped,
    // because the game's own sky stays dark in such weathers and only its ground is bright.
    // sunlightScale: 0 = not known.
    inline float ByDay(float light, float strength, float sunlightScale) {
        if (!std::isfinite(light) || light <= 1e-4f) {
            return 0.0f;
        }
        const float bias = (std::min)((std::max)(strength * std::log2(light / kClearNoon), -3.0f), 0.5f);
        if (bias >= 0.0f || !std::isfinite(sunlightScale) || sunlightScale <= kOvercastSunlightScale) {
            return bias;
        }
        constexpr float kStopsPerStop = 2.0f;
        constexpr float kMaxShare = 0.6f;
        const float back = kStopsPerStop * std::log2(sunlightScale / kOvercastSunlightScale);
        return bias + (std::min)(back, -bias * kMaxShare);
    }
}
