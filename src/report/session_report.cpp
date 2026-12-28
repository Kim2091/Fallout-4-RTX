#include "session_report.h"

#include <windows.h>
#include <psapi.h>
#include <shlobj.h>
#pragma warning(push)
#pragma warning(disable : 4091)
#include <dbghelp.h>
#pragma warning(pop)

#include <algorithm>
#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <vector>

#include "bs_extraction.h"
#include "build_info.h"
#include "config.h"
#include "crash_log.h"
#include "fault_report.h"
#include "game_addresses.h"
#include "hang_dump.h"
#include "layout/bs_fixed_string.h"
#include "loading_menu_watch.h"
#include "module_list.h"
#include "remix_renderer.h"
#include "session_archive.h"
#include "session_files.h"
#include "session_zip.h"

#pragma comment(lib, "version.lib")

extern std::atomic<bool> g_gameDataReady;

namespace Report {
namespace SessionReport {

using namespace SessionFiles;

namespace {

constexpr uint64_t kHeartbeatMs = 10000;
constexpr DWORD kWatchMs = 1000;
constexpr size_t kMaxHangDumps = 3;
// Seconds from the plugin's start without a first frame before a start-up
// hang dump: at least this, and at least four times HangSeconds. A normal
// first start draws its first frame in under a minute.
constexpr uint32_t kStartupHangMinSeconds = 120;
// Frames between two tries at the load order while the game's data loads.
constexpr uint32_t kLoadOrderRetryFrames = 60;
// Frames before the first rtx.gui.reportFile push, so the runtime is up.
constexpr uint32_t kReportWarmupFrames = 120;

// Fallout4.exe layouts (src/layout, F4SE GameForms.h / GameData.h): TESForm
// form ID at +0x14; TESObjectCELL flags (u16, 0x1 interior) at +0x40, its
// TESFullName at +0x20 (BSFixedString at +0x28) and worldspace at +0xC8;
// TESWorldSpace's TESFullName at +0x20; BSFixedString pool entries in
// layout/bs_fixed_string.h. DataHandler's ModList at +0xFB0: loadedMods
// (tArray<ModInfo*> {entries, capacity, count at +0x10}) at +0xFC0, lightMods
// at +0xFD8; ModInfo: name at +0x70, modIndex at +0x370, lightIndex at +0x372.
constexpr uintptr_t kFormId = 0x14;
constexpr uintptr_t kCellFlags = 0x40;
constexpr uintptr_t kCellName = 0x28;
constexpr uintptr_t kCellWorld = 0xC8;
constexpr uintptr_t kWorldName = 0x28;
constexpr uintptr_t kLoadedMods = 0xFC0;
constexpr uintptr_t kLightMods = 0xFD8;
constexpr uintptr_t kModName = 0x70;
constexpr uintptr_t kModIndex = 0x370;
constexpr uintptr_t kModLightIndex = 0x372;

const GameAddr::Global<uintptr_t> s_data_handler(GameAddr::DataHandlerSingleton);

std::atomic<bool> g_owner{ false };
// FO4RTX-Reporter.exe held session.lock at startup: Start() takes over later.
bool g_after_reporter = false;
uint64_t g_start = 0;
std::string g_mark_prefix;  // the session's start, "YYYYMMDD-HHMMSS"
std::atomic<uint32_t> g_frames{ 0 };
std::atomic<bool> g_dirty{ false };
std::atomic<bool> g_exited{ false };
int g_mark_vk = 0, g_crash_vk = 0, g_hang_vk = 0;
bool g_mark_down = false, g_crash_down = false, g_hang_down = false;
bool g_load_order_taken = false;
uint32_t g_load_order_frame = 0;
uint64_t g_place_ms = 0;

// The newest report zip as Explorer finds it, for rtx.gui.reportFile.
std::mutex g_report_mutex;
std::string g_report_file;
std::atomic<bool> g_report_dirty{ false };

struct Place {
    bool valid = false;
    bool interior = false;
    uint32_t cell_id = 0;
    uint32_t world_id = 0;
    char cell[96] = {};
    char world[96] = {};
    float pos[3] = {};
};

// What session.json says, under g_mutex (the heartbeat thread writes it).
struct Live {
    std::string end = "running";
    std::string exit_api;
    uint32_t exit_code = 0;
    Place place;
    std::string game_state = "starting";
    uint32_t marks = 0;
    bool hung = false;  // no frames right now: cleared when they come back
    std::vector<std::string> hang_dumps;
    std::vector<std::string> incompatible;
};
std::mutex g_mutex;
Live g_live;

using MiniDumpWriteDumpFn = BOOL(WINAPI*)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE, PMINIDUMP_EXCEPTION_INFORMATION,
                                          PMINIDUMP_USER_STREAM_INFORMATION, PMINIDUMP_CALLBACK_INFORMATION);
MiniDumpWriteDumpFn g_write_dump = nullptr;

// The hang dump channel to the reporter (hang_dump.h), set up before it
// starts, and the reporter's process, to stop waiting if it is gone.
HangDump::Shared* g_dump_channel = nullptr;
HANDLE g_dump_request = nullptr;
HANDLE g_dump_done = nullptr;
HANDLE g_reporter_process = nullptr;
// The log folder, wide, copied when the channel is made: the hang path
// allocates nothing.
wchar_t g_dump_dir[MAX_PATH] = {};

void log_line(const std::string& text, bool warn = false) {
    _MESSAGE("FO4RemixPlugin: [Session] %s%s", warn ? "WARNING: " : "", text.c_str());
}

void open_dump_channel() {
    FILETIME created, exited, kernel, user;
    if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) return;
    const DWORD pid = GetCurrentProcessId();
    wchar_t name[96];
    HangDump::object_name(name, pid, ft64(created), L"map");
    const HANDLE map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                          static_cast<DWORD>(sizeof(HangDump::Shared)), name);
    if (!map) return;
    auto* view = static_cast<HangDump::Shared*>(MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(HangDump::Shared)));
    if (!view) {
        CloseHandle(map);
        return;
    }
    HangDump::object_name(name, pid, ft64(created), L"request");
    g_dump_request = CreateEventW(nullptr, FALSE, FALSE, name);
    HangDump::object_name(name, pid, ft64(created), L"done");
    g_dump_done = CreateEventW(nullptr, FALSE, FALSE, name);
    if (!g_dump_request || !g_dump_done) {
        UnmapViewOfFile(view);
        CloseHandle(map);
        return;
    }
    view->version = HangDump::kVersion;
    g_dump_channel = view;  // the mapping stays open for the process's life
}

// Asks the reporter for the dump. Returns false when it could not be asked or
// did not answer; `ok` / `error` are its result otherwise.
bool reporter_dump(const wchar_t* path, bool& ok, DWORD& error) {
    if (!g_dump_channel || !g_reporter_process || WaitForSingleObject(g_reporter_process, 0) != WAIT_TIMEOUT)
        return false;
    wcsncpy_s(g_dump_channel->path, path, _TRUNCATE);
    const LONG request = InterlockedIncrement(&g_dump_channel->request);
    SetEvent(g_dump_request);
    const HANDLE wait[] = { g_dump_done, g_reporter_process };
    for (;;) {
        if (WaitForMultipleObjects(2, wait, FALSE, 60000) != WAIT_OBJECT_0) return false;
        if (InterlockedCompareExchange(&g_dump_channel->done, 0, 0) == request) break;
    }
    ok = g_dump_channel->ok != 0;
    error = g_dump_channel->error;
    return true;
}

std::string json_list(const std::vector<std::string>& v) {
    std::string s = "[";
    for (size_t i = 0; i < v.size(); i++) s += Fmt("%s\"%s\"", i ? ", " : "", json_escape(v[i]).c_str());
    return s + "]";
}

// The features the address check turned off: unavailable = the game version
// has no addresses for them, off = their game code did not match.
void features_off(std::vector<std::string>& unavailable, std::vector<std::string>& off) {
    for (uint8_t f = 0; f < static_cast<uint8_t>(GameAddr::Feature::Count); f++) {
        const auto feature = static_cast<GameAddr::Feature>(f);
        if (GameAddr::FeatureOk(feature)) continue;
        (GameAddr::FeatureUnavailable(feature) ? unavailable : off).push_back(GameAddr::FeatureName(feature));
    }
}

// One field per line, "end" on its own: the archive step rewrites that line.
std::string session_json(const Live& l) {
    const uint64_t now = now_ft();
    const Place& p = l.place;
    std::vector<std::string> unavailable, off;
    features_off(unavailable, off);
    std::string s = "{\n";
    s += Fmt("  \"mod\": \"%s\",\n", FO4RTX_PRODUCT_NAME);
    s += Fmt("  \"mod_version\": \"%s\",\n", FO4RTX_RELEASE);
    s += Fmt("  \"commit\": \"%s\",\n", FO4RTX_COMMIT);
    s += Fmt("  \"pid\": %lu,\n", GetCurrentProcessId());
    s += Fmt("  \"start\": \"%s\",\n", local_text(g_start).c_str());
    s += Fmt("  \"start_filetime\": %llu,\n", static_cast<unsigned long long>(g_start));
    s += Fmt("  \"end\": \"%s\",\n", l.end.c_str());
    s += Fmt("  \"exit_api\": \"%s\",\n", json_escape(l.exit_api).c_str());
    s += Fmt("  \"exit_call_code\": %u,\n", l.exit_code);
    s += Fmt("  \"game_version\": \"%s\",\n", json_escape(GameAddr::GameVersionText()).c_str());
    s += Fmt("  \"address_source\": \"%s\",\n", json_escape(GameAddr::AddressSourceText()).c_str());
    s += Fmt("  \"features_unavailable\": %s,\n", json_list(unavailable).c_str());
    s += Fmt("  \"features_off\": %s,\n", json_list(off).c_str());
    s += Fmt("  \"heartbeat\": \"%s\",\n", local_text(now).c_str());
    s += Fmt("  \"duration_s\": %llu,\n", static_cast<unsigned long long>((now - g_start) / kFtSecond));
    s += Fmt("  \"frames\": %u,\n", g_frames.load(std::memory_order_relaxed));
    s += Fmt("  \"game_state\": \"%s\",\n", l.game_state.c_str());
    s += Fmt("  \"cell\": \"%s\",\n", p.valid ? json_escape(p.cell).c_str() : "");
    s += Fmt("  \"cell_id\": \"%08X\",\n", p.cell_id);
    s += Fmt("  \"worldspace\": \"%s\",\n", p.valid ? json_escape(p.world).c_str() : "");
    s += Fmt("  \"worldspace_id\": \"%08X\",\n", p.world_id);
    s += Fmt("  \"interior\": %s,\n", p.valid ? (p.interior ? "true" : "false") : "null");
    s += Fmt("  \"position\": [%.0f, %.0f, %.0f],\n", p.pos[0], p.pos[1], p.pos[2]);
    s += Fmt("  \"marks\": %u,\n", l.marks);
    s += Fmt("  \"hung\": \"%s\",\n", l.hung ? "yes" : "no");
    s += Fmt("  \"hang_dumps\": %s,\n", json_list(l.hang_dumps).c_str());
    s += Fmt("  \"incompatible\": %s\n", json_list(l.incompatible).c_str());
    s += "}\n";
    return s;
}

void write_session_locked() {
    write_file(logs_dir() + L"session.json", session_json(g_live));
}

void write_session() {
    std::lock_guard<std::mutex> lock(g_mutex);
    write_session_locked();
}

std::string place_text(const Place& p) {
    if (!p.valid) return "unknown (no player in a cell yet)";
    if (p.interior)
        return Fmt("%s [cell %08X] (interior), position %.0f %.0f %.0f", p.cell[0] ? p.cell : "unnamed cell", p.cell_id,
                   p.pos[0], p.pos[1], p.pos[2]);
    return Fmt("%s [cell %08X] in %s [worldspace %08X], position %.0f %.0f %.0f", p.cell[0] ? p.cell : "unnamed cell",
               p.cell_id, p.world[0] ? p.world : "unnamed worldspace", p.world_id, p.pos[0], p.pos[1], p.pos[2]);
}

// The foreground window is one of this process's.
bool game_in_front() {
    const HWND fg = GetForegroundWindow();
    DWORD pid = 0;
    if (fg) GetWindowThreadProcessId(fg, &pid);
    return fg && pid == GetCurrentProcessId() && !IsIconic(fg);
}

// A hung window that Windows replaced with its "not responding" ghost counts as in front.
bool game_or_ghost_in_front() {
    if (game_in_front()) return true;
    char cls[32] = {};
    const HWND fg = GetForegroundWindow();
    return fg && GetClassNameA(fg, cls, sizeof(cls)) && strcmp(cls, "Ghost") == 0;
}

// "F11", a letter or digit, or a virtual-key code ("0x7A", "122"). 0: off or
// not understood.
int parse_key(const char* text) {
    std::string s = text ? text : "";
    s.erase(0, s.find_first_not_of(" \t"));
    const size_t last = s.find_last_not_of(" \t");
    s.erase(last == std::string::npos ? 0 : last + 1);
    if (s.empty() || s == "0") return 0;
    if ((s[0] == 'F' || s[0] == 'f') && s.size() > 1 &&
        std::all_of(s.begin() + 1, s.end(), [](char c) { return c >= '0' && c <= '9'; })) {
        const int n = atoi(s.c_str() + 1);
        return n >= 1 && n <= 24 ? VK_F1 + n - 1 : 0;
    }
    if (s.size() == 1 && ((s[0] >= '0' && s[0] <= '9') || (s[0] >= 'A' && s[0] <= 'Z') || (s[0] >= 'a' && s[0] <= 'z')))
        return s[0] >= 'a' ? s[0] - 'a' + 'A' : s[0];
    char* end = nullptr;
    const long v = strtol(s.c_str(), &end, 0);
    return end && *end == '\0' && v > 0 && v < 255 ? static_cast<int>(v) : 0;
}

// A key that went down since the last poll while the game was in front.
bool pressed(int vk, bool& was_down) {
    if (!vk) return false;
    const bool down = (GetAsyncKeyState(vk) & 0x8000) != 0;
    const bool now = down && !was_down;
    was_down = down;
    return now && game_in_front();
}

// ---- Place ----

// An external pool entry holds no characters of its own: they are in the
// entry it points to. A wide or unprintable name comes out empty.
bool read_fixed_string(uintptr_t at, char* out, size_t n) {
    namespace Fs = Layout::BSFixedString;
    out[0] = '\0';
    __try {
        uintptr_t entry = *reinterpret_cast<const uintptr_t*>(at);
        for (int hop = 0; hop < 4 && entry >= 0x10000; hop++) {
            const uint32_t state = *reinterpret_cast<const uint32_t*>(entry + Fs::kEntryState);
            if (!(state & Fs::kStateExternal)) break;
            entry = *reinterpret_cast<const uintptr_t*>(entry + Fs::kEntryExternal);
        }
        if (entry < 0x10000) return false;
        const uint32_t state = *reinterpret_cast<const uint32_t*>(entry + Fs::kEntryState);
        if (state & (Fs::kStateExternal | Fs::kStateWide)) return false;
        const char* s = reinterpret_cast<const char*>(entry + Fs::kEntryChars);
        size_t i = 0;
        for (; i + 1 < n && s[i]; i++) {
            const unsigned char c = static_cast<unsigned char>(s[i]);
            if (c < 0x20 || c >= 0x7F) {
                out[0] = '\0';
                return false;
            }
            out[i] = s[i];
        }
        out[i] = '\0';
        return i > 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out[0] = '\0';
        return false;
    }
}

bool read_place_guarded(uintptr_t cell, Place& p) {
    __try {
        p.cell_id = *reinterpret_cast<const uint32_t*>(cell + kFormId);
        p.interior = (*reinterpret_cast<const uint16_t*>(cell + kCellFlags) & 1) != 0;
        read_fixed_string(cell + kCellName, p.cell, sizeof(p.cell));
        p.world[0] = '\0';
        p.world_id = 0;
        if (!p.interior) {
            const uintptr_t world = *reinterpret_cast<const uintptr_t*>(cell + kCellWorld);
            if (world) {
                p.world_id = *reinterpret_cast<const uint32_t*>(world + kFormId);
                read_fixed_string(world + kWorldName, p.world, sizeof(p.world));
            }
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Game thread.
bool read_place(Place& p) {
    const uintptr_t cell = BsExtraction::GetPlayerCellPtr();
    if (!cell || !read_place_guarded(cell, p)) return false;
    BsExtraction::GetPlayerPosition(p.pos[0], p.pos[1], p.pos[2]);
    p.valid = true;
    return true;
}

void update_place() {
    Place p;
    const bool valid = read_place(p);
    std::lock_guard<std::mutex> lock(g_mutex);
    // The last place read stays when none can be read now (a loading screen).
    if (valid) {
        g_live.place = p;
        CrashLog::NotePlace(place_text(p).c_str());
    }
    g_live.game_state = GameState();
}

// ---- Marks and debug keys ----

void mark() {
    Place p;
    bool valid = read_place(p);
    uint32_t n = 0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (valid) g_live.place = p;
        else p = g_live.place;
        n = ++g_live.marks;
    }
    SYSTEMTIME t;
    GetLocalTime(&t);
    _MESSAGE("FO4RemixPlugin: [Mark] #%u at %02u:%02u:%02u, %s", n, t.wHour, t.wMinute, t.wSecond,
             place_text(p).c_str());
    // The runtime saves rtx-remix\logs\screenshots\<stem>.png.
    const std::string stem = Fmt("mark-%s-%02u", g_mark_prefix.c_str(), n);
    RemixRenderer::QueueConfigVariable("rtx.diagnostics.screenshotRequest", stem.c_str());
    _MESSAGE("FO4RemixPlugin: [Mark] screenshot requested: rtx-remix\\logs\\screenshots\\%s.png", stem.c_str());
    g_dirty = true;
}

DWORD WINAPI debug_crash_thread(LPVOID) {
    *static_cast<volatile int*>(nullptr) = 0x0BADF00D;
    return 0;
}

void poll_keys() {
    if (pressed(g_mark_vk, g_mark_down)) mark();
    if (pressed(g_crash_vk, g_crash_down)) {
        log_line("[SessionReport] DebugCrashKey pressed: crashing the game on purpose (a null write on a new thread)",
                 true);
        if (const HANDLE t = CreateThread(nullptr, 0, debug_crash_thread, nullptr, 0, nullptr)) CloseHandle(t);
    }
    if (pressed(g_hang_vk, g_hang_down)) {
        const DWORD ms = (static_cast<DWORD>(g_config.sessionHangSeconds) + 10) * 1000;
        log_line(Fmt("[SessionReport] DebugHangKey pressed: blocking the game thread for %lu s on purpose", ms / 1000),
                 true);
        Sleep(ms);
        log_line("[SessionReport] DebugHangKey: the game thread runs again");
    }
}

// ---- Load order ----

// The launcher's active plugins (%LOCALAPPDATA%\Fallout4\plugins.txt, as the
// game's virtual file system shows it; "*" marks an active one), "-- Name.esp"
// per line.
std::string plugins_txt() {
    wchar_t local[MAX_PATH] = {};
    std::string text;
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, SHGFP_TYPE_CURRENT, local)) ||
        !read_file(std::wstring(local) + L"\\Fallout4\\plugins.txt", text, 1u << 20))
        return {};
    std::string out;
    size_t at = 0;
    while (at < text.size()) {
        size_t eol = text.find('\n', at);
        if (eol == std::string::npos) eol = text.size();
        std::string line = text.substr(at, eol - at);
        at = eol + 1;
        const size_t last = line.find_last_not_of(" \t\r");
        line.erase(last == std::string::npos ? 0 : last + 1);
        if (line.size() < 2 || line[0] != '*') continue;
        line.erase(0, 1);
        out += "-- " + line + "\n";
    }
    return out;
}

bool plugin_file_name(const char* s) {
    const size_t n = strnlen(s, 260);
    if (n < 5 || n >= 260) return false;
    for (size_t i = 0; i < n; i++)
        if (static_cast<unsigned char>(s[i]) < 0x20) return false;
    const char* ext = s + n - 4;
    return _stricmp(ext, ".esm") == 0 || _stricmp(ext, ".esp") == 0 || _stricmp(ext, ".esl") == 0;
}

struct RawPlugin {
    char name[260];
    uint8_t index;
    uint16_t light;
};

// The engine's plugin list from the DataHandler, checked entry by entry: any
// entry that is not a plugin file name means the layout is not the one
// expected, and nothing is returned.
bool read_engine_list(uintptr_t dh, uintptr_t array_at, bool light, RawPlugin* out, uint32_t cap, uint32_t& count) {
    count = 0;
    __try {
        const uintptr_t entries = *reinterpret_cast<const uintptr_t*>(dh + array_at);
        const uint32_t n = *reinterpret_cast<const uint32_t*>(dh + array_at + 0x10);
        if (n > cap || (n && !entries)) return false;
        for (uint32_t i = 0; i < n; i++) {
            const uintptr_t mod = reinterpret_cast<const uintptr_t*>(entries)[i];
            if (!mod) return false;
            const char* name = reinterpret_cast<const char*>(mod + kModName);
            if (!plugin_file_name(name)) return false;
            strncpy_s(out[i].name, name, _TRUNCATE);
            out[i].index = *reinterpret_cast<const uint8_t*>(mod + kModIndex);
            out[i].light = *reinterpret_cast<const uint16_t*>(mod + kModLightIndex);
        }
        count = n;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        count = 0;
        return false;
    }
}

// The DataHandler singleton's value, 0 when it cannot be read.
uintptr_t data_handler() {
    const uintptr_t* pp = s_data_handler.GetPtr();
    if (!pp) return 0;
    __try {
        return *pp;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

// "XX Name.esp" and "FE:XXX Name.esl" per line, in load order; empty when the
// list cannot be read.
std::string engine_load_order() {
    const uintptr_t dh = data_handler();
    if (!dh) return {};
    static RawPlugin full[256];
    static RawPlugin light[4096];
    uint32_t full_count = 0, light_count = 0;
    if (!read_engine_list(dh, kLoadedMods, false, full, 256, full_count) || !full_count) return {};
    if (!read_engine_list(dh, kLightMods, true, light, 4096, light_count)) light_count = 0;
    std::string out;
    for (uint32_t i = 0; i < full_count; i++) out += Fmt("%02X %s\n", full[i].index, full[i].name);
    for (uint32_t i = 0; i < light_count; i++) out += Fmt("FE:%03X %s\n", light[i].light & 0xFFF, light[i].name);
    return out;
}

// A loadorder.txt read back, for the comparison with the previous one.
struct Listing {
    std::string header;
    std::vector<std::string> plugins;
    std::map<std::string, std::pair<std::string, std::string>> f4se, dlls;  // lower-case name -> name, version
};

Listing parse_listing(const std::string& text) {
    Listing out;
    enum { kNone, kPlugins, kF4se, kDlls, kOther } section = kNone;
    size_t at = 0;
    while (at < text.size()) {
        size_t eol = text.find('\n', at);
        if (eol == std::string::npos) eol = text.size();
        std::string line = text.substr(at, eol - at);
        at = eol + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        if (line[0] == '[') {
            section = StartsWith(line, "[Plugins]")        ? kPlugins
                      : StartsWith(line, "[F4SE plugins]") ? kF4se
                      : StartsWith(line, "[Game folder DLLs]") || StartsWith(line, "[DLLs]") ? kDlls
                                                                                             : kOther;
            continue;
        }
        if (section == kNone) {
            if (out.header.empty()) out.header = line;
        } else if (section == kPlugins) {
            const size_t sp = line.find(' ');
            if (sp != std::string::npos) out.plugins.push_back(line.substr(sp + 1));
        } else if (section == kF4se || section == kDlls) {
            const size_t a = line.find(" | ");
            const size_t b = a == std::string::npos ? std::string::npos : line.find(" | ", a + 3);
            if (a == std::string::npos) continue;
            const std::string name = line.substr(0, a);
            const std::string version = line.substr(a + 3, b == std::string::npos ? std::string::npos : b - a - 3);
            (section == kF4se ? out.f4se : out.dlls)[lower(name)] = { name, version };
        }
    }
    return out;
}

std::string join(const std::vector<std::string>& v) {
    std::string s;
    for (const auto& x : v) s += (s.empty() ? "" : ", ") + x;
    return s;
}

// Plugins kept from the previous load order that are not in the longest run
// that kept its relative order: the ones that moved.
std::vector<std::string> moved_plugins(const std::vector<std::string>& prev, const std::vector<std::string>& cur) {
    std::map<std::string, size_t> prev_index;
    for (size_t i = 0; i < prev.size(); i++) prev_index.emplace(lower(prev[i]), i);
    std::vector<size_t> idx;
    std::vector<std::string> names;
    for (const auto& c : cur) {
        const auto it = prev_index.find(lower(c));
        if (it != prev_index.end()) {
            idx.push_back(it->second);
            names.push_back(c);
        }
    }
    const size_t n = idx.size();
    std::vector<size_t> len(n, 1), from(n, SIZE_MAX);
    size_t best = SIZE_MAX;
    for (size_t i = 0; i < n; i++) {
        for (size_t j = 0; j < i; j++)
            if (idx[j] < idx[i] && len[j] + 1 > len[i]) {
                len[i] = len[j] + 1;
                from[i] = j;
            }
        if (best == SIZE_MAX || len[i] > len[best]) best = i;
    }
    std::vector<bool> kept(n, false);
    for (size_t i = best; i != SIZE_MAX; i = from[i]) kept[i] = true;
    std::vector<std::string> moved;
    for (size_t i = 0; i < n; i++)
        if (!kept[i]) moved.push_back(names[i]);
    return moved;
}

// loadorder-changes.txt's text; `summary` gets the counts for the log.
std::string changes(const Listing& prev, const Listing& cur, std::string& summary) {
    std::string out = Fmt("Changes since the previous session (%s)\n\n", prev.header.c_str());
    auto section = [&out](const std::string& what, const std::vector<std::string>& v) {
        if (!v.empty()) out += Fmt("%s (%zu): %s\n", what.c_str(), v.size(), join(v).c_str());
    };

    std::set<std::string> prev_l, cur_l;
    for (const auto& p : prev.plugins) prev_l.insert(lower(p));
    for (const auto& p : cur.plugins) cur_l.insert(lower(p));
    std::vector<std::string> added, removed;
    for (const auto& p : cur.plugins)
        if (!prev_l.count(lower(p))) added.push_back(p);
    for (const auto& p : prev.plugins)
        if (!cur_l.count(lower(p))) removed.push_back(p);
    const std::vector<std::string> moved = moved_plugins(prev.plugins, cur.plugins);
    section("Plugins added", added);
    section("Plugins removed", removed);
    section("Plugins that moved in the load order", moved);
    summary = Fmt("plugins +%zu -%zu moved %zu", added.size(), removed.size(), moved.size());

    using Map = std::map<std::string, std::pair<std::string, std::string>>;
    auto modules = [&](const char* what, const Map& a, const Map& b) {
        std::vector<std::string> plus, minus, updated;
        for (const auto& kv : b) {
            const auto it = a.find(kv.first);
            if (it == a.end()) plus.push_back(kv.second.first);
            else if (it->second.second != kv.second.second)
                updated.push_back(Fmt("%s %s -> %s", kv.second.first.c_str(), it->second.second.c_str(),
                                      kv.second.second.c_str()));
        }
        for (const auto& kv : a)
            if (!b.count(kv.first)) minus.push_back(kv.second.first);
        section(std::string(what) + " added", plus);
        section(std::string(what) + " removed", minus);
        section(std::string(what) + " with a new version", updated);
        summary += Fmt(", %s +%zu -%zu updated %zu", what, plus.size(), minus.size(), updated.size());
        return plus.size() + minus.size() + updated.size();
    };
    size_t module_changes = modules("F4SE plugins", prev.f4se, cur.f4se);
    module_changes += modules("game folder DLLs", prev.dlls, cur.dlls);
    if (added.empty() && removed.empty() && moved.empty() && module_changes == 0)
        out += "No changes in the plugins, F4SE plugins or game folder DLLs (other DLLs are not compared).\n";
    return out;
}

struct LoadOrderJob {
    std::string plugins;
    std::string source;
};

void load_order_report(const LoadOrderJob& job) {
    std::vector<ModuleInfo> f4se, game, other, windows;
    ListModules(f4se, game, other, windows);

    // Known-incompatible mods, by DLL file and product name (warn only).
    std::vector<std::string> incompatible;
    auto note = [&incompatible](const ModuleInfo& m, bool in_game_folder) {
        if (const char* mod = FaultReport::CheckModule(m.name.c_str(), m.product.empty() ? nullptr : m.product.c_str(),
                                                       in_game_folder)) {
            const std::string entry = Fmt("%s (%s)", mod, m.name.c_str());
            if (std::find(incompatible.begin(), incompatible.end(), entry) == incompatible.end())
                incompatible.push_back(entry);
        }
    };
    for (const ModuleInfo& m : f4se) note(m, false);
    for (const ModuleInfo& m : game) note(m, true);
    for (const ModuleInfo& m : other) note(m, false);
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_live.incompatible = incompatible;
    }
    g_dirty = true;

    size_t plugin_count = 0;
    for (const char c : job.plugins) plugin_count += c == '\n' ? 1 : 0;

    std::string text = Fmt("%s %s (commit %s), session started %s\n\n", FO4RTX_PRODUCT_NAME, FO4RTX_RELEASE,
                           FO4RTX_COMMIT, local_text(g_start).c_str());
    text += Fmt("[Plugins] %zu in load order, from %s\n", plugin_count, job.source.c_str());
    text += job.plugins;
    if (!job.plugins.empty() && job.plugins.back() != '\n') text += '\n';
    auto modules = [&text](const std::vector<ModuleInfo>& v) {
        for (const ModuleInfo& m : v)
            text += Fmt("%s | %s | %s | %s\n", m.name.c_str(), m.version.empty() ? "-" : m.version.c_str(),
                        m.product.empty() ? "-" : m.product.c_str(), m.path.c_str());
    };
    text += Fmt("\n[F4SE plugins] %zu (file | version | product | path)\n", f4se.size());
    modules(f4se);
    text += Fmt("\n[Game folder DLLs] %zu\n", game.size());
    modules(game);
    text += Fmt("\n[Other DLLs] %zu modules outside the game and Windows folders\n", other.size());
    modules(other);
    text += Fmt("\n[Windows DLLs] %zu from the Windows folder\n", windows.size());
    modules(windows);
    text += Fmt("\n[Known incompatible] %s\n", incompatible.empty() ? "none" : std::to_string(incompatible.size()).c_str());
    for (const auto& i : incompatible) text += i + "\n";

    std::string summary = "no previous load order to compare with";
    if (g_config.sessionSnapshots) {
        const std::wstring& dir = logs_dir();
        write_file(dir + L"loadorder.txt", text);
        std::string prev_text;
        std::string diff = "No previous load order (loadorder.prev.txt) to compare with.\n";
        if (read_file(dir + L"loadorder.prev.txt", prev_text, 4u << 20))
            diff = changes(parse_listing(prev_text), parse_listing(text), summary);
        write_file(dir + L"loadorder-changes.txt", diff);
    }
    log_line(Fmt("load order: %zu plugins from %s, %zu F4SE plugins, %zu game folder DLLs, %zu other DLLs | since the "
                 "previous session: %s%s",
                 plugin_count, job.source.c_str(), f4se.size(), game.size(), other.size(), summary.c_str(),
                 incompatible.empty() ? "" : (" | known incompatible: " + join(incompatible)).c_str()));
}

DWORD WINAPI load_order_thread(LPVOID param) {
    std::unique_ptr<LoadOrderJob> job(static_cast<LoadOrderJob*>(param));
    try {
        load_order_report(*job);
    } catch (...) {
        log_line("the load-order snapshot failed", true);
    }
    return 0;
}

// Once the engine's plugin list can be read (the game's data is loaded), or
// plugins.txt when it cannot.
void take_load_order() {
    if (g_load_order_taken || !g_gameDataReady.load(std::memory_order_relaxed)) return;
    const uint32_t frame = g_frames.load(std::memory_order_relaxed);
    if (frame - g_load_order_frame < kLoadOrderRetryFrames) return;
    g_load_order_frame = frame;

    LoadOrderJob job;
    job.plugins = engine_load_order();
    if (!job.plugins.empty()) {
        job.source = "the engine (DataHandler)";
        CrashLog::SetLoadOrder(job.plugins);
    } else {
        job.plugins = plugins_txt();
        job.source = "plugins.txt (the engine's list could not be read: the launcher's list, not what the engine "
                     "loaded)";
    }
    g_load_order_taken = true;
    auto* heap = new LoadOrderJob(std::move(job));
    if (const HANDLE t = CreateThread(nullptr, 0, load_order_thread, heap, 0, nullptr)) CloseHandle(t);
    else delete heap;
}

// ---- Config snapshot ----

// The files the game and the renderer read, as this process sees them (Mod
// Organizer 2's profile INIs included), into rtx-remix\logs\config.
void snapshot_configs() {
    const std::wstring dst = logs_dir() + L"config\\";
    CreateDirectoryW(dst.c_str(), nullptr);
    const std::wstring my_games = my_games_dir();
    const std::wstring plugin_ini = wide(GetPluginIniPath());

    const std::pair<std::wstring, const wchar_t*> files[] = {
        { my_games.empty() ? std::wstring() : my_games + L"Fallout4.ini", L"Fallout4.ini" },
        { my_games.empty() ? std::wstring() : my_games + L"Fallout4Prefs.ini", L"Fallout4Prefs.ini" },
        { my_games.empty() ? std::wstring() : my_games + L"Fallout4Custom.ini", L"Fallout4Custom.ini" },
        { plugin_ini, L"FO4RemixPlugin.ini" },
        { game_dir() + L"rtx.conf", L"rtx.conf" },
        { game_dir() + L"user.conf", L"user.conf" },
        { game_dir() + L"dxvk.conf", L"dxvk.conf" },
    };
    std::vector<std::string> copied, missing;
    for (const auto& f : files) {
        std::string data;
        if (!f.first.empty() && read_file(f.first, data, 16u << 20) && write_file(dst + f.second, data)) {
            copied.push_back(utf8(f.second));
            continue;
        }
        missing.push_back(utf8(f.second));
    }
    log_line(Fmt("config snapshot in rtx-remix\\logs\\config: %s%s", join(copied).c_str(),
                 missing.empty() ? "" : (" | not found: " + join(missing)).c_str()));
}

// ---- rtx.gui.reportFile ----

void set_report_file(const std::wstring& path) {
    if (path.empty()) return;
    {
        std::lock_guard<std::mutex> lock(g_report_mutex);
        g_report_file = utf8(path);
    }
    g_report_dirty = true;
}

// The runtime's config parser takes no empty value, so only a known file is sent.
void send_report_file() {
    if (!g_report_dirty.exchange(false)) return;
    std::string path;
    {
        std::lock_guard<std::mutex> lock(g_report_mutex);
        path = g_report_file;
    }
    if (!path.empty()) RemixRenderer::QueueConfigVariable("rtx.gui.reportFile", path.c_str());
}

// ---- The reporter ----

// One argument as CommandLineToArgvW reads it back.
std::wstring quote_arg(const std::wstring& a) {
    std::wstring q = L"\"";
    size_t slashes = 0;
    for (const wchar_t c : a) {
        if (c == L'\\') {
            slashes++;
            continue;
        }
        q.append(c == L'"' ? 2 * slashes + 1 : slashes, L'\\');
        slashes = 0;
        q += c;
    }
    q.append(2 * slashes, L'\\');
    return q + L"\"";
}

std::wstring without_slash(std::wstring p) {
    while (!p.empty() && (p.back() == L'\\' || p.back() == L'/')) p.pop_back();
    return p;
}

// FO4RTX-Reporter.exe, next to FO4RemixPlugin.dll: it waits for this process
// to end and zips the session then (src/reporter). Under Mod Organizer 2 it
// inherits the game's virtual file system, so it sees the same rtx-remix\logs.
void start_reporter() {
    if (!g_config.sessionArchive || !g_config.sessionReporter) return;
    HMODULE self = nullptr;
    wchar_t dll[MAX_PATH] = {};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&start_reporter), &self))
        return;
    const DWORD n = GetModuleFileNameW(self, dll, MAX_PATH);
    if (!n || n >= MAX_PATH) return;
    std::wstring dir = dll;
    dir.resize(dir.find_last_of(L"\\/") + 1);
    const std::wstring exe = dir + L"FO4RTX-Reporter.exe";
    if (!exists(exe)) {
        log_line("FO4RTX-Reporter.exe is not next to FO4RemixPlugin.dll: this session is zipped at the next start, "
                 "without f4se.log",
                 true);
        return;
    }
    FILETIME created, exited, kernel, user;
    if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) return;
    // Out of the game's job when the job allows it, so whatever watches that
    // job (a launcher's "running" state) sees the game end with it. Not under
    // Mod Organizer 2: its virtual file system follows the process tree, and
    // the reporter needs it.
    DWORD breakaway = 0;
    BOOL in_job = FALSE;
    if (!GetModuleHandleW(L"usvfs_x64.dll") && IsProcessInJob(GetCurrentProcess(), nullptr, &in_job) && in_job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {};
        if (QueryInformationJobObject(nullptr, JobObjectExtendedLimitInformation, &limits, sizeof(limits), nullptr) &&
            (limits.BasicLimitInformation.LimitFlags & JOB_OBJECT_LIMIT_BREAKAWAY_OK))
            breakaway = CREATE_BREAKAWAY_FROM_JOB;
    }
    std::wstring cmd = FmtW(L"%s --pid %lu --created %llu --logs %s --game %s --f4se-logs %s --version %s --scrub %d --keep %d",
                            quote_arg(exe).c_str(), GetCurrentProcessId(),
                            static_cast<unsigned long long>(ft64(created)),
                            quote_arg(without_slash(logs_dir())).c_str(), quote_arg(without_slash(game_dir())).c_str(),
                            quote_arg(without_slash(f4se_logs_dir())).c_str(), quote_arg(wide(FO4RTX_RELEASE)).c_str(),
                            g_config.sessionScrubUserName ? 1 : 0, g_config.sessionArchiveKeep);
    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {};
    const std::wstring cwd = without_slash(game_dir());
    const DWORD flags = CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS;
    bool started = CreateProcessW(exe.c_str(), &cmd[0], nullptr, nullptr, FALSE, flags | breakaway, nullptr,
                                  cwd.c_str(), &si, &pi) != FALSE;
    if (!started && breakaway) {
        breakaway = 0;
        started = CreateProcessW(exe.c_str(), &cmd[0], nullptr, nullptr, FALSE, flags, nullptr, cwd.c_str(), &si,
                                 &pi) != FALSE;
    }
    if (!started) {
        log_line(Fmt("FO4RTX-Reporter.exe did not start (error %lu): this session is zipped at the next start",
                     GetLastError()),
                 true);
        return;
    }
    CloseHandle(pi.hThread);
    g_reporter_process = pi.hProcess;  // kept: the hang dump checks the reporter still runs
    log_line(Fmt("FO4RTX-Reporter.exe runs (process %lu%s): it zips this session when the game process ends, however "
                 "it ends",
                 pi.dwProcessId, breakaway ? ", outside the game's job" : in_job ? ", in the game's job" : ""));
}

// ---- Threads ----

DWORD WINAPI archive_thread(LPVOID) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    SessionArchive::ArchivePrevious();
    set_report_file(SessionArchive::NewestZip());
    if (g_config.sessionSnapshots) {
        try {
            snapshot_configs();
        } catch (...) {
            log_line("the config snapshot failed", true);
        }
    }
    return 0;
}

// Runs with the game hung: the dump is written by the reporter when it runs,
// in this process only otherwise, and the path and the log line are built
// without allocating where that can be avoided.
void write_hang_dump(uint64_t stalled_ms, bool startup) {
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_live.hung = true;
        if (g_live.hang_dumps.size() >= kMaxHangDumps) {
            write_session_locked();
            return;
        }
    }
    SYSTEMTIME t = {};
    GetLocalTime(&t);
    wchar_t name[64];
    swprintf_s(name, L"hang-%04u-%02u-%02u_%02u-%02u-%02u.dmp", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    wchar_t path[MAX_PATH];
    swprintf_s(path, L"%s%s", g_dump_dir, name);

    bool ok = false;
    DWORD error = 0;
    const char* by = "the reporter";
    if (!reporter_dump(path, ok, error)) {
        by = "the game";
        if (g_write_dump) {
            const HANDLE file = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (file != INVALID_HANDLE_VALUE) {
                ok = g_write_dump(GetCurrentProcess(), GetCurrentProcessId(), file,
                                  static_cast<MINIDUMP_TYPE>(HangDump::kDumpType), nullptr, nullptr, nullptr) != FALSE;
                error = ok ? 0 : GetLastError();
                CloseHandle(file);
                if (!ok) DeleteFileW(path);
            } else {
                error = GetLastError();
            }
        }
    }

    char narrow[64] = {};
    WideCharToMultiByte(CP_UTF8, 0, name, -1, narrow, static_cast<int>(sizeof(narrow)), nullptr, nullptr);
    char text[256] = {};
    if (!ok && (g_write_dump || error)) HangDump::error_text(error, text, sizeof(text));
    const double seconds = static_cast<double>(stalled_ms) / 1000.0;
    if (startup) {
        // Before the first frame: the game window may be black or not shown yet.
        if (ok)
            _MESSAGE("FO4RemixPlugin: [Hang] WARNING: no first frame %.0f s after start: %s wrote rtx-remix\\logs\\%s",
                     seconds, by, narrow);
        else if (!g_write_dump && !error)
            _MESSAGE("FO4RemixPlugin: [Hang] WARNING: no first frame %.0f s after start: no dump (no reporter, and "
                     "dbghelp.dll not loaded)",
                     seconds);
        else
            _MESSAGE("FO4RemixPlugin: [Hang] WARNING: no first frame %.0f s after start: %s could not write a dump "
                     "(error 0x%08lX: %s)",
                     seconds, by, static_cast<unsigned long>(error), text[0] ? text : "no text");
    } else if (ok)
        _MESSAGE("FO4RemixPlugin: [Hang] WARNING: no frame for %.0f s with the game in front and no load running: %s "
                 "wrote rtx-remix\\logs\\%s",
                 seconds, by, narrow);
    else if (!g_write_dump && !error)
        _MESSAGE("FO4RemixPlugin: [Hang] WARNING: no frame for %.0f s with the game in front and no load running: no "
                 "dump (no reporter, and dbghelp.dll not loaded)",
                 seconds);
    else
        _MESSAGE("FO4RemixPlugin: [Hang] WARNING: no frame for %.0f s with the game in front and no load running: %s "
                 "could not write a dump (error 0x%08lX: %s)",
                 seconds, by, static_cast<unsigned long>(error), text[0] ? text : "no text");
    try {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (ok) g_live.hang_dumps.push_back(narrow);
        write_session_locked();
    } catch (...) {
        // Out of memory: the dump (if any) is on disk.
    }
}

// Every second: the hang watchdog. Every 10 s (and after a mark or the
// load-order snapshot): session.json.
DWORD WINAPI watch_thread(LPVOID) {
    const uint32_t hang_s = g_config.sessionHangSeconds;
    const uint32_t startup_hang_s = (std::max)(kStartupHangMinSeconds, hang_s * 4);
    if (hang_s) {
        wcsncpy_s(g_dump_dir, logs_dir().c_str(), _TRUNCATE);
        open_dump_channel();
    }
    start_reporter();
    // Loaded now: loading it while the game hangs could wait on the loader
    // lock the hung thread holds.
    if (hang_s)
        if (const HMODULE dbghelp = LoadLibraryExW(L"dbghelp.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32))
            g_write_dump = reinterpret_cast<MiniDumpWriteDumpFn>(GetProcAddress(dbghelp, "MiniDumpWriteDump"));

    uint32_t last_frames = 0;
    uint64_t last_progress = GetTickCount64();
    uint64_t last_beat = 0;
    bool in_front = false;
    bool hung = false;
    for (;;) {
        Sleep(kWatchMs);
        if (g_exited.load(std::memory_order_acquire)) return 0;
        const uint64_t now = GetTickCount64();
        const uint32_t frames = g_frames.load(std::memory_order_relaxed);
        if (frames != last_frames) {
            if (hung) {
                _MESSAGE("FO4RemixPlugin: [Hang] frames again after %.0f s",
                         static_cast<double>(now - last_progress) / 1000.0);
                // A long wait (shaders compiled after a changed option), not a hang: the session's end must not say so.
                std::lock_guard<std::mutex> lock(g_mutex);
                g_live.hung = false;
                write_session_locked();
            }
            hung = false;
            last_frames = frames;
            last_progress = now;
            in_front = game_in_front();
        } else if (hang_s && frames && !hung && in_front && !LoadingMenuWatch::LoadingOpen() && !IsDebuggerPresent() &&
                   now - last_progress >= static_cast<uint64_t>(hang_s) * 1000 && game_or_ghost_in_front()) {
            hung = true;
            write_hang_dump(now - last_progress, false);
        } else if (hang_s && !frames && !hung && !IsDebuggerPresent() &&
                   now - last_progress >= static_cast<uint64_t>(startup_hang_s) * 1000) {
            // Stuck before the first frame (a black window at start): one dump, so the thread stacks show where.
            hung = true;
            write_hang_dump(now - last_progress, true);
        }
        if (now - last_beat >= kHeartbeatMs || g_dirty.exchange(false)) {
            last_beat = now;
            write_session();
        }
    }
}

// This process owns the session files: its session.json.
void begin_session() {
    std::string prefix = local_text(g_start, true);  // "YYYY-MM-DD_HH-MM-SS"
    prefix.erase(std::remove(prefix.begin(), prefix.end(), '-'), prefix.end());
    std::replace(prefix.begin(), prefix.end(), '_', '-');
    g_mark_prefix = prefix;
    g_owner = true;
    write_session();
}

// The archive and the hang watchdog / heartbeat threads.
void start_threads() {
    g_mark_vk = parse_key(g_config.sessionMarkKey);
    g_crash_vk = parse_key(g_config.sessionDebugCrashKey);
    g_hang_vk = parse_key(g_config.sessionDebugHangKey);
    if (!g_mark_vk && g_config.sessionMarkKey[0] && strcmp(g_config.sessionMarkKey, "0") != 0)
        log_line(Fmt("[SessionReport] MarkKey='%s' is not a key (F1-F24, a letter or digit, or a virtual-key code): no "
                     "mark key",
                     g_config.sessionMarkKey),
                 true);
    log_line(Fmt("session report: rtx-remix\\logs\\session.json, archive %s, reporter %s, snapshots %s, mark key %s, "
                 "hang watchdog %s, crash log %s%s%s",
                 g_config.sessionArchive ? Fmt("on (keeps %d)", g_config.sessionArchiveKeep).c_str() : "off",
                 g_config.sessionReporter ? "on" : "off", g_config.sessionSnapshots ? "on" : "off",
                 g_mark_vk ? g_config.sessionMarkKey : "off",
                 g_config.sessionHangSeconds ? Fmt("%u s", g_config.sessionHangSeconds).c_str() : "off",
                 g_config.sessionCrashLog ? "on" : "off", g_crash_vk ? " | DEBUG crash key armed" : "",
                 g_hang_vk ? " | DEBUG hang key armed" : ""));

    if (const HANDLE t = CreateThread(nullptr, 0, archive_thread, nullptr, 0, nullptr)) CloseHandle(t);
    else SessionArchive::Skip();
    if (const HANDLE t = CreateThread(nullptr, 0, watch_thread, nullptr, 0, nullptr)) CloseHandle(t);
}

// Started when the reporter held session.lock: takes the lock and the session
// files over once it lets go.
DWORD WINAPI take_over_thread(LPVOID) {
    if (SessionArchive::TakeOver()) {
        begin_session();
        start_threads();
        return 0;
    }
    SessionArchive::Skip();
    log_line("FO4RTX-Reporter.exe kept rtx-remix\\logs\\session.lock: this session keeps no session.json, archive, "
             "snapshots or hang watchdog",
             true);
    return 0;
}

}  // namespace

void Stage() {
    g_start = now_ft();
    switch (SessionArchive::Begin(g_start)) {
    case SessionArchive::Stage::Owner: begin_session(); break;
    case SessionArchive::Stage::Reporter: g_after_reporter = true; break;
    default: break;
    }
}

void Start() {
    if (g_after_reporter) {
        if (const HANDLE t = CreateThread(nullptr, 0, take_over_thread, nullptr, 0, nullptr)) CloseHandle(t);
        else SessionArchive::Skip();
        return;
    }
    if (!g_owner) {
        SessionArchive::Skip();
        log_line("another game instance holds rtx-remix\\logs\\session.lock: this one keeps no session.json, archive, "
                 "snapshots or hang watchdog",
                 true);
        return;
    }
    start_threads();
}

void Abandon() {
    g_owner = false;
    SessionArchive::Release();
}

void OnPresent() {
    g_frames.fetch_add(1, std::memory_order_relaxed);
    if (!g_owner) return;
    const uint64_t now = GetTickCount64();
    if (now - g_place_ms >= kHeartbeatMs) {
        g_place_ms = now;
        update_place();
    }
    poll_keys();
    take_load_order();
    if (g_frames.load(std::memory_order_relaxed) >= kReportWarmupFrames) send_report_file();
}

void OnProcessExit(const char* api, uint32_t code) {
    if (!g_owner || g_exited.exchange(true)) return;
    if (CrashLog::Crashed()) return;
    // The heartbeat thread may be gone at process exit and may have died
    // holding the lock.
    bool locked = false;
    for (int i = 0; i < 25 && !(locked = g_mutex.try_lock()); i++) Sleep(2);
    // A nonzero exit code (another crash handler's TerminateProcess among them)
    // leaves "running", so the zip reports the end with that code.
    if (code == 0) g_live.end = "clean";
    g_live.exit_api = api ? api : "";
    g_live.exit_code = code;
    write_session_locked();
    if (locked) g_mutex.unlock();
}

std::string PlaceText() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return place_text(g_live.place);
}

std::vector<std::string> PluginNames() {
    std::vector<std::string> names;
    const std::string order = engine_load_order();
    for (size_t at = 0; at < order.size();) {
        const size_t eol = order.find('\n', at);
        const size_t space = order.find(' ', at);
        names.push_back(order.substr(space + 1, eol - space - 1));
        at = eol + 1;
    }
    return names;
}

const char* GameState() {
    if (!LoadingMenuWatch::Installed()) return "starting";
    if (LoadingMenuWatch::LoadingOpen()) return "loading";
    if (LoadingMenuWatch::MainMenuOpen() || !LoadingMenuWatch::WorldActive()) return "main menu";
    if (LoadingMenuWatch::PipboyOpen() || LoadingMenuWatch::CursorOpen() || LoadingMenuWatch::ConsoleOpen())
        return "menu";
    return "in game";
}

}  // namespace SessionReport
}  // namespace Report
