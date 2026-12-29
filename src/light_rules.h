#pragma once

// How Fallout 4 itself shapes the light of its lamps: flicker and pulse, falloff, the edge of a spot, the colour of a glow. Pure math
// (tests/light_rules). Flicker is read from TESObjectLIGH::Update, 1.10.163 0x3216B0, 1.10.984 0x401390, 1.11.240
// 0x4554E0 (same offsets and numbers), falloff and spot edge from BSLight::GetLuminanceAtPoint, 1.10.163 0x285BE50, 1.11.240
// 0x21FE7B0, and the light shader.

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace LightRules {

// LIGH DATA flags.
constexpr uint32_t kFlagFlicker = 0x8;
constexpr uint32_t kFlagPulse   = 0x180;  // two kinds of pulse, the game treats them the same

enum class Motion : uint8_t { Steady, Flicker, Pulse };

// How a light changes by itself. Flicker wins over pulse, as in the game.
inline Motion MotionOf(uint32_t flags, float amplitude) {
    if (!std::isfinite(amplitude) || !(amplitude > 0.0f)) return Motion::Steady;
    if (flags & kFlagFlicker) return Motion::Flicker;
    return (flags & kFlagPulse) ? Motion::Pulse : Motion::Steady;
}

// The game sets brightness = fade x ((1 - A/2) + (A/2) x I). For a pulse I is a cosine. For flicker I is a sum of
// sines whose three phases run at random speeds and start over at a full turn: at most 8/15, 0.107 on average.
constexpr float kFlickerMeanI = 0.107f;
constexpr float kFlickerMaxI  = 4.0f / 12.0f + 0.2f;

inline float ShareAt(float amplitude, float i) { return 1.0f - 0.5f * amplitude + 0.5f * amplitude * i; }

// The light's brightness over time as a share of its fade.
inline float AverageShare(Motion motion, float amplitude) {
    if (motion == Motion::Steady) return 1.0f;
    return (std::max)(ShareAt(amplitude, motion == Motion::Flicker ? kFlickerMeanI : 0.0f), 0.0f);
}

// A light never goes below this share: a pulse passes through black, and a light at 0 would leave the scene.
constexpr float kMinShare = 0.02f;

// The share the game gives the light right now. dimmer is the live light's value, fade what it flickers around.
// The game moves only lights near the player. A flickering light it has not touched yet stands at its full fade,
// which flicker never reaches: that one gets the average.
inline float LiveShare(Motion motion, float amplitude, float dimmer, float fade) {
    const float average = AverageShare(motion, amplitude);
    if (motion == Motion::Steady || !std::isfinite(dimmer) || !(fade > 0.0f)) return average;
    const float share = dimmer / fade;
    if (motion == Motion::Flicker && share > ShareAt(amplitude, kFlickerMaxI) + 0.001f) return average;
    return (std::min)((std::max)(share, kMinShare), 1.0f);
}

// Whether a change of brightness can be seen: 2 percent.
constexpr float kVisibleRatio = 1.02f;
inline bool ShareChanged(float sent, float now) {
    return now > sent * kVisibleRatio || now * kVisibleRatio < sent;
}

// The runtime's cone softness for a spot, from its full angle in degrees. The game's spot is full on its axis and
// falls in a straight line over the cosine to nothing at the edge. The runtime rises from the edge over `softness` in
// the cosine, on a smooth step: over the whole cone that is the same light in total, at most 0.1 off at any angle.
inline float SpotSoftness(float fullAngleDegrees) {
    const float half = (std::min)((std::max)(0.5f * fullAngleDegrees, 0.5f), 90.0f) * 0.01745329f;
    return 1.0f - std::cos(half);
}

// The game's falloff at x = distance / radius: (1 - clamp(constant + scale x x^exponent))^2.2. The numbers 0, 1, 2
// are the usual curve. The "NoAtten" spots have scale 0: the same brightness all the way to the radius.
inline float Falloff(const float numbers[3], float x) {
    const float v = numbers[0] + numbers[1] * std::pow(x, numbers[2]);
    return std::pow(1.0f - (std::min)((std::max)(v, 0.0f), 1.0f), 2.2f);
}

// How much brighter a light with its own falloff numbers is than one with the usual curve, at the distance x where the
// plugin matches the game's brightness. 1 for the usual curve and for numbers that make no sense. A light the game
// draws black there keeps a little.
inline float FalloffGain(const float numbers[3], float x) {
    const float usual[3] = { 0.0f, 1.0f, 2.0f };
    for (int k = 0; k < 3; ++k) {
        if (!std::isfinite(numbers[k])) return 1.0f;
    }
    if (numbers[2] < 0.0f || !(x > 0.0f && x < 1.0f)) return 1.0f;
    return (std::max)(Falloff(numbers, x) / Falloff(usual, x), 0.05f);
}

// The colour a glow map is multiplied with, 0xRRGGBB in screen values. The game's glow is glow texture x (glow colour x
// multiple)^2.2 per channel. The strength travels apart, from the strongest channel, so the tint is the colour with that
// channel at 1. White within 4 percent leaves the texture alone. steps: levels per channel, few for a colour that
// moves with the hour, so that it does not make a new texture at every small change.
inline uint32_t GlowTint(float r, float g, float b, uint32_t steps) {
    constexpr uint32_t kWhite = 0xFFFFFFu;
    if (!std::isfinite(r) || !std::isfinite(g) || !std::isfinite(b) || steps < 2) return kWhite;
    const float most = (std::max)(r, (std::max)(g, b));
    if (!(most > 0.0f)) return kWhite;
    const float c[3] = { r / most, g / most, b / most };
    if ((std::min)(c[0], (std::min)(c[1], c[2])) >= 0.96f) return kWhite;
    uint32_t tint = 0;
    for (int k = 0; k < 3; ++k) {
        const float level = std::floor((std::max)(c[k], 0.0f) * (float)(steps - 1) + 0.5f);
        tint = (tint << 8) | (uint32_t)(level * 255.0f / (float)(steps - 1) + 0.5f);
    }
    return tint;
}

// Whether a glow map of this linear strength shows nothing in the game. In the official models five materials lie between 0
// and 0.007 (road signs 0.006, vulture, young radroach, gore), the next ones at 0.03 and from 0.117 up. The game's exposure
// moves by a few stops, that of the ray traced picture by about 9 at night, which made such a glow white.
inline bool GlowTooFaint(float strength) { return strength < 0.015f; }

// The game's sunlight against that of a clear noon, both screen values: the factor on the sun's strength. The game
// raises its sunlight colour to the power 2.2 before it lights anything; asGame does the same.
inline float SunShare(float value, float clearNoon, bool asGame) {
    const float share = (std::max)(value, 0.0f) / clearNoon;
    return (std::min)(asGame ? std::pow(share, 2.2f) : share, 4.0f);
}

}  // namespace LightRules
