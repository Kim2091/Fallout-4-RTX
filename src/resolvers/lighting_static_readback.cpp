// Static-lit resolver, part 1 of 5: SEH-guarded engine memory peeks, D3D11
// object validation (vtable-in-module + guarded QueryInterface), and the
// async buffer-slice readback cache with its staging pool. Moved verbatim
// from lighting_static.cpp.
#include "lighting_static.h"
#include "lighting_static_internal.h"

#include "../bs_extraction.h"
#include "../config.h"
#include "../resolve_timing.h"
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

namespace Resolvers {
namespace detail {

// SEH-guarded memory peek for the InstDiag raw-member probe: candidate
// pointers come from raw qword dumps of undeclared engine classes and may
// not be pointers at all. POD-only locals (SEH cannot coexist with C++
// unwinding in one function). __except(1) == EXCEPTION_EXECUTE_HANDLER.
bool PeekQwordsGuarded(const void* src, uint64_t* dst, int count) {
    __try {
        const uint64_t* s = static_cast<const uint64_t*>(src);
        for (int i = 0; i < count; ++i) {
            dst[i] = s[i];
        }
        return true;
    } __except (1) {
        return false;
    }
}

// True when p lies inside the image of the module that IMPLEMENTS D3D11 --
// the only vtables we dare QueryInterface. Game-exe vtables (0x7FF7A7...)
// must NOT get a virtual slot-0 call (that's usually the scalar dtor).
//
// Since 8cb862e (native D3D11: Remix drives the game's own device) the
// game-folder d3d11.dll is a 9 KiB stub whose exports FORWARD to d3d9.dll
// (the Remix runtime), so every ID3D11Buffer/SRV vtable lives in d3d9.dll.
// Checking d3d11.dll's own image rejected every engine buffer: each
// BSMergeInstancedTriShape record read "FAILED -> single-draw fallback",
// drawing every precombined building's kit pieces un-expanded at the
// cluster origin (downtown Boston "strewn about"). GetProcAddress follows
// the forwarder, so the module owning D3D11CreateDevice is the implementer;
// both ranges are accepted (plain system d3d11 = one and the same module).
namespace {
struct ImageRange { uint64_t base = 0, end = 0; };

ImageRange ImageRangeOf(HMODULE m) {
    ImageRange r;
    if (!m) return r;
    const uint8_t* b = reinterpret_cast<const uint8_t*>(m);
    const IMAGE_DOS_HEADER* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(b);
    const IMAGE_NT_HEADERS64* nt =
        reinterpret_cast<const IMAGE_NT_HEADERS64*>(b + dos->e_lfanew);
    r.base = reinterpret_cast<uint64_t>(b);
    r.end  = r.base + nt->OptionalHeader.SizeOfImage;
    return r;
}

struct D3D11Images {
    ImageRange stub, impl;
    bool found = false;
};

D3D11Images LocateD3D11Images() {
    D3D11Images out;
    HMODULE stub = GetModuleHandleA("d3d11.dll");
    if (!stub) return out;
    out.stub = ImageRangeOf(stub);
    out.impl = out.stub;
    if (FARPROC fn = GetProcAddress(stub, "D3D11CreateDevice")) {
        HMODULE impl = nullptr;
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCSTR>(fn), &impl) && impl) {
            out.impl = ImageRangeOf(impl);
        }
    }
    out.found = true;
    return out;
}
}  // namespace

bool PtrInD3D11(uint64_t p) {
    // Resolved on first use (the resolver only runs once the game has a
    // device); an unsuccessful look is retried rather than cached.
    static D3D11Images s_img;
    if (!s_img.found) {
        s_img = LocateD3D11Images();
        if (!s_img.found) return false;
    }
    return (p >= s_img.impl.base && p < s_img.impl.end) ||
           (p >= s_img.stub.base && p < s_img.stub.end);
}

// POD-only SEH QueryInterface: the object was only vtable-sniffed, so the
// call itself is guarded. Returns 1 and writes *out on S_OK.
int QiGuarded(void* obj, const GUID* iid, void** out) {
    __try {
        return static_cast<IUnknown*>(obj)->QueryInterface(*iid, out) == S_OK ? 1 : 0;
    } __except (1) {
        return 0;
    }
}

// ---- Async buffer-slice readback (2026-07-13 pop-in fix) ----
// The old synchronous version Map(READ)-blocked on a just-issued staging
// copy, forcing a full GPU pipeline sync on the game thread PER slice --
// log-measured 9-45ms per merge-instanced resolve (t7 read + record read +
// up to 2 syncs per captured chunk), which blew the 3ms resolve budget with
// attempted=1 and set the ~1-drawable-per-tick drain rate behind "a 360 in
// Sanctuary takes a minute to finish loading" (the same stalls were the
// streaming hitches). Two-phase instead: the first request issues the
// staging copy and reports pending; later attempts poll with
// D3D11_MAP_FLAG_DO_NOT_WAIT. Callers defer the whole resolve exactly like
// a not-yet-decoded texture and re-enter on the retry tick.
//
// Ready slices KEEP their bytes cached (not consumed on read): one chunk
// bake walks many chunks across attempts, and the IB slices must survive
// while the VB slices they gate are still in flight. Keyed by (identity
// pointer, offset, bytes); a recycled buffer address with identical
// offset+size could serve stale-world bytes, so entries are TTL'd short,
// the whole cache drops on world swap (ResetTransientCaches), and -- same
// as the sync path -- the bake-time bound/record-anchor gates catch what
// slips through. Single-threaded: only the resolver (game thread) touches
// this.
struct PendingSlice {
    ID3D11Buffer*        staging = nullptr;  // non-null while the copy is in flight
    std::vector<uint8_t> data;               // filled once the Map lands
    uint32_t             bytes = 0;
    uint64_t             lastTouchMs = 0;
    uint64_t             fenceTicket = 0;  // BsExtraction::ReadbackFenceTicket
};
static std::unordered_map<uint64_t, PendingSlice> g_sliceCache;
static size_t   g_sliceCacheBytes = 0;
static uint64_t g_sliceLastSweepMs = 0;
constexpr uint64_t kSliceTTLMs       = 5000;      // consumers finish in ~2-3 ticks
constexpr size_t   kSliceCacheMaxBytes = 64u << 20;

static uint64_t SliceKey(const void* identity, uint32_t srcOff, uint32_t bytes) {
    uint64_t h = 0xCBF29CE484222325ULL ^ reinterpret_cast<uintptr_t>(identity);
    h *= 0x100000001B3ULL;
    h ^= srcOff;
    h *= 0x100000001B3ULL;
    h ^= bytes;
    h *= 0x100000001B3ULL;
    return h;
}

// ---- Slice staging pool ([Performance] ReadbackStagingPoolMiB) ----
// Each merge-slice readback used to create a staging buffer (a driver
// allocation on the game thread) and drop it after one use. Fully read
// stagings are parked here by size class (power of two, 4 KiB minimum; a
// slice copies into the front of a larger buffer and reads only its own
// bytes) and reused by the next slice of that class. Same budget setting as
// the texture staging pool in bs_extraction.cpp, counted separately. Only
// stagings whose copy finished and that are unmapped are parked; in-flight
// ones dropped by the cache sweep are released as before. Game thread only.
namespace {
struct SliceStagingPool {
    ID3D11Device* device = nullptr;  // identity only; not owned
    std::unordered_map<uint32_t, std::vector<ID3D11Buffer*>> bySize;
    size_t   bytes  = 0;
    uint64_t hits   = 0;
    uint64_t misses = 0;
};
SliceStagingPool g_slicePool;

uint32_t SliceSizeClass(uint32_t bytes) {
    if (bytes > (1u << 30)) return bytes;  // no rounding past 1 GiB
    uint32_t c = 4096;
    while (c < bytes) c <<= 1;
    return c;
}

void SlicePoolClear() {
    for (auto& kv : g_slicePool.bySize)
        for (ID3D11Buffer* b : kv.second) b->Release();
    g_slicePool.bySize.clear();
    g_slicePool.bytes = 0;
}

// Returns a parked staging of `cls` bytes on `dev` (owned by the caller) or
// nullptr.
ID3D11Buffer* SlicePoolTake(ID3D11Device* dev, uint32_t cls) {
    if (g_config.readbackStagingPoolMiB == 0) {
        if (!g_slicePool.bySize.empty()) SlicePoolClear();  // switched off live
        return nullptr;
    }
    if (g_slicePool.device != dev) {
        SlicePoolClear();
        g_slicePool.device = dev;
    }
    auto it = g_slicePool.bySize.find(cls);
    if (it == g_slicePool.bySize.end() || it->second.empty()) {
        ++g_slicePool.misses;
        return nullptr;
    }
    ID3D11Buffer* b = it->second.back();
    it->second.pop_back();
    g_slicePool.bytes -= (std::min)(g_slicePool.bytes, (size_t)cls);
    ++g_slicePool.hits;
    return b;
}

// Takes ownership of `b` (finished and unmapped): parks it or releases it.
void SlicePoolPark(ID3D11Buffer* b) {
    if (!b) return;
    D3D11_BUFFER_DESC d = {};
    b->GetDesc(&d);
    ID3D11Device* dev = nullptr;
    b->GetDevice(&dev);
    if (dev) dev->Release();  // identity only
    const size_t cap = (size_t)g_config.readbackStagingPoolMiB << 20;
    if (cap == 0 || dev != g_slicePool.device || d.ByteWidth != SliceSizeClass(d.ByteWidth) ||
        d.ByteWidth > cap) {
        b->Release();
        return;
    }
    // Full: start over rather than let old sizes pin the budget.
    if (g_slicePool.bytes + d.ByteWidth > cap) SlicePoolClear();
    g_slicePool.bySize[d.ByteWidth].push_back(b);
    g_slicePool.bytes += d.ByteWidth;
}
}  // namespace

static void EraseSlice(std::unordered_map<uint64_t, PendingSlice>::iterator it) {
    if (it->second.staging) it->second.staging->Release();
    g_sliceCacheBytes -= (std::min)((size_t)it->second.bytes, g_sliceCacheBytes);
    g_sliceCache.erase(it);
}

static void SweepSliceCache(uint64_t nowMs) {
    if (nowMs - g_sliceLastSweepMs < 1000 &&
        g_sliceCacheBytes <= kSliceCacheMaxBytes) {
        return;
    }
    g_sliceLastSweepMs = nowMs;
    for (auto it = g_sliceCache.begin(); it != g_sliceCache.end();) {
        if (nowMs - it->second.lastTouchMs > kSliceTTLMs) {
            auto victim = it++;
            EraseSlice(victim);
        } else {
            ++it;
        }
    }
    // Byte-cap backstop: evict least-recently-touched until under budget.
    // Entries touched within the last 100ms belong to the attempt in
    // progress -- evicting those would make the retry reissue them and
    // thrash; leave them for the TTL instead.
    while (g_sliceCacheBytes > kSliceCacheMaxBytes && !g_sliceCache.empty()) {
        auto oldest = g_sliceCache.end();
        for (auto it = g_sliceCache.begin(); it != g_sliceCache.end(); ++it) {
            if (nowMs - it->second.lastTouchMs < 100) continue;
            if (oldest == g_sliceCache.end() ||
                it->second.lastTouchMs < oldest->second.lastTouchMs) {
                oldest = it;
            }
        }
        if (oldest == g_sliceCache.end()) break;
        EraseSlice(oldest);
    }
}

// Copy `bytes` at `srcOff` of a buffer through a staging buffer created on
// the buffer's OWN device (which may differ from the resolver's device).
// `identity` is the stable cache identity for this source (the DrawCapture
// identity pointer for chunk buffers; the live buffer pointer elsewhere).
// kReady fills `out`; kPending means poll again next tick; kFailed means
// the slice can't be read (out of range, create/copy/map failure).
SliceStatus ReadbackBufferSliceAsync(ID3D11Buffer* buf, const void* identity,
                                            uint32_t srcOff, uint32_t bytes,
                                            std::vector<uint8_t>& out) {
    RESOLVE_STEP(ResolveTiming::kMergeRead, "MergeSliceReadback");
    const uint64_t nowMs = GetTickCount64();
    SweepSliceCache(nowMs);
    const uint64_t key = SliceKey(identity, srcOff, bytes);
    auto it = g_sliceCache.find(key);
    if (it != g_sliceCache.end() && it->second.bytes != bytes) {
        // 64-bit key collision or aliased identity: drop and reissue.
        EraseSlice(it);
        it = g_sliceCache.end();
    }
    if (it != g_sliceCache.end()) {
        PendingSlice& s = it->second;
        s.lastTouchMs = nowMs;
        if (!s.staging) {
            out = s.data;   // stays cached for other consumers of this bake
            return SliceStatus::kReady;
        }
        // Poll the in-flight copy without stalling the pipeline.
        SliceStatus status = SliceStatus::kFailed;
        ID3D11Device* dev = nullptr;
        s.staging->GetDevice(&dev);
        if (dev && !BsExtraction::ReadbackFenceReached(dev, s.fenceTicket)) {
            // Copy not finished on the GPU yet: Map would synchronize with
            // the command-stream thread (see BsExtraction::ReadbackFence).
            status = SliceStatus::kPending;
            dev->Release();
        } else if (dev) {
            ID3D11DeviceContext* ctx = nullptr;
            dev->GetImmediateContext(&ctx);
            if (ctx) {
                D3D11_MAPPED_SUBRESOURCE ms = {};
                const HRESULT hr = ctx->Map(s.staging, 0, D3D11_MAP_READ,
                                            D3D11_MAP_FLAG_DO_NOT_WAIT, &ms);
                if (hr == DXGI_ERROR_WAS_STILL_DRAWING) {
                    status = SliceStatus::kPending;
                } else if (SUCCEEDED(hr)) {
                    s.data.assign(static_cast<const uint8_t*>(ms.pData),
                                  static_cast<const uint8_t*>(ms.pData) + bytes);
                    ctx->Unmap(s.staging, 0);
                    SlicePoolPark(s.staging);  // finished + unmapped: reusable
                    s.staging = nullptr;
                    out = s.data;
                    status = SliceStatus::kReady;
                }
                ctx->Release();
            }
            dev->Release();
        }
        if (status == SliceStatus::kFailed) EraseSlice(it);
        return status;
    }
    // New request: range-check against the LIVE buffer first. An
    // out-of-range CopySubresourceRegion is silently dropped by the D3D11
    // runtime (void return, no-op in release) but the Map still succeeds --
    // never-written staging memory (typically zeros) would come back as
    // "successful" readback data. Chunk offsets are snapshotted identities;
    // a pool buffer reallocated smaller at the same address passes the
    // pointer/QI checks and lands here out of range.
    D3D11_BUFFER_DESC srcDesc = {};
    buf->GetDesc(&srcDesc);
    if (bytes == 0 || srcOff > srcDesc.ByteWidth ||
        bytes > srcDesc.ByteWidth - srcOff) {
        return SliceStatus::kFailed;
    }
    ID3D11Device* dev = nullptr;
    buf->GetDevice(&dev);
    if (!dev) return SliceStatus::kFailed;
    SliceStatus status = SliceStatus::kFailed;
    // Pooled stagings are size-classed; with the pool off, exact size as before.
    const bool pooled = g_config.readbackStagingPoolMiB > 0;
    ID3D11Buffer* staging = SlicePoolTake(dev, SliceSizeClass(bytes));
    if (!staging) {
        D3D11_BUFFER_DESC sd = {};
        sd.ByteWidth      = pooled ? SliceSizeClass(bytes) : bytes;
        sd.Usage          = D3D11_USAGE_STAGING;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(dev->CreateBuffer(&sd, nullptr, &staging))) staging = nullptr;
    }
    if (pooled) {
        static uint64_t s_slicePoolLog = 0;
        if ((++s_slicePoolLog % 2000) == 0) {
            _MESSAGE("FO4RemixPlugin: [SliceStagingPool] hits=%llu misses=%llu parked=%.1f MiB",
                     (unsigned long long)g_slicePool.hits,
                     (unsigned long long)g_slicePool.misses,
                     g_slicePool.bytes / (1024.0 * 1024.0));
        }
    }
    if (staging) {
        ID3D11DeviceContext* ctx = nullptr;
        dev->GetImmediateContext(&ctx);
        if (ctx) {
            D3D11_BOX box = { srcOff, 0, 0, srcOff + bytes, 1, 1 };
            ctx->CopySubresourceRegion(staging, 0, 0, 0, 0, buf, 0, &box);
            PendingSlice s;
            s.staging = staging;   // ownership moves to the cache
            s.bytes = bytes;
            s.lastTouchMs = nowMs;
            s.fenceTicket = BsExtraction::ReadbackFenceTicket(dev);
            g_sliceCache.emplace(key, std::move(s));
            g_sliceCacheBytes += bytes;
            staging = nullptr;
            status = SliceStatus::kPending;
            ctx->Release();
        }
    }
    if (staging) staging->Release();
    dev->Release();
    return status;
}

}  // namespace detail

void ResetSliceCache() {
    for (auto it = g_sliceCache.begin(); it != g_sliceCache.end();) {
        auto victim = it++;
        EraseSlice(victim);
    }
}

namespace detail {

// Take-9 chunk diagnostics: captured baked-chunk IA identities are raw
// pointers with no reference held; validate the vtable lives in d3d11 and
// QI before touching (the deferral keeps resolve within a frame or two of
// capture, but the engine could still have freed them).
ID3D11Buffer* SafeBufferFromIdentity(void* p) {
    if (!HeapLikePtr((uint64_t)(uintptr_t)p)) return nullptr;
    uint64_t vtbl = 0;
    if (!PeekQwordsGuarded(p, &vtbl, 1) || !PtrInD3D11(vtbl)) return nullptr;
    void* raw = nullptr;
    if (!QiGuarded(p, &__uuidof(ID3D11Buffer), &raw)) return nullptr;
    return static_cast<ID3D11Buffer*>(raw);
}

// Guarded bulk copy for engine-structure reads (POD only; SEH cannot
// coexist with C++ unwinding in one function).
bool PeekBytesGuarded(const void* src, void* dst, size_t bytes) {
    __try {
        std::memcpy(dst, src, bytes);
        return true;
    } __except (1) {
        return false;
    }
}

// The floor is the 64 KiB null-guard region, not 4 GiB: Windows happens to
// put the game's heap above 4 GiB, but Wine/Proton allocates most of it
// below (e.g. 0x469C82E0). A 4 GiB floor rejected every
// BSMergeInstancedTriShape record read under Proton, so precombined kit
// pieces drew un-expanded at the cluster origin. Every caller still reads
// through a guarded peek and checks the vtable before trusting the object.
bool HeapLikePtr(uint64_t q) {
    return q >= 0x10000ULL && q < 0x00007F0000000000ULL && (q & 7ULL) == 0ULL;
}

}  // namespace detail
}  // namespace Resolvers
