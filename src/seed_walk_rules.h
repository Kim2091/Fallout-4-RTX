#pragma once

// Rules of the [Culling] SeedNearby scene walk that need no engine reads, so a
// unit test can check them (tests/seed_walk/seed_walk_test.cpp).
//
// The walk registers loaded objects the engine has not drawn yet. It must not
// register what the game hides on purpose (a disabled reference, an editor
// marker, the inactive child of a switch or LOD node), but it should register
// what the engine only culls for visibility: in an interior, the rooms of the
// portal graph (BSMultiBoundRoom) and the geometry shared between two rooms
// (BSPortalSharedNode). Those are hidden only because the player cannot see
// them from where they stand, and the ray tracer needs them for shadows,
// reflections and light leaks.

#include <cstdint>
#include <cstring>

namespace SeedWalk {

// Class names come from the object's RTTI (SemanticCapture::GetLeafClassName).

// The node classes the engine's portal culling hides (interiors only).
inline bool IsRoomClass(const char* cls) {
    return cls && std::strcmp(cls, "BSMultiBoundRoom") == 0;
}
inline bool IsPortalSharedClass(const char* cls) {
    return cls && std::strcmp(cls, "BSPortalSharedNode") == 0;
}
inline bool IsVisibilityContainerClass(const char* cls) {
    return IsRoomClass(cls) || IsPortalSharedClass(cls);
}

// What the walk does with a node: 0 skip, 1 walk its children, 2 a geometry
// leaf (seed candidate). A room has no "Node" in its class name but is an
// NiNode (BSMultiBoundRoom -> BSMultiBoundNode -> NiNode); before 2026-12-19
// the walk read it as "skip" and never looked inside a room.
enum : uint8_t { kKindSkip = 0, kKindNode = 1, kKindLeaf = 2, kKindLightingProp = 3 };
inline uint8_t NodeKindOfClass(const char* cls) {
    if (!cls || !cls[0]) return kKindSkip;
    if (std::strcmp(cls, "BSLightingShaderProperty") == 0) return kKindLightingProp;
    if (std::strstr(cls, "TriShape")) return kKindLeaf;
    if (std::strstr(cls, "Node") || std::strstr(cls, "Tree")) return kKindNode;
    if (IsRoomClass(cls)) return kKindNode;
    return kKindSkip;
}

// An app-culled node met by the walk, and why it was walked or skipped.
enum class Culled : uint8_t {
    WalkRoom,        // interior room / portal-shared node: visibility culling, walked
    SkipDisabled,    // its reference is disabled or deleted
    SkipSwitch,      // child of a node that shows only some children (switch, LOD, damage stages)
    SkipMarker,      // editor marker ("...Marker..." in its name)
    SkipRoomOff,     // room / portal-shared node, but the room walk is off or not in an interior
    SkipOther,       // any other app-culled node (hidden by a script, the engine, previs, ...)
    Count
};

struct CulledFacts {
    const char* cls             = nullptr;  // RTTI class of the culled node
    const char* name            = nullptr;  // node name (may be empty)
    bool        ownerDisabled   = false;    // top fade node whose reference is disabled/deleted
    bool        parentShowsSome = false;    // parent shows only some of its children
    bool        unskipRooms     = false;    // interior and [Culling] SeedInteriorRooms on
};

inline Culled ClassifyCulled(const CulledFacts& f) {
    // Hidden on purpose first: these win even for a room class.
    if (f.ownerDisabled) return Culled::SkipDisabled;
    if (f.parentShowsSome) return Culled::SkipSwitch;
    // A room or portal-shared node may carry its marker reference's name
    // ("RoomMarker..."), so the class decides before the name.
    if (IsVisibilityContainerClass(f.cls)) {
        return f.unskipRooms ? Culled::WalkRoom : Culled::SkipRoomOff;
    }
    if (f.name && std::strstr(f.name, "Marker")) return Culled::SkipMarker;
    return Culled::SkipOther;
}

inline const char* CulledName(Culled c) {
    switch (c) {
        case Culled::WalkRoom:     return "walkedRooms";
        case Culled::SkipDisabled: return "disabled";
        case Culled::SkipSwitch:   return "switchChild";
        case Culled::SkipMarker:   return "marker";
        case Culled::SkipRoomOff:  return "roomOff";
        case Culled::SkipOther:    return "other";
        default:                   return "?";
    }
}

// Counts per reason, plus the classes of the "other" skips (the log names the
// most common few, so a tester log shows what else the engine hides).
struct CulledStats {
    uint32_t by[static_cast<int>(Culled::Count)] = {};
    static constexpr int kClasses = 8;
    char     otherCls[kClasses][40] = {};
    uint32_t otherN[kClasses] = {};
    uint32_t otherUnlisted = 0;

    void Add(Culled c, const char* cls) {
        ++by[static_cast<int>(c)];
        if (c == Culled::SkipOther) AddOtherClass(cls, 1);
    }
    void AddOtherClass(const char* cls, uint32_t n) {
        if (!cls || !cls[0]) cls = "?";
        for (int i = 0; i < kClasses; ++i) {
            if (otherN[i] && std::strncmp(otherCls[i], cls, sizeof(otherCls[i]) - 1) == 0) {
                otherN[i] += n;
                return;
            }
        }
        for (int i = 0; i < kClasses; ++i) {
            if (!otherN[i]) {
                size_t k = 0;
                for (; k + 1 < sizeof(otherCls[i]) && cls[k]; ++k) otherCls[i][k] = cls[k];
                otherCls[i][k] = '\0';
                otherN[i] = n;
                return;
            }
        }
        otherUnlisted += n;
    }
    uint32_t Skipped() const {
        uint32_t n = 0;
        for (int i = 0; i < static_cast<int>(Culled::Count); ++i) {
            if (static_cast<Culled>(i) != Culled::WalkRoom) n += by[i];
        }
        return n;
    }
    uint32_t Of(Culled c) const { return by[static_cast<int>(c)]; }
    void Merge(const CulledStats& o) {
        for (int i = 0; i < static_cast<int>(Culled::Count); ++i) by[i] += o.by[i];
        for (int i = 0; i < kClasses; ++i) {
            if (o.otherN[i]) AddOtherClass(o.otherCls[i], o.otherN[i]);
        }
        otherUnlisted += o.otherUnlisted;
    }
};

// The interior room pass walks the rooms of the portal graph a slice at a time
// so a big interior costs no frame more than a few ms. One pass covers every
// room; then it waits kRepeatFrames before the next (new 3D in a room).
struct RoomPass {
    static constexpr uint64_t kRepeatFrames = 600;

    uintptr_t graph      = 0;  // portal graph the cursor belongs to
    uint32_t  cursor     = 0;  // next room to walk
    uint32_t  passes     = 0;  // finished passes over this graph
    uint64_t  doneFrame  = 0;  // frame the last pass finished

    // A new graph (new interior, or the cell reloaded) starts over.
    void Reset(uintptr_t g) { graph = g; cursor = 0; passes = 0; doneFrame = 0; }

    bool Due(uintptr_t g, uint64_t frame) const {
        if (!g) return false;
        if (g != graph) return true;
        if (cursor > 0) return true;          // a pass is under way
        if (passes == 0) return true;         // never walked
        return frame >= doneFrame + kRepeatFrames;
    }

    // After walking rooms [cursor, cursor + walked): advance, and close the
    // pass at the end of the list. roomCount can change between calls (rooms
    // are added while the cell loads): the cursor is clamped to it.
    void Advance(uint32_t walked, uint32_t roomCount, uint64_t frame) {
        cursor += walked;
        if (cursor >= roomCount) {
            cursor = 0;
            ++passes;
            doneFrame = frame;
        }
    }
};

}  // namespace SeedWalk
