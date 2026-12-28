#include "game_files.h"
#include "fixture_lights_game.h"  // the fixture models it checks

#include "f4se/PluginAPI.h"  // _MESSAGE

// CMakeLists.txt compiles extern/miniz/miniz.c with the same defines.
#define MINIZ_NO_STDIO
#define MINIZ_NO_TIME
#define MINIZ_NO_ARCHIVE_APIS
#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#pragma warning(push, 0)
#include "miniz/miniz.h"
#pragma warning(pop)

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstring>
#include <iterator>
#include <mutex>
#include <unordered_map>

namespace GameFiles {
namespace {

constexpr uint64_t kMaxFileBytes = 512ull << 20;
constexpr uint32_t kMaxArchiveEntries = 4u << 20;
constexpr uint32_t kMaxTextureSize = 16384;

std::string LowerSlashes(std::string s) {
    for (auto& c : s) {
        c = (c == '/') ? '\\' : (char)std::tolower((unsigned char)c);
    }
    return s;
}

uint64_t NameHash(const char* s, size_t n) {
    uint64_t h = 0xCBF29CE484222325ull;
    for (size_t i = 0; i < n; ++i) {
        h ^= (uint8_t)s[i];
        h *= 0x100000001B3ull;
    }
    return h;
}

const std::string& DataDir() {
    static const std::string dir = [] {
        char exe[MAX_PATH] = {};
        if (!GetModuleFileNameA(nullptr, exe, MAX_PATH)) return std::string();
        char* slash = strrchr(exe, '\\');
        if (!slash) return std::string();
        slash[1] = 0;
        return std::string(exe) + "Data\\";
    }();
    return dir;
}

uint16_t U16(const uint8_t* p) { uint16_t v; memcpy(&v, p, 2); return v; }
uint32_t U32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; }
uint64_t U64(const uint8_t* p) { uint64_t v; memcpy(&v, p, 8); return v; }

// A read-only file handle with positioned reads and a buffered sequential
// reader for the archive tables.
class Reader {
public:
    explicit Reader(const std::string& path) {
        m_h = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                          nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        LARGE_INTEGER size = {};
        if (Ok() && GetFileSizeEx(m_h, &size)) m_size = (uint64_t)size.QuadPart;
    }
    ~Reader() { if (Ok()) CloseHandle(m_h); }
    Reader(const Reader&) = delete;
    Reader& operator=(const Reader&) = delete;

    bool Ok() const { return m_h != INVALID_HANDLE_VALUE; }
    uint64_t Size() const { return m_size; }

    bool ReadAt(uint64_t offset, void* dst, size_t bytes) {
        if (!Ok() || offset > m_size || bytes > m_size - offset) return false;
        LARGE_INTEGER pos;
        pos.QuadPart = (LONGLONG)offset;
        if (!SetFilePointerEx(m_h, pos, nullptr, FILE_BEGIN)) return false;
        uint8_t* out = static_cast<uint8_t*>(dst);
        while (bytes > 0) {
            const DWORD want = (DWORD)(std::min)(bytes, (size_t)(1u << 30));
            DWORD got = 0;
            if (!::ReadFile(m_h, out, want, &got, nullptr) || got == 0) return false;
            out += got;
            bytes -= got;
        }
        return true;
    }

    void Seek(uint64_t offset) { m_cur = offset; }
    uint64_t Tell() const { return m_cur; }

    bool Read(void* dst, size_t bytes) {
        uint8_t* out = static_cast<uint8_t*>(dst);
        while (bytes > 0) {
            if (m_cur < m_bufPos || m_cur >= m_bufPos + m_bufLen) {
                if (m_cur >= m_size) return false;
                const size_t len = (size_t)(std::min)((uint64_t)kBuf, m_size - m_cur);
                m_buf.resize(kBuf);
                if (!ReadAt(m_cur, m_buf.data(), len)) return false;
                m_bufPos = m_cur;
                m_bufLen = len;
            }
            const size_t at = (size_t)(m_cur - m_bufPos);
            const size_t n = (std::min)(bytes, m_bufLen - at);
            memcpy(out, m_buf.data() + at, n);
            out += n;
            bytes -= n;
            m_cur += n;
        }
        return true;
    }

private:
    static constexpr size_t kBuf = 256 * 1024;
    HANDLE m_h = INVALID_HANDLE_VALUE;
    uint64_t m_size = 0;
    uint64_t m_cur = 0;
    uint64_t m_bufPos = 0;
    size_t m_bufLen = 0;
    std::vector<uint8_t> m_buf;
};

struct Archive {
    std::string path;
    std::string name;
    bool dx10 = false;
    int rank = 0;
};

struct IndexEntry {
    uint64_t hash;
    uint64_t record;   // file offset of the entry's record
    uint32_t archive;
};

std::once_flag g_indexOnce;
std::vector<Archive> g_archives;
std::vector<IndexEntry> g_index;   // sorted by hash, one entry per name

// Plugin load order, lowercase stems: the base masters, then the active
// plugins of plugins.txt.
// The game's own plugins, in their fixed order.
constexpr const char* kGamePlugins[] = { "fallout4", "dlcrobot", "dlcworkshop01", "dlccoast", "dlcworkshop02", "dlcworkshop03",
                                         "dlcnukaworld", "dlcultrahighresolution" };

// "<Plugin> - Textures.ba2" belongs to <Plugin>. Lowercase.
std::string PluginOfArchive(const std::string& archive) {
    const std::string stem = LowerSlashes(archive);
    const size_t sep = stem.find(" - ");
    return sep != std::string::npos ? stem.substr(0, sep) : stem.substr(0, stem.rfind('.'));
}

std::unordered_map<std::string, int> ReadLoadOrder() {
    std::unordered_map<std::string, int> order;
    int next = 1;
    auto add = [&](std::string name) {
        name = LowerSlashes(name);
        const size_t dot = name.rfind('.');
        if (dot != std::string::npos) name.resize(dot);
        if (!name.empty() && !order.count(name)) order[name] = next++;
    };
    for (const char* m : kGamePlugins) add(m);
    char local[MAX_PATH] = {};
    const DWORD n = GetEnvironmentVariableA("LOCALAPPDATA", local, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return order;
    Reader r(std::string(local) + "\\Fallout4\\plugins.txt");
    if (!r.Ok() || r.Size() == 0 || r.Size() > (4u << 20)) return order;
    std::string text((size_t)r.Size(), '\0');
    if (!r.ReadAt(0, text.data(), text.size())) return order;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t end = text.find_first_of("\r\n", pos);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(pos, end - pos);
        pos = end + 1;
        if (line.size() > 1 && line[0] == '*') add(line.substr(1));
    }
    return order;
}

// One archive's names and record offsets. False when the archive is not a
// readable Fallout 4 BA2.
bool IndexArchive(uint32_t archiveIndex, std::vector<IndexEntry>& out) {
    Archive& a = g_archives[archiveIndex];
    Reader r(a.path);
    uint8_t hdr[24];
    if (!r.Ok() || !r.ReadAt(0, hdr, sizeof(hdr))) return false;
    if (memcmp(hdr, "BTDX", 4) != 0) return false;
    const uint32_t version = U32(hdr + 4);
    if (version != 1 && version != 7 && version != 8) return false;
    if (memcmp(hdr + 8, "GNRL", 4) == 0) {
        a.dx10 = false;
    } else if (memcmp(hdr + 8, "DX10", 4) == 0) {
        a.dx10 = true;
    } else {
        return false;
    }
    const uint32_t count = U32(hdr + 12);
    const uint64_t nameTable = U64(hdr + 16);
    if (count == 0 || count > kMaxArchiveEntries || nameTable >= r.Size()) return false;

    std::vector<uint64_t> hashes(count);
    r.Seek(nameTable);
    char name[1024];
    for (uint32_t i = 0; i < count; ++i) {
        uint8_t len[2];
        if (!r.Read(len, 2)) return false;
        const uint16_t n = U16(len);
        if (n == 0 || n >= sizeof(name) || !r.Read(name, n)) return false;
        for (uint16_t k = 0; k < n; ++k) {
            name[k] = (name[k] == '/') ? '\\' : (char)std::tolower((unsigned char)name[k]);
        }
        // Only textures, materials and the fixture models are ever looked up.
        const bool wanted = (n > 9 && memcmp(name, "textures\\", 9) == 0) ||
                            (n > 10 && memcmp(name, "materials\\", 10) == 0) ||
                            (n > 7 && memcmp(name, "meshes\\", 7) == 0 &&
                             FixtureLights::IsCheckedModelPath(name, n));
        hashes[i] = wanted ? NameHash(name, n) : 0;
    }

    const size_t first = out.size();
    r.Seek(24);
    uint8_t rec[36];
    for (uint32_t i = 0; i < count; ++i) {
        const uint64_t at = r.Tell();
        if (a.dx10) {
            if (!r.Read(rec, 24)) { out.resize(first); return false; }
            const uint8_t chunks = rec[13];
            uint8_t chunk[24];
            for (uint8_t c = 0; c < chunks; ++c) {
                if (!r.Read(chunk, sizeof(chunk))) { out.resize(first); return false; }
            }
        } else if (!r.Read(rec, 36)) {
            out.resize(first);
            return false;
        }
        if (hashes[i] != 0) out.push_back({ hashes[i], at, archiveIndex });
    }
    return true;
}

void BuildIndex() {
    const auto t0 = std::chrono::steady_clock::now();
    const std::string& data = DataDir();
    if (data.empty()) return;
    const auto order = ReadLoadOrder();
    WIN32_FIND_DATAA fd;
    HANDLE f = FindFirstFileA((data + "*.ba2").c_str(), &fd);
    if (f != INVALID_HANDLE_VALUE) {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            // Sound, voice and animation archives hold no textures or materials.
            const std::string lower = LowerSlashes(fd.cFileName);
            if (lower.find(" - voices") != std::string::npos || lower.find(" - sounds") != std::string::npos ||
                lower.find(" - animations") != std::string::npos) {
                continue;
            }
            Archive a;
            a.name = fd.cFileName;
            a.path = data + fd.cFileName;
            const auto it = order.find(PluginOfArchive(a.name));
            a.rank = it != order.end() ? it->second : 0;
            g_archives.push_back(std::move(a));
        } while (FindNextFileA(f, &fd));
        FindClose(f);
    }
    uint32_t indexed = 0;
    for (uint32_t i = 0; i < (uint32_t)g_archives.size(); ++i) {
        if (IndexArchive(i, g_index)) {
            ++indexed;
        } else {
            _MESSAGE("FO4RemixPlugin: [GameFiles] skipped %s (not a readable Fallout 4 BA2)",
                     g_archives[i].name.c_str());
        }
    }
    // Same name in several archives: the latest-loading archive wins.
    std::stable_sort(g_index.begin(), g_index.end(), [](const IndexEntry& x, const IndexEntry& y) {
        if (x.hash != y.hash) return x.hash < y.hash;
        return g_archives[x.archive].rank > g_archives[y.archive].rank;
    });
    g_index.erase(std::unique(g_index.begin(), g_index.end(),
                              [](const IndexEntry& x, const IndexEntry& y) { return x.hash == y.hash; }),
                  g_index.end());
    g_index.shrink_to_fit();
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    _MESSAGE("FO4RemixPlugin: [GameFiles] indexed %u of %zu archives, %zu names, %zu plugins in load order, "
             "%.0f ms", indexed, g_archives.size(), g_index.size(), order.size(), ms);
}

const IndexEntry* Find(const std::string& relPath) {
    std::call_once(g_indexOnce, BuildIndex);
    const uint64_t h = NameHash(relPath.data(), relPath.size());
    auto it = std::lower_bound(g_index.begin(), g_index.end(), h,
                               [](const IndexEntry& e, uint64_t v) { return e.hash < v; });
    return (it != g_index.end() && it->hash == h) ? &*it : nullptr;
}

bool ReadLoose(const std::string& relPath, std::vector<uint8_t>& out) {
    const std::string& data = DataDir();
    if (data.empty()) return false;
    const std::string path = data + relPath;
    const DWORD attr = GetFileAttributesA(path.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY)) return false;
    Reader r(path);
    if (!r.Ok() || r.Size() == 0 || r.Size() > kMaxFileBytes) return false;
    out.resize((size_t)r.Size());
    return r.ReadAt(0, out.data(), out.size());
}

// Reads `packed` bytes at `offset` and inflates them to `unpacked` bytes
// (packed 0: stored as is).
bool ReadBlock(Reader& r, uint64_t offset, uint32_t packed, uint32_t unpacked, uint8_t* dst) {
    if (packed == 0) return r.ReadAt(offset, dst, unpacked);
    std::vector<uint8_t> src(packed);
    if (!r.ReadAt(offset, src.data(), packed)) return false;
    mz_ulong len = unpacked;
    return mz_uncompress(dst, &len, src.data(), packed) == MZ_OK && len == unpacked;
}

bool ReadGnrl(const IndexEntry& e, std::vector<uint8_t>& out) {
    Reader r(g_archives[e.archive].path);
    uint8_t rec[36];
    if (!r.Ok() || !r.ReadAt(e.record, rec, sizeof(rec))) return false;
    const uint64_t offset = U64(rec + 16);
    const uint32_t packed = U32(rec + 24);
    const uint32_t unpacked = U32(rec + 28);
    if (unpacked == 0 || unpacked > kMaxFileBytes) return false;
    out.resize(unpacked);
    return ReadBlock(r, offset, packed, unpacked, out.data());
}

bool ReadDx10(const IndexEntry& e, Texture& t, std::string* why) {
    Reader r(g_archives[e.archive].path);
    uint8_t hdr[24];
    if (!r.Ok() || !r.ReadAt(e.record, hdr, sizeof(hdr))) return false;
    const uint8_t chunks = hdr[13];
    const uint16_t chunkSize = U16(hdr + 14);
    const uint32_t height = U16(hdr + 16);
    const uint32_t width = U16(hdr + 18);
    const uint32_t mips = (std::max)(1u, (uint32_t)hdr[20]);
    const DXGI_FORMAT format = (DXGI_FORMAT)hdr[21];
    if (hdr[22] != 0) {
        if (why) *why = "cube map";
        return false;
    }
    if (chunks == 0 || chunkSize != 24 || width == 0 || height == 0) return false;
    std::vector<uint8_t> table((size_t)chunks * 24);
    if (!r.ReadAt(e.record + 24, table.data(), table.size())) return false;
    uint64_t total = 0;
    for (uint8_t c = 0; c < chunks; ++c) total += U32(table.data() + c * 24 + 12);
    if (total == 0 || total > kMaxFileBytes) return false;
    t.pixels.resize((size_t)total);
    size_t at = 0;
    for (uint8_t c = 0; c < chunks; ++c) {
        const uint8_t* ch = table.data() + c * 24;
        const uint32_t unpacked = U32(ch + 12);
        if (!ReadBlock(r, U64(ch), U32(ch + 8), unpacked, t.pixels.data() + at)) return false;
        at += unpacked;
    }
    t.format = format;
    t.width = width;
    t.height = height;
    t.mipLevels = mips;
    return true;
}

// Keeps the mips the bytes hold. False when not even mip 0 fits or the
// format is not one this file reads.
bool FitChain(Texture& t, std::string* why) {
    if (t.width == 0 || t.height == 0 || t.width > kMaxTextureSize || t.height > kMaxTextureSize) {
        if (why) *why = "bad size";
        return false;
    }
    if (ChainBytes(t.format, t.width, t.height, 1) == 0) {
        if (why) *why = "unsupported format " + std::to_string((int)t.format);
        return false;
    }
    while (t.mipLevels > 1 && ChainBytes(t.format, t.width, t.height, t.mipLevels) > t.pixels.size()) {
        --t.mipLevels;
    }
    const uint64_t need = ChainBytes(t.format, t.width, t.height, t.mipLevels);
    if (need > t.pixels.size()) {
        if (why) *why = "truncated";
        return false;
    }
    t.pixels.resize((size_t)need);
    return true;
}

constexpr uint32_t FourCC(char a, char b, char c, char d) {
    return (uint32_t)(uint8_t)a | ((uint32_t)(uint8_t)b << 8) | ((uint32_t)(uint8_t)c << 16) |
           ((uint32_t)(uint8_t)d << 24);
}

bool ParseDds(const std::vector<uint8_t>& d, Texture& t, std::string* why) {
    if (d.size() < 128 || memcmp(d.data(), "DDS ", 4) != 0) {
        if (why) *why = "not a DDS file";
        return false;
    }
    const uint8_t* p = d.data();
    const uint32_t flags = U32(p + 8);
    t.height = U32(p + 12);
    t.width = U32(p + 16);
    t.mipLevels = (flags & 0x20000) ? (std::max)(1u, U32(p + 28)) : 1u;
    const uint32_t caps2 = U32(p + 112);
    if (caps2 & (0x200 | 0x200000)) {
        if (why) *why = "cube map or volume";
        return false;
    }
    const uint32_t pfFlags = U32(p + 80), fourCC = U32(p + 84), bits = U32(p + 88);
    const uint32_t rMask = U32(p + 92), gMask = U32(p + 96), bMask = U32(p + 100);
    size_t offset = 128;
    t.format = DXGI_FORMAT_UNKNOWN;
    if (pfFlags & 0x4) {
        switch (fourCC) {
        case FourCC('D', 'X', 'T', '1'): t.format = DXGI_FORMAT_BC1_UNORM; break;
        case FourCC('D', 'X', 'T', '2'):
        case FourCC('D', 'X', 'T', '3'): t.format = DXGI_FORMAT_BC2_UNORM; break;
        case FourCC('D', 'X', 'T', '4'):
        case FourCC('D', 'X', 'T', '5'): t.format = DXGI_FORMAT_BC3_UNORM; break;
        case FourCC('A', 'T', 'I', '1'):
        case FourCC('B', 'C', '4', 'U'): t.format = DXGI_FORMAT_BC4_UNORM; break;
        case FourCC('A', 'T', 'I', '2'):
        case FourCC('B', 'C', '5', 'U'): t.format = DXGI_FORMAT_BC5_UNORM; break;
        case FourCC('D', 'X', '1', '0'):
            if (d.size() < 148) break;
            if (U32(p + 132) != 3 || (U32(p + 136) & 0x4) || U32(p + 140) > 1) {
                if (why) *why = "not a single 2D texture";
                return false;
            }
            t.format = (DXGI_FORMAT)U32(p + 128);
            offset = 148;
            break;
        default: break;
        }
    } else if ((pfFlags & 0x40) && bits == 32) {
        if (rMask == 0xFF && gMask == 0xFF00 && bMask == 0xFF0000) t.format = DXGI_FORMAT_R8G8B8A8_UNORM;
        else if (rMask == 0xFF0000 && gMask == 0xFF00 && bMask == 0xFF) t.format = DXGI_FORMAT_B8G8R8A8_UNORM;
    } else if ((pfFlags & 0x40) && bits == 24 && gMask == 0xFF00 && (rMask | bMask) == 0xFF00FF) {
        // Three bytes per texel (the game's colour tables); DXGI has no such format, so it becomes four.
        t.format = rMask == 0xFF ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM;
        const size_t texels = (d.size() - offset) / 3;
        t.pixels.resize(texels * 4);
        for (size_t i = 0; i < texels; ++i) {
            memcpy(&t.pixels[i * 4], p + offset + i * 3, 3);
            t.pixels[i * 4 + 3] = 255;
        }
        return FitChain(t, why);
    } else if ((pfFlags & (0x20000 | 0x40)) && bits == 8) {
        t.format = DXGI_FORMAT_R8_UNORM;
    } else if ((pfFlags & (0x20000 | 0x40)) && bits == 16 && rMask == 0xFFFF) {
        t.format = DXGI_FORMAT_R16_UNORM;
    }
    if (t.format == DXGI_FORMAT_UNKNOWN) {
        if (why) *why = "unsupported DDS pixel format";
        return false;
    }
    t.pixels.assign(d.begin() + offset, d.end());
    return FitChain(t, why);
}

}  // namespace

std::string NormalizePath(const char* path, const char* root) {
    if (!path || !path[0]) return {};
    std::string s = LowerSlashes(path);
    while (!s.empty() && (s[0] == '\\' || s[0] == '.')) s.erase(0, 1);
    const size_t data = s.find("data\\");
    if (data == 0 || (data != std::string::npos && s.find(':') != std::string::npos)) s.erase(0, data + 5);
    const std::string r = root ? root : "";
    if (!r.empty() && s.compare(0, r.size(), r) != 0) s = r + s;
    if (s.size() >= 260) return {};
    return s;
}

bool FromTheGame(const std::string& from) {
    const std::string plugin = PluginOfArchive(from);
    return from != "loose" && std::any_of(std::begin(kGamePlugins), std::end(kGamePlugins), [&](const char* p) { return plugin == p; });
}

bool ReadFile(const std::string& relPath, std::vector<uint8_t>& out, std::string* from) {
    if (relPath.empty()) return false;
    if (ReadLoose(relPath, out)) {
        if (from) *from = "loose";
        return true;
    }
    const IndexEntry* e = Find(relPath);
    if (!e || g_archives[e->archive].dx10) return false;
    if (!ReadGnrl(*e, out)) return false;
    if (from) *from = g_archives[e->archive].name;
    return true;
}

bool ReadTexture(const std::string& relPath, Texture& out, std::string* from, std::string* why) {
    if (relPath.empty()) return false;
    std::vector<uint8_t> bytes;
    if (ReadLoose(relPath, bytes)) {
        if (from) *from = "loose";
        return ParseDds(bytes, out, why);
    }
    const IndexEntry* e = Find(relPath);
    if (!e) return false;
    if (from) *from = g_archives[e->archive].name;
    if (g_archives[e->archive].dx10) {
        if (!ReadDx10(*e, out, why)) {
            if (why && why->empty()) *why = "unreadable archive entry";
            return false;
        }
        return FitChain(out, why);
    }
    if (!ReadGnrl(*e, bytes)) {
        if (why) *why = "unreadable archive entry";
        return false;
    }
    return ParseDds(bytes, out, why);
}

uint64_t ChainBytes(DXGI_FORMAT format, uint32_t width, uint32_t height, uint32_t mips) {
    uint32_t blockBytes = 0, pixelBytes = 0;
    switch (format) {
    case DXGI_FORMAT_BC1_TYPELESS: case DXGI_FORMAT_BC1_UNORM: case DXGI_FORMAT_BC1_UNORM_SRGB:
    case DXGI_FORMAT_BC4_TYPELESS: case DXGI_FORMAT_BC4_UNORM:
        blockBytes = 8; break;
    case DXGI_FORMAT_BC2_TYPELESS: case DXGI_FORMAT_BC2_UNORM: case DXGI_FORMAT_BC2_UNORM_SRGB:
    case DXGI_FORMAT_BC3_TYPELESS: case DXGI_FORMAT_BC3_UNORM: case DXGI_FORMAT_BC3_UNORM_SRGB:
    case DXGI_FORMAT_BC5_TYPELESS: case DXGI_FORMAT_BC5_UNORM:
    case DXGI_FORMAT_BC7_TYPELESS: case DXGI_FORMAT_BC7_UNORM: case DXGI_FORMAT_BC7_UNORM_SRGB:
        blockBytes = 16; break;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_UNORM: case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        pixelBytes = 4; break;
    case DXGI_FORMAT_R16_UNORM:
        pixelBytes = 2; break;
    case DXGI_FORMAT_R8_UNORM:
        pixelBytes = 1; break;
    default:
        return 0;
    }
    uint64_t total = 0;
    for (uint32_t i = 0; i < mips; ++i) {
        const uint64_t w = (std::max)(1u, width >> i), h = (std::max)(1u, height >> i);
        total += blockBytes ? ((w + 3) / 4) * ((h + 3) / 4) * blockBytes : w * h * pixelBytes;
    }
    return total;
}

void IndexStats(uint32_t* archives, uint64_t* entries) {
    std::call_once(g_indexOnce, BuildIndex);
    if (archives) *archives = (uint32_t)g_archives.size();
    if (entries) *entries = g_index.size();
}

}  // namespace GameFiles
