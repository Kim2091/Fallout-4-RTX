// RemixRenderer, part 4 of 5: runtime resource lifetime -- Init/Shutdown,
// deferred handle destruction, VRAM stats, LRU sweeps, drawable release and
// the game-thread queue entry points. Moved verbatim from remix_renderer.cpp.
#include "remix_renderer_internal.h"
#include "projected_decals.h"

size_t RemixRenderer::PendingDestroyCount() {
    return g_pendingDestroyCount.load(std::memory_order_relaxed);
}

void RemixRenderer::ResetUploadBytesTick() {
    g_uploadBytesTick.store(0, std::memory_order_relaxed);
}

size_t RemixRenderer::UploadBytesTick() {
    return g_uploadBytesTick.load(std::memory_order_relaxed);
}

namespace RemixRenderer {
namespace detail {

// Park a handle for deferred destruction. Caller holds g_renderStateMutex.
template <typename H>
static void ParkForDestroy(std::vector<H>& parked, H h) {
    parked.push_back(h);
    g_pendingDestroyCount.fetch_add(1, std::memory_order_relaxed);
    g_hasPendingDestroys.store(true, std::memory_order_release);
}

// Destroy a batch of parked handles on the Remix thread. Shared by the
// OnFrame top-of-frame drain and Shutdown so both stay guarded -- a parked
// handle is precisely the class most likely to throw out of the runtime
// (see the 0xE06D7363 note above DecrementTextureRefs).
void DestroyParkedHandles(remixapi_Interface* api, PendingDestroys& doomed) {
    for (remixapi_MeshHandle h : doomed.meshes) {
        if (h) RemixCallGuarded("DestroyMesh(deferred)", [&] { api->DestroyMesh(h); });
    }
    for (remixapi_MaterialHandle h : doomed.materials) {
        if (h) RemixCallGuarded("DestroyMaterial(deferred)", [&] { api->DestroyMaterial(h); });
    }
    for (remixapi_TextureHandle h : doomed.textures) {
        if (h) RemixCallGuarded("DestroyTexture(deferred)", [&] { api->DestroyTexture(h); });
    }
}

// Fallback triangle (keeps path tracing alive when no scene meshes are loaded)
remixapi_MeshHandle g_fallbackMesh = nullptr;

}  // namespace detail
}  // namespace RemixRenderer

bool RemixRenderer::Init() {
    remixapi_Interface* api = RemixAPI::GetInterface();
    if (!api) return false;

    // Create fallback triangle
    remixapi_HardcodedVertex vertices[3] = {};
    vertices[0].position[0] =  50.0f; vertices[0].position[1] = 0.0f; vertices[0].position[2] = -50.0f;
    vertices[0].normal[0] = 0.0f; vertices[0].normal[1] = -1.0f; vertices[0].normal[2] = 0.0f;
    vertices[0].color = 0xFFFFFFFF;
    vertices[1].position[0] =   0.0f; vertices[1].position[1] = 0.0f; vertices[1].position[2] =  50.0f;
    vertices[1].normal[0] = 0.0f; vertices[1].normal[1] = -1.0f; vertices[1].normal[2] = 0.0f;
    vertices[1].color = 0xFFFFFFFF;
    vertices[2].position[0] = -50.0f; vertices[2].position[1] = 0.0f; vertices[2].position[2] = -50.0f;
    vertices[2].normal[0] = 0.0f; vertices[2].normal[1] = -1.0f; vertices[2].normal[2] = 0.0f;
    vertices[2].color = 0xFFFFFFFF;

    remixapi_MeshInfoSurfaceTriangles surface = {};
    surface.vertices_values = vertices;
    surface.vertices_count = 3;
    surface.indices_values = nullptr;
    surface.indices_count = 0;
    surface.skinning_hasvalue = 0;
    surface.material = nullptr;

    remixapi_MeshInfo meshInfo = {};
    meshInfo.sType = REMIXAPI_STRUCT_TYPE_MESH_INFO;
    meshInfo.hash = 0xFA11BAC0;
    meshInfo.surfaces_values = &surface;
    meshInfo.surfaces_count = 1;

    api->CreateMesh(&meshInfo, &g_fallbackMesh);

    _MESSAGE("FO4RemixPlugin: Renderer initialized");
    return true;
}

// ---------------------------------------------------------------------------
// VRAM telemetry. Returns false if the Remix runtime doesn't expose
// GetVramStats (older headers / missing entry point); callers that gate
// on a VRAM budget should degrade to TTL-only mode in that case.
// ---------------------------------------------------------------------------
bool RemixRenderer::GetVramStats(VramStats* out) {
    if (!out) return false;
    *out = {};
    remixapi_Interface* api = RemixAPI::GetInterface();
    if (!api || !api->GetVramStats) return false;

    remixapi_VramStats s = {};
    remixapi_ErrorCode vramErr = REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
    RemixCallGuarded("GetVramStats", [&] { vramErr = api->GetVramStats(&s); });
    if (vramErr != REMIXAPI_ERROR_CODE_SUCCESS) return false;
    out->totalAllocatedBytes               = s.totalAllocatedBytes;
    out->totalUsedBytes                    = s.totalUsedBytes;
    out->poolRetainedBytes                 = s.poolRetainedBytes;
    out->usedReplacementGeometryBytes      = s.usedReplacementGeometryBytes;
    out->usedBufferBytes                   = s.usedBufferBytes;
    out->usedAccelerationStructureBytes    = s.usedAccelerationStructureBytes;
    out->usedOpacityMicromapBytes          = s.usedOpacityMicromapBytes;
    out->usedMaterialTextureBytes          = s.usedMaterialTextureBytes;
    out->usedRenderTargetBytes             = s.usedRenderTargetBytes;
    out->driverAllocatedBytes              = s.driverAllocatedBytes;
    out->driverBudgetBytes                 = s.driverBudgetBytes;
    out->forkTextureCacheCount             = s.forkTextureCacheCount;
    return true;
}

// ---------------------------------------------------------------------------
// SweepStaleMaterials -- the LEVER for VRAM reclamation.
//
// LRU sweep for materials. Refcount-driven: materials with refCount == 0 and
// age > ttlFrames are destroyed. ReleaseDrawable normally drops refcounts to
// zero when the last referencing drawable is released; this sweep is the
// backstop for any orphan entries left behind. The cell-granular cascade was
// deleted with the cell pipeline; the refCount + lastDrawnFrame combination
// is the new eviction unit. cellsEvicted in the result is always 0 in Phase
// 1B onward (kept for ABI compatibility with the periodic stats logger).
// ---------------------------------------------------------------------------
RemixRenderer::StaleMaterialSweepResult RemixRenderer::SweepStaleMaterials(
        uint64_t currentFrameIndex,
        uint64_t ttlFrames,
        uint64_t budgetBytes,
        uint64_t currentMaterialTexBytes) {
    std::lock_guard<PerfLog::TimedMutex> lock(g_renderStateMutex);

    StaleMaterialSweepResult result{};
    result.materialCacheCount = static_cast<uint32_t>(g_materialCache.size());

    auto* api = RemixAPI::GetInterface();
    if (!api) return result;

    // TTL pass: destroy materials whose refCount is 0 and lastDrawn is stale.
    // Refcount-driven destruction: ReleaseDrawable normally drops the count to
    // zero on TTL eviction, and this sweep is the backstop for any orphan
    // entries left behind. The cell-granular cascade was deleted with the
    // cell pipeline; the refcount + lastDrawnFrame combination is the new
    // eviction unit.
    for (auto it = g_materialCache.begin(); it != g_materialCache.end();) {
        const uint64_t age = (currentFrameIndex > it->second.lastDrawnFrame)
            ? (currentFrameIndex - it->second.lastDrawnFrame) : 0;
        const bool stale = (it->second.refCount == 0) && (age > ttlFrames);
        if (stale) {
            if (it->second.handle) {
                // Sweeps run after this frame's DrawInstance calls.  Destroying
                // inline here lets the runtime free a bindless slot before
                // Present consumes preserved instances, and its generation bump
                // is then swallowed by onFrameEnd.  Park it for the guarded
                // top-of-frame drain, matching ReleaseDrawable.
                ParkForDestroy(g_pendingDestroys.materials, it->second.handle);
            }
            it = g_materialCache.erase(it);
            ++result.staleMaterialCount;
        } else {
            ++it;
        }
    }

    // Cells are gone; cellsEvicted is always 0 in 1B onward (kept for ABI
    // compatibility with the periodic stats logger; Task 14 commit will note
    // this is now meaningless and can be retired in a future cleanup).
    result.cellsEvicted = 0;

    // Budget pressure on materials is handled implicitly via the texture
    // sweep below (textures are the major VRAM consumer). Material handles
    // themselves are tiny by comparison.
    (void)budgetBytes;
    (void)currentMaterialTexBytes;

    return result;
}

// ---------------------------------------------------------------------------
// SweepStaleTextures -- the BACKSTOP for the material sweep.
//
// LRU sweep for textures. Refcount-driven: textures with refCount == 0 and
// age > ttlFrames are destroyed. ReleaseDrawable normally drops refcounts
// to zero when the last referencing material is destroyed; this sweep is
// the backstop for any orphans. cellsEvicted in the result struct is
// always 0 in Phase 1B onward (cells retired with the cell pipeline).
//
// Two-pass eviction logic:
//   (1) TTL pass -- collect textures un-drawn in ttlFrames.
//   (2) Budget pass -- if currentMaterialTex is over budgetBytes, add the
//       oldest non-stale textures (with min-age guardrail and per-sweep
//       cap) to the eviction set.
// Then defensive orphan-handle parking (refCount == 0 guard); the next
// top-of-frame destroy drain performs the API release safely.
// ---------------------------------------------------------------------------
RemixRenderer::StaleTextureSweepResult RemixRenderer::SweepStaleTextures(
        uint64_t currentFrameIndex,
        uint64_t ttlFrames,
        uint64_t budgetBytes,
        uint64_t currentMaterialTexBytes) {
    std::lock_guard<PerfLog::TimedMutex> lock(g_renderStateMutex);

    StaleTextureSweepResult result{};
    result.textureHandleCount = static_cast<uint32_t>(g_textureHandles.size());

    // Pass 1: TTL.
    std::unordered_set<uint64_t> staleTextures;
    staleTextures.reserve(g_textureHandles.size() / 4 + 8);
    // Only refcount-zero entries are candidates in either pass: the orphan
    // step below destroys nothing else. Letting still-referenced textures
    // in filled the budget pass's per-sweep slots with entries it could not
    // free -- and with the dirty-driven scene, clean static geometry is not
    // re-stamped every frame, so its textures age like orphans would.
    for (const auto& [hash, tex] : g_textureHandles) {
        if (tex.refCount != 0) continue;
        const uint64_t age = (currentFrameIndex > tex.lastDrawnFrame)
            ? (currentFrameIndex - tex.lastDrawnFrame) : 0;
        if (age > ttlFrames) {
            staleTextures.insert(hash);
        }
    }
    result.staleTextureCount = static_cast<uint32_t>(staleTextures.size());

    // Pass 2: budget overlay. Skyrim's guardrails: min-age 120 frames (~2s
    // @ 60fps so we don't evict things drawn this second), per-sweep cap 32
    // so a single sweep can't catastrophically drop everything.
    if (budgetBytes > 0 && currentMaterialTexBytes > budgetBytes) {
        constexpr uint64_t kBudgetMinAgeFrames        = 120;
        constexpr uint32_t kBudgetMaxEvictionsPerSweep = 32;

        std::vector<std::pair<uint64_t, uint64_t>> byAge;  // (age, hash)
        byAge.reserve(g_textureHandles.size());
        for (const auto& [hash, tex] : g_textureHandles) {
            if (tex.refCount != 0 || staleTextures.count(hash)) continue;
            const uint64_t age = (currentFrameIndex > tex.lastDrawnFrame)
                ? (currentFrameIndex - tex.lastDrawnFrame) : 0;
            if (age < kBudgetMinAgeFrames) continue;
            byAge.emplace_back(age, hash);
        }
        std::sort(byAge.begin(), byAge.end(),
                  [](const auto& a, const auto& b) { return a.first > b.first; });

        const uint64_t toAdd = (std::min<uint64_t>)(kBudgetMaxEvictionsPerSweep, byAge.size());
        for (uint64_t i = 0; i < toAdd; ++i) {
            staleTextures.insert(byAge[i].second);
            ++result.budgetEvictions;
        }
    }

    if (staleTextures.empty()) {
        return result;
    }

    // Orphan cleanup: textures the cell-unload didn't already release. With
    // the global texture refcount, an entry only survives here if some cell
    // we did NOT unload still references it -- but defensive sweep doesn't
    // hurt, and budget-pass entries that never had a cell owner go through
    // here.
    remixapi_Interface* api = RemixAPI::GetInterface();
    if (api) {
        for (uint64_t texHash : staleTextures) {
            auto texIt = g_textureHandles.find(texHash);
            if (texIt != g_textureHandles.end() && texIt->second.refCount == 0) {
                if (texIt->second.handle) {
                    // Do not release texture-table slots after draws have been
                    // recorded.  The top-of-frame drain runs before any new
                    // DrawInstance, so the runtime generation mismatch forces a
                    // safe one-frame retranslation before preserved state can
                    // sample the freed/recycled slot.
                    ParkForDestroy(g_pendingDestroys.textures, texIt->second.handle);
                }
                TextureKeyRemove(texIt->first);
                g_textureHandles.erase(texIt);
                ++result.orphanTexturesDestroyed;
            }
        }
    }

    return result;
}

namespace RemixRenderer {
namespace detail {

// ---------------------------------------------------------------------------
// Phase 1B: SubmitDrawable / ReleaseDrawable
// ---------------------------------------------------------------------------

// Backout helpers for a failed SubmitDrawable. They decrement refcounts only --
// they do NOT call DestroyTexture / DestroyMaterial even when the count reaches
// zero. Inline destruction here is what was driving the
// CreateTexture/DestroyTexture churn cycle: the resolver retries the same
// failing drawable on subsequent frames, so each retry would create-then-destroy
// the same handles, eventually corrupting dxvk-remix internal state and making
// every later DestroyTexture / DestroyMaterial throw 0xE06D7363. Leave orphans
// for the LRU sweep to collect naturally; the cost is a few stale entries
// living for ttlFrames, which the existing sweep cadence handles fine.
// Callers must hold g_renderStateMutex.
void DecrementTextureRefs(const std::unordered_set<uint64_t>& hashes) {
    for (uint64_t h : hashes) {
        auto it = g_textureHandles.find(h);
        if (it != g_textureHandles.end() && it->second.refCount > 0) {
            --it->second.refCount;
        }
    }
}

void DecrementMaterialRef(uint64_t matHash) {
    if (matHash == 0) return;
    auto it = g_materialCache.find(matHash);
    if (it != g_materialCache.end() && it->second.refCount > 0) {
        --it->second.refCount;
    }
}

// Drop a refCount on a g_meshCache entry. On zero we erase the entry and park
// the handle for deferred destruction on the Remix thread (see
// g_pendingDestroys) -- this runs on the game thread, where an inline
// DestroyMesh can invalidate a handle the frame in flight still references.
// Caller must hold g_renderStateMutex.
static void DecrementMeshCacheRef(const MeshCacheKey& key, uint64_t materialHash = 0) {
    auto it = g_meshCache.find(key);
    if (it == g_meshCache.end()) return;
    if (key.materialHash == kGeometryOnlyMaterialKey) {
        MatOverrideRelease(it->second, materialHash);
    }
    if (it->second.refCount > 0) --it->second.refCount;
    if (it->second.refCount != 0) return;
    if (key.materialHash == kGeometryOnlyMaterialKey && g_matOverrideMeshes > 0) {
        --g_matOverrideMeshes;
    }

    if (it->second.handle) {
        // RuntimeMeshHashOf normally makes handles unique per full cache key.
        // Keep a defensive alias check for the vanishingly unlikely 64-bit hash
        // collision: destroying one collision peer must not unregister another.
        bool aliased = false;
        for (const auto& [k, m] : g_meshCache) {
            if (&m != &it->second && m.handle == it->second.handle) {
                aliased = true;
                break;
            }
        }
        if (!aliased) {
            ParkForDestroy(g_pendingDestroys.meshes, it->second.handle);
        }
    }
    g_meshCache.erase(it);
}

// Locked core of ReleaseDrawable: drop the instance's mesh/material/texture
// cache refcounts (parking zero-refcount handles) and erase it from
// g_drawables. Caller must hold g_renderStateMutex. Shared by the queued
// release path and the in-place replacement inside a submit.
void ReleaseDrawableRefsLocked(uint64_t hash) {
    g_sentShapes.erase(hash);
    g_particleMeshData.erase(hash);
    g_windMeshData.erase(hash);
    g_falloffMeshData.erase(hash);
    auto it = g_drawables.find(hash);
    if (it == g_drawables.end()) return;

    DrawableInstance& inst = it->second;

    // Dirty-driven scene: a clean static member is drawn every frame by the
    // runtime's retained replay, but OnFrame no longer stamps it. Stamp its
    // material and textures now, as the per-frame write-back would have
    // done last frame, so an entry this release orphans ages from "just
    // drawn" like it always did (the sweeps only read lastDrawnFrame once
    // the refcount is zero).
    if (g_sceneModeActive && inst.inScene) {
        auto bIt = g_sceneBuckets.find(inst.sceneKey);
        if (bIt != g_sceneBuckets.end() && !SceneFullDynamic(bIt->second) &&
            bIt->second.hasRetained && (!SceneIsChunk(inst) || inst.chunkVisible)) {
            const uint64_t now = Diagnostics::CurrentFrameIndex();
            if (inst.materialHash != 0) {
                auto matIt = g_materialCache.find(inst.materialHash);
                if (matIt != g_materialCache.end()) {
                    matIt->second.lastDrawnFrame =
                        (std::max)(matIt->second.lastDrawnFrame, now);
                }
            }
            for (uint64_t texHash : inst.textureHashes) {
                auto texIt = g_textureHandles.find(texHash);
                if (texIt != g_textureHandles.end()) {
                    texIt->second.lastDrawnFrame =
                        (std::max)(texIt->second.lastDrawnFrame, now);
                }
            }
        }
    }
    SceneRemove(inst);

    // Drop our refCount on the cached mesh handle. DestroyMesh only fires when
    // the last drawable using this (content, material) bucket releases.
    // Keyed on meshCacheKey, NOT the meshHandle alias: OnFrame's guard paths
    // null member meshHandles after a caught DrawInstance fault, and gating
    // this decrement on the alias meant the cache entry's refCount never hit
    // zero -- the runtime mesh (geometry + BLAS VRAM) leaked for the rest of
    // the session, one whole working set per exception storm. Every drawable
    // that reaches g_drawables was inserted with both fields set; a fault-
    // nulled alias still holds its cache ref. (A default key would simply
    // miss in g_meshCache.)
    DecrementMeshCacheRef(inst.meshCacheKey, inst.materialHash);
    inst.meshHandle = nullptr;

    // Decrement material refcount; on zero, erase the entry and park the
    // handle for deferred destruction (see g_pendingDestroys -- this is the
    // game thread; an inline DestroyMaterial can invalidate a handle the
    // frame in flight still references). This is INDEPENDENT of the texture
    // decrement below — material and texture lifecycles are tracked
    // separately so shared resources are freed correctly.
    const auto dropMaterial = [](uint64_t materialHash) {
        if (materialHash == 0) return;
        auto matIt = g_materialCache.find(materialHash);
        if (matIt != g_materialCache.end()) {
            if (matIt->second.refCount > 0) matIt->second.refCount--;
            if (matIt->second.refCount == 0) {
                if (matIt->second.handle) {
                    ParkForDestroy(g_pendingDestroys.materials, matIt->second.handle);
                }
                g_materialCache.erase(matIt);
            }
        }
    };
    dropMaterial(inst.materialHash);
    for (uint64_t partMaterial : inst.partMaterialHashes) dropMaterial(partMaterial);

    // ALWAYS decrement this drawable's texture refcounts, independent of
    // material lifecycle. Each drawable holds its own reference to each
    // texture it uses (bumped in SubmitDrawable's texture-upload loop),
    // so we must release those refs here even if the material is still
    // alive (shared by another drawable). Nesting this inside the
    // refCount==0 block would leak one refcount per release that doesn't
    // destroy the material.
    for (uint64_t texHash : inst.textureHashes) {
        auto texIt = g_textureHandles.find(texHash);
        if (texIt != g_textureHandles.end()) {
            if (texIt->second.refCount > 0) texIt->second.refCount--;
            if (texIt->second.refCount == 0) {
                if (texIt->second.handle) {
                    ParkForDestroy(g_pendingDestroys.textures, texIt->second.handle);
                }
                TextureKeyRemove(texIt->first);
                g_textureHandles.erase(texIt);
            }
        }
    }

    g_drawables.erase(it);
}

}  // namespace detail
}  // namespace RemixRenderer

void RemixRenderer::ReleaseDrawable(uint64_t hash) {
    RESOLVE_STEP(ResolveTiming::kRelease, "ReleaseDrawable");
    // Drop bone tracking regardless of drawable presence (registration can
    // outlive a failed submit). Game-side state, applied immediately.
    SkinnedMeshes::OnDrawableReleased(hash);
    ProjectedDecals::NoteReleased(hash);

    // The refcount drop itself is queued, not applied inline, so it stays
    // ordered against any submit the caller issued for the same hash.
    SceneOp op;
    op.kind = SceneOp::Kind::Release;
    op.hash = hash;
    std::lock_guard<std::mutex> lock(g_sceneOpMutex);
    g_sceneOps.push_back(std::move(op));
}

void RemixRenderer::QueueDrawablePlacements(
        uint64_t hash, const float first[3][4],
        std::shared_ptr<const std::vector<std::array<float, 12>>> extras) {
    SceneOp op;
    op.kind = SceneOp::Kind::UpdatePlacements;
    op.hash = hash;
    memcpy(op.mesh.worldTransform, first, sizeof(op.mesh.worldTransform));
    op.mesh.extraInstances = std::move(extras);
    std::lock_guard<std::mutex> lock(g_sceneOpMutex);
    g_sceneOps.push_back(std::move(op));
}

void RemixRenderer::TakeFailedSubmits(std::vector<uint64_t>& out) {
    out.clear();
    std::lock_guard<std::mutex> lock(g_failedSubmitMutex);
    out.swap(g_failedSubmits);
}

void RemixRenderer::TakeFailedReplaces(std::vector<uint64_t>& out) {
    out.clear();
    std::lock_guard<std::mutex> lock(g_failedSubmitMutex);
    out.swap(g_failedReplaces);
}

void RemixRenderer::Shutdown() {
    std::lock_guard<PerfLog::TimedMutex> lock(g_renderStateMutex);

    remixapi_Interface* api = RemixAPI::GetInterface();

    // Retained draws name meshes by handle; unregister them before the mesh
    // cache below destroys those handles.
    if (const RemixAPI::RetainedApi* retained = RemixAPI::GetRetainedApi()) {
        std::vector<uint64_t> handles;
        handles.reserve(g_retained.size());
        for (const auto& kv : g_retained) handles.push_back(kv.second.handle);
        RemixCallGuarded("DestroyRetainedInstances(shutdown)", [&] {
            retained->destroyMany(handles.data(), (uint32_t)handles.size());
        });
    }
    g_retained.clear();
    g_retainedCandidates.clear();
    g_retainedDoomedCount = 0;

    g_sentShapes.clear();
    g_particleMeshData.clear();
    g_windMeshData.clear();
    g_falloffMeshData.clear();
    {
        std::lock_guard<PerfLog::TimedMutex> queueLock(g_movedShapesMutex);
        g_movedShapes.clear();
    }

    // Drop drawable entries first; their meshHandle members alias g_meshCache,
    // so we don't DestroyMesh here -- the cache loop below does that once per
    // unique handle.
    g_sceneBuckets.clear();
    g_sceneDynamic.clear();
    g_sceneDirty.clear();
    g_sceneHeldCount = 0;
    g_drawables.clear();

    // Handles parked for deferred destruction were already erased from the
    // caches, so the loops below won't see them -- destroy them here (same
    // guarded helper as the OnFrame drain: a parked handle is the class most
    // likely to throw, and an unguarded throw here would crash on exit).
    if (api) {
        DestroyParkedHandles(api, g_pendingDestroys);
    }
    g_pendingDestroys = {};
    g_hasPendingDestroys.store(false, std::memory_order_release);

    // Destroy all cached meshes, materials, and textures.
    if (api) {
        for (auto& [key, mref] : g_meshCache) {
            if (mref.handle) api->DestroyMesh(mref.handle);
        }
        g_meshCache.clear();
        g_matOverrideMeshes = g_matOverrideShared = g_matOverrideSaved = g_matOverrideDraws = 0;

        for (auto& [hash, matRef] : g_materialCache) {
            if (matRef.handle) api->DestroyMaterial(matRef.handle);
        }
        g_materialCache.clear();

        for (auto& [hash, texRef] : g_textureHandles) {
            if (texRef.handle) api->DestroyTexture(texRef.handle);
        }
        g_textureHandles.clear();
        for (auto& [hash, handle] : g_paletteTextures) {
            if (handle) api->DestroyTexture(handle);
        }
        g_paletteTextures.clear();
        for (auto& [hash, handle] : g_goboTextures) {
            if (handle) api->DestroyTexture(handle);
        }
        g_goboTextures.clear();
        {
            std::lock_guard<std::mutex> keysLock(g_textureKeysMutex);
            g_textureKeys.clear();
        }
    }

    if (api) {
        for (auto& [hash, rec] : g_lights) {
            if (rec.handle) api->DestroyLight(rec.handle);
        }
        g_lights.clear();
    }

    if (api && g_fallbackMesh) {
        api->DestroyMesh(g_fallbackMesh);
        g_fallbackMesh = nullptr;
    }
}

void RemixRenderer::QueueConfigVariable(const char* key, const char* value) {
    if (!key || !value) return;
    std::lock_guard<std::mutex> lock(g_configQueueMutex);
    g_pendingConfigVars[key] = value;
}

void RemixRenderer::QueueGameValue(const char* key, const char* value) {
    if (!key || !value) return;
    std::lock_guard<std::mutex> lock(g_configQueueMutex);
    g_pendingGameValues[key] = value;
}

void RemixRenderer::QueueCameraMedium(bool on, const float color[3], float distance) {
    std::lock_guard<std::mutex> lock(g_configQueueMutex);
    g_cameraMediumReq.pending  = true;
    g_cameraMediumReq.on       = on;
    g_cameraMediumReq.color[0] = color ? color[0] : 1.0f;
    g_cameraMediumReq.color[1] = color ? color[1] : 1.0f;
    g_cameraMediumReq.color[2] = color ? color[2] : 1.0f;
    g_cameraMediumReq.distance = distance;
}

void RemixRenderer::QueueLights(std::vector<ExtractedLight>&& lights) {
    std::lock_guard<std::mutex> lock(g_lightQueueMutex);
    g_lightSnapshot = std::move(lights);
    g_lightSnapshotPending = true;
    g_lightSnapshotPartial = false;
}

void RemixRenderer::QueueLightChanges(std::vector<ExtractedLight>&& lights) {
    std::lock_guard<std::mutex> lock(g_lightQueueMutex);
    if (!g_lightSnapshotPending) {
        g_lightSnapshot = std::move(lights);
        g_lightSnapshotPending = true;
        g_lightSnapshotPartial = true;
        return;
    }
    // The Remix thread has not taken the last ones yet: newer values replace them.
    std::unordered_map<uint64_t, size_t> waiting;
    waiting.reserve(g_lightSnapshot.size());
    for (size_t i = 0; i < g_lightSnapshot.size(); ++i) waiting.emplace(g_lightSnapshot[i].hash, i);
    for (ExtractedLight& light : lights) {
        const auto it = waiting.find(light.hash);
        if (it != waiting.end()) {
            g_lightSnapshot[it->second] = std::move(light);
        } else {
            g_lightSnapshot.push_back(std::move(light));
        }
    }
}

void RemixRenderer::QueueBoneTransforms(BoneSetBatch& bones) {
    std::lock_guard<PerfLog::TimedMutex> lock(g_boneQueueMutex);
    if (g_boneQueue.empty()) {
        // Common case: hand the batch over and take the queue's drained
        // (cleared, capacity-retaining) buffers back for the next Tick.
        g_boneQueue.clear();
        std::swap(g_boneQueue, bones);
    } else {
        // OnFrame hasn't drained the previous Tick's sets yet (Remix thread
        // running slower than the game thread): append. OnFrame applies the
        // items in order, so the newest set per drawable wins.
        const uint32_t base = (uint32_t)g_boneQueue.mats.size();
        g_boneQueue.mats.insert(g_boneQueue.mats.end(), bones.mats.begin(), bones.mats.end());
        for (BoneSetBatch::Item it : bones.items) {
            it.offset += base;
            g_boneQueue.items.push_back(it);
        }
    }
    bones.clear();
}

void RemixRenderer::QueueShapePositions(uint64_t hash, std::vector<float>&& xyz) {
    std::lock_guard<PerfLog::TimedMutex> lock(g_movedShapesMutex);
    g_movedShapes[hash] = std::move(xyz);
}

bool RemixRenderer::HasTextureHandle(uint64_t hash) {
    RESOLVE_STEP(ResolveTiming::kHandleCheck, "HasTextureHandle");
    std::lock_guard<std::mutex> lock(g_textureKeysMutex);
    return g_textureKeys.count(hash) != 0;
}
