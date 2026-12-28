#include "session_log.h"

#include <windows.h>
#include <dxgi.h>
#include <psapi.h>

#include <algorithm>
#include <string>
#include <vector>

#include "build_info.h"
#include "config.h"
#include "crash_log.h"
#include "fault_report.h"
#include "game_addresses.h"
#include "module_list.h"
#include "plugin_stats.h"
#include "sampler.h"
#include "session_files.h"
#include "session_report.h"
#include "weather_bridge.h"

#pragma comment(lib, "dxgi.lib")

namespace Report {
namespace SessionLog {

using namespace SessionFiles;

namespace {

constexpr double kStatusSeconds = 60.0;

bool g_started = false;
uint32_t g_f4se_version = 0;
LARGE_INTEGER g_freq = {};
LARGE_INTEGER g_last_status = {};
uint32_t g_frames = 0;
double g_frame_ms_sum = 0.0;
double g_frame_ms_worst = 0.0;
uint64_t g_warnings = 0;
uint64_t g_read_faults = 0;

double seconds_between(const LARGE_INTEGER& a, const LARGE_INTEGER& b) {
    return static_cast<double>(b.QuadPart - a.QuadPart) / static_cast<double>(g_freq.QuadPart);
}

void session_line(const std::string& text) {
    _MESSAGE("FO4RemixPlugin: [Session] %s", text.c_str());
}

std::string windows_version() {
    using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    const auto fn = ntdll ? reinterpret_cast<RtlGetVersionFn>(GetProcAddress(ntdll, "RtlGetVersion")) : nullptr;
    OSVERSIONINFOW v = {};
    v.dwOSVersionInfoSize = sizeof(v);
    if (!fn || fn(&v) != 0) return "unknown";
    return Fmt("%lu.%lu build %lu", v.dwMajorVersion, v.dwMinorVersion, v.dwBuildNumber);
}

// Every adapter DXGI lists, with its driver (user-mode driver version) and
// dedicated VRAM.
std::string gpus() {
    IDXGIFactory1* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))) || !factory)
        return "unknown (no DXGI)";
    std::string out;
    IDXGIAdapter1* adapter = nullptr;
    for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; i++) {
        DXGI_ADAPTER_DESC1 d = {};
        if (SUCCEEDED(adapter->GetDesc1(&d)) && !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
            char name[128] = {};
            WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, name, sizeof(name) - 1, nullptr, nullptr);
            std::string driver = "?";
            LARGE_INTEGER umd = {};
            if (SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umd))) {
                const uint32_t a = HIWORD(umd.HighPart), b = LOWORD(umd.HighPart);
                const uint32_t c = HIWORD(umd.LowPart), e = LOWORD(umd.LowPart);
                driver = Fmt("%u.%u.%u.%u", a, b, c, e);
                // NVIDIA's own numbering is the last five digits: 32.0.15.6614 is 566.14.
                if (d.VendorId == 0x10DE) {
                    const uint32_t nv = (c % 10) * 10000 + e;
                    driver += Fmt(" (NVIDIA %u.%02u)", nv / 100, nv % 100);
                }
            }
            out += Fmt("%s%s [%04X:%04X] driver %s VRAM %llu MiB", out.empty() ? "" : "; ", name, d.VendorId,
                       d.DeviceId, driver.c_str(), static_cast<unsigned long long>(d.DedicatedVideoMemory >> 20));
        }
        adapter->Release();
    }
    factory->Release();
    return out.empty() ? "none listed" : out;
}

std::string desktop_mode() {
    DEVMODEW dm = {};
    dm.dmSize = sizeof(dm);
    if (!EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm)) return "unknown";
    return Fmt("%lux%lu @ %lu Hz", dm.dmPelsWidth, dm.dmPelsHeight, dm.dmDisplayFrequency);
}

// The startup lines that take a while (file version resources, DXGI), off the
// game thread.
DWORD WINAPI startup_report_thread(LPVOID) {
    try {
        session_line(Fmt("Windows %s | GPU %s | desktop %s", windows_version().c_str(), gpus().c_str(),
                         desktop_mode().c_str()));
        std::vector<ModuleInfo> f4se, game, other, windows;
        ListModules(f4se, game, other, windows);
        session_line(Fmt("F4SE plugins in Data\\F4SE\\Plugins (%zu): %s", f4se.size(), ModuleSummary(f4se).c_str()));
        session_line(Fmt("DLLs from the game folder (%zu; D3D11 / DXGI chains such as ENB or ReShade show here): %s",
                         game.size(), ModuleSummary(game).c_str()));
        session_line(Fmt("other DLLs outside the Windows folder (%zu): %s", other.size(), ModuleSummary(other).c_str()));
    } catch (...) {
        session_line("WARNING: the startup report failed");
    }
    return 0;
}

// PrivateUsage (commit charge) also counts the process's GPU allocations (D3D11 and the Remix runtime's Vulkan
// memory), so it is not system RAM alone; the status line says so.
uint64_t private_mib() {
    PROCESS_MEMORY_COUNTERS_EX pmc = {};
    pmc.cb = sizeof(pmc);
    if (!GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc)))
        return 0;
    return pmc.PrivateUsage >> 20;
}

// Wine and Proton leave PrivateUsage at 0: the working set then.
std::string process_ram() {
    if (const uint64_t mib = private_mib())
        return Fmt("process private %llu MiB (includes GPU allocations, so not system RAM alone)",
                   static_cast<unsigned long long>(mib));
    PROCESS_MEMORY_COUNTERS pmc = {};
    pmc.cb = sizeof(pmc);
    if (!GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) return "process not known";
    return Fmt("process working set %llu MiB", static_cast<unsigned long long>(pmc.WorkingSetSize >> 20));
}

const char* weather_unread() {
    return g_config.weatherEnabled ? "none read yet" : "not read ([Weather] Enabled=0)";
}

void status_line(double seconds) {
    const uint64_t warnings = F4SECompat::WarningCount();
    const uint64_t faults = FaultReport::ReadFaults();
    const double avg = g_frames ? g_frame_ms_sum / g_frames : 0.0;
    const std::string weather = WeatherBridge::CurrentWeather();
    const PluginStats::RemixFrame f = PluginStats::LatestRemixFrame();
    uint64_t vram_alloc = 0, vram_used = 0;
    PluginStats::RemixVramMiB(vram_alloc, vram_used);
    MEMORYSTATUSEX ms = {};
    ms.dwLength = sizeof(ms);
    GlobalMemoryStatusEx(&ms);
    session_line(Fmt("status: %.0f s, %u frames, %.1f fps, frame ms avg %.1f worst %.1f | %s, %s | weather %s | lights "
                     "%u, draw calls %u (instances %u), drawables %zu, retained %zu | RAM: %s, system free %llu of %llu MiB | "
                     "VRAM (Remix) allocated %llu MiB, used %llu MiB | since the last status: warnings +%llu, guarded read "
                     "faults +%llu",
                     seconds, g_frames, avg > 0.0 ? 1000.0 / avg : 0.0, avg, g_frame_ms_worst,
                     SessionReport::GameState(), SessionReport::PlaceText().c_str(),
                     weather.empty() ? weather_unread() : weather.c_str(), f.lights, f.drawCalls,
                     f.drawInstances, f.drawables, f.retainedRegistered,
                     process_ram().c_str(), ms.ullAvailPhys >> 20, ms.ullTotalPhys >> 20,
                     static_cast<unsigned long long>(vram_alloc), static_cast<unsigned long long>(vram_used),
                     static_cast<unsigned long long>(warnings - g_warnings),
                     static_cast<unsigned long long>(faults - g_read_faults)));
    g_warnings = warnings;
    g_read_faults = faults;
}

// ------------------------------------------------------------------
// [Perf]: where the game thread's in-game frames went, every 30 s of in-game
// frames, with a verdict. [PerfSlow] adds detail for a slow window,
// [PerfSummary] closes the session.
// ------------------------------------------------------------------

constexpr double kPerfWindowMs = 30000.0;
constexpr double kPerfSummarySeconds = 600.0;
constexpr double kPerfSlowMinSeconds = 120.0;
constexpr uint32_t kPerfSlowMaxLines = 8;
// A frame this long is a hitch (a load, a save, alt-tab), not part of the frame rate.
constexpr double kPerfGapMs = 1000.0;

enum Verdict : uint8_t { kRenderer, kGameThread, kBoth, kVerdictCount };
constexpr const char* kVerdictNames[kVerdictCount] = { "renderer", "game thread", "both" };

struct PerfWindow {
    std::vector<float> frame_ms;
    double frame_ms_sum = 0.0;
    double hook_ms = 0.0;
    double present_ms = 0.0;
    uint32_t hitches = 0;
    uint32_t frames_out_of_game = 0;
    uint64_t thread_cpu = 0;  // 100 ns, over the counted frames
    bool thread_cpu_ok = true;
} g_perf;
uint64_t g_thread_cpu_last = 0;  // at the last Present, 0 when not read

struct SessionWindow {
    float fps;
    uint8_t verdict;
    char time[16];
    char place[64];
};
std::vector<SessionWindow> g_session;
size_t g_session_at_summary = 0;
LARGE_INTEGER g_last_summary = {};
LARGE_INTEGER g_last_slow = {};
uint32_t g_slow_logged = 0;

uint64_t thread_cpu_100ns() {
    FILETIME creation, exit, kernel, user;
    if (!GetThreadTimes(GetCurrentThread(), &creation, &exit, &kernel, &user)) return 0;
    return ft64(kernel) + ft64(user);
}

float sorted_at(const std::vector<float>& v, double q) {
    if (v.empty()) return 0.f;
    return v[(std::min)(v.size() - 1, static_cast<size_t>(q * static_cast<double>(v.size() - 1) + 0.5))];
}

void local_time(char (&out)[16]) {
    SYSTEMTIME t;
    GetLocalTime(&t);
    sprintf_s(out, "%02u:%02u:%02u", static_cast<unsigned>(t.wHour), static_cast<unsigned>(t.wMinute),
              static_cast<unsigned>(t.wSecond));
}

bool in_game() {
    return strcmp(SessionReport::GameState(), "in game") == 0;
}

void start_perf_window() {
    g_perf = PerfWindow();
    g_perf.frame_ms.reserve(4096);
    Sampler::BeginWindow();
}

void log_perf_summary(const char* when) {
    QueryPerformanceCounter(&g_last_summary);
    if (g_session.size() == g_session_at_summary) return;
    g_session_at_summary = g_session.size();

    std::vector<float> fps;
    uint32_t verdicts[kVerdictCount] = {};
    for (const auto& w : g_session) {
        fps.push_back(w.fps);
        verdicts[(std::min)(static_cast<uint32_t>(w.verdict), kVerdictCount - 1u)]++;
    }
    std::sort(fps.begin(), fps.end());
    uint32_t top = 0;
    for (uint32_t i = 1; i < kVerdictCount; i++)
        if (verdicts[i] > verdicts[top]) top = i;
    std::string shares;
    for (uint32_t i = 0; i < kVerdictCount; i++) {
        if (!verdicts[i]) continue;
        shares += Fmt("%s%s %.0f%%", shares.empty() ? "" : ", ", kVerdictNames[i],
                      100.0 * verdicts[i] / static_cast<double>(g_session.size()));
    }
    std::vector<const SessionWindow*> slowest;
    for (const auto& w : g_session) slowest.push_back(&w);
    std::sort(slowest.begin(), slowest.end(), [](const SessionWindow* a, const SessionWindow* b) { return a->fps < b->fps; });
    std::string worst;
    for (size_t i = 0; i < slowest.size() && i < 3; i++)
        worst += Fmt("%s%.1f fps at %s in %s (%s)", i ? ", " : "", slowest[i]->fps, slowest[i]->time, slowest[i]->place,
                     kVerdictNames[(std::min)(static_cast<uint32_t>(slowest[i]->verdict), kVerdictCount - 1u)]);
    _MESSAGE("FO4RemixPlugin: [PerfSummary] %s: %zu windows of 30 s in game, median %.1f fps, worst window %.1f fps | "
             "the frame rate was held most often by the %s (%s) | slowest windows: %s",
             when, g_session.size(), sorted_at(fps, 0.5), fps.front(), kVerdictNames[top], shares.c_str(), worst.c_str());
    _MESSAGE("FO4RemixPlugin: [PerfSummary] %s: game thread %s", when, Sampler::SessionDetail().c_str());
}

void end_perf_window(const LARGE_INTEGER& now) {
    PerfWindow& w = g_perf;
    const double n = static_cast<double>(w.frame_ms.size());
    const double avg = w.frame_ms_sum / n;
    const double fps = 1000.0 / (std::max)(avg, 0.001);
    std::vector<float> sorted = w.frame_ms;
    std::sort(sorted.begin(), sorted.end());
    const double hook_ms = w.hook_ms / n;
    const double wait_ms = w.present_ms / n;
    const double engine_ms = (std::max)(0.0, avg - hook_ms - wait_ms);
    // The thread's CPU time over the counted frames only.
    const bool cpu_valid = w.thread_cpu_ok;
    const double cpu_ms = cpu_valid ? static_cast<double>(w.thread_cpu) / 1e4 / n : 0.0;

    Verdict verdict;
    std::string why;
    if (wait_ms >= 0.3 * avg) {
        verdict = kRenderer;
        why = Fmt("the game thread waits %.1f ms per frame in the game's Present for the renderer: the [Perf] lines in "
                  "remix-dxvk.log name the GPU, V-Sync or the frame limit",
                  wait_ms);
    } else {
        verdict = wait_ms < 0.1 * avg ? kGameThread : kBoth;
        const char* biggest = engine_ms >= hook_ms ? "the engine (game code, F4SE plugins and this plugin's engine hooks)"
                                                   : "this plugin's work in Present (the [PluginPerf] lines break it down "
                                                     "with [Diagnostics] PerfLogging=1)";
        why = Fmt("%s: most of the game thread's frame is %s",
                  verdict == kGameThread ? "the game thread holds the frame rate (CPU)"
                                         : "the game thread and the renderer both hold the frame rate",
                  biggest);
        if (cpu_valid && cpu_ms < 0.7 * (avg - wait_ms))
            why += Fmt(", and the thread is on the CPU only %.1f of those %.1f ms, so it sleeps or waits (frame "
                       "limiters, or locks shared with other threads)",
                       cpu_ms, avg - wait_ms);
    }

    const Sampler::Text profile = Sampler::EndWindow(static_cast<uint32_t>(w.frame_ms.size()), w.frame_ms_sum / 1000.0);
    const std::string place = SessionReport::PlaceText();
    const std::string weather = WeatherBridge::CurrentWeather();
    const PluginStats::RemixFrame f = PluginStats::LatestRemixFrame();
    _MESSAGE("FO4RemixPlugin: [Perf] %s | %.0f s in game, %zu frames, %.1f fps, frame ms p50/p95/p99 %.1f/%.1f/%.1f, "
             "hitches over 1 s %u | game thread ms per frame: engine %.1f, plugin work in Present %.1f, waiting in the "
             "game's Present %.1f; thread CPU %s | %s | %s, weather %s | draw calls %u, drawables %zu, lights %u",
             why.c_str(), w.frame_ms_sum / 1000.0, w.frame_ms.size(), fps, sorted_at(sorted, 0.5),
             sorted_at(sorted, 0.95), sorted_at(sorted, 0.99), w.hitches, engine_ms, hook_ms, wait_ms,
             cpu_valid ? Fmt("%.1f ms", cpu_ms).c_str() : "not measured", profile.compact.c_str(), place.c_str(),
             weather.empty() ? "not read" : weather.c_str(), f.drawCalls, f.drawables, f.lights);

    // A slow window gets one detailed snapshot, a few per session.
    std::vector<float> session_fps;
    for (const auto& sw : g_session) session_fps.push_back(sw.fps);
    std::sort(session_fps.begin(), session_fps.end());
    const float median = sorted_at(session_fps, 0.5);
    const bool slow = fps < 30.0 || (session_fps.size() >= 4 && fps < 0.7 * median);
    if (slow && g_slow_logged < kPerfSlowMaxLines &&
        (g_slow_logged == 0 || seconds_between(g_last_slow, now) >= kPerfSlowMinSeconds)) {
        g_slow_logged++;
        g_last_slow = now;
        _MESSAGE("FO4RemixPlugin: [PerfSlow] %.1f fps against the session median %.1f (%u of at most %u) in %s: worst "
                 "frame %.1f ms | frames outside the game inside the window %u | game thread %s",
                 fps, median, g_slow_logged, kPerfSlowMaxLines, place.c_str(), sorted.back(), w.frames_out_of_game,
                 profile.detail.c_str());
    }

    SessionWindow record = {};
    record.fps = static_cast<float>(fps);
    record.verdict = verdict;
    local_time(record.time);
    strncpy_s(record.place, place.c_str(), _TRUNCATE);
    if (g_session.size() < 100000) g_session.push_back(record);
    if (seconds_between(g_last_summary, now) >= kPerfSummarySeconds) log_perf_summary("so far");
}

// Called at each Present with the frame that just ended.
void perf_frame(double frame_ms, double hook_ms, double present_ms, const LARGE_INTEGER& now) {
    const bool game = in_game();
    const bool counted = game && frame_ms <= kPerfGapMs;
    Sampler::FrameDone(counted);
    if (game && Sampler::Follow()) {
        g_thread_cpu_last = 0;  // the other thread's
        CrashLog::NoteRenderThread();
        _MESSAGE("FO4RemixPlugin: [Session] frames in game come from thread %lu", GetCurrentThreadId());
    }
    Sampler::SetActive(game);
    // The thread's CPU time is read at every Present, so a counted frame's
    // share is the difference across it.
    const uint64_t cpu = thread_cpu_100ns();
    const bool cpu_known = cpu && g_thread_cpu_last && cpu >= g_thread_cpu_last;
    const uint64_t cpu_frame = cpu_known ? cpu - g_thread_cpu_last : 0;
    g_thread_cpu_last = cpu;

    if (!game) {
        g_perf.frames_out_of_game++;
        return;
    }
    if (frame_ms > kPerfGapMs) {
        g_perf.hitches++;
        return;
    }
    PerfWindow& w = g_perf;
    w.thread_cpu += cpu_frame;
    if (!cpu_known) w.thread_cpu_ok = false;
    if (w.frame_ms.size() < 65536) w.frame_ms.push_back(static_cast<float>(frame_ms));
    w.frame_ms_sum += frame_ms;
    w.hook_ms += hook_ms;
    w.present_ms += present_ms;
    if (w.frame_ms_sum < kPerfWindowMs) return;
    if (w.frame_ms.size() >= 30) end_perf_window(now);
    start_perf_window();
}

}  // namespace

void OnLoad(uint32_t f4se_version) {
    g_f4se_version = f4se_version;
    char dll[MAX_PATH] = {};
    HMODULE self = nullptr;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(&OnLoad), &self))
        GetModuleFileNameA(self, dll, MAX_PATH);
    _MESSAGE("FO4RemixPlugin: [Session] %s release %s, commit %s | FO4RemixPlugin.dll %s", FO4RTX_PRODUCT_NAME,
             FO4RTX_RELEASE, FO4RTX_COMMIT, dll[0] ? dll : "(path unknown)");
    _MESSAGE("FO4RemixPlugin: [Session] Fallout4.exe %s | addresses: %s | F4SE %u.%u.%u", GameAddr::GameVersionText(),
             GameAddr::AddressSourceText(), (f4se_version >> 24) & 0xFF, (f4se_version >> 16) & 0xFF,
             (f4se_version >> 4) & 0xFFF);
}

void OnPresent(double frame_ms, double hook_ms, double present_ms) {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);

    if (!g_started) {
        g_started = true;
        QueryPerformanceFrequency(&g_freq);
        g_last_status = g_last_summary = now;
        Sampler::Start();
        g_thread_cpu_last = thread_cpu_100ns();
        start_perf_window();
        CrashLog::NoteRenderThread();
        if (const HANDLE t = CreateThread(nullptr, 0, startup_report_thread, nullptr, 0, nullptr)) CloseHandle(t);
        return;
    }

    g_frames++;
    g_frame_ms_sum += frame_ms;
    g_frame_ms_worst = (std::max)(g_frame_ms_worst, frame_ms);
    perf_frame(frame_ms, hook_ms, present_ms, now);

    const double since_status = seconds_between(g_last_status, now);
    if (since_status >= kStatusSeconds) {
        status_line(since_status);
        g_last_status = now;
        g_frames = 0;
        g_frame_ms_sum = 0.0;
        g_frame_ms_worst = 0.0;
    }
}

void OnExit() {
    Sampler::Stop();
    if (g_started) log_perf_summary("at exit");
}

}  // namespace SessionLog
}  // namespace Report
