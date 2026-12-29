// Standalone test of src/removed_rules.h ([SemanticCapture] EngineLifetime, "Removed objects"):
// which culled objects stay and which removed references hide.
//
//   removed_rules_test
//
// Exit code 0 = all passed. Not part of the plugin.

#include "removed_rules.h"

#include <cstdio>
#include <string>

using namespace RemovedRules;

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

void Expect(const Facts& f, Reason want, const std::string& what) {
    const Reason got = Decide(f);
    Check(got == want, what + ": got " + ReasonName(got) + ", want " + ReasonName(want));
}

constexpr uintptr_t kModel = 0x1000;
constexpr uintptr_t kRef   = 0x2000;
constexpr uintptr_t kLoaded = 0x3000;

// A reference's static, drawn earlier, now not drawn, everything still in place.
Facts Culled() {
    Facts f;
    f.modelNow = kModel;
    f.ownerNow = kRef;
    f.modelDrawn = kModel;
    f.refDrawn = kRef;
    f.loadedData = kLoaded;
    f.loadedRoot = kModel;
    return f;
}

void TestCulledStays() {
    // The tester's case: culled by frustum, rooms or previs. Nothing about the
    // reference changed, whatever the parent chain looks like.
    Expect(Culled(), Reason::InScene, "culled reference static");
    Check(VerdictOf(Decide(Culled())) == Verdict::Keep, "culled = keep");

    // Precombined mesh / any model root with no owner reference: never hidden
    // by this check, also when its root has no parent (the old false hide).
    Facts pre;
    pre.modelNow = kModel;
    pre.modelDrawn = kModel;
    Expect(pre, Reason::NoReference, "precombined model root, no owner");
    Facts bare;  // no model root above the geometry at all
    Expect(bare, Reason::NoReference, "geometry with no model root");
    Check(OldRuleWouldHide(true, false, 0), "old rule hid a parentless model root");
}

void TestDrawnAlwaysStays() {
    Facts f = Culled();
    f.drawnRecently = true;
    f.formFlags = kFormDisabled;  // even a flag read means nothing while drawn
    f.ownerNow = 0;
    Expect(f, Reason::Drawn, "drawn wins");
}

void TestRealRemovals() {
    Facts dis = Culled();
    dis.formFlags = kFormDisabled;
    Expect(dis, Reason::RefDisabled, "script Disable()");
    Check(VerdictOf(Decide(dis)) == Verdict::Removed, "disabled = removed");

    Facts del = Culled();
    del.formFlags = kFormDeleted | kFormDisabled;
    Expect(del, Reason::RefDeleted, "workshop scrap (deleted + disabled)");

    // Set3D(nullptr): the model root no longer names its reference.
    Facts unset = Culled();
    unset.ownerNow = 0;
    Expect(unset, Reason::Ref3DUnloaded, "3D unset, owner cleared");

    Facts noLoaded = Culled();
    noLoaded.loadedData = 0;
    noLoaded.loadedRoot = 0;
    Expect(noLoaded, Reason::Ref3DUnloaded, "loaded data gone");

    Facts noRoot = Culled();
    noRoot.loadedRoot = 0;
    Expect(noRoot, Reason::Ref3DUnloaded, "loaded root gone");

    Facts other = Culled();
    other.ownerNow = 0x9000;
    Expect(other, Reason::OwnerChanged, "model root given to another reference");
}

void TestHolds() {
    Facts unread = Culled();
    unread.chainReadable = false;
    Expect(unread, Reason::Unreadable, "chain read failed");
    Check(VerdictOf(Reason::Unreadable) == Verdict::Hold, "unreadable = hold");

    Facts refUnread = Culled();
    refUnread.refReadable = false;
    Expect(refUnread, Reason::Unreadable, "reference read failed");

    Facts anchor = Culled();
    anchor.reachedCellAnchor = true;
    anchor.formFlags = kFormDisabled;
    Expect(anchor, Reason::CellAnchor, "cell detaching: cell residency decides");

    Facts moved = Culled();
    moved.modelNow = 0x5000;
    moved.ownerNow = kRef;
    Expect(moved, Reason::ModelChanged, "geometry under another model root");

    Facts gone = Culled();
    gone.modelNow = 0;
    gone.ownerNow = 0;
    Expect(gone, Reason::ModelChanged, "geometry no longer under any model root");

    Facts mismatch = Culled();
    mismatch.loadedRoot = 0x7000;
    Expect(mismatch, Reason::RootMismatch, "reference's 3D root is another node");
    Check(VerdictOf(Reason::RootMismatch) == Verdict::Hold, "root mismatch = hold");
}

void TestNeverRecorded() {
    // Not seen by the scan while drawn: the model and owner now are the baseline.
    Facts f = Culled();
    f.modelDrawn = 0;
    f.refDrawn = 0;
    Expect(f, Reason::InScene, "unrecorded, still loaded");
    f.formFlags = kFormDisabled;
    Expect(f, Reason::RefDisabled, "unrecorded, disabled");
    Facts g;
    g.modelNow = kModel;  // owner already cleared, nothing recorded: cannot tell whose it was
    Expect(g, Reason::NoReference, "unrecorded, owner cleared");
}

void TestNames() {
    for (int i = 0; i < static_cast<int>(Reason::Count); ++i) {
        const Reason r = static_cast<Reason>(i);
        Check(std::string(ReasonName(r)) != "?", "reason name " + std::to_string(i));
        Check(std::string(ReasonText(r)) != "?", "reason text " + std::to_string(i));
    }
    Check(!OldRuleWouldHide(false, true, 0), "old rule: attached, enabled");
    Check(OldRuleWouldHide(false, true, kFormDisabled), "old rule: owner disabled");
}

void TestUnseen() {
    UnseenFacts f;
    f.destructorHooked = f.hasGeometry = true;
    Check(KeepsUnseen(f), "unseen: a loaded lamp behind the player stays");
    for (bool UnseenFacts::* gone : { &UnseenFacts::pooledOrMoving, &UnseenFacts::removed, &UnseenFacts::cellDetached }) {
        UnseenFacts g = f;
        g.*gone = true;
        Check(!KeepsUnseen(g), "unseen: may go after the time limit");
    }
    f.destructorHooked = false;
    Check(!KeepsUnseen(f), "unseen: without the destructor hook the time limit counts");
}

}  // namespace

int main() {
    TestUnseen();
    TestCulledStays();
    TestDrawnAlwaysStays();
    TestRealRemovals();
    TestHolds();
    TestNeverRecorded();
    TestNames();
    std::printf("removed_rules_test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
