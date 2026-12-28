#include "loading_menu_watch.h"

#include "f4se_common/Relocation.h"
#include "f4se/GameEvents.h"

#include "config.h"
#include "game_addresses.h"
#include "game_setting_overrides.h"
#include "weather_bridge.h"
#include "world_reset.h"

#include <atomic>
#include <vector>
#include <string>
#include <mutex>
#include <algorithm>
#include <cstddef>
#include <cstring>
#include <intrin.h>

// SimpleLock from F4SE's GameTypes.cpp, which does not compile here (its
// Interlocked calls take SInt32*, which is int, not long, under our
// f4se_compat.h typedefs). BSTEventDispatcher::AddEventSink needs it.
void SimpleLock::Lock(UInt32 pauseAttempts) {
    const SInt32 myThreadID = (SInt32)GetCurrentThreadId();
    volatile long* count = reinterpret_cast<volatile long*>(&lockCount);

    _mm_lfence();
    if (threadID == myThreadID) {
        _InterlockedIncrement(count);
        return;
    }
    UInt32 attempts = 0;
    if (_InterlockedCompareExchange(count, 1, 0)) {
        do {
            ++attempts;
            _mm_pause();
            if (attempts >= pauseAttempts) {
                UInt32 spinCount = 0;
                while (_InterlockedCompareExchange(count, 1, 0))
                    Sleep(++spinCount < kFastSpinThreshold ? 1 : 0);
                break;
            }
        } while (_InterlockedCompareExchange(count, 1, 0));
        _mm_lfence();
    }
    threadID = myThreadID;
    _mm_sfence();
}

void SimpleLock::Release(void) {
    const SInt32 myThreadID = (SInt32)GetCurrentThreadId();
    volatile long* count = reinterpret_cast<volatile long*>(&lockCount);

    _mm_lfence();
    if (threadID != myThreadID) return;
    if (lockCount == 1) {
        threadID = 0;
        _mm_mfence();
        _InterlockedCompareExchange(count, 0, 1);
    } else {
        _InterlockedDecrement(count);
    }
}

namespace {

// The head of F4SE 0.7.7's UI (GameMenus.h). That header drags in
// Scaleform headers that clash with ours, so only the part we touch.
struct UIHead {
    void*                                  vtbl;                      // 00
    UInt64                                 unk08;                     // 08
    UInt64                                 unk10;                     // 10
    BSTEventDispatcher<MenuOpenCloseEvent> menuOpenCloseEventSource;  // 18
};
static_assert(offsetof(UIHead, menuOpenCloseEventSource) == 0x18, "UI layout");

// Same address as F4SE 0.7.7's g_ui (GameMenus.cpp, runtime 1.11.191).
const GameAddr::Global<UIHead*> s_ui(GameAddr::UISingleton);

std::atomic<bool>     s_pipboyOpen{false};
std::atomic<bool>     s_looksOpen{false};
// Every open menu by name, for IsMenuOpen (test driver waits). Small and
// rarely changed: a mutex-guarded list.
std::mutex               s_openMx;
std::vector<std::string> s_open;
std::atomic<bool>     s_binkOpen{false};
std::atomic<bool>     s_cursorOpen{false};
std::atomic<bool>     s_consoleOpen{false};
std::atomic<unsigned> s_cursorEpisode{0};
std::atomic<unsigned> s_menuEventLogs{0};
std::atomic<bool>     s_worldActive{false};
std::atomic<bool>     s_loadingOpen{false};
// Set by F4SE's NewGame message, consumed by the MainMenu close that follows.
std::atomic<bool>     s_newGamePending{false};
// The boot MainMenu opens before this sink registers, so it starts open.
std::atomic<bool>     s_mainMenuOpen{true};
std::atomic<bool>     s_pauseMenuOpen{false};
std::atomic<bool>     s_faderOpen{false};
std::atomic<unsigned> s_faderCloses{0};
std::atomic<bool>     s_scopeOpen{false};

class LoadingMenuSink : public BSTEventSink<MenuOpenCloseEvent> {
public:
    EventResult ReceiveEvent(MenuOpenCloseEvent* evn, void*) override {
        if (!evn) return kEvent_Continue;
        const char* name = evn->menuName.c_str();
        if (!name) return kEvent_Continue;
        // [Menu] open/close log (2026-09-26 UI bugs): which menus were up
        // around a UI capture problem. First 300 events, then every 50th.
        const unsigned n = s_menuEventLogs.fetch_add(1, std::memory_order_relaxed);
        if (n < 300 || n % 50 == 0) {
            _MESSAGE("FO4RemixPlugin: [Menu] %s %s", evn->isOpen ? "open " : "close", name);
        }
        {
            std::lock_guard<std::mutex> lk(s_openMx);
            auto it = std::find(s_open.begin(), s_open.end(), name);
            if (evn->isOpen && it == s_open.end()) s_open.emplace_back(name);
            if (!evn->isOpen && it != s_open.end()) s_open.erase(it);
        }
        const bool isPipboy = std::strcmp(name, "PipboyMenu") == 0;
        const bool isCursor = std::strcmp(name, "CursorMenu") == 0;
        if (isPipboy) s_pipboyOpen.store(evn->isOpen, std::memory_order_relaxed);
        if (std::strcmp(name, "LooksMenu") == 0) s_looksOpen.store(evn->isOpen, std::memory_order_relaxed);
        if (std::strcmp(name, "PlayBinkMenu") == 0) s_binkOpen.store(evn->isOpen, std::memory_order_relaxed);
        if (isCursor) s_cursorOpen.store(evn->isOpen, std::memory_order_relaxed);
        if (std::strcmp(name, "Console") == 0) {
            s_consoleOpen.store(evn->isOpen, std::memory_order_relaxed);
        }
        if ((isPipboy || isCursor) && evn->isOpen) {
            s_cursorEpisode.fetch_add(1, std::memory_order_relaxed);
        }
        // Quitting to the main menu ends the world. (The boot MainMenu opens
        // before this sink registers; s_worldActive starts false for it.)
        if (std::strcmp(name, "MainMenu") == 0) {
            s_mainMenuOpen.store(evn->isOpen, std::memory_order_relaxed);
        }
        // The pause and main menus show and save the game's settings: the
        // in-memory setting overrides come out first.
        if (std::strcmp(name, "PauseMenu") == 0) {
            s_pauseMenuOpen.store(evn->isOpen, std::memory_order_relaxed);
        }
        if (std::strcmp(name, "FaderMenu") == 0) {
            s_faderOpen.store(evn->isOpen, std::memory_order_relaxed);
            if (!evn->isOpen) s_faderCloses.fetch_add(1, std::memory_order_relaxed);
        }
        if (std::strcmp(name, "ScopeMenu") == 0) s_scopeOpen.store(evn->isOpen, std::memory_order_relaxed);
        if (std::strcmp(name, "PauseMenu") == 0 || std::strcmp(name, "MainMenu") == 0) {
            GameSettingOverrides::OnSettingsMenu(evn->isOpen);
        }
        if (std::strcmp(name, "MainMenu") == 0 && evn->isOpen) {
            s_worldActive.store(false, std::memory_order_relaxed);
            s_newGamePending.store(false, std::memory_order_relaxed);
        }
        // New Game (2026-12-02): it never opens a LoadingMenu. The world
        // starts when the MainMenu closes after F4SE's NewGame message; until
        // this, WorldActive stayed false through the whole prologue and
        // Vault 111, the raster gate never latched, and every frame without
        // a scene mesh showed the game's own raster frame.
        if (std::strcmp(name, "MainMenu") == 0 && !evn->isOpen &&
            s_newGamePending.exchange(false, std::memory_order_relaxed) &&
            !s_loadingOpen.load(std::memory_order_relaxed)) {
            _MESSAGE("FO4RemixPlugin: [Menu] New Game: world active (no loading screen)");
            s_worldActive.store(true, std::memory_order_relaxed);
        }
        if (std::strcmp(name, "LoadingMenu") != 0) return kEvent_Continue;

        // Every save load, door and fast travel ends with LoadingMenu closing.
        s_worldActive.store(!evn->isOpen, std::memory_order_relaxed);
        s_loadingOpen.store(evn->isOpen, std::memory_order_relaxed);
        if (evn->isOpen) {
            if (g_config.resetOnLoadingMenu) {
                _MESSAGE("FO4RemixPlugin: LoadingMenu opened - resetting extraction state");
                WorldReset::Run(/*gateResolves=*/true);
            } else {
                _MESSAGE("FO4RemixPlugin: LoadingMenu opened (ResetOnLoadingMenu=0, no reset)");
            }
        } else {
            // Lift the gate unconditionally: a save load raises it through
            // PreLoadGame too, and PostLoadGame lifts it again harmlessly.
            _MESSAGE("FO4RemixPlugin: LoadingMenu closed - resuming resolves");
            WorldReset::EndLoad();
            WeatherBridge::SignalWorldChange("loading screen ended");
        }
        return kEvent_Continue;
    }
};

LoadingMenuSink s_sink;
bool s_installed = false;

} // namespace

bool LoadingMenuWatch::PipboyOpen()  { return s_pipboyOpen.load(std::memory_order_relaxed); }
bool LoadingMenuWatch::IsMenuOpen(const char* name) {
    std::lock_guard<std::mutex> lk(s_openMx);
    return std::find(s_open.begin(), s_open.end(), name) != s_open.end();
}
bool LoadingMenuWatch::LooksMenuOpen() { return s_looksOpen.load(std::memory_order_relaxed); }
bool LoadingMenuWatch::VideoOpen() { return s_binkOpen.load(std::memory_order_relaxed); }
bool LoadingMenuWatch::GameFrameMenuOpen() { return VideoOpen(); }
bool LoadingMenuWatch::CursorOpen()  { return s_cursorOpen.load(std::memory_order_relaxed); }
bool LoadingMenuWatch::ConsoleOpen() { return s_consoleOpen.load(std::memory_order_relaxed); }
bool LoadingMenuWatch::WorldActive() { return s_worldActive.load(std::memory_order_relaxed); }
bool LoadingMenuWatch::LoadingOpen() { return s_loadingOpen.load(std::memory_order_relaxed); }
bool LoadingMenuWatch::MainMenuOpen() { return s_mainMenuOpen.load(std::memory_order_relaxed); }
bool LoadingMenuWatch::PauseMenuOpen() { return s_pauseMenuOpen.load(std::memory_order_relaxed); }
bool LoadingMenuWatch::FaderOpen() { return s_faderOpen.load(std::memory_order_relaxed); }
unsigned LoadingMenuWatch::FaderCloses() { return s_faderCloses.load(std::memory_order_relaxed); }
bool LoadingMenuWatch::ScopeOpen() { return s_scopeOpen.load(std::memory_order_relaxed); }

namespace {
// F4SE 0.7.7 GameMenus.h: UI::numPauseGame (isInMenuMode), the count of open
// menus that pause the game.
constexpr uintptr_t kUiNumPauseGame = 0x1E0;

bool ReadPauseCountGuarded(uintptr_t ui, uint32_t* out) {
    __try {
        *out = *reinterpret_cast<const uint32_t*>(ui + kUiNumPauseGame);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
}  // namespace

bool LoadingMenuWatch::GamePaused() {
    UIHead** uiPP = s_ui.GetPtr();
    if (!uiPP || !*uiPP) return false;
    uint32_t count = 0;
    // A count past a few dozen is not a pause count (layout drift).
    return ReadPauseCountGuarded(reinterpret_cast<uintptr_t>(*uiPP), &count) && count > 0 && count < 64;
}
bool LoadingMenuWatch::Installed()   { return s_installed; }
void LoadingMenuWatch::NotifyNewGame() {
    s_newGamePending.store(true, std::memory_order_relaxed);
    // The sink may register after the boot MainMenu has already closed.
    if (s_installed && !s_mainMenuOpen.load(std::memory_order_relaxed) &&
        !s_loadingOpen.load(std::memory_order_relaxed)) {
        s_newGamePending.store(false, std::memory_order_relaxed);
        s_worldActive.store(true, std::memory_order_relaxed);
    }
}
unsigned LoadingMenuWatch::CursorMenuEpisode() {
    return s_cursorEpisode.load(std::memory_order_relaxed);
}

bool LoadingMenuWatch::TryInstall() {
    if (s_installed) return true;
    UIHead** uiPP = s_ui.GetPtr();
    if (!uiPP) return false;  // Menus entry off (logged by [AddrCheck])
    UIHead* ui = *uiPP;
    if (!ui) {
        _MESSAGE("FO4RemixPlugin: LoadingMenuWatch - UI singleton not ready yet");
        return false;
    }
    // AddEventSink returns false both for a duplicate and for a dispatcher
    // whose sink array is not allocated yet; only the first retries.
    ui->menuOpenCloseEventSource.AddEventSink(&s_sink);
    for (UInt32 i = 0; i < ui->menuOpenCloseEventSource.eventSinks.count; i++) {
        if (ui->menuOpenCloseEventSource.eventSinks.entries[i] == &s_sink) {
            s_installed = true;
            break;
        }
    }
    _MESSAGE("FO4RemixPlugin: LoadingMenuWatch - %s",
             s_installed ? "menu sink registered" : "sink registration failed, will retry");
    return s_installed;
}
