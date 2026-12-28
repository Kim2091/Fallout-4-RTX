#include "projected_decals.h"

#include "asset_keys.h"
#include "bs_extraction.h"
#include "config.h"
#include "decal_cut.h"
#include "game_addresses.h"
#include "material_layers.h"
#include "remix_api.h"
#include "remix_renderer.h"
#include "semantic_capture.h"
#include "f4se/NiTextures.h"
#include "f4se/PluginAPI.h"  // _MESSAGE

#include <windows.h>
#include <intrin.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;
double MsSince(Clock::time_point t) { return std::chrono::duration<double, std::milli>(Clock::now() - t).count(); }

// ---- The game's memory ------------------------------------------------------------------------------------------------
// The main scene node (GameAddr::ShadowSceneNodeSingleton) lists every living decal: a decal enters when it is made and leaves
// when it is destroyed; the camera only marks it. The same places in 1.10.163, 1.10.984 and 1.11.240.
namespace List {
constexpr uintptr_t kArray = 0x1D8, kCapacity = 0x1E0, kCount = 0x1E8, kLock = 0x1F0;
}
namespace Entry {
constexpr uintptr_t kTextures = 0x10;        // ten handles
constexpr uintptr_t kAxes = 0x70;            // three rows of four floats
constexpr uintptr_t kOrigin = 0xA0, kSize = 0xB0, kStrength = 0xC0;
constexpr uintptr_t kStencil = 0xC4;         // not 0: on a thing that moves, and the box is in that thing's space
constexpr uintptr_t kQuarter = 0xC6, kMultiply = 0xC8;
constexpr int kTextureCount = 10;
}
namespace Handle {
constexpr uintptr_t kState = 0x0C, kTexture = 0x20;   // state 3 or 4 of the three bits: loaded
}
constexpr uintptr_t kRefCount = 0x08;

constexpr uint32_t kMostInList = 16384;
constexpr int kUsedTextures = 3;                          // colour, normal, specular and gloss
constexpr int kTextureSlots[kUsedTextures] = { 0, 1, 7 };

struct Raw {
    uintptr_t ptr;
    uint32_t  index;
    bool      hold;        // in: take references on the textures
    bool      found;       // out: still at that place in the list, and readable
    bool      ready;       // all textures are loaded
    float     axis[3][3], origin[3], size[3], strength;
    uint16_t  stencil;
    uint8_t   quarter, multiply;
    uintptr_t texture[kUsedTextures];   // with a reference of ours when held
    bool      held;
};

uintptr_t ReadPtrGuarded(uintptr_t at) {
    __try { return *reinterpret_cast<const uintptr_t*>(at); } __except (1) { return 0; }
}

// The game holds this lock only for a few instructions. If it is taken for longer the caller comes back later.
bool TryLock(volatile long* lock) {
    for (int i = 0; i < 200; ++i) {
        if (_InterlockedCompareExchange(lock, 1, 0) == 0) return true;
        _mm_pause();
    }
    return false;
}

enum class Read { Ok, Busy, Bad };

// Reads the addresses of all living decals. Nothing behind them is touched.
Read ReadList(uintptr_t node, uintptr_t* out, uint32_t* count) {
    *count = 0;
    __try {
        volatile long* lock = reinterpret_cast<volatile long*>(node + List::kLock);
        if (!TryLock(lock)) return Read::Busy;
        Read result = Read::Bad;
        __try {
            const uintptr_t data = *reinterpret_cast<const uintptr_t*>(node + List::kArray);
            const uint32_t capacity = *reinterpret_cast<const uint32_t*>(node + List::kCapacity);
            const uint32_t n = *reinterpret_cast<const uint32_t*>(node + List::kCount);
            if (n == 0) {
                result = Read::Ok;
            } else if (data && n <= capacity && capacity < 0x1000000) {
                const uint32_t take = n < kMostInList ? n : kMostInList;
                memcpy(out, reinterpret_cast<const void*>(data), (size_t)take * sizeof(uintptr_t));
                *count = take;
                result = Read::Ok;
            }
        } __finally {
            _InterlockedExchange(lock, 0);
        }
        return result;
    } __except (1) {
        *count = 0;
        return Read::Bad;
    }
}

void ReadEntry(uintptr_t p, Raw& r) {
    memcpy(r.origin, reinterpret_cast<const void*>(p + Entry::kOrigin), sizeof(r.origin));
    memcpy(r.size, reinterpret_cast<const void*>(p + Entry::kSize), sizeof(r.size));
    for (int i = 0; i < 3; ++i) memcpy(r.axis[i], reinterpret_cast<const void*>(p + Entry::kAxes + 16 * i), sizeof(r.axis[i]));
    r.strength = *reinterpret_cast<const float*>(p + Entry::kStrength);
    r.stencil  = *reinterpret_cast<const uint16_t*>(p + Entry::kStencil);
    r.quarter  = *reinterpret_cast<const uint8_t*>(p + Entry::kQuarter);
    r.multiply = *reinterpret_cast<const uint8_t*>(p + Entry::kMultiply);
    // As the game: the colour texture must be there, and every texture it has must be loaded.
    const uintptr_t* handles = reinterpret_cast<const uintptr_t*>(p + Entry::kTextures);
    r.ready = handles[0] != 0;
    for (int i = 0; i < Entry::kTextureCount && r.ready; ++i) {
        if (!handles[i]) continue;
        const uint32_t state = (*reinterpret_cast<const uint32_t*>(handles[i] + Handle::kState) >> 28) & 7u;
        if (state != 3 && state != 4) r.ready = false;
    }
    for (int k = 0; k < kUsedTextures; ++k) {
        const uintptr_t h = handles[kTextureSlots[k]];
        r.texture[k] = (r.ready && h) ? *reinterpret_cast<const uintptr_t*>(h + Handle::kTexture) : 0;
    }
    if (!r.texture[0]) r.ready = false;
    if (r.hold && r.ready && r.stencil == 0) {
        // The decal keeps its textures alive while we hold the list's lock; from here on our reference does.
        for (int k = 0; k < kUsedTextures; ++k)
            if (r.texture[k]) _InterlockedIncrement(reinterpret_cast<volatile long*>(r.texture[k] + kRefCount));
        r.held = true;
    }
}

// Reads the wanted decals, all under one hold of the list's lock: the list has a reference on each of its decals, so none can
// go away meanwhile. One that cannot be read is skipped on its own.
Read ReadEntries(uintptr_t node, Raw* want, uint32_t n) {
    __try {
        volatile long* lock = reinterpret_cast<volatile long*>(node + List::kLock);
        if (!TryLock(lock)) return Read::Busy;
        __try {
            const uintptr_t data = *reinterpret_cast<const uintptr_t*>(node + List::kArray);
            const uint32_t count = *reinterpret_cast<const uint32_t*>(node + List::kCount);
            for (uint32_t i = 0; i < n; ++i) {
                Raw& r = want[i];
                if (!data || r.index >= count || reinterpret_cast<const uintptr_t*>(data)[r.index] != r.ptr) continue;
                __try {
                    ReadEntry(r.ptr, r);
                    r.found = true;
                } __except (1) {
                }
            }
        } __finally {
            _InterlockedExchange(lock, 0);
        }
        return Read::Ok;
    } __except (1) {
        return Read::Bad;
    }
}

// As NiPointer lets go: the last one destroys the object through its second virtual function.
void ReleaseTexture(uintptr_t obj) {
    if (!obj) return;
    __try {
        if (_InterlockedDecrement(reinterpret_cast<volatile long*>(obj + kRefCount)) == 0) {
            using Delete_t = void(__fastcall*)(uintptr_t);
            const uintptr_t vtbl = *reinterpret_cast<const uintptr_t*>(obj);
            reinterpret_cast<Delete_t>(*reinterpret_cast<const uintptr_t*>(vtbl + 8))(obj);
        }
    } __except (1) {
    }
}

// ---- The surfaces the plugin sent to Remix ----------------------------------------------------------------------------
constexpr float  kCellSize = 1024.0f;
constexpr int    kMostCells = 64;                       // a larger surface goes to the list that every decal looks at
constexpr size_t kMostSurfaceBytes = 384ull << 20;

struct Shape {
    std::vector<std::array<float, 3>>   positions;
    std::vector<std::array<int16_t, 3>> normals;
    std::vector<uint16_t> short_;
    std::vector<uint32_t> long_;
    float low[3], high[3];
    size_t bytes = 0;
    ~Shape();
};
struct Surface {
    std::shared_ptr<const Shape> shape;
    uint64_t content = 0;
    float toWorld[3][4];       // the game's axes
    DecalCut::Bounds bounds;
    int cell[4] = {};          // x0, y0, x1, y1
    bool wide = false;
};
struct Place {                 // the bounds lie beside the name, so that looking through a full cell is quick
    uint64_t hash;
    DecalCut::Bounds bounds;
};
struct Cell {
    std::vector<Place> surfaces;
    uint32_t changes = 0;
};
struct Finished {
    uintptr_t ptr = 0;
    uint64_t id = 0, serial = 0;
    uint32_t generation = 0;
    float ms = 0.0f;
    bool full = true;           // false: stopped at the triangle limit
    DecalCut::Result cut;
};

// g_mutex guards the four maps, the results and the counters below. Nothing is called with it held that takes another lock.
std::mutex g_mutex;
std::unordered_map<uint64_t, Surface> g_surfaces;
std::unordered_map<uint64_t, std::weak_ptr<const Shape>> g_shapes;
std::unordered_map<uint64_t, Cell> g_cells;
std::vector<Place> g_wide;
uint32_t g_wideChanges = 0;
uint64_t g_surfaceSerial = 0;
uint32_t g_surfacesRefused = 0;
std::vector<Finished> g_finished;
std::atomic<size_t>   g_shapeBytes{ 0 };
std::atomic<uint32_t> g_generation{ 1 };
std::atomic<bool>     g_resetWanted{ false };

Shape::~Shape() { g_shapeBytes.fetch_sub(bytes, std::memory_order_relaxed); }

uint64_t CellKey(int x, int y) { return ((uint64_t)(uint32_t)x << 32) | (uint32_t)y; }
int CellOf(float v) { return (int)std::floor(v / kCellSize); }

void TouchLocked(const Surface& s, uint64_t hash, bool add) {
    ++g_surfaceSerial;
    const auto edit = [&](std::vector<Place>& list) {
        if (add) { list.push_back({ hash, s.bounds }); return; }
        const auto it = std::find_if(list.begin(), list.end(), [hash](const Place& p) { return p.hash == hash; });
        if (it != list.end()) { *it = list.back(); list.pop_back(); }
    };
    if (s.wide) { edit(g_wide); ++g_wideChanges; return; }
    for (int x = s.cell[0]; x <= s.cell[2]; ++x)
        for (int y = s.cell[1]; y <= s.cell[3]; ++y) {
            Cell& c = g_cells[CellKey(x, y)];   // an empty one stays, for its count
            edit(c.surfaces);
            ++c.changes;
        }
}

void RemoveLocked(uint64_t hash) {
    const auto it = g_surfaces.find(hash);
    if (it == g_surfaces.end()) return;
    TouchLocked(it->second, hash, false);
    const uint64_t content = it->second.content;
    g_surfaces.erase(it);
    const auto sh = g_shapes.find(content);
    if (sh != g_shapes.end() && sh->second.expired()) g_shapes.erase(sh);
}

// What a projected decal lies on: solid, still, of the full world.
bool Carries(const ExtractedMesh& m) {
    return !m.isDecal && !m.alphaBlendEnabled && !m.alphaTestEnabled && !m.animatedAlpha && !m.isEffect && !m.isParticleSystem &&
           !m.isWater && !m.isGlass && !m.isWetFilm && !m.isLODChunk && !m.hasSkinning && !m.isViewModel && !m.isActorAttached &&
           !m.windTree && !m.grassWind && !m.extraInstances && !m.vertices.empty() && m.indices.size() >= 3;
}

uint64_t ContentOf(const ExtractedMesh& m) {
    uint64_t h = 0x9E3779B97F4A7C15ULL ^ m.vertices.size() ^ ((uint64_t)m.indices.size() << 32);
    const auto mix = [&h](uint64_t v) { h = (h ^ v) * 0xFF51AFD7ED558CCDULL; h ^= h >> 32; };
    static_assert(offsetof(remixapi_HardcodedVertex, normal) == 12, "position and normal lie together");
    for (const auto& v : m.vertices) {
        uint64_t w[3];
        memcpy(w, v.position, sizeof(w));
        mix(w[0]); mix(w[1]); mix(w[2]);
    }
    for (size_t i = 0; i + 1 < m.indices.size(); i += 2) mix(((uint64_t)m.indices[i] << 32) | m.indices[i + 1]);
    if (m.indices.size() & 1) mix(m.indices.back());
    return h;
}

std::shared_ptr<const Shape> MakeShape(const ExtractedMesh& m) {
    auto s = std::make_shared<Shape>();
    const size_t n = m.vertices.size();
    s->positions.resize(n);
    s->normals.resize(n);
    for (int k = 0; k < 3; ++k) { s->low[k] = INFINITY; s->high[k] = -INFINITY; }
    for (size_t i = 0; i < n; ++i) {
        const auto& v = m.vertices[i];
        for (int k = 0; k < 3; ++k) {
            const float p = v.position[k];
            if (!std::isfinite(p)) return nullptr;
            s->positions[i][k] = p;
            s->low[k] = (std::min)(s->low[k], p);
            s->high[k] = (std::max)(s->high[k], p);
            const float q = std::isfinite(v.normal[k]) ? (std::clamp)(v.normal[k], -1.0f, 1.0f) : 0.0f;
            s->normals[i][k] = (int16_t)std::lround(q * 32767.0f);
        }
    }
    if (n <= 65536) {
        s->short_.resize(m.indices.size());
        for (size_t i = 0; i < m.indices.size(); ++i) {
            if (m.indices[i] >= n) return nullptr;
            s->short_[i] = (uint16_t)m.indices[i];
        }
    } else {
        s->long_ = m.indices;
    }
    s->bytes = n * 18 + s->short_.size() * 2 + s->long_.size() * 4;
    g_shapeBytes.fetch_add(s->bytes, std::memory_order_relaxed);
    return s;
}

DecalCut::Bounds WorldBounds(const float low[3], const float high[3], const float m[3][4]) {
    DecalCut::Bounds b;
    for (int r = 0; r < 3; ++r) {
        float mid = m[r][3], half = 0.0f;
        for (int c = 0; c < 3; ++c) {
            mid += m[r][c] * 0.5f * (low[c] + high[c]);
            half += std::fabs(m[r][c]) * 0.5f * (high[c] - low[c]);
        }
        b.low[r] = mid - half;
        b.high[r] = mid + half;
    }
    return b;
}

// ---- The decals (game thread only) ------------------------------------------------------------------------------------
constexpr int      kPollEvery = 8;              // frames between two looks at the list
constexpr uint32_t kNewPerPoll = 256, kLoadingPerPoll = 64, kKnownPerPoll = 128, kPictureChecksPerPoll = 16;
constexpr int      kCutsPerFrame = 8, kSubmitsPerFrame = 4, kSubmitTriesPerFrame = 12, kCutsAtOnce = 24, kLooksPerPoll = 200;
constexpr size_t   kMostTriangles = 20000;      // of one decal
constexpr float    kLift = 0.1f;                // units above the surface
constexpr float    kLargest = 8192.0f;
constexpr int      kStrengthSteps = 16;
constexpr double   kSettleMs = 1000.0;
constexpr uint64_t kIdBase = 0xDECA5E7500000000ULL;

struct Decal {
    uint64_t id = 0;
    Raw raw{};                      // texture: our references while raw.held
    DecalCut::Box box;
    DecalCut::Bounds bounds;
    int      strength = 0;          // 0..kStrengthSteps
    uint32_t epoch = 0;
    bool     moving = false, unusable = false, inRange = true;
    uint32_t cellSum = 0;           // changes of the surfaces around it, as last seen
    bool     cellSeen = false, unsettled = false;
    Clock::time_point changedAt;
    uint64_t under = 0;             // which surfaces the last cut was made of
    bool     needCut = false, cutting = false, waiting = false, shown = false, empty = false;
    uint64_t serial = 0;            // of the last cut that was started
    DecalCut::Result cut;           // waits for its textures or its turn
    uint64_t picture = 0;           // colour texture it was sent with
    uint32_t triangles = 0;
    uint8_t  failures = 0;
    float    distance = 0.0f;
};

std::unordered_map<uintptr_t, Decal> s_decals;
std::vector<uintptr_t> s_toCut, s_toSend;
size_t    s_nextCut = 0;
uintptr_t s_node = 0;
uint32_t  s_epoch = 0, s_tick = 0, s_nextKnown = 0, s_nextPicture = 0, s_material = 0;
uint64_t  s_nextId = 1, s_serial = 1, s_seenSurfaces = ~0ull;
int       s_inFlight = 0;
bool      s_on = false, s_wasOff = false;

struct Counts {
    uint64_t cuts = 0, sent = 0, failed = 0, busy = 0, unreadable = 0, limited = 0, polls = 0, frames = 0;
    double   cutMs = 0.0, frameMs = 0.0, worstMs = 0.0;
} s_count;
Clock::time_point s_logged;
uint64_t s_loggedState = 0;

void LetGo(Raw& r) {
    if (!r.held) return;
    for (uintptr_t t : r.texture) ReleaseTexture(t);
    r.held = false;
}

void Hide(Decal& d) {
    if (d.shown) RemixRenderer::ReleaseDrawable(d.id);
    d.shown = false;
    d.waiting = false;
    d.triangles = 0;
    d.cut = {};
}

void Drop(Decal& d) {
    Hide(d);
    LetGo(d.raw);
}

void DropAll() {
    for (auto& [ptr, d] : s_decals) Drop(d);
    s_decals.clear();
    s_toCut.clear();
    s_toSend.clear();
    s_nextCut = 0;
    s_seenSurfaces = ~0ull;
}

bool SameDecal(const Raw& a, const Raw& b) {
    return memcmp(a.axis, b.axis, sizeof(a.axis)) == 0 && memcmp(a.origin, b.origin, sizeof(a.origin)) == 0 &&
           memcmp(a.size, b.size, sizeof(a.size)) == 0 && a.stencil == b.stencil && a.quarter == b.quarter;
}

int StrengthOf(float v) {
    if (!(v > 0.0f)) return 0;
    return (std::max)(1, (int)std::lround((std::min)(v, 1.0f) * kStrengthSteps));
}

void Add(const Raw& r) {
    Decal d;
    d.id = kIdBase | (s_nextId++ & 0xFFFFFFFFull);
    d.raw = r;
    d.epoch = s_epoch;
    d.moving = r.stencil != 0;
    memcpy(d.box.axis, r.axis, sizeof(r.axis));
    memcpy(d.box.origin, r.origin, sizeof(r.origin));
    memcpy(d.box.size, r.size, sizeof(r.size));
    d.box.quarter = r.quarter <= 3 ? r.quarter : DecalCut::kWholeTexture;
    d.unusable = !DecalCut::Sane(d.box, kLargest);
    if (d.unusable) ++s_count.unreadable;
    else d.bounds = DecalCut::BoundsOf(d.box);
    d.strength = StrengthOf(r.strength);
    s_decals.emplace(r.ptr, std::move(d));
}

bool Usable(const Decal& d) { return d.raw.held && !d.moving && !d.unusable && d.failures < 4; }

// The surfaces under a decal, and a number that says which they are. g_mutex held.
uint64_t SurfacesUnderLocked(const DecalCut::Bounds& b, std::vector<uint64_t>& out) {
    out.clear();
    const auto look = [&](const std::vector<Place>& list) {
        for (const Place& p : list) if (DecalCut::Overlap(b, p.bounds)) out.push_back(p.hash);
    };
    for (int x = CellOf(b.low[0]); x <= CellOf(b.high[0]); ++x)
        for (int y = CellOf(b.low[1]); y <= CellOf(b.high[1]); ++y) {
            const auto it = g_cells.find(CellKey(x, y));
            if (it != g_cells.end()) look(it->second.surfaces);
        }
    look(g_wide);
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    uint64_t sum = 1;
    const auto mix = [&sum](uint64_t v) { sum = (sum ^ v) * 0xFF51AFD7ED558CCDULL; sum ^= sum >> 32; };
    for (uint64_t h : out) {
        const Surface& s = g_surfaces.at(h);
        mix(h);
        mix(s.content);
        uint64_t w[6];
        memcpy(w, s.toWorld, sizeof(w));
        for (uint64_t v : w) mix(v);
    }
    return sum;
}

uint32_t CellSumLocked(const DecalCut::Bounds& b) {
    uint32_t sum = g_wideChanges;
    for (int x = CellOf(b.low[0]); x <= CellOf(b.high[0]); ++x)
        for (int y = CellOf(b.low[1]); y <= CellOf(b.high[1]); ++y) {
            const auto it = g_cells.find(CellKey(x, y));
            if (it != g_cells.end()) sum += it->second.changes;
        }
    return sum;
}

// Which decals lie on something that came, went or was replaced. A place that is still loading is left until it has been quiet
// for one look, or for a second at most.
void CheckSurfaces() {
    static std::vector<uint64_t> under;
    std::lock_guard<std::mutex> lock(g_mutex);
    const bool changed = s_seenSurfaces != g_surfaceSerial;
    s_seenSurfaces = g_surfaceSerial;
    const auto now = Clock::now();
    int looks = 0;
    for (auto& [ptr, d] : s_decals) {
        if (!Usable(d) || (!changed && !d.unsettled && d.cellSeen)) continue;
        const uint32_t sum = CellSumLocked(d.bounds);
        if (!d.cellSeen) {           // a new decal: what is there now will do
            d.cellSeen = true;
            d.cellSum = sum;
            d.needCut = true;
            continue;
        }
        if (sum != d.cellSum) {
            d.cellSum = sum;
            if (!d.unsettled) d.changedAt = now;
            d.unsettled = true;
            if (std::chrono::duration<double, std::milli>(now - d.changedAt).count() < kSettleMs) continue;
            if (looks >= kLooksPerPoll) continue;
            d.changedAt = now;
        } else if (!d.unsettled || looks >= kLooksPerPoll) {
            continue;   // the rest on the next look
        } else {
            d.unsettled = false;
        }
        ++looks;
        if (SurfacesUnderLocked(d.bounds, under) != d.under) d.needCut = true;
    }
}

// Nearest first, and at most [Decals] MaxShown. One that is shown keeps its place until another is clearly nearer.
void ChooseNearest() {
    static std::vector<std::pair<float, Decal*>> order;
    order.clear();
    float at[3] = {};
    BsExtraction::GetPlayerPosition(at[0], at[1], at[2]);
    s_toCut.clear();
    s_nextCut = 0;
    for (auto& [ptr, d] : s_decals) {
        if (!Usable(d)) continue;
        float sq = 0.0f;
        for (int k = 0; k < 3; ++k) sq += (d.box.origin[k] - at[k]) * (d.box.origin[k] - at[k]);
        d.distance = sq;
        order.push_back({ d.shown ? sq * 0.8f : sq, &d });
    }
    const size_t most = g_config.projectedDecalsMax;
    if (order.size() > most) {
        const auto nearer = [](const auto& a, const auto& b) { return a.first < b.first; };
        std::nth_element(order.begin(), order.begin() + most, order.end(), nearer);
    }
    for (size_t i = 0; i < order.size(); ++i) {
        Decal& d = *order[i].second;
        const bool in = i < most;
        if (in && !d.inRange) d.needCut = true;
        if (!in && d.inRange) { Hide(d); d.empty = false; }
        d.inRange = in;
        if (in && d.needCut && !d.cutting) s_toCut.push_back(d.raw.ptr);
    }
    std::sort(s_toCut.begin(), s_toCut.end(), [](uintptr_t a, uintptr_t b) { return s_decals.at(a).distance < s_decals.at(b).distance; });
}

uint64_t Picture(NiTexture* t, const char* slot, ID3D11Device* device, TextureSupply& supply, TexturePostProcess pp, uint8_t floor,
                 bool* pending, bool pixels) {
    if (!t) return 0;
    return BsExtraction::ExtractMaterialTexture(t, slot, device, supply, pp, floor, 0, 0xFFFFFFu, nullptr, 0.0f, pending, pixels);
}

void Poll(ID3D11Device* device) {
    ++s_count.polls;
    const uintptr_t at = GameAddr::Addr(GameAddr::ShadowSceneNodeSingleton);
    const uintptr_t node = at ? ReadPtrGuarded(at) : 0;
    if (node != s_node) {
        DropAll();
        s_node = node;
    }
    if (!node) return;

    static std::vector<uintptr_t> list(kMostInList);
    static std::vector<Raw> want;
    uint32_t n = 0;
    const Read got = ReadList(node, list.data(), &n);
    if (got == Read::Busy) { ++s_count.busy; return; }
    if (got == Read::Bad) { ++s_count.unreadable; return; }

    ++s_epoch;
    want.clear();
    uint32_t fresh = 0, loading = 0;
    for (uint32_t i = 0; i < n; ++i) {
        const auto it = s_decals.find(list[i]);
        if (it != s_decals.end()) {
            Decal& d = it->second;
            d.epoch = s_epoch;
            if (!d.raw.held && !d.moving && !d.unusable && loading < kLoadingPerPoll) {
                ++loading;
                Raw r{};
                r.ptr = list[i]; r.index = i; r.hold = true;
                want.push_back(r);
            }
        } else if (list[i] && fresh < kNewPerPoll) {
            ++fresh;
            Raw r{};
            r.ptr = list[i]; r.index = i; r.hold = true;
            want.push_back(r);
        }
    }
    for (auto it = s_decals.begin(); it != s_decals.end();) {
        if (it->second.epoch == s_epoch) { ++it; continue; }
        Drop(it->second);
        it = s_decals.erase(it);
    }
    // Some of the known ones in turn: strength (they fade at the end), textures that finished loading, and whether the address
    // still means the same decal.
    for (uint32_t k = 0; k < (std::min)(n, kKnownPerPoll); ++k) {
        const uint32_t i = s_nextKnown++ % n;
        const auto it = s_decals.find(list[i]);
        if (it == s_decals.end()) continue;
        Raw r{};
        r.ptr = list[i]; r.index = i; r.hold = !it->second.raw.held;
        want.push_back(r);
    }
    if (!want.empty()) {
        const Read entries = ReadEntries(node, want.data(), (uint32_t)want.size());
        if (entries == Read::Busy) ++s_count.busy;
        else if (entries == Read::Bad) ++s_count.unreadable;
    }
    for (Raw& r : want) {
        if (!r.found) { LetGo(r); continue; }
        const auto it = s_decals.find(r.ptr);
        if (it == s_decals.end()) { Add(r); continue; }
        Decal& d = it->second;
        if (!SameDecal(d.raw, r)) {
            // Another decal at the same address.
            Drop(d);
            s_decals.erase(it);
            LetGo(r);
            continue;   // read as a new one on the next look
        }
        if (d.raw.held && r.ready && memcmp(d.raw.texture, r.texture, sizeof(r.texture)) != 0) {
            LetGo(d.raw);   // other textures now: held again on its next turn
            d.needCut = true;
        } else if (r.held && !d.raw.held) {
            d.raw = r;
            d.needCut = true;
            r.held = false;   // the reference moved over
        }
        LetGo(r);
        const int strength = StrengthOf(r.strength);
        if (strength != d.strength) {
            d.strength = strength;
            d.needCut = true;
        }
    }
    // A decal whose texture became sharper since, or whose material settings changed, is sent again.
    TextureSupply unused;
    const TexturePostProcess pp = TexturePostProcess::DiffuseBC1Alpha;
    for (uint32_t k = 0; k < (std::min)(n, kPictureChecksPerPoll); ++k) {
        const auto it = s_decals.find(list[s_nextPicture++ % n]);
        if (it == s_decals.end() || !it->second.shown || !it->second.raw.held) continue;
        bool pending = false;
        const uint64_t now = Picture((NiTexture*)it->second.raw.texture[0], "diffuse", device, unused, pp, 0, &pending, false);
        if (!pending && now != 0 && now != it->second.picture) it->second.needCut = true;
    }
    const uint32_t material = SemanticCapture::MaterialReresolveCount();
    if (material != s_material) {
        s_material = material;
        for (auto& [ptr, d] : s_decals) d.needCut = d.needCut || d.shown;
    }
    CheckSurfaces();
    ChooseNearest();
}

void StartCuts() {
    static std::vector<uint64_t> under;
    for (int started = 0; started < kCutsPerFrame && s_nextCut < s_toCut.size();) {
        if (s_inFlight >= kCutsAtOnce || BsExtraction::MeshWorkQueueSaturated()) return;
        const uintptr_t ptr = s_toCut[s_nextCut++];
        const auto it = s_decals.find(ptr);
        if (it == s_decals.end()) continue;
        Decal& d = it->second;
        if (!d.needCut || d.cutting || !d.inRange || !Usable(d)) continue;
        struct Piece {
            std::shared_ptr<const Shape> shape;
            float toWorld[3][4];
        };
        auto pieces = std::make_shared<std::vector<Piece>>();
        uint32_t generation;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            generation = g_generation.load(std::memory_order_relaxed);
            d.under = SurfacesUnderLocked(d.bounds, under);
            pieces->resize(under.size());
            for (size_t i = 0; i < under.size(); ++i) {
                const Surface& s = g_surfaces.at(under[i]);
                (*pieces)[i].shape = s.shape;
                memcpy((*pieces)[i].toWorld, s.toWorld, sizeof(s.toWorld));
            }
        }
        d.needCut = false;
        if (pieces->empty() || d.strength == 0) {
            Hide(d);
            d.empty = true;
            continue;
        }
        const uint64_t serial = ++s_serial;
        const bool queued = BsExtraction::EnqueueMeshWork([box = d.box, pieces, ptr, id = d.id, serial, generation] {
            const auto t0 = Clock::now();
            Finished f;
            f.ptr = ptr; f.id = id; f.serial = serial; f.generation = generation;
            try {
            for (const Piece& p : *pieces) {
                DecalCut::Surface s;
                s.positions = reinterpret_cast<const float(*)[3]>(p.shape->positions.data());
                s.normals = reinterpret_cast<const int16_t(*)[3]>(p.shape->normals.data());
                s.corners = p.shape->positions.size();
                s.short_ = p.shape->short_.empty() ? nullptr : p.shape->short_.data();
                s.long_ = p.shape->long_.empty() ? nullptr : p.shape->long_.data();
                s.indices = s.short_ ? p.shape->short_.size() : p.shape->long_.size();
                memcpy(s.toWorld, p.toWorld, sizeof(s.toWorld));
                if (!DecalCut::Cut(box, s, kLift, kMostTriangles, f.cut)) { f.full = false; break; }
            }
            } catch (const std::bad_alloc&) {   // out of memory: nothing to show, but the count of running cuts stays right
                f.cut = {};
                f.full = false;
            }
            f.ms = (float)MsSince(t0);
            std::lock_guard<std::mutex> lock(g_mutex);
            g_finished.push_back(std::move(f));
        });
        if (!queued) { d.needCut = true; return; }
        d.cutting = true;
        d.serial = serial;
        ++s_inFlight;
        ++started;
    }
}

void TakeFinished() {
    static std::vector<Finished> done;
    done.clear();
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        done.swap(g_finished);
    }
    for (Finished& f : done) {
        s_inFlight = (std::max)(0, s_inFlight - 1);
        ++s_count.cuts;
        s_count.cutMs += f.ms;
        if (!f.full) ++s_count.limited;
        const auto it = s_decals.find(f.ptr);
        if (it == s_decals.end() || it->second.id != f.id || it->second.serial != f.serial) continue;
        Decal& d = it->second;
        d.cutting = false;
        if (f.generation != g_generation.load(std::memory_order_relaxed)) { d.needCut = true; continue; }
        if (!d.inRange) continue;
        d.empty = f.cut.indices.empty();
        if (d.empty) { Hide(d); continue; }
        d.cut = std::move(f.cut);
        if (!d.waiting) s_toSend.push_back(f.ptr);
        d.waiting = true;
    }
}

const char* NameOf(uintptr_t texture) {
    const char* n = texture ? reinterpret_cast<NiTexture*>(texture)->name.c_str() : nullptr;
    return n ? n : "";
}

enum class Sent { Yes, Later, Never };

Sent Send(Decal& d, ID3D11Device* device) {
    NiTexture* const colour = (NiTexture*)d.raw.texture[0];
    NiTexture* const normal = (NiTexture*)d.raw.texture[1];
    NiTexture* const gloss = g_config.roughnessMapsEnabled ? (NiTexture*)d.raw.texture[2] : nullptr;
    const bool native = g_config.specGlossNative && RemixAPI::SupportsSpecGlossMaterials();
    // Puddles are as smooth as their picture says: only a small floor, not the one of mesh decals.
    const uint8_t floor = (uint8_t)((std::min)(g_config.roughnessMapFloor, 0.05f) * 255.0f + 0.5f);
    const TexturePostProcess glossPp = native ? TexturePostProcess::SpecGlossRaw : TexturePostProcess::InvertRGB;
    const uint8_t baked = native ? 0 : floor;

    ExtractedMesh mesh{};
    TextureSupply supply;
    for (const bool pixels : { false, true }) {   // first until everything is decoded, then for real
        bool pending[3] = {};
        mesh.diffuseTextureHash = Picture(colour, "diffuse", device, supply, TexturePostProcess::DiffuseBC1Alpha, 0, &pending[0], pixels);
        mesh.normalTextureHash = Picture(normal, "normal", device, supply, TexturePostProcess::Octahedral, 0, &pending[1], pixels);
        mesh.roughnessTextureHash = Picture(gloss, "roughness", device, supply, glossPp, baked, &pending[2], pixels);
        if (pending[0] || pending[1] || pending[2]) return Sent::Later;
        if (mesh.diffuseTextureHash == 0) return Sent::Never;
    }
    BsExtraction::NoteCutoutTexture(mesh.diffuseTextureHash);

    mesh.hash = d.id;
    strncpy_s(mesh.debugName, "projected decal", _TRUNCATE);
    strncpy_s(mesh.debugTexture, NameOf(d.raw.texture[0]), _TRUNCATE);
    if (g_config.stableMaterialKeys) {
        AssetKeys::MaterialName(NameOf(d.raw.texture[0]), NameOf(d.raw.texture[1]), NameOf(d.raw.texture[2]), mesh.materialAssetName);
    }

    // Corners are in the game's axes from the decal's middle. The game's x and y change places in Remix's world, as in
    // SemanticCapture::BuildRemixTransform.
    mesh.worldTransform[0][1] = mesh.worldTransform[1][0] = mesh.worldTransform[2][2] = 1.0f;
    mesh.worldTransform[0][3] = d.box.origin[1];
    mesh.worldTransform[1][3] = d.box.origin[0];
    mesh.worldTransform[2][3] = d.box.origin[2];
    const float strength = (float)d.strength / kStrengthSteps;
    mesh.vertices.resize(d.cut.corners.size());
    for (size_t i = 0; i < d.cut.corners.size(); ++i) {
        const DecalCut::Corner& c = d.cut.corners[i];
        remixapi_HardcodedVertex v = {};
        memcpy(v.position, c.position, sizeof(v.position));
        memcpy(v.normal, c.normal, sizeof(v.normal));
        memcpy(v.texcoord, c.uv, sizeof(v.texcoord));
        v.color = ((uint32_t)std::lround(c.fade * strength * 255.0f) << 24) | 0x00FFFFFFu;
        mesh.vertices[i] = v;
    }
    mesh.indices = std::move(d.cut.indices);
    d.triangles = (uint32_t)(mesh.indices.size() / 3);
    d.cut = {};

    // A layer over the surface, as a decal of a mesh. Never a light: the game's decals have none.
    mesh.isDecal = true;
    mesh.alphaBlendEnabled = true;
    mesh.srcColorBlendFactor = 6;   // VK_BLEND_FACTOR_SRC_ALPHA
    mesh.dstColorBlendFactor = 7;   // VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA
    mesh.vertexAlphaModulate = true;
    mesh.ignoreOpacityMicromap = true;
    mesh.wrapU = mesh.wrapV = false;
    mesh.geometryChanged = true;
    mesh.forceReplace = true;       // a new cut takes the old one's place in one step

    MaterialTable::Query q;
    q.tex = MaterialTable::Normalize(NameOf(d.raw.texture[0]));
    if (q.tex.compare(0, 5, "data\\") == 0) q.tex.erase(0, 5);
    q.flags = MaterialTable::kFlagDecal | MaterialTable::kFlagAlphaBlend | MaterialTable::kFlagSpecFlag;
    if (mesh.roughnessTextureHash != 0) {
        q.flags |= MaterialTable::kFlagSpecMap;
        if (native) {
            mesh.roughnessIsSpecGloss = true;
            mesh.roughnessMapFloor = floor;
            if (g_config.specAwareRoughness && g_config.specAwarePerTexel && RemixAPI::SupportsSpecRoughness()) {
                mesh.specRoughActive = true;
                mesh.specRoughExponent = g_config.specAwareGlossExponent;
            }
        }
        if (g_config.dielectricSpecular && RemixAPI::SupportsDielectricSpecular()) {
            // The game's level is the picture's red alone. Half of it is an ordinary surface (0.04).
            for (float& f : mesh.dielectricF0) f = 0.08f;
        }
    }
    MaterialSignals::Signals signals;
    signals.solid = true;
    mesh.layers = MaterialLayers::Resolve(q, nullptr, signals);

    d.picture = mesh.diffuseTextureHash;
    return RemixRenderer::QueueDrawable(d.id, std::move(mesh), std::move(supply)) == RemixRenderer::SubmitStatus::kQueued ? Sent::Yes : Sent::Never;
}

void SendSome(ID3D11Device* device) {
    size_t tries = (std::min)(s_toSend.size(), (size_t)kSubmitTriesPerFrame);
    int sent = 0;
    std::vector<uintptr_t> again;
    size_t i = 0;
    for (; i < tries && sent < kSubmitsPerFrame; ++i) {
        const auto it = s_decals.find(s_toSend[i]);
        if (it == s_decals.end() || !it->second.waiting) continue;
        Decal& d = it->second;
        if (!Usable(d) || !d.inRange) { d.waiting = false; d.needCut = true; continue; }
        const Sent r = Send(d, device);
        if (r == Sent::Later) { again.push_back(s_toSend[i]); continue; }
        d.waiting = false;
        if (r == Sent::Yes) {
            d.shown = true;
            ++sent;
            ++s_count.sent;
        } else {
            ++d.failures;
            ++s_count.failed;
            d.needCut = true;
        }
    }
    s_toSend.erase(s_toSend.begin(), s_toSend.begin() + i);
    s_toSend.insert(s_toSend.end(), again.begin(), again.end());   // to the back of the line
}

void Log() {
    if (MsSince(s_logged) < 10000.0) return;
    s_logged = Clock::now();
    uint32_t shown = 0, loading = 0, moving = 0, over = 0, empty = 0, broken = 0, busy = 0, multiply = 0;
    uint64_t triangles = 0;
    for (const auto& [ptr, d] : s_decals) {
        if (d.moving) ++moving;
        else if (d.unusable || d.failures >= 4) ++broken;
        else if (!d.raw.held) ++loading;
        else if (!d.inRange) ++over;
        else if (d.shown) ++shown;
        else if (d.empty) ++empty;
        else ++busy;
        if (d.shown) { triangles += d.triangles; multiply += d.raw.multiply ? 1 : 0; }
    }
    size_t surfaces;
    uint32_t refused;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        surfaces = g_surfaces.size();
        refused = g_surfacesRefused;
    }
    // Only when something is different.
    const uint64_t state = s_count.sent * 1000003ull + s_decals.size() * 8191ull + shown * 131ull + loading + moving * 17ull + over * 31ull + empty * 61ull;
    if (state != s_loggedState) {
        s_loggedState = state;
        _MESSAGE("FO4RemixPlugin: [Decals] %zu in the game: %u shown (%llu triangles, %u darkening ones), %u being prepared, %u waiting for their textures, "
                 "%u on moving things (not shown yet), %u with nothing under them, %u over the limit of %u, %u unusable",
                 s_decals.size(), shown, (unsigned long long)triangles, multiply, busy, loading, moving, empty, over, g_config.projectedDecalsMax, broken);
        _MESSAGE("FO4RemixPlugin: [Decals] %zu surfaces to cut (%.1f MB, %u left out); since the last line %llu cuts, %.2f ms each on a worker, %llu too large; "
                 "%llu sent, %llu failed; game thread %.4f ms per frame, %.2f ms at most; list busy %llu of %llu times, unreadable %llu",
                 surfaces, g_shapeBytes.load(std::memory_order_relaxed) / 1048576.0, refused, (unsigned long long)s_count.cuts,
                 s_count.cuts ? s_count.cutMs / (double)s_count.cuts : 0.0, (unsigned long long)s_count.limited, (unsigned long long)s_count.sent,
                 (unsigned long long)s_count.failed, s_count.frames ? s_count.frameMs / (double)s_count.frames : 0.0, s_count.worstMs,
                 (unsigned long long)s_count.busy, (unsigned long long)s_count.polls, (unsigned long long)s_count.unreadable);
    }
    s_count = {};
}

// Cuts still under way come back with an old generation and are dropped then.
void ClearSurfacesLocked() {
    g_surfaces.clear();
    g_shapes.clear();
    g_cells.clear();
    g_wide.clear();
    g_surfacesRefused = 0;
    ++g_surfaceSerial;
    g_generation.fetch_add(1, std::memory_order_relaxed);
}

}  // namespace

void ProjectedDecals::NoteSurface(uint64_t hash, const ExtractedMesh& mesh) {
    if (!g_config.projectedDecals) return;
    if (!Carries(mesh)) {
        if (!mesh.isDecal && !mesh.isEffect) NoteReleased(hash);   // it was solid before
        return;
    }
    Surface s;
    s.content = ContentOf(mesh);
    memcpy(s.toWorld[0], mesh.worldTransform[1], sizeof(s.toWorld[0]));   // Remix's y is the game's x
    memcpy(s.toWorld[1], mesh.worldTransform[0], sizeof(s.toWorld[1]));
    memcpy(s.toWorld[2], mesh.worldTransform[2], sizeof(s.toWorld[2]));
    for (const auto& row : s.toWorld) for (float v : row) if (!std::isfinite(v)) return;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        const auto it = g_surfaces.find(hash);
        if (it != g_surfaces.end() && it->second.content == s.content && memcmp(it->second.toWorld, s.toWorld, sizeof(s.toWorld)) == 0) return;
        const auto sh = g_shapes.find(s.content);
        if (sh != g_shapes.end()) s.shape = sh->second.lock();
        if (!s.shape && g_shapeBytes.load(std::memory_order_relaxed) > kMostSurfaceBytes) {
            ++g_surfacesRefused;
            RemoveLocked(hash);
            return;
        }
    }
    if (!s.shape) s.shape = MakeShape(mesh);   // the copy is made without the lock
    if (!s.shape) { NoteReleased(hash); return; }
    s.bounds = WorldBounds(s.shape->low, s.shape->high, s.toWorld);
    for (int k = 0; k < 2; ++k) {
        if (!(std::fabs(s.bounds.low[k]) < 1e7f && std::fabs(s.bounds.high[k]) < 1e7f)) { NoteReleased(hash); return; }
        s.cell[k] = CellOf(s.bounds.low[k]);
        s.cell[k + 2] = CellOf(s.bounds.high[k]);
    }
    s.wide = (int64_t)(s.cell[2] - s.cell[0] + 1) * (s.cell[3] - s.cell[1] + 1) > kMostCells;
    std::lock_guard<std::mutex> lock(g_mutex);
    RemoveLocked(hash);
    g_shapes[s.content] = s.shape;
    TouchLocked(s, hash, true);
    g_surfaces.emplace(hash, std::move(s));
}

void ProjectedDecals::NoteReleased(uint64_t hash) {
    if (!g_config.projectedDecals) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    RemoveLocked(hash);
}

void ProjectedDecals::NoteMoved(uint64_t hash) { NoteReleased(hash); }

void ProjectedDecals::NoteFailedSubmits(const std::vector<uint64_t>& hashes) {
    for (uint64_t h : hashes) {
        if ((h & 0xFFFFFFFF00000000ULL) != kIdBase) continue;
        for (auto& [ptr, d] : s_decals) {
            if (d.id != h) continue;
            RemixRenderer::ReleaseDrawable(h);   // a failed exchange leaves the old piece there
            d.shown = false;
            d.needCut = true;
            ++d.failures;
            ++s_count.failed;
            break;
        }
    }
}

void ProjectedDecals::Reset() {
    std::lock_guard<std::mutex> lock(g_mutex);
    ClearSurfacesLocked();
    g_resetWanted.store(true, std::memory_order_release);
}

void ProjectedDecals::Tick(ID3D11Device* device, bool loading) {
    if (g_resetWanted.exchange(false, std::memory_order_acq_rel)) DropAll();
    if (!g_config.projectedDecals) {
        s_wasOff = true;
        if (s_on) {
            s_on = false;
            DropAll();
            std::lock_guard<std::mutex> lock(g_mutex);
            ClearSurfacesLocked();
        }
        return;
    }
    if (!s_on) {
        s_on = true;
        s_logged = Clock::now();
        // Switched on while playing: everything loaded is sent once more, so that its surfaces are known here.
        if (s_wasOff) SemanticCapture::RequestMaterialReresolve();
    }
    if (loading || !device) return;
    const auto t0 = Clock::now();
    ++s_tick;
    TakeFinished();
    if (s_tick % kPollEvery == 0) Poll(device);
    StartCuts();
    if (!s_toSend.empty()) SendSome(device);
    const double ms = MsSince(t0);
    ++s_count.frames;
    s_count.frameMs += ms;
    s_count.worstMs = (std::max)(s_count.worstMs, ms);
    Log();
}
