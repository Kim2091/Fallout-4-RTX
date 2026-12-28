#include "asset_keys.h"

#include "config.h"
#include "fo4_diagnostics.h"
#include "semantic_capture.h"  // GetLeafClassName
#include "layout/bs_fade_node.h"
#include "layout/ni_av_object.h"
#include "layout/tes_form.h"
#include "layout/tes_object_refr.h"
#include "f4se/PluginAPI.h"  // _MESSAGE

#include <windows.h>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace AssetKeys {
namespace {

constexpr uintptr_t kOffNiName = Layout::NiAVObject::kName;
constexpr uintptr_t kOffNiParent = Layout::NiAVObject::kParent;
constexpr uintptr_t kOffNiFlags = Layout::NiAVObject::kFlags;
constexpr uint64_t  kNiFlagTopFadeNode = 1ull << 14;
constexpr uintptr_t kOffFadeNodeOwner = Layout::BSFadeNode::kOwnerRef;
constexpr uintptr_t kOffRefrBaseForm = Layout::TESObjectREFR::kBaseForm;
constexpr uintptr_t kOffFormType = Layout::TESForm::kFormType;
constexpr uintptr_t kOffFormId = Layout::TESForm::kFormID;
constexpr uintptr_t kOffFormFiles = 0x08;   // TESForm: file list (see FormName)
constexpr uintptr_t kOffModInfoName = 0x70; // ModInfo (TESFile): char name[260]
// NiNode::m_children (NiTArray at +0x120): data +0x128, emptyRunStart +0x132.
constexpr uintptr_t kOffChildData = 0x128;
constexpr uintptr_t kOffChildCount = 0x132;
constexpr uint8_t kFormTypeNpc = 0x2D;   // NPC_
constexpr uint8_t kFormTypeActor = 0x41; // ACHR

// Reject addresses no user-mode read can succeed on (null page, kernel or
// non-canonical values such as 0xCCCC... fill) before raising an exception:
// a caught fault costs microseconds on Windows but far more under Wine, and
// the off-desktop test runs (2026-12-02) counted ~13 per second here, almost
// all from garbage string-entry pointers in ReadFixedString.
inline bool Plausible(uintptr_t a, size_t n) {
    return a >= 0x10000 && a < 0x00007FFFFFFF0000ull - n;
}

bool PeekQ(uintptr_t a, uint64_t* out) {
    if (!Plausible(a, 8)) return false;
    __try { *out = *reinterpret_cast<const volatile uint64_t*>(a); return true; }
    __except (1) { return false; }
}

bool PeekBytes(uintptr_t a, void* dst, size_t n) {
    if (!Plausible(a, n)) return false;
    __try { memcpy(dst, reinterpret_cast<const void*>(a), n); return true; }
    __except (1) { return false; }
}

// StringCache::Entry: +0x08 state (0x4000 = external -> +0x10), +0x18 chars.
bool ReadFixedString(uintptr_t entry, char* out, size_t cap) {
    for (int hop = 0; hop < 4 && entry; ++hop) {
        uint32_t state = 0;
        if (!PeekBytes(entry + 0x08, &state, 4)) return false;
        if (!(state & 0x4000)) break;
        uint64_t ext = 0;
        if (!PeekQ(entry + 0x10, &ext)) return false;
        entry = (uintptr_t)ext;
    }
    if (!entry || entry < 0x10000) return false;
    if (!PeekBytes(entry + 0x18, out, cap - 1)) return false;
    out[cap - 1] = 0;
    return true;
}

// The top fade node that owns a reference above `geometry`, and the reference.
bool FindOwner(const void* geometry, uintptr_t* root, uintptr_t* owner) {
    uintptr_t node = reinterpret_cast<uintptr_t>(geometry);
    for (int hop = 0; hop < 48 && node; ++hop) {
        uint64_t fl = 0;
        if (!PeekQ(node + kOffNiFlags, &fl)) return false;
        if (fl & kNiFlagTopFadeNode) {
            uint64_t ref = 0;
            if (!PeekQ(node + kOffFadeNodeOwner, &ref)) return false;
            if (ref) {
                *root = node;
                *owner = (uintptr_t)ref;
                return true;
            }
        }
        uint64_t parent = 0;
        if (!PeekQ(node + kOffNiParent, &parent)) return false;
        node = (uintptr_t)parent;
    }
    return false;
}

uint8_t FormTypeOf(uintptr_t form) {
    uint8_t t = 0;
    if (!form || !PeekBytes(form + kOffFormType, &t, 1)) return 0;
    return t;
}

// First "*.nif" string held by the base form (its TESModel / model swap).
// Offsets differ per form type, so the form is scanned for a BSFixedString
// that reads as a .nif path rather than hard-coding one layout.
bool BaseFormModel(uintptr_t base, char* out, size_t cap) {
    char buf[264];
    for (uintptr_t off = 0x20; off <= 0x1A0; off += 8) {
        uint64_t p = 0;
        if (!PeekQ(base + off, &p) || p < 0x10000 || (p & 7)) continue;
        if (!ReadFixedString((uintptr_t)p, buf, sizeof(buf))) continue;
        size_t n = 0;
        bool ok = true;
        for (; n < sizeof(buf) - 1 && buf[n]; ++n) {
            const unsigned char ch = (unsigned char)buf[n];
            if (ch < 0x20 || ch > 0x7E) { ok = false; break; }
        }
        if (!ok || n < 5) continue;
        if (_strnicmp(buf + n - 4, ".nif", 4) != 0) continue;
        strncpy_s(out, cap, buf, _TRUNCATE);
        return true;
    }
    return false;
}

bool IsNodeClass(const char* cls) {
    return std::strstr(cls, "Node") != nullptr || std::strstr(cls, "Tree") != nullptr;
}

// Shape index per geometry for one reference's 3D: the count of earlier
// shapes with the same name (interned BSFixedString entry) in a depth-first
// walk, children in array order.
void BuildShapeIndex(uintptr_t root, std::unordered_map<uintptr_t, uint32_t>& out) {
    constexpr size_t kMaxVisited = 8192;
    constexpr uint16_t kMaxChildren = 1024;
    std::vector<uintptr_t> stack;
    stack.push_back(root);
    std::unordered_map<uint64_t, uint32_t> counts;
    size_t visited = 0;
    while (!stack.empty() && visited < kMaxVisited) {
        const uintptr_t obj = stack.back();
        stack.pop_back();
        ++visited;
        char cls[64] = "";
        SemanticCapture::GetLeafClassName(reinterpret_cast<void*>(obj), cls, sizeof(cls));
        if (!cls[0] || cls[0] == '?') continue;
        if (IsNodeClass(cls)) {
            uint64_t data = 0;
            uint16_t count = 0;
            if (!PeekQ(obj + kOffChildData, &data) || !data ||
                !PeekBytes(obj + kOffChildCount, &count, sizeof(count)) || count > kMaxChildren) {
                continue;
            }
            for (uint16_t i = count; i-- > 0;) {
                uint64_t child = 0;
                if (PeekQ((uintptr_t)data + (uintptr_t)i * 8, &child) && child) {
                    stack.push_back((uintptr_t)child);
                }
            }
        } else {
            uint64_t nameEntry = 0;
            PeekQ(obj + kOffNiName, &nameEntry);
            out[obj] = counts[nameEntry]++;
        }
    }
}

struct ShapeIndexEntry {
    uintptr_t owner = 0;
    uint64_t frame = 0;
    std::unordered_map<uintptr_t, uint32_t> index;
};
std::mutex g_shapeIndexMx;
std::unordered_map<uintptr_t, ShapeIndexEntry> g_shapeIndex;  // by root node
constexpr uint64_t kShapeIndexMaxAge = 600;   // frames
constexpr size_t kShapeIndexMaxRoots = 4096;

uint32_t ShapeIndexOf(uintptr_t root, uintptr_t owner, uintptr_t geometry) {
    std::lock_guard<std::mutex> lk(g_shapeIndexMx);
    const uint64_t now = Diagnostics::CurrentFrameIndex();
    auto it = g_shapeIndex.find(root);
    const bool fresh = it != g_shapeIndex.end() && it->second.owner == owner &&
                       now - it->second.frame < kShapeIndexMaxAge;
    if (fresh) {
        auto f = it->second.index.find(geometry);
        if (f != it->second.index.end()) return f->second;
        // Walked this frame already: the shape is not under the root.
        if (it->second.frame == now) return 0;
    }
    if (it == g_shapeIndex.end() && g_shapeIndex.size() >= kShapeIndexMaxRoots) {
        g_shapeIndex.clear();
    }
    ShapeIndexEntry& e = g_shapeIndex[root];
    e.owner = owner;
    e.frame = now;
    e.index.clear();
    BuildShapeIndex(root, e.index);
    auto f = e.index.find(geometry);
    return f != e.index.end() ? f->second : 0;
}

// Lowercase, forward slashes, no leading slashes or "./", no "data/".
std::string RelativeGamePath(const char* p) {
    std::string s = Normalize(p ? p : "");
    for (;;) {
        if (!s.empty() && s[0] == '/') s.erase(0, 1);
        else if (s.compare(0, 2, "./") == 0) s.erase(0, 2);
        else break;
    }
    if (s.compare(0, 5, "data/") == 0) s.erase(0, 5);
    return s;
}

bool EndsWith(const std::string& s, const char* suffix) {
    const size_t n = std::strlen(suffix);
    return s.size() >= n && s.compare(s.size() - n, n, suffix) == 0;
}

// "textures/..." for a .dds file name, "-" otherwise.
std::string TexturePart(const char* name) {
    std::string s = RelativeGamePath(name);
    if (!EndsWith(s, ".dds")) return "-";
    if (s.compare(0, 9, "textures/") != 0) s = "textures/" + s;
    return s;
}

// ---- registry and logging (Remix thread, guarded for the pick) ----
constexpr size_t kMaxNames = 131072;
std::mutex g_regMx;
std::unordered_map<uint64_t, std::string> g_names;
std::unordered_set<uint64_t> g_logged;
std::unordered_map<uint64_t, uint64_t> g_aliasKey;  // mesh content handle -> first key
std::atomic<uint64_t> g_meshPath{0}, g_meshGeom{0}, g_materials{0}, g_lights{0}, g_splits{0};
std::atomic<uint32_t> g_logLines{0};
constexpr uint32_t kMaxLogLines = 20000;
std::atomic<bool> g_pickRequested{false};
uint64_t g_frames = 0;

void Remember(uint64_t key, const std::string& name) {
    if (g_names.size() >= kMaxNames && g_names.find(key) == g_names.end()) return;
    g_names[key] = name;
}

}  // namespace

std::string Normalize(const std::string& name) {
    std::string out;
    out.reserve(name.size());
    for (char c : name) {
        if (c == '\\') c = '/';
        else if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (c == '/' && !out.empty() && out.back() == '/') continue;
        out.push_back(c);
    }
    return out;
}

uint64_t KeyOf(const std::string& name) {
    const std::string n = Normalize(name);
    uint64_t h = 0xCBF29CE484222325ULL;
    for (char c : n) {
        h ^= (uint8_t)c;
        h *= 0x100000001B3ULL;
    }
    return h != 0 ? h : 1;
}

bool ModelPathOf(const void* geometry, char* out, size_t cap, uintptr_t* outOwner) {
    if (outOwner) *outOwner = 0;
    uintptr_t root = 0, owner = 0;
    if (!geometry || !FindOwner(geometry, &root, &owner)) return false;
    if (outOwner) *outOwner = owner;
    uint64_t base = 0;
    if (!PeekQ(owner + kOffRefrBaseForm, &base) || !base) return false;
    return BaseFormModel((uintptr_t)base, out, cap);
}

bool MeshPathName(const void* geometry, const char* shapeName, std::string& out) {
    uintptr_t root = 0, owner = 0;
    if (!geometry || !FindOwner(geometry, &root, &owner)) return false;
    uint64_t base = 0;
    if (!PeekQ(owner + kOffRefrBaseForm, &base) || !base) return false;
    // Actors: the base form's model is not the file their parts come from.
    if (FormTypeOf(owner) == kFormTypeActor || FormTypeOf((uintptr_t)base) == kFormTypeNpc) return false;
    char model[264] = "";
    if (!BaseFormModel((uintptr_t)base, model, sizeof(model))) return false;
    std::string path = RelativeGamePath(model);
    if (path.compare(0, 7, "meshes/") != 0) path = "meshes/" + path;
    const uint32_t index = ShapeIndexOf(root, owner, reinterpret_cast<uintptr_t>(geometry));
    out = path + "|" + Normalize(shapeName ? shapeName : "") + "|" + std::to_string(index);
    return true;
}

bool FormName(uintptr_t form, std::string& out) {
    if (!form) return false;
    uint32_t id = 0;
    if (!PeekBytes(form + kOffFormId, &id, sizeof(id))) return false;
    const uint32_t index = id >> 24;
    if (index == 0xFF) return false;  // made at runtime
    // TESForm +0x08: the file list {ModInfo** entries, u32 count}; the first
    // entry is the file that defines the form. ModInfo name: char[260] at +0x70.
    uint64_t files = 0, entries = 0, first = 0;
    uint32_t count = 0;
    if (!PeekQ(form + kOffFormFiles, &files) || !files || !PeekQ((uintptr_t)files, &entries) || !entries ||
        !PeekBytes((uintptr_t)files + 8, &count, sizeof(count)) || count == 0 || count >= 256 ||
        !PeekQ((uintptr_t)entries, &first) || !first) {
        return false;
    }
    char name[261] = "";
    if (!PeekBytes((uintptr_t)first + kOffModInfoName, name, sizeof(name) - 1)) return false;
    name[sizeof(name) - 1] = 0;
    size_t n = 0;
    for (; name[n]; ++n) {
        const unsigned char ch = (unsigned char)name[n];
        if (ch < 0x20 || ch > 0x7E) return false;
    }
    if (n == 0) return false;
    const uint32_t local = index == 0xFE ? (id & 0xFFF) : (id & 0xFFFFFF);
    char idBuf[16];
    sprintf_s(idBuf, "%06x", local);
    out = Normalize(name) + "|" + idBuf;
    return true;
}

bool BaseModelPath(uintptr_t base, std::string& out) {
    char model[264] = "";
    if (!base || !BaseFormModel(base, model, sizeof(model))) return false;
    out = RelativeGamePath(model);
    if (out.compare(0, 7, "meshes/") != 0) out = "meshes/" + out;
    return true;
}

bool ReferenceLightName(uintptr_t refr, std::string& out) {
    std::string form;
    if (!FormName(refr, form)) return false;
    out = "light|" + form;
    return true;
}

bool AttachedLightName(uintptr_t niLight, std::string& out) {
    if (!niLight) return false;
    char lightName[264] = "";
    uint64_t nameEntry = 0;
    if (PeekQ(niLight + kOffNiName, &nameEntry) && nameEntry) {
        if (!ReadFixedString((uintptr_t)nameEntry, lightName, sizeof(lightName))) lightName[0] = 0;
    }
    uintptr_t root = 0, owner = 0;
    if (!FindOwner(reinterpret_cast<const void*>(niLight), &root, &owner)) {
        if (!lightName[0]) return false;
        out = std::string("light|node|") + Normalize(lightName);
        return true;
    }
    const uint32_t index = ShapeIndexOf(root, owner, niLight);
    const std::string tail = "|" + Normalize(lightName) + "|" + std::to_string(index);
    uint64_t base = 0;
    if (!PeekQ(owner + kOffRefrBaseForm, &base) || !base) return false;
    char model[264] = "";
    const bool actor = FormTypeOf(owner) == kFormTypeActor || FormTypeOf((uintptr_t)base) == kFormTypeNpc;
    if (!actor && BaseFormModel((uintptr_t)base, model, sizeof(model))) {
        std::string path = RelativeGamePath(model);
        if (path.compare(0, 7, "meshes/") != 0) path = "meshes/" + path;
        out = "light|" + path + tail;
        return true;
    }
    std::string form;
    if (!FormName((uintptr_t)base, form)) return false;
    out = "light|" + form + tail;
    return true;
}

std::string GeometryName(uint64_t contentHash) {
    char buf[32];
    sprintf_s(buf, "geom|%016llx", (unsigned long long)contentHash);
    return buf;
}

bool MaterialName(const char* diffuse, const char* normal, const char* smoothness, std::string& out) {
    const std::string d = TexturePart(diffuse);
    if (d == "-") return false;
    out = "material|" + d + "|" + TexturePart(normal) + "|" + TexturePart(smoothness);
    return true;
}

void NoteMesh(uint64_t key, const std::string& name, uint64_t handle, uint64_t alias) {
    bool first = false;
    {
        std::lock_guard<std::mutex> lk(g_regMx);
        Remember(key, name);
        first = g_logged.insert(key).second;
        if (g_aliasKey.size() >= 262144) g_aliasKey.clear();
        auto [it, inserted] = g_aliasKey.try_emplace(alias, key);
        if (!inserted && it->second != key) {
            it->second = key;
            ++g_splits;
        }
        if (g_logged.size() > kMaxNames) g_logged.clear();
    }
    if (!first) return;
    (name.compare(0, 5, "geom|") == 0 ? g_meshGeom : g_meshPath).fetch_add(1, std::memory_order_relaxed);
    if (g_config.logAssetKeys && g_logLines.fetch_add(1, std::memory_order_relaxed) < kMaxLogLines) {
        _MESSAGE("FO4RemixPlugin: [AssetKey] mesh_%016llX \"%s\" handle=0x%llX alias=0x%llX",
                 (unsigned long long)key, name.c_str(), (unsigned long long)handle,
                 (unsigned long long)alias);
    }
}

void NoteMaterial(uint64_t key, const std::string& name, uint64_t pluginMaterialHash) {
    bool first = false;
    {
        std::lock_guard<std::mutex> lk(g_regMx);
        Remember(key, name);
        first = g_logged.insert(key).second;
        if (g_logged.size() > kMaxNames) g_logged.clear();
    }
    if (!first) return;
    g_materials.fetch_add(1, std::memory_order_relaxed);
    if (g_config.logAssetKeys && g_logLines.fetch_add(1, std::memory_order_relaxed) < kMaxLogLines) {
        _MESSAGE("FO4RemixPlugin: [AssetKey] mat_%016llX \"%s\" plugin material 0x%llX",
                 (unsigned long long)key, name.c_str(), (unsigned long long)pluginMaterialHash);
    }
}

void NoteLight(uint64_t key, const std::string& name, uint64_t lightHash) {
    bool first = false;
    {
        std::lock_guard<std::mutex> lk(g_regMx);
        Remember(key, name);
        first = g_logged.insert(key).second;
        if (g_logged.size() > kMaxNames) g_logged.clear();
    }
    if (!first) return;
    g_lights.fetch_add(1, std::memory_order_relaxed);
    if (g_config.logAssetKeys && g_logLines.fetch_add(1, std::memory_order_relaxed) < kMaxLogLines) {
        _MESSAGE("FO4RemixPlugin: [AssetKey] light_%016llX \"%s\" hash=0x%llX",
                 (unsigned long long)key, name.c_str(), (unsigned long long)lightHash);
    }
}

std::string NameOf(uint64_t key) {
    std::lock_guard<std::mutex> lk(g_regMx);
    auto it = g_names.find(key);
    return it != g_names.end() ? it->second : std::string();
}

void RequestPick() {
    g_pickRequested.store(true, std::memory_order_release);
}

bool TakePickRequest() {
    return g_pickRequested.exchange(false, std::memory_order_acq_rel);
}

bool CopyToClipboard(const std::string& text) {
    if (!OpenClipboard(nullptr)) return false;
    bool ok = false;
    if (EmptyClipboard()) {
        HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, text.size() + 1);
        if (mem) {
            void* dst = GlobalLock(mem);
            if (dst) {
                memcpy(dst, text.c_str(), text.size() + 1);
                GlobalUnlock(mem);
                ok = SetClipboardData(CF_TEXT, mem) != nullptr;
            }
            if (!ok) GlobalFree(mem);
        }
    }
    CloseClipboard();
    return ok;
}

void OnFrame() {
    if (++g_frames % 600 != 0) return;
    const uint64_t path = g_meshPath.load(std::memory_order_relaxed);
    const uint64_t geom = g_meshGeom.load(std::memory_order_relaxed);
    const uint64_t mats = g_materials.load(std::memory_order_relaxed);
    const uint64_t lights = g_lights.load(std::memory_order_relaxed);
    if (path + geom + mats + lights == 0) return;
    _MESSAGE("FO4RemixPlugin: [AssetKey] summary keys: meshes path=%llu geom=%llu, materials=%llu, "
             "lights=%llu; content handles split by key=%llu",
             (unsigned long long)path, (unsigned long long)geom, (unsigned long long)mats,
             (unsigned long long)lights, (unsigned long long)g_splits.load(std::memory_order_relaxed));
}

}  // namespace AssetKeys
