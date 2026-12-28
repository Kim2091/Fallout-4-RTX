// Standalone test of src/mesh_lod_distance_math.h ([GameSideOverrides] MeshLodDistanceScale): the
// game's mesh-LOD distance table map, the shape check, the settings cross-check, and how the plugin
// keeps the game's values while it scales them.
//
//   mesh_lod_distance_test
//
// Exit code 0 = all passed. Not part of the plugin.

#include "mesh_lod_distance_math.h"

#include <cmath>
#include <cstdio>
#include <string>

using namespace MeshLodMath;

namespace {

int g_checks = 0;
int g_failures = 0;

void Check(bool ok, const std::string& what) {
    ++g_checks;
    if (!ok) {
        ++g_failures;
        std::printf("FAIL: %s\n", what.c_str());
    }
}

// The game's defaults (both supported builds), indexed by Source.
void Defaults(float* v) {
    for (int s = 0; s < kSourceCount; ++s) v[s] = 0.0f;
    v[kL1] = 3500.0f;
    v[kL2] = 2000.0f;
    v[kL1Tree] = 2844.0f;
    v[kL2Tree] = 2048.0f;
    v[kIntL1] = 2600.0f;
    v[kIntL2] = 1950.0f;
}

// What MeshLodFade_Update leaves in memory: the expected table, with the
// entries it never writes holding whatever was there (0 in a fresh .data).
void GameTable(float scalar, float* t) {
    float v[kSourceCount];
    Defaults(v);
    Expected(v, scalar, t);
}

void TestMap() {
    // The entries the game's code writes, as read from 1.11.240 0x14217E780 and 1.10.163
    // 0x1427D2240 (deploy/meshlod-20261219/re/lodmap.py).
    int scaled = 0;
    for (int i = 0; i < kEntries; ++i) scaled += Scaled(i) ? 1 : 0;
    Check(scaled == 44, "44 distances are scaled");
    Check(kSource[11] == kNever, "entry 11 is the -1 entry");
    Check(!Scaled(11) && !Scaled(23) && !Scaled(35) && !Scaled(47), "the never / unwritten entries stay");
    Check(kSource[4] == kL1Tree && kSource[16] == kL2Tree, "trees are entry 4 of the exterior rows");
    Check(kSource[44] == kL2, "interior level-2 row entry 8 takes the exterior level-2 value");
    Check(kSource[kExtFull] == kL2 && kSource[kExtMid] == kL1, "full-detail range is the level-2 distance");
    Check(kSource[kIntFull] == kIntL2 && kSource[kIntMid] == kIntL1, "interior ranges");
}

void TestShape() {
    float t[kEntries];
    GameTable(1.0f, t);
    Check(CheckShape(t) == Shape::Ok, "a game-filled table passes");
    GameTable(1.5f, t);
    Check(CheckShape(t) == Shape::Ok, "a table with fMeshLODFadeScalar 1.5 passes");

    float z[kEntries] = {};
    Check(CheckShape(z) == Shape::Empty, "an all-zero table is not filled yet");

    GameTable(1.0f, t);
    t[11] = 0.0f;
    Check(CheckShape(t) == Shape::BadNever, "entry 11 must be -1");

    GameTable(1.0f, t);
    t[30] = -5.0f;
    Check(CheckShape(t) == Shape::BadValue, "a negative distance fails");
    GameTable(1.0f, t);
    t[3] = NAN;
    Check(CheckShape(t) == Shape::BadValue, "NaN fails");
    GameTable(1.0f, t);
    t[3] = 5.0e6f;
    Check(CheckShape(t) == Shape::BadValue, "an absurd distance fails");

    GameTable(1.0f, t);
    t[7] = 3400.0f;
    Check(CheckShape(t) == Shape::Uneven, "entries from one setting must agree");

    // A table that is something else entirely: increasing floats.
    for (int i = 0; i < kEntries; ++i) t[i] = (float)(i + 1);
    Check(CheckShape(t) != Shape::Ok, "an unrelated block of floats fails");
}

void TestCrossCheck() {
    float v[kSourceCount], t[kEntries], e[kEntries];
    Defaults(v);
    GameTable(1.0f, t);
    Expected(v, 1.0f, e);
    Check(FirstMismatch(t, e) == -1, "the game table matches its settings");
    Check(e[kExtFull] == 2000.0f && e[kExtMid] == 3500.0f, "exterior defaults");
    Check(e[kTreeFull] == 2048.0f && e[kTreeMid] == 2844.0f, "tree defaults");
    Check(e[kIntFull] == 1950.0f && e[kIntMid] == 2600.0f, "interior defaults");
    v[kIntL1] = 3000.0f;
    Expected(v, 1.0f, e);
    Check(FirstMismatch(t, e) == 2 * kRow, "a changed interior setting is found");
    Defaults(v);
    Expected(v, 2.0f, e);
    Check(FirstMismatch(t, e) == 0, "a different scalar is found");
}

void TestScale() {
    Check(EffectiveScale(1.0f) == 1.0f, "1 = vanilla");
    Check(EffectiveScale(0.5f) == 1.0f, "below 1 = vanilla");
    Check(EffectiveScale(0.0f) == 1.0f, "0 = vanilla, never distance 0 (coarsest LOD)");
    Check(EffectiveScale(NAN) == 1.0f, "NaN = vanilla");
    Check(EffectiveScale(4.0f) == 4.0f, "4 stays");
    Check(EffectiveScale(100.0f) == kScaleMax, "capped");
}

void TestTracker() {
    float t[kEntries], target[kEntries];
    GameTable(1.0f, t);
    Tracker tr;
    tr.Capture(t);
    tr.Targets(4.0f, target);
    Check(target[kExtFull] == 8000.0f && target[kExtMid] == 14000.0f, "x4 exterior");
    Check(target[kTreeFull] == 8192.0f, "x4 trees");
    Check(target[kIntFull] == 7800.0f, "x4 interior");

    // Apply: the plugin writes the targets.
    for (int i = 0; i < kEntries; ++i)
        if (Scaled(i)) t[i] = tr.written[i] = target[i];
    tr.live = true;
    Check(tr.Refresh(t) == 0, "its own values are not taken as game writes");
    Check(t[11] == -1.0f, "entry 11 untouched");

    // The game applies display settings: it writes every entry again from the settings.
    float fresh[kEntries];
    GameTable(1.0f, fresh);
    for (int i = 0; i < kEntries; ++i)
        if (Scaled(i)) t[i] = fresh[i];
    Check(tr.Refresh(t) == 44, "a full refill is seen");
    tr.Targets(4.0f, target);
    Check(target[kExtFull] == 8000.0f, "scaled from the game value, not compounded");

    // The game's refill with a new setting (player changed fMeshLODFadeScalar to 1.5).
    for (int i = 0; i < kEntries; ++i)
        if (Scaled(i)) tr.written[i] = target[i];
    GameTable(1.5f, fresh);
    for (int i = 0; i < kEntries; ++i)
        if (Scaled(i)) t[i] = fresh[i];
    tr.Refresh(t);
    tr.Targets(4.0f, target);
    Check(std::fabs(target[kExtFull] - 12000.0f) < 0.01f, "a new game value is the new base");

    // A per-entry setter wrote one entry only.
    for (int i = 0; i < kEntries; ++i)
        if (Scaled(i)) t[i] = tr.written[i] = target[i];
    t[5] = 1000.0f;
    Check(tr.Refresh(t) == 1, "a single game write is seen");
    tr.Targets(2.0f, target);
    Check(target[5] == 2000.0f && std::fabs(target[6] - 2.0f * 3500.0f * 1.5f) < 0.01f,
          "only that entry's base changes");

    // Restore writes the game's values back.
    Check(tr.base[kExtFull] == 3000.0f && tr.base[5] == 1000.0f, "base holds the game's values");

    // A non-distance game value is never scaled.
    Tracker odd;
    float o[kEntries];
    GameTable(1.0f, o);
    o[2] = -1.0f;
    odd.Capture(o);
    odd.Targets(4.0f, target);
    Check(target[2] == -1.0f, "a -1 the game put in a distance entry stays -1");
}

}  // namespace

int main() {
    TestMap();
    TestShape();
    TestCrossCheck();
    TestScale();
    TestTracker();
    std::printf("mesh_lod_distance: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
