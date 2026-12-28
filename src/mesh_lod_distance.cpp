#include "mesh_lod_distance.h"

#include "config.h"
#include "game_addresses.h"
#include "game_setting_overrides.h"
#include "hook_chain_game.h"
#include "mesh_lod_distance_math.h"
#include "raster_suppress.h"
#include "f4se/PluginAPI.h"  // _MESSAGE

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>

// Threads: the table is written here, on the thread that presents, and read
// by the game's fade-node LOD update during its scene walk. Each entry is an
// aligned 4-byte float, so a reader sees either the old or the new value of
// an entry; a frame that reads a mix of game and scaled entries picks a level
// for some nodes one frame early or late, which the game's own refill (the
// display-settings apply runs on the main thread while the scene renders)
// does as well. Nothing calls the game's filler (MeshLodFade_Update): it is
// a leaf function writing only this table and four fade timing globals, and
// writing the scaled values directly gives the same table without re-running
// those other writes from a foreign thread.
//
// BSFadeNode (1.11.240 and 1.10.163 alike, BSFadeNode_UpdateLodLevel):
//   +0x11D  fade state (2 = settled)
//   +0x11E  current LOD level: 1 coarsest .. 3 full detail
//   +0x11F  the level before this update

namespace MeshLodDistance {
namespace {

constexpr const char* kTag = "FO4RemixPlugin: [MeshLod]";
constexpr uint32_t kLogInterval     = 300;  // presents per counter line
constexpr uint32_t kRestoreDelay    = 30;   // presents without suppression before restoring
constexpr uint32_t kRewriteLogLimit = 20;   // "game wrote again" lines per session

enum class State : uint8_t { Off, Waiting, Ready };

State                g_state = State::Off;
float*               g_table = nullptr;
MeshLodMath::Tracker g_tracker;
float                g_appliedScale = 1.0f;
uint32_t             g_offFrames = 0;
uint32_t             g_presents = 0;
uint32_t             g_waitFrames = 0;
uint32_t             g_rewriteLogs = 0;
uint64_t             g_rewrites = 0;       // entries the game wrote again (since last line)
uint64_t             g_framesLive = 0;     // presents with the scale applied (since last line)
bool                 g_counterHooked = false;

// Level changes the fade-node update committed (since the last line).
std::atomic<uint64_t> g_toFiner{0};
std::atomic<uint64_t> g_toCoarser{0};

using UpdateLodLevelFn = uint64_t(__fastcall*)(uint8_t* node, float distance);
UpdateLodLevelFn g_updateOriginal = nullptr;

// Runs for every fade node the scene walk reaches, on whichever thread
// walks it: two byte reads and, on a change only, one relaxed increment.
uint64_t __fastcall UpdateLodLevelDetour(uint8_t* node, float distance) {
    const uint8_t before = node[0x11E];
    const uint64_t r = g_updateOriginal(node, distance);
    const uint8_t after = node[0x11E];
    if (after != before) {
        (after > before ? g_toFiner : g_toCoarser).fetch_add(1, std::memory_order_relaxed);
    }
    return r;
}

// The table lives in Fallout4.exe's .data (address check: writable image
// section), so plain accesses cannot fault.
void ReadTable(float* out) { std::memcpy(out, g_table, sizeof(float) * MeshLodMath::kEntries); }

void WriteEntry(int i, float v) {
    *reinterpret_cast<volatile float*>(&g_table[i]) = v;
}

// "full detail within X, reduced detail within Y" for the exterior, trees
// and interiors, from a table image.
void Describe(const float* t, char* out, size_t cap) {
    using namespace MeshLodMath;
    std::snprintf(out, cap,
                  "exterior full detail within %.0f, reduced within %.0f; trees %.0f / %.0f; "
                  "interior %.0f / %.0f",
                  t[kExtFull], t[kExtMid], t[kTreeFull], t[kTreeMid], t[kIntFull], t[kIntMid]);
}

// Compares the table with the game's settings when they can be read.
// False (and logged) when the settings are readable and disagree.
bool CrossCheck(const float* t) {
    using namespace MeshLodMath;
    float values[kSourceCount] = {};
    float scalar = 0.0f;
    if (!GameSettingOverrides::ReadSettingFloat(kScalarName, &scalar)) {
        _MESSAGE("%s the game's fMeshLOD settings cannot be read here (see [AddrCheck] "
                 "IniOverrides); checked the table's shape only", kTag);
        return true;
    }
    for (int s = kL1; s < kSourceCount; ++s) {
        if (!GameSettingOverrides::ReadSettingFloat(kSettingName[s], &values[s])) {
            _MESSAGE("%s setting %s not found; checked the table's shape only", kTag, kSettingName[s]);
            return true;
        }
    }
    float expected[kEntries];
    Expected(values, scalar, expected);
    const int bad = FirstMismatch(t, expected);
    if (bad >= 0) {
        _MESSAGE("%s off: table entry %d holds %.1f, but the game's settings give %.1f "
                 "(%s x fMeshLODFadeScalar %.3f); the table is not what this plugin expects",
                 kTag, bad, t[bad], expected[bad], kSettingName[kSource[bad]], scalar);
        return false;
    }
    _MESSAGE("%s table matches the game's settings (fMeshLODFadeScalar %.3f, Level1/2FadeDist "
             "%.0f/%.0f, tree %.0f/%.0f, interior %.0f/%.0f)", kTag, scalar, values[kL1],
             values[kL2], values[kL1Tree], values[kL2Tree], values[kIntL1], values[kIntL2]);
    return true;
}

// Waiting -> Ready once the game has filled the table and it checks out;
// -> Off when it does not.
void FindTable(const float* t) {
    const MeshLodMath::Shape shape = MeshLodMath::CheckShape(t);
    if (shape == MeshLodMath::Shape::Empty) {
        if (++g_waitFrames == 600)
            _MESSAGE("%s the table is still empty after 600 frames; waiting for the game to fill it",
                     kTag);
        return;
    }
    if (shape != MeshLodMath::Shape::Ok) {
        _MESSAGE("%s off: the table at %p does not look like the game's mesh-LOD distances (%s): "
                 "[0]=%.1f [1]=%.1f [4]=%.1f [11]=%.1f [13]=%.1f [25]=%.1f [37]=%.1f",
                 kTag, static_cast<void*>(g_table), MeshLodMath::ShapeText(shape), t[0], t[1], t[4],
                 t[11], t[13], t[25], t[37]);
        g_state = State::Off;
        return;
    }
    if (!CrossCheck(t)) {
        g_state = State::Off;
        return;
    }
    char desc[192];
    Describe(t, desc, sizeof(desc));
    _MESSAGE("%s game distances: %s (game units; a cell is 4096)", kTag, desc);
    g_tracker.Capture(t);
    g_state = State::Ready;
}

// Writes `target` into every scaled entry that differs; logs what the table
// holds afterwards when `log`.
void WriteTargets(const float* target, const char* what, bool log) {
    for (int i = 0; i < MeshLodMath::kEntries; ++i) {
        if (!MeshLodMath::Scaled(i)) continue;
        if (!MeshLodMath::SameBits(g_table[i], target[i])) WriteEntry(i, target[i]);
        g_tracker.written[i] = target[i];
    }
    if (!log) return;
    float back[MeshLodMath::kEntries];
    ReadTable(back);
    int wrong = 0;
    for (int i = 0; i < MeshLodMath::kEntries; ++i)
        if (MeshLodMath::Scaled(i) && !MeshLodMath::SameBits(back[i], target[i])) ++wrong;
    char desc[192];
    Describe(back, desc, sizeof(desc));
    _MESSAGE("%s %s; table read back: %s%s", kTag, what, desc,
             wrong ? " (some entries did not take the write)" : "");
}

void Apply(float scale, const float* cur) {
    bool logRewrite = false;
    if (g_tracker.live) {
        const int n = g_tracker.Refresh(cur);
        if (n > 0) {
            g_rewrites += (uint64_t)n;
            logRewrite = g_rewriteLogs++ < kRewriteLogLimit;
            if (logRewrite)
                _MESSAGE("%s the game wrote %d of its LOD distances again (display settings applied, "
                         "or another mod); scaling them again", kTag, n);
        }
    } else {
        g_tracker.Capture(cur);
    }
    float target[MeshLodMath::kEntries] = {};
    g_tracker.Targets(scale, target);
    const bool changed = !g_tracker.live || scale != g_appliedScale;
    char what[64];
    std::snprintf(what, sizeof(what), "applied x%.2f", scale);
    WriteTargets(target, what, changed || logRewrite);
    g_tracker.live = true;
    g_appliedScale = scale;
}

void Restore() {
    float cur[MeshLodMath::kEntries];
    ReadTable(cur);
    g_tracker.Refresh(cur);  // the game's own rewrites since the last frame win
    WriteTargets(g_tracker.base, "restored the game's distances", true);
    g_tracker.live = false;
    g_appliedScale = 1.0f;
}

void LogCounters() {
    const uint64_t finer   = g_toFiner.exchange(0, std::memory_order_relaxed);
    const uint64_t coarser = g_toCoarser.exchange(0, std::memory_order_relaxed);
    const char* state = g_state == State::Ready ? (g_tracker.live ? "applied" : "game values")
                        : g_state == State::Waiting ? "waiting for the table" : "off";
    if (g_counterHooked) {
        _MESSAGE("%s (last %u frames) LOD level changes=%llu (to finer %llu, to coarser %llu) | "
                 "scale x%.2f %s, live %llu/%u frames, game rewrites %llu",
                 kTag, kLogInterval, (unsigned long long)(finer + coarser),
                 (unsigned long long)finer, (unsigned long long)coarser,
                 g_tracker.live ? g_appliedScale : 1.0f, state, (unsigned long long)g_framesLive,
                 kLogInterval, (unsigned long long)g_rewrites);
    } else if (g_state != State::Off) {
        _MESSAGE("%s (last %u frames) scale x%.2f %s, live %llu/%u frames, game rewrites %llu "
                 "(level counter not hooked)", kTag, kLogInterval,
                 g_tracker.live ? g_appliedScale : 1.0f, state, (unsigned long long)g_framesLive,
                 kLogInterval, (unsigned long long)g_rewrites);
    }
    g_framesLive = 0;
    g_rewrites = 0;
}

}  // namespace

void Install() {
    static bool s_done = false;
    if (s_done) return;
    s_done = true;
    if (!GameAddr::FeatureOk(GameAddr::Feature::MeshLod)) {
        _MESSAGE("%s off: %s (see [AddrCheck] MeshLod); MeshLodDistanceScale has no effect", kTag,
                 GameAddr::FeatureUnavailable(GameAddr::Feature::MeshLod)
                     ? "not available on this game version"
                     : "the address check failed");
        return;
    }
    g_table = reinterpret_cast<float*>(GameAddr::Addr(GameAddr::MeshLodFadeTable));
    g_state = State::Waiting;

    void* original = nullptr;
    if (HookChain::HookEntry(GameAddr::BSFadeNode_UpdateLodLevel,
                             reinterpret_cast<void*>(&UpdateLodLevelDetour), &original,
                             { "MeshLod", "BSFadeNode_UpdateLodLevel", "[MeshLod] level counter" })) {
        g_updateOriginal = reinterpret_cast<UpdateLodLevelFn>(original);
        g_counterHooked = true;
    } else {
        _MESSAGE("%s level counter not hooked (BSFadeNode_UpdateLodLevel, RVA 0x%08X); the scale "
                 "still works", kTag, GameAddr::Rva(GameAddr::BSFadeNode_UpdateLodLevel));
    }
    _MESSAGE("%s table at %p (RVA 0x%08X), MeshLodDistanceScale=%.2f (used x%.2f; applied only "
             "while the game's raster is suppressed), level counter %s",
             kTag, static_cast<void*>(g_table), GameAddr::Rva(GameAddr::MeshLodFadeTable),
             g_config.gsoMeshLodDistanceScale,
             MeshLodMath::EffectiveScale(g_config.gsoMeshLodDistanceScale),
             g_counterHooked ? "on" : "off");
}

void OnPresent() {
    if (g_state != State::Off) {
        float cur[MeshLodMath::kEntries];
        ReadTable(cur);
        if (g_state == State::Waiting) FindTable(cur);
        if (g_state == State::Ready) {
            const float scale = MeshLodMath::EffectiveScale(g_config.gsoMeshLodDistanceScale);
            const bool suppression = RasterSuppress::SceneSuppressionActive();
            g_offFrames = suppression ? 0 : g_offFrames + 1;
            if (scale > 1.0f && (suppression || (g_tracker.live && g_offFrames < kRestoreDelay))) {
                Apply(scale, cur);
                ++g_framesLive;
            } else if (g_tracker.live) {
                Restore();
            } else {
                g_tracker.Capture(cur);
            }
        }
    }
    if (++g_presents < kLogInterval) return;
    g_presents = 0;
    LogCounters();
}

}  // namespace MeshLodDistance
