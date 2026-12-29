#include "test_driver.h"

#ifndef FO4RTX_TEST_DRIVER_STANDALONE
#include "config.h"
#include "fo4_diagnostics.h"
#include "game_addresses.h"
#include "host_settings.h"
#include "loading_menu_watch.h"
#include "remix_renderer.h"
#include "report/session_report.h"
#include "weather_bridge.h"
#include "window_manager.h"
#define TD_LOG(...) _MESSAGE(__VA_ARGS__)
#else
// Standalone (FO4RTXTestDriver.dll): no FO4RemixPlugin state. Waits on
// state become plain sleeps, and Remix steps fail. Used for A/B runs
// without the main plugin.
#define TD_LOG(...) ((void)0)
#endif

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

namespace {

std::atomic<bool> g_started{false};
std::string g_script;
std::string g_resultsPath;
FILE* g_results = nullptr;

using Clock = std::chrono::steady_clock;

// ---- Results --------------------------------------------------------------

std::string JsonEscape(const std::string& s) {
    std::string o;
    o.reserve(s.size() + 8);
    for (char c : s) {
        switch (c) {
            case '"':  o += "\\\""; break;
            case '\\': o += "\\\\"; break;
            case '\n': o += "\\n"; break;
            case '\r': break;
            case '\t': o += "\\t"; break;
            default:
                if ((unsigned char)c < 0x20) { char b[8]; snprintf(b, sizeof(b), "\\u%04x", c); o += b; }
                else o += c;
        }
    }
    return o;
}

#ifndef FO4RTX_TEST_DRIVER_STANDALONE
struct Snapshot {
    bool worldActive, loading, mainMenu, pipboy, console;
    WindowManager::GateStatus gate;
    std::string place;
    const char* gameState;
    uint64_t frame;
};

Snapshot Snap() {
    Snapshot s;
    s.worldActive = LoadingMenuWatch::WorldActive();
    s.loading     = LoadingMenuWatch::LoadingOpen();
    s.mainMenu    = LoadingMenuWatch::MainMenuOpen();
    s.pipboy      = LoadingMenuWatch::PipboyOpen();
    s.console     = LoadingMenuWatch::ConsoleOpen();
    s.gate        = WindowManager::GetGateStatus();
    s.place       = Report::SessionReport::PlaceText();
    s.gameState   = Report::SessionReport::GameState();
    s.frame       = Diagnostics::CurrentFrameIndex();
    return s;
}

std::string StateJson(const Snapshot& s) {
    char b[512];
    snprintf(b, sizeof(b),
             "{\"game_state\":\"%s\",\"world_active\":%s,\"loading\":%s,\"main_menu\":%s,"
             "\"pipboy\":%s,\"console\":%s,\"gate\":\"%s\",\"gate_reason\":\"%s\",\"gate_holding\":%s,"
             "\"gate_flips\":%llu,\"frame\":%llu,\"place\":\"",
             s.gameState ? s.gameState : "", s.worldActive ? "true" : "false",
             s.loading ? "true" : "false", s.mainMenu ? "true" : "false",
             s.pipboy ? "true" : "false", s.console ? "true" : "false",
             s.gate.remix ? "remix" : "game", s.gate.reason ? s.gate.reason : "",
             s.gate.holding ? "true" : "false", (unsigned long long)s.gate.flips,
             (unsigned long long)s.frame);
    return std::string(b) + JsonEscape(s.place) + "\"}";
}

bool InWorld(const Snapshot& s) {
    return s.worldActive && !s.loading && !s.mainMenu && s.gate.remix;
}
#else
struct Snapshot { uint64_t frame = 0; struct { bool remix = false; } gate; };
Snapshot Snap() { return {}; }
std::string StateJson(const Snapshot&) { return "{\"standalone\":true}"; }
bool InWorld(const Snapshot&) { return false; }
namespace LoadingMenuWatch { inline bool ConsoleOpen() { return true; } inline bool MainMenuOpen() { return false; } inline bool LoadingOpen() { return false; } inline bool CursorOpen() { return true; } inline bool IsMenuOpen(const char*) { return false; } inline bool WorldActive() { return false; } }
namespace Diagnostics { inline uint64_t CurrentFrameIndex() { return 0; } }
namespace WindowManager { inline void RequestRasterViewToggle(const char*) {} inline bool RasterViewRequested() { return false; } }
namespace RemixRenderer { inline void QueueConfigVariable(const char*, const char*) {} }
#endif

void WriteResult(int line, const std::string& cmd, bool ok, double ms, const std::string& extra) {
    const Snapshot s = Snap();
    std::string j = "{\"line\":" + std::to_string(line) + ",\"cmd\":\"" + JsonEscape(cmd) +
                    "\",\"ok\":" + (ok ? "true" : "false") + ",\"ms\":" + std::to_string((long long)ms) +
                    ",\"state\":" + StateJson(s);
    if (!extra.empty()) j += "," + extra;
    j += "}\n";
    if (g_results) { fputs(j.c_str(), g_results); fflush(g_results); }
    TD_LOG("FO4RemixPlugin: [TestDriver] line %d %s: %s", line, ok ? "ok" : "FAIL", cmd.c_str());
}

// ---- Input ----------------------------------------------------------------
// SendInput from inside the process. Under Proton it goes to the wineserver
// and reaches the game's own window only (gamescope's isolated display); on
// Windows it goes to the foreground window, which a test run owns.

void SendScan(WORD sc, bool up, bool extended) {
    INPUT in = {};
    in.type = INPUT_KEYBOARD;
    in.ki.wScan = sc;
    in.ki.dwFlags = KEYEVENTF_SCANCODE | (up ? KEYEVENTF_KEYUP : 0) | (extended ? KEYEVENTF_EXTENDEDKEY : 0);
    SendInput(1, &in, sizeof(in));
}

// Held for longer than a slow frame: the game reads the keyboard once per frame and never sees a shorter press.
void PressScan(WORD sc, bool extended = false, int holdMs = 130) {
    SendScan(sc, false, extended);
    Sleep(holdMs);
    SendScan(sc, true, extended);
    Sleep(40);
}

// Left (or right) mouse button held for holdMs, released in the background
// so the next step (a burst) runs while the weapon fires.
void ClickAsync(bool right, int holdMs) {
    std::thread([right, holdMs] {
        INPUT in = {};
        in.type = INPUT_MOUSE;
        in.mi.dwFlags = right ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_LEFTDOWN;
        SendInput(1, &in, sizeof(INPUT));
        Sleep((DWORD)holdMs);
        in.mi.dwFlags = right ? MOUSEEVENTF_RIGHTUP : MOUSEEVENTF_LEFTUP;
        SendInput(1, &in, sizeof(INPUT));
    }).detach();
}

void TypeText(const std::string& text) {
    for (unsigned char c : text) {
        INPUT in[2] = {};
        in[0].type = INPUT_KEYBOARD;
        in[0].ki.wScan = c;
        in[0].ki.dwFlags = KEYEVENTF_UNICODE;
        in[1] = in[0];
        in[1].ki.dwFlags |= KEYEVENTF_KEYUP;
        SendInput(2, in, sizeof(INPUT));
        Sleep(15);
    }
}

struct KeyName { const char* name; WORD sc; bool ext; };
const KeyName kKeys[] = {
    {"esc", 0x01, false}, {"enter", 0x1C, false}, {"tab", 0x0F, false}, {"space", 0x39, false},
    {"console", 0x29, false}, {"grave", 0x29, false}, {"backspace", 0x0E, false},
    {"w", 0x11, false}, {"a", 0x1E, false}, {"s", 0x1F, false}, {"d", 0x20, false},
    {"e", 0x12, false}, {"r", 0x13, false}, {"q", 0x10, false}, {"f", 0x21, false},
    {"y", 0x15, false}, {"n", 0x31, false}, {"t", 0x14, false}, {"m", 0x32, false},
    {"up", 0x48, true}, {"down", 0x50, true}, {"left", 0x4B, true}, {"right", 0x4D, true},
    {"f1", 0x3B, false}, {"f5", 0x3F, false}, {"f9", 0x43, false}, {"f10", 0x44, false},
    {"f11", 0x57, false}, {"f12", 0x58, false}, {"lshift", 0x2A, false}, {"lctrl", 0x1D, false},
};

bool ResolveKey(const std::string& name, WORD& sc, bool& ext) {
    if (name.size() > 2 && name[0] == '0' && (name[1] == 'x' || name[1] == 'X')) {
        sc = (WORD)strtoul(name.c_str(), nullptr, 16);
        ext = false;
        return sc != 0;
    }
    for (const auto& k : kKeys) {
        if (_stricmp(k.name, name.c_str()) == 0) { sc = k.sc; ext = k.ext; return true; }
    }
    return false;
}

bool RunConsole(const std::string& line) {
    // Open, type, run, close. Waits on the plugin's own Console menu flag so a
    // dropped key is reported instead of typing into the game.
    // A key pressed while the game is still busy can be dropped: retry.
    bool open = false;
    for (int attempt = 0; attempt < 4 && !open; ++attempt) {
        PressScan(0x29);
        const auto t0 = Clock::now();
        while (!(open = LoadingMenuWatch::ConsoleOpen())) {
            if (Clock::now() - t0 > std::chrono::seconds(2)) break;
            Sleep(20);
        }
    }
    if (!open) return false;
    Sleep(100);
    TypeText(line);
    Sleep(50);
    PressScan(0x1C);
    Sleep(150);
    // `qqq` and loads may close the console themselves.
    if (LoadingMenuWatch::ConsoleOpen()) PressScan(0x29);
    return true;
}

// ---- Steps ----------------------------------------------------------------

std::string Trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

template <class Pred>
bool WaitFor(Pred pred, double timeoutS) {
    const auto t0 = Clock::now();
    while (!pred()) {
        if (std::chrono::duration<double>(Clock::now() - t0).count() > timeoutS) return false;
        Sleep(50);
    }
    return true;
}


#ifndef FO4RTX_TEST_DRIVER_STANDALONE
// dump_sky: a guarded copy of the live Sky object.
bool CopySky(uint8_t* out, size_t n) {
    __try {
        const uintptr_t pp = GameAddr::Addr(GameAddr::SkySingleton);
        if (!pp) return false;
        const uintptr_t sky = *reinterpret_cast<const uintptr_t*>(pp);
        if (!sky) return false;
        memcpy(out, reinterpret_cast<const void*>(sky), n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// dump_mem: a guarded copy of a static game object at an exe RVA, or (an
// RVA with bit 63 set) of the object the pointer stored there points to.
bool CopyRva(uintptr_t rva, uint8_t* out, size_t n) {
    __try {
        const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
        if (!base) return false;
        uintptr_t addr = base + (rva & ~(1ull << 63));
        if (rva >> 63) {
            addr = *reinterpret_cast<const uintptr_t*>(addr);
            if (addr < 0x10000) return false;
        }
        memcpy(out, reinterpret_cast<const void*>(addr), n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// dump_chain: a guarded copy of the object at the end of a pointer chain:
// a = exe base + rva, then for each offset a = *a + offset.
bool CopyChain(uintptr_t rva, const std::vector<uintptr_t>& offs, uint8_t* out, size_t n) {
    __try {
        uintptr_t a = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr)) + rva;
        for (uintptr_t off : offs) {
            a = *reinterpret_cast<const uintptr_t*>(a);
            if (a < 0x10000) return false;
            a += off;
        }
        memcpy(out, reinterpret_cast<const void*>(a), n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Records [double ms][u32 frame][bytes] every 5 ms for `seconds`: the Sky
// object (rva 0) or the static object at `rva`.
void DumpSky(std::string path, double seconds, size_t bytes, uintptr_t rva = 0) {
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return;
    std::vector<uint8_t> buf(bytes);
    const auto t0 = Clock::now();
    for (;;) {
        const double t = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
        if (t > seconds * 1000.0) break;
        if (rva ? CopyRva(rva, buf.data(), bytes) : CopySky(buf.data(), bytes)) {
            const uint32_t frame = (uint32_t)Diagnostics::CurrentFrameIndex();
            fwrite(&t, sizeof(t), 1, f);
            fwrite(&frame, sizeof(frame), 1, f);
            fwrite(buf.data(), 1, bytes, f);
        }
        Sleep(5);
    }
    fclose(f);
}
#endif

// What the runtime says in shader-status.txt (rtx.automation.writeShaderStatus): "compiling <pipelines left>" or "ready".
// Empty when the runtime does not write the file.
std::string ShaderStatus() {
    char b[64] = {};
    if (FILE* f = fopen("rtx-remix\\logs\\shader-status.txt", "rb")) {
        const size_t n = fread(b, 1, sizeof(b) - 1, f);
        fclose(f);
        // A file without a line is one that is being written.
        return n ? Trim(b) : "compiling";
    }
    return "";
}

// Waits until no shader is left to compile. Before that, parts of the picture can be missing and frames can be slow.
// Returns what the result line says about it.
std::string WaitForShaders(double seconds, bool* ready = nullptr) {
    const auto t0 = Clock::now();
    std::string state = ShaderStatus();
    double waited = 0.0;
    while (!state.empty() && state != "ready" && waited < seconds) {
        Sleep(100);
        state = ShaderStatus();
        waited = std::chrono::duration<double>(Clock::now() - t0).count();
    }
    if (ready) *ready = state == "ready";
    char b[128];
    snprintf(b, sizeof(b), "\"shaders\":\"%s\",\"shader_wait_s\":%.1f",
             state.empty() ? "unknown" : JsonEscape(state).c_str(), waited);
    return b;
}

// Returns false at `quit` / `end`.
bool RunStep(int line, const std::string& raw) {
    const std::string s = Trim(raw);
    if (s.empty() || s[0] == '#') return true;
    const size_t sp = s.find(' ');
    const std::string cmd = s.substr(0, sp);
    const std::string arg = sp == std::string::npos ? "" : Trim(s.substr(sp + 1));
    const auto t0 = Clock::now();
    auto ms = [&] { return std::chrono::duration<double, std::milli>(Clock::now() - t0).count(); };
    bool ok = true;
    std::string extra;
    // A picture, a film or a frame rate means nothing while shaders compile.
    std::string shaders;
    if (cmd == "present" || cmd == "shot" || cmd == "burst" || cmd == "stats") shaders = WaitForShaders(600.0);

#ifdef FO4RTX_TEST_DRIVER_STANDALONE
    if (cmd == "wait_world" || cmd == "wait_mainmenu" || cmd == "wait_active" || cmd == "wait_menu") {
        // No state to wait on: the argument is how long to sleep.
        Sleep((DWORD)(1000.0 * (arg.empty() ? 30.0 : atof(arg.c_str()))));
        WriteResult(line, s, true, ms(), "\"note\":\"standalone: plain sleep\"");
        return true;
    }
    if (cmd == "raster" || cmd == "rtx" || cmd == "shot" || cmd == "burst" || cmd == "expect_world" || cmd == "expect_gate" ||
        cmd == "wait_frames") {
        WriteResult(line, s, false, ms(), "\"error\":\"needs FO4RemixPlugin\"");
        return true;
    }
#endif
    if (cmd == "wait_ms") {
        Sleep((DWORD)atoi(arg.c_str()));
    } else if (cmd == "wait_shaders") {
        // wait_shaders [timeout_s]: fails when shaders still compile then, or when the runtime does not say.
        extra = WaitForShaders(arg.empty() ? 900.0 : atof(arg.c_str()), &ok);
    } else if (cmd == "wait_world") {
        const double to = arg.empty() ? 180.0 : atof(arg.c_str());
        ok = WaitFor([] { return InWorld(Snap()); }, to);
    } else if (cmd == "wait_mainmenu") {
        const double to = arg.empty() ? 180.0 : atof(arg.c_str());
        // MainMenuOpen() is true from boot, before the menu exists (the boot
        // MainMenu opens before the plugin's sink registers): also wait for
        // the game to present frames for a while, so input reaches the menu.
        const uint64_t f0 = Diagnostics::CurrentFrameIndex();
        // The menu takes input once its cursor menu opens (after the logo
        // animation); then give the item list a moment to appear.
        // The menu's logo animation runs first, and it shows "Press any
        // button" until a key is pressed (its cursor menu only opens then):
        // wait for frames, then settle. Routes press a key first.
        ok = WaitFor([&] {
            return LoadingMenuWatch::MainMenuOpen() && !LoadingMenuWatch::LoadingOpen() &&
                   Diagnostics::CurrentFrameIndex() > (std::max)(f0, (uint64_t)300) + 120;
        }, to);
        if (ok) Sleep(8000);
    } else if (cmd == "wait_menu") {
        // wait_menu <name> [open|closed] [timeout_s]
        char name[64] = {}, state[16] = "open";
        double to = 120.0;
        sscanf(arg.c_str(), "%63s %15s %lf", name, state, &to);
        const bool wantOpen = strcmp(state, "closed") != 0;
        ok = WaitFor([&] { return LoadingMenuWatch::IsMenuOpen(name) == wantOpen; }, to);
    } else if (cmd == "wait_active") {
        // In the world (no main menu, no loading screen), whatever the raster
        // gate shows: for videos and character creation.
        const double to = arg.empty() ? 180.0 : atof(arg.c_str());
        ok = WaitFor([] {
            return LoadingMenuWatch::WorldActive() && !LoadingMenuWatch::LoadingOpen() &&
                   !LoadingMenuWatch::MainMenuOpen();
        }, to);
    } else if (cmd == "wait_frames") {
        const uint64_t target = Diagnostics::CurrentFrameIndex() + (uint64_t)atoll(arg.c_str());
        ok = WaitFor([&] { return Diagnostics::CurrentFrameIndex() >= target; }, 120.0);
    } else if (cmd == "console") {
        // Travel commands must start a load: otherwise the next wait_world
        // returns at once in the old place (a bad cell name fails silently).
        std::string verb = arg.substr(0, arg.find(' '));
        for (auto& c : verb) c = (char)tolower((unsigned char)c);
        const bool travel = verb == "coc" || verb == "cow" || verb == "load" || verb == "centeronworld" ||
                            verb == "centeroncell";
        ok = RunConsole(arg);
        if (!ok) {
            extra = "\"error\":\"console did not open\"";
        } else if (travel) {
#ifndef FO4RTX_TEST_DRIVER_STANDALONE
            ok = WaitFor([] { return LoadingMenuWatch::LoadingOpen() || !LoadingMenuWatch::WorldActive(); }, 15.0);
            if (!ok) extra = "\"error\":\"no loading screen within 15 s (wrong cell name?)\"";
#endif
        }
    } else if (cmd == "key") {
        const size_t sp2 = arg.find(' ');
        WORD sc = 0; bool ext = false;
        ok = ResolveKey(arg.substr(0, sp2), sc, ext);
        if (ok) PressScan(sc, ext, sp2 == std::string::npos ? 40 : atoi(arg.c_str() + sp2 + 1));
        else extra = "\"error\":\"unknown key\"";
    } else if (cmd == "click") {
        // click [left|right] [hold_ms]: returns at once; released after hold.
        const bool right = arg.rfind("right", 0) == 0;
        const size_t sp2 = arg.find(' ');
        int hold = 80;
        if (!arg.empty() && std::isdigit((unsigned char)arg[0])) hold = atoi(arg.c_str());
        else if (sp2 != std::string::npos) hold = atoi(arg.c_str() + sp2 + 1);
        ClickAsync(right, (std::max)(hold, 20));
        Sleep(30);
    } else if (cmd == "look") {
        // look <dx> <dy>: relative mouse motion in counts, sent in 20 steps over ~200 ms like a player turning
        // (console setangle does not move the exterior camera).
        int dx = 0, dy = 0;
        ok = sscanf(arg.c_str(), "%d %d", &dx, &dy) >= 1;
        if (ok) {
            constexpr int kSteps = 20;
            int sentX = 0, sentY = 0;
            for (int i = 1; i <= kSteps; ++i) {
                const int tx = dx * i / kSteps, ty = dy * i / kSteps;
                INPUT in = {};
                in.type = INPUT_MOUSE;
                in.mi.dx = tx - sentX;
                in.mi.dy = ty - sentY;
                in.mi.dwFlags = MOUSEEVENTF_MOVE;
                SendInput(1, &in, sizeof(INPUT));
                sentX = tx;
                sentY = ty;
                Sleep(10);
            }
        }
    } else if (cmd == "type") {
        TypeText(arg);
    } else if (cmd == "raster") {
        // "raster 1" shows the game's own picture and "raster 0" ours; without a number it switches.
        const bool wanted = arg.empty() ? !WindowManager::RasterViewRequested() : atoi(arg.c_str()) != 0;
        if (wanted != WindowManager::RasterViewRequested()) WindowManager::RequestRasterViewToggle("test driver");
    } else if (cmd == "rtx") {
        const size_t sp2 = arg.find(' ');
        ok = sp2 != std::string::npos;
        if (ok) RemixRenderer::QueueConfigVariable(arg.substr(0, sp2).c_str(), Trim(arg.substr(sp2 + 1)).c_str());
    } else if (cmd == "shot") {
        const std::string stem = "test-" + arg;
        RemixRenderer::QueueConfigVariable("rtx.diagnostics.screenshotRequest", stem.c_str());
        extra = "\"shot\":\"rtx-remix\\\\logs\\\\screenshots\\\\" + JsonEscape(stem) + ".png\"";
        Sleep(500);
    } else if (cmd == "burst") {
        char name[128] = "";
        int n = 0, gap = 0;
        ok = sscanf(arg.c_str(), "%127s %d %d", name, &n, &gap) == 3 && n > 0 && n <= 50 && gap >= 30;
        for (int i = 0; ok && i < n; ++i) {
            const std::string stem = "test-" + std::string(name) + "-" + std::to_string(i);
            RemixRenderer::QueueConfigVariable("rtx.diagnostics.screenshotRequest", stem.c_str());
            Sleep((DWORD)gap);
        }
        if (!ok) extra = "\"error\":\"burst <name> <n 1-50> <ms >= 30>\"";
    } else if (cmd == "present") {
        // present <name>: ask the harness to capture the frame actually on
        // screen (gamescope screenshot), whatever drew it: Remix, the game's
        // raster frame, a video or a menu. The harness polls <script>.requests.
        if (FILE* rq = fopen((g_script + ".requests").c_str(), "ab")) {
            fprintf(rq, "%s\n", arg.c_str());
            fclose(rq);
        }
        Sleep(1500);
        extra = "\"presented\":\"presented\\\\" + JsonEscape(arg) + ".png\"";
    } else if (cmd == "stats") {
        // stats <name> [seconds]: frame rate measured over the next few
        // seconds, at this place (not across loading screens).
        const size_t sp2 = arg.find(' ');
        const std::string name = arg.substr(0, sp2);
        const double win = sp2 == std::string::npos ? 5.0 : atof(arg.c_str() + sp2 + 1);
        const uint64_t f0 = Diagnostics::CurrentFrameIndex();
        const auto t0s = Clock::now();
        Sleep((DWORD)(win * 1000.0));
        const double secs = std::chrono::duration<double>(Clock::now() - t0s).count();
        const double fps = double(Diagnostics::CurrentFrameIndex() - f0) / secs;
        char b[160];
        snprintf(b, sizeof(b), "\"name\":\"%s\",\"fps\":%.1f,\"seconds\":%.1f",
                 JsonEscape(name).c_str(), fps, secs);
        extra = b;
#ifndef FO4RTX_TEST_DRIVER_STANDALONE
    } else if (cmd == "wait_strike") {
        const double t = arg.empty() ? 120.0 : atof(arg.c_str());
        const uint32_t n0 = WeatherBridge::LightningStrikes();
        ok = false;
        while (ms() < t * 1000.0) {
            if (WeatherBridge::LightningStrikes() != n0) { ok = true; break; }
            Sleep(2);
        }
        char b[64];
        snprintf(b, sizeof(b), "\"strikes\":%u", WeatherBridge::LightningStrikes());
        extra = b;
    } else if (cmd == "dump_sky") {
        const double secs = arg.empty() ? 30.0 : atof(arg.c_str());
        const size_t sp2 = arg.find(' ');
        size_t bytes = sp2 == std::string::npos ? 0x600 : (size_t)strtoul(arg.c_str() + sp2 + 1, nullptr, 0);
        if (bytes == 0 || bytes > 0x4000) bytes = 0x600;
        std::thread(DumpSky, g_script + ".sky.bin", secs, bytes, (uintptr_t)0).detach();
        extra = "\"sky\":\"" + JsonEscape(g_script + ".sky.bin") + "\"";
    } else if (cmd == "dump_mem") {
        // dump_mem <name> <rva> <t_s> [bytes]: the static object at that
        // Fallout4.exe RVA (the running version's), like dump_sky. A '*'
        // before the RVA dumps the object the pointer there points to.
        char name[64] = "";
        char rvaText[32] = "";
        double secs = 0.0;
        unsigned long bytes = 0x400;
        const int n = sscanf(arg.c_str(), "%63s %31s %lf %li", name, rvaText, &secs, (long*)&bytes);
        const bool deref = rvaText[0] == '*';
        uintptr_t rva = (uintptr_t)strtoull(rvaText + (deref ? 1 : 0), nullptr, 0);
        if (deref && rva) rva |= 1ull << 63;
        ok = n >= 3 && rva != 0 && secs > 0.0;
        if (bytes == 0 || bytes > 0x4000) bytes = 0x400;
        if (ok) {
            const std::string path = g_script + "." + name + ".bin";
            std::thread(DumpSky, path, secs, (size_t)bytes, rva).detach();
            extra = "\"mem\":\"" + JsonEscape(path) + "\"";
        } else {
            extra = "\"error\":\"dump_mem <name> <rva> <t_s> [bytes]\"";
        }
    } else if (cmd == "dump_chain") {
        // dump_chain <name> <bytes> <rva> <off>...: one record of the object at
        // the end of the chain (a = exe + rva; per offset a = *a + off).
        std::vector<std::string> tok;
        for (size_t p = 0; p < arg.size();) {
            const size_t q = arg.find(' ', p);
            const std::string t = arg.substr(p, q == std::string::npos ? std::string::npos : q - p);
            if (!t.empty()) tok.push_back(t);
            if (q == std::string::npos) break;
            p = q + 1;
        }
        ok = tok.size() >= 4;
        if (ok) {
            const size_t bytes = (std::min)((size_t)strtoull(tok[1].c_str(), nullptr, 0), (size_t)0x4000);
            const uintptr_t rva = (uintptr_t)strtoull(tok[2].c_str(), nullptr, 0);
            std::vector<uintptr_t> offs;
            for (size_t i = 3; i < tok.size(); ++i) offs.push_back((uintptr_t)strtoull(tok[i].c_str(), nullptr, 0));
            std::vector<uint8_t> buf(bytes ? bytes : 0x200);
            ok = CopyChain(rva, offs, buf.data(), buf.size());
            const std::string path = g_script + "." + tok[0] + ".bin";
            if (FILE* f = fopen(path.c_str(), "wb")) { fwrite(buf.data(), 1, buf.size(), f); fclose(f); }
            extra = "\"mem\":\"" + JsonEscape(path) + "\"";
        } else {
            extra = "\"error\":\"dump_chain <name> <bytes> <rva> <off>...\"";
        }
    } else if (cmd == "gamevalue") {
        // gamevalue <key> <value...>: remixapi_SetGameValue, as a plugin feature would.
        const size_t sp2 = arg.find(' ');
        ok = sp2 != std::string::npos;
        if (ok) RemixRenderer::QueueGameValue(arg.substr(0, sp2).c_str(), Trim(arg.substr(sp2 + 1)).c_str());
    } else if (cmd == "setting") {
        // setting <section> <key> <value>: a plugin setting, changed as from the menu.
        char section[64] = {}, key[64] = {};
        double value = 0.0;
        ok = sscanf_s(arg.c_str(), "%63s %63s %lf", section, (unsigned)sizeof(section), key, (unsigned)sizeof(key), &value) == 3 &&
             HostSettings::Change(section, key, value);
#endif
    } else if (cmd == "expect_world") {
        ok = InWorld(Snap());
    } else if (cmd == "expect_gate") {
        // expect_gate remix|game [timeout_s]: the raster gate shows that output
        // (within the timeout, default 0 = now).
        const size_t sp2 = arg.find(' ');
        const bool wantRemix = arg.substr(0, sp2) == "remix";
        const double to = sp2 == std::string::npos ? 0.0 : atof(arg.c_str() + sp2 + 1);
        ok = WaitFor([&] { return Snap().gate.remix == wantRemix; }, to);
    } else if (cmd == "quit") {
        WriteResult(line, s, true, ms(), "");
        RunConsole("qqq");
        return false;
    } else if (cmd == "end") {
        WriteResult(line, s, true, ms(), "");
        return false;
    } else {
        ok = false;
        extra = "\"error\":\"unknown step\"";
    }
    if (!shaders.empty()) extra += (extra.empty() ? "" : ",") + shaders;
    WriteResult(line, s, ok, ms(), extra);
    return true;
}

void Run() {
    TD_LOG("FO4RemixPlugin: [TestDriver] running %s -> %s", g_script.c_str(), g_resultsPath.c_str());
    int lineNo = 0;
    std::streamoff pos = 0;
    std::string pending;
    for (;;) {
        std::ifstream f(g_script, std::ios::binary);
        if (!f) { Sleep(500); continue; }
        f.seekg(pos);
        std::string chunk((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        pos += (std::streamoff)chunk.size();
        pending += chunk;
        size_t nl;
        bool more = true;
        while (more && (nl = pending.find('\n')) != std::string::npos) {
            const std::string line = pending.substr(0, nl);
            pending.erase(0, nl + 1);
            ++lineNo;
            more = RunStep(lineNo, line);
        }
        if (!more) break;
        Sleep(500);  // the harness may append steps
    }
    TD_LOG("FO4RemixPlugin: [TestDriver] finished");
    if (g_results) { fclose(g_results); g_results = nullptr; }
}

}  // namespace

void TestDriver::Start() {
    if (g_started.exchange(true)) return;
    char buf[MAX_PATH * 2] = {};
    const DWORD n = GetEnvironmentVariableA("FO4RTX_TEST_SCRIPT", buf, (DWORD)sizeof(buf));
    if (n == 0 || n >= sizeof(buf)) return;
    g_script = buf;
    g_resultsPath = g_script + ".results.jsonl";
    g_results = fopen(g_resultsPath.c_str(), "ab");
    TD_LOG("FO4RemixPlugin: [TestDriver] ENABLED (test build, FO4RTX_TEST_SCRIPT set)");
    std::thread(Run).detach();
}
