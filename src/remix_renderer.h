#pragma once

#include "camera.h"
#include "bs_extraction.h"
#include <vector>
#include <cstdint>
#include <unordered_map>
#include <unordered_set>

struct OverlayData {
    std::vector<uint8_t> pixels;  // tightly packed RGBA/BGRA, 4 bpp
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t dxgiFormat = 0;      // DXGI_FORMAT of the captured backbuffer
    bool valid = false;
};

// Composed bone sets for one game tick, flattened: every set's matrices sit
// back to back in `mats`, and `items` says whose they are. The three
// buffers that carry these between the game thread and the Remix thread
// (producer build, queue, consumer drain) circulate by swap and keep their
// capacity, so a steady tick allocates nothing -- the per-actor map node
// plus vector the old map-of-vectors queue cost every tick is gone.
struct BoneSetBatch {
    struct Item {
        uint64_t hash;
        uint32_t offset;  // into mats
        uint32_t count;
        // The precision anchor: the set's matrices map bind space to
        // (bone space - anchor); the drawer adds the anchor back in the
        // instance transform. Same space as the bones (Beth world, or the
        // 1st-person synthetic space).
        float    anchor[3];
    };
    std::vector<Item>               items;
    std::vector<remixapi_Transform> mats;

    void clear() { items.clear(); mats.clear(); }
    bool empty() const { return items.empty(); }
};

namespace RemixRenderer {
    struct VramStats {
        uint64_t totalAllocatedBytes              = 0;
        uint64_t totalUsedBytes                   = 0;
        uint64_t poolRetainedBytes                = 0;
        uint64_t usedReplacementGeometryBytes     = 0;
        uint64_t usedBufferBytes                  = 0;
        uint64_t usedAccelerationStructureBytes   = 0;
        uint64_t usedOpacityMicromapBytes         = 0;
        uint64_t usedMaterialTextureBytes         = 0;  // <-- the field SweepStale* reads
        uint64_t usedRenderTargetBytes            = 0;
        uint64_t driverAllocatedBytes             = 0;
        uint64_t driverBudgetBytes                = 0;
        uint32_t forkTextureCacheCount            = 0;
    };
    bool GetVramStats(VramStats* out);

    struct StaleMaterialSweepResult {
        uint32_t materialCacheCount = 0;
        uint32_t staleMaterialCount = 0;
        uint32_t cellsEvicted       = 0;  // Always 0 post-Phase-1B (cells retired). Kept for ABI compat with the periodic stats logger.
    };
    StaleMaterialSweepResult SweepStaleMaterials(uint64_t currentFrameIndex,
                                                 uint64_t ttlFrames,
                                                 uint64_t budgetBytes,
                                                 uint64_t currentMaterialTexBytes);

    struct StaleTextureSweepResult {
        uint32_t textureHandleCount     = 0;
        uint32_t staleTextureCount      = 0;
        uint32_t cellsEvicted           = 0;  // Always 0 post-Phase-1B (cells retired). Kept for ABI compat with the periodic stats logger.
        uint32_t budgetEvictions        = 0;
        uint32_t orphanTexturesDestroyed = 0;
    };
    StaleTextureSweepResult SweepStaleTextures(uint64_t currentFrameIndex,
                                               uint64_t ttlFrames,
                                               uint64_t budgetBytes,
                                               uint64_t currentMaterialTexBytes);

    bool Init();
    void OnFrame(const CameraState& cam,
                 const OverlayData& overlay = {}, void* nativeTarget = nullptr);
    void Shutdown();

    enum class SubmitStatus {
        kQueued,   // accepted into the scene-op queue; handles created next frame
        kFailed    // rejected outright; caller may retry
    };

    // Game thread. Queue a drawable for handle creation on the Remix thread,
    // idempotent on `hash`. Takes ownership of both payloads.
    //
    // This used to be SubmitDrawable, which called api->CreateTexture /
    // CreateMaterial / CreateMeshBatched directly from the game thread while
    // the Remix thread ran its own frame -- nothing serialized the two
    // (g_remixApiMutex was held by OnFrame but never taken here), and the
    // CreateMeshBatched workaround exists only because the synchronous
    // CreateMesh raced the Remix thread's Present through the runtime's
    // s_mutex. Now the game thread only appends an op; the Remix thread
    // creates every handle at its top-of-frame safe point.
    //
    // kQueued means accepted, not created. A creation that later fails is
    // reported back through TakeFailedSubmits so the resolver can retry --
    // the retry the old synchronous kFailed return drove directly.
    // Payloads are taken BY VALUE so a caller that is done with them can
    // std::move them in (the plain static and water submits do: no copy of
    // vertices/indices/skin arrays). The merge loop reuses its mesh for the
    // next instance and passes an lvalue, which copies at the boundary.
    SubmitStatus QueueDrawable(uint64_t hash,
                               ExtractedMesh mesh,
                               TextureSupply newTextures);

    // Game thread. While one is alive, every QueueDrawable on this thread
    // marks its submit ExtractedMesh::forceReplace: the Remix thread then
    // swaps the live drawable of that hash for the new one even when the
    // textures are the same (new handles are made first, the old ones
    // released after). SemanticCapture::Tick holds one around the resolver
    // call of a material re-resolve, so a rebuild with new material
    // settings is never taken for an identical re-submit and dropped.
    class ForceReplaceScope {
    public:
        ForceReplaceScope();
        ~ForceReplaceScope();
        ForceReplaceScope(const ForceReplaceScope&) = delete;
        ForceReplaceScope& operator=(const ForceReplaceScope&) = delete;
    private:
        bool m_prev;
    };

    // The vertex part of the mesh content hash (ContentHashOf hashes the
    // indices on top of it). Producers of ExtractedMesh::engineSource store it
    // as engineVertexHash; the submit compares. Any thread.
    uint64_t VertexContentHash(const std::vector<remixapi_HardcodedVertex>& vertices);

    // Game thread. Drain the hashes whose Remix-thread creation failed since
    // the last call. SemanticCapture::Tick clears the owning DrawableState's
    // submittedToRemix for each so the resolver re-drives it.
    void TakeFailedSubmits(std::vector<uint64_t>& out);

    // Game thread. Drain the hashes whose forced replacement (a submit
    // queued under ForceReplaceScope) failed on the Remix thread while the
    // live drawable under that hash was kept, still drawn with its old
    // material. Not in TakeFailedSubmits: the owner stays submitted and
    // SemanticCapture::Tick re-arms its material re-resolve instead.
    void TakeFailedReplaces(std::vector<uint64_t>& out);

    // Release the drawable identified by hash: drop its mesh-cache refcount,
    // decrement material refcount (cascading texture refcount decrements).
    // Handles whose refcount reaches zero are erased from the caches and
    // parked for deferred destruction at the top of the next OnFrame.
    //
    // Callable from the game thread (Tick TTL eviction, reload waves, merge
    // upgrades). The refcount drop itself is queued onto the SAME op queue as
    // QueueDrawable, not applied inline: a release issued after a submit for
    // the same hash has to land after it, and only one ordered queue
    // guarantees that. Idempotent on missing hash.
    void ReleaseDrawable(uint64_t hash);

    // Game thread. Replace the placements of a submitted GPU-instanced
    // drawable (ExtractedMesh::extraInstances): `first` becomes its own
    // transform and `extras` the rest. Mesh, material and retained
    // registration stay, so the runtime keeps the instance and its BLAS.
    // Queued on the scene-op queue behind any earlier submit or release of
    // the same hash; does nothing when the hash is not drawn by then.
    void QueueDrawablePlacements(uint64_t hash, const float first[3][4],
                                 std::shared_ptr<const std::vector<std::array<float, 12>>> extras);

    // Current parked-destroy handle count (atomic mirror; approximate).
    // Reported on the [VRAM] line.
    size_t PendingDestroyCount();

    // Bytes queued for the runtime by QueueDrawable since the last reset:
    // CreateTexture pixel chains + CreateMesh vertex/index data. Every one
    // of those bytes becomes CS-chunk payload the runtime's CS thread has
    // to drain; the 2026-07-17 hang dump proved what happens when the game
    // thread outruns that drain during a burst (CS queue backpressure ->
    // present thread blocks in FlushCsChunk HOLDING the device spinlock ->
    // game thread spins forever entering its next CreateTexture). The
    // resolve loop resets this each tick and stops resolving once the
    // [Performance] MaxUploadMiBPerTick cap is reached.
    void   ResetUploadBytesTick();
    size_t UploadBytesTick();

    // Non-blocking config write for game-thread callers: stores the pair in a
    // small pending map (last write per key wins) under a dedicated lightweight
    // mutex; OnFrame drains the map on the Remix thread while it already holds
    // the Remix-API mutex. Failures (key not registered in the fork) are
    // logged once per key at the drain site, then silenced.
    void QueueConfigVariable(const char* key, const char* value);
    // [Water] The water surface height under the camera, FO4 units (world Z).
    // Any thread. OnFrame pushes it as rtx.underwater.surfaceHeight in render
    // space, again whenever the render origin moves.
    void SetWaterSurfaceHeight(float height);
    // Remix thread: the last height set, false before the first one.
    bool TakeWaterSurfaceHeight(float& height);

    // Any thread: a lightning strike the game flashed, at this Remix-space
    // point (FO4 units, Remix axes) or, with pos null, wherever the runtime's
    // sky places one. OnFrame hands it to the runtime's sky
    // (__sky.lightningStrike, render space), so its flash comes with the
    // game's. With [Weather] on, the runtime's own random strikes are off for
    // the whole session (__sky.lightningFromGame).
    void ReportLightningStrike(const float pos[3]);
    // Remix thread: the strike reported since the last call, if any; hasPos
    // false for a strike without a position.
    bool TakeLightningStrike(float pos[3], bool* hasPos);

    // Same contract for remixapi_SetGameValue (the runtime's game-state store,
    // which is never saved to user.conf). Last write per key wins.
    void QueueGameValue(const char* key, const char* value);

    // [Water] UnderwaterMedium: queue the camera medium (same contract as
    // QueueConfigVariable; the last request wins). on = true sets a
    // texture-less translucent medium material (IOR 1.333, the given
    // transmittance colour and measurement distance in game units) with
    // remixapi_SetCameraMediumMaterial; on = false clears it (null handle).
    // Callers queue only on a change.
    void QueueCameraMedium(bool on, const float color[3], float distance);

    // Queue a full snapshot of the loaded cells' placed lights from the game
    // thread (same never-block-on-the-API-mutex contract as
    // QueueConfigVariable). OnFrame drains it on the Remix thread, diffs by
    // hash against the live light handles, and draws every light each frame.
    void QueueLights(std::vector<ExtractedLight>&& lights);
    // Lights of the last snapshot that changed (a flicker, a move). The rest of
    // the snapshot stays as it is.
    void QueueLightChanges(std::vector<ExtractedLight>&& lights);

    // Queue composed bind->world bone matrix sets for skinned drawables from
    // the game thread (SkinnedMeshes::UpdateAndQueue, once per Tick; same
    // never-block-on-the-API-mutex contract as QueueLights). OnFrame drains
    // into the matching DrawableInstances and chains
    // remixapi_InstanceInfoBoneTransformsEXT on their draws.
    // Takes the batch's contents: on return `bones` is empty, holding
    // recycled buffers when the queue could swap. Sets the Remix thread has
    // not drained yet are kept; later sets for the same drawable win.
    void QueueBoneTransforms(BoneSetBatch& bones);

    // Write a diagnostic minidump (all current thread stacks) to
    // %LOCALAPPDATA%\CrashDumps\FO4Remix_<tag>_<pid>.dmp. Used by the
    // std::terminate handler installed at plugin load; safe to call from
    // any thread.
    void WriteDiagDump(const char* tag);

    // New positions of a face (x, y, z per vertex, in the game's axes) for the next frame; the
    // newest of a drawable counts. Never waits for a frame: callers may hold g_drawableMutex.
    void QueueShapePositions(uint64_t hash, std::vector<float>&& xyz);

    // True if a Remix-side texture handle currently exists for `hash`.
    // Used by the extraction cache to decide whether a cache hit must
    // re-supply pixel data so SubmitDrawable can recreate a handle that was
    // destroyed (PreLoadGame release wave, orphan LRU sweep). Takes
    // g_renderStateMutex briefly; callers may hold g_drawableMutex
    // (drawable -> renderState is the established lock order).
    bool HasTextureHandle(uint64_t hash);

    // InPlaceTextureUpgrade: re-point the live texture handle `tex->hash` at
    // tex->gpuTexture (remixapi_ReplaceD3D11TextureEx) on the Remix thread,
    // ordered with the submits and releases queued before it. Dropped if the
    // handle is gone by then or already holds tex->sourceIdentity.
    void QueueTextureReplace(std::shared_ptr<const ExtractedTexture> tex);

    // Re-points the live texture handle `hash` at the prepared D3D11 texture
    // `token` (remixapi_ReplaceD3D11TextureEx) at once. The handle keeps its
    // sourceIdentity, so a later submit of the same hash leaves it as it is.
    // Remix thread only.
    enum class LiveReplaceResult { kReplaced, kNoHandle, kRefused };
    LiveReplaceResult ReplaceLiveTexture(uint64_t hash, void* token, uint32_t encoding);
}
