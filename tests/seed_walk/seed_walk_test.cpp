// Standalone test of src/seed_walk_rules.h ([Culling] SeedNearby / SeedInteriorRooms): which
// node classes the walk descends into, which app-culled nodes it walks or skips and why, the
// per-reason counters and the interior room pass cursor.
//
//   seed_walk_test
//
// Exit code 0 = all passed. Not part of the plugin.

#include "seed_walk_rules.h"

#include <cstdio>
#include <cstring>
#include <string>

using namespace SeedWalk;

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

void TestNodeKinds() {
    Check(NodeKindOfClass("BSMultiBoundRoom") == kKindNode, "a room is walked into (was skipped before)");
    Check(NodeKindOfClass("BSPortalSharedNode") == kKindNode, "portal-shared node is a node");
    Check(NodeKindOfClass("BSMultiBoundNode") == kKindNode, "multibound node is a node");
    Check(NodeKindOfClass("BSFadeNode") == kKindNode, "fade node");
    Check(NodeKindOfClass("NiNode") == kKindNode, "NiNode");
    Check(NodeKindOfClass("BSLeafAnimNode") == kKindNode, "leaf anim node");
    Check(NodeKindOfClass("BSTreeNode") == kKindNode, "tree node");
    Check(NodeKindOfClass("BSTriShape") == kKindLeaf, "tri shape");
    Check(NodeKindOfClass("BSSubIndexTriShape") == kKindLeaf, "sub-index tri shape");
    Check(NodeKindOfClass("BSLightingShaderProperty") == kKindLightingProp, "lighting property");
    Check(NodeKindOfClass("BSEffectShaderProperty") == kKindSkip, "effect property is not seeded");
    Check(NodeKindOfClass("BSMultiBound") == kKindSkip, "the bound object itself is not a node");
    Check(NodeKindOfClass("BSPortal") == kKindSkip, "a portal is not a node");
    Check(NodeKindOfClass("") == kKindSkip, "empty class");
    Check(NodeKindOfClass(nullptr) == kKindSkip, "null class");
}

CulledFacts Facts(const char* cls, const char* name, bool unskip) {
    CulledFacts f;
    f.cls = cls;
    f.name = name;
    f.unskipRooms = unskip;
    return f;
}

void TestClassify() {
    // Visibility culling in an interior: walked.
    Check(ClassifyCulled(Facts("BSMultiBoundRoom", "RoomMarker01", true)) == Culled::WalkRoom,
          "culled room in an interior is walked");
    Check(ClassifyCulled(Facts("BSPortalSharedNode", "Portal Shared Geometry", true)) == Culled::WalkRoom,
          "culled portal-shared node in an interior is walked");
    // Option off or exterior: counted separately.
    Check(ClassifyCulled(Facts("BSMultiBoundRoom", "", false)) == Culled::SkipRoomOff,
          "room with the room walk off is skipped as roomOff");
    // Hidden on purpose wins, even for a room class.
    CulledFacts f = Facts("BSFadeNode", "Chair01", true);
    f.ownerDisabled = true;
    Check(ClassifyCulled(f) == Culled::SkipDisabled, "disabled reference is skipped");
    f = Facts("BSMultiBoundRoom", "", true);
    f.ownerDisabled = true;
    Check(ClassifyCulled(f) == Culled::SkipDisabled, "disabled wins over room class");
    f = Facts("NiNode", "Damage02", true);
    f.parentShowsSome = true;
    Check(ClassifyCulled(f) == Culled::SkipSwitch, "inactive switch child is skipped");
    f = Facts("BSMultiBoundRoom", "", true);
    f.parentShowsSome = true;
    Check(ClassifyCulled(f) == Culled::SkipSwitch, "switch child wins over room class");
    Check(ClassifyCulled(Facts("BSFadeNode", "XMarkerHeading", true)) == Culled::SkipMarker,
          "editor marker is skipped");
    Check(ClassifyCulled(Facts("NiNode", "EditorMarker", true)) == Culled::SkipMarker, "EditorMarker");
    Check(ClassifyCulled(Facts("BSMultiBoundRoom", "RoomMarker", true)) == Culled::WalkRoom,
          "a room node named after its room marker is still a room");
    // Everything else hidden: skipped as other.
    Check(ClassifyCulled(Facts("BSFadeNode", "Desk01", true)) == Culled::SkipOther, "culled fade node is other");
    Check(ClassifyCulled(Facts("BSMultiBoundNode", "", true)) == Culled::SkipOther,
          "culled multibound node (previs / cell node) is other, not walked");
    Check(ClassifyCulled(Facts(nullptr, nullptr, true)) == Culled::SkipOther, "unknown class");
}

void TestStats() {
    CulledStats s;
    s.Add(Culled::WalkRoom, "BSMultiBoundRoom");
    s.Add(Culled::SkipDisabled, "BSFadeNode");
    s.Add(Culled::SkipOther, "BSFadeNode");
    s.Add(Culled::SkipOther, "BSFadeNode");
    s.Add(Culled::SkipOther, "NiNode");
    s.Add(Culled::SkipOther, nullptr);
    Check(s.Of(Culled::WalkRoom) == 1, "walked count");
    Check(s.Skipped() == 5, "skipped excludes walked rooms");
    Check(s.Of(Culled::SkipOther) == 4, "other count");
    int fade = -1, ni = -1, unk = -1;
    for (int i = 0; i < CulledStats::kClasses; ++i) {
        if (!s.otherN[i]) continue;
        if (std::strcmp(s.otherCls[i], "BSFadeNode") == 0) fade = i;
        if (std::strcmp(s.otherCls[i], "NiNode") == 0) ni = i;
        if (std::strcmp(s.otherCls[i], "?") == 0) unk = i;
    }
    Check(fade >= 0 && s.otherN[fade] == 2, "other classes tallied: BSFadeNode=2");
    Check(ni >= 0 && s.otherN[ni] == 1, "other classes tallied: NiNode=1");
    Check(unk >= 0 && s.otherN[unk] == 1, "missing class tallied as ?");
    // The table is bounded: extra classes go to the unlisted count.
    CulledStats t;
    char cls[16];
    for (int i = 0; i < CulledStats::kClasses + 3; ++i) {
        std::snprintf(cls, sizeof(cls), "C%d", i);
        t.Add(Culled::SkipOther, cls);
    }
    Check(t.otherUnlisted == 3, "classes past the table are counted as unlisted");
    // Merge keeps one row per class.
    CulledStats m;
    m.Add(Culled::SkipOther, "NiNode");
    m.Merge(s);
    int niM = -1;
    for (int i = 0; i < CulledStats::kClasses; ++i) {
        if (m.otherN[i] && std::strcmp(m.otherCls[i], "NiNode") == 0) niM = i;
    }
    Check(niM >= 0 && m.otherN[niM] == 2, "merge adds counts of the same class");
    Check(m.Of(Culled::SkipOther) == 5, "merge adds reason counts");
    // Long class names are cut, not overrun.
    CulledStats l;
    l.Add(Culled::SkipOther, "AVeryLongClassNameThatIsLongerThanTheFortyByteSlotInTheTable");
    Check(std::strlen(l.otherCls[0]) == sizeof(l.otherCls[0]) - 1, "long class name truncated");
}

void TestRoomPass() {
    RoomPass p;
    const uintptr_t g1 = 0x1000, g2 = 0x2000;
    Check(!p.Due(0, 10), "no graph: not due");
    Check(p.Due(g1, 10), "new graph: due");
    p.Reset(g1);
    Check(p.Due(g1, 10), "never walked: due");
    p.Advance(30, 100, 10);
    Check(p.cursor == 30 && p.passes == 0, "slice advances the cursor");
    Check(p.Due(g1, 11), "pass under way: due next call");
    p.Advance(70, 100, 25);
    Check(p.cursor == 0 && p.passes == 1 && p.doneFrame == 25, "end of list closes the pass");
    Check(!p.Due(g1, 26), "after a pass: waits");
    Check(!p.Due(g1, 25 + RoomPass::kRepeatFrames - 1), "waits the repeat period");
    Check(p.Due(g1, 25 + RoomPass::kRepeatFrames), "repeat period over: due");
    Check(p.Due(g2, 26), "another graph: due at once");
    // The room list shrinking mid-pass closes the pass instead of reading past it.
    p.Reset(g1);
    p.Advance(50, 100, 30);
    p.Advance(10, 40, 31);
    Check(p.cursor == 0 && p.passes == 1, "cursor past a shrunk list closes the pass");
    // Reset(0) (new cell) makes any graph due.
    p.Reset(0);
    Check(p.Due(g1, 32), "after a reset the same graph is walked again");
}

}  // namespace

int main() {
    TestNodeKinds();
    TestClassify();
    TestStats();
    TestRoomPass();
    std::printf("seed_walk_test: %d checks, %d failed\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
