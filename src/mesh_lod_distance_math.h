#pragma once

// ---------------------------------------------------------------------------
// The game's mesh-LOD fade distance table and what [GameSideOverrides]
// MeshLodDistanceScale does to it (mesh_lod_distance.cpp). Pure logic, no
// game access, so tests/mesh_lod_distance can check it.
//
// The table (GameAddr::MeshLodFadeTable, 48 floats) is filled by the game's
// MeshLodFade_Update at renderer setup and each time display settings are
// applied: each entry = fMeshLODFadeScalar x one fMeshLOD* setting. Four rows
// of 12 entries, one entry per fade-node kind (entry 4 = trees):
//   row 0  exterior, level-1 distance  fMeshLODLevel1FadeDist       (3500)
//   row 1  exterior, level-2 distance  fMeshLODLevel2FadeDist       (2000)
//   row 2  interior, level-1 distance  fInteriorMeshLODLevel1FadeDist (2600)
//   row 3  interior, level-2 distance  fInteriorMeshLODLevel2FadeDist (1950)
// Exterior trees use fMeshLODLevel1/2FadeTreeDistance (2844 / 2048). Entry 11
// of row 0 is -1 (never), and entries 11 of rows 1-3 are not written by the
// game at all. Interior row 3 entry 8 takes the exterior level-2 value. Read
// from the code of both supported builds (1.11.240 0x14217E780, 1.10.163
// 0x1427D2240; deploy/meshlod-20261219/re/lodmap.py prints the map).
//
// A fade node's LOD level (BSFadeNode_UpdateLodLevel): beyond the level-1
// distance it shows level 1 (the coarsest part of a BSMeshLODTriShape's
// index buffer), between the two distances level 2, within the level-2
// distance level 3 (all of it, full detail). So the level-2 distance is the
// full-detail range and the level-1 distance the reduced-detail range.
// Scaling every entry by s is what fMeshLODFadeScalar = s would do.
// ---------------------------------------------------------------------------

#include <cmath>
#include <cstdint>
#include <cstring>

namespace MeshLodMath {

constexpr int kEntries   = 48;
constexpr int kRow       = 12;
constexpr int kTreeEntry = 4;

// Where each entry's game value comes from.
enum Source : uint8_t {
    kNone,      // not written by the game
    kNever,     // -1
    kL1,        // fMeshLODLevel1FadeDist
    kL2,        // fMeshLODLevel2FadeDist
    kL1Tree,    // fMeshLODLevel1FadeTreeDistance
    kL2Tree,    // fMeshLODLevel2FadeTreeDistance
    kIntL1,     // fInteriorMeshLODLevel1FadeDist
    kIntL2,     // fInteriorMeshLODLevel2FadeDist
    kSourceCount
};

constexpr Source kSource[kEntries] = {
    // row 0: exterior level 1
    kL1, kL1, kL1, kL1, kL1Tree, kL1, kL1, kL1, kL1, kL1, kL1, kNever,
    // row 1: exterior level 2
    kL2, kL2, kL2, kL2, kL2Tree, kL2, kL2, kL2, kL2, kL2, kL2, kNone,
    // row 2: interior level 1
    kIntL1, kIntL1, kIntL1, kIntL1, kIntL1, kIntL1, kIntL1, kIntL1, kIntL1, kIntL1, kIntL1, kNone,
    // row 3: interior level 2 (entry 8 = the exterior level-2 value)
    kIntL2, kIntL2, kIntL2, kIntL2, kIntL2, kIntL2, kIntL2, kIntL2, kL2, kIntL2, kIntL2, kNone,
};

// The setting names, "name:Section" as the game's INI collection holds them.
constexpr const char* kSettingName[kSourceCount] = {
    nullptr,
    nullptr,
    "fMeshLODLevel1FadeDist:Display",
    "fMeshLODLevel2FadeDist:Display",
    "fMeshLODLevel1FadeTreeDistance:Display",
    "fMeshLODLevel2FadeTreeDistance:Display",
    "fInteriorMeshLODLevel1FadeDist:Display",
    "fInteriorMeshLODLevel2FadeDist:Display",
};
constexpr const char* kScalarName = "fMeshLODFadeScalar:Display";

// Entries the override scales: every distance the game writes.
inline bool Scaled(int i) { return kSource[i] >= kL1; }

// Entries the log quotes: one per distance kind.
constexpr int kExtFull   = 1 * kRow + 1;              // exterior full-detail range
constexpr int kExtMid    = 0 * kRow + 1;              // exterior reduced-detail range
constexpr int kTreeFull  = 1 * kRow + kTreeEntry;
constexpr int kTreeMid   = 0 * kRow + kTreeEntry;
constexpr int kIntFull   = 3 * kRow + 1;
constexpr int kIntMid    = 2 * kRow + 1;

// Largest distance a sane table holds (game units; a cell is 4096).
constexpr float kMaxSane = 1.0e6f;

// [GameSideOverrides] MeshLodDistanceScale as used: values at or below 1
// (and NaN) mean vanilla, the top is capped.
constexpr float kScaleMax = 20.0f;
inline float EffectiveScale(float s) {
    if (!(s > 1.0f)) return 1.0f;
    return s > kScaleMax ? kScaleMax : s;
}

inline bool SameBits(float a, float b) { return std::memcmp(&a, &b, sizeof(float)) == 0; }

inline bool NearlyEqual(float a, float b) {
    const float d = std::fabs(a - b);
    return d <= 0.5f || d <= std::fabs(b) * 1e-4f;
}

enum class Shape : uint8_t {
    Ok,
    Empty,       // all zero: the game has not filled it yet
    BadNever,    // entry 11 is not -1
    BadValue,    // a distance is not a positive finite number below kMaxSane
    Uneven,      // entries from the same setting differ
};

inline const char* ShapeText(Shape s) {
    switch (s) {
    case Shape::Ok:       return "ok";
    case Shape::Empty:    return "not filled yet";
    case Shape::BadNever: return "entry 11 is not -1";
    case Shape::BadValue: return "a distance is not a positive number";
    case Shape::Uneven:   return "entries from the same setting differ";
    }
    return "?";
}

// Does t look like the game's table, freshly filled by MeshLodFade_Update?
inline Shape CheckShape(const float* t) {
    bool allZero = true;
    for (int i = 0; i < kEntries; ++i) allZero &= t[i] == 0.0f;
    if (allZero) return Shape::Empty;
    if (t[11] != -1.0f) return Shape::BadNever;
    float first[kSourceCount];
    bool  seen[kSourceCount] = {};
    for (int i = 0; i < kEntries; ++i) {
        if (!Scaled(i)) continue;
        const float v = t[i];
        if (!(v > 0.0f) || !(v < kMaxSane)) return Shape::BadValue;
        const Source s = kSource[i];
        if (!seen[s]) {
            seen[s] = true;
            first[s] = v;
        } else if (!SameBits(first[s], v)) {
            return Shape::Uneven;
        }
    }
    return Shape::Ok;
}

// The table the game would write for these settings (`values` indexed by
// Source; kNone / kNever ignored). Entries the game does not write are 0.
inline void Expected(const float* values, float scalar, float* out) {
    for (int i = 0; i < kEntries; ++i) {
        const Source s = kSource[i];
        out[i] = s == kNever ? -1.0f : s == kNone ? 0.0f : values[s] * scalar;
    }
}

// First entry where t differs from the expected table (scaled entries
// only), or -1 when they agree.
inline int FirstMismatch(const float* t, const float* expected) {
    for (int i = 0; i < kEntries; ++i)
        if (Scaled(i) && !NearlyEqual(t[i], expected[i])) return i;
    return -1;
}

// The game's values and what the override last wrote, per entry.
struct Tracker {
    float base[kEntries]    = {};
    float written[kEntries] = {};
    bool  live = false;

    // Not live: the table is the game's.
    void Capture(const float* t) {
        for (int i = 0; i < kEntries; ++i)
            if (Scaled(i)) base[i] = t[i];
    }

    // Live: an entry that no longer holds what was written was written by
    // the game again (display settings applied, a per-entry setter); its
    // new value is the game's. Returns how many such entries.
    int Refresh(const float* t) {
        int n = 0;
        for (int i = 0; i < kEntries; ++i) {
            if (!Scaled(i) || SameBits(t[i], written[i])) continue;
            base[i] = t[i];
            ++n;
        }
        return n;
    }

    // What the table should hold at this scale. A game value that is not a
    // positive distance is left as it is.
    void Targets(float scale, float* out) const {
        for (int i = 0; i < kEntries; ++i) {
            if (!Scaled(i)) continue;
            const float b = base[i];
            out[i] = (b > 0.0f && b < kMaxSane) ? b * scale : b;
        }
    }
};

}  // namespace MeshLodMath
