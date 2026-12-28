// RemixRenderer, part 1 of 5: the per-frame scene submission (OnFrame) and
// its scene-op drain. Shared state and helpers live in the other parts;
// see remix_renderer_internal.h. Moved verbatim from remix_renderer.cpp.
#include "distortion_volumes.h"
#include "remix_renderer_internal.h"
#include "loading_menu_watch.h"  // GameFrameMenuOpen: no Remix render over videos
#include "foliage_wind_capture.h"  // [Foliage] WindAnimation / WindGrass
#include "foliage_wind_math.h"
#include "particle_upload_math.h"  // [Effects] CheapParticleUpdates
#include "particle_route.h"        // [Effects] RasterSmoke
#include "projected_decals.h"

namespace {
// [Foliage] wind, OnFrame (Remix thread): this frame's tree wind by drawable
// hash, the frame's game wind for grass, and the grass draws that carried it.
std::unordered_map<uint64_t, remixapi_InstanceInfoWindEXT> s_windFrame;
FoliageWind::GameWind s_grassWind;
bool s_grassWindValid = false;
uint64_t s_grassWindDraws = 0;
// [Effects] RasterSmoke, OnFrame (Remix thread): systems and quads drawn by the
// runtime's raster particle pass since the last [Effects] window line, and the
// batches it refused.
uint64_t s_rasterSystems = 0;
uint64_t s_rasterQuads = 0;
uint64_t s_rasterFails = 0;
// [Effects] SmokeInReflections: traced copies for secondary rays refreshed
// since the last window line, their quads, and those over the billboard limit.
uint64_t s_secondarySystems = 0;
uint64_t s_secondaryQuads = 0;
uint64_t s_secondaryOverBillboards = 0;
// [Effects] particle routes: traced systems and quads by why they stay traced
// (ParticleRoute::Reason; the last slot is a smoke-class system that fell back
// to tracing this frame: setting off, older runtime, texture or material not
// ready), and the widest traced quad as seen from the camera.
constexpr size_t kTracedSlots = (size_t)ParticleRoute::Reason::Count + 1;
uint64_t s_tracedSystemsBy[kTracedSlots] = {};
uint64_t s_tracedQuadsBy[kTracedSlots] = {};
float s_tracedWidestDeg = 0.0f, s_tracedWidestSize = 0.0f, s_tracedWidestDist = 0.0f;
uint64_t s_tracedWideQuads = 0;  // traced quads over 30 degrees wide
}

namespace RemixRenderer {
namespace detail {

// Remix thread, top of frame. Applies the game thread's queued submits and
// releases in issue order, bounded by the same MaxUploadMiBPerTick budget the
// producer side uses: a Remix frame can span several game ticks, so without a
// drain budget one frame could absorb every op the game queued across all of
// them and stall on the creates.
static void DrainSceneOps() {
    // Remix thread only; keeps its capacity across frames.
    static std::vector<SceneOp> s_batch;
    s_batch.clear();
    {
        std::lock_guard<std::mutex> lock(g_sceneOpMutex);
        s_batch.swap(g_sceneOps);
    }
    if (s_batch.empty()) return;

    const size_t budget = (size_t)g_config.maxUploadMiBPerTick * 1024u * 1024u;
    size_t spent = 0;
    size_t processed = 0;
    std::vector<uint64_t> failed;
    std::vector<uint64_t> failedReplaces;  // forced replace failed, live drawable kept

    // [Performance] SceneOpsBudgetMs: the byte cap does not bound time
    // (creates can block on CS back-pressure, texture replaces convert on
    // this thread). Checked before each op after the first, so one op
    // always runs and the queue keeps draining.
    using OpClock = std::chrono::steady_clock;
    const float timeBudgetMs = g_config.sceneOpsBudgetMs;
    const OpClock::time_point opStart = OpClock::now();
    auto overTimeBudget = [&]() {
        if (timeBudgetMs <= 0.0f) return false;
        const double ms = std::chrono::duration<double, std::milli>(OpClock::now() - opStart).count();
        return ms >= (double)timeBudgetMs;
    };

    for (; processed < s_batch.size(); ++processed) {
        if (processed > 0 && overTimeBudget()) break;
        SceneOp& op = s_batch[processed];
        if (op.kind == SceneOp::Kind::Release) {
            std::lock_guard<PerfLog::TimedMutex> lock(g_renderStateMutex);
            ReleaseDrawableRefsLocked(op.hash);
            continue;
        }
        if (op.kind == SceneOp::Kind::UpdatePlacements) {
            // New placements for a GPU-instanced drawable. The mesh, material
            // and bucket stay, so the bucket's retained registration is
            // re-described on the same handle and the runtime keeps the
            // instance and its BLAS.
            std::lock_guard<PerfLog::TimedMutex> lock(g_renderStateMutex);
            auto dIt = g_drawables.find(op.hash);
            if (dIt != g_drawables.end() && dIt->second.extraInstances) {
                DrawableInstance& inst = dIt->second;
                memcpy(inst.worldTransform, op.mesh.worldTransform, sizeof(inst.worldTransform));
                inst.extraInstances = std::move(op.mesh.extraInstances);
                if (inst.inScene) {
                    auto bIt = g_sceneBuckets.find(inst.sceneKey);
                    if (bIt != g_sceneBuckets.end()) SceneMarkDirty(bIt->second);
                }
            }
            continue;
        }
        if (op.kind == SceneOp::Kind::ReplaceTexture) {
            std::lock_guard<PerfLog::TimedMutex> lock(g_renderStateMutex);
            auto live = g_textureHandles.find(op.hash);
            if (live == g_textureHandles.end() || op.textures.empty()) {
                // Released (parked or destroyed) since: the next import
                // under this key takes the current resource anyway.
                BsExtraction::NoteInPlaceTextureResult(false, true, false);
            } else {
                ReplaceImportedTextureLocked(op.hash, live->second, *op.textures.front());
            }
            continue;
        }
        if (SubmitDrawableOnRemixThread(op.hash, op.mesh, op.textures)
                != RemixRenderer::SubmitStatus::kQueued) {
            // A forced replacement (material re-resolve) fails before it
            // touches the live drawable, which stays drawn with its old
            // material: reported apart, so the owner retries the rebuild
            // instead of re-driving a resolver for a drawable that exists.
            bool liveKept = false;
            if (op.mesh.forceReplace) {
                std::lock_guard<PerfLog::TimedMutex> lock(g_renderStateMutex);
                liveKept = g_drawables.count(op.hash) != 0;
            }
            (liveKept ? failedReplaces : failed).push_back(op.hash);
        }
        spent += op.bytes;
        if (budget != 0 && spent >= budget && processed + 1 < s_batch.size()) {
            ++processed;
            break;
        }
    }

    // [Culling] LodEngineResidency: a release is cheap (refcount drops and
    // parked handles) and is the engine having destroyed something, so it is
    // not left behind the creates the budget deferred -- that kept destroyed
    // geometry, LOD included, drawn for extra frames. Only a release with no
    // earlier deferred op for the same hash runs now; ordering against its
    // own submit is kept.
    if (processed < s_batch.size() && g_config.cullingLodEngineResidency) {
        static std::unordered_set<uint64_t> s_heldHashes;
        s_heldHashes.clear();
        size_t write = processed;
        for (size_t i = processed; i < s_batch.size(); ++i) {
            SceneOp& op = s_batch[i];
            if (op.kind == SceneOp::Kind::Release && s_heldHashes.count(op.hash) == 0) {
                std::lock_guard<PerfLog::TimedMutex> lock(g_renderStateMutex);
                ReleaseDrawableRefsLocked(op.hash);
                ++g_releasesHoistedWindow;
                continue;
            }
            if (op.kind != SceneOp::Kind::ReplaceTexture) s_heldHashes.insert(op.hash);
            if (write != i) s_batch[write] = std::move(op);
            ++write;
        }
        s_batch.resize(write);
    }

    if (processed < s_batch.size()) {
        // Time-budget deferrals, one line per ~300 frames at most.
        static uint64_t s_deferFrames = 0, s_lastDeferLogFrame = 0;
        ++s_deferFrames;
        const uint64_t nowFrame = Diagnostics::CurrentFrameIndex();
        if (nowFrame - s_lastDeferLogFrame >= 300) {
            s_lastDeferLogFrame = nowFrame;
            _MESSAGE("FO4RemixPlugin: [SceneOps] deferred %zu of %zu ops to the next frame "
                     "(%.1f ms, %.1f MiB this frame; %llu deferring frames so far)",
                     s_batch.size() - processed, s_batch.size(),
                     std::chrono::duration<double, std::milli>(OpClock::now() - opStart).count(),
                     spent / (1024.0 * 1024.0), (unsigned long long)s_deferFrames);
        }
        // Requeue the remainder at the FRONT. Ordering is the whole reason
        // these share a queue, so the deferred tail has to stay ahead of
        // whatever the game thread appended while this drain ran.
        std::lock_guard<std::mutex> lock(g_sceneOpMutex);
        g_sceneOps.insert(g_sceneOps.begin(),
                          std::make_move_iterator(s_batch.begin() + processed),
                          std::make_move_iterator(s_batch.end()));
    }

    if (!failed.empty() || !failedReplaces.empty()) {
        std::lock_guard<std::mutex> lock(g_failedSubmitMutex);
        g_failedSubmits.insert(g_failedSubmits.end(), failed.begin(), failed.end());
        g_failedReplaces.insert(g_failedReplaces.end(), failedReplaces.begin(),
                                failedReplaces.end());
    }
}

// [Diagnostics] BucketTransformDump: one batched record as submitted. For
// each member: its drawable key, flags, the source placement it holds
// (worldTransform, Remix-form row-major 3x4), the per-instance transform
// actually submitted, and base x submitted re-composed and compared with
// the source (maxErr; > 0.01 means the submitted placement is not the
// member's own). Caller holds g_renderStateMutex. Remix thread only.
static void DumpBatchedBucket(const DrawRecord& rec,
                              const std::vector<DrawableInstance*>& members) {
    const remixapi_Transform& B = rec.baseTransform;
    _MESSAGE("FO4RemixPlugin: [BucketDump] mesh=%p members=%zu instances=%zu cat=0x%X "
             "base=[%.3f %.3f %.3f %.1f | %.3f %.3f %.3f %.1f | %.3f %.3f %.3f %.1f]",
             (void*)rec.mesh, members.size(), rec.instanceTransforms.size(), rec.categoryFlags,
             B.matrix[0][0], B.matrix[0][1], B.matrix[0][2], B.matrix[0][3],
             B.matrix[1][0], B.matrix[1][1], B.matrix[1][2], B.matrix[1][3],
             B.matrix[2][0], B.matrix[2][1], B.matrix[2][2], B.matrix[2][3]);
    constexpr size_t kMaxMembers = 24;
    size_t bad = 0;
    for (size_t i = 0; i < members.size() && i < rec.instanceTransforms.size(); ++i) {
        const DrawableInstance* m = members[i];
        const remixapi_Transform& T = rec.instanceTransforms[i];
        float maxErr = 0.0f;
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 4; ++c) {
                float v = B.matrix[r][0] * T.matrix[0][c] + B.matrix[r][1] * T.matrix[1][c] +
                          B.matrix[r][2] * T.matrix[2][c] + (c == 3 ? B.matrix[r][3] : 0.0f);
                const float e = std::fabs(v - m->worldTransform[r][c]);
                if (e > maxErr) maxErr = e;
            }
        }
        // Viewmodel members are composed with the camera map on purpose.
        const bool mismatch = !m->isViewModel && maxErr > 0.01f;
        if (mismatch) ++bad;
        if (i >= kMaxMembers && !mismatch) continue;
        const float (*S)[4] = m->worldTransform;
        _MESSAGE("FO4RemixPlugin: [BucketDump]   #%zu key=0x%016llX composed=%d chunk=%d vm=%d "
                 "src=[%.3f %.3f %.3f %.1f | %.3f %.3f %.3f %.1f | %.3f %.3f %.3f %.1f] "
                 "sub=[%.3f %.3f %.3f %.1f | %.3f %.3f %.3f %.1f | %.3f %.3f %.3f %.1f] "
                 "maxErr=%.4f%s",
                 i, (unsigned long long)m->selfHash, m->composedTransform ? 1 : 0,
                 m->isLODChunk ? 1 : 0, m->isViewModel ? 1 : 0,
                 S[0][0], S[0][1], S[0][2], S[0][3], S[1][0], S[1][1], S[1][2], S[1][3],
                 S[2][0], S[2][1], S[2][2], S[2][3],
                 T.matrix[0][0], T.matrix[0][1], T.matrix[0][2], T.matrix[0][3],
                 T.matrix[1][0], T.matrix[1][1], T.matrix[1][2], T.matrix[1][3],
                 T.matrix[2][0], T.matrix[2][1], T.matrix[2][2], T.matrix[2][3],
                 maxErr, mismatch ? " MISMATCH" : "");
    }
    if (members.size() != rec.instanceTransforms.size()) ++bad;
    _MESSAGE("FO4RemixPlugin: [BucketDump] mesh=%p done: %zu mismatches%s", (void*)rec.mesh, bad,
             members.size() != rec.instanceTransforms.size() ? " (member/instance count differs)" : "");
}

// [Replacements] dev menu action "Log asset keys at the crosshair": the
// nearest object whose mesh bounds the view ray through the screen center
// enters (objects around the camera are skipped), and the light closest to
// that ray within 5 degrees. Logs their keys and names and copies the prim
// names to the clipboard. Remix thread.
static void PickAssetKeys(const CameraState& cam) {
    if (!cam.valid) {
        _MESSAGE("FO4RemixPlugin: [AssetKey] pick: no camera");
        return;
    }
    const float* o = cam.position;
    const float* d = cam.forward;
    constexpr float kMaxDistance = 65536.0f;
    float bestT = kMaxDistance;
    uint64_t pickedDrawable = 0, meshKey = 0, matKey = 0;
    uint64_t lightHash = 0, lightKey = 0;
    float lightDist = 0.0f;
    {
        std::lock_guard<PerfLog::TimedMutex> lock(g_renderStateMutex);
        const DrawableInstance* best = nullptr;
        for (const auto& [h, inst] : g_drawables) {
            if (!inst.hasBounds || inst.isLODChunk || inst.isWater || inst.isViewModel) continue;
            const float (*m)[4] = inst.worldTransform;
            const float a = m[0][0], b = m[0][1], c = m[0][2];
            const float dd = m[1][0], e = m[1][1], f = m[1][2];
            const float g = m[2][0], hh = m[2][1], i = m[2][2];
            const float c00 = e * i - f * hh, c01 = -(dd * i - f * g), c02 = dd * hh - e * g;
            const float det = a * c00 + b * c01 + c * c02;
            if (!(std::fabs(det) > 1e-12f)) continue;
            const float inv[3][3] = {
                { c00 / det, -(b * i - c * hh) / det, (b * f - c * e) / det },
                { c01 / det, (a * i - c * g) / det, -(a * f - c * dd) / det },
                { c02 / det, -(a * hh - b * g) / det, (a * e - b * dd) / det } };
            const float po[3] = { o[0] - m[0][3], o[1] - m[1][3], o[2] - m[2][3] };
            float lo[3], ld[3];
            for (int r = 0; r < 3; ++r) {
                lo[r] = inv[r][0] * po[0] + inv[r][1] * po[1] + inv[r][2] * po[2];
                ld[r] = inv[r][0] * d[0] + inv[r][1] * d[1] + inv[r][2] * d[2];
            }
            bool inside = true, miss = false;
            float tmin = -1e30f, tmax = 1e30f;
            for (int k = 0; k < 3 && !miss; ++k) {
                const float lo_k = lo[k], mn = inst.boundMin[k], mx = inst.boundMax[k];
                if (lo_k < mn || lo_k > mx) inside = false;
                if (std::fabs(ld[k]) < 1e-12f) {
                    if (lo_k < mn || lo_k > mx) miss = true;
                    continue;
                }
                float t1 = (mn - lo_k) / ld[k], t2 = (mx - lo_k) / ld[k];
                if (t1 > t2) std::swap(t1, t2);
                tmin = (std::max)(tmin, t1);
                tmax = (std::min)(tmax, t2);
                if (tmax < tmin) miss = true;
            }
            if (miss || inside || tmax < 0.0f || !(tmin > 0.0f) || tmin >= bestT) continue;
            bestT = tmin;
            best = &inst;
            pickedDrawable = h;
        }
        if (best) {
            auto mit = g_meshCache.find(best->meshCacheKey);
            if (mit != g_meshCache.end()) meshKey = mit->second.assetKey;
            auto cit = g_materialCache.find(best->materialHash);
            if (cit != g_materialCache.end()) matKey = cit->second.assetKey;
        }
        const float kMinCos = 0.99619f;  // 5 degrees
        float bestCos = kMinCos;
        for (const auto& [lhash, rec] : g_lights) {
            const float v[3] = { rec.position[0] - o[0], rec.position[1] - o[1], rec.position[2] - o[2] };
            const float len = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
            if (!(len > 1.0f) || len > 8192.0f) continue;
            const float cosA = (v[0] * d[0] + v[1] * d[1] + v[2] * d[2]) / len;
            if (cosA <= bestCos) continue;
            bestCos = cosA;
            lightHash = lhash;
            lightKey = rec.assetKey;
            lightDist = len;
        }
    }
    std::string clip;
    char buf[64];
    if (pickedDrawable) {
        const std::string meshName = meshKey ? AssetKeys::NameOf(meshKey) : std::string();
        const std::string matName = matKey ? AssetKeys::NameOf(matKey) : std::string();
        _MESSAGE("FO4RemixPlugin: [AssetKey] pick: object at %.0f units (drawable 0x%llX): "
                 "mesh_%016llX \"%s\", mat_%016llX \"%s\"%s",
                 bestT, (unsigned long long)pickedDrawable, (unsigned long long)meshKey, meshName.c_str(),
                 (unsigned long long)matKey, matName.c_str(),
                 meshKey && matKey ? "" : " (0 = no stable key; that asset uses its hash)");
        if (meshKey) { sprintf_s(buf, "mesh_%016llX\n", (unsigned long long)meshKey); clip += buf; }
        if (matKey) { sprintf_s(buf, "mat_%016llX\n", (unsigned long long)matKey); clip += buf; }
    } else {
        _MESSAGE("FO4RemixPlugin: [AssetKey] pick: no object at the screen center");
    }
    if (lightHash) {
        const std::string lightName = lightKey ? AssetKeys::NameOf(lightKey) : std::string();
        _MESSAGE("FO4RemixPlugin: [AssetKey] pick: light at %.0f units: light_%016llX \"%s\" (hash light_%016llX)",
                 lightDist, (unsigned long long)lightKey, lightName.c_str(), (unsigned long long)lightHash);
        sprintf_s(buf, "light_%016llX\n", (unsigned long long)(lightKey ? lightKey : lightHash));
        clip += buf;
    }
    if (!clip.empty()) {
        const bool copied = AssetKeys::CopyToClipboard(clip);
        _MESSAGE("FO4RemixPlugin: [AssetKey] pick: prim names %s", copied ? "copied to the clipboard"
                                                                          : "not copied (clipboard busy)");
    }
}

// [Effects] RasterSmoke: draws one system's live quads in the runtime's raster
// particle pass this frame, and keeps the drawable, its material and textures
// from the stale sweeps as a drawn instance would. Remix thread, under
// g_renderStateMutex.
static bool DrawRasterParticles(DrawableInstance& inst, ParticleMeshData& pm, uint64_t currentFrame) {
    auto tIt = g_textureHandles.find(pm.textureHash);
    if (tIt == g_textureHandles.end() || !tIt->second.handle || pm.rasterVertices.empty()) return false;

    // A fading effect property scales the opacity, as the material's live alpha does when traced.
    const remixapi_ParticleVertex* vertices = pm.rasterVertices.data();
    static std::vector<remixapi_ParticleVertex> s_faded;
    if (inst.liveAlphaValid && inst.liveAlphaScale < 255) {
        s_faded = pm.rasterVertices;
        for (remixapi_ParticleVertex& v : s_faded) {
            const uint32_t a = ((v.color >> 24) * inst.liveAlphaScale + 127u) / 255u;
            v.color = (v.color & 0x00FFFFFFu) | (a << 24);
        }
        vertices = s_faded.data();
    }

    remixapi_ParticleBatchInfo info = {};
    info.sType = REMIXAPI_STRUCT_TYPE_PARTICLE_BATCH_INFO;
    info.vertices = vertices;
    info.quadCount = (uint32_t)(pm.rasterVertices.size() / 4);
    info.blendMode = REMIXAPI_PARTICLE_BLEND_ALPHA;
    info.flags = (pm.wrapU ? 0u : REMIXAPI_PARTICLE_BATCH_FLAG_CLAMP_U) |
                 (pm.wrapV ? 0u : REMIXAPI_PARTICLE_BATCH_FLAG_CLAMP_V);
    // [Effects] SmokeInReflections: the traced copy shows behind mirrors,
    // glass and water, so the batch is hidden there (only where the runtime
    // knows the surface's distance).
    if (pm.secondary) info.flags |= REMIXAPI_PARTICLE_BATCH_FLAG_HIDE_BEHIND_PSR;
    // A made albedo (palette lookup, bands) is sampled under its made hash.
    info.texture = pm.rasterMapped ? pm.rasterTexture : (uint64_t)tIt->second.handle;
    remixapi_Transform base = {};
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 4; ++c) base.matrix[r][c] = inst.worldTransform[r][c];
    }
    remixapi_Transform out = {};
    g_out.Affine(base, out, true);
    memcpy(info.transform, out.matrix, sizeof(info.transform));
    info.softDistance = (g_config.effectsSoftDepth && inst.softDepth > 0.0f ? inst.softDepth
                                                                            : ParticleRoute::kSoftDistance) * g_out.s;
    info.skyLight = pm.skyLit ? 1.0f : 0.0f;
    bool drawn = false;
    RemixCallGuarded("DrawParticleBatch", [&] { drawn = RemixAPI::DrawParticleBatch(info); });

    inst.lastDrawnFrame = currentFrame;
    if (inst.materialHash != 0) {
        auto matIt = g_materialCache.find(inst.materialHash);
        if (matIt != g_materialCache.end()) matIt->second.lastDrawnFrame = currentFrame;
    }
    for (uint64_t texHash : inst.textureHashes) {
        auto texIt = g_textureHandles.find(texHash);
        if (texIt != g_textureHandles.end()) texIt->second.lastDrawnFrame = currentFrame;
    }
    return drawn;
}

}  // namespace detail
}  // namespace RemixRenderer

// ---------------------------------------------------------------------------
// Per-frame rendering
// ---------------------------------------------------------------------------
void RemixRenderer::OnFrame(const CameraState& cam,
                            const OverlayData& overlay, void* nativeTarget) {
    FO4_TRACY_SCOPE("OnFrame");
    MeshOverride::OnFrame();  // [Foliage] summary log every 600 frames
    AssetKeys::OnFrame();     // [AssetKey] summary log every 600 frames
    if (AssetKeys::TakePickRequest()) detail::PickAssetKeys(cam);
    // Per-phase CPU timing, reported through the every-300-frame status log.
    // ~10 steady_clock reads per frame -- negligible. Static accumulators are
    // safe: OnFrame runs only on the Remix thread.
    using PerfClock = std::chrono::steady_clock;
    auto nsSince = [](PerfClock::time_point t0, PerfClock::time_point t1) {
        return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count();
    };
    static uint64_t s_accLockWaitNs = 0, s_accSnapNs = 0, s_accBucketNs = 0,
                    s_accDrawNs = 0, s_accPresentNs = 0, s_accTotalNs = 0;
    // Window maxima (2026-07-18, BetaRT perf-window pattern): the avg hides
    // single-frame stalls entirely -- a 300ms lock convoy inside a 300-frame
    // window moves the average by 1ms. Max columns are what catch them.
    static uint64_t s_maxLockWaitNs = 0, s_maxPresentNs = 0, s_maxTotalNs = 0;
    static SemanticCapture::PerfCounters s_lastGameCounters = {};
    const PerfClock::time_point tEnter = PerfClock::now();

    // No Remix-API mutex here any more. It existed to serialize game-thread
    // option-registry writes against this thread's draws, but the only
    // function that took it besides OnFrame was SetConfigVariable, which had
    // no callers -- every real game-thread writer already went through
    // QueueConfigVariable. Meanwhile it did NOT cover the caller that
    // mattered: SubmitDrawable's api->Create* ran on the game thread without
    // it. Now that handle creation is queued too (DrainSceneOps below), this
    // thread is the only Remix API caller in the process, so a frame-long
    // ~95%-duty-cycle mutex bought nothing and starved anyone who touched it.
    // Remaining lock order: g_drawableMutex (SnapshotActiveDrawables) ->
    // g_renderStateMutex (bucket build). Never acquire in reverse.
    const PerfClock::time_point tLocked = PerfClock::now();
    remixapi_Interface* api = RemixAPI::GetInterface();
    if (!api) return;

    // Destroy handles parked by game-thread release paths. This is the one
    // point where a destroy provably cannot overlap a frame in flight: the
    // previous Present has returned (same thread) and no draw of the new
    // frame has been recorded yet.
    // g_renderStateMutex is held ACROSS the destroy calls, not just a swap:
    // handles are hash-valued, so a submit re-creating identical content
    // between a swap-out and the destroy would produce the same handle value
    // and the destroy would unregister the live resource. Under the mutex the
    // drain either runs before the submit (whose CancelParkedHandle pulls the
    // handle back out) or after it (whose create re-registers cleanly). The
    // runtime's Destroy* only queues a CS command under its own lock -- no GPU
    // wait -- so the hold is short.
    //
    // Drained on a CADENCE, not every frame (2026-07-10): each DestroyTexture
    // bumps the runtime's texture-cache generation (the preserve-path fix for
    // the stale-albedo-slot corruption), which sends the NEXT frame's draws
    // down the dynamic path. A steady destroy trickle (TextureUpgradeOnApproach
    // while moving) would keep the ~93-95% preserve win suppressed every
    // frame; batching destroys to every kDestroyDrainPeriodFrames confines the
    // re-translation cost to one frame per period. Longer parking is free --
    // the handles are already erased from the plugin caches -- and it widens
    // the CancelParkedHandle rescue window (re-created content avoids its
    // destroy+re-upload entirely). That rationale is a performance one and
    // still holds, so the cadence stays.
    //
    // What is gone (2026-09-22) is [Performance] DeferHandleDestroyToLoad,
    // which held parked handles until a load screen. Its motivation was
    // purely safety: both sessions that died on an AV inside api->CreateMesh
    // (07-10, 07-11) featured TexUpgrade churn with interleaved destroys, and
    // a create-vs-CS-side-destruction race inside the runtime was the
    // suspect. That race needed creates and destroys on different threads.
    // Creates are queued onto this thread now (DrainSceneOps), so both run
    // here, in order, at this one point -- the race cannot form, and the
    // deferral was costing hundreds of MB of parked VRAM on a long no-load
    // wander (the ratchet that shut the resolve gate for the rest of a
    // session). The emergency valve and the PreLoadGame drain request went
    // with it: a 30-frame cadence never backs up far enough to need either.
    constexpr uint64_t kDestroyDrainPeriodFrames = 30;
    static uint64_t s_lastDrainFrame = 0;
    const uint64_t drainNow = Diagnostics::CurrentFrameIndex();
    if (g_hasPendingDestroys.load(std::memory_order_acquire)) {
        if (drainNow - s_lastDrainFrame >= kDestroyDrainPeriodFrames) {
            g_hasPendingDestroys.store(false, std::memory_order_release);
            s_lastDrainFrame = drainNow;
            std::lock_guard<PerfLog::TimedMutex> rsLock(g_renderStateMutex);
            // Registrations waiting for their batched destroy go first: a
            // parked mesh may be the one they draw.
            FlushDoomedRetained(RemixAPI::GetRetainedApi(), "DestroyRetainedInstances(doomed,drain)");
            DestroyParkedHandles(api, g_pendingDestroys);
            g_pendingDestroyCount.store(0, std::memory_order_relaxed);
            g_pendingDestroys.meshes.clear();
            g_pendingDestroys.materials.clear();
            g_pendingDestroys.textures.clear();
        }
    }

    // Create handles for drawables the game thread queued, and apply its
    // queued releases, in issue order. Placed after the destroy drains so a
    // handle destroyed this frame is not immediately re-created from a stale
    // op, and before the snapshot build so this frame draws what just landed.
    DrainSceneOps();

    // Apply config writes queued by game-thread callers (weather bridge et
    // al). Swap the map out under the queue mutex so the Remix API calls run
    // without it -- QueueConfigVariable on the game thread only ever waits
    // for the swap, never for the API.
    {
        std::unordered_map<std::string, std::string> pending;
        std::unordered_map<std::string, std::string> pendingGameValues;
        {
            std::lock_guard<std::mutex> qlock(g_configQueueMutex);
            pending.swap(g_pendingConfigVars);
            pendingGameValues.swap(g_pendingGameValues);
        }
        for (const auto& kv : pendingGameValues) {
            remixapi_ErrorCode gvErr = REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
            if (api->SetGameValue) {
                RemixCallGuarded("SetGameValue", [&] {
                    gvErr = api->SetGameValue(kv.first.c_str(), kv.second.c_str());
                });
            }
            if (gvErr != REMIXAPI_ERROR_CODE_SUCCESS) {
                std::lock_guard<std::mutex> qlock(g_configQueueMutex);
                if (g_configFailedKeys.insert(kv.first).second) {
                    _MESSAGE("FO4RemixPlugin: [ConfigQueue] SetGameValue failed for key '%s' "
                             "(runtime without the game-state store?)", kv.first.c_str());
                }
            }
        }
        for (const auto& kv : pending) {
            const std::string& key = kv.first;
            const std::string& value = kv.second;
            // Guarded like every other frame-path call into d3d9.dll: an
            // SEH fault in the runtime's option-registry write would skip
            // the thread-level C++ backstop entirely (/EHsc catch(...)
            // doesn't see hardware exceptions) and kill the process with no
            // [RemixGuard] breadcrumb.
            remixapi_ErrorCode cfgErr = REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
            if (api->SetConfigVariable) {
                RemixCallGuarded("SetConfigVariable", [&] {
                    cfgErr = api->SetConfigVariable(key.c_str(), value.c_str());
                });
            }
            if (cfgErr != REMIXAPI_ERROR_CODE_SUCCESS) {
                std::lock_guard<std::mutex> qlock(g_configQueueMutex);
                if (g_configFailedKeys.insert(key).second) {
                    _MESSAGE("FO4RemixPlugin: [ConfigQueue] SetConfigVariable failed for "
                             "key '%s' = '%s' (key not registered in Remix fork?)",
                             key.c_str(), value.c_str());
                }
            }
        }
    }

    // [Output] origin + scale for this frame, before anything world-space is
    // sent. The runtime is told the render origin (render position + origin =
    // world position, output units) right before the camera:
    // remixapi_SetupCamera reads it on this thread, so it reaches the command
    // stream in order with this frame's camera and draws.
    UpdateOutputSpace(cam);
    // [Output] ScaleEnabled: world-unit runtime options, once per session
    // (applied from the next frame's config drain).
    if (g_config.outputScaleEnabled) {
        static bool s_scaledConfigQueued = false;
        if (!s_scaledConfigQueued) {
            s_scaledConfigQueued = true;
            char buf[64];
            if (g_config.outputSetSceneScale) {
                // rtx.sceneScale = render units per cm; FO4 has 0.7 units/cm.
                snprintf(buf, sizeof(buf), "%.6g", 0.7 * g_out.s);
                QueueConfigVariable("rtx.sceneScale", buf);
                _MESSAGE("FO4RemixPlugin: [Output] rtx.sceneScale = %s", buf);
            }
            std::string list = g_config.outputScaledConfigVars;
            size_t pos = 0;
            while (pos < list.size()) {
                size_t comma = list.find(',', pos);
                if (comma == std::string::npos) comma = list.size();
                const std::string item = list.substr(pos, comma - pos);
                pos = comma + 1;
                const size_t eq = item.find('=');
                if (eq == std::string::npos) continue;
                std::string key = item.substr(0, eq);
                key.erase(0, key.find_first_not_of(" 	"));
                key.erase(key.find_last_not_of(" 	") + 1);
                const double v = atof(item.c_str() + eq + 1);
                if (key.empty()) continue;
                snprintf(buf, sizeof(buf), "%.6g", v * g_out.s);
                QueueConfigVariable(key.c_str(), buf);
                _MESSAGE("FO4RemixPlugin: [Output] %s = %s (%.6g FO4 units)", key.c_str(), buf, v);
            }
        }
    }
    {
        static bool s_originEnableQueued = false;
        if (!s_originEnableQueued) {
            s_originEnableQueued = true;
            QueueConfigVariable("rtx.worldOrigin.enable", "True");
        }
        static float s_publishedOrigin[3] = { 0.0f, 0.0f, 0.0f };
        static bool s_originPublished = false;
        float oo[3];
        g_out.OriginOut(oo);
        if (g_out.originValid && api->SetGameValue &&
            (!s_originPublished || memcmp(oo, s_publishedOrigin, sizeof(oo)) != 0)) {
            static const char* const kKeys[3] = {
                "__mcrtx.world_origin.x", "__mcrtx.world_origin.y", "__mcrtx.world_origin.z" };
            for (int k = 0; k < 3; ++k) {
                // The same float DrawRetainedInstances carries, printed exactly.
                char buf[48];
                snprintf(buf, sizeof(buf), "%.17g", (double)oo[k]);
                RemixCallGuarded("SetGameValue(world_origin)", [&] {
                    api->SetGameValue(kKeys[k], buf);
                });
            }
            memcpy(s_publishedOrigin, oo, sizeof(oo));
            s_originPublished = true;
        }
    }

    // [Water] surface height (rtx.underwater.surfaceHeight) in render space:
    // the water resolver reports it in FO4 units, and it is pushed again
    // whenever it or the origin moves.
    {
        static double s_pushedSurfaceHeight = 0.0;
        static bool s_surfaceHeightPushed = false;
        float height = 0.0f;
        if (g_out.originValid && TakeWaterSurfaceHeight(height)) {
            const double render = (double)height * g_out.s - g_out.oOut[2];
            if (!s_surfaceHeightPushed || render != s_pushedSurfaceHeight) {
                char buf[32];
                snprintf(buf, sizeof(buf), "%.2f", render);
                QueueConfigVariable("rtx.underwater.surfaceHeight", buf);
                s_pushedSurfaceHeight = render;
                s_surfaceHeightPushed = true;
            }
        }
    }

    // Lightning: with [Weather] on the game decides when the sky flashes, so
    // the runtime's random strikes stop from the start, and each strike the
    // game flashed flashes the runtime's sky.
    {
        static bool s_fromGameSent = false;
        if (!s_fromGameSent && g_config.weatherEnabled && api->SetGameValue) {
            s_fromGameSent = true;
            RemixCallGuarded("SetGameValue(lightningFromGame)", [&] {
                api->SetGameValue("__sky.lightningFromGame", "1");
            });
        }
        static uint64_t s_strikes = 0;
        float pos[3];
        bool hasPos = false;
        if (api->SetGameValue && TakeLightningStrike(pos, &hasPos)) {
            char buf[96];
            if (hasPos && g_out.originValid) {
                float out[3];
                g_out.Point(pos, out);
                snprintf(buf, sizeof(buf), "%llu %.1f %.1f %.1f",
                         (unsigned long long)++s_strikes, out[0], out[1], out[2]);
            } else {
                snprintf(buf, sizeof(buf), "%llu", (unsigned long long)++s_strikes);
            }
            RemixCallGuarded("SetGameValue(lightning)", [&] {
                api->SetGameValue("__sky.lightningStrike", buf);
            });
            if (s_strikes <= 16 || (s_strikes % 50) == 0) {
                _MESSAGE("FO4RemixPlugin: [Lightning] game strike #%llu -> __sky.lightningStrike \"%s\"",
                         (unsigned long long)s_strikes, buf);
            }
        }
    }

    // [Water] UnderwaterMedium: apply a queued camera-medium change. The
    // material is texture-less (translucent, IOR 1.333, the requested
    // transmittance); handles are hash-valued, so the hash folds the
    // parameters and identical settings map to the same handle. The runtime
    // copies the material data into its camera-medium state, so the previous
    // material can go as soon as the new one is set (this is the top of the
    // frame: no draw references either).
    {
        CameraMediumRequest req;
        {
            std::lock_guard<std::mutex> qlock(g_configQueueMutex);
            req = g_cameraMediumReq;
            g_cameraMediumReq.pending = false;
        }
        static remixapi_MaterialHandle s_mediumMat = nullptr;
        static uint64_t s_mediumHash = 0;
        static bool s_warnedNoApi = false;
        if (req.pending && !api->SetCameraMediumMaterial) {
            if (!s_warnedNoApi) {
                s_warnedNoApi = true;
                _MESSAGE("FO4RemixPlugin: [Water] underwater medium: runtime has no "
                         "SetCameraMediumMaterial -- ignored");
            }
        } else if (req.pending) {
            remixapi_MaterialHandle want = nullptr;
            remixapi_MaterialHandle old  = nullptr;
            if (req.on) {
                uint64_t h = 0x57A7E9AD3D1C0DE5ULL;
                const float vals[4] = { req.color[0], req.color[1], req.color[2], req.distance };
                for (float v : vals) {
                    uint32_t bits;
                    memcpy(&bits, &v, 4);
                    h = (h ^ bits) * 0x100000001B3ULL;
                }
                if (s_mediumMat && h == s_mediumHash) {
                    want = s_mediumMat;
                } else {
                    remixapi_MaterialInfoTranslucentEXT tr = {};
                    tr.sType                            = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_TRANSLUCENT_EXT;
                    tr.transmittanceTexture             = nullptr;
                    tr.refractiveIndex                  = 1.333f;
                    tr.transmittanceColor               = { req.color[0], req.color[1], req.color[2] };
                    tr.transmittanceMeasurementDistance = req.distance;
                    tr.thinWallThickness_hasvalue       = 0;
                    tr.useDiffuseLayer                  = 0;
                    remixapi_MaterialInfo mi = {};
                    mi.sType          = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
                    mi.pNext          = &tr;
                    mi.hash           = h;
                    mi.spriteSheetRow = 1;
                    mi.spriteSheetCol = 1;
                    mi.filterMode     = 1;
                    mi.wrapModeU      = 1;
                    mi.wrapModeV      = 1;
                    remixapi_MaterialHandle created = nullptr;
                    remixapi_ErrorCode err = REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
                    RemixCallGuarded("CreateMaterial(underwater)", [&] {
                        err = api->CreateMaterial(&mi, &created);
                    });
                    if (err == REMIXAPI_ERROR_CODE_SUCCESS && created) {
                        want = created;
                    } else {
                        _MESSAGE("FO4RemixPlugin: [Water] underwater medium material failed (%d)",
                                 (int)err);
                    }
                }
                if (want && want != s_mediumMat) {
                    old = s_mediumMat;  // dropped once the new one is set
                    s_mediumMat  = want;
                    s_mediumHash = h;
                }
            }
            if (!req.on || want) {
                remixapi_CameraMediumInfo ci = {};
                ci.sType  = REMIXAPI_STRUCT_TYPE_CAMERA_MEDIUM_INFO;
                ci.medium = req.on ? want : nullptr;
                remixapi_ErrorCode err = REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
                RemixCallGuarded("SetCameraMediumMaterial", [&] {
                    err = api->SetCameraMediumMaterial(&ci);
                });
                static std::atomic<int> s_logs{0};
                if (s_logs.fetch_add(1, std::memory_order_relaxed) < 32) {
                    _MESSAGE("FO4RemixPlugin: [Water] underwater medium %s (colour %.2f,%.2f,%.2f "
                             "distance %.1f) -> %d",
                             req.on ? "SET" : "CLEARED", req.color[0], req.color[1], req.color[2],
                             req.distance, (int)err);
                }
            }
            if (old) {
                RemixCallGuarded("DestroyMaterial(underwater)", [&] { api->DestroyMaterial(old); });
            }
        }
    }

    // Camera setup
    g_out.camValid = false;
    remixapi_CameraInfoParameterizedEXT camParams = {};
    camParams.sType = REMIXAPI_STRUCT_TYPE_CAMERA_INFO_PARAMETERIZED_EXT;

    if (cam.valid) {
        // [Output]: position rebased + scaled, near/far scaled. Directions
        // are unit vectors and FOV/aspect are unitless.
        float camOut[3];
        g_out.Point(cam.position, camOut);
        camParams.position    = { camOut[0], camOut[1], camOut[2] };
        memcpy(g_out.camOut, camOut, sizeof(camOut));
        g_out.camValid = true;
        camParams.forward     = { cam.forward[0],  cam.forward[1],  cam.forward[2] };
        camParams.up          = { cam.up[0],       cam.up[1],       cam.up[2] };
        camParams.right       = { cam.right[0],    cam.right[1],    cam.right[2] };
        camParams.fovYInDegrees = cam.fovY;
        camParams.aspect      = cam.aspectRatio;
        camParams.nearPlane   = (std::max)(cam.nearPlane, g_config.outputMinNearPlane) * g_out.s;
        camParams.farPlane    = cam.farPlane * g_out.s;
    } else {
        camParams.position      = { 0.0f, 0.0f, 0.0f };
        camParams.forward       = { 0.0f, 0.0f, 1.0f };
        camParams.up            = { 0.0f, 1.0f, 0.0f };
        camParams.right         = { 1.0f, 0.0f, 0.0f };
        camParams.fovYInDegrees = 75.0f;
        camParams.aspect        = 1280.0f / 720.0f;
        camParams.nearPlane     = 0.1f;
        camParams.farPlane      = 1000.0f;
    }

    // The first camera after the raster view ([Window] RasterToggleHotkey)
    // restarts temporal history: the denoisers and upscaler last saw the
    // frame from before the switch.
    remixapi_CameraInfoFrameEventsEXT camEvents = {};
    camEvents.sType = REMIXAPI_STRUCT_TYPE_CAMERA_INFO_FRAME_EVENTS_EXT;
    if (cam.valid && WindowManager::ConsumeHistoryReset()) {
        camEvents.flags = REMIXAPI_CAMERA_FRAME_EVENT_HISTORY_INVALID;
        camParams.pNext = &camEvents;
    }

    remixapi_CameraInfo camInfo = {};
    camInfo.sType = REMIXAPI_STRUCT_TYPE_CAMERA_INFO;
    camInfo.pNext = &camParams;
    camInfo.type = REMIXAPI_CAMERA_TYPE_WORLD;
    RemixCallGuarded("SetupCamera", [&] { api->SetupCamera(&camInfo); });
    if (cam.valid && g_config.effectsDistortion) {
        RemixCallGuarded("SetDistortionVolumes", [&] {
            DistortionVolumes::Push(api, cam.position, g_out.s, Diagnostics::CurrentFrameIndex());
        });
    }

    // View-model camera (2026-07-18, BetaRT recipe): same pose, 1st-person
    // FOV, small near plane. The runtime renders VIEW_MODEL-categorized
    // instances with this camera, decoupling the arms/weapon from world-FOV
    // changes (ADS zoom, FOV mods). Submitted every frame like the world
    // camera; cheap (one struct copy + one guarded call).
    if (g_config.viewModelEnabled && g_config.viewModelSeparateCamera && cam.valid) {
        remixapi_CameraInfoParameterizedEXT vmParams = camParams;
        vmParams.pNext = nullptr;  // frame events belong to the world camera
        vmParams.fovYInDegrees = g_config.viewModelFovOverride > 0.0f
            ? g_config.viewModelFovOverride
            : (cam.fov1stY > 0.0f ? cam.fov1stY : camParams.fovYInDegrees);
        vmParams.nearPlane = (std::min)(camParams.nearPlane, 1.0f * g_out.s);
        if (vmParams.farPlane <= vmParams.nearPlane) {
            vmParams.farPlane = vmParams.nearPlane + 1024.0f * g_out.s;
        }
        remixapi_CameraInfo vmInfo = {};
        vmInfo.sType = REMIXAPI_STRUCT_TYPE_CAMERA_INFO;
        vmInfo.pNext = &vmParams;
        vmInfo.type = REMIXAPI_CAMERA_TYPE_VIEW_MODEL;
        RemixCallGuarded("SetupCamera(viewModel)", [&] { api->SetupCamera(&vmInfo); });

        // Master switch for the runtime's view-model machinery (2026-07-18):
        // rtx.viewModel.enable defaults FALSE and createViewModelInstances
        // early-outs without it -- the whole external VM path (the camera
        // above + the category tag at draw time) shipped silently inert.
        // Queued once per session; also persisted in the game-dir rtx.conf,
        // but this survives a runtime-side settings rewrite dropping the
        // line. Drained later this frame on this thread under the API mutex.
        if (g_config.viewModelCategoryTag) {
            static bool s_vmEnableQueued = false;
            if (!s_vmEnableQueued) {
                s_vmEnableQueued = true;
                QueueConfigVariable("rtx.viewModel.enable", "True");
            }
        }
    }

    // [Skin] SeamFix (2026-09-26): FO4 splits a character's skin over several
    // materials (FaceGen head, body, hands), and stock Remix drops every SSS
    // sample that lands on a different material -> dark seams at the neck and
    // wrists. The fo4/skin-sss runtime option accepts any diffusion-profile
    // hit. Forced on only while skin SSS is on, and put back to False only if
    // this code turned it on, so an rtx.conf value is left alone otherwise.
    // Applies live. An older runtime ignores the unknown key.
    {
        static bool s_skinSeamForced = false;
        const bool want = g_config.skinEnabled && g_config.skinSeamFix;
        if (want != s_skinSeamForced) {
            s_skinSeamForced = want;
            QueueConfigVariable("rtx.subsurface.acceptAnySubsurfaceHit", want ? "True" : "False");
            _MESSAGE("FO4RemixPlugin: [Skin] rtx.subsurface.acceptAnySubsurfaceHit -> %s",
                     want ? "True" : "False");
        }
    }

    // [Materials] SpecMetalDirtGlossLow/High: the runtime's gloss band for
    // spec-metal texels follows the config. Queued only when it changes, and
    // put back to 0/0 only if this code had set it, so an rtx.conf value is
    // left alone otherwise. A runtime without the options rejects the keys
    // once (logged by the config drain).
    {
        static float s_dirtLow = 0.0f, s_dirtHigh = 0.0f;
        static bool s_dirtQueued = false;
        const bool on = g_config.specGlossNative && g_config.specMetalMode != 0 &&
                        g_config.specMetalDirtGlossHigh > g_config.specMetalDirtGlossLow;
        const float lo = on ? g_config.specMetalDirtGlossLow : 0.0f;
        const float hi = on ? g_config.specMetalDirtGlossHigh : 0.0f;
        if ((on || s_dirtQueued) && (lo != s_dirtLow || hi != s_dirtHigh || on != s_dirtQueued)) {
            char loText[32], hiText[32];
            snprintf(loText, sizeof(loText), "%.3f", lo);
            snprintf(hiText, sizeof(hiText), "%.3f", hi);
            QueueConfigVariable("rtx.opaqueMaterial.specularMetalGlossLow", loText);
            QueueConfigVariable("rtx.opaqueMaterial.specularMetalGlossHigh", hiText);
            _MESSAGE("FO4RemixPlugin: [SpecMetal] rtx.opaqueMaterial.specularMetalGloss low=%s high=%s", loText, hiText);
            s_dirtLow = lo;
            s_dirtHigh = hi;
            s_dirtQueued = on;
        }
    }

    // [Materials] SpecularFollowsMaterial and SpecularOcclusion: the runtime
    // switches follow the config (SpecularOcclusion is live at resolve), and
    // only changes are sent: rtx.conf has both on at the start. A runtime without the option rejects the
    // key once (logged by the config drain). Occlusion needs
    // SpecularFollowsMaterial: the runtime forces the grazing option on for
    // every material while it is on (RemixAPI::SpecularOcclusionActive).
    {
        // Both start as on: the release rtx.conf has them on, and only a change is sent. A value sent through the API
        // outranks what the developer menu writes, so sending "on" at the start made the menu's switches do nothing.
        static bool s_grazingQueued = true;
        const bool wantGrazing = RemixAPI::GrazingFollowsMaterialActive();
        if (wantGrazing != s_grazingQueued) {
            s_grazingQueued = wantGrazing;
            QueueConfigVariable("rtx.opaqueMaterial.grazingFollowsBaseReflectivity", wantGrazing ? "True" : "False");
            _MESSAGE("FO4RemixPlugin: [SpecFollow] rtx.opaqueMaterial.grazingFollowsBaseReflectivity -> %s",
                     wantGrazing ? "True" : "False");
        }
        static bool s_occlusionQueued = true;
        const bool wantOcclusion = RemixAPI::SpecularOcclusionActive();
        if (wantOcclusion != s_occlusionQueued) {
            s_occlusionQueued = wantOcclusion;
            QueueConfigVariable("rtx.specularOcclusion.enable", wantOcclusion ? "True" : "False");
            _MESSAGE("FO4RemixPlugin: [SpecOcc] rtx.specularOcclusion.enable -> %s", wantOcclusion ? "True" : "False");
        }
        static bool s_occlusionBlocked = false;
        const bool blocked = g_config.specularOcclusion && RemixAPI::SupportsSpecularOcclusion() &&
                             !RemixAPI::GrazingFollowsMaterialActive();
        if (blocked != s_occlusionBlocked) {
            s_occlusionBlocked = blocked;
            if (blocked) {
                _MESSAGE("FO4RemixPlugin: [SpecOcc] SpecularOcclusion=1 ignored: it needs "
                         "[Materials] SpecularFollowsMaterial=1 and DielectricSpecular=1");
            }
        }
    }

    bool hasAnyMeshes = false;

    // The full-map "engine-active" snapshot that used to live here is gone.
    // 2026-04-29 widened its window to TTL, making it equivalent to "every
    // cached drawable" (measured skippedInactive=0 in every session window),
    // yet it still walked the entire g_drawableMap under g_drawableMutex
    // every Remix frame -- 4-5ms/frame in dense scenes, and its long mutex
    // holds stalled the game thread's hook fires. Live poses for animated
    // statics (the one thing it actually delivered) now arrive through
    // DrainDirtyPoses: the fire hook queues a key only when the transform
    // actually changed, so this is O(animating) instead of O(map).
    // kActiveAgeFrames survives for the stats-only diagnostic snapshot taken
    // on log frames below.
    constexpr uint64_t kActiveAgeFrames = 18000;  // == kTTLFrames; effectively unbounded for play
    SemanticCapture::ActiveFlagStats activeStats;
    // Poses that changed since last frame (animated statics: doors, gates,
    // machinery). Applied to DrawableInstance::worldTransform below, which
    // persists them -- unchanged drawables keep their last-applied pose.
    // static + clear(): reuses node capacity instead of reallocating at 60Hz.
    // Safe: OnFrame runs only on the Remix thread.
    static std::unordered_map<uint64_t, std::array<float, 12>> livePoses;
    livePoses.clear();
    const PerfClock::time_point tSnap0 = PerfClock::now();
    SemanticCapture::DrainDirtyPoses(livePoses);

    // Drain queued skinned bone sets (game thread queues one composed set
    // per skinned drawable per Tick via SkinnedMeshes::UpdateAndQueue).
    // Applied to DrawableInstance::boneTransforms in the member loop below.
    // Swapped out rather than copied: the queue gets this thread's drained
    // buffers back, so the three bone buffers just circulate.
    static BoneSetBatch freshBones;
    freshBones.clear();
    {
        std::lock_guard<PerfLog::TimedMutex> boneLock(g_boneQueueMutex);
        std::swap(freshBones, g_boneQueue);
    }

    // The same for the positions of faces.
    static std::unordered_map<uint64_t, std::vector<float>> movedShapes;
    movedShapes.clear();
    {
        std::lock_guard<PerfLog::TimedMutex> shapesLock(g_movedShapesMutex);
        std::swap(movedShapes, g_movedShapes);
    }

    // Stale-chunk filter inputs. The engine fires GetRenderPasses every frame
    // for geometry that survives its culling and HIDES worldspace LOD chunks
    // when their cells attach at full detail -- so a chunk whose fire age
    // exceeds the threshold is one the engine stopped rendering, and drawing
    // it overlays the low-poly shell on the streamed-in buildings. Guard on
    // "fires advanced since last OnFrame": in pause/main menus the 3D scene
    // stops firing entirely and staleness is meaningless (without the guard,
    // unpausing would blink all distant LOD out of the Remix view).
    // [Culling] LodChunkResidencyFromEngine (redesign phase 7): the engine's
    // own LOD state (level switch, per-cell segment hides, loaded grid, LOD
    // roots hidden in interiors), debounced in Tick, replaces the stale-fire
    // verdict. Needs no sceneFiring guard: it is state, not draw age.
    // [Culling] LodEngineResidency (2026-09-23) makes that verdict the only
    // one: no stale-fire, player-inside, far or frustum filter for LOD.
    const bool lodEngine = g_config.cullingLodEngineResidency;
    const bool chunkEngineResidency = lodEngine || g_config.cullingLodChunkResidencyFromEngine;
    // The LOD chunk snapshot (fire age, engine hide) in one locked pass, as
    // a dense array ([Performance] FastLodSnapshots keeps its order stable
    // between chunk adds and erases). The key -> index map is rebuilt only
    // when the order changes, and each instance caches its index, so a
    // steady frame looks nothing up by hash.
    static std::vector<SemanticCapture::LodChunkSnap> lodSnap;
    static SemanticCapture::FrameKeyMap lodSnapIndex;  // key -> index into lodSnap
    static uint64_t lodSnapIndexOrder = UINT64_MAX;
    static SemanticCapture::LodChunkResidencyCounters s_chunkResCounters;
    static uint64_t s_chunkResFlipsWindow = 0, s_chunkResSuppressedWindow = 0;
    static uint64_t s_lodSeededWindow = 0, s_lodDestroyedWindow = 0;
    static uint64_t s_lastTotalFires = 0;
    uint64_t totalFires = 0;
    {
        PerfLog::Scope perfScope(PerfLog::Phase::OfSnapLod);
        uint64_t order = 0;
        totalFires = SemanticCapture::SnapshotLodChunks(
            Diagnostics::CurrentFrameIndex(), lodSnap, &order, chunkEngineResidency,
            chunkEngineResidency ? &s_chunkResCounters : nullptr, g_config.fastLodSnapshots);
        if (order != lodSnapIndexOrder) {
            lodSnapIndex.clear();
            lodSnapIndex.reserve(lodSnap.size());
            for (size_t i = 0; i < lodSnap.size(); ++i) lodSnapIndex.set(lodSnap[i].key, i);
            lodSnapIndexOrder = order;
        }
    }
    // A chunk's snapshot entry, or null when it is not tracked.
    auto findChunkSnap = [&](uint64_t drawHash, DrawableInstance& inst)
        -> const SemanticCapture::LodChunkSnap* {
        const uint32_t i = inst.lodSnapIndex;
        if (i < lodSnap.size() && lodSnap[i].key == drawHash) return &lodSnap[i];
        const uint64_t* v = lodSnapIndex.find(drawHash);
        if (!v) return nullptr;
        inst.lodSnapIndex = static_cast<uint32_t>(*v);
        return &lodSnap[*v];
    };
    const bool sceneFiring = totalFires != s_lastTotalFires;
    s_lastTotalFires = totalFires;
    const bool staleChunkFilterActive = sceneFiring && g_config.cullingLodChunkStaleFrames > 0;
    if (chunkEngineResidency) {
        s_chunkResFlipsWindow      += s_chunkResCounters.flips;
        s_chunkResSuppressedWindow += s_chunkResCounters.suppressed;
        s_lodSeededWindow          += s_chunkResCounters.seeded;
        s_lodDestroyedWindow       += s_chunkResCounters.destroyed;
    }
    // [Culling] FullDetailFollowsCell: cell attach/detach flips from Tick,
    // applied under the render-state lock below (g_cellHiddenKeys).
    static std::vector<SemanticCapture::CellFlipOut> s_cellFlips;
    static SemanticCapture::CellResidencyCounters s_cellResCounters;
    bool cellFlipReset = false;
    SemanticCapture::TakeCellFlips(s_cellFlips, &cellFlipReset, &s_cellResCounters);

    // Engine-hidden skinned drawables (live app-culled bit mirrored by Tick):
    // hair suppressed by hats, hidden gore parts. Unlike the age-based chunk
    // filter this is a direct flag read, so no scene-firing guard is needed
    // (valid in pause menus too).
    static std::unordered_set<uint64_t> skinnedCulled;
    skinnedCulled.clear();
    SemanticCapture::SnapshotSkinnedCulled(skinnedCulled);

    // [ViewModel] synthetic-space -> render-world mapping (2026-07-18).
    // 1st-person geometry is authored in a synthetic space that is
    // ROTATION-LOCKED to the camera; its "Camera" bone is the pose the real
    // cameraNode is derived from, so the map solves exactly (Beth
    // row-vector affine):
    //   cameraNode = camBone * S
    //   =>  S_rot = camBoneRot^T/scale * camRot,  S_t = camPos - camBonePos*S_rot
    // While aiming, camBonePos includes the sight's camera offset
    // ([ViewModel] SightOffset), which the game adds to its camera too.
    // Composed here into two 3x4 affine composers applied at draw time:
    //   vmBethA  = [S_rot^T | S_t]          for skinned BONE transforms
    //              (Beth column-form; their instance base is the bare
    //              mirror P applied on top)
    //   vmRemixA = [P*S_rot^T*P | P*S_t]    for rigid instance transforms
    //              (already Remix-form, P = the Beth->Remix X/Y swap)
    // vmActive false = the engine has the 1P root app-culled (3rd person,
    // menus): viewmodel draws are skipped but keep their handles warm.
    SemanticCapture::ViewModelAnchor vmAnchor = {};
    const bool vmActive =
        SemanticCapture::GetViewModelAnchor(vmAnchor) && cam.valid;

    // [ViewModel] hidden-object filter (2026-07-18 Pip-Boy overlay report):
    // the engine hides lowered/swapped 1P objects (the weapon while the
    // Pip-Boy is up, holstered gear, scope overlays) by simply not issuing
    // render passes for them -- but our submitted instances kept drawing,
    // stacking the weapon under the raised Pip-Boy. 1P shapes fire EVERY
    // frame while shown (log-proven age=1), so a viewmodel entry stale for
    // a few frames is one the engine hid: skip its draw. Gated on
    // sceneFiring so pause states (which stop ALL fires) don't blank the
    // arms mid-menu.
    // Both stale sets are STICKY while the scene is not firing: pause
    // states freeze fire ages, and clearing the verdicts there would
    // resurrect every hidden object (lowered weapon, 3P body) behind the
    // pause menu. Recomputed fresh on every firing frame.
    constexpr uint64_t kViewModelStaleAgeFrames = 4;
    static std::unordered_set<uint64_t> vmStale;
    if (sceneFiring && vmActive) {
        vmStale.clear();
        SemanticCapture::SnapshotViewModelStale(Diagnostics::CurrentFrameIndex(),
                                                kViewModelStaleAgeFrames, vmStale);
    }

    // Skinned-actor stale-fire filter (2026-07-18, 3P-body-persists report):
    // actors are animated geometry, so the engine rebuilds their render
    // passes EVERY frame they are shown -- a skinned drawable that stopped
    // firing is one the engine hid. The canonical case: zoom to 3rd person
    // (3P body fires, gets captured + submitted), zoom back in (engine
    // stops firing it) -- without this filter the 3P body kept drawing in
    // first person forever. Also covers despawned NPCs and equipment-
    // suppressed parts. Wider threshold than the viewmodel's: an actor
    // briefly skipped by engine culling flickering back is worse than a
    // half-second of lingering body on a camera transition. Same
    // sceneFiring gate so pause states hide nothing.
    // 8 -> 4 (2026-07-18): user-verified working but "a bit slow to
    // despawn" at low fps; matches the viewmodel threshold, which has
    // shown no false-positive flicker.
    constexpr uint64_t kSkinnedStaleAgeFrames = 4;
    // While the engine shows the 1st-person graph the player's 3rd-person
    // body and its attachments are not drawn in the view, so they hide the
    // first frame the engine did not draw them, or at once when the
    // player's 3rd-person root is app-culled. Fires are stamped with the
    // frame index of the Present that follows them, so a part drawn for
    // this Present has age 1. The off-screen hold does not apply to them.
    constexpr uint64_t kPlayerInactivePersonStaleFrames = 1;
    const uint64_t playerHideAge = vmActive ? kPlayerInactivePersonStaleFrames : 0;
    static std::unordered_set<uint64_t> skinnedStale;
    if (sceneFiring) {
        skinnedStale.clear();
        SemanticCapture::SnapshotSkinnedStale(Diagnostics::CurrentFrameIndex(),
                                              kSkinnedStaleAgeFrames, skinnedStale,
                                              nullptr, playerHideAge);
    }
    // Rigid actor attachments (holstered weapons, a worn Pip-Boy, helmets)
    // follow their actor: hidden with it, or alone when the actor still
    // draws and the part stopped. Same sceneFiring gate as the sets above.
    static std::unordered_set<uint64_t> actorRigidStale;
    if (sceneFiring) {
        actorRigidStale.clear();
        SemanticCapture::SnapshotActorRigidStale(Diagnostics::CurrentFrameIndex(),
                                                 kSkinnedStaleAgeFrames, playerHideAge,
                                                 skinnedStale, actorRigidStale);
    }

    // [Effects] visual effects are drawn only while the engine draws them:
    // a muzzle flash lives a couple of frames, spent explosion systems stop
    // drawing, culled effects drop out. An effect drawn for this Present
    // has age 1, so one the engine did not draw leaves the same frame. With
    // [Effects] off every effect is hidden (handles stay warm). Sticky while
    // the scene is not firing, like the sets above, so a pause freezes
    // effects instead of blanking them.
    constexpr uint64_t kEffectStaleAgeFrames = 1;
    static std::unordered_set<uint64_t> fxStale;
    if (sceneFiring || !g_config.effectsEnabled) {
        fxStale.clear();
        SemanticCapture::SnapshotEffectStale(Diagnostics::CurrentFrameIndex(),
                                             kEffectStaleAgeFrames,
                                             !g_config.effectsEnabled, fxStale);
    }
    // [Effects] AnimatedAlpha: the live alpha state of dissolving meshes.
    static std::unordered_map<uint64_t, uint32_t> fxAlpha;
    if (sceneFiring) {
        fxAlpha.clear();
        if (g_config.effectsEnabled && g_config.effectsAnimatedAlpha) {
            SemanticCapture::SnapshotEffectAlpha(fxAlpha);
        }
    }
    // [Effects] LiveMeshes: the live material values of animated effect meshes.
    static std::unordered_map<uint64_t, SemanticCapture::EffectLive> fxLive;
    if (sceneFiring) {
        fxLive.clear();
        if (g_config.effectsEnabled && g_config.effectsAnimatedAlpha && g_config.effectsLiveMeshes &&
            !g_falloffMeshData.empty()) {
            SemanticCapture::SnapshotEffectLive(fxLive);
        }
    }
    float vmBethA[3][4] = {};
    float vmRemixA[3][4] = {};
    // The map's translation in double (Beth / Remix order). The float copies
    // above round it at world magnitude (~0.004 FO4 units at 1e5), a
    // per-frame jitter the view model would show against the camera.
    double vmBethTd[3] = { 0.0, 0.0, 0.0 };
    double vmRemixTd[3] = { 0.0, 0.0, 0.0 };
    if (vmActive) {
        // Bone->camera convention twist (SYNC-DUMP PROVEN 2026-07-18: two
        // exact same-frame samples, menu + gameplay, every element matching
        // to 3 decimals). The Camera bone uses the NIF camera convention
        // {row0=right, row1=up, row2=backward}; the cameraNode convention
        // is {row0=right, row1=forward, row2=up}. Exact mapping:
        //   right = b0,  forward = -b2,  up = b1
        // i.e. R_true = Q * boneRot with Q = [[1,0,0],[0,0,-1],[0,1,0]]
        // (a 90-degree twist about the shared right axis, det +1). With the
        // true convention the bone pose EQUALS the camera pose in the
        // observed steady state, so S degenerates to a pure translation --
        // while the general solve stays exact if the synthetic frame ever
        // rotates (swim/workshop/scene states).
        float bRot[3][3];
        for (int c = 0; c < 3; ++c) {
            if (g_config.viewModelBoneConventionFix) {
                bRot[0][c] = vmAnchor.rot[0][c];
                bRot[1][c] = -vmAnchor.rot[2][c];
                bRot[2][c] = vmAnchor.rot[1][c];
            } else {
                bRot[0][c] = vmAnchor.rot[0][c];
                bRot[1][c] = vmAnchor.rot[1][c];
                bRot[2][c] = vmAnchor.rot[2][c];
            }
        }
        // S_rot = ((Q*boneRot)^T / scale) * camRot   (row-vector rows)
        float sRot[3][3];
        const float inv = 1.0f / vmAnchor.scale;  // publisher range-guards
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 3; ++c) {
                sRot[r][c] = (bRot[0][r] * cam.rawRot[0][c] +
                              bRot[1][r] * cam.rawRot[1][c] +
                              bRot[2][r] * cam.rawRot[2][c]) * inv;
            }
        }
        // S_t = camPos - camBonePos * S_rot   (row-vector application)
        float sT[3];
        for (int c = 0; c < 3; ++c) {
            sT[c] = cam.rawPos[c] - (vmAnchor.pos[0] * sRot[0][c] +
                                     vmAnchor.pos[1] * sRot[1][c] +
                                     vmAnchor.pos[2] * sRot[2][c]);
        }
        static const int perm[3] = { 1, 0, 2 };
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 3; ++c) {
                vmBethA[r][c]  = sRot[c][r];
                vmRemixA[r][c] = sRot[perm[c]][perm[r]];
            }
            vmBethA[r][3]  = sT[r];
            vmRemixA[r][3] = sT[perm[r]];
        }
        double sTd[3];
        for (int c = 0; c < 3; ++c) {
            sTd[c] = (double)cam.rawPos[c] - ((double)vmAnchor.pos[0] * sRot[0][c] +
                                              (double)vmAnchor.pos[1] * sRot[1][c] +
                                              (double)vmAnchor.pos[2] * sRot[2][c]);
        }
        for (int r = 0; r < 3; ++r) {
            vmBethTd[r]  = sTd[r];
            vmRemixTd[r] = sTd[perm[r]];
        }
    }
    // out = A o B for 3x4 affines in column-vector semantics.
    auto vmCompose = [](const float A[3][4], const float B[3][4],
                        float out[3][4]) {
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 4; ++c) {
                out[r][c] = A[r][0] * B[0][c] + A[r][1] * B[1][c] +
                            A[r][2] * B[2][c] + (c == 3 ? A[r][3] : 0.0f);
            }
        }
    };

    // [ViewModel] ReticleOnSight: a sight reticle sits far in front of the
    // weapon. Scaling it about the camera by k = target / depth keeps its
    // screen projection and puts it on the sight's glass (the nearest glass
    // or lens part near the view axis, from this or the last frame), or at a
    // fixed depth when no glass is drawn. Depths are along the camera's
    // forward axis, in game units, from each part's mesh-bound center.
    constexpr float kReticleFixedDepth = 12.0f;
    constexpr float kReticleGlassInset = 0.98f;   // just in front of the glass
    constexpr float kSightGlassMaxDepth = 64.0f;
    constexpr float kSightGlassMaxOffAxis = 0.3f;  // lateral / depth
    static float s_sightGlassNext = 0.0f;  // nearest glass this frame
    static float s_sightGlassLast = 0.0f;  // nearest glass last frame
    s_sightGlassLast = s_sightGlassNext;
    s_sightGlassNext = 0.0f;
    // Diagnostics: glass parts drawn this frame, with or without bounds, and
    // the nearest one in front of the camera whatever the depth and axis
    // limits say.
    static int   s_glassSeen = 0, s_glassNoBounds = 0;
    static float s_glassAnyDepth = 0.0f, s_glassAnyOffAxis = 0.0f;
    const int   glassSeenLast = s_glassSeen, glassNoBoundsLast = s_glassNoBounds;
    const float glassAnyDepthLast = s_glassAnyDepth, glassAnyOffAxisLast = s_glassAnyOffAxis;
    s_glassSeen = s_glassNoBounds = 0;
    s_glassAnyDepth = s_glassAnyOffAxis = 0.0f;
    // Bind pose: the 1P skeleton is not animated yet and the camera bone is
    // the identity. Reticle and glass sit at their authored spots then, so
    // no pull is taken from them.
    bool vmBindPose = vmActive;
    for (int r = 0; vmBindPose && r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
            if (std::fabs(vmAnchor.rot[r][c] - (r == c ? 1.0f : 0.0f)) > 1.0e-3f) {
                vmBindPose = false;
                break;
            }
        }
    }
    // Depth of a rigid view-model part's bound center under its composed
    // world transform; `offAxis` gets lateral / depth. 0 when it is behind
    // the camera.
    auto vmPartDepth = [&](const float adj[3][4], const DrawableInstance& inst,
                           float& offAxis) -> float {
        float rel[3];
        for (int r = 0; r < 3; ++r) {
            float w = adj[r][3];
            for (int c = 0; c < 3; ++c) {
                w += adj[r][c] * 0.5f * (inst.boundMin[c] + inst.boundMax[c]);
            }
            rel[r] = w - cam.position[r];
        }
        const float depth = rel[0] * cam.forward[0] + rel[1] * cam.forward[1] +
                            rel[2] * cam.forward[2];
        if (!(depth > 0.1f)) return 0.0f;
        float lat2 = 0.0f;
        for (int r = 0; r < 3; ++r) {
            const float l = rel[r] - depth * cam.forward[r];
            lat2 += l * l;
        }
        offAxis = std::sqrt(lat2) / depth;
        return depth;
    };
    // Records a glass part, or returns the pull factor for a reticle part
    // (1 = leave it).
    auto vmSightPull = [&](const float adj[3][4], const DrawableInstance& inst) -> float {
        if (!g_config.viewModelReticleOnSight || !cam.valid || vmBindPose) return 1.0f;
        if (inst.isSightGlass) {
            ++s_glassSeen;
            if (!inst.hasBounds) ++s_glassNoBounds;
        }
        if (!inst.hasBounds) return 1.0f;
        float offAxis = 0.0f;
        const float depth = vmPartDepth(adj, inst, offAxis);
        if (depth <= 0.0f) return 1.0f;
        if (inst.isSightGlass) {
            if (s_glassAnyDepth == 0.0f || depth < s_glassAnyDepth) {
                s_glassAnyDepth = depth;
                s_glassAnyOffAxis = offAxis;
            }
            if (depth < kSightGlassMaxDepth && offAxis < kSightGlassMaxOffAxis &&
                (s_sightGlassNext == 0.0f || depth < s_sightGlassNext)) {
                s_sightGlassNext = depth;
            }
            return 1.0f;
        }
        if (!inst.isSightReticle) return 1.0f;
        // One line each time the ADS blend reaches 1, with what the glass
        // search found on the last frame.
        static bool s_fullAim = false;
        static int s_fullLogs = 0;
        if (vmAnchor.adsBlend >= 0.999f && !s_fullAim && s_fullLogs < 16) {
            ++s_fullLogs;
            const float g = s_sightGlassNext > 0.0f ? s_sightGlassNext : s_sightGlassLast;
            _MESSAGE("FO4RemixPlugin: [ViewModel] reticle on sight at full aim: depth=%.1f "
                     "offAxis=%.3f hasBounds=%d glass=%.1f glassParts=%d (no bounds %d) "
                     "nearestGlass=%.1f offAxis=%.3f",
                     depth, offAxis, inst.hasBounds ? 1 : 0, g, glassSeenLast, glassNoBoundsLast,
                     glassAnyDepthLast, glassAnyOffAxisLast);
        }
        if (vmAnchor.adsBlend >= 0.999f) {
            s_fullAim = true;
        } else if (vmAnchor.adsBlend < 0.5f) {
            s_fullAim = false;
        }
        const float glass = s_sightGlassNext > 0.0f ? s_sightGlassNext : s_sightGlassLast;
        const bool onGlass = glass > 0.0f;
        const float target = onGlass ? glass * kReticleGlassInset : kReticleFixedDepth;
        const float k = depth > target * 1.02f ? target / depth : 1.0f;
        static int s_logs = 0;
        static int s_lastSource = -1;
        const int source = k < 1.0f ? (onGlass ? 1 : 2) : 0;
        if (source != s_lastSource && s_logs < 16) {
            s_lastSource = source;
            ++s_logs;
            _MESSAGE("FO4RemixPlugin: [ViewModel] reticle on sight: depth=%.1f target=%.1f (%s) "
                     "k=%.3f offAxis=%.2f",
                     depth, target, source == 1 ? "glass" : source == 2 ? "fixed" : "left as is",
                     k, offAxis);
        }
        return k;
    };
    // P' = C + k (P - C) about the camera position C, on a composed transform.
    auto vmApplyPull = [&](float adj[3][4], float k) {
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 3; ++c) adj[r][c] *= k;
            adj[r][3] = cam.position[r] + k * (adj[r][3] - cam.position[r]);
        }
    };
    // View-angle falloff of a rigid first-person effect card (a reflex
    // reticle is opaque only within a few degrees of its axis), as the
    // effect shader computes it: c = |N.V| with V from the card toward the
    // submitted camera, t = saturate((c - start) / (stop - start)),
    // opacity = lerp(startOpacity, stopOpacity, t). The ReticleOnSight pull
    // scales about the camera, so it changes neither N nor V's direction.
    auto vmFalloffOpacity = [&](const DrawableInstance& inst, float& cosOut) -> float {
        float adj[3][4];
        vmCompose(vmRemixA, inst.worldTransform, adj);
        float center[3], n[3];
        for (int r = 0; r < 3; ++r) {
            center[r] = adj[r][3];
            n[r] = 0.0f;
            for (int c = 0; c < 3; ++c) {
                if (inst.hasBounds) {
                    center[r] += adj[r][c] * 0.5f * (inst.boundMin[c] + inst.boundMax[c]);
                }
                n[r] += adj[r][c] * inst.falloffNormal[c];
            }
        }
        float v[3];
        for (int r = 0; r < 3; ++r) v[r] = cam.position[r] - center[r];
        const float nl = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
        const float vl = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
        if (!(nl > 1.0e-6f) || !(vl > 1.0e-6f)) {
            cosOut = 1.0f;
            return 1.0f;
        }
        const float c = std::fabs(n[0] * v[0] + n[1] * v[1] + n[2] * v[2]) / (nl * vl);
        cosOut = c;
        const float start = inst.falloff[0], stop = inst.falloff[1];
        const float startOpacity = inst.falloff[2], stopOpacity = inst.falloff[3];
        if (start == stop) return startOpacity;
        const float t = std::clamp((c - start) / (stop - start), 0.0f, 1.0f);
        return startOpacity + (stopOpacity - startOpacity) * t;
    };
    constexpr float kFalloffHiddenOpacity = 0.05f;

    const PerfClock::time_point tSnap1 = PerfClock::now();
    PerfClock::duration dBucket{}, dDraw{};

    // Phase 1B: draw event-driven drawables. Bucket by Remix mesh handle so
    // drawables sharing a cached handle (identical content + material) collapse
    // into a single DrawInstance via remixapi_InstanceInfoGpuInstancingEXT.
    // Buckets of size 1 fall through to the simple path. Stamp lastDrawnFrame
    // on each successful draw's material + textures so the LRU sweep sees them
    // as live.
    size_t drawableCount = 0;
    size_t bucketCount = 0;
    size_t batchedBucketCount = 0;
    size_t skippedInactive = 0;
    size_t skippedChunkPlayerInside = 0;
    size_t skippedChunkStale = 0;
    size_t skippedChunkFar = 0;
    size_t chunkStaleHeldOffscreen = 0;  // stale verdicts held off screen this frame
    size_t skippedChunkEngine = 0;       // hidden by engine LOD state (phase 7)
    size_t chunkHeldByEngine = 0;        // undrawn by the engine, kept by its LOD state
    size_t lodShownNow = 0;              // LodEngineResidency: chunks shown this frame
    size_t lodShownDrawnNow = 0;         // ... of which the engine drew in the last 4 frames
    size_t lodShownNeverDrawn = 0;       // ... of which the engine has never drawn
    size_t lodHiddenNotDrawn = 0;        // hidden: engine not drawing it (LodNotDrawnFrames)
    size_t lodHiddenNeverDrawn = 0;      // ... of which never drawn
    size_t skippedViewModel = 0;
    size_t skippedFrustum = 0;           // drawables in fully-culled buckets
    size_t skippedFrustumBuckets = 0;    // whole buckets skipped (pure frustum)
    size_t skippedOcclusion = 0;         // drawables in occlusion-culled buckets
    size_t skippedOcclusionBuckets = 0;  // whole buckets skipped (occlusion)
    size_t skippedHzb = 0;               // drawables in Hi-Z-culled buckets
    size_t skippedHzbBuckets = 0;        // whole buckets skipped (Hi-Z occlusion)
    // Last Hi-Z build's occluder + triangle counts (persist across frames so the
    // status log shows them even on non-collect frames). Function scope so the
    // periodic log below the lock block can read them.
    static thread_local uint32_t s_hzbBuildOccluders = 0;
    static thread_local uint32_t s_hzbBuildTris = 0;
    size_t vmDrawn = 0;
    // Statistics panel: this frame's submission (PluginStats::NoteRemixFrame).
    uint32_t statDrawCalls = 0, statDrawInstances = 0, statRetainedEmitted = 0, statDrawFailed = 0;
    // Dirty-driven scene, this frame (see SceneBucket).
    size_t sceneStaleFound = 0;       // verify pass: stale clean buckets
    size_t sceneMisfiled = 0;         // verify pass: structure errors
    bool   sceneVerifyFrame = false;      // a verify slice was probed this frame
    bool   sceneVerifyPassStart = false;  // first slice of a verify pass
    size_t sceneDirtyEmitted = 0;     // static buckets re-emitted this frame
    size_t sceneDynamicMembers = 0;   // members through the per-frame pass
    size_t sceneChunkMembers = 0;     // LOD-chunk members, verdicts only
    {
        // Zone opens BEFORE the lock so lock-wait time shows inside it.
        FO4_TRACY_SCOPE("OnFrame.bucketsAndDraw");
        // unique_lock, not lock_guard: the submission phase below runs with
        // this released (see frame_snapshot.h), and the write-back retakes it.
        std::unique_lock<PerfLog::TimedMutex> lock(g_renderStateMutex);
        const PerfClock::time_point tBucket0 = PerfClock::now();
        const uint64_t currentFrame = Diagnostics::CurrentFrameIndex();
        drawableCount = g_drawables.size();

        // [Culling] FullDetailFollowsCell: apply this frame's cell flips. A
        // flip dirties the member's bucket, whose emission leaves hidden
        // members out -- in the same frame.
        {
            auto markBucket = [&](uint64_t hash) {
                auto dIt = g_drawables.find(hash);
                if (dIt == g_drawables.end() || !dIt->second.inScene) return;
                auto bIt = g_sceneBuckets.find(dIt->second.sceneKey);
                if (bIt != g_sceneBuckets.end()) SceneMarkDirty(bIt->second);
            };
            if (cellFlipReset) {
                for (uint64_t h : g_cellHiddenKeys) markBucket(h);
                g_cellHiddenKeys.clear();
            }
            for (const auto& f : s_cellFlips) {
                if (f.hidden) {
                    if (g_cellHiddenKeys.insert(f.key).second) {
                        CellLatencyNote(f.frame, currentFrame);
                        markBucket(f.key);
                    }
                } else if (g_cellHiddenKeys.erase(f.key) != 0) {
                    ++g_cellShowsWindow;
                    markBucket(f.key);
                }
            }
        }

        // Apply the drained bone sets. Items are in queue order, so when the
        // game thread queued twice before this drain the newer set lands
        // last. assign() reuses the drawable's own capacity: no allocation
        // once an actor has been drawn.
        {
            PerfLog::Scope perfScope(PerfLog::Phase::OfBoneApply);
            PerfLog::AddCount(PerfLog::Count::BoneSets, freshBones.items.size());
            for (const BoneSetBatch::Item& item : freshBones.items) {
                auto dIt = g_drawables.find(item.hash);
                if (dIt == g_drawables.end() || !dIt->second.isSkinned) continue;
                const remixapi_Transform* src = freshBones.mats.data() + item.offset;
                dIt->second.boneTransforms.assign(src, src + item.count);
                memcpy(dIt->second.boneAnchor, item.anchor, sizeof(item.anchor));
                dIt->second.boneRevision = ++g_lastBoneRevision;
            }
        }

        // ---- FaceGen morph refresh v3 ----
        // v1 re-created the mesh under the SAME hash as the still-live handle
        // and then destroyed the old one; heads/mouths/hair vanished, because
        // handles here are hash-valued: the runtime ignored the re-registration
        // (so no new geometry) and the DestroyMesh then unregistered the live
        // mesh. v2 fixed the vanishing by salting each replacement with a fresh
        // hash -- but that traded it for ghosting. The mesh handle IS the hash,
        // and the runtime feeds it into both ExternalDrawState::
        // computeExternalDrawIdentityHash and the spatial-map hash, so a new
        // hash per refresh handed the scene manager a brand-new object every
        // couple of frames: a fresh RtInstance with no previous-frame
        // correspondence, i.e. no motion vectors and no denoiser history.
        //
        // v3 keeps the hash STABLE and asks the runtime to swap the geometry
        // underneath it (remixapi_MeshInfoRefreshGeometryEXT). The runtime
        // carries the previous topology/layout hashes across and leaves only
        // VertexPosition fresh, so the draw-call cache keeps the same BlasEntry
        // and processGeometryInfo takes its kUpdateBVH path -- history-buffer
        // ping-pong and a populated previousPositionBuffer, which is real
        // motion vectors for the morph. Nothing to swap or destroy here: the
        // handle, the g_meshCache entry, and the drawable all stay as they are.
        {
            PerfLog::Scope perfScope(PerfLog::Phase::OfFaces);
            PerfLog::AddCount(PerfLog::Count::FaceUpdates, movedShapes.size());
            // Garbage morph positions keep the previous pose (logged
            // through the same check as a mesh create).
            auto morphPositionsSane = [&](uint64_t fhash, const std::vector<float>& xyz,
                                                           const SentShape& sent) {
                bool morphSane = true;
                for (const float f : xyz) {
                    if (!(std::fabs(f) <= kMaxSanePosition)) { morphSane = false; break; }
                }
                if (!morphSane) {
                    std::vector<remixapi_HardcodedVertex> bad = sent.Points();
                    for (size_t i = 0; i < bad.size(); ++i) {
                        for (int k = 0; k < 3; ++k) bad[i].position[k] = xyz[i * 3 + k];
                    }
                    CheckMeshPositions("movedShape", fhash, nullptr, nullptr,
                                       0, bad.data(), (uint32_t)bad.size());
                }
                return morphSane;
            };
            static uint32_t s_otherMesh = 0, s_refused = 0;
            for (const auto& [shape, xyz] : movedShapes) {
                const auto drawn = g_drawables.find(shape);
                const auto kept  = g_sentShapes.find(shape);
                if (drawn == g_drawables.end() || kept == g_sentShapes.end() || !drawn->second.meshHandle) continue;
                SentShape& face = kept->second;
                if (xyz.size() != face.PointCount() * 3) {
                    // Made again since with other vertices; its next positions fit.
                    if (s_otherMesh++ < 12) {
                        _MESSAGE("FO4RemixPlugin: [Faces] %016llX: %zu positions for a mesh of %zu vertices, left out",
                                 (unsigned long long)shape, xyz.size() / 3, face.PointCount());
                    }
                    continue;
                }
                const auto material = g_materialCache.find(drawn->second.materialHash);
                if (material == g_materialCache.end() || !material->second.handle) continue;
                if (!morphPositionsSane(shape, xyz, face)) continue;
                face.MoveTo(xyz);
                const remixapi_MeshInfoSurfaceTriangles whole = face.Surface(material->second.handle);
                // A handle is its hash: under the hash it has, the mesh stays the one it is.
                remixapi_MeshInfoRefreshGeometryEXT sameMesh = {};
                sameMesh.sType = REMIXAPI_STRUCT_TYPE_MESH_INFO_REFRESH_GEOMETRY_EXT;
                remixapi_MeshInfo info = {};
                info.sType           = REMIXAPI_STRUCT_TYPE_MESH_INFO;
                info.pNext           = &sameMesh;
                info.hash            = (uint64_t)drawn->second.meshHandle;
                info.surfaces_values = &whole;
                info.surfaces_count  = 1;
                remixapi_MeshHandle handle = nullptr;
                remixapi_ErrorCode answer = REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
                RemixCallGuarded("CreateMesh(movedShape)", [&] { answer = api->CreateMesh(&info, &handle); });
                if (answer != REMIXAPI_ERROR_CODE_SUCCESS && s_refused++ < 12) {
                    _MESSAGE("FO4RemixPlugin: [Faces] %016llX: the runtime refused new positions (%d), the last ones stay",
                             (unsigned long long)shape, (int)answer);
                }
            }
        }

        // ---- [Foliage] WindAnimation / WindGrass (the research notes, section 7) ----
        // Trees: the loose trees within WindRadius, nearest first, at most
        // WindMaxTrees, each get this frame's remixapi_InstanceInfoWindEXT
        // (revision 1), which the record build below chains on its
        // DrawInstance; the runtime moves the vertices and refits. Grass: the
        // frame's game wind, turned into a revision 2 struct per grass draw.
        // Nothing is sent unless the runtime reported the revision.
        s_windFrame.clear();
        s_grassWindValid = false;
        {
            static uint64_t s_windLogFrame = 0;
            static uint64_t s_windFrames = 0, s_windTrees = 0, s_windVerts = 0, s_windGrass = 0;
            static double s_windLastTime = 0.0;
            static bool s_windHaveLast = false;
            const bool treesOn = g_config.windAnimation && RemixAPI::SupportsInstanceWind() &&
                                 !g_windMeshData.empty() && cam.valid;
            const bool grassOn = g_config.windGrass && RemixAPI::SupportsInstanceWindGrass();
            s_windGrass += s_grassWindDraws;  // the previous frame's grass draws
            s_grassWindDraws = 0;
            float wind[4] = {}, windp[4] = {};
            uint64_t windSeq = 0;
            bool haveWind = false;
            float fadeStart = 0.0f, fadeEnd = 0.0f;
            uint32_t treesNow = 0, vertsNow = 0;
            // The leaf gust (the research notes 2.7), ours and
            // the game's global, and the nearest tree's TreeParams as sent:
            // for the 600-frame log.
            static float s_gust = 0.0f, s_gustGame = 0.0f, s_gustGameTimer = 0.0f, s_gustAtGameTimer = 0.0f;
            static float s_nearTree[4] = {}, s_nearDist = -1.0f;
            if (treesOn || grassOn) {
                haveWind = FoliageWindCapture::GetTreeWind(wind, windp, &windSeq);
            }
            if (haveWind) {
                // The wind time is our own clock, not the game's Wind.w: the
                // game advances that only on frames whose raster tree pass
                // runs, which under Remix stalled it for minutes and froze
                // the trees (2026-12-15). Real seconds at the shader's rate,
                // held while a menu pauses the game or a load runs; starts
                // from the game's value. Steps over 0.1 s (hitches) count as
                // 0.1 s so the sway never jumps.
                static double s_windClock = 0.0;
                static bool s_windClockInit = false;
                static std::chrono::steady_clock::time_point s_windClockLast;
                const auto clockNow = std::chrono::steady_clock::now();
                if (!s_windClockInit) {
                    s_windClock = wind[3];
                    s_windClockInit = true;
                } else {
                    double dt = std::chrono::duration<double>(clockNow - s_windClockLast).count();
                    dt = (std::min)((std::max)(dt, 0.0), 0.1);
                    if (LoadingMenuWatch::GamePaused() || LoadingMenuWatch::LoadingOpen()) dt = 0.0;
                    s_windClock += dt * (double)FoliageWindCapture::GetTimeRate();
                }
                s_windClockLast = clockNow;
                wind[3] = (float)s_windClock;
                FoliageWind::GameWind g;
                g.angle = wind[0];
                g.time = s_windClock;
                // The previous frame's time as sent: equal while paused, so
                // the motion vectors are zero.
                g.timePrev = s_windHaveLast ? s_windLastTime : s_windClock;
                g.ampMin = windp[0];
                g.ampMax = windp[1];
                g.speed = windp[2];
                s_windLastTime = s_windClock;
                s_windHaveLast = true;
                if (grassOn) {
                    s_grassWind = g;
                    s_grassWindValid = true;
                }
                // The game multiplies every tree's leaf amplitude by a gust
                // that its leaf manager recomputes each frame from the game
                // timer (seconds); the timer is our clock over the shader's
                // rate, so the gust runs with the sway and holds when paused.
                const float rate = FoliageWindCapture::GetTimeRate();
                const double timerSec = rate > 0.0f ? s_windClock / (double)rate : 0.0;
                const float gust = FoliageWind::LeafGustScale(timerSec);
                s_gust = gust;
                if (FoliageWindCapture::GetLeafGustLive(&s_gustGame, &s_gustGameTimer)) {
                    s_gustAtGameTimer = FoliageWind::LeafGustScale((double)s_gustGameTimer);
                }
                s_nearDist = -1.0f;
                const float radius = g_config.windRadius;
                if (treesOn && radius > 0.0f && g_config.windMaxTrees > 0) {
                    if (!FoliageWindCapture::GetLeafFadeRange(&fadeStart, &fadeEnd)) fadeStart = fadeEnd = 0.0f;
                    static std::vector<std::pair<float, uint64_t>> s_near;
                    s_near.clear();
                    const float r2 = radius * radius;
                    for (const auto& kv : g_windMeshData) {
                        auto dIt = g_drawables.find(kv.first);
                        if (dIt == g_drawables.end() || !dIt->second.meshHandle || !dIt->second.windAnimated) continue;
                        const float (*M)[4] = dIt->second.worldTransform;
                        const float dx = M[0][3] - cam.position[0], dy = M[1][3] - cam.position[1],
                                    dz = M[2][3] - cam.position[2];
                        const float d2 = dx * dx + dy * dy + dz * dz;
                        if (d2 < r2) s_near.push_back({ d2, kv.first });
                    }
                    const size_t keep = (std::min)(s_near.size(), (size_t)g_config.windMaxTrees);
                    std::partial_sort(s_near.begin(), s_near.begin() + keep, s_near.end());
                    for (size_t i = 0; i < keep; ++i) {
                        const uint64_t wh = s_near[i].second;
                        const DrawableInstance& inst = g_drawables.find(wh)->second;
                        const float dist = std::sqrt(s_near[i].first);
                        // The outer quarter of the radius fades the sway out.
                        const float amplitude = (std::min)(1.0f, (radius - dist) / (0.25f * radius));
                        if (!(amplitude > 0.0f)) continue;
                        const float tree[4] = {
                            inst.windTreeParams[0], 0.0f,
                            FoliageWind::LeafAmplitudeAt(gust * inst.windTreeParams[1], dist, fadeStart, fadeEnd),
                            inst.windTreeParams[2] };
                        if (i == 0) {
                            for (int k = 0; k < 4; ++k) s_nearTree[k] = tree[k];
                            s_nearDist = dist;
                        }
                        const float (*R)[4] = inst.worldTransform;
                        const double originSum = (double)R[0][3] + (double)R[1][3] + (double)R[2][3];
                        s_windFrame[inst.selfHash] = FoliageWind::MakeTreeWind(g, tree, originSum, g_out.s, amplitude);
                        ++treesNow;
                        vertsNow += g_windMeshData[wh].vertexCount;
                    }
                }
            }
            if (treesOn || grassOn) {
                ++s_windFrames;
                s_windTrees += treesNow;
                s_windVerts += vertsNow;
                const uint64_t wf = Diagnostics::CurrentFrameIndex();
                if (wf >= s_windLogFrame + 600) {
                    s_windLogFrame = wf;
                    const double nf = (double)s_windFrames;
                    _MESSAGE("FO4RemixPlugin: [WindAnim] frame=%llu wind=%d trees=%.1f/%zu verts=%.0f grassDraws=%.1f "
                             "radius=%.0f max=%u angle=%.3f time=%.3f WindParams=(%.3f %.3f %.3f) leafFade=(%.0f %.0f) "
                             "seq=%llu gust=%.4f gameGust=%.4f gameTimer=%.3f gustAtGameTimer=%.4f nearest=%.0f "
                             "TreeParams=(%.1f %.4f %.3f)",
                             (unsigned long long)wf, haveWind ? 1 : 0, s_windTrees / nf, g_windMeshData.size(),
                             s_windVerts / nf, s_windGrass / nf, g_config.windRadius, g_config.windMaxTrees,
                             wind[0], wind[3], windp[0], windp[1], windp[2], fadeStart, fadeEnd,
                             (unsigned long long)windSeq, s_gust, s_gustGame, s_gustGameTimer, s_gustAtGameTimer,
                             s_nearDist, s_nearTree[0], s_nearTree[2], s_nearTree[3]);
                    s_windFrames = s_windTrees = s_windVerts = s_windGrass = 0;
                }
            } else {
                s_windHaveLast = false;
            }
        }

        // ---- [Effects] particle systems ----
        // Rebuild each shown system's private mesh from the quads captured at
        // its GetRenderPasses this frame, under the same handle
        // (RefreshGeometryEXT). The mesh holds capacity quads, or with
        // [Effects] CheapParticleUpdates the live ones rounded up to a size
        // step (ParticleUpload::ChooseQuads). Unused quads collapse onto the
        // first particle (zero area, tight bound). A system with no live
        // particles, or no fresh capture, is not drawn.
        // [Effects] RasterSmoke: a system ParticleRoute sends to the raster
        // pass keeps its live quads only (no padding) and is drawn with
        // DrawParticleBatch in the draw loop instead of being refreshed.
        const PerfClock::time_point tParticles0 = PerfClock::now();
        PerfClock::time_point tGlow0 = tParticles0;
        {
            static std::vector<remixapi_HardcodedVertex> s_quads;
            static uint64_t s_fxLogFrame = 0;
            static uint64_t s_refreshes = 0, s_refreshFails = 0, s_liveQuads = 0;
            // [Effects] particle upload: what the refreshes sent, against the
            // full size the systems would send without CheapParticleUpdates.
            static uint64_t s_uploadFrames = 0, s_sentQuads = 0, s_fullQuads = 0;
            static uint64_t s_sentBytes = 0, s_fullBytes = 0, s_sizeChanges = 0;
            ++s_uploadFrames;
            const bool cheapParticles = g_config.effectsCheapParticleUpdates;
            // The runtime half of CheapParticleUpdates, queued when the setting
            // changes. A runtime without these options logs one failed key.
            static int s_cheapRuntime = -1;
            if (s_cheapRuntime != (cheapParticles ? 1 : 0)) {
                s_cheapRuntime = cheapParticles ? 1 : 0;
                QueueConfigVariable("rtx.hostImport.refreshGeometryInPlace", cheapParticles ? "True" : "False");
                QueueConfigVariable("rtx.rebuildParticleBlas", cheapParticles ? "True" : "False");
            }
            const uint64_t fxFrame = Diagnostics::CurrentFrameIndex();
            const bool rasterSmoke = g_config.effectsRasterSmoke;
            const bool rasterRuntime = RemixAPI::SupportsParticleBatches();
            const bool smokeInReflections = g_config.effectsSmokeInReflections;
            const bool secondaryRuntime = RemixAPI::SupportsSecondaryRaysOnly();
            // The PSR step cap while traced copies are sent, queued when the
            // state changes (the runtime default, 128, otherwise).
            {
                static int s_psrSteps = -1;
                const int want = (rasterSmoke && rasterRuntime && smokeInReflections && secondaryRuntime)
                    ? ParticleRoute::kSecondaryPsrMaxSteps : ParticleRoute::kDefaultPsrMaxSteps;
                if (s_psrSteps != want && (s_psrSteps != -1 || want != ParticleRoute::kDefaultPsrMaxSteps)) {
                    QueueConfigVariable("rtx.unorderedResolve.psrMaxSteps", std::to_string(want).c_str());
                }
                s_psrSteps = want;
            }
            for (auto& [phash, pm] : g_particleMeshData) {
                // [Effects] Particles is live: off hides every system at once.
                if (!g_config.effectsParticles) { pm.liveQuads = 0; continue; }
                if (fxStale.count(phash)) { pm.liveQuads = 0; continue; }
                auto dIt = g_drawables.find(phash);
                if (dIt == g_drawables.end() || !dIt->second.meshHandle) continue;

                // This frame's route. A texture the runtime maps into another
                // albedo (VNextTextures, palette lookups) is sampled as made,
                // which exists once the system's material does.
                bool textureReady = false;
                if (pm.routeClass == ParticleRoute::Reason::Raster && rasterSmoke && rasterRuntime) {
                    auto tIt = g_textureHandles.find(pm.textureHash);
                    textureReady = tIt != g_textureHandles.end() && tIt->second.handle && pm.rasterTexture != 0;
                    if (textureReady && pm.rasterMapped) {
                        auto mIt = g_materialCache.find(dIt->second.materialHash);
                        textureReady = mIt != g_materialCache.end() && mIt->second.handle;
                    }
                }
                const bool raster = ParticleRoute::UseRaster(pm.routeClass, rasterSmoke, rasterRuntime, textureReady);
                const bool secondary = ParticleRoute::UseSecondaryCopy(raster, smokeInReflections, secondaryRuntime,
                                                                       pm.playerOwned);
                if (pm.raster != raster || pm.secondary != secondary) {
                    // Back to traced, the mesh still holds the quads of the
                    // last traced refresh, so it waits for a fresh capture.
                    // The same when the traced copy starts or stops.
                    pm.rasterVertices.clear();
                    pm.liveQuads = 0;
                    pm.raster = raster;
                    pm.secondary = secondary;
                }

                if (!::Effects::TakeParticles(phash, pm.lastFrame, pm.capacity, s_quads)) {
                    // No new capture: a system the engine skipped this frame
                    // (held while the scene is paused, like the stale sets).
                    if (sceneFiring && fxFrame > pm.appliedAt + kEffectStaleAgeFrames) {
                        pm.liveQuads = 0;
                    }
                    continue;
                }
                pm.appliedAt = fxFrame;
                if (raster) {
                    pm.rasterVertices.resize(s_quads.size());
                    const size_t quads = ParticleRoute::CopyLiveQuads(s_quads.data(), s_quads.size() / 4,
                                                                      pm.rasterVertices.data());
                    pm.rasterVertices.resize(quads * 4);
                    pm.liveQuads = (uint32_t)quads;
                    if (!secondary) continue;
                    // [Effects] SmokeInReflections: the traced copy below gets
                    // the same live quads, without padding, so the runtime can
                    // make billboards of them (a zero-area dead quad rejects
                    // the whole system). Its mesh size follows the live count.
                    const size_t kept = ParticleRoute::CompactLiveQuads(s_quads.data(), s_quads.size() / 4);
                    s_quads.resize(kept * 4);
                    if (kept == 0) continue;
                }
                if (!raster) pm.liveQuads = (uint32_t)(s_quads.size() / 4);
                if (pm.liveQuads == 0) continue;
                auto matIt = g_materialCache.find(dIt->second.materialHash);
                if (matIt == g_materialCache.end() || !matIt->second.handle) {
                    pm.liveQuads = 0;
                    continue;
                }
                const size_t live = s_quads.size();
                const uint32_t fullQuads = (uint32_t)(pm.vertices.size() / 4);
                const uint32_t sendQuads = secondary
                    ? (uint32_t)(live / 4)
                    : cheapParticles
                    ? ParticleUpload::ChooseQuads(pm.liveQuads, pm.sentQuads, fullQuads)
                    : fullQuads;
                if (secondary) {
                    ++s_secondarySystems;
                    s_secondaryQuads += sendQuads;
                    if (sendQuads > ParticleRoute::kSecondaryBillboardMaxQuads) ++s_secondaryOverBillboards;
                }
                const size_t sendVerts = (size_t)sendQuads * 4;
                std::copy(s_quads.begin(), s_quads.end(), pm.vertices.begin());
                remixapi_HardcodedVertex pad = s_quads[0];
                pad.color &= 0x00FFFFFFu;
                std::fill(pm.vertices.begin() + live, pm.vertices.begin() + sendVerts, pad);
                if (!CheckMeshPositions("particleRefresh", phash, nullptr, nullptr,
                                        0, pm.vertices.data(),
                                        (uint32_t)sendVerts)) {
                    pm.liveQuads = 0;
                    continue;
                }
                s_liveQuads += pm.liveQuads;
                if (pm.sentQuads != 0 && pm.sentQuads != sendQuads) ++s_sizeChanges;
                pm.sentQuads = sendQuads;
                s_sentQuads += sendQuads;
                s_fullQuads += fullQuads;
                s_sentBytes += ParticleUpload::RefreshBytes(sendQuads, sizeof(remixapi_HardcodedVertex));
                s_fullBytes += ParticleUpload::RefreshBytes(fullQuads, sizeof(remixapi_HardcodedVertex));

                remixapi_MeshInfoSurfaceTriangles surface = {};
                surface.vertices_values = pm.vertices.data();
                surface.vertices_count  = (uint32_t)sendVerts;
                surface.indices_values  = pm.indices.data();
                surface.indices_count   = sendQuads * 6;
                surface.skinning_hasvalue = 0;
                surface.material = matIt->second.handle;
                remixapi_MeshInfoRefreshGeometryEXT refreshExt = {};
                refreshExt.sType = REMIXAPI_STRUCT_TYPE_MESH_INFO_REFRESH_GEOMETRY_EXT;
                remixapi_MeshInfo meshInfo = {};
                meshInfo.sType = REMIXAPI_STRUCT_TYPE_MESH_INFO;
                meshInfo.pNext = &refreshExt;
                meshInfo.hash  = (uint64_t)dIt->second.meshHandle;
                meshInfo.surfaces_values = &surface;
                meshInfo.surfaces_count  = 1;
                remixapi_MeshHandle sameHandle = nullptr;
                remixapi_ErrorCode meshStatus = REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
                RemixCallGuarded("CreateMesh(particleRefresh)",
                                 [&] { meshStatus = api->CreateMesh(&meshInfo, &sameHandle); });
                if (meshStatus != REMIXAPI_ERROR_CODE_SUCCESS) {
                    ++s_refreshFails;
                    pm.liveQuads = 0;
                } else {
                    ++s_refreshes;
                    if (!raster) {
                        const size_t slot = pm.routeClass == ParticleRoute::Reason::Raster
                            ? kTracedSlots - 1 : (size_t)pm.routeClass;
                        ++s_tracedSystemsBy[slot];
                        s_tracedQuadsBy[slot] += pm.liveQuads;
                        // How wide each live quad looks from the camera (a dead
                        // quad has no alpha and is skipped).
                        for (size_t q = 0; q + 3 < live; q += 4) {
                            const remixapi_HardcodedVertex* c = &s_quads[q];
                            if (((c[0].color | c[1].color | c[2].color | c[3].color) & 0xFF000000u) == 0) continue;
                            float w2 = 0.0f, h2 = 0.0f, d2 = 0.0f;
                            for (int k = 0; k < 3; ++k) {
                                const float dw = c[1].position[k] - c[0].position[k];
                                const float dh = c[3].position[k] - c[0].position[k];
                                const float dc = 0.5f * (c[0].position[k] + c[2].position[k]) - cam.position[k];
                                w2 += dw * dw; h2 += dh * dh; d2 += dc * dc;
                            }
                            const float size = std::sqrt((std::max)(w2, h2));
                            const float dist = std::sqrt(d2);
                            const float deg = 2.0f * std::atan2(0.5f * size, (std::max)(dist, 1.0f)) * 57.29578f;
                            if (deg > 30.0f) ++s_tracedWideQuads;
                            if (deg > s_tracedWidestDeg) {
                                s_tracedWidestDeg = deg;
                                s_tracedWidestSize = size;
                                s_tracedWidestDist = dist;
                            }
                        }
                    }
                }
            }
            tGlow0 = PerfClock::now();
            // [Effects] FalloffShells / LiveMeshes: each shown effect mesh's
            // vertex alpha takes the effect shader's view-angle falloff
            // (vmFalloffOpacity's formula, per vertex) and the live alpha;
            // a live mesh also takes the live base colour, emissive multiple
            // (as a ratio to the submitted one, at most 1) and UV offset and
            // scale. The mesh is refreshed in place.
            // Only a mesh that looks different from the one the runtime has is
            // sent: every refresh uploads its vertices and refits its BLAS.
            struct FxVertex { uint32_t color; float uv[2]; };
            static std::vector<FxVertex> s_fxVertices;
            static uint64_t s_fxSent = 0, s_fxSame = 0, s_fxTooSmall = 0, s_fxPicture = 0, s_fxColour = 0;
            for (auto& [fhash, fm] : g_falloffMeshData) {
                if (fxStale.count(fhash)) continue;
                auto dIt = g_drawables.find(fhash);
                if (dIt == g_drawables.end() || !dIt->second.meshHandle) continue;
                const DrawableInstance& inst = dIt->second;
                auto matIt = g_materialCache.find(inst.materialHash);
                if (matIt == g_materialCache.end() || !matIt->second.handle) continue;
                const float (*M)[4] = inst.worldTransform;
                const SemanticCapture::EffectLive* live = nullptr;
                if (fm.live) {
                    auto lIt = fxLive.find(fhash);
                    if (lIt != fxLive.end()) live = &lIt->second;
                }
                float fo[4];
                memcpy(fo, fm.falloff, sizeof(fo));
                if (live && fm.hasFalloff) memcpy(fo, live->falloff, sizeof(fo));
                const float start = fo[0], stop = fo[1];
                const float so = fo[2], eo = fo[3];
                float alphaMul = 1.0f;
                if (inst.animatedAlpha) {
                    auto aIt = fxAlpha.find(fhash);
                    if (aIt != fxAlpha.end()) alphaMul = (float)((aIt->second >> 8) & 0xFFu) / 255.0f;
                }
                float rgbMul[3] = { 1.0f, 1.0f, 1.0f };
                if (live && fm.liveColor) {
                    const float ratio = fm.scale > 0.0f
                        ? std::clamp(live->scale / fm.scale, 0.0f, 1.0f)
                        : 1.0f;
                    for (int k = 0; k < 3; ++k) {
                        const float c0 = std::clamp(fm.color[k], 0.0f, 1.0f);
                        // The base vertex colour holds the submitted colour:
                        // scale it to the live one (from the raw stream when
                        // the submitted channel was 0).
                        rgbMul[k] = std::clamp(live->color[k], 0.0f, 1.0f) * ratio;
                        if (c0 > 0.0f) rgbMul[k] /= c0;
                    }
                }
                const bool newMaterial = fm.sentMaterial != matIt->second.handle;
                bool pictureMoved = false, colourChanged = false;
                // [Effects] SkipBelowPixels: a step of its scrolling picture too small to
                // see waits until it adds up. Behind the camera only mirrors and indirect
                // light see the shape: coarser steps there.
                if (!fm.measured) {
                    fm.measured = true;
                    fm.extent = EffectStep::Measure(fm.base.size(), fm.indices.data(), fm.indices.size(),
                                                    [&](size_t i) { return fm.base[i].position; },
                                                    [&](size_t i) { return fm.base[i].texcoord; });
                }
                float toMiddle[3], size = 0.0f;
                for (int r = 0; r < 3; ++r) {
                    const float* c = fm.extent.center;
                    toMiddle[r] = M[r][3] + M[r][0] * c[0] + M[r][1] * c[1] + M[r][2] * c[2] - cam.position[r];
                    size += M[r][0] * M[r][0];
                }
                size = std::sqrt(size);
                const float away = std::sqrt(toMiddle[0] * toMiddle[0] + toMiddle[1] * toMiddle[1] + toMiddle[2] * toMiddle[2]);
                const bool behind = !inst.isSkinned && !inst.isViewModel &&
                    toMiddle[0] * cam.forward[0] + toMiddle[1] * cam.forward[1] + toMiddle[2] * cam.forward[2] <
                        -fm.extent.radius * size;
                const int colourStep = behind && g_config.effectsSkipBelowPixels > 0.0f ? 8 : 1;
                float uvStep[2] = { 0.0f, 0.0f };
                s_fxVertices.resize(fm.base.size());
                for (size_t i = 0; i < fm.base.size(); ++i) {
                    const remixapi_HardcodedVertex& b = fm.base[i];
                    float opacity = 1.0f;
                    if (fm.hasFalloff) {
                        float p[3], n[3], v[3];
                        for (int r = 0; r < 3; ++r) {
                            p[r] = M[r][3] + M[r][0] * b.position[0] + M[r][1] * b.position[1] +
                                   M[r][2] * b.position[2];
                            n[r] = M[r][0] * b.normal[0] + M[r][1] * b.normal[1] + M[r][2] * b.normal[2];
                            v[r] = cam.position[r] - p[r];
                        }
                        const float nl = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
                        const float vl = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
                        opacity = so;
                        if (nl > 1.0e-6f && vl > 1.0e-6f && start != stop) {
                            const float c = std::fabs(n[0] * v[0] + n[1] * v[1] + n[2] * v[2]) / (nl * vl);
                            const float t = std::clamp((c - start) / (stop - start), 0.0f, 1.0f);
                            opacity = so + (eo - so) * t;
                        }
                    }
                    opacity = std::clamp(opacity * alphaMul, 0.0f, 1.0f);
                    const uint32_t a = (uint32_t)((float)(b.color >> 24) * opacity + 0.5f);
                    uint32_t rgb = b.color & 0x00FFFFFFu;
                    if (live && fm.liveColor) {
                        rgb = 0;
                        for (int k = 0; k < 3; ++k) {
                            const uint32_t sh = 16u - 8u * (uint32_t)k;
                            const float ch = (float)((b.color >> sh) & 0xFFu);
                            const float c0 = std::clamp(fm.color[k], 0.0f, 1.0f);
                            // A channel submitted at 0 lost the stream's value: take white.
                            const float src = c0 > 0.0f ? ch : 255.0f;
                            rgb |= (uint32_t)std::clamp(src * rgbMul[k] + 0.5f, 0.0f, 255.0f) << sh;
                        }
                    }
                    FxVertex& now = s_fxVertices[i];
                    const remixapi_HardcodedVertex& sent = fm.vertices[i];
                    now = { rgb | (a << 24), { sent.texcoord[0], sent.texcoord[1] } };
                    if (live && !fm.rawUv.empty()) {
                        now.uv[0] = fm.rawUv[i * 2] * live->uvScale[0] + live->uvOffset[0];
                        now.uv[1] = fm.rawUv[i * 2 + 1] * live->uvScale[1] + live->uvOffset[1];
                    }
                    // A step of one in 255 against what was sent stays unsent: it cannot
                    // be seen, and it never adds up.
                    for (int k = 0; k < 2; ++k) uvStep[k] = (std::max)(uvStep[k], std::fabs(now.uv[k] - sent.texcoord[k]));
                    for (uint32_t sh = 0; !colourChanged && sh < 32; sh += 8) {
                        const int d = (int)((now.color >> sh) & 0xFFu) - (int)((sent.color >> sh) & 0xFFu);
                        colourChanged = d > colourStep || d < -colourStep;
                    }
                }
                if (uvStep[0] != 0.0f || uvStep[1] != 0.0f) {
                    const float limit = g_config.effectsSkipBelowPixels * (behind ? 8.0f : 1.0f);
                    pictureMoved = inst.isSkinned || inst.isViewModel || !(limit > 0.0f) ||
                                   !(EffectStep::Pixels(fm.extent, uvStep[0], uvStep[1], size, away, cam.fovY) < limit);
                    if (!pictureMoved && !colourChanged && !newMaterial) { ++s_fxTooSmall; continue; }
                }
                if (!pictureMoved && !colourChanged && !newMaterial) { ++s_fxSame; continue; }
                if (pictureMoved) ++s_fxPicture;
                else if (colourChanged) ++s_fxColour;
                ++fm.sentInWindow;
                for (size_t i = 0; i < fm.base.size(); ++i) {
                    fm.vertices[i].color = s_fxVertices[i].color;
                    fm.vertices[i].texcoord[0] = s_fxVertices[i].uv[0];
                    fm.vertices[i].texcoord[1] = s_fxVertices[i].uv[1];
                }
                remixapi_MeshInfoSurfaceTriangles surface = {};
                surface.vertices_values = fm.vertices.data();
                surface.vertices_count  = (uint32_t)fm.vertices.size();
                surface.indices_values  = fm.indices.data();
                surface.indices_count   = (uint32_t)fm.indices.size();
                surface.skinning_hasvalue = 0;
                surface.material = matIt->second.handle;
                remixapi_MeshInfoRefreshGeometryEXT refreshExt = {};
                refreshExt.sType = REMIXAPI_STRUCT_TYPE_MESH_INFO_REFRESH_GEOMETRY_EXT;
                remixapi_MeshInfo meshInfo = {};
                meshInfo.sType = REMIXAPI_STRUCT_TYPE_MESH_INFO;
                meshInfo.pNext = &refreshExt;
                meshInfo.hash  = (uint64_t)inst.meshHandle;
                meshInfo.surfaces_values = &surface;
                meshInfo.surfaces_count  = 1;
                remixapi_MeshHandle sameHandle = nullptr;
                remixapi_ErrorCode status = REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
                RemixCallGuarded("CreateMesh(falloffRefresh)",
                                 [&] { status = api->CreateMesh(&meshInfo, &sameHandle); });
                // A refused refresh is tried again next frame.
                fm.sentMaterial = status == REMIXAPI_ERROR_CODE_SUCCESS ? matIt->second.handle : nullptr;
                ++s_fxSent;
            }
            if (fxFrame >= s_fxLogFrame + 600) {
                s_fxLogFrame = fxFrame;
                const ::Effects::Stats st = ::Effects::ConsumeStats();
                if (s_fxSent + s_fxSame + s_fxTooSmall != 0) {
                    // The shapes sent most often, to see what to look at next.
                    std::vector<std::pair<uint32_t, uint64_t>> most;
                    for (auto& [fhash, fm] : g_falloffMeshData) {
                        if (fm.sentInWindow) most.emplace_back(fm.sentInWindow, fhash);
                        fm.sentInWindow = 0;
                    }
                    const size_t top = (std::min)(most.size(), (size_t)5);
                    std::partial_sort(most.begin(), most.begin() + top, most.end(), std::greater<>());
                    std::string names;
                    for (size_t i = 0; i < top; ++i) {
                        const FalloffMeshData& fm = g_falloffMeshData[most[i].second];
                        char one[128];
                        sprintf_s(one, "%s\"%s\" %ux (%zu vertices)", i ? ", " : "", fm.name, most[i].first, fm.base.size());
                        names += one;
                    }
                    _MESSAGE("FO4RemixPlugin: [Effects] glow and mist shapes over the window: %llu refreshes sent (%llu "
                             "their picture moved, %llu colour or opacity), %llu left out (nothing changed), %llu left out "
                             "(moved less than %.2f pixels), %zu shapes, %zu of them sent | most: %s",
                             (unsigned long long)s_fxSent, (unsigned long long)s_fxPicture, (unsigned long long)s_fxColour,
                             (unsigned long long)s_fxSame, (unsigned long long)s_fxTooSmall, g_config.effectsSkipBelowPixels,
                             g_falloffMeshData.size(), most.size(), names.empty() ? "none" : names.c_str());
                    s_fxSent = s_fxSame = s_fxTooSmall = s_fxPicture = s_fxColour = 0;
                }
                if (g_config.effectsEnabled &&
                    (st.systemsCaptured || s_refreshes || !g_particleMeshData.empty())) {
                    _MESSAGE("FO4RemixPlugin: [Effects] window: systems=%zu captures=%llu "
                             "particles=%llu dropped=%llu faults=%llu refreshes=%llu "
                             "refreshFails=%llu quadsDrawn=%llu effectsHidden=%zu",
                             g_particleMeshData.size(),
                             (unsigned long long)st.systemsCaptured,
                             (unsigned long long)st.particlesCaptured,
                             (unsigned long long)st.particlesDropped,
                             (unsigned long long)st.captureFaults,
                             (unsigned long long)s_refreshes,
                             (unsigned long long)s_refreshFails,
                             (unsigned long long)s_liveQuads, fxStale.size());
                }
                if (g_config.effectsEnabled && s_refreshes && s_uploadFrames) {
                    const double nf = (double)s_uploadFrames;
                    _MESSAGE("FO4RemixPlugin: [Effects] particle upload over %llu frames: cheap=%d "
                             "refreshes/frame=%.1f liveQuads/frame=%.0f sentQuads/frame=%.0f "
                             "fullSizeQuads/frame=%.0f sentKiB/frame=%.1f fullSizeKiB/frame=%.1f "
                             "sizeChanges=%llu",
                             (unsigned long long)s_uploadFrames, cheapParticles ? 1 : 0,
                             s_refreshes / nf, s_liveQuads / nf, s_sentQuads / nf, s_fullQuads / nf,
                             s_sentBytes / nf / 1024.0, s_fullBytes / nf / 1024.0,
                             (unsigned long long)s_sizeChanges);
                }
                if (g_config.effectsEnabled && (rasterSmoke || s_rasterSystems || s_rasterFails) &&
                    s_uploadFrames) {
                    // Path traced systems and quads, against those the raster particle pass drew.
                    const double nf = (double)s_uploadFrames;
                    uint32_t rasterClass = 0;
                    for (const auto& kv : g_particleMeshData) {
                        if (kv.second.routeClass == ParticleRoute::Reason::Raster) ++rasterClass;
                    }
                    _MESSAGE("FO4RemixPlugin: [Effects] particle routes over %llu frames: RasterSmoke=%d "
                             "runtime=%d raster systems/frame=%.1f quads/frame=%.0f fails=%llu | "
                             "traced systems/frame=%.1f quads/frame=%.0f | smoke-class systems=%u of %zu",
                             (unsigned long long)s_uploadFrames, rasterSmoke ? 1 : 0, rasterRuntime ? 1 : 0,
                             s_rasterSystems / nf, s_rasterQuads / nf, (unsigned long long)s_rasterFails,
                             s_refreshes / nf, s_liveQuads / nf, rasterClass, g_particleMeshData.size());
                    // Why the traced ones stay traced, and how big they look.
                    std::string why;
                    for (size_t r = 0; r < kTracedSlots; ++r) {
                        if (!s_tracedSystemsBy[r]) continue;
                        char part[96];
                        sprintf_s(part, "%s%s %.1f/%.0f", why.empty() ? "" : ", ",
                                  r + 1 == kTracedSlots ? "smoke fallback" : ParticleRoute::ReasonName((ParticleRoute::Reason)r),
                                  s_tracedSystemsBy[r] / nf, s_tracedQuadsBy[r] / nf);
                        why += part;
                    }
                    _MESSAGE("FO4RemixPlugin: [Effects] traced particles by reason (systems/quads per frame): %s | "
                             "widest traced quad %.0f deg (%.0f units at %.0f) | quads over 30 deg/frame=%.1f",
                             why.empty() ? "none" : why.c_str(), s_tracedWidestDeg, s_tracedWidestSize,
                             s_tracedWidestDist, s_tracedWideQuads / nf);
                }
                for (size_t r = 0; r < kTracedSlots; ++r) s_tracedSystemsBy[r] = s_tracedQuadsBy[r] = 0;
                s_tracedWidestDeg = s_tracedWidestSize = s_tracedWidestDist = 0.0f;
                s_tracedWideQuads = 0;
                if (g_config.effectsEnabled && (smokeInReflections || s_secondarySystems) && s_uploadFrames) {
                    const double nf = (double)s_uploadFrames;
                    _MESSAGE("FO4RemixPlugin: [Effects] smoke in reflections over %llu frames: SmokeInReflections=%d "
                             "runtime=%d traced copies/frame=%.1f quads/frame=%.0f over billboard limit=%llu",
                             (unsigned long long)s_uploadFrames, smokeInReflections ? 1 : 0, secondaryRuntime ? 1 : 0,
                             s_secondarySystems / nf, s_secondaryQuads / nf,
                             (unsigned long long)s_secondaryOverBillboards);
                }
                s_secondarySystems = s_secondaryQuads = s_secondaryOverBillboards = 0;
                s_rasterSystems = s_rasterQuads = s_rasterFails = 0;
                s_refreshes = s_refreshFails = s_liveQuads = 0;
                s_uploadFrames = s_sentQuads = s_fullQuads = s_sentBytes = s_fullBytes = s_sizeChanges = 0;
            }
        }

        if (PerfLog::Enabled()) {
            PerfLog::AddPhaseNs(PerfLog::Phase::OfBucketParticles, nsSince(tParticles0, tGlow0));
            PerfLog::AddPhaseNs(PerfLog::Phase::OfBucketGlow, nsSince(tGlow0, PerfClock::now()));
        }

        // ---- Dirty-driven scene: mode, config epoch, poses ----
        // (See SceneBucket.) Mode needs the retained path and keep-retained
        // culling; otherwise every bucket is rebuilt per frame as before.
        const bool vmCategoryTag = g_config.viewModelEnabled && g_config.viewModelCategoryTag;
        // [Skinning] SyncRigidAttachments: poses of rigid actor attachments
        // bypass the deadband (both pose-apply sites below).
        const bool syncRigid = g_config.skinnedSyncRigidAttachments;
        const RemixAPI::RetainedApi* retainedForMode =
            g_config.retainedInstances ? RemixAPI::GetRetainedApi() : nullptr;
        const bool dirtyMode = g_config.dirtyDrivenScene && retainedForMode &&
                               g_config.cullingKeepRetained;
        // With static buckets retained through culling, a per-frame
        // DrawInstance (skinned, view model, effects) is left out only when
        // it is hidden or gone. The runtime renders an undrawn instance until
        // rtx.numFramesToKeepInstances frames have passed, so it is set to 1:
        // the instance leaves the first frame it is not drawn. Retained
        // registrations are stamped every frame, visible or hidden, and do
        // not depend on it. Queued once per session, over any rtx.conf value.
        if (retainedForMode && g_config.cullingKeepRetained) {
            static bool s_keepInstancesQueued = false;
            if (!s_keepInstancesQueued) {
                s_keepInstancesQueued = true;
                QueueConfigVariable("rtx.numFramesToKeepInstances", "1");
                _MESSAGE("FO4RemixPlugin: [Retained] rtx.numFramesToKeepInstances -> 1 "
                         "(per-frame draws leave the frame they stop)");
            }
        }
        // Scene-wide re-emission triggers: entering the mode, and the
        // record inputs that are not per drawable.
        struct SceneEpoch {
            bool mirrorBase, vertexColors;
            bool operator!=(const SceneEpoch& o) const {
                return mirrorBase != o.mirrorBase || vertexColors != o.vertexColors;
            }
        };
        static SceneEpoch s_sceneEpoch = {};
        const SceneEpoch sceneEpoch{ g_config.batchedMirrorBase, g_config.vertexColorsEnabled };
        static uint64_t s_sceneVerifyCountdown = 0;
        static uint32_t s_sceneVerifySlices = 1, s_sceneVerifySlicesLeft = 0;
        if (g_sceneVmTag != vmCategoryTag) {
            // Bucket keys changed. Kept current in both modes so switching
            // into the dirty-driven path never starts from stale keys.
            SceneRebuildAll(vmCategoryTag, currentFrame);
        }
        if (dirtyMode) {
            if (!g_sceneModeActive || s_sceneEpoch != sceneEpoch) {
                for (auto& kv : g_sceneBuckets) SceneMarkDirty(kv.second);
            }
            // Verify pass ([Performance] DirtySceneVerifyFrames): check the
            // membership structure against g_drawables, and re-emit every
            // clean static bucket as a probe -- a probe that changes
            // anything in the runtime means a missed dirty mark.
            const uint32_t verifyEvery = g_config.dirtySceneVerifyFrames;
            bool verifyDue = false;
            if (verifyEvery == 0) {
                s_sceneVerifyCountdown = 0;
                s_sceneVerifySlicesLeft = 0;
            } else {
                if (s_sceneVerifyCountdown == 0 || s_sceneVerifyCountdown > verifyEvery) {
                    s_sceneVerifyCountdown = verifyEvery;
                }
                verifyDue = --s_sceneVerifyCountdown == 0;
            }
            // [Performance] DirtySceneVerifySlices: the probe is spread over
            // consecutive frames (a slice = the buckets whose key hash falls
            // in it); the membership check runs once, on the first slice.
            if (verifyDue) {
                s_sceneVerifySlices     = (std::max)(1u, g_config.dirtySceneVerifySlices);
                s_sceneVerifySlicesLeft = s_sceneVerifySlices;
            }
            if (s_sceneVerifySlicesLeft > 0) {
                sceneVerifyFrame = true;
                const uint32_t slice = s_sceneVerifySlices - s_sceneVerifySlicesLeft;
                --s_sceneVerifySlicesLeft;
                bool probe = true;
                if (verifyDue) {
                    sceneVerifyPassStart = true;
                    sceneMisfiled = SceneCountMisfiled();
                    if (sceneMisfiled != 0) {
                        SceneRebuildAll(vmCategoryTag, currentFrame);
                        s_sceneVerifySlicesLeft = 0;  // everything was just re-emitted
                        probe = false;
                    }
                }
                if (probe) {
                    const auto keyHash = g_sceneBuckets.hash_function();
                    for (auto& kv : g_sceneBuckets) {
                        SceneBucket& b = kv.second;
                        if (b.dirty || SceneFullDynamic(b) || b.members.empty()) continue;
                        if (s_sceneVerifySlices > 1 &&
                            (uint64_t)keyHash(kv.first) % s_sceneVerifySlices != slice) {
                            continue;
                        }
                        SceneMarkDirty(b);
                        b.verifyProbe = true;
                    }
                }
            }
            // Poses for static members. Applied here, as the per-drawable
            // pass does for everything else, and only a transform that
            // actually changed dirties its bucket.
            for (const auto& [poseHash, pose] : livePoses) {
                auto dIt = g_drawables.find(poseHash);
                if (dIt == g_drawables.end()) continue;
                DrawableInstance& inst = dIt->second;
                if (!inst.inScene) continue;
                auto bIt = g_sceneBuckets.find(inst.sceneKey);
                if (bIt == g_sceneBuckets.end() || SceneFullDynamic(bIt->second)) {
                    continue;  // dynamic bucket: the per-drawable pass applies it
                }
                inst.everAnimated = true;
                if (inst.isSkinned || inst.composedTransform) continue;
                float next[3][4];
                for (int r = 0; r < 3; ++r) {
                    for (int c = 0; c < 4; ++c) next[r][c] = pose[r * 4 + c];
                }
                // Synced rigid attachments move with the bones every frame:
                // any bit change goes out (a held sub-deadband step would
                // make the part trail the skinned body).
                const bool exactPose = syncRigid && inst.isActorAttached;
                if (exactPose ? memcmp(next, inst.worldTransform, sizeof(next)) != 0
                              : PoseMoved(next, inst.worldTransform)) {
                    if (!inst.movedNoted) { inst.movedNoted = true; ProjectedDecals::NoteMoved(poseHash); }
                    memcpy(inst.worldTransform, next, sizeof(next));
                    SceneMarkDirty(bIt->second);
                } else if (memcmp(next, inst.worldTransform, sizeof(next)) != 0) {
                    ++g_poseDeadbandHeld;  // sub-deadband noise: keep the sent bits
                }
            }
        } else if (g_sceneModeActive) {
            // Leaving the mode: hand every registration back to the
            // per-frame bookkeeping (the full pass re-emits them all below).
            for (auto& kv : g_sceneBuckets) SceneReleaseRetained(kv.second, currentFrame);
        }
        g_sceneModeActive = dirtyMode;
        s_sceneEpoch = sceneEpoch;

        // [Diagnostics] BucketTransformDump: every 600 frames, log up to N
        // batched buckets as they are submitted (see buildRecord). In the
        // dirty-driven mode clean static buckets are not rebuilt, so the dump
        // frame re-emits up to N of them as verify probes -- merge buckets
        // (composed members) first, since those are the placement suspects.
        uint32_t bucketDumpLeft = 0;
        if (g_config.bucketTransformDump > 0 && (currentFrame % 600) == 0) {
            bucketDumpLeft = g_config.bucketTransformDump;
            if (dirtyMode) {
                uint32_t marked = 0;
                for (int pass = 0; pass < 2 && marked < bucketDumpLeft; ++pass) {
                    for (auto& kv : g_sceneBuckets) {
                        if (marked >= bucketDumpLeft) break;
                        SceneBucket& b = kv.second;
                        if (b.dirty || SceneFullDynamic(b) || b.members.size() < 2) continue;
                        bool composed = false;
                        for (const DrawableInstance* m : b.members) {
                            if (m->composedTransform) { composed = true; break; }
                        }
                        if (pass == 0 && !composed) continue;
                        SceneMarkDirty(b);
                        b.verifyProbe = true;
                        ++marked;
                    }
                }
            }
            _MESSAGE("FO4RemixPlugin: [BucketDump] frame %llu: dumping up to %u batched buckets "
                     "(mirrorBase=%d dirtyMode=%d)",
                     (unsigned long long)currentFrame, bucketDumpLeft,
                     g_config.batchedMirrorBase ? 1 : 0, dirtyMode ? 1 : 0);
        }

        // Worldspace LOD chunk spatial filter: skip drawing chunks whose
        // coverage area contains the player. The in-cell static refs render
        // the player's immediate area at full detail; rendering the chunk
        // on top causes the visible up-close low-quality overlay symptom.
        // playerWorldPos is in raw Beth coords (camera.cpp populates it
        // directly from the player ref's pos at +0xD0).
        const float playerX = cam.playerWorldPos[0];
        const float playerY = cam.playerWorldPos[1];

        // Frustum + keep-radius cull precompute (2026-07-21). Rationale: in
        // a path tracer, off-screen geometry still matters (shadows,
        // reflections, GI from behind the camera), so a classic frustum cull
        // would visibly break lighting. Split the difference: everything
        // within FrustumKeepRadius of the camera renders regardless of view
        // direction (the local neighborhood that actually shows up in
        // secondary rays), and only OUTSIDE that sphere do we drop
        // drawables whose world AABB sits fully outside a margin-expanded
        // view frustum. Skipped drawables keep every Remix handle warm --
        // unlike the pressure-parking tiers nothing is released, so
        // re-entry on a camera turn costs one DrawInstance, not a
        // re-resolve. The win is a smaller TLAS (fewer instances every ray
        // traverses) and fewer BLAS builds for off-screen streaming.
        //
        // Two plane sets for angular hysteresis: the OUTER set (half-angles
        // + full margin) flips visible->culled; the INNER set (+half
        // margin) flips culled->visible. Between the boundaries an entry
        // keeps its previous state, so edge jitter can't flap bucket
        // membership (same idea as the pressure-parking angular margin).
        // Both sets are wider than the real frustum -- nothing on screen is
        // ever culled. 5 planes each: near + 4 sides; a far plane is
        // deliberately absent (distance is the far-cull / parking tiers'
        // job).
        struct CullPlane { float nx, ny, nz, d; };
        CullPlane cullOuter[5], cullInner[5];
        bool frustumCullActive = false;
        float keepRadiusSq = 0.0f;
        if (!dirtyMode && g_config.cullingFrustumEnabled && cam.valid && cam.fovY > 1.0f) {
            const float kDegToRad = 3.14159265358979323846f / 180.0f;
            const float halfV0 = 0.5f * cam.fovY * kDegToRad;
            const float aspect = (cam.aspectRatio > 0.01f) ? cam.aspectRatio
                                                           : (16.0f / 9.0f);
            const float halfH0 = atanf(tanf(halfV0) * aspect);
            const float marginOuter =
                (std::max)(g_config.cullingFrustumFovMarginDeg, 1.0f) * kDegToRad;
            const auto buildPlanes = [&](float margin, CullPlane out[5]) {
                // Half-angles saturate just under 90 degrees; at the cap the
                // corresponding planes stop culling anything (a >=180-degree
                // "frustum" has no outside on that axis), which fails safe.
                const float kMaxHalf = 1.55f;  // ~88.8 deg
                const float hv = (std::min)(halfV0 + margin, kMaxHalf);
                const float hh = (std::min)(halfH0 + margin, kMaxHalf);
                const float* F = cam.forward;
                const float* U = cam.up;
                const float* R = cam.right;
                // Inward-pointing unit normals through the camera position:
                // near = forward; sides tilt forward by sin(half-angle).
                const float n[5][3] = {
                    { F[0], F[1], F[2] },
                    { F[0]*sinf(hv) - U[0]*cosf(hv), F[1]*sinf(hv) - U[1]*cosf(hv), F[2]*sinf(hv) - U[2]*cosf(hv) },  // top
                    { F[0]*sinf(hv) + U[0]*cosf(hv), F[1]*sinf(hv) + U[1]*cosf(hv), F[2]*sinf(hv) + U[2]*cosf(hv) },  // bottom
                    { F[0]*sinf(hh) - R[0]*cosf(hh), F[1]*sinf(hh) - R[1]*cosf(hh), F[2]*sinf(hh) - R[2]*cosf(hh) },  // right
                    { F[0]*sinf(hh) + R[0]*cosf(hh), F[1]*sinf(hh) + R[1]*cosf(hh), F[2]*sinf(hh) + R[2]*cosf(hh) },  // left
                };
                for (int p = 0; p < 5; ++p) {
                    out[p].nx = n[p][0];
                    out[p].ny = n[p][1];
                    out[p].nz = n[p][2];
                    out[p].d  = -(n[p][0] * cam.position[0] +
                                  n[p][1] * cam.position[1] +
                                  n[p][2] * cam.position[2]);
                }
            };
            buildPlanes(marginOuter, cullOuter);
            buildPlanes(0.5f * marginOuter, cullInner);
            keepRadiusSq = g_config.cullingFrustumKeepRadius *
                           g_config.cullingFrustumKeepRadius;
            frustumCullActive = true;
        }

        // On-screen test for the LOD-chunk stale-fire filter ([Culling]
        // LodChunkStaleOnScreenOnly). The engine stops drawing a chunk both
        // when its cells attach at full detail (a real hide) and when the
        // chunk is outside its view (its own culling). Only the first may
        // hide the chunk: acting on the second hid and re-showed chunk
        // buckets on every camera turn, and destroyed and re-created them
        // after 300 frames, each time rebuilding BLASes. So a stale verdict
        // is taken only while the chunk's world box is inside the real view
        // (plus a small guard band); off screen the last on-screen verdict
        // is held. Always computed, including in the dirty-driven mode.
        CullPlane viewPlanes[5];
        bool viewPlanesValid = false;
        if ((g_config.cullingLodChunkStaleOnScreenOnly || lodEngine) && cam.valid && cam.fovY > 1.0f) {
            const float kDegToRad = 3.14159265358979323846f / 180.0f;
            const float aspect = (cam.aspectRatio > 0.01f) ? cam.aspectRatio : (16.0f / 9.0f);
            const float margin = 3.0f * kDegToRad;
            const float kMaxHalf = 1.55f;
            const float hv = (std::min)(0.5f * cam.fovY * kDegToRad + margin, kMaxHalf);
            const float hh = (std::min)(atanf(tanf(0.5f * cam.fovY * kDegToRad) * aspect) + margin,
                                        kMaxHalf);
            const float* F = cam.forward;
            const float* U = cam.up;
            const float* R = cam.right;
            const float n[5][3] = {
                { F[0], F[1], F[2] },
                { F[0]*sinf(hv) - U[0]*cosf(hv), F[1]*sinf(hv) - U[1]*cosf(hv), F[2]*sinf(hv) - U[2]*cosf(hv) },
                { F[0]*sinf(hv) + U[0]*cosf(hv), F[1]*sinf(hv) + U[1]*cosf(hv), F[2]*sinf(hv) + U[2]*cosf(hv) },
                { F[0]*sinf(hh) - R[0]*cosf(hh), F[1]*sinf(hh) - R[1]*cosf(hh), F[2]*sinf(hh) - R[2]*cosf(hh) },
                { F[0]*sinf(hh) + R[0]*cosf(hh), F[1]*sinf(hh) + R[1]*cosf(hh), F[2]*sinf(hh) + R[2]*cosf(hh) },
            };
            for (int p = 0; p < 5; ++p) {
                viewPlanes[p].nx = n[p][0];
                viewPlanes[p].ny = n[p][1];
                viewPlanes[p].nz = n[p][2];
                viewPlanes[p].d  = -(n[p][0] * cam.position[0] + n[p][1] * cam.position[1] +
                                     n[p][2] * cam.position[2]);
            }
            viewPlanesValid = true;
        }
        // World AABB of a drawable (mesh bounds through its transform)
        // intersects the view. No bounds = treated as on screen, which keeps
        // the old behaviour for it.
        auto onScreen = [&](const DrawableInstance& inst) -> bool {
            if (!viewPlanesValid || !inst.hasBounds) return true;
            const float (&M)[3][4] = inst.worldTransform;
            float lc[3], le[3], wc[3], we[3];
            for (int i = 0; i < 3; ++i) {
                lc[i] = 0.5f * (inst.boundMin[i] + inst.boundMax[i]);
                le[i] = 0.5f * (inst.boundMax[i] - inst.boundMin[i]);
            }
            for (int r = 0; r < 3; ++r) {
                wc[r] = M[r][3] + M[r][0]*lc[0] + M[r][1]*lc[1] + M[r][2]*lc[2];
                we[r] = fabsf(M[r][0])*le[0] + fabsf(M[r][1])*le[1] + fabsf(M[r][2])*le[2];
            }
            for (int p = 0; p < 5; ++p) {
                const float dist = viewPlanes[p].nx * wc[0] + viewPlanes[p].ny * wc[1] +
                                   viewPlanes[p].nz * wc[2] + viewPlanes[p].d;
                const float rad  = fabsf(viewPlanes[p].nx) * we[0] +
                                   fabsf(viewPlanes[p].ny) * we[1] +
                                   fabsf(viewPlanes[p].nz) * we[2];
                if (dist < -rad) return false;
            }
            return true;
        };

        // Occlusion cull precompute (2026-07-21). The engine's own per-frame
        // draw stream (captured by DrawCapture before raster suppression) is
        // its visibility verdict: geometry it stopped drawing is occluded or
        // engine-frustum-culled. We copy the "drawn recently" map once here
        // (lock-free lookups below) and decide per drawable whether its
        // engine-IB key has gone stale. Two hard fail-safes: (1) a key never
        // seen is ABSENT from the map -> exempt, so a key-convention mismatch
        // makes the feature inert, never wrong; (2) if the engine barely drew
        // anything this frame (pause menu, load screen, UI-only), the whole
        // pass is suspended so nothing mass-culls. Occlusion still respects
        // the frustum keep radius -- geometry near the camera is never
        // occlusion-culled, since it can show up in secondary rays.
        // Copied on a cadence, not every OnFrame: the map can hold thousands
        // of entries and copying it under lock every frame is real Remix-
        // thread cost. A copy up to kVisSnapInterval frames stale is provably
        // safe -- the interval is far below OcclusionStaleFrames, so a
        // geometry the engine just redrew still reads as recent (age <
        // interval < threshold) and is never wrongly culled; a cull is merely
        // delayed a few frames. Persists across OnFrames on the Remix thread.
        static thread_local std::unordered_map<uint64_t, uint32_t> s_visMap;
        static thread_local uint32_t s_visFrame = 0;
        static thread_local uint32_t s_visDrawCount = 0;
        static thread_local uint32_t s_visSnapCountdown = 0;
        constexpr uint32_t kVisSnapInterval = 4;
        // Keep the draw-side stamping in lock-step with the config flag. Set
        // unconditionally (cheap atomic) so the "was drawn" map is already
        // warm by the time the cull below reads it, and stops accumulating
        // the moment the feature is toggled off.
        // Off in the dirty-driven mode: no draw reads the verdict there (see
        // the cull note on SceneBucket), so the game thread stops paying for it.
        // While stamping was off, the "drawn" map and its per-frame draw
        // count froze, so after it turns back on the verdicts are held off
        // until every key has had OcclusionStaleFrames to be re-stamped --
        // otherwise everything reads as long-unseen and mass-culls.
        const bool occlStamp = g_config.cullingOcclusionEnabled && !dirtyMode;
        static thread_local bool     s_occlStampPrev = false;
        static thread_local uint32_t s_occlWarmup = 0;
        if (occlStamp && !s_occlStampPrev) {
            s_occlWarmup = g_config.cullingOcclusionStaleFrames + kVisSnapInterval + 1;
        }
        s_occlStampPrev = occlStamp;
        DrawCapture::SetOcclusionEnabled(occlStamp);
        bool  occlusionCullActive = false;
        uint32_t occlStaleFrames = 0;
        // Occlusion needs the keep sphere too; reuse the frustum radius (both
        // are "the local neighborhood that matters to ray tracing").
        float occlKeepRadiusSq = keepRadiusSq;
        if (occlKeepRadiusSq <= 0.0f) {
            occlKeepRadiusSq = g_config.cullingFrustumKeepRadius *
                               g_config.cullingFrustumKeepRadius;
        }
        if (!dirtyMode && g_config.cullingOcclusionEnabled && cam.valid) {
            if (s_visSnapCountdown == 0) {
                DrawCapture::SnapshotVisible(s_visMap, s_visFrame, s_visDrawCount);
                s_visSnapCountdown = kVisSnapInterval;
            }
            --s_visSnapCountdown;
            // Scene-active gate: a real gameplay frame draws thousands of
            // distinct index buffers. Well below that (menus, loads, the
            // occlusion hook not yet warmed) means the "drawn" map is not a
            // trustworthy visibility verdict -- suspend rather than mass-cull.
            occlusionCullActive =
                s_visDrawCount >= g_config.cullingOcclusionMinSceneDraws &&
                s_occlWarmup == 0;
            if (s_occlWarmup > 0) --s_occlWarmup;
            occlStaleFrames = g_config.cullingOcclusionStaleFrames;
        } else {
            s_visSnapCountdown = 0;  // re-snapshot immediately when re-enabled
        }
        const uint32_t visFrame = s_visFrame;

        // Hi-Z per-item occlusion precompute (2026-07-21). The depth pyramid
        // built from the PREVIOUS collect frame's static occluders is what we
        // test this frame's occludees against (the accepted 1-frame staleness;
        // exact for static occluders). The snapshot feeding the NEXT build is
        // gathered inside the per-drawable loop below on collect frames. Persist
        // one buffer across frames on this (Remix) thread.
        struct OccluderRef {
            std::shared_ptr<const OccluderGeom> geom;
            float    xf[3][4];
            float    distSq;
        };
        static thread_local HzbOcclusion::Hzb s_hzb;
        static thread_local bool     s_hzbInited = false;
        static thread_local uint32_t s_hzbCountdown = 0;
        std::vector<OccluderRef> hzbOccluders;
        bool     hzbCullActive = false; // test occludees this frame
        bool     hzbCollect    = false; // gather + rebuild this frame
        uint32_t hzbDelay      = 0;
        float    hzbMargin     = 0.0f;
        float    hzbKeepRadiusSq = g_config.cullingHzbKeepRadius *
                                   g_config.cullingHzbKeepRadius;
        // The dirty-driven mode builds no pyramid; drop the last one so
        // leaving the mode cannot test against a stale build.
        if (dirtyMode) s_hzbInited = false;
        if (!dirtyMode && g_config.cullingHzbEnabled && cam.valid) {
            const int hw = static_cast<int>(
                (std::min)((std::max)(g_config.cullingHzbWidth, 16u), 1024u));
            const int hh = static_cast<int>(
                (std::min)((std::max)(g_config.cullingHzbHeight, 16u), 1024u));
            if (!s_hzbInited || s_hzb.Width() != hw || s_hzb.Height() != hh) {
                s_hzb.Init(hw, hh);
                s_hzbInited = true;
                s_hzbCountdown = 0; // rebuild immediately after a (re)Init
            }
            hzbCullActive = s_hzb.Ready(); // only once a build exists
            hzbDelay      = g_config.cullingHzbCullDelayFrames;
            hzbMargin     = g_config.cullingHzbDepthMargin;
            if (s_hzbCountdown == 0) {
                hzbCollect = true;
                s_hzbCountdown = (std::max)(1u, g_config.cullingHzbRebuildInterval);
                hzbOccluders.reserve(g_config.cullingHzbMaxOccluders + 16u);
            }
            --s_hzbCountdown;
        } else {
            s_hzbCountdown = 0; // rebuild promptly when re-enabled
        }

        struct DrawBucket {
            std::vector<DrawableInstance*> members;
        };
        // (BucketKey / BucketKeyHash live at namespace scope, shared with the dirty-driven scene buckets.)
        // Persistent across frames (render thread only): the bucket nodes and
        // member vectors keep their allocations, so a steady-state frame only
        // clears and refills them. It used to be a fresh map reserved to
        // g_drawables.size() -- one node plus one vector allocation per bucket
        // per frame, on the game's render thread since the native path.
        // Buckets whose mesh left the scene stay empty (skipped below) until
        // the periodic purge.
        static std::unordered_map<BucketKey, DrawBucket, BucketKeyHash> buckets;
        for (auto& kv : buckets) kv.second.members.clear();
        // (vmCategoryTag: computed with the dirty-driven mode above.)

        // LOD-chunk visibility filters (stale fire age, player inside the
        // chunk's coverage, far cull). True = skip the chunk this frame.
        // Shared by the per-drawable pass and the dirty-driven chunk buckets.
        auto chunkSkipped = [&](uint64_t drawHash, DrawableInstance& inst) -> bool {
            const SemanticCapture::LodChunkSnap* cs = findChunkSnap(drawHash, inst);
            // [Culling] LodEngineResidency: the engine's LOD state is the
            // whole verdict. Latency is measured on the shown -> hidden edge,
            // from the frame Tick first read the engine hiding the chunk.
            if (lodEngine) {
                const bool hidden = cs && cs->hidden;
                if (hidden != inst.lodHidden) {
                    inst.lodHidden = hidden;
                    if (hidden) {
                        // A hide older than this instance (re-submitted while
                        // hidden) is not a new engine hide.
                        if ((uint32_t)cs->hideFrame >= inst.firstFrame) {
                            LodLatencyNote(cs->hideFrame, currentFrame);
                        }
                    } else {
                        ++g_lodShowsWindow;
                    }
                }
                if (hidden) { ++skippedChunkEngine; return true; }
                // Never draw what the engine is not drawing ([Culling]
                // LodNotDrawnFrames): the engine's own draws (fires) are the
                // last word for a chunk every modelled state shows. Taken
                // only while the chunk is in view and the scene is being
                // drawn; held off screen. A chunk seen for the first time
                // takes the verdict wherever it is, so one the engine has
                // never drawn (LOD tree walk) starts hidden.
                const uint32_t notDrawnN = g_config.cullingLodNotDrawnFrames;
                const uint64_t age = cs ? cs->age : 0;
                const bool neverDrawn = cs && age == UINT64_MAX;
                if (notDrawnN > 0) {
                    const bool notDrawn = cs && age > notDrawnN;
                    // The view test runs only when the verdict would change.
                    if (!inst.lodDrawnInit) {
                        inst.lodDrawnInit = true;
                        inst.lodNotDrawnHeld = notDrawn;
                    } else if (sceneFiring && notDrawn != inst.lodNotDrawnHeld && onScreen(inst)) {
                        inst.lodNotDrawnHeld = notDrawn;
                        if (notDrawn) ++g_lodNotDrawnHidesWindow; else ++g_lodNotDrawnShowsWindow;
                    }
                    if (inst.lodNotDrawnHeld) {
                        ++lodHiddenNotDrawn;
                        if (neverDrawn) ++lodHiddenNeverDrawn;
                        return true;
                    }
                } else {
                    inst.lodDrawnInit = false;
                }
                ++lodShownNow;
                if (neverDrawn) ++lodShownNeverDrawn;
                else if (age <= 4) ++lodShownDrawnNow;
                return false;
            }
            // Stale-fire filter: the engine hid this chunk (its cells
            // attached at full detail) if it stopped firing -- see the
            // LOD chunk snapshot above. Re-appears within a frame or two
            // of the engine rendering it again. With LodChunkStaleOnScreenOnly
            // the verdict is only taken on screen (see viewPlanes).
            if (chunkEngineResidency) {
                if (cs && cs->hidden) {
                    ++skippedChunkEngine;
                    return true;
                }
                if (staleChunkFilterActive) {
                    if (cs && cs->age > g_config.cullingLodChunkStaleFrames) {
                        ++chunkHeldByEngine;  // culled/occluded, still shown
                    }
                }
            } else if (staleChunkFilterActive) {
                bool stale = cs && cs->age > g_config.cullingLodChunkStaleFrames;
                if (viewPlanesValid) {
                    if (onScreen(inst)) {
                        inst.chunkStaleHeld = stale;
                    } else {
                        if (stale != inst.chunkStaleHeld) ++chunkStaleHeldOffscreen;
                        stale = inst.chunkStaleHeld;
                    }
                }
                if (stale) {
                    ++skippedChunkStale;
                    return true;
                }
            }
            // Spatial filter: skip if player is inside the chunk's
            // coverage box. (Beth coords; chunk pivot is the chunk's
            // origin corner, extent is its side length.) Backstop for
            // the fire-age filter's first N frames after a swap.
            if (inst.chunkExtent > 0.0f) {
                const float chunkMaxX = inst.chunkOriginX + inst.chunkExtent;
                const float chunkMaxY = inst.chunkOriginY + inst.chunkExtent;
                if (playerX >= inst.chunkOriginX && playerX <= chunkMaxX &&
                    playerY >= inst.chunkOriginY && playerY <= chunkMaxY) {
                    ++skippedChunkPlayerInside;
                    return true;
                }
                // Far cull (2026-07-20, GPU traversal load): skip a
                // chunk once its nearest box distance exceeds
                // extent * LodChunkFarExtentRatio -- an angular-size
                // rule, so fine near-ring chunks drop at range while
                // coarse 16/32-cell horizon chunks survive to the
                // skyline. The whole distant world lived in the TLAS
                // (2612 LOD drawables, hundreds of MB of BLAS every
                // ray traverses); this bounds that mass with a single
                // look-preserving knob. 0 disables.
                if (g_config.cullingLodChunkFarExtentRatio > 0.0f) {
                    const float dx = (std::max)((std::max)(
                        inst.chunkOriginX - playerX,
                        playerX - chunkMaxX), 0.0f);
                    const float dy = (std::max)((std::max)(
                        inst.chunkOriginY - playerY,
                        playerY - chunkMaxY), 0.0f);
                    const float farDist =
                        inst.chunkExtent * g_config.cullingLodChunkFarExtentRatio;
                    if (dx * dx + dy * dy > farDist * farDist) {
                        ++skippedChunkFar;
                        return true;
                    }
                }
            }
            return false;
        };

        BucketKey   lastBucketKey{};
        DrawBucket* lastBucket = nullptr;
        auto bucketMember = [&](uint64_t drawHash, DrawableInstance& inst) {
            if (!inst.meshHandle) return;
            // Its cell's 3D left the world ([Culling] FullDetailFollowsCell).
            if (!g_cellHiddenKeys.empty() && g_cellHiddenKeys.count(drawHash)) return;
            // 1st-person instances render only while the engine shows the
            // 1P graph (vmActive); skip otherwise but keep handles warm --
            // they return the moment the player re-enters 1st person.
            if (inst.isViewModel && !vmActive) { ++skippedViewModel; return; }
            // Engine hid this 1P object (stopped firing passes for it):
            // lowered weapon under the Pip-Boy, holstered gear, swapped
            // scope parts. Returns within a frame of firing again.
            if (inst.isViewModel && vmStale.count(drawHash)) {
                ++skippedViewModel;
                return;
            }
            if (inst.isViewModel) ++vmDrawn;
            // The engine hid this rigid actor attachment or its actor.
            if (inst.isActorAttached && !inst.isViewModel && !inst.isSkinned &&
                actorRigidStale.count(drawHash)) {
                return;
            }
            // [Effects]: only while the engine draws it, and a particle
            // system only with live particles in its refreshed geometry.
            if (inst.isEffect) {
                // Main menu / loading screen backgrounds are effect meshes.
                if (!LoadingMenuWatch::WorldActive()) return;
                if (fxStale.count(drawHash)) return;
                // The engine fades this first-person card out by view angle.
                if (inst.isViewModel && inst.hasFalloff && inst.falloffNormalValid &&
                    !inst.isSkinned && !inst.isParticleSystem) {
                    float c = 1.0f;
                    const float opacity = vmFalloffOpacity(inst, c);
                    const int8_t visible = opacity >= kFalloffHiddenOpacity ? 1 : 0;
                    static int s_falloffLogs = 0;
                    if (visible != inst.falloffLastVisible && s_falloffLogs < 48) {
                        ++s_falloffLogs;
                        _MESSAGE("FO4RemixPlugin: [ViewModel] reticle falloff hash=0x%llX "
                                 "cos=%.5f (%.5f..%.5f) opacity=%.2f blend=%.2f -> %s",
                                 (unsigned long long)drawHash, c, inst.falloff[0], inst.falloff[1],
                                 opacity, vmAnchor.adsBlend, visible ? "shown" : "hidden");
                    }
                    inst.falloffLastVisible = visible;
                    if (!visible) return;
                }
                ParticleMeshData* rasterParticles = nullptr;
                if (inst.isParticleSystem) {
                    if (!g_config.effectsParticles) return;
                    auto pIt = g_particleMeshData.find(drawHash);
                    if (pIt == g_particleMeshData.end() || pIt->second.liveQuads == 0) return;
                    if (pIt->second.raster) rasterParticles = &pIt->second;
                }
                // Dissolving mesh: take the engine's threshold and property
                // alpha of its last draw. The engine tests texture alpha x
                // property alpha against the threshold; a property alpha of
                // 0, or a threshold no texel can pass, draws nothing.
                if (inst.animatedAlpha) {
                    auto aIt = fxAlpha.find(drawHash);
                    if (aIt != fxAlpha.end()) {
                        const uint8_t prevScale = inst.liveAlphaScale;
                        const bool    hadValid  = inst.liveAlphaValid;
                        inst.liveAlphaValid = true;
                        inst.liveAlphaRef   = (uint8_t)(aIt->second & 0xFFu);
                        inst.liveAlphaScale = (uint8_t)((aIt->second >> 8) & 0xFFu);
                        // Capped trace of the fade: first value, then each
                        // quarter step and the hide.
                        static int s_alphaLogs = 0;
                        if (g_config.effectsLog && s_alphaLogs < 96 &&
                            (!hadValid || (prevScale >> 6) != (inst.liveAlphaScale >> 6) ||
                             ((prevScale == 0) != (inst.liveAlphaScale == 0)))) {
                            ++s_alphaLogs;
                            _MESSAGE("FO4RemixPlugin: [Effects] live alpha hash=0x%llX alpha=%u/255 "
                                     "ref=%u blend=%d test=%d%s",
                                     (unsigned long long)drawHash, (unsigned)inst.liveAlphaScale,
                                     (unsigned)inst.liveAlphaRef, inst.alphaBlendEnabled ? 1 : 0,
                                     inst.alphaTestEnabled ? 1 : 0,
                                     inst.liveAlphaScale == 0 ? " (hidden)" : "");
                        }
                    }
                    if (inst.liveAlphaValid) {
                        if (inst.liveAlphaScale == 0) return;
                        if (inst.alphaTestEnabled && inst.liveAlphaRef >= inst.liveAlphaScale &&
                            (inst.alphaTestType == 4 || inst.alphaTestType == 6)) {
                            return;  // Greater / GreaterOrEqual: nothing can pass
                        }
                    }
                }
                // [Effects] RasterSmoke: drawn by the raster particle pass, not as an instance.
                // [Effects] SmokeInReflections: also drawn as an instance only
                // secondary rays see (the record chains the ray visibility).
                if (rasterParticles) {
                    if (detail::DrawRasterParticles(inst, *rasterParticles, currentFrame)) {
                        ++s_rasterSystems;
                        s_rasterQuads += rasterParticles->liveQuads;
                    } else {
                        ++s_rasterFails;
                    }
                    if (!rasterParticles->secondary) return;
                }
            }
            // (Engine-active filter removed 2026-07-02 -- with the window at
            // TTL it never skipped anything; skippedInactive stays in the
            // status log as a tombstone and always reads 0.)
            // Apply live world transform if the hook captured one this frame
            // (or recently). Animated statics evaluate their controllers
            // before GetRenderPasses fires, so the live transform reflects
            // the current pose. Drawables without a live transform fall back
            // to the baked transform from SubmitDrawable.
            auto poseIt = livePoses.empty() ? livePoses.end() : livePoses.find(drawHash);
            if (poseIt != livePoses.end()) {
                // This drawable's transform changed at least once -> it moves,
                // so it can NEVER serve as a Hi-Z occluder (the 1-frame-stale
                // buffer is only false-cull-safe for provably static geometry).
                // Sticky: once animated, always excluded while this handle lives.
                inst.everAnimated = true;
                // Merge-instance compositions keep their submitted placement:
                // the pose here is the bare leaf transform, and writing it
                // would snap instance 0 onto the cluster origin.
                // Particle systems likewise: their quads are already placed.
                if (!inst.isSkinned && !inst.composedTransform && !inst.isParticleSystem) {
                    // Skinned instances keep their bare mirror-P base: bone
                    // matrices carry all motion, and the shape's own transform
                    // (what livePoses holds) must not stomp it.
                    const auto& pose = poseIt->second;
                    float next[3][4];
                    for (int r = 0; r < 3; ++r) {
                        for (int c = 0; c < 4; ++c) next[r][c] = pose[r * 4 + c];
                    }
                    // View-model parts are per-frame draws; no deadband there.
                    // Nor for synced rigid actor attachments (they follow the
                    // bones exactly; see isActorAttached).
                    if (inst.isViewModel || (syncRigid && inst.isActorAttached) ||
                        PoseMoved(next, inst.worldTransform)) {
                        if (!inst.movedNoted) { inst.movedNoted = true; ProjectedDecals::NoteMoved(drawHash); }
                        memcpy(inst.worldTransform, next, sizeof(next));
                    } else if (memcmp(next, inst.worldTransform, sizeof(next)) != 0) {
                        ++g_poseDeadbandHeld;
                    }
                }
            }
            if (inst.isSkinned) {
                // (This frame's bone sets were applied before the loop.)
                // Engine hid this geometry (app-culled: hair under a hat,
                // gore parts) -- skip the draw but keep the handle; it
                // returns the moment the engine unhides it.
                if (skinnedCulled.count(drawHash)) return;
                // Engine stopped issuing passes for this actor geometry
                // (3P body after a camera transition, despawns) -- same
                // skip-but-keep-warm treatment.
                if (skinnedStale.count(drawHash)) return;
                // No bone set yet: bind-pose verts are model-space and would
                // render T-posed at the world origin -- hold the draw until
                // the first game-thread bone update lands (next Tick).
                if (inst.boneTransforms.empty()) return;
            }
            if (inst.isLODChunk && chunkSkipped(drawHash, inst)) return;
            // Frustum + occlusion cull decision (2026-07-21). Per-DRAWABLE
            // decision recorded here; the skip is applied per-BUCKET in the
            // draw loop below -- see the all-or-nothing comment there for why
            // (batched-draw identity hashing). Shared exemptions: viewmodels
            // (own camera path), skinned (no valid bounds -- bones carry the
            // placement), LOD chunks unless opted in (they ARE the horizon in
            // reflections and the far cull already bounds them). Both filters
            // share one world-AABB build and one keep-sphere test.
            inst.frustumCulled   = false;
            inst.occlusionCulled = false;
            inst.hzbCulled       = false;
            // (LodEngineResidency: LOD is never culled by view.)
            const bool cullEligible = inst.hasBounds &&
                !inst.isViewModel && !inst.isSkinned && !inst.extraInstances &&
                ((g_config.cullingFrustumLodChunks && !lodEngine) || !inst.isLODChunk);
            if (cullEligible && (frustumCullActive || occlusionCullActive ||
                                 hzbCullActive || hzbCollect)) {
                // Local AABB -> world-space center + extents through the
                // live worldTransform (post-livePoses, so animated statics
                // test their current pose).
                const float (&M)[3][4] = inst.worldTransform;
                float lc[3], le[3], wc[3], we[3];
                for (int i = 0; i < 3; ++i) {
                    lc[i] = 0.5f * (inst.boundMin[i] + inst.boundMax[i]);
                    le[i] = 0.5f * (inst.boundMax[i] - inst.boundMin[i]);
                }
                for (int r = 0; r < 3; ++r) {
                    wc[r] = M[r][3] + M[r][0]*lc[0] + M[r][1]*lc[1] + M[r][2]*lc[2];
                    we[r] = fabsf(M[r][0])*le[0] + fabsf(M[r][1])*le[1] + fabsf(M[r][2])*le[2];
                }
                // Closest-point distance camera -> world AABB (shared keep
                // sphere: geometry this near always renders regardless of
                // view direction or engine-visibility, since it can show up
                // in secondary rays).
                const float gx = (std::max)(fabsf(cam.position[0] - wc[0]) - we[0], 0.0f);
                const float gy = (std::max)(fabsf(cam.position[1] - wc[1]) - we[1], 0.0f);
                const float gz = (std::max)(fabsf(cam.position[2] - wc[2]) - we[2], 0.0f);
                const float nearDistSq = gx * gx + gy * gy + gz * gz;

                if (frustumCullActive) {
                    if (nearDistSq <= keepRadiusSq) {
                        inst.frustumCulled = false;
                    } else {
                        // Hysteresis: currently-culled entries test against
                        // the tighter INNER set (re-enter early), visible
                        // entries against the wider OUTER set (leave late).
                        const CullPlane* planes = inst.frustumCulled ? cullInner
                                                                     : cullOuter;
                        bool outside = false;
                        for (int p = 0; p < 5 && !outside; ++p) {
                            const float dist = planes[p].nx * wc[0] +
                                               planes[p].ny * wc[1] +
                                               planes[p].nz * wc[2] + planes[p].d;
                            const float rad  = fabsf(planes[p].nx) * we[0] +
                                               fabsf(planes[p].ny) * we[1] +
                                               fabsf(planes[p].nz) * we[2];
                            if (dist < -rad) outside = true;
                        }
                        inst.frustumCulled = outside;
                    }
                }

                // Occlusion: the engine's own draw verdict for this geometry.
                // A key drawn recently then gone stale (age past the
                // threshold) is occluded/engine-culled; a key absent from the
                // map was never drawn since submit -> EXEMPT (fail-safe: a
                // key-convention mismatch can only under-cull). No plane
                // hysteresis needed -- "drawn" is binary and authoritative, so
                // age resets to 0 the instant the engine redraws it.
                if (occlusionCullActive && inst.engineIbKey != 0 &&
                    nearDistSq > occlKeepRadiusSq) {
                    auto vit = s_visMap.find(inst.engineIbKey);
                    if (vit != s_visMap.end()) {
                        const uint32_t age = (visFrame > vit->second)
                            ? (visFrame - vit->second) : 0;
                        inst.occlusionCulled = age > occlStaleFrames;
                    }
                }

                // Hi-Z occludee test: is the world AABB confidently behind the
                // static-occluder depth pyramid? Same keep-sphere clearance as
                // occlusion (near geometry can appear in secondary rays). A cull
                // commits only after HzbCullDelayFrames consecutive occluded
                // frames; the streak resets the instant it reads visible, so the
                // handle re-appears with no latency.
                if (hzbCullActive && nearDistSq > hzbKeepRadiusSq) {
                    const float amin[3] = { wc[0]-we[0], wc[1]-we[1], wc[2]-we[2] };
                    const float amax[3] = { wc[0]+we[0], wc[1]+we[1], wc[2]+we[2] };
                    if (s_hzb.IsOccluded(amin, amax, hzbMargin)) {
                        if (inst.hzbOccludedStreak < 0xffffffffu) ++inst.hzbOccludedStreak;
                    } else {
                        inst.hzbOccludedStreak = 0;
                    }
                    const uint32_t need = (hzbDelay == 0) ? 1u : hzbDelay;
                    inst.hzbCulled = inst.hzbOccludedStreak >= need;
                } else {
                    inst.hzbOccludedStreak = 0;
                }

                // Occluder collection (collect frames only): a drawable proven
                // static (never animated), opaque (alpha-test/blend excluded so
                // fence/foliage holes are never treated as solid; water and
                // glass are see-through), aged past the
                // min-age gate, and large enough in world space, whose mesh kept
                // an occluder-geometry copy. Its baked worldTransform is its
                // final placement (livePoses never touches a static).
                if (hzbCollect && !inst.isLODChunk && !inst.isWater && !inst.isGlass &&
                    !inst.everAnimated && !inst.alphaBlendEnabled &&
                    !inst.alphaTestEnabled &&
                    (currentFrame - inst.firstFrame) >= g_config.cullingHzbOccluderMinAge) {
                    const float wsize =
                        2.0f * (std::max)(we[0], (std::max)(we[1], we[2]));
                    if (wsize >= g_config.cullingHzbOccluderMinSize) {
                        auto mit = g_meshCache.find(inst.meshCacheKey);
                        if (mit != g_meshCache.end() && mit->second.occluderGeom) {
                            OccluderRef oref;
                            oref.geom = mit->second.occluderGeom;
                            memcpy(oref.xf, inst.worldTransform, sizeof(oref.xf));
                            oref.distSq = nearDistSq;
                            hzbOccluders.push_back(std::move(oref));
                        }
                    }
                }
            }
            // Members arrive grouped by bucket, so the last bucket is
            // reused while the key repeats (map references stay valid
            // across inserts).
            const BucketKey bk{inst.meshHandle, vmCategoryTag && inst.isViewModel, inst.overrideMaterial};
            if (!lastBucket || !(bk == lastBucketKey)) {
                lastBucket = &buckets[bk];
                lastBucketKey = bk;
            }
            lastBucket->members.push_back(&inst);
        };
        if (!dirtyMode) {
            for (auto& [drawHash, inst] : g_drawables) bucketMember(drawHash, inst);
        } else {
            // Dirty-driven: only buckets with a dynamic member take the
            // per-drawable pass; static buckets are handled after the
            // bucket emission below, and only when dirty.
            // Two passes (independent work) so each has its own phase timer.
            {
                PerfLog::Scope perfScope(PerfLog::Phase::OfBucketDynamic);
                for (SceneBucket* sb : g_sceneDynamic) {
                    if (!SceneFullDynamic(*sb)) continue;
                    sceneDynamicMembers += sb->members.size();
                    const size_t memberN = sb->members.size();
                    for (size_t mi = 0; mi < memberN; ++mi) {
                        if (mi + 2 < memberN) {  // never faults; the flag lines 2 ahead
                            const DrawableInstance* nx = sb->members[mi + 2];
                            _mm_prefetch(reinterpret_cast<const char*>(&nx->selfHash), _MM_HINT_T0);
                            _mm_prefetch(reinterpret_cast<const char*>(&nx->worldTransform), _MM_HINT_T0);
                            _mm_prefetch(reinterpret_cast<const char*>(&nx->isLODChunk), _MM_HINT_T0);
                            _mm_prefetch(reinterpret_cast<const char*>(&nx->isViewModel), _MM_HINT_T0);
                            _mm_prefetch(reinterpret_cast<const char*>(&nx->isSkinned), _MM_HINT_T0);
                            _mm_prefetch(reinterpret_cast<const char*>(&nx->boundMin), _MM_HINT_T0);
                        }
                        DrawableInstance* m = sb->members[mi];
                        bucketMember(m->selfHash, *m);
                    }
                }
            }
            PerfLog::Scope perfScope(PerfLog::Phase::OfBucketChunks);
            for (SceneBucket* sb : g_sceneDynamic) {
                if (SceneFullDynamic(*sb)) continue;
                // LOD-chunk bucket: verdicts only; a flip re-emits it below.
                sceneChunkMembers += sb->members.size();
                bool flipped = false;
                const size_t memberN = sb->members.size();
                for (size_t mi = 0; mi < memberN; ++mi) {
                    DrawableInstance* m = sb->members[mi];
                    // Prefetch (never faults): the flag lines of the member 4
                    // ahead, then the snapshot entry of the member 2 ahead,
                    // whose cached index is in the cache by now.
                    if (mi + 4 < memberN) {
                        const DrawableInstance* nx = sb->members[mi + 4];
                        _mm_prefetch(reinterpret_cast<const char*>(&nx->selfHash), _MM_HINT_T0);
                        _mm_prefetch(reinterpret_cast<const char*>(&nx->isLODChunk), _MM_HINT_T0);
                        _mm_prefetch(reinterpret_cast<const char*>(&nx->isViewModel), _MM_HINT_T0);
                        _mm_prefetch(reinterpret_cast<const char*>(&nx->isSkinned), _MM_HINT_T0);
                        _mm_prefetch(reinterpret_cast<const char*>(&nx->firstFrame), _MM_HINT_T0);
                        _mm_prefetch(reinterpret_cast<const char*>(&nx->lodHidden), _MM_HINT_T0);
                        // The view test inputs (used when the verdict could change).
                        _mm_prefetch(reinterpret_cast<const char*>(&nx->worldTransform), _MM_HINT_T0);
                        _mm_prefetch(reinterpret_cast<const char*>(&nx->boundMin), _MM_HINT_T0);
                    }
                    if (mi + 2 < memberN) {
                        const uint32_t si = sb->members[mi + 2]->lodSnapIndex;
                        if (si < lodSnap.size()) {
                            _mm_prefetch(reinterpret_cast<const char*>(&lodSnap[si]), _MM_HINT_T0);
                        }
                    }
                    const bool vis = !SceneIsChunk(*m) || !chunkSkipped(m->selfHash, *m);
                    if (vis != m->chunkVisible) {
                        m->chunkVisible = vis;
                        flipped = true;
                    }
                }
                if (flipped) SceneMarkDirty(*sb);
            }
        }
        bucketCount = 0;
        for (const auto& kv : buckets) {
            if (!kv.second.members.empty()) ++bucketCount;
        }
        // Purge buckets of meshes that left the scene once they dominate the
        // map, so iteration stays proportional to the live scene.
        if (buckets.size() > 2 * bucketCount + 1024) {
            for (auto it = buckets.begin(); it != buckets.end();) {
                if (it->second.members.empty()) it = buckets.erase(it);
                else ++it;
            }
        }

        // Rebuild the Hi-Z from this collect frame's static occluders (used by
        // NEXT frame's occludee tests). Nearest-first, capped by the occluder
        // and total-triangle budgets so the synchronous raster stays bounded.
        // Runs on the Remix thread for v1 simplicity (no cross-thread races);
        // if the CPU timer shows it too costly, move to the mesh worker pool
        // (the shared_ptr geometry already makes that a mechanical change).
        if (hzbCollect && s_hzbInited) {
            std::sort(hzbOccluders.begin(), hzbOccluders.end(),
                      [](const OccluderRef& a, const OccluderRef& b) {
                          return a.distSq < b.distSq;
                      });
            HzbOcclusion::CameraParams hcam{};
            memcpy(hcam.position, cam.position, sizeof(hcam.position));
            memcpy(hcam.forward,  cam.forward,  sizeof(hcam.forward));
            memcpy(hcam.up,       cam.up,       sizeof(hcam.up));
            memcpy(hcam.right,    cam.right,    sizeof(hcam.right));
            hcam.fovYDeg   = cam.fovY;
            hcam.aspect    = cam.aspectRatio;
            hcam.nearPlane = cam.nearPlane;
            hcam.farPlane  = cam.farPlane;
            s_hzb.Reset(hcam);
            uint32_t builtOcc = 0, builtTris = 0;
            const uint32_t maxOcc  = g_config.cullingHzbMaxOccluders;
            const uint32_t maxTris = g_config.cullingHzbMaxTris;
            for (const OccluderRef& o : hzbOccluders) {
                if (builtOcc >= maxOcc || builtTris >= maxTris) break;
                if (!o.geom || o.geom->indices.size() < 3) continue;
                HzbOcclusion::OccluderMesh om;
                om.positionBase   = o.geom->positions.data();
                om.positionStride = sizeof(float) * 3;
                om.vertexCount    = o.geom->positions.size() / 3;
                om.indices        = o.geom->indices.data();
                om.indexCount     = o.geom->indices.size();
                memcpy(om.worldTransform, o.xf, sizeof(om.worldTransform));
                s_hzb.RasterizeOccluder(om);
                ++builtOcc;
                builtTris += static_cast<uint32_t>(o.geom->indices.size() / 3);
            }
            s_hzb.BuildMips();
            s_hzbBuildOccluders = builtOcc;
            s_hzbBuildTris = builtTris;
        }
        const PerfClock::time_point tBucket1 = PerfClock::now();
        dBucket = tBucket1 - tBucket0;

        // Resolve every surviving bucket into a DrawRecord of plain values.
        // Nothing here calls into the runtime; the submission loop below runs
        // with g_renderStateMutex released and touches only the snapshot.
        g_frameSnapshot.reset();
        g_culledBucketMeshes.clear();

        // One bucket -> one DrawRecord (shared by the per-frame buckets and
        // the dirty-driven static buckets). A batched bucket's members are
        // sorted in place, by pointer, for a deterministic instance order.
        const bool retainSkinned = retainedForMode && g_config.retainSkinned;
        auto buildRecord = [&](const BucketKey& bucketKey,
                               std::vector<DrawableInstance*>& members) -> DrawRecord& {
            DrawRecord& rec = g_frameSnapshot.next();
            rec.mesh = bucketKey.mesh;
            rec.materialOverride = bucketKey.material;
            // Backface culling (2026-07-02). Previously hardcoded
            // doubleSided=1, which defeated backface culling in ray traversal
            // for the whole scene -- extra hit evaluations on every opaque
            // wall and rock. Honor the authored two-sided shader flag
            // (foliage, hair, fences), and keep water (visible from beneath)
            // and decals (planar; both faces kept so slight camera/parent
            // misalignment can't cull them) double-sided. Bucket members
            // share the flag because it's folded into the material cache key.
            {
                const DrawableInstance* rep = members[0];
                rec.doubleSided = (rep->isTwoSided || rep->isWater || rep->isGlass || rep->isDecal) ? 1u : 0u;
            }

            // Animated water tag. Bucket members all share materialHash, and
            // matHash folds isWater (see SubmitDrawable cache-key code), so a
            // bucket is either all-water or all-not -- testing the first
            // member is sufficient. Setting the bit makes dxvk-remix's
            // translucent shader run its dual-layer scrolling-normal path
            // (cf. translucent_surface_material_interaction.slangh L56-81).
            // Scroll velocities + enable flag are dxvk-remix runtime config;
            // defaults (0.05/0.05 primary, -0.03/-0.06 secondary, enabled)
            // produce convincing water motion without per-game tuning.
            if (members[0]->isWater) {
                rec.categoryFlags |= REMIXAPI_INSTANCE_CATEGORY_BIT_ANIMATED_WATER;
            }

            // Decal tag (2026-05-01). All bucket members share isDecal because
            // the static decal bit is per-mesh and the bucket key (mesh handle)
            // implies identical mesh + material. Setting DECAL_STATIC makes
            // dxvk-remix apply its decal depth-offset Z-fight-prevention pass
            // against the underlying surface so the decal blends cleanly
            // instead of fighting for the same depth.
            if (members[0]->isDecal) {
                rec.categoryFlags |= REMIXAPI_INSTANCE_CATEGORY_BIT_DECAL_STATIC;
            }
            // Hair cards ([Materials] HairCards): the runtime samples their top
            // mip, so thin strands keep their coverage at a distance, and
            // traces both faces.
            if (members[0]->isHairCard) {
                rec.categoryFlags |= REMIXAPI_INSTANCE_CATEGORY_BIT_HAIR_CARDS;
            }
            // [Terrain] LayerMode=1 overlays: opacity is the vertex alpha, which
            // an OMM (baked from the texture) cannot represent.
            if (members[0]->ignoreOpacityMicromap) {
                rec.categoryFlags |= REMIXAPI_INSTANCE_CATEGORY_BIT_IGNORE_OPACITY_MICROMAP;
            }
            // [Effects]: per-frame DrawInstance, both faces (cards, billboards).
            // Blended particle systems take the runtime's particle handling
            // (billboard orientation correction, unordered resolve).
            // [Foliage] WindAnimation: loose trees are drawn per frame; the
            // ones in range this frame carry their wind.
            if (members[0]->windAnimated) {
                rec.perFrame = true;
                if (members.size() == 1) {
                    auto wIt = s_windFrame.find(members[0]->selfHash);
                    if (wIt != s_windFrame.end()) {
                        rec.hasWind = true;
                        rec.wind = wIt->second;
                    }
                }
            }
            // [Foliage] WindGrass: grass with wind is drawn per frame; its
            // placements share the bucket's weights (one mesh). The phase
            // offset is the block's when every member shares one block, else
            // 0 (the phase then follows world x + y).
            if (members[0]->grassWind) {
                rec.perFrame = true;
                if (s_grassWindValid) {
                    double blockSum = members[0]->grassBlockSum;
                    for (const DrawableInstance* m : members) {
                        if (std::fabs(m->grassBlockSum - blockSum) > 0.5) {
                            blockSum = 0.0;
                            break;
                        }
                    }
                    rec.hasWind = true;
                    rec.wind = FoliageWind::MakeGrassWind(s_grassWind, members[0]->grassWindWeight, blockSum,
                                                          g_out.s, g_config.windGrassAmplitude);
                }
            }
            if (members[0]->isEffect) {
                rec.perFrame = true;
                rec.doubleSided = 1u;
                const bool softDepth = g_config.effectsSoftDepth && members[0]->softDepth > 0.0f &&
                                       RemixAPI::SupportsSoftEdge();
                if ((members[0]->isParticleSystem || members[0]->glowSheet || (members[0]->addedSoft && softDepth)) &&
                    members[0]->alphaBlendEnabled) {
                    rec.categoryFlags |= REMIXAPI_INSTANCE_CATEGORY_BIT_PARTICLE;
                    if (softDepth) rec.softEdge = members[0]->softDepth * g_out.s;
                }
                // [Effects] SmokeInReflections: the traced copy of a raster
                // system (one member: a particle system's mesh is private).
                if (members[0]->isParticleSystem && members.size() == 1) {
                    auto pIt = g_particleMeshData.find(members[0]->selfHash);
                    rec.secondaryRaysOnly = pIt != g_particleMeshData.end() && pIt->second.raster &&
                                            pIt->second.secondary;
                }
            }

            // View-model tag (2026-07-18): routes the draw through the
            // runtime's view-model path (VIEW_MODEL camera + vm handling).
            // Requires the fork-added category bit (extern/remix_c.h is
            // refreshed from the fork at configure time); runtimes without
            // the mapping ignore unknown bits, so this degrades to the
            // previous behavior (world camera) rather than breaking.
            if (bucketKey.vm) {
                rec.categoryFlags |= REMIXAPI_INSTANCE_CATEGORY_BIT_VIEW_MODEL;
            }

            // Per-instance blend ext (2026-05-01). Built when the bucket's
            // drawables need per-instance alpha state. The material was built
            // in SubmitDrawable with useDrawCallAlphaState=1 in this case, so
            // Remix consumes this struct as the source of BOTH alpha test and
            // alpha blend (material-level alpha fields are ignored). All
            // bucket members share blend state because the material cache key
            // folds in src/dstColorBlendFactor + alpha-test fields, so reading
            // from members[0] is correct for the whole bucket.
            // Vertex colours (AO/dirt paint, tints) reach the output only
            // through this ext: without it the runtime leaves colour arg 2 at
            // None and treats the stream as baked lighting. Meshes whose
            // colours are not applied carry white, so modulating is a no-op
            // for them; the ext rides on every opaque bucket too, where the
            // material (useDrawCallAlphaState=0) still owns alpha state.
            const bool vertexColors = g_config.vertexColorsEnabled;
            // Vertex-alpha cutouts (PaletteVertexAlpha) built their material
            // with useDrawCallAlphaState=1, so they need the ext even when
            // vertex colours are off.
            rec.hasBlend = members[0]->alphaBlendEnabled || vertexColors ||
                           (members[0]->vertexAlphaModulate && members[0]->alphaTestEnabled) ||
                           members[0]->isEffect;
            if (rec.hasBlend) {
                const DrawableInstance* m = members[0];
                remixapi_InstanceInfoBlendEXT& blendExt = rec.blend;
                blendExt.sType                      = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_BLEND_EXT;
                blendExt.pNext                      = nullptr;
                blendExt.alphaTestEnabled           = m->alphaTestEnabled ? 1 : 0;
                blendExt.alphaTestReferenceValue    = m->alphaTestRef;
                blendExt.alphaTestCompareOp         = m->alphaTestType;
                blendExt.alphaBlendEnabled          = m->alphaBlendEnabled ? 1 : 0;
                blendExt.srcColorBlendFactor        = m->srcColorBlendFactor;
                blendExt.dstColorBlendFactor        = m->dstColorBlendFactor;
                blendExt.colorBlendOp               = 0;   // VK_BLEND_OP_ADD
                // DX9-fixed-function texture stage state. dxvk-remix maps these
                // to its internal RtTextureArgSource / DxvkRtTextureOperation
                // enums in rtx_remix_api.cpp:914-921. Zero-initializing them
                // produces (None / Disable) which silences the texture sampler
                // entirely (renders untextured/black). Use the same defaults
                // dxvk-remix bakes into RtSurface (rtx_materials.h:341-347):
                // "modulate texture by current, alpha = SelectArg1(texture)" --
                // i.e. plain textured passthrough that respects the diffuse
                // texture's alpha channel for the alpha-blend equation.
                blendExt.textureColorArg1Source     = 1;   // RtTextureArgSource::Texture
                // Effects carry their tint (particle colour, base colour) in
                // the vertex colour whatever [Materials] VertexColors says.
                blendExt.textureColorArg2Source     =      // RtTextureArgSource::
                    (vertexColors || m->isEffect) ? 2u : 0u; // VertexColor0 : None
                blendExt.textureColorOperation      = 3;   // DxvkRtTextureOperation::Modulate
                blendExt.textureAlphaArg1Source     = 1;   // RtTextureArgSource::Texture
                blendExt.textureAlphaArg2Source     = 0;   // RtTextureArgSource::None
                blendExt.textureAlphaOperation      = 1;   // DxvkRtTextureOperation::SelectArg1
                // Vertex alpha ([Materials] DecalFix / PaletteVertexAlpha):
                // the engine multiplies the vertex-colour alpha into the
                // opacity -- the faded edges of blood/grime decals, hair and
                // beard strand tips. Applies to the alpha test as well as the
                // blend (the palette PS discards on t0.a * v.a < ref).
                if (m->vertexAlphaModulate &&
                    (m->alphaBlendEnabled || m->alphaTestEnabled)) {
                    blendExt.textureAlphaArg2Source = 2;   // RtTextureArgSource::VertexColor0
                    blendExt.textureAlphaOperation  = 3;   // DxvkRtTextureOperation::Modulate
                }
                // [Terrain] LayerMode=1 overlay: alpha = the vertex alpha alone
                // (the layer's blend weight), not the diffuse's alpha channel.
                if (m->vertexAlphaOnly && m->alphaBlendEnabled) {
                    blendExt.textureAlphaArg1Source = 2;   // RtTextureArgSource::VertexColor0
                    blendExt.textureAlphaArg2Source = 0;   // RtTextureArgSource::None
                    blendExt.textureAlphaOperation  = 1;   // DxvkRtTextureOperation::SelectArg1
                }
                blendExt.tFactor                    = 0xFFFFFFFFu;
                blendExt.isTextureFactorBlend       = 0;
                // [Effects] AnimatedAlpha: live threshold, and the property
                // alpha as a texture factor on the opacity (folded into the
                // threshold instead when vertex alpha holds the second arg).
                if (m->animatedAlpha && m->liveAlphaValid) {
                    const uint32_t scale = m->liveAlphaScale;
                    uint32_t ref = m->liveAlphaRef;
                    if (scale < 255) {
                        // Two texture-stage arguments only: a blended
                        // effect whose opacity also takes the vertex alpha
                        // trades it for the live alpha while it fades (the
                        // fade is the whole animation; card-edge vertex
                        // fades are the smaller loss). A test-only mesh
                        // keeps both, the live alpha folded into the
                        // threshold.
                        // A mesh OnFrame refreshes carries the live alpha in its
                        // vertex alpha already (g_falloffMeshData).
                        if (m->fxVertexRefresh) {
                            // Nothing to fold: the opacity has it.
                        } else if (blendExt.textureAlphaArg2Source == 0 ||
                            (m->alphaBlendEnabled && blendExt.textureAlphaArg1Source == 1)) {
                            blendExt.textureAlphaArg1Source = 1;   // RtTextureArgSource::Texture
                            blendExt.textureAlphaArg2Source = 3;   // RtTextureArgSource::TFactor
                            blendExt.textureAlphaOperation  = 3;   // DxvkRtTextureOperation::Modulate
                            blendExt.tFactor = (scale << 24) | 0x00FFFFFFu;
                        } else if (scale == 0) {
                            // Fully faded: no threshold hides texels of alpha 255, so none pass.
                            blendExt.alphaTestEnabled   = 1;
                            blendExt.alphaTestCompareOp = 0;   // VK_COMPARE_OP_NEVER
                        } else {
                            ref = (std::min)(255u, (ref * 255u + scale / 2) / scale);
                        }
                    }
                    blendExt.alphaTestReferenceValue = ref;
                }
                blendExt.srcAlphaBlendFactor        = m->srcColorBlendFactor;
                blendExt.dstAlphaBlendFactor        = m->dstColorBlendFactor;
                blendExt.alphaBlendOp               = 0;   // VK_BLEND_OP_ADD
                blendExt.writeMask                  = 0xF; // RGBA
                blendExt.isVertexColorBakedLighting = 0;
            }

            // A member with extra placements ([Grass] ExpandInstances) needs
            // the transform list even alone.
            bool anyExtras = false;
            for (const DrawableInstance* m : members) {
                if (m->extraInstances && !m->extraInstances->empty()) { anyExtras = true; break; }
            }
            if (members.size() == 1 && !anyExtras) {
                // Simple path: base transform carries the world placement.
                const DrawableInstance* member = members[0];
                for (int r = 0; r < 3; ++r) {
                    for (int c = 0; c < 4; ++c) {
                        rec.baseTransform.matrix[r][c] = member->worldTransform[r][c];
                    }
                }
                // Rigid viewmodel part: compose the synthetic->world map
                // onto the synthetic transform (Remix-form composer).
                // Applied to the RECORD only -- inst.worldTransform stays
                // the raw synthetic value the capture hook maintains.
                if (member->isViewModel && !member->isSkinned) {
                    float adj[3][4];
                    vmCompose(vmRemixA, member->worldTransform, adj);
                    const float sightPull = (member->isSightGlass || member->isSightReticle)
                        ? vmSightPull(adj, *member) : 1.0f;
                    if (sightPull < 1.0f) vmApplyPull(adj, sightPull);
                    for (int r = 0; r < 3; ++r) {
                        for (int c = 0; c < 4; ++c) {
                            rec.baseTransform.matrix[r][c] = adj[r][c];
                        }
                    }
                    // The part's translation composed in double and
                    // rebased/scaled before the one float rounding, instead
                    // of rounding at world magnitude first.
                    {
                        const float (*W)[4] = member->worldTransform;
                        for (int r = 0; r < 3; ++r) {
                            double t = (double)vmRemixA[r][0] * W[0][3] +
                                       (double)vmRemixA[r][1] * W[1][3] +
                                       (double)vmRemixA[r][2] * W[2][3] + vmRemixTd[r];
                            if (sightPull < 1.0f) {
                                t = cam.position[r] + sightPull * (t - cam.position[r]);
                            }
                            rec.outTranslation[r] = (float)(t * g_out.s - g_out.oOut[r]);
                        }
                        rec.outTranslationValid = true;
                    }
                }
                // Skinned draw: carry the per-instance bone set. The base
                // transform is the bare mirror P (set at submit); bones are
                // Beth-world (det>0), so P both places the actor in Remix
                // space and drives the runtime's mirrored-facing flip.
                // Skinned meshes are keyed per-drawable in the mesh cache,
                // so they always land on this single-member path.
                if (member->isSkinned && !member->boneTransforms.empty()) {
                    // [Performance] RetainSkinned: registered once; its bones
                    // go out again only when the game moved them. Not faces,
                    // whose mesh is refreshed as well.
                    if (retainSkinned && !rec.perFrame && !bucketKey.vm && !member->isViewModel &&
                        (g_sentShapes.empty() || !g_sentShapes.count(member->selfHash))) {
                        rec.poseRevision = member->boneRevision;
                        const auto kept = g_retained.find(RetainedKey{ rec.mesh, rec.categoryFlags, rec.materialOverride });
                        rec.poseKept = rec.poseRevision != 0 && kept != g_retained.end() &&
                                       kept->second.poseRevision == rec.poseRevision;
                    }
                    if (!rec.poseKept) rec.boneTransforms.resize(member->boneTransforms.size());
                    // The bones are relative to member->boneAnchor (bone
                    // space). The anchor goes into the base transform, so the
                    // runtime skins small numbers and applies the world
                    // offset once per instance.
                    const float* ba = member->boneAnchor;
                    float baseAnchor[3] = { ba[0], ba[1], ba[2] };
                    if (member->isViewModel) {
                        // W = vmBethA o T(anchor) maps the stored bones to
                        // Beth world; its translation is the camera position
                        // (world magnitude), so re-anchor it at a snapped c2:
                        // bones get W' = T(-c2) o W (small), the base gets c2.
                        float W[3][4];
                        for (int r = 0; r < 3; ++r) {
                            const double wt = vmBethTd[r] +
                                (double)vmBethA[r][0] * ba[0] +
                                (double)vmBethA[r][1] * ba[1] +
                                (double)vmBethA[r][2] * ba[2];
                            const double c2 = std::floor(wt / 1024.0 + 0.5) * 1024.0;
                            baseAnchor[r] = (float)c2;
                            for (int c = 0; c < 3; ++c) W[r][c] = vmBethA[r][c];
                            W[r][3] = (float)(wt - c2);
                        }
                        // Better still: anchor on the camera position exactly as
                        // sent (output units). Both the camera and the arms are
                        // absolute floats in Remix; rounded independently at
                        // ~1e5 units they jitter against each other by up to a
                        // few hundredths of a unit per frame -- sub-pixel far
                        // away, a visible wobble at arm's length. With the
                        // instance translation equal to the camera's float
                        // position, and the runtime's view-model perspective
                        // correction scaling about the camera (it keeps that
                        // point fixed), the arms' placement relative to the
                        // camera is exact. The bones take the rest (double).
                        if (g_out.camValid) {
                            const float (*M)[4] = member->worldTransform;
                            double camBeth[3] = { 0.0, 0.0, 0.0 };
                            for (int k = 0; k < 3; ++k) {
                                const double remixUnscaled = g_out.o[k] +
                                    (double)g_out.camOut[k] / g_out.s - (double)M[k][3];
                                for (int r = 0; r < 3; ++r) camBeth[r] += (double)M[k][r] * remixUnscaled;
                            }
                            for (int r = 0; r < 3; ++r) {
                                const double wt = vmBethTd[r] +
                                    (double)vmBethA[r][0] * ba[0] +
                                    (double)vmBethA[r][1] * ba[1] +
                                    (double)vmBethA[r][2] * ba[2];
                                W[r][3] = (float)(wt - camBeth[r]);
                                baseAnchor[r] = (float)camBeth[r];
                            }
                            rec.outTranslationValid = true;
                            memcpy(rec.outTranslation, g_out.camOut, sizeof(rec.outTranslation));
                        }
                        for (size_t b = 0; b < member->boneTransforms.size(); ++b) {
                            vmCompose(W, member->boneTransforms[b].matrix,
                                      rec.boneTransforms[b].matrix);
                        }
                    } else if (!rec.poseKept) {
                        std::copy(member->boneTransforms.begin(),
                                  member->boneTransforms.end(),
                                  rec.boneTransforms.begin());
                    }
                    {
                        // base = M o T(anchor): t' = t + M_rot * anchor. M is
                        // the bare mirror P (a permutation), so this is exact.
                        const float (*M)[4] = member->worldTransform;
                        for (int r = 0; r < 3; ++r) {
                            rec.baseTransform.matrix[r][3] = M[r][3] +
                                (M[r][0] * baseAnchor[0] + M[r][1] * baseAnchor[1] +
                                 M[r][2] * baseAnchor[2]);
                        }
                    }
                }
            } else {
                // Batched path: identity base, per-instance transforms in pNext.
                ++batchedBucketCount;
                // Deterministic member order. The runtime folds the WHOLE
                // per-instance transform array (content AND order) into the
                // external draw identity hash (computeExternalDrawIdentityHash
                // -> gpuInstancingHash, rtx_scene_manager.cpp). Members arrive
                // in g_drawables iteration order, which permutes on rehash
                // (any insertion), churning the identity and breaking the
                // runtime's frame-over-frame RtInstance matching. Pointers are
                // node-stable in unordered_map, so sorting by pointer is
                // deterministic for a drawable's lifetime.
                std::sort(members.begin(), members.end());
                // Mirrored-facing fix (2026-07-08, [Performance]
                // BatchedMirrorBase). The runtime composes each per-instance
                // transform into the TLAS transform (rtx_accel_manager.cpp:
                // 1135), which per the Vulkan spec CANNOT change facing, and
                // XORs its facing-flip compensation from the BASE transform
                // only (isObjectToWorldMirrored, rtx_instance_manager.cpp:
                // 1300). Every FO4 placement is mirrored (det<0: the Beth->
                // Remix X/Y swap times a det>0 rotation and positive scale),
                // so an identity base left batched instances WITHOUT the flip
                // that single-member draws get -- repeated single-sided
                // statics (street lamps, PA stands, merge-expanded records)
                // rendered inside-out while unique placements were correct
                // (WindDiag 2026-07-08: byte-identical submissions, opposite
                // visual result). Hoist the X/Y-swap reflection P into the
                // base and pre-multiply each member by P^-1 (= P, a row 0/1
                // swap): composed placement P*(P^-1*M) == M is unchanged,
                // the base carries the mirror, and the runtime applies the
                // same flip as the single-member path.
                const bool mirrorBase = g_config.batchedMirrorBase;
                rec.instanceTransforms.reserve(members.size());
                for (const DrawableInstance* member : members) {
                    // Rigid viewmodel part sharing a mesh handle (e.g.
                    // duplicated Pip-Boy sub-meshes): compose the map first,
                    // then apply the mirror-base row swap to the adjusted
                    // matrix so the base P recovers the true placement.
                    float adj[3][4];
                    const float (*src)[4] = member->worldTransform;
                    if (member->isViewModel) {
                        vmCompose(vmRemixA, member->worldTransform, adj);
                        src = adj;
                        // A batched glass part still marks the sight depth.
                        if (member->isSightGlass) vmSightPull(adj, *member);
                    }
                    remixapi_Transform xform = {};
                    for (int r = 0; r < 3; ++r) {
                        const int srcRow = mirrorBase ? (r == 0 ? 1 : (r == 1 ? 0 : 2)) : r;
                        for (int c = 0; c < 4; ++c) {
                            xform.matrix[r][c] = src[srcRow][c];
                        }
                    }
                    rec.instanceTransforms.push_back(xform);
                    // Extra placements of this member, right after it (same
                    // mirror-base row swap). Order is fixed per drawable, so
                    // the batched identity stays stable frame to frame.
                    if (member->extraInstances) {
                        for (const auto& ex : *member->extraInstances) {
                            remixapi_Transform xt = {};
                            for (int r = 0; r < 3; ++r) {
                                const int srcRow = mirrorBase ? (r == 0 ? 1 : (r == 1 ? 0 : 2)) : r;
                                for (int c = 0; c < 4; ++c) {
                                    xt.matrix[r][c] = ex[(size_t)srcRow * 4 + c];
                                }
                            }
                            rec.instanceTransforms.push_back(xt);
                        }
                    }
                }
                if (mirrorBase) {
                    rec.baseTransform.matrix[0][1] = 1.0f;
                    rec.baseTransform.matrix[1][0] = 1.0f;
                    rec.baseTransform.matrix[2][2] = 1.0f;
                } else {
                    rec.baseTransform.matrix[0][0] = 1.0f;
                    rec.baseTransform.matrix[1][1] = 1.0f;
                    rec.baseTransform.matrix[2][2] = 1.0f;
                }
                if (bucketDumpLeft > 0 && !anyExtras) {  // the dump pairs member i with instance i
                    --bucketDumpLeft;
                    DumpBatchedBucket(rec, members);
                }
            }

            // Member identity for the post-present write-back. Recorded after
            // the batched path's sort so the order matches instanceTransforms.
            rec.memberHashes.reserve(members.size());
            for (const DrawableInstance* member : members) {
                rec.memberHashes.push_back(member->selfHash);
            }
            return rec;
        };

        for (auto& [bucketKey, bucket] : buckets) {
            if (bucket.members.empty()) continue;

            // Frustum + occlusion cull, applied at BUCKET granularity: skip
            // only when EVERY member is culled (by frustum OR occlusion). The
            // runtime folds the whole per-instance transform array (content
            // AND order) into the batched-draw identity hash
            // (computeExternalDrawIdentityHash), so submitting a batch minus
            // its off-screen members would re-key the batch on every
            // membership change -- a full processDrawCallState retranslation
            // per affected bucket, every frame the camera turns (the exact
            // CS-thread storm the preserve path exists to prevent).
            // All-or-nothing keeps every identity byte-stable; a
            // partially-visible batch rides along whole, costing only TLAS
            // residency for its off-screen members. Fully-hidden buckets (the
            // common case behind the camera or behind a wall) drop entirely.
            // Retained static buckets ride through culling (see
            // cullingKeepRetained): hiding them made the runtime drop and
            // rebuild their instances every time the camera turned.
            const bool keepRetained = g_config.cullingKeepRetained &&
                g_config.retainedInstances && RemixAPI::GetRetainedApi() &&
                !bucketKey.vm && !bucket.members[0]->isSkinned;
            if (!keepRetained && (frustumCullActive || occlusionCullActive || hzbCullActive)) {
                bool allCulled = true;
                bool allFrustum = true;      // attribution ladder: frustum ...
                bool allFrustOrOccl = true;  // ... then occlusion, else Hi-Z
                for (const DrawableInstance* m : bucket.members) {
                    if (!m->frustumCulled && !m->occlusionCulled && !m->hzbCulled) {
                        allCulled = false;
                        break;
                    }
                    if (!m->frustumCulled) allFrustum = false;
                    if (!m->frustumCulled && !m->occlusionCulled) allFrustOrOccl = false;
                }
                if (allCulled) {
                    if (allFrustum) {
                        skippedFrustum += bucket.members.size();
                        ++skippedFrustumBuckets;
                    } else if (allFrustOrOccl) {
                        skippedOcclusion += bucket.members.size();
                        ++skippedOcclusionBuckets;
                    } else {
                        skippedHzb += bucket.members.size();
                        ++skippedHzbBuckets;
                    }
                    // Keep skipped members' resources LRU-live at a spread
                    // cadence (~1/60 of members per frame; grace is 600, and
                    // 75 under pressure-tightening, so 60 clears both). A
                    // frustum-culled drawable is still logically present --
                    // letting the texture LRU cascade it away would turn
                    // every camera swing into re-resolve churn. VRAM under
                    // pressure stays the parking tiers' call: parked entries
                    // leave g_drawables and stop being stamped here.
                    for (DrawableInstance* m : bucket.members) {
                        // Addition, not XOR: (P + frame) walks every residue
                        // mod 60, guaranteeing exactly one stamp per member
                        // per 60-frame window.
                        if (((reinterpret_cast<uintptr_t>(m) >> 4) + currentFrame) % 60 != 0) {
                            continue;
                        }
                        m->lastDrawnFrame = currentFrame;
                        if (m->materialHash != 0) {
                            auto matIt = g_materialCache.find(m->materialHash);
                            if (matIt != g_materialCache.end()) {
                                matIt->second.lastDrawnFrame = currentFrame;
                            }
                        }
                        for (uint64_t texHash : m->textureHashes) {
                            auto texIt = g_textureHandles.find(texHash);
                            if (texIt != g_textureHandles.end()) {
                                texIt->second.lastDrawnFrame = currentFrame;
                            }
                        }
                    }
                    // Still in the scene: its retained registration stays
                    // (hidden), not idle-destroyed.
                    g_culledBucketMeshes.insert(BucketKey{ bucketKey.mesh, false, bucketKey.material });
                    continue;
                }
            }

            buildRecord(bucketKey, bucket.members);
        }

        // Dirty-driven: re-emit the static buckets that changed. One that
        // emptied, or gained a dynamic member, gives up its retained
        // registration instead (the per-frame pass owns that key now, or
        // nothing does). Clean static buckets emit nothing: their
        // registrations are held and the runtime keeps replaying them.
        if (dirtyMode) {
            // Visible members of a LOD-chunk bucket (scratch, Remix thread).
            static std::vector<DrawableInstance*> s_chunkVisible;
            for (SceneBucket* sb : g_sceneDirty) {
                if (!sb->dirty) continue;
                std::vector<DrawableInstance*>* list = &sb->members;
                if (sb->chunkCount != 0 && !SceneFullDynamic(*sb)) {
                    s_chunkVisible.clear();
                    for (DrawableInstance* m : sb->members) {
                        if (!SceneIsChunk(*m) || m->chunkVisible) s_chunkVisible.push_back(m);
                    }
                    list = &s_chunkVisible;
                }
                // [Culling] FullDetailFollowsCell: members whose cell is
                // detached stay filed but are not emitted. A bucket left with
                // none gives up its registration below (hidden this frame by
                // the retained bookkeeping, destroyed after the idle window).
                if (!g_cellHiddenKeys.empty() && !SceneFullDynamic(*sb)) {
                    bool anyHidden = false;
                    for (DrawableInstance* m : *list) {
                        if (g_cellHiddenKeys.count(m->selfHash)) { anyHidden = true; break; }
                    }
                    if (anyHidden) {
                        static std::vector<DrawableInstance*> s_cellVisible;
                        s_cellVisible.clear();
                        for (DrawableInstance* m : *list) {
                            if (!g_cellHiddenKeys.count(m->selfHash)) s_cellVisible.push_back(m);
                        }
                        s_chunkVisible.swap(s_cellVisible);
                        list = &s_chunkVisible;
                    }
                }
                if (SceneFullDynamic(*sb) || list->empty()) {
                    // Every member is gone (not merely hidden LOD chunks):
                    // the registration is hidden this frame and destroyed in
                    // the next batch.
                    if (sb->members.empty() && sb->hasRetained &&
                        g_config.retainedDestroyBatchFrames > 0) {
                        auto rit = g_retained.find(sb->retainedKey);
                        if (rit != g_retained.end()) {
                            RetainedDoom(rit->second, currentFrame);
                            RetainedCandidate(rit->first, rit->second);
                        }
                    }
                    SceneReleaseRetained(*sb, currentFrame);
                    sb->dirty = false;
                    sb->verifyProbe = false;
                    continue;
                }
                DrawRecord& rec = buildRecord(sb->key, *list);
                rec.sceneOwner = sb;
                if (list == &sb->members) {
                    // A batched build sorts the member list; keep the slots in step.
                    for (uint32_t k = 0; k < (uint32_t)sb->members.size(); ++k) {
                        sb->members[k]->sceneIndex = k;
                    }
                }
                ++sceneDirtyEmitted;
            }
        }

        // Snapshot emission is bucket work, not draw work.
        const PerfClock::time_point tBucket2 = PerfClock::now();
        dBucket += tBucket2 - tBucket1;
        PerfLog::AddPhaseNs(PerfLog::Phase::OfBucketRecords, nsSince(tBucket1, tBucket2));

        // ------------------------------------------------------------------
        // Submission -- g_renderStateMutex RELEASED.
        //
        // This is the whole point of the snapshot: the DrawInstance loop used
        // to run with the lock held, so every game-thread SubmitDrawable
        // blocked behind the full submission of the frame in flight. Nothing
        // below touches g_drawables / g_meshCache / g_materialCache /
        // g_textureHandles -- only the snapshot's own storage, which no other
        // thread can see.
        // ------------------------------------------------------------------
        lock.unlock();

        // The same read the dirty-driven mode was decided on, so a host
        // setting flipped mid-frame cannot send a dirty-driven record down
        // the DrawInstance path.
        const RemixAPI::RetainedApi* retained = retainedForMode;
        // RetainedInstances switched off live (host settings): unregister
        // everything the retained path still holds, so those draws neither
        // linger in the runtime nor resurface stale when it is switched back
        // on. The buckets go through DrawInstance below from this frame.
        if (!retained && !g_retained.empty()) {
            if (const RemixAPI::RetainedApi* r = RemixAPI::GetRetainedApi()) {
                std::vector<uint64_t> handles;
                handles.reserve(g_retained.size());
                for (const auto& kv : g_retained) handles.push_back(kv.second.handle);
                RemixCallGuarded("DestroyRetainedInstances(disabled)", [&] {
                    r->destroyMany(handles.data(), (uint32_t)handles.size());
                });
            }
            _MESSAGE("FO4RemixPlugin: [Retained] disabled live; unregistered %zu retained instances",
                     g_retained.size());
            g_retained.clear();
            g_retainedCandidates.clear();
            g_retainedDoomedCount = 0;
        }
        std::vector<remixapi_RetainedInstanceUpdate> retainedUpdates;
        uint32_t retainedCreated = 0, retainedRedescribed = 0;

        for (DrawRecord& rec : g_frameSnapshot) {
            remixapi_InstanceInfo instance = {};
            instance.sType         = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO;
            instance.mesh          = rec.mesh;
            instance.doubleSided   = rec.doubleSided;
            instance.categoryFlags = rec.categoryFlags;
            // [Output]: the retained path registers absolute (scaled)
            // transforms -- the runtime subtracts the origin itself
            // (DrawRetainedInstances below) -- everything else goes out fully
            // rebased. Decided the same way as `retainable` below.
            const bool retainedXf = retained && (rec.boneTransforms.empty() || rec.poseRevision != 0) && !rec.perFrame &&
                !(rec.categoryFlags & REMIXAPI_INSTANCE_CATEGORY_BIT_VIEW_MODEL);
            g_out.Affine(rec.baseTransform, instance.transform, !retainedXf);
            if (rec.outTranslationValid) {
                for (int r = 0; r < 3; ++r) instance.transform.matrix[r][3] = rec.outTranslation[r];
            }

            // pNext chain rebuilt here: the ext structs can't carry pNext
            // across the snapshot copy (the pointers would name last frame's
            // stack). Chain shape matches what the inline build produced:
            // gpuInstancing -> blend, or bones -> blend, or blend alone.
            remixapi_InstanceInfoGpuInstancingEXT  gpuExt   = {};
            remixapi_InstanceInfoBlendEXT          blendExt = rec.blend;
            remixapi_InstanceInfoBoneTransformsEXT bonesExt = {};

            void* chainTail = nullptr;
            if (rec.hasBlend) {
                blendExt.pNext = nullptr;
                chainTail = &blendExt;
            }

            if (!rec.instanceTransforms.empty()) {
                gpuExt.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_GPU_INSTANCING_EXT;
                gpuExt.pNext = chainTail;
                gpuExt.instanceTransforms_values = rec.instanceTransforms.data();
                gpuExt.instanceTransforms_count  = (uint32_t)rec.instanceTransforms.size();
                instance.pNext = &gpuExt;
            } else if (!rec.boneTransforms.empty()) {
                bonesExt.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_BONE_TRANSFORMS_EXT;
                bonesExt.pNext = chainTail;
                bonesExt.boneTransforms_values = rec.boneTransforms.data();
                bonesExt.boneTransforms_count  = (uint32_t)rec.boneTransforms.size();
                instance.pNext = &bonesExt;
            } else {
                instance.pNext = chainTail;
            }

            // [Materials] PerInstanceMaterial: geometry-only mesh, material
            // on the instance. Only set when the runtime reported support.
            remixapi_InstanceInfoMaterialOverrideEXT matExt = {};
            if (rec.materialOverride) {
                matExt.sType    = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_MATERIAL_OVERRIDE_EXT;
                matExt.pNext    = instance.pNext;
                matExt.material = rec.materialOverride;
                instance.pNext  = &matExt;
            }
            // [Foliage] WindAnimation / WindGrass (perFrame, so never retained
            // below). Grass only on a GPU-instanced draw: the runtime shears
            // each placement.
            // [Effects] SmokeInReflections: camera rays skip the traced copy.
            remixapi_InstanceInfoRayVisibilityEXT raysExt = {};
            if (rec.secondaryRaysOnly) {
                raysExt.sType    = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_RAY_VISIBILITY_EXT;
                raysExt.bodySize = (uint32_t)(sizeof(raysExt) - offsetof(remixapi_InstanceInfoRayVisibilityEXT, bodySize));
                raysExt.revision = 1;
                raysExt.flags    = REMIXAPI_INSTANCE_RAY_VISIBILITY_FLAG_SECONDARY_ONLY;
                raysExt.pNext    = instance.pNext;
                instance.pNext   = &raysExt;
            }
            remixapi_InstanceInfoSoftEdgeEXT edgeExt = {};
            if (rec.softEdge > 0.0f) {
                edgeExt.sType        = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_SOFT_EDGE_EXT;
                edgeExt.bodySize     = (uint32_t)(sizeof(edgeExt) - offsetof(remixapi_InstanceInfoSoftEdgeEXT, bodySize));
                edgeExt.revision     = 1;
                edgeExt.fadeDistance = rec.softEdge;
                edgeExt.pNext        = instance.pNext;
                instance.pNext       = &edgeExt;
            }
            remixapi_InstanceInfoWindEXT windExt = rec.wind;
            if (rec.hasWind &&
                (rec.wind.model == FoliageWind::kModelTree || !rec.instanceTransforms.empty())) {
                if (rec.wind.model == FoliageWind::kModelGrass) ++s_grassWindDraws;
                windExt.pNext  = instance.pNext;
                instance.pNext = &windExt;
            }

            // Retained path. First-person composition changes every frame, so
            // those draws gain nothing from registration and stay on
            // DrawInstance below; so do skinned ones without [Performance]
            // RetainSkinned.
            const bool retainable = retained && (rec.boneTransforms.empty() || rec.poseRevision != 0) && !rec.perFrame &&
                !(rec.categoryFlags & REMIXAPI_INSTANCE_CATEGORY_BIT_VIEW_MODEL);
            if (retainable) {
                const bool batched = !rec.instanceTransforms.empty();
                uint64_t desc = HashBytes(&rec.doubleSided, sizeof(rec.doubleSided));
                desc = HashBytes(&rec.categoryFlags, sizeof(rec.categoryFlags), desc);
                const uint32_t blendKey[8] = {
                    rec.hasBlend ? 1u : 0u,
                    rec.blend.alphaTestEnabled, rec.blend.alphaTestReferenceValue,
                    rec.blend.alphaTestCompareOp, rec.blend.alphaBlendEnabled,
                    rec.blend.srcColorBlendFactor, rec.blend.dstColorBlendFactor,
                    rec.blend.textureColorArg2Source };
                desc = HashBytes(blendKey, sizeof(blendKey), desc);
                if (batched) {
                    desc = HashWords(&rec.baseTransform, sizeof(rec.baseTransform), desc);
                    desc = HashWords(rec.instanceTransforms.data(),
                                     rec.instanceTransforms.size() * sizeof(remixapi_Transform), desc);
                }

                if (rec.poseRevision != 0) desc = HashBytes(&rec.poseRevision, sizeof(rec.poseRevision), desc);

                const RetainedKey key { rec.mesh, rec.categoryFlags, rec.materialOverride };
                auto rit = g_retained.find(key);
                if (rec.poseKept) {
                    // Without its bones there is nothing to describe it with.
                    if (rit == g_retained.end()) continue;
                    if (rit->second.descHash != desc) {
                        // Something else about it changed: all of it goes out
                        // next frame, with the bones.
                        rit->second.poseRevision = 0;
                        desc = rit->second.descHash;
                    }
                }
                remixapi_ErrorCode rerr = REMIXAPI_ERROR_CODE_SUCCESS;
                int rguard = 0;
                bool changedRuntime = false;  // verify pass: this emission changed something
                if (rit == g_retained.end()) {
                    uint64_t handle = 0;
                    rguard = RemixCallGuarded("CreateRetainedInstance", [&] {
                        rerr = retained->create(&instance, &handle);
                    });
                    if (rguard == 0 && rerr == REMIXAPI_ERROR_CODE_SUCCESS && handle) {
                        RetainedEntry e;
                        e.handle = handle;
                        e.descHash = desc;
                        e.transform = rec.baseTransform;
                        e.poseRevision = rec.poseRevision;
                        e.lastLiveFrame = currentFrame;
                        g_retained.emplace(key, e);
                        rit = g_retained.find(key);
                        RetainedCandidate(rit->first, rit->second);
                        ++retainedCreated;
                        changedRuntime = true;
                    }
                } else if (rit->second.descHash != desc) {
                    rguard = RemixCallGuarded("UpdateRetainedInstance", [&] {
                        rerr = retained->update(rit->second.handle, &instance);
                    });
                    if (rguard == 0 && rerr == REMIXAPI_ERROR_CODE_SUCCESS) {
                        rit->second.descHash = desc;
                        rit->second.transform = rec.baseTransform;
                        rit->second.poseRevision = rec.poseRevision;
                        ++retainedRedescribed;
                        changedRuntime = true;
                    }
                } else if (!batched &&
                           memcmp(&rit->second.transform, &rec.baseTransform,
                                  sizeof(remixapi_Transform)) != 0) {
                    remixapi_RetainedInstanceUpdate u = {};
                    u.handle = rit->second.handle;
                    u.transform = instance.transform;  // [Output] scaled, not rebased
                    u.flags = REMIXAPI_RETAINED_UPDATE_TRANSFORM;
                    retainedUpdates.push_back(u);
                    rit->second.transform = rec.baseTransform;
                    changedRuntime = true;
                }

                if (rguard != 0 || rerr != REMIXAPI_ERROR_CODE_SUCCESS ||
                    rit == g_retained.end()) {
                    rec.outcome = rguard != 0 ? DrawOutcome::Faulted
                                              : DrawOutcome::NotSubmitted;
                    // A held registration whose re-description failed still
                    // describes the old bucket. Hand it back to the
                    // bookkeeping below, which hides it this frame -- what
                    // the per-frame path did with an entry it failed to
                    // re-emit (the settle step drops the bucket's claim).
                    if (rec.sceneOwner && rit != g_retained.end() &&
                        rit->second.heldByStatic) {
                        rit->second.heldByStatic = false;
                        RetainedCandidate(rit->first, rit->second);
                        const uint64_t last = currentFrame > 0 ? currentFrame - 1 : 0;
                        rit->second.lastUsedFrame = (std::max)(rit->second.lastUsedFrame, last);
                        rit->second.lastLiveFrame = (std::max)(rit->second.lastLiveFrame, last);
                    }
                    continue;
                }
                if (!rit->second.visible) {
                    remixapi_RetainedInstanceUpdate u = {};
                    u.handle = rit->second.handle;
                    u.flags = REMIXAPI_RETAINED_UPDATE_VISIBILITY;
                    u.visible = 1;
                    retainedUpdates.push_back(u);
                    rit->second.visible = true;
                    changedRuntime = true;
                }
                rit->second.lastUsedFrame = currentFrame;
                rit->second.lastLiveFrame = currentFrame;
                RetainedUndoom(rit->second);  // emitted again before its batch: rescued
                if (rec.sceneOwner) {
                    // Dirty-driven static bucket: the registration is held
                    // from here on (see the bookkeeping below). A verify
                    // probe that had to change anything was a missed mark.
                    rit->second.heldByStatic = true;
                    if (changedRuntime &&
                        static_cast<const SceneBucket*>(rec.sceneOwner)->verifyProbe) {
                        ++sceneStaleFound;
                    }
                }
                hasAnyMeshes = true;
                rec.outcome = DrawOutcome::Succeeded;
                ++statRetainedEmitted;
                continue;
            }

            // SEH-guarded: a stale Remix mesh handle can fault inside
            // DrawInstance. C++-guarded: a thrown exception (e.g. bad_alloc
            // under VRAM pressure, or a dxvk-remix-internal type) is logged
            // via e.what() by the inner CallDrawInstanceCxxGuarded helper.
            // Pre-set drawErr to GENERAL_FAILURE so the record stays
            // NotSubmitted if either wrapper catches.
            remixapi_ErrorCode drawErr = REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
            unsigned long drawExcCode = 0;
            const int guardRc = CallDrawInstanceGuarded(api, &instance, &drawErr, &drawExcCode);
            if (guardRc == 1) {
                _MESSAGE("FO4RemixPlugin: [OnFrame] SEH CRASH CAUGHT in DrawInstance "
                         "meshHandle=%p batchSize=%zu exception=0x%08lX -- nulling member meshHandles to skip permanently",
                         (void*)rec.mesh, rec.memberHashes.size(), drawExcCode);
                rec.outcome = DrawOutcome::Faulted;
                ++statDrawFailed;
                continue;
            }
            if (guardRc == 2) {
                // C++ exception already logged by the inner helper with what().
                rec.outcome = DrawOutcome::Faulted;
                ++statDrawFailed;
                continue;
            }
            if (drawErr == REMIXAPI_ERROR_CODE_SUCCESS) {
                // Effects alone are not a scene: they must not switch the
                // native output over to Remix (and raster suppression on).
                if (!rec.perFrame) hasAnyMeshes = true;
                rec.outcome = DrawOutcome::Succeeded;
                ++statDrawCalls;
                statDrawInstances += rec.instanceTransforms.empty()
                    ? 1u : (uint32_t)rec.instanceTransforms.size();
            } else {
                ++statDrawFailed;
            }
        }

        // Retained bookkeeping for buckets not emitted this frame: hide the
        // culled ones (they come back with a visibility flip, not a
        // re-registration), unregister the ones idle long enough to be gone.
        // Then one batched update, one batched destroy, one replay.
        if (retained) {
            PerfLog::Scope perfRetainedScope(PerfLog::Phase::OfDrawRetained);
            std::vector<uint64_t> retainedDoomed;
            // Batched destroy of registrations whose objects left the world
            // (RetainedDestroyBatchFrames): once the window since the first
            // of them has passed, all of them go in this frame's destroy call.
            const uint32_t doomBatch = g_config.retainedDestroyBatchFrames;
            const bool flushDoomed = g_retainedDoomedCount > 0 &&
                (doomBatch == 0 || currentFrame - g_retainedDoomSince >= doomBatch);
            // One entry's bookkeeping. True = erased.
            auto book = [&](std::unordered_map<RetainedKey, RetainedEntry, RetainedKeyHash>::iterator it)
                -> bool {
                RetainedEntry& e = it->second;
                if (e.doomed) {
                    // Not re-emitted this frame (that would have rescued it):
                    // hidden at once, destroyed with its batch. The runtime
                    // gives hidden geometry its own BLAS
                    // (rtx.ownBlasForToggledInstancesFrames), so the hide
                    // rebuilds the merged bucket it leaves and the destroy
                    // only removes a TLAS instance.
                    if (e.visible && !flushDoomed) {
                        remixapi_RetainedInstanceUpdate u = {};
                        u.handle = e.handle;
                        u.flags = REMIXAPI_RETAINED_UPDATE_VISIBILITY;
                        u.visible = 0;
                        retainedUpdates.push_back(u);
                        e.visible = false;
                        ++g_retainedDoomHiddenWindow;
                    }
                    if (flushDoomed) {
                        retainedDoomed.push_back(e.handle);
                        if (g_retainedDoomedCount > 0) --g_retainedDoomedCount;
                        ++g_retainedDoomDestroyedTotal;
                        g_retained.erase(it);
                        return true;
                    }
                    return false;
                }
                // heldByStatic: a clean dirty-driven static bucket owns it --
                // emitted as far as this bookkeeping is concerned.
                if (e.lastUsedFrame != currentFrame && !e.heldByStatic) {
                    if (g_culledBucketMeshes.count(BucketKey{ it->first.mesh, false, it->first.material })) {
                        e.lastLiveFrame = currentFrame;
                    }
                    if (currentFrame - e.lastLiveFrame > kRetainedIdleDestroyFrames) {
                        retainedDoomed.push_back(e.handle);
                        g_retained.erase(it);
                        return true;
                    }
                    if (e.visible) {
                        remixapi_RetainedInstanceUpdate u = {};
                        u.handle = e.handle;
                        u.flags = REMIXAPI_RETAINED_UPDATE_VISIBILITY;
                        u.visible = 0;
                        retainedUpdates.push_back(u);
                        e.visible = false;
                    }
                }
                return false;
            };
            uint64_t retainedVisited = 0;
            if (!g_config.retainedIncrementalBookkeeping) {
                // Old path: every registration, every frame.
                for (auto it = g_retained.begin(); it != g_retained.end();) {
                    auto next = std::next(it);
                    ++retainedVisited;
                    book(it);
                    it = next;
                }
                // Keep the candidate list exact for a switch back.
                g_retainedCandidates.clear();
                for (auto& kv : g_retained) {
                    kv.second.inCandidates = false;
                    if (kv.second.doomed || !kv.second.heldByStatic) {
                        RetainedCandidate(kv.first, kv.second);
                    }
                }
            } else {
                // Only entries that are doomed or not held can have work; a
                // held, live entry is dropped from the list (the old loop
                // skipped it too) until something releases it again.
                size_t keep = 0;
                for (size_t i = 0; i < g_retainedCandidates.size(); ++i) {
                    const RetainedKey k = g_retainedCandidates[i];
                    auto it = g_retained.find(k);
                    if (it == g_retained.end()) continue;       // gone
                    RetainedEntry& e = it->second;
                    if (e.candFrame == currentFrame) continue;   // listed twice
                    e.candFrame = currentFrame;
                    ++retainedVisited;
                    if (!e.doomed && e.heldByStatic) {
                        e.inCandidates = false;
                        continue;
                    }
                    if (book(it)) continue;                      // erased
                    g_retainedCandidates[keep++] = k;
                }
                g_retainedCandidates.resize(keep);
                // Self-check every 1800 frames (Diagnostics on): an entry
                // with work that is not listed is a missed mark. Logged and
                // listed (it is booked from the next frame).
                if (g_config.diagEnabled && (currentFrame % 1800) == 1350) {
                    size_t missed = 0;
                    for (auto& kv : g_retained) {
                        RetainedEntry& e = kv.second;
                        if ((e.doomed || !e.heldByStatic) && !e.inCandidates) {
                            ++missed;
                            RetainedCandidate(kv.first, e);
                        }
                    }
                    _MESSAGE("FO4RemixPlugin: [PluginCpu] retained verify: registered=%zu listed=%zu "
                             "missed=%zu visitedThisFrame=%llu",
                             g_retained.size(), g_retainedCandidates.size(), missed,
                             (unsigned long long)retainedVisited);
                }
            }
            PerfLog::AddCount(PerfLog::Count::RetainedVisited, retainedVisited);
            RemixCallGuarded("UpdateRetainedInstances", [&] {
                retained->updateMany(retainedUpdates.data(), (uint32_t)retainedUpdates.size());
            });
            RemixCallGuarded("DestroyRetainedInstances", [&] {
                retained->destroyMany(retainedDoomed.data(), (uint32_t)retainedDoomed.size());
            });
            // The runtime rebases every retained registration by the same
            // render origin the rest of the frame used.
            float retainedOrigin[3];
            g_out.OriginOut(retainedOrigin);
            const float* retainedOriginPtr = g_out.originValid ? retainedOrigin : nullptr;
            RemixCallGuarded("DrawRetainedInstances", [&] { retained->draw(retainedOriginPtr); });

            static uint32_t s_retainedLog = 0;
            if (++s_retainedLog % 300 == 1) {
                _MESSAGE("FO4RemixPlugin: [Retained] registered=%zu created=%u redescribed=%u "
                         "deltas=%zu destroyed=%zu (this frame) | awaitingBatchDestroy=%zu "
                         "hiddenAtDoom=%llu (last 300 frames) batchDestroyedTotal=%llu",
                         g_retained.size(), retainedCreated, retainedRedescribed,
                         retainedUpdates.size(), retainedDoomed.size(),
                         g_retainedDoomedCount,
                         (unsigned long long)g_retainedDoomHiddenWindow,
                         (unsigned long long)g_retainedDoomDestroyedTotal);
                g_retainedDoomHiddenWindow = 0;
            }
        }

        dDraw = PerfClock::now() - tBucket2;

        // ------------------------------------------------------------------
        // Write-back -- lock retaken. Members are re-found by hash: the lock
        // was open across the submission, so an entry may legitimately have
        // been erased (TTL eviction, a reload wave) and a miss is normal.
        // ------------------------------------------------------------------
        lock.lock();
        PerfLog::Scope perfWritebackScope(PerfLog::Phase::OfWriteback);
        // [Performance] LruStampFrames: the material / texture stamps only
        // feed the LRU sweeps, which consider refcount-zero entries older
        // than 75-600 frames; a drawn member re-stamps them at most every N
        // frames (the hash lookups were most of this loop).
        const uint64_t lruStampFrames = g_config.lruStampFrames > 1 ? g_config.lruStampFrames : 1;
        for (const DrawRecord& rec : g_frameSnapshot) {
            if (rec.outcome == DrawOutcome::NotSubmitted) continue;
            const bool faulted = (rec.outcome == DrawOutcome::Faulted);
            for (uint64_t memberHash : rec.memberHashes) {
                auto dIt = g_drawables.find(memberHash);
                if (dIt == g_drawables.end()) continue;
                DrawableInstance& member = dIt->second;
                if (faulted) {
                    // Skip permanently; the LRU sweep cleans up after.
                    SceneRemove(member);
                    member.meshHandle = nullptr;
                    continue;
                }
                member.lastDrawnFrame = currentFrame;
                if (lruStampFrames > 1) {
                    if (member.lruStampFrame != 0 &&
                        currentFrame - member.lruStampFrame < lruStampFrames) {
                        continue;
                    }
                    member.lruStampFrame = currentFrame;
                }
                if (member.materialHash != 0) {
                    auto matIt = g_materialCache.find(member.materialHash);
                    if (matIt != g_materialCache.end()) {
                        matIt->second.lastDrawnFrame = currentFrame;
                    }
                }
                for (uint64_t texHash : member.textureHashes) {
                    auto texIt = g_textureHandles.find(texHash);
                    if (texIt != g_textureHandles.end()) {
                        texIt->second.lastDrawnFrame = currentFrame;
                    }
                }
            }
        }

        // Dirty-driven scene: settle the re-emitted static buckets. A
        // success takes (or keeps) ownership of the registration and clears
        // the mark; a failure stays dirty and is retried next frame, as the
        // per-frame path retried every frame.
        for (const DrawRecord& rec : g_frameSnapshot) {
            if (!rec.sceneOwner) continue;
            SceneBucket* sb = static_cast<SceneBucket*>(rec.sceneOwner);
            sb->verifyProbe = false;
            if (rec.outcome != DrawOutcome::Succeeded) {
                // Failed: its registration (if any) was handed back to the
                // bookkeeping in the submission loop. Drop the claim; the
                // bucket stays dirty and retries next frame.
                SceneReleaseRetained(*sb, currentFrame);
                continue;
            }
            const RetainedKey key{ rec.mesh, rec.categoryFlags, rec.materialOverride };
            if (sb->hasRetained && !(sb->retainedKey == key)) {
                SceneReleaseRetained(*sb, currentFrame);
            }
            if (!sb->hasRetained) {
                sb->hasRetained = true;
                sb->retainedKey = key;
                ++g_sceneHeldCount;
            }
            sb->dirty = false;
        }
        // Drop settled buckets from the dirty list; erase the ones left
        // empty (their registration was released above). Outside the mode
        // nothing is emitted: the list is only drained so empty buckets do
        // not pile up (entering the mode marks every bucket dirty anyway).
        {
            size_t keep = 0;
            for (size_t i = 0; i < g_sceneDirty.size(); ++i) {
                SceneBucket* sb = g_sceneDirty[i];
                if (dirtyMode && sb->dirty) {
                    g_sceneDirty[keep++] = sb;
                    continue;
                }
                sb->inDirtyList = false;
                if (sb->members.empty() && sb->dynamicCount == 0 && !sb->hasRetained) {
                    g_sceneBuckets.erase(sb->key);
                }
            }
            g_sceneDirty.resize(keep);
        }
        if (dirtyMode && g_sceneHeldCount > 0) hasAnyMeshes = true;
    }

    // Dirty-driven scene counters for the periodic [Scene] line.
    static uint64_t s_sceneAccDirty = 0, s_sceneAccDynamic = 0, s_sceneAccFrames = 0,
                    s_sceneAccStale = 0, s_sceneAccMisfiled = 0, s_sceneAccVerifies = 0,
                    s_sceneAccChunk = 0;
    if (g_sceneModeActive) {
        s_sceneAccDirty   += sceneDirtyEmitted;
        s_sceneAccDynamic += sceneDynamicMembers;
        s_sceneAccChunk   += sceneChunkMembers;
        ++s_sceneAccFrames;
        if (sceneVerifyFrame) {
            if (sceneVerifyPassStart) ++s_sceneAccVerifies;
            s_sceneAccStale    += sceneStaleFound;
            s_sceneAccMisfiled += sceneMisfiled;
            if (sceneStaleFound != 0 || sceneMisfiled != 0) {
                static int s_verifyLogs = 0;
                if (s_verifyLogs < 40) {
                    ++s_verifyLogs;
                    _MESSAGE("FO4RemixPlugin: [Scene] verify MISMATCH: %zu clean static "
                             "buckets were stale, %zu drawables misfiled (re-filed)",
                             sceneStaleFound, sceneMisfiled);
                }
            }
        }
    }

    s_accLockWaitNs += nsSince(tEnter, tLocked);
    s_accSnapNs     += nsSince(tSnap0, tSnap1);
    s_accBucketNs   += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(dBucket).count();
    s_accDrawNs     += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(dDraw).count();
    s_maxLockWaitNs  = (std::max)(s_maxLockWaitNs, nsSince(tEnter, tLocked));

    // Periodic status log (every ~5 seconds)
    static uint32_t s_frameCounter = 0;
    s_frameCounter++;
    if (s_frameCounter % 300 == 0) {
        // Stats-only full-map snapshot, once per window (diagnostic). The
        // per-frame snapshot this replaced ran 300x as often for the same
        // information.
        // Gated by [Diagnostics] StatusActiveStats (default off): the walk
        // costs a few ms of hkPresent every 300 frames for log-only numbers.
        if (g_config.statusActiveStats) {
            static std::unordered_set<uint64_t> statsScratch;
            statsScratch.clear();
            SemanticCapture::SnapshotActiveDrawables(Diagnostics::CurrentFrameIndex(),
                                                     kActiveAgeFrames, statsScratch,
                                                     &activeStats, nullptr);
        }
        _MESSAGE("FO4RemixPlugin: OnFrame status - drawables=%zu buckets=%zu batched=%zu skippedInactive=%zu "
                 "skippedChunkPlayerInside=%zu skippedChunkStale=%zu skippedChunkFar=%zu "
                 "chunkStaleHeldOffscreen=%zu chunks=%zu "
                 "chunkEngine[on=%d skipped=%zu heldByEngine=%zu hidden=%llu detached=%llu "
                 "toggled=%llu segHidden=%llu gridCovered=%llu lodRootHidden=%llu "
                 "unknownSeg=%llu gridValid=%d flips=%llu flickersSuppressed=%llu (window)] "
                 "skippedFrustum=%zu (%zu buckets) skippedOccl=%zu (%zu buckets) "
                 "skippedHzb=%zu (%zu buckets) hzbOccluders=%u hzbTris=%u "
                 "vmDrawn=%zu skippedVM=%zu "
                 "active=%u isLod=%u fadedIn=%u notVisible=%u lodFadingOut=%u forcedFadeOut=%u "
                 "player=(%.0f,%.0f,%.0f) poseDeadbandHeld=%llu (window)",
                 drawableCount, bucketCount, batchedBucketCount, skippedInactive,
                 skippedChunkPlayerInside, skippedChunkStale, skippedChunkFar,
                 chunkStaleHeldOffscreen, lodSnap.size(),
                 chunkEngineResidency ? 1 : 0, skippedChunkEngine, chunkHeldByEngine,
                 (unsigned long long)s_chunkResCounters.hidden,
                 (unsigned long long)s_chunkResCounters.detached,
                 (unsigned long long)s_chunkResCounters.toggled,
                 (unsigned long long)s_chunkResCounters.segHidden,
                 (unsigned long long)s_chunkResCounters.gridCovered,
                 (unsigned long long)s_chunkResCounters.lodRootHidden,
                 (unsigned long long)s_chunkResCounters.unknownSeg,
                 s_chunkResCounters.gridValid ? 1 : 0,
                 (unsigned long long)s_chunkResFlipsWindow,
                 (unsigned long long)s_chunkResSuppressedWindow,
                 skippedFrustum, skippedFrustumBuckets,
                 skippedOcclusion, skippedOcclusionBuckets,
                 skippedHzb, skippedHzbBuckets, s_hzbBuildOccluders, s_hzbBuildTris,
                 vmDrawn, skippedViewModel,
                 activeStats.total, activeStats.isLod, activeStats.fadedIn,
                 activeStats.notVisible, activeStats.lodFadingOut, activeStats.forcedFadeOut,
                 cam.playerWorldPos[0], cam.playerWorldPos[1], cam.playerWorldPos[2],
                 (unsigned long long)g_poseDeadbandHeld);
        g_poseDeadbandHeld = 0;
        s_chunkResFlipsWindow = 0;
        s_chunkResSuppressedWindow = 0;

        // [Culling] LodEngineResidency: what the engine's LOD and cell state
        // did to the Remix scene this window. latency = frames from Tick
        // first reading an engine hide to OnFrame hiding it (0 = same frame;
        // replacement holds count in it).
        if (lodEngine) {
            _MESSAGE("FO4RemixPlugin: [LodResidency] lod[tracked=%llu shown=%zu hiddenByEngine=%zu "
                     "(appCulled=%llu rootHidden=%llu toggled=%llu detached=%llu segHidden=%llu "
                     "gridCovered=%llu unknownSeg=%llu) partialCells=%llu segRebuildsPending=%llu "
                     "heldForReplacement=%llu notDrawn[hidden=%zu (neverDrawn=%zu) hides=%llu "
                     "shows=%llu] shownBySource[drawnNow=%zu neverDrawn=%zu] worldspace=%08X "
                     "loadedAreaCover[on=%d hidden=%llu cut=%llu]] "
                     "window[hides=%llu shows=%llu destroyed=%llu "
                     "seeded=%llu latencyFrames avg=%.2f max=%llu] "
                     "cells[attached=%llu detached=%llu unknown=%llu worldRoot=%d hides=%llu "
                     "shows=%llu hiddenNow=%zu latencyFrames avg=%.2f max=%llu] "
                     "releasesHoisted=%llu",
                     (unsigned long long)s_chunkResCounters.tracked, lodShownNow, skippedChunkEngine,
                     (unsigned long long)s_chunkResCounters.appCulled,
                     (unsigned long long)s_chunkResCounters.lodRootHidden,
                     (unsigned long long)s_chunkResCounters.toggled,
                     (unsigned long long)s_chunkResCounters.detached,
                     (unsigned long long)s_chunkResCounters.segHidden,
                     (unsigned long long)s_chunkResCounters.gridCovered,
                     (unsigned long long)s_chunkResCounters.unknownSeg,
                     (unsigned long long)s_chunkResCounters.partialSeg,
                     (unsigned long long)s_chunkResCounters.segRefresh,
                     (unsigned long long)s_chunkResCounters.heldForReplacement,
                     lodHiddenNotDrawn, lodHiddenNeverDrawn,
                     (unsigned long long)g_lodNotDrawnHidesWindow,
                     (unsigned long long)g_lodNotDrawnShowsWindow,
                     lodShownDrawnNow, lodShownNeverDrawn,
                     s_chunkResCounters.worldspace,
                     s_chunkResCounters.coverMode ? 1 : 0,
                     (unsigned long long)s_chunkResCounters.loadedArea,
                     (unsigned long long)s_chunkResCounters.loadedAreaCut,
                     (unsigned long long)g_lodHidesWindow, (unsigned long long)g_lodShowsWindow,
                     (unsigned long long)s_lodDestroyedWindow,
                     (unsigned long long)s_lodSeededWindow,
                     g_lodLatencyCount ? (double)g_lodLatencySum / (double)g_lodLatencyCount : 0.0,
                     (unsigned long long)g_lodLatencyMax,
                     (unsigned long long)s_cellResCounters.attached,
                     (unsigned long long)s_cellResCounters.detached,
                     (unsigned long long)s_cellResCounters.unknown,
                     s_cellResCounters.worldRootKnown ? 1 : 0,
                     (unsigned long long)g_cellHidesWindow, (unsigned long long)g_cellShowsWindow,
                     g_cellHiddenKeys.size(),
                     g_cellLatencyCount ? (double)g_cellLatencySum / (double)g_cellLatencyCount : 0.0,
                     (unsigned long long)g_cellLatencyMax,
                     (unsigned long long)g_releasesHoistedWindow);
        }
        g_lodHidesWindow = g_lodShowsWindow = 0;
        g_lodLatencySum = g_lodLatencyMax = g_lodLatencyCount = 0;
        g_cellHidesWindow = g_cellShowsWindow = 0;
        g_cellLatencySum = g_cellLatencyMax = g_cellLatencyCount = 0;
        g_releasesHoistedWindow = 0;
        g_lodNotDrawnHidesWindow = g_lodNotDrawnShowsWindow = 0;
        s_lodSeededWindow = s_lodDestroyedWindow = 0;

        // Perf: Remix-thread averages over the window (present/total lag one
        // frame -- they accumulate at the end of OnFrame). Game-thread costs
        // come from SemanticCapture's cumulative counters, diffed across the
        // window and normalized per game frame (Tick == one hkPresent).
        const auto game = SemanticCapture::GetPerfCounters();
        const uint64_t dTicks  = game.ticks  - s_lastGameCounters.ticks;
        const uint64_t dFires  = game.fires  - s_lastGameCounters.fires;
        const uint64_t dFireNs = game.fireNs - s_lastGameCounters.fireNs;
        const uint64_t dTickNs = game.tickNs - s_lastGameCounters.tickNs;
        s_lastGameCounters = game;
        _MESSAGE("FO4RemixPlugin: OnFrame perf (avg us/frame over 300) - "
                 "lockWait=%llu snap=%llu bucket=%llu draw=%llu present=%llu total=%llu | "
                 "max us: lockWait=%llu present=%llu total=%llu | "
                 "game thread: fires/frame=%llu fireUs/frame=%llu tickUs/frame=%llu gameFrames=%llu",
                 (unsigned long long)(s_accLockWaitNs / 300 / 1000),
                 (unsigned long long)(s_accSnapNs     / 300 / 1000),
                 (unsigned long long)(s_accBucketNs   / 300 / 1000),
                 (unsigned long long)(s_accDrawNs     / 300 / 1000),
                 (unsigned long long)(s_accPresentNs  / 300 / 1000),
                 (unsigned long long)(s_accTotalNs    / 300 / 1000),
                 (unsigned long long)(s_maxLockWaitNs / 1000),
                 (unsigned long long)(s_maxPresentNs  / 1000),
                 (unsigned long long)(s_maxTotalNs    / 1000),
                 (unsigned long long)(dTicks ? dFires  / dTicks        : 0),
                 (unsigned long long)(dTicks ? dFireNs / dTicks / 1000 : 0),
                 (unsigned long long)(dTicks ? dTickNs / dTicks / 1000 : 0),
                 (unsigned long long)dTicks);
        s_accLockWaitNs = s_accSnapNs = s_accBucketNs = 0;
        s_accDrawNs = s_accPresentNs = s_accTotalNs = 0;
        s_maxLockWaitNs = s_maxPresentNs = s_maxTotalNs = 0;

        // Dirty-driven scene over the same window: how much per-frame work
        // is left. staticBuckets are held by the runtime's retained replay;
        // only the re-emitted ones and the dynamic members cost CPU here.
        if (s_sceneAccFrames > 0) {
            size_t staticBuckets = 0, staticBatched = 0;
            {
                std::lock_guard<PerfLog::TimedMutex> rsLock(g_renderStateMutex);
                for (const auto& kv : g_sceneBuckets) {
                    if (kv.second.dynamicCount != 0 || kv.second.members.empty()) continue;
                    ++staticBuckets;
                    if (kv.second.members.size() > 1) ++staticBatched;
                }
            }
            _MESSAGE("FO4RemixPlugin: [Scene] dirty-driven - staticBuckets=%zu (batched %zu) "
                     "held=%zu dynamicBuckets=%zu | per frame: reemitted=%.1f dynamicMembers=%.1f "
                     "chunkVerdicts=%.1f | verify: passes=%llu staleBuckets=%llu misfiled=%llu",
                     staticBuckets, staticBatched, g_sceneHeldCount, g_sceneDynamic.size(),
                     (double)s_sceneAccDirty / s_sceneAccFrames,
                     (double)s_sceneAccDynamic / s_sceneAccFrames,
                     (double)s_sceneAccChunk / s_sceneAccFrames,
                     (unsigned long long)s_sceneAccVerifies,
                     (unsigned long long)s_sceneAccStale,
                     (unsigned long long)s_sceneAccMisfiled);
            s_sceneAccDirty = s_sceneAccDynamic = s_sceneAccFrames = s_sceneAccChunk = 0;
            s_sceneAccStale = s_sceneAccMisfiled = s_sceneAccVerifies = 0;
        }

        // [Materials] PerInstanceMaterial over the same window.
        if (g_config.perInstanceMaterial || g_matOverrideMeshes != 0) {
            uint64_t meshes, shared, saved, draws;
            {
                std::lock_guard<PerfLog::TimedMutex> rsLock(g_renderStateMutex);
                meshes = g_matOverrideMeshes;
                shared = g_matOverrideShared;
                saved  = g_matOverrideSaved;
                draws  = g_matOverrideDraws;
            }
            _MESSAGE("FO4RemixPlugin: [MatOverride] active=%d geometryOnlyMeshes=%llu drawables=%llu "
                     "sharedAcrossMaterials=%llu meshesAndBlasesSaved~%llu",
                     (g_config.perInstanceMaterial && RemixAPI::SupportsInstanceMaterialOverride()) ? 1 : 0,
                     (unsigned long long)meshes, (unsigned long long)draws,
                     (unsigned long long)shared, (unsigned long long)saved);
        }

        // Remix-side VRAM on the same cadence: pairs with present_hook's
        // process-wide [VRAM] line to split "the path tracer's budget" from
        // "what the game's raster path pins" during the SuppressGameRaster
        // A/B runs.
        VramStats vram{};
        if (GetVramStats(&vram)) {
            _MESSAGE("FO4RemixPlugin: [VRAM] remix allocated=%llu MiB used=%llu MiB "
                     "materialTex=%llu MiB buffers=%llu MiB accel=%llu MiB parked=%zu",
                     (unsigned long long)(vram.totalAllocatedBytes >> 20),
                     (unsigned long long)(vram.totalUsedBytes >> 20),
                     (unsigned long long)(vram.usedMaterialTextureBytes >> 20),
                     (unsigned long long)(vram.usedBufferBytes >> 20),
                     (unsigned long long)(vram.usedAccelerationStructureBytes >> 20),
                     g_pendingDestroyCount.load(std::memory_order_relaxed));
        }
    }

    if (!hasAnyMeshes && g_fallbackMesh) {
        // Fallback: place triangle in front of camera to keep path tracing alive
        float px = camParams.position.x + camParams.forward.x * 200.0f;
        float py = camParams.position.y + camParams.forward.y * 200.0f;
        float pz = camParams.position.z + camParams.forward.z * 200.0f;

        remixapi_Transform xform = {};
        xform.matrix[0][0] = 1.0f;
        xform.matrix[1][1] = 1.0f;
        xform.matrix[2][2] = 1.0f;
        xform.matrix[0][3] = px;
        xform.matrix[1][3] = py;
        xform.matrix[2][3] = pz;

        remixapi_InstanceInfo instance = {};
        instance.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO;
        instance.mesh = g_fallbackMesh;
        instance.transform = xform;
        instance.doubleSided = 1;
        instance.categoryFlags = 0;
        RemixCallGuarded("DrawInstance(fallback)",
                         [&] { api->DrawInstance(&instance); });
    }

    // ------------------------------------------------------------------
    // Placed lights (revived 2026-07-07). Drain the game thread's latest
    // snapshot, diff by hash (REFR formID -- static params per form, so an
    // existing hash keeps its handle), then draw every live handle: Remix
    // analytical lights are per-frame submissions like instances.
    // ------------------------------------------------------------------
    {
        FO4_TRACY_SCOPE("OnFrame.lights");
        PerfLog::Scope perfScope(PerfLog::Phase::OfLights);
        bool haveSnapshot = false;
        bool onlyChanges = false;  // the snapshot holds changed lights only: no light leaves
        std::vector<ExtractedLight> snapshot;
        {
            std::lock_guard<std::mutex> qlock(g_lightQueueMutex);
            if (g_lightSnapshotPending) {
                snapshot = std::move(g_lightSnapshot);
                g_lightSnapshot.clear();
                g_lightSnapshotPending = false;
                onlyChanges = g_lightSnapshotPartial;
                haveSnapshot = true;
            }
        }
        if (haveSnapshot && g_config.lightsEnabled) {
            // One entry per submitted light: a fixture's light is one per emitter.
            struct DesiredLight {
                const ExtractedLight* light;
                uint32_t emitter;
            };
            std::unordered_map<uint64_t, DesiredLight> desired;
            desired.reserve(snapshot.size());
            // A suppressed light (engine-list light the engine switched off,
            // seen by the follow pass) is left out, so its handles are destroyed.
            for (const auto& l : snapshot) {
                if (l.suppressed) continue;
                const uint32_t emitters = EmitterCount(l, g_config);
                desired.emplace(l.hash, DesiredLight{ &l, 0 });
                for (uint32_t i = 1; i < emitters; ++i) {
                    desired.emplace(FixtureLights::EmitterHash(l.hash, i), DesiredLight{ &l, i });
                }
            }

            for (auto it = g_lights.begin(); !onlyChanges && it != g_lights.end();) {
                if (desired.find(it->first) == desired.end()) {
                    if (it->second.handle) {
                        remixapi_LightHandle h = it->second.handle;
                        RemixCallGuarded("DestroyLight",
                                         [&] { api->DestroyLight(h); });
                    }
                    it = g_lights.erase(it);
                } else {
                    ++it;
                }
            }

            // Derives the submitted params for one extracted light (light_record.h).
            const float* const camPos = cam.valid ? cam.position : nullptr;
            // The player's face (axes swapped like the lights), 112 units above the feet.
            const float facePos[3] = { cam.playerWorldPos[1], cam.playerWorldPos[0], cam.playerWorldPos[2] + 112.0f };
            const bool editingFace = cam.valid && LoadingMenuWatch::LooksMenuOpen();
            const auto deriveRecord = [&](const ExtractedLight& light, uint32_t emitterIndex,
                                          LightRecord& rec) {
                DeriveLightRecord(light, emitterIndex, g_config, camPos, rec, editingFace ? facePos : nullptr);
            };

            const auto fillInfo = [](uint64_t lhash, const LightRecord& rec,
                                     remixapi_LightInfo& info,
                                     LightShapeInfo& shape,
                                     remixapi_AssetKeyEXT& assetKey) {
                FillLightInfo(lhash, rec, info, shape, assetKey);
            };

            static std::atomic<int> sLightLogs{0};
            uint32_t created = 0, failed = 0, updated = 0;
            const bool canLiveUpdate =
                g_config.lightsLiveUpdate && api->UpdateLightDefinition != nullptr;
            for (const auto& [lhash, entry] : desired) {
                const ExtractedLight& light = *entry.light;

                LightRecord next = {};
                deriveRecord(light, entry.emitter, next);
                // A gobo whose texture cannot be read is left off, so the light is not sent waiting for it.
                if (next.goboHash != 0 && !EnsureGoboTexture(api, next.goboHash, next.goboPath)) {
                    next.goboHash = 0;
                }
                if (light.assetKey != 0) {
                    // A fixture's first emitter keeps the light's key, the others add their index.
                    next.assetKey = light.assetKey;
                    next.assetAlias = lhash;
                    next.assetName = light.assetName;
                    if (entry.emitter) {
                        next.assetName += "|emitter|" + std::to_string(entry.emitter);
                        next.assetKey = AssetKeys::KeyOf(next.assetName);
                    }
                }

                auto existing = g_lights.find(lhash);
                if (existing != g_lights.end()) {
                    LightRecord& cur = existing->second;
                    // A change of shape or of [Lights] FixtureLights applies with LiveUpdate
                    // off too, as an update.
                    // The runtime changes a light's type on update. A destroy and
                    // create would lose the light: the destroy runs later, at Present.
                    const bool shapeChanged = next.shape != cur.shape || next.atFixture != cur.atFixture;
                    if (!cur.handle || next.SameAs(cur) ||
                        (!g_config.lightsLiveUpdate && !shapeChanged)) {
                        continue;  // unchanged (or legacy mode): keep as-is
                    }
                    if (canLiveUpdate || (shapeChanged && api->UpdateLightDefinition)) {
                        // In-place update on the same handle+hash: persistent
                        // RTXDI reservoirs survive, no boiling.
                        remixapi_LightInfo info;
                        LightShapeInfo shape;
                        remixapi_AssetKeyEXT assetKey;
                        fillInfo(lhash, next, info, shape, assetKey);
                        remixapi_ErrorCode updErr = REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
                        remixapi_LightHandle h = cur.handle;
                        RemixCallGuarded("UpdateLightDefinition",
                                         [&] { updErr = api->UpdateLightDefinition(h, &info); });
                        if (updErr == REMIXAPI_ERROR_CODE_SUCCESS) {
                            next.handle = cur.handle;
                            cur = next;
                            ++updated;
                            continue;
                        }
                        // Fall through to destroy+recreate on failure.
                    }
                    // No UpdateLightDefinition in this runtime (or it
                    // failed): recreate. Same hash, so the reservoir cost is
                    // the pre-2026-07-18 status quo, paid only on change.
                    remixapi_LightHandle h = cur.handle;
                    RemixCallGuarded("DestroyLight", [&] { api->DestroyLight(h); });
                    g_lights.erase(existing);
                    // continues into the create path below
                }

                remixapi_LightInfo info;
                LightShapeInfo shape;
                remixapi_AssetKeyEXT assetKey;
                fillInfo(lhash, next, info, shape, assetKey);
                remixapi_LightHandle handle = nullptr;
                remixapi_ErrorCode lightErr = REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
                RemixCallGuarded("CreateLight",
                                 [&] { lightErr = api->CreateLight(&info, &handle); });
                if (lightErr == REMIXAPI_ERROR_CODE_SUCCESS && handle) {
                    next.handle = handle;
                    if (next.assetKey != 0) AssetKeys::NoteLight(next.assetKey, next.assetName, lhash);
                    g_lights[lhash] = next;
                    ++created;
                    // [LightAudit] Remix side: what the reference became
                    // (pairs with the extraction line of the same ref=).
                    static std::unordered_set<uint64_t> sAuditedLights;
                    if (g_config.lightAuditMax > 0 &&
                        sAuditedLights.size() < g_config.lightAuditMax &&
                        sAuditedLights.insert(lhash).second) {
                        // Shape names match BsExtraction's audit (Layout::BSLight::kShape*).
                        const char* auditShape =
                            light.engineShape == 2 ? "omni" : light.engineShape == 3 ? "hemi" :
                            light.engineShape == 5 ? "area" : light.engineShape == 6 ? "spot" : "-";
                        static const char* const kShapeNames[] = { "sphere", "disk", "rect", "cylinder" };
                        static const char* const kSizeNames[] = { "sphereRadius", "diskRadius", "rectSide",
                                                                  "cylinderRadius" };
                        const int shapeIndex = static_cast<int>(next.shape);
                        const float* auditDir = shapeIndex ? next.axis : next.spotDirection;
                        _MESSAGE("FO4RemixPlugin: [LightAudit] remix ref=%08X base=%08X "
                                 "shape=%s shadow=%d type=%s emitter=%u "
                                 "%s=%.1f radiance=(%.2f,%.2f,%.2f) spot=%d coneHalf=%.1f "
                                 "dirSrc=%s gobo=\"%s\" "
                                 "dir=(%.2f,%.2f,%.2f) fade=%.2f fo4Radius=%.0f mode=%u match=%.2f "
                                 "gamePos=(%.0f,%.0f,%.0f) posSrc=%s niLight=%p",
                                 light.refrFormID, light.baseFormID, auditShape,
                                 light.castsShadow ? 1 : 0,
                                 (!shapeIndex && next.isSpot) ? "sphere+cone" : kShapeNames[shapeIndex],
                                 entry.emitter, kSizeNames[shapeIndex], next.radius,
                                 next.radiance[0], next.radiance[1], next.radiance[2],
                                 next.isSpot ? 1 : 0, next.spotConeAngle,
                                 shapeIndex ? "fixture" :
                                 light.dirSource == 1 ? "live-row0" :
                                 light.dirSource == 2 ? "ref-euler-x" : "-",
                                 light.goboTexture.c_str(),
                                 auditDir[0], auditDir[1], auditDir[2], light.fade, light.radius,
                                 g_config.lightsIntensityMode, g_config.lightsMatchFraction,
                                 next.position[1], next.position[0], next.position[2],
                                 light.posSource == 2 ? "engine-list" :
                                 light.posSource == 1 ? "live-world" : "ref",
                                 (void*)light.liveLight);
                    }
                    const int ln = sLightLogs.fetch_add(1,
                                       std::memory_order_relaxed);
                    if (ln < 12) {
                        _MESSAGE("FO4RemixPlugin: [Lights] #%d hash=0x%llX "
                                 "type=%s pos=(%.0f,%.0f,%.0f) radius=%.1f "
                                 "radiance=(%.1f,%.1f,%.1f) spot=%d ignoreVM=%d",
                                 ln, (unsigned long long)lhash,
                                 next.shape == FixtureLights::Shape::Disk ? "disk" :
                                 next.shape == FixtureLights::Shape::Rect ? "rect" :
                                 next.shape == FixtureLights::Shape::Cylinder ? "cylinder" : "sphere",
                                 next.position[0], next.position[1],
                                 next.position[2], next.radius * g_out.s,
                                 info.radiance.x, info.radiance.y,
                                 info.radiance.z,
                                 light.isSpotLight ? 1 : 0,
                                 next.ignoreViewModel ? 1 : 0);
                    }
                } else {
                    ++failed;
                }
            }
            // A followed light updates every frame, so a snapshot of updates
            // alone logs once in 256.
            static uint32_t sUpdateOnlySnapshots = 0;
            if (created || failed || (updated && sUpdateOnlySnapshots++ % 256 == 0)) {
                size_t shapes[4] = {};
                for (const auto& kv : g_lights) ++shapes[static_cast<int>(kv.second.shape)];
                const size_t fixtures = static_cast<size_t>(std::count_if(
                    snapshot.begin(), snapshot.end(), [](const ExtractedLight& l) {
                        return !l.suppressed && !l.windowLight && g_config.lightsFixtureLights &&
                               l.fixture.Count();
                    }));
                _MESSAGE("FO4RemixPlugin: [Lights] snapshot applied: %zu total, "
                         "%u created, %u updated, %u failed, %zu live, %zu fixtures, "
                         "%zu disks, %zu rects, %zu cylinders%s",
                         snapshot.size(), created, updated, failed, g_lights.size(), fixtures,
                         shapes[1], shapes[2], shapes[3],
                         canLiveUpdate ? "" : " (no UpdateLightDefinition; recreate on change)");
            }
        }
        // The runtime registers every created light as persistent and
        // instances it itself each frame (rtx_remix_api.cpp CreateLight ->
        // registerPersistentExternalLight), so a per-frame DrawLightInstance
        // only costs a CS lambda and a lock pair per light. [Lights]
        // DrawEachFrame (default 0) keeps the old calls for runtimes without
        // persistent lights.
        // [Lights] Enabled is live (host settings). Because persistent lights
        // draw without being asked, off destroys them; on re-creates them from
        // the next snapshot poll.
        if (!g_config.lightsEnabled && !g_lights.empty()) {
            for (const auto& [lhash, rec] : g_lights) {
                if (!rec.handle) continue;
                remixapi_LightHandle h = rec.handle;
                RemixCallGuarded("DestroyLight(disabled)", [&] { api->DestroyLight(h); });
            }
            _MESSAGE("FO4RemixPlugin: [Lights] disabled live; destroyed %zu lights", g_lights.size());
            g_lights.clear();
        }
        if (g_config.lightsDrawEachFrame) {
            for (const auto& [lhash, rec] : g_lights) {
                if (rec.handle && g_config.lightsEnabled) {
                    remixapi_LightHandle h = rec.handle;
                    RemixCallGuarded("DrawLightInstance",
                                     [&] { api->DrawLightInstance(h); });
                }
            }
        }
    }

    // Submit screen overlay (game UI/HUD captured from the DX11 UI render
    // target). Gated on g_config.hudOverlayEnabled; requires a runtime with
    // the rtx_fork_overlay.cpp layout fix (dxvk-remix 8990aed) -- older
    // runtimes asserted inside dxvk_barrier (dstLayout ==
    // VK_IMAGE_LAYOUT_UNDEFINED) the moment a HUD frame was staged. Enabled
    // via the shipped ini as of 2026-07-03.
    if (g_config.hudOverlayEnabled
        && overlay.valid && !overlay.pixels.empty()
        && api->DrawScreenOverlay) {
        remixapi_Format fmt = DxgiToRemixFormat(static_cast<DXGI_FORMAT>(overlay.dxgiFormat));
        if (fmt != static_cast<remixapi_Format>(0)) {
            RemixCallGuarded("DrawScreenOverlay", [&] {
                api->DrawScreenOverlay(overlay.pixels.data(), overlay.width,
                                       overlay.height, fmt, 1.0f);
            });
        }
    }

    // ------------------------------------------------------------------
    // LRU sweeps. Run every cullingTextureLRUSweepPeriod frames.
    //
    //   (1) Material sweep -- the LEVER: materials hold Rc<DxvkImageView>
    //       refs to textures, so parking stale materials for the next guarded
    //       destroy drain is what drops texture VRAM for shared sets. Gated by
    //       budget; below budget, no eviction (TTL-only mode skips this gate).
    //
    //   (2) Texture sweep -- the BACKSTOP: catches textures whose cache
    //       entry survives their material. Cheap; runs on the same cadence.
    // ------------------------------------------------------------------
    static uint32_t s_texLRUSweepCounter = 0;
    if (g_config.cullingTextureLRUSweepPeriod > 0) {
        ++s_texLRUSweepCounter;
        if (s_texLRUSweepCounter >= g_config.cullingTextureLRUSweepPeriod) {
            s_texLRUSweepCounter = 0;
            const uint64_t currentFrameIndex = Diagnostics::CurrentFrameIndex();

            uint64_t currentMaterialTexBytes = 0;
            VramStats vramStats{};
            if (RemixRenderer::GetVramStats(&vramStats)) {
                currentMaterialTexBytes = vramStats.usedMaterialTextureBytes;
            }
            const uint64_t budgetBytes = static_cast<uint64_t>(g_config.cullingTextureBudgetMiB) << 20;

            // Under VRAM pressure (same signal as SemCapture's force-eviction)
            // the standard grace periods would sit on the refcounts that the
            // drawable eviction just released for ~10s before parking anything.
            // Tighten 8x so the cascade reclaims within a couple of sweeps
            // (2026-07-20, Sanctuary->Concord VRAM pileup). Keyed on the
            // SOFTER of the two thresholds (tier-1 view parking starts at
            // ForceEvictViewPct) so the cascade accelerates as soon as any
            // pressure reclamation is active.
            uint64_t vramUsedMiB = 0, vramBudgetMiB = 0;
            uint32_t evictPct = g_config.cullingForceEvictVramPct;
            const uint32_t viewPct = g_config.cullingForceEvictViewPct;
            if (viewPct > 0 && (evictPct == 0 || viewPct < evictPct)) {
                evictPct = viewPct;
            }
            bool vramPressure = evictPct > 0 &&
                PresentHook::GetVramBudgetSnapshot(&vramUsedMiB, &vramBudgetMiB) &&
                vramUsedMiB * 100u > static_cast<uint64_t>(evictPct) * vramBudgetMiB;
            // [Performance] RespondToMemoryPressure: the runtime's budget at
            // High or above counts too, so materials and textures of objects
            // parked for it are released within a couple of sweeps (API
            // materials hold their textures until destroyed).
            if (!vramPressure && g_config.respondToMemoryPressure) {
                remixapi_MemoryPressureInfo memInfo {};
                vramPressure = RemixAPI::GetMemoryPressure(&memInfo) &&
                               memInfo.level >= REMIXAPI_MEMORY_PRESSURE_HIGH;
            }

            if (g_config.cullingMaterialLRUGraceFrames > 0) {
                uint64_t matGrace = g_config.cullingMaterialLRUGraceFrames;
                if (vramPressure && matGrace > 8) matGrace /= 8;
                auto matResult = RemixRenderer::SweepStaleMaterials(
                    currentFrameIndex,
                    matGrace,
                    budgetBytes,
                    currentMaterialTexBytes);
                _MESSAGE("FO4RemixPlugin: [LRU] Material sweep: %u/%u stale, %u cells evicted",
                         matResult.staleMaterialCount,
                         matResult.materialCacheCount,
                         matResult.cellsEvicted);
            }

            // Material victims are only parked here; their runtime references
            // are released by a later top-of-frame drain. Keep the pre-sweep
            // VRAM reading for the texture budget pass instead of pretending
            // the queued releases have already reclaimed memory.

            if (g_config.cullingTextureLRUGraceFrames > 0) {
                uint64_t texGrace = g_config.cullingTextureLRUGraceFrames;
                if (vramPressure && texGrace > 8) texGrace /= 8;
                auto texResult = RemixRenderer::SweepStaleTextures(
                    currentFrameIndex,
                    texGrace,
                    budgetBytes,
                    currentMaterialTexBytes);
                _MESSAGE("FO4RemixPlugin: [LRU] Texture sweep: %u/%u stale, %u cells evicted, %u budget, %u orphans parked",
                         texResult.staleTextureCount,
                         texResult.textureHandleCount,
                         texResult.cellsEvicted,
                         texResult.budgetEvictions,
                         texResult.orphanTexturesDestroyed);
            }
        }
    }

    // Present
    remixapi_PresentInfo presentInfo = {};
    presentInfo.sType = REMIXAPI_STRUCT_TYPE_PRESENT_INFO;
    presentInfo.hwndOverride = nullptr;
    const PerfClock::time_point tPresent0 = PerfClock::now();
    remixapi_ErrorCode presentResult = REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
    // Raster gate ([Performance] RasterGateLatch): while the Remix output is
    // latched on, this frame's game raster (and its composite) was suppressed,
    // so Remix renders the frame even with no scene mesh -- skipping the
    // render would leave the player a stale backbuffer, and the old answer
    // (hand the screen back to the game) is what VATS / the resolve gate /
    // load resets kept triggering.
    // A menu that replaces the 3D scene (the intro video):
    // the game's frame must reach the screen untouched. Rendering here would
    // draw the scene over it even with the gate in game mode (2026-12-02,
    // automated New Game route).
    const bool renderRemix = cam.valid && (hasAnyMeshes || WindowManager::RemixLatched()) &&
                             !LoadingMenuWatch::GameFrameMenuOpen();
    const int presentGuard = RemixCallGuarded("Present", [&] {
        presentResult = RemixAPI::IsNativeD3D11()
            ? RemixAPI::RenderD3D11(nativeTarget, renderRemix)
            : api->Present(&presentInfo);
    });
    WindowManager::ReportFrame(cam.valid, hasAnyMeshes,
                               presentGuard == 0 && presentResult == REMIXAPI_ERROR_CODE_SUCCESS);
    const PerfClock::time_point tEnd = PerfClock::now();
    s_accPresentNs += nsSince(tPresent0, tEnd);
    s_accTotalNs   += nsSince(tEnter, tEnd);
    s_maxPresentNs  = (std::max)(s_maxPresentNs, nsSince(tPresent0, tEnd));
    s_maxTotalNs    = (std::max)(s_maxTotalNs, nsSince(tEnter, tEnd));

    // This frame's submission for the statistics panel ([Diagnostics]
    // StatsPanel) and the session report's status lines: values this frame
    // already computed; Remix VRAM sampled every 60 frames (one runtime query).
    {
        PluginStats::RemixFrame sf;
        sf.lights             = static_cast<uint32_t>(g_lights.size());
        sf.drawCalls          = statDrawCalls;
        sf.drawInstances      = statDrawInstances;
        sf.retainedEmitted    = statRetainedEmitted;
        sf.drawFailed         = statDrawFailed;
        sf.drawables          = drawableCount;
        sf.buckets            = bucketCount;
        sf.retainedRegistered = g_retained.size();
        sf.heldStatic         = g_sceneHeldCount;
        sf.lodEngine          = g_config.cullingLodEngineResidency;
        sf.lodTracked         = s_chunkResCounters.tracked;
        sf.lodShown           = lodShownNow;
        sf.lodHidden          = skippedChunkEngine;
        sf.onFrameMs          = (double)nsSince(tEnter, tEnd) / 1e6;
        sf.renderMs           = (double)nsSince(tPresent0, tEnd) / 1e6;
        PluginStats::NoteRemixFrame(sf);
        static uint32_t s_statVramCounter = 0;
        if (++s_statVramCounter >= 60) {
            s_statVramCounter = 0;
            VramStats sv{};
            if (GetVramStats(&sv)) {
                PluginStats::NoteRemixVram(sv.totalAllocatedBytes >> 20, sv.totalUsedBytes >> 20);
            }
        }
    }

    // [Diagnostics] PerfLogging: OnFrame sub-phases (onFrame.other is derived in PerfLog::EndFrame).
    if (PerfLog::Enabled()) {
        PerfLog::AddPhaseNs(PerfLog::Phase::OfPre, nsSince(tEnter, tSnap0));
        PerfLog::AddPhaseNs(PerfLog::Phase::OfSnap, nsSince(tSnap0, tSnap1));
        PerfLog::AddPhaseNs(PerfLog::Phase::OfBucket,
            (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(dBucket).count());
        PerfLog::AddPhaseNs(PerfLog::Phase::OfDraw,
            (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(dDraw).count());
        PerfLog::AddPhaseNs(PerfLog::Phase::OfRender, nsSince(tPresent0, tEnd));
        PerfLog::AddCount(PerfLog::Count::Drawables, drawableCount);
        PerfLog::AddCount(PerfLog::Count::Buckets, bucketCount);
        PerfLog::AddCount(PerfLog::Count::DynamicMembers, sceneDynamicMembers);
    }
}
