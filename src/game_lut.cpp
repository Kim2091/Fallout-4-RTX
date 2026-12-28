#include "game_lut.h"

#include "bs_extraction.h"
#include "config.h"
#include "game_addresses.h"
#include "game_files.h"
#include "imagespace_bridge.h"
#include "layout/bs_fixed_string.h"
#include "loading_menu_watch.h"
#include "remix_renderer.h"
#include "f4se/PluginAPI.h"  // _MESSAGE

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

// CMakeLists.txt compiles extern/miniz/miniz.c with the same defines.
#define MINIZ_NO_STDIO
#define MINIZ_NO_TIME
#define MINIZ_NO_ARCHIVE_APIS
#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#pragma warning(push, 0)
#include "miniz/miniz.h"
#pragma warning(pop)

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

// The table block in the ImageSpaceManager's blended data, read by the game's ISGammaLUT pass (1.11.240 code).
constexpr uintptr_t kLutNames   = 0x130;  // BSFixedString[4]
constexpr uintptr_t kLutWeights = 0x150;  // float[4]
constexpr uint32_t  kSlots = 4;
constexpr uint32_t  kNameMax = 260;

// The atlas: one 256x16 strip per table (red across a 16x16 tile, green down, blue picks the tile), row 0 neutral.
constexpr uint32_t kStripWidth = 256;
constexpr uint32_t kStripHeight = 16;
constexpr uint32_t kRows = 128;  // the effect's shader has the same number
constexpr size_t   kStripBytes = kStripWidth * kStripHeight * 4;

std::unordered_map<std::string, uint32_t> g_rows;  // normalized path -> atlas row; filled before the first frame
bool g_ready = false;

std::string LutPath(const char* name) {
    return GameFiles::NormalizePath(name, "textures\\");
}

// ---- Tables named by the plugins ----

uint32_t U32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }

struct File {
    FILE* f = nullptr;
    explicit File(const std::string& path) : f(std::fopen(path.c_str(), "rb")) {}
    ~File() { if (f) std::fclose(f); }
    File(const File&) = delete;
    File& operator=(const File&) = delete;
    bool ReadAt(uint64_t at, void* out, size_t n) {
        return f && _fseeki64(f, (long long)at, SEEK_SET) == 0 && std::fread(out, 1, n, f) == n;
    }
};

// The TX00 field (the table's path) of one ImageSpace record.
void CollectRecord(const uint8_t* data, size_t size, std::vector<std::string>& out) {
    size_t at = 0;
    while (at + 6 <= size) {
        const size_t n = data[at + 4] | (data[at + 5] << 8);
        if (at + 6 + n > size) return;
        if (std::memcmp(data + at, "TX00", 4) == 0 && n > 1) {
            const char* s = reinterpret_cast<const char*>(data + at + 6);
            const std::string path = LutPath(std::string(s, strnlen(s, n)).c_str());
            if (!path.empty()) out.push_back(path);
        }
        at += 6 + n;
    }
}

// Every table path in the plugin's ImageSpace group. Only that group is read; the others are skipped by size.
void CollectPlugin(const std::string& path, std::vector<std::string>& out) {
    File file(path);
    uint8_t h[24];
    if (!file.ReadAt(0, h, sizeof(h)) || std::memcmp(h, "TES4", 4) != 0) return;
    uint64_t at = 24ull + U32(h + 4);
    while (file.ReadAt(at, h, sizeof(h)) && std::memcmp(h, "GRUP", 4) == 0) {
        const uint32_t size = U32(h + 4);
        if (size < 24) return;
        if (std::memcmp(h + 8, "IMGS", 4) != 0 || size > (64u << 20)) {
            at += size;
            continue;
        }
        std::vector<uint8_t> group(size - 24);
        if (group.empty() || !file.ReadAt(at + 24, group.data(), group.size())) return;
        size_t p = 0;
        while (p + 24 <= group.size()) {
            const uint8_t* rec = group.data() + p;
            const size_t n = U32(rec + 4);
            if (p + 24 + n > group.size()) break;
            if (std::memcmp(rec, "IMGS", 4) == 0) {
                if ((U32(rec + 8) & 0x40000) && n > 4) {  // compressed record
                    mz_ulong len = (mz_ulong)U32(rec + 24);
                    if (len > 0 && len < (1u << 20)) {
                        std::vector<uint8_t> raw(len);
                        if (mz_uncompress(raw.data(), &len, rec + 28, (mz_ulong)(n - 4)) == MZ_OK) {
                            CollectRecord(raw.data(), len, out);
                        }
                    }
                } else {
                    CollectRecord(rec + 24, n, out);
                }
            }
            p += 24 + n;
        }
        at += size;
    }
}

// The table as RGBA8 at `dst` (one strip). False with a reason when it is not a readable 256x16 strip.
bool ReadStrip(const std::string& path, uint8_t* dst, std::string& why) {
    GameFiles::Texture tex;
    std::string from;
    if (!GameFiles::ReadTexture(path, tex, &from, &why)) {
        if (why.empty()) why = "not found";
        return false;
    }
    if (tex.width != kStripWidth || tex.height != kStripHeight) {
        why = std::to_string(tex.width) + "x" + std::to_string(tex.height) + ", expected 256x16";
        return false;
    }
    ExtractedTexture mip;
    mip.width = tex.width;
    mip.height = tex.height;
    mip.dxgiFormat = tex.format;
    const size_t n = (size_t)GameFiles::ChainBytes(tex.format, tex.width, tex.height, 1);
    if (n == 0 || n > tex.pixels.size()) {
        why = "format " + std::to_string((int)tex.format);
        return false;
    }
    mip.pixels.assign(tex.pixels.begin(), tex.pixels.begin() + n);
    if (!BsExtraction::DecodeToFourBytes(mip) || mip.pixels.size() < kStripBytes) {
        why = "format " + std::to_string((int)tex.format);
        return false;
    }
    const bool bgra = mip.dxgiFormat == DXGI_FORMAT_B8G8R8A8_UNORM || mip.dxgiFormat == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
                      mip.dxgiFormat == DXGI_FORMAT_B8G8R8X8_UNORM || mip.dxgiFormat == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
    for (size_t i = 0; i < kStripBytes; i += 4) {
        dst[i + 0] = mip.pixels[i + (bgra ? 2 : 0)];
        dst[i + 1] = mip.pixels[i + 1];
        dst[i + 2] = mip.pixels[i + (bgra ? 0 : 2)];
        dst[i + 3] = 255;
    }
    return true;
}

// Writes the atlas unless the file already holds it, so an unchanged game does not touch the file. Through a .tmp
// file, which the runtime's effect watcher ignores: it never sees half a file.
bool WriteAtlas(const std::string& path, const std::vector<uint8_t>& pixels, bool& written) {
    uint32_t hdr[37] = {};
    hdr[0] = 0x20534444;  // "DDS "
    hdr[1] = 124;
    hdr[2] = 0x1 | 0x2 | 0x4 | 0x1000;
    hdr[3] = kStripHeight * kRows;
    hdr[4] = kStripWidth;
    hdr[7] = 1;
    hdr[19] = 32;
    hdr[20] = 0x4;
    hdr[21] = 0x30315844;  // "DX10"
    hdr[27] = 0x1000;
    hdr[32] = DXGI_FORMAT_R8G8B8A8_UNORM;
    hdr[33] = 3;  // 2D
    hdr[35] = 1;
    std::vector<uint8_t> bytes(sizeof(hdr) + pixels.size());
    std::memcpy(bytes.data(), hdr, sizeof(hdr));
    std::memcpy(bytes.data() + sizeof(hdr), pixels.data(), pixels.size());
    written = false;
    {
        File old(path);
        std::vector<uint8_t> have(bytes.size() + 1);
        if (old.f && std::fread(have.data(), 1, have.size(), old.f) == bytes.size() &&
            std::memcmp(have.data(), bytes.data(), bytes.size()) == 0) {
            return true;
        }
    }
    const std::string tmp = path + ".tmp";
    FILE* f = std::fopen(tmp.c_str(), "wb");
    if (!f) return false;
    const bool ok = std::fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size();
    if (std::fclose(f) != 0 || !ok || !MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileA(tmp.c_str());
        return false;
    }
    written = true;
    return true;
}

// ---- The game's live state ----

struct Block {
    char  name[kSlots][kNameMax];
    float weight[kSlots];
};

// One slot's name. False when it is not a readable narrow pool string.
bool ReadName(uintptr_t entry, char* out) {
    namespace Fs = Layout::BSFixedString;
    out[0] = 0;
    if (!entry) return true;
    if (entry < 0x10000) return false;
    uint32_t state = *reinterpret_cast<const uint32_t*>(entry + Fs::kEntryState);
    if (state & Fs::kStateExternal) {
        entry = *reinterpret_cast<const uintptr_t*>(entry + Fs::kEntryExternal);
        if (entry < 0x10000) return false;
        state = *reinterpret_cast<const uint32_t*>(entry + Fs::kEntryState);
    }
    if (state & Fs::kStateWide) return false;
    const char* s = reinterpret_cast<const char*>(entry + Fs::kEntryChars);
    for (uint32_t i = 0; i < kNameMax; ++i) {
        out[i] = s[i];
        if (!s[i]) return true;
    }
    return false;
}

bool ReadBlock(uintptr_t manager, Block& b) {
    __try {
        const uintptr_t data = *reinterpret_cast<const uintptr_t*>(manager);
        if (data < 0x10000) return false;
        for (uint32_t i = 0; i < kSlots; ++i) {
            b.weight[i] = *reinterpret_cast<const float*>(data + kLutWeights + 4 * i);
            if (!ReadName(*reinterpret_cast<const uintptr_t*>(data + kLutNames + 8 * i), b.name[i])) return false;
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool IsDds(const char* s) {
    const size_t n = std::strlen(s);
    if (n < 5 || _stricmp(s + n - 4, ".dds") != 0) return false;
    return std::all_of(s, s + n, [](unsigned char c) { return c >= 0x20 && c < 0x7F; });
}

// The game's block always holds weights that add up to 1 and names that are empty (its neutral table) or a .dds path.
bool Plausible(const Block& b) {
    float sum = 0.0f;
    for (uint32_t i = 0; i < kSlots; ++i) {
        if (!std::isfinite(b.weight[i]) || b.weight[i] < -0.001f || b.weight[i] > 1.001f) return false;
        if (b.name[i][0] && !IsDds(b.name[i])) return false;
        sum += b.weight[i];
    }
    return std::fabs(sum - 1.0f) < 0.02f;
}

bool SameBlock(const Block& a, const Block& b) {
    if (std::memcmp(a.weight, b.weight, sizeof(a.weight)) != 0) return false;
    for (uint32_t i = 0; i < kSlots; ++i) {
        if (std::strcmp(a.name[i], b.name[i]) != 0) return false;
    }
    return true;
}

void Push(const char* key, std::string& last, const std::string& value) {
    if (last == value) return;
    last = value;
    RemixRenderer::QueueGameValue(key, value.c_str());
}

const char* const kNoTable = "0 0 0 0";
std::string g_lastSlots, g_lastStrength, g_lastBrightness;

// The slots for the effect, each 2 x atlas row + weight in one number, so a row and its weight cannot arrive apart.
std::string Encode(const Block& b) {
    float v[kSlots] = {};
    bool any = false;
    for (uint32_t i = 0; i < kSlots; ++i) {
        const float w = (std::min)((std::max)(b.weight[i], 0.0f), 1.0f);
        if (w < 0.0005f) continue;
        uint32_t row = 0;  // the neutral table: no name, or a table that could not be read
        if (b.name[i][0]) {
            const auto it = g_rows.find(LutPath(b.name[i]));
            if (it != g_rows.end()) row = it->second;
        }
        any = any || row != 0;
        v[i] = 2.0f * (float)row + w;
    }
    if (!any) return kNoTable;
    char buf[96];
    std::snprintf(buf, sizeof(buf), "%.4f %.4f %.4f %.4f", v[0], v[1], v[2], v[3]);
    return buf;
}

// One line when the set of tables changes, capped.
void LogChange(const Block& b) {
    static std::string sLast;
    static int sLines = 0;
    std::string key;
    for (uint32_t i = 0; i < kSlots; ++i) {
        if (b.weight[i] >= 0.0005f) key += std::string(b.name[i]) + "|";
    }
    if (key == sLast || sLines >= 80) return;
    sLast = key;
    ++sLines;
    std::string text;
    for (uint32_t i = 0; i < kSlots; ++i) {
        if (b.weight[i] < 0.0005f) continue;
        const auto it = b.name[i][0] ? g_rows.find(LutPath(b.name[i])) : g_rows.end();
        char buf[kNameMax + 64];
        if (!b.name[i][0]) {
            std::snprintf(buf, sizeof(buf), " [neutral w=%.3f]", b.weight[i]);
        } else if (it == g_rows.end()) {
            std::snprintf(buf, sizeof(buf), " [%s w=%.3f NOT IN THE ATLAS, neutral instead]", b.name[i], b.weight[i]);
        } else {
            std::snprintf(buf, sizeof(buf), " [%s w=%.3f row=%u]", b.name[i], b.weight[i], it->second);
        }
        text += buf;
    }
    _MESSAGE("FO4RemixPlugin: [ColourTables] game %s uses%s", GameAddr::GameVersionText(), text.c_str());
}

}  // namespace

void GameLut::WriteTextures() {
    const auto t0 = std::chrono::steady_clock::now();
    char exe[MAX_PATH] = {};
    if (!GetModuleFileNameA(nullptr, exe, MAX_PATH)) return;
    std::string root(exe);
    root.resize(root.find_last_of("\\/") + 1);

    std::vector<std::string> paths;
    uint32_t plugins = 0;
    WIN32_FIND_DATAA fd;
    const HANDLE find = FindFirstFileA((root + "Data\\*.es*").c_str(), &fd);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            const size_t n = std::strlen(fd.cFileName);
            const char* ext = n > 4 ? fd.cFileName + n - 4 : "";
            if (_stricmp(ext, ".esm") != 0 && _stricmp(ext, ".esp") != 0 && _stricmp(ext, ".esl") != 0) continue;
            ++plugins;
            CollectPlugin(root + "Data\\" + fd.cFileName, paths);
        } while (FindNextFileA(find, &fd));
        FindClose(find);
    }
    // Sorted, so the rows and the file stay the same between runs.
    std::sort(paths.begin(), paths.end());
    paths.erase(std::unique(paths.begin(), paths.end()), paths.end());

    std::vector<uint8_t> atlas(kStripBytes * kRows);
    for (uint32_t row = 0; row < kRows; ++row) {
        uint8_t* p = atlas.data() + kStripBytes * row;
        for (uint32_t y = 0; y < kStripHeight; ++y) {
            for (uint32_t x = 0; x < kStripWidth; ++x, p += 4) {
                p[0] = (uint8_t)((x % 16) * 17);
                p[1] = (uint8_t)(y * 17);
                p[2] = (uint8_t)((x / 16) * 17);
                p[3] = 255;
            }
        }
    }
    uint32_t next = 1, failed = 0, dropped = 0;
    std::vector<uint8_t> strip(kStripBytes);
    for (const std::string& path : paths) {
        if (next >= kRows) {
            ++dropped;
            continue;
        }
        std::string why;
        if (!ReadStrip(path, strip.data(), why)) {
            if (failed++ < 16) {
                _MESSAGE("FO4RemixPlugin: [ColourTables] %s left out (%s)", path.c_str(), why.c_str());
            }
            continue;
        }
        std::memcpy(atlas.data() + kStripBytes * next, strip.data(), kStripBytes);
        g_rows[path] = next++;
    }

    const std::string dir = root + "remix-shaders\\fo4_imagespace";
    CreateDirectoryA((root + "remix-shaders").c_str(), nullptr);
    CreateDirectoryA(dir.c_str(), nullptr);
    const std::string out = dir + "\\colour_tables.dds";
    bool written = false;
    g_ready = WriteAtlas(out, atlas, written);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if (!g_ready) {
        _MESSAGE("FO4RemixPlugin: [ColourTables] ERROR: could not write %s (Windows error %lu); no colour tables, and "
                 "without the file the fo4_imagespace effect does not load", out.c_str(), GetLastError());
        return;
    }
    _MESSAGE("FO4RemixPlugin: [ColourTables] %u tables from %u plugins (%u unreadable, %u over the limit of %u), %s %s, "
             "%.0f ms", next - 1, plugins, failed, dropped, kRows - 1, written ? "wrote" : "unchanged:", out.c_str(), ms);
}

void GameLut::PushOncePerFrame() {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.3f", g_config.effectsColourTableStrength);
    Push("__fo4.lut.strength", g_lastStrength, buf);
    std::snprintf(buf, sizeof(buf), "%.3f", g_config.effectsColourTableBrightness);
    Push("__fo4.lut.brightness", g_lastBrightness, buf);

    const uintptr_t manager = ImageSpaceBridge::Manager();
    static uint32_t sBad = 0;
    if (!g_config.effectsColourTables || !g_ready || !manager || !LoadingMenuWatch::WorldActive()) {
        sBad = 0;
        Push("__fo4.lut.slots", g_lastSlots, kNoTable);
        return;
    }
    // The game's thread may be writing the block: two equal reads, or the last value stays for this frame.
    static Block a, b;
    const bool read = ReadBlock(manager, a);
    if (read && ReadBlock(manager, b) && !SameBlock(a, b)) return;
    if (!read || !Plausible(a)) {
        // A short glitch keeps the last tables; a lasting one means the layout is not what it should be.
        if (++sBad < 30) return;
        Push("__fo4.lut.slots", g_lastSlots, kNoTable);
        static int sLogs = 0;
        if (sBad == 30 && sLogs < 8) {
            ++sLogs;
            if (!read) {
                _MESSAGE("FO4RemixPlugin: [ColourTables] SKIP on game %s: the table block is not readable; no table",
                         GameAddr::GameVersionText());
            } else {
                _MESSAGE("FO4RemixPlugin: [ColourTables] SKIP on game %s: not a table block (weights %g %g %g %g, names "
                         "\"%.80s\" \"%.80s\" \"%.80s\" \"%.80s\"); no table", GameAddr::GameVersionText(), a.weight[0],
                         a.weight[1], a.weight[2], a.weight[3], a.name[0], a.name[1], a.name[2], a.name[3]);
            }
        }
        return;
    }
    sBad = 0;
    LogChange(a);
    Push("__fo4.lut.slots", g_lastSlots, Encode(a));
}
