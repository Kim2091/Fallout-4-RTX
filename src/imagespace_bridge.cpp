#include "imagespace_bridge.h"

#include "config.h"
#include "game_addresses.h"
#include "loading_fade.h"
#include "loading_fade_math.h"
#include "loading_menu_watch.h"
#include "remix_renderer.h"
#include "f4se/PluginAPI.h"  // _MESSAGE

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <chrono>
#include <filesystem>
#include <string>
#include <system_error>

// Where the state lives (Fallout4.exe 1.11.240, found by recording the
// objects every 5 ms through a Fat Man explosion, whose ImageSpace modifier
// ExplosionNukeImod has known curves; deploy/fx-plan/FX-PLAN.md, section 4):
// the static ImageSpaceManager (F4SE 1.11.191 g_imageSpaceManager 0x3E47AF0;
// its neighbours ShadowSceneNode and FocusShadowMax moved by 0x169C0 to
// 1.11.240) holds at +0 a pointer to the blended data:
//   +0xA4 saturation, +0xA8 brightness, +0xAC contrast (1 = unchanged)
//   +0xB0 tint amount, +0xB4 tint r g b
//   +0xD8 fade amount, +0xDC fade r g b
//   +0xE8 blur radius
//   +0x8C bloom scale (0.38 at rest at Sanctuary at night, 0.80 at a Fat
//         Man's peak; the rest of +0x80..+0xA0 is eye adaptation and other
//         HDR values)
//   +0xF0 radial blur strength, +0xF4 ramp up, +0xF8 start, +0xFC ramp down,
//         +0x100 down start, +0x104/+0x108 centre (screen UV), +0x10C not
//         identified (0.4..1). Confirmed field by field against the IMAD
//         records: the night-vision scope (zd_ScopeNightVision: 0.25, ramp up
//         0.1, start 0.25, no ramp down) logs "radial=0.250 (0.100 0.250
//         0.000 0.000 0.500 0.500 ...)"; VATS (VATSPlaybackDesat*: 0.15, 0.1,
//         0.4) logs 0.150 (0.100 0.400 ...). Start and down start are
//         distances from the centre, not times: see the effect's radial blur.
//         These fields are not cleared when the last radial blur modifier
//         ends: after VATS they keep VATS's 0.15 for minutes (smoke run
//         20261211 runA). What the game draws is decided by its predicate
//         (below), and the shader constants are exactly these fields (the
//         setup at 1.11.240 0x142237A20: c0 = strength, ramp up, start, ramp
//         down; c1 = centre u v, down start; start, down start and centre are
//         scaled by the dynamic resolution, 1 without it).
// The game's radial blur predicate (1.11.240 0x1422379E0, the only reader of
// bDoRadialBlur:Imagespace): it draws the pass when a byte flag is clear
// (0x143E71A80; set while a mode turns the ImageSpace effects off), the
// strength at +0xF0 is above 0 and bDoRadialBlur is on.
// The offsets are the same in 1.10.163 and 1.10.984: the game's code uses every
// one of them equally often in the three exes. The addresses of the manager and
// the predicate per version are in the address table (game_addresses.h, features
// ImageSpace and RadialBlur), their evidence in tools/game_versions/pins-*.txt
// and docs/game-versions.md. Without the first the bridge stays off.
uintptr_t ImageSpaceBridge::Manager() { return GameAddr::Addr(GameAddr::ImageSpaceManager); }

namespace {

// The radial blur predicate (see the top). Only its two flags are read, after
// checking its code byte for byte and that it reads the same manager; without
// it the strength alone decides.
struct RadialGate {
    bool resolved = false;
    const volatile uint8_t* modeOff = nullptr;  // nonzero: no radial blur
    const volatile uint8_t* setting = nullptr;  // bDoRadialBlur:Imagespace
};
RadialGate g_gate;

void ResolveRadialGate(uintptr_t manager) {
    g_gate.resolved = true;
    const uint8_t* p = reinterpret_cast<const uint8_t*>(GameAddr::Addr(GameAddr::RadialBlur_ShouldDraw));
    if (!p) {
        _MESSAGE("FO4RemixPlugin: [ImageSpace] radial blur predicate %s; the strength alone decides",
                 GameAddr::FeatureUnavailable(GameAddr::Feature::RadialBlur) ? "not mapped for this version"
                                                                            : "off, see [AddrCheck]");
        return;
    }
    __try {
        // cmp byte [flag], 0 / jne / mov rax, [manager] / xorps / comiss xmm0, [rax+0F0h] / jae /
        // cmp byte [setting], 0 / je / mov al, 1 / ret / xor al, al / ret
        static const int16_t kCode[] = {
            0x80, 0x3D, -1, -1, -1, -1, 0x00, 0x75, 0x1F, 0x48, 0x8B, 0x05, -1, -1, -1, -1, 0x0F, 0x57, 0xC0,
            0x0F, 0x2F, 0x80, 0xF0, 0x00, 0x00, 0x00, 0x73, 0x0C, 0x80, 0x3D, -1, -1, -1, -1, 0x00, 0x74, 0x03,
            0xB0, 0x01, 0xC3, 0x32, 0xC0, 0xC3 };
        for (size_t i = 0; i < sizeof(kCode) / sizeof(kCode[0]); ++i) {
            if (kCode[i] >= 0 && p[i] != static_cast<uint8_t>(kCode[i])) {
                _MESSAGE("FO4RemixPlugin: [ImageSpace] radial blur predicate: unexpected code at +%zu; the strength "
                         "alone decides", i);
                return;
            }
        }
        auto target = [p](size_t dispAt, size_t next) {
            int32_t disp;
            memcpy(&disp, p + dispAt, 4);
            return reinterpret_cast<uintptr_t>(p) + next + disp;
        };
        if (target(12, 16) != manager) {
            _MESSAGE("FO4RemixPlugin: [ImageSpace] radial blur predicate reads another manager; the strength alone "
                     "decides");
            return;
        }
        g_gate.modeOff = reinterpret_cast<const volatile uint8_t*>(target(2, 7));
        g_gate.setting = reinterpret_cast<const volatile uint8_t*>(target(30, 35));
        _MESSAGE("FO4RemixPlugin: [ImageSpace] radial blur follows the game's predicate (flag %d, bDoRadialBlur %d)",
                 *g_gate.modeOff, *g_gate.setting);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_gate.modeOff = g_gate.setting = nullptr;
    }
}

// The runtime compiles an effect's .slang only when it finds slangc.exe; without it (every player's install) it runs
// the shipped .spv modules even when the .slang is newer, and the .slang's parameter list no longer matches the
// module's (2026-12-15: a radial blur change shipped without its modules, so the old shader read the new
// parameters one slot off: radial blur over the whole view, bloom on every pixel). Logged once, loud.
void CheckEffectModules() {
    wchar_t exe[MAX_PATH];
    const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (!n || n >= MAX_PATH) return;
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path dir = fs::path(exe).parent_path() / L"remix-shaders";
    for (const wchar_t* effect : { L"fo4_imagespace", L"fo4_lensflare" }) {
        const fs::path source = dir / (std::wstring(effect) + L".remixfx.slang");
        const auto sourceTime = fs::last_write_time(source, ec);
        if (ec) { ec.clear(); continue; }
        int modules = 0, older = 0;
        for (const auto& entry : fs::directory_iterator(dir, ec)) {
            const std::wstring name = entry.path().filename().wstring();
            if (name.rfind(std::wstring(effect) + L".remixfx.", 0) != 0 || entry.path().extension() != L".spv") continue;
            ++modules;
            const auto t = fs::last_write_time(entry.path(), ec);
            // A minute's slack: an install copies the .slang and its modules in any order within seconds.
            if (!ec && t + std::chrono::minutes(1) < sourceTime) ++older;
            ec.clear();
        }
        ec.clear();
        if (older) {
            _MESSAGE("FO4RemixPlugin: [ImageSpace] WARNING: %d of %d compiled modules of %ls are older than its .slang. "
                     "Without slangc.exe Remix runs the old modules with the new parameter list (wrong blur, bloom "
                     "and colour). Install the .spv files that came with this .slang.", older, modules, effect);
        }
    }
}

// Whether the game draws its radial blur this frame.
bool GameDrawsRadialBlur(float strength) {
    if (!(strength > 0.0f)) return false;
    if (!g_gate.modeOff) return true;
    __try {
        // [GameSideOverrides] NoRadialBlur clears bDoRadialBlur while the raster is hidden; that is a saving on the
        // game's own pass, not a choice about the picture, so only the game's mode flag counts then.
        return *g_gate.modeOff == 0 && (g_config.gsoNoRadialBlur || *g_gate.setting != 0);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return true;
    }
}

struct State {
    float hdr[9];          // +0x80..+0xA0; hdr[3] is the bloom scale, hdr[6] the sunlight scale
    float radialExtra[7];  // +0xF4..+0x10C: ramp up, start, ramp down, down start, centre u v, unknown
    float cinematic[3];
    float tint[4];   // amount, r, g, b
    float fade[4];   // amount, r, g, b
    float blur;
    float radial;
};

bool ReadState(uintptr_t manager, State& s) {
    __try {
        const uintptr_t data = *reinterpret_cast<const uintptr_t*>(manager);
        if (data < 0x10000) return false;
        auto f = [data](uintptr_t off) { return *reinterpret_cast<const float*>(data + off); };
        for (int k = 0; k < 3; ++k) s.cinematic[k] = f(0xA4 + 4 * k);
        for (int k = 0; k < 4; ++k) s.tint[k] = f(0xB0 + 4 * k);
        for (int k = 0; k < 4; ++k) s.fade[k] = f(0xD8 + 4 * k);
        s.blur = f(0xE8);
        s.radial = f(0xF0);
        for (int k = 0; k < 9; ++k) s.hdr[k] = f(0x80 + 4 * k);
        for (int k = 0; k < 7; ++k) s.radialExtra[k] = f(0xF4 + 4 * k);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Live data looks like an ImageSpace: the amounts are 0..1, the cinematic
// multipliers small. Anything else (not filled in yet, or the wrong address on
// an unexpected build) is not published.
bool Plausible(const State& s) {
    auto in = [](float v, float lo, float hi) { return std::isfinite(v) && v >= lo && v <= hi; };
    for (float v : s.cinematic) if (!in(v, 0.0f, 100.0f)) return false;
    return in(s.tint[0], -0.01f, 100.0f) && in(s.fade[0], -0.01f, 100.0f) && in(s.blur, -0.01f, 1000.0f) &&
           in(s.radial, -0.01f, 100.0f);
}

float Clean(float v, float lo, float hi, float fallback) {
    if (!std::isfinite(v)) return fallback;
    return v < lo ? lo : (v > hi ? hi : v);
}

// Queues the value when its text changed since the last push.
void Push(const char* key, std::string& last, const char* fmt, float a, float b = 0.0f,
          float c = 0.0f, float d = 0.0f) {
    char buf[96];
    snprintf(buf, sizeof(buf), fmt, a, b, c, d);
    if (last == buf) return;
    last = buf;
    RemixRenderer::QueueGameValue(key, buf);
}

std::string g_last[12];
bool g_logged = false;

// The slow part of the state (the weather's and location's base ImageSpace)
// goes to the runtime's own color grade (__grade.*); what an ImageSpace
// modifier adds on top (an explosion's flash, a hit's tint) goes to the
// fo4_imagespace RemixFx effect (__fo4.imod.*). The game keeps only the blend,
// so the base is tracked: it follows the blended values over ~2 s, and holds
// while a transient modifier is visible (fade, blur or radial blur above
// zero) and for 12 s after (an explosion's brightness and tint outlast its
// flash: the Fat Man's brightness is still 2x at 3 s, its modifier lasts 8 s).
// A modifier without those (a radiation tint) settles into the grade.
struct Base {
    bool  valid = false;
    float cinematic[3] = { 1, 1, 1 };
    float tint[4] = { 0, 1, 1, 1 };
    float radial = 0.0f;  // the resting radial blur strength
    float bloom = 0.0f;   // the resting bloom scale
    float sunlight = 0.0f;  // the resting sunlight scale
};
Base     g_base;
uint64_t g_lastTick = 0;
uint64_t g_lastTransientTick = 0;
constexpr uint64_t kTransientHoldMs = 12000;

}  // namespace

float ImageSpaceBridge::SunlightScale() {
    return g_base.valid ? g_base.sunlight : 0.0f;
}

void ImageSpaceBridge::PushOncePerFrame() {
    const uintptr_t manager = Manager();
    if (!g_config.effectsImageSpaceValues || !manager) return;
    // The loading-screen fade steps every frame, loading screens included (src/loading_fade.h).
    float screenFade[4];
    LoadingFade::Step(screenFade);
    if (!LoadingMenuWatch::WorldActive()) return;
    State s;
    if (!ReadState(manager, s)) return;
    if (!g_gate.resolved) ResolveRadialGate(manager);
    if (!Plausible(s)) {
        static bool sLogged = false;
        if (!sLogged) {
            sLogged = true;
            _MESSAGE("FO4RemixPlugin: [ImageSpace] SKIP: values out of range (cinematic %g %g %g, tint %g, fade %g, "
                     "blur %g, radial %g)", s.cinematic[0], s.cinematic[1], s.cinematic[2], s.tint[0], s.fade[0],
                     s.blur, s.radial);
        }
        return;
    }
    for (int k = 0; k < 3; ++k) s.cinematic[k] = Clean(s.cinematic[k], 0, 8, 1);
    s.tint[0] = Clean(s.tint[0], 0, 1, 0);
    for (int k = 1; k < 4; ++k) s.tint[k] = Clean(s.tint[k], 0, 1, 1);
    s.fade[0] = Clean(s.fade[0], 0, 1, 0);
    for (int k = 1; k < 4; ++k) s.fade[k] = Clean(s.fade[k], 0, 1, 1);
    s.blur = Clean(s.blur, 0, 16, 0);
    s.radial = Clean(s.radial, 0, 1, 0);
    const float bloomScale = Clean(s.hdr[3], 0, 16, 0);
    const float sunlightScale = Clean(s.hdr[6], 0, 64, 0);
    if (!g_logged) {
        g_logged = true;
        CheckEffectModules();
        _MESSAGE("FO4RemixPlugin: [ImageSpace] publishing __fo4.imod.* and __grade.* (cinematic %.2f %.2f %.2f, "
                 "tint %.2f, fade %.2f, blur %.2f, radial %.2f)", s.cinematic[0], s.cinematic[1], s.cinematic[2],
                 s.tint[0], s.fade[0], s.blur, s.radial);
    }

    // Base tracking.
    const uint64_t now = GetTickCount64();
    const float dt = g_lastTick ? (float)(now - g_lastTick) * 0.001f : 0.0f;
    g_lastTick = now;
    // A modifier plays while there is a fade or a blur, or the radial blur is above its resting strength.
    if (s.fade[0] > 0.002f || s.blur > 0.01f || (g_base.valid && s.radial > g_base.radial + 0.01f)) {
        g_lastTransientTick = now;
    }
    // While one plays: the raw values every 50 ms, capped.
    static uint64_t sLastDump = 0;
    static int sDumps = 0;
    if (g_lastTransientTick == now && now - sLastDump >= 50 && sDumps < 400) {
        sLastDump = now;
        ++sDumps;
        _MESSAGE("FO4RemixPlugin: [ImageSpace] t=%llu fade=%.3f blur=%.2f radial=%.3f (%.3f %.3f %.3f %.3f %.3f %.3f %.3f) "
                 "cin=%.3f %.3f %.3f hdr=%.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f",
                 (unsigned long long)now, s.fade[0], s.blur, s.radial, s.radialExtra[0], s.radialExtra[1],
                 s.radialExtra[2], s.radialExtra[3], s.radialExtra[4], s.radialExtra[5], s.radialExtra[6],
                 s.cinematic[0], s.cinematic[1], s.cinematic[2], s.hdr[0], s.hdr[1], s.hdr[2], s.hdr[3], s.hdr[4],
                 s.hdr[5], s.hdr[6], s.hdr[7], s.hdr[8]);
    }
    const bool transient = g_lastTransientTick && now - g_lastTransientTick < kTransientHoldMs;
    if (!g_base.valid || dt > 1.0f) {
        if (!transient || !g_base.valid) {
            for (int k = 0; k < 3; ++k) g_base.cinematic[k] = s.cinematic[k];
            for (int k = 0; k < 4; ++k) g_base.tint[k] = s.tint[k];
            g_base.radial = s.radial;
            g_base.bloom = bloomScale;
            g_base.sunlight = sunlightScale;
            g_base.valid = true;
        }
    } else if (!transient) {
        const float w = (std::min)(dt / 2.0f, 1.0f);
        for (int k = 0; k < 3; ++k) g_base.cinematic[k] += (s.cinematic[k] - g_base.cinematic[k]) * w;
        for (int k = 0; k < 4; ++k) g_base.tint[k] += (s.tint[k] - g_base.tint[k]) * w;
        g_base.radial += (s.radial - g_base.radial) * w;
        g_base.bloom += (bloomScale - g_base.bloom) * w;
        g_base.sunlight += (sunlightScale - g_base.sunlight) * w;
    }

    // The base: the runtime's color grade.
    Push("__grade.saturation", g_last[5], "%.3f", g_base.cinematic[0]);
    Push("__grade.brightness", g_last[6], "%.3f", g_base.cinematic[1]);
    Push("__grade.contrast", g_last[7], "%.3f", g_base.cinematic[2]);
    Push("__grade.tint", g_last[8], "%.3f %.3f %.3f %.3f", g_base.tint[1], g_base.tint[2], g_base.tint[3],
         g_base.tint[0]);

    // The modifiers on top: the RemixFx effect. Cinematic as the ratio to the
    // base; the tint where it is stronger than the base's.
    float ratio[3];
    for (int k = 0; k < 3; ++k) {
        ratio[k] = g_base.cinematic[k] > 0.01f ? s.cinematic[k] / g_base.cinematic[k] : 1.0f;
    }
    const float tintExtra = (std::max)(s.tint[0] - g_base.tint[0], 0.0f);
    Push("__fo4.imod.cinematic", g_last[0], "%.3f %.3f %.3f", Clean(ratio[0], 0, 8, 1),
         Clean(ratio[1], 0, 8, 1), Clean(ratio[2], 0, 8, 1));
    // The effect's colours are r g b a; the game stores the amount first.
    Push("__fo4.imod.tint", g_last[1], "%.3f %.3f %.3f %.3f", s.tint[1], s.tint[2], s.tint[3], tintExtra);
    // The fade: the ImageSpace modifier's (an explosion's flash), then the loading-screen fade over it
    // ([Effects] LoadingFade), as one fade with the same result.
    const float imodFade[4] = { s.fade[1], s.fade[2], s.fade[3], s.fade[0] };
    float fade[4];
    LoadingFadeMath::Combine(imodFade, screenFade, fade);
    Push("__fo4.imod.fade", g_last[2], "%.3f %.3f %.3f %.3f", fade[0], fade[1], fade[2], fade[3]);
    Push("__fo4.imod.blur", g_last[3], "%.3f", s.blur);
    // Radial blur: the game's own values, all of them, while the game draws its pass (its predicate: strength above
    // 0, the mode flag clear, bDoRadialBlur on), else strength 0. The effect computes the blur length the way the
    // game's shader does (strength, then ramp up from the start distance, ramp down from the down start distance);
    // with the ramps a scope's blur stays at its edge and a few pixels long. [Effects] RadialBlur=0: never.
    const bool radialOn = g_config.effectsRadialBlur && GameDrawsRadialBlur(s.radial);
    static int sRadialLogged = -1;
    static int sRadialLogs = 0;
    if ((radialOn ? 1 : 0) != sRadialLogged && sRadialLogs < 40) {
        sRadialLogged = radialOn ? 1 : 0;
        ++sRadialLogs;
        _MESSAGE("FO4RemixPlugin: [ImageSpace] radial blur %s: strength %.3f ramp up %.3f start %.3f ramp down %.3f "
                 "down start %.3f centre %.3f %.3f", radialOn ? "on" : "off", s.radial, s.radialExtra[0],
                 s.radialExtra[1], s.radialExtra[2], s.radialExtra[3], s.radialExtra[4], s.radialExtra[5]);
    }
    Push("__fo4.imod.radialBlur", g_last[4], "%.3f %.3f %.3f", radialOn ? s.radial : 0.0f,
         Clean(s.radialExtra[4], 0, 1, 0.5f), Clean(s.radialExtra[5], 0, 1, 0.5f));
    Push("__fo4.imod.radialShape", g_last[11], "%.3f %.3f %.3f %.3f", Clean(s.radialExtra[0], 0, 100, 0),
         Clean(s.radialExtra[1], 0, 100, 0), Clean(s.radialExtra[2], 0, 100, 0), Clean(s.radialExtra[3], 0, 100, 0));
    // Bloom: the game's whole bloom scale, resting value included, since the effect's bloom is the only one (Remix's
    // own stays off): bright things glow all the time, more during an explosion. The lens streak follows the bloom's
    // rise over its resting value at half strength (the game's flare is the explosion light's lens flare, which the
    // bridge does not read).
    const float bloomRise = g_base.bloom > 0.01f ? Clean(bloomScale / g_base.bloom - 1.0f, 0, 8, 0) : 0.0f;
    Push("__fo4.imod.bloom", g_last[9], "%.3f", bloomScale);
    // The game's own lens flares (LensFlares, the fo4_lensflare effect) carry the explosion's streak; the generic
    // horizontal streak stands in only without them.
    Push("__fo4.imod.flare", g_last[10], "%.3f", g_config.effectsLensFlares ? 0.0f : 0.5f * bloomRise);
}
