#include "palette_gloss.h"

#include "game_files.h"
#include "remix_renderer.h"
#include "f4se/NiTextures.h"
#include "f4se/PluginAPI.h"  // _MESSAGE

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace PaletteGloss {
namespace {

constexpr double kWaitSeconds = 10.0;
constexpr int kMaxLogs = 64;
// The map is RGBA8: 5.6 MiB at this size. Larger _s maps start at a lower mip.
constexpr uint32_t kMaxSize = 1024;

using Table = std::array<uint8_t, 256>;

enum class State : uint8_t { kNew, kQueued, kReady, kNone };

struct Entry {
    State state = State::kNew;
    std::shared_ptr<const ExtractedTexture> tex;
    std::chrono::steady_clock::time_point queued;
    bool timeoutLogged = false;
};

struct Job {
    uint64_t hash = 0;
    std::string spec, diffuse;
    Table gloss;
};

std::mutex g_mx;
std::condition_variable g_cv;
std::deque<Job> g_jobs;
std::unordered_map<uint64_t, Entry> g_entries;  // by the map's texture hash
std::once_flag g_startOnce;
std::atomic<int> g_logs{0};

uint64_t Fnv(const void* data, size_t n, uint64_t h) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 0x100000001B3ull;
    }
    return h;
}

// One mip of a file's chain, decoded to four bytes per texel.
bool DecodeMip(const GameFiles::Texture& t, uint32_t mip, ExtractedTexture& out) {
    size_t at = 0;
    for (uint32_t m = 0; m < mip; ++m) {
        at += (size_t)GameFiles::ChainBytes(t.format, (std::max)(1u, t.width >> m), (std::max)(1u, t.height >> m), 1);
    }
    out.width = (std::max)(1u, t.width >> mip);
    out.height = (std::max)(1u, t.height >> mip);
    const size_t n = (size_t)GameFiles::ChainBytes(t.format, out.width, out.height, 1);
    if (n == 0 || at + n > t.pixels.size()) return false;
    out.dxgiFormat = t.format;
    out.pixels.assign(t.pixels.begin() + at, t.pixels.begin() + at + n);
    return BsExtraction::DecodeToFourBytes(out) &&
           out.pixels.size() >= (size_t)out.width * out.height * 4;
}

bool IsBgra(const ExtractedTexture& t) {
    return t.dxgiFormat == DXGI_FORMAT_B8G8R8A8_UNORM || t.dxgiFormat == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
}

// Worker: red = the _s red, green = the _s green x the palette alpha the
// diffuse texel under it selects. Null with a reason when a file is missing
// or not readable.
std::shared_ptr<const ExtractedTexture> Make(const Job& job, std::string& why) {
    GameFiles::Texture spec, diffuse;
    std::string from;
    if (!GameFiles::ReadTexture(job.spec, spec, &from, &why)) {
        why = "_s map not read: " + why;
        return nullptr;
    }
    if (!GameFiles::ReadTexture(job.diffuse, diffuse, &from, &why)) {
        why = "diffuse not read: " + why;
        return nullptr;
    }
    if (spec.format == DXGI_FORMAT_BC4_UNORM || spec.format == DXGI_FORMAT_BC4_TYPELESS) {
        why = "_s map has no gloss channel";
        return nullptr;
    }
    uint32_t first = 0;
    while (first + 1 < spec.mipLevels && (std::max)(spec.width >> first, spec.height >> first) > kMaxSize) ++first;

    auto out = std::make_shared<ExtractedTexture>();
    out->hash = job.hash;
    out->width = (std::max)(1u, spec.width >> first);
    out->height = (std::max)(1u, spec.height >> first);
    out->dxgiFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    out->mipLevels = spec.mipLevels - first;
    out->cpuDecoded = true;

    ExtractedTexture d;
    uint32_t decodedMip = UINT32_MAX;
    for (uint32_t m = first; m < spec.mipLevels; ++m) {
        ExtractedTexture s;
        if (!DecodeMip(spec, m, s)) {
            why = "_s map not decoded, format " + std::to_string((int)spec.format);
            return nullptr;
        }
        // The smallest diffuse mip that has a texel for each of these.
        uint32_t dm = 0;
        while (dm + 1 < diffuse.mipLevels && (std::max)(1u, diffuse.width >> (dm + 1)) >= s.width &&
               (std::max)(1u, diffuse.height >> (dm + 1)) >= s.height) ++dm;
        if (dm != decodedMip) {
            if (!DecodeMip(diffuse, dm, d)) {
                why = "diffuse not decoded, format " + std::to_string((int)diffuse.format);
                return nullptr;
            }
            decodedMip = dm;
        }
        const size_t red = IsBgra(s) ? 2 : 0;
        const size_t base = out->pixels.size();
        out->pixels.resize(base + (size_t)s.width * s.height * 4);
        uint8_t* dst = out->pixels.data() + base;
        for (uint32_t y = 0; y < s.height; ++y) {
            const size_t dy = (size_t)(2 * y + 1) * d.height / (2 * (size_t)s.height);
            for (uint32_t x = 0; x < s.width; ++x, dst += 4) {
                const size_t dx = (size_t)(2 * x + 1) * d.width / (2 * (size_t)s.width);
                const uint8_t* sp = &s.pixels[((size_t)y * s.width + x) * 4];
                const uint32_t g = job.gloss[d.pixels[(dy * d.width + dx) * 4 + 1]];
                dst[0] = sp[red];
                dst[1] = (uint8_t)((sp[1] * g + 127) / 255);
                dst[2] = 0;
                dst[3] = 255;
            }
        }
    }
    return out;
}

void Worker() {
    for (;;) {
        Job job;
        {
            std::unique_lock<std::mutex> lk(g_mx);
            g_cv.wait(lk, [] { return !g_jobs.empty(); });
            job = std::move(g_jobs.front());
            g_jobs.pop_front();
        }
        std::shared_ptr<const ExtractedTexture> tex;
        std::string why;
        try {
            tex = Make(job, why);
        } catch (...) {
            why = "exception";
        }
        const int n = g_logs.fetch_add(1, std::memory_order_relaxed);
        if (n < kMaxLogs || (n & (n - 1)) == 0) {
            if (tex) {
                _MESSAGE("FO4RemixPlugin: [PaletteGloss] #%d \"%s\" x palette alpha (%u..%u of 255) by \"%s\" -> "
                         "0x%llX %ux%u", n + 1, job.spec.c_str(),
                         (unsigned)*std::min_element(job.gloss.begin(), job.gloss.end()),
                         (unsigned)*std::max_element(job.gloss.begin(), job.gloss.end()), job.diffuse.c_str(),
                         (unsigned long long)job.hash, tex->width, tex->height);
            } else {
                _MESSAGE("FO4RemixPlugin: [PaletteGloss] #%d \"%s\" keeps its own gloss: %s", n + 1,
                         job.spec.c_str(), why.c_str());
            }
        }
        std::lock_guard<std::mutex> lk(g_mx);
        Entry& e = g_entries[job.hash];
        e.state = tex ? State::kReady : State::kNone;
        e.tex = std::move(tex);
    }
}

}  // namespace

uint64_t Resolve(NiTexture* specMap, NiTexture* diffuse, NiTexture* palette, float rowV,
                 bool supplyPixels, TextureSupply& newTextures, bool* outPending) {
    if (!specMap || !diffuse || !palette) return 0;
    Job job;
    if (!BsExtraction::PaletteGlossTable(palette, diffuse, rowV, job.gloss.data())) return 0;
    job.spec = GameFiles::NormalizePath(specMap->name.c_str(), "textures\\");
    job.diffuse = GameFiles::NormalizePath(diffuse->name.c_str(), "textures\\");
    if (job.spec.empty() || job.diffuse.empty()) return 0;
    uint64_t h = Fnv("FO4Remix.PaletteGloss:", 22, 0xCBF29CE484222325ull);
    h = Fnv(job.spec.c_str(), job.spec.size() + 1, h);
    h = Fnv(job.diffuse.c_str(), job.diffuse.size() + 1, h);
    h = Fnv(job.gloss.data(), job.gloss.size(), h) | 1ull;
    job.hash = h;

    std::call_once(g_startOnce, [] { std::thread(Worker).detach(); });
    const bool live = RemixRenderer::HasTextureHandle(h);
    std::lock_guard<std::mutex> lk(g_mx);
    Entry& e = g_entries[h];
    if (e.state == State::kNone) return 0;
    if (live && e.state == State::kReady) {
        // The runtime holds it: it is made again if it is dropped.
        e.tex.reset();
        return h;
    }
    if (e.state == State::kNew || (e.state == State::kReady && !e.tex)) {
        e.state = State::kQueued;
        e.queued = std::chrono::steady_clock::now();
        e.timeoutLogged = false;
        g_jobs.push_back(std::move(job));
        g_cv.notify_one();
    }
    if (e.state == State::kQueued) {
        if (std::chrono::duration<double>(std::chrono::steady_clock::now() - e.queued).count() < kWaitSeconds) {
            if (outPending) *outPending = true;
        } else if (!e.timeoutLogged) {
            e.timeoutLogged = true;
            _MESSAGE("FO4RemixPlugin: [PaletteGloss] 0x%llX not made after %.0f s, submitted with the plain _s map",
                     (unsigned long long)h, kWaitSeconds);
        }
        return 0;
    }
    if (supplyPixels) newTextures.push_back(e.tex);
    return h;
}

}  // namespace PaletteGloss
