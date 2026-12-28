// How far a scrolling picture moves on the screen (src/effect_step.h).

#include "effect_step.h"

#include <cstdio>
#include <vector>

namespace {
int g_checks = 0, g_failed = 0;

void Check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) { ++g_failed; std::printf("FAILED: %s\n", what); }
}

bool Near(float a, float b, float tolerance) { return std::fabs(a - b) <= tolerance; }

struct Vertex { float p[3]; float t[2]; };

EffectStep::Extent Of(const std::vector<Vertex>& v, const std::vector<uint32_t>& i) {
    return EffectStep::Measure(v.size(), i.data(), i.size(), [&](size_t k) { return v[k].p; }, [&](size_t k) { return v[k].t; });
}
}  // namespace

int main() {
    // A card 200 wide and 100 high, its picture repeated twice across and once down.
    const std::vector<Vertex> card = {
        { { 0, 0, 0 }, { 0, 0 } }, { { 200, 0, 0 }, { 2, 0 } }, { { 200, 0, 100 }, { 2, 1 } }, { { 0, 0, 100 }, { 0, 1 } } };
    const std::vector<uint32_t> quad = { 0, 1, 2, 0, 2, 3 };
    const EffectStep::Extent e = Of(card, quad);
    Check(Near(e.unitsPerU, 100.0f, 0.01f) && Near(e.unitsPerV, 100.0f, 0.01f), "units per texture coordinate of a card");
    Check(Near(e.center[0], 100.0f, 0.01f) && Near(e.center[2], 50.0f, 0.01f), "middle of a card");
    Check(Near(e.radius, 111.803f, 0.01f), "radius of a card");

    // 90 degrees high: 540 pixels per unit of tangent. A step of 0.01 is one unit on the card.
    Check(Near(EffectStep::Pixels(e, 0.01f, 0.0f, 1.0f, 1111.803f, 90.0f), 0.54f, 0.001f), "a step across, 1000 units away");
    Check(Near(EffectStep::Pixels(e, 0.0f, -0.01f, 1.0f, 1111.803f, 90.0f), 0.54f, 0.001f), "a step back up counts the same");
    Check(Near(EffectStep::Pixels(e, 0.01f, 0.0f, 2.0f, 2223.606f, 90.0f), 0.54f, 0.001f), "twice as big and twice as far looks the same");
    Check(EffectStep::Pixels(e, 0.01f, 0.0f, 1.0f, 5111.803f, 90.0f) < 0.12f, "further away it is less");
    Check(EffectStep::Pixels(e, 0.0f, 0.0f, 1.0f, 1111.803f, 90.0f) == 0.0f, "no step, no pixels");

    // Cannot say: always sent.
    Check(EffectStep::Pixels(e, 0.0001f, 0.0f, 1.0f, 50.0f, 90.0f) > 1.0e30f, "camera inside the shape");
    std::vector<Vertex> flat = card;
    for (Vertex& v : flat) v.t[0] = v.t[1] = 0.5f;
    Check(EffectStep::Pixels(Of(flat, quad), 0.0001f, 0.0f, 1.0f, 1111.0f, 90.0f) > 1.0e30f, "a shape without texture coordinates");
    Check(EffectStep::Pixels(Of(card, { 0, 1, 9 }), 0.0001f, 0.0f, 1.0f, 1111.0f, 90.0f) > 1.0e30f, "indices past the end");
    Check(EffectStep::Pixels(EffectStep::Extent(), 1.0f, 1.0f, 1.0f, 1000.0f, 90.0f) > 1.0e30f, "an empty shape");
    Check(EffectStep::Pixels(e, std::nanf(""), 0.0f, 1.0f, 1111.0f, 90.0f) > 1.0e30f, "a broken step");

    // A triangle without area beside a good one changes nothing.
    Check(Near(Of(card, { 0, 1, 2, 0, 0, 3 }).unitsPerU, 100.0f, 0.01f), "a triangle without area");

    std::printf("effect_step: %d checks, %d failed: %s\n", g_checks, g_failed, g_failed ? "FAIL" : "PASS");
    return g_failed ? 1 : 0;
}
