#pragma once

// Immutable per-frame draw description (2026-09-22 re-architecture).
//
// The draw loop used to run with g_renderStateMutex held, dereferencing
// DrawableInstance* straight out of g_drawables while issuing DrawInstance.
// That made the lock hold cover the entire submission -- every game-thread
// SubmitDrawable blocked behind the full bucket build + cull + draw of the
// frame in flight.
//
// A snapshot decouples the two: the bucket build copies everything
// DrawInstance needs BY VALUE into DrawRecords under the lock, the lock is
// released, and the draw loop walks the snapshot touching no shared state.
// Pointers into g_drawables never outlive the lock, so a concurrent
// insert/erase/rehash on the game thread cannot invalidate anything the draw
// loop reads. See the research notes.
//
// Handle lifetime is what makes this safe without refcounting the snapshot:
// handles are destroyed only on the Remix thread at the top-of-frame safe
// point, which is strictly before the snapshot is built and strictly after
// the previous frame's Present returned. A handle named by a live snapshot
// therefore cannot be destroyed while that snapshot is in flight.

#include "remix/remix_c.h"
#include "foliage_wind_math.h"  // remixapi_InstanceInfoWindEXT

#include <cstdint>
#include <vector>

// Result of submitting one record, written by the unlocked draw loop and
// consumed by the post-present write-back once the lock is retaken.
enum class DrawOutcome : uint8_t {
    NotSubmitted,  // record built but DrawInstance reported failure
    Succeeded,
    Faulted,       // SEH or C++ exception caught inside DrawInstance
};

// One bucket, resolved. Mirrors the remixapi_InstanceInfo the draw loop
// builds: the pNext chain is reassembled at draw time from hasBlend /
// instanceTransforms / boneTransforms (the structs themselves can't carry
// pNext across the copy -- the pointers would be stale).
struct DrawRecord {
    remixapi_MeshHandle mesh          = nullptr;
    uint32_t            categoryFlags = 0;
    uint32_t            doubleSided   = 0;
    // [Materials] PerInstanceMaterial: chained as
    // remixapi_InstanceInfoMaterialOverrideEXT (null = the mesh's own).
    remixapi_MaterialHandle materialOverride = nullptr;

    // Single-member path: the composed world placement.
    // Batched path: the base (identity, or the hoisted mirror P) with the
    // per-instance placements in instanceTransforms.
    remixapi_Transform  baseTransform = {};

    // Non-empty => batched draw (GpuInstancingEXT). View-model composition
    // and the BatchedMirrorBase row swap are already applied.
    std::vector<remixapi_Transform> instanceTransforms;

    // Non-empty => skinned draw (BoneTransformsEXT). View-model bone
    // composition is already applied, so no draw-time scratch buffer.
    std::vector<remixapi_Transform> boneTransforms;
    // [Performance] RetainSkinned: the bone set's number; 0 = the draw is not
    // skinned or goes out every frame. poseKept: the runtime has this very
    // set, so boneTransforms is left empty.
    uint64_t poseRevision = 0;
    bool     poseKept     = false;

    bool                          hasBlend = false;
    remixapi_InstanceInfoBlendEXT blend    = {};

    // Drawable hashes behind this record, for the post-present write-back:
    // lastDrawnFrame stamps on success, meshHandle teardown on a caught
    // fault. Hashes rather than pointers -- by write-back time the lock has
    // been dropped and retaken, and an entry may legitimately be gone.
    std::vector<uint64_t> memberHashes;

    // Dirty-driven scene: the persistent static bucket this record was
    // re-emitted for, so the write-back can settle its dirty state and
    // retained ownership. Null for per-frame records. Opaque here.
    void* sceneOwner = nullptr;

    // Visual effect ([Effects]): drawn with DrawInstance every frame it is
    // shown, never registered as a retained instance.
    bool perFrame = false;

    // [Foliage] WindAnimation / WindGrass: chained on the DrawInstance when
    // hasWind (bodySize says which revision; pNext is rebuilt at submit).
    bool hasWind = false;
    remixapi_InstanceInfoWindEXT wind = {};

    // [Effects] SmokeInReflections: chained as
    // remixapi_InstanceInfoRayVisibilityEXT (SECONDARY_ONLY): camera rays
    // skip this traced copy of a raster smoke system.
    bool secondaryRaysOnly = false;

    // [Effects] SoftDepth: chained as remixapi_InstanceInfoSoftEdgeEXT, in output units. 0 = the runtime's own fade.
    float softEdge = 0.0f;

    // [Output] skinned view model: the instance translation to send, in
    // output units, replacing the transformed baseTransform translation.
    // It is the camera position exactly as sent to SetupCamera, so the arms
    // and the camera round identically (see the record build).
    bool  outTranslationValid = false;
    float outTranslation[3] = { 0.0f, 0.0f, 0.0f };

    DrawOutcome outcome = DrawOutcome::NotSubmitted;

    void clear() {
        mesh          = nullptr;
        categoryFlags = 0;
        doubleSided   = 0;
        materialOverride = nullptr;
        baseTransform = {};
        instanceTransforms.clear();
        boneTransforms.clear();
        poseRevision = 0;
        poseKept = false;
        hasBlend = false;
        blend    = {};
        memberHashes.clear();
        sceneOwner = nullptr;
        perFrame = false;
        hasWind = false;
        wind = {};
        secondaryRaysOnly = false;
        softEdge = 0.0f;
        outTranslationValid = false;
        outcome = DrawOutcome::NotSubmitted;
    }
};

// Pooled across frames: reset() rewinds `used` without freeing, so the
// per-record vectors keep their capacity and a steady-state frame does no
// allocation. Remix thread only.
struct FrameSnapshot {
    std::vector<DrawRecord> records;
    size_t                  used = 0;

    DrawRecord& next() {
        if (used == records.size()) {
            records.emplace_back();
        }
        DrawRecord& r = records[used++];
        r.clear();
        return r;
    }

    void reset() { used = 0; }

    size_t size() const { return used; }

    DrawRecord*       begin()       { return records.data(); }
    DrawRecord*       end()         { return records.data() + used; }
    const DrawRecord* begin() const { return records.data(); }
    const DrawRecord* end()   const { return records.data() + used; }
};
