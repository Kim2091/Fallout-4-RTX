// The game's rules for its lamps (src/light_rules.h).

#include "light_rules.h"

#include <cstdio>
#include <random>

namespace {
int g_checks = 0, g_failed = 0;

void Check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) { ++g_failed; std::printf("FAILED: %s\n", what); }
}

bool Near(float a, float b, float tolerance) { return std::fabs(a - b) <= tolerance; }

// The flicker as the game computes it: three phases at random speeds, each starting over at a full turn.
struct Flicker {
    float phase[3] = { 1.0f, 0.0f, 0.0f };
    std::mt19937 random{ 7 };
    float Step(float seconds) {
        const float range[3][2] = { { 1.1f, 13.1f }, { 1.2f, 13.2f }, { 1.3f, 19.3f } };
        for (int k = 0; k < 3; ++k) {
            phase[k] += std::uniform_real_distribution<float>(range[k][0], range[k][1])(random) * seconds;
            if (phase[k] > 6.2831853f) phase[k] -= 6.2831853f;
        }
        return (std::sin((phase[1] + 0.5f) * 1.3f) + 1.0f) * (std::sin((phase[0] + 1.7f) * 1.1f) + 1.0f) / 12.0f +
               0.2f * std::sin((phase[2] + 0.3f) * 3.0f);
    }
};
}  // namespace

int main() {
    using namespace LightRules;

    Check(MotionOf(0x8, 0.5f) == Motion::Flicker && MotionOf(0x88, 0.5f) == Motion::Flicker, "flicker wins over pulse");
    Check(MotionOf(0x80, 0.5f) == Motion::Pulse && MotionOf(0x100, 0.5f) == Motion::Pulse, "both kinds of pulse");
    Check(MotionOf(0x1C00, 0.5f) == Motion::Steady && MotionOf(0x8, 0.0f) == Motion::Steady, "a steady light");

    // An hour of a candle: the constants describe what the game does.
    Flicker flicker;
    double sum = 0.0;
    float most = -1.0f, least = 1.0f;
    const int steps = 60 * 3600;
    for (int i = 0; i < steps; ++i) {
        const float v = flicker.Step(0.33f / 60.0f);
        sum += v;
        most = (std::max)(most, v);
        least = (std::min)(least, v);
    }
    Check(Near((float)(sum / steps), kFlickerMeanI, 0.01f), "average of the flicker");
    Check(most <= kFlickerMaxI && most > kFlickerMaxI - 0.05f && least > -0.21f, "range of the flicker");

    Check(Near(AverageShare(Motion::Flicker, 0.6f), 0.732f, 0.001f), "a fire at amplitude 0.6 averages 73 percent");
    Check(Near(AverageShare(Motion::Pulse, 0.6f), 0.7f, 1e-5f), "a pulse averages its middle");
    Check(AverageShare(Motion::Steady, 0.6f) == 1.0f, "a steady light keeps its strength");

    Check(Near(LiveShare(Motion::Flicker, 0.6f, 1.5f, 2.0f), 0.75f, 1e-5f), "the live brightness is taken");
    Check(LiveShare(Motion::Flicker, 0.6f, 2.0f, 2.0f) == AverageShare(Motion::Flicker, 0.6f),
          "a far light the game has not moved yet gets the average");
    Check(LiveShare(Motion::Pulse, 0.6f, 2.0f, 2.0f) == 1.0f, "a pulse reaches its full fade");
    Check(LiveShare(Motion::Pulse, 1.0f, 0.0f, 2.0f) == kMinShare, "a pulse at black stays in the scene");
    Check(LiveShare(Motion::Flicker, 0.6f, NAN, 2.0f) == AverageShare(Motion::Flicker, 0.6f) &&
          LiveShare(Motion::Flicker, 0.6f, 1.0f, 0.0f) == AverageShare(Motion::Flicker, 0.6f), "unusable values");
    Check(!ShareChanged(0.7f, 0.71f) && !ShareChanged(0.71f, 0.7f), "one percent is not sent");
    Check(ShareChanged(0.7f, 0.72f) && ShareChanged(0.72f, 0.7f), "three percent is sent");

    // The runtime's cone (lightShapingCalcScaledRadialFalloff) against the game's straight ramp.
    const auto runtime = [](float cosine, float cosHalf, float softness) {
        const float t = (std::min)((std::max)((cosine - cosHalf) / softness, 0.0f), 1.0f);
        return t * t * (3.0f - 2.0f * t);
    };
    for (const float full : { 20.0f, 50.0f, 90.0f, 150.0f }) {
        const float cosHalf = std::cos(0.5f * full * 0.01745329f);
        const float softness = SpotSoftness(full);
        float worst = 0.0f, total = 0.0f, gameTotal = 0.0f;
        for (int i = 0; i <= 1000; ++i) {
            const float cosine = cosHalf + (1.0f - cosHalf) * (float)i / 1000.0f;
            const float game = (cosine - cosHalf) / (1.0f - cosHalf);
            const float ours = runtime(cosine, cosHalf, softness);
            worst = (std::max)(worst, std::fabs(ours - game));
            total += ours;
            gameTotal += game;
        }
        Check(Near(runtime(1.0f, cosHalf, softness), 1.0f, 1e-3f), "a spot is full on its axis");
        Check(worst < 0.1f, "a spot's edge is close to the game's");
        Check(Near(total / gameTotal, 1.0f, 0.001f), "a spot gives the game's light in total");
    }
    Check(Near(1.0f / runtime(1.0f, std::cos(25.0f * 0.01745329f), 0.2f), 2.2087f, 0.001f),
          "the old gain of the workshop construction light was this error");

    const float usual[3] = { 0.0f, 1.0f, 2.0f }, flat[3] = { 0.0f, 0.0f, 2.0f }, steep[3] = { 0.0f, 1.0f, 100.0f };
    const float empty[3] = { 0.0f, 0.0f, 0.0f }, black[3] = { 1.0f, 0.0f, 2.0f }, broken[3] = { 0.0f, NAN, 2.0f };
    Check(FalloffGain(usual, 0.5f) == 1.0f && FalloffGain(usual, 0.8f) == 1.0f, "the usual curve changes nothing");
    Check(Near(FalloffGain(flat, 0.5f), 1.883f, 0.001f), "a light without falloff is 1.88 times as bright at half range");
    Check(Near(FalloffGain(steep, 0.5f), 1.883f, 0.001f), "an exponent of 100 is nearly the same");
    Check(FalloffGain(empty, 0.5f) == FalloffGain(flat, 0.5f), "all zeros is no falloff either");
    Check(FalloffGain(black, 0.5f) == 0.05f && FalloffGain(broken, 0.5f) == 1.0f, "black and unusable numbers");

    Check(GlowTint(1.0f, 1.0f, 1.0f, 256) == 0xFFFFFFu && GlowTint(0.3f, 0.3f, 0.295f, 256) == 0xFFFFFFu, "white and grey");
    Check(GlowTint(1.0f, 0.91f, 0.56f, 256) == 0xFFE88Fu, "a warm subway lamp");
    Check(GlowTint(0.5f, 0.0f, 0.0f, 256) == 0xFF0000u, "a dim red bulb: the strength is not in the tint");
    Check(GlowTint(4.0f, 2.0f, -1.0f, 256) == 0xFF8000u, "a colour above 1 and one below 0");
    Check(GlowTint(1.0f, 0.70f, 0.40f, 16) == GlowTint(0.8f, 0.568f, 0.318f, 16), "small moves keep the texture");
    Check(GlowTint(0.0f, 0.0f, 0.0f, 256) == 0xFFFFFFu && GlowTint(NAN, 1.0f, 0.0f, 256) == 0xFFFFFFu, "no colour");

    Check(GlowTooFaint(std::pow(0.1f, 2.2f)) && GlowTooFaint(0.0f), "the reflectors of road signs");
    Check(!GlowTooFaint(0.029f) && !GlowTooFaint(0.119f), "an emergency light and the blasted forest's fungus");

    Check(Near(SunShare(0.859f, 0.859f, true), 1.0f, 1e-5f) && SunShare(0.859f, 0.859f, false) == 1.0f, "a clear noon");
    Check(Near(SunShare(0.44f, 1.0f, true), 0.164f, 0.001f) && Near(SunShare(0.44f, 1.0f, false), 0.44f, 1e-5f), "overcast");
    Check(SunShare(5.0f, 1.0f, true) == 4.0f && SunShare(-1.0f, 1.0f, true) == 0.0f, "limits of the sun");

    std::printf("light_rules: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
