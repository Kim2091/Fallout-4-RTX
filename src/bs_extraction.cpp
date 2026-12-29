#include "bs_extraction.h"
#include "texture_stamp.h"
#include "asset_keys.h"
#include "small_formats.h"
#include "bcdec_bc7.h"  // vendored BC7 block decoder (bcdec, MIT/Unlicense)
#include "config.h"
#include "game_addresses.h"
#include "hook_chain_game.h"
#include "layout/bs_fixed_string.h"
#include "layout/bs_geometry.h"
#include "layout/bs_light.h"
#include "layout/bs_shader_property.h"
#include "layout/bs_tarray.h"
#include "layout/extra_data_list.h"
#include "layout/grid_cell_array.h"
#include "layout/ni_av_object.h"
#include "layout/ni_light.h"
#include "layout/ni_spot_light.h"
#include "layout/player_character.h"
#include "layout/shadow_scene_node.h"
#include "layout/tes.h"
#include "layout/tes_form.h"
#include "layout/tes_object_cell.h"
#include "layout/tes_object_land.h"
#include "layout/tes_object_ligh.h"
#include "layout/tes_object_refr.h"
#include "effects.h"           // FakeLightMeshReason for effect emitters
#include "window_lights_game.h"  // [Lights] WindowLights
#include "fill_lights_game.h"
#include "fixture_lights_game.h"
#include "fo4_diagnostics.h"   // Diagnostics::CurrentFrameIndex for readback aging
#include "remix_renderer.h"    // HasTextureHandle for cache-hit handle recreation
#include "remix_api.h"
#include "semantic_capture.h"  // GetLeafClassName (RTTI gate on the glowmap path)
#include "resolve_timing.h"
#include "perf_log.h"         // [PluginMesh] v-next gate hashing

#include "f4se_common/f4se_version.h"
#include "f4se_common/Relocation.h"
#include "f4se/PluginAPI.h"
#include "f4se/NiNodes.h"
#include "f4se/NiObjects.h"
#include "f4se/NiTypes.h"
#include "f4se/BSGeometry.h"
#include "f4se/GameTypes.h"
#include "f4se/NiProperties.h"
#include "f4se/NiMaterials.h"
#include "f4se/NiTextures.h"

#include <d3d11.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cfloat>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <wrl/client.h>
#include <intrin.h>
#include "texture_alpha_scale.h"

// ---------------------------------------------------------------------------
// g_player — same address as GameReferences.cpp but avoids pulling in the
// full GameReferences / GameForms dependency chain (game_addresses.h).
// ---------------------------------------------------------------------------
static const GameAddr::Global<uintptr_t> s_g_player(GameAddr::PlayerCharacterSingleton);
static const GameAddr::Global<uintptr_t> s_g_dataHandler(GameAddr::DataHandlerSingleton);

// Known offsets (verified by STATIC_ASSERTs in F4SE SDK headers):
//   TESObjectREFR::parentCell  = 0xB8  (GameReferences.h)
//   TESObjectREFR::unkF0       = 0xF0  (LoadedData*)
//   LoadedData::rootNode       = 0x08  (NiNode*)
//   TESObjectCELL::objectList  = 0x70  (tArray<TESObjectREFR*>)

static constexpr uintptr_t OFF_FORM_ID          = Layout::TESForm::kFormID;
static constexpr uintptr_t OFF_REFR_PARENT_CELL = Layout::TESObjectREFR::kParentCell;
static constexpr uintptr_t OFF_REFR_POS         = Layout::TESObjectREFR::kPosition;  // NiPoint3 (3 floats)
static constexpr uintptr_t OFF_REFR_LOADED_DATA = Layout::TESObjectREFR::kLoadedData;
static constexpr uintptr_t OFF_LOADED_ROOT_NODE = Layout::LoadedData::kRootNode;
static constexpr uintptr_t OFF_CELL_OBJECT_LIST = Layout::TESObjectCELL::kObjectList;
static constexpr uintptr_t OFF_CELL_FLAGS       = Layout::TESObjectCELL::kFlags;
static constexpr uintptr_t OFF_CELL_LAND        = Layout::TESObjectCELL::kLand;  // TESObjectLAND*
static constexpr uintptr_t OFF_CELL_WORLD_SPACE = Layout::TESObjectCELL::kWorldSpace;
// PlayerCharacter::firstPersonSkeleton (NiNode*). F4SE GameReferences.h
// pins the neighbors: playerEquipData 0xB70 / tints 0xD00 STATIC_ASSERTs.
static constexpr uintptr_t OFF_PLAYER_FP_SKELETON = Layout::PlayerCharacter::kFirstPersonSkeleton;
static constexpr uint16_t  CELL_FLAG_IS_INTERIOR = 0x0001;
static constexpr uintptr_t OFF_LAND_QUADRANTS   = Layout::TESObjectLAND::kQuadrants;  // BSMultiBoundNode*[4]
static constexpr int       LAND_QUADRANT_COUNT  = 4;

// TES singleton and GridCellArray offsets (from static analysis of Fallout4.exe)
static const GameAddr::Global<uintptr_t> s_g_tes(GameAddr::TESSingleton);
static constexpr uintptr_t OFF_TES_GRID_CELLS   = Layout::TES::kGridCells;  // GridCellArray*
static constexpr uintptr_t OFF_GRID_DIMENSION    = Layout::GridCellArray::kDimension;  // int32 (= uGridsToLoad)
static constexpr uintptr_t OFF_GRID_CELL_ARRAY   = Layout::GridCellArray::kCells;  // TESObjectCELL** (flat dim*dim)



// Packed unsigned byte -> [-1, 1]
// Upload-resolution cap ([Materials] MaxTextureDimension). Applied at every
// point that reads a resident texture dimension -- the resolution hash fold,
// the readback mip selection, and GetMaterialDiffuseResidentWidth (which
// feeds both the upgrade poll and the submitted-width record) -- so all of
// them agree on the capped value and upgrade polling converges instead of
// endlessly re-extracting identical capped pixels from a larger resident.
static uint32_t CapDim(uint32_t v) {
    const uint32_t cap = g_config.maxTextureDimension;
    return (cap > 0 && v > cap) ? cap : v;
}

static float UnpackByte(uint8_t b) {
    return (b / 255.0f) * 2.0f - 1.0f;
}

// ---------------------------------------------------------------------------
// Texture cache — keyed by hash derived from ID3D11Resource pointer.
// `touch` is a monotonic use-stamp (NOT a frame index: a cell-load burst
// decodes dozens of textures in one frame, and frame-granular stamps tie,
// degrading eviction to arbitrary-victim under exactly the burst the budget
// exists to bound).
// ---------------------------------------------------------------------------
struct CachedTexture {
    // Shared with in-flight TextureSupply lists (see bs_extraction.h): the
    // supply pass hands SubmitDrawable a refcounted view of this chain
    // instead of a ~22MB copy. Never null for a live entry.
    std::shared_ptr<const ExtractedTexture> tex;
    uint64_t         touch = 0;       // monotonic use-stamp (LRU order)
    uint64_t         touchFrame = 0;  // frame of last use (cold gating)
};
static std::unordered_map<uint64_t, CachedTexture> g_textureCache;
static uint64_t g_textureCacheTouchCounter = 0;
// Resolution-variant index (TextureUpgradeOnApproach): pre-resolution-fold
// hash -> (full cache key, mip0 width) of the LARGEST variant extracted so
// far. When a strictly larger variant lands, the superseded entry's pixels
// are evicted from g_textureCache -- without this, an upgrade wave (arriving
// at a texture-dense cell) accumulates every (texture x resolution) variant's
// decompressed RGBA mip chain (~22MB per 2048^2) until allocation fails
// (2026-07-08/09 Boston-Airport fail-fast crashes). Smaller late variants
// (another drawable first-resolving while less is streamed in) are left
// alone; their own upgrade supersedes them soon after. Remix-side handles
// need nothing here: they are refcounted per drawable and destroyed on
// ReleaseDrawable.
static std::unordered_map<uint64_t, std::pair<uint64_t, uint32_t>> g_texResVariantIndex;

// CPU-side cache budget (2026-07-10). Decoded RGBA chains are ~22 MiB per
// 2048^2 texture and the cache previously grew unbounded for the whole
// session (the variant eviction above only bounds the upgrade path). A
// running byte total is kept; past the configured budget ([Performance]
// CpuTextureCacheMiB) the least-recently-touched entries are evicted down
// to a low-water mark -- a later need re-runs the readback+decode, which
// the async pipeline tolerates. Game-thread-only, like the cache itself.
static size_t g_textureCacheBytes = 0;

// Negative cache: hashes whose decode DROPPED (mip-format mismatch -- a
// deterministic property of the content; transient readback failures never
// reach the drop site). Without it every resolver retry re-ran the full GPU
// readback + worker decode for a texture that can never succeed. Cleared
// with the cache.
static std::unordered_set<uint64_t> g_texKnownBad;

// ---- Live render-target textures (2026-07-18 Pip-Boy screen) ----
// Sources with D3D11_BIND_RENDER_TARGET are engine compositing targets
// (Scaleform UI on the Pip-Boy screen); their pixels change every frame,
// so their cache identity folds this generation counter -- bumping it
// makes the next extraction a cache miss that re-captures live content.
// Game thread only (resolver + Tick), plain statics suffice.
static uint32_t g_liveTexGeneration = 1;
static bool     g_liveRTFlagSticky  = false;
// baseHash (pre-generation fold) -> last generation's folded hash, for
// evicting the superseded CPU-cache entry (one live entry per RT).
static std::unordered_map<uint64_t, uint64_t> g_liveTexLastVariant;
// D3D11 texture identities of every RT-backed MATERIAL source seen (Pip-Boy
// screen, terminal screens, scopes). The screen-overlay compositor excludes
// these from its full-screen composite: the mesh IS their presentation
// surface, and compositing the same Scaleform target on screen drew the
// Pip-Boy UI huge over the world (2026-07-18). Pointer values are identity
// tokens only -- never dereferenced, no refs held; cleared on load resets
// so a recycled allocation can't shadow a legit full-screen layer.
static std::unordered_set<void*> g_liveRTScreenSources;

static void TextureCacheErase(uint64_t key)
{
    auto it = g_textureCache.find(key);
    if (it == g_textureCache.end()) return;
    if (it->second.tex) g_textureCacheBytes -= it->second.tex->pixels.size();
    g_textureCache.erase(it);
}

// Returns the stored shared chain so a supplying caller can alias it into
// its TextureSupply without another copy. Reference stays valid across other
// entries' erasure (unordered_map node stability).
static const std::shared_ptr<const ExtractedTexture>&
TextureCacheInsert(uint64_t key, ExtractedTexture&& t)
{
    CachedTexture& slot = g_textureCache[key];
    if (slot.tex) g_textureCacheBytes -= slot.tex->pixels.size();
    g_textureCacheBytes += t.pixels.size();
    slot.tex        = std::make_shared<const ExtractedTexture>(std::move(t));
    slot.touch      = ++g_textureCacheTouchCounter;
    slot.touchFrame = Diagnostics::CurrentFrameIndex();
    return slot.tex;
}

// Entries younger than this many frames are HOT and never evicted, no
// matter the budget. This cache is the working set that re-supplies Remix
// handles: the 2026-07-10 deployment proved that budget-only eviction of
// hot entries melts down -- every evicted texture immediately re-readbacks
// and re-decodes (its drawable is still resolving), which re-inserts and
// evicts others, a feedback loop that saturated the decode pool and the
// allocator until the process died. 600 frames ~= 10s, matching the
// Remix-side TTL grace.
constexpr uint64_t kTexCacheColdFrames = 600;

static void TextureCacheEnforceBudget()
{
    const uint64_t budgetMiB = g_config.cpuTextureCacheMiB;
    if (budgetMiB == 0) return;  // unbounded (legacy)
    const size_t budget = (size_t)budgetMiB * 1024u * 1024u;
    if (g_textureCacheBytes <= budget) return;

    // SOFT cap: evict COLD entries (untouched for kTexCacheColdFrames)
    // oldest-first down to a low-water mark. If the whole working set is
    // hot, the cache is allowed to exceed the budget -- unbounded growth
    // was the pre-budget status quo and is strictly safer than thrashing
    // the live set.
    const uint64_t now = Diagnostics::CurrentFrameIndex();
    std::vector<std::pair<uint64_t, uint64_t>> coldByAge;  // (touch, key)
    coldByAge.reserve(g_textureCache.size());
    for (const auto& [k, c] : g_textureCache) {
        const uint64_t age = now > c.touchFrame ? now - c.touchFrame : 0;
        if (age > kTexCacheColdFrames) {
            coldByAge.emplace_back(c.touch, k);
        }
    }

    static std::atomic<int> sEvictLogs{0};
    if (coldByAge.empty()) {
        const int n = sEvictLogs.fetch_add(1, std::memory_order_relaxed);
        if (n < 24) {
            _MESSAGE("FO4RemixPlugin: [TexCache] over budget (%zu MiB > %llu MiB) "
                     "but all %zu entries are hot -- not evicting",
                     g_textureCacheBytes / (1024u * 1024u),
                     (unsigned long long)budgetMiB, g_textureCache.size());
        }
        return;
    }
    std::sort(coldByAge.begin(), coldByAge.end());

    const size_t lowWater = budget - budget / 10;
    uint32_t evicted = 0;
    for (const auto& [touch, key] : coldByAge) {
        if (g_textureCacheBytes <= lowWater) break;
        TextureCacheErase(key);
        ++evicted;
    }
    if (evicted) {
        const int n = sEvictLogs.fetch_add(1, std::memory_order_relaxed);
        if (n < 24) {
            _MESSAGE("FO4RemixPlugin: [TexCache] budget %llu MiB exceeded: "
                     "evicted %u cold entries, now %zu entries / %zu MiB",
                     (unsigned long long)budgetMiB, evicted,
                     g_textureCache.size(),
                     g_textureCacheBytes / (1024u * 1024u));
        }
    }
}

// ---------------------------------------------------------------------------
// Compute mip-0 byte size for a given DXGI_FORMAT, width, height.
// Returns 0 for unsupported formats (caller should skip texture).
// ---------------------------------------------------------------------------
static uint32_t ComputeMip0Size(uint32_t width, uint32_t height, DXGI_FORMAT fmt)
{
    uint32_t bw, bh; // block dimensions (in blocks for BC, in pixels for uncompressed)
    switch (fmt) {
        // BC1 / DXT1
        case DXGI_FORMAT_BC1_TYPELESS:      // 70 — not in task list but close
        case DXGI_FORMAT_BC1_UNORM:         // 71
        case DXGI_FORMAT_BC1_UNORM_SRGB:    // 72
            bw = (width + 3) / 4;  if (bw < 1) bw = 1;
            bh = (height + 3) / 4; if (bh < 1) bh = 1;
            return bw * bh * 8;

        // BC2 / DXT3
        case DXGI_FORMAT_BC2_TYPELESS:      // 73
        case DXGI_FORMAT_BC2_UNORM:         // 74
        case DXGI_FORMAT_BC2_UNORM_SRGB:    // 75
            bw = (width + 3) / 4;  if (bw < 1) bw = 1;
            bh = (height + 3) / 4; if (bh < 1) bh = 1;
            return bw * bh * 16;

        // BC3 / DXT5
        case DXGI_FORMAT_BC3_TYPELESS:      // 76
        case DXGI_FORMAT_BC3_UNORM:         // 77
        case DXGI_FORMAT_BC3_UNORM_SRGB:    // 78
            bw = (width + 3) / 4;  if (bw < 1) bw = 1;
            bh = (height + 3) / 4; if (bh < 1) bh = 1;
            return bw * bh * 16;

        // BC4 (single-channel masks; decoded to RGBA8 grayscale in
        // ConvertReadbackMips -- remixapi has no BC4 format)
        case DXGI_FORMAT_BC4_TYPELESS:      // 79
        case DXGI_FORMAT_BC4_UNORM:         // 80
            bw = (width + 3) / 4;  if (bw < 1) bw = 1;
            bh = (height + 3) / 4; if (bh < 1) bh = 1;
            return bw * bh * 8;

        // BC5
        case DXGI_FORMAT_BC5_TYPELESS:      // 82
        case DXGI_FORMAT_BC5_UNORM:         // 83
        case DXGI_FORMAT_BC5_SNORM:         // 84
            bw = (width + 3) / 4;  if (bw < 1) bw = 1;
            bh = (height + 3) / 4; if (bh < 1) bh = 1;
            return bw * bh * 16;

        // BC7
        case DXGI_FORMAT_BC7_TYPELESS:      // 97
        case DXGI_FORMAT_BC7_UNORM:         // 98
        case DXGI_FORMAT_BC7_UNORM_SRGB:    // 99
            bw = (width + 3) / 4;  if (bw < 1) bw = 1;
            bh = (height + 3) / 4; if (bh < 1) bh = 1;
            return bw * bh * 16;

        // R8G8B8A8
        case DXGI_FORMAT_R8G8B8A8_UNORM:        // 28
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:   // 29
            return width * height * 4;

        // B8G8R8A8
        case DXGI_FORMAT_B8G8R8A8_UNORM:         // 87
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:    // 91
            return width * height * 4;

        // The rest becomes RGBA8 on its way (small_formats.h); 0 = unsupported.
        default:
            return width * height * SmallFormats::PixelBytes(fmt);
    }
}

// ---------------------------------------------------------------------------
// Determine whether a DXGI_FORMAT is block-compressed and its block byte size.
// Returns false for uncompressed formats.
// ---------------------------------------------------------------------------
static bool IsBlockCompressed(DXGI_FORMAT fmt, uint32_t& blockSize)
{
    switch (fmt) {
        case DXGI_FORMAT_BC1_TYPELESS:
        case DXGI_FORMAT_BC1_UNORM:
        case DXGI_FORMAT_BC1_UNORM_SRGB:
        case DXGI_FORMAT_BC4_TYPELESS:
        case DXGI_FORMAT_BC4_UNORM:
            blockSize = 8;
            return true;

        case DXGI_FORMAT_BC2_TYPELESS:
        case DXGI_FORMAT_BC2_UNORM:
        case DXGI_FORMAT_BC2_UNORM_SRGB:
        case DXGI_FORMAT_BC3_TYPELESS:
        case DXGI_FORMAT_BC3_UNORM:
        case DXGI_FORMAT_BC3_UNORM_SRGB:
        case DXGI_FORMAT_BC5_TYPELESS:
        case DXGI_FORMAT_BC5_UNORM:
        case DXGI_FORMAT_BC5_SNORM:
        case DXGI_FORMAT_BC7_TYPELESS:
        case DXGI_FORMAT_BC7_UNORM:
        case DXGI_FORMAT_BC7_UNORM_SRGB:
            blockSize = 16;
            return true;

        default:
            blockSize = 0;
            return false;
    }
}

// ---------------------------------------------------------------------------
// Async GPU readback (2026-07-02): read every mip level of a texture into CPU
// memory across ticks, without stalling the game thread.
//
// The old synchronous path did CopySubresourceRegion + an immediate
// Map(READ, 0) once PER MIP per texture; Map with no flags blocks the CPU
// until the GPU drains the copy -- a full pipeline stall. Cell streaming
// resolves dozens of textures, so a load burst meant hundreds of stalls
// (the measured multi-ms SemanticCapture::Tick spikes and hitching).
//
// Two-phase protocol, keyed by the extraction cache hash:
//   phase 1 (first attempt): allocate ONE staging texture holding the whole
//     usable mip chain, queue one CopySubresourceRegion per mip, park it in
//     g_pendingReadbacks. Returns Pending -- no waiting.
//   phase 2 (later ticks):  Map mip 0 with D3D11_MAP_FLAG_DO_NOT_WAIT.
//     WAS_STILL_DRAWING -> still Pending, try next tick. Success means every
//     queued copy has completed (one in-order command stream), so the
//     remaining mips map without blocking.
// The resolver already retries unresolved textures every tick, so Pending
// costs one gate check per tick and nothing else.
//
// Why all mips: the path tracer samples normal/diffuse maps at varying LOD
// based on screen-space pixel footprint. Without a mip chain, a distant
// surface fetches the full-res mip at sub-pixel rate, average-out flattens
// the normal, and the BRDF degenerates -- most visibly on water, where a
// flat normal + high IOR + Fresnel collapses to a perfect mirror.
//
// BC chains truncate at the 4x4 block boundary: D3D11 rejects standalone BC
// resources below one block, and a BC mip below 4x4 is at most 4 texels of
// pre-filtered detail -- noise to the path tracer's sampler. Without the
// gate, every BC texture was rejected and re-attempted every frame (1 FPS
// regression with most terrain missing, observed 2026-04-29).
// ---------------------------------------------------------------------------
enum class ReadbackStatus { Ready, Pending, Failed };

struct PendingReadback {
    Microsoft::WRL::ComPtr<ID3D11Texture2D> staging;
    DXGI_FORMAT format        = DXGI_FORMAT_UNKNOWN;
    uint32_t    width         = 0;   // mip 0 dimensions
    uint32_t    height        = 0;
    uint32_t    mipCount      = 0;   // usable (BC-truncated) chain length
    uint32_t    ticksWaited   = 0;   // phase-2 attempts; TTL'd so a wedged
                                     // copy queue can't pin the entry forever
    uint64_t    fenceTicket   = 0;   // BsExtraction::ReadbackFenceTicket
    uint64_t    lastTouchFrame = 0;  // last frame any caller polled this entry;
                                     // abandoned entries (drawable evicted mid-
                                     // readback) are swept when capacity is hit
};

static std::unordered_map<uint64_t, PendingReadback> g_pendingReadbacks;

// ---- Staging pool ([Performance] ReadbackStagingPoolMiB) ----
// Every readback used to create its own staging texture (a driver
// allocation on the game's render thread) and drop it after one use.
// Finished stagings are parked here by shape (size, mips, format) and reused
// by the next readback of the same shape. Only stagings whose copies are
// known finished (fully read) are parked. Bounded by the setting; 0 = off.
namespace {
struct StagingShape {
    uint32_t w, h, mips;
    DXGI_FORMAT fmt;
    bool operator==(const StagingShape& o) const {
        return w == o.w && h == o.h && mips == o.mips && fmt == o.fmt;
    }
};
struct StagingShapeHash {
    size_t operator()(const StagingShape& s) const {
        return (size_t)s.w * 0x9E3779B97F4A7C15ull ^ ((size_t)s.h << 20) ^
               ((size_t)s.mips << 40) ^ ((size_t)s.fmt << 48);
    }
};
std::unordered_map<StagingShape, std::vector<Microsoft::WRL::ComPtr<ID3D11Texture2D>>,
                   StagingShapeHash> g_stagingPool;
size_t   g_stagingPoolBytes = 0;
uint64_t g_stagingPoolHits = 0, g_stagingPoolMisses = 0;
}  // namespace

// ---- Readback fence (see BsExtraction::ReadbackFenceTicket) ----
namespace {
struct ReadbackFence {
    ID3D11Device* device = nullptr;  // identity only; not owned
    std::deque<std::pair<Microsoft::WRL::ComPtr<ID3D11Query>, uint64_t>> inflight;
    std::vector<Microsoft::WRL::ComPtr<ID3D11Query>> spare;
    uint64_t nextGen      = 1;      // generation the next End() will signal
    uint64_t completedGen = 0;      // every ticket <= this may be mapped
    bool     copiesQueued = false;  // a ticket was handed out since the last End()
};
ReadbackFence g_rbFence;

void RbFenceBind(ID3D11Device* device)
{
    if (g_rbFence.device == device) return;
    // A different device (never expected): forget the old queries and let
    // every outstanding ticket through -- Map DO_NOT_WAIT still guards it.
    g_rbFence.inflight.clear();
    g_rbFence.spare.clear();
    g_rbFence.completedGen = g_rbFence.nextGen;
    g_rbFence.nextGen += 1;
    g_rbFence.copiesQueued = false;
    g_rbFence.device = device;
}

void RbFenceIssue(ID3D11Device* device)
{
    if (!g_rbFence.copiesQueued) return;
    g_rbFence.copiesQueued = false;
    const uint64_t gen = g_rbFence.nextGen++;
    Microsoft::WRL::ComPtr<ID3D11Query> q;
    if (!g_rbFence.spare.empty()) {
        q = std::move(g_rbFence.spare.back());
        g_rbFence.spare.pop_back();
    } else {
        D3D11_QUERY_DESC qd = {};
        qd.Query = D3D11_QUERY_EVENT;
        if (FAILED(device->CreateQuery(&qd, &q)) || !q) {
            g_rbFence.completedGen = gen;  // no fence: fall back to Map polling
            return;
        }
    }
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx;
    device->GetImmediateContext(&ctx);
    if (!ctx) { g_rbFence.completedGen = gen; return; }
    ctx->End(q.Get());
    g_rbFence.inflight.emplace_back(std::move(q), gen);
}

void RbFencePoll(ID3D11Device* device)
{
    if (g_rbFence.inflight.empty()) return;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx;
    device->GetImmediateContext(&ctx);
    if (!ctx) return;
    while (!g_rbFence.inflight.empty()) {
        auto& front = g_rbFence.inflight.front();
        const HRESULT hr = ctx->GetData(front.first.Get(), nullptr, 0,
                                        D3D11_ASYNC_GETDATA_DONOTFLUSH);
        if (hr == S_FALSE) break;  // not signaled yet; later ones can't be either
        // S_OK, or an error (lost query): either way stop gating on it.
        g_rbFence.completedGen = front.second;
        if (hr == S_OK) g_rbFence.spare.push_back(std::move(front.first));
        g_rbFence.inflight.pop_front();
    }
}
}  // namespace

uint64_t BsExtraction::ReadbackFenceTicket(ID3D11Device* device)
{
    RbFenceBind(device);
    g_rbFence.copiesQueued = true;
    return g_rbFence.nextGen;
}

bool BsExtraction::ReadbackFenceReached(ID3D11Device* device, uint64_t ticket)
{
    if (!device) return true;
    RbFenceBind(device);
    if (ticket >= g_rbFence.nextGen) {
        // Not issued yet. With ReadbackFenceAfterPresent the End() waits for
        // the post-Present issue: issuing here would force the mid-frame
        // flush that setting exists to avoid.
        if (g_config.readbackFenceAfterPresent) return false;
        RbFenceIssue(device);
    }
    RbFencePoll(device);
    return ticket <= g_rbFence.completedGen;
}

void BsExtraction::FlushReadbackFence(ID3D11Device* device)
{
    if (!device || g_rbFence.device != device) return;
    RbFenceIssue(device);
}

// Bound VRAM parked in staging during load bursts. Excess textures stay
// unresolved and start their copies on a later tick via the resolver retry.
// Sizing: a fresh area resolves hundreds of unique texture variants, and a
// pipeline slot turns over in ~2-3 ticks, so the cap directly sets scene
// pop-in time (32 slots measured ~20s of visible pop-in; the staging VRAM is
// transient -- a 1K BC7 chain is ~1.4MB, so even 256 in flight is a few
// hundred MB that drains within a second or two). Ini-tunable via
// [Performance] MaxPendingTextureReadbacks.
static constexpr size_t   kDefaultMaxPendingReadbacks = 256;
static size_t MaxPendingReadbacks() {
    return g_config.maxPendingTextureReadbacks > 0
        ? (size_t)g_config.maxPendingTextureReadbacks
        : kDefaultMaxPendingReadbacks;
}
// Phase-2 attempts before an entry is abandoned (a copy that hasn't landed
// after ~10s of ticks means the caller stopped retrying or the queue died).
static constexpr uint32_t kPendingReadbackTTL  = 600;

static ReadbackStatus ReadbackAllMipsAsync(ID3D11Device* device,
                                           ID3D11Texture2D* tex2D,
                                           uint64_t cacheKey,
                                           std::vector<ExtractedTexture>& outMips)
{
    using Microsoft::WRL::ComPtr;

    ComPtr<ID3D11DeviceContext> ctx;
    device->GetImmediateContext(&ctx);
    if (!ctx) return ReadbackStatus::Failed;

    const uint64_t nowFrame = Diagnostics::CurrentFrameIndex();

    auto pendingIt = g_pendingReadbacks.find(cacheKey);
    if (pendingIt == g_pendingReadbacks.end()) {
        // ---- Phase 1: queue the copies, park the staging. ----
        RESOLVE_STEP(ResolveTiming::kReadbackIssue, "ReadbackIssue");
        if (g_pendingReadbacks.size() >= MaxPendingReadbacks()) {
            // Sweep abandoned entries (drawable evicted mid-readback, so no
            // caller polls them again). Without this, a full map of abandoned
            // entries would block every future readback permanently.
            for (auto it2 = g_pendingReadbacks.begin(); it2 != g_pendingReadbacks.end();) {
                if (nowFrame - it2->second.lastTouchFrame > kPendingReadbackTTL) {
                    it2 = g_pendingReadbacks.erase(it2);
                } else {
                    ++it2;
                }
            }
            if (g_pendingReadbacks.size() >= MaxPendingReadbacks()) {
                return ReadbackStatus::Pending;
            }
        }

        D3D11_TEXTURE2D_DESC desc;
        tex2D->GetDesc(&desc);

        if (ComputeMip0Size(desc.Width, desc.Height, desc.Format) == 0) {
            _MESSAGE("FO4RemixPlugin: ReadbackAllMipsAsync - unsupported DXGI format %u, skipping",
                     (unsigned)desc.Format);
            return ReadbackStatus::Failed;
        }

        const uint32_t srcMipCount = desc.MipLevels > 0 ? desc.MipLevels : 1;
        uint32_t blockSize = 0;
        const bool isBC = IsBlockCompressed(desc.Format, blockSize);

        // Upload-resolution cap: skip the leading mips that exceed
        // [Materials] MaxTextureDimension. With 4K texture mods resident at
        // load, full-chain uploads put ~4x the intended bytes in the Remix
        // material-texture pool (2026-07-11: materialTex hit 11.4 GiB and
        // paged the whole process out of the adapter budget). The engine's
        // own chain already contains the smaller mips -- no resampling, the
        // readback simply starts lower. Also 4x less readback bandwidth,
        // decode work, and CPU cache per capped texture.
        uint32_t firstMip = 0;
        if (g_config.maxTextureDimension > 0) {
            while (firstMip + 1 < srcMipCount) {
                uint32_t w = desc.Width  >> firstMip; if (w == 0) w = 1;
                uint32_t h = desc.Height >> firstMip; if (h == 0) h = 1;
                if (w <= g_config.maxTextureDimension &&
                    h <= g_config.maxTextureDimension) break;
                ++firstMip;
            }
        }
        uint32_t topW = desc.Width  >> firstMip; if (topW == 0) topW = 1;
        uint32_t topH = desc.Height >> firstMip; if (topH == 0) topH = 1;

        uint32_t usableMips = 0;
        for (uint32_t i = firstMip; i < srcMipCount; i++) {
            uint32_t mipW = desc.Width  >> i; if (mipW == 0) mipW = 1;
            uint32_t mipH = desc.Height >> i; if (mipH == 0) mipH = 1;
            if (isBC && (mipW < 4 || mipH < 4)) break;
            usableMips++;
        }
        if (usableMips == 0) return ReadbackStatus::Failed;

        D3D11_TEXTURE2D_DESC stagingDesc = {};
        stagingDesc.Width              = topW;
        stagingDesc.Height             = topH;
        stagingDesc.MipLevels          = usableMips;
        stagingDesc.ArraySize          = 1;
        stagingDesc.Format             = desc.Format;
        stagingDesc.SampleDesc.Count   = 1;
        stagingDesc.SampleDesc.Quality = 0;
        stagingDesc.Usage              = D3D11_USAGE_STAGING;
        stagingDesc.BindFlags          = 0;
        stagingDesc.CPUAccessFlags     = D3D11_CPU_ACCESS_READ;

        ComPtr<ID3D11Texture2D> staging;
        const StagingShape shape{ topW, topH, usableMips, desc.Format };
        size_t stagingBytes = 0;
        for (uint32_t i = 0; i < usableMips; i++) {
            uint32_t mw = topW >> i; if (mw == 0) mw = 1;
            uint32_t mh = topH >> i; if (mh == 0) mh = 1;
            stagingBytes += ComputeMip0Size(mw, mh, desc.Format);
        }
        if (g_config.readbackStagingPoolMiB > 0) {
            auto poolIt = g_stagingPool.find(shape);
            if (poolIt != g_stagingPool.end() && !poolIt->second.empty()) {
                staging = std::move(poolIt->second.back());
                poolIt->second.pop_back();
                g_stagingPoolBytes -= (std::min)(g_stagingPoolBytes, stagingBytes);
                ++g_stagingPoolHits;
            } else {
                ++g_stagingPoolMisses;
            }
        } else if (!g_stagingPool.empty()) {
            g_stagingPool.clear();  // switched off live: free what is parked
            g_stagingPoolBytes = 0;
        }
        HRESULT hr = S_OK;
        if (!staging) hr = device->CreateTexture2D(&stagingDesc, nullptr, &staging);
        if (FAILED(hr)) {
            _MESSAGE("FO4RemixPlugin: ReadbackAllMipsAsync - staging CreateTexture2D failed hr=0x%08X",
                     (unsigned)hr);
            return ReadbackStatus::Failed;
        }
        {
            static uint64_t s_poolLog = 0;
            if (g_config.readbackStagingPoolMiB > 0 && (++s_poolLog % 2000) == 0) {
                _MESSAGE("FO4RemixPlugin: [StagingPool] hits=%llu misses=%llu parked=%.1f MiB",
                         (unsigned long long)g_stagingPoolHits,
                         (unsigned long long)g_stagingPoolMisses,
                         g_stagingPoolBytes / (1024.0 * 1024.0));
            }
        }

        // Queue all copies; the D3D11 runtime holds a reference on both
        // resources until the commands execute, so the engine freeing the
        // source texture later is safe. Source mips are offset by firstMip
        // when the resolution cap dropped the top of the chain.
        for (uint32_t i = 0; i < usableMips; i++) {
            ctx->CopySubresourceRegion(staging.Get(), i, 0, 0, 0, tex2D,
                                       firstMip + i, nullptr);
        }

        PendingReadback pr;
        pr.staging        = staging;
        pr.format         = desc.Format;
        pr.width          = topW;
        pr.height         = topH;
        pr.mipCount       = usableMips;
        pr.lastTouchFrame = nowFrame;
        pr.fenceTicket    = BsExtraction::ReadbackFenceTicket(device);
        g_pendingReadbacks.emplace(cacheKey, std::move(pr));
        return ReadbackStatus::Pending;
    }

    // ---- Phase 2: non-blocking poll, then drain the chain. ----
    RESOLVE_STEP(ResolveTiming::kReadbackMap, "ReadbackMap");
    PendingReadback& pr = pendingIt->second;
    pr.lastTouchFrame = nowFrame;

    // Map only after the GPU has finished the copies (see ReadbackFence).
    if (!BsExtraction::ReadbackFenceReached(device, pr.fenceTicket)) {
        if (++pr.ticksWaited > kPendingReadbackTTL) {
            g_pendingReadbacks.erase(pendingIt);
            return ReadbackStatus::Failed;
        }
        return ReadbackStatus::Pending;
    }

    D3D11_MAPPED_SUBRESOURCE mapped = {};
    HRESULT hr = ctx->Map(pr.staging.Get(), 0, D3D11_MAP_READ,
                          D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
    if (hr == DXGI_ERROR_WAS_STILL_DRAWING) {
        if (++pr.ticksWaited > kPendingReadbackTTL) {
            g_pendingReadbacks.erase(pendingIt);
            return ReadbackStatus::Failed;
        }
        return ReadbackStatus::Pending;
    }
    if (FAILED(hr)) {
        _MESSAGE("FO4RemixPlugin: ReadbackAllMipsAsync - Map failed hr=0x%08X", (unsigned)hr);
        g_pendingReadbacks.erase(pendingIt);
        return ReadbackStatus::Failed;
    }

    uint32_t blockSize = 0;
    const bool bc = IsBlockCompressed(pr.format, blockSize);

    outMips.clear();
    outMips.reserve(pr.mipCount);

    // Mip 0 mapped without waiting, so every queued copy in the chain has
    // completed (single in-order command stream) -- mips 1+ map instantly.
    for (uint32_t i = 0; i < pr.mipCount; i++) {
        uint32_t mipW = pr.width  >> i; if (mipW == 0) mipW = 1;
        uint32_t mipH = pr.height >> i; if (mipH == 0) mipH = 1;

        if (i > 0) {
            hr = ctx->Map(pr.staging.Get(), i, D3D11_MAP_READ, 0, &mapped);
            if (FAILED(hr)) {
                _MESSAGE("FO4RemixPlugin: ReadbackAllMipsAsync - Map mip=%u failed hr=0x%08X",
                         i, (unsigned)hr);
                outMips.clear();
                g_pendingReadbacks.erase(pendingIt);
                return ReadbackStatus::Failed;
            }
        }

        uint32_t numRows;       // scanline-rows (or block-rows for BC)
        uint32_t expectedPitch; // tight row pitch
        if (bc) {
            uint32_t bw = (mipW + 3) / 4; if (bw < 1) bw = 1;
            uint32_t bh = (mipH + 3) / 4; if (bh < 1) bh = 1;
            numRows       = bh;
            expectedPitch = bw * blockSize;
        } else {
            numRows       = mipH;
            const uint32_t pixelBytes = SmallFormats::PixelBytes(pr.format);
            expectedPitch = mipW * (pixelBytes ? pixelBytes : 4);
        }

        ExtractedTexture mip;
        mip.pixels.resize(ComputeMip0Size(mipW, mipH, pr.format));
        const uint8_t* src = static_cast<const uint8_t*>(mapped.pData);
        uint8_t* dst = mip.pixels.data();
        for (uint32_t row = 0; row < numRows; row++) {
            memcpy(dst, src, expectedPitch);
            src += mapped.RowPitch;
            dst += expectedPitch;
        }
        ctx->Unmap(pr.staging.Get(), i);

        mip.width      = mipW;
        mip.height     = mipH;
        mip.dxgiFormat = pr.format;
        mip.mipLevels  = 1;
        if (SmallFormats::PixelBytes(pr.format) != 0) {
            std::vector<uint8_t> rgba((size_t)mipW * mipH * 4);
            SmallFormats::ToRgba8(pr.format, mip.pixels.data(), mipW * mipH, rgba.data());
            mip.pixels = std::move(rgba);
            mip.dxgiFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
        }
        outMips.push_back(std::move(mip));
    }

    // Every copy into this staging has finished and it is fully unmapped:
    // park it for the next readback of the same shape, within the budget.
    if (g_config.readbackStagingPoolMiB > 0 && pr.staging) {
        size_t bytes = 0;
        for (uint32_t i = 0; i < pr.mipCount; i++) {
            uint32_t mw = pr.width >> i;  if (mw == 0) mw = 1;
            uint32_t mh = pr.height >> i; if (mh == 0) mh = 1;
            bytes += ComputeMip0Size(mw, mh, pr.format);
        }
        const size_t cap = (size_t)g_config.readbackStagingPoolMiB << 20;
        // Full: start over rather than let old shapes pin the budget.
        if (g_stagingPoolBytes + bytes > cap) {
            g_stagingPool.clear();
            g_stagingPoolBytes = 0;
        }
        if (bytes <= cap) {
            g_stagingPool[StagingShape{ pr.width, pr.height, pr.mipCount, pr.format }]
                .push_back(std::move(pr.staging));
            g_stagingPoolBytes += bytes;
        }
    }
    g_pendingReadbacks.erase(pendingIt);
    return outMips.empty() ? ReadbackStatus::Failed : ReadbackStatus::Ready;
}

// Runtime-format gamma test (defined with the LUT helpers below; needed here
// so the decompressors can preserve the source's sRGB designation).
namespace { bool IsSrgbColorFormat(DXGI_FORMAT f); }

// ---------------------------------------------------------------------------
// BC1/BC3 decode helpers — decompress a 4x4 block to RGBA8
// ---------------------------------------------------------------------------
// `forceFourColor`: BC2/BC3 color blocks are ALWAYS 4-color mode per the
// D3D spec (the c0<=c1 3-color+transparent mode is BC1-only), and encoders
// exploit that by emitting unordered endpoints -- decoding them with BC1
// rules corrupts those blocks (wrong color3 + phantom transparency).
static void DecodeBC1ColorBlock(const uint8_t* block, uint8_t out[4][4][4],
                                bool forceFourColor = false)
{
    uint16_t c0 = block[0] | (block[1] << 8);
    uint16_t c1 = block[2] | (block[3] << 8);

    uint8_t colors[4][4];
    colors[0][0] = ((c0 >> 11) & 0x1F) * 255 / 31;
    colors[0][1] = ((c0 >>  5) & 0x3F) * 255 / 63;
    colors[0][2] = ( c0        & 0x1F) * 255 / 31;
    colors[0][3] = 255;
    colors[1][0] = ((c1 >> 11) & 0x1F) * 255 / 31;
    colors[1][1] = ((c1 >>  5) & 0x3F) * 255 / 63;
    colors[1][2] = ( c1        & 0x1F) * 255 / 31;
    colors[1][3] = 255;

    if (forceFourColor || c0 > c1) {
        for (int i = 0; i < 3; i++) {
            colors[2][i] = (2 * colors[0][i] + colors[1][i] + 1) / 3;
            colors[3][i] = (colors[0][i] + 2 * colors[1][i] + 1) / 3;
        }
        colors[2][3] = 255;
        colors[3][3] = 255;
    } else {
        // 1-bit-alpha mode: index 3 is TRANSPARENT black per the BC1 spec.
        // Decoding it opaque (the pre-2026-07-10 behavior) turned every
        // self-decoded BC1 cutout (foliage atlases through the bake paths)
        // into solid black holes. Callers that synthesize their own alpha
        // (DiffuseAlphaFromLuminance, BC2/BC3 explicit alpha) overwrite
        // this anyway.
        for (int i = 0; i < 3; i++) {
            colors[2][i] = (colors[0][i] + colors[1][i]) / 2;
            colors[3][i] = 0;
        }
        colors[2][3] = 255;
        colors[3][3] = 0;
    }

    uint32_t indices = block[4] | (block[5] << 8) | (block[6] << 16) | (block[7] << 24);
    for (int y = 0; y < 4; y++) {
        for (int x = 0; x < 4; x++) {
            int idx = indices & 3;
            indices >>= 2;
            out[y][x][0] = colors[idx][0];
            out[y][x][1] = colors[idx][1];
            out[y][x][2] = colors[idx][2];
            out[y][x][3] = colors[idx][3];
        }
    }
}

static void DecodeBC3AlphaBlock(const uint8_t* block, uint8_t alphas[4][4])
{
    uint8_t a0 = block[0], a1 = block[1];
    uint8_t palette[8];
    palette[0] = a0;
    palette[1] = a1;
    if (a0 > a1) {
        for (int i = 1; i <= 6; i++)
            palette[i + 1] = ((7 - i) * a0 + i * a1 + 3) / 7;
    } else {
        for (int i = 1; i <= 4; i++)
            palette[i + 1] = ((5 - i) * a0 + i * a1 + 2) / 5;
        palette[6] = 0;
        palette[7] = 255;
    }

    uint64_t bits = 0;
    for (int i = 2; i < 8; i++)
        bits |= (uint64_t)block[i] << ((i - 2) * 8);

    for (int y = 0; y < 4; y++)
        for (int x = 0; x < 4; x++) {
            alphas[y][x] = palette[bits & 7];
            bits >>= 3;
        }
}

// Decompress a BC2 (DXT3) texture to R8G8B8A8
// BC2 = 8 bytes explicit 4-bit alpha + 8 bytes BC1 color per 4x4 block
static bool DecompressBC2(ExtractedTexture& tex)
{
    bool isBC2 = (tex.dxgiFormat == DXGI_FORMAT_BC2_UNORM ||
                  tex.dxgiFormat == DXGI_FORMAT_BC2_UNORM_SRGB ||
                  tex.dxgiFormat == DXGI_FORMAT_BC2_TYPELESS);
    if (!isBC2) return false;

    uint32_t bw = (tex.width + 3) / 4;
    uint32_t bh = (tex.height + 3) / 4;

    std::vector<uint8_t> rgba(tex.width * tex.height * 4);
    const uint8_t* src = tex.pixels.data();

    for (uint32_t by = 0; by < bh; by++) {
        for (uint32_t bx = 0; bx < bw; bx++) {
            // First 8 bytes: explicit 4-bit alpha for each of the 16 pixels
            uint8_t alphas[4][4];
            for (int y = 0; y < 4; y++) {
                uint8_t lo = src[y * 2];
                uint8_t hi = src[y * 2 + 1];
                alphas[y][0] = (lo & 0x0F) | ((lo & 0x0F) << 4);
                alphas[y][1] = (lo >> 4)   | ((lo >> 4) << 4);
                alphas[y][2] = (hi & 0x0F) | ((hi & 0x0F) << 4);
                alphas[y][3] = (hi >> 4)   | ((hi >> 4) << 4);
            }

            // Next 8 bytes: BC1-layout color block (always 4-color for BC2)
            uint8_t block[4][4][4];
            DecodeBC1ColorBlock(src + 8, block, /*forceFourColor=*/true);

            // Combine color + alpha
            for (int y = 0; y < 4; y++) {
                for (int x = 0; x < 4; x++)
                    block[y][x][3] = alphas[y][x];
            }

            src += 16;

            // Write pixels
            for (int y = 0; y < 4; y++) {
                uint32_t py = by * 4 + y;
                if (py >= tex.height) continue;
                for (int x = 0; x < 4; x++) {
                    uint32_t px = bx * 4 + x;
                    if (px >= tex.width) continue;
                    uint32_t offset = (py * tex.width + px) * 4;
                    memcpy(&rgba[offset], block[y][x], 4);
                }
            }
        }
    }

    tex.pixels = std::move(rgba);
    // Preserve the source's gamma designation: the decoded bytes are still
    // sRGB-encoded when the source was sRGB, and tagging them UNORM made
    // Remix read them as linear (washed-out albedo on every decode path).
    tex.dxgiFormat = IsSrgbColorFormat((DXGI_FORMAT)tex.dxgiFormat)
        ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
    return true;
}

// Signed variant of the BC3/BC4 alpha-style block for BC5_SNORM: endpoints
// and palette are int8, remapped to [0,255] with -127 -> 0, 127 -> 255 so
// downstream v/255*2-1 math lands on the authored signed value. (Unsigned
// decode of SNORM data produced garbage normals.)
static void DecodeBC4SignedBlock(const uint8_t* block, uint8_t out[4][4])
{
    auto clampS8 = [](int v) { return v < -127 ? -127 : v; };  // -128 == -127 per spec
    const int a0 = clampS8((int8_t)block[0]);
    const int a1 = clampS8((int8_t)block[1]);
    int palette[8];
    palette[0] = a0;
    palette[1] = a1;
    if (a0 > a1) {
        for (int i = 1; i <= 6; i++)
            palette[i + 1] = ((7 - i) * a0 + i * a1) / 7;
    } else {
        for (int i = 1; i <= 4; i++)
            palette[i + 1] = ((5 - i) * a0 + i * a1) / 5;
        palette[6] = -127;
        palette[7] = 127;
    }

    uint64_t bits = 0;
    for (int i = 2; i < 8; i++)
        bits |= (uint64_t)block[i] << ((i - 2) * 8);

    for (int y = 0; y < 4; y++)
        for (int x = 0; x < 4; x++) {
            const int s = palette[bits & 7];              // [-127, 127]
            out[y][x] = (uint8_t)(((s + 127) * 255 + 127) / 254);
            bits >>= 3;
        }
}

// Unified BC1/BC3/BC4/BC5 block decompression with per-pixel transform
enum class BCTransform { None, InvertRGB, NormalReconstructZ };

static bool DecompressBC(ExtractedTexture& tex, BCTransform transform)
{
    bool isBC1 = (tex.dxgiFormat == DXGI_FORMAT_BC1_UNORM ||
                  tex.dxgiFormat == DXGI_FORMAT_BC1_UNORM_SRGB ||
                  tex.dxgiFormat == DXGI_FORMAT_BC1_TYPELESS);
    bool isBC3 = (tex.dxgiFormat == DXGI_FORMAT_BC3_UNORM ||
                  tex.dxgiFormat == DXGI_FORMAT_BC3_UNORM_SRGB ||
                  tex.dxgiFormat == DXGI_FORMAT_BC3_TYPELESS);
    bool isBC4 = (tex.dxgiFormat == DXGI_FORMAT_BC4_UNORM ||
                  tex.dxgiFormat == DXGI_FORMAT_BC4_TYPELESS);
    bool isBC5 = (tex.dxgiFormat == DXGI_FORMAT_BC5_UNORM ||
                  tex.dxgiFormat == DXGI_FORMAT_BC5_SNORM ||
                  tex.dxgiFormat == DXGI_FORMAT_BC5_TYPELESS);
    const bool isBC5Signed = tex.dxgiFormat == DXGI_FORMAT_BC5_SNORM;

    if (!isBC1 && !isBC3 && !isBC4 && !isBC5) return false;

    uint32_t bw = (tex.width + 3) / 4;
    uint32_t bh = (tex.height + 3) / 4;
    uint32_t blockSize = (isBC1 || isBC4) ? 8 : 16;

    std::vector<uint8_t> rgba(tex.width * tex.height * 4);
    const uint8_t* src = tex.pixels.data();

    for (uint32_t by = 0; by < bh; by++) {
        for (uint32_t bx = 0; bx < bw; bx++) {
            uint8_t block[4][4][4]; // [y][x][rgba]

            if (isBC4) {
                // BC4: one alpha-style block, single channel. Replicate to
                // RGB (grayscale masks read the same from any channel).
                uint8_t rChan[4][4];
                DecodeBC3AlphaBlock(src, rChan);
                for (int y = 0; y < 4; y++)
                    for (int x = 0; x < 4; x++) {
                        const uint8_t v = (transform == BCTransform::InvertRGB)
                            ? (uint8_t)(255 - rChan[y][x]) : rChan[y][x];
                        block[y][x][0] = v;
                        block[y][x][1] = v;
                        block[y][x][2] = v;
                        block[y][x][3] = 255;
                    }
            } else if (isBC5) {
                // BC5: two alpha-style blocks for R and G channels
                uint8_t rChan[4][4], gChan[4][4];
                if (isBC5Signed) {
                    DecodeBC4SignedBlock(src, rChan);
                    DecodeBC4SignedBlock(src + 8, gChan);
                } else {
                    DecodeBC3AlphaBlock(src, rChan);
                    DecodeBC3AlphaBlock(src + 8, gChan);
                }

                if (transform == BCTransform::InvertRGB) {
                    // R=specular, G=smoothness. Invert G to get roughness.
                    for (int y = 0; y < 4; y++)
                        for (int x = 0; x < 4; x++) {
                            uint8_t roughness = 255 - gChan[y][x];
                            block[y][x][0] = roughness;
                            block[y][x][1] = roughness;
                            block[y][x][2] = roughness;
                            block[y][x][3] = 255;
                        }
                } else {
                    // NormalReconstructZ (or None): reconstruct Z from R,G
                    for (int y = 0; y < 4; y++)
                        for (int x = 0; x < 4; x++) {
                            float nx = rChan[y][x] / 255.0f * 2.0f - 1.0f;
                            float ny = gChan[y][x] / 255.0f * 2.0f - 1.0f;
                            float nz2 = 1.0f - nx * nx - ny * ny;
                            float nz = nz2 > 0.0f ? sqrtf(nz2) : 0.0f;
                            block[y][x][0] = rChan[y][x];
                            block[y][x][1] = gChan[y][x];
                            block[y][x][2] = (uint8_t)(nz * 127.5f + 127.5f);
                            block[y][x][3] = 255;
                        }
                }
            } else if (isBC3) {
                uint8_t alphas[4][4];
                DecodeBC3AlphaBlock(src, alphas);
                DecodeBC1ColorBlock(src + 8, block, /*forceFourColor=*/true);
                for (int y = 0; y < 4; y++)
                    for (int x = 0; x < 4; x++)
                        block[y][x][3] = alphas[y][x];
            } else {
                DecodeBC1ColorBlock(src, block);
            }
            src += blockSize;

            // Write decoded pixels to output buffer
            if (transform == BCTransform::InvertRGB && !isBC5 && !isBC4) {
                // Invert RGB for BC1/BC3 (BC4/BC5 already handled above)
                for (int y = 0; y < 4; y++) {
                    uint32_t py = by * 4 + y;
                    if (py >= tex.height) continue;
                    for (int x = 0; x < 4; x++) {
                        uint32_t px = bx * 4 + x;
                        if (px >= tex.width) continue;
                        uint32_t offset = (py * tex.width + px) * 4;
                        rgba[offset + 0] = 255 - block[y][x][0]; // invert R
                        rgba[offset + 1] = 255 - block[y][x][1]; // invert G
                        rgba[offset + 2] = 255 - block[y][x][2]; // invert B
                        rgba[offset + 3] = block[y][x][3];       // keep A
                    }
                }
            } else {
                // No transform, or BC4/BC5 already transformed above
                for (int y = 0; y < 4; y++) {
                    uint32_t py = by * 4 + y;
                    if (py >= tex.height) continue;
                    for (int x = 0; x < 4; x++) {
                        uint32_t px = bx * 4 + x;
                        if (px >= tex.width) continue;
                        uint32_t offset = (py * tex.width + px) * 4;
                        memcpy(&rgba[offset], block[y][x], 4);
                    }
                }
            }
        }
    }

    tex.pixels = std::move(rgba);
    // Preserve the source's gamma designation for COLOR decodes: the bytes
    // stay sRGB-encoded when the source was sRGB, and the old unconditional
    // UNORM tag made Remix read them as linear -> washed-out albedo on every
    // tint/palette/lum-floor/cutout bake. Data decodes (roughness invert,
    // normal reconstruct; BC4/BC5 sources are UNORM anyway) keep UNORM.
    tex.dxgiFormat = (transform == BCTransform::None &&
                      IsSrgbColorFormat((DXGI_FORMAT)tex.dxgiFormat))
        ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
    return true;
}

// Decompress a BC7 texture to RGBA8 via the vendored bcdec decoder
// (bcdec_bc7.h). BC7 used to be pass-through-only: it displays fine
// compressed, but every per-pixel transform (palette LUT remap, tint bake,
// smoothness->roughness inversion, octahedral normal encode, luminance
// floor) DECLINED on it -- BC7 smoothness maps shipped un-inverted (shiny/
// dull flipped) and BC7 diffuses lost their tints. Preserves the source's
// sRGB designation like DecompressBC.
static bool DecompressBC7(ExtractedTexture& tex)
{
    const bool isBC7 = (tex.dxgiFormat == DXGI_FORMAT_BC7_UNORM ||
                        tex.dxgiFormat == DXGI_FORMAT_BC7_UNORM_SRGB ||
                        tex.dxgiFormat == DXGI_FORMAT_BC7_TYPELESS);
    if (!isBC7) return false;

    const uint32_t bw = (tex.width + 3) / 4;
    const uint32_t bh = (tex.height + 3) / 4;
    std::vector<uint8_t> rgba((size_t)tex.width * tex.height * 4);
    const uint8_t* src = tex.pixels.data();

    for (uint32_t by = 0; by < bh; ++by) {
        for (uint32_t bx = 0; bx < bw; ++bx, src += 16) {
            if (bx * 4 + 4 <= tex.width && by * 4 + 4 <= tex.height) {
                // Interior block: decode straight into the output rows.
                uint8_t* dst = rgba.data() +
                    ((size_t)by * 4 * tex.width + (size_t)bx * 4) * 4;
                bcdec_bc7(src, dst, (int)(tex.width * 4));
            } else {
                // Edge block of a non-multiple-of-4 mip: bcdec writes full
                // 4x4 rows, so decode into scratch and copy what's in range.
                uint8_t scratch[4][4][4];
                bcdec_bc7(src, scratch, 16);
                for (uint32_t y = 0; y < 4; ++y) {
                    const uint32_t py = by * 4 + y;
                    if (py >= tex.height) break;
                    for (uint32_t x = 0; x < 4; ++x) {
                        const uint32_t px = bx * 4 + x;
                        if (px >= tex.width) continue;
                        memcpy(&rgba[((size_t)py * tex.width + px) * 4],
                               scratch[y][x], 4);
                    }
                }
            }
        }
    }

    tex.pixels = std::move(rgba);
    tex.dxgiFormat = IsSrgbColorFormat((DXGI_FORMAT)tex.dxgiFormat)
        ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
    return true;
}

// Invert an uncompressed RGBA texture in-place (smoothness → roughness)
static void InvertUncompressed(ExtractedTexture& tex)
{
    for (uint32_t i = 0; i < tex.width * tex.height; i++) {
        tex.pixels[i * 4 + 0] = 255 - tex.pixels[i * 4 + 0];
        tex.pixels[i * 4 + 1] = 255 - tex.pixels[i * 4 + 1];
        tex.pixels[i * 4 + 2] = 255 - tex.pixels[i * 4 + 2];
        // leave alpha
    }
}

bool Bc1HasTransparentTexels(const uint8_t* blocks, size_t bytes)
{
    for (size_t o = 0; o + 8 <= bytes; o += 8) {
        const uint16_t c0 = (uint16_t)(blocks[o] | (blocks[o + 1] << 8));
        const uint16_t c1 = (uint16_t)(blocks[o + 2] | (blocks[o + 3] << 8));
        if (c0 > c1) continue;  // four-colour block: every texel is opaque
        uint32_t idx = (uint32_t)blocks[o + 4] | ((uint32_t)blocks[o + 5] << 8) |
                       ((uint32_t)blocks[o + 6] << 16) | ((uint32_t)blocks[o + 7] << 24);
        for (int i = 0; i < 16; ++i, idx >>= 2)
            if ((idx & 3) == 3) return true;
    }
    return false;
}

static bool IsBC1Format(uint32_t f)
{
    return f == DXGI_FORMAT_BC1_UNORM || f == DXGI_FORMAT_BC1_UNORM_SRGB || f == DXGI_FORMAT_BC1_TYPELESS;
}

bool UsesLuminanceAlpha(bool isLodGeometry, const char* diffuseName)
{
    if (isLodGeometry) return true;
    if (!diffuseName || !diffuseName[0]) return false;
    // Lower case, forward slashes as backslashes, one leading backslash.
    char path[260];
    path[0] = '\\';
    size_t n = 0;
    for (; diffuseName[n] && n + 2 < sizeof(path); ++n) {
        const char c = diffuseName[n];
        path[n + 1] = c == '/' ? '\\' : (char)std::tolower((unsigned char)c);
    }
    path[n + 1] = '\0';
    if (std::strstr(path, "\\textures\\lod\\") || std::strncmp(path, "\\lod\\", 5) == 0) return true;
    const char* terrain = std::strstr(path, "\\terrain\\");
    return terrain && std::strstr(terrain, "\\objects\\") != nullptr;
}

// Synthesize alpha = max(R,G,B) for diffuse textures whose authored alpha
// channel is unreliable for cutout. BGS LOD foliage atlases (Commonwealth.
// Objects.DDS) are BC1 with no alpha at all; vanilla DX11's rasterizer hides
// this because cutout regions render as dark blobs that blend into the
// distance, but Remix's path tracer applies our converted-from-smoothness
// roughness map at those pixels and produces mirror-reflective rectangles
// where vanilla showed dark.
//
// A BC1 texture with transparent texels (1-bit punch-through alpha, as FO76
// foliage cards are stored) has a real cutout: `bc1Cutout` keeps that
// decoded alpha, which is what the game's alpha test sees. Luminance would
// cut away every dark leaf texel below the alpha test reference.
//
// `forceForBC3` controls behavior on BC3/BC7/RGBA8 inputs:
//   false (default): no-op for non-BC1, preserves their authored alpha
//   true: ALSO decompress + overwrite alpha for BC3 inputs. Used for
//         decal-tagged surfaces, where BGS sometimes packs non-cutout data
//         in BC3.a so the authored alpha doesn't behave as a clean mask.
static void DiffuseAlphaFromLuminance_Apply(ExtractedTexture& tex, bool forceForBC3, bool bc1Cutout)
{
    bool isBC1 = IsBC1Format(tex.dxgiFormat);
    bool isBC3 = (tex.dxgiFormat == DXGI_FORMAT_BC3_UNORM ||
                  tex.dxgiFormat == DXGI_FORMAT_BC3_UNORM_SRGB ||
                  tex.dxgiFormat == DXGI_FORMAT_BC3_TYPELESS);

    if (!isBC1 && !(forceForBC3 && isBC3)) return;

    // Reuse DecompressBC with BCTransform::None to get RGBA8.
    if (!DecompressBC(tex, BCTransform::None)) return;
    if (isBC1 && bc1Cutout) return;  // decoded 1-bit alpha kept

    for (uint32_t i = 0; i < tex.width * tex.height; i++) {
        uint8_t r = tex.pixels[i * 4 + 0];
        uint8_t g = tex.pixels[i * 4 + 1];
        uint8_t b = tex.pixels[i * 4 + 2];
        // max(R,G,B) instead of perceptual luminance (0.299R+0.587G+0.114B):
        // BGS atlases pack the silhouette as "dark = cutout, any color = leaf",
        // so the brightest channel is the most reliable cutout signal. A
        // perceptual weighting would discard mid-bright red/blue pixels.
        uint8_t a = (r > g) ? (r > b ? r : b) : (g > b ? g : b);
        tex.pixels[i * 4 + 3] = a;
    }
}

// Hue-preserving luminance floor (metal-conversion albedo treatment).
// FO4 metal albedo is authored near-black (the vanilla look is built from
// specular + envmap on top), and Remix's metal BRDF takes F0 from albedo --
// black albedo means a black metal no matter what the metallic constant
// says. Pixels below the luminance floor are scaled up multiplicatively so
// their hue survives (rust stays rust-colored, just brighter); pixels
// already above the floor are untouched, so bright/painted regions keep
// their authored color. This is deliberately NOT a blend toward the
// material's spec tint -- that variant (506e5e7, reverted) dragged every
// classified surface toward the tint (white-washed weapons).
//
// Scale is capped at 6x to keep quantization noise in very dark texels from
// blowing up into confetti; whatever the cap leaves below the floor is
// topped up with a neutral (gray) fill. Alpha is untouched (cutouts
// survive).
// Multiply every pixel's RGB by an 8-bit tint (0xRRGGBB). FO4 tint materials
// (SkinTint / HairTint) author unpigmented/grayscale diffuse maps and let the
// shader multiply kTintColor at draw time; this bakes that multiply into the
// uploaded texture. Alpha untouched. BC inputs decompressed first (same
// contract as AlbedoLumFloor_Apply); BC7/other left as-is.
static void TintMultiply_Apply(ExtractedTexture& tex, uint32_t tintRGB)
{
    switch (tex.dxgiFormat) {
        case DXGI_FORMAT_BC1_UNORM: case DXGI_FORMAT_BC1_UNORM_SRGB: case DXGI_FORMAT_BC1_TYPELESS:
        case DXGI_FORMAT_BC3_UNORM: case DXGI_FORMAT_BC3_UNORM_SRGB: case DXGI_FORMAT_BC3_TYPELESS:
        case DXGI_FORMAT_BC5_UNORM: case DXGI_FORMAT_BC5_SNORM: case DXGI_FORMAT_BC5_TYPELESS:
            if (!DecompressBC(tex, BCTransform::None)) return;
            break;
        default:
            break;
    }
    const bool rgba = (tex.dxgiFormat == DXGI_FORMAT_R8G8B8A8_UNORM ||
                       tex.dxgiFormat == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
    const bool bgra = (tex.dxgiFormat == DXGI_FORMAT_B8G8R8A8_UNORM ||
                       tex.dxgiFormat == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB);
    if (!rgba && !bgra) {
        return;  // BC7/other: can't process without a decoder; leave as-is
    }
    const uint32_t tr = (tintRGB >> 16) & 0xFF;
    const uint32_t tg = (tintRGB >> 8) & 0xFF;
    const uint32_t tb = tintRGB & 0xFF;
    const uint32_t c0 = bgra ? tb : tr;   // channel 0 multiplier
    const uint32_t c2 = bgra ? tr : tb;   // channel 2 multiplier
    for (uint32_t i = 0; i < tex.width * tex.height; i++) {
        uint8_t* p = &tex.pixels[i * 4];
        p[0] = (uint8_t)((p[0] * c0 + 127u) / 255u);
        p[1] = (uint8_t)((p[1] * tg + 127u) / 255u);
        p[2] = (uint8_t)((p[2] * c2 + 127u) / 255u);
    }
}

static void AlbedoLumFloor_Apply(ExtractedTexture& tex, uint8_t lumFloor)
{
    // BC input: decompress to RGBA8 first (no channel transform).
    switch (tex.dxgiFormat) {
        case DXGI_FORMAT_BC1_UNORM: case DXGI_FORMAT_BC1_UNORM_SRGB: case DXGI_FORMAT_BC1_TYPELESS:
        case DXGI_FORMAT_BC3_UNORM: case DXGI_FORMAT_BC3_UNORM_SRGB: case DXGI_FORMAT_BC3_TYPELESS:
        case DXGI_FORMAT_BC5_UNORM: case DXGI_FORMAT_BC5_SNORM: case DXGI_FORMAT_BC5_TYPELESS:
            if (!DecompressBC(tex, BCTransform::None)) return;
            break;
        default:
            break;
    }
    const bool rgba = (tex.dxgiFormat == DXGI_FORMAT_R8G8B8A8_UNORM ||
                       tex.dxgiFormat == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
    const bool bgra = (tex.dxgiFormat == DXGI_FORMAT_B8G8R8A8_UNORM ||
                       tex.dxgiFormat == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB);
    if (!rgba && !bgra) {
        return;  // BC7/other: can't process without a decoder; leave as-is
    }

    // Rec.709 luma weights in /256 fixed point (54+183+19 = 256). Channel
    // order only swaps the R/B weights.
    const uint32_t wr = bgra ? 19u : 54u;
    const uint32_t wb = bgra ? 54u : 19u;
    constexpr uint32_t kMaxScaleFP = 6u * 256u;  // 6x cap, 8.8 fixed point

    const uint32_t floorL = lumFloor;
    for (uint32_t i = 0; i < tex.width * tex.height; i++) {
        uint8_t* p = &tex.pixels[i * 4];
        uint32_t lum = (wr * p[0] + 183u * p[1] + wb * p[2]) >> 8;
        if (lum >= floorL) continue;

        if (lum > 0) {
            uint32_t scaleFP = (floorL << 8) / lum;
            if (scaleFP > kMaxScaleFP) scaleFP = kMaxScaleFP;
            for (int c = 0; c < 3; c++) {
                uint32_t v = (p[c] * scaleFP) >> 8;
                p[c] = v > 255u ? 255u : (uint8_t)v;
            }
            lum = (wr * p[0] + 183u * p[1] + wb * p[2]) >> 8;
        }
        if (lum < floorL) {
            // Near-black tail (or capped scale still short): neutral fill.
            const uint32_t add = floorL - lum;
            for (int c = 0; c < 3; c++) {
                uint32_t v = p[c] + add;
                p[c] = v > 255u ? 255u : (uint8_t)v;
            }
        }
    }
}

// The UNORM twin of an sRGB format (identity otherwise). Data maps are read
// as raw bytes, like the GPU import path's UNORM views.
static DXGI_FORMAT StripSrgb(DXGI_FORMAT fmt)
{
    switch (fmt) {
        case DXGI_FORMAT_BC1_UNORM_SRGB:      return DXGI_FORMAT_BC1_UNORM;
        case DXGI_FORMAT_BC2_UNORM_SRGB:      return DXGI_FORMAT_BC2_UNORM;
        case DXGI_FORMAT_BC3_UNORM_SRGB:      return DXGI_FORMAT_BC3_UNORM;
        case DXGI_FORMAT_BC7_UNORM_SRGB:      return DXGI_FORMAT_BC7_UNORM;
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
        default:                              return fmt;
    }
}

// FO4 _s map -> roughness map. The _s layout is the same for every format:
// R = specular level, G = gloss (smoothness), B unused (BC5 has no B). So
// roughness = 255 - G, written to R/G/B (Remix samples R), alpha kept. BC7
// arrives here already decoded (ConvertReadbackMips), BC4 already decoded
// with G = 0 (what a BC4 view samples as). Mirrors the GPU import path's
// SMOOTHNESS_IN_GREEN decode, so both paths give the same roughness.
//
// legacyChannels ([Materials] SpecMapLegacyChannels) keeps the old
// behaviour for A/B: BC5 inverted G, but BC1/BC3/RGBA/BC7 inverted every
// channel and Remix sampled R -- roughness = 1 - specular.
static void SmoothnessToRoughness(ExtractedTexture& tex, bool legacyChannels)
{
    if (!legacyChannels) {
        switch (tex.dxgiFormat) {
            case DXGI_FORMAT_BC1_UNORM: case DXGI_FORMAT_BC1_UNORM_SRGB: case DXGI_FORMAT_BC1_TYPELESS:
            case DXGI_FORMAT_BC3_UNORM: case DXGI_FORMAT_BC3_UNORM_SRGB: case DXGI_FORMAT_BC3_TYPELESS:
            case DXGI_FORMAT_BC5_UNORM: case DXGI_FORMAT_BC5_SNORM: case DXGI_FORMAT_BC5_TYPELESS:
                if (!DecompressBC(tex, BCTransform::None)) return;
                break;
            default:
                break;
        }
        const DXGI_FORMAT fmt = StripSrgb((DXGI_FORMAT)tex.dxgiFormat);
        if (fmt != DXGI_FORMAT_R8G8B8A8_UNORM && fmt != DXGI_FORMAT_B8G8R8A8_UNORM) {
            return;  // undecodable: leave as-is (no known FO4 case)
        }
        // G sits at byte 1 in both RGBA and BGRA.
        for (uint32_t i = 0; i < tex.width * tex.height; i++) {
            uint8_t* p = &tex.pixels[i * 4];
            const uint8_t rough = (uint8_t)(255 - p[1]);
            p[0] = rough;
            p[1] = rough;
            p[2] = rough;
        }
        tex.dxgiFormat = fmt;
        return;
    }
    switch (tex.dxgiFormat) {
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
            InvertUncompressed(tex);
            break;
        case DXGI_FORMAT_BC1_UNORM:
        case DXGI_FORMAT_BC1_UNORM_SRGB:
        case DXGI_FORMAT_BC1_TYPELESS:
        case DXGI_FORMAT_BC3_UNORM:
        case DXGI_FORMAT_BC3_UNORM_SRGB:
        case DXGI_FORMAT_BC3_TYPELESS:
        case DXGI_FORMAT_BC5_UNORM:
        case DXGI_FORMAT_BC5_SNORM:
        case DXGI_FORMAT_BC5_TYPELESS:
            DecompressBC(tex, BCTransform::InvertRGB);
            break;
        default:
            // BC7/other: can't easily invert, leave as-is
            break;
    }
}

// ---------------------------------------------------------------------------
// Tangent-space normal → hemispherical octahedral encoding
// (Port of NVIDIA's LightspeedOctahedralConverter, MIT license)
// ---------------------------------------------------------------------------
static void ConvertNormalToOctahedral(ExtractedTexture& tex)
{
    // Decompress BC formats to RGBA first
    switch (tex.dxgiFormat) {
        case DXGI_FORMAT_BC1_UNORM: case DXGI_FORMAT_BC1_UNORM_SRGB: case DXGI_FORMAT_BC1_TYPELESS:
        case DXGI_FORMAT_BC3_UNORM: case DXGI_FORMAT_BC3_UNORM_SRGB: case DXGI_FORMAT_BC3_TYPELESS:
        case DXGI_FORMAT_BC5_UNORM: case DXGI_FORMAT_BC5_SNORM: case DXGI_FORMAT_BC5_TYPELESS:
            DecompressBC(tex, BCTransform::NormalReconstructZ);
            break;
        default:
            break;
    }

    // Must be uncompressed RGBA at this point
    if (tex.dxgiFormat != DXGI_FORMAT_R8G8B8A8_UNORM &&
        tex.dxgiFormat != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB &&
        tex.dxgiFormat != DXGI_FORMAT_B8G8R8A8_UNORM &&
        tex.dxgiFormat != DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)
        return;

    // BGRA sources store X in the third byte and Z in the first.
    const bool bgra = tex.dxgiFormat == DXGI_FORMAT_B8G8R8A8_UNORM ||
                      tex.dxgiFormat == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    const uint32_t xByte = bgra ? 2u : 0u;
    const uint32_t zByte = bgra ? 0u : 2u;

    for (uint32_t i = 0; i < tex.width * tex.height; i++) {
        uint8_t* p = &tex.pixels[i * 4];

        // Decode tangent-space normal from [0,255] to [-1,1]
        float x = p[xByte] / 255.0f * 2.0f - 1.0f;
        float y = p[1] / 255.0f * 2.0f - 1.0f;
        float z = p[zByte] / 255.0f * 2.0f - 1.0f;

        // Clamp Z >= 0 (hemispherical — inward normals not supported by Remix)
        if (z < 0.0f) z = -z;

        // Normalize
        float len = sqrtf(x * x + y * y + z * z);
        if (len > 1e-6f) { x /= len; y /= len; z /= len; }
        else { x = 0; y = 0; z = 1; }

        // Octahedral projection: project onto octahedron surface
        float absSum = fabsf(x) + fabsf(y) + fabsf(z);
        float ox = x / absSum;
        float oy = y / absSum;

        // Hemisphere encoding
        float rx = (ox + oy) * 0.5f + 0.5f;
        float ry = (ox - oy) * 0.5f + 0.5f;

        p[0] = (uint8_t)fminf(fmaxf(rx * 255.0f + 0.5f, 0.0f), 255.0f);
        p[1] = (uint8_t)fminf(fmaxf(ry * 255.0f + 0.5f, 0.0f), 255.0f);
        p[2] = 0;
        p[3] = 255;
    }

    tex.dxgiFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
}

// ---------------------------------------------------------------------------
// Grayscale-to-palette lookup sampling (2026-07-08 over-dirty fix)
// ---------------------------------------------------------------------------
// FO4 recolors clothing/clutter via a grayscale diffuse + a 2D palette LUT
// (spLookupTexture): the shader samples LUT(u = tonal value, v = vertexColor.x
// palette row). We approximate that as a per-material TINT -- sample the LUT
// once at a representative tonal value for the mesh's palette row and multiply
// it into the grayscale diffuse (same mechanism as the hair fix). The decoded
// LUT mip0 is cached by texture name so repeated samples are free.
namespace {
struct DecodedLut {
    uint32_t w = 0, h = 0;
    bool bgra = false;
    bool srgb = false;   // runtime resource format was *_SRGB (captured
                         // BEFORE decompression -- DecompressBC drops the tag)
    std::vector<uint8_t> rgba;
};
std::unordered_map<uint64_t, DecodedLut> g_lutCache;

// Runtime-format gamma test. The engine promotes color textures to sRGB
// formats at load (runtime diffuses log as BC1/BC3_UNORM_SRGB even though the
// ba2 stores plain UNORM), so the RESOURCE format is what its SRV decodes by.
bool IsSrgbColorFormat(DXGI_FORMAT f)
{
    switch (f) {
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_BC1_UNORM_SRGB:
        case DXGI_FORMAT_BC2_UNORM_SRGB:
        case DXGI_FORMAT_BC3_UNORM_SRGB:
        case DXGI_FORMAT_BC7_UNORM_SRGB:
            return true;
        default:
            return false;
    }
}

inline float SrgbToLinear(float c)
{
    return c <= 0.04045f ? c * (1.0f / 12.92f)
                         : std::pow((c + 0.055f) * (1.0f / 1.055f), 2.4f);
}

inline float LinearToSrgb(float c)
{
    c = c < 0.0f ? 0.0f : (c > 1.0f ? 1.0f : c);
    return c <= 0.0031308f ? c * 12.92f
                           : 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f;
}

// Hardware-style bilinear fetch from a decoded LUT: texel centers at
// (i+0.5)/N, clamp addressing, per-texel sRGB decode BEFORE filtering (D3D11
// filters sRGB textures in linear space). Matches the palette PS's
// sample_l(t5) with a linear-clamp sampler.
void LutSampleLinear(const DecodedLut& dl, float u, float v, float out[3])
{
    auto fetch = [&](int x, int y, float px[3]) {
        x = x < 0 ? 0 : (x >= (int)dl.w ? (int)dl.w - 1 : x);
        y = y < 0 ? 0 : (y >= (int)dl.h ? (int)dl.h - 1 : y);
        const uint8_t* p = &dl.rgba[((size_t)y * dl.w + x) * 4];
        const float r = (dl.bgra ? p[2] : p[0]) * (1.0f / 255.0f);
        const float g = p[1] * (1.0f / 255.0f);
        const float b = (dl.bgra ? p[0] : p[2]) * (1.0f / 255.0f);
        px[0] = dl.srgb ? SrgbToLinear(r) : r;
        px[1] = dl.srgb ? SrgbToLinear(g) : g;
        px[2] = dl.srgb ? SrgbToLinear(b) : b;
    };
    const float fx = u * dl.w - 0.5f;
    const float fy = v * dl.h - 0.5f;
    const int x0 = (int)std::floor(fx);
    const int y0 = (int)std::floor(fy);
    const float wx = fx - x0, wy = fy - y0;
    float p00[3], p10[3], p01[3], p11[3];
    fetch(x0, y0, p00); fetch(x0 + 1, y0, p10);
    fetch(x0, y0 + 1, p01); fetch(x0 + 1, y0 + 1, p11);
    for (int c = 0; c < 3; ++c) {
        const float top = p00[c] + (p10[c] - p00[c]) * wx;
        const float bot = p01[c] + (p11[c] - p01[c]) * wx;
        out[c] = top + (bot - top) * wy;
    }
}

// Grayscale byte -> palette color, precomputed for all 256 gray values so the
// per-pixel remap is a table lookup. Engine math (palette lighting PS, blob
// @0x7b7e68 in Shaders011.fxp, re-disassembled 2026-07-09):
//   u = pow(diffuseSample.g, 1/2.2)   -- t0 sampled through its (sRGB) SRV,
//                                        then re-gamma'd: u ~= the stored byte
//   albedo.rgb = LUT(u, rowV).rgb     -- REPLACES the gray, per pixel
// rowV is the caller's final V (scale - 1 + vertex red). Output bytes
// are sRGB-encoded to match every other diffuse byte this plugin ships.
struct PaletteRemapTable { uint8_t rgb[256][3]; };

// hairShade: the blended hair permutations (technique bits 0x20000 Hair +
// 0x8000, e.g. PS 0x04028003 in Shaders011.fxp) multiply the fetch by the
// linear gray before the albedo write:
//   log r0.w, r0.y ; mul r0.yw, r0.yyyw, (0, 1.8, 0, 0.454545) ; exp r2.x, r0.w
//   sample_l r2, r2.xy, t5 ; mul r2.xyz, r0.yyyy, r2.xyzx   (LUT * 1.8 * g)
// The render target is UNORM, so the product saturates at 1.
bool BuildPaletteRemapTable(const DecodedLut& dl, float rowV, bool diffuseSrgb,
                            PaletteRemapTable& out, bool hairShade = false)
{
    if (!dl.w || !dl.h || dl.rgba.size() < (size_t)dl.w * dl.h * 4) return false;
    for (int gb = 0; gb < 256; ++gb) {
        const float sampled = diffuseSrgb ? SrgbToLinear(gb * (1.0f / 255.0f))
                                          : gb * (1.0f / 255.0f);
        const float u = std::pow(sampled, 1.0f / 2.2f);
        float lin[3];
        LutSampleLinear(dl, u, rowV, lin);
        const float k = hairShade ? 1.8f * sampled : 1.0f;
        for (int c = 0; c < 3; ++c) {
            float v = lin[c] * k;
            if (v > 1.0f) v = 1.0f;
            out.rgb[gb][c] = (uint8_t)(LinearToSrgb(v) * 255.0f + 0.5f);
        }
    }
    return true;
}
}

// Per-mip palette remap. Same input contract as TintMultiply_Apply: BC1/BC3/
// BC5 are decompressed first, BC7/other decline (return false -> the caller
// falls back to the flat tint, which also declines on BC7 -- net unchanged).
// Gray is read from GREEN (the engine samples t0 and uses .g -- BC1's
// highest-precision channel); alpha is untouched so cutouts survive.
static bool PaletteRemap_Apply(ExtractedTexture& tex, const PaletteRemapTable& table)
{
    switch (tex.dxgiFormat) {
        case DXGI_FORMAT_BC1_UNORM: case DXGI_FORMAT_BC1_UNORM_SRGB: case DXGI_FORMAT_BC1_TYPELESS:
        case DXGI_FORMAT_BC3_UNORM: case DXGI_FORMAT_BC3_UNORM_SRGB: case DXGI_FORMAT_BC3_TYPELESS:
        case DXGI_FORMAT_BC5_UNORM: case DXGI_FORMAT_BC5_SNORM: case DXGI_FORMAT_BC5_TYPELESS:
            if (!DecompressBC(tex, BCTransform::None)) return false;
            break;
        default:
            break;
    }
    const bool rgba = (tex.dxgiFormat == DXGI_FORMAT_R8G8B8A8_UNORM ||
                       tex.dxgiFormat == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
    const bool bgra = (tex.dxgiFormat == DXGI_FORMAT_B8G8R8A8_UNORM ||
                       tex.dxgiFormat == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB);
    if (!rgba && !bgra) return false;
    const uint32_t rI = bgra ? 2u : 0u;
    const uint32_t bI = bgra ? 0u : 2u;
    for (uint32_t i = 0; i < tex.width * tex.height; i++) {
        uint8_t* p = &tex.pixels[i * 4];
        const uint8_t g = p[1];
        p[rI] = table.rgb[g][0];
        p[1]  = table.rgb[g][1];
        p[bI] = table.rgb[g][2];
    }
    return true;
}

// Returns 0=ready (outRGB valid), 1=pending (async readback in flight, retry),
// 2=failed (no/undecodable LUT). u,v in [0,1]: u along width (tonal ramp),
// v along height (palette row).
int BsExtraction::SampleLookupColor(NiTexture* lut, ID3D11Device* device,
                                    float u, float v, uint32_t& outRGB) {
    outRGB = 0xFFFFFFu;
    if (!lut || !device) return 2;
    RESOLVE_STEP(ResolveTiming::kPaletteLut, "PaletteLut");
    BSRenderData* rd = lut->rendererData;
    if (!rd || !rd->resource) return 2;
    const char* nm = lut->name.c_str();
    const uint64_t key = FnvHashCombine(FnvHash(nm ? nm : ""), 0x1071ULL);

    auto cit = g_lutCache.find(key);
    if (cit == g_lutCache.end() || cit->second.rgba.empty()) {
        ID3D11Texture2D* t2d = nullptr;
        if (FAILED(rd->resource->QueryInterface(
                __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t2d))) || !t2d)
            return 2;
        std::vector<ExtractedTexture> mips;
        ReadbackStatus st = ReadbackAllMipsAsync(device, t2d, key, mips);
        t2d->Release();
        if (st == ReadbackStatus::Pending) return 1;
        if (st != ReadbackStatus::Ready || mips.empty()) return 2;
        ExtractedTexture m = std::move(mips[0]);
        // Runtime gamma, captured before decompression (which drops the
        // _SRGB tag): the palette remap must decode LUT bytes the same way
        // the engine's SRV does.
        const bool lutSrgb = IsSrgbColorFormat(m.dxgiFormat);
        DecompressBC2(m);
        if (m.dxgiFormat != DXGI_FORMAT_R8G8B8A8_UNORM &&
            m.dxgiFormat != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB &&
            m.dxgiFormat != DXGI_FORMAT_B8G8R8A8_UNORM &&
            m.dxgiFormat != DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) {
            if (!DecompressBC(m, BCTransform::None)) {
                DecompressBC7(m);  // BC7-compressed palette/hair LUTs
            }
        }
        const bool rgba = (m.dxgiFormat == DXGI_FORMAT_R8G8B8A8_UNORM ||
                           m.dxgiFormat == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
        const bool bgra = (m.dxgiFormat == DXGI_FORMAT_B8G8R8A8_UNORM ||
                           m.dxgiFormat == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB);
        if ((!rgba && !bgra) || m.width == 0 || m.height == 0 ||
            m.pixels.size() < (size_t)m.width * m.height * 4)
            return 2;
        DecodedLut dl;
        dl.w = m.width; dl.h = m.height; dl.bgra = bgra; dl.srgb = lutSrgb;
        dl.rgba = std::move(m.pixels);
        cit = g_lutCache.emplace(key, std::move(dl)).first;
    }
    const DecodedLut& dl = cit->second;
    if (u < 0.0f) u = 0.0f; if (u > 1.0f) u = 1.0f;
    if (v < 0.0f) v = 0.0f; if (v > 1.0f) v = 1.0f;
    uint32_t x = (uint32_t)(u * (dl.w - 1) + 0.5f);
    uint32_t y = (uint32_t)(v * (dl.h - 1) + 0.5f);
    if (x >= dl.w) x = dl.w - 1;
    if (y >= dl.h) y = dl.h - 1;
    const uint8_t* p = &dl.rgba[((size_t)y * dl.w + x) * 4];
    const uint32_t r = dl.bgra ? p[2] : p[0];
    const uint32_t g = p[1];
    const uint32_t b = dl.bgra ? p[0] : p[2];
    outRGB = (r << 16) | (g << 8) | b;
    return 0;
}

bool BsExtraction::PaletteGlossTable(NiTexture* lut, NiTexture* diffuse, float v, uint8_t out[256]) {
    if (!lut || !diffuse) return false;
    const char* nm = lut->name.c_str();
    auto it = g_lutCache.find(FnvHashCombine(FnvHash(nm ? nm : ""), 0x1071ULL));
    if (it == g_lutCache.end() || it->second.rgba.empty()) return false;
    const DecodedLut& dl = it->second;

    // The two rows v lies between, as LutSampleLinear.
    const float fy = std::clamp(v, 0.0f, 1.0f) * dl.h - 0.5f;
    const int y0 = (int)std::floor(fy);
    const float wy = fy - y0;
    auto row = [&](int y) {
        return dl.rgba.data() + (size_t)std::clamp(y, 0, (int)dl.h - 1) * dl.w * 4 + 3;
    };
    const uint8_t* const a0 = row(y0);
    const uint8_t* const a1 = row(y0 + 1);
    bool flat = true;
    for (uint32_t x = 0; x < dl.w && flat; ++x) flat = a0[x * 4] >= 253 && a1[x * 4] >= 253;
    if (flat) return false;

    bool srgb = false;  // the view the game samples the diffuse through
    if (BSRenderData* rd = diffuse->rendererData; rd && rd->resource) {
        ID3D11Texture2D* t2d = nullptr;
        if (SUCCEEDED(rd->resource->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t2d))) && t2d) {
            D3D11_TEXTURE2D_DESC desc{};
            t2d->GetDesc(&desc);
            srgb = IsSrgbColorFormat(desc.Format);
            t2d->Release();
        }
    }
    for (int gb = 0; gb < 256; ++gb) {
        const float g = gb * (1.0f / 255.0f);
        const float fx = std::pow(srgb ? SrgbToLinear(g) : g, 1.0f / 2.2f) * dl.w - 0.5f;
        const int x0 = (int)std::floor(fx);
        const float wx = fx - x0;
        const size_t i0 = (size_t)std::clamp(x0, 0, (int)dl.w - 1) * 4;
        const size_t i1 = (size_t)std::clamp(x0 + 1, 0, (int)dl.w - 1) * 4;
        const float top = a0[i0] + (a0[i1] - a0[i0]) * wx;
        const float bot = a1[i0] + (a1[i1] - a1[i0]) * wx;
        out[gb] = (uint8_t)(top + (bot - top) * wy + 0.5f);
    }
    return true;
}

// [Effects] PaletteAlpha: the effect shader's palette alpha (SLSF1 bit 5,
// GreyscaleToPalette_Alpha) replaces the opacity with the palette's alpha at
// u = the base texture's alpha, v = the vertex (particle) alpha times the
// material alpha. One texture cannot follow the per-particle row, but the
// vanilla palettes are close to a product of the two: a ramp on the texture
// alpha times a curve of the row (FlameThrowerGrad01: the texture alpha below
// 0.34 drops out, and the curve rises with the row). The fit: the ramp ends
// on a coarse grid then a fine one, the curve per row by least squares for
// each candidate ramp, on a 32 x 32 sampling of the palette alpha.
bool BsExtraction::FitPaletteAlpha(NiTexture* lut, PaletteAlphaFit& out) {
    out = PaletteAlphaFit{};
    if (!lut) return false;
    const char* nm = lut->name.c_str();
    const uint64_t key = FnvHashCombine(FnvHash(nm ? nm : ""), 0x1071ULL);
    static std::unordered_map<uint64_t, PaletteAlphaFit> s_fits;
    if (const auto fit = s_fits.find(key); fit != s_fits.end()) {
        out = fit->second;
        return out.ok;
    }
    const auto it = g_lutCache.find(key);
    if (it == g_lutCache.end() || it->second.rgba.empty()) return false;  // not decoded yet: no entry
    const DecodedLut& dl = it->second;
    constexpr int N = PaletteAlphaFit::kRows;
    // Bilinear alpha at the 32 x 32 sample points (texel centres of a 32-texel grid).
    float A[N][N];
    bool flat = true;
    for (int j = 0; j < N; ++j) {
        const float fy = ((j + 0.5f) / N) * dl.h - 0.5f;
        const int y0 = (int)std::floor(fy);
        const float wy = fy - y0;
        for (int i = 0; i < N; ++i) {
            const float fx = ((i + 0.5f) / N) * dl.w - 0.5f;
            const int x0 = (int)std::floor(fx);
            const float wx = fx - x0;
            auto a = [&](int x, int y) {
                x = std::clamp(x, 0, (int)dl.w - 1);
                y = std::clamp(y, 0, (int)dl.h - 1);
                return dl.rgba[((size_t)y * dl.w + x) * 4 + 3] * (1.0f / 255.0f);
            };
            const float top = a(x0, y0) + (a(x0 + 1, y0) - a(x0, y0)) * wx;
            const float bot = a(x0, y0 + 1) + (a(x0 + 1, y0 + 1) - a(x0, y0 + 1)) * wx;
            A[j][i] = top + (bot - top) * wy;
            if (A[j][i] < 0.98f) flat = false;
        }
    }
    PaletteAlphaFit best;
    best.rmsError = 1e9f;
    if (!flat) {
        auto evaluate = [&](float lo, float hi, PaletteAlphaFit& f) {
            float r[N];
            float rr = 0.0f;
            for (int i = 0; i < N; ++i) {
                r[i] = std::clamp(((i + 0.5f) / N - lo) / (hi - lo), 0.0f, 1.0f);
                rr += r[i] * r[i];
            }
            if (!(rr > 1e-6f)) return 1e9f;
            float err = 0.0f;
            for (int j = 0; j < N; ++j) {
                float ar = 0.0f;
                for (int i = 0; i < N; ++i) ar += A[j][i] * r[i];
                const float g = std::clamp(ar / rr, 0.0f, 1.0f);
                f.rowAlpha[j] = g;
                for (int i = 0; i < N; ++i) {
                    const float d = A[j][i] - g * r[i];
                    err += d * d;
                }
            }
            f.rampLow = lo;
            f.rampHigh = hi;
            return std::sqrt(err / (N * N));
        };
        // Grid points are computed from an index, not by adding the step, so a
        // point meant to be 0 is exactly 0 (summing 0.05 twenty times onto -1
        // lands just below 0, which the fine pass below treats as negative).
        auto search = [&](float loMin, float loMax, float wMin, float wMax, float step) {
            const int loCount = (int)std::floor((loMax - loMin) / step + 1e-3f);
            const int wCount  = (int)std::floor((wMax - wMin) / step + 1e-3f);
            for (int i = 0; i <= loCount; ++i) {
                const float lo = (std::fabs(loMin + i * step) < 1e-4f) ? 0.0f : loMin + i * step;
                for (int j = 0; j <= wCount; ++j) {
                    const float w = wMin + j * step;
                    if (w < 0.02f) continue;
                    PaletteAlphaFit f;
                    const float e = evaluate(lo, lo + w, f);
                    if (e < best.rmsError) { best = f; best.rmsError = e; }
                }
            }
        };
        search(-1.0f, 0.95f, 0.05f, 2.5f, 0.05f);
        const float lo = best.rampLow, w = best.rampHigh - best.rampLow;
        // The fine pass stays at or above 0 when the coarse fit did: a start
        // just below 0 gives zero-alpha texels a faint alpha, a haze on the
        // quad's border (DustStoneImpactGrad fitted -0.01).
        search(lo >= 0.0f ? (std::max)(lo - 0.05f, 0.0f) : lo - 0.05f, lo + 0.05f, w - 0.05f, w + 0.05f, 0.01f);
        best.ok = best.rmsError <= PaletteAlphaFit::kMaxRmsError;
    }
    if (!best.ok) best.rmsError = flat ? 0.0f : best.rmsError;
    s_fits.emplace(key, best);
    static std::atomic<int> sLogs{0};
    if (sLogs.fetch_add(1, std::memory_order_relaxed) < 48) {
        _MESSAGE("FO4RemixPlugin: [Effects] palette alpha \"%s\": %s ramp %.2f..%.2f rows %.2f %.2f %.2f %.2f "
                 "(error %.3f)",
                 nm ? nm : "", best.ok ? "fitted" : (flat ? "opaque, not used" : "no close fit, not used"),
                 best.rampLow, best.rampHigh, best.rowAlpha[N / 4 - 1], best.rowAlpha[N / 2 - 1],
                 best.rowAlpha[3 * N / 4 - 1], best.rowAlpha[N - 1], best.rmsError);
    }
    out = best;
    return out.ok;
}

// The palette row's mean colour over u, as the LUT's sampler reads it
// (linear for an sRGB palette). The LUT must be decoded (SampleLookupColor).
bool BsExtraction::PaletteRowMeanColor(NiTexture* lut, float v, float outRgb[3]) {
    outRgb[0] = outRgb[1] = outRgb[2] = 1.0f;
    if (!lut) return false;
    const char* nm = lut->name.c_str();
    const auto it = g_lutCache.find(FnvHashCombine(FnvHash(nm ? nm : ""), 0x1071ULL));
    if (it == g_lutCache.end() || it->second.rgba.empty()) return false;
    const DecodedLut& dl = it->second;
    constexpr int kSamples = 32;
    float sum[3] = { 0, 0, 0 };
    for (int i = 0; i < kSamples; ++i) {
        float px[3];
        LutSampleLinear(dl, (i + 0.5f) / kSamples, std::clamp(v, 0.0f, 1.0f), px);
        for (int c = 0; c < 3; ++c) sum[c] += px[c];
    }
    for (int c = 0; c < 3; ++c) outRgb[c] = sum[c] / kSamples;
    return true;
}

bool BsExtraction::PaletteRowLook(NiTexture* lut, float v, PaletteRowGroups::RowLook& out) {
    out = {};
    if (!lut) return false;
    const char* nm = lut->name.c_str();
    const auto it = g_lutCache.find(FnvHashCombine(FnvHash(nm ? nm : ""), 0x1071ULL));
    if (it == g_lutCache.end() || it->second.rgba.empty()) return false;
    const DecodedLut& dl = it->second;
    v = std::clamp(v, 0.0f, 1.0f);
    const int y = std::clamp((int)(v * dl.h), 0, (int)dl.h - 1);
    for (int i = 0; i < PaletteRowGroups::kSamples; ++i) {
        const float u = (i + 0.5f) / PaletteRowGroups::kSamples;
        float px[3];
        LutSampleLinear(dl, u, v, px);
        for (int c = 0; c < 3; ++c) out.value[i][c] = LinearToSrgb(px[c]);
        const int x = std::clamp((int)(u * dl.w), 0, (int)dl.w - 1);
        out.value[i][3] = dl.rgba[((size_t)y * dl.w + x) * 4 + 3] * (1.0f / 255.0f);
    }
    return true;
}

bool BsExtraction::DecodeToFourBytes(ExtractedTexture& mip) {
    switch (mip.dxgiFormat) {
        case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
            return true;
        default:
            return DecompressBC2(mip) || DecompressBC(mip, BCTransform::None) || DecompressBC7(mip);
    }
}

// ---------------------------------------------------------------------------
// Re-capture-on-approach helper (2026-07-08): current resident width of a
// lighting material's diffuse texture. SEH-guarded because it runs from the
// Tick's upgrade poll against a submitted drawable whose material pointer may
// have been freed (cell detach) between polls. No C++ objects with destructors
// in this frame so __try is legal; ID3D11Texture2D is released by hand.
// ---------------------------------------------------------------------------
// NOTE: returns the EFFECTIVE (MaxTextureDimension-capped) resident width --
// the resolution this plugin would actually extract and upload at.
uint32_t BsExtraction::GetMaterialDiffuseResidentWidth(void* material) {
    if (!material) return 0;
    uint32_t width = 0;
    __try {
        BSLightingShaderMaterialBase* mat =
            reinterpret_cast<BSLightingShaderMaterialBase*>(material);
        NiTexture* tex = mat->spDiffuseTexture;
        if (tex) {
            BSRenderData* rd = tex->rendererData;
            if (rd && rd->resource) {
                ID3D11Texture2D* t2d = nullptr;
                if (SUCCEEDED(rd->resource->QueryInterface(
                        __uuidof(ID3D11Texture2D),
                        reinterpret_cast<void**>(&t2d))) && t2d) {
                    D3D11_TEXTURE2D_DESC d;
                    t2d->GetDesc(&d);
                    width = d.Width;
                    t2d->Release();
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        width = 0;
    }
    return CapDim(width);
}

// ---- Positions the game moves (faces) ----
namespace {

constexpr uint32_t kHalfPositionBytes  = 4 * sizeof(uint16_t);  // x, y, z and one more half; faces have 4 other bytes after it
constexpr uint32_t kFloatPositionBytes = 4 * sizeof(float);
constexpr uint32_t kMostLiveBytes = 4u << 20;  // a head has 10 to 100 KB

struct LiveBuffer {
    const void* at    = nullptr;
    uint32_t    bytes = 0;
    uint32_t    count = 0;

    bool Usable() const {
        return at && count != 0 && bytes <= kMostLiveBytes && bytes / count >= kHalfPositionBytes && bytes % count == 0;
    }
    bool operator==(const LiveBuffer& o) const { return at == o.at && bytes == o.bytes && count == o.count; }
};

// The game may free the shape at any moment: these two are all that touches its memory.
bool FindLiveBuffer(const void* geometry, LiveBuffer* out) {
    __try {
        // BSTriShape's vertex count; BSDynamicTriShape's buffer size and buffer.
        const auto* const shape = static_cast<const volatile uint8_t*>(geometry);
        out->at    = *reinterpret_cast<const void* const volatile*>(shape + 0x180);
        out->bytes = *reinterpret_cast<const volatile uint32_t*>(shape + 0x170);
        out->count = *reinterpret_cast<const volatile uint16_t*>(shape + 0x164);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool CopyFromGame(void* to, const void* from, size_t bytes) {
    __try {
        std::memcpy(to, from, bytes);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

}  // namespace

bool BsExtraction::CopyLivePositions(void* geometry, std::vector<uint8_t>& bytes, uint32_t& vertexCount) {
    vertexCount = 0;
    LiveBuffer before, after;
    if (!geometry || !FindLiveBuffer(geometry, &before) || !before.Usable()) return false;
    bytes.resize(before.bytes);
    if (!CopyFromGame(bytes.data(), before.at, before.bytes)) return false;
    // Moved or resized meanwhile: the copy may be of memory that is something else by now.
    if (!FindLiveBuffer(geometry, &after) || !(after == before)) return false;
    vertexCount = before.count;
    return true;
}

uint64_t BsExtraction::LivePositionsNumber(const std::vector<uint8_t>& bytes) {
    uint64_t number = bytes.size() + 1;
    size_t at = 0;
    for (uint64_t word; at + sizeof(word) <= bytes.size(); at += sizeof(word)) {
        std::memcpy(&word, bytes.data() + at, sizeof(word));
        number = (number ^ word) * 0x9E3779B97F4A7C15ULL;
        number ^= number >> 29;
    }
    for (; at < bytes.size(); ++at) number = (number ^ bytes[at]) * 0x9E3779B97F4A7C15ULL;
    return number ? number : 1;
}

bool BsExtraction::DynamicVerticesLocked(void* geometry) {
    __try {
        return *reinterpret_cast<const volatile uint32_t*>(
                   reinterpret_cast<uintptr_t>(geometry) + 0x17C) != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

namespace {
bool NeutralFacePoseGuarded(uintptr_t g, const uint8_t* raw, uint32_t elem, uint32_t nv) {
    __try {
        // NiObjectNET::m_extraData: tMutexArray { entries +0, count +0x10 }.
        const uintptr_t list = *reinterpret_cast<const uintptr_t*>(g + 0x20);
        if (!list) return false;
        const uintptr_t entries = *reinterpret_cast<const uintptr_t*>(list);
        const uint32_t count = *reinterpret_cast<const uint32_t*>(list + 0x10);
        if (!entries || count > 64) return false;
        for (uint32_t e = 0; e < count; ++e) {
            const uintptr_t x = reinterpret_cast<const uintptr_t*>(entries)[e];
            if (!x) continue;
            // BSFaceGenBaseMorphExtraData: the vertex count must match. The
            // comparison below settles any chance match.
            if (*reinterpret_cast<const uint32_t*>(x + 0x24) != nv ||
                *reinterpret_cast<const uint32_t*>(x + 0x20) < nv) continue;
            const float* base = *reinterpret_cast<const float* const*>(x + 0x18);
            if (!base) continue;
            bool same = true;
            for (uint32_t i = 0; i < nv && same; ++i) {
                const uint16_t* hp = reinterpret_cast<const uint16_t*>(raw + (size_t)i * elem);
                for (int k = 0; k < 3; ++k) {
                    const float b = base[i * 3 + k];
                    // One step of a half float, whichever way it was rounded.
                    if (!(std::fabs(HalfToFloat(hp[k]) - b) <= std::fabs(b) * 0.001f + 1.0e-5f)) {
                        same = false;
                        break;
                    }
                }
            }
            if (same) return true;
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
} // namespace

bool BsExtraction::IsNeutralFacePose(void* geometry, const std::vector<uint8_t>& raw,
                                     uint32_t numVertices) {
    if (!geometry || numVertices == 0 || raw.size() % numVertices != 0) return false;
    const uint32_t elem = (uint32_t)(raw.size() / numVertices);
    if (elem < 8 || elem > 12) return false;  // half4 positions only
    return NeutralFacePoseGuarded(reinterpret_cast<uintptr_t>(geometry), raw.data(),
                                  elem, numVertices);
}

bool BsExtraction::UnpackLivePositions(const std::vector<uint8_t>& bytes, uint32_t vertexCount, std::vector<float>& xyz) {
    if (vertexCount == 0 || bytes.size() % vertexCount != 0) return false;
    const size_t stride = bytes.size() / vertexCount;
    if (stride < kHalfPositionBytes) return false;
    xyz.resize((size_t)vertexCount * 3);
    const uint8_t* from = bytes.data();
    float* to = xyz.data();
    for (uint32_t v = 0; v < vertexCount; ++v, from += stride, to += 3) {
        if (stride >= kFloatPositionBytes) {
            std::memcpy(to, from, 3 * sizeof(float));
            continue;
        }
        uint16_t half[3];
        std::memcpy(half, from, sizeof(half));
        std::transform(half, half + 3, to, [](uint16_t h) { return HalfToFloat(h); });
    }
    return true;
}

// ---------------------------------------------------------------------------
// Textures as the engine stores them ([Performance] VNextTextures,
// the research notes).
//
// A texture on the CPU path (the GPU import refused it) whose conversion the
// runtime can do itself, or that needs none, keeps the engine's blocks: the
// worker packs the readback as it is, and CreateTexture takes it through
// remixapi_TextureInfoHostImportEXT, with a VkFormat that remixapi_Format has
// no value for and/or the encoding the runtime decodes. The texture keeps the
// hash the CPU path gives it, so replacements and captures keep matching.
// Only cases whose result is what the CPU path uploads are planned:
//  - BC2, which has no remixapi_Format: the CPU decodes it unchanged.
//  - BC4 as a raw spec/gloss map: sampled (R, 0, 0, 1), as the CPU writes it.
//  - Smoothness maps for InvertRGB: SMOOTHNESS_IN_GREEN with the floor on the
//    material, as the GPU import path reads them.
//  - Normal maps for Octahedral: NORMAL_TANGENT_XY, as the GPU import path.
// BC1 under DiffuseBC1Alpha or DiffuseAlphaFromLuminance qualifies only as a
// cutout (a transparent texel in the finest mip), which the worker sees in
// the blocks (ConvertReadbackMips): BC1 with alpha then samples the 1-bit
// alpha the CPU decode keeps. Any other BC1 takes the CPU path, which passes
// it through as BC1_RGB (alpha 1 in every mip). Tints, palettes, the metal
// floor, luminance alpha and live render targets keep the CPU path.
// ---------------------------------------------------------------------------
struct AsIsPlan {
    bool     ok = false;
    uint32_t vkFormat = 0;      // 0 = the remixapi_Format of the DXGI format
    uint32_t encoding = 0;      // REMIXAPI_TEXTURE_ENCODING_*
    bool     stripSrgb = false; // data maps: the bytes are read UNORM
};

static std::mutex                   g_vnextTexFailedMutex;
static std::unordered_set<uint64_t> g_vnextTexFailed;   // guarded by the mutex
static std::atomic<uint32_t>        g_vnextTexFailures{0};
constexpr uint32_t kVNextTexMaxFailures = 16;

static bool VNextTexturesUsable()
{
    return RemixAPI::UseVNextTextures() &&
           g_vnextTexFailures.load(std::memory_order_relaxed) < kVNextTexMaxFailures;
}

static bool VNextTextureFailed(uint64_t hash)
{
    if (g_vnextTexFailures.load(std::memory_order_relaxed) == 0) return false;
    std::lock_guard<std::mutex> lk(g_vnextTexFailedMutex);
    return g_vnextTexFailed.count(hash) != 0;
}

void BsExtraction::NoteVNextTextureFailed(uint64_t textureHash)
{
    {
        std::lock_guard<std::mutex> lk(g_vnextTexFailedMutex);
        if (!g_vnextTexFailed.insert(textureHash).second) return;
    }
    const uint32_t n = g_vnextTexFailures.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= kVNextTexMaxFailures) {
        _MESSAGE("FO4RemixPlugin: [VNext] CreateTexture refused texture 0x%016llX as stored (%u of %u) -- "
                 "it is decoded on the CPU instead%s",
                 (unsigned long long)textureHash, n, kVNextTexMaxFailures,
                 n == kVNextTexMaxFailures ? "; textures as stored are off for this session" : "");
    }
}

static DXGI_FORMAT TypelessToUnorm(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_BC1_TYPELESS:      return DXGI_FORMAT_BC1_UNORM;
    case DXGI_FORMAT_BC2_TYPELESS:      return DXGI_FORMAT_BC2_UNORM;
    case DXGI_FORMAT_BC3_TYPELESS:      return DXGI_FORMAT_BC3_UNORM;
    case DXGI_FORMAT_BC4_TYPELESS:      return DXGI_FORMAT_BC4_UNORM;
    case DXGI_FORMAT_BC5_TYPELESS:      return DXGI_FORMAT_BC5_UNORM;
    case DXGI_FORMAT_BC7_TYPELESS:      return DXGI_FORMAT_BC7_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    default:                            return f;
    }
}

// The VkFormat CreateTexture needs for BC1 with alpha, BC2 or BC4, or 0 for a
// format remixapi_Format names. unorm: the bytes are data, read UNORM.
static uint32_t AsIsVkFormat(DXGI_FORMAT f, bool bc1Alpha, bool unorm)
{
    switch (f) {
    case DXGI_FORMAT_BC1_TYPELESS: case DXGI_FORMAT_BC1_UNORM:
        return bc1Alpha ? RemixAPI::VkValue::kBc1RgbaUnorm : 0;
    case DXGI_FORMAT_BC1_UNORM_SRGB:
        return !bc1Alpha ? 0 : unorm ? RemixAPI::VkValue::kBc1RgbaUnorm : RemixAPI::VkValue::kBc1RgbaSrgb;
    case DXGI_FORMAT_BC2_TYPELESS: case DXGI_FORMAT_BC2_UNORM:
        return RemixAPI::VkValue::kBc2Unorm;
    case DXGI_FORMAT_BC2_UNORM_SRGB:
        return unorm ? RemixAPI::VkValue::kBc2Unorm : RemixAPI::VkValue::kBc2Srgb;
    case DXGI_FORMAT_BC4_TYPELESS: case DXGI_FORMAT_BC4_UNORM:
        return RemixAPI::VkValue::kBc4Unorm;
    default:
        return 0;
    }
}

// The UNORM twin of an sRGB VkFormat above (an albedo is uploaded UNORM).
static uint32_t UnormVkFormat(uint32_t vkFormat)
{
    if (vkFormat == RemixAPI::VkValue::kBc1RgbaSrgb) return RemixAPI::VkValue::kBc1RgbaUnorm;
    if (vkFormat == RemixAPI::VkValue::kBc2Srgb) return RemixAPI::VkValue::kBc2Unorm;
    return vkFormat;
}

uint32_t BsExtraction::UnormTextureVkFormat(uint32_t vkFormat) { return UnormVkFormat(vkFormat); }

static bool AsIsVkFormatSupported(uint32_t vkFormat)
{
    return vkFormat == 0 ||
           (RemixAPI::SupportsTextureVkFormat(vkFormat) &&
            RemixAPI::SupportsTextureVkFormat(UnormVkFormat(vkFormat)));
}

// Whether, and how, a texture the CPU path would convert can go to the
// runtime as it is stored. src: the engine resource's format.
static AsIsPlan PlanTextureAsIs(const char* slotName, TexturePostProcess pp, uint8_t albedoLumFloor,
                                uint32_t tintRGB, bool palette, bool liveRT, DXGI_FORMAT src)
{
    AsIsPlan p;
    if (!VNextTexturesUsable() || liveRT || palette || albedoLumFloor != 0 || tintRGB != 0xFFFFFFu) return p;
    src = TypelessToUnorm(src);
    const bool bc1 = src == DXGI_FORMAT_BC1_UNORM || src == DXGI_FORMAT_BC1_UNORM_SRGB;
    const bool bc2 = src == DXGI_FORMAT_BC2_UNORM || src == DXGI_FORMAT_BC2_UNORM_SRGB;
    const bool bc3 = src == DXGI_FORMAT_BC3_UNORM || src == DXGI_FORMAT_BC3_UNORM_SRGB;
    const bool bc4 = src == DXGI_FORMAT_BC4_UNORM;
    const bool bc5 = src == DXGI_FORMAT_BC5_UNORM;  // SNORM would sample signed
    const bool bc7 = src == DXGI_FORMAT_BC7_UNORM || src == DXGI_FORMAT_BC7_UNORM_SRGB;
    const bool rgba8 = src == DXGI_FORMAT_R8G8B8A8_UNORM || src == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
                       src == DXGI_FORMAT_B8G8R8A8_UNORM || src == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    const char* slot = slotName ? slotName : "";
    switch (pp) {
    case TexturePostProcess::None:
        // BC1/BC3/BC5/BC7/RGBA8 already pass through as they are. BC4 is
        // decoded to gray, which a BC4 sample (R, 0, 0) is not.
        if (bc2) p.vkFormat = AsIsVkFormat(src, false, false);
        break;
    case TexturePostProcess::DiffuseBC1Alpha:
        // BC1 qualifies only as a cutout, seen on the worker (bc1CutoutAsIs).
        if (bc2) p.vkFormat = AsIsVkFormat(src, false, false);
        break;
    case TexturePostProcess::DiffuseAlphaFromLuminance:
    case TexturePostProcess::DiffuseAlphaFromLuminanceForceBC3:
        // The luminance stage rewrites BC1 and BC3 only; decoded BC2 texels
        // pass it unchanged.
        if (bc2) p.vkFormat = AsIsVkFormat(src, false, false);
        break;
    case TexturePostProcess::SpecGlossRaw:
        if (bc2 || bc4) {
            p.vkFormat = AsIsVkFormat(src, false, true);
            p.stripSrgb = true;
        }
        break;
    case TexturePostProcess::InvertRGB:
        // SpecMapLegacyChannels keeps its own channel choice on the CPU.
        if (std::strcmp(slot, "roughness") != 0 || !g_config.gpuImportMaterialMaps ||
            g_config.specMapLegacyChannels) return p;
        if (!(bc1 || bc2 || bc3 || bc4 || bc5 || bc7 || rgba8)) return p;
        p.vkFormat = AsIsVkFormat(src, false, true);
        p.encoding = REMIXAPI_TEXTURE_ENCODING_SMOOTHNESS_IN_GREEN;
        p.stripSrgb = true;
        break;
    case TexturePostProcess::Octahedral:
        // "water_normal" (translucent water) keeps the octahedral CPU path:
        // only the opaque material decodes tangent X / Y.
        if (std::strcmp(slot, "normal") != 0 || !g_config.gpuImportMaterialMaps) return p;
        if (!(bc1 || bc2 || bc3 || bc5 || bc7 || rgba8)) return p;
        p.vkFormat = AsIsVkFormat(src, false, true);
        p.encoding = REMIXAPI_TEXTURE_ENCODING_NORMAL_TANGENT_XY;
        p.stripSrgb = true;
        break;
    default:
        return p;
    }
    if (!AsIsVkFormatSupported(p.vkFormat)) return AsIsPlan{};
    p.ok = p.vkFormat != 0 || p.encoding != 0;
    return p;
}

// BC1 under DiffuseBC1Alpha or DiffuseAlphaFromLuminance whose finest mip
// holds a cutout: the CPU keeps the decoded 1-bit alpha, which BC1 with alpha
// samples as it is.
static bool KeepsBc1Cutout(TexturePostProcess pp)
{
    return pp == TexturePostProcess::DiffuseBC1Alpha ||
           pp == TexturePostProcess::DiffuseAlphaFromLuminance ||
           pp == TexturePostProcess::DiffuseAlphaFromLuminanceForceBC3;
}

static AsIsPlan PlanBc1CutoutAsIs(DXGI_FORMAT src)
{
    AsIsPlan p;
    if (!VNextTexturesUsable() || !IsBC1Format(src)) return p;
    p.vkFormat = AsIsVkFormat(TypelessToUnorm(src), true, false);
    p.ok = AsIsVkFormatSupported(p.vkFormat);
    return p;
}

// The readback chain as it is, under `hash`, for CreateTexture through
// remixapi_TextureInfoHostImportEXT. Empty when the mips disagree on format.
static ExtractedTexture PackAsIs(std::vector<ExtractedTexture>& mips, uint64_t hash, const AsIsPlan& plan)
{
    ExtractedTexture out;
    if (mips.empty()) return out;
    const DXGI_FORMAT src = mips[0].dxgiFormat;
    size_t total = 0;
    for (const auto& mip : mips) {
        if (mip.dxgiFormat != src) return out;
        total += mip.pixels.size();
    }
    DXGI_FORMAT fmt = TypelessToUnorm(src);
    if (plan.stripSrgb) fmt = StripSrgb(fmt);
    out.hash = hash;
    out.width = mips[0].width;
    out.height = mips[0].height;
    out.dxgiFormat = fmt;
    out.mipLevels = (uint32_t)mips.size();
    out.vkFormat = plan.vkFormat;
    out.importEncoding = plan.encoding;
    out.vnextAsIs = true;
    out.pixels.reserve(total);
    for (auto& mip : mips) {
        out.pixels.insert(out.pixels.end(), mip.pixels.begin(), mip.pixels.end());
    }
    return out;
}

// [Performance] VNextTextures with a 1.7 runtime: the CPU bakes of a diffuse
// that the runtime makes on the GPU instead, through the material's mapping
// (AlbedoMapping, the research notes, section 3). Planned on
// the game thread. Whether luminance alpha applies is seen in the blocks, on
// the worker, as the CPU bake sees it.
//  - Luminance alpha: max(R, G, B) is the plugin's own cutout rule for LOD
//    atlases and ForceBC3 decals (the engine draws them without one), and it
//    is the right test for "black in every channel = background". Rec. 709
//    luminance would cut dark blue and red leaves, so the runtime's
//    REMIXAPI_ALPHA_SOURCE_ALBEDO_MAX_RGB does it.
//  - Palette remap: the engine's lookup (PaletteRemap_Apply) through the
//    made albedo's palette fields: u = pow(sampled G, 1/2.2), the LUT read in
//    linear space, the hair shade 1.8 x g. BC4 reads R, which is its gray.
//  - Metal luminance floor: a plugin workaround (near-black metal albedo
//    under Remix's metal BRDF), not engine behavior, so it takes the
//    runtime's per-channel albedoFloor. Dark texels lift toward gray instead
//    of keeping their hue. A tint is multiplied in before the floor, as on
//    the CPU.
// A tint alone stays with GpuTint. The made albedo keeps the hash the CPU
// bake had (madeHash); the blocks go up under a hash of their own.
struct AlbedoMapPlan {
    bool     ok = false;
    AsIsPlan source;              // how the blocks are uploaded
    bool     lumAlpha  = false;   // DiffuseAlphaFromLuminance(ForceBC3)
    bool     forceBc3  = false;
    uint8_t  floorByte = 0;
    uint32_t tintRGB   = 0xFFFFFFu;
    bool     palette   = false;
    uint64_t paletteHash      = 0;
    float    paletteRow       = 0.0f;
    uint32_t paletteInput     = REMIXAPI_PALETTE_INPUT_G;
    bool     paletteInputSrgb = false;
    bool     hairShade        = false;
    uint32_t alphaRamp        = 0;  // TextureAlphaScale::PackRamp, 0 = none
    std::shared_ptr<const ExtractedTexture> paletteTexture;
};
constexpr uint64_t kMappedSourceTag   = 0x4D41505352433031ull;  // 'MAPSRC01'
constexpr uint64_t kPaletteTextureTag = 0x50414C5445583031ull;  // 'PALTEX01'

static AlbedoMapPlan PlanAlbedoMapping(const char* slotName, TexturePostProcess pp, uint8_t albedoLumFloor,
                                       uint32_t tintRGB, bool palette, bool liveRT, DXGI_FORMAT src)
{
    AlbedoMapPlan p;
    if (!VNextTexturesUsable() || liveRT || !RemixAPI::SupportsMappedAlbedo()) return p;
    if (std::strcmp(slotName ? slotName : "", "diffuse") != 0) return p;
    const bool lum = pp == TexturePostProcess::DiffuseAlphaFromLuminance ||
                     pp == TexturePostProcess::DiffuseAlphaFromLuminanceForceBC3;
    if (!lum && pp != TexturePostProcess::None && pp != TexturePostProcess::DiffuseBC1Alpha) return p;
    const bool floor = albedoLumFloor != 0;
    if (!lum && !palette && !floor) return p;
    const DXGI_FORMAT f = TypelessToUnorm(src);
    const bool bc1 = f == DXGI_FORMAT_BC1_UNORM || f == DXGI_FORMAT_BC1_UNORM_SRGB;
    const bool bc2 = f == DXGI_FORMAT_BC2_UNORM || f == DXGI_FORMAT_BC2_UNORM_SRGB;
    const bool bc3 = f == DXGI_FORMAT_BC3_UNORM || f == DXGI_FORMAT_BC3_UNORM_SRGB;
    const bool bc4 = f == DXGI_FORMAT_BC4_UNORM;
    const bool bc7 = f == DXGI_FORMAT_BC7_UNORM || f == DXGI_FORMAT_BC7_UNORM_SRGB;
    const bool rgba8 = f == DXGI_FORMAT_R8G8B8A8_UNORM || f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
                       f == DXGI_FORMAT_B8G8R8A8_UNORM || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    // Luminance alpha rewrites BC1 and BC3 only, and needs the brightest-channel source.
    if (lum && (bc1 || bc3) && !RemixAPI::SupportsMappedMaxRgbAlpha()) return p;
    // BC1 keeps its 1-bit alpha (BC1 with alpha), as the CPU decode does. BC4
    // samples (R, 0, 0) where the CPU decode is gray, so only a palette that
    // reads R matches it.
    if (bc1 || bc2) {
        p.source.vkFormat = AsIsVkFormat(f, bc1, true);
    } else if (bc4) {
        if (!palette || floor) return p;
        p.source.vkFormat = RemixAPI::VkValue::kBc4Unorm;
        p.paletteInput = REMIXAPI_PALETTE_INPUT_R;
    } else if (!(bc3 || bc7 || rgba8)) {
        return p;
    }
    if (!AsIsVkFormatSupported(p.source.vkFormat)) return AlbedoMapPlan{};
    // The bytes as stored: the prep pass reads them as the CPU bake does.
    p.source.stripSrgb = true;
    p.source.ok = true;
    p.lumAlpha  = lum;
    p.forceBc3  = pp == TexturePostProcess::DiffuseAlphaFromLuminanceForceBC3;
    p.floorByte = albedoLumFloor;
    p.tintRGB   = tintRGB;
    p.palette   = palette;
    p.paletteInputSrgb = IsSrgbColorFormat(src);
    p.ok = true;
    return p;
}

// The decoded LUT (SampleLookupColor's g_lutCache entry) as a texture the
// runtime's palette lookup reads, in the LUT's own gamma. Game thread.
static std::shared_ptr<const ExtractedTexture> PaletteLutTexture(uint64_t lutKey)
{
    static std::unordered_map<uint64_t, std::shared_ptr<const ExtractedTexture>> s_lutTextures;
    const auto it = s_lutTextures.find(lutKey);
    if (it != s_lutTextures.end()) return it->second;
    const auto lit = g_lutCache.find(lutKey);
    if (lit == g_lutCache.end() || lit->second.rgba.empty()) return nullptr;
    const DecodedLut& dl = lit->second;
    if (!dl.w || !dl.h || dl.rgba.size() < (size_t)dl.w * dl.h * 4) return nullptr;
    ExtractedTexture t;
    t.hash       = FnvHashCombine(lutKey, kPaletteTextureTag);
    t.width      = dl.w;
    t.height     = dl.h;
    t.mipLevels  = 1;
    t.dxgiFormat = dl.bgra ? (dl.srgb ? DXGI_FORMAT_B8G8R8A8_UNORM_SRGB : DXGI_FORMAT_B8G8R8A8_UNORM)
                           : (dl.srgb ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM);
    t.pixels.assign(dl.rgba.begin(), dl.rgba.begin() + (size_t)dl.w * dl.h * 4);
    auto shared = std::make_shared<const ExtractedTexture>(std::move(t));
    s_lutTextures.emplace(lutKey, shared);
    return shared;
}

// Textures kept as stored, by kind, logged on a doubling cadence (the old
// path's [CpuTexture] line counts the ones still decoded). Game thread.
static void NoteTextureAsIs(const ExtractedTexture& t, const char* texName, const char* slotName)
{
    enum { kBc1Cutout, kBc2, kBc4, kSmoothness, kNormal, kMappedLum, kMappedPalette, kMappedFloor, kN };
    static uint64_t s_kind[kN] = {};
    static uint64_t s_total = 0;
    if (t.albedoMapping) {
        if (t.albedoMapping->maxRgbAlpha) ++s_kind[kMappedLum];
        if (t.albedoMapping->paletteHash) ++s_kind[kMappedPalette];
        if (t.albedoMapping->floorValue > 0.0f) ++s_kind[kMappedFloor];
    }
    else if (t.importEncoding == REMIXAPI_TEXTURE_ENCODING_SMOOTHNESS_IN_GREEN) ++s_kind[kSmoothness];
    else if (t.importEncoding == REMIXAPI_TEXTURE_ENCODING_NORMAL_TANGENT_XY) ++s_kind[kNormal];
    else if (t.vkFormat == RemixAPI::VkValue::kBc1RgbaUnorm ||
             t.vkFormat == RemixAPI::VkValue::kBc1RgbaSrgb) ++s_kind[kBc1Cutout];
    else if (t.vkFormat == RemixAPI::VkValue::kBc4Unorm) ++s_kind[kBc4];
    else ++s_kind[kBc2];
    ++s_total;
    if ((s_total & (s_total - 1)) != 0) return;
    _MESSAGE("FO4RemixPlugin: [VNext] %llu textures as stored: bc1Cutout=%llu bc2=%llu bc4=%llu "
             "smoothness=%llu normal=%llu mappedLumAlpha=%llu mappedPalette=%llu mappedFloor=%llu "
             "(last: \"%s\" slot=%s fmt=%u vkFormat=%u encoding=%u %ux%u mips=%u)",
             (unsigned long long)s_total, (unsigned long long)s_kind[kBc1Cutout],
             (unsigned long long)s_kind[kBc2], (unsigned long long)s_kind[kBc4],
             (unsigned long long)s_kind[kSmoothness], (unsigned long long)s_kind[kNormal],
             (unsigned long long)s_kind[kMappedLum], (unsigned long long)s_kind[kMappedPalette],
             (unsigned long long)s_kind[kMappedFloor],
             texName ? texName : "", slotName ? slotName : "?", (unsigned)t.dxgiFormat, t.vkFormat,
             t.importEncoding, t.width, t.height, t.mipLevels);
}

// ---------------------------------------------------------------------------
// Async texture conversion workers (2026-07-09 pop-in speed).
//
// Everything downstream of the GPU readback -- BC decompression, octahedral
// normal encoding, smoothness inversion, palette/tint/lum-floor bakes, mip
// packing -- is pure CPU work on plugin-owned buffers, and it dominated the
// resolve loop's cost (a 2048^2 BC chain is ~5.6M texels of scalar decode;
// normals additionally pay per-pixel sqrt + octahedral math). Running it
// inline serialized the whole streaming burst onto the game render thread;
// under the ResolveBudgetMs cap that made pop-in crawl (~180ms of decode
// throughput per second of game time). These workers run the conversion in
// parallel off-thread: ExtractMaterialTexture enqueues a job when the
// readback lands and returns "pending" (0); the resolver's normal retry
// finds the finished result a tick or two later and only pays cache-store +
// Remix upload on the game thread.
//
// Thread contract: jobs carry copies/moves of everything they touch (raw
// mips, palette table, params) -- no engine pointers, no shared caches.
// g_textureCache / g_lutCache stay game-thread-only; the only cross-thread
// state is the queue + done map under g_texConvMutex.
// ---------------------------------------------------------------------------
struct TextureConversionJob {
    uint64_t hash = 0;
    std::vector<ExtractedTexture> mips;   // raw readback output, moved in
    TexturePostProcess postProcess = TexturePostProcess::None;
    uint8_t  minRoughness   = 0;
    uint8_t  albedoLumFloor = 0;
    uint32_t tintRGB        = 0xFFFFFFu;
    PaletteRemapTable palTable = {};
    bool     palTableValid  = false;
    // [Performance] VNextTextures: pack the readback as it is (asIs.ok), or
    // do so for a BC1 cutout under DiffuseBC1Alpha or DiffuseAlphaFromLuminance
    // (bc1CutoutAsIs).
    AsIsPlan asIs;
    bool     bc1CutoutAsIs  = false;
    // ...or the runtime makes the albedo from the blocks (albedoMap.ok).
    AlbedoMapPlan albedoMap;
    bool     isDiffuseSlot  = false;      // debug-dump routing only
    // DiffuseDirtAlpha: alpha scale in 1/256 steps (TextureAlphaScale).
    uint32_t alphaScaleQ    = TextureAlphaScale::kAlphaScaleOne;
    // [Effects] PaletteAlpha: texture alpha ramp (TextureAlphaScale::PackRamp), 0 = none.
    uint32_t alphaRamp      = 0;
    std::string texName;                  // logging only
    // Persistent disk cache (see the block comment above DiskCacheDir).
    // diskLoadKey != 0: this job LOADS the converted chain from disk
    // instead of converting (mips empty). diskWriteKey != 0: write the
    // converted result to disk after a successful convert.
    uint64_t diskLoadKey  = 0;
    uint64_t diskWriteKey = 0;
    // Streamed texture upgrade ([Materials] TextureStreamUpgrade): the job
    // runs under a private key (`hash`) so it never meets the live texture's
    // rendezvous, but the chain it produces belongs to `publicHash` -- the
    // hash stamped into the result and the disk file (0 = `hash`). With
    // d3dDevice set, the worker also wraps the result in an immutable D3D11
    // texture (sRGB stripped when d3dUnorm, as the renderer does for albedo)
    // so the game thread only has to prepare and queue the in-place replace.
    uint64_t publicHash   = 0;
    Microsoft::WRL::ComPtr<ID3D11Device> d3dDevice;
    bool     d3dUnorm     = false;
};

struct CompletedTextureConversion {
    ExtractedTexture packed;   // pixels empty => conversion dropped/failed
    uint64_t doneFrame = 0;    // for the orphan TTL sweep
    Microsoft::WRL::ComPtr<ID3D11Texture2D> d3dTex;  // streamed upgrade only
};

// Worker thread (D3D11 device creation is free-threaded). Immutable,
// shader-resource only -- the shape the runtime's D3D11 import accepts.
static Microsoft::WRL::ComPtr<ID3D11Texture2D>
CreateUpgradeD3DTexture(ID3D11Device* device, const ExtractedTexture& p, bool unorm)
{
    Microsoft::WRL::ComPtr<ID3D11Texture2D> out;
    if (!device || p.pixels.empty() || p.width == 0 || p.height == 0) return out;
    const DXGI_FORMAT fmt = unorm ? StripSrgb(p.dxgiFormat) : p.dxgiFormat;
    uint32_t blockSize = 0;
    const bool bc = IsBlockCompressed(fmt, blockSize);
    if (!bc) {
        switch (fmt) {
        case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
            break;
        default:
            return out;
        }
    }
    const uint32_t mipCount = p.mipLevels > 0 ? p.mipLevels : 1;
    std::vector<D3D11_SUBRESOURCE_DATA> init;
    init.reserve(mipCount);
    size_t offset = 0;
    for (uint32_t i = 0; i < mipCount; ++i) {
        const uint32_t w = (std::max)(1u, p.width >> i);
        const uint32_t h = (std::max)(1u, p.height >> i);
        const size_t pitch = bc ? (size_t)(std::max)(1u, (w + 3) / 4) * blockSize : (size_t)w * 4;
        const size_t rows  = bc ? (size_t)(std::max)(1u, (h + 3) / 4) : (size_t)h;
        if (offset + pitch * rows > p.pixels.size()) break;
        init.push_back({ p.pixels.data() + offset, (UINT)pitch, 0 });
        offset += pitch * rows;
    }
    if (init.empty()) return out;
    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = p.width;
    desc.Height = p.height;
    desc.MipLevels = (UINT)init.size();
    desc.ArraySize = 1;
    desc.Format = fmt;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device->CreateTexture2D(&desc, init.data(), &out))) out.Reset();
    return out;
}

static std::mutex                       g_texConvMutex;
static std::condition_variable          g_texConvCv;
static std::deque<TextureConversionJob> g_texConvJobs;
static std::unordered_map<uint64_t, CompletedTextureConversion> g_texConvDone;
static std::unordered_set<uint64_t>     g_texConvInflight;  // queued or converting
// Never destroyed: the game ends its process with these threads still running, and
// destroying a running std::thread aborts the program.
static std::vector<std::thread>&        g_texConvWorkers = *new std::vector<std::thread>;
static bool                             g_texConvStop = false;  // guarded by g_texConvMutex

// Raw-mip bytes currently parked in g_texConvJobs (guarded by g_texConvMutex).
// MaxPendingTextureReadbacks caps only CONCURRENT readbacks; slots turn over
// every few ticks while the below-normal-priority workers starve exactly when
// the game saturates all cores (streaming bursts), so without a bound the
// conveyor's output -- hundreds of unique textures x several MiB of raw
// chains -- accumulated outside every budget. Past the cap, jobs are dropped
// and the caller's retry re-runs the readback later (bounded by the readback
// cap), so the queue self-heals once the workers catch up.
static size_t           g_texConvJobsBytes = 0;
static constexpr size_t kMaxTexConvJobsBytes = 256ull << 20;  // 256 MiB

static size_t TexConvJobBytes(const TextureConversionJob& job) {
    size_t n = 0;
    for (const auto& mip : job.mips) n += mip.pixels.size();
    return n;
}

// ---- Persistent disk cache of converted chains (2026-07-13) ----
// The convert stage (BC decode + octahedral/invert/tint/palette bakes)
// costs ~11ms per chain across ~2k unique chains in a fresh area -- the
// pop-in floor once everything upstream went async. The output is
// deterministic for a given content hash (name + resident-resolution fold
// + variant params), so persist it: the first session converts and writes,
// every later one streams the converted bytes back on the same worker
// threads. The file key folds the SOURCE resource's desc and the file it was
// read from (texture_stamp.h) on top of the name hash, so another texture
// mod never gets the previous one's pixels.
// Threading: probe runs on the game thread; load/store/sweep run on the
// decode workers. Directory init is call_once-guarded.
struct DiskCacheHeader {
    uint32_t magic;        // 'FRT1'
    uint32_t version;
    uint64_t key;
    uint64_t hash;
    uint32_t width;
    uint32_t height;
    uint32_t mipLevels;
    uint32_t dxgiFormat;
    uint64_t pixelBytes;
};
constexpr uint32_t kDiskCacheMagic   = 0x31545246u;  // 'FRT1'
// Bump on any pipeline or key change: files of another version are never
// served and age out through the size-cap sweep.
constexpr uint32_t kDiskCacheVersion = 6;

static std::once_flag g_diskCacheDirOnce;
static char g_diskCacheDir[MAX_PATH] = {};
static bool g_diskCacheDirOk = false;
// Keys stat'ed and found absent this session (game thread only): the
// resolver re-probes pending textures every 2 frames, and one stat per
// probe per texture adds up during bursts.
static std::unordered_set<uint64_t> g_diskProbeMissing;

static const char* DiskCacheDir() {
    std::call_once(g_diskCacheDirOnce, [] {
        char base[MAX_PATH] = {};
        if (!GetEnvironmentVariableA("LOCALAPPDATA", base, sizeof(base))) return;
        char path[MAX_PATH];
        sprintf_s(path, "%s\\FO4Remix", base);
        CreateDirectoryA(path, nullptr);
        sprintf_s(g_diskCacheDir, "%s\\FO4Remix\\texcache", base);
        CreateDirectoryA(g_diskCacheDir, nullptr);
        g_diskCacheDirOk =
            GetFileAttributesA(g_diskCacheDir) != INVALID_FILE_ATTRIBUTES;
        _MESSAGE("FO4RemixPlugin: [TexCache] disk cache %s at %s (cap %u GiB)",
                 g_diskCacheDirOk ? "ready" : "UNAVAILABLE",
                 g_diskCacheDir, g_config.diskTextureCacheGiB);
    });
    return g_diskCacheDirOk ? g_diskCacheDir : nullptr;
}

static bool DiskCachePath(uint64_t key, char out[MAX_PATH]) {
    const char* dir = DiskCacheDir();
    if (!dir) return false;
    sprintf_s(out, MAX_PATH, "%s\\%016llX.tex", dir, (unsigned long long)key);
    return true;
}

// Game thread.
static uint64_t DiskCacheKeyFold(uint64_t hash, const D3D11_TEXTURE2D_DESC& sd, const char* texName) {
    uint64_t k = FnvHashCombine(hash, 0xD15C0000u | kDiskCacheVersion);
    k = FnvHashCombine(k, ((uint64_t)sd.Format << 48) |
                          ((uint64_t)sd.MipLevels << 40) |
                          ((uint64_t)sd.Width << 20) | sd.Height);
    return FnvHashCombine(k, TextureStamp::Of(texName));
}

static bool DiskCacheLoad(uint64_t key, uint64_t expectHash, ExtractedTexture& out) {
    char path[MAX_PATH];
    if (!DiskCachePath(key, path)) return false;
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    bool ok = false;
    DiskCacheHeader h = {};
    DWORD got = 0;
    LARGE_INTEGER fileSize = {};
    if (GetFileSizeEx(f, &fileSize) &&
        ReadFile(f, &h, sizeof(h), &got, nullptr) && got == sizeof(h) &&
        h.magic == kDiskCacheMagic && h.version == kDiskCacheVersion &&
        h.key == key && h.hash == expectHash &&
        h.pixelBytes > 0 && h.pixelBytes < (512ull << 20) &&
        (uint64_t)fileSize.QuadPart == sizeof(h) + h.pixelBytes &&
        h.width > 0 && h.width <= 16384 && h.height > 0 && h.height <= 16384) {
        out.hash       = h.hash;
        out.width      = h.width;
        out.height     = h.height;
        out.mipLevels  = h.mipLevels;
        out.dxgiFormat = (DXGI_FORMAT)h.dxgiFormat;
        out.pixels.resize((size_t)h.pixelBytes);
        DWORD pgot = 0;
        ok = ReadFile(f, out.pixels.data(), (DWORD)h.pixelBytes, &pgot, nullptr) &&
             pgot == (DWORD)h.pixelBytes;
    }
    CloseHandle(f);
    if (!ok) out = {};
    return ok;
}

static void DiskCacheStore(uint64_t key, const ExtractedTexture& packed) {
    char path[MAX_PATH];
    if (!DiskCachePath(key, path)) return;
    char tmp[MAX_PATH];
    sprintf_s(tmp, "%s.tmp", path);
    HANDLE f = CreateFileA(tmp, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DiskCacheHeader h = {};
    h.magic      = kDiskCacheMagic;
    h.version    = kDiskCacheVersion;
    h.key        = key;
    h.hash       = packed.hash;
    h.width      = packed.width;
    h.height     = packed.height;
    h.mipLevels  = packed.mipLevels;
    h.dxgiFormat = (uint32_t)packed.dxgiFormat;
    h.pixelBytes = packed.pixels.size();
    DWORD wrote = 0;
    const bool ok =
        WriteFile(f, &h, sizeof(h), &wrote, nullptr) && wrote == sizeof(h) &&
        WriteFile(f, packed.pixels.data(), (DWORD)packed.pixels.size(),
                  &wrote, nullptr) && wrote == (DWORD)packed.pixels.size();
    CloseHandle(f);
    if (!ok || !MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileA(tmp);
    }
}

// Size-cap sweep, once per session on a worker thread: delete oldest files
// (by last write) until the folder is back under 90% of the cap.
static void DiskCacheSweep() {
    const char* dir = DiskCacheDir();
    if (!dir) return;
    struct Ent { std::string path; uint64_t size; FILETIME wt; };
    std::vector<Ent> ents;
    uint64_t total = 0;
    char pat[MAX_PATH];
    sprintf_s(pat, "%s\\*.tex", dir);
    WIN32_FIND_DATAA fd = {};
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        Ent e;
        e.path = std::string(dir) + "\\" + fd.cFileName;
        e.size = ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
        e.wt   = fd.ftLastWriteTime;
        total += e.size;
        ents.push_back(std::move(e));
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    const uint64_t capBytes =
        (uint64_t)(std::max)(1u, g_config.diskTextureCacheGiB) << 30;
    if (total <= capBytes) return;
    std::sort(ents.begin(), ents.end(), [](const Ent& a, const Ent& b) {
        return CompareFileTime(&a.wt, &b.wt) < 0;
    });
    const uint64_t target = capBytes / 10 * 9;
    size_t deleted = 0;
    for (const Ent& e : ents) {
        if (total <= target) break;
        if (DeleteFileA(e.path.c_str())) {
            total -= e.size;
            ++deleted;
        }
    }
    _MESSAGE("FO4RemixPlugin: [TexCache] size sweep: deleted %zu oldest files, "
             "now %llu MiB (cap %u GiB)",
             deleted, (unsigned long long)(total >> 20),
             g_config.diskTextureCacheGiB);
}

// Age-sweep completed decodes nobody consumed (drawable evicted mid-decode,
// or the resolution fold changed the hash mid-flight). Each orphan pins a
// fully decoded packed mip chain (~22 MiB at the 2048 cap) OUTSIDE every
// budget (CpuTextureCacheMiB never sees it). Caller holds g_texConvMutex.
static void SweepTexConvDoneLocked() {
    if (g_texConvDone.empty()) return;
    const uint64_t now = Diagnostics::CurrentFrameIndex();
    for (auto it = g_texConvDone.begin(); it != g_texConvDone.end();) {
        if (now - it->second.doneFrame > 600) {
            it = g_texConvDone.erase(it);
        } else {
            ++it;
        }
    }
}

// The conversion tail moved out of ExtractMaterialTexture: pure function of
// the job, runs on a worker thread. Returns the packed mip chain; empty
// pixels signal "drop" (exactly the cases that returned 0 inline before).
static ExtractedTexture ConvertReadbackMips(TextureConversionJob& job)
{
    std::vector<ExtractedTexture>& mips = job.mips;
    const char* texName = job.texName.c_str();
    const TexturePostProcess postProcess = job.postProcess;
    if (mips.empty()) return {};
    const DXGI_FORMAT srcFormat = mips[0].dxgiFormat;

    // [Performance] VNextTextures: the blocks as they are, no decode. A chain
    // that cannot be packed takes the CPU path below.
    if (job.asIs.ok) {
        ExtractedTexture packed = PackAsIs(mips, job.hash, job.asIs);
        if (!packed.pixels.empty()) return packed;
    }
    // The runtime makes the albedo (AlbedoMapping). Luminance alpha applies
    // where the CPU bake applies it: BC1 without a cutout, and BC3 under
    // ForceBC3. With nothing left to bake, the paths below take the chain.
    if (job.albedoMap.ok) {
        const AlbedoMapPlan& m = job.albedoMap;
        const DXGI_FORMAT unormSrc = TypelessToUnorm(srcFormat);
        const bool bc1 = IsBC1Format(srcFormat);
        const bool bc3 = unormSrc == DXGI_FORMAT_BC3_UNORM || unormSrc == DXGI_FORMAT_BC3_UNORM_SRGB;
        const bool cutout = bc1 && Bc1HasTransparentTexels(mips[0].pixels.data(), mips[0].pixels.size());
        const bool maxRgb = m.lumAlpha && ((bc1 && !cutout) || (bc3 && m.forceBc3));
        if (maxRgb || m.palette || m.floorByte != 0) {
            ExtractedTexture packed = PackAsIs(mips, job.hash, m.source);
            if (!packed.pixels.empty()) {
                auto map = std::make_shared<AlbedoMapping>();
                map->sourceHash  = FnvHashCombine(job.hash, kMappedSourceTag);
                map->maxRgbAlpha = maxRgb;
                map->floorValue  = m.floorByte / 255.0f;
                // The CPU bake skips the tint where the palette replaces the color.
                map->tintRGB     = m.palette ? 0xFFFFFFu : m.tintRGB;
                if (m.palette) {
                    map->paletteHash      = m.paletteHash;
                    map->paletteRow       = m.paletteRow;
                    map->paletteInput     = m.paletteInput;
                    map->paletteInputSrgb = m.paletteInputSrgb;
                    map->paletteShade     = m.hairShade ? 1.8f : 0.0f;
                    map->paletteTexture   = m.paletteTexture;
                    float lo = 0.0f, hi = 1.0f;
                    if (TextureAlphaScale::UnpackRamp(m.alphaRamp, lo, hi)) {
                        map->alphaScale = 1.0f / (hi - lo);
                        map->alphaBias  = -lo * map->alphaScale;
                    }
                }
                packed.albedoMapping = std::move(map);
                return packed;
            }
        }
    }
    if (job.bc1CutoutAsIs && IsBC1Format(srcFormat) &&
        Bc1HasTransparentTexels(mips[0].pixels.data(), mips[0].pixels.size())) {
        const AsIsPlan cutout = PlanBc1CutoutAsIs(srcFormat);
        if (cutout.ok) {
            ExtractedTexture packed = PackAsIs(mips, job.hash, cutout);
            if (!packed.pixels.empty()) return packed;
        }
    }

    // Per-mip pipeline: BC2 (DXT3) -> RGBA8, then any further BC decompression
    // handled by the post-process stage's BC5/BC1 decoders. Each step operates
    // on a single mip so the existing single-mip-aware functions need no
    // changes.
    // Does this job apply any per-pixel work? Pass-through textures stay in
    // their compressed source format (the runtime decodes BC natively and
    // it is far smaller in VRAM); anything with a transform or bake needs
    // real pixels.
    // SpecGlossRaw ships the _s map as authored (compressed pass-through).
    // DiffuseBC1Alpha decodes only BC1 cutouts, which its own stage does.
    const bool needsDecodedPixels =
        (postProcess != TexturePostProcess::None &&
         postProcess != TexturePostProcess::SpecGlossRaw &&
         postProcess != TexturePostProcess::DiffuseBC1Alpha) ||
        job.palTableValid ||
        job.tintRGB != 0xFFFFFFu ||
        job.albedoLumFloor > 0;

    for (auto& mip : mips) {
        DecompressBC2(mip);
        // BC4 has no remixapi format, so it can never pass through
        // compressed -- decode to RGBA8 grayscale up front; the transform
        // stages below then treat it like any uncompressed input.
        if (mip.dxgiFormat == DXGI_FORMAT_BC4_UNORM ||
            mip.dxgiFormat == DXGI_FORMAT_BC4_TYPELESS) {
            DecompressBC(mip, BCTransform::None);
            // An _s map in BC4 has no green: sampled, it reads (R, 0, 0).
            // Keep that (gloss 0) instead of the grey replicate, so the CPU
            // conversion and the runtime's decode of an imported BC4 agree.
            const bool specGlossLayout =
                postProcess == TexturePostProcess::SpecGlossRaw ||
                (postProcess == TexturePostProcess::InvertRGB && !g_config.specMapLegacyChannels);
            if (specGlossLayout && mip.dxgiFormat == DXGI_FORMAT_R8G8B8A8_UNORM) {
                for (uint32_t i = 0; i < mip.width * mip.height; i++) {
                    mip.pixels[i * 4 + 1] = 0;
                    mip.pixels[i * 4 + 2] = 0;
                }
            }
        }
        // BC7 decodes only when pixels are actually needed (2026-07-10).
        // Every transform used to DECLINE on BC7 -- smoothness maps shipped
        // un-inverted, octahedral normal encode never ran, tint/palette/
        // floor bakes fell back to flat approximations.
        if (needsDecodedPixels) {
            DecompressBC7(mip);
        }
    }

    // [Logging] LogTextures: format of the first 64 diffuse decodes.
    if (job.isDiffuseSlot && g_config.logTextures) {
        static std::atomic<int> s_logDiffuseFormat{0};
        if (s_logDiffuseFormat.fetch_add(1, std::memory_order_relaxed) < 64) {
            const auto& mip0 = mips[0];
            _MESSAGE("FO4RemixPlugin: DEBUG diffuse-extract tex='%s' fmt=%u %ux%u mips=%zu pp=%d",
                     texName,
                     (unsigned)mip0.dxgiFormat,
                     mip0.width, mip0.height, mips.size(),
                     (int)postProcess);
        }
    }

    // Apply post-processing per-mip. SmoothnessToRoughness and
    // ConvertNormalToOctahedral both run BC decode internally if needed and
    // emit RGBA8, so mips that started in different BC formats end up in a
    // common output format -- which matters because we concatenate them
    // into a single packed buffer below.
    // The finest mip decides whether a BC1 diffuse is a 1-bit cutout, so
    // every mip of the chain takes the same alpha rule.
    const bool bc1Cutout =
        (postProcess == TexturePostProcess::DiffuseAlphaFromLuminance ||
         postProcess == TexturePostProcess::DiffuseAlphaFromLuminanceForceBC3 ||
         postProcess == TexturePostProcess::DiffuseBC1Alpha) &&
        !mips.empty() && IsBC1Format(mips[0].dxgiFormat) &&
        Bc1HasTransparentTexels(mips[0].pixels.data(), mips[0].pixels.size());
    for (auto& mip : mips) {
        if (postProcess == TexturePostProcess::SpecGlossRaw) {
            // Untouched data; only the sRGB tag goes (see StripSrgb).
            mip.dxgiFormat = StripSrgb((DXGI_FORMAT)mip.dxgiFormat);
        } else if (postProcess == TexturePostProcess::InvertRGB) {
            SmoothnessToRoughness(mip, g_config.specMapLegacyChannels);
            // Clamp roughness for decal surfaces. Bethesda's smoothness map is
            // often set to "very smooth" on decals; after InvertRGB that
            // becomes near-zero roughness (mirror) which the path tracer
            // renders literally. Vanilla DX11 hides this with specular
            // highlights. Clamping the RGB channels (which carry roughness
            // after our inversion) to >= minRoughness prevents mirror surfaces
            // while preserving relative variation. Only applied on the BC1/
            // BC3/BC5 -> RGBA8 path; BC7 / unknown formats fall through
            // SmoothnessToRoughness as-is and are not clamped here (acceptable
            // since they're rare).
            if (job.minRoughness > 0 &&
                (mip.dxgiFormat == DXGI_FORMAT_R8G8B8A8_UNORM ||
                 mip.dxgiFormat == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
                 mip.dxgiFormat == DXGI_FORMAT_B8G8R8A8_UNORM ||
                 mip.dxgiFormat == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)) {
                for (uint32_t i = 0; i < mip.width * mip.height; i++) {
                    if (mip.pixels[i * 4 + 0] < job.minRoughness) mip.pixels[i * 4 + 0] = job.minRoughness;
                    if (mip.pixels[i * 4 + 1] < job.minRoughness) mip.pixels[i * 4 + 1] = job.minRoughness;
                    if (mip.pixels[i * 4 + 2] < job.minRoughness) mip.pixels[i * 4 + 2] = job.minRoughness;
                }
            }
        } else if (postProcess == TexturePostProcess::Octahedral) {
            ConvertNormalToOctahedral(mip);
        } else if (postProcess == TexturePostProcess::DiffuseAlphaFromLuminance) {
            DiffuseAlphaFromLuminance_Apply(mip, /*forceForBC3=*/false, bc1Cutout);
        } else if (postProcess == TexturePostProcess::DiffuseAlphaFromLuminanceForceBC3) {
            DiffuseAlphaFromLuminance_Apply(mip, /*forceForBC3=*/true, bc1Cutout);
        } else if (postProcess == TexturePostProcess::DiffuseBC1Alpha) {
            // A BC1 cutout decodes to RGBA8 with its 1-bit alpha. Every other
            // texture passes through and samples the alpha the game sees.
            if (bc1Cutout) DecompressBC(mip, BCTransform::None);
        } else if (postProcess == TexturePostProcess::DiffuseDirtAlpha) {
            // BC3 keeps its blocks; BC1 alpha is 0 or 1 already. BC2 and BC7
            // were decoded to RGBA8 above.
            const DXGI_FORMAT f = TypelessToUnorm((DXGI_FORMAT)mip.dxgiFormat);
            if (f == DXGI_FORMAT_BC3_UNORM || f == DXGI_FORMAT_BC3_UNORM_SRGB) {
                TextureAlphaScale::ScaleBc3Blocks(mip.pixels.data(), mip.pixels.size(), job.alphaScaleQ);
            } else if (f == DXGI_FORMAT_R8G8B8A8_UNORM || f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
                       f == DXGI_FORMAT_B8G8R8A8_UNORM || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) {
                TextureAlphaScale::ScaleRgba8(mip.pixels.data(), mip.pixels.size(), job.alphaScaleQ);
            }
        } else if (postProcess == TexturePostProcess::ForceRGBA8) {
            // Decompress-only: BC1/BC3 (incl. SRGB) -> RGBA8, authored alpha
            // kept. Non-BC inputs pass through untouched.
            DecompressBC(mip, BCTransform::None);
        }
        // Grayscale-to-palette remap REPLACES the gray RGB with the LUT row
        // (engine-exact; see PaletteRemap_Apply). Composes at the tint slot:
        // AFTER the alpha stage (cutouts survive), BEFORE the luminance
        // floor. When it declines (BC7 input), the flat-tint fallback below
        // applies instead.
        bool remapped = false;
        if (job.palTableValid) {
            remapped = PaletteRemap_Apply(mip, job.palTable);
            // The remap table's output bytes are ALWAYS sRGB-encoded
            // (BuildPaletteRemapTable re-encodes with LinearToSrgb), so the
            // tag must say so even when the grayscale SOURCE was a plain
            // UNORM mask -- otherwise Remix linearizes already-gamma bytes
            // and palette surfaces come out over-dark.
            if (remapped && mip.dxgiFormat == DXGI_FORMAT_R8G8B8A8_UNORM) {
                mip.dxgiFormat = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
            }
        }
        // Skin/hair tint multiply composes AFTER the alpha stage (alpha
        // untouched -- hair cutouts survive) and BEFORE the luminance floor.
        if (!remapped && job.tintRGB != 0xFFFFFFu) {
            TintMultiply_Apply(mip, job.tintRGB);
        }
        // Metal albedo luminance floor composes AFTER the alpha stage so
        // synthesized / authored cutout alpha is preserved while dark RGB is
        // lifted (hue-preserving; see AlbedoLumFloor_Apply).
        if (job.albedoLumFloor > 0) {
            AlbedoLumFloor_Apply(mip, job.albedoLumFloor);
        }
        // [Effects] PaletteAlpha: the texture's part of the palette alpha.
        if (job.alphaRamp != 0) {
            uint8_t table[256];
            if (TextureAlphaScale::RampTable(job.alphaRamp, table)) {
                const DXGI_FORMAT f = TypelessToUnorm((DXGI_FORMAT)mip.dxgiFormat);
                if (f == DXGI_FORMAT_BC3_UNORM || f == DXGI_FORMAT_BC3_UNORM_SRGB) {
                    TextureAlphaScale::RampBc3Blocks(mip.pixels.data(), mip.pixels.size(), table);
                } else if (f == DXGI_FORMAT_R8G8B8A8_UNORM || f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
                           f == DXGI_FORMAT_B8G8R8A8_UNORM || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) {
                    TextureAlphaScale::RampRgba8(mip.pixels.data(), mip.pixels.size(), table);
                }
            }
        }
    }

    // --- Sanity: every mip must share the same final dxgiFormat. The pipeline
    // above produces RGBA8 for any BC source; uncompressed sources stay in
    // their original (BGRA8 / RGBA8) format. Mixed formats across mips would
    // mean a mid-chain decompression diverged -- bail rather than ship a
    // malformed packed buffer that dxvk-remix would interpret as garbage.
    DXGI_FORMAT chainFmt = mips[0].dxgiFormat;
    for (auto& mip : mips) {
        if (mip.dxgiFormat != chainFmt) {
            _MESSAGE("FO4RemixPlugin: ExtractMaterialTexture - mip format mismatch "
                     "(mip0=%u midmip=%u) for hash=0x%016llX, dropping",
                     (unsigned)chainFmt, (unsigned)mip.dxgiFormat, job.hash);
            return {};
        }
    }

    // Concatenate all mips into a single packed buffer. Remix expects the
    // mip chain tightly packed, mip0 first, no padding.
    ExtractedTexture extracted;
    extracted.hash       = job.hash;
    extracted.width      = mips[0].width;
    extracted.height     = mips[0].height;
    extracted.dxgiFormat = chainFmt;
    extracted.mipLevels  = (uint32_t)mips.size();
    // Decoded or converted: a bake ran, or the chain left its source format
    // (an sRGB tag dropped from data is not a decode).
    extracted.cpuDecoded = needsDecodedPixels ||
        StripSrgb(TypelessToUnorm(chainFmt)) != StripSrgb(TypelessToUnorm(srcFormat));

    size_t total = 0;
    for (const auto& mip : mips) total += mip.pixels.size();
    extracted.pixels.reserve(total);
    for (auto& mip : mips) {
        extracted.pixels.insert(extracted.pixels.end(),
                                mip.pixels.begin(), mip.pixels.end());
    }
    return extracted;
}

static void TextureConversionWorkerMain()
{
    // One-time disk-cache size sweep, off the game thread.
    if (g_config.diskTextureCache) {
        static std::once_flag s_diskSweepOnce;
        std::call_once(s_diskSweepOnce, [] { DiskCacheSweep(); });
    }
    for (;;) {
        TextureConversionJob job;
        {
            std::unique_lock<std::mutex> lk(g_texConvMutex);
            g_texConvCv.wait(lk, [] { return g_texConvStop || !g_texConvJobs.empty(); });
            if (g_texConvStop) return;   // queued jobs dropped on shutdown, by design
            job = std::move(g_texConvJobs.front());
            g_texConvJobs.pop_front();
            const size_t jobBytes = TexConvJobBytes(job);
            g_texConvJobsBytes = g_texConvJobsBytes > jobBytes
                ? g_texConvJobsBytes - jobBytes : 0;
        }
        // Disk-cache load job: no convert, just stream the chain back.
        if (job.diskLoadKey != 0) {
            ExtractedTexture packed;
            if (DiskCacheLoad(job.diskLoadKey, job.publicHash ? job.publicHash : job.hash,
                              packed)) {
                // Files hold converted chains; an RGBA8 one was decoded.
                uint32_t blockSize = 0;
                packed.cpuDecoded = !IsBlockCompressed(packed.dxgiFormat, blockSize);
                static std::atomic<int> sHitLogs{0};
                const int n = sHitLogs.fetch_add(1, std::memory_order_relaxed);
                if (n < 8) {
                    _MESSAGE("FO4RemixPlugin: [TexCache] disk hit #%d "
                             "hash=0x%016llX %ux%u mips=%u (%zu KiB)",
                             n, (unsigned long long)job.hash,
                             packed.width, packed.height, packed.mipLevels,
                             packed.pixels.size() >> 10);
                }
                Microsoft::WRL::ComPtr<ID3D11Texture2D> d3dTex;
                if (job.d3dDevice) {
                    d3dTex = CreateUpgradeD3DTexture(job.d3dDevice.Get(), packed, job.d3dUnorm);
                }
                std::lock_guard<std::mutex> lk(g_texConvMutex);
                g_texConvDone[job.hash] = { std::move(packed),
                                            Diagnostics::CurrentFrameIndex(),
                                            std::move(d3dTex) };
                g_texConvInflight.erase(job.hash);
            } else {
                // Corrupt/stale file: delete it and post NOTHING -- an empty
                // done entry would negative-cache the hash. With the file
                // gone the resolver's next probe misses and takes the normal
                // readback + convert path.
                char path[MAX_PATH];
                if (DiskCachePath(job.diskLoadKey, path)) DeleteFileA(path);
                _MESSAGE("FO4RemixPlugin: [TexCache] BAD cache file for "
                         "hash=0x%016llX -- deleted, re-converting",
                         (unsigned long long)job.hash);
                std::lock_guard<std::mutex> lk(g_texConvMutex);
                g_texConvInflight.erase(job.hash);
            }
            continue;
        }
        // Exception fence (2026-07-12): this is the most allocation-heavy
        // code the plugin owns (mip-chain vectors, BC7 RGBA expansion,
        // palette remaps) and it used to run BARE on the worker -- one
        // bad_alloc/length_error escaped the thread proc, hit
        // std::terminate, and fast-failed the whole process (WER 0xc0000409
        // at abort in this DLL). A failed decode now just drops the
        // texture: an empty result routes through the existing
        // conversion-dropped path (negative cache) downstream.
        ExtractedTexture packed;
        const uint64_t convertT0 = PerfLog::NowNs();
        try {
            packed = ConvertReadbackMips(job);
            // [PluginTexture] / session summary: decode vs as-stored packing.
            PerfLog::AddTextureConvertNs(PerfLog::NowNs() - convertT0, packed.vnextAsIs);
        } catch (const std::exception& e) {
            static std::atomic<int> sConvCatch{0};
            const int n = sConvCatch.fetch_add(1, std::memory_order_relaxed);
            if (n < 16) {
                _MESSAGE("FO4RemixPlugin: [TexConvert] worker C++ exception #%d "
                         "hash=0x%016llX what=%s -- texture dropped",
                         n, (unsigned long long)job.hash, e.what());
            }
            packed = {};
        } catch (...) {
            static std::atomic<int> sConvCatchU{0};
            const int n = sConvCatchU.fetch_add(1, std::memory_order_relaxed);
            if (n < 16) {
                _MESSAGE("FO4RemixPlugin: [TexConvert] worker unknown C++ exception "
                         "#%d hash=0x%016llX -- texture dropped",
                         n, (unsigned long long)job.hash);
            }
            packed = {};
        }
        // Persist the converted chain so later sessions skip the readback +
        // convert entirely (see DiskCacheDir). Written before publishing so
        // a consumer evicting the CPU-cache copy can't race the write.
        if (job.publicHash != 0 && !packed.pixels.empty()) packed.hash = job.publicHash;
        // A chain kept as stored is never written: the file holds no flags,
        // and a session without VNextTextures would upload raw blocks as a
        // converted chain.
        if (job.diskWriteKey != 0 && g_config.diskTextureCache &&
            !packed.pixels.empty() && !packed.vnextAsIs) {
            DiskCacheStore(job.diskWriteKey, packed);
        }
        Microsoft::WRL::ComPtr<ID3D11Texture2D> d3dTex;
        if (job.d3dDevice && !packed.pixels.empty()) {
            d3dTex = CreateUpgradeD3DTexture(job.d3dDevice.Get(), packed, job.d3dUnorm);
        }
        {
            std::lock_guard<std::mutex> lk(g_texConvMutex);
            g_texConvDone[job.hash] = { std::move(packed),
                                        Diagnostics::CurrentFrameIndex(),
                                        std::move(d3dTex) };
            g_texConvInflight.erase(job.hash);
        }
    }
}

static void EnqueueTextureConversion(TextureConversionJob&& job)
{
    std::lock_guard<std::mutex> lk(g_texConvMutex);
    if (g_texConvStop) return;

    // Orphan sweep (unconditional -- the old size()>64 gate meant up to 64
    // orphans, ~1.4 GiB worst case, survived indefinitely once a streaming
    // burst ended, and even past 64 only a fresh enqueue could reap them).
    // The Tick sweep cadence also calls this via SweepTextureQueues.
    SweepTexConvDoneLocked();

    // Queue byte bound (see g_texConvJobsBytes): drop rather than park
    // unbounded raw chains; the caller keeps reporting pending and its
    // retry re-runs the readback once the workers have drained the queue.
    const size_t jobBytes = TexConvJobBytes(job);
    if (g_texConvJobsBytes + jobBytes > kMaxTexConvJobsBytes) {
        static std::atomic<int> sDropLogs{0};
        const int n = sDropLogs.fetch_add(1, std::memory_order_relaxed);
        if (n < 16) {
            _MESSAGE("FO4RemixPlugin: [TexConvert] queue full (%zu MiB), "
                     "dropping job #%d hash=0x%016llX (%zu KiB) -- retry "
                     "re-reads it back",
                     g_texConvJobsBytes >> 20, n,
                     (unsigned long long)job.hash, jobBytes >> 10);
        }
        return;
    }

    g_texConvJobsBytes += jobBytes;
    g_texConvInflight.insert(job.hash);
    g_texConvJobs.push_back(std::move(job));

    if (g_texConvWorkers.empty()) {
        // Pool size = [Performance] DecodeWorkerPercent of logical cores,
        // clamped to [1, cores - 1]: at least one worker (an empty pool
        // would strand every queued texture) and at least one core left
        // untouched. hardware_concurrency() can return 0 on exotic setups;
        // treat that as 4 cores.
        unsigned hw = std::thread::hardware_concurrency();
        if (hw == 0) hw = 4;
        unsigned count = (hw * g_config.decodeWorkerPercent + 50u) / 100u;
        if (count < 1) count = 1;
        if (hw > 1 && count > hw - 1) count = hw - 1;
        // Bandwidth ceiling: decode is DRAM-bound; more workers past this
        // point contend with the game instead of adding throughput
        // (8 workers measured slower than 4 on a 32-logical-core machine).
        if (g_config.decodeWorkerMax > 0 && count > g_config.decodeWorkerMax) {
            count = g_config.decodeWorkerMax;
        }
        for (unsigned i = 0; i < count; ++i) {
            g_texConvWorkers.emplace_back([] {
                // Below-normal priority: decode throughput matters, but never
                // at the cost of the game's own render/worker threads when the
                // CPU is saturated.
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
                TextureConversionWorkerMain();
            });
        }
        _MESSAGE("FO4RemixPlugin: [TexConvert] started %u texture decode workers "
                 "(%u%% of %u logical cores)",
                 count, g_config.decodeWorkerPercent, hw);
    }
    g_texConvCv.notify_one();
}

void BsExtraction::StopTextureConversionWorkers()
{
    {
        std::lock_guard<std::mutex> lk(g_texConvMutex);
        if (g_texConvWorkers.empty()) return;
        g_texConvStop = true;
    }
    g_texConvCv.notify_all();
    for (auto& t : g_texConvWorkers) {
        if (t.joinable()) t.join();
    }
    g_texConvWorkers.clear();
    _MESSAGE("FO4RemixPlugin: [TexConvert] texture decode workers stopped");
}

// Defined with the async mesh-parse front-end below (same Tick cadence:
// parses whose drawable was evicted mid-decode age out like textures).
static void SweepMeshParseQueues();

void BsExtraction::SweepTextureQueues()
{
    {
        std::lock_guard<std::mutex> lk(g_texConvMutex);
        SweepTexConvDoneLocked();
    }
    SweepMeshParseQueues();
}

// ---------------------------------------------------------------------------
// Generic texture extraction from any NiTexture slot
// ---------------------------------------------------------------------------
// ---- GPU texture import --------------------------------------------------
// Imported roughness maps still hold smoothness; the runtime inverts them and
// floors the result at the material's roughnessConstant. Written on the game
// thread (TryGpuImport), read on the Remix thread (SubmitDrawableOnRemixThread),
// so every access takes g_importedSmoothnessFloorMutex.
static std::unordered_map<uint64_t, uint8_t> g_importedSmoothnessFloor;
static std::mutex g_importedSmoothnessFloorMutex;

bool BsExtraction::GetImportedSmoothnessFloor(uint64_t textureHash, uint8_t* outFloor)
{
    std::lock_guard<std::mutex> lock(g_importedSmoothnessFloorMutex);
    auto it = g_importedSmoothnessFloor.find(textureHash);
    if (it == g_importedSmoothnessFloor.end()) return false;
    if (outFloor) *outFloor = it->second;
    return true;
}

namespace {
enum GpuImportOutcome : uint32_t {
    kImportAccepted, kImportUsage, kImportBind, kImportShape, kImportFormat,
    kImportRuntime, kImportOutcomeCount
};
const char* const kGpuImportSlots[] = { "diffuse", "normal", "roughness", "emissive" };
constexpr uint32_t kGpuImportSlotCount = 4;
uint64_t g_gpuImportStats[kGpuImportSlotCount][kImportOutcomeCount] = {};
uint64_t g_gpuImportAttempts = 0;

// Which of the four slots this is, and whether its extraction parameters are
// ones the runtime can reproduce without the CPU conversion.
int GpuImportSlot(const char* slotName, TexturePostProcess postProcess, uint8_t minRoughness)
{
    if (!slotName) return -1;
    if (std::strcmp(slotName, "diffuse") == 0)
        return (postProcess == TexturePostProcess::None && minRoughness == 0) ? 0 : -1;
    if (!g_config.gpuImportMaterialMaps) return -1;
    if (std::strcmp(slotName, "emissive") == 0)
        return postProcess == TexturePostProcess::None ? 3 : -1;
    if (!RemixAPI::SupportsD3D11ImportEncodings()) return -1;
    // water_normal is a separate slot name: translucent water keeps the
    // octahedral CPU path because only the opaque material decodes XY.
    if (std::strcmp(slotName, "normal") == 0)
        return postProcess == TexturePostProcess::Octahedral ? 1 : -1;
    if (std::strcmp(slotName, "roughness") == 0)
        return (postProcess == TexturePostProcess::InvertRGB ||
                postProcess == TexturePostProcess::SpecGlossRaw) ? 2 : -1;
    return -1;
}

// The post-process the import has to reproduce. Alpha-tested and alpha-
// blended diffuses ask for DiffuseAlphaFromLuminance or DiffuseBC1Alpha, but
// those stages only rewrite BC1; every other format leaves the texels exactly
// as authored, so for those the import samples what the CPU path would have
// uploaded. These were the bulk of the [CpuTexture] slot/postProcess count.
TexturePostProcess ImportPostProcess(const char* slotName, TexturePostProcess postProcess,
                                     DXGI_FORMAT format)
{
    if (postProcess != TexturePostProcess::DiffuseAlphaFromLuminance &&
        postProcess != TexturePostProcess::DiffuseBC1Alpha) return postProcess;
    if (!slotName || std::strcmp(slotName, "diffuse") != 0) return postProcess;
    switch (format) {
    case DXGI_FORMAT_BC1_TYPELESS: case DXGI_FORMAT_BC1_UNORM: case DXGI_FORMAT_BC1_UNORM_SRGB:
        return postProcess;
    default:
        return TexturePostProcess::None;
    }
}

// View format per slot. Colour slots mirror the CPU path: diffuse is sampled
// UNORM (the shader linearizes it), emissive keeps an sRGB view when the
// source has one. Data slots are always UNORM. The encoding says how the
// runtime reads the data.
DXGI_FORMAT GpuImportViewFormat(int slot, DXGI_FORMAT src, uint32_t* encoding)
{
    *encoding = REMIXAPI_TEXTURE_ENCODING_NONE;
    const bool keepSrgb = slot == 3;
    switch (src) {
    case DXGI_FORMAT_BC1_TYPELESS: case DXGI_FORMAT_BC1_UNORM:
        break;
    case DXGI_FORMAT_BC1_UNORM_SRGB:
        if (keepSrgb) return src;
        src = DXGI_FORMAT_BC1_UNORM; break;
    case DXGI_FORMAT_BC2_TYPELESS: case DXGI_FORMAT_BC2_UNORM:
        break;
    case DXGI_FORMAT_BC2_UNORM_SRGB:
        if (keepSrgb) return src;
        src = DXGI_FORMAT_BC2_UNORM; break;
    case DXGI_FORMAT_BC3_TYPELESS: case DXGI_FORMAT_BC3_UNORM:
        break;
    case DXGI_FORMAT_BC3_UNORM_SRGB:
        if (keepSrgb) return src;
        src = DXGI_FORMAT_BC3_UNORM; break;
    case DXGI_FORMAT_BC7_TYPELESS: case DXGI_FORMAT_BC7_UNORM:
        break;
    case DXGI_FORMAT_BC7_UNORM_SRGB:
        if (keepSrgb) return src;
        src = DXGI_FORMAT_BC7_UNORM; break;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM:
        break;
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        if (keepSrgb) return src;
        src = DXGI_FORMAT_R8G8B8A8_UNORM; break;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM:
        break;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        if (keepSrgb) return src;
        src = DXGI_FORMAT_B8G8R8A8_UNORM; break;
    // Two-channel and one-channel maps: only meaningful as normal/smoothness.
    // BC5_SNORM would sample signed, which the XY decode does not expect.
    case DXGI_FORMAT_BC5_TYPELESS: case DXGI_FORMAT_BC5_UNORM:
        if (slot != 1 && slot != 2) return DXGI_FORMAT_UNKNOWN;
        break;
    case DXGI_FORMAT_BC4_TYPELESS: case DXGI_FORMAT_BC4_UNORM:
        if (slot != 2) return DXGI_FORMAT_UNKNOWN;
        break;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
    // Typeless sources get their UNORM view.
    switch (src) {
    case DXGI_FORMAT_BC1_TYPELESS:      src = DXGI_FORMAT_BC1_UNORM; break;
    case DXGI_FORMAT_BC2_TYPELESS:      src = DXGI_FORMAT_BC2_UNORM; break;
    case DXGI_FORMAT_BC3_TYPELESS:      src = DXGI_FORMAT_BC3_UNORM; break;
    case DXGI_FORMAT_BC4_TYPELESS:      src = DXGI_FORMAT_BC4_UNORM; break;
    case DXGI_FORMAT_BC5_TYPELESS:      src = DXGI_FORMAT_BC5_UNORM; break;
    case DXGI_FORMAT_BC7_TYPELESS:      src = DXGI_FORMAT_BC7_UNORM; break;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: src = DXGI_FORMAT_R8G8B8A8_UNORM; break;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: src = DXGI_FORMAT_B8G8R8A8_UNORM; break;
    default: break;
    }
    if (slot == 1) {
        *encoding = REMIXAPI_TEXTURE_ENCODING_NORMAL_TANGENT_XY;
    } else if (slot == 2) {
        // Matches SmoothnessToRoughness: every FO4 _s format carries gloss
        // in green (red is the specular level). SpecMapLegacyChannels keeps
        // the old red decode for non-BC5 maps, for A/B.
        *encoding = (g_config.specMapLegacyChannels && src != DXGI_FORMAT_BC5_UNORM)
            ? REMIXAPI_TEXTURE_ENCODING_SMOOTHNESS_IN_RED
            : REMIXAPI_TEXTURE_ENCODING_SMOOTHNESS_IN_GREEN;
    }
    return src;
}

// Import breakdown, so a session log shows which slots import and why the
// rest fall back to the CPU path. Doubling cadence keeps it to ~20 lines.
void NoteGpuImport(int slot, GpuImportOutcome outcome)
{
    ++g_gpuImportStats[slot][outcome];
    ++g_gpuImportAttempts;
    if ((g_gpuImportAttempts & (g_gpuImportAttempts - 1)) != 0 || g_gpuImportAttempts < 64) return;
    for (uint32_t s = 0; s < kGpuImportSlotCount; ++s) {
        const uint64_t* n = g_gpuImportStats[s];
        _MESSAGE("FO4RemixPlugin: [GpuImport] %-9s accepted=%llu rejected usage=%llu bind=%llu "
                 "shape=%llu format=%llu runtime=%llu",
                 kGpuImportSlots[s], n[kImportAccepted], n[kImportUsage], n[kImportBind],
                 n[kImportShape], n[kImportFormat], n[kImportRuntime]);
    }
}
}  // namespace

// ---- In-place texture upgrade (redesign phase 3, [Materials] InPlaceTextureUpgrade)
// With it on, a GPU import is keyed by engine identity -- texture name, the
// variant folds ExtractMaterialTexture already makes (slot post-process,
// roughness floor, emissive sRGB role), view format, encoding and mip cap --
// instead of by D3D11 resource. One Remix handle per key. When the engine
// swaps the resource behind the NiTexture (the streamer replaces
// rendererData->resource with a larger or smaller mip set), the handle is
// re-pointed at the new resource with remixapi_ReplaceD3D11TextureEx on the
// Remix thread: same hash, same texture-table slot, so no material, mesh or
// BLAS changes and nothing is released or re-resolved. Game thread only
// (TryGpuImport and the Tick poll), except the atomics.
namespace {
struct InPlaceImport {
    NiTexture*  owner = nullptr;   // NiTexture last seen backing this handle
    uint64_t    nameHash = 0;      // FnvHash(owner->name): stale-pointer check
    uint64_t    identity = 0;      // resource identity last handed to Remix
    uint32_t    width = 0;         // that resource's mip-0 width
    uint64_t    bytes = 0;         // estimated size of the image Remix holds (after the upload cap)
    DXGI_FORMAT srcFormat = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT viewFormat = DXGI_FORMAT_UNKNOWN;
    uint32_t    encoding = 0;
    uint32_t    maxDimension = 0;
    int         slot = -1;
    // Settle gate (flicker fix): a new resource is replaced in only once it
    // has stayed the texture's resource for kInPlaceSettleFrames.
    uint64_t    candIdentity = 0;
    uint64_t    candFrame = 0;
    // The resource the handle samples. The runtime swaps an import for a copy of
    // at most rtx.vramBudget.releasedImportMaxSize (256) pixels as soon as the
    // engine destroys the resource, long before this file re-points the handle,
    // so the reference keeps the image whole until then. `replaced` is the one
    // before it, kept until the Remix thread has applied the replace.
    Microsoft::WRL::ComPtr<ID3D11Texture2D> held;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> replaced;
    uint64_t    replacedFrame = 0;
    // An alpha-tested or blended diffuse ([Materials] KeepSharpCutouts): its
    // shape is in the texture, so a smaller resource never replaces it.
    bool        cutout = false;
};
// Flicker fix (2026-09-28): the first in-place version re-pointed the handle
// at EVERY resource change, downgrades included. The streamer moves textures
// up and down as the camera moves, so handles flip-flopped between two
// images ([HostImport] "replaced in place" 10116 of 13568 imports in one
// session), and every flip dropped the texture's opacity micromap for a
// rebake (rtx.opacityMicromap.rebakeOnTextureChange; [OmmChurn]
// textureChangeRebakes in the hundreds per interval) -- the flicker. Now only
// a strictly larger resource (after the upload cap) replaces, and only after
// it has settled, so a 256 -> 512 -> 1024 -> 2048 stream-in costs one swap.
// A same-size or smaller resource (the engine streamed the sharp mips out, or
// loaded the texture again as a new resource) is followed too, after
// [Materials] TextureStreamReleaseFrames, so Remix never keeps an image the
// engine has moved on from next to the engine's current one.
constexpr uint64_t kInPlaceSettleFrames = 30;
// Under runtime VRAM pressure (remixapi_GetMemoryPressure level >= 1).
constexpr uint64_t kInPlaceReleasePressureFrames = 30;
// Frames the previous resource stays referenced after a replace was queued.
constexpr uint64_t kInPlaceReplacedHoldFrames = 30;
std::atomic<uint64_t> g_inPlaceCutoutsKept{0};
std::atomic<uint64_t> g_inPlaceDowngradesKept{0};
std::atomic<uint64_t> g_inPlaceReleased{0};
bool g_texMemoryPressure = false;  // game thread; refreshed by TickTextureStreamUpgrades

// Mip chain bytes Remix holds for a resource, after the upload cap.
uint64_t EstimateImportBytes(const D3D11_TEXTURE2D_DESC& desc, uint32_t maxDimension)
{
    uint32_t w = desc.Width, h = desc.Height, mips = desc.MipLevels ? desc.MipLevels : 1;
    while (maxDimension > 0 && mips > 1 && (w > maxDimension || h > maxDimension)) {
        w = (std::max)(w / 2, 1u);
        h = (std::max)(h / 2, 1u);
        --mips;
    }
    const uint64_t mip0 = ComputeMip0Size(w, h, desc.Format);
    return mips > 1 ? mip0 * 4 / 3 : mip0;
}
// By import hash. Never destroyed: the entries reference D3D11 textures, which must not be
// released while the process unloads its DLLs.
std::unordered_map<uint64_t, InPlaceImport>& g_inPlaceImports = *new std::unordered_map<uint64_t, InPlaceImport>();
std::unordered_map<NiTexture*, std::vector<uint64_t>> g_inPlaceByOwner;

std::atomic<uint64_t> g_inPlaceQueued{0};
std::atomic<uint64_t> g_inPlaceReplaced{0};
std::atomic<uint64_t> g_inPlaceDropped{0};
std::atomic<uint64_t> g_inPlaceFailed{0};
std::atomic<uint64_t> g_inPlaceSkipped{0};
std::atomic<uint64_t> g_texUpgradeFallbacks{0};
// Set when the runtime refuses a replace (rtx.hostImport.enableInPlaceTextureReplace
// off, or an error): new imports go back to the per-resource key.
std::atomic<bool>     g_inPlaceBroken{false};

void SetInPlaceOwner(uint64_t importHash, InPlaceImport& e, NiTexture* owner)
{
    if (e.owner == owner) return;
    if (e.owner) {
        auto it = g_inPlaceByOwner.find(e.owner);
        if (it != g_inPlaceByOwner.end()) {
            auto& v = it->second;
            v.erase(std::remove(v.begin(), v.end(), importHash), v.end());
            if (v.empty()) g_inPlaceByOwner.erase(it);
        }
    }
    e.owner = owner;
    if (owner) g_inPlaceByOwner[owner].push_back(importHash);
}

// Per-resource identity kept in the resource's private data, so a recycled
// pointer or a streamed replacement never reads as the same resource.
uint64_t ResourceIdentity(ID3D11Texture2D* source)
{
    static const GUID identityKey = {0x86c5b4a2, 0x9f87, 0x4be9,
        {0xb1, 0x82, 0xad, 0x9b, 0x19, 0x12, 0x43, 0x37}};
    static std::atomic<uint64_t> nextIdentity{1};
    uint64_t identity = 0;
    UINT size = sizeof(identity);
    if (FAILED(source->GetPrivateData(identityKey, &size, &identity)) || size != sizeof(identity)) {
        identity = nextIdentity.fetch_add(1, std::memory_order_relaxed);
        if (FAILED(source->SetPrivateData(identityKey, sizeof(identity), &identity))) return 0;
    }
    return identity;
}

// Prepares `source` and queues the replace for the Remix thread, which
// applies it only if the handle is still live. Updates the entry at once so
// the same swap is not queued twice.
bool QueueInPlaceReplace(uint64_t importHash, InPlaceImport& e, NiTexture* owner,
                         ID3D11Texture2D* source, const D3D11_TEXTURE2D_DESC& desc,
                         uint64_t identity)
{
    std::shared_ptr<void> token =
        RemixAPI::PrepareD3D11Texture(source, e.viewFormat, e.maxDimension);
    if (!token) {
        ++g_inPlaceFailed;
        return false;
    }
    auto replacement = std::make_shared<ExtractedTexture>();
    replacement->hash = importHash;
    replacement->gpuTexture = std::move(token);
    replacement->importEncoding = e.encoding;
    replacement->sourceIdentity = identity;
    replacement->dxgiFormat = e.viewFormat;
    replacement->width = desc.Width;
    replacement->height = desc.Height;
    replacement->mipLevels = desc.MipLevels;
    static std::atomic<int> sLogs{0};
    if (sLogs.fetch_add(1, std::memory_order_relaxed) < 40) {
        _MESSAGE("FO4RemixPlugin: [TexUpgrade] in-place hash=0x%llX %upx -> %upx (slot %d), "
                 "replacing the Remix texture in place",
                 (unsigned long long)importHash, e.width, (unsigned)desc.Width, e.slot);
    }
    RemixRenderer::QueueTextureReplace(std::move(replacement));
    SetInPlaceOwner(importHash, e, owner);
    e.identity = identity;
    e.width = desc.Width;
    e.bytes = EstimateImportBytes(desc, e.maxDimension);
    e.replaced = std::move(e.held);
    e.replacedFrame = Diagnostics::CurrentFrameIndex();
    e.held = source;
    ++g_inPlaceQueued;
    return true;
}

// SEH-guarded reads of engine objects that may be mid-teardown.
bool ReadLightingSlotTextures(void* material, NiTexture** out)
{
    __try {
        auto* mat = reinterpret_cast<BSLightingShaderMaterialBase*>(material);
        out[0] = mat->spDiffuseTexture;
        out[1] = mat->spNormalTexture;
        out[2] = mat->spSmoothnessSpecMaskTexture;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool ReadTextureSource(NiTexture* tex, uint64_t* nameHash, ID3D11Resource** resource)
{
    __try {
        const char* name = tex->name.c_str();
        *nameHash = FnvHash(name ? name : "");
        BSRenderData* rd = tex->rendererData;
        *resource = rd ? rd->resource : nullptr;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
}  // namespace

bool BsExtraction::InPlaceTextureUpgradeActive()
{
    return (g_config.inPlaceTextureUpgrade || g_config.textureStreamUpgrade) &&
           RemixAPI::SupportsD3D11TextureReplace() &&
           !g_inPlaceBroken.load(std::memory_order_relaxed);
}

// The engine texture is gone, or its address belongs to another one by now: stop
// asking about it. Its handles stay; a resolve that finds the texture again gives
// them their new owner (TryGpuImport).
static void ForgetOwner(NiTexture* tex)
{
    const auto owned = g_inPlaceByOwner.find(tex);
    if (owned == g_inPlaceByOwner.end()) return;
    for (const uint64_t importHash : owned->second) {
        const auto found = g_inPlaceImports.find(importHash);
        if (found != g_inPlaceImports.end()) found->second.owner = nullptr;
    }
    g_inPlaceByOwner.erase(owned);
}

// One engine texture: every engine-keyed GPU import it backs whose resource
// has changed since the handle took it is re-pointed in place. Returns true
// when a diffuse-slot import (slot 0) is current or was just queued.
static bool RefreshOwnerImports(NiTexture* tex, int maxReplaces, int* used,
                                bool* anyChanged = nullptr)
{
    auto owned = g_inPlaceByOwner.find(tex);
    if (owned == g_inPlaceByOwner.end()) return false;
    uint64_t nameHash = 0;
    ID3D11Resource* resource = nullptr;
    if (!ReadTextureSource(tex, &nameHash, &resource)) {
        ForgetOwner(tex);
        return false;
    }
    if (!resource) return false;
    // A recycled NiTexture address under another name is not ours.
    bool nameMatches = false;
    for (const uint64_t importHash : owned->second) {
        auto found = g_inPlaceImports.find(importHash);
        nameMatches = nameMatches ||
            (found != g_inPlaceImports.end() && found->second.nameHash == nameHash);
    }
    if (!nameMatches) {
        ForgetOwner(tex);
        return false;
    }
    Microsoft::WRL::ComPtr<ID3D11Texture2D> source;
    if (FAILED(resource->QueryInterface(IID_PPV_ARGS(&source)))) return false;
    D3D11_TEXTURE2D_DESC desc = {};
    source->GetDesc(&desc);
    const uint64_t identity = ResourceIdentity(source.Get());
    if (!identity) return false;
    // Same acceptance rules as TryGpuImport, and the same source format,
    // so the stored view format, encoding and post-process still apply.
    const bool importable =
        (desc.Usage == D3D11_USAGE_IMMUTABLE || desc.Usage == D3D11_USAGE_DEFAULT) &&
        desc.BindFlags == D3D11_BIND_SHADER_RESOURCE && desc.CPUAccessFlags == 0 &&
        desc.ArraySize == 1 && desc.SampleDesc.Count == 1 && desc.MiscFlags == 0;
    bool diffuseInPlace = false;
    const std::vector<uint64_t> hashes = owned->second;  // a replace may re-index
    for (const uint64_t importHash : hashes) {
        auto found = g_inPlaceImports.find(importHash);
        if (found == g_inPlaceImports.end() || found->second.nameHash != nameHash) continue;
        InPlaceImport& e = found->second;
        const uint64_t nowFrame = Diagnostics::CurrentFrameIndex();
        if (e.replaced && nowFrame - e.replacedFrame >= kInPlaceReplacedHoldFrames) e.replaced.Reset();
        if (identity == e.identity) {
            if (e.slot == 0) diffuseInPlace = true;
            continue;
        }
        if (anyChanged) *anyChanged = true;
        // Under pressure the image the engine moved on from is not kept whole.
        if (g_texMemoryPressure) {
            e.held.Reset();
            e.replaced.Reset();
        }
        if (g_config.keepSharpCutouts && e.cutout && e.held &&
            CapDim(desc.Width) < CapDim(e.width)) {
            if (e.candIdentity != identity) {
                e.candIdentity = identity;
                ++g_inPlaceCutoutsKept;
                static std::atomic<int> sLogs{0};
                if (sLogs.fetch_add(1, std::memory_order_relaxed) < 60) {
                    _MESSAGE("FO4RemixPlugin: [TexUpgrade] cutout \"%s\": the engine went %upx -> %upx, "
                             "keeping %upx",
                             tex->name.c_str() ? tex->name.c_str() : "", e.width, (unsigned)desc.Width, e.width);
                }
            }
            if (e.slot == 0) diffuseInPlace = true;
            continue;
        }
        // A larger resource is taken after kInPlaceSettleFrames. A same-size or
        // smaller one after TextureStreamReleaseFrames, so the image the engine
        // moved on from is released; 0 keeps the largest image.
        const bool larger = CapDim(desc.Width) > CapDim(e.width);
        uint64_t releaseFrames = g_config.textureStreamReleaseFrames;
        if (releaseFrames > 0 && g_texMemoryPressure) {
            releaseFrames = (std::min)(releaseFrames, kInPlaceReleasePressureFrames);
        }
        if (!larger && releaseFrames == 0) {
            if (e.candIdentity != identity) {
                e.candIdentity = identity;
                ++g_inPlaceDowngradesKept;
            }
            continue;
        }
        if (!importable || desc.Format != e.srcFormat) {
            ++g_inPlaceSkipped;  // the resolve path keys it as a new import
            continue;
        }
        if (e.candIdentity != identity) {
            e.candIdentity = identity;
            e.candFrame = nowFrame;
            continue;
        }
        if (nowFrame - e.candFrame < (larger ? kInPlaceSettleFrames : releaseFrames)) continue;
        if (*used >= maxReplaces) continue;  // next poll
        if (QueueInPlaceReplace(importHash, e, tex, source.Get(), desc, identity)) {
            ++*used;
            if (!larger) ++g_inPlaceReleased;
            if (e.slot == 0) diffuseInPlace = true;
        }
    }
    return diffuseInPlace;
}

bool BsExtraction::RefreshImportedTextures(void* material, int maxReplaces, int* used)
{
    if (!material || !InPlaceTextureUpgradeActive() || g_inPlaceByOwner.empty()) return false;
    NiTexture* textures[3] = {};
    if (!ReadLightingSlotTextures(material, textures)) return false;
    bool diffuseInPlace = false;
    for (int i = 0; i < 3; ++i) {
        if (!textures[i]) continue;
        const bool d = RefreshOwnerImports(textures[i], maxReplaces, used);
        if (i == 0 && d) diffuseInPlace = true;
    }
    return diffuseInPlace;
}

BsExtraction::Picture BsExtraction::LookAtPicture(const NiTexture* tex)
{
    ID3D11Resource* const resource = tex && tex->rendererData ? tex->rendererData->resource : nullptr;
    if (!resource) return Picture::NotThere;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> t2d;
    if (FAILED(resource->QueryInterface(IID_PPV_ARGS(&t2d)))) return Picture::Unreadable;
    D3D11_TEXTURE2D_DESC desc = {};
    t2d->GetDesc(&desc);
    return ComputeMip0Size(desc.Width, desc.Height, desc.Format) ? Picture::Fine : Picture::Unreadable;
}

bool BsExtraction::MaterialHasPicture(const void* material)
{
    __try {
        const NiTexture* const tex = static_cast<const BSLightingShaderMaterialBase*>(material)->spDiffuseTexture;
        return tex && tex->rendererData && tex->rendererData->resource;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Game thread, after a diffuse of an alpha-tested or blended material was supplied.
void BsExtraction::NoteCutoutTexture(uint64_t textureHash)
{
    auto found = g_inPlaceImports.find(textureHash);
    if (found != g_inPlaceImports.end()) found->second.cutout = true;
}

void BsExtraction::NoteTexUpgradeFallback()
{
    ++g_texUpgradeFallbacks;
}

// Remix thread (DrainSceneOps / SubmitDrawable).
void BsExtraction::NoteInPlaceTextureResult(bool replaced, bool dropped, bool failed)
{
    if (replaced) ++g_inPlaceReplaced;
    if (dropped) ++g_inPlaceDropped;
    if (failed) {
        ++g_inPlaceFailed;
        if (!g_inPlaceBroken.exchange(true)) {
            _MESSAGE("FO4RemixPlugin: [TexUpgrade] runtime refused an in-place replace "
                     "(rtx.hostImport.enableInPlaceTextureReplace off?); new GPU imports go "
                     "back to one handle per engine texture object for this session");
        }
    }
}

BsExtraction::InPlaceTextureCounters BsExtraction::GetInPlaceTextureCounters()
{
    InPlaceTextureCounters c;
    c.queued = g_inPlaceQueued.load(std::memory_order_relaxed);
    c.replaced = g_inPlaceReplaced.load(std::memory_order_relaxed);
    c.dropped = g_inPlaceDropped.load(std::memory_order_relaxed);
    c.failed = g_inPlaceFailed.load(std::memory_order_relaxed);
    c.fallbacks = g_texUpgradeFallbacks.load(std::memory_order_relaxed);
    return c;
}

void BsExtraction::LogInPlaceTextureStats()
{
    static uint64_t s_nextLog = 1;
    const uint64_t total = g_inPlaceQueued.load() + g_inPlaceFailed.load() +
                           g_inPlaceSkipped.load() + g_texUpgradeFallbacks.load();
    if (total < s_nextLog) return;
    s_nextLog = total < 1024 ? total * 2 : total + 1024;
    _MESSAGE("FO4RemixPlugin: [TexUpgrade] in-place: replaced=%llu (queued=%llu dropped=%llu "
             "failed=%llu skipped=%llu downgradesKept=%llu) fallback re-resolves=%llu tracked=%zu "
             "active=%d",
             (unsigned long long)g_inPlaceReplaced.load(), (unsigned long long)g_inPlaceQueued.load(),
             (unsigned long long)g_inPlaceDropped.load(), (unsigned long long)g_inPlaceFailed.load(),
             (unsigned long long)g_inPlaceSkipped.load(),
             (unsigned long long)g_inPlaceDowngradesKept.load(),
             (unsigned long long)g_texUpgradeFallbacks.load(), g_inPlaceImports.size(),
             BsExtraction::InPlaceTextureUpgradeActive() ? 1 : 0);
}

// ---- Streamed texture upgrade ([Materials] TextureStreamUpgrade, 2026-09-28) ----
// Replacement for TextureUpgradeOnApproach's release + re-resolve. FO4 streams
// textures progressively: an object first seen far away is captured from a
// reduced mip set, and the name-keyed caches then keep that blurry capture.
// When the streamer finishes a sharper set it swaps a NEW, larger D3D11
// resource in behind the same NiTexture (rendererData->resource). That swap is
// the event: every captured texture is tracked with its owner NiTexture and
// the resource it was captured from, a round-robin scan compares pointers
// (cheap; the engine only streams mips in for things near the camera, so a
// swap is itself the proximity/visibility signal), and a larger resource
// upgrades just that texture:
//  - GPU imports (engine-keyed, InPlaceTextureUpgrade keying) are re-pointed
//    at the new resource with remixapi_ReplaceD3D11TextureEx -- no decode, no
//    upload (RefreshOwnerImports).
//  - CPU-decoded textures are read back and converted with the same
//    parameters on the decode workers under a private key; the worker wraps
//    the chain in an immutable D3D11 texture, and the game thread prepares it
//    and queues the same in-place replace against the existing handle (a
//    CreateTexture handle is its hash, which the replace export accepts).
//    The CPU cache entry is swapped for the sharp chain (re-supplies after a
//    handle loss stay sharp) and the disk cache gets the chain under the new
//    source desc (the disk key folds the source desc, so the blurry file is
//    simply never matched by a full-res source again).
// No mesh, material or instance is released or re-resolved. Game thread.
namespace {
struct StreamTex {
    NiTexture*      owner = nullptr;
    uint64_t        nameHash = 0;
    ID3D11Resource* lastResource = nullptr;  // pointer last compared (token only)
    uint64_t        identity = 0;            // resource the pixels came from
    uint32_t        width = 0;               // its mip-0 width
    // Capture parameters, replayed for the upgrade conversion.
    std::string        texName;
    std::string        lutName;
    std::string        slotName;   // [Performance] VNextTextures plan
    TexturePostProcess postProcess = TexturePostProcess::None;
    uint8_t            minRoughness = 0;
    uint8_t            albedoLumFloor = 0;
    uint32_t           tintRGB = 0xFFFFFFu;
    float              paletteRowV = 0.0f;
    bool               paletteHairShade = false;
    uint32_t           alphaScaleQ = TextureAlphaScale::kAlphaScaleOne;  // DiffuseDirtAlpha
    bool               diffuse = false;
    // Upgrade in flight: 0 idle, 1 readback, 2 converting.
    uint8_t            state = 0;
    ID3D11Resource*    pendingResource = nullptr;
    uint64_t           pendingIdentity = 0;
    uint32_t           pendingWidth = 0;
    uint64_t           diskKey = 0;
    uint64_t           key = 0;
    bool               fromDisk = false;
    uint64_t           candIdentity = 0;   // settle gate (see kInPlaceSettleFrames)
    uint64_t           candFrame = 0;
};
std::unordered_map<uint64_t, StreamTex> g_streamTex;          // by texture hash
std::vector<uint64_t>                   g_streamActive;       // hashes with state != 0
std::vector<uint64_t>                   g_streamScanCpu;      // round-robin snapshots
std::vector<NiTexture*>                 g_streamScanGpu;
size_t                                  g_streamScanCpuPos = 0;
size_t                                  g_streamScanGpuPos = 0;
// Source of a CPU capture in flight (readback or disk load), recorded when it
// starts so the tracking entry names the resource the pixels really came from.
struct StreamCaptureSrc { uint64_t identity; uint32_t width; };
std::unordered_map<uint64_t, StreamCaptureSrc> g_streamCaptureSrc;
// The sharp texture each upgraded handle samples, by texture hash. The runtime takes a
// destroyed D3D11 texture for one the game let go, and swaps the import for a copy of at most
// rtx.vramBudget.releasedImportMaxSize (256) pixels. So the reference stays until the handle is
// gone (swept in TickTextureStreamUpgrades). `replaced` is the one before it, kept until the
// Remix thread has applied the replace. Never destroyed, as g_inPlaceImports.
struct StreamHeld {
    Microsoft::WRL::ComPtr<ID3D11Texture2D> held;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> replaced;
    uint64_t                                bytes = 0;
};
std::unordered_map<uint64_t, StreamHeld>& g_streamHeld = *new std::unordered_map<uint64_t, StreamHeld>();

constexpr size_t   kStreamMaxInflight     = 8;
constexpr int      kStreamMaxGpuPerFrame  = 16;
constexpr size_t   kStreamMaxScanPerFrame = 512;
// A whole pass over a list that found every texture as it was: the next pass starts after
// this many frames. Skyrim loads its textures whole, so outdoors the passes only cost time
// (0.4 ms of every frame around Riverwood).
constexpr uint64_t kStreamRestFrames      = 60;
constexpr size_t   kStreamMaxTracked      = 32768;

struct StreamStats {
    uint64_t changed = 0, started = 0, disk = 0, upgraded = 0, failed = 0, deferred = 0,
             gpuQueued = 0, bytes = 0;
    double   lastMs = 0.0, maxMs = 0.0;
} g_streamStats;

double StreamNowMs()
{
    static LARGE_INTEGER freq = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f; }();
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart * 1000.0 / (double)freq.QuadPart;
}

void StreamLogTexture(const StreamTex& e, uint32_t toWidth, const char* how)
{
    static std::atomic<int> sLogs{0};
    if (sLogs.fetch_add(1, std::memory_order_relaxed) < 40) {
        _MESSAGE("FO4RemixPlugin: [TexUpgrade] stream \"%s\" %upx -> %upx (%s)",
                 e.texName.c_str(), e.width, toWidth, how);
    }
}

void StreamFinish(uint64_t hash)
{
    g_streamActive.erase(std::remove(g_streamActive.begin(), g_streamActive.end(), hash),
                         g_streamActive.end());
}

// Abandon an in-flight upgrade. retry = look at the resource again later;
// otherwise the new resource is accepted as seen (no upgrade from it).
void StreamAbandon(uint64_t hash, StreamTex& e, bool retry)
{
    if (e.state == 1) g_pendingReadbacks.erase(e.key);
    if (retry) {
        e.lastResource = nullptr;
    } else {
        e.lastResource = e.pendingResource;
        e.identity = e.pendingIdentity;
    }
    e.state = 0;
    StreamFinish(hash);
}

void StreamEnqueueConversion(uint64_t hash, StreamTex& e, ID3D11Device* device,
                             std::vector<ExtractedTexture>&& mips)
{
    TextureConversionJob job;
    job.hash           = e.key;
    job.publicHash     = hash;
    job.postProcess    = e.postProcess;
    job.minRoughness   = e.minRoughness;
    job.albedoLumFloor = e.albedoLumFloor;
    job.tintRGB        = e.tintRGB;
    job.alphaScaleQ    = e.alphaScaleQ;
    job.isDiffuseSlot  = e.diffuse;
    job.texName        = e.texName;
    job.diskWriteKey   = e.diskKey;
    job.d3dDevice      = device;
    job.d3dUnorm       = e.diffuse;
    // The capture's VNextTextures choice, for the sharper resource.
    if (!mips.empty() && !VNextTextureFailed(hash)) {
        const bool palette = !e.lutName.empty();
        job.asIs = PlanTextureAsIs(e.slotName.c_str(), e.postProcess, e.albedoLumFloor, e.tintRGB,
                                   palette, /*liveRT=*/false, mips[0].dxgiFormat);
        job.bc1CutoutAsIs = !palette && e.albedoLumFloor == 0 && e.tintRGB == 0xFFFFFFu &&
                            KeepsBc1Cutout(e.postProcess) && PlanBc1CutoutAsIs(mips[0].dxgiFormat).ok;
        if (job.asIs.ok) job.diskWriteKey = 0;
    }
    if (!e.lutName.empty()) {
        const bool srcIsSrgb = !mips.empty() && IsSrgbColorFormat(mips[0].dxgiFormat);
        const uint64_t lutKey = FnvHashCombine(FnvHash(e.lutName.c_str()), 0x1071ULL);
        auto lit = g_lutCache.find(lutKey);
        if (lit == g_lutCache.end() || lit->second.rgba.empty()) {
            StreamAbandon(hash, e, true);  // LUT evicted; try again later
            return;
        }
        job.palTableValid = BuildPaletteRemapTable(lit->second, e.paletteRowV, srcIsSrgb,
                                                   job.palTable, e.paletteHairShade);
    }
    job.mips = std::move(mips);
    EnqueueTextureConversion(std::move(job));
    e.state = 2;
}

// Game thread. The texture entry's resource changed to a larger one: start
// its upgrade if the budget allows. False = deferred (look again next pass).
bool StreamStartCpu(uint64_t hash, StreamTex& e, ID3D11Resource* resource,
                    ID3D11Texture2D* source, const D3D11_TEXTURE2D_DESC& desc,
                    uint64_t identity, size_t* startedBytes)
{
    const size_t est = (size_t)ComputeMip0Size(CapDim(desc.Width), CapDim(desc.Height),
                                               desc.Format) * 4 / 3;
    const size_t budget = (size_t)g_config.textureStreamUpgradeMiB << 20;
    if (g_streamActive.size() >= kStreamMaxInflight ||
        (*startedBytes > 0 && *startedBytes + est > budget)) {
        ++g_streamStats.deferred;
        return false;
    }
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    source->GetDevice(&device);
    if (!device) return false;
    e.pendingResource = resource;
    e.pendingIdentity = identity;
    e.pendingWidth    = desc.Width;
    e.key = FnvHashCombine(FnvHashCombine(hash, 0x5354524D55504752ull), identity);
    // A texture kept as stored ([Performance] VNextTextures) skips the disk
    // cache, as its capture did.
    const bool asIs = !VNextTextureFailed(hash) &&
        PlanTextureAsIs(e.slotName.c_str(), e.postProcess, e.albedoLumFloor, e.tintRGB,
                        !e.lutName.empty(), /*liveRT=*/false, desc.Format).ok;
    e.diskKey = (g_config.diskTextureCache && !asIs) ? DiskCacheKeyFold(hash, desc, e.texName.c_str()) : 0;
    e.fromDisk = false;
    *startedBytes += est;
    ++g_streamStats.started;
    g_streamActive.push_back(hash);

    char path[MAX_PATH];
    if (e.diskKey && DiskCachePath(e.diskKey, path) &&
        GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES) {
        TextureConversionJob job;
        job.hash        = e.key;
        job.publicHash  = hash;
        job.diskLoadKey = e.diskKey;
        job.texName     = e.texName;
        job.d3dDevice   = device;
        job.d3dUnorm    = e.diffuse;
        EnqueueTextureConversion(std::move(job));
        e.state = 2;
        e.fromDisk = true;
        ++g_streamStats.disk;
        return true;
    }
    std::vector<ExtractedTexture> mips;
    const ReadbackStatus st = ReadbackAllMipsAsync(device.Get(), source, e.key, mips);
    if (st == ReadbackStatus::Pending) {
        e.state = 1;
    } else if (st == ReadbackStatus::Ready && !mips.empty()) {
        e.state = 1;
        StreamEnqueueConversion(hash, e, device.Get(), std::move(mips));
    } else {
        ++g_streamStats.failed;
        e.state = 1;
        StreamAbandon(hash, e, false);
    }
    return true;
}

// Game thread: advance one in-flight CPU upgrade.
void StreamAdvance(uint64_t hash, StreamTex& e)
{
    if (e.state == 1) {
        uint64_t nameHash = 0;
        ID3D11Resource* resource = nullptr;
        if (!ReadTextureSource(e.owner, &nameHash, &resource) || nameHash != e.nameHash ||
            resource != e.pendingResource || !resource) {
            StreamAbandon(hash, e, true);  // swapped again or gone mid-readback
            return;
        }
        Microsoft::WRL::ComPtr<ID3D11Texture2D> source;
        if (FAILED(resource->QueryInterface(IID_PPV_ARGS(&source)))) {
            StreamAbandon(hash, e, false);
            return;
        }
        Microsoft::WRL::ComPtr<ID3D11Device> device;
        source->GetDevice(&device);
        std::vector<ExtractedTexture> mips;
        const ReadbackStatus st = device
            ? ReadbackAllMipsAsync(device.Get(), source.Get(), e.key, mips)
            : ReadbackStatus::Failed;
        if (st == ReadbackStatus::Pending) return;
        if (st != ReadbackStatus::Ready || mips.empty()) {
            ++g_streamStats.failed;
            StreamAbandon(hash, e, false);
            return;
        }
        StreamEnqueueConversion(hash, e, device.Get(), std::move(mips));
        if (e.state != 2) return;
    }
    // state 2: conversion (or disk load) queued on the workers.
    CompletedTextureConversion done;
    {
        std::lock_guard<std::mutex> lk(g_texConvMutex);
        auto dit = g_texConvDone.find(e.key);
        if (dit == g_texConvDone.end()) {
            // Not done and not queued: dropped (queue full) or swept.
            if (!g_texConvInflight.count(e.key)) StreamAbandon(hash, e, true);
            return;
        }
        done = std::move(dit->second);
        g_texConvDone.erase(dit);
    }
    if (done.packed.pixels.empty() || !done.d3dTex) {
        ++g_streamStats.failed;
        StreamAbandon(hash, e, false);
        return;
    }
    const size_t bytes = done.packed.pixels.size();
    if (RemixRenderer::HasTextureHandle(hash)) {
        D3D11_TEXTURE2D_DESC td = {};
        done.d3dTex->GetDesc(&td);
        std::shared_ptr<void> token = RemixAPI::PrepareD3D11Texture(done.d3dTex.Get(), td.Format, 0);
        const uint64_t identity = ResourceIdentity(done.d3dTex.Get());
        if (!token || !identity) {
            ++g_streamStats.failed;
            StreamAbandon(hash, e, false);
            return;
        }
        auto replacement = std::make_shared<ExtractedTexture>();
        replacement->hash = hash;
        replacement->gpuTexture = std::move(token);
        // A chain kept as stored keeps its encoding (smoothness, normal).
        replacement->importEncoding = done.packed.importEncoding;
        replacement->sourceIdentity = identity;
        replacement->dxgiFormat = td.Format;
        replacement->width = td.Width;
        replacement->height = td.Height;
        replacement->mipLevels = td.MipLevels;
        RemixRenderer::QueueTextureReplace(std::move(replacement));
        StreamHeld& held = g_streamHeld[hash];
        held.replaced = std::move(held.held);
        held.held = done.d3dTex;
        held.bytes = bytes;
        StreamLogTexture(e, e.pendingWidth, e.fromDisk ? "cpu, disk cache" : "cpu");
    }
    // Sharp chain replaces the blurry one for any later re-supply.
    TextureCacheInsert(hash, std::move(done.packed));
    TextureCacheEnforceBudget();
    ++g_streamStats.upgraded;
    g_streamStats.bytes += bytes;
    e.identity = e.pendingIdentity;
    e.width = e.pendingWidth;
    e.lastResource = e.pendingResource;
    e.state = 0;
    StreamFinish(hash);
}

// Called where a CPU capture lands in the cache (ExtractMaterialTexture).
void StreamTrackCpu(uint64_t hash, NiTexture* owner, uint64_t nameHash, const char* texName,
                    const char* slotName, TexturePostProcess postProcess, uint8_t minRoughness,
                    uint8_t albedoLumFloor, uint32_t tintRGB, NiTexture* paletteLut,
                    float paletteRowV, bool paletteHairShade, uint32_t alphaScaleQ)
{
    auto src = g_streamCaptureSrc.find(hash);
    if (src == g_streamCaptureSrc.end()) return;
    const StreamCaptureSrc cs = src->second;
    g_streamCaptureSrc.erase(src);
    // Captured at (or above) the upload cap: a larger resource cannot add
    // detail, nothing to upgrade.
    if (g_config.maxTextureDimension > 0 && cs.width >= g_config.maxTextureDimension) return;
    auto found = g_streamTex.find(hash);
    if (found != g_streamTex.end() && found->second.state != 0) return;
    if (g_streamTex.size() >= kStreamMaxTracked) {
        for (auto it = g_streamTex.begin(); it != g_streamTex.end();) {
            it = it->second.state == 0 ? g_streamTex.erase(it) : std::next(it);
        }
    }
    StreamTex& e = g_streamTex[hash];
    e = StreamTex{};
    e.owner = owner;
    e.nameHash = nameHash;
    e.identity = cs.identity;
    e.width = cs.width;
    e.texName = texName ? texName : "";
    if (paletteLut) {
        const char* lutName = paletteLut->name.c_str();
        e.lutName = lutName ? lutName : "";
    }
    e.postProcess = postProcess;
    e.minRoughness = minRoughness;
    e.albedoLumFloor = albedoLumFloor;
    e.tintRGB = tintRGB;
    e.paletteRowV = paletteRowV;
    e.paletteHairShade = paletteHairShade;
    e.alphaScaleQ = alphaScaleQ;
    e.diffuse = slotName && std::strcmp(slotName, "diffuse") == 0;
    e.slotName = slotName ? slotName : "";
}

void StreamNoteCaptureSource(uint64_t hash, ID3D11Texture2D* source, uint32_t width)
{
    if (!g_config.textureStreamUpgrade || !source) return;
    if (g_streamCaptureSrc.size() > 8192) g_streamCaptureSrc.clear();
    const uint64_t identity = ResourceIdentity(source);
    if (identity) g_streamCaptureSrc.try_emplace(hash, StreamCaptureSrc{ identity, width });
}

void StreamClear()
{
    for (const uint64_t h : g_streamActive) {
        auto it = g_streamTex.find(h);
        if (it != g_streamTex.end() && it->second.state == 1) g_pendingReadbacks.erase(it->second.key);
    }
    g_streamTex.clear();
    g_streamActive.clear();
    g_streamScanCpu.clear();
    g_streamScanGpu.clear();
    g_streamScanCpuPos = g_streamScanGpuPos = 0;
    g_streamCaptureSrc.clear();
}
}  // namespace

void BsExtraction::TickTextureStreamUpgrades()
{
    // Every upgrade ends in remixapi_ReplaceD3D11TextureEx: without it (or
    // after the runtime refused one) there is nothing this can do.
    if (!BsExtraction::InPlaceTextureUpgradeActive()) {
        static bool s_logged = false;
        if (!s_logged) {
            s_logged = true;
            _MESSAGE("FO4RemixPlugin: [TexUpgrade] stream: inactive (runtime lacks "
                     "remixapi_ReplaceD3D11TextureEx, D3D11 import, or refused a replace)");
        }
        return;
    }
    const double t0 = StreamNowMs();
    const uint64_t upgradedBefore = g_streamStats.upgraded;
    const double budgetMs = g_config.textureStreamUpgradeMs;
    {
        remixapi_MemoryPressureInfo memInfo {};
        g_texMemoryPressure = RemixAPI::GetMemoryPressure(&memInfo) &&
                              memInfo.level >= REMIXAPI_MEMORY_PRESSURE_ELEVATED;
    }
    auto overBudget = [&] { return StreamNowMs() - t0 >= budgetMs; };

    // 1. In-flight CPU upgrades (readback polls, finished conversions).
    {
        const std::vector<uint64_t> active = g_streamActive;
        for (const uint64_t h : active) {
            auto it = g_streamTex.find(h);
            if (it == g_streamTex.end()) { StreamFinish(h); continue; }
            StreamAdvance(h, it->second);
            if (overBudget()) break;
        }
    }

    // 2. Round-robin scan for streamed-in resources.
    size_t startedBytes = 0;
    size_t scanned = 0;
    const uint64_t scanFrame = Diagnostics::CurrentFrameIndex();
    static uint64_t s_cpuPassFrame = 0, s_gpuPassFrame = 0;  // the next pass starts here at the earliest
    static bool     s_cpuPassFound = false, s_gpuPassFound = false;
    if (g_streamScanCpuPos >= g_streamScanCpu.size() && scanFrame >= s_cpuPassFrame) {
        g_streamScanCpu.clear();
        g_streamScanCpu.reserve(g_streamTex.size());
        for (const auto& kv : g_streamTex) g_streamScanCpu.push_back(kv.first);
        g_streamScanCpuPos = 0;
        s_cpuPassFound = false;
    }
    const bool cpuPassRuns = g_streamScanCpuPos < g_streamScanCpu.size();
    while (g_streamScanCpuPos < g_streamScanCpu.size() && scanned < kStreamMaxScanPerFrame) {
        if ((scanned & 31) == 31 && overBudget()) break;
        const uint64_t h = g_streamScanCpu[g_streamScanCpuPos++];
        ++scanned;
        auto it = g_streamTex.find(h);
        if (it == g_streamTex.end() || it->second.state != 0) continue;
        StreamTex& e = it->second;
        uint64_t nameHash = 0;
        ID3D11Resource* resource = nullptr;
        if (!ReadTextureSource(e.owner, &nameHash, &resource) || nameHash != e.nameHash) {
            g_streamTex.erase(it);  // engine texture gone or recycled
            continue;
        }
        if (!resource || resource == e.lastResource) continue;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> source;
        if (FAILED(resource->QueryInterface(IID_PPV_ARGS(&source)))) {
            e.lastResource = resource;
            continue;
        }
        const uint64_t identity = ResourceIdentity(source.Get());
        if (!identity || identity == e.identity) {
            e.lastResource = resource;
            continue;
        }
        D3D11_TEXTURE2D_DESC desc = {};
        source->GetDesc(&desc);
        // Only strictly larger sources after the upload cap: a downgrade
        // (walking away) never blurs a sharp capture, and a larger resident
        // that clamps to the same upload size adds nothing.
        if (CapDim(desc.Width) <= CapDim(e.width)) {
            e.lastResource = resource;
            continue;
        }
        // Handle released (object unloaded): leave it for when a resolve
        // brings it back; the pointer stays unmatched so it is re-checked.
        if (!RemixRenderer::HasTextureHandle(h)) continue;
        s_cpuPassFound = true;
        // Settle gate: wait until the streamer has stopped stepping this
        // texture up, so one upgrade (and one OMM rebake) covers the climb.
        {
            const uint64_t nowFrame = Diagnostics::CurrentFrameIndex();
            if (e.candIdentity != identity) {
                e.candIdentity = identity;
                e.candFrame = nowFrame;
                continue;
            }
            if (nowFrame - e.candFrame < kInPlaceSettleFrames) continue;
        }
        ++g_streamStats.changed;
        StreamStartCpu(h, e, resource, source.Get(), desc, identity, &startedBytes);
    }
    if (cpuPassRuns && g_streamScanCpuPos >= g_streamScanCpu.size() && !s_cpuPassFound) {
        s_cpuPassFrame = scanFrame + kStreamRestFrames;
    }

    // GPU imports: re-point engine-keyed handles (prepare only, no pixels).
    if (BsExtraction::InPlaceTextureUpgradeActive() && !overBudget()) {
        if (g_streamScanGpuPos >= g_streamScanGpu.size() && scanFrame >= s_gpuPassFrame) {
            s_gpuPassFound = false;
            g_streamScanGpu.clear();
            g_streamScanGpu.reserve(g_inPlaceByOwner.size());
            for (const auto& kv : g_inPlaceByOwner) g_streamScanGpu.push_back(kv.first);
            g_streamScanGpuPos = 0;
        }
        int gpuUsed = 0;
        size_t gpuScanned = 0;
        const bool gpuPassRuns = g_streamScanGpuPos < g_streamScanGpu.size();
        while (g_streamScanGpuPos < g_streamScanGpu.size() &&
               gpuScanned < kStreamMaxScanPerFrame && gpuUsed < kStreamMaxGpuPerFrame) {
            if ((gpuScanned & 31) == 31 && overBudget()) break;
            NiTexture* owner = g_streamScanGpu[g_streamScanGpuPos++];
            ++gpuScanned;
            if (!g_inPlaceByOwner.count(owner)) continue;
            const int before = gpuUsed;
            RefreshOwnerImports(owner, kStreamMaxGpuPerFrame, &gpuUsed, &s_gpuPassFound);
            g_streamStats.gpuQueued += (uint64_t)(gpuUsed - before);
        }
        if (gpuPassRuns && g_streamScanGpuPos >= g_streamScanGpu.size() && !s_gpuPassFound) {
            s_gpuPassFrame = scanFrame + kStreamRestFrames;
        }
    }

    const double ms = StreamNowMs() - t0;
    PerfLog::AddTextureStreamTick((uint64_t)(ms * 1e6), (uint32_t)(g_streamStats.upgraded - upgradedBefore));
    g_streamStats.lastMs = ms;
    if (ms > g_streamStats.maxMs) g_streamStats.maxMs = ms;

    // The clean-up below runs whether or not a texture changed: Skyrim never streams a
    // sharper one in, and the entries of destroyed handles would keep their images.
    static uint64_t s_lastSweepFrame = 0;
    static uint64_t s_lastLogSum = 0;
    const uint64_t nowFrame = Diagnostics::CurrentFrameIndex();
    const uint64_t sum = g_streamStats.changed + g_streamStats.upgraded + g_streamStats.failed +
                         g_streamStats.gpuQueued;
    if (nowFrame - s_lastSweepFrame >= 600) {
        s_lastSweepFrame = nowFrame;
        // Engine-keyed GPU imports Remix holds, those whose engine texture has since
        // moved to another resource (held until TextureStreamReleaseFrames), and those
        // whose engine texture is gone (the runtime then keeps only a small copy, see
        // rtx.vramBudget.releasedImportMaxSize). Entries whose Remix handle was destroyed
        // are dropped here, so the tracking maps stay bounded.
        size_t heldImports = 0, staleImports = 0, deadOwnerImports = 0, prunedImports = 0;
        size_t cutoutImports = 0, cutoutsBelow512 = 0;
        uint64_t heldBytes = 0, staleBytes = 0, deadOwnerBytes = 0;
        for (auto it = g_inPlaceImports.begin(); it != g_inPlaceImports.end();) {
            InPlaceImport& e = it->second;
            if (!RemixRenderer::HasTextureHandle(it->first)) {
                SetInPlaceOwner(it->first, e, nullptr);
                it = g_inPlaceImports.erase(it);
                ++prunedImports;
                continue;
            }
            ++heldImports;
            heldBytes += e.bytes;
            if (e.cutout) {
                ++cutoutImports;
                if (e.width < 512) ++cutoutsBelow512;
            }
            uint64_t ownerName = 0;
            ID3D11Resource* ownerResource = nullptr;
            const bool ownerAlive = e.owner && ReadTextureSource(e.owner, &ownerName, &ownerResource) &&
                                    ownerName == e.nameHash && ownerResource != nullptr;
            if (!ownerAlive) {
                ++deadOwnerImports;
                deadOwnerBytes += e.bytes;
                // Nothing re-points this handle any more: leave the image to the runtime.
                e.held.Reset();
                e.replaced.Reset();
            } else if (e.candIdentity != 0 && e.candIdentity != e.identity) {
                ++staleImports;
                staleBytes += e.bytes;
            }
            ++it;
        }
        uint64_t streamHeldBytes = 0;
        for (auto it = g_streamHeld.begin(); it != g_streamHeld.end();) {
            if (!RemixRenderer::HasTextureHandle(it->first)) {
                it = g_streamHeld.erase(it);
                continue;
            }
            it->second.replaced.Reset();
            streamHeldBytes += it->second.bytes;
            ++it;
        }
        if (sum == s_lastLogSum && prunedImports == 0) return;
        s_lastLogSum = sum;
        _MESSAGE("FO4RemixPlugin: [TexUpgrade] live: gpu imports %zu (%.1f MiB), engine moved on %zu "
                 "(%.1f MiB), engine texture gone %zu (%.1f MiB before the runtime's copy), pruned %zu, "
                 "released to the engine's resource %llu, kept larger %llu, pressure %d",
                 heldImports, (double)heldBytes / (1024.0 * 1024.0), staleImports,
                 (double)staleBytes / (1024.0 * 1024.0), deadOwnerImports,
                 (double)deadOwnerBytes / (1024.0 * 1024.0), prunedImports,
                 (unsigned long long)g_inPlaceReleased.load(),
                 (unsigned long long)g_inPlaceDowngradesKept.load(), g_texMemoryPressure ? 1 : 0);
        _MESSAGE("FO4RemixPlugin: [TexUpgrade] cutouts: %zu (%zu under 512px), smaller engine versions "
                 "not taken %llu (KeepSharpCutouts=%d)",
                 cutoutImports, cutoutsBelow512, (unsigned long long)g_inPlaceCutoutsKept.load(),
                 g_config.keepSharpCutouts ? 1 : 0);
        _MESSAGE("FO4RemixPlugin: [TexUpgrade] stream: candidates(tracked cpu)=%zu gpuOwners=%zu "
                 "changed=%llu started=%llu (disk=%llu) upgraded=%llu (%.1f MiB) held=%zu (%.1f MiB) failed=%llu "
                 "deferred=%llu inflight=%zu gpuReplaced(queued)=%llu frameMs=%.3f maxMs=%.3f "
                 "active=%d",
                 g_streamTex.size(), g_inPlaceByOwner.size(),
                 (unsigned long long)g_streamStats.changed,
                 (unsigned long long)g_streamStats.started, (unsigned long long)g_streamStats.disk,
                 (unsigned long long)g_streamStats.upgraded,
                 (double)g_streamStats.bytes / (1024.0 * 1024.0),
                 g_streamHeld.size(), (double)streamHeldBytes / (1024.0 * 1024.0),
                 (unsigned long long)g_streamStats.failed,
                 (unsigned long long)g_streamStats.deferred, g_streamActive.size(),
                 (unsigned long long)g_streamStats.gpuQueued, ms, g_streamStats.maxMs,
                 BsExtraction::InPlaceTextureUpgradeActive() ? 1 : 0);
        g_streamStats.maxMs = 0.0;
    }
}

// ---- Runtime-generated FaceGen textures ([Materials] FaceGenRuntimeTextures,
// 2026-09-27 black-face fix) ----
// NPCs without baked FaceGen files get face textures the engine composites at
// runtime. Static analysis (Fallout4.exe 1.11.191):
//   BSFaceGenManager::Update 0x1406DF150 runs a per-frame state machine over
//   queued PendingCustomizationData (queued by 0x1406DFD20): state 0 starts
//   the composite (0x1406EBD90, BSFaceCustomizationShader passes into render
//   targets 0x10/0x11/0x12 of the target manager), state 1 waits for its
//   inputs and renders (0x1406ECF60 / 0x1406ECFE0), state 2 waits until the
//   render thread's command ring has drained and then calls the finish
//   0x1406E00A0. The finish takes the renderer lock and walks the head
//   (0x1406EED50 -> 0x1406F2280) calling 0x1406F3DF0 per face geometry,
//   which GenerateMips the three targets, then either creates NEW textures
//   (0x14183A650 -> 0x1418225E0: CreateTexture2D DEFAULT usage, SRV-only
//   bind, full mip chain, then CopyResource from the target) assigned to new
//   NiTextures named "FaceCustomizationDiffuse" / "...Normals" /
//   "...SmoothSpec" in material +0x48/+0x50/+0x60, or CopyResource into the
//   EXISTING textures (0x14183A6A0; also reached from 0x1406EEE30). The
//   finish then clears the request's pending byte (+0x83) and runs its
//   callback. So when 0x1406F3DF0 returns, the textures hold finished pixels.
// Every such NPC's textures carry the same three names, and the texture key
// was the name: all of them shared the first capture (and the disk cache kept
// it across sessions). They are now keyed by their resource identity and the
// completion stamp recorded here; the Tick re-resolves a head whose textures
// the engine finished (or rewrote) after it was submitted.
namespace {
// Prologue (mov [rsp+20h],rbx / push r14 / sub rsp,140h) checked at startup
// (GameAddr::FaceCustomization_Finish).
typedef uint32_t (__fastcall *FaceCustFinish_t)(void* ctx, void* geometry);
FaceCustFinish_t  g_origFaceCustFinish = nullptr;
std::atomic<bool> g_faceGenHooked{false};

// Leaf lock: the hook runs on whatever thread drives BSFaceGenManager (with
// the engine's renderer lock held), the resolver on the game thread.
std::mutex                            g_faceGenMutex;
std::unordered_map<void*, uint64_t>   g_faceGenStamp;     // ID3D11Resource* -> completion stamp
std::vector<void*>                    g_faceGenFinished;  // geometries, drained by Tick
uint64_t                              g_faceGenSeq = 0;   // under g_faceGenMutex
std::atomic<uint32_t>                 g_faceGenFinishedPending{0};

// Game thread only: first frame a generated texture without a stamp was
// deferred (keyed by resource identity), and the last key per identity (to
// drop the superseded CPU-cache variant).
std::unordered_map<uint64_t, uint64_t> g_faceGenDeferSince;
std::unordered_map<uint64_t, uint64_t> g_faceGenLastKey;
constexpr uint64_t kFaceGenMaxDeferFrames = 600;

// An engine-made texture name: no directory separator and no extension
// (FaceCustomizationDiffuse etc.). File-backed textures always carry a path.
// The engine's DefaultTexture_* singletons are excluded: one resource each,
// so the name is already an identity, and captures keep their stable key.
bool IsEngineGeneratedTextureName(const char* name)
{
    if (!name || !name[0]) return false;
    for (const char* p = name; *p; ++p) {
        if (*p == '\\' || *p == '/' || *p == '.') return false;
    }
    return _strnicmp(name, "DefaultTexture", 14) != 0;
}

// Textures the face-customization finish produces (the only references to
// these names in the executable are in 0x1406F3DF0): only these wait for the
// engine's completion stamp.
bool IsFaceCustomizationTextureName(const char* name)
{
    return name && _strnicmp(name, "FaceCustomization", 17) == 0;
}

struct FaceFinishRead {
    uint8_t createNew = 0;
    uint8_t skipped = 0;
    void*   resource[3] = {};
    char    name[3][40] = {};
};

// SEH-guarded: engine objects read right after the engine's own call.
bool ReadFaceFinish(void* ctx, void* geometry, FaceFinishRead* out)
{
    __try {
        const uint8_t* c = static_cast<const uint8_t*>(ctx);
        out->createNew = c[8];
        out->skipped   = c[9];
        const uintptr_t prop = *reinterpret_cast<const uintptr_t*>(
            reinterpret_cast<uintptr_t>(geometry) + Layout::BSGeometry::kShaderProperty);
        if (!prop) return false;
        const uintptr_t mat = *reinterpret_cast<const uintptr_t*>(prop + Layout::BSShaderProperty::kMaterial);
        if (!mat) return false;
        static const uint32_t kSlotOff[3] = { 0x48, 0x50, 0x60 };
        for (int i = 0; i < 3; ++i) {
            NiTexture* tex = *reinterpret_cast<NiTexture* const*>(mat + kSlotOff[i]);
            if (!tex) continue;
            const char* n = tex->name.c_str();
            if (!IsEngineGeneratedTextureName(n)) continue;
            strncpy_s(out->name[i], sizeof(out->name[i]), n, _TRUNCATE);
            BSRenderData* rd = tex->rendererData;
            out->resource[i] = rd ? rd->resource : nullptr;
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void NoteFaceCustomizationFinished(void* ctx, void* geometry)
{
    FaceFinishRead fr;
    if (!ReadFaceFinish(ctx, geometry, &fr)) return;
    if (fr.skipped) return;  // the engine copied nothing (texture paths only)
    uint64_t stamp = 0;
    int stamped = 0;
    {
        std::lock_guard<std::mutex> lk(g_faceGenMutex);
        stamp = ++g_faceGenSeq;
        for (void* r : fr.resource) {
            if (!r) continue;
            g_faceGenStamp[r] = stamp;
            ++stamped;
        }
        if (stamped == 0) return;
        // Stale addresses (released textures) only accumulate: prune the
        // oldest once the map is large. A pruned live texture reads as
        // unstamped and is captured after the bounded wait.
        if (g_faceGenStamp.size() > 4096) {
            for (auto it = g_faceGenStamp.begin(); it != g_faceGenStamp.end();) {
                it = (it->second + 2048 < stamp) ? g_faceGenStamp.erase(it) : std::next(it);
            }
        }
        if (g_faceGenFinished.size() < 4096) g_faceGenFinished.push_back(geometry);
        g_faceGenFinishedPending.store(static_cast<uint32_t>(g_faceGenFinished.size()),
                                       std::memory_order_release);
    }
    static std::atomic<int> sLogs{0};
    if (sLogs.fetch_add(1, std::memory_order_relaxed) < 64) {
        _MESSAGE("FO4RemixPlugin: [FaceGenRT] engine finished face textures geom=%p %s stamp=%llu "
                 "d=\"%s\"(%p) n=\"%s\"(%p) s=\"%s\"(%p) frame=%llu",
                 geometry, fr.createNew ? "created" : "rewritten",
                 (unsigned long long)stamp,
                 fr.name[0], fr.resource[0], fr.name[1], fr.resource[1], fr.name[2], fr.resource[2],
                 (unsigned long long)Diagnostics::CurrentFrameIndex());
    }
}

uint32_t __fastcall DetourFaceCustFinish(void* ctx, void* geometry)
{
    const uint32_t r = g_origFaceCustFinish(ctx, geometry);
    if (r && ctx && geometry) NoteFaceCustomizationFinished(ctx, geometry);
    return r;
}

uint64_t FaceGenStampFor(void* resource)
{
    std::lock_guard<std::mutex> lk(g_faceGenMutex);
    auto it = g_faceGenStamp.find(resource);
    return it == g_faceGenStamp.end() ? 0 : it->second;
}
}  // namespace

void BsExtraction::InstallFaceGenRtHook(uintptr_t moduleBase)
{
    if (g_faceGenHooked.load() || !moduleBase) return;
    LPVOID addr = reinterpret_cast<LPVOID>(GameAddr::Addr(GameAddr::FaceCustomization_Finish));
    if (!addr) {
        _MESSAGE("FO4RemixPlugin: [FaceGenRT] face-customization finish failed the address check "
                 "(RVA 0x%llX) -- not hooked; generated face textures are keyed per resource but "
                 "captured without the engine's completion signal",
                 (unsigned long long)GameAddr::Rva(GameAddr::FaceCustomization_Finish));
        return;
    }
    if (!HookChain::HookEntry(GameAddr::FaceCustomization_Finish, reinterpret_cast<void*>(&DetourFaceCustFinish),
                              reinterpret_cast<void**>(&g_origFaceCustFinish),
                              { "FaceGenRT", "FaceCustomization_Finish",
                                "[Materials] FaceGenRuntimeTextures completion signal" })) {
        _MESSAGE("FO4RemixPlugin: [FaceGenRT] not hooked at RVA 0x%llX; generated face textures are captured "
                 "without the engine's completion signal",
                 (unsigned long long)GameAddr::Rva(GameAddr::FaceCustomization_Finish));
        return;
    }
    g_faceGenHooked.store(true);
    _MESSAGE("FO4RemixPlugin: [FaceGenRT] hooked the face-customization finish at RVA 0x%llX",
             (unsigned long long)GameAddr::Rva(GameAddr::FaceCustomization_Finish));
}

bool BsExtraction::TakeFaceGenFinished(std::vector<void*>& out)
{
    out.clear();
    if (g_faceGenFinishedPending.load(std::memory_order_acquire) == 0) return false;
    std::lock_guard<std::mutex> lk(g_faceGenMutex);
    out.swap(g_faceGenFinished);
    g_faceGenFinishedPending.store(0, std::memory_order_release);
    return !out.empty();
}

// Prepared-import tokens kept between the probe and supply passes, keyed by
// the import hash. Preparing is not free: the runtime creates a view and, on
// runtimes up to this one, submits the device's pending texture uploads --
// a queue submit that waits whenever the GPU is backed up. The probe used to
// prepare a token and drop it, every retry (every 2 frames while any slot
// was still pending), and the supplying pass then prepared it again. Now the
// probe's token is reused until the supply pass hands it to the submit. A
// token holds a reference to the game's texture, so entries expire after
// kPreparedImportTtlFrames. Game thread only.
namespace {
struct PreparedImport {
    std::shared_ptr<void> token;
    uint64_t              lastFrame = 0;
};
std::unordered_map<uint64_t, PreparedImport> g_preparedImports;
constexpr uint64_t kPreparedImportTtlFrames = 600;

void SweepPreparedImports(uint64_t nowFrame)
{
    static uint64_t s_lastSweep = 0;
    if (nowFrame - s_lastSweep < 120 && g_preparedImports.size() < 1024) return;
    s_lastSweep = nowFrame;
    for (auto it = g_preparedImports.begin(); it != g_preparedImports.end();) {
        if (nowFrame - it->second.lastFrame > kPreparedImportTtlFrames) {
            it = g_preparedImports.erase(it);
        } else {
            ++it;
        }
    }
}
}  // namespace

// Returns the imported texture's hash, or 0 to fall back to the CPU path.
static uint64_t TryGpuImport(ID3D11Resource* resource, const char* slotName,
                             TexturePostProcess postProcess, uint8_t minRoughness,
                             uint64_t hash, bool supplyPixels, TextureSupply& newTextures,
                             NiTexture* owner, uint64_t nameHash, uint64_t stableHash)
{
    if (!RemixAPI::SupportsD3D11Import()) return 0;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> source;
    if (FAILED(resource->QueryInterface(IID_PPV_ARGS(&source)))) return 0;

    D3D11_TEXTURE2D_DESC desc = {};
    source->GetDesc(&desc);
    const int slot = GpuImportSlot(
        slotName, ImportPostProcess(slotName, postProcess, desc.Format), minRoughness);
    if (slot < 0) return 0;
    // DEFAULT covers textures the engine streams into later; the runtime
    // orders those writes against ray tracing.
    if (desc.Usage != D3D11_USAGE_IMMUTABLE && desc.Usage != D3D11_USAGE_DEFAULT) {
        NoteGpuImport(slot, kImportUsage); return 0;
    }
    if (desc.BindFlags != D3D11_BIND_SHADER_RESOURCE || desc.CPUAccessFlags != 0) {
        NoteGpuImport(slot, kImportBind); return 0;
    }
    if (desc.ArraySize != 1 || desc.SampleDesc.Count != 1 || desc.MiscFlags != 0) {
        NoteGpuImport(slot, kImportShape); return 0;
    }
    uint32_t encoding = REMIXAPI_TEXTURE_ENCODING_NONE;
    const DXGI_FORMAT viewFormat = GpuImportViewFormat(slot, desc.Format, &encoding);
    if (viewFormat == DXGI_FORMAT_UNKNOWN) {
        NoteGpuImport(slot, kImportFormat); return 0;
    }

    // Resource-private identity prevents pointer reuse and streaming
    // replacements from aliasing a still-live imported image.
    const uint64_t identity = ResourceIdentity(source.Get());
    if (!identity) return 0;
    // [Materials] MaxTextureDimension applies here as on the CPU path: the
    // runtime imports from the first mip that fits, so a 4K mod texture costs
    // Remix a 2K chain (1/4 the bytes) instead of the full one.
    const uint32_t maxDimension = g_config.maxTextureDimension;
    // InPlaceTextureUpgrade: key by engine identity (name + variant, without
    // the resident-resolution fold) and let a changed resource re-point the
    // handle. Otherwise the identity makes every resource its own import.
    const bool inPlace = owner && BsExtraction::InPlaceTextureUpgradeActive();
    const uint64_t gpuHash = inPlace
        ? FnvHashCombine(FnvHashCombine(stableHash, 0x494E504C41434531ull),
                         (uint64_t)viewFormat | ((uint64_t)encoding << 8) |
                         ((uint64_t)maxDimension << 16))
        : FnvHashCombine(FnvHashCombine(hash, 0x475055494D504F52ull), identity);
    // Prepared tokens belong to one resource, whatever the handle key.
    const uint64_t tokenKey = inPlace ? FnvHashCombine(gpuHash, identity) : gpuHash;
    if (slot == 2) {
        std::lock_guard<std::mutex> lock(g_importedSmoothnessFloorMutex);
        g_importedSmoothnessFloor[gpuHash] = minRoughness;
    }
    if (RemixRenderer::HasTextureHandle(gpuHash)) {
        g_preparedImports.erase(tokenKey);
        if (inPlace) {
            // The engine swapped the resource behind this texture since the
            // handle last took it: re-point the handle. A second NiTexture
            // of the same name only takes over with a larger resource, so
            // two live copies cannot flip the handle back and forth.
            auto found = g_inPlaceImports.find(gpuHash);
            // The engine loaded the texture again under a new NiTexture after
            // the old one was destroyed: the scan follows the new owner, so the
            // handle does not keep the old resource next to the new one.
            if (found != g_inPlaceImports.end() && found->second.owner != owner) {
                uint64_t oldName = 0;
                ID3D11Resource* oldResource = nullptr;
                const bool oldAlive = found->second.owner &&
                    ReadTextureSource(found->second.owner, &oldName, &oldResource) &&
                    oldName == found->second.nameHash;
                if (!oldAlive) SetInPlaceOwner(gpuHash, found->second, owner);
            }
            // Flicker fix: only a larger resource, never a downgrade; with
            // TextureStreamUpgrade the settle-gated scan does all replaces.
            if (!g_config.textureStreamUpgrade &&
                found != g_inPlaceImports.end() && found->second.identity != identity &&
                desc.Format == found->second.srcFormat &&
                CapDim(desc.Width) > CapDim(found->second.width)) {
                QueueInPlaceReplace(gpuHash, found->second, owner, source.Get(), desc, identity);
            }
        }
        return gpuHash;
    }

    // Probe must confirm runtime acceptance too; the token is short-lived
    // unless this pass actually supplies a texture.
    const uint64_t nowFrame = Diagnostics::CurrentFrameIndex();
    SweepPreparedImports(nowFrame);
    std::shared_ptr<void> token;
    auto preparedIt = g_preparedImports.find(tokenKey);
    if (preparedIt != g_preparedImports.end()) {
        token = preparedIt->second.token;
        preparedIt->second.lastFrame = nowFrame;
    } else {
        RESOLVE_STEP(ResolveTiming::kGpuImport, "GpuImportPrepare");
        token = RemixAPI::PrepareD3D11Texture(source.Get(), viewFormat, maxDimension);
        if (token && !supplyPixels) {
            g_preparedImports[tokenKey] = { token, nowFrame };
        }
    }
    if (!token) {
        NoteGpuImport(slot, kImportRuntime);
        if (slot == 2) {
            std::lock_guard<std::mutex> lock(g_importedSmoothnessFloorMutex);
            g_importedSmoothnessFloor.erase(gpuHash);
        }
        return 0;
    }
    if (supplyPixels) {
        NoteGpuImport(slot, kImportAccepted);
        auto imported = std::make_shared<ExtractedTexture>();
        imported->hash = gpuHash;
        // Record what the runtime actually holds after the mip cap (it only
        // applies the cap when it has the Ex export).
        auto mipSize = [](UINT size, uint32_t mip) { return (size >> mip) ? (size >> mip) : 1u; };
        uint32_t firstMip = 0;
        if (maxDimension > 0 && RemixAPI::SupportsD3D11ImportMipCap()) {
            while (firstMip + 1 < desc.MipLevels &&
                   (mipSize(desc.Width, firstMip) > maxDimension ||
                    mipSize(desc.Height, firstMip) > maxDimension)) {
                ++firstMip;
            }
        }
        imported->width = mipSize(desc.Width, firstMip);
        imported->height = mipSize(desc.Height, firstMip);
        imported->mipLevels = desc.MipLevels - firstMip;
        imported->dxgiFormat = viewFormat;
        imported->importEncoding = encoding;
        imported->gpuTexture = std::move(token);
        g_preparedImports.erase(tokenKey);  // the submit owns it now
        if (inPlace) {
            // The Remix thread re-points the handle instead if another
            // supply for this key created it first with another resource.
            imported->sourceIdentity = identity;
            InPlaceImport& e = g_inPlaceImports[gpuHash];
            e.nameHash = nameHash;
            e.identity = identity;
            e.width = desc.Width;
            e.bytes = EstimateImportBytes(desc, maxDimension);
            e.srcFormat = desc.Format;
            e.viewFormat = viewFormat;
            e.encoding = encoding;
            e.maxDimension = maxDimension;
            e.slot = slot;
            e.held = source;
            e.replaced.Reset();
            SetInPlaceOwner(gpuHash, e, owner);
        }
        newTextures.push_back(std::move(imported));
    }
    return gpuHash;
}

uint64_t BsExtraction::ImportPluginTexture(ID3D11Texture2D* texture, const char* slotName,
                                           TexturePostProcess postProcess, uint8_t minRoughness,
                                           uint64_t hashSeed, bool supplyPixels,
                                           TextureSupply& newTextures)
{
    if (!texture) return 0;
    // No engine owner: keyed by (seed, resource identity), never in place.
    return TryGpuImport(texture, slotName, postProcess, minRoughness, hashSeed, supplyPixels,
                        newTextures, /*owner=*/nullptr, /*nameHash=*/0, /*stableHash=*/0);
}

namespace {
// [NamelessTex] Textures with an empty name, counted once per resource by
// slot. Logged for the first one, at every power of two and at most every
// 30 seconds while new ones arrive, plus a detail line for the first few.
enum NamelessSlot { kNamelessDiffuse, kNamelessNormal, kNamelessRoughness, kNamelessEmissive,
                    kNamelessOther, kNamelessSlotCount };
std::mutex                   g_namelessMutex;
std::unordered_set<uint64_t> g_namelessSeen;  // resource identities
uint64_t                     g_namelessCount[kNamelessSlotCount] = {};
uint64_t                     g_namelessTotal = 0;
uint64_t                     g_namelessLastLogMs = 0;

void NoteNamelessTexture(const char* slotName, uint64_t identity, ID3D11Texture2D* source,
                         uint64_t key)
{
    const char* s = slotName ? slotName : "";
    const int slot = std::strcmp(s, "diffuse") == 0 ? kNamelessDiffuse
                   : (std::strcmp(s, "normal") == 0 || std::strcmp(s, "water_normal") == 0)
                         ? kNamelessNormal
                   : std::strcmp(s, "roughness") == 0 ? kNamelessRoughness
                   : std::strcmp(s, "emissive") == 0 ? kNamelessEmissive
                   : kNamelessOther;
    uint64_t counts[kNamelessSlotCount];
    uint64_t total = 0;
    bool logTally = false;
    {
        std::lock_guard<std::mutex> lk(g_namelessMutex);
        if (g_namelessSeen.size() > 65536) g_namelessSeen.clear();
        if (!g_namelessSeen.insert(identity).second) return;
        ++g_namelessCount[slot];
        total = ++g_namelessTotal;
        const uint64_t now = GetTickCount64();
        logTally = (total & (total - 1)) == 0 || now - g_namelessLastLogMs >= 30000;
        if (logTally) g_namelessLastLogMs = now;
        std::memcpy(counts, g_namelessCount, sizeof(counts));
    }
    if (total <= 8) {
        D3D11_TEXTURE2D_DESC d = {};
        if (source) source->GetDesc(&d);
        _MESSAGE("FO4RemixPlugin: [NamelessTex] slot=%s %ux%u mips=%u fmt=%u id=%llu "
                 "key=0x%016llX: no texture name, keyed by resource identity",
                 s[0] ? s : "?", d.Width, d.Height, d.MipLevels, (unsigned)d.Format,
                 (unsigned long long)identity, (unsigned long long)key);
    }
    if (logTally) {
        _MESSAGE("FO4RemixPlugin: [NamelessTex] %llu textures without a name so far: "
                 "diffuse=%llu normal=%llu roughness=%llu emissive=%llu other=%llu",
                 (unsigned long long)total,
                 (unsigned long long)counts[kNamelessDiffuse],
                 (unsigned long long)counts[kNamelessNormal],
                 (unsigned long long)counts[kNamelessRoughness],
                 (unsigned long long)counts[kNamelessEmissive],
                 (unsigned long long)counts[kNamelessOther]);
    }
}
}  // namespace

bool BsExtraction::IsMultiStreamInstanceShape(const void* shape)
{
    // BSMultiStreamInstanceTriShape::vftable (game_addresses.h; 0 when the
    // entry is off, which no live object's vtable equals).
    const uintptr_t kVtbl = GameAddr::Addr(GameAddr::BSMultiStreamInstanceTriShape_vtbl);
    if (!shape || !kVtbl) return false;
    uintptr_t vt = 0;
    __try {
        vt = *reinterpret_cast<const uintptr_t*>(shape);
    } __except (1) {
        return false;
    }
    return vt == kVtbl;
}

uint64_t BsExtraction::ExtractMaterialTexture(NiTexture* tex, const char* slotName,
                                       ID3D11Device* device,
                                       TextureSupply& newTextures,
                                       TexturePostProcess postProcess,
                                       uint8_t minRoughness,
                                       uint8_t albedoLumFloor,
                                       uint32_t tintRGB,
                                       NiTexture* paletteLut,
                                       float paletteRowV,
                                       bool* outPending,
                                       bool supplyPixels,
                                       bool paletteHairShade,
                                       uint32_t alphaRamp,
                                       float dirtAlphaScale)
{
    if (!paletteLut) paletteHairShade = false;
    if (!paletteLut) alphaRamp = 0;
    // Dirty glass ([Glass] DirtStrength): the dirt's alpha is scaled by the
    // caller's per-shape scale. At a scale of 1 the texture is the plain
    // diffuse (and may be imported).
    uint32_t alphaScaleQ = TextureAlphaScale::kAlphaScaleOne;
    if (postProcess == TexturePostProcess::DiffuseDirtAlpha) {
        alphaScaleQ = TextureAlphaScale::ScaleQ(dirtAlphaScale);
        if (alphaScaleQ == TextureAlphaScale::kAlphaScaleOne) postProcess = TexturePostProcess::None;
    }
    // Default: not pending. Every in-flight exit below sets it true; plain
    // failures (missing resource, unsupported format) leave it false so the
    // caller can distinguish "retry" from "this slot doesn't exist".
    if (outPending) *outPending = false;
    // Clamp the palette row once: it is both the cache-key quantization and
    // the LUT V coordinate (hardware clamp addressing).
    if (paletteRowV < 0.0f) paletteRowV = 0.0f;
    if (paletteRowV > 1.0f) paletteRowV = 1.0f;
    if (!tex) return 0;

    BSRenderData* renderData = tex->rendererData;
    if (!renderData) return 0;

    ID3D11Resource* resource = renderData->resource;
    if (!resource) return 0;

    // Stable hash from texture name so hashes are consistent across runs
    const char* texName = tex->name.c_str();
    uint64_t hash = FnvHash(texName ? texName : "");
    const uint64_t nameHash = hash;  // in-place import stale-pointer check
    // Include post-processing mode so variants don't collide
    if (postProcess == TexturePostProcess::InvertRGB)                         hash = FnvHashCombine(hash, 1);
    // Gloss-from-green conversion (2026-09): a new key so neither the memory
    // nor the disk cache serves a roughness map built with the old channels.
    if (postProcess == TexturePostProcess::InvertRGB && !g_config.specMapLegacyChannels)
                                                                              hash = FnvHashCombine(hash, 14);
    if (postProcess == TexturePostProcess::SpecGlossRaw)                      hash = FnvHashCombine(hash, 13);
    if (postProcess == TexturePostProcess::Octahedral)                        hash = FnvHashCombine(hash, 2);
    if (postProcess == TexturePostProcess::DiffuseAlphaFromLuminance)         hash = FnvHashCombine(hash, 3);
    if (postProcess == TexturePostProcess::DiffuseAlphaFromLuminanceForceBC3) hash = FnvHashCombine(hash, 5);
    // BC1 cutouts keep their 1-bit alpha: a new key so neither the memory nor
    // the disk cache serves a chain with luminance alpha in its place.
    if (postProcess == TexturePostProcess::DiffuseAlphaFromLuminance ||
        postProcess == TexturePostProcess::DiffuseAlphaFromLuminanceForceBC3) hash = FnvHashCombine(hash, 20);
    // Game alpha for diffuses that are not LOD: its own key, so no cached
    // chain with luminance alpha is served for it.
    if (postProcess == TexturePostProcess::DiffuseBC1Alpha)                   hash = FnvHashCombine(hash, 21);
    if (postProcess == TexturePostProcess::ForceRGBA8)                      hash = FnvHashCombine(hash, 6);
    // Scaled dirt alpha: its own key per scale, so neither the memory nor
    // the disk cache serves the unscaled texture (or another scale) for it,
    // and other shapes using the same texture keep the plain one.
    if (postProcess == TexturePostProcess::DiffuseDirtAlpha)
        hash = FnvHashCombine(hash, 22 | ((uint64_t)alphaScaleQ << 8));
    // Fold roughness clamp into the cache key so a roughness texture extracted
    // for a decal (clamped) and the same texture for a non-decal (un-clamped)
    // hash differently. Otherwise the first-seen variant would poison the
    // cache for the other case.
    if (minRoughness > 0)                                             hash = FnvHashCombine(hash, 4 | (uint64_t)minRoughness << 8);
    // Fold the metal albedo luminance floor into the cache key: metal and
    // non-metal materials sharing a source texture need distinct lifted/
    // unlifted variants (same poisoning argument as the roughness clamp).
    if (albedoLumFloor > 0)                                           hash = FnvHashCombine(hash, 7 | (uint64_t)albedoLumFloor << 8);
    // Tint variants: differently-tinted NPCs sharing one grayscale source
    // (every hair color uses HairShortXXGrayscale_d) must not collide.
    if (tintRGB != 0xFFFFFFu)                                         hash = FnvHashCombine(hash, 8 | (uint64_t)tintRGB << 8);
    // Palette-remap variants: meshes sharing one grayscale source but
    // selecting different LUTs or different palette rows must not collide.
    // Row quantized to the byte grid the remap table is built on.
    if (paletteLut) {
        const char* lutName = paletteLut->name.c_str();
        hash = FnvHashCombine(hash, FnvHash(lutName ? lutName : ""));
        hash = FnvHashCombine(hash, 10 | ((uint64_t)(uint8_t)(paletteRowV * 255.0f + 0.5f) << 8));
        // Blended hair shading variant ([Materials] HairBlendShade).
        if (paletteHairShade) hash = FnvHashCombine(hash, 16);
        // [Effects] PaletteAlpha: the ramped texture alpha has its own key.
        if (alphaRamp != 0) hash = FnvHashCombine(hash, 23 | ((uint64_t)alphaRamp << 8));
    }
    // Colour role of an sRGB source (review W3). A texture used as albedo is
    // handed to the runtime UNORM (the shader linearizes albedo itself); one
    // used as emissive keeps its sRGB format (the runtime linearizes it).
    // Both the renderer's upload and the GPU import's view format made that
    // choice per HASH, by whichever use arrived first -- so an sRGB texture
    // serving as the diffuse of one mesh and the glow map of another was
    // linearized twice, or not at all, on the second use. The emissive use
    // of an sRGB source now has its own key. Non-sRGB sources are sampled
    // the same either way and keep sharing one entry.
    if (std::strcmp(slotName ? slotName : "", "emissive") == 0) {
        ID3D11Texture2D* t2d = nullptr;
        if (SUCCEEDED(resource->QueryInterface(
                __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t2d))) && t2d) {
            D3D11_TEXTURE2D_DESC rd = {};
            t2d->GetDesc(&rd);
            t2d->Release();
            switch (rd.Format) {
            case DXGI_FORMAT_BC1_UNORM_SRGB: case DXGI_FORMAT_BC2_UNORM_SRGB:
            case DXGI_FORMAT_BC3_UNORM_SRGB: case DXGI_FORMAT_BC7_UNORM_SRGB:
            case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
            case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
                hash = FnvHashCombine(hash, 15);
                break;
            default:
                break;
            }
        }
    }
    // Resident RESOLUTION variant (2026-07-08 re-capture-on-approach): FO4
    // streams textures in progressively, so `resource` is whatever mip level
    // is currently resident -- often reduced (1/2, 1/4) when the object first
    // appears at distance. Folding the resident width/height into the cache key
    // means that when the engine later streams a sharper mip in, the SAME
    // texture NAME hashes to a NEW key -> cache miss -> full-res re-extract. The
    // Tick's upgrade poll (semantic_capture.cpp) releases + re-resolves the
    // affected drawables so the sharper texture actually reaches Remix. Without
    // this the name-only key locked the first (blurry) capture for the whole
    // session (blobby textures, washed-out detail, flat NPC skin -- 2048->512).
    // Non-Texture2D resources (cubemaps) leave the fold off (name-based, as
    // before); nothing streams them progressively. Opt-in ([Materials]
    // TextureUpgradeOnApproach): default OFF keeps the name-only key (and thus
    // byte-identical caching + no upgrade churn).
    const uint64_t preResolutionHash = hash;  // for superseded-variant eviction
    if (g_config.textureUpgradeOnApproach) {
        ID3D11Texture2D* t2d = nullptr;
        if (SUCCEEDED(resource->QueryInterface(
                __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t2d))) && t2d) {
            D3D11_TEXTURE2D_DESC rd; t2d->GetDesc(&rd);
            t2d->Release();
            // Fold the CAPPED dims: two resident sizes that clamp to the
            // same upload resolution must share one cache key, or the same
            // capped pixels would upload twice under different hashes.
            if (rd.Width) hash = FnvHashCombine(
                hash, 0xA00000000ULL | ((uint64_t)CapDim(rd.Width) << 16) |
                      (CapDim(rd.Height) & 0xFFFFu));
        }
    }

    // ---- Live render-target detection (2026-07-18 Pip-Boy screen) ----
    // A source with BIND_RENDER_TARGET is an engine compositing target whose
    // pixels change at runtime (the Pip-Boy screen's Scaleform UI). Fold the
    // live-texture generation into the hash BEFORE the cache check so a
    // generation bump forces a fresh capture, and fold the surface identity
    // (dims+format) so distinct unnamed RTs can't collide on a name hash.
    bool isLiveRT = false;
    {
        ID3D11Texture2D* probe2d = nullptr;
        if (SUCCEEDED(resource->QueryInterface(
                __uuidof(ID3D11Texture2D),
                reinterpret_cast<void**>(&probe2d))) && probe2d) {
            D3D11_TEXTURE2D_DESC pd = {};
            probe2d->GetDesc(&pd);
            probe2d->Release();
            if (pd.BindFlags & D3D11_BIND_RENDER_TARGET) {
                isLiveRT = true;
                g_liveRTFlagSticky = true;
                // Registry for the overlay compositor's exclusion check.
                // Bounded: live RTs are a handful per session; a runaway set
                // (pointer churn) resets and re-learns from live extractions.
                if (g_liveRTScreenSources.size() > 32)
                    g_liveRTScreenSources.clear();
                g_liveRTScreenSources.insert(probe2d);
                hash = FnvHashCombine(hash,
                    ((uint64_t)pd.Format << 40) |
                    ((uint64_t)pd.Width << 24) | ((uint64_t)pd.Height << 8) | 9u);
                const uint64_t baseHash = hash;
                hash = FnvHashCombine(hash,
                    11ull | ((uint64_t)g_liveTexGeneration << 8));
                // One live CPU-cache entry per RT: evict the previous
                // generation the moment a new one is keyed.
                auto [lit, inserted] =
                    g_liveTexLastVariant.try_emplace(baseHash, hash);
                if (!inserted && lit->second != hash) {
                    TextureCacheErase(lit->second);
                    lit->second = hash;
                }
                static std::atomic<int> sLiveRtLogs{0};
                if (sLiveRtLogs.fetch_add(1, std::memory_order_relaxed) < 8) {
                    _MESSAGE("FO4RemixPlugin: [LiveTex] render-target source "
                             "\"%s\" slot=%s %ux%u fmt=%u gen=%u",
                             texName ? texName : "<unnamed>", slotName,
                             pd.Width, pd.Height, (unsigned)pd.Format,
                             g_liveTexGeneration);
                }
            }
        }
    }

    // ---- Runtime-generated textures ([Materials] FaceGenRuntimeTextures) ----
    // An engine-made name (FaceCustomizationDiffuse etc., no path) is shared
    // by many distinct textures: key by the resource's own identity (private
    // data, so a recycled pointer is a new identity) and by the engine's
    // completion stamp (a rewrite of the same texture is a new key). Before
    // the engine finished the texture, defer -- bounded, in case the finish
    // was missed. Never in place, never the disk cache.
    bool faceGenRT = false;
    uint64_t faceGenStamp = 0, faceGenIdentity = 0;
    if (!isLiveRT && g_config.faceGenRuntimeTextures && IsEngineGeneratedTextureName(texName)) {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> fg2d;
        if (SUCCEEDED(resource->QueryInterface(IID_PPV_ARGS(&fg2d)))) {
            faceGenIdentity = ResourceIdentity(fg2d.Get());
        }
        if (faceGenIdentity) {
            faceGenStamp = FaceGenStampFor(resource);
            const uint64_t nowFrame = Diagnostics::CurrentFrameIndex();
            if (faceGenStamp == 0 && g_faceGenHooked.load(std::memory_order_relaxed) &&
                IsFaceCustomizationTextureName(texName)) {
                auto [dit, first] = g_faceGenDeferSince.try_emplace(faceGenIdentity, nowFrame);
                if (nowFrame - dit->second < kFaceGenMaxDeferFrames) {
                    static std::atomic<int> sDeferLogs{0};
                    if (first && sDeferLogs.fetch_add(1, std::memory_order_relaxed) < 32) {
                        _MESSAGE("FO4RemixPlugin: [FaceGenRT] \"%s\" slot=%s id=%llu not finished "
                                 "by the engine yet -- deferring the capture",
                                 texName, slotName ? slotName : "?",
                                 (unsigned long long)faceGenIdentity);
                    }
                    if (outPending) *outPending = true;
                    return 0;
                }
                static std::atomic<int> sExpireLogs{0};
                if (sExpireLogs.fetch_add(1, std::memory_order_relaxed) < 16) {
                    _MESSAGE("FO4RemixPlugin: [FaceGenRT] \"%s\" slot=%s id=%llu: no engine finish "
                             "seen in %llu frames -- capturing as is",
                             texName, slotName ? slotName : "?",
                             (unsigned long long)faceGenIdentity,
                             (unsigned long long)kFaceGenMaxDeferFrames);
                }
            }
            if (g_faceGenDeferSince.size() > 2048) g_faceGenDeferSince.clear();
            hash = FnvHashCombine(FnvHashCombine(hash, 0x4647454E52544944ull), faceGenIdentity);
            hash = FnvHashCombine(hash, 17 | (faceGenStamp << 8));
            faceGenRT = true;
            // One CPU-cache variant per texture: a rewrite supersedes the
            // previous stamp's pixels.
            auto [lit, inserted] = g_faceGenLastKey.try_emplace(faceGenIdentity, hash);
            if (!inserted && lit->second != hash) {
                TextureCacheErase(lit->second);
                lit->second = hash;
            }
            if (g_faceGenLastKey.size() > 4096) g_faceGenLastKey.clear();
            if (supplyPixels) {
                static std::atomic<int> sKeyLogs{0};
                if (sKeyLogs.fetch_add(1, std::memory_order_relaxed) < 96) {
                    _MESSAGE("FO4RemixPlugin: [FaceGenRT] capture \"%s\" slot=%s tex=%p res=%p "
                             "id=%llu stamp=%llu key=0x%016llX frame=%llu%s",
                             texName, slotName ? slotName : "?", (void*)tex, (void*)resource,
                             (unsigned long long)faceGenIdentity, (unsigned long long)faceGenStamp,
                             (unsigned long long)hash, (unsigned long long)nowFrame,
                             faceGenStamp ? "" : " (no engine finish seen)");
                }
            }
        }
    }

    // ---- Nameless textures ----
    // An empty name identifies nothing: keyed by name, every nameless texture
    // of one slot and variant would share one key in the CPU cache and the
    // disk cache. Key it by the resource's own identity instead, as for a
    // generated texture: never in place, never the disk cache.
    bool namelessTex = false;
    if (!isLiveRT && !faceGenRT && !(texName && texName[0])) {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> nl2d;
        uint64_t namelessIdentity = 0;
        if (SUCCEEDED(resource->QueryInterface(IID_PPV_ARGS(&nl2d)))) {
            namelessIdentity = ResourceIdentity(nl2d.Get());
        }
        if (!namelessIdentity) return 0;
        hash = FnvHashCombine(FnvHashCombine(hash, 0x4E4F4E414D454944ull), namelessIdentity);
        namelessTex = true;
        NoteNamelessTexture(slotName, namelessIdentity, nl2d.Get(), hash);
    }
    // Keyed by resource identity: the key is per session and per resource.
    const bool identityKeyed = faceGenRT || namelessTex;

    // Maps the runtime can sample where they live skip readback, decode, the
    // CPU cache and upload entirely. Conversions the shader can do itself
    // (normal and smoothness encodings) travel with the import instead.
    if (!isLiveRT && tintRGB == 0xFFFFFFu && !paletteLut && albedoLumFloor == 0) {
        // Identity-keyed textures: no engine-identity (in-place) key -- the
        // name is not an identity for them.
        const uint64_t gpuHash = TryGpuImport(resource, slotName, postProcess, minRoughness,
                                              hash, supplyPixels, newTextures,
                                              identityKeyed ? nullptr : tex, nameHash,
                                              preResolutionHash);
        if (gpuHash) return gpuHash;
    }

    // Check cache first. A hit normally returns just the hash -- the pixels
    // were already handed to SubmitDrawable when the texture was first
    // extracted. But the Remix-side handle can be destroyed while this cache
    // entry lives on: the PreLoadGame release wave drops every drawable's
    // refcounts (observed 2026-07-02: 547 -> 6 texture handles across a save
    // load), and the orphan LRU sweep reaps refcount-zero handles mid-session.
    // If we return hash-only in that state, SubmitDrawable's diffuse-loaded
    // gate fails silently and the drawable can NEVER submit again (the
    // "player's area empty after loading a save" + submitFailed-retry-storm
    // symptom). Re-supply the cached pixels so SubmitDrawable recreates the
    // handle; the supply is a shared_ptr alias of the cache entry (refcount,
    // not a pixel copy), taken only in the handle-missing case.
    if (g_texKnownBad.count(hash)) return 0;  // decode permanently dropped

    auto it = g_textureCache.find(hash);
    // A chain kept as stored that the runtime refused: decode it instead.
    if (it != g_textureCache.end() && it->second.tex && it->second.tex->vnextAsIs &&
        VNextTextureFailed(hash)) {
        TextureCacheErase(hash);
        it = g_textureCache.end();
    }
    if (it != g_textureCache.end()) {
        it->second.touch      = ++g_textureCacheTouchCounter;
        it->second.touchFrame = Diagnostics::CurrentFrameIndex();
        // Probe mode never copies: the pixels are re-supplied by the caller's
        // supplying pass on the attempt that actually submits.
        if (supplyPixels && !RemixRenderer::HasTextureHandle(hash)) {
            newTextures.push_back(it->second.tex);
        }
        return hash;
    }

    // Async conversion rendezvous: a prior attempt's readback completed and
    // its decode ran (or is running) on a worker thread. Consume the result
    // here, or keep reporting "pending". Checked BEFORE the readback path so
    // a completed decode can't re-trigger a fresh GPU readback for the same
    // hash.
    {
        ExtractedTexture packed;
        bool havePacked = false;
        {
            std::lock_guard<std::mutex> lk(g_texConvMutex);
            auto dit = g_texConvDone.find(hash);
            if (dit != g_texConvDone.end()) {
                packed = std::move(dit->second.packed);
                g_texConvDone.erase(dit);
                havePacked = true;
            } else if (g_texConvInflight.count(hash)) {
                if (outPending) *outPending = true;
                return 0;  // decode in flight; resolver retries next tick
            }
        }
        if (havePacked) {
            if (packed.pixels.empty()) {
                // Conversion dropped (format mismatch). Remember it so the
                // resolver's retries short-circuit here instead of re-running
                // the readback + decode forever.
                g_texKnownBad.insert(hash);
                return 0;
            }

            if (g_config.logTextures) {
                _MESSAGE("FO4RemixPlugin: Extracted %s texture \"%s\" %ux%u mips=%u fmt=%u hash=0x%016llX%s",
                         slotName, texName ? texName : "<null>",
                         packed.width, packed.height, packed.mipLevels,
                         (unsigned)packed.dxgiFormat, hash,
                         packed.vnextAsIs ? " (as stored)" :
                         postProcess == TexturePostProcess::InvertRGB ? " (inverted)" :
                         postProcess == TexturePostProcess::Octahedral ? " (octahedral)" : "");
            }

            // A smoothness map kept as stored still holds smoothness: the
            // runtime inverts it and floors the result at the material's
            // roughnessConstant, as for a GPU import. A converted chain under
            // the same hash (VNextTextures off, or a refused upload) does not.
            {
                std::lock_guard<std::mutex> lock(g_importedSmoothnessFloorMutex);
                if (packed.importEncoding == REMIXAPI_TEXTURE_ENCODING_SMOOTHNESS_IN_GREEN ||
                    packed.importEncoding == REMIXAPI_TEXTURE_ENCODING_SMOOTHNESS_IN_RED) {
                    g_importedSmoothnessFloor[hash] = minRoughness;
                } else {
                    g_importedSmoothnessFloor.erase(hash);
                }
            }
            if (packed.vnextAsIs) NoteTextureAsIs(packed, texName, slotName);

            // Why this texture took the CPU path (readback + decode + CPU
            // cache + pixel upload) instead of a GPU import: per-reason
            // totals, logged on a doubling cadence, to show what is left to
            // move onto the GPU and what it would take.
            if (!packed.vnextAsIs) {
                enum { kLiveRT, kTint, kPalette, kLumFloor, kNoRuntime, kBc1Lum, kBc1Alpha,
                       kSlot, kRejected, kN };
                static const char* const kWhy[kN] = {
                    "liveRT", "tint", "palette", "lumFloor", "noRuntimeImport",
                    "bc1AlphaFromLum", "bc1Alpha", "slot/postProcess", "importRejected" };
                DXGI_FORMAT srcFormat = DXGI_FORMAT_UNKNOWN;
                {
                    Microsoft::WRL::ComPtr<ID3D11Texture2D> src2d;
                    if (SUCCEEDED(resource->QueryInterface(IID_PPV_ARGS(&src2d)))) {
                        D3D11_TEXTURE2D_DESC sd = {};
                        src2d->GetDesc(&sd);
                        srcFormat = sd.Format;
                    }
                }
                const TexturePostProcess importPP =
                    ImportPostProcess(slotName, postProcess, srcFormat);
                static uint64_t s_cpuWhy[kN] = {};
                static uint64_t s_cpuTotal = 0;
                int why = kRejected;
                if (isLiveRT)                                   why = kLiveRT;
                else if (tintRGB != 0xFFFFFFu)                  why = kTint;
                else if (paletteLut)                            why = kPalette;
                else if (albedoLumFloor != 0)                   why = kLumFloor;
                else if (!RemixAPI::SupportsD3D11Import())      why = kNoRuntime;
                else if (importPP == TexturePostProcess::DiffuseAlphaFromLuminance)
                                                                why = kBc1Lum;
                else if (importPP == TexturePostProcess::DiffuseBC1Alpha)
                                                                why = kBc1Alpha;
                else if (GpuImportSlot(slotName, importPP, minRoughness) < 0) why = kSlot;
                ++s_cpuWhy[why];
                ++s_cpuTotal;
                if ((s_cpuTotal & (s_cpuTotal - 1)) == 0 && s_cpuTotal >= 16) {
                    _MESSAGE("FO4RemixPlugin: [CpuTexture] %llu decoded on the CPU: liveRT=%llu "
                             "tint=%llu palette=%llu lumFloor=%llu noRuntimeImport=%llu "
                             "bc1AlphaFromLum=%llu bc1Alpha=%llu slot/postProcess=%llu importRejected=%llu "
                             "(last: %s slot=%s pp=%d fmt=%u)",
                             (unsigned long long)s_cpuTotal,
                             (unsigned long long)s_cpuWhy[kLiveRT],
                             (unsigned long long)s_cpuWhy[kTint],
                             (unsigned long long)s_cpuWhy[kPalette],
                             (unsigned long long)s_cpuWhy[kLumFloor],
                             (unsigned long long)s_cpuWhy[kNoRuntime],
                             (unsigned long long)s_cpuWhy[kBc1Lum],
                             (unsigned long long)s_cpuWhy[kBc1Alpha],
                             (unsigned long long)s_cpuWhy[kSlot],
                             (unsigned long long)s_cpuWhy[kRejected],
                             kWhy[why], slotName ? slotName : "?",
                             (int)postProcess, (unsigned)srcFormat);
                }
            }

            // Evict the superseded smaller resolution variant (see
            // g_texResVariantIndex): keeps the CPU pixel cache at ~one variant
            // per texture instead of accumulating every mip level the streamer
            // ever had resident. Only when the resolution fold is active (hash
            // differs from the pre-fold hash); only supersede strictly-smaller
            // variants.
            if (hash != preResolutionHash && !isLiveRT && !identityKeyed) {
                auto [vit, inserted] = g_texResVariantIndex.try_emplace(
                    preResolutionHash, hash, packed.width);
                if (!inserted && vit->second.first != hash) {
                    if (packed.width > vit->second.second) {
                        TextureCacheErase(vit->second.first);
                        vit->second = { hash, packed.width };
                    }
                }
            }

            // One shared chain serves both the cache and (when supplying)
            // the submit list -- the old path deep-copied the ~22MB chain
            // here so the cache could keep one while the submit list took
            // the other.
            const auto& cached = TextureCacheInsert(hash, std::move(packed));
            // [Materials] TextureStreamUpgrade: remember where these pixels
            // came from so a later, larger resource upgrades just this texture.
            // A mapped albedo is made by the runtime from its blocks, so it is
            // not re-read.
            if (g_config.textureStreamUpgrade && !isLiveRT && !identityKeyed && !cached->albedoMapping &&
                alphaRamp == 0) {
                StreamTrackCpu(hash, tex, nameHash, texName, slotName, postProcess, minRoughness,
                               albedoLumFloor, tintRGB, paletteLut, paletteRowV, paletteHairShade,
                               alphaScaleQ);
            }
            if (supplyPixels) {
                newTextures.push_back(cached);
            }
            TextureCacheEnforceBudget();
            return hash;
        }
    }

    // QueryInterface to ID3D11Texture2D
    ID3D11Texture2D* tex2D = nullptr;
    HRESULT hr = resource->QueryInterface(__uuidof(ID3D11Texture2D),
                                          reinterpret_cast<void**>(&tex2D));
    if (FAILED(hr) || !tex2D) return 0;

    // Persistent disk cache probe: a prior session already converted this
    // exact chain -- stream it back on a worker instead of paying readback
    // + convert. Probed at most once per hash per session
    // (g_diskProbeMissing suppresses the per-retry stat; the resolver polls
    // pending textures every 2 frames).
    D3D11_TEXTURE2D_DESC srcDescForCache = {};
    tex2D->GetDesc(&srcDescForCache);
    // [Performance] VNextTextures: a texture kept as stored skips the disk
    // cache both ways (a converted chain from an older session would hide
    // the saving, and there is no conversion to keep).
    const bool vnextAllowed = !VNextTextureFailed(hash);
    const AsIsPlan asIs = vnextAllowed
        ? PlanTextureAsIs(slotName, postProcess, albedoLumFloor, tintRGB, paletteLut != nullptr,
                          isLiveRT, srcDescForCache.Format)
        : AsIsPlan{};
    // ...and whether the runtime makes the albedo from the blocks instead of
    // the CPU bake (PlanAlbedoMapping). Not for identity-keyed textures.
    AlbedoMapPlan albedoMap = vnextAllowed && !identityKeyed
        ? PlanAlbedoMapping(slotName, postProcess, albedoLumFloor, tintRGB, paletteLut != nullptr,
                            isLiveRT, srcDescForCache.Format)
        : AlbedoMapPlan{};
    if (albedoMap.ok && albedoMap.palette) {
        const char* lutName = paletteLut->name.c_str();
        const uint64_t lutKey = FnvHashCombine(FnvHash(lutName ? lutName : ""), 0x1071ULL);
        albedoMap.paletteTexture = PaletteLutTexture(lutKey);
        if (albedoMap.paletteTexture) {
            albedoMap.paletteHash = albedoMap.paletteTexture->hash;
            albedoMap.paletteRow  = paletteRowV;
            albedoMap.hairShade   = paletteHairShade;
            albedoMap.alphaRamp   = alphaRamp;
        } else {
            albedoMap = AlbedoMapPlan{};  // LUT not decoded: the CPU bake's flat-tint fallback
        }
    }
    uint64_t diskKey = 0;
    // Live RTs bypass the disk cache entirely: their pixels are per-frame
    // runtime content, and per-generation keys would flood the folder.
    // Identity-keyed textures too: their keys are per session and per resource.
    if (g_config.diskTextureCache && !isLiveRT && !identityKeyed && !asIs.ok && !albedoMap.ok) {
        diskKey = DiskCacheKeyFold(hash, srcDescForCache, texName);
        if (!g_diskProbeMissing.count(hash)) {
            char cachePath[MAX_PATH];
            bool onDisk = false;
            {
                RESOLVE_STEP(ResolveTiming::kDiskProbe, "DiskCacheProbe");
                onDisk = DiskCachePath(diskKey, cachePath) &&
                         GetFileAttributesA(cachePath) != INVALID_FILE_ATTRIBUTES;
            }
            if (onDisk) {
                TextureConversionJob loadJob;
                loadJob.hash        = hash;
                loadJob.diskLoadKey = diskKey;
                loadJob.texName     = texName ? texName : "";
                StreamNoteCaptureSource(hash, tex2D, srcDescForCache.Width);
                EnqueueTextureConversion(std::move(loadJob));
                tex2D->Release();
                if (outPending) *outPending = true;
                return 0;
            }
            g_diskProbeMissing.insert(hash);
        }
    }

    // Read every mip from the source D3D texture. Each entry is a single-mip
    // ExtractedTexture so we can reuse the existing per-mip decompression and
    // post-process functions unchanged. They get concatenated into a packed
    // mip chain at the end.
    //
    // Async: the first attempt queues GPU copies and returns Pending; the
    // resolver's retry loop calls back next tick(s) until the copies have
    // landed. Returning 0 here is the existing "no texture yet" signal the
    // resolver already handles by retrying -- no stalls on the game thread.
    std::vector<ExtractedTexture> mips;
    if (!isLiveRT && !identityKeyed) StreamNoteCaptureSource(hash, tex2D, srcDescForCache.Width);
    ReadbackStatus rbStatus = ReadbackAllMipsAsync(device, tex2D, hash, mips);
    tex2D->Release();

    if (rbStatus == ReadbackStatus::Pending) {
        if (outPending) *outPending = true;
        return 0;
    }
    if (rbStatus != ReadbackStatus::Ready || mips.empty()) return 0;

    // Readback landed: package the conversion (BC decode + transforms + mip
    // packing) for the worker pool and keep reporting "pending" (0). The
    // resolver's normal retry finds the finished result in the rendezvous
    // block above a tick or two later. Everything the job needs is copied or
    // moved -- no engine pointers cross the thread boundary.
    TextureConversionJob job;
    job.hash           = hash;
    job.postProcess    = postProcess;
    job.minRoughness   = minRoughness;
    job.albedoLumFloor = albedoLumFloor;
    job.tintRGB        = tintRGB;
    job.alphaScaleQ    = alphaScaleQ;
    job.alphaRamp      = alphaRamp;
    job.isDiffuseSlot  = slotName && std::strcmp(slotName, "diffuse") == 0;
    job.texName        = texName ? texName : "";
    job.diskWriteKey   = diskKey;  // 0 when the disk cache is off or kept as stored
    job.asIs           = asIs;
    job.albedoMap      = std::move(albedoMap);
    // A BC1 cutout is seen in the blocks, on the worker.
    job.bc1CutoutAsIs  = vnextAllowed && !isLiveRT && !paletteLut && albedoLumFloor == 0 &&
                         tintRGB == 0xFFFFFFu && KeepsBc1Cutout(postProcess) &&
                         PlanBc1CutoutAsIs(srcDescForCache.Format).ok;

    // Runtime gamma of the source resource, captured before any decompression
    // (DecompressBC drops the _SRGB tag). Drives the palette remap's U decode:
    // the engine samples the grayscale diffuse through THIS format's SRV.
    const bool srcIsSrgb = IsSrgbColorFormat(mips[0].dxgiFormat);

    // Grayscale-to-palette remap table: built here on the game thread (it
    // reads g_lutCache, which is game-thread-only) and copied into the job.
    // Requires the LUT to be decoded already -- the resolver's
    // SampleLookupColor pending-gate guarantees that before the diffuse
    // extraction runs.
    if (paletteLut) {
        const char* lutName = paletteLut->name.c_str();
        const uint64_t lutKey = FnvHashCombine(FnvHash(lutName ? lutName : ""), 0x1071ULL);
        auto lit = g_lutCache.find(lutKey);
        if (lit != g_lutCache.end() && !lit->second.rgba.empty()) {
            job.palTableValid = BuildPaletteRemapTable(lit->second, paletteRowV,
                                                       srcIsSrgb, job.palTable,
                                                       paletteHairShade);
        }
    }

    job.mips = std::move(mips);
    EnqueueTextureConversion(std::move(job));
    if (outPending) *outPending = true;  // decode just queued; retry consumes it
    return 0;
}



// Get the BSLightingShaderMaterialBase from a shape, or nullptr
BSLightingShaderMaterialBase* BsExtraction::GetLightingMaterial(BSTriShape* shape)
{
    if (!shape) return nullptr;
    NiProperty* prop = shape->shaderProperty;
    if (!prop) return nullptr;
    BSShaderProperty* shaderProp = static_cast<BSShaderProperty*>(prop);
    BSShaderMaterial* material = shaderProp->shaderMaterial;
    if (!material || material->GetFeature() != 2) return nullptr;
    return static_cast<BSLightingShaderMaterialBase*>(material);
}

// ---------------------------------------------------------------------------
// Effect-shader light sources ([Emissive] EffectEmitters, 2026-09-24)
// ---------------------------------------------------------------------------
// The Institute's light strips and fixture tubes are not lit geometry: they
// are BSEffectShaderProperty shapes (InsLightFixture01-03: inline effect,
// no texture, white x 4.0, alpha-blended; InsLights01.bgem: InstitutePanel02
// base x 4.0), mostly inside the cells' precombines. Fluorescent tubes
// (ColorWhiteUtility x 3.0, additive), console glows (x 9.0) and the dome
// strips are the same kind. The plugin hooked only the lighting and water
// shader properties, so none of it reached the path tracer.
//
// Flag bits are the property's merged flag word (+0x30; SLSF1 low, SLSF2
// high), the same layout the lighting path reads. Vanilla evidence (NIF and
// BGEM parse): light beams and mist cards carry Use_Falloff (0x40) and
// Soft_Effect (bit 30) -- LightBeamThinDusty01 f1 0xE0000040, MistLargeRound-
// Dusty01 0xE0000070, GlowFillRndStatic 0xE0000000 -- and the Institute glass
// (InsGlass02: colour 0.3/0.6/0.6 x 1.25) has falloff too; the fixtures do
// not (0x80000000 / 0x80000080 / 0x80000088, fluorescent 0xAC000008).
bool BsExtraction::ClassifyEffectEmitter(void* property, bool full, EffectEmitterInfo* out,
                                         const char* shapeName)
{
    EffectEmitterInfo info;
    auto done = [&](const char* why) {
        info.reject = why;
        if (out) *out = info;
        return why == nullptr;
    };
    if (!property) return done("no property");
    const uintptr_t p = reinterpret_cast<uintptr_t>(property);
    info.propFlags = *reinterpret_cast<const uint64_t*>(p + 0x30);
    void* mat = *reinterpret_cast<void* const*>(p + 0x58);
    if (!mat) return done("no material");

    // Geometry that only fakes light never emits ([Effects] SkipFakeLightMeshes).
    auto* em = reinterpret_cast<BSEffectShaderMaterial*>(mat);
    NiTexture* tex = em->spBaseTexture;
    const char* tn = (tex && tex->name.c_str()) ? tex->name.c_str() : "";
    info.textureName = tn;
    if (g_config.effectsSkipFakeLightMeshes) {
        const char* why = Effects::FakeLightMeshReason(shapeName, tn, info.propFlags,
                                                       /*isParticles=*/false, nullptr);
        if (why) {
            if (!full) Effects::NoteFakeLightDrop(property, shapeName, tn, info.propFlags, why);
            return done(why);
        }
    }

    // An animated effect (a controller on the property: fading alpha,
    // scrolling UVs, pulsing colour) is a visual effect, not a retained
    // light: the chargen mirror's DirtyMirror streaks (additive, white x 1.5,
    // alpha 1 -> 0 over 20 s) stayed as solid white streaks over the face.
    // With [Effects] on it takes the effects path, which follows the
    // engine's draws and its live alpha ([Effects] AnimatedAlpha).
    if (g_config.effectsAnimatedAlpha && g_config.effectsEnabled && g_config.effectsMeshes &&
        *reinterpret_cast<const uintptr_t*>(p + Layout::NiObjectNET::kController)) {
        return done("animated (controller)");
    }

    constexpr uint64_t kSkinned     = 1ull << 1;
    constexpr uint64_t kPaletteMask = (1ull << 4) | (1ull << 5);  // greyscale to palette colour/alpha
    constexpr uint64_t kFalloff     = 1ull << 6;
    constexpr uint64_t kRefraction  = 1ull << 15;
    constexpr uint64_t kSoftEffect  = 1ull << 30;
    if (info.propFlags & kSkinned)     return done("skinned");
    if (info.propFlags & kFalloff)     return done("falloff (beam/glass/rim)");
    if (info.propFlags & kSoftEffect)  return done("soft effect (mist/fog card)");
    if (info.propFlags & kRefraction)  return done("refraction");
    if (info.propFlags & kPaletteMask) return done("palette effect (fire/smoke)");

    info.material = em;
    const float r = em->kBaseColor.r, g = em->kBaseColor.g, b = em->kBaseColor.b;
    const float s = em->fBaseColorScale;
    if (!std::isfinite(r) || !std::isfinite(g) || !std::isfinite(b) || !std::isfinite(s))
        return done("non-finite colour");
    info.color[0] = (std::max)(r, 0.0f);
    info.color[1] = (std::max)(g, 0.0f);
    info.color[2] = (std::max)(b, 0.0f);
    info.scale = (std::max)(s, 0.0f);
    const float strength =
        (std::max)(info.color[0], (std::max)(info.color[1], info.color[2])) * info.scale;
    if (!(strength >= g_config.effectEmitterMinStrength) || strength <= 0.0f)
        return done("too weak");
    info.clampMode = em->uTextureClampMode;

    auto containsCI = [](const char* hay, const char* needle) {
        for (const char* h = hay; *h; ++h) {
            size_t i = 0;
            while (needle[i] && h[i] &&
                   (char)std::tolower((unsigned char)h[i]) == needle[i]) ++i;
            if (!needle[i]) return true;
        }
        return false;
    };
    // Sprites and see-through surfaces (vanilla survey, strength >= 1.2):
    // GlowSoft/GlowSpotLinear halo cards, BitsSparksTrailsAtlas (vault gear
    // door), SmokePuff*/PuffGeneralBurst (muzzle flashes, UFO), FireBasic
    // (molotov), LightFlareRing, reflex-sight reticles, CryoPodWindow and
    // ScratchedGlassTile02 x 3.84 (building windows -- an opaque emitter
    // there would block the sun).
    if (g_config.effectEmitterSkipSprites) {
        static const char* const kSkip[] = {
            "glow", "smoke", "spark", "puff", "bits", "fire", "flare",
            "reticle", "window", "scratchedglass" };
        for (const char* k : kSkip) {
            if (containsCI(tn, k)) return done("sprite / see-through texture");
        }
        // PrewarPlayerHouseWindowBrightFX: a white x 1.25 plane over the window.
        if (shapeName && (containsCI(shapeName, "window") || containsCI(shapeName, "beam")))
            return done("window/beam plane");
    }
    // No authored texture (the engine keeps its default NiTexture there) or
    // a flat white utility: emit the base colour itself.
    info.texture = (containsCI(tn, ".dds") && !containsCI(tn, "colorwhite")) ? tex : nullptr;

    if (full) {
        char leaf[64] = "";
        SemanticCapture::GetLeafClassName(mat, leaf, sizeof(leaf));
        if (std::strcmp(leaf, "BSEffectShaderMaterial") != 0) return done("not an effect material");
    }
    return done(nullptr);
}

// Extract emissive data from a shape's shader property and material
void BsExtraction::ExtractEmissiveData(BSTriShape* shape, BSLightingShaderMaterialBase* lightingMat,
                                ID3D11Device* device, TextureSupply& newTextures,
                                uint64_t& outTexHash, float& outR, float& outG, float& outB, float& outIntensity,
                                bool* outPending, bool supplyPixels)
{
    outTexHash = 0;
    outR = outG = outB = 0.0f;
    outIntensity = 0.0f;
    if (outPending) *outPending = false;

    if (!shape || !lightingMat) return;

    // HAIR GUARD (2026-07-08 "bright teal hair"): FO4 NPC hair is genuinely a
    // BSLightingShaderMaterialGlowmap (GetType()==2) -- but it is NOT emissive.
    // The engine repurposes this class for the grayscale-to-palette hair path:
    // pEmissiveColor holds the per-NPC HAIR TINT (consumed as a diffuse tint by
    // the resolver's [Tint] block), and the +0xC0 glow slot / a set EmitColor
    // flag are not real light -- extracting either made hair glow in false
    // color. Discriminate on the shared HairColor gradient LUT bound in
    // spLookupTexture: the F4SE kShaderFlags_Hair bit is wrong for this build
    // (it tags landscape, never real hair -- see lighting_static.cpp), but the
    // LUT name is build-independent (one such texture game-wide, hair-only).
    {
        NiTexture* lut = lightingMat->spLookupTexture;
        const char* ln = (lut && lut->name.c_str()) ? lut->name.c_str() : nullptr;
        if (ln) {
            // case-insensitive substring "haircolor"
            static const char kNeedle[] = "haircolor";
            for (const char* p = ln; *p; ++p) {
                size_t i = 0;
                while (kNeedle[i] && p[i] &&
                       (char)std::tolower((unsigned char)p[i]) == kNeedle[i]) ++i;
                if (!kNeedle[i]) return;  // hair: skip all emissive
            }
        }
    }

    // [Materials] GlowMapEngineEmit (2026-09-24 glowing foliage): the engine
    // multiplies the glow slot by the emit constant, pow(pEmissiveColor *
    // fEmitColorScale, 2.2) (SetupGeometry). A BGSM with EmitEnabled off never
    // writes pEmissiveColor, which stays black (zero on every hair shape, runs
    // 20/21), so its glow map emits nothing: vanilla uses the Glowmap flag
    // with emit off on cloth awnings (glow = a flat grey70 texture), turrets,
    // hair, and TrueGrass on DeadShrub (glowmap=1 emit=0). Taking the glow
    // texture at fEmitColorScale regardless made all of those light sources,
    // and TrueGrass's Forsythia / Vine / DeadShrubGS (emit white x 0.3-0.4)
    // four times brighter than the engine (0.3 vs 0.3^2.2 = 0.07).
    bool  glowAllowed = true;
    float glowIntensityOverride = -1.0f;
    uint32_t glowTint = 0xFFFFFFu;
    if (g_config.glowMapEngineEmit) {
        float emitMax = 0.0f, emitScale = 0.0f;
        NiProperty* prop = shape->shaderProperty;
        if (prop) {
            BSLightingShaderProperty* lp =
                static_cast<BSLightingShaderProperty*>(static_cast<BSShaderProperty*>(prop));
            if (lp->pEmissiveColor) {
                emitMax = (std::max)(lp->pEmissiveColor->r,
                                     (std::max)(lp->pEmissiveColor->g, lp->pEmissiveColor->b));
            }
            emitScale = lp->fEmitColorScale;
            // The runtime shows a glow texture as it is, so the glow's colour goes into it. A colour the game
            // changes (a controller, the region's hour) takes coarser steps.
            if (lp->pEmissiveColor && g_config.glowMapColor) {
                const uintptr_t p = reinterpret_cast<uintptr_t>(prop);
                const bool moves =
                    *reinterpret_cast<const uintptr_t*>(p + Layout::NiObjectNET::kController) != 0 ||
                    (*reinterpret_cast<const uint64_t*>(p + Layout::BSShaderProperty::kFlags) &
                     Layout::BSLightingShaderProperty::kExternalEmittance) != 0;
                glowTint = LightRules::GlowTint(lp->pEmissiveColor->r, lp->pEmissiveColor->g, lp->pEmissiveColor->b,
                                                moves ? 16u : 256u);
            }
        }
        const float c = emitMax * emitScale;
        glowAllowed = emitMax > (1.0f / 255.0f) && emitScale > 0.0f;
        // Engine-linear strength; above 1 the old linear value is kept (the
        // tuned HDR signs), so only the dim range changes.
        glowIntensityOverride = c <= 1.0f ? std::pow(c, 2.2f) : c;
        // Too faint to see in the game, but not under the exposure of a dark night: the reflectors of road signs.
        if (g_config.skipFaintGlow && lightingMat->GetType() == BSLightingShaderMaterialBase::kType_Glowmap &&
            LightRules::GlowTooFaint(glowIntensityOverride)) {
            return;
        }
    }

    // 1. Glow map texture from BSLightingShaderMaterialGlowmap. RTTI-gated so
    // any other class that happens to report type 2 can't be misread as a
    // glow-slot owner.
    if (g_config.emissiveGlowMapsEnabled && glowAllowed &&
        lightingMat->GetType() == BSLightingShaderMaterialBase::kType_Glowmap)
    {
        char matLeaf[64] = "";
        SemanticCapture::GetLeafClassName(lightingMat, matLeaf, sizeof(matLeaf));
        auto* glowMat = static_cast<BSLightingShaderMaterialGlowmap*>(lightingMat);
        // Authored glow slot only (2026-09-26 Diamond City lavender): a BGSM
        // with the Glowmap flag but no glow texture (vanilla
        // DiamondSigns03/04AlphaFlatGlow and similar) has an engine default
        // bound in the slot, not a .dds path, and a normal map in the glow slot
        // is a mis-authoring. Whenever the emit gate above lets them through
        // (GlowMapEngineEmit=0) they drew as flat lavender self-lit panels.
        // An emit colour, if any, still emits through step 2 below.
        bool glowAuthored = false;
        if (std::strcmp(matLeaf, "BSLightingShaderMaterialGlowmap") == 0 &&
            glowMat->spGlowMapTexture) {
            const char* gn = glowMat->spGlowMapTexture->name.c_str();
            auto hasCI = [gn](const char* needle) {
                for (const char* h = gn; *h; ++h) {
                    size_t i = 0;
                    while (needle[i] && h[i] &&
                           (char)std::tolower((unsigned char)h[i]) == needle[i]) ++i;
                    if (!needle[i]) return true;
                }
                return false;
            };
            glowAuthored = gn && *gn && hasCI(".dds") && !hasCI("defaulttexture") &&
                           !hasCI("_n.dds") && !hasCI("flatflat");
            static std::atomic<int> sGlowSkipLogs{0};
            if (!glowAuthored && sGlowSkipLogs.fetch_add(1, std::memory_order_relaxed) < 16) {
                const char* sn = shape->m_name.c_str();
                _MESSAGE("FO4RemixPlugin: [Emissive] glow slot not authored, not emitted: shape=\"%s\" glow=\"%s\"",
                         sn ? sn : "", gn ? gn : "");
            }
        }
        if (glowAuthored) {
            outTexHash = ExtractMaterialTexture(glowMat->spGlowMapTexture, "emissive", device, newTextures,
                                                TexturePostProcess::None,
                                                /*minRoughness=*/0, /*albedoLumFloor=*/0,
                                                /*tintRGB=*/glowTint,
                                                /*paletteLut=*/nullptr, /*paletteRowV=*/0.0f,
                                                outPending, supplyPixels);
        }
    }

    // 2. Emissive color/scale from BSLightingShaderProperty
    if (g_config.emissiveColorEnabled) {
        NiProperty* prop = shape->shaderProperty;
        if (prop) {
            BSShaderProperty* shaderProp = static_cast<BSShaderProperty*>(prop);
            // Check EmitColor flag
            if (shaderProp->flags & BSShaderProperty::kShaderFlags_EmitColor) {
                BSLightingShaderProperty* lightingProp = static_cast<BSLightingShaderProperty*>(shaderProp);
                if (lightingProp->pEmissiveColor) {
                    outR = lightingProp->pEmissiveColor->r;
                    outG = lightingProp->pEmissiveColor->g;
                    outB = lightingProp->pEmissiveColor->b;
                }
                outIntensity = lightingProp->fEmitColorScale;
            }
        }
    }
    // A glow texture carries the colour (glowTint is in it); its strength is the engine's.
    if (outTexHash != 0 && glowIntensityOverride >= 0.0f) {
        outIntensity = glowIntensityOverride;
    }

    if (g_config.logEmissive && (outTexHash != 0 || outIntensity > 0.0f)) {
        const char* shapeName = shape->m_name.c_str();
        _MESSAGE("FO4RemixPlugin: [EMISSIVE] Shape \"%s\" glowTex=0x%016llX color=(%.3f,%.3f,%.3f) scale=%.3f",
                 shapeName ? shapeName : "<null>",
                 (unsigned long long)outTexHash, outR, outG, outB, outIntensity);
    }
}

// ---------------------------------------------------------------------------
// Mesh parse, split for the async pipeline (2026-07-21).
//
// SnapshotShapeGeometry: GAME THREAD ONLY. Runs every live-memory gate the
// old single-pass parse ran (effect shader, renderer data, stride) and then
// memcpy's the raw VB/IB (and dynamicVertices) bytes into plugin-owned
// storage. Bounded work -- the per-vertex decode does NOT happen here.
// Callers run it under the resolver's SEH frame; nothing here follows a
// pointer the gates didn't validate first.
//
// ParseSnapshotGeometry: ANY THREAD. Pure function of the snapshot -- the
// per-vertex decode, skinning attributes, NaN/index validation, winding
// flip. Touches no engine memory and no game-thread caches.
//
// BsExtraction::ParseShapeGeometry keeps the old synchronous contract as
// snapshot+decode back-to-back (water resolver, AsyncMeshParse=0 fallback).
// ---------------------------------------------------------------------------
struct GeometrySnapshot {
    std::vector<uint8_t> vb;      // numVertices * vertexSize bytes
    std::vector<uint8_t> ib;      // numTriangles * 3 uint16 indices
    std::vector<uint8_t> dynVb;   // dynamicVertices copy (dynamic shapes only)
    uint64_t vertexDesc    = 0;
    uint16_t vertexSize    = 0;
    uint16_t dynVertexSize = 0;
    uint32_t numVertices   = 0;
    uint32_t numTriangles  = 0;
    // RTTI-subclass flag (attrShift keys off the CLASS) vs "has dynamic
    // data" (position source keys off the DATA) -- distinct on a
    // BSDynamicTriShape with null dynamicVertices, same as the live parse.
    bool     isDynShapeClass = false;
    // BSMultiStreamInstanceTriShape (engine grass): nibble 1 of the vertex
    // descriptor is the instance-stream stride, so attribute offsets are
    // absolute ([Grass] ExpandInstances).
    bool     isMultiStream = false;
    bool     isDynamic     = false;
    bool     applyVertexColors = true;
    bool     parseSkinning     = false;
    char     name[96]      = "";  // rejection-log identity (copied, not live)
    // Engine index-buffer identity for the occlusion signal (2026-07-21):
    // the D3D11 IB pointer + byte offset the engine binds when it draws this
    // shape. DrawCapture keys its per-frame visibility set on the same pair.
    uint64_t engineIbPtr    = 0;
    uint32_t engineIbOffset = 0;
    uint64_t skinGeometrySig = 0;  // SkinGeometrySignature before the copy
};

uint64_t BsExtraction::SkinGeometrySignature(const BSTriShape* shape) {
    constexpr uint32_t kSamples = 64;
    __try {
        if (!shape || !(shape->vertexDesc & BSGeometry::kFlag_Skinned)) return 0;
        BSTriShape* s = const_cast<BSTriShape*>(shape);
        // A face: its positions are elsewhere and move all the time.
        if (s->GetAsBSDynamicTriShape()) return 0;
        const auto* data = static_cast<const BSGraphics::TriShape*>(s->pRendererData);
        if (!data || !data->pVB || !data->pVB->pData) return 0;
        const uint8_t* vertices = static_cast<const uint8_t*>(data->pVB->pData);
        const uint32_t count = shape->numVertices;
        const uint32_t stride = s->GetVertexSize();
        if (count == 0 || stride < 8) return 0;
        uint64_t h = 0xCBF29CE484222325ULL;
        auto fold = [&h](uint64_t v) { h = (h ^ v) * 0x100000001B3ULL; h ^= h >> 32; };
        fold(reinterpret_cast<uintptr_t>(data));
        fold(reinterpret_cast<uintptr_t>(vertices));
        fold(((uint64_t)shape->numTriangles << 32) | count);
        // A position fills the first 8 bytes of a vertex or more (four halves, or floats).
        const uint32_t n = (std::min)(kSamples, count);
        for (uint32_t i = 0; i < n; ++i) {
            const size_t v = (size_t)((uint64_t)i * count / n);
            fold(*reinterpret_cast<const uint64_t*>(vertices + v * stride));
        }
        return h ? h : 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

static bool SnapshotShapeGeometry(BSTriShape* shape, GeometrySnapshot& snap,
                                  bool logRejections,
                                  bool applyVertexColors, bool parseSkinning,
                                  bool anyShader = false)
{
    if (!shape)
        return false;

    // Capped bail logging (2026-07-08 missing-heads investigation): 85
    // drawables sat permanently at parseFailed with no evidence trail
    // because every early-out here was silent. Skinned-shape bails always
    // log; the effect-shader gate additionally requires the skinned flag so
    // routine particle/effect rejects don't burn the cap.
    auto logParseBail = [&](const char* reason) {
        if (!logRejections) return;
        static std::atomic<int> s_bails{0};
        if (s_bails.fetch_add(1, std::memory_order_relaxed) < 20) {
            _MESSAGE("FO4RemixPlugin: [ParseBail] shape \"%s\" %s (dyn=%d skinned=%d desc=%016llX nV=%u nT=%u)",
                     shape->m_name.c_str() ? shape->m_name.c_str() : "",
                     reason,
                     shape->GetAsBSDynamicTriShape() ? 1 : 0,
                     (shape->vertexDesc & BSGeometry::kFlag_Skinned) ? 1 : 0,
                     (unsigned long long)shape->vertexDesc,
                     (unsigned)shape->numVertices, (unsigned)shape->numTriangles);
        }
    };
    const bool descSkinned = (shape->vertexDesc & BSGeometry::kFlag_Skinned) != 0;
    snap.skinGeometrySig = BsExtraction::SkinGeometrySignature(shape);

    if (shape->numVertices == 0 || shape->numTriangles == 0) {
        if (descSkinned) logParseBail("zero verts/tris");
        return false;
    }

    // Skip effect shaders — not real geometry. Per F4SE NiMaterials.h:32,
    // GetFeature() returns 2 for lighting and 1 for effect; water returns
    // a different value. The original "!= 2" check over-rejected water as
    // a side effect of being written when only lighting was hooked.
    // anyShader: the caller wants the shape's geometry whatever it draws with.
    if (!anyShader) {
        NiProperty* prop = shape->shaderProperty;
        if (prop) {
            BSShaderProperty* sp = static_cast<BSShaderProperty*>(prop);
            BSShaderMaterial* mat = sp->shaderMaterial;
            // [Emissive] EffectEmitters: effect-shader light sources reach
            // here only through the effect hook, already classified.
            if (!mat || (mat->GetFeature() == 1 && !g_config.effectEmitters)) {
                if (descSkinned)
                    logParseBail(!mat ? "null shader material" : "effect-shader feature");
                return false;
            }
        }
    }

    // Renderer data -> vertex/index buffers (bails log via logParseBail).
    auto* gfxData = static_cast<BSGraphics::TriShape*>(shape->pRendererData);
    if (!gfxData || !gfxData->pVB || !gfxData->pIB) {
        logParseBail(!gfxData ? "null pRendererData"
                              : (!gfxData->pVB ? "null pVB" : "null pIB"));
        return false;
    }

    uint8_t* vbData = static_cast<uint8_t*>(gfxData->pVB->pData);
    uint8_t* ibData = static_cast<uint8_t*>(gfxData->pIB->pData);
    if (!vbData || !ibData) {
        logParseBail(!vbData ? "null pVB->pData" : "null pIB->pData");
        return false;
    }

    // Occlusion key source (2026-07-21): the D3D11 index buffer this shape
    // draws from, plus its byte offset within that (pooled) buffer. The
    // engine binds exactly this pair via IASetIndexBuffer; DrawCapture's
    // draw-side stamp reads the same pair, so a submitted drawable can be
    // matched against "did the engine draw this geometry this frame".
    snap.engineIbPtr    = reinterpret_cast<uint64_t>(gfxData->pIB->pBuffer);
    snap.engineIbOffset = gfxData->pIB->DataOffset;

    uint64_t desc = shape->vertexDesc;
    uint16_t vertexSize = shape->GetVertexSize();
    if (vertexSize == 0) {
        logParseBail("vertexSize 0");
        return false;
    }

    BSDynamicTriShape* dynShape = shape->GetAsBSDynamicTriShape();

    // The positions of a dynamic shape are in a buffer of its own. Only the class says so: the
    // vertex layout's bit for it is set on ordinary shapes too, which have other things there.
    uint8_t* dynVerts = nullptr;
    uint16_t dynVertexSize = 0;
    LiveBuffer moving;
    if (dynShape && FindLiveBuffer(dynShape, &moving) && moving.at) {
        dynVerts = static_cast<uint8_t*>(const_cast<void*>(moving.at));
        const uint32_t each = moving.Usable() && moving.count == shape->numVertices ? moving.bytes / moving.count : 0;
        dynVertexSize = each != 0 && each <= 0xFFFF ? static_cast<uint16_t>(each) : dynShape->GetDynamicVertexSize();
    }

    // Everything below is bounded copies into plugin-owned storage; the
    // per-vertex decode happens in ParseSnapshotGeometry (any thread).
    const char* nm = shape->m_name.c_str();
    if (nm) {
        std::strncpy(snap.name, nm, sizeof(snap.name) - 1);
        snap.name[sizeof(snap.name) - 1] = '\0';
    }
    snap.vertexDesc        = desc;
    snap.vertexSize        = vertexSize;
    snap.numVertices       = shape->numVertices;
    snap.numTriangles      = shape->numTriangles;
    snap.isDynShapeClass   = dynShape != nullptr;
    snap.isMultiStream     = g_config.grassInstances &&
                             BsExtraction::IsMultiStreamInstanceShape(shape);
    snap.applyVertexColors = applyVertexColors;
    snap.parseSkinning     = parseSkinning;
    snap.vb.assign(vbData, vbData + (size_t)snap.numVertices * vertexSize);
    snap.ib.assign(ibData, ibData + (size_t)snap.numTriangles * 3u * 2u);
    if (dynVerts && dynVertexSize != 0) {
        snap.isDynamic     = true;
        snap.dynVertexSize = dynVertexSize;
        snap.dynVb.assign(dynVerts,
                          dynVerts + (size_t)snap.numVertices * dynVertexSize);
    }
    return true;
}

// Decode a snapshot into ParsedGeometry. Pure function of `snap` -- safe on
// the mesh worker pool. Consumes the snapshot: the VB copy moves into
// out.vbBytes so downstream readers (palette histogram, detail diagnostics)
// get a copy coherent with the parsed vertices.
static bool ParseSnapshotGeometry(GeometrySnapshot&& snap, ParsedGeometry& out,
                                  bool logRejections)
{
    const uint64_t desc        = snap.vertexDesc;
    const uint16_t vertexSize  = snap.vertexSize;
    const uint32_t numVertices = snap.numVertices;
    uint8_t* vbData = snap.vb.data();

    // Carry the occlusion key through (pure copy, no engine access).
    out.engineIbPtr    = snap.engineIbPtr;
    out.engineIbOffset = snap.engineIbOffset;
    out.skinGeometrySig = snap.skinGeometrySig;

    bool hasUVs     = (desc & BSGeometry::kFlag_UVs) != 0;
    bool hasNormals = (desc & BSGeometry::kFlag_Normals) != 0;
    bool hasColors  = (desc & BSGeometry::kFlag_VertexColors) != 0;

    // Attribute offsets are ABSOLUTE dword offsets within the static vertex
    // record -- including on real dynamic shapes. The engine's facegen
    // conversion (BSTriShape::CreateDynamicTriShape, VA 0x141831770,
    // verified 2026-07-08, the research notes) strips
    // the half4 position from the static record (n0 -= 2: head stride
    // 32 -> 24) and REBASES every attribute nibble by -2 dwords (UV 8 -> 0,
    // normal 12 -> 4, skin 20 -> 12), so post-conversion nibbles are already
    // record-relative. Adding the dynamic-vertex size n1 (:= 3, float3
    // positions in dynamicVertices) shifted every attribute read 12 bytes
    // high on heads: UVs/normals decoded garbage and oSkin (24+12) failed
    // the stride-24 fit gate, whose caller silently dropped every FaceGen
    // head ("missing heads", 2026-07-08). Non-dynamic shapes keep the n1
    // term: it is 0 on every well-formed static desc (F4SE: "szVertex: 0
    // when not dynamic"), which makes the formulas identical there, and the
    // PR#1 population of non-dynamic shapes carrying a junk n1 nibble keeps
    // its long-verified behavior.
    uint32_t szVertex = (desc >> 4) & 0xF;
    // Engine grass (BSMultiStreamInstanceTriShape): n1 is the instance-stream
    // stride (DrawInstanced binds (desc >> 2) & 0x3C as stream 1's stride),
    // not a vertex-record field -- adding it pushed the UV/normal/colour
    // reads 32 bytes past a ~20-byte grass vertex, so every grass mesh went
    // to Remix with UV (0,0) and a flat normal ([Grass] ExpandInstances).
    const uint32_t attrShift = (snap.isDynShapeClass || snap.isMultiStream) ? 0 : szVertex;
    uint32_t oUV     = (attrShift + ((desc >>  8) & 0xF)) * 4;
    uint32_t oNormal = (attrShift + ((desc >> 16) & 0xF)) * 4;
    uint32_t oColor  = (attrShift + ((desc >> 24) & 0xF)) * 4;

    bool posHalfFloat = !(desc & BSGeometry::kFlag_FullPrecision);

    uint8_t* posData = vbData;
    uint32_t posStride = vertexSize;
    const bool isDynamic = snap.isDynamic;
    if (isDynamic) {
        posData = snap.dynVb.data();
        posStride = snap.dynVertexSize;
    }

    // Parse vertices
    out.vertices.resize(numVertices);

    for (uint32_t i = 0; i < numVertices; i++) {
        uint8_t* v = vbData + i * vertexSize;
        remixapi_HardcodedVertex& out_v = out.vertices[i];
        memset(&out_v, 0, sizeof(out_v));

        // Position. Dynamic shapes read from dynamicVertices whose element
        // size is GetDynamicVertexSize() = szVertex nibble * 4. FaceGen
        // conversion authors n1=3: a 12-byte element that is HALF4 position
        // (x, y, z, bitangentX) in the first 8 bytes plus a 4-byte tail
        // (zeros/flags) -- NOT float3, despite the FullPrecision flag the
        // conversion sets. Proven byte-exact on 2026-07-08 run 3: the live
        // buffer of MaleMouthHumanoidDefault decodes as halfs to the
        // authored NIF half4 positions INCLUDING exact bitangent-X matches
        // (0.4834/0.4331/0.3613); read as float3 the same bytes produced
        // the giant "sail" vertices (half pairs reinterpreted as float32
        // reach 1e3..1e38). Only a 16-byte dynamic element (none observed;
        // defensive) takes the float path.
        uint8_t* pv = posData + (uint32_t)i * posStride;
        const bool posIsHalf = isDynamic ? (posStride <= 12) : posHalfFloat;
        if (posIsHalf) {
            uint16_t* pos = reinterpret_cast<uint16_t*>(pv);
            out_v.position[0] = HalfToFloat(pos[0]);
            out_v.position[1] = HalfToFloat(pos[1]);
            out_v.position[2] = HalfToFloat(pos[2]);
        } else {
            float* pos = reinterpret_cast<float*>(pv);
            out_v.position[0] = pos[0];
            out_v.position[1] = pos[1];
            out_v.position[2] = pos[2];
        }

        // UVs
        if (hasUVs && oUV + 4 <= vertexSize) {
            uint16_t* uv = reinterpret_cast<uint16_t*>(v + oUV);
            out_v.texcoord[0] = HalfToFloat(uv[0]);
            out_v.texcoord[1] = HalfToFloat(uv[1]);
        }

        // Normals
        if (hasNormals && oNormal + 4 <= vertexSize) {
            uint8_t* n = v + oNormal;
            out_v.normal[0] = UnpackByte(n[0]);
            out_v.normal[1] = UnpackByte(n[1]);
            out_v.normal[2] = UnpackByte(n[2]);
        } else {
            out_v.normal[0] = 0.0f;
            out_v.normal[1] = 0.0f;
            out_v.normal[2] = 1.0f;
        }

        // Color. Gated on the shader property's SLSF2_Vertex_Colors flag
        // (threaded in by the caller): FO4 meshes often carry a painted
        // color stream the vanilla shader ignores unless the flag is set.
        // The stream is R,G,B,A bytes; the runtime reads the packed dword
        // as B8G8R8A8 (red from bits 16-23), so swap R and B.
        if (snap.applyVertexColors && hasColors && oColor + 4 <= vertexSize) {
            uint32_t rgba;
            memcpy(&rgba, v + oColor, 4);
            out_v.color = (rgba & 0xFF00FF00u) | ((rgba & 0xFFu) << 16) |
                          ((rgba >> 16) & 0xFFu);
        } else {
            out_v.color = 0xFFFFFFFF;
        }
    }

    // Skinning attributes. Nibble 7 of the vertexDesc is the skinning-data
    // offset (F4SE VertexDesc bitfield; same szVertex-relative convention as
    // the UV/normal/color nibbles above). Layout at that offset, RenderDoc-
    // confirmed: 4x float16 blend weights then 4x uint8 bone indices. The
    // engine's vertex shader consumes weights .xyz and reconstructs the 4th
    // as 1-(x+y+z); replicate that (the 4th stored half is not trusted).
    out.hasSkinning = false;
    if (snap.parseSkinning && (desc & BSGeometry::kFlag_Skinned)) {
        // attrShift, not szVertex: on converted facegen heads the skin
        // nibble is already rebased (3 -> byte 12 of the 24-byte record).
        const uint32_t oSkin = (attrShift + (uint32_t)((desc >> 28) & 0xF)) * 4;
        if (oSkin + 12 <= vertexSize) {
            out.blendWeights.resize((size_t)numVertices * 4);
            out.blendIndices.resize((size_t)numVertices * 4);
            for (uint32_t i = 0; i < numVertices; i++) {
                const uint8_t* v = vbData + i * vertexSize;
                const uint16_t* wRaw = reinterpret_cast<const uint16_t*>(v + oSkin);
                float w0 = HalfToFloat(wRaw[0]);
                float w1 = HalfToFloat(wRaw[1]);
                float w2 = HalfToFloat(wRaw[2]);
                // Defensive: NaN/garbage halves become rigid bind to bone 0.
                if (!(w0 >= 0.0f && w0 <= 1.0f)) w0 = 0.0f;
                if (!(w1 >= 0.0f && w1 <= 1.0f)) w1 = 0.0f;
                if (!(w2 >= 0.0f && w2 <= 1.0f)) w2 = 0.0f;
                // The runtime's skinning shader derives the 4th weight as
                // 1-(w0+w1+w2) and SKIPS it when negative (skinning.h:103)
                // -- a triple sum above 1 therefore skins with effective
                // weight sum > 1 and the vertex overshoots along its world
                // position vector (world-fixed spike direction). Renormalize
                // the triple when it exceeds 1; no-op for well-formed data.
                const float triple = w0 + w1 + w2;
                if (triple > 1.0f) {
                    const float inv = 1.0f / triple;
                    w0 *= inv; w1 *= inv; w2 *= inv;
                }
                float w3 = 1.0f - (w0 + w1 + w2);
                if (w3 < 0.0f) w3 = 0.0f;
                const uint8_t* bi = v + oSkin + 8;
                float* wOut = &out.blendWeights[(size_t)i * 4];
                uint32_t* iOut = &out.blendIndices[(size_t)i * 4];
                wOut[0] = w0; wOut[1] = w1; wOut[2] = w2; wOut[3] = w3;
                iOut[0] = bi[0]; iOut[1] = bi[1]; iOut[2] = bi[2]; iOut[3] = bi[3];
                if (w0 + w1 + w2 + w3 <= 0.0f) {
                    wOut[0] = 1.0f;  // degenerate row: rigid to its first bone
                }
            }
            out.hasSkinning = true;
        } else if (logRejections) {
            _MESSAGE("FO4RemixPlugin: [Skinning] shape \"%s\" skinned desc=%016llX but "
                     "oSkin=%u+12 > stride=%u -- skinning attributes skipped",
                     snap.name, (unsigned long long)desc, oSkin, vertexSize);
        }
    }

    const char* shapeName = snap.name;

    // Index conversion (uint16 -> uint32), with per-triangle winding flip.
    //
    // Winding flip: BuildRemixTransform swaps Bethesda's X/Y axes, which is a
    // reflection (determinant -1). A mirroring transform inverts triangle
    // winding, so the game's front faces arrive at Remix as back faces. That
    // was invisible while every instance was submitted doubleSided=1; with
    // backface culling honored (2026-07-02 two-sided fix), the mirrored
    // winding culled the VISIBLE side of every single-sided mesh (hollow
    // terrain shells). Swapping the 2nd/3rd index of each triangle restores
    // the authored facing under the mirrored transform, and also makes
    // geometric normals (derived from winding) agree with the vertex normals.
    uint32_t indexCount = snap.numTriangles * 3;
    const uint16_t* indices16 = reinterpret_cast<const uint16_t*>(snap.ib.data());
    out.indices.resize(indexCount);
    for (uint32_t i = 0; i < indexCount; i++) {
        uint32_t idx = indices16[i];
        if (idx >= numVertices) {
            if (logRejections)
                _MESSAGE("FO4RemixPlugin: Rejecting mesh \"%s\" - index[%u]=%u >= numVertices=%u",
                         shapeName, i, idx, numVertices);
            return false;
        }
        // Destination slot swaps indices 1<->2 within each triangle.
        const uint32_t tri = i / 3;
        const uint32_t corner = i % 3;
        const uint32_t dst = tri * 3 + (corner == 0 ? 0 : (corner == 1 ? 2 : 1));
        out.indices[dst] = idx;
    }

    // Padding vertices. Some shapes carry a triangle count padded to a
    // multiple of 32 with degenerate (N,N,N) triangles on an extra last
    // vertex the engine never writes: its bytes are whatever the pooled
    // vertex buffer held there (typically a neighbouring mesh's vertex), so
    // position, normal, UV, colour and alpha differ between sessions and the
    // mesh hash with them (2026-09-24 capture diff: 35 alpha-tested two-sided
    // meshes, 7..318 verts, 32..512 tris, differing ONLY in their last vertex,
    // referenced only by (N,N,N) triangles). Such a vertex draws nothing;
    // give it deterministic contents (vertex 0's position, neutral
    // attributes) and zero its record so everything downstream -- the mesh
    // hash, bounds, the kept VB copy -- is stable. Counts are unchanged.
    if (numVertices > 1 && indexCount >= 3) {
        std::vector<uint8_t> used(numVertices, 0);   // 1 = in a real triangle
        std::vector<uint8_t> inDegen(numVertices, 0);
        for (uint32_t t = 0; t + 2 < indexCount; t += 3) {
            const uint32_t a = out.indices[t], b = out.indices[t + 1], c = out.indices[t + 2];
            if (a != b && b != c && a != c) {
                used[a] = used[b] = used[c] = 1;
            } else {
                inDegen[a] = inDegen[b] = inDegen[c] = 1;
            }
        }
        uint32_t firstUsed = 0;
        while (firstUsed < numVertices && !used[firstUsed]) ++firstUsed;
        uint32_t sanitized = 0;
        for (uint32_t i = 0; i < numVertices && firstUsed < numVertices; ++i) {
            if (used[i] || !inDegen[i]) continue;
            remixapi_HardcodedVertex& v = out.vertices[i];
            const remixapi_HardcodedVertex& v0 = out.vertices[firstUsed];
            float p[3] = { v0.position[0], v0.position[1], v0.position[2] };
            std::memset(&v, 0, sizeof(v));
            v.position[0] = p[0]; v.position[1] = p[1]; v.position[2] = p[2];
            v.normal[2] = 1.0f;
            v.color = 0xFFFFFFFF;
            std::memset(vbData + (size_t)i * vertexSize, 0, vertexSize);
            if (out.hasSkinning && out.blendWeights.size() >= ((size_t)i + 1) * 4) {
                // Same bones as the vertex whose position it takes, so the
                // skinned padding vertex stays on the mesh.
                std::memcpy(&out.blendWeights[(size_t)i * 4],
                            &out.blendWeights[(size_t)firstUsed * 4], 4 * sizeof(float));
                std::memcpy(&out.blendIndices[(size_t)i * 4],
                            &out.blendIndices[(size_t)firstUsed * 4], 4 * sizeof(uint32_t));
            }
            ++sanitized;
        }
        if (sanitized != 0 && logRejections) {
            static std::atomic<int> s_padLogs{0};
            if (s_padLogs.fetch_add(1, std::memory_order_relaxed) < 24) {
                _MESSAGE("FO4RemixPlugin: [ParsePad] shape \"%s\" desc=%016llX nV=%u nT=%u: %u "
                         "vertex(es) used only by degenerate padding triangles reset "
                         "(uninitialized engine bytes made the mesh hash vary per session)",
                         snap.name, (unsigned long long)desc, numVertices, snap.numTriangles,
                         sanitized);
            }
        }
    }

    // Validate vertex positions (after the padding reset above: a padding
    // vertex's stray bytes can decode to NaN/Inf and used to reject the
    // whole mesh in some sessions).
    for (uint32_t i = 0; i < numVertices; i++) {
        const auto& pos = out.vertices[i].position;
        for (int j = 0; j < 3; j++) {
            if (std::isnan(pos[j]) || std::isinf(pos[j])) {
                if (logRejections)
                    _MESSAGE("FO4RemixPlugin: Rejecting mesh \"%s\" - vertex %u has NaN/Inf position",
                             shapeName ? shapeName : "<null>", i);
                return false;
            }
        }
    }

    out.vertexDesc = desc;
    out.vertexSize = vertexSize;
    out.vbCount    = numVertices;
    out.isDynamic  = isDynamic;

    // v-next mesh path ([Performance] VNextMeshes): keep the records with
    // their layout when the runtime's GPU decode reproduces the decode above.
    // That needs positions in the record (not dynamicVertices, not the
    // rebased facegen layout), texture coordinates and normals inside the
    // record (the parser's defaults for missing ones have no buffer form),
    // and no skinning (skinned meshes keep the CreateMesh path). The vertex
    // hash is what the submit compares to tell that nobody changed the
    // decoded vertices since.
    const bool posFits = (posHalfFloat ? 8u : 12u) <= vertexSize;
    const bool skinnedShape = snap.parseSkinning && (desc & BSGeometry::kFlag_Skinned) != 0;
    if (RemixAPI::UseVNextMeshes() && !isDynamic && !snap.isDynShapeClass && !skinnedShape &&
        posFits && (vertexSize % 4u) == 0 &&
        hasUVs && oUV + 4 <= vertexSize && hasNormals && oNormal + 4 <= vertexSize) {
        auto source = std::make_shared<EngineVertexSource>();
        source->vertexCount    = numVertices;
        source->stride         = vertexSize;
        source->positionFormat = posHalfFloat ? RemixAPI::VkValue::kR16G16B16A16Sfloat
                                              : RemixAPI::VkValue::kR32G32B32Sfloat;
        source->uvOffset       = oUV;
        source->normalOffset   = oNormal;
        source->colorOffset    = (snap.applyVertexColors && hasColors && oColor + 4 <= vertexSize)
                                     ? (int32_t)oColor : -1;
        {
            PerfLog::MeshGateScope gate;
            source->decodedHash = RemixRenderer::VertexContentHash(out.vertices);
        }
        source->bytes          = std::move(snap.vb);
        out.vbData             = const_cast<uint8_t*>(source->bytes.data());
        out.engineSource       = std::move(source);
    } else {
        out.vbBytes = std::move(snap.vb);
        out.vbData  = out.vbBytes.data();
    }

    return true;
}

// Parse vertices and indices from a BSTriShape. Returns false if the shape
// should be skipped (effect shader, missing data, NaN positions, bad indices).
// When logRejections is false, NaN/Inf and bad-index rejections are silent.
// Synchronous: snapshot + decode back-to-back on the calling (game) thread.
bool BsExtraction::ParseShapeGeometry(BSTriShape* shape, ParsedGeometry& out, bool logRejections,
                                      bool applyVertexColors, bool parseSkinning)
{
    GeometrySnapshot snap;
    if (!SnapshotShapeGeometry(shape, snap, logRejections,
                               applyVertexColors, parseSkinning)) {
        return false;
    }
    return ParseSnapshotGeometry(std::move(snap), out, logRejections);
}

bool BsExtraction::ParseScreenShapeGeometry(BSTriShape* shape, ParsedGeometry& out)
{
    GeometrySnapshot snap;
    if (!SnapshotShapeGeometry(shape, snap, false, false, false, true)) return false;
    return ParseSnapshotGeometry(std::move(snap), out, false);
}

// ---------------------------------------------------------------------------
// Mesh worker pool (2026-07-21). Shared by the async parse below and the
// merge-chunk bake in lighting_static. Same shape as the texture decode
// pool: lazy start, below-normal priority, cv-driven deque, drop-on-stop.
//
// Thread contract: jobs are opaque closures that must carry copies/moves of
// everything they touch -- NO engine pointers, no game-thread caches. Each
// feature owns its done-map + mutex; this pool only runs the closures.
// ---------------------------------------------------------------------------
static std::mutex                        g_meshWorkMutex;
static std::condition_variable           g_meshWorkCv;
static std::deque<std::function<void()>> g_meshWorkJobs;
// Never destroyed: the game ends its process with these threads still running, and
// destroying a running std::thread aborts the program.
static std::vector<std::thread>&         g_meshWorkWorkers = *new std::vector<std::thread>;
static bool                              g_meshWorkStop = false;  // guarded by g_meshWorkMutex
// Job-count bound: parse jobs own a VB+IB copy (<= ~2.5 MiB each), bake
// jobs own gathered chunk slices (a few MiB); 512 queued jobs is far past
// any real burst and bounds worst-case memory to a comfortable level.
static constexpr size_t kMaxMeshWorkJobs = 512;

static void MeshWorkWorkerMain()
{
    std::unique_lock<std::mutex> lk(g_meshWorkMutex);
    for (;;) {
        g_meshWorkCv.wait(lk, [] {
            return g_meshWorkStop || !g_meshWorkJobs.empty();
        });
        if (g_meshWorkStop) return;  // queued jobs dropped by design
        std::function<void()> job = std::move(g_meshWorkJobs.front());
        g_meshWorkJobs.pop_front();
        lk.unlock();
        // C++ fence, mirroring the texture workers: a bad_alloc/length_error
        // escaping a thread proc is std::terminate -> process fast-fail.
        // A caught failure just drops the job; the feature's inflight entry
        // is cleared by the closure's own catch or ages out via its sweep.
        try {
            job();
        } catch (const std::exception& e) {
            static std::atomic<int> sLogs{0};
            const int n = sLogs.fetch_add(1, std::memory_order_relaxed);
            if (n < 16) {
                _MESSAGE("FO4RemixPlugin: [MeshWork] job threw #%d what=%s -- dropped",
                         n, e.what());
            }
        } catch (...) {
            static std::atomic<int> sLogs{0};
            const int n = sLogs.fetch_add(1, std::memory_order_relaxed);
            if (n < 16) {
                _MESSAGE("FO4RemixPlugin: [MeshWork] job threw #%d (non-std) -- dropped", n);
            }
        }
        lk.lock();
    }
}

bool BsExtraction::MeshWorkQueueSaturated()
{
    std::lock_guard<std::mutex> lk(g_meshWorkMutex);
    return g_meshWorkStop || g_meshWorkJobs.size() >= kMaxMeshWorkJobs;
}

bool BsExtraction::EnqueueMeshWork(std::function<void()> job)
{
    std::lock_guard<std::mutex> lk(g_meshWorkMutex);
    if (g_meshWorkStop || g_meshWorkJobs.size() >= kMaxMeshWorkJobs) return false;
    g_meshWorkJobs.push_back(std::move(job));
    if (g_meshWorkWorkers.empty()) {
        // Two workers: parses are far lighter than BC7 decode and the point
        // is overlap with the game thread, not throughput scaling; one
        // worker could head-of-line-block a burst behind a monster merge
        // bake, two keeps small parses flowing past it.
        for (int i = 0; i < 2; ++i) {
            g_meshWorkWorkers.emplace_back([] {
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
                MeshWorkWorkerMain();
            });
        }
        _MESSAGE("FO4RemixPlugin: [MeshWork] started 2 mesh workers");
    }
    g_meshWorkCv.notify_one();
    return true;
}

void BsExtraction::StopMeshWorkers()
{
    {
        std::lock_guard<std::mutex> lk(g_meshWorkMutex);
        if (g_meshWorkWorkers.empty()) return;
        g_meshWorkStop = true;
    }
    g_meshWorkCv.notify_all();
    for (auto& t : g_meshWorkWorkers) {
        if (t.joinable()) t.join();
    }
    g_meshWorkWorkers.clear();
    _MESSAGE("FO4RemixPlugin: [MeshWork] mesh workers stopped");
}

// ---------------------------------------------------------------------------
// Async mesh parse front-end (2026-07-21). Keyed by the drawable's PassKey.
// Generation counter: PassKeys are pointer-derived and the destination
// world recycles those addresses, so results enqueued before a world swap
// must never be consumed after it (ResetMeshParseQueues bumps the gen; a
// worker publishing under a stale gen discards its result).
// ---------------------------------------------------------------------------
struct CompletedMeshParse {
    bool ok = false;
    ParsedGeometry parsed;
    uint64_t doneFrame = 0;   // for the orphan TTL sweep
};

static std::mutex g_meshParseMutex;
static std::unordered_map<uint64_t, CompletedMeshParse> g_meshParseDone;
static std::unordered_set<uint64_t> g_meshParseInflight;  // queued or decoding
static std::unordered_set<uint64_t> g_meshParseCancelled; // in flight, result dropped
static uint64_t g_meshParseGen = 0;    // guarded by g_meshParseMutex
constexpr uint64_t kMeshParseDoneTTLFrames = 600;

static void SweepMeshParseQueues()
{
    std::lock_guard<std::mutex> lk(g_meshParseMutex);
    const uint64_t now = Diagnostics::CurrentFrameIndex();
    for (auto it = g_meshParseDone.begin(); it != g_meshParseDone.end();) {
        if (now > it->second.doneFrame &&
            now - it->second.doneFrame > kMeshParseDoneTTLFrames) {
            it = g_meshParseDone.erase(it);
        } else {
            ++it;
        }
    }
}

BsExtraction::MeshParseStatus BsExtraction::ParseShapeGeometryAsync(
    BSTriShape* shape, uint64_t key, ParsedGeometry& out,
    bool logRejections, bool applyVertexColors, bool parseSkinning)
{
    // Rendezvous first: a finished decode is consumed exactly once.
    {
        std::lock_guard<std::mutex> lk(g_meshParseMutex);
        auto it = g_meshParseDone.find(key);
        if (it != g_meshParseDone.end()) {
            const bool ok = it->second.ok;
            if (ok) out = std::move(it->second.parsed);
            g_meshParseDone.erase(it);
            return ok ? MeshParseStatus::kReady : MeshParseStatus::kFailed;
        }
        if (g_meshParseInflight.count(key)) return MeshParseStatus::kPending;
    }

    // Don't pay the snapshot memcpy for a job that would only be dropped;
    // the caller keeps reporting pending and retries on its fast poll.
    if (MeshWorkQueueSaturated()) return MeshParseStatus::kPending;

    // Snapshot on this (game) thread under the caller's SEH frame. A gate
    // failure here is exactly the sync parse returning false.
    GeometrySnapshot snap;
    if (!SnapshotShapeGeometry(shape, snap, logRejections,
                               applyVertexColors, parseSkinning)) {
        return MeshParseStatus::kFailed;
    }

    uint64_t gen;
    {
        std::lock_guard<std::mutex> lk(g_meshParseMutex);
        gen = g_meshParseGen;
        g_meshParseInflight.insert(key);
    }
    // MSVC's std::function requires copyable closures; share the snapshot.
    auto snapHolder = std::make_shared<GeometrySnapshot>(std::move(snap));
    const bool queued = EnqueueMeshWork(
        [key, gen, snapHolder, logRejections] {
            ParsedGeometry parsed;
            const bool ok =
                ParseSnapshotGeometry(std::move(*snapHolder), parsed, logRejections);
            std::lock_guard<std::mutex> lk(g_meshParseMutex);
            g_meshParseInflight.erase(key);
            if (g_meshParseCancelled.erase(key) != 0) return;  // its entry was erased
            if (gen != g_meshParseGen) return;  // world swapped mid-decode
            CompletedMeshParse done;
            done.ok = ok;
            done.parsed = std::move(parsed);
            done.doneFrame = Diagnostics::CurrentFrameIndex();
            g_meshParseDone[key] = std::move(done);
        });
    if (!queued) {
        std::lock_guard<std::mutex> lk(g_meshParseMutex);
        g_meshParseInflight.erase(key);
    }
    return MeshParseStatus::kPending;
}

void BsExtraction::ForgetMeshParse(uint64_t key)
{
    std::lock_guard<std::mutex> lk(g_meshParseMutex);
    g_meshParseDone.erase(key);
    if (g_meshParseInflight.count(key) != 0) g_meshParseCancelled.insert(key);
}

void BsExtraction::ResetMeshParseQueues()
{
    std::lock_guard<std::mutex> lk(g_meshParseMutex);
    ++g_meshParseGen;
    g_meshParseDone.clear();
    g_meshParseCancelled.clear();
    // Inflight entries clear themselves as their jobs finish; their
    // publishes are discarded by the generation check.
}

// ---------------------------------------------------------------------------
// Extract alpha-test + alpha-blend state from the geometry's NiAlphaProperty
// ---------------------------------------------------------------------------
void BsExtraction::ExtractAlphaState(BSGeometry* geo, ExtractedMesh& mesh) {
    mesh.alphaTestEnabled = false;
    mesh.alphaTestType    = 7;   // Always (no test)
    mesh.alphaTestRef     = 128;
    mesh.alphaBlendEnabled    = false;
    mesh.srcColorBlendFactor  = 1;  // VK_BLEND_FACTOR_ONE
    mesh.dstColorBlendFactor  = 0;  // VK_BLEND_FACTOR_ZERO

    if (!geo) return;
    NiProperty* alphaPropRaw = geo->effectState;
    if (!alphaPropRaw) return;

    NiAlphaProperty* alphaProp = static_cast<NiAlphaProperty*>(alphaPropRaw);

    // Alpha test: bit 9 = enabled, bits 10-12 = function
    bool testEnabled = (alphaProp->alphaFlags >> 9) & 1;
    if (testEnabled) {
        int niTestFunc = (alphaProp->alphaFlags >> 10) & 7;
        // Bethesda quirk: many alpha-tested surfaces (rubble, roof debris,
        // postwar-house support posts) ship NiAlphaProperty with function=Always
        // despite needing real cutout. Vanilla DX11's shader appears to apply
        // a hardcoded discard against the threshold regardless of the function
        // field. Translating Always literally to VK_COMPARE_OP_ALWAYS makes
        // Remix's path tracer reject nothing -> surfaces render as solid
        // opaque rectangles. Override Always->Greater when the artist set a
        // meaningful reference value, matching what vanilla actually does.
        // Foliage and workshop supports already ship with function=Greater
        // and aren't affected.
        if (niTestFunc == 0 && alphaProp->alphaThreshold > 0) {
            niTestFunc = 4;  // NI Greater
        }
        // NI:  Always=0, Less=1, Equal=2, LessEq=3, Greater=4, NotEq=5, GreaterEq=6, Never=7
        // VK:  Never=0,  Less=1, Equal=2, LessEq=3, Greater=4, NotEq=5, GreaterEq=6, Always=7
        static const int niToVk[] = { 7, 1, 2, 3, 4, 5, 6, 0 };
        mesh.alphaTestEnabled = true;
        mesh.alphaTestType    = niToVk[niTestFunc];
        mesh.alphaTestRef     = alphaProp->alphaThreshold;
    }

    // Alpha blend: bit 0 = enabled, bits 1-4 = src factor, bits 5-8 = dst factor
    static const uint32_t niBlendToVk[] = {
        1,   //  0 kOne          -> VK_BLEND_FACTOR_ONE
        0,   //  1 kZero         -> VK_BLEND_FACTOR_ZERO
        2,   //  2 kSrcColor     -> VK_BLEND_FACTOR_SRC_COLOR
        3,   //  3 kInvSrcColor  -> VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR
        4,   //  4 kDestColor    -> VK_BLEND_FACTOR_DST_COLOR
        5,   //  5 kInvDestColor -> VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR
        6,   //  6 kSrcAlpha     -> VK_BLEND_FACTOR_SRC_ALPHA
        7,   //  7 kInvSrcAlpha  -> VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA
        8,   //  8 kDestAlpha    -> VK_BLEND_FACTOR_DST_ALPHA
        9,   //  9 kInvDestAlpha -> VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA
        14,  // 10 kSrcAlphaSat  -> VK_BLEND_FACTOR_SRC_ALPHA_SATURATE
    };

    const bool blendEnabled = alphaProp->alphaFlags & 1;
    if (blendEnabled) {
        const int niSrc = (alphaProp->alphaFlags >> 1) & 0xF;
        const int niDst = (alphaProp->alphaFlags >> 5) & 0xF;
        const uint32_t vkSrc = (niSrc < 11) ? niBlendToVk[niSrc] : 1;
        const uint32_t vkDst = (niDst < 11) ? niBlendToVk[niDst] : 0;
        mesh.alphaBlendEnabled    = true;
        mesh.srcColorBlendFactor  = vkSrc;
        mesh.dstColorBlendFactor  = vkDst;
    }
}

// ---------------------------------------------------------------------------
// Live render-target texture generation (see the isLiveRT block in
// ExtractMaterialTexture). Game thread only.
// ---------------------------------------------------------------------------
void BsExtraction::BumpLiveTextureGeneration()
{
    ++g_liveTexGeneration;
}

void BsExtraction::ResetLiveRTFlag()
{
    g_liveRTFlagSticky = false;
}

bool BsExtraction::LastExtractionSawLiveRT()
{
    return g_liveRTFlagSticky;
}

bool BsExtraction::IsLiveRTScreenSource(void* tex2d)
{
    return g_liveRTScreenSources.count(tex2d) != 0;
}

void BsExtraction::ClearLiveRTScreenSources()
{
    g_liveRTScreenSources.clear();
}

// ---------------------------------------------------------------------------
// Return the player's current parent cell pointer (0 if unavailable)
// ---------------------------------------------------------------------------
uintptr_t BsExtraction::GetPlayerCellPtr()
{
    uintptr_t* ppPlayer = reinterpret_cast<uintptr_t*>(s_g_player.GetPtr());
    if (!ppPlayer || !*ppPlayer) return 0;
    uintptr_t player = *ppPlayer;
    return *reinterpret_cast<uintptr_t*>(player + OFF_REFR_PARENT_CELL);
}

uintptr_t BsExtraction::GetPlayerWorldIdentity()
{
    const uintptr_t cell = GetPlayerCellPtr();
    if (!cell) return 0;
    const uint16_t cellFlags = *reinterpret_cast<const uint16_t*>(cell + OFF_CELL_FLAGS);
    if (cellFlags & CELL_FLAG_IS_INTERIOR) return cell;
    return *reinterpret_cast<const uintptr_t*>(cell + OFF_CELL_WORLD_SPACE);
}

int BsExtraction::GetPlayerCellShowsSky()
{
    const uintptr_t cell = GetPlayerCellPtr();
    if (!cell) return -1;
    const uint16_t cellFlags = *reinterpret_cast<const uint16_t*>(cell + OFF_CELL_FLAGS);
    constexpr uint16_t kShowSky = 0x80;  // the CELL record's DATA flags, kept as they are in the file
    return (cellFlags & kShowSky) ? 1 : 0;
}

int BsExtraction::GetPlayerInteriorState()
{
    const uintptr_t cell = GetPlayerCellPtr();
    if (!cell) return -1;
    const uint16_t cellFlags = *reinterpret_cast<const uint16_t*>(cell + OFF_CELL_FLAGS);
    return (cellFlags & CELL_FLAG_IS_INTERIOR) ? 1 : 0;
}

uintptr_t BsExtraction::GetPlayerRefPtr()
{
    uintptr_t* ppPlayer = reinterpret_cast<uintptr_t*>(s_g_player.GetPtr());
    return ppPlayer ? *ppPlayer : 0;
}

// ---------------------------------------------------------------------------
// Return PlayerCharacter::firstPersonSkeleton (0 if unavailable).
// ---------------------------------------------------------------------------
uintptr_t BsExtraction::GetPlayerFirstPersonRootPtr()
{
    uintptr_t* ppPlayer = reinterpret_cast<uintptr_t*>(s_g_player.GetPtr());
    if (!ppPlayer || !*ppPlayer) return 0;
    uintptr_t player = *ppPlayer;
    return *reinterpret_cast<uintptr_t*>(player + OFF_PLAYER_FP_SKELETON);
}

// ---------------------------------------------------------------------------
// Read the player's world position. Outputs unchanged (remain 0) if the
// player singleton is absent (e.g. main menu).
// ---------------------------------------------------------------------------
void BsExtraction::GetPlayerPosition(float& outX, float& outY, float& outZ)
{
    uintptr_t* ppPlayer = reinterpret_cast<uintptr_t*>(s_g_player.GetPtr());
    if (!ppPlayer || !*ppPlayer) return;
    uintptr_t player = *ppPlayer;
    const float* pos = reinterpret_cast<const float*>(player + OFF_REFR_POS);
    outX = pos[0];
    outY = pos[1];
    outZ = pos[2];
}

// ---------------------------------------------------------------------------
// Lightweight readiness check — is the player in a cell with loaded 3D?
// ---------------------------------------------------------------------------
bool BsExtraction::IsPlayerCellReady()
{
    uintptr_t* ppPlayer = reinterpret_cast<uintptr_t*>(s_g_player.GetPtr());
    if (!ppPlayer || !*ppPlayer)
        return false;
    uintptr_t player = *ppPlayer;

    // parentCell must exist
    uintptr_t cellPtr = *reinterpret_cast<uintptr_t*>(player + OFF_REFR_PARENT_CELL);
    if (!cellPtr)
        return false;

    // Cell must have objects
    struct SimpleArray {
        uintptr_t* entries;
        uint32_t capacity;
        uint32_t pad0C;
        uint32_t count;
    };
    auto& objectList = *reinterpret_cast<SimpleArray*>(cellPtr + OFF_CELL_OBJECT_LIST);
    if (!objectList.entries || objectList.count == 0)
        return false;

    // Player's own 3D must be loaded (strong signal that cell 3D is populated)
    uintptr_t loadedData = *reinterpret_cast<uintptr_t*>(player + OFF_REFR_LOADED_DATA);
    if (!loadedData)
        return false;
    NiNode* rootNode = *reinterpret_cast<NiNode**>(loadedData + OFF_LOADED_ROOT_NODE);
    if (!rootNode)
        return false;

    return true;
}

// ---------------------------------------------------------------------------
// Return all cells currently loaded by the engine (from DataHandler::cellList)
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// Read exterior grid cells from the TES singleton's GridCellArray.
//
// TES singleton (GameAddr::TESSingleton) has GridCellArray* at +0x18.
// GridCellArray has:
//   +0x10: int32 gridDimension  (= uGridsToLoad, typically 5)
//   +0x18: TESObjectCELL**      (flat dim*dim array of cell pointers)
//
// We iterate the flat array and collect cells that have loaded 3D.
// ---------------------------------------------------------------------------
static void CollectGridCells(
    std::vector<CellInfo>& result,
    std::unordered_set<uintptr_t>& seen)
{
    uintptr_t* ppTES = reinterpret_cast<uintptr_t*>(s_g_tes.GetPtr());
    if (!ppTES || !*ppTES) return;
    uintptr_t tes = *ppTES;

    uintptr_t gridPtr = *reinterpret_cast<uintptr_t*>(tes + OFF_TES_GRID_CELLS);
    if (!gridPtr) return;

    int32_t dim = *reinterpret_cast<int32_t*>(gridPtr + OFF_GRID_DIMENSION);
    if (dim <= 0 || dim > 11) return;  // sanity check (uGridsToLoad is 3-11)

    uintptr_t* cellArray = *reinterpret_cast<uintptr_t**>(gridPtr + OFF_GRID_CELL_ARRAY);
    if (!cellArray) return;

    int32_t total = dim * dim;
    for (int32_t i = 0; i < total; i++) {
        uintptr_t cellPtr = cellArray[i];
        if (!cellPtr) continue;
        if (seen.count(cellPtr)) continue;

        // Verify the cell has objects with loaded 3D
        struct SimpleArray {
            uintptr_t* entries;
            uint32_t capacity;
            uint32_t pad0C;
            uint32_t count;
        };
        auto& objectList = *reinterpret_cast<SimpleArray*>(cellPtr + OFF_CELL_OBJECT_LIST);
        if (!objectList.entries || objectList.count == 0) continue;

        bool hasLoaded3D = false;
        uint32_t limit = objectList.count < 32u ? objectList.count : 32u;
        for (uint32_t j = 0; j < limit; j++) {
            uintptr_t refrPtr = objectList.entries[j];
            if (!refrPtr) continue;
            uintptr_t ld = *reinterpret_cast<uintptr_t*>(refrPtr + OFF_REFR_LOADED_DATA);
            if (!ld) continue;
            NiNode* rn = *reinterpret_cast<NiNode**>(ld + OFF_LOADED_ROOT_NODE);
            if (rn) { hasLoaded3D = true; break; }
        }
        if (!hasLoaded3D) continue;

        uint32_t formID = *reinterpret_cast<uint32_t*>(cellPtr + OFF_FORM_ID);
        result.push_back({ cellPtr, formID });
        seen.insert(cellPtr);
    }
}

std::vector<CellInfo> BsExtraction::GetLoadedCells()
{
    std::vector<CellInfo> result;
    std::unordered_set<uintptr_t> seen;

    // Always include the player's parentCell — this is the one cell guaranteed
    // to have loaded 3D.
    uintptr_t* ppPlayer = reinterpret_cast<uintptr_t*>(s_g_player.GetPtr());
    if (!ppPlayer || !*ppPlayer) return result;
    uintptr_t player = *ppPlayer;

    uintptr_t playerCell = *reinterpret_cast<uintptr_t*>(player + OFF_REFR_PARENT_CELL);
    if (!playerCell) return result;

    uint32_t playerCellFormID = *reinterpret_cast<uint32_t*>(playerCell + OFF_FORM_ID);
    result.push_back({ playerCell, playerCellFormID });
    seen.insert(playerCell);

    // Check if the player is in an exterior worldspace
    uint16_t cellFlags = *reinterpret_cast<uint16_t*>(playerCell + OFF_CELL_FLAGS);
    bool isExterior = (cellFlags & CELL_FLAG_IS_INTERIOR) == 0;

    if (isExterior) {
        // Exterior: read the GridCellArray from the TES singleton.
        // DataHandler::cellList doesn't contain grid-loaded exterior cells.
        CollectGridCells(result, seen);
        return result;
    }

    // Interior: supplement with DataHandler::cellList for attached cells
    uintptr_t* ppDataHandler = reinterpret_cast<uintptr_t*>(s_g_dataHandler.GetPtr());
    if (!ppDataHandler || !*ppDataHandler) return result;
    uintptr_t dh = *ppDataHandler;

    // NiTArray<TESObjectCELL*> cellList at offset 0xF58
    uintptr_t cellListBase = dh + 0xF58;
    uintptr_t* cellData = *reinterpret_cast<uintptr_t**>(cellListBase + 0x08);
    uint16_t emptyRunStart = *reinterpret_cast<uint16_t*>(cellListBase + 0x12);

    if (!cellData || emptyRunStart == 0) return result;

    for (uint16_t i = 0; i < emptyRunStart; i++) {
        uintptr_t cellPtr = cellData[i];
        if (!cellPtr) continue;
        if (seen.count(cellPtr)) continue;

        struct SimpleArray {
            uintptr_t* entries;
            uint32_t capacity;
            uint32_t pad0C;
            uint32_t count;
        };
        auto& objectList = *reinterpret_cast<SimpleArray*>(cellPtr + OFF_CELL_OBJECT_LIST);
        if (!objectList.entries || objectList.count == 0) continue;

        bool hasLoaded3D = false;
        for (uint32_t j = 0; j < objectList.count; j++) {
            uintptr_t refrPtr = objectList.entries[j];
            if (!refrPtr) continue;
            uintptr_t ld = *reinterpret_cast<uintptr_t*>(refrPtr + OFF_REFR_LOADED_DATA);
            if (!ld) continue;
            NiNode* rn = *reinterpret_cast<NiNode**>(ld + OFF_LOADED_ROOT_NODE);
            if (rn) { hasLoaded3D = true; break; }
        }
        if (!hasLoaded3D) continue;

        uint32_t formID = *reinterpret_cast<uint32_t*>(cellPtr + OFF_FORM_ID);
        result.push_back({ cellPtr, formID });
        seen.insert(cellPtr);
    }

    return result;
}

// ---------------------------------------------------------------------------
// Clear the texture readback cache
// ---------------------------------------------------------------------------
void BsExtraction::ClearTextureCache()
{
    _MESSAGE("FO4RemixPlugin: ClearTextureCache - clearing %zu entries (%zu MiB)",
             g_textureCache.size(), g_textureCacheBytes / (1024u * 1024u));
    g_textureCache.clear();
    g_texResVariantIndex.clear();
    g_preparedImports.clear();
    g_textureCacheBytes = 0;
    g_texKnownBad.clear();
    StreamClear();
}

// ---------------------------------------------------------------------------
// Placed-light extraction (revived 2026-07-07; light audit 2026-09-24)
// ---------------------------------------------------------------------------
// Ported from the retired cell-pipeline light_extractor (deleted in phase 1B,
// recovered from 375ec3e~1). Runs on the game thread; raw reads of the cell's
// object list, matching this file's other cell walks.
//
// Light audit (2026-09-24, Fallout4.exe 1.11.191, static analysis + a parse of
// Fallout4.esm). The old extractor read only the LIGH base form, but nearly
// every placed light carries per-reference overrides that the engine applies:
//   - XRDS -> ExtraRadius (type 0x59, float at +0x18): a radius DELTA added
//     to the base radius. 42873 of 44425 vanilla light refs have one; the
//     effective radius spans ~85..520 (deciles) around a base that is 256 for
//     567 of 801 LIGH forms.
//   - XLIG -> ExtraLightData (type 0x91, 0x30 bytes, six floats at +0x18:
//     FOV delta, FADE delta, end-distance cap, shadow depth bias, near clip,
//     volumetric intensity). The engine's dimmer is base fade + fade delta:
//     TESObjectREFR::GetLightFade 0x140561700 -> 0x1402881E0 reads +0x1C of
//     the 0x91 entry; the generator 0x140454F84 stores it into NiLight+0x144.
//     Effective fades of vanilla refs run from 0.1 (7121 refs) to 15+, while
//     the base FNAM is 1.0 on 582 of 801 forms -- the plugin sent fade 1.0
//     for almost everything: bounce/fill lights (fade 0.1-0.4) came out
//     3-10x too bright, key lights (fade 4-15) 4-15x too dim.
// Light types (docs/LIGHTS.md). The LIGH generator (0x140454550) always
// builds a NiPointLight; it never makes a NiSpotLight. The DATA flags pick
// the BSLight that ShadowSceneNode::AddLight (0x1421B1650) makes for it:
// shape omni (no flag, 0x1000 shadow omni), hemi (0x800 shadow hemi) or spot
// (0x400 shadow spot, 0x4000 non-shadow spot). A spot's cone is
// cos(half-angle) at BSLight+0xA4, from the DATA FOV (full angle, degrees)
// plus the reference's XLIG FOV delta, with the half-angle clamped to
// 1..160 degrees. The deferred light shader (0x142241AE0) aims it along the
// NiLight's world rotation row 0, the light node's local +X axis. The
// reference's ExtraLight (type 0x29) holds the NiLight at +0x18 and the
// BSLight at +0x20.
//
// TESObjectLIGH (ctor 0x1404533F1): DATA at +0x148 (radius +0x4, colour +0x8,
// flags +0xC, falloff exponent +0x10, FOV +0x14), FNAM fade at +0x180, NAM0
// gobo texture path at +0x198. NiLight: diffuse +0x12C, dimmer +0x144 (ctor
// 0x1416D95B0).

static constexpr uintptr_t OFF_REFR_ROT_L       = Layout::TESObjectREFR::kRotation;   // Euler radians (3 floats)
static constexpr uintptr_t OFF_REFR_BASE_FORM_L = Layout::TESObjectREFR::kBaseForm;
static constexpr uintptr_t OFF_REFR_EXTRA_L     = Layout::TESObjectREFR::kExtraDataList;  // ExtraDataList*
static constexpr uintptr_t OFF_FORM_FLAGS_L     = Layout::TESForm::kFormFlags;
static constexpr uintptr_t OFF_FORM_TYPE_L      = Layout::TESForm::kFormType;
static constexpr uint8_t   FORM_TYPE_LIGH_L     = 34;
static constexpr uint32_t  FORM_FLAG_DELETED_L  = 0x20;
static constexpr uint32_t  FORM_FLAG_DISABLED_L = 0x800;

static constexpr uintptr_t OFF_LIGH_DATA_L    = Layout::TESObjectLIGH::kData;
static constexpr uintptr_t OFF_DATA_RADIUS_L  = Layout::TESObjectLIGH::Data::kRadius;
static constexpr uintptr_t OFF_DATA_COLOR_L   = Layout::TESObjectLIGH::Data::kColor;
static constexpr uintptr_t OFF_DATA_FLAGS_L   = Layout::TESObjectLIGH::Data::kFlags;
static constexpr uintptr_t OFF_DATA_FALLOFF_L = Layout::TESObjectLIGH::Data::kFalloff;
static constexpr uintptr_t OFF_DATA_FOV_L     = Layout::TESObjectLIGH::Data::kFov;
static constexpr uintptr_t OFF_LIGH_FADE_L    = Layout::TESObjectLIGH::kFade;

static constexpr uint32_t  LIGH_FLAG_OFF_BY_DEFAULT_L = Layout::TESObjectLIGH::Flags::kOffByDefault;
static constexpr uint32_t  LIGH_FLAG_SHADOW_SPOT_L    = Layout::TESObjectLIGH::Flags::kShadowSpot;
static constexpr uint32_t  LIGH_FLAG_SHADOW_HEMI_L    = Layout::TESObjectLIGH::Flags::kShadowHemi;
static constexpr uint32_t  LIGH_FLAG_SHADOW_OMNI_L    = Layout::TESObjectLIGH::Flags::kShadowOmni;
static constexpr uint32_t  LIGH_FLAG_NONSHADOW_SPOT_L = Layout::TESObjectLIGH::Flags::kNonShadowSpot;

static constexpr uint8_t   EXTRA_LIGHT_L      = 0x29;
static constexpr uint8_t   EXTRA_RADIUS_L     = 0x59;
static constexpr uint8_t   EXTRA_LIGHT_DATA_L = 0x91;

namespace {

struct LightRefExtras {
    bool      hasRadius    = false;
    float     radiusDelta  = 0.0f;
    bool      hasLightData = false;
    float     fovDelta     = 0.0f;
    float     fadeDelta    = 0.0f;
    uintptr_t niLight      = 0;   // ExtraLight's NiLight (0 = no 3D light)
    uintptr_t bsLight      = 0;   // ExtraLight's BSLight (0 = not registered with the renderer)
};

// [Lights] LinearColor: a light's colour as the engine lights with it. The
// light shaders' constant setup (Fallout4.exe 1.11.240 0x1421C01ED,
// 0x142217A66, 0x1422475D6, 0x1422499FF) takes each NiLight diffuse channel
// to the power 2.2 before it multiplies by the dimmer.
float LightColorLinear(float c) {
    return g_config.lightsLinearColor ? std::pow(c, 2.2f) : c;
}

struct LiveLightState {
    bool     valid   = false;
    float    dimmer  = 0.0f;
    float    diffuse[3] = {};
    uint64_t flags   = 0;     // NiAVObject::flags (+0x108), bit 0 = app-culled
    bool     hasDir  = false;
    float    dir[3]  = {};    // world rotation row 0, the spot axis (Beth space)
    bool     hasUp   = false;
    float    up[3]   = {};    // world rotation row 2, the top of a gobo image (Beth space)
    bool     hasPos  = false;
    float    pos[3]  = {};    // NiAVObject world translate (+0xA0), Beth space
    bool     chainCulled = false;  // the light or an ancestor node is app-culled
    float    radius  = 0.0f;  // NiLight radius (+0x138, x of the vec3)
    float    spotOuter = 0.0f;  // NiSpotLight +0x19C, raw NIF value (logged only)
    bool     hasParent = false;  // NiAVObject::m_parent (+0x28) set: attached to a scene graph
};

// What the renderer's BSLight says about a light: its shape (omni, hemi,
// area, spot), the spot cone and the gobo texture.
struct BSLightState {
    bool      valid    = false;
    uint32_t  shape    = 0;
    float     cosHalf  = 0.0f;  // spot only: cos(cone half-angle)
    uintptr_t gobo     = 0;     // NiTexture*, null when the light projects none
    char      cls[48]  = "";    // RTTI leaf class: BSLight, BSShadowFrustumLight, BSShadowParabolicLight
};

bool ReadBSLightFieldsGuarded(uintptr_t bsLight, BSLightState* out) {
    __try {
        out->shape   = *reinterpret_cast<const uint32_t*>(bsLight + Layout::BSLight::kShape);
        out->cosHalf = *reinterpret_cast<const float*>(bsLight + Layout::BSLight::kSpotCosHalf);
        out->gobo    = *reinterpret_cast<const uintptr_t*>(bsLight + Layout::BSLight::kGoboTexture);
        out->valid   = true;
        return true;
    } __except (1) {
        return false;
    }
}

BSLightState ReadBSLight(uintptr_t bsLight) {
    BSLightState st;
    if (!bsLight) return st;
    SemanticCapture::GetLeafClassName(reinterpret_cast<void*>(bsLight), st.cls, sizeof(st.cls));
    if (std::strncmp(st.cls, "BS", 2) != 0 || !std::strstr(st.cls, "Light")) return st;
    if (!ReadBSLightFieldsGuarded(bsLight, &st)) st = BSLightState{};
    return st;
}

const char* LightShapeName(uint32_t shape) {
    switch (shape) {
        case Layout::BSLight::kShapeOmni: return "omni";
        case Layout::BSLight::kShapeHemi: return "hemi";
        case Layout::BSLight::kShapeArea: return "area";
        case Layout::BSLight::kShapeSpot: return "spot";
        default: return "unknown";
    }
}

// Full cone angle in degrees from the BSLight's cos(half-angle), 0 when the
// value is not a cone. AddLight clamps the half-angle to 1..160 degrees.
float SpotFullAngleFromCos(float cosHalf) {
    if (!std::isfinite(cosHalf) || cosHalf >= 1.0f || cosHalf <= -1.0f) return 0.0f;
    const float half = std::acos(cosHalf) * 57.29578f;
    if (!(half >= 0.5f) || half > 160.5f) return 0.0f;
    return 2.0f * half;
}

// Full cone angle in degrees from the LIGH FOV (full angle, degrees), with the
// half-angle clamped to 1..160 degrees as AddLight does.
float SpotFullAngleFromFov(float fovDegrees) {
    if (!std::isfinite(fovDegrees) || !(fovDegrees > 0.0f)) return 0.0f;
    return std::clamp(fovDegrees, 2.0f, 320.0f);
}

// The local +X axis of a reference's rotation (Euler radians, Bethesda's
// clockwise angles applied as X, then Y, then Z). Used only when the light has
// no live node; the convention is the one the old +Y estimate used, not one
// read from the engine.
void RefEulerAxisX(const float rot[3], float out[3]) {
    const float sx = std::sin(rot[0]), cx = std::cos(rot[0]);
    const float sy = std::sin(rot[1]), cy = std::cos(rot[1]);
    const float sz = std::sin(rot[2]), cz = std::cos(rot[2]);
    out[0] = cy * cz;
    out[1] = sx * sy * cz - cx * sz;
    out[2] = sx * sz + cx * sy * cz;
}

// Copies a BSFixedString's text (the field at `at`) into out; empty on a
// fault, a wide string or no string.
void ReadFixedStringGuarded(uintptr_t at, char* out, size_t n) {
    namespace Fs = Layout::BSFixedString;
    out[0] = '\0';
    __try {
        uintptr_t entry = *reinterpret_cast<const uintptr_t*>(at);
        for (int hop = 0; hop < 4 && entry >= 0x10000; ++hop) {
            const uint32_t state = *reinterpret_cast<const uint32_t*>(entry + Fs::kEntryState);
            if (!(state & Fs::kStateExternal)) break;
            entry = *reinterpret_cast<const uintptr_t*>(entry + Fs::kEntryExternal);
        }
        if (entry < 0x10000) return;
        const uint32_t state = *reinterpret_cast<const uint32_t*>(entry + Fs::kEntryState);
        if (state & (Fs::kStateExternal | Fs::kStateWide)) return;
        const char* s = reinterpret_cast<const char*>(entry + Fs::kEntryChars);
        size_t i = 0;
        for (; i + 1 < n && s[i]; ++i) out[i] = s[i];
        out[i] = '\0';
    } __except (1) {
        out[0] = '\0';
    }
}

// Walk the reference's ExtraDataList (BaseExtraList head at +0x08; each
// BSExtraData: next +0x08, type byte +0x12 -- the engine's own GetByType,
// 0x1402A0030, walks the same chain). Guarded: the list belongs to the engine.
bool ReadLightRefExtrasGuarded(uintptr_t refr, LightRefExtras* out) {
    __try {
        const uintptr_t list = *reinterpret_cast<const uintptr_t*>(refr + OFF_REFR_EXTRA_L);
        if (!list) return true;
        using namespace Layout::BSExtraData;
        uintptr_t node = *reinterpret_cast<const uintptr_t*>(list + Layout::ExtraDataList::kHead);
        for (int i = 0; node && i < 256; ++i) {
            const uint8_t type = *reinterpret_cast<const uint8_t*>(node + kType);
            if (type == EXTRA_RADIUS_L) {
                out->hasRadius   = true;
                out->radiusDelta = *reinterpret_cast<const float*>(node + kPayload);
            } else if (type == EXTRA_LIGHT_DATA_L) {
                out->hasLightData = true;
                out->fovDelta     = *reinterpret_cast<const float*>(node + kPayload);
                out->fadeDelta    = *reinterpret_cast<const float*>(node + kPayload2);
            } else if (type == EXTRA_LIGHT_L) {
                out->niLight = *reinterpret_cast<const uintptr_t*>(node + Layout::ExtraLight::kNiLight);
                out->bsLight = *reinterpret_cast<const uintptr_t*>(node + Layout::ExtraLight::kBSLight);
            }
            node = *reinterpret_cast<const uintptr_t*>(node + kNext);
        }
        return true;
    } __except (1) {
        return false;
    }
}

// Reads a NiLight's live state. isNiSpotLight adds the raw NiSpotLight outer
// angle, which only NIF-made NiSpotLights have (the engine does not light them).
bool ReadLiveLightGuarded(uintptr_t light, bool isNiSpotLight, LiveLightState* out) {
    __try {
        out->flags      = *reinterpret_cast<const uint64_t*>(light + Layout::NiAVObject::kFlags);
        out->diffuse[0] = *reinterpret_cast<const float*>(light + Layout::NiLight::kDiffuse);
        out->diffuse[1] = *reinterpret_cast<const float*>(light + Layout::NiLight::kDiffuse + 4);
        out->diffuse[2] = *reinterpret_cast<const float*>(light + Layout::NiLight::kDiffuse + 8);
        out->dimmer     = *reinterpret_cast<const float*>(light + Layout::NiLight::kFade);
        out->radius     = *reinterpret_cast<const float*>(light + Layout::NiLight::kRadius);
        // World translate: NiAVObject::m_worldTransform at +0x70 (3x4 rotation,
        // then the translate at +0xA0), the same transform the capture hook
        // reads off geometry. This is where the engine lights from -- the
        // P-AttachLight connect point of a light's model, the addon node of
        // a workshop object -- not the reference's origin.
        {
            const float* p = reinterpret_cast<const float*>(light + Layout::NiAVObject::kWorldTranslate);
            if (std::isfinite(p[0]) && std::isfinite(p[1]) && std::isfinite(p[2]) &&
                std::fabs(p[0]) < 1.0e7f && std::fabs(p[1]) < 1.0e7f &&
                std::fabs(p[2]) < 1.0e7f &&
                (p[0] != 0.0f || p[1] != 0.0f || p[2] != 0.0f)) {
                out->pos[0] = p[0];
                out->pos[1] = p[1];
                out->pos[2] = p[2];
                out->hasPos = true;
            }
        }
        out->hasParent = *reinterpret_cast<const uintptr_t*>(light + Layout::NiAVObject::kParent) != 0;
        // App-culled on the light or any ancestor (NiAVObject::m_parent at
        // +0x28): workshop lights hide their light node when unpowered.
        {
            uintptr_t node = light;
            for (int depth = 0; node && depth < 24; ++depth) {
                if (*reinterpret_cast<const uint64_t*>(node + Layout::NiAVObject::kFlags) & 1ull) {
                    out->chainCulled = true;
                    break;
                }
                node = *reinterpret_cast<const uintptr_t*>(node + Layout::NiAVObject::kParent);
            }
        }
        // Spot axis: world rotation row 0, the node's local +X axis, which the
        // deferred light shader uses for a spot BSLight.
        {
            const float* d = reinterpret_cast<const float*>(light + Layout::NiAVObject::kWorldRotate);
            const float len2 = d[0] * d[0] + d[1] * d[1] + d[2] * d[2];
            if (std::isfinite(len2) && len2 > 0.81f && len2 < 1.21f) {
                const float inv = 1.0f / std::sqrt(len2);
                out->dir[0] = d[0] * inv;
                out->dir[1] = d[1] * inv;
                out->dir[2] = d[2] * inv;
                out->hasDir = true;
            }
            // Rows are 0x10 apart, so row 2 starts at d[8].
            const float* u = d + 8;
            const float upLen2 = u[0] * u[0] + u[1] * u[1] + u[2] * u[2];
            if (std::isfinite(upLen2) && upLen2 > 0.81f && upLen2 < 1.21f) {
                const float inv = 1.0f / std::sqrt(upLen2);
                out->up[0] = u[0] * inv;
                out->up[1] = u[1] * inv;
                out->up[2] = u[2] * inv;
                out->hasUp = true;
            }
        }
        if (isNiSpotLight) {
            out->spotOuter = *reinterpret_cast<const float*>(light + Layout::NiSpotLight::kOuterAngle);
        }
        out->valid = true;
        return true;
    } __except (1) {
        return false;
    }
}

bool ReadFloatGuarded(uintptr_t at, float* out) {
    __try {
        *out = *reinterpret_cast<const float*>(at);
        return true;
    } __except (1) {
        return false;
    }
}

// Where a flickering light stands without its movement. The game writes the
// movement into the light's own local position, so the rest is its parent node.
bool ReadRestPosition(uintptr_t light, float pos[3]) {
    __try {
        const uintptr_t parent = *reinterpret_cast<const uintptr_t*>(light + Layout::NiAVObject::kParent);
        if (!parent) return false;
        const float* p = reinterpret_cast<const float*>(parent + Layout::NiAVObject::kWorldTranslate);
        if (!std::isfinite(p[0]) || !std::isfinite(p[1]) || !std::isfinite(p[2])) return false;
        if (p[0] == 0.0f && p[1] == 0.0f && p[2] == 0.0f) return false;
        pos[0] = p[0];
        pos[1] = p[1];
        pos[2] = p[2];
        return true;
    } __except (1) {
        return false;
    }
}

// Reasons a placed light is not submitted ([Lights] HonourEngineState).
enum LightGate : uint32_t {
    kGateSubmitted = 0,
    kGateDisabledRef,      // REFR disabled/deleted (enable parent off, quest state)
    kGateNoFade,           // effective fade <= 0 (negative or zero dimmer)
    kGateNoRadius,         // effective radius <= 0
    kGateAppCulled,        // the engine hides the reference's light node
    kGateOff,              // Off By Default light the engine has not switched on
    kGateCount
};
const char* const kGateNames[kGateCount] = {
    "submitted", "disabled-ref", "fade<=0", "radius<=0", "light-culled", "off/unpowered"
};

// NiLights of the LIGH references seen by ExtractCellLights since the last
// AppendEngineListLights (which consumes and clears it). Game thread only.
std::unordered_set<uintptr_t> g_refClaimedLights;

}  // namespace

std::vector<ExtractedLight> BsExtraction::ExtractCellLights(uintptr_t cellPtr)
{
    std::vector<ExtractedLight> result;
    if (!cellPtr) return result;

    struct SimpleArray {
        uintptr_t* entries;
        uint32_t capacity;
        uint32_t pad0C;
        uint32_t count;
    };
    auto& objectList = *reinterpret_cast<SimpleArray*>(cellPtr + OFF_CELL_OBJECT_LIST);
    if (!objectList.entries) return result;

    const bool useOverrides = g_config.lightsUseRefOverrides;
    const bool honourState  = g_config.lightsHonourEngineState;
    const bool spotShaping  = g_config.lightsSpotShaping;
    uint32_t gateCounts[kGateCount] = {};
    uint32_t spots = 0, spotsLiveDir = 0, spotsFromBSLight = 0, withOverrides = 0, fromLive = 0, flickering = 0;

    // [LightAudit]: one line per light reference, the first time it is seen
    // (capped by [Logging] LightAuditMax). References within 1024 units of
    // the player are audited once on a budget of their own, so the lights
    // next to the player are logged however many cells loaded first. Game
    // thread only.
    static std::unordered_set<uint32_t> s_audited;
    static std::unordered_set<uint32_t> s_auditedNear;
    constexpr size_t kNearAuditMax = 128;
    float player[3] = { 0.0f, 0.0f, 0.0f };
    if (g_config.lightAuditMax > 0) GetPlayerPosition(player[0], player[1], player[2]);
    const bool havePlayer = player[0] != 0.0f || player[1] != 0.0f || player[2] != 0.0f;

    for (uint32_t i = 0; i < objectList.count && i < 65536; i++) {
        uintptr_t refrPtr = objectList.entries[i];
        if (!refrPtr) continue;

        uintptr_t baseForm = *reinterpret_cast<uintptr_t*>(refrPtr + OFF_REFR_BASE_FORM_L);
        if (!baseForm) continue;
        if (*reinterpret_cast<uint8_t*>(baseForm + OFF_FORM_TYPE_L) != FORM_TYPE_LIGH_L) continue;

        float* refrPos = reinterpret_cast<float*>(refrPtr + OFF_REFR_POS);
        float* refrRot = reinterpret_cast<float*>(refrPtr + OFF_REFR_ROT_L);

        const uintptr_t dataBase = baseForm + OFF_LIGH_DATA_L;
        const uint32_t rawRadius = *reinterpret_cast<uint32_t*>(dataBase + OFF_DATA_RADIUS_L);
        const uint32_t rawColor  = *reinterpret_cast<uint32_t*>(dataBase + OFF_DATA_COLOR_L);
        const uint32_t rawFlags  = *reinterpret_cast<uint32_t*>(dataBase + OFF_DATA_FLAGS_L);
        const float    falloff   = *reinterpret_cast<float*>(dataBase + OFF_DATA_FALLOFF_L);
        const float    baseFOV   = *reinterpret_cast<float*>(dataBase + OFF_DATA_FOV_L);
        const float    baseFade  = *reinterpret_cast<float*>(baseForm + OFF_LIGH_FADE_L);
        const float    flickerAmplitude =
            *reinterpret_cast<float*>(dataBase + Layout::TESObjectLIGH::Data::kFlickerIntensity);
        const float    flickerMovement =
            *reinterpret_cast<float*>(dataBase + Layout::TESObjectLIGH::Data::kFlickerMovement);
        const uint32_t refrFormID = *reinterpret_cast<uint32_t*>(refrPtr + OFF_FORM_ID);
        const uint32_t baseFormID = *reinterpret_cast<uint32_t*>(baseForm + OFF_FORM_ID);
        const uint32_t refrFlags  = *reinterpret_cast<uint32_t*>(refrPtr + OFF_FORM_FLAGS_L);

        if (rawRadius == 0 || rawRadius > 100000) continue;

        LightRefExtras ex;
        if (!ReadLightRefExtrasGuarded(refrPtr, &ex)) ex = LightRefExtras{};
        // Every reference's light is claimed, submitted or gated out, so the
        // engine-list pass never re-adds a light this pass decided on.
        if (ex.niLight) g_refClaimedLights.insert(ex.niLight);
        LiveLightState live;
        char liveClass[48] = "";
        if (ex.niLight) {
            SemanticCapture::GetLeafClassName(reinterpret_cast<void*>(ex.niLight),
                                              liveClass, sizeof(liveClass));
            // Only read NiLight fields off something that is one.
            if (std::strncmp(liveClass, "Ni", 2) == 0 && std::strstr(liveClass, "Light")) {
                if (!ReadLiveLightGuarded(ex.niLight,
                                          std::strcmp(liveClass, "NiSpotLight") == 0, &live)) {
                    live = LiveLightState{};
                }
            }
        }
        // The renderer's BSLight: the light's shape and spot cone as the
        // engine draws them (null until AddLight registered the light).
        const BSLightState bs = ReadBSLight(ex.bsLight);

        // The game's flicker also moves the light. Its rest is what a fixture is
        // looked up with, and where a steady light stays.
        const LightRules::Motion motion = LightRules::MotionOf(rawFlags, flickerAmplitude);
        float restPos[3] = { live.pos[0], live.pos[1], live.pos[2] };
        const bool atRest = live.valid && live.hasPos && flickerMovement != 0.0f &&
                            (rawFlags & (LightRules::kFlagFlicker | LightRules::kFlagPulse)) &&
                            ReadRestPosition(ex.niLight, restPos);
        if (atRest && !g_config.lightsFlicker) std::memcpy(live.pos, restPos, sizeof(restPos));

        // Effective values, as the engine derives them.
        float radius = (float)rawRadius;
        float fade   = std::isfinite(baseFade) ? baseFade : 1.0f;
        float fov    = std::isfinite(baseFOV) ? baseFOV : 90.0f;
        if (useOverrides) {
            if (ex.hasRadius && std::isfinite(ex.radiusDelta)) radius += ex.radiusDelta;
            if (ex.hasLightData) {
                if (std::isfinite(ex.fadeDelta)) fade += ex.fadeDelta;
                if (std::isfinite(ex.fovDelta))  fov  += ex.fovDelta;
            }
            if (ex.hasRadius || ex.hasLightData) ++withOverrides;
        }

        // What the game's brightness flickers around, also with the overrides off.
        float gameFade = std::isfinite(baseFade) ? baseFade : 1.0f;
        if (ex.hasLightData && std::isfinite(ex.fadeDelta)) gameFade += ex.fadeDelta;

        LightGate gate = kGateSubmitted;
        if (honourState) {
            if (refrFlags & (FORM_FLAG_DISABLED_L | FORM_FLAG_DELETED_L)) gate = kGateDisabledRef;
            else if (!(fade > 0.0f)) gate = kGateNoFade;
            else if (!(radius > 0.0f)) gate = kGateNoRadius;
            else if (live.valid && live.chainCulled) gate = kGateAppCulled;
            else if ((rawFlags & LIGH_FLAG_OFF_BY_DEFAULT_L) &&
                     !(live.valid && live.dimmer > 0.001f)) gate = kGateOff;
        } else {
            // Legacy clamps: a missing/odd fade reads as 1.
            if (!(fade > 0.0f) || fade > 100.0f) fade = 1.0f;
            if (!(radius > 0.0f)) radius = (float)rawRadius;
        }
        fade = (std::min)(fade, 100.0f);

        // Spot or not, and the cone: the BSLight's shape and cos(half-angle)
        // when the engine has one, else the DATA flags and FOV the generator
        // would hand AddLight (a shadow spot of 180 degrees or more becomes a
        // shadow omni).
        bool engineSpot = false;
        float coneFull = 0.0f;
        const char* coneSrc = "-";
        if (bs.valid) {
            engineSpot = bs.shape == Layout::BSLight::kShapeSpot;
            if (engineSpot) {
                coneFull = SpotFullAngleFromCos(bs.cosHalf);
                coneSrc = "bslight";
            }
        } else if (rawFlags & LIGH_FLAG_NONSHADOW_SPOT_L) {
            engineSpot = true;
        } else if (rawFlags & LIGH_FLAG_SHADOW_SPOT_L) {
            engineSpot = fov < 180.0f;
        }
        if (engineSpot && coneFull <= 0.0f) {
            coneFull = SpotFullAngleFromFov(fov);
            coneSrc = "ligh-fov";
        }
        const bool isSpot = spotShaping && engineSpot && coneFull > 0.0f;
        bool castsShadow = (rawFlags & (LIGH_FLAG_SHADOW_SPOT_L | LIGH_FLAG_SHADOW_HEMI_L |
                                        LIGH_FLAG_SHADOW_OMNI_L)) != 0;
        if (bs.valid) castsShadow = std::strstr(bs.cls, "Shadow") != nullptr;

        ExtractedLight light = {};
        light.hash = FnvHashCombine(0xCBF29CE484222325ULL, (uint64_t)refrFormID);
        // [Replacements] StableLightKeys: the reference's plugin and local form ID.
        if (g_config.stableLightKeys && AssetKeys::ReferenceLightName(refrPtr, light.assetName)) {
            light.assetKey = AssetKeys::KeyOf(light.assetName);
        }
        light.refrFormID = refrFormID;
        light.baseFormID = baseFormID;
        light.lighFlags  = rawFlags;

        // Position: the live light's world translate when the engine has
        // built one ([Lights] UseLiveWorldPosition) -- a light with a model
        // sits at its P-AttachLight connect point, a light attached to
        // another reference (XATR) sits on that reference's node; the REFR
        // position is the model's origin (a lamp post's foot). Sanity bound:
        // a live light more than 8192 units from its reference is ignored.
        // Beth X/Y swap, matching BuildRemixTransform's mesh convention.
        const float* srcPos = refrPos;
        bool posFromLive = false;
        if (g_config.lightsUseLiveWorldPosition && live.valid && live.hasPos) {
            const float dx = live.pos[0] - refrPos[0], dy = live.pos[1] - refrPos[1],
                        dz = live.pos[2] - refrPos[2];
            if (dx * dx + dy * dy + dz * dz < 8192.0f * 8192.0f) {
                srcPos = live.pos;
                posFromLive = true;
            }
        }
        light.position[0] = srcPos[1];
        light.position[1] = srcPos[0];
        light.position[2] = srcPos[2];
        light.posSource = posFromLive ? 1 : 0;
        light.liveLight = (live.valid && ex.niLight) ? ex.niLight : 0;
        if (posFromLive) ++fromLive;
        // [Lights] FixtureLights: the fixture needs the live light. It is resolved
        // with the setting off too, so the setting stays live.
        if (posFromLive && gate == kGateSubmitted) {
            FixtureLights::ResolvePlaced(refrPtr, refrFormID, engineSpot, restPos, &light.fixture);
            if (!light.fixture.placed) {
                FixtureLights::ResolveAttached(ex.niLight, light.hash, engineSpot, restPos, &light.fixture);
            }
        }

        light.color[0] = LightColorLinear((rawColor & 0xFF) / 255.0f);
        light.color[1] = LightColorLinear(((rawColor >> 8) & 0xFF) / 255.0f);
        light.color[2] = LightColorLinear(((rawColor >> 16) & 0xFF) / 255.0f);
        light.fade   = fade;
        light.radius = radius;
        std::memcpy(light.falloff, reinterpret_cast<const void*>(dataBase + Layout::TESObjectLIGH::Data::kFalloffNumbers),
                    sizeof(light.falloff));
        // [Lights] Flicker: the game's brightness of this moment, or the average.
        light.motion = motion;
        light.flickerAmplitude = flickerAmplitude;
        light.flickerFade = gameFade;
        light.flickerLive = motion != LightRules::Motion::Steady && posFromLive && g_config.lightsFlicker &&
                            g_config.lightsLiveUpdate && g_config.lightsFollowIntervalFrames > 0;
        light.flicker = light.flickerLive ? LightRules::LiveShare(motion, flickerAmplitude, live.dimmer, gameFade)
                                          : LightRules::AverageShare(motion, flickerAmplitude);
        light.atRest = atRest && !g_config.lightsFlicker;
        if (motion != LightRules::Motion::Steady) ++flickering;

        light.isSpotLight = isSpot;
        light.engineShape = bs.valid ? bs.shape : 0;
        light.castsShadow = castsShadow;
        // Gobo: the NAM0 texture path the generator loads into the BSLight.
        {
            char gobo[260];
            ReadFixedStringGuarded(baseForm + Layout::TESObjectLIGH::kGoboPath, gobo, sizeof(gobo));
            light.goboTexture = gobo;
        }
        // [Lights] FillLights: only a submitted light that no fixture claims.
        if (gate == kGateSubmitted && !light.fixture.Count()) {
            light.fillClass = FillLights::ClassifyPlaced(refrPtr, refrFormID, baseForm, rawFlags,
                                                         light.goboTexture.c_str(), fade);
        }
        // [Lights] WindowLights and EmittanceRegions: the light's region and window.
        if (gate == kGateSubmitted && !light.fixture.Count()) {
            WindowLights::ClassifyLight(refrPtr, refrFormID, &light);
        }
        // [Lights] FixtureLights: a placed light that no table row moves onto its
        // fixture stays the game's sphere, which can be wider than a lamp shade
        // around it (the whole shade then glows). The first ones are logged, so a
        // glowing fixture can be traced to its light.
        if (g_config.lightsFixtureLights && gate == kGateSubmitted && !light.fixture.Count() &&
            light.fillClass == FillLights::Class::None && !light.windowLight) {
            static std::atomic<int> sGameSphereLogs{0};
            if (sGameSphereLogs.fetch_add(1, std::memory_order_relaxed) < 24) {
                _MESSAGE("FO4RemixPlugin: [FixtureLights] game sphere kept: ref=%08X base=%08X spot=%d "
                         "radius=%.0f at (%.0f,%.0f,%.0f) -- no fixture row for this light",
                         refrFormID, baseFormID, isSpot ? 1 : 0, radius, srcPos[0], srcPos[1], srcPos[2]);
            }
        }
        float axis[3] = { 0.0f, 0.0f, 0.0f };
        if (isSpot) {
            ++spots;
            if (bs.valid) ++spotsFromBSLight;
            if (live.hasDir) {
                // The live light node's world rotation row 0 (local +X).
                axis[0] = live.dir[0];
                axis[1] = live.dir[1];
                axis[2] = live.dir[2];
                light.dirSource = 1;
                ++spotsLiveDir;
            } else {
                // No live light node (3D not built yet): the reference's own
                // +X axis from its Euler angles.
                RefEulerAxisX(refrRot, axis);
                light.dirSource = 2;
            }
            light.spotDirection[0] = axis[1];  // X/Y swap
            light.spotDirection[1] = axis[0];
            light.spotDirection[2] = axis[2];
            light.spotFOV = coneFull;
            light.spotSoftness = LightRules::SpotSoftness(coneFull);
            if (live.hasDir && live.hasUp) {
                light.goboUp[0] = live.up[1];  // X/Y swap
                light.goboUp[1] = live.up[0];
                light.goboUp[2] = live.up[2];
            }
        }

        ++gateCounts[gate];
        const uint32_t auditMax = g_config.lightAuditMax;
        bool audit = false;
        if (auditMax > 0) {
            const float dx = srcPos[0] - player[0], dy = srcPos[1] - player[1],
                        dz = srcPos[2] - player[2];
            const bool isNear = havePlayer && dx * dx + dy * dy + dz * dz < 1024.0f * 1024.0f;
            if (isNear && s_auditedNear.size() < kNearAuditMax &&
                s_auditedNear.insert(refrFormID).second) {
                audit = true;
                s_audited.insert(refrFormID);
            } else {
                audit = s_audited.size() < auditMax && s_audited.insert(refrFormID).second;
            }
        }
        if (audit) {
            _MESSAGE("FO4RemixPlugin: [LightAudit] src=ligh-ref ref=%08X base=%08X "
                     "flags=0x%05X%s%s%s%s%s%s "
                     "radius=%u%+.0f=%.0f fade=%.2f%+.2f=%.2f falloffExp=%.2f "
                     "color=(%u,%u,%u) fov=%.0f%+.0f class=%s bsLight=%s shape=%s shadow=%d "
                     "cosHalf=%.4f type=%s cone=%.1f coneSrc=%s dirSrc=%s dir=(%.2f,%.2f,%.2f) "
                     "gobo=\"%s\" bsGobo=%p refPos=(%.0f,%.0f,%.0f) "
                     "livePos=(%.0f,%.0f,%.0f) posSrc=%s "
                     "dimmer=%.2f diffuse=(%.2f,%.2f,%.2f) culled=%d fill=%s -> %s",
                     refrFormID, baseFormID, rawFlags,
                     (rawFlags & LIGH_FLAG_OFF_BY_DEFAULT_L) ? " offByDefault" : "",
                     (rawFlags & LIGH_FLAG_SHADOW_SPOT_L) ? " shadowSpot" : "",
                     (rawFlags & LIGH_FLAG_NONSHADOW_SPOT_L) ? " spot" : "",
                     (rawFlags & LIGH_FLAG_SHADOW_HEMI_L) ? " shadowHemi" : "",
                     (rawFlags & LIGH_FLAG_SHADOW_OMNI_L) ? " shadowOmni" : "",
                     (refrFlags & FORM_FLAG_DISABLED_L) ? " refDisabled" : "",
                     rawRadius, ex.hasRadius ? ex.radiusDelta : 0.0f, radius,
                     baseFade, ex.hasLightData ? ex.fadeDelta : 0.0f, fade, falloff,
                     rawColor & 0xFF, (rawColor >> 8) & 0xFF, (rawColor >> 16) & 0xFF,
                     baseFOV, ex.hasLightData ? ex.fovDelta : 0.0f,
                     live.valid ? liveClass : (ex.niLight ? "unreadable" : "none"),
                     bs.valid ? bs.cls : (ex.bsLight ? "unreadable" : "none"),
                     bs.valid ? LightShapeName(bs.shape) : "-", castsShadow ? 1 : 0,
                     bs.cosHalf,
                     (light.fixture.Count() && g_config.lightsFixtureLights) ? "fixture" :
                     isSpot ? "sphere+cone" : "sphere",
                     isSpot ? coneFull : 0.0f,
                     coneSrc,
                     light.dirSource == 1 ? "live-row0" : light.dirSource == 2 ? "ref-euler-x" : "-",
                     axis[0], axis[1], axis[2], light.goboTexture.c_str(), (void*)bs.gobo,
                     refrPos[0], refrPos[1], refrPos[2],
                     live.pos[0], live.pos[1], live.pos[2],
                     posFromLive ? "live-world" : "ref",
                     live.dimmer, live.diffuse[0], live.diffuse[1], live.diffuse[2],
                     live.chainCulled ? 1 : 0, FillLights::ClassName(light.fillClass),
                     kGateNames[gate]);
        }
        if (gate != kGateSubmitted) continue;

        result.push_back(light);
    }

    if (g_config.logLights && !result.empty()) {
        _MESSAGE("FO4RemixPlugin: [Lights] cell=0x%llX extracted %zu placed lights "
                 "(%u with ref overrides, %u at the live light's world position, %u spots, "
                 "%u spot cones from the BSLight, %u spot dirs from the live light, %u flickering; skipped: "
                 "%u disabled-ref, %u fade<=0, %u radius<=0, %u light-culled, %u off/unpowered)",
                 (unsigned long long)cellPtr, result.size(), withOverrides, fromLive, spots,
                 spotsFromBSLight, spotsLiveDir, flickering,
                 gateCounts[kGateDisabledRef], gateCounts[kGateNoFade],
                 gateCounts[kGateNoRadius], gateCounts[kGateAppCulled], gateCounts[kGateOff]);
    }
    return result;
}

// ---------------------------------------------------------------------------
// Engine light list ([Lights] EngineLightList, 2026-09-24 light audit 2)
// ---------------------------------------------------------------------------
// Workshop light objects are ACTIs whose NIF carries an addon node
// (BSValueNode "AddOnNode240" -> ADDN LightNodeWorkshopConstructionSpotNS01
// -> LNAM WorkshopConstructionSpotlight01; 119 of 255 vanilla ADDNs spawn a
// light). The engine builds a NiLight under that node -- there is no LIGH
// reference, so the cell walk never sees it. Every light the engine renders
// is registered with the ShadowSceneNode instead:
//   ShadowSceneNode* at Fallout4.exe+0x3E475A0 (the global the LIGH
//     generator passes to AddLight 0x1421B1650, and the lights loop's default)
//   +0x158 BSTArray<BSLight*> non-shadow lights  (data, cap, size u32 +0x168)
//   +0x170 BSTArray<BSLight*> shadow lights      (data, cap, size u32 +0x180)
//     (getters 0x1421B40F0 / 0x1421B4110; loop 0x1421BC3C0 iterates both)
//   BSLight +0xB8 NiPointer<NiLight> (SetLight, vtable 0x14290BDC8 slot 2)
// NiLight: diffuse +0x12C (LIGH colour / 255), radius +0x138, fade +0x144
// (the generator's base fade + XLIG delta; flicker animates it), world
// translate +0xA0, world rotation row 0 (+0x70) the spot axis. Addon-node
// lights come from the same LIGH generator (0x1404FCC10 -> 0x140454550 with
// no reference), so the BSLight's shape and cone say what each one is.
namespace {

struct EngineLightEntry {
    uintptr_t niLight;
    uintptr_t bsLight;
    bool      shadow;
    // BSLight +0x17C: the per-frame light update (0x1421F5820, called from
    // the lights loop 0x1421BC3C0) marks a light not-drawn (+0x18 = 0xFF)
    // when this byte is set, like an app-culled NiLight.
    bool      bsDisabled;
};

bool CollectEngineLightsGuarded(uintptr_t ssn, EngineLightEntry* out, uint32_t cap,
                                uint32_t* outCount) {
    *outCount = 0;
    __try {
        static const uintptr_t kArrays[2] = { Layout::ShadowSceneNode::kLights,
                                              Layout::ShadowSceneNode::kShadowLights };
        for (int a = 0; a < 2; ++a) {
            const uintptr_t arr = ssn + kArrays[a];
            const uintptr_t* data = *reinterpret_cast<uintptr_t* const*>(arr + Layout::BSTArray::kData);
            const uint32_t size = *reinterpret_cast<const uint32_t*>(arr + Layout::BSTArray::kSize);
            if (!data || size > 4096) continue;
            for (uint32_t i = 0; i < size && *outCount < cap; ++i) {
                const uintptr_t bsLight = data[i];
                if (!bsLight) continue;
                const uintptr_t ni = *reinterpret_cast<const uintptr_t*>(bsLight + Layout::BSLight::kNiLight);
                if (!ni) continue;
                const bool off = *reinterpret_cast<const uint8_t*>(bsLight + Layout::BSLight::kDisabled) != 0;
                out[(*outCount)++] = { ni, bsLight, a == 1, off };
            }
        }
        return true;
    } __except (1) {
        return false;
    }
}

const char* NodeNameGuarded(uintptr_t node) {
    __try {
        // NiObjectNET::m_name (BSFixedString at +0x10 -> entry; c_str via the
        // F4SE type is not SEH-safe on a stale pointer, so read the entry's
        // string pointer through NiAVObject directly).
        const NiAVObject* o = reinterpret_cast<const NiAVObject*>(node);
        const char* s = o->m_name.c_str();
        return s ? s : "";
    } __except (1) {
        return "?";
    }
}

uintptr_t ReadPtrGuarded(uintptr_t addr) {
    __try {
        return *reinterpret_cast<const uintptr_t*>(addr);
    } __except (1) {
        return 0;
    }
}

uintptr_t ParentGuarded(uintptr_t node) {
    __try {
        return node ? *reinterpret_cast<const uintptr_t*>(node + Layout::NiAVObject::kParent) : 0;
    } __except (1) {
        return 0;
    }
}
}  // namespace

namespace {

// One engine-list light as AppendEngineListLights and UpdateEngineListLights
// judge it: what was read, the light to send, and why it is not sent.
struct EngineLightEval {
    char           cls[48] = "";
    LiveLightState live;
    BSLightState   bs;
    bool           engineSpot = false;
    bool           isSpot = false;
    float          coneFull = 0.0f;
    char           gobo[260] = "";
    float          distToPlayer = -1.0f;
    const char*    why = nullptr;   // null: sent; else the reason it is not
    bool           sanityReject = false;
    bool           unreadable = false;  // not a point or spot NiLight, or unreadable
    ExtractedLight light = {};
};

// Reads one engine-list light and builds the light to send. player is the
// player's position (Beth space) when havePlayer.
void EvaluateEngineLight(const EngineLightEntry& entry, const float player[3], bool havePlayer,
                         EngineLightEval& ev)
{
    const uintptr_t ni = entry.niLight;
    SemanticCapture::GetLeafClassName(reinterpret_cast<void*>(ni), ev.cls, sizeof(ev.cls));
    // AddLight registers NiPointLights and NiDirectionalLights only; the
    // directional ones are the sun and moon, which the sky path sends.
    const bool isSpotClass  = std::strcmp(ev.cls, "NiSpotLight") == 0;
    const bool isPointClass = std::strcmp(ev.cls, "NiPointLight") == 0;
    if ((!isSpotClass && !isPointClass) || !ReadLiveLightGuarded(ni, isSpotClass, &ev.live) || !ev.live.valid) {
        ev.unreadable = true;
        ev.why = "unreadable";
        return;
    }
    const LiveLightState& live = ev.live;
    ev.bs = ReadBSLight(entry.bsLight);
    ev.engineSpot = ev.bs.valid && ev.bs.shape == Layout::BSLight::kShapeSpot;
    ev.coneFull = ev.engineSpot ? SpotFullAngleFromCos(ev.bs.cosHalf) : 0.0f;
    ev.isSpot = g_config.lightsSpotShaping && ev.engineSpot && ev.coneFull > 0.0f && live.hasDir;
    // The gobo's name: NiTexture::name (BSFixedString at +0x10).
    constexpr uintptr_t kNiTextureName = 0x10;
    if (ev.bs.gobo) ReadFixedStringGuarded(ev.bs.gobo + kNiTextureName, ev.gobo, sizeof(ev.gobo));

    if (havePlayer && live.hasPos) {
        const float dx = live.pos[0] - player[0], dy = live.pos[1] - player[1],
                    dz = live.pos[2] - player[2];
        ev.distToPlayer = std::sqrt(dx * dx + dy * dy + dz * dz);
    }

    const bool honourState = g_config.lightsHonourEngineState;
    const bool sanity = g_config.lightsEngineListSanity;
    const float maxDist = g_config.lightsEngineListMaxDistance;
    const char*& why = ev.why;
    if (!live.hasPos) why = "no world position";
    else if (honourState && live.chainCulled) why = "culled";
    else if (!(live.dimmer > 0.001f) || !std::isfinite(live.dimmer)) why = "fade<=0";
    else if (!(live.radius > 1.0f) || !std::isfinite(live.radius) || live.radius > 100000.0f)
        why = "radius";
    // Sanity ([Lights] EngineListSanity). Off: the engine's own per-frame
    // update skips a BSLight with +0x17C set (run35/36: 40-47 per poll,
    // radius 500-4500, fade up to 6.6, unnamed parent nodes, spread over
    // the whole Commonwealth -> the huge glowing spheres in the
    // wasteland). Far: beyond the loaded area, or a world transform still
    // relative to the origin (run35: Mirelurk glow lights at (-20,39,0)
    // with the player ~68000 units away).
    // NOT rejected: a light with no parent node. The Pip-Boy light
    // (run36: r=800 fade 1.5, green, 128 units from the player) and the
    // power-armour helmet light (r=1024 fade 1.25) are parentless NiLights
    // whose world transform the engine writes directly every frame; the
    // lights-4 "detached" rule dropped them ("Pip-Boy light completely
    // broken"). hasParent is still logged (parent= in the audit line).
    else if (sanity && honourState && entry.bsDisabled) { why = "engine-off"; ev.sanityReject = true; }
    else if (sanity && maxDist > 0.0f && ev.distToPlayer > maxDist) { why = "far"; ev.sanityReject = true; }
    // Fade outlier: vanilla LIGH effective fades (form + XLIG) top out at
    // 15 and explosions at ~10; run35 had "p-AttachLight" < "mover" <
    // "CausticLightMotion" at fade 160, radius 6286 -- a caustic gobo whose
    // dimmer compensates for its projected texture, which as a bare sphere
    // light comes out ~10^5 radiance.
    else if (sanity && live.dimmer > 25.0f) { why = "fade-outlier"; ev.sanityReject = true; }
    const bool colourOk = std::isfinite(live.diffuse[0]) && std::isfinite(live.diffuse[1]) &&
                          std::isfinite(live.diffuse[2]);
    if (!why && !colourOk) why = "colour";
    if (why) return;

    ExtractedLight& light = ev.light;
    light.hash = FnvHashCombine(0x1EA7E5C0FFEE0001ULL, (uint64_t)ni);
    // [Replacements] StableLightKeys: the light's place in its owner's 3D.
    if (g_config.stableLightKeys && AssetKeys::AttachedLightName(ni, light.assetName)) {
        light.assetKey = AssetKeys::KeyOf(light.assetName);
    }
    light.position[0] = live.pos[1];  // X/Y swap
    light.position[1] = live.pos[0];
    light.position[2] = live.pos[2];
    for (int k = 0; k < 3; ++k)
        light.color[k] = LightColorLinear((std::min)((std::max)(live.diffuse[k], 0.0f), 4.0f));
    light.fade   = (std::min)(live.dimmer, 100.0f);
    light.radius = live.radius;
    // A light stored in a model can hold other numbers there, which would only darken it: those stay on the usual curve.
    float falloff[3];
    if (!isSpotClass && ReadFloatGuarded(ni + Layout::NiLight::kFalloffNumbers, &falloff[0]) &&
        ReadFloatGuarded(ni + Layout::NiLight::kFalloffNumbers + 4, &falloff[1]) &&
        ReadFloatGuarded(ni + Layout::NiLight::kFalloffNumbers + 8, &falloff[2]) &&
        LightRules::FalloffGain(falloff, 0.5f) > 1.0f) {
        std::memcpy(light.falloff, falloff, sizeof(falloff));
    }
    light.posSource = 2;
    light.liveLight = ni;
    light.engineShape = ev.bs.valid ? ev.bs.shape : 0;
    light.castsShadow = entry.shadow;
    light.goboTexture = ev.gobo;
    // The Pip-Boy and power-armour lights are the parentless ones (see the sanity
    // notes above), and they stay at the player. A beam keeps its light in the fog.
    constexpr float kPlayerLightReach = 384.0f;
    light.playerLight = !live.hasParent && !ev.engineSpot && ev.distToPlayer >= 0.0f &&
                        ev.distToPlayer < kPlayerLightReach;
    FixtureLights::ResolveAttached(ni, light.hash, ev.engineSpot, live.pos, &light.fixture);
    if (ev.isSpot) {
        light.isSpotLight = true;
        light.dirSource = 1;
        light.spotDirection[0] = live.dir[1];  // X/Y swap
        light.spotDirection[1] = live.dir[0];
        light.spotDirection[2] = live.dir[2];
        light.spotFOV = ev.coneFull;
        light.spotSoftness = LightRules::SpotSoftness(ev.coneFull);
        if (live.hasUp) {
            light.goboUp[0] = live.up[1];  // X/Y swap
            light.goboUp[1] = live.up[0];
            light.goboUp[2] = live.up[2];
        }
    }
}

// NiLights the last full poll's LIGH references account for. Kept from one
// poll to the next for UpdateEngineListLights. Game thread only.
std::unordered_set<uintptr_t> g_lastRefClaimedLights;

}  // namespace

void BsExtraction::AppendEngineListLights(std::vector<ExtractedLight>& io)
{
    std::unordered_set<uintptr_t> claimed;
    claimed.swap(g_refClaimedLights);  // consumed every poll, list on or off
    g_lastRefClaimedLights = claimed;
    if (!g_config.lightsEngineLightList) return;
    const uintptr_t ssnPP = GameAddr::Addr(GameAddr::ShadowSceneNodeSingleton);
    if (!ssnPP) return;
    const uintptr_t ssn = ReadPtrGuarded(ssnPP);
    if (!ssn) return;

    static EngineLightEntry s_entries[2048];
    uint32_t n = 0;
    if (!CollectEngineLightsGuarded(ssn, s_entries, 2048, &n)) return;

    for (const auto& l : io) {
        if (l.liveLight) claimed.insert(l.liveLight);
    }

    uint32_t added = 0, spots = 0, skipClaimed = 0, skipClass = 0, skipCulled = 0, skipDim = 0,
             skipPos = 0, rejOff = 0, rejFar = 0, rejFade = 0;
    static std::unordered_set<uintptr_t> s_audited;
    // Lights-4: rejected-by-sanity lights get their own small audit budget
    // (run35's 144 detached lights used up LightAuditMax in one poll, so the
    // Pip-Boy light that came later was never audited), and every light
    // within 1024 units of the player is audited once on a budget of its own.
    static std::unordered_set<uintptr_t> s_auditedRejected;
    static std::unordered_set<uintptr_t> s_auditedNear;
    constexpr size_t kRejectedAuditMax = 64;
    constexpr size_t kNearAuditMax = 128;
    const float maxDist = g_config.lightsEngineListMaxDistance;
    float player[3] = { 0.0f, 0.0f, 0.0f };
    GetPlayerPosition(player[0], player[1], player[2]);
    const bool havePlayer = player[0] != 0.0f || player[1] != 0.0f || player[2] != 0.0f;
    for (uint32_t i = 0; i < n; ++i) {
        const uintptr_t ni = s_entries[i].niLight;
        if (claimed.count(ni)) { ++skipClaimed; continue; }
        EngineLightEval ev;
        EvaluateEngineLight(s_entries[i], player, havePlayer, ev);
        if (ev.unreadable) { ++skipClass; continue; }
        claimed.insert(ni);  // a light registered twice (shadow + plain) once
        const char* why = ev.why;
        const LiveLightState& live = ev.live;
        const BSLightState& bs = ev.bs;
        if (!why) {
            if (ev.light.isSpotLight) ++spots;
            io.push_back(ev.light);
            ++added;
        } else if (!std::strcmp(why, "culled")) {
            ++skipCulled;
        } else if (!std::strcmp(why, "no world position")) {
            ++skipPos;
        } else if (!std::strcmp(why, "engine-off")) {
            ++rejOff;
        } else if (!std::strcmp(why, "far")) {
            ++rejFar;
        } else if (!std::strcmp(why, "fade-outlier")) {
            ++rejFade;
        } else {
            ++skipDim;
        }

        const uint32_t auditMax = g_config.lightAuditMax;
        bool audit = false;
        if (auditMax > 0) {
            if (ev.sanityReject) {
                audit = s_auditedRejected.size() < kRejectedAuditMax &&
                        s_auditedRejected.insert(ni).second;
            } else if (ev.distToPlayer >= 0.0f && ev.distToPlayer < 1024.0f &&
                       s_auditedNear.size() < kNearAuditMax && s_auditedNear.insert(ni).second) {
                audit = true;
                s_audited.insert(ni);
            } else {
                audit = s_audited.size() < auditMax && s_audited.insert(ni).second;
            }
        }
        if (audit) {
            const uintptr_t p1 = ParentGuarded(ni);
            const uintptr_t p2 = ParentGuarded(p1);
            const uintptr_t p3 = ParentGuarded(p2);
            _MESSAGE("FO4RemixPlugin: [LightAudit] src=attached light=%p class=%s bsLight=%s "
                     "shape=%s shadow=%d parents=\"%s\" < \"%s\" < \"%s\" radius=%.0f fade=%.2f "
                     "diffuse=(%.2f,%.2f,%.2f) cosHalf=%.4f spotOuterRaw=%.3f type=%s cone=%.1f "
                     "coneSrc=%s dirSrc=%s dir=(%.2f,%.2f,%.2f) gobo=\"%s\" bsGobo=%p "
                     "livePos=(%.0f,%.0f,%.0f) posSrc=live-world culled=%d bsOff=%d parent=%d "
                     "distToPlayer=%.0f -> %s",
                     (void*)ni, ev.cls, bs.valid ? bs.cls : "unreadable",
                     bs.valid ? LightShapeName(bs.shape) : "-", s_entries[i].shadow ? 1 : 0,
                     p1 ? NodeNameGuarded(p1) : "", p2 ? NodeNameGuarded(p2) : "",
                     p3 ? NodeNameGuarded(p3) : "", live.radius, live.dimmer,
                     live.diffuse[0], live.diffuse[1], live.diffuse[2], bs.cosHalf,
                     live.spotOuter,
                     (ev.light.fixture.Count() && g_config.lightsFixtureLights) ? "fixture" :
                     ev.isSpot ? "sphere+cone" : "sphere",
                     ev.isSpot ? ev.coneFull : 0.0f,
                     ev.engineSpot ? "bslight" : "-", ev.isSpot ? "live-row0" : "-",
                     live.dir[0], live.dir[1], live.dir[2], ev.gobo, (void*)bs.gobo,
                     live.pos[0], live.pos[1],
                     live.pos[2], live.chainCulled ? 1 : 0, s_entries[i].bsDisabled ? 1 : 0,
                     live.hasParent ? 1 : 0,
                     ev.distToPlayer, why ? why : "submitted");
        }
    }
    if (g_config.logLights) {
        _MESSAGE("FO4RemixPlugin: [Lights] engine list: %u registered, %u added (no LIGH "
                 "reference: addon-node / NIF lights; %u spots), %u already from a reference, "
                 "skipped %u sun/unreadable, %u culled, %u no position, %u fade/radius/colour; "
                 "sanity rejected %u engine-off, %u farther than %.0f, %u fade > 25",
                 n, added, spots, skipClaimed, skipClass, skipCulled, skipPos, skipDim,
                 rejOff, rejFar, maxDist, rejFade);
    }
}

// ---------------------------------------------------------------------------
// [Lights] "Dump lights" (lights-4 diagnostics)
// ---------------------------------------------------------------------------
namespace {
std::atomic<bool> g_lightDumpRequested { false };
bool ReadWorldGuarded(uintptr_t light, bool spot, float pos[3], float dir[3], bool* hasDir);
}

void BsExtraction::RequestLightDump()
{
    g_lightDumpRequested.store(true, std::memory_order_relaxed);
}

bool BsExtraction::TakeLightDumpRequest()
{
    return g_lightDumpRequested.exchange(false, std::memory_order_relaxed);
}

void BsExtraction::DumpLights(const std::vector<ExtractedLight>& lights)
{
    float player[3] = { 0.0f, 0.0f, 0.0f };
    GetPlayerPosition(player[0], player[1], player[2]);
    struct Row { float dist; const ExtractedLight* l; };
    std::vector<Row> rows;
    rows.reserve(lights.size());
    for (const auto& l : lights) {
        // l.position is X/Y swapped; compare in game space.
        const float gx = l.position[1], gy = l.position[0], gz = l.position[2];
        const float dx = gx - player[0], dy = gy - player[1], dz = gz - player[2];
        const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
        if (d <= 8192.0f) rows.push_back({ d, &l });
    }
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.dist < b.dist; });
    _MESSAGE("FO4RemixPlugin: [LightDump] player=(%.0f,%.0f,%.0f) %zu lights in the snapshot, "
             "%zu within 8192 units (nearest first, max 256)",
             player[0], player[1], player[2], lights.size(), rows.size());
    size_t shown = 0;
    for (const Row& r : rows) {
        if (++shown > 256) break;
        const ExtractedLight& l = *r.l;
        // Only a held light is known to be alive (HoldLightRefs).
        const bool held = l.liveLight && l.heldRef;
        const uintptr_t p1 = held ? ParentGuarded(l.liveLight) : 0;
        const uintptr_t p2 = ParentGuarded(p1);
        const uintptr_t p3 = ParentGuarded(p2);
        float live[3] = { 0.0f, 0.0f, 0.0f }, dir[3];
        bool hasDir = false, liveOk = false;
        if (held) {
            liveOk = ReadWorldGuarded(l.liveLight, false, live, dir, &hasDir);
        }
        const FixtureLights::Part* part = nullptr;
        const uint32_t fixtureEmitters = l.fixture.Count();
        float up[3] = { 0.0f, 0.0f, 0.0f }, fixtureScale = 0.0f;
        if (fixtureEmitters && l.fixture.Get(0, &part)) {
            std::memcpy(up, part->frame.rows[2], sizeof(up));
            fixtureScale = part->frame.scale;
        }
        _MESSAGE("FO4RemixPlugin: [LightDump] d=%.0f src=%s ref=%08X base=%08X niLight=%p "
                 "parents=\"%s\" < \"%s\" < \"%s\" pos=(%.0f,%.0f,%.0f) liveNow=%s(%.0f,%.0f,%.0f) "
                 "radius=%.0f fade=%.2f color=(%.2f,%.2f,%.2f) shape=%s shadow=%d spot=%d "
                 "cone=%.1f gobo=\"%s\" suppressed=%d fixture=%s emitters=%u up=(%.3f,%.3f,%.3f) "
                 "scale=%.3f",
                 r.dist, l.posSource == 2 ? "engine-list" : l.posSource == 1 ? "live-world" : "ref",
                 l.refrFormID, l.baseFormID, (void*)l.liveLight,
                 p1 ? NodeNameGuarded(p1) : "", p2 ? NodeNameGuarded(p2) : "",
                 p3 ? NodeNameGuarded(p3) : "",
                 l.position[1], l.position[0], l.position[2],
                 liveOk ? "" : "n/a", live[0], live[1], live[2],
                 l.radius, l.fade, l.color[0], l.color[1], l.color[2],
                 l.engineShape ? LightShapeName(l.engineShape) : "-", l.castsShadow ? 1 : 0,
                 l.isSpotLight ? 1 : 0, l.isSpotLight ? l.spotFOV : 0.0f, l.goboTexture.c_str(),
                 l.suppressed ? 1 : 0,
                 l.fixture.placed ? "placed" : fixtureEmitters ? "attached" : "-", fixtureEmitters,
                 up[1], up[0], up[2], fixtureScale);
    }
}

// Held references ([Lights] FollowMovingLights): the snapshot keeps one
// NiRefObject reference (+0x08, the engine's own lock inc/xadd pattern) on
// each live NiLight so the per-frame position refresh never reads a freed
// light. Released on the next full poll; a count reaching zero deletes the
// object through vtable slot 1 (DeleteThis), as NiPointer does.
namespace {
bool IncRefGuarded(uintptr_t obj) {
    __try {
        _InterlockedIncrement(reinterpret_cast<volatile long*>(obj + 8));
        return true;
    } __except (1) {
        return false;
    }
}
void DecRefGuarded(uintptr_t obj) {
    __try {
        if (_InterlockedDecrement(reinterpret_cast<volatile long*>(obj + 8)) == 0) {
            using DeleteThis_t = void (__fastcall*)(uintptr_t);
            const uintptr_t vtbl = *reinterpret_cast<const uintptr_t*>(obj);
            reinterpret_cast<DeleteThis_t>(*reinterpret_cast<const uintptr_t*>(vtbl + 8))(obj);
        }
    } __except (1) {
    }
}
bool ReadWorldGuarded(uintptr_t light, bool spot, float pos[3], float dir[3], bool* hasDir) {
    __try {
        const float* p = reinterpret_cast<const float*>(light + Layout::NiAVObject::kWorldTranslate);
        if (!std::isfinite(p[0]) || !std::isfinite(p[1]) || !std::isfinite(p[2])) return false;
        pos[0] = p[0]; pos[1] = p[1]; pos[2] = p[2];
        *hasDir = false;
        if (spot) {
            // The spot axis: world rotation row 0.
            const float* d = reinterpret_cast<const float*>(light + Layout::NiAVObject::kWorldRotate);
            const float len2 = d[0] * d[0] + d[1] * d[1] + d[2] * d[2];
            if (std::isfinite(len2) && len2 > 0.81f && len2 < 1.21f) {
                const float inv = 1.0f / std::sqrt(len2);
                dir[0] = d[0] * inv; dir[1] = d[1] * inv; dir[2] = d[2] * inv;
                *hasDir = true;
            }
        }
        return true;
    } __except (1) {
        return false;
    }
}
}  // namespace

void BsExtraction::HoldLightRefs(std::vector<ExtractedLight>& lights)
{
    for (auto& l : lights) {
        if (l.liveLight && l.posSource != 0) {
            l.heldRef = IncRefGuarded(l.liveLight);
        }
    }
}

void BsExtraction::ReleaseLightRefs(std::vector<ExtractedLight>& lights)
{
    for (auto& l : lights) {
        if (l.heldRef && l.liveLight) DecRefGuarded(l.liveLight);
        l.heldRef = false;
    }
}

bool BsExtraction::UpdateEngineListLights(std::vector<ExtractedLight>& held)
{
    if (!g_config.lightsEngineLightList || !g_config.lightsTransientLights) return false;
    const uintptr_t ssnPP = GameAddr::Addr(GameAddr::ShadowSceneNodeSingleton);
    if (!ssnPP) return false;
    const uintptr_t ssn = ReadPtrGuarded(ssnPP);
    if (!ssn) return false;
    static EngineLightEntry s_entries[2048];
    uint32_t n = 0;
    if (!CollectEngineLightsGuarded(ssn, s_entries, 2048, &n)) return false;

    std::unordered_set<uintptr_t> present;
    present.reserve(n * 2);
    for (uint32_t i = 0; i < n; ++i) present.insert(s_entries[i].niLight);

    // A light the engine took off its list (a spent projectile, a finished
    // explosion, a flamer that stopped firing) leaves the snapshot now.
    bool changed = false;
    std::unordered_set<uintptr_t> heldLights;
    heldLights.reserve(held.size() * 2);
    for (auto it = held.begin(); it != held.end();) {
        if (it->posSource == 2 && it->liveLight && !present.count(it->liveLight)) {
            if (it->heldRef) DecRefGuarded(it->liveLight);
            it = held.erase(it);
            changed = true;
            continue;
        }
        if (it->liveLight) heldLights.insert(it->liveLight);
        ++it;
    }

    // A light the snapshot does not have yet and that passes the same test
    // as at a full poll joins it now: muzzle flashes, projectiles,
    // explosions and flamer flames live from one frame to a few seconds,
    // shorter than or close to the poll interval. Lights switched off by the
    // engine (bsDisabled) are skipped before reading them; the sanity filter
    // would reject them.
    const bool skipOff = g_config.lightsEngineListSanity && g_config.lightsHonourEngineState;
    float player[3] = { 0.0f, 0.0f, 0.0f };
    GetPlayerPosition(player[0], player[1], player[2]);
    const bool havePlayer = player[0] != 0.0f || player[1] != 0.0f || player[2] != 0.0f;
    static uint32_t s_logged = 0;
    for (uint32_t i = 0; i < n; ++i) {
        const uintptr_t ni = s_entries[i].niLight;
        if (skipOff && s_entries[i].bsDisabled) continue;
        if (heldLights.count(ni) || g_lastRefClaimedLights.count(ni)) continue;
        EngineLightEval ev;
        EvaluateEngineLight(s_entries[i], player, havePlayer, ev);
        if (ev.why) continue;
        heldLights.insert(ni);
        ev.light.heldRef = IncRefGuarded(ni);
        if (!ev.light.heldRef) continue;
        if (g_config.logLights && s_logged < 256) {
            ++s_logged;
            const uintptr_t p1 = ParentGuarded(ni);
            const uintptr_t p2 = ParentGuarded(p1);
            const uintptr_t p3 = ParentGuarded(p2);
            _MESSAGE("FO4RemixPlugin: [Lights] transient light %p \"%s\" < \"%s\" < \"%s\" shape=%s "
                     "radius=%.0f fade=%.2f colour=(%.2f,%.2f,%.2f) pos=(%.0f,%.0f,%.0f) frame=%u",
                     (void*)ni, p1 ? NodeNameGuarded(p1) : "", p2 ? NodeNameGuarded(p2) : "",
                     p3 ? NodeNameGuarded(p3) : "", ev.bs.valid ? LightShapeName(ev.bs.shape) : "-",
                     ev.live.radius, ev.live.dimmer, ev.live.diffuse[0], ev.live.diffuse[1],
                     ev.live.diffuse[2], ev.live.pos[0], ev.live.pos[1], ev.live.pos[2],
                     (uint32_t)Diagnostics::CurrentFrameIndex());
        }
        held.push_back(std::move(ev.light));
        changed = true;
    }
    return changed;
}

bool BsExtraction::RefreshLiveLightPositions(std::vector<ExtractedLight>& lights, float minMove,
                                             std::vector<ExtractedLight>* moved)
{
    bool switched = false;
    const float min2 = minMove * minMove;
    const bool sanity = g_config.lightsEngineListSanity;
    const float maxDist = g_config.lightsEngineListMaxDistance;
    // With [Lights] Flicker each brightness that looks different is taken.
    const float fadeRatio = g_config.lightsFlicker
        ? (std::min)(g_config.lightsFollowFadeRatio, LightRules::kVisibleRatio) : g_config.lightsFollowFadeRatio;
    const bool honourState = g_config.lightsHonourEngineState;
    float player[3] = { 0.0f, 0.0f, 0.0f };
    if (sanity) GetPlayerPosition(player[0], player[1], player[2]);
    const bool havePlayer = player[0] != 0.0f || player[1] != 0.0f || player[2] != 0.0f;
    for (auto& l : lights) {
        if (!l.heldRef || !l.liveLight) continue;
        bool changed = false;
        const auto take = [&] { if (changed) moved->push_back(l); };

        // [Lights] Flicker: the game has worked the brightness out already.
        if (l.flickerLive) {
            float dimmer = 0.0f;
            if (ReadFloatGuarded(l.liveLight + Layout::NiLight::kFade, &dimmer)) {
                const float share = LightRules::LiveShare(l.motion, l.flickerAmplitude, dimmer, l.flickerFade);
                if (LightRules::ShareChanged(l.flicker, share)) {
                    l.flicker = share;
                    changed = true;
                }
            }
        }

        // Engine-list lights: follow the engine's on/off state and (beyond
        // FollowFadeRatio) its brightness. Brief lights -- explosions (run35:
        // "Omni001" < "p-AttachLight" < "MoveHelper", radius 1536, fade 7.6-9.8),
        // muzzle flashes, plasma bolts -- used to stay at the fade sampled by
        // the ~1 s poll until the next poll; a light the engine switched off
        // is now dropped the same frame.
        if (l.posSource == 2 && (fadeRatio > 0.0f || sanity)) {
            LiveLightState live;
            if (ReadLiveLightGuarded(l.liveLight, false, &live) && live.valid) {
                // No parent-node test here: the Pip-Boy / power-armour lights
                // are parentless by design (see AppendEngineListLights).
                const bool off = !(live.dimmer > 0.001f) || !std::isfinite(live.dimmer) ||
                                 (honourState && live.chainCulled);
                if (off != l.suppressed) {
                    l.suppressed = off;
                    switched = true;
                }
                if (!off && fadeRatio > 0.0f && l.fade > 0.0f) {
                    const float f = (std::min)(live.dimmer, 100.0f);
                    if (f > l.fade * fadeRatio || f * fadeRatio < l.fade) {
                        l.fade = f;
                        changed = true;
                    }
                }
            }
        }

        float p[3], d[3];
        bool hasDir = false;
        if (!ReadWorldGuarded(l.liveLight, l.isSpotLight, p, d, &hasDir)) { take(); continue; }
        if (l.atRest) ReadRestPosition(l.liveLight, p);
        if (p[0] == 0.0f && p[1] == 0.0f && p[2] == 0.0f) { take(); continue; }
        const float nx = p[1], ny = p[0], nz = p[2];  // X/Y swap
        const float dx = nx - l.position[0], dy = ny - l.position[1], dz = nz - l.position[2];
        // A world transform that jumped more than 8192 units in one follow
        // step was reset (node detached / re-attached, origin-relative for a
        // frame), not moved: keep the last good position.
        if (dx * dx + dy * dy + dz * dz > 8192.0f * 8192.0f) { take(); continue; }
        if (sanity && havePlayer && maxDist > 0.0f && l.posSource == 2) {
            const float px = p[0] - player[0], py = p[1] - player[1], pz = p[2] - player[2];
            if (px * px + py * py + pz * pz > maxDist * maxDist) { take(); continue; }
        }
        bool shifted = dx * dx + dy * dy + dz * dz > min2;
        if (l.isSpotLight && hasDir) {
            const float turned[3] = { d[1], d[0], d[2] };
            if (LightFollow::Turned(turned, l.spotDirection)) {
                l.spotDirection[0] = d[1];
                l.spotDirection[1] = d[0];
                l.spotDirection[2] = d[2];
                shifted = true;
            }
        }
        if (FixtureLights::Follow(l.liveLight, &l.fixture, minMove)) shifted = true;
        if (shifted) {
            l.position[0] = nx;
            l.position[1] = ny;
            l.position[2] = nz;
            changed = true;
        }
        take();
    }
    return switched;
}
