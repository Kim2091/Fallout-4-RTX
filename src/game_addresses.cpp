#include "game_addresses.h"
#include "game_addresses_versions.h"

#include "config.h"
#include "hook_chain.h"
#include "hook_forms.h"
#include "f4se/PluginAPI.h"  // _MESSAGE

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <string>

namespace GameAddr {

namespace {

// ---- game_addresses_versions.h, checked against the Id order at compile time ----

struct ExtraRow {
    Id          id;
    uint64_t    addrLibId;
    const char* signature;
    int8_t      sigDisp;
    uint8_t     sigNext;
};

constexpr ExtraRow kExtra[] = {
#define FO4_GAME_ADDRESS_EXTRA_ROW(id, lib, sig, disp, next) { id, lib, sig, disp, next },
    FO4_GAME_ADDRESS_EXTRA(FO4_GAME_ADDRESS_EXTRA_ROW)
#undef FO4_GAME_ADDRESS_EXTRA_ROW
};

struct VersionRow {
    Id          id;
    uint32_t    rva;
    const char* expected;  // override, nullptr = the table's
};

template <size_t N, class Row>
constexpr bool RowsInIdOrder(const Row (&rows)[N]) {
    if (N != kCount) return false;
    for (size_t i = 0; i < N; ++i)
        if (rows[i].id != (Id)i) return false;
    return true;
}
static_assert(RowsInIdOrder(kExtra),
              "game_addresses_versions.h is out of step with the table: rerun tools/add_game_version.py");

#define FO4_GAME_VERSION_ROW(id, rva, expected) { id, rva, expected },
#define FO4_GAME_VERSION_ROWS(tag, packed, text, from)                                     \
    constexpr VersionRow kRows_##tag[] = { FO4_GAME_ADDRESSES_##tag(FO4_GAME_VERSION_ROW) }; \
    static_assert(RowsInIdOrder(kRows_##tag),                                               \
                  "game_addresses_versions.h " text " is out of step with the table: "      \
                  "rerun tools/add_game_version.py");
FO4_GAME_VERSIONS(FO4_GAME_VERSION_ROWS)
#undef FO4_GAME_VERSION_ROWS
#undef FO4_GAME_VERSION_ROW

struct Version {
    uint32_t          packed;  // F4SE RUNTIME_VERSION_* layout, runtime type 0
    const char*       text;
    const char*       from;    // mapped from ("" for the anchor)
    const VersionRow* rows;    // nullptr = the table's own rva191 / expected
};

constexpr uint32_t kAnchorVersion = 0x010B0BF0;  // RUNTIME_VERSION_1_11_191

const Version kVersions[] = {
    { kAnchorVersion, "1.11.191", "", nullptr },
#define FO4_GAME_VERSION_INFO(tag, packed, text, from) { packed, text, from, kRows_##tag },
    FO4_GAME_VERSIONS(FO4_GAME_VERSION_INFO)
#undef FO4_GAME_VERSION_INFO
};

const Entry kEntries[kCount] = {
#define FO4_GAME_ADDRESS_ENTRY(id, rva, kind, feature, flags, expected)                    \
    { #id, rva, Kind::kind, Feature::feature, (uint8_t)(flags), expected,                 \
      kExtra[id].addrLibId, kExtra[id].signature, kExtra[id].sigDisp, kExtra[id].sigNext },
    FO4_GAME_ADDRESSES(FO4_GAME_ADDRESS_ENTRY)
#undef FO4_GAME_ADDRESS_ENTRY
};

const char* const kFeatureNames[(size_t)Feature::Count] = {
    "Core", "Capture", "Water", "Effects", "Lifetime", "FaceGen", "LOD",
    "Lights", "Instancing", "ShadowSkips", "GodraySkip", "Interface3D", "UiScope",
    "Weather", "Menus", "TexUpload", "ScreenMenu", "MenuProj", "ShadowFlag", "CullIds", "RainMap", "ScreenPasses", "IniOverrides",
    "FocusLimit", "StaticElision", "MeshLod", "ImageSpace", "RadialBlur", "QuitFault",
};

const char* const kFeatureDescriptions[(size_t)Feature::Count] = {
    "Player, TES and data-handler singletons, the player camera, form lookup and the game "
    "heap. Read or called across extraction; if any fails the plugin does not load.",
    "BSLightingShaderProperty::GetRenderPasses: the capture hook every lit draw goes through.",
    "Water capture hook, TESWaterSystem (underwater state) and the engine's water-height lookup.",
    "Effect-shader capture hook and the NiPSysData vtable (particle velocities).",
    "~BSGeometry hook: [SemanticCapture] EngineLifetime.",
    "Face-customization finish hook and the render-target tables: [Materials] "
    "FaceGenRuntimeTextures and face-target forwarding under SuppressGameRaster.",
    "LOD tree roots, uGridsToLoad and the LOD-land drop rectangle (chunk residency).",
    "ShadowSceneNode light list: [Lights] EngineLightList.",
    "BSMultiStreamInstanceTriShape vtable: grass instancing detection.",
    "Shadow-light Setup hooks and their two callers: [GameSide] SkipSunShadows / SkipLocalShadows.",
    "Godrays_ApplyLighting hook: [GameSide] SkipGodraysApply.",
    "Interface3D main-screen render hook: [Overlay] Interface3DCapture (Power Armor HUD).",
    "Scaleform HAL BeginScene/EndScene hooks: [Performance] RasterSuppressFailSafe UI scope.",
    "Sky singleton and moon phase: [Weather].",
    "UI singleton menu events: LoadingMenuWatch (loading-screen resets, Pip-Boy/cursor state).",
    "Texture-array slice upload hook and the render-data release: [GameSide] "
    "GuardTextureArrayUploads.",
    "UI screen-space menu pass hook: [Overlay] ScreenSpaceMenuCapture (the mouse cursor over "
    "the Pip-Boy and other menus the game draws straight into its own frame).",
    "Interface3D screen-shape tagging hook and the render cameras: [Overlay] "
    "MenuScreenProjector (menus the game shows on a screen mesh). Game 1.10.163, 1.10.984, "
    "1.11.191 and 1.11.240.",
    "The per-frame \"shadows enabled\" setter hook: [GameSide] SkipSunShadows turns off the "
    "sun's shadow cascades, focus shadows and god-ray volume.",
    "The table that turns the visibility query's object numbers into objects: [GameSide] "
    "FastVisibleLookup. Game 1.10.163, 1.10.984 and 1.11.240.",
    "The per-frame \"rain query wanted\" setter and the rain roof map's render: [GameSide] "
    "SkipRainRoofMap. Game 1.10.163, 1.10.984 and 1.11.240.",
    "Whole passes of the game's raster picture: [GameSide] SkipDecalPass, SkipAmbientOcclusion. "
    "Game 1.10.163, 1.10.984 and 1.11.240.",
    "The INI setting collections and the per-setting write hook: [GameSideOverrides] values "
    "written into the game's settings while its raster is suppressed.",
    "The renderer's focus-shadow limits: [GameSideOverrides] NoFocusShadows.",
    "Render-pass list clear: [Experimental] ElideRetainedStatics (the engine skips passes for "
    "statics Remix already holds).",
    "The mesh-LOD fade distance table, the game function that fills it, and the fade-node "
    "LOD-level update: [GameSideOverrides] MeshLodDistanceScale and the [MeshLod] counter. "
    "Game 1.10.163, 1.10.984 and 1.11.240.",
    "The ImageSpaceManager: [Effects] ImageSpaceValues and ColourTables (the game's screen "
    "effects, colour grading and colour tables). Game 1.10.163, 1.10.984 and 1.11.240.",
    "The game's own test whether to draw its radial blur (scopes, V.A.T.S.). Only read. Game "
    "1.10.163, 1.10.984 and 1.11.240.",
    "The place where the game itself faults while quitting, and the global it reads there: the "
    "crash log counts that fault as a normal exit. Only read. Game 1.10.163, 1.10.984 and 1.11.240.",
};

constexpr size_t kFeatureCount = (size_t)Feature::Count;
constexpr size_t kMaxExpected  = 64;
constexpr size_t kMaxSignature = 160;

uint32_t    s_rva[kCount] = {};
const char* s_expected[kCount] = {};          // what CheckEntry compares against
std::string s_fileExpected[kCount];           // address-file overrides (s_expected points here)
bool        s_featureOk[kFeatureCount] = {};
bool        s_unavailable[kFeatureCount] = {};  // failed, and only for entries with RVA 0
std::string s_failures[kFeatureCount];        // comma-separated failing entry names
bool        s_init = false;
uint32_t    s_version = 0;
int         s_versionIndex = -1;
Source      s_source = Source::None;
char        s_versionText[24] = "unknown";
char        s_sourceText[192] = "not checked yet";

constexpr uint32_t PackVersion(uint32_t major, uint32_t minor, uint32_t build) {
    return ((major & 0xFF) << 24) | ((minor & 0xFF) << 16) | ((build & 0xFFF) << 4);
}

// "48 8B ?? C4" -> bytes + wildcard mask. Returns the byte count, 0 on a
// parse error. allowWild = false (expected bytes): a ?? is a parse error.
size_t ParsePattern(const char* s, uint8_t* out, bool* wild, size_t cap, bool allowWild) {
    size_t n = 0;
    while (s && *s && n < cap) {
        while (*s == ' ') ++s;
        if (!*s) break;
        if (s[0] == '?' && s[1] == '?') {
            if (!allowWild) return 0;
            out[n] = 0;
            wild[n++] = true;
            s += 2;
            continue;
        }
        unsigned v = 0;
        if (std::sscanf(s, "%2x", &v) != 1) return 0;
        out[n] = (uint8_t)v;
        wild[n++] = false;
        s += 2;
    }
    return n;
}

// SEH-guarded reads (no C++ objects in these frames).
bool ReadGuarded(uintptr_t src, void* dst, size_t n) {
    __try {
        std::memcpy(dst, reinterpret_cast<const void*>(src), n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

const IMAGE_NT_HEADERS64* NtHeaders(uintptr_t base) {
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    return reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
}

// The section containing [rva, rva + size), or null.
const IMAGE_SECTION_HEADER* SectionOf(uintptr_t base, uint32_t rva, uint32_t size) {
    const IMAGE_NT_HEADERS64* nt = NtHeaders(base);
    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
        const uint32_t end = sec->VirtualAddress + (std::max)(sec->Misc.VirtualSize, sec->SizeOfRawData);
        if (rva >= sec->VirtualAddress && rva + size <= end) return sec;
    }
    return nullptr;
}

// Fallout4.exe's file version (VS_FIXEDFILEINFO in its version resource),
// packed like F4SE's RUNTIME_VERSION_*; 0 when there is none.
uint32_t ExeVersion(HMODULE mod) {
    HRSRC res = FindResourceW(mod, MAKEINTRESOURCEW(VS_VERSION_INFO), MAKEINTRESOURCEW(16) /* RT_VERSION */);
    HGLOBAL h = res ? LoadResource(mod, res) : nullptr;
    const uint8_t* p = h ? static_cast<const uint8_t*>(LockResource(h)) : nullptr;
    const DWORD n = res ? SizeofResource(mod, res) : 0;
    for (DWORD i = 0; p && i + sizeof(VS_FIXEDFILEINFO) <= n; i += 4) {
        const auto* ffi = reinterpret_cast<const VS_FIXEDFILEINFO*>(p + i);
        if (ffi->dwSignature != 0xFEEF04BD) continue;
        return PackVersion(HIWORD(ffi->dwFileVersionMS), LOWORD(ffi->dwFileVersionMS),
                           HIWORD(ffi->dwFileVersionLS));
    }
    return 0;
}

void HexLine(const uint8_t* b, size_t n, char* out, size_t cap) {
    size_t w = 0;
    out[0] = 0;
    for (size_t i = 0; i < n && w + 4 < cap; ++i)
        w += std::snprintf(out + w, cap - w, i ? " %02X" : "%02X", b[i]);
}

// ---- Address file (tools/add_game_version.py --address-file) ----

// <plugin dir>\FO4Remix\addresses-<a>-<b>-<c>.txt for the running version.
std::wstring AddressFilePath(uint32_t v) {
    HMODULE self = nullptr;
    wchar_t path[MAX_PATH] = {};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&AddressFilePath), &self) ||
        !GetModuleFileNameW(self, path, MAX_PATH))
        return L"";
    std::wstring dir(path);
    dir.resize(dir.find_last_of(L"\\/") + 1);
    wchar_t name[64];
    std::swprintf(name, 64, L"FO4Remix\\addresses-%u-%u-%u.txt", v >> 24, (v >> 16) & 0xFF,
                  (v >> 4) & 0xFFF);
    return dir + name;
}

// Fills s_rva / s_fileExpected from the file; entries it does not list stay
// 0 (that feature then fails). False = no usable file (nothing filled).
bool LoadAddressFile(const std::wstring& path, uint32_t version) {
    FILE* f = nullptr;
    if (path.empty() || _wfopen_s(&f, path.c_str(), L"r") != 0 || !f) return false;
    char line[512];
    bool versionOk = false;
    int listed = 0, unknown = 0;
    while (std::fgets(line, sizeof(line), f)) {
        line[std::strcspn(line, "\r\n")] = 0;
        if (!line[0] || line[0] == '#') continue;
        unsigned a = 0, b = 0, c = 0;
        if (std::sscanf(line, "version %u.%u.%u", &a, &b, &c) == 3) {
            versionOk = PackVersion(a, b, c) == version;
            if (!versionOk) break;
            continue;
        }
        if (!versionOk) break;  // "version" must come first
        char name[96] = {};
        unsigned rva = 0;
        int used = 0;
        if (std::sscanf(line, "%95s %x%n", name, &rva, &used) < 2) continue;
        int id = -1;
        for (int i = 0; i < kCount; ++i)
            if (std::strcmp(kEntries[i].name, name) == 0) id = i;
        if (id < 0) {
            ++unknown;
            continue;
        }
        s_rva[id] = rva;
        const char* rest = line + used;
        while (*rest == ' ') ++rest;
        s_fileExpected[id] = rest;
        ++listed;
    }
    std::fclose(f);
    if (!versionOk) {
        _MESSAGE("FO4RemixPlugin: [AddrCheck] address file %ls is not for this version; ignored",
                 path.c_str());
        for (uint32_t& r : s_rva) r = 0;
        for (std::string& s : s_fileExpected) s.clear();
        return false;
    }
    _MESSAGE("FO4RemixPlugin: [AddrCheck] address file %ls: %d of %d entries%s", path.c_str(), listed,
             (int)kCount, unknown ? " (some names unknown to this build, skipped)" : "");
    return true;
}

// ---- Signatures (unknown version, no address file) ----

// The one match of e.signature in .text, resolved to the entry's RVA, or 0
// (no signature, no match, or more than one).
uint32_t ScanSignature(uintptr_t base, const Entry& e) {
    uint8_t pat[kMaxSignature];
    bool wild[kMaxSignature];
    const size_t n = e.signature ? ParsePattern(e.signature, pat, wild, kMaxSignature, true) : 0;
    size_t anchor = 0;
    while (anchor < n && wild[anchor]) ++anchor;
    if (n == 0 || anchor == n) return 0;
    const IMAGE_NT_HEADERS64* nt = NtHeaders(base);
    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    uint32_t hit = 0, hits = 0;
    for (WORD s = 0; s < nt->FileHeader.NumberOfSections && hits < 2; ++s, ++sec) {
        if (std::strncmp(reinterpret_cast<const char*>(sec->Name), ".text", 8) != 0) continue;
        const uint8_t* p   = reinterpret_cast<const uint8_t*>(base + sec->VirtualAddress);
        const uint8_t* end = p + sec->Misc.VirtualSize;
        for (const uint8_t* q = p + anchor; q + (n - anchor) <= end && hits < 2; ++q) {
            q = static_cast<const uint8_t*>(std::memchr(q, pat[anchor], (size_t)(end - q)));
            if (!q || q + (n - anchor) > end) break;
            const uint8_t* m = q - anchor;
            size_t i = 0;
            while (i < n && (wild[i] || m[i] == pat[i])) ++i;
            if (i == n) {
                hit = (uint32_t)(m - reinterpret_cast<const uint8_t*>(base));
                ++hits;
            }
        }
    }
    if (hits != 1) return 0;
    if (e.sigDisp < 0) return hit;
    int32_t disp = 0;
    std::memcpy(&disp, reinterpret_cast<const void*>(base + hit + e.sigDisp), 4);
    return (uint32_t)((int64_t)hit + e.sigNext + disp);
}

// One entry's check. False with *why filled in on a mismatch. sigMask: the
// entry was found by signature, so bytes its signature wildcards (the
// relocatable fields) are not compared.
bool CheckEntry(const Entry& e, uintptr_t base, uint32_t rva, const char* expected, bool sigMask,
                bool verifyBytes, char* why, size_t whyCap) {
    why[0] = 0;
    if (rva == 0) {
        std::snprintf(why, whyCap, "no address for this game version");
        return false;
    }
    if (!verifyBytes) return true;
    switch (e.kind) {
    case Kind::Function:
    case Kind::MidFunction: {
        uint8_t want[kMaxExpected], have[kMaxExpected];
        bool unused[kMaxExpected];
        const size_t n = ParsePattern(expected, want, unused, kMaxExpected, false);
        if (n == 0) {
            std::snprintf(why, whyCap, "no expected bytes in the table");
            return false;
        }
        uint8_t sig[kMaxSignature];
        bool skip[kMaxSignature] = {};
        const size_t sn = sigMask ? ParsePattern(e.signature, sig, skip, kMaxSignature, true) : 0;
        const IMAGE_SECTION_HEADER* sec = SectionOf(base, rva, (uint32_t)n);
        if (!sec || !(sec->Characteristics & IMAGE_SCN_MEM_EXECUTE)) {
            std::snprintf(why, whyCap, "RVA is not in an executable section");
            return false;
        }
        if (!ReadGuarded(base + rva, have, n)) {
            std::snprintf(why, whyCap, "site unreadable");
            return false;
        }
        size_t i = 0;
        while (i < n && ((i < sn && skip[i]) || want[i] == have[i])) ++i;
        if (i == n) return true;
        char w[3 * 16 + 1], h[3 * 16 + 1];
        HexLine(want, n < 16 ? n : 16, w, sizeof(w));
        HexLine(have, n < 16 ? n : 16, h, sizeof(h));
        // Another module's detour into executable code: HookChain hooks in
        // front of it, and a call goes through it.
        HookForms::Decoded d;
        if (e.kind == Kind::Function && HookChain::DecodeDetour(base + rva, have, n, d)) {
            _MESSAGE("FO4RemixPlugin: [AddrCheck] %s (%s, RVA 0x%08X) starts with another module's "
                     "%s to %s (%s); accepted, the plugin chains onto it",
                     e.name, FeatureName(e.feature), rva, HookForms::Name(d.form),
                     HookChain::OwnerOf(d.target).c_str(), h);
            return true;
        }
        std::snprintf(why, whyCap, "expected %s, found %s", w, h);
        return false;
    }
    case Kind::Vtable: {
        // vtable[-1] = complete object locator; COL +0x0C = type descriptor
        // RVA; type descriptor +0x10 = the mangled name.
        const IMAGE_SECTION_HEADER* sec = SectionOf(base, rva, 8);
        if (!sec || (sec->Characteristics & IMAGE_SCN_MEM_EXECUTE) || rva < 8) {
            std::snprintf(why, whyCap, "RVA is not in a data section");
            return false;
        }
        uintptr_t col = 0;
        uint32_t tdRva = 0;
        char name[kMaxExpected] = {};
        if (!ReadGuarded(base + rva - 8, &col, sizeof(col)) || col < base ||
            !ReadGuarded(col + 0x0C, &tdRva, sizeof(tdRva)) ||
            !SectionOf(base, tdRva, 0x10 + 1) ||
            !ReadGuarded(base + tdRva + 0x10, name, sizeof(name) - 1)) {
            std::snprintf(why, whyCap, "no RTTI behind the vtable");
            return false;
        }
        if (std::strcmp(name, expected) == 0) return true;
        std::snprintf(why, whyCap, "RTTI name \"%.48s\", expected \"%s\"", name, expected);
        return false;
    }
    case Kind::Data: {
        const IMAGE_SECTION_HEADER* sec = SectionOf(base, rva, 1);
        if (!sec || !(sec->Characteristics & IMAGE_SCN_MEM_WRITE)) {
            std::snprintf(why, whyCap, "RVA is not in a writable section");
            return false;
        }
        return true;
    }
    }
    return false;
}

// Picks the source for the running version and fills s_rva / s_expected.
void Resolve(uintptr_t base) {
    for (int i = 0; i < kCount; ++i) s_expected[i] = kEntries[i].expected;
    for (size_t v = 0; v < sizeof(kVersions) / sizeof(kVersions[0]); ++v) {
        const Version& ver = kVersions[v];
        if (ver.packed != s_version) continue;
        s_versionIndex = (int)v;
        for (int i = 0; i < kCount; ++i) {
            s_rva[i] = ver.rows ? ver.rows[i].rva : kEntries[i].rva191;
            if (ver.rows && ver.rows[i].expected) s_expected[i] = ver.rows[i].expected;
        }
        s_source = ver.rows ? Source::Table : Source::Anchor;
        if (ver.rows)
            std::snprintf(s_sourceText, sizeof(s_sourceText), "%s, built-in table (mapped from %s)",
                          ver.text, ver.from);
        else
            std::snprintf(s_sourceText, sizeof(s_sourceText), "%s, built-in table", ver.text);
        return;
    }
    const std::wstring file = s_version ? AddressFilePath(s_version) : L"";
    std::string known;
    for (const Version& ver : kVersions) known += std::string(known.empty() ? "" : ", ") + ver.text;
    _MESSAGE("FO4RemixPlugin: [AddrCheck] Fallout4.exe %s has no built-in table (this build has %s); "
             "trying the address file %ls, then signatures",
             s_versionText, known.c_str(), file.empty() ? L"(none)" : file.c_str());
    if (LoadAddressFile(file, s_version)) {
        for (int i = 0; i < kCount; ++i)
            if (!s_fileExpected[i].empty()) s_expected[i] = s_fileExpected[i].c_str();
        s_source = Source::AddressFile;
        std::snprintf(s_sourceText, sizeof(s_sourceText), "%s, address file %ls", s_versionText,
                      file.c_str() + file.find_last_of(L"\\/") + 1);
        return;
    }
    int found = 0;
    for (int i = 0; i < kCount; ++i) found += (s_rva[i] = ScanSignature(base, kEntries[i])) != 0;
    s_source = Source::Signatures;
    std::snprintf(s_sourceText, sizeof(s_sourceText), "%s, signatures (%d of %d found)",
                  s_versionText, found, (int)kCount);
}

}  // namespace

uintptr_t g_addr[kCount] = {};

const Entry& Info(Id id) { return kEntries[id]; }

const char* FeatureName(Feature f) {
    return (size_t)f < kFeatureCount ? kFeatureNames[(size_t)f] : "?";
}

const char* FeatureDescription(Feature f) {
    return (size_t)f < kFeatureCount ? kFeatureDescriptions[(size_t)f] : "";
}

uint32_t    Rva(Id id) { return s_rva[id]; }
uint32_t    GameVersion() { return s_version; }
const char* GameVersionText() { return s_versionText; }
Source      AddressSource() { return s_source; }
const char* AddressSourceText() { return s_sourceText; }
int         VersionIndex() { return s_versionIndex; }
bool        PreNextGen() { return s_version != 0 && s_version < PackVersion(1, 10, 980); }

size_t ExpectedBytes(Id id, uint8_t* out, bool* skip, size_t cap) {
    const Entry& e = kEntries[id];
    if (!s_init || !g_config.addrCheckVerifyBytes) return 0;
    if (e.kind != Kind::Function && e.kind != Kind::MidFunction) return 0;
    bool unused[kMaxExpected];
    uint8_t want[kMaxExpected];
    const size_t n = ParsePattern(s_expected[id], want, unused, kMaxExpected, false);
    if (n == 0 || n > cap) return 0;
    uint8_t sig[kMaxSignature];
    bool wild[kMaxSignature] = {};
    const size_t sn = s_source == Source::Signatures
        ? ParsePattern(e.signature, sig, wild, kMaxSignature, true) : 0;
    for (size_t i = 0; i < n; ++i) {
        out[i] = want[i];
        skip[i] = i < sn && wild[i];
    }
    return n;
}

bool FeatureOk(Feature f) {
    return (size_t)f < kFeatureCount && s_featureOk[(size_t)f];
}

const char* FeatureFailures(Feature f) {
    return (size_t)f < kFeatureCount ? s_failures[(size_t)f].c_str() : "";
}

bool FeatureUnavailable(Feature f) {
    return (size_t)f < kFeatureCount && !s_featureOk[(size_t)f] && s_unavailable[(size_t)f];
}

bool FeatureLogOnly(Feature f) {
    return f == Feature::RadialBlur || f == Feature::QuitFault;
}

const char* FeatureFallback(Feature f) {
    switch (f) {
    case Feature::Core:          return "the plugin does not load";
    case Feature::Interface3D:   return "the Power Armor HUD is not captured";
    case Feature::ScreenMenu:    return "the mouse cursor over menus is not captured";
    case Feature::MenuProjector: return "terminals and the Power Armor Pip-Boy show as a centered panel";
    case Feature::MeshLod:       return "the game switches mesh detail at its own distances";
    case Feature::ImageSpace:    return "the game's screen effects, colour grading and colour tables are off";
    case Feature::RadialBlur:    return "the radial blur follows its strength alone";
    case Feature::QuitFault:     return "the game's own fault on quit is reported as a crash";
    default:                     return "what it adds is off";
    }
}

uint32_t FeatureEntryCount(Feature f) {
    uint32_t n = 0;
    for (const Entry& e : kEntries) n += e.feature == f;
    return n;
}

bool Init(uint32_t f4seRuntime) {
    if (s_init) return s_featureOk[(size_t)Feature::Core];
    s_init = true;
    HMODULE exe = GetModuleHandleW(nullptr);
    const uintptr_t base = reinterpret_cast<uintptr_t>(exe);
    if (!base) {
        _MESSAGE("FO4RemixPlugin: [AddrCheck] no executable module; every feature off");
        return false;
    }
    s_version = ExeVersion(exe);
    if (s_version)
        std::snprintf(s_versionText, sizeof(s_versionText), "%u.%u.%u", s_version >> 24,
                      (s_version >> 16) & 0xFF, (s_version >> 4) & 0xFFF);
    // F4SE reads the same resource; its low nibble is the runtime type
    // (0 = Steam). A disagreement is logged and the exe's own value wins.
    if (f4seRuntime && (f4seRuntime & ~0xFu) != s_version)
        _MESSAGE("FO4RemixPlugin: [AddrCheck] F4SE reports runtime %08X, the exe's version resource "
                 "says %08X (%s); using the exe's", f4seRuntime, s_version, s_versionText);
    Resolve(base);
    _MESSAGE("FO4RemixPlugin: [AddrCheck] Fallout4.exe %s", s_sourceText);

    const bool verify = g_config.addrCheckVerifyBytes;
    const bool bySig = s_source == Source::Signatures;
    for (bool& ok : s_featureOk) ok = true;
    for (bool& un : s_unavailable) un = true;
    for (int i = 0; i < kCount; ++i) {
        const Entry& e = kEntries[i];
        char why[192];
        if (CheckEntry(e, base, s_rva[i], s_expected[i], bySig, verify, why, sizeof(why))) continue;
        const size_t f = (size_t)e.feature;
        s_featureOk[f] = false;
        if (!s_failures[f].empty()) s_failures[f] += ", ";
        s_failures[f] += e.name;
        if (s_rva[i] == 0) {
            _MESSAGE("FO4RemixPlugin: [AddrCheck] %s (feature %s) has no address for game %s",
                     e.name, FeatureName(e.feature), s_versionText);
            continue;
        }
        s_unavailable[f] = false;
        _MESSAGE("FO4RemixPlugin: [AddrCheck] MISMATCH %s (feature %s, RVA 0x%08X): %s -- %s",
                 e.name, FeatureName(e.feature), s_rva[i], why,
                 e.feature == Feature::Core ? "plugin disabled" : "feature disabled");
    }
    // A feature is all or nothing: every entry of a failed one reads 0.
    for (int i = 0; i < kCount; ++i)
        g_addr[i] = s_featureOk[(size_t)kEntries[i].feature] ? base + s_rva[i] : 0;

    uint32_t passed = 0;
    for (size_t f = 0; f < kFeatureCount; ++f) {
        const uint32_t n = FeatureEntryCount((Feature)f);
        if (s_featureOk[f]) {
            ++passed;
            _MESSAGE("FO4RemixPlugin: [AddrCheck] %-11s pass (%u entries)", kFeatureNames[f], n);
        } else if (s_unavailable[f]) {
            _MESSAGE("FO4RemixPlugin: [AddrCheck] %-11s off: not available on Fallout 4 %s yet (%u entries "
                     "have no address for it); %s", kFeatureNames[f], s_versionText, n,
                     FeatureFallback((Feature)f));
        } else {
            _MESSAGE("FO4RemixPlugin: [AddrCheck] %-11s FAIL (%u entries; failing: %s)",
                     kFeatureNames[f], n, s_failures[f].c_str());
        }
    }
    _MESSAGE("FO4RemixPlugin: [AddrCheck] %u/%u features pass, %d entries, base %p%s",
             passed, (unsigned)kFeatureCount, (int)kCount, (void*)base,
             verify ? "" : " (VerifyBytes=0: comparisons skipped, table trusted)");
    return s_featureOk[(size_t)Feature::Core];
}

}  // namespace GameAddr
