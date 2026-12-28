#pragma once

// [Diagnostics] PerfLogging: game-thread / Present-path breakdown with percentiles.
//
// Every PerfLogIntervalFrames presents it logs
//   [PluginPerf]  game frame / hkPresent / game Present / outside-plugin percentiles
//   [PluginPhase] per-phase p50/p95/max (HostSettings::Poll, SemanticCapture::Tick
//                 sub-phases, lights poll, RemixRenderer::OnFrame sub-phases, ...)
//   [PluginLocks] contended lock waits per mutex (only contended acquires are timed)
//   [PluginApi]   Remix API calls per frame by type (counted in thunks around the
//                 interface), time per frame, max single call
//   [PluginMesh]  mesh creation per path (CreateMesh / v-next): meshes, CPU and
//                 bytes per frame, per-mesh cost, gate hashing, streaming bursts
//   [PluginTexture] texture creation per path (import / as stored / mapped /
//                 CPU-decoded): textures and VRAM bytes, decode-worker CPU,
//                 streamed upgrades, texture bursts, the v-next VRAM saving
// and a rate-limited [PluginSpike] with one slow frame's full phase breakdown.
// Aggregation is in memory; nothing is logged per draw. Off by default.
// [VNextTextures] session summary is logged once per session, perf logging or not.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>

namespace PerfLog {

    enum class Phase : uint32_t {
        HookPre,          // hkPresent entry up to HostSettings::Poll (UI RT, overlay capture, ...)
        HostPoll,         // HostSettings::Poll
        Tick,             // SemanticCapture::Tick total
        TickDrain,        //   dead-geometry drain, transform upload tick, VRAM/loading gates
        TickSkinResidency,//   RefreshSkinnedResidencyLocked + culled/stale snapshots
        TickSkinning,     //   SkinnedMeshes::UpdateAndQueue
        TickLodChunks,    //   RefreshLodChunkResidencyLocked
        TickViewModel,    //   view-model anchor refresh + diag
        TickResolve,      //   resolve loop total (scan + new + polls + fence)
        TickResolveScan,  //     phase A: collect due keys
        TickResolveNew,   //     new geometry resolves
        TickResolvePolls, //     upgrade polls
        TickDiag,         //   skinned visibility diagnostic walk
        TickSweep,        //   60-frame TTL/eviction sweep (0 on most frames)
        LightsPoll,       // placed-light extraction + QueueLights
        VramQuery,        // DXGI QueryVideoMemoryInfo + [VRAM] log
        OnFrame,          // RemixRenderer::OnFrame total
        OfPre,            //   handle drain, scene ops, config queue (enter .. snapshot)
        OfSnap,           //   pose/bone/face drains + snapshots (tSnap0 .. tSnap1)
        OfBoneApply,      //     apply drained bone sets to drawables (inside OfBucket)
        OfFaces,      //     new positions of faces (inside OfBucket)
        OfBucket,         //   bucket build (dBucket)
        OfDraw,           //   draw / retained update submission (dDraw)
        OfLights,         //   light diff + create/destroy/draw
        OfRender,         //   RemixAPI::RenderD3D11 (Remix frame record + submit)
        OfOther,          //   remainder of OnFrame
        WindowTick,       // WindowManager::Tick
        // Plugin CPU pass (2026-09-23): sub-phases, each inside its parent.
        TickLodResidency, //   tick.lodChunks: RefreshLodChunkResidencyLocked
        TickLodCells,     //   tick.lodChunks: RefreshCellResidencyLocked
        TickLodSeed,      //   tick.lodChunks: LOD tree seed walk + periodic dumps
        OfSnapLod,        //   onFrame.snap: LOD chunk age / engine-hidden snapshots
        OfBucketChunks,   //   onFrame.bucket: LOD-chunk verdict pass (dirty-driven)
        OfBucketDynamic,  //   onFrame.bucket: per-drawable pass of dynamic buckets
        OfDrawRetained,   //   onFrame.draw: retained bookkeeping + batched calls
        OfWriteback,      //   onFrame.other: post-submit LRU write-back
        OfBucketParticles,//   onFrame.bucket: particle systems (routes, quads, mesh refreshes)
        OfBucketGlow,     //   onFrame.bucket: glow and mist shapes (falloff, UVs, mesh refreshes)
        OfBucketRecords,  //   onFrame.bucket: buckets -> draw records
        Count
    };

    inline constexpr const char* kPhaseNames[uint32_t(Phase::Count)] = {
        "hookPre", "hostPoll", "tick", "tick.drain", "tick.skinResidency", "tick.skinning", "tick.lodChunks",
        "tick.viewModel", "tick.resolve", "tick.resolve.scan", "tick.resolve.new", "tick.resolve.polls",
        "tick.diag", "tick.sweep", "lightsPoll", "vramQuery", "onFrame", "onFrame.pre", "onFrame.snap",
        "onFrame.bucket.boneApply", "onFrame.bucket.faces", "onFrame.bucket", "onFrame.draw", "onFrame.lights",
        "onFrame.render", "onFrame.other", "windowTick",
        "tick.lod.residency", "tick.lod.cells", "tick.lod.seed", "onFrame.snap.lod",
        "onFrame.bucket.chunks", "onFrame.bucket.dynamic", "onFrame.draw.retained",
        "onFrame.writeback",
        "onFrame.bucket.particles", "onFrame.bucket.glow", "onFrame.bucket.records"
    };

    enum class Lock : uint32_t { Drawable, RenderState, BoneQueue, FaceQueue, Count };
    inline constexpr const char* kLockNames[uint32_t(Lock::Count)] = {
        "g_drawableMutex", "g_renderStateMutex", "g_boneQueueMutex", "g_movedShapesMutex"
    };

    enum class Api : uint32_t {
        DrawInstance, CreateMesh, DestroyMesh, CreateMaterial, DestroyMaterial, CreateTexture, DestroyTexture,
        PrepareD3D11Texture, ImportD3D11Texture, ReleaseD3D11Texture, ReplaceD3D11Texture,
        CreateLight, DestroyLight, DrawLightInstance, UpdateLightDefinition,
        CreateRetained, UpdateRetained, UpdateRetainedBatch, DestroyRetained, DrawRetained,
        SetupCamera, SetConfigVariable, RenderD3D11, DrawScreenOverlay, DrawScreenOverlayD3D11,
        CreateMeshFromBuffers, CreateBufferFromData, ReleaseBuffer, Other,
        Count
    };
    inline constexpr const char* kApiNames[uint32_t(Api::Count)] = {
        "DrawInstance", "CreateMesh", "DestroyMesh", "CreateMaterial", "DestroyMaterial", "CreateTexture",
        "DestroyTexture", "PrepareD3D11Texture", "ImportD3D11Texture", "ReleaseD3D11Texture", "ReplaceD3D11Texture",
        "CreateLight", "DestroyLight", "DrawLightInstance", "UpdateLightDefinition",
        "CreateRetained", "UpdateRetained", "UpdateRetainedBatch", "DestroyRetained", "DrawRetained",
        "SetupCamera", "SetConfigVariable", "RenderD3D11", "DrawScreenOverlay", "DrawScreenOverlayD3D11",
        "CreateMeshFromBuffers", "CreateBufferFromData", "ReleaseBuffer", "Other"
    };

    // Per-frame counts (summed over the frame; reported as p50/p95/max per frame).
    enum class Count : uint32_t {
        Drawables,       // g_drawables at bucket time
        Buckets,         // buckets built this frame
        DynamicMembers,  // members through the per-frame pass
        BoneSets,        // skinned bone sets applied (~ animated actors updated)
        FaceUpdates,     // faces that got new positions
        ResolveAttempts, // resolver attempts in Tick
        ScanVisited,     // entries the resolve due-key scan visited
        LodNodeReads,    // scene-graph nodes the LOD residency walk read
        RetainedVisited, // retained registrations the bookkeeping visited
        LodSegRecords,   // segment records the LOD residency walk read
        Count_
    };
    inline constexpr const char* kCountNames[uint32_t(Count::Count_)] = {
        "drawables", "buckets", "dynamicMembers", "boneSets", "faceUpdates", "resolveAttempts",
        "scanVisited", "lodNodeReads", "retainedVisited", "lodSegRecords"
    };
    void AddCount(Count c, uint64_t n);

    // Mirrors g_config.perfLogging; refreshed every present.
    extern std::atomic<bool> g_enabled;
    inline bool Enabled() { return g_enabled.load(std::memory_order_relaxed); }

    inline uint64_t NowNs() {
        return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    // [PluginMesh]: mesh creation on the Remix thread by path, to compare the
    // CreateMesh path with the v-next path ([Performance] VNextMeshes). cpuNs is
    // the plugin's time for one mesh from the cache miss to the cached handle
    // (bounds, the create calls, occluder copy); bytes is what the plugin hands
    // the runtime to copy (64-byte vertices + 32-bit indices + skin arrays, or
    // the engine records + 16/32-bit indices). A streaming burst is a run of
    // consecutive frames that create meshes.
    enum class MeshPath : uint32_t { CreateMesh, VNext, Count };
    inline constexpr const char* kMeshPathNames[uint32_t(MeshPath::Count)] = { "createMesh", "vnext" };
    void AddMeshCreate(MeshPath p, uint64_t cpuNs, uint64_t bytes);
    // Work the v-next path adds outside mesh creation: hashing the decoded
    // vertices on the parse worker and for precombine segments (any thread).
    void AddMeshGateNs(uint64_t ns);

    // [PluginTexture]: textures created on the Remix thread by path, to compare
    // [Performance] VNextTextures=1 with 0. bytes is what the runtime holds for
    // the image (the chain handed to CreateTexture, or the imported mips after
    // the cap); rgba8Bytes the same mips as RGBA8. Paths: import (D3D11 GPU
    // import of the engine's own image), asIs (CreateTexture with the engine's
    // blocks), mapped (the RGBA8 albedo the runtime makes from such blocks
    // through MaterialInfoMappingEXT: palette, luminance alpha, metal floor;
    // the blocks count under asIs),
    // cpu (CreateTexture with texels the decode workers decoded or converted).
    // vnext: kept as stored by VNextTextures, which the old path decodes.
    enum class TexPath : uint32_t { Import, AsIs, Mapped, Cpu, Count };
    inline constexpr const char* kTexPathNames[uint32_t(TexPath::Count)] = { "import", "asIs", "mapped", "cpu" };
    void AddTextureCreate(TexPath p, uint64_t bytes, uint64_t rgba8Bytes, bool vnext);
    // Decode-worker time for one readback chain: the CPU decode and conversion,
    // or (asIs) packing the blocks as they are. Any thread.
    void AddTextureConvertNs(uint64_t ns, bool asIs);
    // One TickTextureStreamUpgrades pass and the upgrades it finished.
    void AddTextureStreamTick(uint64_t ns, uint32_t upgrades);
    // AddTextureCreate and AddTextureConvertNs also keep session totals with
    // perf logging off; EndFrame logs them once, as the [VNextTextures]
    // session summary, 10 minutes after the first texture was created.

    void AddPhaseNs(Phase p, uint64_t ns);
    inline void AddPhaseMs(Phase p, double ms) { if (Enabled() && ms > 0.0) AddPhaseNs(p, (uint64_t)(ms * 1e6)); }
    void AddLockWaitNs(Lock l, uint64_t ns);
    void CountApi(Api a, uint64_t ns, uint32_t items);

    // Times a scope into one phase.
    class Scope {
    public:
        explicit Scope(Phase p) : m_p(p), m_t0(Enabled() ? NowNs() : 0) {}
        ~Scope() { if (m_t0) AddPhaseNs(m_p, NowNs() - m_t0); }
        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;
    private:
        Phase m_p;
        uint64_t m_t0;
    };

    // Times a scope into AddMeshGateNs.
    class MeshGateScope {
    public:
        MeshGateScope() : m_t0(Enabled() ? NowNs() : 0) {}
        ~MeshGateScope() { if (m_t0) AddMeshGateNs(NowNs() - m_t0); }
        MeshGateScope(const MeshGateScope&) = delete;
        MeshGateScope& operator=(const MeshGateScope&) = delete;
    private:
        uint64_t m_t0;
    };

    // Splits a function into consecutive phases: Mark(p) books the time since the
    // previous mark to p; the destructor books the rest to `last`.
    class PhaseClock {
    public:
        explicit PhaseClock(Phase last) : m_last(last), m_t(Enabled() ? NowNs() : 0) {}
        void Mark(Phase p) {
            if (!m_t) return;
            const uint64_t now = NowNs();
            AddPhaseNs(p, now - m_t);
            m_t = now;
        }
        ~PhaseClock() { if (m_t) AddPhaseNs(m_last, NowNs() - m_t); }
        PhaseClock(const PhaseClock&) = delete;
        PhaseClock& operator=(const PhaseClock&) = delete;
    private:
        Phase m_last;
        uint64_t m_t;
    };

    // std::mutex drop-in whose contended acquisitions are timed per lock. The
    // uncontended path is one try_lock, as cheap as lock().
    class TimedMutex {
    public:
        explicit TimedMutex(Lock id) : m_id(id) {}
        void lock() {
            if (m_m.try_lock()) return;
            const uint64_t t0 = Enabled() ? NowNs() : 0;
            m_m.lock();
            if (t0) AddLockWaitNs(m_id, NowNs() - t0);
        }
        bool try_lock() { return m_m.try_lock(); }
        void unlock() { m_m.unlock(); }
    private:
        std::mutex m_m;
        Lock m_id;
    };

    // Called from hkPresent after the game's Present returns (game thread).
    // frameMs: present-to-present; hookMs: our work in hkPresent before the
    // original Present; presentMs: inside the game's Present.
    void EndFrame(double frameMs, double hookMs, double presentMs);
}
