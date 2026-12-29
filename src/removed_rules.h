#pragma once

// Decision rule of the "Removed objects" check ([SemanticCapture]
// EngineLifetime; RefreshSceneAttachLocked in semantic_capture.cpp). Pure: the
// caller does the guarded engine reads and passes the facts in, so a unit test
// can check every case (tests/removed_rules/removed_rules_test.cpp).
//
// The check looks at a submitted static the engine has stopped drawing and
// decides: hide it (its reference was removed while the geometry lives on, for
// example a workshop scrap or a script's Disable()), keep it (the engine only
// culled it: frustum, rooms/portals, previs), or hold its current state.
//
// Since 2026-12-20 only positive removal signals hide, all read from the
// reference that owned the object's model while the engine drew it:
//   - the reference's disabled (0x800) or deleted (0x20) form flag,
//   - the model root no longer names that reference as its owner
//     (TESObjectREFR::Set3D clears BSFadeNode+0x110 when the 3D is unset),
//   - the reference's loaded data or loaded 3D root is gone.
// The shape of the parent chain is no longer a removal signal. Before, a chain
// whose topmost node was a parentless top fade node counted as "removed", but
// the engine marks EVERY loaded model root as a top fade node (model prep,
// 1.11.240 0x217ED30 / 1.10.163 0x27D2840: sets NiAVObject flag bit 14 and
// clears it on nested fade nodes), not only reference 3D, and the engine's view
// culling does not change parent links, owners or form flags (BSCullingBatch
// 0x17DF010 / 0x17DF450 are bound tests, AddVisibleRoom 0x17D0420 only appends
// the room to the portal graph's visible list at +0x18). So an object that read
// as "removed" when culled read the same way while drawn: model roots drawn
// from engine lists without hanging in the scene graph (precombined meshes,
// interior rooms) were hidden every time the camera turned away and shown again
// when it turned back (tester log: removedShows 1,047 in 3 minutes).

#include <cstdint>

namespace RemovedRules {

constexpr uint32_t kFormDeleted  = 0x20;   // TESForm flag (F4SE kFlag_IsDeleted)
constexpr uint32_t kFormDisabled = 0x800;  // TESForm flag (F4SE kFlag_IsDisabled)

enum class Verdict : uint8_t { Keep, Removed, Hold };

enum class Reason : uint8_t {
    // Keep (shown)
    Drawn,          // the engine drew it within the last few frames
    InScene,        // its reference still owns the model, is enabled and loaded: only culled
    NoReference,    // no reference owned its model (precombined mesh, model with no reference):
                    // only the cell unload or the geometry's destructor removes it
    // Removed (hidden)
    RefDisabled,    // the reference is disabled (script Disable(), workshop scrap)
    RefDeleted,     // the reference is deleted
    Ref3DUnloaded,  // the reference's 3D was unset or its loaded data is gone
    OwnerChanged,   // the model root now belongs to another reference
    // Hold (state unchanged)
    CellAnchor,     // the chain ends at the object's cell root: the cell residency decides
    Unreadable,     // an engine read failed (object mid-teardown)
    ModelChanged,   // the geometry is no longer under the model root it was drawn under
    RootMismatch,   // the reference's loaded root is not this model root
    Count
};

inline Verdict VerdictOf(Reason r) {
    switch (r) {
        case Reason::Drawn:
        case Reason::InScene:
        case Reason::NoReference:   return Verdict::Keep;
        case Reason::RefDisabled:
        case Reason::RefDeleted:
        case Reason::Ref3DUnloaded:
        case Reason::OwnerChanged:  return Verdict::Removed;
        default:                    return Verdict::Hold;
    }
}

// Short names for the log ([Removed] lines and the [Lifetime] status line).
inline const char* ReasonName(Reason r) {
    switch (r) {
        case Reason::Drawn:         return "drawn";
        case Reason::InScene:       return "inScene";
        case Reason::NoReference:   return "noReference";
        case Reason::RefDisabled:   return "disabled";
        case Reason::RefDeleted:    return "deleted";
        case Reason::Ref3DUnloaded: return "unloaded3D";
        case Reason::OwnerChanged:  return "ownerChanged";
        case Reason::CellAnchor:    return "cellAnchor";
        case Reason::Unreadable:    return "unreadable";
        case Reason::ModelChanged:  return "modelChanged";
        case Reason::RootMismatch:  return "rootMismatch";
        default:                    return "?";
    }
}

// Plain-language text for each [Removed] line.
inline const char* ReasonText(Reason r) {
    switch (r) {
        case Reason::Drawn:         return "drawn by the game again";
        case Reason::InScene:       return "its reference is still loaded, only culled";
        case Reason::NoReference:   return "no reference owns it, only culled";
        case Reason::RefDisabled:   return "its reference was disabled";
        case Reason::RefDeleted:    return "its reference was deleted";
        case Reason::Ref3DUnloaded: return "its reference's 3D was unloaded";
        case Reason::OwnerChanged:  return "its model now belongs to another reference";
        case Reason::CellAnchor:    return "its cell is unloading";
        case Reason::Unreadable:    return "could not be read";
        case Reason::ModelChanged:  return "moved out of its model";
        case Reason::RootMismatch:  return "its reference has another 3D root";
        default:                    return "?";
    }
}

// What the caller read. Pointers are compared, never dereferenced here.
struct Facts {
    bool      drawnRecently     = false;  // engine draw within kResidencyDrawnAge frames
    bool      chainReadable     = true;   // every parent/flag peek of the walk succeeded
    bool      reachedCellAnchor = false;  // the topmost node is the object's cell anchor
    uintptr_t modelNow          = 0;      // nearest top fade node above the geometry now (0 none)
    uintptr_t ownerNow          = 0;      // that node's owner reference (BSFadeNode+0x110), 0 none
    uintptr_t modelDrawn        = 0;      // the same two, recorded while the engine drew it
    uintptr_t refDrawn          = 0;      //   (0/0 = never recorded)
    // Read from ownerNow only when ownerNow == refDrawn (the reference is alive:
    // it still owns the live model root).
    bool      refReadable       = true;
    uint32_t  formFlags         = 0;
    uintptr_t loadedData        = 0;      // TESObjectREFR+0xF0
    uintptr_t loadedRoot        = 0;      // LoadedData+0x08
};

inline Reason Decide(const Facts& f) {
    if (f.drawnRecently) return Reason::Drawn;
    if (!f.chainReadable) return Reason::Unreadable;
    if (f.reachedCellAnchor) return Reason::CellAnchor;
    // Never seen while drawn (the scan wheel had not come round): the model
    // and owner now are the baseline.
    const bool recorded = f.modelDrawn != 0;
    const uintptr_t model = recorded ? f.modelDrawn : f.modelNow;
    const uintptr_t ref   = recorded ? f.refDrawn : f.ownerNow;
    if (!ref) return Reason::NoReference;
    if (f.modelNow != model) return Reason::ModelChanged;
    if (!f.ownerNow) return Reason::Ref3DUnloaded;
    if (f.ownerNow != ref) return Reason::OwnerChanged;
    if (!f.refReadable) return Reason::Unreadable;
    if (f.formFlags & kFormDeleted) return Reason::RefDeleted;
    if (f.formFlags & kFormDisabled) return Reason::RefDisabled;
    if (!f.loadedData || !f.loadedRoot) return Reason::Ref3DUnloaded;
    if (f.loadedRoot != model) return Reason::RootMismatch;
    return Reason::InScene;
}

// The pre-2026-12-20 rule, kept only to count how often it would have hidden
// an object the new rule keeps (the [Lifetime] line's "oldRuleKept"): the
// topmost node of the chain is a top fade node with no parent, or the first
// top fade node's owner is disabled/deleted.
inline bool OldRuleWouldHide(bool topIsParentlessModelRoot, bool ownerFlagsKnown, uint32_t ownerFlags) {
    if (topIsParentlessModelRoot) return true;
    return ownerFlagsKnown && (ownerFlags & (kFormDeleted | kFormDisabled)) != 0;
}

// An object the engine has not drawn for a long time: does it stay? Not drawn also means behind a wall, in the next room or behind the player,
// and such objects still give light, shadow and reflections. The destructor hook releases what the engine destroys, so a loaded object
// stays however long it is out of sight. What moves, belongs to an effect or has left the scene may go after the time limit.
struct UnseenFacts {
    bool destructorHooked = false;  // the engine's destructor reports the end of this geometry
    bool hasGeometry      = false;
    bool pooledOrMoving   = false;  // actors, the player's hands, grass, particles, effects with fading pictures
    bool removed          = false;  // hidden as removed (Verdict::Removed)
    bool cellDetached     = false;
};

inline bool KeepsUnseen(const UnseenFacts& f) {
    return f.destructorHooked && f.hasGeometry && !f.pooledOrMoving && !f.removed && !f.cellDetached;
}

}  // namespace RemovedRules
