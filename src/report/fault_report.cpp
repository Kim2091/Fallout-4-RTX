#include "fault_report.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <mutex>

#include "bs_extraction.h"
#include "build_info.h"
#include "game_addresses.h"
#include "loading_menu_watch.h"
#include "plugin_stats.h"
#include "remix_api.h"
#include "remix_renderer.h"
#include "session_archive.h"
#include "session_files.h"

#include "f4se_common/f4se_version.h"

#pragma comment(lib, "version.lib")

namespace Report {
namespace FaultReport {

using namespace SessionFiles;

namespace {

struct Kind {
    const char* id;
    const char* text;  // what the player reads in the notice
};

// Indexed by Fault.
constexpr Kind kKinds[] = {
    { "f4se-old", "F4SE is older than this mod needs. Update F4SE (the Fallout 4 Script Extender) for your game "
                  "version." },
    { "unknown-exe", "Fallout4.exe is not a version this release was built for (Steam 1.10.163 / 1.10.984 / "
                     "1.11.240, GOG 1.10.163), so its game addresses were found by searching the code, and features whose "
                     "search failed are off." },
    { "runtime-mismatch", "The Remix runtime and FO4RemixPlugin.dll come from different releases. Install both from "
                          "the same release:" },
    { "feature-off", "Game code this mod relies on is not what it expects, most likely because another mod patched "
                     "it, so these features are off:" },
    { "incompatible-dll", "A mod that does not work with this mod is loaded (Remix replaces the game's renderer, so "
                          "other renderer mods cannot run beside it):" },
    { "empty-scene", "The game world is not reaching the path tracer: nothing was drawn for 20 seconds while in "
                     "game." },
    { "plugin-read-faults", "The plugin keeps failing to read game memory, which points to another mod changing the "
                            "game's data." },
    { "game-crashed", "The game crashed or hung last time." },
};
static_assert(sizeof(kKinds) / sizeof(kKinds[0]) == static_cast<size_t>(Fault::Count), "one text per fault");

// The mods docs/INCOMPATIBLE_MODS.md lists, by a DLL they load (compared
// without case; `game_folder` limits it to one loaded from the game folder) or
// by the ProductName in a DLL's version resource. Warn only.
struct Incompatible {
    const char* file;
    const char* product;
    bool game_folder;
    const char* mod;
};
constexpr Incompatible kIncompatible[] = {
    { "d3d11.dll", nullptr, true, "a Direct3D 11 proxy in the game folder (ENB or similar)" },
    { "dxgi.dll", nullptr, true, "a DXGI proxy in the game folder (ReShade or similar)" },
    { nullptr, "ReShade", false, "ReShade" },
    { nullptr, "ENBSeries", false, "ENBSeries" },
    { "CommunityShaders.dll", nullptr, false, "Community Shaders" },
    { nullptr, "Community Shaders", false, "Community Shaders" },
};

constexpr uint32_t kWarmupFrames = 120;  // let the runtime come up
constexpr DWORD kEmptySceneMs = 20000;
// Guarded reads fault now and then by design (stale engine pointers); this
// many per second, held for kReadFaultWindows status minutes in a row, is not.
constexpr uint64_t kReadFaultsPerSecond = 500;
constexpr uint32_t kReadFaultWindows = 3;
constexpr DWORD kReadFaultWindowMs = 60000;
constexpr uint32_t kMinF4se = MAKE_EXE_VERSION(0, 6, 23);

std::mutex g_mutex;
std::string g_details[static_cast<size_t>(Fault::Count)];
bool g_reported[static_cast<size_t>(Fault::Count)] = {};
bool g_dirty = false;
uint32_t g_frames = 0;
DWORD g_empty_since = 0;
bool g_runtime_checked = false;
bool g_crash_checked = false;
std::atomic<uint64_t> g_read_faults{ 0 };
uint64_t g_read_faults_seen = 0;
DWORD g_read_window_start = 0;
uint32_t g_read_windows_high = 0;

bool reported(Fault f) {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_reported[static_cast<size_t>(f)];
}

// The file version of `path`, "a.b.c.d", or empty.
std::string file_version(const std::wstring& path) {
    DWORD handle = 0;
    const DWORD size = GetFileVersionInfoSizeW(path.c_str(), &handle);
    if (!size) return {};
    std::string buf(size, '\0');
    if (!GetFileVersionInfoW(path.c_str(), 0, size, &buf[0])) return {};
    VS_FIXEDFILEINFO* fi = nullptr;
    UINT len = 0;
    if (!VerQueryValueW(&buf[0], L"\\", reinterpret_cast<void**>(&fi), &len) || !fi || len < sizeof(*fi)) return {};
    return Fmt("%u.%u.%u.%u", HIWORD(fi->dwFileVersionMS), LOWORD(fi->dwFileVersionMS), HIWORD(fi->dwFileVersionLS),
               LOWORD(fi->dwFileVersionLS));
}

std::wstring module_path(HMODULE m) {
    std::wstring p(32768, L'\0');
    const DWORD n = GetModuleFileNameW(m, &p[0], static_cast<DWORD>(p.size()));
    p.resize(n < p.size() ? n : 0);
    return p;
}

// The runtime accepted an older API minor than the plugin was built for: it
// comes from an older release.
void check_runtime() {
    g_runtime_checked = true;
    const uint64_t accepted = RemixAPI::AcceptedApiVersion();
    const uint64_t header = REMIXAPI_VERSION_MAKE(REMIXAPI_VERSION_MAJOR, REMIXAPI_VERSION_MINOR, REMIXAPI_VERSION_PATCH);
    const std::wstring runtime = module_path(GetModuleHandleW(L"d3d9.dll"));
    const std::string runtime_version = file_version(runtime);
    _MESSAGE("FO4RemixPlugin: [Session] Remix runtime %s (file version %s, API %u.%u.%u accepted; the plugin is built "
             "for API %u.%u.%u)",
             runtime.empty() ? "d3d9.dll (path unknown)" : utf8(runtime).c_str(),
             runtime_version.empty() ? "unknown" : runtime_version.c_str(),
             static_cast<unsigned>(REMIXAPI_VERSION_GET_MAJOR(accepted)),
             static_cast<unsigned>(REMIXAPI_VERSION_GET_MINOR(accepted)),
             static_cast<unsigned>(REMIXAPI_VERSION_GET_PATCH(accepted)), static_cast<unsigned>(REMIXAPI_VERSION_MAJOR),
             static_cast<unsigned>(REMIXAPI_VERSION_MINOR), static_cast<unsigned>(REMIXAPI_VERSION_PATCH));
    if (REMIXAPI_VERSION_GET_MAJOR(accepted) == REMIXAPI_VERSION_MAJOR &&
        REMIXAPI_VERSION_GET_MINOR(accepted) >= REMIXAPI_VERSION_MINOR)
        return;
    const std::wstring plugin = module_path([] {
        HMODULE self = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&check_runtime), &self);
        return self;
    }());
    Raise(Fault::RuntimeMismatch,
          Fmt("%s (file version %s, Remix API %u.%u) is older than %s (release %s, Remix API %u.%u). Copy d3d9.dll and "
              "the rtx-remix folder of release %s into %s.",
              runtime.empty() ? "d3d9.dll" : utf8(runtime).c_str(),
              runtime_version.empty() ? "unknown" : runtime_version.c_str(),
              static_cast<unsigned>(REMIXAPI_VERSION_GET_MAJOR(accepted)),
              static_cast<unsigned>(REMIXAPI_VERSION_GET_MINOR(accepted)),
              plugin.empty() ? "FO4RemixPlugin.dll" : utf8(plugin).c_str(), FO4RTX_RELEASE,
              static_cast<unsigned>(REMIXAPI_VERSION_MAJOR), static_cast<unsigned>(REMIXAPI_VERSION_MINOR),
              FO4RTX_RELEASE, utf8(game_dir()).c_str()));
}

// The previous session's end, once its zip is known.
void check_previous_crash() {
    if (!SessionArchive::Finished()) return;
    g_crash_checked = true;
    std::string end;
    std::wstring zip;
    SessionArchive::PreviousEnd(end, zip);
    if (end != "crash" && end != "hang") return;
    // TEST ONLY (beauty captures): no "crashed last time" note over the frame (the harness quit crashes).
    if (getenv("FO4TEST_NO_CRASH_NOTE")) return;
    std::string detail = end == "hang" ? "It stopped responding." : "";
    if (!zip.empty()) {
        detail += Fmt("%sUpload this file with your report: %s", detail.empty() ? "" : " ", utf8(zip).c_str());
        if (SessionArchive::FolderUnknown())
            detail += " (Mod Organizer 2 runs the game: if Explorer does not show the file there, look in Mod "
                      "Organizer 2's Overwrite folder.)";
        _MESSAGE("FO4RemixPlugin: [Session] the file to upload for the crashed session: %s", utf8(zip).c_str());
    }
    Raise(Fault::GameCrashed, detail);
}

// In game, with the player in a loaded cell, and for kEmptySceneMs the plugin
// drew nothing.
void check_scene(DWORD now) {
    if (!RemixAPI::IsInitialized()) return;
    const PluginStats::RemixFrame f = PluginStats::LatestRemixFrame();
    const bool empty = LoadingMenuWatch::WorldActive() && BsExtraction::IsPlayerCellReady() && f.drawCalls == 0 &&
                       f.drawables == 0;
    if (!empty) g_empty_since = 0;
    else if (!g_empty_since) g_empty_since = now;
    else if (now - g_empty_since >= kEmptySceneMs) Raise(Fault::EmptyScene, "");
}

void check_read_faults(DWORD now) {
    if (!g_read_window_start) {
        g_read_window_start = now;
        g_read_faults_seen = g_read_faults.load(std::memory_order_relaxed);
        return;
    }
    if (now - g_read_window_start < kReadFaultWindowMs) return;
    const uint64_t total = g_read_faults.load(std::memory_order_relaxed);
    const uint64_t faults = total - g_read_faults_seen;
    const double seconds = (now - g_read_window_start) / 1000.0;
    g_read_faults_seen = total;
    g_read_window_start = now;
    if (faults >= static_cast<uint64_t>(kReadFaultsPerSecond * seconds)) {
        if (++g_read_windows_high >= kReadFaultWindows)
            Raise(Fault::PluginReadFaults, Fmt("(%llu faults in the last %.0f s)",
                                               static_cast<unsigned long long>(faults), seconds));
    } else {
        g_read_windows_high = 0;
    }
}

void send() {
    std::string lines;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_dirty) return;
        g_dirty = false;
        for (size_t i = 0; i < static_cast<size_t>(Fault::Count); i++)
            if (g_reported[i])
                lines += Fmt("%s|%s%s%s\n", kKinds[i].id, kKinds[i].text, g_details[i].empty() ? "" : " ",
                             g_details[i].c_str());
    }
    // The runtime's config parser takes no empty value.
    if (!lines.empty()) RemixRenderer::QueueConfigVariable("rtx.faultNotice.hostReport", lines.c_str());
}

struct BoxText {
    wchar_t text[1024];
};

DWORD WINAPI box_thread(LPVOID p) {
    BoxText* b = static_cast<BoxText*>(p);
    MessageBoxW(nullptr, b->text, FO4RTX_PRODUCT_NAME_W, MB_OK | MB_ICONWARNING | MB_TOPMOST | MB_SETFOREGROUND);
    delete b;
    return 0;
}

}  // namespace

void Raise(Fault fault, const std::string& detail) {
    const size_t i = static_cast<size_t>(fault);
    std::string clean = detail;
    std::replace_if(clean.begin(), clean.end(), [](char c) { return c == '\n' || c == '\r' || c == '|'; }, ' ');
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_reported[i] && (clean.empty() || g_details[i].find(clean) != std::string::npos)) return;
        if (!clean.empty()) g_details[i] += (g_details[i].empty() ? "" : "; ") + clean;
        g_reported[i] = true;
        g_dirty = true;
    }
    _MESSAGE("FO4RemixPlugin: [Problem] WARNING: %s%s%s", kKinds[i].text, clean.empty() ? "" : " ", clean.c_str());
}

namespace {

// The loaded `file` exports only forwarders into d3d9.dll: the Remix runtime's
// own d3d11.dll and dxgi.dll shims, which hand every call to the runtime.
bool forwards_to_runtime(const char* file) {
    const auto base = reinterpret_cast<const uint8_t*>(GetModuleHandleA(file));
    if (!base) return false;
    const auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    const auto nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
    const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (!dir.VirtualAddress || !dir.Size) return false;
    const auto exp = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(base + dir.VirtualAddress);
    const auto functions = reinterpret_cast<const DWORD*>(base + exp->AddressOfFunctions);
    DWORD forwarded = 0;
    for (DWORD i = 0; i < exp->NumberOfFunctions; i++) {
        const DWORD rva = functions[i];
        if (!rva) continue;
        // An export whose address lies inside the export directory is a
        // forwarder string, "dll.function".
        if (rva < dir.VirtualAddress || rva >= dir.VirtualAddress + dir.Size) return false;
        if (_strnicmp(reinterpret_cast<const char*>(base + rva), "d3d9.", 5) != 0) return false;
        forwarded++;
    }
    return forwarded > 0;
}

}  // namespace

const char* CheckModule(const char* file, const char* product, bool in_game_folder) {
    for (const Incompatible& m : kIncompatible) {
        const bool by_file = m.file && file && _stricmp(file, m.file) == 0 && (!m.game_folder || in_game_folder) &&
                             !forwards_to_runtime(file);
        const bool by_product = m.product && product && _stricmp(product, m.product) == 0;
        if (by_file || by_product) {
            Raise(Fault::IncompatibleDll, Fmt("%s (%s)", m.mod, file ? file : "?"));
            return m.mod;
        }
    }
    return nullptr;
}

void OnLoad(uint32_t f4se_version) {
    if (f4se_version && f4se_version < kMinF4se)
        Raise(Fault::F4seOld, Fmt("(F4SE %u.%u.%u is running)", (f4se_version >> 24) & 0xFF, (f4se_version >> 16) & 0xFF,
                                  (f4se_version >> 4) & 0xFFF));
    if (GameAddr::AddressSource() == GameAddr::Source::Signatures)
        Raise(Fault::UnknownExe, Fmt("(%s)", GameAddr::AddressSourceText()));
    // A feature this game version has no addresses for is not a problem the
    // player can fix: [AddrCheck] logs it, and it is not part of the notice.
    // Neither is a feature the player would not miss (FeatureLogOnly).
    std::string off;
    for (uint8_t f = 1; f < static_cast<uint8_t>(GameAddr::Feature::Count); f++) {
        const auto feature = static_cast<GameAddr::Feature>(f);
        if (GameAddr::FeatureOk(feature) || GameAddr::FeatureUnavailable(feature) || GameAddr::FeatureLogOnly(feature))
            continue;
        const char* failures = GameAddr::FeatureFailures(feature);
        off += Fmt("%s%s (%s)", off.empty() ? "" : ", ", GameAddr::FeatureName(feature),
                   failures && failures[0] ? failures : "check failed");
    }
    if (!off.empty()) Raise(Fault::FeatureOff, off);
}

void CoreAddressesFailed(const char* game_version) {
    _MESSAGE("FO4RemixPlugin: [Problem] WARNING: Fallout4.exe %s: the game addresses this plugin cannot run without "
             "were not found, so it is off for this session.",
             game_version ? game_version : "?");
    wchar_t text[1024];
    swprintf_s(text,
               L"%s is off for this session: Fallout4.exe %S is not a version it can run on, or another mod changed "
               L"the game code it needs.\n\nBuilt for: Steam 1.10.163, 1.10.984 (new) and 1.11.240, GOG 1.10.163. "
               L"FO4RemixPlugin.log in Documents\\My Games\\Fallout4\\F4SE lists what failed ([AddrCheck]).",
               FO4RTX_PRODUCT_NAME_W, game_version ? game_version : "?");
    MessageBoxW(nullptr, text, FO4RTX_PRODUCT_NAME_W, MB_OK | MB_ICONWARNING | MB_TOPMOST | MB_SETFOREGROUND);
}

void RuntimeLoadFailed(int status) {
    static std::atomic<bool> s_once{ false };
    if (s_once.exchange(true)) return;
    const std::wstring expected = game_dir() + L"d3d9.dll";
    _MESSAGE("FO4RemixPlugin: [Problem] WARNING: the Remix runtime %s could not be loaded or initialized (error %d): "
             "install d3d9.dll and the rtx-remix folder of release %s into the game folder.",
             utf8(expected).c_str(), status, FO4RTX_RELEASE);
    BoxText* b = new BoxText;
    swprintf_s(b->text,
               L"The Remix runtime could not be started (error %d), so %s cannot render.\n\nCopy d3d9.dll and the "
               L"rtx-remix folder of release %S into the game folder:\n%s",
               status, FO4RTX_PRODUCT_NAME_W, FO4RTX_RELEASE, game_dir().c_str());
    if (const HANDLE t = CreateThread(nullptr, 0, box_thread, b, 0, nullptr)) CloseHandle(t);
    else delete b;
}

uint64_t ReadFaults() {
    return g_read_faults.load(std::memory_order_relaxed);
}

void NoteReadFault() {
    g_read_faults.fetch_add(1, std::memory_order_relaxed);
}

void OnPresent() {
    const DWORD now = GetTickCount() | 1;
    g_frames++;
    if (!g_crash_checked) check_previous_crash();
    if (!g_runtime_checked && RemixAPI::IsInitialized()) check_runtime();
    if (!reported(Fault::EmptyScene)) check_scene(now);
    if (!reported(Fault::PluginReadFaults)) check_read_faults(now);
    if (g_frames >= kWarmupFrames && RemixAPI::IsInitialized()) send();
}

}  // namespace FaultReport
}  // namespace Report
