#include "skinned_meshes.h"
#include "remix_renderer.h"
#include "camera.h"
#include "config.h"
#include "layout/bs_geometry.h"
#include "layout/bs_skin_instance.h"
#include "layout/bs_tarray.h"
#include "fo4_diagnostics.h"  // CurrentFrameIndex (render-time bone snapshot freshness)

#include "f4se/PluginAPI.h"   // _MESSAGE
#include "f4se/NiTypes.h"     // NiTransform
#include "f4se/BSGeometry.h"  // BSTriShape

#include "layout/ni_av_object.h"

#include <algorithm>
#include <atomic>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

constexpr uint32_t kMaxBones            = 256;  // REMIXAPI_INSTANCE_INFO_MAX_BONES_COUNT
constexpr uint32_t kMaxFaultsBeforeDrop = 8;
constexpr int      kLogCap              = 24;
// An unchanged bone set is still re-sent this often. A set can be dropped
// on the Remix side (it arrived before the drawable's queued submit was
// created), and a motionless actor would otherwise never send another --
// leaving the draw held for "no bones yet" for good.
constexpr uint64_t kResendUnchangedTicks = 16;

// Raw offsets (F4SE BSSkin.h / BSGeometry.h, STATIC_ASSERT-anchored):
//   BSGeometry::skinInstance                    +0x140
//   BSSkin::Instance::bones (tArray)            +0x10  (count at +0x20)
//   BSSkin::Instance::worldTransforms (tArray)  +0x28  (count at +0x38)
//   BSSkin::Instance::boneData                  +0x40
//   BSSkin::BoneData::transforms (tArray)       +0x10  (count at +0x20)
//   BoneData entry stride 0x50: NiBound 0x10, then NiTransform 0x40
constexpr uintptr_t kOffSkinInstance   = Layout::BSGeometry::kSkinInstance;
constexpr uintptr_t kOffBonesArr       = Layout::BSSkinInstance::kBones;
constexpr uintptr_t kOffWorldXfArr     = Layout::BSSkinInstance::kWorldTransforms;
constexpr uintptr_t kOffBoneData       = Layout::BSSkinInstance::kBoneData;
constexpr uintptr_t kOffAxisScales     = Layout::BSSkinInstance::kAxisScales;
constexpr uintptr_t kOffBoneDataArr    = Layout::BSSkinInstance::BoneData::kTransforms;
constexpr uintptr_t kTArrCountOff      = Layout::BSTArray::kSize;   // tArray: entries +0, count +0x10
constexpr uintptr_t kBoneEntryStride   = Layout::BSSkinInstance::BoneData::kEntryStride;
constexpr uintptr_t kBoneEntryXfOff    = Layout::BSSkinInstance::BoneData::kEntryXf;

// POD mirror of NiTransform (NiMatrix43 0x30 + NiPoint3 0x0C + scale 0x04).
// Used instead of the F4SE class because the minimal f4se lib doesn't
// compile NiPoint3's out-of-line default ctor (vector::resize needs it).
struct XfPod {
    float rot[3][4];  // row-vector rotation rows; 4th column is pad
    float pos[3];
    float scale;
};
static_assert(sizeof(XfPod) == 0x40, "must mirror NiTransform layout");

struct Entry {
    // Where the bone sources were read from. The skin instance pointer is
    // re-read every tick (review C5): an equipment change or 3D reload that
    // rebuilds BSSkin::Instance used to leave boneXfPtrs pointing into the
    // old one, caught only by the plausibility check.
    uintptr_t              shapeAddr = 0;
    uintptr_t              skinInst  = 0;
    std::vector<uintptr_t> boneXfPtrs;  // -> live NiTransform (0x40) per bone
    std::vector<XfPod>     invBinds;    // copied at registration / rebuild
    std::vector<uint8_t>   nodeNull;    // bones[i] NiNode* was null (flattened-tree bone)
    std::vector<uintptr_t> boneNodes;   // bones[i] NiNode* (0 for a flattened-tree bone)
    // [SkinRebind] readiness. waitReady[i] = 1 while bone i was bound to a
    // new world transform (registration, re-bind or a rebuilt skin instance)
    // and the engine has not yet written it in the shape's scene graph (see
    // BoneReady). A set with a waiting bone is not sent. rebindTick is the
    // tick of the last bind change (0 = none), waitTicks how long the
    // current wait has lasted.
    std::vector<uint8_t>   waitReady;
    uint32_t waitCount  = 0;
    uint64_t rebindTick = 0;
    uint32_t rebindChanged = 0;
    uint64_t waitTicks  = 0;
    uint64_t registeredTick = 0;
    uint32_t faults = 0;
    // Hash of the bone world transforms behind the last queued set, and the
    // tick it was queued on (0 = never). An unchanged skeleton is not
    // recomposed or re-sent (see kResendUnchangedTicks).
    uint64_t lastInputHash = 0;
    uint64_t lastSentTick  = 0;
    // Stagger for the distance/visibility throttle, so throttled actors do
    // not all update on the same tick.
    uint32_t phase = 0;
    // Owning actor (SetOwner): parts with the same owner share the phase
    // and the per-tick throttle verdict. 0 = unknown (own phase).
    uintptr_t owner = 0;
    // [Skinning] BoneSource=1: bone world transforms snapshotted when the
    // engine builds this shape's render passes (CaptureAtRender), and the
    // frame index that snapshot was taken on (UINT64_MAX = never).
    std::vector<XfPod> renderBw;
    uint64_t renderFrame = UINT64_MAX;
    bool     renderOk    = false;
    // [BoneCadence] measurement: consecutive ticks the bone input read
    // unchanged, per source, and the last hash seen per source.
    uint64_t cadLiveHash = 0, cadRenderHash = 0;
    uint32_t cadLiveRun  = 0, cadRenderRun  = 0;
    // The precision anchor: the anchor the last composed set was made
    // relative to (bone space, a multiple of kAnchorGrid). Kept until the
    // root bone strays kAnchorRehome from it, so the instance transform
    // that carries it changes only rarely.
    float anchor[3]  = { 0.0f, 0.0f, 0.0f };
    bool  anchorValid = false;
    // [Skinning] BoneGuard state. bindDiag is the diagonal of the bind-pose
    // bone extent (bone origins grown by their bounds, model units).
    // lastSetGood: the last queued set passed the guard. guardActive: the
    // guard is holding or hiding this part. guardHidden: an empty set was
    // queued, so the draw is held until a good set lands.
    std::string name;
    float    bindDiag    = 0.0f;
    bool     lastSetGood = false;
    bool     guardActive = false;
    bool     guardHidden = false;
    bool     guardNoted  = false;
    uint64_t guardTicks  = 0;
    // A set had a bone at its constructed transform (see the unwritten-bone
    // test in UpdateAndQueue); logged once per wait.
    bool     unwrittenNoted = false;
    // [BoneScale] logged once for this part.
    bool     axisNoted = false;
};

// Rate limit for log lines that must keep showing up in long sessions: at
// most perWindow lines per window, and at most totalCap lines per session.
class LogBudget {
public:
    LogBudget(int perWindow, int windowSec, int totalCap)
        : perWindow_(perWindow), window_(std::chrono::seconds(windowSec)),
          totalCap_(totalCap) {}
    bool Take() {
        std::lock_guard<std::mutex> lk(mx_);
        if (total_ >= totalCap_) return false;
        const auto now = std::chrono::steady_clock::now();
        if (!started_ || now - start_ >= window_) {
            started_ = true;
            start_ = now;
            count_ = 0;
        }
        if (count_ >= perWindow_) return false;
        ++count_;
        ++total_;
        return true;
    }
private:
    std::mutex mx_;
    const int perWindow_;
    const std::chrono::steady_clock::duration window_;
    const int totalCap_;
    std::chrono::steady_clock::time_point start_{};
    bool started_ = false;
    int  count_ = 0;
    int  total_ = 0;
};

// Margin added to the BoneGuard reach (game units), so small parts with a
// tiny bind extent can still swing and drop.
constexpr float kGuardMargin = 256.0f;
// "Near the origin" for the BoneGuard log and the all-bones-at-origin test.
constexpr float kGuardOriginRadius = 1024.0f;

// The precision anchor grid. Powers of two, so a snapped anchor is an
// exact float and (bone translation - anchor) is computed without rounding
// for bones within the grid's range; the relative translations then stay
// below ~5000 units (fp32 step ~0.0005) instead of 50k-200k (~0.004-0.016).
constexpr float kAnchorGrid   = 1024.0f;
constexpr float kAnchorRehome = 4096.0f;

void UpdateAnchor(Entry& e, const float rootPos[3]) {
    bool rehome = !e.anchorValid;
    for (int k = 0; k < 3 && !rehome; ++k) {
        if (!(std::fabs(rootPos[k] - e.anchor[k]) <= kAnchorRehome)) rehome = true;
    }
    if (!rehome) return;
    for (int k = 0; k < 3; ++k) {
        e.anchor[k] = std::floor(rootPos[k] / kAnchorGrid + 0.5f) * kAnchorGrid;
    }
    e.anchorValid = true;
}

uint32_t OwnerPhase(uintptr_t owner) {
    const uint64_t h = (uint64_t)owner * 0x9E3779B97F4A7C15ull;
    return (uint32_t)(h >> 32);
}

// Registry is game-thread-owned (resolver + Tick), but ReleaseDrawable call
// sites span sweep paths -- keep it mutex-guarded regardless; contention is
// negligible at actor counts.
std::mutex g_mx;
std::unordered_map<uint64_t, Entry> g_entries;

// Registration lines get a rolling budget, so skinned shapes that first
// load late in a long session still show up in the log.
LogBudget g_regLogs(24, 60, 2000);
LogBudget g_dropLogs(kLogCap, 60, 500);
LogBudget g_rebuildLogs(kLogCap, 60, 500);
LogBudget g_guardLogs(16, 30, 2000);
LogBudget g_rebindLogs(16, 60, 2000);
LogBudget g_axisLogs(8, 60, 200);

// UpdateAndQueue's tick counter, readable from the render-thread capture.
std::atomic<uint64_t> g_tickNow{0};

// SEH-guarded read: engine pointer chains can go stale between frames.
// POD-only locals (SEH cannot coexist with C++ unwinding in one function).
bool PeekBytes(uintptr_t src, void* dst, size_t n) {
    __try {
        memcpy(dst, reinterpret_cast<const void*>(src), n);
        return true;
    } __except (1) {
        return false;
    }
}

// Cheap plausibility gate for a bone world transform read from a raw
// pointer: freed-then-reused memory usually fails these long before the
// composed matrix reaches the screen as an exploded actor.
bool BoneWorldPlausible(const XfPod& bw) {
    if (!(bw.scale > 1.0e-4f && bw.scale < 1.0e3f)) return false;
    for (int k = 0; k < 3; ++k)
        if (!(bw.pos[k] > -1.0e7f && bw.pos[k] < 1.0e7f)) return false;
    // Rotation rows of a scaled rotation stay bounded.
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c)
            if (!(bw.rot[r][c] > -4.0f && bw.rot[r][c] < 4.0f)) return false;
    return true;
}

// The world transform a NiAVObject is constructed with (identity rotation,
// zero translation, unit scale): the engine has not updated the node yet.
bool IsUnwrittenXf(const XfPod& bw) {
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c)
            if (bw.rot[r][c] != (r == c ? 1.0f : 0.0f)) return false;
    return bw.pos[0] == 0.0f && bw.pos[1] == 0.0f && bw.pos[2] == 0.0f && bw.scale == 1.0f;
}

// [Skinning] BoneAxisScales. NPC body weight (thin / muscular / large) is
// not in the meshes or the bone nodes: the engine blends the race's bone
// scale modifiers (RACE BSMS) for the actor's weight and writes one float4
// {on, y, z, pad} per bone into BSSkin::Instance +0x50 (body, clothes and
// armour alike). The renderer folds it into the bone palette only: for a
// bone with on > 0.5 the world rotation rows are scaled by scale * {on, y,
// z} (bone-local axes; the translation is left alone). The bone world
// transforms we read never carry it, so without this every NPC rendered at
// the race's base shape, slimmer than the game draws it (Fallout4.exe
// 1.11.240: writer 0x1416D8570, palette build 0x14182E2E4).
//
// Reads the array for n bones into out (4 floats per bone). Returns the
// number of bones it scales, 0 when the instance has none (most shapes) or
// the read failed.
uint32_t ReadAxisScales(uintptr_t skinInst, uint32_t n, std::vector<float>& out) {
    uintptr_t arr = 0;
    if (!skinInst || !PeekBytes(skinInst + kOffAxisScales, &arr, 8) || !arr) return 0;
    uint32_t count = 0;
    if (!PeekBytes(skinInst + kOffWorldXfArr + kTArrCountOff, &count, 4) || count < n) return 0;
    out.resize((size_t)n * 4);
    if (!PeekBytes(arr, out.data(), (size_t)n * 16)) return 0;
    uint32_t on = 0;
    for (uint32_t i = 0; i < n; ++i) {
        float* v = &out[(size_t)i * 4];
        if (!(v[0] > 0.5f)) { v[0] = 0.0f; continue; }
        // A plausible scale on every axis, or the bone is left unscaled
        // (freed or rewritten memory read mid-update).
        bool sane = true;
        for (int k = 0; k < 3; ++k)
            if (!(v[k] > 0.05f && v[k] < 20.0f)) sane = false;
        if (!sane) { v[0] = 0.0f; continue; }
        ++on;
    }
    return on;
}

// Fold ReadAxisScales' output into the bone world rotations, as the engine's
// palette build does (rows of NiTransform::rot; bw.scale stays separate).
void FoldAxisScales(XfPod* bw, const float* s4, uint32_t n) {
    for (uint32_t i = 0; i < n; ++i) {
        const float* v = s4 + (size_t)i * 4;
        if (v[0] == 0.0f) continue;
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 3; ++c) bw[i].rot[r][c] *= v[r];
    }
}

// The topmost ancestor of a scene-graph node (the node itself when it has no
// parent), or 0 when the chain is unreadable.
uintptr_t TopAncestor(uintptr_t node) {
    for (int depth = 0; node && depth < 256; ++depth) {
        uintptr_t parent = 0;
        if (!PeekBytes(node + Layout::NiAVObject::kParent, &parent, sizeof(parent))) return 0;
        if (!parent) return node;
        node = parent;
    }
    return 0;
}

// A bone bound to a new world transform is ready once the engine has
// written that transform inside the shape's scene graph: it no longer holds
// the constructed value, and its node hangs under the same root as the
// shape. A bone node under another root (a FaceGen skeleton not yet fixed
// up to the actor's) carries world transforms of that root's space.
// shapeTop 0 (unreadable) skips the root test.
bool BoneReady(const XfPod& bw, uintptr_t node, uintptr_t shapeTop, bool* detached) {
    *detached = false;
    if (IsUnwrittenXf(bw)) return false;
    if (node && shapeTop) {
        const uintptr_t top = TopAncestor(node);
        if (top && top != shapeTop) {
            *detached = true;
            return false;
        }
    }
    return true;
}

// Compose one bone matrix: row-vector composition (v * IB, then * BW),
// scales folded in, output TRANSPOSED into remixapi's column-vector
// row-major 3x4. See the header block comment for the derivation.
// anchor (UpdateAnchor) is subtracted from the
// bone world translation BEFORE the inverse-bind term is added: bw_t and the
// anchor are both floats near each other, so bw_t - anchor is exact and the
// composed translation keeps full precision.
void ComposeBoneTransform(const XfPod& ib, const XfPod& bw, const float anchor[3],
                          remixapi_Transform& out) {
    float A[3][3], B[3][3];
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
            A[r][c] = ib.rot[r][c] * ib.scale;
            B[r][c] = bw.rot[r][c] * bw.scale;
        }
    }
    const float* ibt = ib.pos;
    const float* bwt = bw.pos;
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
            // C = A*B (row-vector); out[r][c] = C[c][r] (transpose).
            out.matrix[r][c] = A[c][0] * B[0][r]
                             + A[c][1] * B[1][r]
                             + A[c][2] * B[2][r];
        }
        // t = ib_t*B + bw_t (row-vector); no transpose for translations.
        out.matrix[r][3] = (bwt[r] - anchor[r])
                         + (ibt[0] * B[0][r]
                          + ibt[1] * B[1][r]
                          + ibt[2] * B[2][r]);
    }
}

// 64-bit FNV-1a over the raw bone world transforms. Only used to notice
// "nothing moved since the last set" -- a collision costs one skipped
// update, bounded by kResendUnchangedTicks.
uint64_t HashBoneInputs(const XfPod* bw, size_t n) {
    const auto* p = reinterpret_cast<const uint64_t*>(bw);
    const size_t words = n * sizeof(XfPod) / sizeof(uint64_t);
    uint64_t h = 0xCBF29CE484222325ULL;
    for (size_t i = 0; i < words; ++i) {
        h ^= p[i];
        h *= 0x100000001B3ULL;
    }
    return h;
}

// Diagonal of the bind-pose extent of a skin (model units): each bone's
// origin in model space, grown by its bone bound (BoneData entry +0x00,
// center + radius in bone space). Feeds the BoneGuard reach. Bones with an
// implausible inverse bind or bound are left out; the result is at least
// 16 units.
float BindExtentDiagonal(uintptr_t btArr, const std::vector<XfPod>& invBinds) {
    float lo[3] = { FLT_MAX, FLT_MAX, FLT_MAX };
    float hi[3] = { -FLT_MAX, -FLT_MAX, -FLT_MAX };
    bool any = false;
    for (size_t i = 0; i < invBinds.size(); ++i) {
        const XfPod& ib = invBinds[i];
        const float s = ib.scale;
        if (!(s > 1.0e-4f && s < 1.0e3f)) continue;
        // Bone origin: v * IB * s + t = 0, so v = -(t / s) * IB^T.
        float o[3];
        bool finite = true;
        for (int c = 0; c < 3; ++c) {
            o[c] = -(ib.pos[0] * ib.rot[c][0] + ib.pos[1] * ib.rot[c][1] +
                     ib.pos[2] * ib.rot[c][2]) / s;
            if (!std::isfinite(o[c]) || std::fabs(o[c]) > 1.0e6f) finite = false;
        }
        if (!finite) continue;
        float grow = 0.0f;
        float bound[4] = {};
        if (PeekBytes(btArr + (uintptr_t)i * kBoneEntryStride, bound, sizeof(bound))) {
            const float cLen = sqrtf(bound[0] * bound[0] + bound[1] * bound[1] +
                                     bound[2] * bound[2]);
            const float g = (cLen + bound[3]) / s;
            if (std::isfinite(g) && bound[3] >= 0.0f && g < 1.0e5f) grow = g;
        }
        for (int c = 0; c < 3; ++c) {
            lo[c] = (std::min)(lo[c], o[c] - grow);
            hi[c] = (std::max)(hi[c], o[c] + grow);
        }
        any = true;
    }
    if (!any) return 16.0f;
    const float d[3] = { hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2] };
    return (std::max)(16.0f, sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]));
}

float Dist3(const float a[3], const float b[3]) {
    const float d[3] = { a[0] - b[0], a[1] - b[1], a[2] - b[2] };
    return sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
}

float Len3(const float a[3]) {
    return sqrtf(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
}

// The shape's own world translation (NiAVObject world translate).
bool ReadShapeWorldPos(uintptr_t shapeAddr, float out[3]) {
    if (!PeekBytes(shapeAddr + Layout::NiAVObject::kWorldTranslate, out, 12)) return false;
    for (int k = 0; k < 3; ++k)
        if (!std::isfinite(out[k]) || std::fabs(out[k]) > 1.0e7f) return false;
    return true;
}

// [Skinning] BoneGuard verdict for one bone set.
struct GuardVerdict {
    bool        fire = false;  // hold or hide this set
    bool        note = false;  // log only: bones far from the shape origin
    uint32_t    bone = 0;      // the bone farthest out
    float       spread = 0.0f; // diagonal of the live bone positions
    float       reach = 0.0f;  // allowed spread
    float       median[3] = {};
    const char* why = "";
};

// A set fires when its live bones spread wider than reach (BoneGuardFactor
// x bind extent x bone scale + kGuardMargin): a skeleton that animates,
// ragdolls or is flung keeps its bones together, while one bone left at a
// rest or local value lands far from the rest. With one bone, or every
// bone, near the world origin while the shape itself sits far from it, the
// set fires too. Parts of an actor (actor = true) fire only when the bone
// farthest out sits near the origin: ragdolls and severed limbs can spread
// an actor's bones wide for real, so a wide spread alone is only logged.
// shapePos may be null (unreadable).
GuardVerdict EvaluateBoneGuard(const Entry& e, const XfPod* bw, uint32_t n,
                               const float* shapePos, float factor, bool actor) {
    GuardVerdict v;
    if (n == 0) return v;
    float lo[3] = { FLT_MAX, FLT_MAX, FLT_MAX };
    float hi[3] = { -FLT_MAX, -FLT_MAX, -FLT_MAX };
    float maxScale = 0.1f;
    for (uint32_t i = 0; i < n; ++i) {
        for (int k = 0; k < 3; ++k) {
            lo[k] = (std::min)(lo[k], bw[i].pos[k]);
            hi[k] = (std::max)(hi[k], bw[i].pos[k]);
        }
        maxScale = (std::max)(maxScale, bw[i].scale);
    }
    const float d[3] = { hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2] };
    v.spread = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
    v.reach = factor * e.bindDiag * maxScale + kGuardMargin;

    // Per-axis median of the bone positions.
    static std::vector<float> s_axis;
    s_axis.resize(n);
    for (int k = 0; k < 3; ++k) {
        for (uint32_t i = 0; i < n; ++i) s_axis[i] = bw[i].pos[k];
        std::nth_element(s_axis.begin(), s_axis.begin() + n / 2, s_axis.end());
        v.median[k] = s_axis[n / 2];
    }

    // The bone farthest out: from the shape origin for one or two bones
    // (their median says nothing), from the median otherwise.
    const float* ref = (n <= 2 && shapePos) ? shapePos : v.median;
    float best = -1.0f;
    for (uint32_t i = 0; i < n; ++i) {
        const float dist = Dist3(bw[i].pos, ref);
        if (dist > best) { best = dist; v.bone = i; }
    }

    const bool shapeFar = shapePos && Len3(shapePos) > v.reach + 4.0f * kGuardOriginRadius;
    if (n >= 2 && v.spread > v.reach) {
        // Any bone near the origin while the shape is far from it, not only
        // the bone farthest from the median: when most bones sit at the
        // origin the median does too, and the farthest bone is a real one.
        bool nearOrigin = false;
        if (shapeFar) {
            for (uint32_t i = 0; i < n; ++i) {
                if (Len3(bw[i].pos) < kGuardOriginRadius) {
                    nearOrigin = true;
                    v.bone = i;
                    break;
                }
            }
        }
        if (actor && !nearOrigin) {
            v.note = true;
            v.why = "actor bones spread wide (not acted on)";
            return v;
        }
        v.fire = true;
        v.why = nearOrigin ? "bone near origin, bones torn apart" : "bones torn apart";
        return v;
    }
    if (shapeFar && Len3(v.median) < kGuardOriginRadius &&
        Dist3(v.median, shapePos) > v.reach) {
        v.fire = true;
        v.why = n == 1 ? "only bone near origin, shape far from it"
                       : "all bones near origin, shape far from it";
        return v;
    }
    if (shapePos && Dist3(v.median, shapePos) > 4.0f * v.reach) {
        v.note = true;
        v.why = "bones far from the shape origin (not acted on)";
    }
    return v;
}

const char* const kReasonTooManyBones = "boneCount exceeds remixapi cap";

// Reads the skin instance's NiNode bone array into e.boneNodes and
// e.nodeNull, sized like e.boneXfPtrs. Bones without scene-graph NiNodes
// (BSFlattenedBoneTree bones, or past the end of a shorter node array) keep
// node 0: their worldTransform pointers target flat-tree entries rather
// than NiAVObject+0x70.
void ReadBoneNodes(Entry& e) {
    const size_t n = e.boneXfPtrs.size();
    e.boneNodes.assign(n, 0);
    e.nodeNull.assign(n, 1);
    uintptr_t nodesArr = 0;
    uint32_t nodeCount = 0;
    if (!PeekBytes(e.skinInst + kOffBonesArr, &nodesArr, 8) || !nodesArr) return;
    if (!PeekBytes(e.skinInst + kOffBonesArr + kTArrCountOff, &nodeCount, 4)) return;
    const size_t nRead = (std::min)((size_t)nodeCount, n);
    if (!nRead || !PeekBytes(nodesArr, e.boneNodes.data(), nRead * 8)) {
        e.boneNodes.assign(n, 0);
        return;
    }
    for (size_t i = 0; i < n; ++i) e.nodeNull[i] = e.boneNodes[i] ? 0 : 1;
}

// Read a skinned shape's bone sources into e (skinInst, boneXfPtrs,
// invBinds, nodeNull). Returns null on success or a static reason string.
// The counts are returned for Register's diagnostics.
const char* ReadSkinSources(uintptr_t shapeAddr, Entry& e, uint32_t& outBtCount,
                            uint32_t& outXfCount, uint32_t& outNodeCount) {
    uintptr_t skinInst = 0;
    if (!PeekBytes(shapeAddr + kOffSkinInstance, &skinInst, 8) || !skinInst)
        return "skinInstance (+0x140) null/unreadable";

    // Bone count: the VERTEX BUFFER's u8 indices were baked against the
    // NIF's skin bone list, which is BoneData::transforms -- so ITS count is
    // authoritative. The NiNode bones tArray can run SHORTER (bones without
    // scene-graph nodes); sizing by it clamped real indices to bone 0 and
    // yanked those vertices toward the skeleton root (the "shredded suit"
    // spikes, 2026-07-08). worldTransforms must cover the same range (its
    // pointers are valid even for node-less bones, F4SE BSSkin.h).
    uintptr_t boneData = 0;
    if (!PeekBytes(skinInst + kOffBoneData, &boneData, 8) || !boneData)
        return "BSSkin::Instance::boneData null/unreadable";
    uintptr_t btArr = 0;
    uint32_t btCount = 0;
    if (!PeekBytes(boneData + kOffBoneDataArr, &btArr, 8) || !btArr)
        return "BoneData::transforms array null/unreadable";
    if (!PeekBytes(boneData + kOffBoneDataArr + kTArrCountOff, &btCount, 4))
        return "BoneData::transforms count unreadable";

    uintptr_t xfArr = 0;
    uint32_t xfCount = 0;
    if (!PeekBytes(skinInst + kOffWorldXfArr, &xfArr, 8) || !xfArr)
        return "worldTransforms array null/unreadable";
    if (!PeekBytes(skinInst + kOffWorldXfArr + kTArrCountOff, &xfCount, 4))
        return "worldTransforms count unreadable";

    uint32_t nodeCount = 0;
    PeekBytes(skinInst + kOffBonesArr + kTArrCountOff, &nodeCount, 4);

    outBtCount = btCount;
    outXfCount = xfCount;
    outNodeCount = nodeCount;

    const uint32_t boneCount = btCount < xfCount ? btCount : xfCount;
    if (boneCount == 0) return "boneCount 0";
    if (boneCount > kMaxBones) return kReasonTooManyBones;

    e.skinInst = skinInst;
    e.boneXfPtrs.resize(boneCount);
    e.invBinds.resize(boneCount);
    if (!PeekBytes(xfArr, e.boneXfPtrs.data(), (size_t)boneCount * 8))
        return "worldTransforms bulk read failed";
    ReadBoneNodes(e);
    // Every bone starts out bound to a new world transform.
    e.waitReady.assign(boneCount, 1);
    e.waitCount = boneCount;
    for (uint32_t i = 0; i < boneCount; ++i) {
        if (!e.boneXfPtrs[i]) return "null bone world-transform ptr";
        if (!PeekBytes(btArr + (uintptr_t)i * kBoneEntryStride + kBoneEntryXfOff,
                       &e.invBinds[i], sizeof(XfPod)))
            return "inverse-bind read failed";
    }
    e.bindDiag = BindExtentDiagonal(btArr, e.invBinds);
    return nullptr;
}

// Per-tick source check. Re-reads the shape's skin instance pointer; if the
// engine rebuilt the instance, the bone sources are re-read from the new
// one (same bone count required -- the uploaded blend indices were
// validated against it). Otherwise the live worldTransforms pointer array
// is re-read, which is n pointers and catches an in-place re-bind. Returns
// false when the sources are unusable this tick (counts as a fault).
bool RefreshSources(uint64_t hash, Entry& e) {
    uintptr_t si = 0;
    if (!PeekBytes(e.shapeAddr + kOffSkinInstance, &si, 8) || !si) return false;
    const size_t n = e.boneXfPtrs.size();
    if (si != e.skinInst) {
        Entry fresh;
        uint32_t bt = 0, xf = 0, nc = 0;
        const char* why = ReadSkinSources(e.shapeAddr, fresh, bt, xf, nc);
        if (!why && fresh.boneXfPtrs.size() != n) why = "bone count changed";
        if (g_rebuildLogs.Take()) {
            _MESSAGE("FO4RemixPlugin: [Skinning] hash=%016llX skin instance changed "
                     "%p -> %p: %s", (unsigned long long)hash, (void*)e.skinInst,
                     (void*)si, why ? why : "bone sources refreshed");
        }
        if (why) return false;
        e.skinInst = fresh.skinInst;
        e.boneXfPtrs.swap(fresh.boneXfPtrs);
        e.invBinds.swap(fresh.invBinds);
        e.nodeNull.swap(fresh.nodeNull);
        e.boneNodes.swap(fresh.boneNodes);
        e.waitReady.swap(fresh.waitReady);
        e.waitCount = fresh.waitCount;
        e.rebindTick = g_tickNow.load(std::memory_order_relaxed);
        e.rebindChanged = (uint32_t)n;
        e.renderOk = false;  // the snapshot read the old instance
        e.bindDiag = fresh.bindDiag;
        e.lastInputHash = 0;  // inverse binds changed: send the next set
        return true;
    }
    uintptr_t xfArr = 0;
    uint32_t xfCount = 0;
    if (!PeekBytes(si + kOffWorldXfArr, &xfArr, 8) || !xfArr) return false;
    if (!PeekBytes(si + kOffWorldXfArr + kTArrCountOff, &xfCount, 4) || xfCount < n)
        return false;
    thread_local std::vector<uintptr_t> t_ptrs;
    t_ptrs.resize(n);
    if (!PeekBytes(xfArr, t_ptrs.data(), n * 8)) return false;
    for (size_t i = 0; i < n; ++i) {
        if (!t_ptrs[i]) return false;
    }
    // In-place re-bind: the engine pointed some bones at other nodes (a
    // rebuilt skeleton, or a FaceGen part fixed up to its actor's).
    uint32_t changed = 0;
    if (e.waitReady.size() != n) {
        e.waitReady.assign(n, 0);
        e.waitCount = 0;
    }
    for (size_t i = 0; i < n; ++i) {
        if (t_ptrs[i] == e.boneXfPtrs[i]) continue;
        ++changed;
        if (!e.waitReady[i]) {
            e.waitReady[i] = 1;
            ++e.waitCount;
        }
    }
    if (changed) {
        std::memcpy(e.boneXfPtrs.data(), t_ptrs.data(), n * 8);
        ReadBoneNodes(e);
        e.rebindTick = g_tickNow.load(std::memory_order_relaxed);
        e.rebindChanged = changed;
        e.renderOk = false;  // the snapshot read the old nodes
        e.lastInputHash = 0;
        if (g_rebindLogs.Take()) {
            _MESSAGE("FO4RemixPlugin: [SkinRebind] hash=%016llX shape=\"%s\": %u/%zu bone "
                     "world-transform pointers changed", (unsigned long long)hash,
                     e.name.c_str(), changed, n);
        }
    }
    return true;
}

// Distance/visibility throttle inputs, computed once per tick.
struct ThrottleView {
    bool  active = false;
    float camPos[3] = {};
    float camFwd[3] = {};     // Beth-space forward (cameraNode row 1)
    float keepRadiusSq = 0.0f;
    float farDistSq = 0.0f;   // 0 = far throttle off
    float coneHalfAngle = 0.0f;
    uint32_t offscreenInterval = 1;
    uint32_t farInterval = 1;
};

ThrottleView BuildThrottleView() {
    ThrottleView v;
    v.offscreenInterval = (std::max)(1u, g_config.skinnedOffscreenUpdateInterval);
    v.farInterval = (std::max)(1u, g_config.skinnedFarUpdateInterval);
    const float farDist = g_config.skinnedFarUpdateDistance;
    const bool farOn = farDist > 0.0f && v.farInterval > 1;
    if (v.offscreenInterval <= 1 && !farOn) return v;

    const CameraState cam = Camera::Get();
    if (!cam.valid) return v;
    v.active = true;
    for (int k = 0; k < 3; ++k) {
        v.camPos[k] = cam.rawPos[k];
        v.camFwd[k] = cam.rawRot[1][k];
    }
    v.keepRadiusSq = g_config.skinnedThrottleKeepRadius * g_config.skinnedThrottleKeepRadius;
    v.farDistSq = farOn ? farDist * farDist : 0.0f;
    // Cone around the view direction that contains the whole view (the
    // diagonal half-angle) plus a guard band, so nothing on screen or at
    // its edge ever counts as off-screen.
    const float kDegToRad = 3.14159265358979323846f / 180.0f;
    const float fovY = (cam.fovY > 1.0f && cam.fovY < 179.0f) ? cam.fovY : 90.0f;
    const float aspect = cam.aspectRatio > 0.01f ? cam.aspectRatio : (16.0f / 9.0f);
    const float tanV = tanf(0.5f * fovY * kDegToRad);
    const float halfDiag = atanf(tanV * sqrtf(1.0f + aspect * aspect));
    v.coneHalfAngle = halfDiag + 10.0f * kDegToRad;
    return v;
}

// Update interval for an actor whose first bone sits at pos (Beth world).
uint32_t ThrottleInterval(const ThrottleView& v, const float pos[3]) {
    const float d[3] = { pos[0] - v.camPos[0], pos[1] - v.camPos[1], pos[2] - v.camPos[2] };
    const float distSq = d[0] * d[0] + d[1] * d[1] + d[2] * d[2];
    if (distSq <= v.keepRadiusSq) return 1;
    uint32_t interval = 1;
    if (v.farDistSq > 0.0f && distSq > v.farDistSq) interval = v.farInterval;
    if (v.offscreenInterval > interval) {
        // Widen the cone by the angle a ~2 m actor subtends at this range,
        // so an actor partly on screen is never throttled as off-screen.
        constexpr float kActorRadius = 128.0f;
        const float dist = sqrtf(distSq);
        const float angR = asinf((std::min)(1.0f, kActorRadius / dist));
        const float limit = v.coneHalfAngle + angR;
        if (limit < 3.14159265f) {
            const float cosAng = (d[0] * v.camFwd[0] + d[1] * v.camFwd[1] +
                                  d[2] * v.camFwd[2]) / dist;
            if (cosAng < cosf(limit)) interval = v.offscreenInterval;
        }
    }
    return interval;
}

} // namespace

bool SkinnedMeshes::Register(uint64_t drawableHash, BSTriShape* shape,
                             uint32_t& outBoneCount, const char** outFailReason) {
    outBoneCount = 0;
    auto fail = [&](const char* reason) {
        if (outFailReason) *outFailReason = reason;
        return false;
    };
    if (!shape) return fail("null shape");
    const uintptr_t shapeAddr = reinterpret_cast<uintptr_t>(shape);

    Entry e;
    e.shapeAddr = shapeAddr;
    e.phase = (uint32_t)(drawableHash ^ (drawableHash >> 32));
    uint32_t btCount = 0, xfCount = 0, nodeCount = 0;
    const char* why = ReadSkinSources(shapeAddr, e, btCount, xfCount, nodeCount);
    const uint32_t boneCount = btCount < xfCount ? btCount : xfCount;
    if (why == kReasonTooManyBones) {
        if (g_regLogs.Take()) {
            _MESSAGE("FO4RemixPlugin: [Skinning] shape \"%s\" boneCount=%u exceeds "
                     "remixapi cap %u -- skipped",
                     shape->m_name.c_str() ? shape->m_name.c_str() : "",
                     boneCount, kMaxBones);
        }
        return fail(why);
    }
    if (why) return fail(why);
    if (nodeCount != boneCount && g_regLogs.Take()) {
        _MESSAGE("FO4RemixPlugin: [Skinning] shape \"%s\" count mismatch: "
                 "boneData=%u worldXf=%u nodes=%u -- using %u",
                 shape->m_name.c_str() ? shape->m_name.c_str() : "",
                 btCount, xfCount, nodeCount, boneCount);
    }

    outBoneCount = boneCount;
    e.name = shape->m_name.c_str() ? shape->m_name.c_str() : "";
    e.registeredTick = g_tickNow.load(std::memory_order_relaxed);
    const float bindDiag = e.bindDiag;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        g_entries[drawableHash] = std::move(e);
    }
    if (g_regLogs.Take()) {
        _MESSAGE("FO4RemixPlugin: [Skinning] registered hash=%016llX shape=\"%s\" bones=%u "
                 "bindExtent=%.0f", (unsigned long long)drawableHash,
                 shape->m_name.c_str() ? shape->m_name.c_str() : "", boneCount, bindDiag);
    }
    return true;
}

// [AnimSync] drift probe state (game thread): the root bone of the first
// part read this tick and its value at that read.
static uintptr_t g_probePtr   = 0;
static XfPod     g_probeXf    = {};
static bool      g_probeValid = false;

bool SkinnedMeshes::ProbeBoneDrift(float& outPosDelta) {
    outPosDelta = 0.0f;
    if (!g_probeValid || !g_probePtr) return false;
    XfPod now;
    if (!PeekBytes(g_probePtr, &now, sizeof(now)) || !BoneWorldPlausible(now)) return false;
    float d2 = 0.0f;
    for (int k = 0; k < 3; ++k) {
        const float d = now.pos[k] - g_probeXf.pos[k];
        d2 += d * d;
    }
    outPosDelta = sqrtf(d2);
    // Rotation-only change still counts as drift.
    if (outPosDelta == 0.0f && memcmp(&now, &g_probeXf, sizeof(now)) != 0) {
        outPosDelta = 1.0e-6f;
    }
    return true;
}

static std::atomic<uint64_t> g_renderCaptures{0};
static std::atomic<uint64_t> g_renderCaptureFails{0};

void SkinnedMeshes::CaptureAtRender(uint64_t drawableHash, uint64_t frame) {
    // [Skinning] RenderCaptureUnlocked (plugin CPU pass 2026-09-23): this runs
    // on the engine's render threads (up to 8 at once) for every skinned
    // shape, and used to copy all of its bones -- one guarded 64-byte read
    // per bone -- while holding the registry lock every other skinned fire
    // needs. Now the lock covers only the claim and the pointer refresh; the
    // bones are copied into a per-thread buffer outside it and swapped in
    // under the lock if nothing replaced the entry's sources meanwhile.
    if (g_config.skinnedRenderCaptureUnlocked) {
        thread_local std::vector<uintptr_t> t_ptrs;
        thread_local std::vector<XfPod>     t_bw;
        uintptr_t skinInst = 0;
        {
            std::lock_guard<std::mutex> lk(g_mx);
            auto it = g_entries.find(drawableHash);
            if (it == g_entries.end()) return;
            Entry& e = it->second;
            if (e.renderFrame == frame) return;  // shadow/other passes of the same frame
            e.renderFrame = frame;
            e.renderOk = false;
            if (!RefreshSources(drawableHash, e)) {
                g_renderCaptureFails.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            t_ptrs.assign(e.boneXfPtrs.begin(), e.boneXfPtrs.end());
            skinInst = e.skinInst;
        }
        const size_t n = t_ptrs.size();
        t_bw.resize(n);
        for (size_t i = 0; i < n; ++i) {
            if (!PeekBytes(t_ptrs[i], &t_bw[i], sizeof(XfPod)) || !BoneWorldPlausible(t_bw[i])) {
                g_renderCaptureFails.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        }
        std::lock_guard<std::mutex> lk(g_mx);
        auto it = g_entries.find(drawableHash);
        if (it == g_entries.end()) return;
        Entry& e = it->second;
        // Superseded (a later frame claimed it) or its sources were rebuilt.
        if (e.renderFrame != frame || e.skinInst != skinInst || e.boneXfPtrs.size() != n ||
            !std::equal(t_ptrs.begin(), t_ptrs.end(), e.boneXfPtrs.begin())) {
            return;
        }
        e.renderBw.swap(t_bw);  // the entry's old buffer becomes this thread's scratch
        e.renderOk = true;
        g_renderCaptures.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    std::lock_guard<std::mutex> lk(g_mx);
    auto it = g_entries.find(drawableHash);
    if (it == g_entries.end()) return;
    Entry& e = it->second;
    if (e.renderFrame == frame) return;  // shadow/other passes of the same frame
    e.renderFrame = frame;
    e.renderOk = false;
    // Same source checks as the Tick read (rebuilt skin instance, re-bound
    // pointer array), then one guarded copy per bone.
    if (!RefreshSources(drawableHash, e)) {
        g_renderCaptureFails.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const size_t n = e.boneXfPtrs.size();
    e.renderBw.resize(n);
    for (size_t i = 0; i < n; ++i) {
        if (!PeekBytes(e.boneXfPtrs[i], &e.renderBw[i], sizeof(XfPod)) ||
            !BoneWorldPlausible(e.renderBw[i])) {
            g_renderCaptureFails.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
    e.renderOk = true;
    g_renderCaptures.fetch_add(1, std::memory_order_relaxed);
}

void SkinnedMeshes::SetOwner(uint64_t drawableHash, uintptr_t owner) {
    std::lock_guard<std::mutex> lk(g_mx);
    auto it = g_entries.find(drawableHash);
    if (it == g_entries.end()) return;
    it->second.owner = owner;
    if (owner != 0) it->second.phase = OwnerPhase(owner);
}

void SkinnedMeshes::OnDrawableReleased(uint64_t drawableHash) {
    std::lock_guard<std::mutex> lk(g_mx);
    g_entries.erase(drawableHash);
}

bool SkinnedMeshes::GetRootBonePos(uint64_t drawableHash, float outPos[3]) {
    std::lock_guard<std::mutex> lk(g_mx);
    auto it = g_entries.find(drawableHash);
    if (it == g_entries.end() || it->second.boneXfPtrs.empty() ||
        !it->second.boneXfPtrs[0]) {
        return false;
    }
    XfPod root;
    if (!PeekBytes(it->second.boneXfPtrs[0], &root, sizeof(root)) ||
        !BoneWorldPlausible(root)) {
        return false;
    }
    outPos[0] = root.pos[0];
    outPos[1] = root.pos[1];
    outPos[2] = root.pos[2];
    return true;
}

bool SkinnedMeshes::HasEntry(uint64_t drawableHash) {
    std::lock_guard<std::mutex> lk(g_mx);
    return g_entries.count(drawableHash) != 0;
}

void SkinnedMeshes::Reset() {
    std::lock_guard<std::mutex> lk(g_mx);
    g_entries.clear();
}

void SkinnedMeshes::UpdateAndQueue(const std::unordered_set<uint64_t>* skipHidden,
                                   const std::unordered_set<uint64_t>* heldParts,
                                   uint32_t heldInterval,
                                   std::unordered_map<uintptr_t, uint8_t>* ownerStatus) {
    // Game thread only. Persistent build buffers: the batch circulates with
    // the renderer's queue (QueueBoneTransforms swaps it), so a steady tick
    // allocates nothing.
    static BoneSetBatch       s_batch;
    static std::vector<XfPod> s_bw;
    static uint64_t           s_tick = 0;
    // Window counters for the periodic [Skinning] tick line.
    static uint64_t s_winSent = 0, s_winUnchanged = 0, s_winThrottled = 0,
                    s_winHidden = 0, s_winTicks = 0, s_winHeld = 0, s_winFailed = 0;
    // Precision anchor evidence: sets sent anchored this window and
    // the largest |translation| of any composed bone sent (small when the
    // anchor is live, world-sized when it is not).
    static uint64_t s_winAnchored = 0;
    static float    s_winMaxT = 0.0f;
    // [SkinGuard] window counters: sets held at the last good set, and
    // sets with no good set to hold (the part is hidden).
    static uint64_t s_winGuardHeld = 0, s_winGuardHidden = 0;
    // [SkinRebind] window counter: sets not sent while bones wait to be written.
    static uint64_t s_winRebindWait = 0;
    // Sets not sent because a bone held its constructed transform.
    static uint64_t s_winUnwritten = 0;
    // Per-tick throttle verdict per owner (true = skip this tick): the first
    // part of an actor decides, the rest follow, so an actor never has some
    // parts updated and others not on the same tick.
    static std::unordered_map<uintptr_t, bool> s_ownerSkip;
    // [Skinning] BoneSource / [BoneCadence] state.
    static uint64_t s_winRenderUsed = 0, s_winLiveFallback = 0;
    static uint64_t s_cadLive[5] = {}, s_cadRender[5] = {};
    static std::vector<XfPod> s_bw2;
    // [Skinning] BoneAxisScales scratch and window counter (sets scaled).
    static std::vector<float> s_axisScales;
    static uint64_t s_winAxisScaled = 0;
    uint32_t s_cadDualLeft = 16;  // live cross-reads per tick while on the render source
    const bool renderSource = g_config.skinnedBoneSource == 1;
    const uint64_t curFrame = Diagnostics::CurrentFrameIndex();
    ++s_tick;
    g_tickNow.store(s_tick, std::memory_order_relaxed);
    s_batch.clear();
    s_ownerSkip.clear();
    g_probeValid = false;
    auto flagOwner = [&](uintptr_t owner, uint8_t f) {
        if (ownerStatus && owner != 0) (*ownerStatus)[owner] |= f;
    };

    const ThrottleView view = BuildThrottleView();
    size_t entryCount = 0;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        if (g_entries.empty()) return;
        entryCount = g_entries.size();
        // One-shot per-bone dump ([SkinDiag]) for the first big humanoid
        // skin instance: separates "subset of bones read garbage" (the
        // flattened-bone-tree layout suspicion behind the spiky humans)
        // from "weights wrong" -- garbage bones show non-orthonormal
        // rotations (rotDet far from 1) or off-actor translations, and the
        // nodeNull flag says whether they correlate with node-less bones.
        static std::atomic<int> s_boneDump{0};

        for (auto it = g_entries.begin(); it != g_entries.end();) {
            Entry& e = it->second;
            // Hidden/stale drawables: the renderer skips their draw, so
            // reading + composing their whole skeleton every Tick is pure
            // waste. Keep the entry (and its fault counter) untouched.
            if (skipHidden && skipHidden->count(it->first)) {
                ++s_winHidden;
                ++it;
                continue;
            }
            bool ok = RefreshSources(it->first, e);
            const uint32_t n = (uint32_t)e.boneXfPtrs.size();

            // Throttles. Never before the first set (the draw is held until
            // one lands), and never for the 1st-person owner (synthetic-space
            // bones: the distance test would always read "far").
            if (ok && e.lastSentTick != 0 && n > 0 && e.owner != kViewModelOwner) {
                bool skip = false;
                bool held = false;
                // Residency-held actors (engine not drawing them): every
                // heldInterval ticks, phased by owner.
                if (heldParts && heldInterval > 1 && heldParts->count(it->first) &&
                    ((s_tick + e.phase) % heldInterval) != 0) {
                    skip = true;
                    held = true;
                } else if (view.active) {
                    auto vIt = e.owner != 0 ? s_ownerSkip.find(e.owner) : s_ownerSkip.end();
                    if (vIt != s_ownerSkip.end()) {
                        skip = vIt->second;
                    } else {
                        // Distance/visibility throttle from this part's root.
                        XfPod root;
                        if (PeekBytes(e.boneXfPtrs[0], &root, sizeof(root)) &&
                            BoneWorldPlausible(root)) {
                            const uint32_t interval = ThrottleInterval(view, root.pos);
                            skip = interval > 1 && ((s_tick + e.phase) % interval) != 0;
                        }
                        if (e.owner != 0) s_ownerSkip.emplace(e.owner, skip);
                    }
                }
                if (skip) {
                    if (held) ++s_winHeld; else ++s_winThrottled;
                    flagOwner(e.owner, kOwnerSkipped);
                    ++it;
                    continue;
                }
            }

            const bool dumpThis = ok &&
                n > 40 && s_boneDump.load(std::memory_order_relaxed) == 0 &&
                s_boneDump.exchange(1, std::memory_order_relaxed) == 0;
            if (dumpThis) {
                _MESSAGE("FO4RemixPlugin: [SkinDiag] ==== hash=%016llX bones=%u ====",
                         (unsigned long long)it->first, n);
            }
            // Bone source ([Skinning] BoneSource). 1: the snapshot taken when
            // the engine built this shape's render passes for the frame just
            // rendered (CaptureAtRender) -- the pose the game itself drew.
            // Falls back to the live read when the shape was not rendered
            // since the last Present (culled / off screen).
            const bool renderFresh = ok && e.renderOk && e.renderFrame != UINT64_MAX &&
                e.renderFrame + 1 >= curFrame && e.renderBw.size() == n;
            bool usedRender = false;
            if (ok && renderSource && renderFresh && !dumpThis) {
                s_bw.assign(e.renderBw.begin(), e.renderBw.end());
                usedRender = true;
                ++s_winRenderUsed;
            } else if (ok && renderSource) {
                ++s_winLiveFallback;
            }
            if (ok && !usedRender) {
                s_bw.resize(n);
                for (uint32_t i = 0; i < n; ++i) {
                    XfPod& bw = s_bw[i];
                    if (!PeekBytes(e.boneXfPtrs[i], &bw, sizeof(bw)) ||
                        !BoneWorldPlausible(bw)) {
                        if (dumpThis) {
                            _MESSAGE("FO4RemixPlugin: [SkinDiag] bone %3u nodeNull=%u "
                                     "ptr=%p READ-FAIL/IMPLAUSIBLE", i,
                                     (unsigned)e.nodeNull[i], (void*)e.boneXfPtrs[i]);
                            continue;  // keep dumping the rest of the skeleton
                        }
                        ok = false;
                        break;
                    }
                    if (dumpThis) {
                        const float det =
                            bw.rot[0][0] * (bw.rot[1][1] * bw.rot[2][2] - bw.rot[1][2] * bw.rot[2][1])
                          - bw.rot[0][1] * (bw.rot[1][0] * bw.rot[2][2] - bw.rot[1][2] * bw.rot[2][0])
                          + bw.rot[0][2] * (bw.rot[1][0] * bw.rot[2][1] - bw.rot[1][1] * bw.rot[2][0]);
                        _MESSAGE("FO4RemixPlugin: [SkinDiag] bone %3u nodeNull=%u ptr=%p "
                                 "pos=(%.1f,%.1f,%.1f) scale=%.3f rotDet=%.4f",
                                 i, (unsigned)e.nodeNull[i], (void*)e.boneXfPtrs[i],
                                 bw.pos[0], bw.pos[1], bw.pos[2], bw.scale, det);
                    }
                }
            }
            if (dumpThis) {
                // Dump frame: don't let a mid-dump fault skew the fault
                // counter or drop the entry; resume normal operation next
                // Tick.
                ++it;
                continue;
            }
            if (!ok) {
                // This part keeps last tick's bones: its owner's rigid
                // attachments must hold too (rigid sync reads the flag).
                flagOwner(e.owner, kOwnerFailed);
                ++s_winFailed;
                // Transient mid-update state is normal; a persistently
                // faulting entry means the skeleton is gone -- drop it (the
                // drawable keeps its last queued pose until released).
                if (++e.faults >= kMaxFaultsBeforeDrop) {
                    if (g_dropLogs.Take()) {
                        _MESSAGE("FO4RemixPlugin: [Skinning] dropping hash=%016llX "
                                 "after %u consecutive bone-read faults",
                                 (unsigned long long)it->first, e.faults);
                    }
                    it = g_entries.erase(it);
                    continue;
                }
                ++it;
                continue;
            }
            e.faults = 0;

            // [SkinRebind] readiness: bones bound to new world transforms
            // (registration, re-bind, rebuilt skin instance) are used once
            // the engine has written them in the shape's scene graph. Until
            // then the part keeps its last set; a part without one stays
            // held by the renderer. The root test applies to re-bound bones
            // read live; a set from the render snapshot is the pose the
            // engine drew the shape with, and a shape registers on the
            // engine's draw of it. The 1st-person owner is exempt like the
            // guard below.
            if (e.waitCount != 0 && g_config.skinnedRebindWait && e.owner != kViewModelOwner) {
                const uintptr_t shapeTop =
                    (usedRender || e.rebindTick == 0) ? 0 : TopAncestor(e.shapeAddr);
                uint32_t unwritten = 0, detached = 0, firstBone = UINT32_MAX;
                for (uint32_t i = 0; i < n; ++i) {
                    if (!e.waitReady[i]) continue;
                    bool det = false;
                    if (BoneReady(s_bw[i], e.boneNodes[i], shapeTop, &det)) {
                        e.waitReady[i] = 0;
                        --e.waitCount;
                        continue;
                    }
                    if (det) ++detached; else ++unwritten;
                    if (firstBone == UINT32_MAX) firstBone = i;
                }
                if (e.waitCount != 0) {
                    if (e.waitTicks == 0 && g_rebindLogs.Take()) {
                        const XfPod& fb = s_bw[firstBone];
                        _MESSAGE("FO4RemixPlugin: [SkinRebind] waiting hash=%016llX shape=\"%s\" "
                                 "(%s, %s): %u/%u bones not written yet, %u under another root; "
                                 "bone %u at (%.0f,%.0f,%.0f)",
                                 (unsigned long long)it->first, e.name.c_str(),
                                 usedRender ? "render" : "live",
                                 e.rebindTick ? "re-bound" : "registered",
                                 unwritten, n, detached, firstBone, fb.pos[0], fb.pos[1], fb.pos[2]);
                    }
                    ++e.waitTicks;
                    ++s_winRebindWait;
                    flagOwner(e.owner, kOwnerFailed);
                    ++it;
                    continue;
                }
                if (e.waitTicks != 0 && g_rebindLogs.Take()) {
                    _MESSAGE("FO4RemixPlugin: [SkinRebind] ready hash=%016llX shape=\"%s\" after "
                             "%llu ticks", (unsigned long long)it->first, e.name.c_str(),
                             (unsigned long long)e.waitTicks);
                }
                e.waitTicks = 0;
            }

            // A bone holding the transform a node is constructed with has not
            // been written by the engine, at any time and not only after a
            // bind change: an actor's head nodes are reset in place (same
            // pointers, so no re-bind) while the head re-attaches, and a set
            // with some bones at the world origin and the rest on the actor
            // draws the part as a sheet between the two. Such a set is not
            // sent; the part keeps its last set, or stays held without one.
            // Shapes near the origin skip the test (a bone there can be real),
            // and so does the 1st-person owner (synthetic-space bones).
            if (g_config.skinnedRebindWait && e.owner != kViewModelOwner) {
                float sp[3];
                if (ReadShapeWorldPos(e.shapeAddr, sp) && Len3(sp) > 4.0f * kGuardOriginRadius) {
                    uint32_t unwritten = 0, firstBone = UINT32_MAX;
                    for (uint32_t i = 0; i < n; ++i) {
                        if (!IsUnwrittenXf(s_bw[i])) continue;
                        ++unwritten;
                        if (firstBone == UINT32_MAX) firstBone = i;
                    }
                    if (unwritten != 0) {
                        if (!e.unwrittenNoted && g_rebindLogs.Take()) {
                            _MESSAGE("FO4RemixPlugin: [SkinRebind] unwritten hash=%016llX "
                                     "shape=\"%s\" owner=%p (%s): %u/%u bones at their "
                                     "constructed transform, first bone %u; shape at "
                                     "(%.0f,%.0f,%.0f); set not sent",
                                     (unsigned long long)it->first, e.name.c_str(),
                                     (void*)e.owner, usedRender ? "render" : "live",
                                     unwritten, n, firstBone, sp[0], sp[1], sp[2]);
                        }
                        e.unwrittenNoted = true;
                        ++s_winUnwritten;
                        flagOwner(e.owner, kOwnerFailed);
                        ++it;
                        continue;
                    }
                }
            }
            e.unwrittenNoted = false;

            // [Skinning] BoneGuard: a torn set (see EvaluateBoneGuard) is not
            // sent. The part keeps its last good set, or is hidden (empty
            // set, the renderer holds the draw) when it has none, and
            // recovers on the first set that passes. The 1st-person owner is
            // exempt: its bones live in the synthetic 1P space.
            const bool guardOn = g_config.skinnedBoneGuard && e.owner != kViewModelOwner;
            if (guardOn) {
                float shapePos[3];
                const bool shapeOk = ReadShapeWorldPos(e.shapeAddr, shapePos);
                const GuardVerdict gv = EvaluateBoneGuard(
                    e, s_bw.data(), n, shapeOk ? shapePos : nullptr,
                    g_config.skinnedBoneGuardFactor, e.owner != 0);
                const float* sp = shapeOk ? shapePos : gv.median;
                const XfPod& gb = s_bw[gv.bone];
                if (gv.fire) {
                    const bool hold = e.lastSentTick != 0 && e.lastSetGood;
                    if (!e.guardActive && g_guardLogs.Take()) {
                        _MESSAGE("FO4RemixPlugin: [SkinGuard] %s hash=%016llX shape=\"%s\" "
                                 "bones=%u: %s; bone %u at (%.0f,%.0f,%.0f), bone median "
                                 "(%.0f,%.0f,%.0f), shape at (%.0f,%.0f,%.0f)%s, spread=%.0f "
                                 "reach=%.0f bindExtent=%.0f (%s; %s %llu ticks ago, %u bones)",
                                 hold ? "holding last good bones" : "hiding (no good bones yet)",
                                 (unsigned long long)it->first, e.name.c_str(), n, gv.why,
                                 gv.bone, gb.pos[0], gb.pos[1], gb.pos[2],
                                 gv.median[0], gv.median[1], gv.median[2],
                                 sp[0], sp[1], sp[2], shapeOk ? "" : " (unread)",
                                 gv.spread, gv.reach, e.bindDiag,
                                 usedRender ? "render" : "live",
                                 e.rebindTick ? "last re-bind" : "registered",
                                 (unsigned long long)(s_tick - (e.rebindTick ? e.rebindTick : e.registeredTick)),
                                 e.rebindChanged);
                    }
                    e.guardActive = true;
                    ++e.guardTicks;
                    flagOwner(e.owner, kOwnerFailed);
                    if (hold) {
                        ++s_winGuardHeld;
                    } else {
                        ++s_winGuardHidden;
                        if (!e.guardHidden) {
                            s_batch.items.push_back({ it->first,
                                                      (uint32_t)s_batch.mats.size(), 0u,
                                                      { 0.0f, 0.0f, 0.0f } });
                            e.guardHidden = true;
                            e.lastSetGood = false;
                            e.lastInputHash = 0;  // re-send once the bones recover
                        }
                    }
                    ++it;
                    continue;
                }
                if (e.guardActive) {
                    if (g_guardLogs.Take()) {
                        _MESSAGE("FO4RemixPlugin: [SkinGuard] recovered hash=%016llX "
                                 "shape=\"%s\" after %llu ticks (spread=%.0f reach=%.0f)",
                                 (unsigned long long)it->first, e.name.c_str(),
                                 (unsigned long long)e.guardTicks, gv.spread, gv.reach);
                    }
                    e.guardActive = false;
                    e.guardTicks = 0;
                } else if (gv.note && !e.guardNoted) {
                    e.guardNoted = true;
                    if (g_guardLogs.Take()) {
                        _MESSAGE("FO4RemixPlugin: [SkinGuard] note hash=%016llX shape=\"%s\" "
                                 "bones=%u owner=%p: %s; bone %u at (%.0f,%.0f,%.0f), bone "
                                 "median (%.0f,%.0f,%.0f), shape at (%.0f,%.0f,%.0f), "
                                 "spread=%.0f reach=%.0f",
                                 (unsigned long long)it->first, e.name.c_str(), n,
                                 (void*)e.owner, gv.why, gv.bone,
                                 gb.pos[0], gb.pos[1], gb.pos[2],
                                 gv.median[0], gv.median[1], gv.median[2],
                                 sp[0], sp[1], sp[2], gv.spread, gv.reach);
                    }
                }
            }

            // Body weight (see ReadAxisScales): folded in after the checks
            // above, which look for the engine's raw transforms, and before
            // the hash, so a weight change re-sends an unmoving set.
            const XfPod rootRaw = n ? s_bw[0] : XfPod{};
            if (g_config.skinnedBoneAxisScales) {
                const uint32_t scaled = ReadAxisScales(e.skinInst, n, s_axisScales);
                if (scaled != 0) {
                    FoldAxisScales(s_bw.data(), s_axisScales.data(), n);
                    ++s_winAxisScaled;
                    if (!e.axisNoted && g_axisLogs.Take()) {
                        _MESSAGE("FO4RemixPlugin: [BoneScale] hash=%016llX shape=\"%s\" "
                                 "%u/%u bones carry body-weight axis scales",
                                 (unsigned long long)it->first, e.name.c_str(), scaled, n);
                    }
                    e.axisNoted = true;
                }
            }

            // Nothing moved since the last set (corpses, idle furniture
            // users, power-armor frames): skip the compose and the send.
            // The runtime would have hashed the identical set and skipped
            // the re-skin anyway; this saves both threads the copy.
            const uint64_t inputHash = HashBoneInputs(s_bw.data(), n);

            // [BoneCadence]: how many ticks in a row each source reads
            // unchanged between changes. A smoothly animating actor changes
            // every tick (run 0); a source that only advances on some
            // Presents shows runs of 1+ -- the stop-motion signature.
            {
                uint64_t liveHash = 0, renderHash = 0;
                if (!usedRender) {
                    liveHash = inputHash;
                } else if (s_cadDualLeft > 0) {
                    --s_cadDualLeft;
                    s_bw2.resize(n);
                    bool liveOk = true;
                    for (uint32_t i = 0; i < n && liveOk; ++i) {
                        liveOk = PeekBytes(e.boneXfPtrs[i], &s_bw2[i], sizeof(XfPod)) &&
                                 BoneWorldPlausible(s_bw2[i]);
                    }
                    if (liveOk) liveHash = HashBoneInputs(s_bw2.data(), n);
                }
                if (renderFresh) {
                    renderHash = usedRender ? inputHash : HashBoneInputs(e.renderBw.data(), n);
                }
                auto cadence = [](uint64_t h, uint64_t& last, uint32_t& run, uint64_t* hist) {
                    if (h == 0) return;
                    if (last == 0) { last = h; run = 0; return; }
                    if (h != last) {
                        ++hist[run < 4 ? run : 4];
                        run = 0;
                        last = h;
                    } else {
                        ++run;
                    }
                };
                cadence(liveHash, e.cadLiveHash, e.cadLiveRun, s_cadLive);
                cadence(renderHash, e.cadRenderHash, e.cadRenderRun, s_cadRender);
            }

            if (e.lastSentTick != 0 && inputHash == e.lastInputHash &&
                s_tick - e.lastSentTick < kResendUnchangedTicks) {
                ++s_winUnchanged;
                flagOwner(e.owner, kOwnerUnchanged);
                ++it;
                continue;
            }

            const uint32_t offset = (uint32_t)s_batch.mats.size();
            s_batch.mats.resize((size_t)offset + n);
            remixapi_Transform* mats = s_batch.mats.data() + offset;
            // Compose relative to an anchor near the root bone; the renderer
            // adds it back in the instance transform (applied once per
            // instance, like static geometry) instead of the runtime's fp32
            // skinning rounding every vertex at world magnitude.
            UpdateAnchor(e, s_bw[0].pos);
            for (uint32_t i = 0; i < n; ++i) {
                ComposeBoneTransform(e.invBinds[i], s_bw[i], e.anchor, mats[i]);
                for (int r = 0; r < 3; ++r) {
                    const float t = std::fabs(mats[i].matrix[r][3]);
                    if (t > s_winMaxT) s_winMaxT = t;
                }
            }
            if (e.anchorValid) ++s_winAnchored;
            s_batch.items.push_back({ it->first, offset, n,
                                      { e.anchor[0], e.anchor[1], e.anchor[2] } });
            e.lastInputHash = inputHash;
            e.lastSentTick  = s_tick;
            e.lastSetGood   = guardOn;
            e.guardHidden   = false;
            ++s_winSent;
            flagOwner(e.owner, kOwnerSent);
            // Drift probe: a part that is moving (its set changed), so a
            // concurrent engine update would show up as motion.
            if (!g_probeValid) {
                g_probePtr   = e.boneXfPtrs[0];
                g_probeXf    = rootRaw;  // compared with live reads (unscaled)
                g_probeValid = true;
            }
            ++it;
        }
    }
    if (!s_batch.empty()) {
        RemixRenderer::QueueBoneTransforms(s_batch);
    }

    // Per-tick averages over a ~30 s window: how much of the skeleton work
    // the unchanged-skip and the throttle take off. Sent is what reaches
    // the runtime (each one a re-skin + BLAS refit there).
    if (++s_winTicks >= 1800) {
        _MESSAGE("FO4RemixPlugin: [Skinning] per tick over %llu: entries=%zu sent=%.1f "
                 "unchanged=%.1f throttled=%.1f heldSkip=%.1f hidden=%.1f readFail=%.2f "
                 "guardHeld=%.2f guardHidden=%.2f rebindWait=%.2f unwrittenWait=%.2f "
                 "weightScaled=%.1f",
                 (unsigned long long)s_winTicks, entryCount,
                 (double)s_winSent / s_winTicks, (double)s_winUnchanged / s_winTicks,
                 (double)s_winThrottled / s_winTicks, (double)s_winHeld / s_winTicks,
                 (double)s_winHidden / s_winTicks, (double)s_winFailed / s_winTicks,
                 (double)s_winGuardHeld / s_winTicks, (double)s_winGuardHidden / s_winTicks,
                 (double)s_winRebindWait / s_winTicks, (double)s_winUnwritten / s_winTicks,
                 (double)s_winAxisScaled / s_winTicks);
        s_winGuardHeld = s_winGuardHidden = s_winRebindWait = s_winUnwritten = 0;
        s_winAxisScaled = 0;
        _MESSAGE("FO4RemixPlugin: [SkinPrecision] anchoredSets=%llu maxBoneT=%.1f (window)",
                 (unsigned long long)s_winAnchored, s_winMaxT);
        s_winAnchored = 0;
        s_winMaxT = 0.0f;
        _MESSAGE("FO4RemixPlugin: [BoneCadence] BoneSource=%u renderUsed=%.1f liveFallback=%.1f "
                 "per tick, renderCaptures=%llu captureFails=%llu | unchanged-run lengths "
                 "between changes (0 = moved every tick): live 0=%llu 1=%llu 2=%llu 3=%llu 4+=%llu "
                 "| render 0=%llu 1=%llu 2=%llu 3=%llu 4+=%llu",
                 g_config.skinnedBoneSource,
                 (double)s_winRenderUsed / s_winTicks, (double)s_winLiveFallback / s_winTicks,
                 (unsigned long long)g_renderCaptures.exchange(0, std::memory_order_relaxed),
                 (unsigned long long)g_renderCaptureFails.exchange(0, std::memory_order_relaxed),
                 (unsigned long long)s_cadLive[0], (unsigned long long)s_cadLive[1],
                 (unsigned long long)s_cadLive[2], (unsigned long long)s_cadLive[3],
                 (unsigned long long)s_cadLive[4],
                 (unsigned long long)s_cadRender[0], (unsigned long long)s_cadRender[1],
                 (unsigned long long)s_cadRender[2], (unsigned long long)s_cadRender[3],
                 (unsigned long long)s_cadRender[4]);
        for (auto& v : s_cadLive) v = 0;
        for (auto& v : s_cadRender) v = 0;
        s_winRenderUsed = s_winLiveFallback = 0;
        s_winSent = s_winUnchanged = s_winThrottled = s_winHidden = s_winTicks = 0;
        s_winHeld = s_winFailed = 0;
    }
}
