// [Diagnostics] AlphaCensus -- see alpha_census.h for the purpose and flow.
//
// What "the texture" means here: the alpha the runtime tests, i.e. the
// diffuse as the plugin uploads it for an alpha-tested mesh. That is the
// authored alpha for every format except BC1. A BC1 texture with transparent
// texels keeps its 1-bit alpha; one without samples alpha = 1, except on LOD
// geometry, whose alpha the plugin synthesizes as max(R,G,B)
// (DiffuseAlphaFromLuminance).
//
// Texel source: one staging readback of the finest resident mip whose longer
// side is <= kMaxReadDim. The game's lower mips are box-averaged and hide
// small holes, so they are never used; instead the read mip is reduced to an
// analysis grid of <= kGridMaxDim on the longer side keeping the MIN and MAX
// alpha of every cell. A texel-exact alpha histogram of the read mip gives
// the failing-texel percentage for any (ref, op).
//
// Threads: Capture/Commit (resolver) and Tick run on the hkPresent thread
// that owns the immediate-context readbacks. Everything else -- decode,
// reduction, triangle tests, statistics, the log blocks -- runs on one
// below-normal worker that owns its state outright.

#include "alpha_census.h"

#include "bs_extraction.h"
#include "camera.h"
#include "config.h"
#include "bcdec_bc7.h"  // vendored BC7 block decoder (bcdec, MIT/Unlicense)

#include "f4se/PluginAPI.h"     // _MESSAGE
#include "f4se/NiTextures.h"    // NiTexture / BSRenderData
#include "f4se/NiObjects.h"     // NiObjectNET (property name = material path)
#include "f4se/NiProperties.h"  // NiProperty
#include "f4se/BSGeometry.h"    // BSGeometry (ExtractAlphaState)

#include <d3d11.h>
#include <shlobj.h>   // SHGetKnownFolderPath (CSV location)
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace AlphaCensus {
namespace {

constexpr uint32_t kMaxReadDim      = 2048;  // finest mip read back, longer side
constexpr uint32_t kGridMaxDim      = 256;   // analysis grid, longer side
constexpr uint32_t kIssuePerTick    = 2;     // new staging copies per Tick
constexpr uint32_t kMapsPerTick     = 2;     // finished copies mapped per Tick
constexpr uint32_t kMaxInFlight     = 8;
constexpr uint32_t kPollTTL         = 600;   // polls before a copy is abandoned
constexpr uint64_t kLogPeriodFrames = 600;
constexpr size_t   kMaxBacklogBytes = 384ull << 20;  // worker queue + parked meshes
constexpr int      kTopRows         = 30;
constexpr size_t   kShapeExamples   = 3;

// ---------------------------------------------------------------------------
// Formats
// ---------------------------------------------------------------------------
enum class Fmt : uint8_t { None, RGBA8, BGRA8, BGRX8, BC1, BC2, BC3, BC7 };

Fmt Classify(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: case DXGI_FORMAT_R8G8B8A8_UINT:
        return Fmt::RGBA8;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return Fmt::BGRA8;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS: case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        return Fmt::BGRX8;
    case DXGI_FORMAT_BC1_TYPELESS: case DXGI_FORMAT_BC1_UNORM: case DXGI_FORMAT_BC1_UNORM_SRGB:
        return Fmt::BC1;
    case DXGI_FORMAT_BC2_TYPELESS: case DXGI_FORMAT_BC2_UNORM: case DXGI_FORMAT_BC2_UNORM_SRGB:
        return Fmt::BC2;
    case DXGI_FORMAT_BC3_TYPELESS: case DXGI_FORMAT_BC3_UNORM: case DXGI_FORMAT_BC3_UNORM_SRGB:
        return Fmt::BC3;
    case DXGI_FORMAT_BC7_TYPELESS: case DXGI_FORMAT_BC7_UNORM: case DXGI_FORMAT_BC7_UNORM_SRGB:
        return Fmt::BC7;
    default:
        return Fmt::None;
    }
}

bool IsBC(Fmt f) { return f == Fmt::BC1 || f == Fmt::BC2 || f == Fmt::BC3 || f == Fmt::BC7; }
uint32_t BlockBytes(Fmt f) { return f == Fmt::BC1 ? 8u : 16u; }

const char* FmtName(Fmt f) {
    switch (f) {
    case Fmt::RGBA8: return "RGBA8";
    case Fmt::BGRA8: return "BGRA8";
    case Fmt::BGRX8: return "BGRX8";
    case Fmt::BC1:   return "BC1";
    case Fmt::BC2:   return "BC2";
    case Fmt::BC3:   return "BC3";
    case Fmt::BC7:   return "BC7";
    default:         return "?";
    }
}

// ---------------------------------------------------------------------------
// Alpha test (VkCompareOp; pass = alpha OP ref, both on the 0..255 scale)
// ---------------------------------------------------------------------------
// True when ANY alpha in [lo, hi] fails the test.
bool RangeFails(int lo, int hi, int ref, int op) {
    switch (op) {
    case 0: return true;                          // NEVER
    case 1: return hi >= ref;                     // LESS
    case 2: return !(lo == ref && hi == ref);     // EQUAL
    case 3: return hi > ref;                      // LESS_OR_EQUAL
    case 4: return lo <= ref;                     // GREATER (FO4's test)
    case 5: return lo <= ref && ref <= hi;        // NOT_EQUAL
    case 6: return lo < ref;                      // GREATER_OR_EQUAL
    default: return false;                        // ALWAYS
    }
}

const char* OpName(int op) {
    static const char* const kNames[] = { "Never", "Less", "Equal", "LessEqual",
                                          "Greater", "NotEqual", "GreaterEqual", "Always" };
    return (op >= 0 && op < 8) ? kNames[op] : "?";
}

// ---------------------------------------------------------------------------
// Block decode to an alpha plane
// ---------------------------------------------------------------------------
// BC1 as the plugin uploads it for alpha-tested meshes: the 1-bit alpha when
// the texture is a cutout, otherwise alpha = max(R,G,B) of the decoded colour
// with `lumAlpha` and 255 without it (index 3 of a 3-colour block is
// transparent black either way).
// Same quantization as bs_extraction's DecodeBC1ColorBlock.
void DecodeBC1Alpha(const uint8_t* b, bool cutout, bool lumAlpha, uint8_t out[16]) {
    const uint16_t c0 = (uint16_t)(b[0] | (b[1] << 8));
    const uint16_t c1 = (uint16_t)(b[2] | (b[3] << 8));
    int col[4][3];
    col[0][0] = ((c0 >> 11) & 0x1F) * 255 / 31;
    col[0][1] = ((c0 >> 5) & 0x3F) * 255 / 63;
    col[0][2] = (c0 & 0x1F) * 255 / 31;
    col[1][0] = ((c1 >> 11) & 0x1F) * 255 / 31;
    col[1][1] = ((c1 >> 5) & 0x3F) * 255 / 63;
    col[1][2] = (c1 & 0x1F) * 255 / 31;
    for (int i = 0; i < 3; ++i) {
        if (c0 > c1) {
            col[2][i] = (2 * col[0][i] + col[1][i] + 1) / 3;
            col[3][i] = (col[0][i] + 2 * col[1][i] + 1) / 3;
        } else {
            col[2][i] = (col[0][i] + col[1][i]) / 2;
            col[3][i] = 0;
        }
    }
    uint8_t lum[4];
    for (int k = 0; k < 4; ++k)
        lum[k] = (cutout || !lumAlpha) ? 255 : (uint8_t)(std::max)(col[k][0], (std::max)(col[k][1], col[k][2]));
    if (c0 <= c1) lum[3] = 0;
    uint32_t idx = (uint32_t)b[4] | ((uint32_t)b[5] << 8) | ((uint32_t)b[6] << 16) |
                   ((uint32_t)b[7] << 24);
    for (int i = 0; i < 16; ++i) {
        out[i] = lum[idx & 3];
        idx >>= 2;
    }
}

void DecodeBC2Alpha(const uint8_t* b, uint8_t out[16]) {
    for (int y = 0; y < 4; ++y) {
        const uint8_t lo = b[y * 2], hi = b[y * 2 + 1];
        out[y * 4 + 0] = (uint8_t)((lo & 0x0F) * 17);
        out[y * 4 + 1] = (uint8_t)((lo >> 4) * 17);
        out[y * 4 + 2] = (uint8_t)((hi & 0x0F) * 17);
        out[y * 4 + 3] = (uint8_t)((hi >> 4) * 17);
    }
}

// BC3 / BC4-style interpolated alpha block (same palette as bs_extraction).
void DecodeBC3Alpha(const uint8_t* b, uint8_t out[16]) {
    const uint8_t a0 = b[0], a1 = b[1];
    uint8_t pal[8];
    pal[0] = a0;
    pal[1] = a1;
    if (a0 > a1) {
        for (int i = 1; i <= 6; ++i) pal[i + 1] = (uint8_t)(((7 - i) * a0 + i * a1 + 3) / 7);
    } else {
        for (int i = 1; i <= 4; ++i) pal[i + 1] = (uint8_t)(((5 - i) * a0 + i * a1 + 2) / 5);
        pal[6] = 0;
        pal[7] = 255;
    }
    uint64_t bits = 0;
    for (int i = 2; i < 8; ++i) bits |= (uint64_t)b[i] << ((i - 2) * 8);
    for (int i = 0; i < 16; ++i) {
        out[i] = pal[bits & 7];
        bits >>= 3;
    }
}

void DecodeBC7Alpha(const uint8_t* b, uint8_t out[16]) {
    uint8_t rgba[16 * 4];
    bcdec_bc7(b, rgba, 16);
    for (int i = 0; i < 16; ++i) out[i] = rgba[i * 4 + 3];
}

bool DecodeAlpha(Fmt fmt, bool lumAlpha, uint32_t w, uint32_t h, const std::vector<uint8_t>& src,
                 std::vector<uint8_t>& a) {
    a.assign((size_t)w * h, 255);
    if (!IsBC(fmt)) {
        const size_t need = (size_t)w * h * 4;
        if (src.size() < need) return false;
        if (fmt == Fmt::BGRX8) return true;  // no alpha channel: sampled as 1
        for (size_t i = 0, n = (size_t)w * h; i < n; ++i) a[i] = src[i * 4 + 3];
        return true;
    }
    const uint32_t bw = (w + 3) / 4, bh = (h + 3) / 4, bb = BlockBytes(fmt);
    if (src.size() < (size_t)bw * bh * bb) return false;
    const bool bc1Cutout = fmt == Fmt::BC1 && Bc1HasTransparentTexels(src.data(), (size_t)bw * bh * bb);
    uint8_t blk[16];
    for (uint32_t by = 0; by < bh; ++by) {
        for (uint32_t bx = 0; bx < bw; ++bx) {
            const uint8_t* p = src.data() + ((size_t)by * bw + bx) * bb;
            switch (fmt) {
            case Fmt::BC1: DecodeBC1Alpha(p, bc1Cutout, lumAlpha, blk); break;
            case Fmt::BC2: DecodeBC2Alpha(p, blk); break;   // alpha in bytes 0..7
            case Fmt::BC3: DecodeBC3Alpha(p, blk); break;   // alpha block first
            case Fmt::BC7: DecodeBC7Alpha(p, blk); break;
            default: return false;
            }
            for (uint32_t y = 0; y < 4; ++y) {
                const uint32_t py = by * 4 + y;
                if (py >= h) break;
                for (uint32_t x = 0; x < 4; ++x) {
                    const uint32_t px = bx * 4 + x;
                    if (px >= w) break;
                    a[(size_t)py * w + px] = blk[y * 4 + x];
                }
            }
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
// Analysed texture: min/max alpha grid + exact histogram of the read mip
// ---------------------------------------------------------------------------
struct TexMask {
    Fmt      fmt = Fmt::None;
    uint32_t srcW = 0, srcH = 0;    // resource mip 0
    uint32_t readW = 0, readH = 0;  // mip read back
    uint32_t gw = 0, gh = 0;        // grid
    uint32_t s = 1;                 // read texels per grid cell, per axis
    std::vector<uint8_t> mn, mx;    // per cell
    uint64_t hist[256] = {};
    uint64_t texels = 0;
};

std::shared_ptr<TexMask> BuildMask(Fmt fmt, bool lumAlpha, uint32_t w, uint32_t h, uint32_t srcW, uint32_t srcH,
                                   const std::vector<uint8_t>& bytes) {
    std::vector<uint8_t> a;
    if (!DecodeAlpha(fmt, lumAlpha, w, h, bytes, a)) return nullptr;
    auto m = std::make_shared<TexMask>();
    m->fmt = fmt;
    m->srcW = srcW; m->srcH = srcH;
    m->readW = w;   m->readH = h;
    uint32_t s = 1;
    while ((std::max)(w, h) / s > kGridMaxDim) s *= 2;
    m->s = s;
    m->gw = (w + s - 1) / s;
    m->gh = (h + s - 1) / s;
    m->mn.assign((size_t)m->gw * m->gh, 255);
    m->mx.assign((size_t)m->gw * m->gh, 0);
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t* row = a.data() + (size_t)y * w;
        uint8_t* mnRow = m->mn.data() + (size_t)(y / s) * m->gw;
        uint8_t* mxRow = m->mx.data() + (size_t)(y / s) * m->gw;
        for (uint32_t x = 0; x < w; ++x) {
            const uint8_t v = row[x];
            ++m->hist[v];
            uint8_t& lo = mnRow[x / s];
            uint8_t& hi = mxRow[x / s];
            if (v < lo) lo = v;
            if (v > hi) hi = v;
        }
    }
    m->texels = (uint64_t)w * h;
    return m;
}

// ---------------------------------------------------------------------------
// Worker queue
// ---------------------------------------------------------------------------
std::mutex                        g_qMx;
std::condition_variable           g_qCv;
std::deque<std::function<void()>> g_q;
std::thread&                      g_thread = *new std::thread;  // never destroyed, see g_texConvWorkers
bool                              g_stop = false;  // guarded by g_qMx
std::atomic<size_t>               g_backlogBytes{0};

void WorkerMain() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    for (;;) {
        std::function<void()> job;
        {
            std::unique_lock<std::mutex> lk(g_qMx);
            g_qCv.wait(lk, [] { return g_stop || !g_q.empty(); });
            if (g_stop) return;
            job = std::move(g_q.front());
            g_q.pop_front();
        }
        try {
            job();
        } catch (...) {
            static std::atomic<int> sErr{0};
            if (sErr.fetch_add(1, std::memory_order_relaxed) < 8)
                _MESSAGE("FO4RemixPlugin: [AlphaCensus] worker job threw; dropped");
        }
    }
}

void Post(std::function<void()> job) {
    {
        std::lock_guard<std::mutex> lk(g_qMx);
        if (!g_thread.joinable()) {
            g_stop = false;
            g_thread = std::thread(WorkerMain);
        }
        g_q.push_back(std::move(job));
    }
    g_qCv.notify_one();
}

// ---------------------------------------------------------------------------
// Worker-owned statistics (touched only by jobs on the worker thread)
// ---------------------------------------------------------------------------
enum TexStatus : uint8_t { kTexPending = 0, kTexReady, kTexUnsupported, kTexFailed };

struct MatStats {
    std::string tex;
    uint64_t    texKey = 0;
    std::vector<std::string> shapes;
    uint8_t  ref = 0, op = 7;
    uint32_t meshes = 0;
    // Weighted (x instances) and unique triangle counts.
    uint64_t triW = 0, solidW = 0, triU = 0, solidU = 0;
    uint64_t unanalysedW = 0, unanalysedU = 0;   // texture unsupported / failed
    // Fail grid at vertex alpha 255, built on first analysis.
    bool     gridReady = false;
    std::vector<uint8_t> fail;
    bool     anyFailCell = false;
    double   failPct = 0.0;
    bool     neverFails = false;
};

struct ParkedMesh {
    Sample             s;
    std::vector<Range> ranges;
    size_t             bytes = 0;
};

// ---- Material catalogue ----
// One note per counted drawable, built on the game thread (flags and the
// sent-state verdict are cheap scalar reads) and merged into a row here.
struct CatNote {
    uint64_t    key = 0;
    std::string shaderClass, matType, matPath, diffuse, normal, shape, variant;
    uint64_t    propFlags = 0;
    // FO4 side
    bool     fo4Test = false;  uint8_t fo4Ref = 0, fo4Op = 7;
    bool     fo4Blend = false; uint32_t fo4Src = 0, fo4Dst = 0;
    bool     decal = false, dynDecal = false, twoSided = false, vtxColors = false, vtxAlpha = false;
    bool     glow = false, envmap = false, skin = false, hair = false, face = false, eye = false;
    bool     refraction = false, palette = false, animAlpha = false, effectShader = false;
    bool     particle = false, water = false, terrain = false;
    // Sent to Remix
    const char* sentKind = "opaque";
    bool     sTest = false;   uint8_t sOp = 7, sRef = 0;
    bool     sPerInst = false;                 // alpha state from the instance blend ext
    bool     sBlend = false;  uint32_t sSrc = 0, sDst = 0;
    bool     sBlendExt = false, sDecal = false;
    float    sOpacity = 1.0f;                  // < 0 = n/a (translucent)
    bool     sEmissive = false, sSss = false, sEffect = false, sParticle = false;
    bool     sTwoSided = false, sVtxMod = false, sOmmOff = false;
    bool     opaque = true;
    const char* reason = "";
    std::string reasons;
    bool     looksSolid = false;               // FO4: no blend, decal, effect, particle, water
    uint64_t triW = 0, triU = 0;
};

struct CatRow {
    CatNote d;
    std::vector<std::string> shapes;
    uint64_t drawables = 0, triW = 0, triU = 0;
    // Alpha census for the alpha-tested drawables of this row.
    bool     hasAlpha = false;
    uint64_t texKey = 0; uint8_t aRef = 0, aOp = 7;
    uint64_t aTriW = 0, aSolidW = 0, aTriU = 0, aSolidU = 0;
};

struct WorkerState {
    std::unordered_map<uint64_t, CatRow> cat;
    std::map<std::tuple<uint64_t, uint8_t, uint8_t>, MatStats> mats;
    std::unordered_map<uint64_t, TexStatus> texStatus;
    std::unordered_map<uint64_t, std::shared_ptr<TexMask>> masks;
    std::unordered_map<uint64_t, std::vector<ParkedMesh>> parked;
    std::map<uint32_t, uint32_t> unsupportedFormats;  // DXGI format (0 = not 2D) -> textures
    uint32_t analysed = 0, unsupported = 0, failed = 0;
    uint64_t drawables = 0;
    uint64_t degenerateTris = 0;
};
WorkerState g_w;

void EnsureGrid(MatStats& m, const TexMask& t) {
    if (m.gridReady) return;
    m.gridReady = true;
    const size_t n = (size_t)t.gw * t.gh;
    m.fail.assign(n, 0);
    m.anyFailCell = false;
    for (size_t i = 0; i < n; ++i) {
        if (RangeFails(t.mn[i], t.mx[i], m.ref, m.op)) {
            m.fail[i] = 1;
            m.anyFailCell = true;
        }
    }
    uint64_t failing = 0;
    for (int v = 0; v < 256; ++v)
        if (RangeFails(v, v, m.ref, m.op)) failing += t.hist[v];
    m.failPct = t.texels ? 100.0 * (double)failing / (double)t.texels : 0.0;
    m.neverFails = failing == 0;
}

// 2D separating-axis test: triangle (x, y) vs box [bx0,bx1] x [by0,by1].
bool TriBoxOverlap(const float* x, const float* y, float bx0, float by0, float bx1, float by1) {
    const float tminx = (std::min)(x[0], (std::min)(x[1], x[2]));
    const float tmaxx = (std::max)(x[0], (std::max)(x[1], x[2]));
    const float tminy = (std::min)(y[0], (std::min)(y[1], y[2]));
    const float tmaxy = (std::max)(y[0], (std::max)(y[1], y[2]));
    if (tmaxx < bx0 || tminx > bx1 || tmaxy < by0 || tminy > by1) return false;
    for (int e = 0; e < 3; ++e) {
        const int a = e, b = (e + 1) % 3, c = (e + 2) % 3;
        const float nx = -(y[b] - y[a]);
        const float ny = x[b] - x[a];
        const float pa = nx * x[a] + ny * y[a];
        const float pc = nx * x[c] + ny * y[c];
        const float tmin = (std::min)(pa, pc), tmax = (std::max)(pa, pc);
        const float bmin = nx * (nx > 0 ? bx0 : bx1) + ny * (ny > 0 ? by0 : by1);
        const float bmax = nx * (nx > 0 ? bx1 : bx0) + ny * (ny > 0 ? by1 : by0);
        if (bmax < tmin || bmin > tmax) return false;
    }
    return true;
}

inline int64_t WrapIndex(int64_t i, int64_t n) {
    int64_t r = i % n;
    return r < 0 ? r + n : r;
}

// Conservative: true only when no texel the triangle can sample fails.
bool TriangleSolid(const MatStats& m, const TexMask& t, const Sample& s,
                   uint32_t i0, uint32_t i1, uint32_t i2) {
    const uint32_t idx[3] = { i0, i1, i2 };
    float x[3], y[3];
    int vmin = 255, vmax = 255;
    const bool hasVa = !s.vtxAlpha.empty();
    if (hasVa) { vmin = 255; vmax = 0; }
    for (int k = 0; k < 3; ++k) {
        const float u = s.uv[(size_t)idx[k] * 2], v = s.uv[(size_t)idx[k] * 2 + 1];
        if (!std::isfinite(u) || !std::isfinite(v)) return false;
        x[k] = u * (float)t.gw;
        y[k] = v * (float)t.gh;
        if (hasVa) {
            const int va = s.vtxAlpha[idx[k]];
            vmin = (std::min)(vmin, va);
            vmax = (std::max)(vmax, va);
        }
    }
    const bool plain = vmin == 255 && vmax == 255;
    if (plain && !m.anyFailCell) return true;

    auto cellFails = [&](size_t c) -> bool {
        if (plain) return m.fail[c] != 0;
        const int lo = t.mn[c] * vmin / 255;
        const int hi = (t.mx[c] * vmax + 254) / 255;
        return RangeFails(lo, hi, m.ref, m.op);
    };

    // Half a read texel of margin: bilinear filtering reaches the neighbour.
    const float mg = 0.5f / (float)t.s + 1e-4f;
    const float minx = (std::min)(x[0], (std::min)(x[1], x[2])) - mg;
    const float maxx = (std::max)(x[0], (std::max)(x[1], x[2])) + mg;
    const float miny = (std::min)(y[0], (std::min)(y[1], y[2])) - mg;
    const float maxy = (std::max)(y[0], (std::max)(y[1], y[2])) + mg;
    if (!(maxx - minx < 1.0e7f) || !(maxy - miny < 1.0e7f)) return false;
    int64_t x0 = (int64_t)std::floor(minx), x1 = (int64_t)std::floor(maxx);
    int64_t y0 = (int64_t)std::floor(miny), y1 = (int64_t)std::floor(maxy);
    const int64_t gw = t.gw, gh = t.gh;
    // Clamp addressing: anything past the edge samples the edge texels. The
    // SAT test is then skipped (bounding-box test only), conservatively.
    bool useSat = true;
    if (!s.wrapU) {
        if (x0 < 0 || x1 >= gw) useSat = false;
        x0 = (std::max<int64_t>)(0, (std::min<int64_t>)(x0, gw - 1));
        x1 = (std::max<int64_t>)(0, (std::min<int64_t>)(x1, gw - 1));
    }
    if (!s.wrapV) {
        if (y0 < 0 || y1 >= gh) useSat = false;
        y0 = (std::max<int64_t>)(0, (std::min<int64_t>)(y0, gh - 1));
        y1 = (std::max<int64_t>)(0, (std::min<int64_t>)(y1, gh - 1));
    }
    const int64_t cells = (x1 - x0 + 1) * (y1 - y0 + 1);
    if (cells > gw * gh * 2) {
        // Footprint spans the whole (wrapped) texture: any failing cell fails it.
        for (size_t c = 0, n = (size_t)(gw * gh); c < n; ++c)
            if (cellFails(c)) return false;
        return true;
    }
    for (int64_t cy = y0; cy <= y1; ++cy) {
        const int64_t wy = s.wrapV ? WrapIndex(cy, gh) : cy;
        for (int64_t cx = x0; cx <= x1; ++cx) {
            if (useSat && !TriBoxOverlap(x, y, (float)cx - mg, (float)cy - mg,
                                         (float)cx + 1.0f + mg, (float)cy + 1.0f + mg)) {
                continue;
            }
            const int64_t wx = s.wrapU ? WrapIndex(cx, gw) : cx;
            if (cellFails((size_t)(wy * gw + wx))) return false;
        }
    }
    return true;
}

MatStats& MatFor(const Sample& s) {
    MatStats& m = g_w.mats[std::make_tuple(s.texKey, s.ref, s.type)];
    if (m.tex.empty()) {
        m.tex = s.texName;
        m.texKey = s.texKey;
        m.ref = s.ref;
        m.op = s.type;
    }
    return m;
}

void Analyse(const ParkedMesh& pm, const TexMask& t) {
    const Sample& s = pm.s;
    MatStats& m = MatFor(s);
    EnsureGrid(m, t);
    const size_t nVerts = s.uv.size() / 2;
    const size_t nTris = s.indices.size() / 3;
    uint64_t triW = 0, triU = 0, solidW = 0, solidU = 0;
    for (const Range& r : pm.ranges) {
        const size_t end = (std::min)(nTris, (size_t)r.triStart + r.triCount);
        for (size_t tIdx = r.triStart; tIdx < end; ++tIdx) {
            const uint32_t i0 = s.indices[tIdx * 3], i1 = s.indices[tIdx * 3 + 1],
                           i2 = s.indices[tIdx * 3 + 2];
            bool solid = false;
            if (i0 < nVerts && i1 < nVerts && i2 < nVerts) {
                solid = TriangleSolid(m, t, s, i0, i1, i2);
            } else {
                ++g_w.degenerateTris;
            }
            triW += r.weight;
            triU += 1;
            if (solid) {
                solidW += r.weight;
                solidU += 1;
            }
        }
    }
    m.triW += triW; m.triU += triU; m.solidW += solidW; m.solidU += solidU;
    if (s.matKey) {
        auto it = g_w.cat.find(s.matKey);
        if (it != g_w.cat.end()) {
            CatRow& row = it->second;
            row.aTriW += triW; row.aTriU += triU; row.aSolidW += solidW; row.aSolidU += solidU;
        }
    }
}

void CountUnanalysed(const ParkedMesh& pm) {
    MatStats& m = MatFor(pm.s);
    const size_t nTris = pm.s.indices.size() / 3;
    for (const Range& r : pm.ranges) {
        const size_t end = (std::min)(nTris, (size_t)r.triStart + r.triCount);
        if (end <= r.triStart) continue;
        const uint64_t n = end - r.triStart;
        m.unanalysedW += n * r.weight;
        m.unanalysedU += n;
    }
}

void ReleaseBacklog(size_t bytes) {
    size_t cur = g_backlogBytes.load(std::memory_order_relaxed);
    while (!g_backlogBytes.compare_exchange_weak(cur, cur >= bytes ? cur - bytes : 0)) {}
}

void OnSample(ParkedMesh&& pm) {
    ++g_w.drawables;
    MatStats& m = MatFor(pm.s);
    ++m.meshes;
    if (m.shapes.size() < kShapeExamples && !pm.s.shape.empty() &&
        std::find(m.shapes.begin(), m.shapes.end(), pm.s.shape) == m.shapes.end()) {
        m.shapes.push_back(pm.s.shape);
    }
    if (pm.s.matKey) {
        auto cit = g_w.cat.find(pm.s.matKey);
        if (cit != g_w.cat.end() && !cit->second.hasAlpha) {
            cit->second.hasAlpha = true;
            cit->second.texKey = pm.s.texKey;
            cit->second.aRef = pm.s.ref;
            cit->second.aOp = pm.s.type;
        }
    }
    const auto st = g_w.texStatus.find(pm.s.texKey);
    const TexStatus status = st == g_w.texStatus.end() ? kTexPending : st->second;
    if (status == kTexReady) {
        Analyse(pm, *g_w.masks[pm.s.texKey]);
        ReleaseBacklog(pm.bytes);
    } else if (status == kTexUnsupported || status == kTexFailed) {
        CountUnanalysed(pm);
        ReleaseBacklog(pm.bytes);
    } else {
        g_w.parked[pm.s.texKey].push_back(std::move(pm));
    }
}

void DrainParked(uint64_t texKey, const TexMask* mask) {
    auto it = g_w.parked.find(texKey);
    if (it == g_w.parked.end()) return;
    for (const ParkedMesh& pm : it->second) {
        if (mask) Analyse(pm, *mask);
        else CountUnanalysed(pm);
        ReleaseBacklog(pm.bytes);
    }
    g_w.parked.erase(it);
}

void OnTexFinal(uint64_t texKey, TexStatus status, uint32_t dxgi) {
    if (g_w.texStatus[texKey] != kTexPending) return;
    g_w.texStatus[texKey] = status;
    if (status == kTexUnsupported) {
        ++g_w.unsupported;
        ++g_w.unsupportedFormats[dxgi];
    } else {
        ++g_w.failed;
    }
    DrainParked(texKey, nullptr);
}

void OnTexBytes(uint64_t texKey, Fmt fmt, bool lumAlpha, uint32_t w, uint32_t h, uint32_t srcW, uint32_t srcH,
                const std::vector<uint8_t>& bytes) {
    std::shared_ptr<TexMask> mask = BuildMask(fmt, lumAlpha, w, h, srcW, srcH, bytes);
    if (!mask) {
        OnTexFinal(texKey, kTexFailed, 0);
        return;
    }
    if (g_w.texStatus[texKey] != kTexPending) return;
    g_w.texStatus[texKey] = kTexReady;
    g_w.masks[texKey] = mask;
    ++g_w.analysed;
    DrainParked(texKey, mask.get());
}

void ResetWorkerState() {
    for (auto& kv : g_w.parked)
        for (const ParkedMesh& pm : kv.second) ReleaseBacklog(pm.bytes);
    g_w = WorkerState{};
}

std::string FmtCount(uint64_t v) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%llu", (unsigned long long)v);
    std::string s = buf, out;
    const int n = (int)s.size();
    for (int i = 0; i < n; ++i) {
        out.push_back(s[i]);
        if ((n - i - 1) % 3 == 0 && i != n - 1) out.push_back(',');
    }
    return out;
}

double Pct(uint64_t a, uint64_t b) { return b ? 100.0 * (double)a / (double)b : 0.0; }

// ---------------------------------------------------------------------------
// Material catalogue (worker)
// ---------------------------------------------------------------------------
void OnCatNote(CatNote&& n) {
    auto ins = g_w.cat.try_emplace(n.key);
    CatRow& row = ins.first->second;
    if (ins.second) row.d = n;  // descriptive fields from the first drawable
    ++row.drawables;
    row.triW += n.triW;
    row.triU += n.triU;
    if (row.shapes.size() < kShapeExamples && !n.shape.empty() &&
        std::find(row.shapes.begin(), row.shapes.end(), n.shape) == row.shapes.end()) {
        row.shapes.push_back(n.shape);
    }
}

// Alpha-census results for a row: grid stats of its (texture, ref, op).
const MatStats* AlphaStatsFor(const CatRow& r) {
    if (!r.hasAlpha) return nullptr;
    auto it = g_w.mats.find(std::make_tuple(r.texKey, r.aRef, r.aOp));
    return it == g_w.mats.end() ? nullptr : &it->second;
}

// Solid in FO4 terms but not opaque in Remix, or an alpha test that cannot fail.
bool Suspicious(const CatRow& r) {
    const MatStats* a = AlphaStatsFor(r);
    const bool neverFails = a && a->gridReady && a->neverFails;
    return (!r.d.opaque && r.d.looksSolid) || (r.d.fo4Test && neverFails);
}

std::string Csv(const std::string& s) {
    std::string o = "\"";
    for (char c : s) {
        if (c == '"') o += "\"\"";
        else if (c == '\r' || c == '\n') o += ' ';
        else o += c;
    }
    o += '"';
    return o;
}

bool CsvPath(std::wstring& out) {
    PWSTR docs = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docs)) || !docs) {
        if (docs) CoTaskMemFree(docs);
        return false;
    }
    std::wstring dir = docs;
    CoTaskMemFree(docs);
    dir += L"\\My Games\\Fallout4\\F4SE";
    CreateDirectoryW((dir.substr(0, dir.size() - 5)).c_str(), nullptr);  // ...\Fallout4
    CreateDirectoryW(dir.c_str(), nullptr);
    out = dir + L"\\FO4Remix_material_census.csv";
    return true;
}

void WriteCsv(const std::vector<const CatRow*>& rows) {
    std::wstring path;
    if (!CsvPath(path)) {
        _MESSAGE("FO4RemixPlugin: [AlphaCensus] CSV not written: Documents folder not found");
        return;
    }
    FILE* f = _wfopen(path.c_str(), L"wb");
    if (!f) {
        _MESSAGE("FO4RemixPlugin: [AlphaCensus] CSV not written: cannot open the file (errno %d)", errno);
        return;
    }
    std::fputs(
        "key,shader_class,material_type,variant,material_path,diffuse,normal,shape_examples,prop_flags,"
        "fo4_alpha_test,fo4_alpha_ref,fo4_alpha_op,fo4_blend,fo4_blend_src,fo4_blend_dst,"
        "fo4_decal,fo4_dynamic_decal,fo4_two_sided,fo4_vertex_colors,fo4_vertex_alpha,fo4_glow_map,"
        "fo4_env_map,fo4_skin,fo4_hair,fo4_face,fo4_eye,fo4_refraction,fo4_greyscale_palette,"
        "fo4_animated_alpha,fo4_effect_shader,fo4_particle,fo4_water,fo4_terrain,"
        "sent_kind,sent_alpha_test,sent_alpha_op,sent_alpha_ref,sent_alpha_state_per_instance,"
        "sent_blend,sent_blend_src,sent_blend_dst,sent_blend_ext,sent_decal,sent_opacity,"
        "sent_emissive,sent_sss_thin_opaque,sent_effect,sent_particle,sent_two_sided,"
        "sent_vertex_alpha,sent_omm_ignored,"
        "fully_opaque,reason,all_reasons,looks_solid_in_fo4,suspicious,"
        "drawables,tris_weighted,tris_unique,"
        "alpha_never_fails,alpha_fail_texels_pct,alpha_analysed_tris_weighted,alpha_solid_tris_weighted,"
        "alpha_analysed_tris_unique,alpha_solid_tris_unique\r\n", f);
    for (const CatRow* rp : rows) {
        const CatRow& r = *rp;
        const CatNote& d = r.d;
        std::string shapes;
        for (const std::string& s : r.shapes) {
            if (!shapes.empty()) shapes += " | ";
            shapes += s;
        }
        const MatStats* a = AlphaStatsFor(r);
        char nf[16] = "", fp[24] = "";
        if (a && a->gridReady) {
            std::snprintf(nf, sizeof(nf), "%d", a->neverFails ? 1 : 0);
            std::snprintf(fp, sizeof(fp), "%.3f", a->failPct);
        }
        char opacity[16] = "";
        if (d.sOpacity >= 0.0f) std::snprintf(opacity, sizeof(opacity), "%.2f", d.sOpacity);
        std::fprintf(f, "%016llX,%s,%s,%s,%s,%s,%s,%s,%016llX,",
                     (unsigned long long)d.key, Csv(d.shaderClass).c_str(), Csv(d.matType).c_str(),
                     Csv(d.variant).c_str(), Csv(d.matPath).c_str(), Csv(d.diffuse).c_str(),
                     Csv(d.normal).c_str(), Csv(shapes).c_str(), (unsigned long long)d.propFlags);
        std::fprintf(f, "%d,%u,%s,%d,%u,%u,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,",
                     d.fo4Test ? 1 : 0, (unsigned)d.fo4Ref, OpName(d.fo4Op), d.fo4Blend ? 1 : 0,
                     d.fo4Src, d.fo4Dst, d.decal ? 1 : 0, d.dynDecal ? 1 : 0, d.twoSided ? 1 : 0,
                     d.vtxColors ? 1 : 0, d.vtxAlpha ? 1 : 0, d.glow ? 1 : 0, d.envmap ? 1 : 0,
                     d.skin ? 1 : 0, d.hair ? 1 : 0, d.face ? 1 : 0, d.eye ? 1 : 0,
                     d.refraction ? 1 : 0, d.palette ? 1 : 0, d.animAlpha ? 1 : 0,
                     d.effectShader ? 1 : 0, d.particle ? 1 : 0, d.water ? 1 : 0, d.terrain ? 1 : 0);
        std::fprintf(f, "%s,%d,%s,%u,%d,%d,%u,%u,%d,%d,%s,%d,%d,%d,%d,%d,%d,%d,",
                     d.sentKind, d.sTest ? 1 : 0, OpName(d.sOp), (unsigned)d.sRef, d.sPerInst ? 1 : 0,
                     d.sBlend ? 1 : 0, d.sSrc, d.sDst, d.sBlendExt ? 1 : 0, d.sDecal ? 1 : 0, opacity,
                     d.sEmissive ? 1 : 0, d.sSss ? 1 : 0, d.sEffect ? 1 : 0, d.sParticle ? 1 : 0,
                     d.sTwoSided ? 1 : 0, d.sVtxMod ? 1 : 0, d.sOmmOff ? 1 : 0);
        std::fprintf(f, "%d,%s,%s,%d,%d,%llu,%llu,%llu,%s,%s,%llu,%llu,%llu,%llu\r\n",
                     d.opaque ? 1 : 0, d.reason, Csv(d.reasons).c_str(), d.looksSolid ? 1 : 0,
                     Suspicious(r) ? 1 : 0, (unsigned long long)r.drawables,
                     (unsigned long long)r.triW, (unsigned long long)r.triU, nf, fp,
                     (unsigned long long)r.aTriW, (unsigned long long)r.aSolidW,
                     (unsigned long long)r.aTriU, (unsigned long long)r.aSolidU);
    }
    std::fclose(f);
    char narrow[MAX_PATH * 2] = "";
    WideCharToMultiByte(CP_UTF8, 0, path.c_str(), -1, narrow, sizeof(narrow), nullptr, nullptr);
    _MESSAGE("FO4RemixPlugin: [AlphaCensus] wrote %zu material rows to %s", rows.size(), narrow);
}

void MaterialReport() {
    std::vector<const CatRow*> rows;
    rows.reserve(g_w.cat.size());
    for (const auto& kv : g_w.cat) rows.push_back(&kv.second);
    std::sort(rows.begin(), rows.end(), [](const CatRow* a, const CatRow* b) {
        if (a->triW != b->triW) return a->triW > b->triW;
        return a->d.key < b->d.key;
    });

    uint64_t allMats = rows.size(), allW = 0, allU = 0, allD = 0;
    struct Agg { uint64_t mats = 0, triW = 0, triU = 0; };
    std::map<std::string, Agg> byReason;  // "" = opaque
    for (const CatRow* r : rows) {
        allW += r->triW; allU += r->triU; allD += r->drawables;
        Agg& g = byReason[r->d.opaque ? std::string() : std::string(r->d.reason)];
        ++g.mats; g.triW += r->triW; g.triU += r->triU;
    }
    _MESSAGE("FO4RemixPlugin: [AlphaCensus] ---- material catalogue: %llu materials, %s drawables, "
             "%s tris (x instances; unique %s) ----",
             (unsigned long long)allMats, FmtCount(allD).c_str(), FmtCount(allW).c_str(),
             FmtCount(allU).c_str());
    for (const auto& kv : byReason) {
        _MESSAGE("FO4RemixPlugin: [AlphaCensus]   %-26s materials %6llu (%5.1f%%)  tris %s (%.1f%%; unique %s)",
                 kv.first.empty() ? "fully opaque" : ("non-opaque: " + kv.first).c_str(),
                 (unsigned long long)kv.second.mats, Pct(kv.second.mats, allMats),
                 FmtCount(kv.second.triW).c_str(), Pct(kv.second.triW, allW),
                 FmtCount(kv.second.triU).c_str());
    }
    int shown = 0;
    _MESSAGE("FO4RemixPlugin: [AlphaCensus] top 20 non-opaque materials that look solid in FO4 "
             "(no blend/decal/effect, or an alpha test that never fails), by tris:");
    for (const CatRow* r : rows) {
        if (shown >= 20) break;
        if (r->d.opaque || !Suspicious(*r)) continue;
        ++shown;
        const MatStats* a = AlphaStatsFor(*r);
        char alpha[96] = "";
        if (r->d.sTest || r->hasAlpha) {
            if (a && a->gridReady) {
                std::snprintf(alpha, sizeof(alpha), " neverFails=%d failTexels=%.2f%% solid %s/%s",
                              a->neverFails ? 1 : 0, a->failPct, FmtCount(r->aSolidW).c_str(),
                              FmtCount(r->aTriW).c_str());
            } else {
                std::snprintf(alpha, sizeof(alpha), " alpha texture not analysed");
            }
        }
        std::string shapes;
        for (const std::string& s : r->shapes) {
            if (!shapes.empty()) shapes += ", ";
            shapes += "\"" + s + "\"";
        }
        _MESSAGE("FO4RemixPlugin: [AlphaCensus] #%-2d tris %s (unique %s) why=%s [%s] sent=%s test=%d(%s %u) "
                 "blend=%d decal=%d%s %s/%s mat=\"%s\" diffuse=\"%s\" shapes %s",
                 shown, FmtCount(r->triW).c_str(), FmtCount(r->triU).c_str(), r->d.reason,
                 r->d.reasons.c_str(), r->d.sentKind, r->d.sTest ? 1 : 0, OpName(r->d.sOp),
                 (unsigned)r->d.sRef, r->d.sBlend ? 1 : 0, r->d.sDecal ? 1 : 0, alpha,
                 r->d.shaderClass.c_str(), r->d.matType.c_str(), r->d.matPath.c_str(),
                 r->d.diffuse.c_str(), shapes.empty() ? "-" : shapes.c_str());
    }
    if (shown == 0) _MESSAGE("FO4RemixPlugin: [AlphaCensus]   (none)");
    WriteCsv(rows);
}

struct GameSnapshot {
    uint64_t frame = 0;
    bool     onDemand = false;
    uint64_t registered = 0;
    uint64_t inFlight = 0;
    uint64_t queued = 0;
    uint64_t dropped = 0;
    uint64_t counted = 0;
};

void Report(const GameSnapshot& g) {
    uint64_t totW = 0, totU = 0, solidW = 0, solidU = 0, unW = 0, unU = 0;
    uint64_t nfMats = 0, nfW = 0, nfU = 0;
    std::unordered_set<uint64_t> texSeen;
    for (const auto& kv : g_w.mats) {
        const MatStats& m = kv.second;
        texSeen.insert(m.texKey);
        totW += m.triW; totU += m.triU;
        solidW += m.solidW; solidU += m.solidU;
        unW += m.unanalysedW; unU += m.unanalysedU;
        if (m.gridReady && m.neverFails) {
            ++nfMats;
            nfW += m.triW;
            nfU += m.triU;
        }
    }
    uint64_t parkedW = 0, parkedU = 0, parkedMeshes = 0;
    for (const auto& kv : g_w.parked) {
        for (const ParkedMesh& pm : kv.second) {
            ++parkedMeshes;
            const size_t nTris = pm.s.indices.size() / 3;
            for (const Range& r : pm.ranges) {
                const size_t end = (std::min)(nTris, (size_t)r.triStart + r.triCount);
                if (end <= r.triStart) continue;
                parkedW += (uint64_t)(end - r.triStart) * r.weight;
                parkedU += end - r.triStart;
            }
        }
    }
    const uint64_t settled = (uint64_t)g_w.analysed + g_w.unsupported + g_w.failed;
    const uint64_t pending = g.registered > settled ? g.registered - settled : 0;

    _MESSAGE("FO4RemixPlugin: [AlphaCensus] ==== frame %llu (%s) ====",
             (unsigned long long)g.frame, g.onDemand ? "on demand" : "periodic");
    _MESSAGE("FO4RemixPlugin: [AlphaCensus] alpha-tested materials seen: %zu (texture+ref+op) over %zu "
             "textures; drawables %s (skipped, backlog full: %s)",
             g_w.mats.size(), texSeen.size(), FmtCount(g_w.drawables).c_str(),
             FmtCount(g.dropped).c_str());
    std::string fmts;
    for (const auto& kv : g_w.unsupportedFormats) {
        char b[48];
        std::snprintf(b, sizeof(b), "%sDXGI %u x%u", fmts.empty() ? "" : ", ", kv.first, kv.second);
        fmts += b;
    }
    _MESSAGE("FO4RemixPlugin: [AlphaCensus] textures analysed %u / pending %llu (readback in flight %llu, "
             "queued %llu) / unsupported %u%s%s%s / readback failed %u",
             g_w.analysed, (unsigned long long)pending, (unsigned long long)g.inFlight,
             (unsigned long long)g.queued, g_w.unsupported, fmts.empty() ? "" : " [",
             fmts.c_str(), fmts.empty() ? "" : "]", g_w.failed);
    _MESSAGE("FO4RemixPlugin: [AlphaCensus] never-fail materials: %llu, covering %s tris "
             "(%.1f%% of analysed; unique %s)",
             (unsigned long long)nfMats, FmtCount(nfW).c_str(), Pct(nfW, totW),
             FmtCount(nfU).c_str());
    _MESSAGE("FO4RemixPlugin: [AlphaCensus] alpha-tested tris (x instances): analysed %s, fully solid %s "
             "(%.1f%%) | unique: analysed %s, solid %s (%.1f%%) | not analysed: waiting for texture %s "
             "(%llu meshes), unsupported/failed texture %s",
             FmtCount(totW).c_str(), FmtCount(solidW).c_str(), Pct(solidW, totW),
             FmtCount(totU).c_str(), FmtCount(solidU).c_str(), Pct(solidU, totU),
             FmtCount(parkedW).c_str(), (unsigned long long)parkedMeshes, FmtCount(unW).c_str());
    if (g_w.degenerateTris) {
        _MESSAGE("FO4RemixPlugin: [AlphaCensus] (%llu triangles had out-of-range indices; counted not solid)",
                 (unsigned long long)g_w.degenerateTris);
    }

    std::vector<const MatStats*> rows;
    rows.reserve(g_w.mats.size());
    for (const auto& kv : g_w.mats) rows.push_back(&kv.second);
    std::sort(rows.begin(), rows.end(), [](const MatStats* a, const MatStats* b) {
        if (a->solidW != b->solidW) return a->solidW > b->solidW;
        return a->triW > b->triW;
    });
    const int nRows = (int)(std::min)(rows.size(), (size_t)kTopRows);
    _MESSAGE("FO4RemixPlugin: [AlphaCensus] top %d by solid tris (x instances):", nRows);
    for (int i = 0; i < nRows; ++i) {
        const MatStats& m = *rows[i];
        std::string shapes;
        for (const std::string& sh : m.shapes) {
            if (!shapes.empty()) shapes += ", ";
            shapes += "\"" + sh + "\"";
        }
        char texInfo[96];
        const auto st = g_w.texStatus.find(m.texKey);
        const TexStatus status = st == g_w.texStatus.end() ? kTexPending : st->second;
        if (status == kTexReady) {
            const TexMask& t = *g_w.masks[m.texKey];
            std::snprintf(texInfo, sizeof(texInfo), "%s %ux%u read %ux%u grid %ux%u", FmtName(t.fmt),
                          t.srcW, t.srcH, t.readW, t.readH, t.gw, t.gh);
        } else {
            std::snprintf(texInfo, sizeof(texInfo), "%s",
                          status == kTexPending ? "texture pending" :
                          status == kTexUnsupported ? "texture unsupported" : "readback failed");
        }
        char failInfo[48];
        if (m.gridReady) {
            std::snprintf(failInfo, sizeof(failInfo), "neverFails=%d failTexels=%.2f%%",
                          m.neverFails ? 1 : 0, m.failPct);
        } else {
            std::snprintf(failInfo, sizeof(failInfo), "neverFails=? failTexels=?");
        }
        _MESSAGE("FO4RemixPlugin: [AlphaCensus] #%-2d solid %s / %s tris (%.1f%%; unique %s / %s) "
                 "ref %u %s %s meshes %u tex=\"%s\" (%s) shapes %s",
                 i + 1, FmtCount(m.solidW).c_str(), FmtCount(m.triW).c_str(), Pct(m.solidW, m.triW),
                 FmtCount(m.solidU).c_str(), FmtCount(m.triU).c_str(), (unsigned)m.ref, OpName(m.op),
                 failInfo, m.meshes, m.tex.c_str(), texInfo, shapes.empty() ? "-" : shapes.c_str());
    }
    if (g.onDemand) MaterialReport();
    _MESSAGE("FO4RemixPlugin: [AlphaCensus] ==== end ====");
}

// ---------------------------------------------------------------------------
// Game-thread state (Capture / Commit / Tick: the hkPresent thread)
// ---------------------------------------------------------------------------
struct GTex {
    enum St : uint8_t { kQueued, kInFlight, kDone } st = kQueued;
    ComPtr<ID3D11Texture2D> src;      // held until the copy is issued
    ComPtr<ID3D11Texture2D> staging;  // held until mapped
    DXGI_FORMAT dxgi = DXGI_FORMAT_UNKNOWN;
    Fmt      fmt = Fmt::None;
    bool     lumAlpha = false;  // BC1 alpha as DiffuseAlphaFromLuminance makes it
    uint32_t mip = 0, w = 0, h = 0, srcW = 0, srcH = 0;
    uint64_t ticket = 0;
    uint32_t polls = 0;
};

std::unordered_map<uint64_t, GTex> g_tex;
std::deque<uint64_t>               g_issueQueue;
std::vector<uint64_t>              g_inFlight;
std::unordered_set<uint64_t>       g_counted;
uint64_t                           g_registered = 0;
uint64_t                           g_dropped = 0;
bool                               g_on = false;
uint64_t                           g_lastLogFrame = 0;
std::atomic<bool>                  g_logRequested{false};
std::atomic<bool>                  g_worldReset{false};

uint64_t Fnv(const char* s) {
    uint64_t h = 0xCBF29CE484222325ULL;
    for (; *s; ++s) {
        h ^= (uint8_t)std::tolower((unsigned char)*s);
        h *= 0x100000001B3ULL;
    }
    return h;
}

// POD-only SEH read of the texture's name and D3D resource (the resolver
// just extracted this texture, but the engine owns it).
bool ReadTexGuarded(void* tex, char* name, size_t nameCap, void** resource) {
    __try {
        NiTexture* t = static_cast<NiTexture*>(tex);
        const char* n = t->name.c_str();
        size_t i = 0;
        if (n) {
            for (; i + 1 < nameCap && n[i]; ++i) name[i] = n[i];
        }
        name[i] = 0;
        BSRenderData* rd = t->rendererData;
        *resource = rd ? static_cast<void*>(rd->resource) : nullptr;
        return true;
    } __except (1) {
        return false;
    }
}

void PostTexFinal(uint64_t key, TexStatus st, uint32_t dxgi) {
    Post([key, st, dxgi] { OnTexFinal(key, st, dxgi); });
}

// ---- Material catalogue (game thread side) ----
std::unordered_set<uint64_t> g_catCounted;

// POD-only SEH read of a shader property's flag word (+0x30) and its name
// (NiObjectNET::m_name: the BGSM/BGEM path for lighting/effect properties).
bool ReadPropGuarded(void* prop, uint64_t* flags, char* name, size_t cap) {
    __try {
        *flags = *reinterpret_cast<const uint64_t*>(reinterpret_cast<uintptr_t>(prop) + 0x30);
        const char* n = static_cast<NiObjectNET*>(static_cast<NiProperty*>(prop))->m_name.c_str();
        size_t i = 0;
        if (n) {
            for (; i + 1 < cap && n[i]; ++i) name[i] = n[i];
        }
        name[i] = 0;
        return true;
    } __except (1) {
        name[0] = 0;
        return false;
    }
}

const char* LightingTypeName(int t) {
    static const char* const kNames[] = {
        "Default", "Envmap", "Glowmap", "Parallax", "Face", "SkinTint", "HairTint", "ParallaxOcc",
        "Landscape", "LODLandscape", "Snow", "MultiLayerParallax", "TreeAnim", "LODObjects",
        "MultiIndexSnow", "LODObjectsHD", "Eye", "Cloud", "LODLandscapeNoise",
        "LODLandscapeBlend", "Dismemberment" };
    return (t >= 0 && t < (int)(sizeof(kNames) / sizeof(kNames[0]))) ? kNames[t] : "?";
}

uint64_t FnvMix(uint64_t h, const void* p, size_t n) {
    const uint8_t* b = static_cast<const uint8_t*>(p);
    for (size_t i = 0; i < n; ++i) {
        h ^= b[i];
        h *= 0x100000001B3ULL;
    }
    return h;
}
uint64_t FnvMixStr(uint64_t h, const std::string& s) {
    h = FnvMix(h, s.data(), s.size());
    return FnvMix(h, "|", 1);
}

// What RemixRenderer builds from this mesh (mirrors remix_renderer_submit.cpp's
// material build and OnFrame's blend-ext rule; keep in step with them).
void ComputeSent(const ExtractedMesh& m, CatNote& n) {
    const bool water = m.isWater;
    const bool skinOn = g_config.skinEnabled && m.skinTier != kSkinTier_None && !water;
    float scale = 0.0f;
    if (skinOn) {
        switch (m.skinTier) {
            case kSkinTier_Skin:  scale = g_config.skinRadiusScale;      break;
            case kSkinTier_Flesh: scale = g_config.skinFleshRadiusScale; break;
            case kSkinTier_Eye:   scale = g_config.skinEyeRadiusScale;   break;
            default: break;
        }
        scale *= g_config.skinRadiusMultiplier;
    }
    const bool cornea = skinOn && m.skinTier == kSkinTier_Cornea && g_config.skinCornea;
    const bool translucent = water || cornea || m.isGlass;
    n.sSss = skinOn && scale > 0.0f && g_config.skinMaxSampleRadius > 0.0f &&
             m.skinTier != kSkinTier_Cornea;
    n.sentKind = translucent ? "translucent" : "opaque";
    n.sOpacity = translucent ? -1.0f : 1.0f;
    n.sPerInst = !translucent &&
        (m.alphaBlendEnabled || m.animatedAlpha || (m.vertexAlphaModulate && m.alphaTestEnabled));
    n.sTest = !translucent && m.alphaTestEnabled && m.alphaTestType != 7;
    n.sOp = (uint8_t)(m.alphaTestEnabled ? m.alphaTestType : 7);
    n.sRef = m.alphaTestEnabled ? m.alphaTestRef : 0;
    n.sBlend = !translucent && m.alphaBlendEnabled;
    n.sSrc = m.srcColorBlendFactor;
    n.sDst = m.dstColorBlendFactor;
    n.sBlendExt = !translucent && (m.alphaBlendEnabled || g_config.vertexColorsEnabled ||
                                   (m.vertexAlphaModulate && m.alphaTestEnabled) || m.isEffect);
    n.sDecal = m.isDecal;
    n.sEmissive = m.emissiveIntensity * g_config.emissiveIntensity > 0.0f &&
        (m.emissiveTextureHash != 0 || m.emissiveColorR > 0.0f || m.emissiveColorG > 0.0f ||
         m.emissiveColorB > 0.0f);
    n.sEffect = m.isEffect;
    n.sParticle = m.isParticleSystem;
    n.sTwoSided = m.isTwoSided;
    n.sVtxMod = m.vertexAlphaModulate || m.vertexAlphaOnly;
    n.sOmmOff = m.ignoreOpacityMicromap;

    // Reasons, most decisive first; the first one is the row's verdict.
    const char* first = nullptr;
    auto add = [&](const char* r) {
        if (!first) first = r;
        if (!n.reasons.empty()) n.reasons += '|';
        n.reasons += r;
    };
    if (translucent)                       add("translucent");
    if (m.isParticleSystem)                add("particle");
    else if (m.isEffect)                   add("effect");
    if (n.sBlend)                          add("blend");
    if (n.sDecal)                          add("decal");
    if (n.sTest || (m.animatedAlpha && !translucent)) add("alpha test");
    if (!translucent && n.sOpacity < 1.0f) add("opacity<1");
    n.opaque = first == nullptr;
    n.reason = first ? first : "";
}

void RegisterTexture(uint64_t key, void* resource, bool lumAlpha) {
    auto ins = g_tex.try_emplace(key);
    if (!ins.second) return;
    ++g_registered;
    GTex& t = ins.first->second;
    t.lumAlpha = lumAlpha;
    t.st = GTex::kDone;
    ComPtr<ID3D11Texture2D> t2d;
    if (!resource || FAILED(static_cast<ID3D11Resource*>(resource)->QueryInterface(
                         __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(t2d.GetAddressOf()))) ||
        !t2d) {
        PostTexFinal(key, kTexUnsupported, 0);
        return;
    }
    D3D11_TEXTURE2D_DESC d = {};
    t2d->GetDesc(&d);
    const Fmt fmt = Classify(d.Format);
    if (fmt == Fmt::None || d.SampleDesc.Count > 1 || d.Width == 0 || d.Height == 0) {
        PostTexFinal(key, kTexUnsupported, (uint32_t)d.Format);
        return;
    }
    const uint32_t mips = d.MipLevels ? d.MipLevels : 1;
    uint32_t mip = 0;
    while (mip + 1 < mips &&
           (std::max)((std::max)(d.Width >> mip, 1u), (std::max)(d.Height >> mip, 1u)) > kMaxReadDim) {
        ++mip;
    }
    const uint32_t mw = (std::max)(d.Width >> mip, 1u), mh = (std::max)(d.Height >> mip, 1u);
    if (IsBC(fmt) && ((mw & 3) || (mh & 3))) {
        // A BC staging texture needs block-aligned dimensions.
        PostTexFinal(key, kTexUnsupported, (uint32_t)d.Format);
        return;
    }
    t.st = GTex::kQueued;
    t.src = t2d;
    t.dxgi = d.Format;
    t.fmt = fmt;
    t.mip = mip;
    t.w = mw;
    t.h = mh;
    t.srcW = d.Width;
    t.srcH = d.Height;
    g_issueQueue.push_back(key);
}

void FailInFlight(uint64_t key, GTex& t) {
    t.staging.Reset();
    t.st = GTex::kDone;
    PostTexFinal(key, kTexFailed, (uint32_t)t.dxgi);
}

void IssueReadbacks(ID3D11Device* device) {
    uint32_t issued = 0;
    while (issued < kIssuePerTick && g_inFlight.size() < kMaxInFlight && !g_issueQueue.empty()) {
        const uint64_t key = g_issueQueue.front();
        g_issueQueue.pop_front();
        auto it = g_tex.find(key);
        if (it == g_tex.end() || it->second.st != GTex::kQueued) continue;
        GTex& t = it->second;
        ++issued;
        D3D11_TEXTURE2D_DESC sd = {};
        sd.Width = t.w;
        sd.Height = t.h;
        sd.MipLevels = 1;
        sd.ArraySize = 1;
        sd.Format = t.dxgi;
        sd.SampleDesc.Count = 1;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11DeviceContext> ctx;
        device->GetImmediateContext(&ctx);
        if (!ctx || FAILED(device->CreateTexture2D(&sd, nullptr, &t.staging)) || !t.staging) {
            t.src.Reset();
            FailInFlight(key, t);
            continue;
        }
        // Subresource index of (mip, slice 0) is the mip index.
        ctx->CopySubresourceRegion(t.staging.Get(), 0, 0, 0, 0, t.src.Get(), t.mip, nullptr);
        t.ticket = BsExtraction::ReadbackFenceTicket(device);
        t.src.Reset();  // the runtime holds the source until the copy runs
        t.st = GTex::kInFlight;
        t.polls = 0;
        g_inFlight.push_back(key);
    }
}

void PollReadbacks(ID3D11Device* device) {
    if (g_inFlight.empty()) return;
    ComPtr<ID3D11DeviceContext> ctx;
    device->GetImmediateContext(&ctx);
    if (!ctx) return;
    uint32_t mapped = 0;
    for (size_t i = 0; i < g_inFlight.size();) {
        const uint64_t key = g_inFlight[i];
        auto it = g_tex.find(key);
        if (it == g_tex.end() || it->second.st != GTex::kInFlight) {
            g_inFlight.erase(g_inFlight.begin() + i);
            continue;
        }
        GTex& t = it->second;
        bool done = false;
        if (mapped >= kMapsPerTick) {
            ++i;
            continue;
        }
        if (!BsExtraction::ReadbackFenceReached(device, t.ticket)) {
            if (++t.polls > kPollTTL) { FailInFlight(key, t); done = true; }
        } else {
            D3D11_MAPPED_SUBRESOURCE ms = {};
            const HRESULT hr = ctx->Map(t.staging.Get(), 0, D3D11_MAP_READ,
                                        D3D11_MAP_FLAG_DO_NOT_WAIT, &ms);
            if (hr == DXGI_ERROR_WAS_STILL_DRAWING) {
                if (++t.polls > kPollTTL) { FailInFlight(key, t); done = true; }
            } else if (FAILED(hr)) {
                FailInFlight(key, t);
                done = true;
            } else {
                ++mapped;
                uint32_t rows, pitch;
                if (IsBC(t.fmt)) {
                    rows = (t.h + 3) / 4;
                    pitch = ((t.w + 3) / 4) * BlockBytes(t.fmt);
                } else {
                    rows = t.h;
                    pitch = t.w * 4;
                }
                std::vector<uint8_t> bytes((size_t)rows * pitch);
                const uint8_t* src = static_cast<const uint8_t*>(ms.pData);
                for (uint32_t r = 0; r < rows; ++r)
                    std::memcpy(bytes.data() + (size_t)r * pitch, src + (size_t)r * ms.RowPitch, pitch);
                ctx->Unmap(t.staging.Get(), 0);
                t.staging.Reset();
                t.st = GTex::kDone;
                done = true;
                g_backlogBytes.fetch_add(bytes.size(), std::memory_order_relaxed);
                const Fmt fmt = t.fmt;
                const bool lumAlpha = t.lumAlpha;
                const uint32_t w = t.w, h = t.h, srcW = t.srcW, srcH = t.srcH;
                auto shared = std::make_shared<std::vector<uint8_t>>(std::move(bytes));
                Post([key, fmt, lumAlpha, w, h, srcW, srcH, shared] {
                    OnTexBytes(key, fmt, lumAlpha, w, h, srcW, srcH, *shared);
                    ReleaseBacklog(shared->size());
                });
            }
        }
        if (done) g_inFlight.erase(g_inFlight.begin() + i);
        else ++i;
    }
}

void TurnOn(uint64_t frame) {
    g_on = true;
    g_lastLogFrame = frame;
    Post([] { ResetWorkerState(); });
    _MESSAGE("FO4RemixPlugin: [AlphaCensus] on -- cataloguing materials resolved from now on "
             "(Materials > Re-resolve materials, or loading a save, brings in what is already loaded)");
}

void TurnOff() {
    g_on = false;
    g_tex.clear();          // releases held sources and in-flight stagings
    g_issueQueue.clear();
    g_inFlight.clear();
    g_counted.clear();
    g_catCounted.clear();
    g_registered = 0;
    g_dropped = 0;
    Post([] { ResetWorkerState(); });
    _MESSAGE("FO4RemixPlugin: [AlphaCensus] off -- census discarded");
}

}  // namespace

// ---------------------------------------------------------------------------
// Public entry points
// ---------------------------------------------------------------------------
bool KnownFormat(uint32_t format) { return Classify((DXGI_FORMAT)format) != Fmt::None; }

uint32_t RowBytes(uint32_t format, uint32_t width) {
    const Fmt f = Classify((DXGI_FORMAT)format);
    return IsBC(f) ? (width + 3) / 4 * BlockBytes(f) : width * 4;
}

bool AlphaPlane(uint32_t format, uint32_t w, uint32_t h, const std::vector<uint8_t>& bytes, std::vector<uint8_t>& out) {
    const Fmt f = Classify((DXGI_FORMAT)format);
    return f != Fmt::None && DecodeAlpha(f, /*lumAlpha=*/false, w, h, bytes, out);
}

void Capture(Sample& out, uint64_t drawHash, void* diffuse, const char* shapeName,
             const ExtractedMesh& mesh, bool lumAlpha) {
    out.valid = false;
    if (!g_config.alphaCensus || !g_on) return;  // Tick turns it on (same thread)
    if (!mesh.alphaTestEnabled || !diffuse) return;
    if (mesh.indices.size() < 3 || mesh.vertices.empty()) return;
    if (g_counted.count(drawHash)) return;

    const size_t bytes = mesh.vertices.size() * (sizeof(float) * 2 + 1) +
                         mesh.indices.size() * sizeof(uint32_t);
    if (g_backlogBytes.load(std::memory_order_relaxed) + bytes > kMaxBacklogBytes) {
        g_counted.insert(drawHash);
        ++g_dropped;
        return;
    }

    char name[260];
    void* resource = nullptr;
    if (!ReadTexGuarded(diffuse, name, sizeof(name), &resource)) return;
    // One entry per texture and alpha rule.
    const uint64_t texKey = (name[0] ? Fnv(name)
                                     : (0x9E3779B97F4A7C15ULL ^ reinterpret_cast<uintptr_t>(resource))) ^
                            (lumAlpha ? 0x4C554D414C504841ULL : 0);
    RegisterTexture(texKey, resource, lumAlpha);

    out.drawHash = drawHash;
    out.texKey = texKey;
    out.ref = mesh.alphaTestRef;
    out.type = (uint8_t)mesh.alphaTestType;
    out.wrapU = mesh.wrapU;
    out.wrapV = mesh.wrapV;
    out.uv.resize(mesh.vertices.size() * 2);
    for (size_t i = 0; i < mesh.vertices.size(); ++i) {
        out.uv[i * 2] = mesh.vertices[i].texcoord[0];
        out.uv[i * 2 + 1] = mesh.vertices[i].texcoord[1];
    }
    if (mesh.vertexAlphaModulate) {
        out.vtxAlpha.resize(mesh.vertices.size());
        for (size_t i = 0; i < mesh.vertices.size(); ++i)
            out.vtxAlpha[i] = (uint8_t)(mesh.vertices[i].color >> 24);
    }
    out.indices = mesh.indices;
    out.shape = shapeName ? shapeName : "";
    out.texName = name[0] ? name : "<unnamed>";
    out.valid = true;
}

uint64_t NoteMaterial(uint64_t drawHash, const MaterialInfo& info, const ExtractedMesh& sent,
                      const Range* ranges, size_t rangeCount) {
    if (!g_config.alphaCensus || !g_on) return 0;
    if (!g_catCounted.insert(drawHash).second) return 0;

    auto n = std::make_shared<CatNote>();
    n->shaderClass = info.shaderClass ? info.shaderClass : "";
    n->variant = info.variant ? info.variant : "";
    if (info.landscape) n->matType = "Landscape";
    else if (info.matType >= 0) n->matType = LightingTypeName(info.matType);
    char buf[260];
    if (info.property) {
        ReadPropGuarded(info.property, &n->propFlags, buf, sizeof(buf));
        n->matPath = buf;
    }
    void* res = nullptr;
    if (info.diffuse && ReadTexGuarded(info.diffuse, buf, sizeof(buf), &res)) n->diffuse = buf;
    else if (info.diffuseName) n->diffuse = info.diffuseName;
    if (info.normal && ReadTexGuarded(info.normal, buf, sizeof(buf), &res)) n->normal = buf;
    n->shape = info.shape ? info.shape : "";

    // FO4 side. Alpha state straight from the engine's NiAlphaProperty
    // (before any plugin rewrite); flag bits as the resolver reads them.
    if (info.geometry) {
        ExtractedMesh a;
        BsExtraction::ExtractAlphaState(static_cast<BSGeometry*>(info.geometry), a);
        n->fo4Test = a.alphaTestEnabled;
        n->fo4Ref = a.alphaTestRef;
        n->fo4Op = (uint8_t)a.alphaTestType;
        n->fo4Blend = a.alphaBlendEnabled;
        n->fo4Src = a.srcColorBlendFactor;
        n->fo4Dst = a.dstColorBlendFactor;
    }
    const uint64_t f = n->propFlags;
    const bool lighting = info.matType >= 0 || info.landscape;
    n->effectShader = info.effectShader;
    n->particle = info.particle;
    n->water = info.water;
    n->animAlpha = info.animatedAlpha;
    n->terrain = info.landscape;
    if (lighting || info.effectShader) {
        n->decal      = (f & (1ULL << 26)) != 0;
        n->dynDecal   = (f & (1ULL << 27)) != 0;
        n->twoSided   = (f & (1ULL << 36)) != 0;
        n->vtxColors  = (f & (1ULL << 37)) != 0;
        n->vtxAlpha   = (f & (1ULL << 3)) != 0;
        n->refraction = (f & (1ULL << 15)) != 0;
    }
    if (lighting) {
        n->palette = (f & 0x10ULL) != 0;   // SLSF1 GrayscaleToPaletteColor (resolver's bit)
        n->hair    = (f & (1ULL << 46)) != 0 || info.matType == 6;
        n->envmap  = info.matType == 1 || (f & (1ULL << 7)) != 0;
        n->glow    = info.matType == 2;
        n->face    = info.matType == 4 || info.faceGen;
        n->skin    = info.matType == 5;
        n->eye     = info.matType == 16;
    }
    ComputeSent(sent, *n);
    n->looksSolid = !n->fo4Blend && !n->decal && !n->dynDecal && !info.effectShader &&
                    !info.particle && !info.water;
    const size_t nTris = sent.indices.size() / 3;
    for (size_t i = 0; i < rangeCount; ++i) {
        const size_t end = (std::min)(nTris, (size_t)ranges[i].triStart + ranges[i].triCount);
        if (end <= ranges[i].triStart) continue;
        n->triW += (uint64_t)(end - ranges[i].triStart) * ranges[i].weight;
        n->triU += end - ranges[i].triStart;
    }

    // Row key: identity (class, type, material file, texture set, variant)
    // plus every sent/FO4 property that changes the verdict, so each way a
    // material can end up non-opaque is its own row.
    uint64_t h = 0xCBF29CE484222325ULL;
    h = FnvMixStr(h, n->shaderClass);
    h = FnvMixStr(h, n->matType);
    h = FnvMixStr(h, n->matPath);
    h = FnvMixStr(h, n->diffuse);
    h = FnvMixStr(h, n->normal);
    h = FnvMixStr(h, n->variant);
    const uint8_t sig[] = {
        (uint8_t)(std::strcmp(n->sentKind, "opaque") == 0), n->sTest, n->sOp, n->sRef, n->sPerInst,
        n->sBlend, (uint8_t)n->sSrc, (uint8_t)n->sDst, n->sDecal, n->sEmissive, n->sSss, n->sEffect,
        n->sParticle, n->sVtxMod, n->sOmmOff, n->sTwoSided, n->fo4Test, n->fo4Ref, n->fo4Blend,
        (uint8_t)n->fo4Src, (uint8_t)n->fo4Dst };
    h = FnvMix(h, sig, sizeof(sig));
    if (h == 0) h = 1;
    n->key = h;
    Post([n] { OnCatNote(std::move(*n)); });
    return h;
}

void Commit(Sample&& s, const Range* ranges, size_t rangeCount) {
    if (!s.valid || !g_on) return;
    if (!g_counted.insert(s.drawHash).second) return;
    auto pm = std::make_shared<ParkedMesh>();
    pm->bytes = s.uv.size() * sizeof(float) + s.vtxAlpha.size() + s.indices.size() * sizeof(uint32_t);
    pm->s = std::move(s);
    pm->ranges.assign(ranges, ranges + rangeCount);
    g_backlogBytes.fetch_add(pm->bytes, std::memory_order_relaxed);
    Post([pm] { OnSample(std::move(*pm)); });
}

// ---- [TreeCensus] (foliage wind WP-0) ----
namespace {
struct TreeRec {
    TreeInfo    info;
    std::string shape, chain;
};
std::mutex                              g_treeMx;
std::unordered_map<uint64_t, TreeRec>   g_trees;
struct TypeRec { uint64_t count = 0; uint64_t flags = 0; std::string shape, diffuse; };
std::map<int, TypeRec>                  g_types;

void LogTreeCensus(uint64_t frame) {
    const CameraState cam = Camera::GetLive();
    std::lock_guard<std::mutex> lk(g_treeMx);
    struct Bucket { uint64_t draws = 0, inst = 0, verts = 0, tris = 0; };
    Bucket all[2], in50[2], in100[2];   // [0] loose, [1] precombined
    uint64_t skinned = 0, treeNode = 0, vc = 0, weighted = 0;
    std::unordered_map<uint64_t, uint32_t> perMesh;
    for (const auto& [key, r] : g_trees) {
        const TreeInfo& t = r.info;
        const int k = t.precombined ? 1 : 0;
        all[k].draws += 1;
        all[k].inst += t.instancePos.size();
        all[k].verts += (uint64_t)t.vertices * t.instancePos.size();
        all[k].tris += (uint64_t)t.triangles * t.instancePos.size();
        skinned += t.skinned;
        treeNode += t.treeNode;
        vc += t.vertexColors;
        weighted += t.alphaBelow1 > 0;
        perMesh[t.meshHash] += (uint32_t)t.instancePos.size();
        bool any50 = false, any100 = false;
        for (const auto& p : t.instancePos) {
            const float dx = p[0] - cam.rawPos[0], dy = p[1] - cam.rawPos[1], dz = p[2] - cam.rawPos[2];
            const float d = std::sqrt(dx * dx + dy * dy + dz * dz) / 70.0f;  // metres (70 units)
            if (d <= 100.0f) {
                in100[k].inst += 1; in100[k].verts += t.vertices; in100[k].tris += t.triangles; any100 = true;
                if (d <= 50.0f) {
                    in50[k].inst += 1; in50[k].verts += t.vertices; in50[k].tris += t.triangles; any50 = true;
                }
            }
        }
        in50[k].draws += any50;
        in100[k].draws += any100;
    }
    for (const auto& [ty, tr] : g_types) {
        _MESSAGE("FO4RemixPlugin: [TreeCensus]   type %d (%s): resolves=%llu e.g. shape=\"%s\" diffuse=\"%s\" flags=%016llX",
                 ty, ty >= 100 ? "+Tree_Anim flag" : LightingTypeName(ty), (unsigned long long)tr.count, tr.shape.c_str(), tr.diffuse.c_str(),
                 (unsigned long long)tr.flags);
    }
    uint32_t maxShare = 0;
    for (const auto& [h, n] : perMesh) maxShare = (std::max)(maxShare, n);
    _MESSAGE("FO4RemixPlugin: [TreeCensus] frame=%llu cam=(%.0f,%.0f,%.0f) drawables=%zu meshes=%zu "
             "maxInstancesPerMesh=%u skinned=%llu underBSTreeNode=%llu vertexColors=%llu alphaWeighted=%llu",
             (unsigned long long)frame, cam.rawPos[0], cam.rawPos[1], cam.rawPos[2], g_trees.size(),
             perMesh.size(), maxShare, (unsigned long long)skinned, (unsigned long long)treeNode,
             (unsigned long long)vc, (unsigned long long)weighted);
    const char* names[2] = { "loose", "precombined" };
    for (int k = 0; k < 2; ++k) {
        _MESSAGE("FO4RemixPlugin: [TreeCensus]   %-11s all: draws=%llu inst=%llu verts=%llu tris=%llu | "
                 "<=50m: draws=%llu inst=%llu verts=%llu tris=%llu | <=100m: draws=%llu inst=%llu verts=%llu tris=%llu",
                 names[k], (unsigned long long)all[k].draws, (unsigned long long)all[k].inst,
                 (unsigned long long)all[k].verts, (unsigned long long)all[k].tris,
                 (unsigned long long)in50[k].draws, (unsigned long long)in50[k].inst,
                 (unsigned long long)in50[k].verts, (unsigned long long)in50[k].tris,
                 (unsigned long long)in100[k].draws, (unsigned long long)in100[k].inst,
                 (unsigned long long)in100[k].verts, (unsigned long long)in100[k].tris);
    }
    int shown = 0;
    for (const auto& [key, r] : g_trees) {
        if (shown++ >= 12) break;
        const TreeInfo& t = r.info;
        _MESSAGE("FO4RemixPlugin: [TreeCensus]   sample %s v=%u t=%u inst=%zu pre=%d skin=%d treeNode=%d "
                 "vc=%d alpha<1=%u alphaMean=%.3f chain=[%s]",
                 r.shape.c_str(), t.vertices, t.triangles, t.instancePos.size(), t.precombined ? 1 : 0,
                 t.skinned ? 1 : 0, t.treeNode ? 1 : 0, t.vertexColors ? 1 : 0, t.alphaBelow1, t.alphaMean,
                 r.chain.c_str());
    }
}
}  // namespace

void NoteLightingType(int type, uint64_t propFlags, const char* shape, const char* diffuse) {
    if (!g_config.alphaCensus) return;
    std::lock_guard<std::mutex> lk(g_treeMx);
    TypeRec& r = g_types[type];
    if (r.count++ == 0 || (diffuse && std::strstr(diffuse, "Tree") && !std::strstr(r.diffuse.c_str(), "Tree"))) {
        r.flags = propFlags;
        r.shape = shape ? shape : "";
        r.diffuse = diffuse ? diffuse : "";
    }
}

void NoteTree(uint64_t drawHash, const TreeInfo& info) {
    if (!g_config.alphaCensus) return;
    std::lock_guard<std::mutex> lk(g_treeMx);
    TreeRec& r = g_trees[drawHash];
    r.info = info;
    r.shape = info.shape ? info.shape : "";
    r.chain = info.chain ? info.chain : "";
    r.info.shape = nullptr;
    r.info.chain = nullptr;
}

void Tick(ID3D11Device* device, uint64_t frame) {
    if (!g_config.alphaCensus) {
        if (g_on) TurnOff();
        if (g_logRequested.exchange(false)) {
            _MESSAGE("FO4RemixPlugin: [AlphaCensus] census is off -- enable [Diagnostics] AlphaCensus "
                     "(Capture and diagnostics > Material census) first");
        }
        return;
    }
    if (!g_on) TurnOn(frame);
    if (g_worldReset.exchange(false)) {
        g_counted.clear();
        g_catCounted.clear();
        std::lock_guard<std::mutex> lk(g_treeMx);
        g_trees.clear();
    }
    if (device) {
        PollReadbacks(device);
        IssueReadbacks(device);
    }
    const bool onDemand = g_logRequested.exchange(false);
    if (onDemand || frame - g_lastLogFrame >= kLogPeriodFrames) {
        if (!onDemand) g_lastLogFrame = frame;
        GameSnapshot g;
        g.frame = frame;
        g.onDemand = onDemand;
        g.registered = g_registered;
        g.inFlight = g_inFlight.size();
        g.queued = g_issueQueue.size();
        g.dropped = g_dropped;
        g.counted = g_counted.size();
        Post([g] { Report(g); });
        LogTreeCensus(frame);
    }
}

void RequestLog() {
    g_logRequested.store(true, std::memory_order_relaxed);
}

void OnWorldReset() {
    g_worldReset.store(true, std::memory_order_relaxed);
}

void Shutdown() {
    {
        std::lock_guard<std::mutex> lk(g_qMx);
        if (!g_thread.joinable()) return;
        g_stop = true;
    }
    g_qCv.notify_all();
    g_thread.join();
    std::lock_guard<std::mutex> lk(g_qMx);
    g_q.clear();
    _MESSAGE("FO4RemixPlugin: [AlphaCensus] worker stopped");
}

}  // namespace AlphaCensus
