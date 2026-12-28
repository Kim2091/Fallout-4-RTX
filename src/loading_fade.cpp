#include "loading_fade.h"

#include "f4se_common/Relocation.h"
#include "f4se/GameEvents.h"
#include "f4se/PluginAPI.h"  // _MESSAGE

#include "config.h"
#include "loading_fade_math.h"
#include "loading_menu_watch.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace {

// The event the FaderMenu sends (1.11.240: built at 0x1410465C0, sent through
// 0x1410461B0 to the global event source's dispatcher, which calls each sink's
// slot 1 with it). The colour is linear 0..1 (black { 0, 0, 0 } or white
// { 1, 1, 1 }); `amount` is the movie's FadeValue. valid = false: the menu's
// shader fade ended (its value was reset).
struct FaderMenuDisplayState {
    float color[3];
    float amount;
    bool  valid;
};

// What the sink last received (written on the UI thread, read on the render
// thread; relaxed atomics, a torn colour/amount pair is harmless).
std::atomic<float>    s_color[3] = { {0.0f}, {0.0f}, {0.0f} };
std::atomic<float>    s_amount{0.0f};
std::atomic<bool>     s_valid{false};
std::atomic<unsigned> s_events{0};
std::atomic<float>    s_maxAmount{0.0f};  // per FaderMenu episode, reset by Step

class FadeSink : public BSTEventSink<FaderMenuDisplayState> {
public:
    EventResult ReceiveEvent(FaderMenuDisplayState* evn, void*) override {
        if (!evn) return kEvent_Continue;
        if (evn->valid) {
            for (int k = 0; k < 3; ++k) s_color[k].store(evn->color[k], std::memory_order_relaxed);
            s_amount.store(evn->amount, std::memory_order_relaxed);
            if (evn->amount > s_maxAmount.load(std::memory_order_relaxed)) {
                s_maxAmount.store(evn->amount, std::memory_order_relaxed);
            }
        }
        s_valid.store(evn->valid, std::memory_order_relaxed);
        s_events.fetch_add(1, std::memory_order_relaxed);
        return kEvent_Continue;
    }
};

FadeSink s_sink;
std::atomic<bool> s_installed{false};
int      s_attempts = 0;
uint64_t s_lastAttemptMs = 0;
bool     s_givenUp = false;

// BSTGlobalEvent::EventSource<FaderMenuDisplayState>: vtable at +0, the
// dispatcher at +0x10 (F4SE GameEvents.h layout; 1.11.240's constructor at
// 0x1410461CD fills exactly these fields).
constexpr char kSourceType[] = ".?AV?$EventSource@VFaderMenuDisplayState@@@BSTGlobalEvent@@";
constexpr uintptr_t kDispatcherOffset = 0x10;

struct Section {
    uintptr_t start = 0;
    size_t    raw = 0;      // initialized bytes
    size_t    virt = 0;     // mapped bytes (the rest is zero-filled)
};

bool FindSection(uintptr_t base, const char* name, Section* out) {
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        if (std::strncmp(reinterpret_cast<const char*>(sec[i].Name), name, 8) == 0) {
            out->start = base + sec[i].VirtualAddress;
            out->virt = sec[i].Misc.VirtualSize;
            out->raw = sec[i].SizeOfRawData < out->virt ? sec[i].SizeOfRawData : out->virt;
            return true;
        }
    }
    return false;
}

// Result codes of the scan, for the log.
enum class Scan { Found, NoSections, NoTypeName, NoLocator, NoVtable, NotCreated, Ambiguous, Fault };

const char* ScanText(Scan s) {
    switch (s) {
    case Scan::Found:      return "found";
    case Scan::NoSections: return "no .data/.rdata section";
    case Scan::NoTypeName: return "type name not in the game";
    case Scan::NoLocator:  return "no RTTI locator for the type";
    case Scan::NoVtable:   return "no vtable for the type";
    case Scan::NotCreated: return "the game has not created it yet";
    case Scan::Ambiguous:  return "more than one candidate";
    case Scan::Fault:      return "memory fault while scanning";
    }
    return "?";
}

// The event source object, found through its RTTI: type name (in .data) ->
// complete object locator (.rdata, signature 1, its own RVA) -> vtable (the
// .rdata slot after the locator pointer) -> the one object in .data whose
// first field is that vtable (the source lives in a static buffer).
Scan FindSourceGuarded(uintptr_t base, uintptr_t* outSource, uintptr_t* outVtable) {
    __try {
        Section data, rdata;
        if (!FindSection(base, ".data", &data) || !FindSection(base, ".rdata", &rdata)) return Scan::NoSections;

        const size_t nameLen = sizeof(kSourceType);  // with the terminating zero
        uintptr_t nameAt = 0;
        const char* d = reinterpret_cast<const char*>(data.start);
        for (size_t i = 0x10; i + nameLen <= data.raw; ++i) {
            if (d[i] == '.' && std::memcmp(d + i, kSourceType, nameLen) == 0) {
                if (nameAt) return Scan::Ambiguous;
                nameAt = data.start + i;
            }
        }
        if (!nameAt) return Scan::NoTypeName;
        const uint32_t tdRva = (uint32_t)(nameAt - 0x10 - base);

        uintptr_t col = 0;
        for (size_t i = 0; i + 24 <= rdata.raw; i += 4) {
            const uint32_t* c = reinterpret_cast<const uint32_t*>(rdata.start + i);
            if (c[0] != 1 || c[3] != tdRva || c[1] != 0) continue;
            if (c[5] != (uint32_t)(rdata.start + i - base)) continue;
            if (col) return Scan::Ambiguous;
            col = rdata.start + i;
        }
        if (!col) return Scan::NoLocator;

        uintptr_t vtable = 0;
        for (size_t i = 0; i + 16 <= rdata.raw; i += 8) {
            if (*reinterpret_cast<const uintptr_t*>(rdata.start + i) != col) continue;
            if (vtable) return Scan::Ambiguous;
            vtable = rdata.start + i + 8;
        }
        if (!vtable) return Scan::NoVtable;
        *outVtable = vtable;

        uintptr_t source = 0;
        for (size_t i = 0; i + 8 <= data.virt; i += 8) {
            if (*reinterpret_cast<const uintptr_t*>(data.start + i) != vtable) continue;
            if (source) return Scan::Ambiguous;
            source = data.start + i;
        }
        if (!source) return Scan::NotCreated;
        *outSource = source;
        return Scan::Found;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return Scan::Fault;
    }
}

// The dispatcher looks like one: sink count within its capacity, both small.
bool DispatcherSaneGuarded(uintptr_t dispatcher, uint32_t* sinks) {
    __try {
        const auto* disp = reinterpret_cast<const BSTEventDispatcher<FaderMenuDisplayState>*>(dispatcher);
        *sinks = disp->eventSinks.count;
        return disp->eventSinks.count <= disp->eventSinks.capacity && disp->eventSinks.capacity < 4096 &&
               (disp->eventSinks.count == 0 || disp->eventSinks.entries != nullptr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool AddSinkGuarded(uintptr_t dispatcher) {
    __try {
        auto* disp = reinterpret_cast<BSTEventDispatcher<FaderMenuDisplayState>*>(dispatcher);
        disp->AddEventSink(&s_sink);
        for (UInt32 i = 0; i < disp->eventSinks.count; ++i) {
            if (disp->eventSinks.entries[i] == &s_sink) return true;
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

uint64_t NowMs() {
    return (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Per-frame state (render thread).
LoadingFadeMath::OwnFade s_own;
uint64_t s_lastStepMs = 0;
unsigned s_lastCloses = 0;      // LoadingMenuWatch::FaderCloses() last seen
unsigned s_eventsAtClose = 0;   // s_events at the last FaderMenu close
float    s_episodeOwnMax = 0.0f;
int      s_episodeLogs = 0;
bool     s_loggedApply = false;

}  // namespace

bool LoadingFade::TryInstall() {
    if (s_installed.load(std::memory_order_relaxed)) return true;
    if (s_givenUp) return false;
    s_lastAttemptMs = NowMs();
    ++s_attempts;
    const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
    uintptr_t source = 0, vtable = 0;
    const Scan scan = base ? FindSourceGuarded(base, &source, &vtable) : Scan::NoSections;
    if (scan != Scan::Found) {
        // Only "not created yet" is worth another try (every 2 s from Step, for a minute); anything else is final.
        if (scan != Scan::NotCreated || s_attempts >= 30) s_givenUp = true;
        if (s_attempts == 1 || s_givenUp) {
            _MESSAGE("FO4RemixPlugin: [LoadFade] the game's fade event: %s (try %d)%s", ScanText(scan), s_attempts,
                     s_givenUp ? "; the plugin's own fade stands in" : "; trying again");
        }
        return false;
    }
    const uintptr_t dispatcher = source + kDispatcherOffset;
    uint32_t sinks = 0;
    if (!DispatcherSaneGuarded(dispatcher, &sinks)) {
        s_givenUp = true;
        _MESSAGE("FO4RemixPlugin: [LoadFade] the game's fade event source at RVA 0x%llX does not look like one; the "
                 "plugin's own fade stands in", (unsigned long long)(source - base));
        return false;
    }
    if (!AddSinkGuarded(dispatcher)) {
        s_givenUp = true;
        _MESSAGE("FO4RemixPlugin: [LoadFade] could not listen to the game's fade event; the plugin's own fade stands in");
        return false;
    }
    s_installed.store(true, std::memory_order_relaxed);
    _MESSAGE("FO4RemixPlugin: [LoadFade] following the game's fade (FaderMenuDisplayState source RVA 0x%llX, vtable "
             "RVA 0x%llX, %u other listener(s))", (unsigned long long)(source - base),
             (unsigned long long)(vtable - base), sinks);
    return true;
}

void LoadingFade::Step(float out[4]) {
    out[0] = out[1] = out[2] = 0.0f;
    out[3] = 0.0f;
    const uint64_t now = NowMs();
    const float dt = s_lastStepMs ? (float)(now - s_lastStepMs) * 0.001f : 0.0f;
    s_lastStepMs = now;

    const uint32_t mode = g_config.effectsLoadingFade;
    if (mode == 1 && !s_installed.load(std::memory_order_relaxed) && !s_givenUp && now - s_lastAttemptMs >= 2000) {
        TryInstall();
    }
    const bool followGame = mode == 1 && s_installed.load(std::memory_order_relaxed);

    LoadingFadeMath::OwnFadeInput in;
    in.faderOpen = LoadingMenuWatch::FaderOpen();
    in.scopeOpen = LoadingMenuWatch::ScopeOpen();
    in.loadingOpen = LoadingMenuWatch::LoadingOpen();
    // Stepped in every mode, so switching modes live starts from a settled state.
    const float own = s_own.Step(in, dt, g_config.effectsLoadingFadeSeconds);

    // One log line per FaderMenu close (capped): what the game sent since the last one and what was used. Keyed
    // on the close: the first load from the main menu closes a FaderMenu whose open event never came.
    s_episodeOwnMax = own > s_episodeOwnMax ? own : s_episodeOwnMax;
    const unsigned closes = LoadingMenuWatch::FaderCloses();
    const unsigned events = s_events.load(std::memory_order_relaxed);
    if (closes != s_lastCloses) {
        s_lastCloses = closes;
        if (s_episodeLogs < 60) {
            ++s_episodeLogs;
            _MESSAGE("FO4RemixPlugin: [LoadFade] fade ended: %u value(s) from the game (strongest %.2f, colour %.2f "
                     "%.2f %.2f), own fade reached %.2f; used: %s", events - s_eventsAtClose,
                     s_maxAmount.load(std::memory_order_relaxed), s_color[0].load(std::memory_order_relaxed),
                     s_color[1].load(std::memory_order_relaxed), s_color[2].load(std::memory_order_relaxed),
                     s_episodeOwnMax,
                     mode == 0 ? "none (LoadingFade=0)" : (followGame ? "the game's" : "the plugin's own"));
        }
        s_eventsAtClose = events;
        s_maxAmount.store(0.0f, std::memory_order_relaxed);
        s_episodeOwnMax = 0.0f;
    }

    if (mode == 0) return;
    // Following the game, the plugin's own fade still covers a load the game sent no fade values for (none since
    // the FaderMenu last closed): its fade in after the loading screen.
    const bool gameSent = events != s_eventsAtClose;
    if (followGame && (gameSent || !s_own.AroundLoad())) {
        // Only while the menu is open, or has sent values since it last closed (no open event at the first load):
        // its last value stays behind when it closes.
        if (!s_valid.load(std::memory_order_relaxed) || (!in.faderOpen && events == s_eventsAtClose)) return;
        for (int k = 0; k < 3; ++k) {
            // A non-finite game value passes the clamp below, so it counts as 0.
            const float c = s_color[k].load(std::memory_order_relaxed);
            out[k] = !std::isfinite(c) || c < 0.0f ? 0.0f : (c > 1.0f ? 1.0f : c);
        }
        const float a = s_amount.load(std::memory_order_relaxed);
        out[3] = !std::isfinite(a) || a < 0.0f ? 0.0f : (a > 1.0f ? 1.0f : a);
    } else {
        out[3] = own;  // black
    }
    if (out[3] > 0.0f && !s_loggedApply) {
        s_loggedApply = true;
        _MESSAGE("FO4RemixPlugin: [LoadFade] first fade on the picture: amount %.2f (%s)", out[3],
                 followGame && gameSent ? "the game's" : "the plugin's own");
    }
}
