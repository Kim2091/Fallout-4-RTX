#pragma once

#include <cstdint>
#include <unordered_map>
#include <unordered_set>

class BSTriShape;

// ---------------------------------------------------------------------------
// Skinned-mesh bone tracking (2026-07-08). Game-thread module: the lighting
// resolver registers a skinned drawable's bone sources (per-bone world-
// transform POINTERS from BSSkin::Instance::worldTransforms at +0x28 --
// valid even for BSFlattenedBoneTree bones whose NiNode slot is null --
// plus copied inverse bind poses from BSSkin::BoneData), and UpdateAndQueue,
// called once per SemanticCapture::Tick, reads the live bone world
// transforms, composes bind->world matrices, and queues them to
// RemixRenderer for the per-instance remixapi_InstanceInfoBoneTransformsEXT
// chain. The runtime GPU-skins the mesh in object space and re-skins when
// the bone set changes (boneHash-keyed, rtx_scene_manager.cpp:351).
//
// Composition math (conventions proven by the camera/merge DXBC work):
// engine NiTransforms are ROW-VECTOR maps (v' = v*M + t). Skinning applies
// the inverse bind first, then the bone world transform:
//   v_world = (v_bind * IB + ib_t) * BW + bw_t
//           = v_bind * (IB*BW) + (ib_t*BW + bw_t)
// remixapi_Transform is COLUMN-VECTOR row-major 3x4, so the linear part is
// transposed on output. The retired pre-1B skinning module composed these
// as column-vector matrices and applied the X/Y coordinate swap on the
// wrong side -- both errors are invisible at bind pose (IB*BW == identity
// there under ANY composition order, which is why T-poses always looked
// right) and wrong the moment bones animate. Bone matrices stay in Beth
// space (det > 0); the Beth->Remix mirror P lives in the instance
// transform so the runtime's mirrored-facing flip fires (same mechanism as
// the BatchedMirrorBase fix, b112e08).
//
// The engine's own skinning constant buffers are camera-relative (posAdjust
// precision trick) -- irrelevant here because matrices are built from the
// scene graph, not captured from shader constants.
// ---------------------------------------------------------------------------
namespace SkinnedMeshes {
    // Register (or refresh) the bone sources for a skinned drawable. Reads
    // BSGeometry::skinInstance (+0x140); every pointer hop is SEH-guarded.
    // Returns false when the skin instance isn't ready or fails validation
    // -- the caller retries next tick like any not-yet-ready resource.
    // outBoneCount receives the bone count for blend-index validation
    // (always <= 256, the remixapi bones-per-instance cap).
    // outFailReason (optional) receives a static string naming the failed
    // step on a false return.
    bool Register(uint64_t drawableHash, BSTriShape* shape, uint32_t& outBoneCount,
                  const char** outFailReason = nullptr);

    // Drop a drawable's bone tracking (wired into ReleaseDrawable).
    void OnDrawableReleased(uint64_t drawableHash);

    // [ViewModel] diag probe: does a bone registry entry exist for this
    // drawable (i.e. is UpdateAndQueue feeding it live bones)?
    bool HasEntry(uint64_t drawableHash);

    // Live world position (Beth space) of the drawable's first bone, read
    // now (SEH-guarded). False when it has no registry entry or the read is
    // implausible. Used by the skinned stale filter's on-screen test.
    bool GetRootBonePos(uint64_t drawableHash, float outPos[3]);

    // Read live bone transforms for every registered drawable and queue the
    // composed matrix sets to RemixRenderer. Game thread, once per Tick.
    // skipHidden (optional): drawable hashes the renderer will skip anyway
    // (engine app-culled / stale) — their bone reads and matrix composes are
    // elided entirely; they keep their last queued pose and recompose the
    // Tick after the engine unhides them. In a loaded urban cell this is
    // typically the vast majority of registered actors (2026-07-20 perf).
    // Also per tick (2026-09-22): the skin instance pointer and the live
    // worldTransforms pointer array are re-read (a rebuilt instance is
    // re-registered in place); a skeleton that has not moved since its last
    // set is not re-sent (resent every 16 ticks regardless); and the
    // [Skinning] OffscreenUpdateInterval / FarUpdateDistance throttle skips
    // ticks for actors off-screen or far away.
    //
    // Per-actor decisions (2026-09-23 rigid sync follow-up). Parts that share
    // an owner (SetOwner) share one throttle phase and one throttle verdict
    // per tick, and the residency-held interval (heldParts / heldInterval)
    // is phased by owner too, so an actor's parts always update on the same
    // ticks. The first-person owner is never throttled: its bones live in
    // the engine's synthetic 1P space, so the camera-distance test is
    // meaningless for them (it read "far" and halved the arms' rate).
    // ownerStatus (optional) receives, per owner key, the OwnerFlag bits of
    // what happened to its drawn parts this tick; the rigid-attachment sync
    // holds an actor's attachments on ticks where its bones were not sent.
    void UpdateAndQueue(const std::unordered_set<uint64_t>* skipHidden = nullptr,
                        const std::unordered_set<uint64_t>* heldParts = nullptr,
                        uint32_t heldInterval = 1,
                        std::unordered_map<uintptr_t, uint8_t>* ownerStatus = nullptr);

    // Owner key grouping an actor's parts: the owning ACHR reference, the
    // kViewModelOwner sentinel for 1st-person parts, 0 = unknown (the part
    // is throttled on its own, as before).
    // [AnimSync] probe: re-read the root bone of one skinned part whose bones
    // UpdateAndQueue read this tick and report how far it moved since that
    // read (game units). Motion here means the engine is updating the scene
    // graph WHILE hkPresent runs (overlapped update): reads taken at
    // different moments of Present can come from different engine frames.
    // False when no part was read this tick.
    bool ProbeBoneDrift(float& outPosDelta);

    // [Skinning] BoneSource=1: called from the GetRenderPasses detour when the
    // engine builds a skinned shape's render passes (any thread). Snapshots
    // the shape's bone world transforms for `frame` (once per frame; later
    // passes of the same frame are ignored). UpdateAndQueue then composes
    // from this snapshot instead of reading at Present, when the engine's
    // update for the next frame is already rewriting the bones.
    void CaptureAtRender(uint64_t drawableHash, uint64_t frame);

    constexpr uintptr_t kViewModelOwner = 1;
    void SetOwner(uint64_t drawableHash, uintptr_t owner);

    enum OwnerFlag : uint8_t {
        kOwnerSent      = 1,   // a part's bone set was queued this tick
        kOwnerUnchanged = 2,   // a part's bones were read and had not moved
        kOwnerSkipped   = 4,   // a drawn part was throttled / held this tick
        kOwnerFailed    = 8,   // a part's bone read failed this tick
    };

    // Drop everything (save load teardown).
    void Reset();
}
