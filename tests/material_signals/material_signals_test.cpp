// What a material gets from the game's own values (src/material_signals.h), and the mean colour of a picture (src/level_colour.h).
#include "level_colour.h"
#include "material_signals.h"

#include <cstdio>
#include <string>
#include <vector>

using MaterialSignals::Signals;
using MaterialSignals::Switches;
using MaterialTable::ClassValues;
using MaterialTable::Layers;

static int g_failed = 0, g_checks = 0;
#define CHECK(x) do { ++g_checks; if (!(x)) { std::printf("FAILED line %d: %s\n", __LINE__, #x); ++g_failed; } } while (0)
static bool Near(float a, float b, float by = 0.02f) { return std::fabs(a - b) <= by; }

static Layers Cloth() {
    Layers l;
    l.active = l.values.hasFuzz = true;
    l.values.fuzzWeight = 0.4f;
    l.values.fuzzRoughness = 0.55f;
    l.values.fuzzColorMode = ClassValues::FuzzColor::Albedo;
    l.values.fuzzAlbedoMix = 1.0f;
    return l;
}

static void Metals() {
    float t[3];
    const float gold[3] = { 0.94f, 0.78f, 0.37f }, iron[3] = { 0.53f, 0.51f, 0.49f }, dark[3] = { 0.03f, 0.02f, 0.01f };
    const float blue[3] = { 0.1f, 0.2f, 0.5f }, red[3] = { 0.5f, 0.05f, 0.05f }, broken[3] = { NAN, 1, 1 };
    CHECK(MaterialSignals::MetalTint(gold, t) && Near(t[0], 1.0f) && Near(t[1], 0.95f) && Near(t[2], 0.75f, 0.03f));
    CHECK(!MaterialSignals::MetalTint(iron, t) && !MaterialSignals::MetalTint(dark, t));
    CHECK(!MaterialSignals::MetalTint(blue, t) && !MaterialSignals::MetalTint(red, t));   // paint
    CHECK(!MaterialSignals::MetalTint(broken, t));

    Signals s;
    s.picturesKnown = true;
    s.metalShare = 0.5f;
    std::copy(gold, gold + 3, s.metalColor);
    const auto run = [&](const std::string& cls, bool own = false, Switches on = {}, const float* tint = nullptr) {
        Layers l;
        l.active = true;
        if (tint) {
            l.values.hasMetalTint = true;
            std::copy(tint, tint + 3, l.values.metalTint);
        }
        MaterialSignals::Apply(s, on, own, cls, l);
        return l;
    };
    CHECK(run("metal.plain").values.hasMetalTint);
    // Bark, boulders and paint with an environment map are drawn as metal in places: never tinted.
    CHECK(!run("dry.wood").values.hasMetalTint && !run("none").values.hasMetalTint && !run("-").values.hasMetalTint);
    CHECK(run("dry.wood").metalFace[2] == 1.0f);
    Switches off;
    off.layers = false;
    CHECK(!run("metal.plain", false, off).values.hasMetalTint && run("metal.plain", false, off).metalFace[2] == 1.0f);

    const float brass[3] = { 1.0f, 0.95f, 0.80f };
    Layers l = run("metal.brass", false, {}, brass);
    CHECK(l.values.hasMetalTint && l.values.metalTint[2] == 0.80f && Near(l.metalFace[1], 0.84f) && Near(l.metalFace[2], 0.475f));
    s.metalShare = 0.01f;   // hardly a metal texel: the edge is left out, the colour of the reflection stays
    l = run("metal.brass", false, {}, brass);
    CHECK(!l.values.hasMetalTint && l.values.metalTint[2] == 1.0f && Near(l.metalFace[2], 0.475f));
    CHECK(run("metal.mine", true, off, brass).values.hasMetalTint);   // a player's own rule counts, also with the switch off
    CHECK(!run("metal.plain").values.hasMetalTint);
}

static void Fibres() {
    Signals s;
    Layers l = Cloth();
    MaterialSignals::Apply(s, {}, false, "cloth.wear", l);
    CHECK(!l.values.hasFuzz);   // colour not known: none rather than white

    s.clothKnown = true;
    s.clothColor[0] = 0.2f, s.clothColor[1] = 0.1f, s.clothColor[2] = 0.05f;
    l = Cloth();
    MaterialSignals::Apply(s, {}, false, "cloth.wear", l);
    CHECK(l.values.hasFuzz && l.values.fuzzColorMode == ClassValues::FuzzColor::Rgb);
    CHECK(Near(l.values.fuzzColor[0], 0.4f) && Near(l.values.fuzzColor[1], 0.2f) && Near(l.values.fuzzColor[2], 0.1f));

    const float white[3] = { 0.9f, 0.9f, 0.9f };
    float out[3];
    MaterialSignals::FibreColor(white, out);
    CHECK(Near(out[0], 0.9f));

    s.picturesKnown = true;
    s.metalShare = 0.9f;
    l = Cloth();
    MaterialSignals::Apply(s, {}, false, "cloth.wear", l);
    CHECK(!l.values.hasFuzz);   // bare metal

    l = Cloth();
    l.values.fuzzColorMode = ClassValues::FuzzColor::White;
    s.metalShare = 0.0f;
    MaterialSignals::Apply(s, {}, true, "cloth.mine", l);
    CHECK(l.values.hasFuzz && l.values.fuzzColorMode == ClassValues::FuzzColor::White);   // the player asked for white
}

static void Diffuse() {
    Signals s;
    const auto rough = [&](bool own = false, Switches on = {}, const std::string& cls = "-") {
        Layers l;
        MaterialSignals::Apply(s, on, own, cls, l);
        return l.values.hasDiffuseRoughness ? l.values.diffuseRoughness : 0.0f;
    };
    CHECK(rough() == 0.0f);
    s.glossKnown = true;
    s.gloss = 0.3f;
    CHECK(rough() == 0.0f);   // skin, hair, eyes, water, glass
    s.solid = true;
    CHECK(Near(rough(), 0.7f));
    Switches half;
    half.diffuseRoughness = 0.5f;
    CHECK(Near(rough(false, half), 0.35f));
    half.layers = false;
    CHECK(rough(false, half) == 0.0f);
    CHECK(rough(true, {}, "none") == 0.0f);   // the player's own class none keeps everything off
    s.gloss = 1.0f;
    CHECK(rough() == 0.0f);
}

static void Pictures() {
    using namespace LevelColour;
    CHECK(Near(Linear(255), 1.0f, 1e-5f) && Linear(0) == 0.0f && Near(Linear(128), 0.2159f, 0.001f));
    // One BC1 block of plain red.
    const uint8_t bc1[8] = { 0x00, 0xF8, 0x00, 0xF8, 0, 0, 0, 0 };
    Grid g;
    Sample(Kind::Bc1, 4, 4, bc1, 8, g);
    float m[3];
    Mean(g, m);
    CHECK(Near(m[0], 1.0f) && m[1] == 0.0f && m[2] == 0.0f && Near(MeanChannel(g, 0), 1.0f) && MeanChannel(g, 1) == 0.0f);
    // BC5: red 0.8, green 0.4.
    const uint8_t bc5[16] = { 204, 204, 0, 0, 0, 0, 0, 0, 102, 102, 0, 0, 0, 0, 0, 0 };
    Grid s;
    Sample(Kind::Bc5, 4, 4, bc5, 16, s);
    CHECK(Near(MeanChannel(s, 0), 0.8f, 0.01f) && Near(MeanChannel(s, 1), 0.4f, 0.01f));

    // Dark brown under a high specular level is metal, a bright colour is paint, a low level is neither.
    Grid brown, bright;
    for (size_t i = 0; i < g.size(); i += 4) {
        const uint8_t b[4] = { 80, 60, 30, 255 }, w[4] = { 230, 230, 230, 255 };
        std::copy(b, b + 4, &brown[i]);
        std::copy(w, w + 4, &bright[i]);
    }
    float c[3], share = 0.0f;
    MeanMetal(brown, s, {}, c, share);
    CHECK(share > 0.9f && c[0] > c[1] && c[1] > c[2]);
    MeanMetal(bright, s, {}, c, share);
    CHECK(share < 0.01f);
    MetalRule weak;
    weak.peak = 0.3f;
    MeanMetal(brown, s, weak, c, share);
    CHECK(share == 0.0f && c[0] == 0.0f);

    uint32_t level = 99;
    CHECK(Level(Kind::Bc1, 1024, 1024, 11, level) && level == 5);
}

int main() {
    Metals();
    Fibres();
    Diffuse();
    Pictures();
    std::printf("%d checks, %d failed\n", g_checks, g_failed);
    return g_failed != 0;
}
