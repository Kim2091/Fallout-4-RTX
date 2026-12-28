#include "heightmaps.h"

#include "config.h"
#include "game_files.h"
#include "remix_api.h"
#include "remix_renderer.h"
#include "semantic_capture.h"
#include "f4se/PluginAPI.h"  // _MESSAGE

#include <windows.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace HeightMaps {
namespace {

constexpr double kWaitSeconds = 10.0;
constexpr int kMaxFoundLogs = 64;
constexpr int kMaxSlotLogs = 64;

// Lighting material layout (F4SE NiMaterials.h): spTextureSet at +0x78; a
// parallax material's spHeightTexture at +0xC0. NiTexture::name and
// BSShaderTextureSet::textures[0] at +0x10.
constexpr uintptr_t kMatTextureSet = 0x78;
constexpr uintptr_t kMatParallaxHeight = 0xC0;
constexpr uintptr_t kNameOffset = 0x10;
constexpr uint64_t kPaletteFlags = (1ull << 4) | (1ull << 5);  // grayscale to palette color / alpha

enum class State : uint8_t { kQueued, kReady, kNone };

struct Entry {
    State state = State::kQueued;
    uint64_t hash = 0;
    std::shared_ptr<const ExtractedTexture> tex;
    std::chrono::steady_clock::time_point queued;
    bool timeoutLogged = false;
};

struct Job {
    uint64_t key;
    Source src;
};

std::mutex g_mx;
std::condition_variable g_cv;
std::deque<Job> g_jobs;
std::unordered_map<uint64_t, Entry> g_entries;
std::once_flag g_startOnce;
std::atomic<int> g_foundLogs{0}, g_refusedLogs{0}, g_leftoverLogs{0};

uint64_t Fnv(const std::string& s, uint64_t h = 0xCBF29CE484222325ull) {
    for (unsigned char c : s) {
        h ^= c;
        h *= 0x100000001B3ull;
    }
    return h;
}

uint64_t SourceKey(const Source& s) {
    uint64_t h = Fnv(s.parallax);
    h = Fnv("|" + s.material, h);
    h = Fnv("|" + s.slot3, h);
    h = Fnv("|" + s.diffuse, h);
    return h;
}

// Copies a BSFixedString's text (at `fs`) into out. False on a fault.
// BSFixedString is a StringCache::Entry pointer (F4SE GameTypes.h): state at
// +0x08 (0x4000 = external), externData at +0x10, the text at +0x18.
bool ReadFixedString(uintptr_t fs, char* out, size_t outSize) {
    out[0] = '\0';
    __try {
        uintptr_t entry = *reinterpret_cast<const uintptr_t*>(fs);
        for (int hop = 0; entry && hop < 8 && (*reinterpret_cast<const uint32_t*>(entry + 0x08) & 0x4000); ++hop) {
            entry = *reinterpret_cast<const uintptr_t*>(entry + 0x10);
        }
        if (!entry) return true;
        const char* s = reinterpret_cast<const char*>(entry + 0x18);
        size_t k = 0;
        while (k + 1 < outSize && s[k]) {
            out[k] = s[k];
            ++k;
        }
        out[k] = '\0';
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out[0] = '\0';
        return false;
    }
}

bool ReadPointer(uintptr_t at, uintptr_t* out) {
    __try {
        *out = *reinterpret_cast<const uintptr_t*>(at);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *out = 0;
        return false;
    }
}

bool EndsWith(const std::string& s, const char* tail) {
    const size_t n = strlen(tail);
    return s.size() >= n && s.compare(s.size() - n, n, tail) == 0;
}

// <base>_h.dds for a diffuse "<base>_d.dds" (or "<base>.dds").
std::string SidecarPath(const std::string& diffuse) {
    if (EndsWith(diffuse, "_d.dds")) return diffuse.substr(0, diffuse.size() - 6) + "_h.dds";
    if (EndsWith(diffuse, ".dds")) return diffuse.substr(0, diffuse.size() - 4) + "_h.dds";
    return {};
}

// The texture paths of a BGSM file, versions 1 and 2 (Fallout 4): diffuse,
// normal, smooth spec, greyscale, envmap, glow, inner layer, wrinkles,
// displacement. False for another version or a malformed file.
bool ParseBgsmTextures(const std::vector<uint8_t>& d, std::vector<std::string>& out) {
    if (d.size() < 8 || memcmp(d.data(), "BGSM", 4) != 0) return false;
    uint32_t version;
    memcpy(&version, d.data() + 4, 4);
    if (version < 1 || version > 2) return false;
    // Base material fields before the texture list (version < 6, < 10):
    // tile flags 4, UV offset and scale 16, alpha 4, blend mode 1 + 4 + 4,
    // alpha test ref 1, alpha test 1, eight flags 8, refraction 2,
    // refraction power 4, environment mapping 1 + mask scale 4, grayscale to
    // palette color 1.
    size_t pos = 8 + 4 + 16 + 4 + 9 + 1 + 1 + 8 + 2 + 4 + 5 + 1;
    out.clear();
    for (int i = 0; i < 9; ++i) {
        if (pos + 4 > d.size()) return false;
        uint32_t len;
        memcpy(&len, d.data() + pos, 4);
        pos += 4;
        if (len > 1024 || pos + len > d.size()) return false;
        std::string s(reinterpret_cast<const char*>(d.data() + pos), len);
        pos += len;
        while (!s.empty() && s.back() == '\0') s.pop_back();
        for (unsigned char c : s) {
            if (c < 0x20 || c > 0x7E) return false;
        }
        out.push_back(std::move(s));
    }
    return true;
}

void DecodeBc4Block(const uint8_t* b, uint8_t out[16]) {
    const uint32_t r0 = b[0], r1 = b[1];
    uint8_t pal[8];
    pal[0] = (uint8_t)r0;
    pal[1] = (uint8_t)r1;
    if (r0 > r1) {
        for (uint32_t i = 1; i <= 6; ++i) pal[i + 1] = (uint8_t)(((7 - i) * r0 + i * r1 + 3) / 7);
    } else {
        for (uint32_t i = 1; i <= 4; ++i) pal[i + 1] = (uint8_t)(((5 - i) * r0 + i * r1 + 2) / 5);
        pal[6] = 0;
        pal[7] = 255;
    }
    uint64_t bits = 0;
    for (int k = 0; k < 6; ++k) bits |= (uint64_t)b[2 + k] << (8 * k);
    for (int p = 0; p < 16; ++p) out[p] = pal[(bits >> (3 * p)) & 7];
}

// A one-channel chain (BC4, R8, R16) as RGBA8 with the height in R.
bool ExpandToRgba8(const GameFiles::Texture& t, std::vector<uint8_t>& out) {
    out.clear();
    out.reserve((size_t)GameFiles::ChainBytes(DXGI_FORMAT_R8G8B8A8_UNORM, t.width, t.height, t.mipLevels));
    size_t src = 0;
    for (uint32_t m = 0; m < t.mipLevels; ++m) {
        const uint32_t w = (std::max)(1u, t.width >> m), h = (std::max)(1u, t.height >> m);
        const size_t base = out.size();
        out.resize(base + (size_t)w * h * 4);
        uint8_t* dst = out.data() + base;
        auto put = [&](uint32_t x, uint32_t y, uint8_t v) {
            uint8_t* p = dst + ((size_t)y * w + x) * 4;
            p[0] = p[1] = p[2] = v;
            p[3] = 255;
        };
        if (t.format == DXGI_FORMAT_BC4_UNORM || t.format == DXGI_FORMAT_BC4_TYPELESS) {
            const uint32_t bw = (w + 3) / 4, bh = (h + 3) / 4;
            if (src + (size_t)bw * bh * 8 > t.pixels.size()) return false;
            uint8_t block[16];
            for (uint32_t by = 0; by < bh; ++by) {
                for (uint32_t bx = 0; bx < bw; ++bx) {
                    DecodeBc4Block(t.pixels.data() + src, block);
                    src += 8;
                    for (uint32_t py = 0; py < 4; ++py) {
                        for (uint32_t px = 0; px < 4; ++px) {
                            const uint32_t x = bx * 4 + px, y = by * 4 + py;
                            if (x < w && y < h) put(x, y, block[py * 4 + px]);
                        }
                    }
                }
            }
        } else {
            const size_t bpp = t.format == DXGI_FORMAT_R16_UNORM ? 2 : 1;
            if (src + (size_t)w * h * bpp > t.pixels.size()) return false;
            for (uint32_t y = 0; y < h; ++y) {
                for (uint32_t x = 0; x < w; ++x) {
                    // R16: the high byte.
                    put(x, y, t.pixels[src + bpp - 1]);
                    src += bpp;
                }
            }
        }
    }
    return true;
}

// The texture handed to the runtime. Height is data, so sRGB formats are
// read as UNORM. Null for a format the runtime cannot take.
std::shared_ptr<ExtractedTexture> ToExtracted(GameFiles::Texture& t, uint64_t hash, std::string* why) {
    auto e = std::make_shared<ExtractedTexture>();
    e->hash = hash;
    e->width = t.width;
    e->height = t.height;
    e->mipLevels = t.mipLevels;
    DXGI_FORMAT f = t.format;
    switch (f) {
    case DXGI_FORMAT_BC1_TYPELESS: case DXGI_FORMAT_BC1_UNORM_SRGB: f = DXGI_FORMAT_BC1_UNORM; break;
    case DXGI_FORMAT_BC3_TYPELESS: case DXGI_FORMAT_BC3_UNORM_SRGB: f = DXGI_FORMAT_BC3_UNORM; break;
    case DXGI_FORMAT_BC5_TYPELESS: f = DXGI_FORMAT_BC5_UNORM; break;
    case DXGI_FORMAT_BC7_TYPELESS: case DXGI_FORMAT_BC7_UNORM_SRGB: f = DXGI_FORMAT_BC7_UNORM; break;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: f = DXGI_FORMAT_R8G8B8A8_UNORM; break;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_UNORM: case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        f = DXGI_FORMAT_B8G8R8A8_UNORM; break;
    case DXGI_FORMAT_BC2_TYPELESS: case DXGI_FORMAT_BC2_UNORM_SRGB: f = DXGI_FORMAT_BC2_UNORM; break;
    default: break;
    }
    switch (f) {
    case DXGI_FORMAT_BC1_UNORM: case DXGI_FORMAT_BC3_UNORM: case DXGI_FORMAT_BC5_UNORM: case DXGI_FORMAT_BC7_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM:
        e->dxgiFormat = f;
        e->pixels = std::move(t.pixels);
        return e;
    case DXGI_FORMAT_BC2_UNORM:
        if (!RemixAPI::SupportsTextureVkFormat(RemixAPI::VkValue::kBc2Unorm)) break;
        e->dxgiFormat = f;
        e->vkFormat = RemixAPI::VkValue::kBc2Unorm;
        e->pixels = std::move(t.pixels);
        return e;
    case DXGI_FORMAT_BC4_TYPELESS: case DXGI_FORMAT_BC4_UNORM:
        if (RemixAPI::SupportsTextureVkFormat(RemixAPI::VkValue::kBc4Unorm)) {
            e->dxgiFormat = DXGI_FORMAT_BC4_UNORM;
            e->vkFormat = RemixAPI::VkValue::kBc4Unorm;
            e->pixels = std::move(t.pixels);
            return e;
        }
        [[fallthrough]];
    case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_R16_UNORM:
        if (!ExpandToRgba8(t, e->pixels)) {
            if (why) *why = "truncated";
            return nullptr;
        }
        e->dxgiFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
        e->cpuDecoded = true;
        return e;
    default:
        break;
    }
    if (why) *why = "format " + std::to_string((int)t.format) + " not supported for height maps";
    return nullptr;
}

void NoteRefused(const char* kind, const std::string& path, const std::string& from, const std::string& why) {
    if (g_refusedLogs.fetch_add(1, std::memory_order_relaxed) < kMaxFoundLogs) {
        _MESSAGE("FO4RemixPlugin: [Height] refused %s \"%s\" (%s): %s", kind, path.c_str(), from.c_str(),
                 why.c_str());
    }
}

// Worker: the first source that reads as a usable texture.
void Process(Job& job) {
    struct Candidate { const char* kind; std::string path; bool byName = false; };
    std::vector<Candidate> candidates;
    if (!job.src.parallax.empty()) {
        candidates.push_back({ "parallax material", GameFiles::NormalizePath(job.src.parallax.c_str(), "textures\\") });
    }
    if (!job.src.material.empty()) {
        const std::string bgsm = GameFiles::NormalizePath(job.src.material.c_str(), "materials\\");
        std::vector<uint8_t> bytes;
        std::vector<std::string> textures;
        std::string from;
        if (GameFiles::ReadFile(bgsm, bytes, &from) && ParseBgsmTextures(bytes, textures)) {
            if (g_config.heightmapLogMaterials) {
                static std::atomic<int> sLogs{0};
                if (sLogs.fetch_add(1, std::memory_order_relaxed) < kMaxSlotLogs) {
                    std::string list;
                    for (size_t i = 0; i < textures.size(); ++i) {
                        list += " t" + std::to_string(i) + "=\"" + textures[i] + "\"";
                    }
                    _MESSAGE("FO4RemixPlugin: [Height] BGSM \"%s\" (%s):%s", bgsm.c_str(), from.c_str(),
                             list.c_str());
                }
            }
            if (!textures[8].empty()) {
                candidates.push_back({ "BGSM displacement", GameFiles::NormalizePath(textures[8].c_str(), "textures\\") });
            }
        }
    }
    if (!job.src.slot3.empty()) {
        candidates.push_back({ "texture set slot 3", GameFiles::NormalizePath(job.src.slot3.c_str(), "textures\\") });
    }
    if (!job.src.diffuse.empty()) {
        const std::string sidecar = SidecarPath(GameFiles::NormalizePath(job.src.diffuse.c_str(), "textures\\"));
        if (!sidecar.empty()) candidates.push_back({ "sidecar", sidecar, true });
    }

    std::shared_ptr<ExtractedTexture> tex;
    for (auto& c : candidates) {
        if (c.path.empty()) continue;
        GameFiles::Texture t;
        std::string from, why;
        if (!GameFiles::ReadTexture(c.path, t, &from, &why)) {
            if (!why.empty()) NoteRefused(c.kind, c.path, from, why);
            continue;
        }
        // The game's archives hold a leftover height map that no shader of the
        // game reads. One loaded material with relief moves the whole picture
        // to larger shaders (0.6 to 1.8 ms), so only a mod's file counts here.
        if (c.byName && GameFiles::FromTheGame(from)) {
            if (g_leftoverLogs.fetch_add(1, std::memory_order_relaxed) < kMaxFoundLogs) {
                _MESSAGE("FO4RemixPlugin: [Height] not used, a leftover of the original game: \"%s\" (%s)", c.path.c_str(), from.c_str());
            }
            continue;
        }
        const uint32_t w = t.width, h = t.height, mips = t.mipLevels;
        const int fmt = (int)t.format;
        tex = ToExtracted(t, Fnv("FO4Remix.Height:" + c.path) | 1ull, &why);
        if (!tex) {
            NoteRefused(c.kind, c.path, from, why);
            continue;
        }
        const int n = g_foundLogs.fetch_add(1, std::memory_order_relaxed);
        if (n < kMaxFoundLogs || (n & (n - 1)) == 0) {
            _MESSAGE("FO4RemixPlugin: [Height] #%d %s \"%s\" (%s) %ux%u format %d mips %u -> 0x%llX%s", n + 1,
                     c.kind, c.path.c_str(), from.c_str(), w, h, fmt, mips, (unsigned long long)tex->hash,
                     tex->cpuDecoded ? " (expanded to RGBA8)" : "");
        }
        break;
    }

    std::lock_guard<std::mutex> lk(g_mx);
    Entry& e = g_entries[job.key];
    if (tex) {
        e.state = State::kReady;
        e.hash = tex->hash;
        e.tex = std::move(tex);
    } else {
        e.state = State::kNone;
    }
}

void Worker() {
    // The archive index first, so the first lookups do not each wait on it.
    uint32_t archives = 0;
    uint64_t names = 0;
    GameFiles::IndexStats(&archives, &names);
    for (;;) {
        Job job;
        {
            std::unique_lock<std::mutex> lk(g_mx);
            g_cv.wait(lk, [] { return !g_jobs.empty(); });
            job = std::move(g_jobs.front());
            g_jobs.pop_front();
        }
        try {
            Process(job);
        } catch (...) {
            std::lock_guard<std::mutex> lk(g_mx);
            g_entries[job.key].state = State::kNone;
        }
    }
}

// Caller holds g_mx.
void QueueLocked(uint64_t key, const Source& src, Entry& e) {
    e.state = State::kQueued;
    e.queued = std::chrono::steady_clock::now();
    e.timeoutLogged = false;
    g_jobs.push_back({ key, src });
    g_cv.notify_one();
}

}  // namespace

void Start() {
    std::call_once(g_startOnce, [] {
        std::thread(Worker).detach();
        _MESSAGE("FO4RemixPlugin: [Height] loader started (sidecars=%d materialSlots=%d displaceIn=%.3f "
                 "displaceOut=%.3f)", g_config.heightmapSidecars ? 1 : 0, g_config.heightmapMaterialSlots ? 1 : 0,
                 g_config.displaceIn, g_config.displaceOut);
    });
}

bool Describe(void* material, void* property, uint64_t propFlags, const char* diffuseName, Source& out) {
    out = Source{};
    if (!material) return false;
    const uintptr_t mat = reinterpret_cast<uintptr_t>(material);
    char buf[512];
    if (g_config.heightmapMaterialSlots) {
        char leaf[64] = "";
        SemanticCapture::GetLeafClassName(material, leaf, sizeof(leaf));
        if (strncmp(leaf, "BSLightingShaderMaterialParallax", 32) == 0) {
            uintptr_t heightTex = 0;
            if (ReadPointer(mat + kMatParallaxHeight, &heightTex) && heightTex &&
                ReadFixedString(heightTex + kNameOffset, buf, sizeof(buf))) {
                out.parallax = buf;
            }
        }
        if (property && ReadFixedString(reinterpret_cast<uintptr_t>(property) + kNameOffset, buf, sizeof(buf))) {
            const std::string name = GameFiles::NormalizePath(buf, nullptr);
            if (name.size() > 5 && name.compare(name.size() - 5, 5, ".bgsm") == 0) out.material = name;
        }
        uintptr_t set = 0;
        if (ReadPointer(mat + kMatTextureSet, &set) && set) {
            char setLeaf[64] = "";
            SemanticCapture::GetLeafClassName(reinterpret_cast<void*>(set), setLeaf, sizeof(setLeaf));
            if (strcmp(setLeaf, "BSShaderTextureSet") == 0) {
                // A BGSM material names its height map in the file; its slot
                // 3 is the BGSM greyscale texture.
                if (out.material.empty() && (propFlags & kPaletteFlags) == 0 &&
                    ReadFixedString(set + kNameOffset + 3 * 8, buf, sizeof(buf))) {
                    out.slot3 = buf;
                }
                if (g_config.heightmapLogMaterials) {
                    static std::mutex s_mx;
                    static std::unordered_set<uintptr_t> s_seen;
                    static std::atomic<int> s_logs{0};
                    bool first = false;
                    {
                        std::lock_guard<std::mutex> lk(s_mx);
                        first = s_seen.size() < 4096 && s_seen.insert(set).second;
                    }
                    if (first && s_logs.fetch_add(1, std::memory_order_relaxed) < kMaxSlotLogs) {
                        std::string list;
                        for (int i = 0; i < 10; ++i) {
                            ReadFixedString(set + kNameOffset + i * 8, buf, sizeof(buf));
                            list += " s" + std::to_string(i) + "=\"" + buf + "\"";
                        }
                        _MESSAGE("FO4RemixPlugin: [Height] texture set mat=\"%s\" flags=%016llX:%s",
                                 out.material.c_str(), (unsigned long long)propFlags, list.c_str());
                    }
                }
            }
        }
    }
    if (g_config.heightmapSidecars && diffuseName && diffuseName[0]) out.diffuse = diffuseName;
    return !out.Empty();
}

uint64_t Resolve(const Source& src, bool supplyPixels, TextureSupply& newTextures, bool* outPending) {
    if (outPending) *outPending = false;
    if (src.Empty()) return 0;
    Start();
    const uint64_t key = SourceKey(src);
    uint64_t hash = 0;
    std::shared_ptr<const ExtractedTexture> tex;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        Entry& e = g_entries[key];
        if (e.state == State::kQueued && e.queued.time_since_epoch().count() == 0) {
            QueueLocked(key, src, e);
        }
        if (e.state == State::kQueued) {
            const double waited =
                std::chrono::duration<double>(std::chrono::steady_clock::now() - e.queued).count();
            if (waited < kWaitSeconds) {
                if (outPending) *outPending = true;
                return 0;
            }
            if (!e.timeoutLogged) {
                e.timeoutLogged = true;
                _MESSAGE("FO4RemixPlugin: [Height] still loading after %.0f s, submitted without: diffuse=\"%s\" "
                         "material=\"%s\"", kWaitSeconds, src.diffuse.c_str(), src.material.c_str());
            }
            return 0;
        }
        if (e.state == State::kNone) return 0;
        hash = e.hash;
        tex = e.tex;
    }
    const bool live = RemixRenderer::HasTextureHandle(hash);
    if (live) {
        if (tex) {
            // The runtime holds it: the file is read again if it is dropped.
            std::lock_guard<std::mutex> lk(g_mx);
            g_entries[key].tex.reset();
        }
        return hash;
    }
    if (!tex) {
        std::lock_guard<std::mutex> lk(g_mx);
        QueueLocked(key, src, g_entries[key]);
        if (outPending) *outPending = true;
        return 0;
    }
    if (supplyPixels) newTextures.push_back(tex);
    return hash;
}

bool ExpandOneChannelToRgba8(const GameFiles::Texture& t, std::vector<uint8_t>& out) {
    return ExpandToRgba8(t, out);
}

}  // namespace HeightMaps
