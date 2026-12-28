// RemixRenderer, part 3 of 5: renderer state (drawables, caches, retained
// registrations, dirty-driven scene buckets, queues, lights) and the small
// helpers that maintain it. Moved verbatim from remix_renderer.cpp.
#include "remix_renderer_internal.h"

namespace RemixRenderer {
namespace detail {

// ---------------------------------------------------------------------------
// DXGI -> remixapi_Format mapping
// ---------------------------------------------------------------------------
remixapi_Format DxgiToRemixFormat(DXGI_FORMAT fmt) {
    switch (fmt) {
        case DXGI_FORMAT_BC1_UNORM:         return REMIXAPI_FORMAT_BC1_RGB_UNORM;
        case DXGI_FORMAT_BC1_UNORM_SRGB:    return REMIXAPI_FORMAT_BC1_RGB_SRGB;
        case DXGI_FORMAT_BC3_UNORM:         return REMIXAPI_FORMAT_BC3_UNORM;
        case DXGI_FORMAT_BC3_UNORM_SRGB:    return REMIXAPI_FORMAT_BC3_SRGB;
        case DXGI_FORMAT_BC5_UNORM:         return REMIXAPI_FORMAT_BC5_UNORM;
        case DXGI_FORMAT_BC5_SNORM:         return REMIXAPI_FORMAT_BC5_UNORM; // best available
        case DXGI_FORMAT_BC7_UNORM:         return REMIXAPI_FORMAT_BC7_UNORM;
        case DXGI_FORMAT_BC7_UNORM_SRGB:    return REMIXAPI_FORMAT_BC7_SRGB;
        case DXGI_FORMAT_R8G8B8A8_UNORM:    return REMIXAPI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return REMIXAPI_FORMAT_R8G8B8A8_SRGB;
        case DXGI_FORMAT_B8G8R8A8_UNORM:    return REMIXAPI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return REMIXAPI_FORMAT_B8G8R8A8_SRGB;
        default: return (remixapi_Format)0;
    }
}

// Map an sRGB remixapi_Format to its UNORM equivalent (pass-through for non-sRGB formats). Used to force
// the ALBEDO/diffuse map to be sampled linearly (see the call site for why only albedo).
remixapi_Format ToUnormRemixFormat(remixapi_Format fmt) {
    switch (fmt) {
        case REMIXAPI_FORMAT_BC1_RGB_SRGB:  return REMIXAPI_FORMAT_BC1_RGB_UNORM;
        case REMIXAPI_FORMAT_BC3_SRGB:      return REMIXAPI_FORMAT_BC3_UNORM;
        case REMIXAPI_FORMAT_BC7_SRGB:      return REMIXAPI_FORMAT_BC7_UNORM;
        case REMIXAPI_FORMAT_R8G8B8A8_SRGB: return REMIXAPI_FORMAT_R8G8B8A8_UNORM;
        case REMIXAPI_FORMAT_B8G8R8A8_SRGB: return REMIXAPI_FORMAT_B8G8R8A8_UNORM;
        default: return fmt;
    }
}

// ---------------------------------------------------------------------------
// Hash -> wstring path for Remix texture references
// ---------------------------------------------------------------------------
std::wstring HashToPath(uint64_t hash) {
    wchar_t buf[32];
    swprintf(buf, 32, L"0x%llX", (unsigned long long)hash);
    return std::wstring(buf);
}

// Bulk hash for vertex/index arrays and per-frame transform arrays: one
// xxHash64-style round per 8 bytes instead of FNV's one multiply per byte.
// The byte-wise FNV ran on the render thread over every submitted mesh's
// vertex AND index bytes (and every frame over each batched bucket's whole
// transform array): at a few cycles per byte, a 48 MiB MaxUploadMiBPerTick
// drain spent tens of milliseconds just hashing. Values are only compared
// within a session (mesh-cache identity, retained descriptors), so the
// switch changes no persisted state.
static inline uint64_t RotL64(uint64_t x, int r) { return (x << r) | (x >> (64 - r)); }

uint64_t HashWords(const void* data, size_t size, uint64_t seed) {
    constexpr uint64_t P1 = 0x9E3779B185EBCA87ULL;
    constexpr uint64_t P2 = 0xC2B2AE3D27D4EB4FULL;
    constexpr uint64_t P5 = 0x27D4EB2F165667C5ULL;
    const uint8_t* p = static_cast<const uint8_t*>(data);
    uint64_t h = seed + P5 + (uint64_t)size;
    size_t i = 0;
    for (; i + 8 <= size; i += 8) {
        uint64_t w;
        memcpy(&w, p + i, 8);
        h ^= RotL64(w * P2, 31) * P1;
        h = RotL64(h, 27) * P1 + 0x85EBCA77C2B2AE63ULL;
    }
    for (; i < size; ++i) {
        h ^= p[i] * P5;
        h = RotL64(h, 11) * P1;
    }
    h ^= h >> 33; h *= P2;
    h ^= h >> 29; h *= 0x165667B19E3779F9ULL;
    h ^= h >> 32;
    return h;
}

uint64_t ContentHashOf(const ExtractedMesh& m) {
    return ContentHashFromVertexHash(m, RemixRenderer::VertexContentHash(m.vertices));
}

uint64_t ContentHashFromVertexHash(const ExtractedMesh& m, uint64_t vertexHash) {
    uint64_t h = vertexHash;
    if (!m.indices.empty())
        h = HashWords(m.indices.data(), m.indices.size() * sizeof(uint32_t), h);
    return h;
}

// Remix API handles in this fork are the caller-provided 64-bit hash value,
// and CreateMesh registrations are immutable while that handle is live.  The
// material therefore has to participate in the API-visible hash just as it
// participates in MeshCacheKey: otherwise two material variants of identical
// geometry alias one runtime mesh, which remains bound to whichever material
// registered first.  FNV the material hash into the geometry hash to keep the
// result stable across runs while giving every cache key its own handle.
uint64_t RuntimeMeshHashOf(const MeshCacheKey& key) {
    uint64_t h = HashBytes(&key.materialHash, sizeof(key.materialHash), key.contentHash);
    // A null hash is rejected as an invalid Remix handle.  This branch is
    // astronomically unlikely, but keep the API contract deterministic.
    return h != 0 ? h : 0xD6E8FEB86659FD93ULL;
}

std::unordered_map<uint64_t, TextureRef> g_textureHandles;
std::unordered_map<uint64_t, remixapi_TextureHandle> g_paletteTextures;
std::unordered_map<uint64_t, remixapi_TextureHandle> g_goboTextures;

// Key set of g_textureHandles for the game thread (HasTextureHandle). The
// map itself is guarded by g_renderStateMutex, which the Remix thread holds
// across CreateTexture / ImportD3D11Texture / CreateMesh -- runtime calls
// that can wait on the device lock or command-stream backpressure for tens
// of ms. The resolver asks "does Remix have this texture yet?" 2-8 times per
// attempt, so it sat in that wait on the game thread. This copy is updated
// at every insert/erase of the map (under both locks) and its own lock is
// never held across anything but a hash-set operation.
std::mutex                   g_textureKeysMutex;

std::unordered_set<uint64_t> g_textureKeys;

void TextureKeyAdd(uint64_t h) {
    std::lock_guard<std::mutex> lock(g_textureKeysMutex);
    g_textureKeys.insert(h);
}

void TextureKeyRemove(uint64_t h) {
    std::lock_guard<std::mutex> lock(g_textureKeysMutex);
    g_textureKeys.erase(h);
}

std::unordered_map<uint64_t, MaterialRef> g_materialCache;

namespace {
    std::atomic<float> g_waterSurfaceHeight{ 0.0f };
    std::atomic<bool>  g_waterSurfaceHeightValid{ false };
}  // namespace

    OutputSpace g_out;

    // Per frame, before anything is sent: pick the render origin. It follows
    // the camera on a grid of kOriginGridOut output units with one step of
    // hysteresis, so it moves only when the camera is a full grid step away.
    // The runtime re-expresses what it keeps when it moves, so a move costs
    // no rebuild (docs/RemixApi-Performance.md in the runtime, "Origin shifts").
    void UpdateOutputSpace(const CameraState& cam) {
        constexpr double kOriginGridOut = 4096.0;
        g_out.s = OutputUnitScale();
        g_out.originChanged = false;
        if (!cam.valid) return;  // keep the last origin (menus, loads)
        double camOut[3];
        for (int k = 0; k < 3; ++k) camOut[k] = (double)cam.position[k] * g_out.s;
        bool rehome = !g_out.originValid;
        for (int k = 0; k < 3 && !rehome; ++k) {
            if (!(std::fabs(camOut[k] - g_out.oOut[k]) <= kOriginGridOut)) rehome = true;
        }
        if (!rehome) return;
        for (int k = 0; k < 3; ++k) {
            g_out.oOut[k] = std::floor(camOut[k] / kOriginGridOut + 0.5) * kOriginGridOut;
            g_out.o[k] = g_out.oOut[k] / g_out.s;
        }
        g_out.originChanged = g_out.originValid;
        g_out.originValid = true;
        static std::atomic<int> s_logs{0};
        if (s_logs.fetch_add(1, std::memory_order_relaxed) < 64) {
            _MESSAGE("FO4RemixPlugin: [Output] origin -> (%.0f, %.0f, %.0f) output units, "
                     "scale %.6f, camera (%.0f, %.0f, %.0f) FO4 units", g_out.oOut[0], g_out.oOut[1], g_out.oOut[2],
                     g_out.s, cam.position[0], cam.position[1], cam.position[2]);
        }
    }

    std::unordered_map<uint64_t, DrawableInstance> g_drawables;

    // This frame's resolved draw list. Written by OnFrame's bucket loop under
    // g_renderStateMutex, consumed by the submission loop with that lock
    // released. Remix thread only; pooled across frames so a steady-state
    // frame allocates nothing.
    FrameSnapshot g_frameSnapshot;

    std::unordered_map<RetainedKey, RetainedEntry, RetainedKeyHash> g_retained;
    uint64_t g_lastBoneRevision = 0;

    // [Performance] RetainedIncrementalBookkeeping (plugin CPU pass
    // 2026-09-23): the per-frame bookkeeping only has work for entries that
    // are doomed or not held by a clean static bucket; in the dirty-driven
    // scene that is a few dozen of ~25k. Every entry in that state is listed
    // here: an entry is added when it is created, released by its bucket,
    // handed back after a failed re-description or doomed, and dropped by the
    // bookkeeping once it is held again (or gone). Render thread only.
    std::vector<RetainedKey> g_retainedCandidates;

    void RetainedCandidate(const RetainedKey& k, RetainedEntry& e) {
        if (e.inCandidates) return;
        e.inCandidates = true;
        g_retainedCandidates.push_back(k);
    }

    // Doomed entries in g_retained, and the frame the oldest of them was
    // doomed (the batch window starts there). Render thread only.
    size_t   g_retainedDoomedCount = 0;

    uint64_t g_retainedDoomSince   = 0;

    uint64_t g_retainedDoomDestroyedTotal = 0;  // for the [Retained] line

    void RetainedDoom(RetainedEntry& e, uint64_t currentFrame) {
        if (e.doomed) return;
        e.doomed = true;
        if (g_retainedDoomedCount++ == 0) g_retainedDoomSince = currentFrame;
    }

    void RetainedUndoom(RetainedEntry& e) {
        if (!e.doomed) return;
        e.doomed = false;
        if (g_retainedDoomedCount > 0) --g_retainedDoomedCount;
    }

    // Mesh handles of buckets that exist this frame but were culled whole.
    // Built under g_renderStateMutex in the bucket pass, read by the retained
    // bookkeeping after it. Render thread only.
    // Keyed (mesh, material override); vm is always false here.
    std::unordered_set<BucketKey, BucketKeyHash> g_culledBucketMeshes;

    std::unordered_map<BucketKey, SceneBucket, BucketKeyHash> g_sceneBuckets;

    // Buckets with at least one dynamic member (pointers into the node-
    // stable map; removed before their bucket is erased).
    std::unordered_set<SceneBucket*> g_sceneDynamic;

    // Buckets marked dirty and not yet successfully re-emitted.
    std::vector<SceneBucket*> g_sceneDirty;

    // The viewmodel-tag setting the bucket keys were built with; a change
    // re-files every drawable.
    bool g_sceneVmTag = false;

    // Static buckets currently holding a retained registration.
    size_t g_sceneHeldCount = 0;

    // True while OnFrame runs the dirty-driven path (Remix thread).
    bool g_sceneModeActive = false;

    // [Performance] PoseDeadband: a live pose counts as a move only when a
    // translation component changes by more than the deadband (game units)
    // or a linear component by more than deadband / 1000. The runtime reads
    // any bit change of a transform as a move (preserve gate, merged-bucket
    // dirtying, scene-generation bump), so ulp-level engine noise on an
    // object at rest must not reach it. The comparison is against the pose
    // last applied, so slow motion accumulates and is never lost. 0 =
    // bitwise, as before.
    uint64_t g_poseDeadbandHeld = 0;  // poses held back this status window

    // [Culling] LodEngineResidency counters for the [LodResidency] line
    // (Remix thread, reset each line). Latency = frames from Tick first
    // reading the engine hide to the frame OnFrame hides it in Remix.
    uint64_t g_lodHidesWindow = 0, g_lodShowsWindow = 0;

    uint64_t g_lodLatencySum = 0, g_lodLatencyMax = 0, g_lodLatencyCount = 0;

    uint64_t g_cellHidesWindow = 0, g_cellShowsWindow = 0;

    uint64_t g_cellLatencySum = 0, g_cellLatencyMax = 0, g_cellLatencyCount = 0;

    uint64_t g_retainedDoomHiddenWindow = 0;  // doomed registrations hidden, per [Retained] line

    // [Culling] FullDetailFollowsCell: drawables whose cell is detached
    // (Tick's cell flips). Emission leaves them out. Remix thread, under
    // g_renderStateMutex.
    std::unordered_set<uint64_t> g_cellHiddenKeys;

    uint64_t g_releasesHoistedWindow = 0;  // releases run ahead of deferred creates

    uint64_t g_lodNotDrawnHidesWindow = 0, g_lodNotDrawnShowsWindow = 0;

    void LodLatencyNote(uint64_t engineFrame, uint64_t currentFrame) {
        ++g_lodHidesWindow;
        if (engineFrame == 0 || engineFrame > currentFrame) return;
        const uint64_t d = currentFrame - engineFrame;
        g_lodLatencySum += d;
        ++g_lodLatencyCount;
        if (d > g_lodLatencyMax) g_lodLatencyMax = d;
    }

    void CellLatencyNote(uint64_t engineFrame, uint64_t currentFrame) {
        ++g_cellHidesWindow;
        if (engineFrame == 0 || engineFrame > currentFrame) return;
        const uint64_t d = currentFrame - engineFrame;
        g_cellLatencySum += d;
        ++g_cellLatencyCount;
        if (d > g_cellLatencyMax) g_cellLatencyMax = d;
    }

    bool PoseMoved(const float next[3][4], const float cur[3][4]) {
        const float db = g_config.poseDeadband;
        if (!(db > 0.0f)) return memcmp(next, cur, sizeof(float) * 12) != 0;
        const float linDb = db * 1.0e-3f;
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 3; ++c) {
                if (!(fabsf(next[r][c] - cur[r][c]) <= linDb)) return true;
            }
            if (!(fabsf(next[r][3] - cur[r][3]) <= db)) return true;
        }
        return false;
    }

    // Rigid actor attachments follow their actor's visibility every frame
    // (SnapshotActorRigidStale), so they take the per-drawable pass too.
    bool SceneIsDynamic(const DrawableInstance& d) {
        return d.isSkinned || d.isViewModel || d.isLODChunk || d.isEffect ||
               d.isActorAttached || d.windAnimated || d.grassWind;
    }

    bool SceneIsChunk(const DrawableInstance& d) {
        return d.isLODChunk && !d.isSkinned && !d.isViewModel;
    }

    // A bucket needing the full per-drawable pass every frame.
    bool SceneFullDynamic(const SceneBucket& b) {
        return b.dynamicCount > b.chunkCount;
    }

    // A real change mark also cancels a pending verify probe: the probe is
    // for buckets nothing touched, and a legitimate change must not be
    // counted as a missed one.
    void SceneMarkDirty(SceneBucket& b) {
        b.dirty = true;
        b.verifyProbe = false;
        if (!b.inDirtyList) {
            b.inDirtyList = true;
            g_sceneDirty.push_back(&b);
        }
    }

    // File a drawable under its bucket. Caller holds g_renderStateMutex.
    void SceneAdd(DrawableInstance& d) {
        if (d.inScene || !d.meshHandle) return;
        const BucketKey key{ d.meshHandle, g_sceneVmTag && d.isViewModel, d.overrideMaterial };
        SceneBucket& b = g_sceneBuckets[key];
        b.key        = key;
        d.inScene    = true;
        d.sceneKey   = key;
        d.sceneIndex = (uint32_t)b.members.size();
        b.members.push_back(&d);
        if (SceneIsDynamic(d) && b.dynamicCount++ == 0) g_sceneDynamic.insert(&b);
        if (SceneIsChunk(d)) ++b.chunkCount;
        SceneMarkDirty(b);
    }

    // Unfile a drawable (release, in-place replacement, fault teardown).
    // The bucket stays, marked dirty, even when empty: the dirty pass
    // releases its retained registration and erases it. Caller holds
    // g_renderStateMutex.
    void SceneRemove(DrawableInstance& d) {
        if (!d.inScene) return;
        d.inScene = false;
        auto it = g_sceneBuckets.find(d.sceneKey);
        if (it == g_sceneBuckets.end()) return;
        SceneBucket& b = it->second;
        auto& m = b.members;
        if (d.sceneIndex < m.size() && m[d.sceneIndex] == &d) {
            m[d.sceneIndex] = m.back();
            m[d.sceneIndex]->sceneIndex = d.sceneIndex;
            m.pop_back();
        } else {
            // Index out of step (cannot happen; defensive).
            auto pos = std::find(m.begin(), m.end(), &d);
            if (pos != m.end()) {
                *pos = m.back();
                (*pos)->sceneIndex = (uint32_t)(pos - m.begin());
                m.pop_back();
            }
        }
        if (SceneIsDynamic(d) && b.dynamicCount > 0 && --b.dynamicCount == 0) {
            g_sceneDynamic.erase(&b);
        }
        if (SceneIsChunk(d) && b.chunkCount > 0) --b.chunkCount;
        SceneMarkDirty(b);
    }

    // Give up a static bucket's retained registration: the entry drops back
    // to the ordinary per-frame bookkeeping, which hides it (and destroys it
    // after kRetainedIdleDestroyFrames) unless something emits it this
    // frame. Its frames are stamped as "emitted last frame", which is what
    // they were -- the runtime replayed it.
    void SceneReleaseRetained(SceneBucket& b, uint64_t currentFrame) {
        if (!b.hasRetained) return;
        b.hasRetained = false;
        if (g_sceneHeldCount > 0) --g_sceneHeldCount;
        auto rit = g_retained.find(b.retainedKey);
        if (rit != g_retained.end() && rit->second.heldByStatic) {
            rit->second.heldByStatic = false;
            RetainedCandidate(rit->first, rit->second);
            const uint64_t last = currentFrame > 0 ? currentFrame - 1 : 0;
            rit->second.lastUsedFrame = (std::max)(rit->second.lastUsedFrame, last);
            rit->second.lastLiveFrame = (std::max)(rit->second.lastLiveFrame, last);
        }
    }

    // Re-file every drawable from scratch (bucket keys changed, the verify
    // pass found the structure out of step, or first use). All buckets come
    // out dirty. Caller holds g_renderStateMutex.
    void SceneRebuildAll(bool vmTag, uint64_t currentFrame) {
        for (auto& kv : g_sceneBuckets) SceneReleaseRetained(kv.second, currentFrame);
        g_sceneBuckets.clear();
        g_sceneDynamic.clear();
        g_sceneDirty.clear();
        g_sceneHeldCount = 0;
        g_sceneVmTag = vmTag;
        for (auto& kv : g_drawables) {
            kv.second.inScene = false;
            SceneAdd(kv.second);
        }
    }

    // Consistency check for the verify pass: every drawable with a mesh
    // handle is filed exactly where it says. O(drawables); run rarely.
    size_t SceneCountMisfiled() {
        size_t bad = 0, filed = 0;
        for (auto& kv : g_drawables) {
            DrawableInstance& d = kv.second;
            if (!d.meshHandle) {
                if (d.inScene) ++bad;
                continue;
            }
            const BucketKey key{ d.meshHandle, g_sceneVmTag && d.isViewModel, d.overrideMaterial };
            if (!d.inScene || !(d.sceneKey == key)) { ++bad; continue; }
            auto it = g_sceneBuckets.find(key);
            if (it == g_sceneBuckets.end() || d.sceneIndex >= it->second.members.size() ||
                it->second.members[d.sceneIndex] != &d) {
                ++bad;
                continue;
            }
            ++filed;
        }
        size_t members = 0;
        for (const auto& kv : g_sceneBuckets) members += kv.second.members.size();
        if (members != filed) bad += (members > filed) ? members - filed : filed - members;
        return bad;
    }

    std::unordered_map<MeshCacheKey, MeshRef, MeshCacheKeyHash> g_meshCache;

    // [MatOverride] counters (g_renderStateMutex). meshes: live geometry-only
    // meshes; shared: those used with 2+ materials; saved: sum over them of
    // (materials - 1) = meshes, runtime geometry copies and BLASes the
    // (geometry, material) key would have added (estimate: the runtime may
    // still split a mesh whose materials differ in alpha test / blend).
    uint64_t g_matOverrideMeshes = 0;

    uint64_t g_matOverrideShared = 0;

    uint64_t g_matOverrideSaved  = 0;

    uint64_t g_matOverrideDraws  = 0;  // live drawables on geometry-only meshes

    void MatOverrideAddRef(MeshRef& ref, uint64_t matHash) {
        ++g_matOverrideDraws;
        if (ref.materialRefs[matHash]++ != 0) return;
        const size_t n = ref.materialRefs.size();
        if (n == 1) return;
        ++g_matOverrideSaved;
        if (n == 2) ++g_matOverrideShared;
    }

    void MatOverrideRelease(MeshRef& ref, uint64_t matHash) {
        auto it = ref.materialRefs.find(matHash);
        if (it == ref.materialRefs.end()) return;
        if (g_matOverrideDraws > 0) --g_matOverrideDraws;
        if (--it->second != 0) return;
        const size_t n = ref.materialRefs.size();
        ref.materialRefs.erase(it);
        if (n >= 2 && g_matOverrideSaved > 0) --g_matOverrideSaved;
        if (n == 2 && g_matOverrideShared > 0) --g_matOverrideShared;
    }

    // Protects g_drawables, g_meshCache, g_materialCache, and g_textureHandles.
    // Submission (SubmitDrawable / ReleaseDrawable) runs on the game thread
    // via SemanticCapture::Tick from hkPresent; drawing (OnFrame) and sweeps
    // (SweepStaleMaterials / SweepStaleTextures) run on the Remix thread.
    // Without this mutex, unordered_map insertions can rehash mid-iteration
    // and crash the iterating thread.
    PerfLog::TimedMutex g_renderStateMutex{ PerfLog::Lock::RenderState };  // [Diagnostics] PerfLogging: contended waits timed

    // Per-tick runtime-ingest byte counter (see remix_renderer.h). Counted at
    // QUEUE time on the game thread, not at upload time: the resolve loop's
    // MaxUploadMiBPerTick gate reads it within the same tick, and the drain
    // that actually uploads runs later on the Remix thread -- counting at
    // upload time would leave the gate reading 0 all tick and queue unbounded.
    std::atomic<size_t> g_uploadBytesTick{0};

    std::mutex           g_sceneOpMutex;

    std::vector<SceneOp> g_sceneOps;

    // Hashes whose Remix-thread creation failed, drained by the game thread
    // through TakeFailedSubmits. Replaces the retry the old synchronous
    // kFailed return drove directly at the resolver call site.
    std::mutex            g_failedSubmitMutex;

    std::vector<uint64_t> g_failedSubmits;
    // Forced replacements (material re-resolve) that failed with the live
    // drawable kept; TakeFailedReplaces. Same mutex.
    std::vector<uint64_t> g_failedReplaces;

    // Pending config writes queued by game-thread callers (QueueConfigVariable)
    // and drained at the top of OnFrame on the Remix thread. Last write per key
    // wins. Guarded by its own lightweight mutex -- held only for the map
    // operation on either side, never across a Remix API call, so the game
    // thread never blocks behind a frame in flight.
    std::mutex g_configQueueMutex;

    std::unordered_map<std::string, std::string> g_pendingConfigVars;

    std::unordered_map<std::string, std::string> g_pendingGameValues;

    // Per-key failure dedup for the drain site: first failure logs, then silent.
    std::unordered_set<std::string> g_configFailedKeys;

    CameraMediumRequest g_cameraMediumReq;

    // Placed-light sync (revived 2026-07-07). The game thread queues a full
    // snapshot of the loaded cells' placed lights (QueueLights, same
    // never-touch-the-API-mutex contract as QueueConfigVariable); OnFrame
    // drains it on the Remix thread, diffs by hash against the live handle
    // map, and re-submits every live handle each frame (Remix lights are
    // per-frame draws like instances).
    std::mutex g_lightQueueMutex;

    bool g_lightSnapshotPending = false;

    // The snapshot holds only lights that changed (QueueLightChanges).
    bool g_lightSnapshotPartial = false;

    std::vector<ExtractedLight> g_lightSnapshot;

    std::unordered_map<uint64_t, LightRecord> g_lights;  // Remix thread only

    void FillLightInfo(uint64_t lhash, const LightRecord& rec, remixapi_LightInfo& info,
                       LightShapeInfo& shape, remixapi_AssetKeyEXT& assetKey) {
        ::FillLightInfo(lhash, rec, g_out.s, g_out.oOut, info, shape, assetKey);
    }

    // Skinned bone sync (2026-07-08). The game thread queues composed
    // bind->world matrix sets per skinned drawable (QueueBoneTransforms from
    // SkinnedMeshes::UpdateAndQueue, once per Tick; never touches the API
    // mutex); OnFrame drains into DrawableInstance::boneTransforms on the
    // Remix thread and chains the bones ext on each skinned draw.
    PerfLog::TimedMutex g_boneQueueMutex{ PerfLog::Lock::BoneQueue };  // [Diagnostics] PerfLogging: contended waits timed

    BoneSetBatch g_boneQueue;

    PendingDestroys g_pendingDestroys;

    std::atomic<bool> g_hasPendingDestroys{false};

    // Parked-handle count mirror (updated under g_renderStateMutex at every
    // park/cancel/drain; atomic so the drain gate and the [VRAM] log can
    // read it without the lock).
    std::atomic<size_t> g_pendingDestroyCount{0};

    std::unordered_map<uint64_t, SentShape> g_sentShapes;

    void SentShape::MoveTo(const std::vector<float>& xyz) {
        const size_t known = (std::min)(m_points.size(), xyz.size() / 3);
        for (size_t p = 0; p < known; ++p) std::memcpy(m_points[p].position, &xyz[p * 3], 3 * sizeof(float));
    }

    remixapi_MeshInfoSurfaceTriangles SentShape::Surface(remixapi_MaterialHandle material) const {
        remixapi_MeshInfoSurfaceTriangles out = {};
        out.material        = material;
        out.vertices_values = m_points.data();
        out.vertices_count  = static_cast<uint32_t>(m_points.size());
        out.indices_values  = m_corners.data();
        out.indices_count   = static_cast<uint32_t>(m_corners.size());
        const size_t slots = m_points.size() * kBonesPerPoint;
        if (m_bones.size() != slots || m_shares.size() != slots) return out;  // not complete: Remix gets the points as they are
        remixapi_MeshInfoSkinning& bones = out.skinning_value;
        bones.bonesPerVertex      = kBonesPerPoint;
        bones.blendIndices_values = m_bones.data();
        bones.blendIndices_count  = static_cast<uint32_t>(slots);
        bones.blendWeights_values = m_shares.data();
        bones.blendWeights_count  = static_cast<uint32_t>(slots);
        out.skinning_hasvalue = 1;
        return out;
    }

    std::unordered_map<uint64_t, ParticleMeshData> g_particleMeshData;
    std::unordered_map<uint64_t, WindMeshData> g_windMeshData;

    std::unordered_map<uint64_t, FalloffMeshData> g_falloffMeshData;

    PerfLog::TimedMutex g_movedShapesMutex{ PerfLog::Lock::FaceQueue };
    std::unordered_map<uint64_t, std::vector<float>> g_movedShapes;

    uint32_t FindBadPosition(const remixapi_HardcodedVertex* vertices, uint32_t count) {
        for (uint32_t i = 0; i < count; ++i) {
            const float* p = vertices[i].position;
            // Written so a NaN fails the test.
            if (!(std::fabs(p[0]) <= kMaxSanePosition) ||
                !(std::fabs(p[1]) <= kMaxSanePosition) ||
                !(std::fabs(p[2]) <= kMaxSanePosition)) {
                return i;
            }
        }
        return UINT32_MAX;
    }

    bool CheckMeshPositions(const char* path, uint64_t key, const char* name,
                            const char* texture, uint64_t textureHash,
                            const remixapi_HardcodedVertex* vertices, uint32_t count) {
        const uint32_t bad = FindBadPosition(vertices, count);
        if (bad == UINT32_MAX) return true;
        static std::unordered_map<uint64_t, uint64_t> s_lastLog;  // key -> tick
        static uint64_t s_skipped = 0;
        ++s_skipped;
        const uint64_t now = GetTickCount64();
        if (s_lastLog.size() > 4096) s_lastLog.clear();
        uint64_t& last = s_lastLog[key];
        if (last != 0 && now - last < 60000) return false;
        last = now;
        uint32_t badCount = 0;
        for (uint32_t i = bad; i < count; ++i) {
            if (FindBadPosition(vertices + i, 1) == 0) ++badCount;
        }
        const float* p = vertices[bad].position;
        _MESSAGE("FO4RemixPlugin: [BadPositions] skipped path=%s key=0x%llX shape=\"%s\" "
                 "tex=\"%s\" (0x%llX) verts=%u bad=%u first=%u at (%g, %g, %g) "
                 "skippedTotal=%llu",
                 path, (unsigned long long)key, name ? name : "", texture ? texture : "",
                 (unsigned long long)textureHash, count, badCount, bad, p[0], p[1], p[2],
                 (unsigned long long)s_skipped);
        return false;
    }

}  // namespace detail

uint64_t VertexContentHash(const std::vector<remixapi_HardcodedVertex>& vertices) {
    uint64_t h = 0xCBF29CE484222325ULL;
    if (!vertices.empty())
        h = detail::HashWords(vertices.data(), vertices.size() * sizeof(remixapi_HardcodedVertex), h);
    return h;
}

void SetWaterSurfaceHeight(float height) {
    detail::g_waterSurfaceHeight.store(height, std::memory_order_relaxed);
    detail::g_waterSurfaceHeightValid.store(true, std::memory_order_release);
}

namespace {
std::mutex g_strikeMx;
bool       g_strikePending = false;
bool       g_strikeHasPos = false;
float      g_strikePos[3] = { 0.0f, 0.0f, 0.0f };
}  // namespace

void ReportLightningStrike(const float pos[3]) {
    std::lock_guard<std::mutex> lk(g_strikeMx);
    g_strikePending = true;
    g_strikeHasPos = pos != nullptr;
    for (int k = 0; k < 3; ++k) g_strikePos[k] = pos ? pos[k] : 0.0f;
}

bool TakeLightningStrike(float pos[3], bool* hasPos) {
    std::lock_guard<std::mutex> lk(g_strikeMx);
    if (!g_strikePending) return false;
    g_strikePending = false;
    *hasPos = g_strikeHasPos;
    for (int k = 0; k < 3; ++k) pos[k] = g_strikePos[k];
    return true;
}

bool TakeWaterSurfaceHeight(float& height) {
    if (!detail::g_waterSurfaceHeightValid.load(std::memory_order_acquire)) return false;
    height = detail::g_waterSurfaceHeight.load(std::memory_order_relaxed);
    return true;
}

}  // namespace RemixRenderer
