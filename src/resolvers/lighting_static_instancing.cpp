// Static-lit resolver, part 2 of 5: instanced placements. The
// BSMergeInstancedTriShape record stream (read + validate + decode), the
// merge-segment layout probe, the baked expanded-mesh rebuild from captured
// engine chunks (with its async worker bake), and engine grass placement
// streams. Moved verbatim from lighting_static.cpp.
#include "lighting_static.h"
#include "lighting_static_internal.h"

#include "../bs_extraction.h"
#include "../semantic_capture.h"
#include "../config.h"
#include "../draw_capture.h"
#include "../fo4_diagnostics.h"
#include "../resolve_timing.h"
#include "../remix_renderer.h"
#include "f4se/NiObjects.h"
#include "f4se/BSGeometry.h"
#include "f4se/PluginAPI.h"  // _MESSAGE

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <array>
#include <cmath>
#include <cstring>
#include <memory>

namespace Resolvers {
namespace detail {

// ---------------------------------------------------------------------------
// Merge-instanced transform stream reader (2026-07-03).
//
// BSMergeInstancedTriShape is a small base mesh hardware-instanced N times;
// rendering it once at the leaf transform (translation-only cluster origin)
// put one unrotated copy at the cluster center -- the "precombined objects
// have wrong transforms" bug (Sanctuary roads / light poles / hedges).
//
// The InstDiag probes (eb9fef8..deecffc, 2026-07-03) pinned the source on
// every sampled shape: shape+0x170 -> buffer wrapper whose first qword is a
// STRUCTURED ID3D11Buffer (bind=SHADER_RESOURCE, misc=BUFFER_STRUCTURED,
// StructureByteStride=80) holding exactly one 80-byte record per hardware
// instance; the wrapper's second member is the paired SRV whose NumElements
// always equals ByteWidth/80 (2..15 on the Sanctuary samples). Record
// layout, content-validated by the v5 run detector (rotation rows with
// exact-0.0f pads, cluster-local translations, phase 0, stride 80):
//   f[0..11]  rotation, three rows of [x y z 0]
//   f[12..14] translation, cluster-local (relative to the leaf transform)
//   f[15]     scale slot (1.0 on every observed record)
//   f[16]     factor on the vertex colour: the part's palette row (1.0 on trees, 0.9 on dark house trim)
//   f[17..19] uninitialised
// The vanilla vertex shader fetches records by SV_InstanceID through the
// SRV. The records share the engine's ROW-VECTOR matrix convention
// (world = v * M + t, rows = world images of the local axes -- the same
// convention the camera path in camera.cpp anchors empirically), so the
// rows are used as-is and BuildRemixTransform performs the one and only
// Beth->Remix conversion. [Precombines] MergeInstanceRowVector=0 flips to
// a transposed reading if instanced placements ever come out with negated
// rotations again.
//
// (2026-07-03 note: f[16..19] was hoped to be a bounding sphere usable to
// self-verify the convention; the GPU records show f[16] == 1.0 constant
// and uninitialized junk after -- no ground truth there. The "rotated 90
// degrees" user report was instead traced to BuildRemixTransform applying
// the TRANSPOSED linear map for every rotated drawable; see its comment.)

// Rows at f+a / f+b / f+c: near-equal squared lengths in (1e-4, 1e4)
// (uniform scale folded into the rows is tolerated) and pairwise
// near-orthogonal. NaNs fail the range compares.
static bool RotRowsPlausible(const float* f, int a, int b, int c) {
    const float* r0 = f + a;
    const float* r1 = f + b;
    const float* r2 = f + c;
    const float l0 = r0[0] * r0[0] + r0[1] * r0[1] + r0[2] * r0[2];
    const float l1 = r1[0] * r1[0] + r1[1] * r1[1] + r1[2] * r1[2];
    const float l2 = r2[0] * r2[0] + r2[1] * r2[1] + r2[2] * r2[2];
    if (!(l0 > 1e-4f && l0 < 1e4f)) return false;
    if (!(l1 > l0 * 0.72f && l1 < l0 * 1.38f)) return false;
    if (!(l2 > l0 * 0.72f && l2 < l0 * 1.38f)) return false;
    const float d01 = r0[0] * r1[0] + r0[1] * r1[1] + r0[2] * r1[2];
    const float d02 = r0[0] * r2[0] + r0[1] * r2[1] + r0[2] * r2[2];
    const float d12 = r1[0] * r2[0] + r1[1] * r2[1] + r1[2] * r2[2];
    const float tol = 0.12f * l0;
    return std::fabs(d01) < tol && std::fabs(d02) < tol && std::fabs(d12) < tol;
}

static bool TransPlausible(float x, float y, float z) {
    return std::isfinite(x) && std::isfinite(y) && std::isfinite(z) &&
           std::fabs(x) < 1e6f && std::fabs(y) < 1e6f && std::fabs(z) < 1e6f;
}

// Layout A, 16 floats: rows (0..2)(4..6)(8..10), pads 3/7/11 exactly 0,
// translation 12..14, slot 15 = scale/1.0/radius in [0, 1e5).
static bool ValidRecordA(const float* f) {
    if (f[3] != 0.0f || f[7] != 0.0f || f[11] != 0.0f) return false;
    if (!RotRowsPlausible(f, 0, 4, 8)) return false;
    if (!TransPlausible(f[12], f[13], f[14])) return false;
    return f[15] == 0.0f || (f[15] > 1e-4f && f[15] < 1e5f);
}

// Half-float decode comes from config.h's shared HalfToFloat (a local copy
// here used to shadow it with divergent denormal handling -- a silent trap
// for anyone fixing the shared one; removed 2026-07-10).

// ---- Take 11 (scene-graph baked-chunk walk) REMOVED (2026-07-04) ----
// Live re-verification (frida, same save/binary) disproved every premise:
// no baked-chunk BSTriShapes exist under the cell's BSMultiBoundNode (the
// MB-parented stride-32 shapes are cell terrain, 289-vert/512-tri LOD
// quads), flags bits 35/43 are TRANSIENT batch-renderer state (verified
// toggling between reads seconds apart; the engine's traversal SKIPS
// bit-35 nodes), the wrapper +0x38 field is a refcount (a shared IB
// wrapper read 101), and no scene-graph geometry shares the merge
// shape's shaderProperty. Run 2's one-time success was a race on the
// transient flag. The reproducible ground truth for baked cluster
// geometry is the engine's own draw stream (take 10 below) plus the
// capture-upgrade path that re-resolves once the engine draws the
// cluster. Removed here: BakedChunk, CollectBakedChunks,
// BuildMeshFromBakedChunks, g_bakedChunkOwner, g_bakedMeshCache.

// ---- Baked expanded-mesh rebuild (take 10, 2026-07-03) ----
// The engine renders BSMergeInstancedTriShape from a PRE-BAKED expanded
// mesh: every placed instance's geometry duplicated into large shared
// IB/VB pools, positions already CLUSTER-LOCAL (take-9 readback proof:
// float3 spanning hundreds of units matching record translations, unit
// normals as biased ubytes, half2 UVs). So instead of partitioning the
// record buffer (five failed takes), rebuild our Remix mesh FROM the
// engine's own baked chunks and submit it with just the leaf transform:
// placement, rotation, and sub-model pairing are the engine's own.
//
// Captured chunk lists contain stray draws (the record SRV lingers bound
// across unrelated geometry -- a 4km quad in a 20-byte format showed up).
// Filters: exact baked vertex format (stride 32, R16_UINT indices) and
// every sampled position inside the shape's world bound (leaf rotations
// are identity on every sampled merged shape, so the local-space bound is
// just the world bound recentered on the leaf position).

// ---- Async chunk bake (2026-07-21) ----
// The bake's build pass is the merge path's 35ms monster: per-vertex
// inside-bound tests nested over up to ~1700 record anchors, then a full
// per-vertex format conversion. The gather pass (D3D11 readback polling)
// stays on the game thread; once every slice is in hand the build inputs
// are all plugin-owned copies, so the build runs on the mesh worker pool
// and the resolver re-enters through the same kPendingDefer fast-poll it
// already uses while slices are in flight. Same generation discipline as
// the async parse: PassKeys are pointer-derived, results from the outgoing
// world are discarded after a world swap.
struct BakeChunkSlices {
    std::vector<uint8_t> ib;
    std::vector<uint8_t> vb;
    uint32_t             mn = 0;
    bool                 usable = false;
};
struct BakeRecAnchor { float x, y, z, reach2; };

struct BakeBuildInputs {
    std::vector<DrawCapture::ChunkDraw> chunks;
    std::vector<BakeChunkSlices>        gathered;
    std::vector<BakeRecAnchor>          anchors;
    float    cx = 0, cy = 0, cz = 0, radSq = 0, rad = 0, rSrc = 0;
    size_t   recCount = 0;
    uint64_t hash = 0;
    int      dFmt = 0, dIb = 0, dWin = 0, dVb = 0;  // gather-side drop counts
};

struct BakeResult {
    BakeStatus status = BakeStatus::kFailed;
    std::vector<remixapi_HardcodedVertex> verts;
    std::vector<uint32_t> indices;
    int      keptChunks = 0;
    uint64_t doneFrame = 0;
};

static std::mutex g_bakeMutex;
static std::unordered_map<uint64_t, BakeResult> g_bakeDone;
static std::unordered_set<uint64_t> g_bakeInflight;   // queued or building
static uint64_t g_bakeGen = 0;                         // guarded by g_bakeMutex
constexpr uint64_t kBakeDoneTTLFrames = 600;

// Build pass. Pure function of `in` -- safe on the mesh worker pool.
static void RunBakeBuildPass(BakeBuildInputs& in, BakeResult& out)
{
    out.keptChunks = 0;
    int dBound = 0, dRec = 0;
    const int nChunks = (int)in.chunks.size();
    for (int c = 0; c < nChunks; ++c) {
        const DrawCapture::ChunkDraw& ch = in.chunks[(size_t)c];
        const BakeChunkSlices& cs = in.gathered[(size_t)c];
        if (!cs.usable) continue;
        const uint16_t* idx = reinterpret_cast<const uint16_t*>(cs.ib.data());
        const uint32_t mn = cs.mn;
        const uint32_t nVerts = (uint32_t)(cs.vb.size() / 32u);
        const std::vector<uint8_t>& vbytes = cs.vb;
        // Every vertex must (a) land inside the cluster bound and (b) lie
        // within source-extent of SOME record translation. (a) kills
        // NaN/garbage from repacked pool slices (comparisons with NaN are
        // false); (b) kills in-radius NEIGHBOR geometry drawn under the
        // sticky t8 binding. One bad vertex disqualifies the whole chunk.
        bool inside = true;
        bool anchored = true;
        for (uint32_t v = 0; v < nVerts && inside && anchored; ++v) {
            float p[3];
            std::memcpy(p, vbytes.data() + v * 32u, 12);
            const float dx = p[0] - in.cx, dy = p[1] - in.cy, dz = p[2] - in.cz;
            inside = (dx * dx + dy * dy + dz * dz) <= in.radSq;
            if (!inside) break;
            bool nearRec = false;
            for (const BakeRecAnchor& a : in.anchors) {
                const float ax = p[0] - a.x, ay = p[1] - a.y, az = p[2] - a.z;
                if (ax * ax + ay * ay + az * az <= a.reach2) { nearRec = true; break; }
            }
            anchored = nearRec;
        }
        if (!inside) { ++dBound; continue; }
        if (!anchored) { ++dRec; continue; }
        // append: positions float3@0, UV half2@16, normal biased-ubyte@20
        const uint32_t vbase = (uint32_t)out.verts.size();
        out.verts.resize(vbase + nVerts);
        for (uint32_t v = 0; v < nVerts; ++v) {
            const uint8_t* p = vbytes.data() + v * 32u;
            remixapi_HardcodedVertex& hv = out.verts[vbase + v];
            std::memset(&hv, 0, sizeof(hv));
            std::memcpy(hv.position, p, 12);
            uint16_t uvh[2];
            std::memcpy(uvh, p + 16, 4);
            hv.texcoord[0] = HalfToFloat(uvh[0]);
            hv.texcoord[1] = HalfToFloat(uvh[1]);
            float nx = (p[20] / 255.0f) * 2.0f - 1.0f;
            float ny = (p[21] / 255.0f) * 2.0f - 1.0f;
            float nz = (p[22] / 255.0f) * 2.0f - 1.0f;
            const float nl = std::sqrt(nx * nx + ny * ny + nz * nz);
            if (nl > 0.25f) {
                nx /= nl; ny /= nl; nz /= nl;
            } else {
                nx = 0.0f; ny = 0.0f; nz = 1.0f;
            }
            hv.normal[0] = nx;
            hv.normal[1] = ny;
            hv.normal[2] = nz;
            hv.color = 0xFFFFFFFF;
        }
        // same per-triangle 1<->2 winding flip the parser applies
        const size_t ibase = out.indices.size();
        out.indices.resize(ibase + ch.idxCount);
        for (uint32_t t = 0; t + 2 < ch.idxCount; t += 3) {
            out.indices[ibase + t]     = vbase + (uint32_t)(idx[t] - mn);
            out.indices[ibase + t + 1] = vbase + (uint32_t)(idx[t + 2] - mn);
            out.indices[ibase + t + 2] = vbase + (uint32_t)(idx[t + 1] - mn);
        }
        ++out.keptChunks;
    }
    const bool ok = out.keptChunks > 0 && out.indices.size() >= 48;
    static std::atomic<int> sBakeLogs{0};
    const int bl = sBakeLogs.fetch_add(1, std::memory_order_relaxed);
    if (bl < 48) {
        _MESSAGE("FO4RemixPlugin: [MergeBake] hash=0x%llX %s chunks=%d/%d tris=%zu "
                 "verts=%zu rSrc=%.0f recs=%zu drop=[fmt%d ib%d win%d vb%d bnd%d rec%d] "
                 "bound=(%.0f,%.0f,%.0f r=%.0f)",
                 (unsigned long long)in.hash, ok ? "OK" : "REJECT",
                 out.keptChunks, nChunks,
                 out.indices.size() / 3, out.verts.size(), in.rSrc, in.recCount,
                 in.dFmt, in.dIb, in.dWin, in.dVb, dBound, dRec,
                 in.cx, in.cy, in.cz, in.rad);
    }
    out.status = ok ? BakeStatus::kOk : BakeStatus::kFailed;
}

}  // namespace detail

void SweepAsyncBakes(uint64_t currentFrame)
{
    std::lock_guard<std::mutex> lk(g_bakeMutex);
    for (auto it = g_bakeDone.begin(); it != g_bakeDone.end();) {
        if (currentFrame > it->second.doneFrame &&
            currentFrame - it->second.doneFrame > kBakeDoneTTLFrames) {
            it = g_bakeDone.erase(it);
        } else {
            ++it;
        }
    }
}

void ResetAsyncBakes()
{
    std::lock_guard<std::mutex> lk(g_bakeMutex);
    ++g_bakeGen;
    g_bakeDone.clear();
    // Inflight jobs publish under the old generation and are discarded.
}

namespace detail {

BakeStatus BuildMeshFromChunks(BSTriShape* tri,
                                const DrawCapture::ChunkDraw* chunks, int nChunks,
                                uint64_t hash,
                                const std::vector<std::array<float, 20>>& recs,
                                const std::vector<remixapi_HardcodedVertex>& srcVerts,
                                std::vector<remixapi_HardcodedVertex>& outVerts,
                                std::vector<uint32_t>& outIndices,
                                int& keptChunks) {
    keptChunks = 0;
    // Async rendezvous: a finished worker build is consumed exactly once;
    // an in-flight build keeps reporting pending (same caller behavior as
    // slices still in flight).
    if (g_config.asyncMeshParse) {
        std::lock_guard<std::mutex> lk(g_bakeMutex);
        auto it = g_bakeDone.find(hash);
        if (it != g_bakeDone.end()) {
            BakeResult r = std::move(it->second);
            g_bakeDone.erase(it);
            outVerts   = std::move(r.verts);
            outIndices = std::move(r.indices);
            keptChunks = r.keptChunks;
            return r.status;
        }
        if (g_bakeInflight.count(hash)) return BakeStatus::kPending;
    }
    const NiTransform& W = tri->m_worldTransform;
    const NiBound& B = tri->m_worldBound;
    const float cx = B.m_kCenter.x - W.pos.x;
    const float cy = B.m_kCenter.y - W.pos.y;
    const float cz = B.m_kCenter.z - W.pos.z;
    const float rad = B.m_fRadius * 1.6f + 128.0f;
    const float radSq = rad * rad;
    // Record-anchored gate (run-5 lesson): a 352-tri source cluster baked
    // 12,223 tris because unrelated DrawIndexed geometry -- neighbor
    // clusters' chunks in the same shared pools -- was drawn while our
    // record SRV sat sticky at t8, and the cluster-radius filter (r up to
    // ~1800) happily kept in-radius neighbors. The expanded mesh is OUR
    // source pieces duplicated at OUR record translations, so every valid
    // chunk vertex must lie within source-extent of at least one record
    // translation. rSrc = parsed source mesh extent (pieces are authored
    // around the leaf origin), scaled per record.
    float rSrcSq = 0.0f;
    for (const remixapi_HardcodedVertex& v : srcVerts) {
        const float d = v.position[0] * v.position[0] +
                        v.position[1] * v.position[1] +
                        v.position[2] * v.position[2];
        if (d > rSrcSq) rSrcSq = d;
    }
    float rSrc = std::sqrt(rSrcSq);
    if (rSrc < 64.0f) rSrc = 64.0f;
    std::vector<BakeRecAnchor> anchors;
    anchors.reserve(recs.size());
    for (const auto& r : recs) {
        const float* f = r.data();
        const float s = (f[15] > 1.0f && f[15] < 20.0f) ? f[15] : 1.0f;
        const float reach = rSrc * s + 96.0f;
        anchors.push_back({ f[12], f[13], f[14], reach * reach });
    }
    int dFmt = 0, dIb = 0, dWin = 0, dVb = 0;  // bound/rec drops counted in the build pass

    // ---- Gather pass: request/poll every chunk's slices (async). ----
    // All copies for all chunks get ISSUED on the first attempt (they fly in
    // parallel); nothing is appended until every non-dropped chunk has both
    // slices in hand, so a pending return leaves no partial output and the
    // retry rebuilds from the still-cached slices.
    std::vector<BakeChunkSlices> gathered((size_t)nChunks);
    bool anyPending = false;
    for (int c = 0; c < nChunks; ++c) {
        const DrawCapture::ChunkDraw& ch = chunks[c];
        if (ch.ibFormat != 57 /*R16_UINT*/ || ch.vbStride != 32 ||
            ch.idxCount == 0 || ch.idxCount % 3 != 0 || ch.idxCount > 200000) {
            ++dFmt;
            continue;
        }
        ID3D11Buffer* ibb = SafeBufferFromIdentity(ch.ib);
        if (!ibb) { ++dIb; continue; }
        BakeChunkSlices& cs = gathered[(size_t)c];
        const SliceStatus ibSt = ReadbackBufferSliceAsync(
            ibb, ch.ib, ch.ibOffset, ch.idxCount * 2, cs.ib);
        ibb->Release();
        if (ibSt == SliceStatus::kPending) { anyPending = true; continue; }
        if (ibSt != SliceStatus::kReady) { ++dIb; continue; }
        const uint16_t* idx = reinterpret_cast<const uint16_t*>(cs.ib.data());
        uint16_t mn = 0xFFFF, mx = 0;
        for (uint32_t i = 0; i < ch.idxCount; ++i) {
            if (idx[i] < mn) mn = idx[i];
            if (idx[i] > mx) mx = idx[i];
        }
        const uint32_t nVerts = (uint32_t)mx - mn + 1;
        if (nVerts > 70000) { ++dWin; continue; }
        ID3D11Buffer* vbb = SafeBufferFromIdentity(ch.vb);
        if (!vbb) { ++dVb; continue; }
        const SliceStatus vbSt = ReadbackBufferSliceAsync(
            vbb, ch.vb, ch.vbOffset + (uint32_t)mn * 32u, nVerts * 32u, cs.vb);
        vbb->Release();
        if (vbSt == SliceStatus::kPending) { anyPending = true; continue; }
        if (vbSt != SliceStatus::kReady) { ++dVb; continue; }
        cs.mn = mn;
        cs.usable = true;
    }
    if (anyPending) return BakeStatus::kPending;

    // ---- Build inputs are all plugin-owned now: run the build pass on a
    // worker (async) or inline (sync fallback). ----
    BakeBuildInputs in;
    in.chunks.assign(chunks, chunks + nChunks);
    in.gathered = std::move(gathered);
    in.anchors  = std::move(anchors);
    in.cx = cx; in.cy = cy; in.cz = cz;
    in.radSq = radSq; in.rad = rad; in.rSrc = rSrc;
    in.recCount = recs.size();
    in.hash = hash;
    in.dFmt = dFmt; in.dIb = dIb; in.dWin = dWin; in.dVb = dVb;

    if (g_config.asyncMeshParse) {
        if (BsExtraction::MeshWorkQueueSaturated()) return BakeStatus::kPending;
        uint64_t gen;
        {
            std::lock_guard<std::mutex> lk(g_bakeMutex);
            gen = g_bakeGen;
            g_bakeInflight.insert(hash);
        }
        // MSVC's std::function requires copyable closures; share the inputs.
        auto holder = std::make_shared<BakeBuildInputs>(std::move(in));
        const bool queued = BsExtraction::EnqueueMeshWork([holder, gen, hash] {
            BakeResult r;
            RunBakeBuildPass(*holder, r);
            r.doneFrame = Diagnostics::CurrentFrameIndex();
            std::lock_guard<std::mutex> lk(g_bakeMutex);
            g_bakeInflight.erase(hash);
            if (gen != g_bakeGen) return;  // world swapped mid-build
            g_bakeDone[hash] = std::move(r);
        });
        if (!queued) {
            std::lock_guard<std::mutex> lk(g_bakeMutex);
            g_bakeInflight.erase(hash);
        }
        return BakeStatus::kPending;
    }

    BakeResult r;
    RunBakeBuildPass(in, r);
    outVerts   = std::move(r.verts);
    outIndices = std::move(r.indices);
    keptChunks = r.keptChunks;
    return r.status;
}

static inline int PermXY(int i) { return i == 0 ? 1 : (i == 1 ? 0 : 2); }

// Decode one 80-byte instance record into a Bethesda ROW-VECTOR 3x4
// container: m[i*4 + j] (j < 3) is the 3x3 in the engine's row-vector
// convention, m[i*4 + 3] is translation component i.
//   rowVector: true = stored rows used directly, false = transposed.
//   conjugate: interpret the record in the X/Y-swapped space first
//              (M' = P*S*P, t' = P*t).
// Net linear map fed to Remix per (rowVector, conjugate), identity leaf:
//   (1,0) P*S^T   (0,0) P*S   (1,1) S^T*P   (0,1) S*P
// -- all four record conventions reachable from the ini while the true
// one is pinned down empirically.
void DecodeInstanceRecord(const float* f, bool rowVector, bool conjugate,
                                 float m[12]) {
    // f[15] is 1.0 on every observed record; treat as scale but range-guard
    // so an unexpected semantic (a radius, say) can't explode geometry.
    const float s = (f[15] > 0.01f && f[15] < 20.0f) ? f[15] : 1.0f;
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            const int ii = conjugate ? PermXY(i) : i;
            const int jj = conjugate ? PermXY(j) : j;
            const float rij = rowVector ? f[ii * 4 + jj] : f[jj * 4 + ii];
            m[i * 4 + j] = rij * s;
        }
        m[i * 4 + 3] = f[12 + (conjugate ? PermXY(i) : i)];
    }
}

// Row-vector composition, instance applied first, leaf world W second:
//   world = ((v * M_inst + t_inst) * M_W) * s_W + t_W
// out gets the combined 3x3 rows (instance scale carried in M_inst, leaf
// scale folded here) and combined translation in the *4+3 slots.
void ComposeLeafInstance(const NiTransform& W, const float m[12], float out[12]) {
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            out[i * 4 + j] = W.scale * (m[i * 4 + 0] * W.rot.data[0][j] +
                                        m[i * 4 + 1] * W.rot.data[1][j] +
                                        m[i * 4 + 2] * W.rot.data[2][j]);
        }
    }
    for (int j = 0; j < 3; ++j) {
        out[j * 4 + 3] = W.scale * (m[0 * 4 + 3] * W.rot.data[0][j] +
                                    m[1 * 4 + 3] * W.rot.data[1][j] +
                                    m[2 * 4 + 3] * W.rot.data[2][j]) + (&W.pos.x)[j];
    }
}

// Read the per-instance record stream of a BSMergeInstancedTriShape. See
// the block comment at the top of this section for the reverse-engineered
// source. Output: the raw validated 20-float records (rotation reading is
// decided later against the records' own bounding spheres), plus the raw
// pointer IDENTITIES of the instance buffer and its paired SRV (wrapper
// qwords 0 and 1) for DrawCapture matching -- no references are held.
// Returns false (out untouched) on ANY validation miss, and the caller
// falls back to the pre-existing single-draw path. *outPending is set when
// the record readback is still in flight (async slice) -- the caller must
// defer the whole resolve and retry, NOT fall back.
bool ReadMergeInstanceRecords(BSTriShape* tri,
                                     std::vector<std::array<float, 20>>& out,
                                     void** outBufPtr, void** outSrvPtr,
                                     bool* outPending) {
    *outPending = false;
    const auto heapLike = HeapLikePtr;
    // shape+0x170 -> wrapper; wrapper qword 0 -> structured instance buffer.
    uint64_t wrapPtr = 0;
    if (!PeekQwordsGuarded(reinterpret_cast<const void*>(
            reinterpret_cast<uintptr_t>(tri) + 0x170), &wrapPtr, 1)) return false;
    if (!heapLike(wrapPtr)) return false;
    uint64_t bufObj = 0;
    if (!PeekQwordsGuarded(reinterpret_cast<const void*>(wrapPtr), &bufObj, 1)) return false;
    if (!heapLike(bufObj)) return false;
    uint64_t vtbl = 0;
    if (!PeekQwordsGuarded(reinterpret_cast<const void*>(bufObj), &vtbl, 1)) return false;
    if (!PtrInD3D11(vtbl)) return false;
    *outBufPtr = reinterpret_cast<void*>(bufObj);
    // Wrapper qword 1 = the paired SRV on every v5 probe sample; validate
    // the same way and pass null if it doesn't look like a D3D11 object.
    *outSrvPtr = nullptr;
    uint64_t srvObj = 0, srvVtbl = 0;
    if (PeekQwordsGuarded(reinterpret_cast<const void*>(wrapPtr + 8), &srvObj, 1) &&
        heapLike(srvObj) &&
        PeekQwordsGuarded(reinterpret_cast<const void*>(srvObj), &srvVtbl, 1) &&
        PtrInD3D11(srvVtbl)) {
        *outSrvPtr = reinterpret_cast<void*>(srvObj);
    }

    void* raw = nullptr;
    if (!QiGuarded(reinterpret_cast<void*>(bufObj), &__uuidof(ID3D11Buffer), &raw)) {
        return false;
    }
    ID3D11Buffer* buf = static_cast<ID3D11Buffer*>(raw);
    bool ok = false;
    do {
        constexpr uint32_t kStride = 80;  // observed on every sampled shape
        D3D11_BUFFER_DESC bd = {};
        buf->GetDesc(&bd);
        if (!(bd.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED)) break;
        if (bd.StructureByteStride != kStride) break;
        if (bd.ByteWidth == 0 || bd.ByteWidth % kStride != 0) break;
        const uint32_t count = bd.ByteWidth / kStride;
        if (count > 4096) break;  // sanity bound; samples were 2..15

        std::vector<uint8_t> bytes;
        const SliceStatus st = ReadbackBufferSliceAsync(
            buf, reinterpret_cast<void*>(bufObj), 0, bd.ByteWidth, bytes);
        if (st == SliceStatus::kPending) { *outPending = true; break; }
        if (st != SliceStatus::kReady) break;

        std::vector<std::array<float, 20>> recs(count);
        bool valid = true;
        for (uint32_t k = 0; k < count; ++k) {
            const float* f = reinterpret_cast<const float*>(bytes.data() + k * kStride);
            if (!ValidRecordA(f)) { valid = false; break; }
            std::memcpy(recs[k].data(), f, 20 * sizeof(float));
        }
        if (!valid) break;
        out = std::move(recs);
        ok = true;
    } while (false);
    buf->Release();
    return ok;
}

// ---- Engine grass placements ([Grass] ExpandInstances, 2026-09-23) ----
// Static analysis of Fallout4.exe:
//   - Grass is one BSMultiStreamInstanceTriShape (vtable 0x142696D68, draw
//     type byte +0x158 = 10) per grass model per 12x12-cell block
//     (FUN_14033D1E0: local translate = block * 0xC000), under the grass
//     root node. Its placements live in a BSTArray of stream entries at
//     +0x170 (data) / +0x180 (count); entries arrive as cells finish their
//     grass (FUN_1417D7AC0 appends them from a pending list) and slots are
//     nulled when cells unload.
//   - Stream entry (0x60, a BSMultiBoundAABB, FUN_1417D7080 / 0x1417D69D0):
//     +0x20 AABB, +0x40 renderer buffer {+0x00 ID3D11Buffer*, +0x48 byte
//     offset}, +0x48 index count, +0x4C instance count, +0x50 u8 drawn this
//     frame (the engine's own culling -- ignored here).
//   - Draw (FUN_142217570 case 10 -> 0x141818CA0): IASetVertexBuffers binds
//     the model VB and the entry buffer as stream 1 with stride
//     (vertexDesc >> 2) & 0x3C, then DrawIndexedInstanced.
//   - Record (grass VS, Shaders011.fxp TEXCOORD4..7 = 16 halfs, 32 bytes):
//     h0..h2 translation (block-local), h3 vertex-colour scale,
//     rows R0 = (h4,h5,h6), R1 = (h8,h9,h10), R2 = (h12,h7,h11);
//     local = R * p + t (column form), then the shape's world transform.
// One GPU-instanced drawable carries every placement (ExtractedMesh::
// extraInstances); the resolver used to submit the bare model once at the
// block origin, i.e. no grass.

uint64_t GrassStreamSignature(const void* tri) {
    uint64_t h = 0xCBF29CE484222325ULL;
    uint64_t arr = 0;
    uint32_t n = 0;
    uint64_t q = 0;
    if (!PeekQwordsGuarded(reinterpret_cast<const uint8_t*>(tri) + 0x170, &arr, 1)) return 0;
    if (!PeekQwordsGuarded(reinterpret_cast<const uint8_t*>(tri) + 0x180, &q, 1)) return 0;
    n = (uint32_t)q;
    if (!arr || n == 0 || n > kMaxGrassStreamEntries) return n == 0 ? 1 : 0;
    std::vector<uint64_t> entries(n);
    if (!PeekQwordsGuarded(reinterpret_cast<const void*>(arr), entries.data(), (int)n)) return 0;
    for (uint32_t k = 0; k < n; ++k) {
        const uint64_t e = entries[k];
        uint64_t cnt = 0;
        if (e && !PeekQwordsGuarded(reinterpret_cast<const void*>(e + 0x48), &cnt, 1)) return 0;
        h = (h ^ e) * 0x100000001B3ULL;
        h = (h ^ (cnt >> 32)) * 0x100000001B3ULL;  // +0x4C instance count
    }
    return h | 1ULL;
}

}  // namespace detail

uint64_t GrassSignatureOf(const void* tri) { return GrassStreamSignature(tri); }

namespace detail {

// Reads every stream entry's placements. out = row-vector instance
// matrices (DecodeInstanceRecord layout: m[i*4+j] 3x3, m[i*4+3] t).
GrassRead ReadGrassInstances(BSTriShape* tri, std::vector<std::array<float, 12>>& out,
                                    GrassDecodeStats& st) {
    out.clear();
    st = GrassDecodeStats{};
    const uint32_t stride = (uint32_t)((tri->vertexDesc >> 2) & 0x3C);
    st.stride = stride;
    if (stride != 32) return GrassRead::kFailed;
    uint64_t arr = 0, nq = 0;
    if (!PeekQwordsGuarded(reinterpret_cast<const uint8_t*>(tri) + 0x170, &arr, 1) ||
        !PeekQwordsGuarded(reinterpret_cast<const uint8_t*>(tri) + 0x180, &nq, 1)) {
        return GrassRead::kFailed;
    }
    const uint32_t n = (uint32_t)nq;
    st.streamEntries = n;
    if (n > kMaxGrassStreamEntries) return GrassRead::kFailed;
    if (!arr || n == 0) return GrassRead::kNone;
    std::vector<uint64_t> entries(n);
    if (!PeekQwordsGuarded(reinterpret_cast<const void*>(arr), entries.data(), (int)n)) {
        return GrassRead::kFailed;
    }
    bool anyPending = false;
    std::vector<uint8_t> bytes;
    for (uint32_t k = 0; k < n; ++k) {
        const uint64_t e = entries[k];
        if (!e) continue;
        ++st.entries;
        uint64_t bufObj = 0, cntq = 0, offq = 0, bufPtr = 0;
        if (!PeekQwordsGuarded(reinterpret_cast<const void*>(e + 0x40), &bufObj, 1) ||
            !PeekQwordsGuarded(reinterpret_cast<const void*>(e + 0x48), &cntq, 1) ||
            !HeapLikePtr(bufObj)) continue;
        const uint32_t count = (uint32_t)(cntq >> 32);
        if (count == 0 || count > 262144) continue;
        if (!PeekQwordsGuarded(reinterpret_cast<const void*>(bufObj), &bufPtr, 1) ||
            !PeekQwordsGuarded(reinterpret_cast<const void*>(bufObj + 0x48), &offq, 1)) continue;
        ID3D11Buffer* buf = SafeBufferFromIdentity(reinterpret_cast<void*>(bufPtr));
        if (!buf) continue;
        const uint32_t off = (uint32_t)offq;
        // Slice-cache identity: the pooled buffer AND the stream entry. The
        // pool hands a freed cell's range to the next cell that loads grass,
        // so (buffer, offset, size) alone can match a dropped entry's cached
        // bytes within the cache TTL and place the new cell's grass where the
        // old one's was.
        const void* sliceIdentity = reinterpret_cast<const void*>(
            bufPtr ^ (e * 0x9E3779B97F4A7C15ull));
        const SliceStatus ss = ReadbackBufferSliceAsync(
            buf, sliceIdentity, off, count * stride, bytes);
        buf->Release();
        if (ss == SliceStatus::kPending) { anyPending = true; continue; }
        if (ss != SliceStatus::kReady || bytes.size() < (size_t)count * stride) continue;
        ++st.entriesRead;
        for (uint32_t i = 0; i < count; ++i) {
            const uint16_t* hw = reinterpret_cast<const uint16_t*>(bytes.data() + (size_t)i * stride);
            float h[16];
            for (int j = 0; j < 16; ++j) h[j] = HalfToFloat(hw[j]);
            ++st.records;
            float R[3][3] = { { h[4], h[5], h[6] }, { h[8], h[9], h[10] }, { h[12], h[7], h[11] } };
            const float det = R[0][0] * (R[1][1] * R[2][2] - R[1][2] * R[2][1]) -
                              R[0][1] * (R[1][0] * R[2][2] - R[1][2] * R[2][0]) +
                              R[0][2] * (R[1][0] * R[2][1] - R[1][1] * R[2][0]);
            bool ok = std::isfinite(h[0]) && std::isfinite(h[1]) && std::isfinite(h[2]) &&
                      std::fabs(h[0]) < 1.0e5f && std::fabs(h[1]) < 1.0e5f &&
                      std::fabs(h[2]) < 1.0e5f;
            if (!(std::fabs(det) > 1.0e-4f && std::fabs(det) < 1.0e4f && std::isfinite(det))) {
                // Degenerate rows: yaw from (h4, h5) = (cos, sin), scale h3
                // (the CPU-side writer FUN_1407CA9D0 stores exactly those).
                const float c = h[4], s = h[5];
                const float len = std::sqrt(c * c + s * s);
                const float sc = (h[3] > 0.05f && h[3] < 20.0f) ? h[3] : 1.0f;
                if (!(len > 0.5f && len < 2.0f)) { ok = false; }
                else {
                    const float cn = c / len, sn = s / len;
                    const float Rz[3][3] = { { cn * sc, -sn * sc, 0.0f },
                                             { sn * sc,  cn * sc, 0.0f },
                                             { 0.0f, 0.0f, sc } };
                    std::memcpy(R, Rz, sizeof(R));
                    ++st.rzFallback;
                }
            }
            if (!ok) { ++st.bad; continue; }
            std::array<float, 12> m;
            for (int r = 0; r < 3; ++r) {
                for (int c = 0; c < 3; ++c) m[(size_t)r * 4 + c] = R[c][r];  // row-vector = R^T
                m[(size_t)r * 4 + 3] = h[r];
            }
            out.push_back(m);
        }
        // Raw sample of the first records, for checking the decode.
        static std::atomic<int> sGrassRaw{0};
        if (count > 0 && sGrassRaw.fetch_add(1, std::memory_order_relaxed) < 6) {
            const uint16_t* hw = reinterpret_cast<const uint16_t*>(bytes.data());
            char line[512];
            int p = 0;
            for (uint32_t i = 0; i < 3 && i < count; ++i) {
                p += std::snprintf(line + p, sizeof(line) - p, " [");
                for (int j = 0; j < 16 && p < (int)sizeof(line) - 16; ++j) {
                    p += std::snprintf(line + p, sizeof(line) - p, "%s%.3f", j ? " " : "",
                                       HalfToFloat(hw[(size_t)i * 16 + j]));
                }
                p += std::snprintf(line + p, sizeof(line) - p, "]");
            }
            _MESSAGE("FO4RemixPlugin: [Grass] raw records shape=\"%s\" entry %u count=%u:%s",
                     tri->m_name.c_str() ? tri->m_name.c_str() : "", k, count, line);
        }
    }
    if (anyPending) return GrassRead::kPending;
    return out.empty() ? GrassRead::kNone : GrassRead::kOk;
}

}  // namespace detail

bool GrassPlacementsReady(void* triPtr) {
    if (!triPtr) return true;
    // The shape may have been freed since the drawable was captured: read
    // its descriptor guarded first (ReadGrassInstances reads it directly).
    uint64_t desc = 0;
    BSTriShape* tri = reinterpret_cast<BSTriShape*>(triPtr);
    if (!PeekQwordsGuarded(&tri->vertexDesc, &desc, 1)) {  // address only, no read
        return true;  // let the rebuild's resolve deal with it
    }
    std::vector<std::array<float, 12>> local;
    GrassDecodeStats gs;
    return ReadGrassInstances(tri, local, gs) != GrassRead::kPending;
}

namespace detail {

namespace {

// Packs a placement's world-space cell (floor(x / size), floor(y / size)).
uint64_t GrassCellKey(float x, float y, float size) {
    const float fx = std::floor(x / size), fy = std::floor(y / size);
    const int32_t cx = (int32_t)(std::max)(-2.0e9f, (std::min)(2.0e9f, fx));
    const int32_t cy = (int32_t)(std::max)(-2.0e9f, (std::min)(2.0e9f, fy));
    return ((uint64_t)(uint32_t)cx << 32) | (uint64_t)(uint32_t)cy;
}

void GrassCellCentre(uint64_t key, float size, float& x, float& y) {
    x = ((float)(int32_t)(uint32_t)(key >> 32) + 0.5f) * size;
    y = ((float)(int32_t)(uint32_t)key + 0.5f) * size;
}

}  // namespace

// Cells nearest the player (by centre, in the ground plane) are kept while
// their placements fit under the cap; the first cell that does not fit ends
// the list. A cell kept last time counts one cell size nearer, so the edge of
// the kept area only moves after the player has walked about a cell. When
// the nearest cell alone is over the cap it is kept by itself (the caller
// trims it by distance).
void PickGrassCells(const std::vector<std::pair<uint64_t, uint32_t>>& hist, float cellSize,
                    const float player[3], const std::vector<uint64_t>& prevCells,
                    std::vector<uint64_t>& out) {
    out.clear();
    if (hist.empty() || cellSize <= 0.0f) return;
    const float maxD = g_config.grassMaxDistance;
    const uint32_t cap = g_config.grassMaxInstancesPerShape;
    struct Ranked { float d; uint64_t key; uint32_t count; };
    std::vector<Ranked> ranked;
    ranked.reserve(hist.size());
    for (const auto& [key, count] : hist) {
        float cx, cy;
        GrassCellCentre(key, cellSize, cx, cy);
        const float dx = cx - player[0], dy = cy - player[1];
        float d = std::sqrt(dx * dx + dy * dy);
        if (std::binary_search(prevCells.begin(), prevCells.end(), key)) d -= cellSize;
        if (maxD > 0.0f && d > maxD) continue;
        ranked.push_back({ d, key, count });
    }
    std::sort(ranked.begin(), ranked.end(), [](const Ranked& a, const Ranked& b) {
        return a.d != b.d ? a.d < b.d : a.key < b.key;
    });
    uint64_t total = 0;
    for (const Ranked& r : ranked) {
        if (cap > 0 && total + r.count > cap) {
            if (out.empty()) out.push_back(r.key);
            break;
        }
        total += r.count;
        out.push_back(r.key);
    }
    std::sort(out.begin(), out.end());
}

void PickGrassPlacements(const std::vector<std::array<float, 12>>& world, const float player[3],
                         const std::vector<uint64_t>& prevCells, float prevCellSize,
                         GrassPick& out) {
    out = GrassPick{};
    const float maxD = g_config.grassMaxDistance;
    const float maxD2 = maxD > 0.0f ? maxD * maxD : 0.0f;
    const uint32_t cap = g_config.grassMaxInstancesPerShape;
    const float cellSize = g_config.grassTrimCellSize;
    struct Cand { float d2; uint32_t idx; };
    std::vector<Cand> cand;
    cand.reserve(world.size());
    std::vector<float> dist2(world.size());
    for (size_t i = 0; i < world.size(); ++i) {
        const float dx = world[i][3] - player[0], dy = world[i][7] - player[1],
                    dz = world[i][11] - player[2];
        dist2[i] = dx * dx + dy * dy + dz * dz;
        if (maxD2 > 0.0f && dist2[i] > maxD2) { ++out.outOfRange; continue; }
        cand.push_back({ dist2[i], (uint32_t)i });
    }
    if (cap > 0 && cand.size() > cap && cellSize > 0.0f) {
        // Over the cap: whole cells.
        std::vector<uint64_t> keys(world.size());
        std::unordered_map<uint64_t, uint32_t> counts;
        counts.reserve(1024);
        for (size_t i = 0; i < world.size(); ++i) {
            keys[i] = GrassCellKey(world[i][3], world[i][7], cellSize);
            ++counts[keys[i]];
        }
        out.cellHist.assign(counts.begin(), counts.end());
        std::sort(out.cellHist.begin(), out.cellHist.end());
        static const std::vector<uint64_t> kNone;
        PickGrassCells(out.cellHist, cellSize, player,
                       prevCellSize == cellSize ? prevCells : kNone, out.cells);
        out.cellSize = cellSize;
        std::vector<Cand> inCells;
        for (size_t i = 0; i < world.size(); ++i) {
            if (std::binary_search(out.cells.begin(), out.cells.end(), keys[i])) {
                inCells.push_back({ dist2[i], (uint32_t)i });
            }
        }
        cand.swap(inCells);
    }
    const size_t inRange = world.size() - out.outOfRange;
    if (cap > 0 && cand.size() > cap) {
        std::nth_element(cand.begin(), cand.begin() + cap, cand.end(),
                         [](const Cand& a, const Cand& b) { return a.d2 < b.d2; });
        cand.resize(cap);
    }
    // Stable order (by source index) so the batched identity only changes
    // when the set does.
    std::sort(cand.begin(), cand.end(), [](const Cand& a, const Cand& b) { return a.idx < b.idx; });
    out.kept.reserve(cand.size());
    float maxKept2 = 0.0f;
    uint32_t keptInRange = 0;
    for (const Cand& c : cand) {
        out.kept.push_back(c.idx);
        maxKept2 = (std::max)(maxKept2, c.d2);
        if (maxD2 <= 0.0f || c.d2 <= maxD2) ++keptInRange;
    }
    out.capped = (uint32_t)(inRange > keptInRange ? inRange - keptInRange : 0);
    out.keptRadius = std::sqrt(maxKept2);
}

void StoreGrassPick(SemanticCapture::DrawableState& state, GrassPick& pick, uint64_t sig,
                    const float player[3]) {
    state.grassSig = sig;
    state.grassTrimmed = (pick.outOfRange + pick.capped) > 0;
    state.grassRef[0] = player[0]; state.grassRef[1] = player[1]; state.grassRef[2] = player[2];
    // The kept set's reach from the player: with the count cap it can be far
    // short of MaxDistance, and Tick's update distance follows it.
    state.grassKeptRadius = pick.kept.empty() ? g_config.grassMaxDistance : pick.keptRadius;
    state.grassCellSize = pick.cellSize;
    state.grassCellHist = std::move(pick.cellHist);
    state.grassCells = std::move(pick.cells);
}

void GrassPlacementToRemix(const std::array<float, 12>& c, float out[3][4]) {
    alignas(16) unsigned char xfBuf[sizeof(NiTransform)] = {};
    NiTransform& xf = *reinterpret_cast<NiTransform*>(xfBuf);
    for (int r = 0; r < 3; ++r)
        for (int k = 0; k < 3; ++k) xf.rot.data[r][k] = c[(size_t)r * 4 + k];
    xf.pos.x = c[3]; xf.pos.y = c[7]; xf.pos.z = c[11];
    xf.scale = 1.0f;
    SemanticCapture::BuildRemixTransform(xf, out);
}

}  // namespace detail

bool GrassCellsChanged(const SemanticCapture::DrawableState& state) {
    if (state.grassCellSize <= 0.0f) return false;
    if (state.grassCellSize != g_config.grassTrimCellSize) return true;
    float p[3] = {};
    BsExtraction::GetPlayerPosition(p[0], p[1], p[2]);
    std::vector<uint64_t> want;
    detail::PickGrassCells(state.grassCellHist, state.grassCellSize, p, state.grassCells, want);
    return want != state.grassCells;
}

GrassUpdate UpdateGrassPlacements(SemanticCapture::DrawableState& state, GrassUpdateInfo* info) {
    using namespace detail;
    BSTriShape* tri = reinterpret_cast<BSTriShape*>(state.geometry);
    if (!tri) return GrassUpdate::kRebuild;
    // The shape may have been freed since it was captured: the descriptor
    // and world transform are copied through guarded peeks first.
    uint64_t desc = 0;
    alignas(16) unsigned char wBuf[sizeof(NiTransform)] = {};
    if (!PeekQwordsGuarded(&tri->vertexDesc, &desc, 1) ||
        !PeekBytesGuarded(&tri->m_worldTransform, wBuf, sizeof(NiTransform))) {
        return GrassUpdate::kRebuild;
    }
    const NiTransform& W = *reinterpret_cast<const NiTransform*>(wBuf);
    const uint64_t sig = GrassStreamSignature(tri);
    std::vector<std::array<float, 12>> local;
    GrassDecodeStats gs;
    const GrassRead gr = ReadGrassInstances(tri, local, gs);
    if (gr == GrassRead::kPending) return GrassUpdate::kPending;
    if (gr != GrassRead::kOk) return GrassUpdate::kRebuild;
    std::vector<std::array<float, 12>> world(local.size());
    for (size_t i = 0; i < local.size(); ++i) {
        ComposeLeafInstance(W, local[i].data(), world[i].data());
    }
    float pl[3] = {};
    BsExtraction::GetPlayerPosition(pl[0], pl[1], pl[2]);
    GrassPick pick;
    PickGrassPlacements(world, pl, state.grassCells, state.grassCellSize, pick);
    if (pick.kept.empty()) return GrassUpdate::kRebuild;

    float first[3][4];
    GrassPlacementToRemix(world[pick.kept[0]], first);
    auto extras = std::make_shared<std::vector<std::array<float, 12>>>();
    extras->resize(pick.kept.size() - 1);
    for (size_t i = 1; i < pick.kept.size(); ++i) {
        float m[3][4];
        GrassPlacementToRemix(world[pick.kept[i]], m);
        std::memcpy((*extras)[i - 1].data(), m, sizeof(m));
    }
    RemixRenderer::QueueDrawablePlacements(state.meshHash, first, std::move(extras));

    if (info) {
        *info = GrassUpdateInfo{};
        info->kept = (uint32_t)pick.kept.size();
        info->outOfRange = pick.outOfRange;
        info->capped = pick.capped;
        info->cells = (uint32_t)pick.cells.size();
        const std::vector<uint64_t>& was = state.grassCells;
        for (uint64_t k : pick.cells) {
            if (!std::binary_search(was.begin(), was.end(), k)) ++info->cellsAdded;
        }
        for (uint64_t k : was) {
            if (!std::binary_search(pick.cells.begin(), pick.cells.end(), k)) ++info->cellsDropped;
        }
    }
    StoreGrassPick(state, pick, sig, pl);
    return GrassUpdate::kUpdated;
}

}  // namespace Resolvers
