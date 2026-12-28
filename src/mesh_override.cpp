#include "mesh_override.h"
#include "config.h"
#include "asset_keys.h"  // ModelPathOf
#include "f4se_common/f4se_version.h"
#include "f4se_common/Relocation.h"
#include "f4se/PluginAPI.h"  // _MESSAGE
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace MeshOverride {
namespace {

std::string Lower(std::string s) {
    for (auto& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

std::string OverrideRoot() {
    char exe[MAX_PATH] = {};
    if (!GetModuleFileNameA(nullptr, exe, MAX_PATH)) return {};
    char* slash = strrchr(exe, '\\');
    if (!slash) return {};
    *slash = 0;
    return std::string(exe) + "\\Data\\FO4Remix\\MeshOverrides";
}

// Plain OBJ: v / vt / vn and f lines (tools/foliage_mesher writes
// triangles a/b/c; hand-made files may use quads, n-gons, v//vn and negative
// indices). Everything else (o, g, s, usemtl, mtllib) is ignored. vt is GL
// (v up); FO4 UVs are D3D (v down).
bool ParseObj(const std::string& path, Mesh& m) {
    std::ifstream f(path);
    if (!f) return false;
    std::vector<float> P, T, N;
    std::unordered_map<uint64_t, uint32_t> remap;
    std::string line;
    while (std::getline(f, line)) {
        if (line.size() < 2) continue;
        if (line[0] == 'v' && line[1] == ' ') {
            float x, y, z;
            if (sscanf_s(line.c_str() + 2, "%f %f %f", &x, &y, &z) == 3) { P.push_back(x); P.push_back(y); P.push_back(z); }
        } else if (line[0] == 'v' && line[1] == 't') {
            float u, v;
            if (sscanf_s(line.c_str() + 3, "%f %f", &u, &v) == 2) { T.push_back(u); T.push_back(1.0f - v); }
        } else if (line[0] == 'v' && line[1] == 'n') {
            float x, y, z;
            if (sscanf_s(line.c_str() + 3, "%f %f %f", &x, &y, &z) == 3) { N.push_back(x); N.push_back(y); N.push_back(z); }
        } else if (line[0] == 'f' && (line[1] == ' ' || line[1] == '\t')) {
            // v, v/vt, v//vn or v/vt/vn; negative = relative to the end;
            // polygons are fanned (Blender and other exporters write quads
            // and n-gons unless "triangulate" is ticked).
            std::istringstream ss(line.substr(2));
            std::string tok;
            std::vector<uint32_t> corner;
            while (ss >> tok) {
                long idx[3] = { 0, 0, 0 };
                const char* c = tok.c_str();
                for (int k = 0; k < 3 && *c; ++k) {
                    if (*c != '/') {
                        char* end = nullptr;
                        idx[k] = strtol(c, &end, 10);
                        if (end == c) return false;
                        c = end;
                    }
                    if (*c == '/') ++c;
                    else break;
                }
                auto resolve = [](long i, size_t n) -> long { return i < 0 ? (long)n + i + 1 : i; };
                const long vi = resolve(idx[0], P.size() / 3);
                const long ti = idx[1] ? resolve(idx[1], T.size() / 2) : 0;
                const long ni = idx[2] ? resolve(idx[2], N.size() / 3) : 0;
                if (vi <= 0 || (size_t)vi * 3 > P.size()) return false;
                const uint64_t key = (uint64_t)vi | ((uint64_t)(uint32_t)(ti > 0 ? ti : 0) << 21) |
                                     ((uint64_t)(uint32_t)(ni > 0 ? ni : 0) << 42);
                auto it = remap.find(key);
                if (it == remap.end()) {
                    remixapi_HardcodedVertex hv = {};
                    for (int k = 0; k < 3; ++k) hv.position[k] = P[(size_t)(vi - 1) * 3 + k];
                    if (ti > 0 && (size_t)ti * 2 <= T.size()) {
                        hv.texcoord[0] = T[(size_t)(ti - 1) * 2];
                        hv.texcoord[1] = T[(size_t)(ti - 1) * 2 + 1];
                    }
                    if (ni > 0 && (size_t)ni * 3 <= N.size()) {
                        for (int k = 0; k < 3; ++k) hv.normal[k] = N[(size_t)(ni - 1) * 3 + k];
                    } else {
                        hv.normal[2] = 1.0f;
                    }
                    hv.color = 0xFFFFFFFFu;
                    it = remap.emplace(key, (uint32_t)m.vertices.size()).first;
                    m.vertices.push_back(hv);
                }
                corner.push_back(it->second);
            }
            if (corner.size() < 3) return false;
            for (size_t k = 1; k + 1 < corner.size(); ++k)
                m.indices.insert(m.indices.end(), { corner[0], corner[k], corner[k + 1] });
        }
    }
    if (N.empty() && !m.indices.empty()) {
        // No vn (flat tight cards): area-weighted vertex normals from the faces.
        for (auto& hv : m.vertices) hv.normal[0] = hv.normal[1] = hv.normal[2] = 0.0f;
        for (size_t t = 0; t + 2 < m.indices.size(); t += 3) {
            auto& a = m.vertices[m.indices[t]];
            auto& b = m.vertices[m.indices[t + 1]];
            auto& c = m.vertices[m.indices[t + 2]];
            const float e1[3] = { b.position[0] - a.position[0], b.position[1] - a.position[1], b.position[2] - a.position[2] };
            const float e2[3] = { c.position[0] - a.position[0], c.position[1] - a.position[1], c.position[2] - a.position[2] };
            const float n[3] = { e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0] };
            for (auto* v : { &a, &b, &c })
                for (int k = 0; k < 3; ++k) v->normal[k] += n[k];
        }
        for (auto& hv : m.vertices) {
            const float l = std::sqrt(hv.normal[0] * hv.normal[0] + hv.normal[1] * hv.normal[1] + hv.normal[2] * hv.normal[2]);
            if (l > 1e-12f) for (int k = 0; k < 3; ++k) hv.normal[k] /= l;
            else { hv.normal[0] = hv.normal[1] = 0.0f; hv.normal[2] = 1.0f; }
        }
    }
    return !m.indices.empty();
}

// Uncompressed 32-bit RGBA DDS (legacy header, R/G/B/A masks), any mip count.
std::shared_ptr<const ExtractedTexture> LoadDds(const std::string& path, uint64_t hash) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return nullptr;
    std::vector<uint8_t> d((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (d.size() < 128 || memcmp(d.data(), "DDS ", 4) != 0) return nullptr;
    auto u32 = [&](size_t o) { uint32_t v; memcpy(&v, d.data() + o, 4); return v; };
    const uint32_t h = u32(12), w = u32(16), mips = (std::max)(1u, u32(28));
    const uint32_t pfFlags = u32(80), bits = u32(88), rMask = u32(92), aMask = u32(104);
    if (!(pfFlags & 0x40) || bits != 32 || rMask != 0xFFu || w == 0 || h == 0 || w > 8192 || h > 8192)
        return nullptr;
    size_t need = 0;
    for (uint32_t i = 0; i < mips; ++i) need += (size_t)(std::max)(1u, w >> i) * (std::max)(1u, h >> i) * 4;
    if (d.size() < 128 + need) return nullptr;
    auto t = std::make_shared<ExtractedTexture>();
    t->hash = hash;
    t->width = w;
    t->height = h;
    t->mipLevels = mips;
    // foliage_mesher writes the card diffuse's (sRGB) bytes unchanged.
    t->dxgiFormat = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    t->pixels.assign(d.begin() + 128, d.begin() + 128 + need);
    if (aMask != 0) {
        for (size_t i = 3; i < t->pixels.size(); i += 4) t->pixels[i] = 255;  // opaque
    }
    return t;
}

uint64_t Fnv(const std::string& s) {
    uint64_t h = 1469598103934665603ULL;
    for (char c : s) { h ^= (uint8_t)c; h *= 1099511628211ULL; }
    return h;
}

// Lower-case, backslashes, no leading data\ or meshes\ (generate.py norm_model_path).
std::string NormModelPath(const char* p) {
    std::string q = Lower(p ? p : "");
    for (auto& c : q) if (c == '/') c = '\\';
    while (!q.empty() && q[0] == '\\') q.erase(0, 1);
    for (const char* pre : { "data\\", "meshes\\" }) {
        const size_t n = strlen(pre);
        if (q.compare(0, n, pre) == 0) q.erase(0, n);
    }
    return q;
}

// Texture path after the last "textures\" (generate.py norm_tex_path).
std::string NormTexPath(const char* p) {
    std::string q = Lower(p ? p : "");
    for (auto& c : q) if (c == '/') c = '\\';
    const size_t i = q.rfind("textures\\");
    if (i != std::string::npos) return q.substr(i + 9);
    while (!q.empty() && q[0] == '\\') q.erase(0, 1);
    return q;
}

// extract.py fingerprint(): order-independent, over the vertices the
// triangles reference. FNV-1a 64 over uint32 LE of: used-vertex count, index
// count, AABB floor(x*8+0.5) (min xyz, max xyz), UV bounds floor(u*4096+0.5)
// (min u, min v, max u, max v), UV sums (u, v; wrapped to 32 bits).
}  // namespace

uint64_t Fingerprint(const std::vector<remixapi_HardcodedVertex>& v, const std::vector<uint32_t>& idx,
                     uint32_t* usedOut) {
    std::vector<uint8_t> used(v.size(), 0);
    uint32_t nUsed = 0;
    for (uint32_t i : idx) {
        if (i < v.size() && !used[i]) { used[i] = 1; ++nUsed; }
    }
    if (usedOut) *usedOut = nUsed;
    auto q = [](double x, double s) { return (int64_t)std::floor(x * s + 0.5); };
    std::vector<uint32_t> vals;
    vals.push_back(nUsed);
    vals.push_back((uint32_t)idx.size());
    if (nUsed) {
        double mn[3] = { 1e30, 1e30, 1e30 }, mx[3] = { -1e30, -1e30, -1e30 };
        int64_t umin = INT64_MAX, vmin = INT64_MAX, umax = INT64_MIN, vmax = INT64_MIN, us = 0, vs = 0;
        for (size_t i = 0; i < v.size(); ++i) {
            if (!used[i]) continue;
            for (int k = 0; k < 3; ++k) {
                mn[k] = (std::min)(mn[k], (double)v[i].position[k]);
                mx[k] = (std::max)(mx[k], (double)v[i].position[k]);
            }
            const int64_t qu = q(v[i].texcoord[0], 4096.0), qv = q(v[i].texcoord[1], 4096.0);
            umin = (std::min)(umin, qu); vmin = (std::min)(vmin, qv);
            umax = (std::max)(umax, qu); vmax = (std::max)(vmax, qv);
            us += qu; vs += qv;
        }
        for (int k = 0; k < 3; ++k) vals.push_back((uint32_t)q(mn[k], 8.0));
        for (int k = 0; k < 3; ++k) vals.push_back((uint32_t)q(mx[k], 8.0));
        for (int64_t x : { umin, vmin, umax, vmax, us, vs }) vals.push_back((uint32_t)x);
    }
    uint64_t h = 0xcbf29ce484222325ULL;
    for (uint32_t x : vals) {
        uint8_t b[4];
        memcpy(b, &x, 4);
        for (uint8_t c : b) { h ^= c; h *= 0x100000001b3ULL; }
    }
    return h;
}

namespace {

// ---- index ----
enum class State : uint8_t { kQueued, kReady, kFailed };

struct Entry {
    std::string nif, shape, tex, obj, dds;
    uint32_t srcVerts = 0, srcTris = 0;
    uint64_t fp = 0;
    int band = -1;          // -1 whole shape; 0 = first precombine segment (carries it all); >0 dropped
    bool keepAlpha = false; // "alpha"/"keep" mode: new geometry on the card's own material
    // Hand-made rows (loose-path / loose-fp): matched by the stable mesh key
    // or the census fingerprint alone, no counts / diffuse check.
    enum class Loose : uint8_t { kNo, kPath, kFp } loose = Loose::kNo;
    int shapeIndex = -1;    // loose-path: the key's shape index, -1 = any ("*")
    std::string source;     // index file and line, for log lines
    State state = State::kQueued;
    std::shared_ptr<const Mesh> mesh;
};

struct CensusRow {
    std::string text;
    uint64_t instances = 0;
};

std::mutex g_mx;
std::vector<Entry> g_entries;
std::unordered_map<std::string, std::vector<size_t>> g_byPathShape;
std::unordered_map<uint64_t, std::vector<size_t>> g_byFp;
// Hand-made rows. Written only inside InitOnce (call_once), read-only after.
std::unordered_map<std::string, std::vector<size_t>> g_looseByPathShape;  // NormModelPath|Normalize(shape)
std::unordered_map<uint64_t, std::vector<size_t>> g_looseByFp;
std::unordered_set<std::string> g_looseNifs;
std::unordered_set<std::string> g_nifs;         // model paths that have any override
std::unordered_set<std::string> g_logged;       // decision lines already written
std::unordered_map<std::string, CensusRow> g_census;
std::atomic<uint32_t> g_loaded{0}, g_failed{0};
std::atomic<uint64_t> g_nPath{0}, g_nFp{0}, g_nSeg{0}, g_nSegDrop{0}, g_nMiss{0}, g_nPending{0};
std::atomic<uint64_t> g_frames{0};

std::vector<std::string> Split(const std::string& s, char sep) {
    std::vector<std::string> out;
    size_t a = 0;
    for (;;) {
        const size_t b = s.find(sep, a);
        out.push_back(s.substr(a, b == std::string::npos ? std::string::npos : b - a));
        if (b == std::string::npos) break;
        a = b + 1;
    }
    return out;
}

std::string RootRelative(const std::string& root, std::string rel) {
    for (auto& ch : rel) if (ch == '/') ch = '\\';
    while (!rel.empty() && rel[0] == '\\') rel.erase(0, 1);
    return root + "\\" + rel;
}

// One index file. Rows:
//   v3 (tools/foliage_mesher):
//     model path|shape name|used verts|tris|fingerprint|source diffuse|obj|dds or -|band|mode
//   hand-made, matched by the stable mesh key (docs/modding-replacements.md):
//     loose-path|model path|shape name|shape index or *|obj|dds or -|mode
//   hand-made, matched by the census fingerprint (engine grass, precombines):
//     loose-fp|fingerprint (16 hex)|obj|dds or -|mode
// mode: opaque | alpha (= keep: the card's own material). Paths in a file
// are relative to the MeshOverrides folder.
size_t ReadIndexFile(const std::string& root, const std::string& file, size_t& rejected) {
    std::ifstream f(root + "\\" + file);
    if (!f) return 0;
    size_t rows = 0, lineNo = 0;
    std::string line;
    auto reject = [&](const char* why) {
        ++rejected;
        if (rejected <= 32)
            _MESSAGE("FO4RemixPlugin: [MeshOverride] %s line %zu skipped: %s", file.c_str(), lineNo, why);
    };
    while (std::getline(f, line)) {
        ++lineNo;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        while (!line.empty() && (line.back() == ' ' || line.back() == '\t')) line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        const auto c = Split(line, '|');
        Entry e;
        e.source = file + ":" + std::to_string(lineNo);
        const std::string kind = Lower(c[0]);
        auto mode = [&](const std::string& m, bool& ok) {
            const std::string l = Lower(m);
            ok = l == "opaque" || l == "alpha" || l == "keep";
            return l != "opaque";
        };
        if (kind == "loose-path") {
            if (c.size() != 7) { reject("loose-path wants 7 fields: loose-path|model|shape|index or *|obj|dds or -|mode"); continue; }
            e.loose = Entry::Loose::kPath;
            e.nif = NormModelPath(c[1].c_str());
            if (e.nif.size() < 5 || e.nif.compare(e.nif.size() - 4, 4, ".nif") != 0) { reject("model path is not a .nif"); continue; }
            e.shape = AssetKeys::Normalize(c[2]);
            if (c[3] == "*") e.shapeIndex = -1;
            else {
                char* end = nullptr;
                const long v = strtol(c[3].c_str(), &end, 10);
                if (end == c[3].c_str() || *end || v < 0) { reject("shape index must be a number or *"); continue; }
                e.shapeIndex = (int)v;
            }
            e.obj = RootRelative(root, c[4]);
            e.dds = (c[5] == "-" || c[5].empty()) ? std::string() : RootRelative(root, c[5]);
            bool ok = false;
            e.keepAlpha = mode(c[6], ok);
            if (!ok) { reject("mode must be opaque, alpha or keep"); continue; }
        } else if (kind == "loose-fp") {
            if (c.size() != 5) { reject("loose-fp wants 5 fields: loose-fp|fingerprint|obj|dds or -|mode"); continue; }
            e.loose = Entry::Loose::kFp;
            char* end = nullptr;
            e.fp = strtoull(c[1].c_str(), &end, 16);
            if (end == c[1].c_str() || *end) { reject("fingerprint must be hex (the census line's fp=)"); continue; }
            e.obj = RootRelative(root, c[2]);
            e.dds = (c[3] == "-" || c[3].empty()) ? std::string() : RootRelative(root, c[3]);
            bool ok = false;
            e.keepAlpha = mode(c[4], ok);
            if (!ok) { reject("mode must be opaque, alpha or keep"); continue; }
        } else {
            if (c.size() < 10) { reject("not a v3 row (10 fields), loose-path or loose-fp row"); continue; }
            e.nif = NormModelPath(c[0].c_str());
            e.shape = Lower(c[1]);
            e.srcVerts = (uint32_t)strtoul(c[2].c_str(), nullptr, 10);
            e.srcTris = (uint32_t)strtoul(c[3].c_str(), nullptr, 10);
            e.fp = strtoull(c[4].c_str(), nullptr, 16);
            e.tex = NormTexPath(c[5].c_str());
            e.obj = RootRelative(root, c[6]);
            e.dds = (c[7] == "-") ? std::string() : RootRelative(root, c[7]);
            e.band = atoi(c[8].c_str());
            e.keepAlpha = (c[9] == "alpha");
        }
        const size_t i = g_entries.size();
        switch (e.loose) {
            case Entry::Loose::kPath:
                g_looseByPathShape[e.nif + "|" + e.shape].push_back(i);
                g_looseNifs.insert(e.nif);
                break;
            case Entry::Loose::kFp:
                g_looseByFp[e.fp].push_back(i);
                break;
            default:
                if (e.band < 0) g_byPathShape[e.nif + "|" + e.shape].push_back(i);
                g_byFp[e.fp].push_back(i);
                g_nifs.insert(e.nif);
                break;
        }
        g_entries.push_back(std::move(e));
        ++rows;
    }
    return rows;
}

// index.txt (the generator's) first, then every other *.txt in the folder in
// name order, so a mod can ship its own rows file next to the generator's.
size_t ReadIndex(const std::string& root, std::string& files) {
    std::vector<std::string> names;
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA((root + "\\*.txt").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            const std::string n = fd.cFileName;
            if (Lower(n) != "index.txt") names.push_back(n);
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    std::sort(names.begin(), names.end(), [](const std::string& a, const std::string& b) { return Lower(a) < Lower(b); });
    names.insert(names.begin(), "index.txt");
    size_t rejected = 0;
    for (const auto& n : names) {
        const size_t r = ReadIndexFile(root, n, rejected);
        if (r) files += (files.empty() ? "" : ", ") + n + "=" + std::to_string(r);
    }
    if (rejected) _MESSAGE("FO4RemixPlugin: [MeshOverride] %zu index line(s) skipped (first 32 logged)", rejected);
    return g_entries.size();
}

void Loader() {
    std::vector<std::tuple<std::string, std::string, bool, bool>> jobs;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        for (const auto& e : g_entries) jobs.emplace_back(e.obj, e.dds, e.keepAlpha, e.loose != Entry::Loose::kNo);
    }
    std::unordered_map<std::string, std::shared_ptr<const Mesh>> meshCache;   // bands share an obj
    std::unordered_map<std::string, std::shared_ptr<const ExtractedTexture>> texCache;
    for (size_t i = 0; i < jobs.size(); ++i) {
        const auto& [obj, dds, keepAlpha, handMade] = jobs[i];
        // Bands share an obj; rows that differ in texture or mode do not.
        const std::string cacheKey = Lower(obj) + "|" + Lower(dds) + (keepAlpha ? "|a" : "|o") + (handMade ? "|h" : "");
        std::shared_ptr<const Mesh> mesh;
        bool ok = false;
        try {
            auto mc = meshCache.find(cacheKey);
            if (mc != meshCache.end()) {
                mesh = mc->second;
                ok = mesh != nullptr;
            } else {
                auto m = std::make_shared<Mesh>();
                ok = ParseObj(obj, *m);
                if (ok) {
                    m->keepAlpha = keepAlpha;
                    m->handMade = handMade;
                    if (!dds.empty()) {
                        const std::string key = Lower(dds);
                        auto it = texCache.find(key);
                        if (it == texCache.end())
                            it = texCache.emplace(key, LoadDds(dds, Fnv("FO4Remix.MeshOverride:" + key) | 1ULL)).first;
                        m->albedo = it->second;
                        if (!m->albedo)
                            _MESSAGE("FO4RemixPlugin: [MeshOverride] %s: not an uncompressed 32-bit RGBA DDS -- "
                                     "the shape keeps its own diffuse", dds.c_str());
                    }
                    mesh = m;
                }
                meshCache.emplace(cacheKey, ok ? mesh : nullptr);
            }
        } catch (...) {
            ok = false;
        }
        std::lock_guard<std::mutex> lk(g_mx);
        Entry& e = g_entries[i];
        e.state = ok ? State::kReady : State::kFailed;
        if (ok) e.mesh = mesh;
        (ok ? g_loaded : g_failed).fetch_add(1, std::memory_order_relaxed);
        if (!ok) _MESSAGE("FO4RemixPlugin: [MeshOverride] failed to load %s", obj.c_str());
    }
    _MESSAGE("FO4RemixPlugin: [MeshOverride] loaded=%u failed=%u (of %zu index rows) meshes=%zu textures=%zu",
             g_loaded.load(), g_failed.load(), jobs.size(), meshCache.size(), texCache.size());
}

void InitOnce() {
    static std::once_flag once;
    std::call_once(once, [] {
        const std::string root = OverrideRoot();
        size_t n = 0;
        std::string files;
        {
            std::lock_guard<std::mutex> lk(g_mx);
            if (!root.empty()) n = ReadIndex(root, files);
        }
        _MESSAGE("FO4RemixPlugin: [MeshOverride] indexed %zu row(s) (%zu model/shape keys, %zu fingerprints, "
                 "%zu NIFs; hand-made: %zu loose-path keys over %zu NIFs, %zu loose-fp) from %s (%s)", n,
                 g_byPathShape.size(), g_byFp.size(), g_nifs.size(), g_looseByPathShape.size(),
                 g_looseNifs.size(), g_looseByFp.size(), root.c_str(), files.empty() ? "no rows" : files.c_str());
        if (n) std::thread(Loader).detach();
    });
}

template <class M, class K>
const std::vector<size_t>* Find(const M& m, const K& k) {
    auto it = m.find(k);
    return it == m.end() ? nullptr : &it->second;
}

// Candidates fitting the live geometry. `why` gets the first rejection, with
// the key that failed and the values on both sides (the census reason).
std::vector<size_t> Filter(const std::vector<size_t>* list, uint32_t verts, uint32_t tris,
                           const std::string& tex, std::string& why) {
    std::vector<size_t> out;
    if (!list) return out;
    for (size_t i : *list) {
        const Entry& e = g_entries[i];
        char buf[512];
        if (e.srcVerts != verts || e.srcTris != tris) {
            if (why.empty()) {
                sprintf_s(buf, "count-mismatch (%s wants verts=%u tris=%u)", e.source.c_str(), e.srcVerts, e.srcTris);
                why = buf;
            }
            continue;
        }
        if (tex.empty() || e.tex != tex) {
            if (why.empty() || why.compare(0, 5, "count") == 0) {
                sprintf_s(buf, "tex-mismatch (%s wants diffuse %s)", e.source.c_str(), e.tex.c_str());
                why = buf;
            }
            continue;
        }
        out.push_back(i);
    }
    return out;
}

// All candidates must name the same override file and band -> unique.
bool Unique(const std::vector<size_t>& c) {
    for (size_t i : c)
        if (g_entries[i].obj != g_entries[c[0]].obj || g_entries[i].band != g_entries[c[0]].band) return false;
    return !c.empty();
}

void Census(const std::string& nif, const char* shape, const std::string& tex, uint32_t verts, uint32_t tris,
            uint64_t fp, bool alphaTest, bool alphaBlend, bool segment, const char* reason, uint32_t instances) {
    const std::string key = nif + "|" + (shape ? shape : "") + "|" + std::to_string(tris) + "|" + tex;
    auto it = g_census.find(key);
    if (it == g_census.end()) {
        if (g_census.size() >= 8192) return;
        char buf[768];
        sprintf_s(buf, "nif=%s shape=\"%s\" verts=%u tris=%u tex=%s fp=%016llx alphaTest=%d alphaBlend=%d%s "
                  "reason=%s", nif.empty() ? "?" : nif.c_str(), shape ? shape : "", verts, tris,
                  tex.empty() ? "?" : tex.c_str(), (unsigned long long)fp, alphaTest ? 1 : 0, alphaBlend ? 1 : 0,
                  segment ? " precombineSegment=1" : "", reason);
        it = g_census.emplace(key, CensusRow{ buf, 0 }).first;
        _MESSAGE("FO4RemixPlugin: [MeshOverride] census %s", buf);
    }
    it->second.instances += instances;
}

}  // namespace

bool WantsNonAlphaShapes() {
    if (!g_config.foliageMeshOverrides) return false;
    InitOnce();
    return !g_looseNifs.empty();
}

Status Request(const void* geometry, const char* shapeName, const char* diffuseName,
               const std::vector<remixapi_HardcodedVertex>& vertices, const std::vector<uint32_t>& indices,
               bool alphaTest, bool alphaBlend, uint32_t instances, bool segment,
               std::shared_ptr<const Mesh>& out, bool* dropSegment) {
    if (dropSegment) *dropSegment = false;
    if (!g_config.foliageMeshOverrides) return Status::kNone;
    InitOnce();
    char model[264] = "";
    const bool haveModel = geometry && AssetKeys::ModelPathOf(geometry, model, sizeof(model));
    const std::string nif = haveModel ? NormModelPath(model) : std::string();
    const bool alphaCard = alphaTest && !alphaBlend;
    // g_loose* are read-only after InitOnce.
    const bool looseNif = haveModel && !segment && g_looseNifs.count(nif) != 0;
    // Opaque shapes are only looked at for hand-made loose-path rows of their
    // model; nothing else about them is counted or logged.
    if (!alphaCard && !alphaBlend && !looseNif) return Status::kNone;
    // The stable mesh key's shape index (only needed for loose-path rows).
    int looseIndex = -1;
    if (looseNif) {
        std::string key;
        if (AssetKeys::MeshPathName(geometry, shapeName, key)) {
            const size_t bar = key.rfind('|');
            if (bar != std::string::npos) looseIndex = atoi(key.c_str() + bar + 1);
        }
    }
    const std::string shape = Lower(shapeName ? shapeName : "");
    const std::string tex = NormTexPath(diffuseName);
    uint32_t verts = 0;
    const uint64_t fp = Fingerprint(vertices, indices, &verts);
    const uint32_t tris = (uint32_t)(indices.size() / 3);

    std::lock_guard<std::mutex> lk(g_mx);
    enum class Kind { kNone, kPath, kFp, kSeg, kLoosePath, kLooseFp } kind = Kind::kNone;
    std::string reason;
    size_t pick = SIZE_MAX;
    // 1. Hand-made rows by the stable mesh key: model + shape name + shape
    //    index (or any index). No counts, fingerprint or diffuse check.
    if (looseNif) {
        auto it = g_looseByPathShape.find(nif + "|" + AssetKeys::Normalize(shapeName ? shapeName : ""));
        if (it != g_looseByPathShape.end()) {
            size_t any = SIZE_MAX;
            for (size_t i : it->second) {
                const Entry& e = g_entries[i];
                if (e.shapeIndex == looseIndex && pick == SIZE_MAX) pick = i;
                if (e.shapeIndex < 0 && any == SIZE_MAX) any = i;
            }
            if (pick == SIZE_MAX) pick = any;
            if (pick != SIZE_MAX) kind = Kind::kLoosePath;
            else reason = "loose-path: shape index " + std::to_string(looseIndex) + " not listed for this shape";
        } else {
            reason = "loose-path: model listed, shape name \"" + AssetKeys::Normalize(shapeName ? shapeName : "") +
                     "\" not";
        }
    }
    // 2. Hand-made rows by the census fingerprint (alpha-tested cards and
    //    precombine segments; the fingerprint already holds the counts).
    if (kind == Kind::kNone && alphaCard && !g_looseByFp.empty()) {
        auto it = g_looseByFp.find(fp);
        if (it != g_looseByFp.end()) { kind = Kind::kLooseFp; pick = it->second[0]; reason.clear(); }
    }
    // 3. Generated rows (strict): path + shape + counts + diffuse, else
    //    fingerprint + counts + diffuse.
    if (kind == Kind::kNone && alphaCard && !g_entries.empty()) {
        bool ambiguous = false;
        std::string why;
        if (haveModel && !segment) {
            auto c = Filter(Find(g_byPathShape, nif + "|" + shape), verts, tris, tex, why);
            if (Unique(c)) { kind = Kind::kPath; pick = c[0]; }
            else if (c.size() > 1) ambiguous = true;
        }
        if (kind == Kind::kNone && !ambiguous) {
            // Same fingerprint + counts + diffuse = the same card geometry and
            // texture; also how precombine segments (no form) are matched.
            auto c = Filter(Find(g_byFp, fp), verts, tris, tex, why);
            if (!segment) {  // whole-shape rows only for whole shapes
                c.erase(std::remove_if(c.begin(), c.end(), [](size_t i) { return g_entries[i].band >= 0; }), c.end());
            }
            if (Unique(c)) { kind = segment ? Kind::kSeg : Kind::kFp; pick = c[0]; }
            else if (!c.empty()) ambiguous = true;
        }
        // No name fallback: shape names repeat across NIFs (props\BottleCapTin
        // matched landscape\plants\BottleCapTin). Path + fingerprint only.
        if (kind == Kind::kNone && reason.empty()) {
            if (ambiguous) reason = "ambiguous (several generated rows fit)";
            else if (!why.empty()) reason = why;
            else if (haveModel && g_nifs.count(nif)) reason = "fp-mismatch (model in index, shape/fingerprint not)";
            else if (haveModel) reason = "no-index";
            else if (segment) reason = "no-form (precombine segment, fp not in index)";
            else reason = "no-form (fp not in index)";
        }
    }
    if (kind == Kind::kNone) {
        if (reason.empty()) reason = alphaBlend ? "alpha-blended (not handled)" : "no-index";
        g_nMiss.fetch_add(1, std::memory_order_relaxed);
        Census(nif, shapeName, tex, verts, tris, fp, alphaTest, alphaBlend, segment, reason.c_str(), instances);
        return Status::kNone;
    }
    static const char* const kKindNames[] = { "none", "path", "fp", "seg", "loose-path", "loose-fp" };
    const char* kindName = kKindNames[(int)kind];
    const Entry& e = g_entries[pick];
    const std::string logKey = shape + "|" + (haveModel ? nif : e.nif) + "|" + std::to_string(tris) + "|" + kindName;
    if (g_logged.size() < 8192 && g_logged.insert(logKey).second) {
        _MESSAGE("FO4RemixPlugin: [MeshOverride] match=%s nif=%s shape=\"%s\" index=%d tris=%u band=%d mode=%s "
                 "override=%s (%s)",
                 kindName, haveModel ? nif.c_str() : e.nif.c_str(), shapeName ? shapeName : "", looseIndex, tris,
                 e.band, e.keepAlpha ? "alpha" : "opaque", e.obj.c_str(), e.source.c_str());
    }
    if (e.state == State::kQueued) { g_nPending.fetch_add(1, std::memory_order_relaxed); return Status::kPending; }
    if (e.state == State::kFailed) {
        // Matched, but the file did not load ("failed to load" line at
        // startup): the shape keeps its own geometry. Counted as a miss.
        g_nMiss.fetch_add(1, std::memory_order_relaxed);
        Census(nif, shapeName, tex, verts, tris, fp, alphaTest, alphaBlend, segment,
               ("override did not load: " + e.obj).c_str(), instances);
        return Status::kNone;
    }
    if (segment && e.band > 0) {
        g_nSegDrop.fetch_add(1, std::memory_order_relaxed);
        if (dropSegment) *dropSegment = true;
        return Status::kReady;
    }
    const bool fpKind = kind == Kind::kFp || (kind == Kind::kLooseFp && !segment);
    const bool segKind = kind == Kind::kSeg || (kind == Kind::kLooseFp && segment);
    (fpKind ? g_nFp : segKind ? g_nSeg : g_nPath).fetch_add(1, std::memory_order_relaxed);
    out = e.mesh;
    return Status::kReady;
}

void Apply(ExtractedMesh& mesh, const Mesh& ovr, TextureSupply& newTextures) {
    mesh.vertices = ovr.vertices;
    mesh.indices = ovr.indices;
    // New vertices: the mesh takes the CreateMesh path, never the v-next
    // one (the submit's vertex-hash gate would send it there anyway; this
    // makes it explicit and drops the stale segment remap).
    mesh.engineSource.reset();
    mesh.engineRemap.clear();
    mesh.engineVertexHash = 0;
    // Generated blades/cards are double-sided; a hand-made mesh on the
    // shape's own material keeps the shape's sidedness.
    if (!(ovr.handMade && ovr.keepAlpha)) mesh.isTwoSided = true;
    if (ovr.keepAlpha) {
        // Tight cards: same UVs, texture and alpha test as the card, only
        // the empty area is gone. Normal/spec maps stay valid.
        return;
    }
    // Solid geometry: opaque, no cutout / alpha test. Normal, spec and
    // height maps belong to the card's UV layout, so they are dropped.
    mesh.alphaTestEnabled = false;
    mesh.alphaTestType = 7;  // VK_COMPARE_OP_ALWAYS
    mesh.vertexAlphaModulate = false;
    mesh.ignoreOpacityMicromap = true;
    mesh.normalTextureHash = 0;
    mesh.roughnessTextureHash = 0;
    mesh.heightTextureHash = 0;
    if (ovr.albedo) {
        newTextures.push_back(ovr.albedo);
        mesh.diffuseTextureHash = ovr.albedo->hash;
        // The game's texture names no longer describe this material.
        mesh.materialAssetName.clear();
    }
}

void OnFrame() {
    if (!g_config.foliageMeshOverrides) return;
    const uint64_t f = g_frames.fetch_add(1, std::memory_order_relaxed) + 1;
    if (f % 600 == 0) {
        _MESSAGE("FO4RemixPlugin: [MeshOverride] summary frames=%llu used path=%llu fp=%llu seg=%llu segDropped=%llu "
                 "miss=%llu pendingWaits=%llu loaded=%u failed=%u",
                 (unsigned long long)f, (unsigned long long)g_nPath.load(), (unsigned long long)g_nFp.load(),
                 (unsigned long long)g_nSeg.load(), (unsigned long long)g_nSegDrop.load(),
                 (unsigned long long)g_nMiss.load(), (unsigned long long)g_nPending.load(),
                 g_loaded.load(), g_failed.load());
    }
    if (f % 1800 == 0) {
        std::vector<std::pair<uint64_t, std::string>> top;
        {
            std::lock_guard<std::mutex> lk(g_mx);
            for (const auto& kv : g_census) top.emplace_back(kv.second.instances, kv.second.text);
        }
        std::sort(top.begin(), top.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        _MESSAGE("FO4RemixPlugin: [MeshOverride] census-top frames=%llu unique=%zu (instances = resolved drawables "
                 "+ precombine records)", (unsigned long long)f, top.size());
        for (size_t i = 0; i < top.size() && i < 20; ++i) {
            _MESSAGE("FO4RemixPlugin: [MeshOverride] census-top #%zu instances=%llu %s", i + 1,
                     (unsigned long long)top[i].first, top[i].second.c_str());
        }
    }
}

Counters GetCounters() {
    Counters c;
    c.path = g_nPath.load(std::memory_order_relaxed);
    c.fp = g_nFp.load(std::memory_order_relaxed);
    c.seg = g_nSeg.load(std::memory_order_relaxed);
    c.segDropped = g_nSegDrop.load(std::memory_order_relaxed);
    c.miss = g_nMiss.load(std::memory_order_relaxed);
    c.pending = g_nPending.load(std::memory_order_relaxed);
    c.loaded = g_loaded.load(std::memory_order_relaxed);
    c.failed = g_failed.load(std::memory_order_relaxed);
    return c;
}

}  // namespace MeshOverride
