#include "picture_holes.h"

#include "alpha_census.h"   // AlphaPlane
#include "bs_extraction.h"  // the readback fence
#include "f4se/NiTextures.h"

#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {
// What the side thread makes out of a picture's bytes.
struct Job {
    uint32_t format = 0, w = 0, h = 0;
    std::vector<uint8_t> bytes;
    bool readable = false;
    std::array<uint8_t, PictureHoles::kFine * PictureHoles::kFine> least = {};
    std::atomic<bool> done { false };
};

struct Entry {
    ComPtr<ID3D11Texture2D> staging;
    std::shared_ptr<Job> job;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    uint32_t w = 0, h = 0;
    uint64_t since = 0;  // milliseconds
    uint64_t ticket = 0;
    PictureHoles::State state = PictureHoles::State::Waiting;
};
std::unordered_map<uint64_t, Entry> g_pictures;  // hkPresent thread only

constexpr uint64_t kWaitLimitMs = 10000;

// One picture after the other on one thread of its own: a level of 1024 x 1024 takes milliseconds to decode, and a place brings many.
void Decode(std::shared_ptr<Job> job) {
    static std::mutex sLock;
    static std::condition_variable sWake;
    static std::deque<std::shared_ptr<Job>>& sWaiting = *new std::deque<std::shared_ptr<Job>>;
    static bool sRuns = false;
    {
        std::lock_guard<std::mutex> hold(sLock);
        sWaiting.push_back(std::move(job));
        if (!sRuns) {
            sRuns = true;
            std::thread([] {
                for (;;) {
                    std::shared_ptr<Job> now;
                    {
                        std::unique_lock<std::mutex> hold(sLock);
                        sWake.wait(hold, [] { return !sWaiting.empty(); });
                        now = std::move(sWaiting.front());
                        sWaiting.pop_front();
                    }
                    std::vector<uint8_t> alpha;
                    if (AlphaCensus::AlphaPlane(now->format, now->w, now->h, now->bytes, alpha)) {
                        uint32_t w = now->w, h = now->h;
                        PictureHoles::Shrink(alpha, w, h, PictureHoles::kHoleSide);
                        PictureHoles::Least(alpha.data(), w, h, now->least.data());
                        now->readable = true;
                    }
                    now->bytes = {};
                    now->done.store(true, std::memory_order_release);
                }
            }).detach();
        }
    }
    sWake.notify_one();
}

// Starts the copy of the smallest level whose shorter side still has 1024 texels. In small ones thin leaves fade away, or the maker of the
// picture has thickened them.
constexpr uint32_t kLeastSide = 1024;
bool Begin(Entry& e, ID3D11Texture2D* source, const D3D11_TEXTURE2D_DESC& d) {
    if (d.SampleDesc.Count > 1 || !AlphaCensus::KnownFormat((uint32_t)d.Format)) return false;
    const bool blocks = AlphaCensus::RowBytes((uint32_t)d.Format, 4) != 16;
    const auto fits = [&](uint32_t mip) { return !blocks || (((d.Width >> mip) & 3) == 0 && ((d.Height >> mip) & 3) == 0); };
    uint32_t mip = 0;
    for (uint32_t m = 1; m < d.MipLevels && (std::min)(d.Width >> m, d.Height >> m) >= kLeastSide; ++m)
        if (fits(m)) mip = m;
    if (!fits(mip)) return false;
    e.w = (std::max)(d.Width >> mip, 1u);
    e.h = (std::max)(d.Height >> mip, 1u);
    e.format = d.Format;
    D3D11_TEXTURE2D_DESC s = {};
    s.Width = e.w;
    s.Height = e.h;
    s.MipLevels = s.ArraySize = 1;
    s.Format = d.Format;
    s.SampleDesc.Count = 1;
    s.Usage = D3D11_USAGE_STAGING;
    s.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Device> device;
    source->GetDevice(&device);
    ComPtr<ID3D11DeviceContext> ctx;
    if (device) device->GetImmediateContext(&ctx);
    if (!ctx || FAILED(device->CreateTexture2D(&s, nullptr, &e.staging)) || !e.staging) return false;
    ctx->CopySubresourceRegion(e.staging.Get(), 0, 0, 0, 0, source, mip, nullptr);
    e.ticket = BsExtraction::ReadbackFenceTicket(device.Get());
    e.since = GetTickCount64();
    return true;
}

PictureHoles::State Poll(Entry& e) {
    using State = PictureHoles::State;
    if (e.job) return !e.job->done.load(std::memory_order_acquire) ? State::Waiting : e.job->readable ? State::Ready : State::Unreadable;
    ComPtr<ID3D11Device> device;
    e.staging->GetDevice(&device);
    ComPtr<ID3D11DeviceContext> ctx;
    if (device) device->GetImmediateContext(&ctx);
    if (!ctx) return State::Unreadable;
    if (!BsExtraction::ReadbackFenceReached(device.Get(), e.ticket)) return GetTickCount64() - e.since > kWaitLimitMs ? State::Unreadable : State::Waiting;
    D3D11_MAPPED_SUBRESOURCE ms = {};
    const HRESULT hr = ctx->Map(e.staging.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &ms);
    if (hr == DXGI_ERROR_WAS_STILL_DRAWING) return GetTickCount64() - e.since > kWaitLimitMs ? State::Unreadable : State::Waiting;
    if (FAILED(hr)) return State::Unreadable;
    const uint32_t row = AlphaCensus::RowBytes((uint32_t)e.format, e.w);
    const uint32_t rows = row == e.w * 4 ? e.h : (e.h + 3) / 4;
    auto job = std::make_shared<Job>();
    job->format = (uint32_t)e.format;
    job->w = e.w;
    job->h = e.h;
    job->bytes.resize((size_t)row * rows);
    for (uint32_t r = 0; r < rows; ++r) std::memcpy(job->bytes.data() + (size_t)r * row, static_cast<const uint8_t*>(ms.pData) + (size_t)r * ms.RowPitch, row);
    ctx->Unmap(e.staging.Get(), 0);
    e.staging.Reset();
    e.job = job;
    Decode(std::move(job));
    return State::Waiting;
}
}  // namespace

// A hash of the picture's file name (0 = it has none) and its texture (null = still loading). False: not readable.
static bool NameAndTexture(const NiTexture* tex, uint64_t* nameHash, ID3D11Resource** resource) {
    __try {
        const char* name = tex->name.c_str();
        uint64_t h = 0xCBF29CE484222325ULL;
        for (int i = 0; name && name[i] && i < 512; ++i) h = (h ^ (uint8_t)name[i]) * 0x100000001B3ULL;
        *nameHash = name && name[0] ? h : 0;
        *resource = tex->rendererData ? tex->rendererData->resource : nullptr;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

PictureHoles::State PictureHoles::Of(const NiTexture* picture, const uint8_t** least) {
    *least = nullptr;
    uint64_t name = 0;
    ID3D11Resource* resource = nullptr;
    if (!picture || !NameAndTexture(picture, &name, &resource)) return State::Unreadable;
    if (name == 0) return State::Unreadable;  // made by the game while it runs: nothing tells two of the same size apart
    if (!resource) return State::Waiting;     // still loading
    ComPtr<ID3D11Texture2D> t2d;
    if (FAILED(resource->QueryInterface(IID_PPV_ARGS(&t2d)))) return State::Unreadable;
    D3D11_TEXTURE2D_DESC d = {};
    t2d->GetDesc(&d);
    // By file name and size: the same file loaded again has the same holes.
    const uint64_t key = name ^ ((uint64_t)d.Width << 40) ^ ((uint64_t)d.Height << 20) ^ (uint64_t)d.Format * 0x9E3779B97F4A7C15ULL;
    const auto [it, isNew] = g_pictures.try_emplace(key);
    Entry& e = it->second;
    if (isNew && !Begin(e, t2d.Get(), d)) e.state = State::Unreadable;
    if (e.state == State::Waiting && !isNew) {
        e.state = Poll(e);
        if (e.state != State::Waiting) e.staging.Reset();
    }
    if (e.state == State::Ready) *least = e.job->least.data();
    return e.state;
}
