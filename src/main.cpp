#include "f4se_common/f4se_version.h"
#include "f4se/PluginAPI.h"

#include "config.h"
#include "crash_diag.h"
#include "draw_capture.h"
#include "game_addresses.h"
#include "game_addresses_versions.h"  // FO4_GAME_VERSIONS (compatibleVersions)
#include "game_side_patches.h"
#include "long_mod_lists.h"
#include "heightmaps.h"
#include "hook_chain_probe.h"
#include "interface3d_capture.h"
#include "menu_screen_projector.h"
#include "screen_menu_capture.h"
#include "loading_fade.h"
#include "loading_menu_watch.h"
#ifdef FO4RTX_TEST_DRIVER
#include "test_driver.h"
#endif
#include "present_hook.h"
#include "raster_suppress.h"
#include "remix_api.h"
#include "remix_renderer.h"
#include "semantic_capture.h"
#include "weather_bridge.h"
#include "game_lut.h"
#include "lens_flares.h"
#include "report/fault_report.h"
#include "report/report.h"
#include "world_reset.h"

#include <cstring>
#include <atomic>
#include <exception>  // std::set_terminate (uncaught-exception breadcrumb)

static PluginHandle g_pluginHandle = kPluginHandle_Invalid;
static F4SEMessagingInterface* g_messaging = nullptr;

static bool g_hookInstalled = false;

// Signals that game forms are loaded and ready for scene extraction.
// Set by the F4SE GameDataReady message; read by present_hook.cpp.
std::atomic<bool> g_gameDataReady { false };

void TryInstallHook() {
    if (g_hookInstalled) return;
    _MESSAGE("FO4RemixPlugin: Attempting to install Present hook...");
    if (PresentHook::Install()) {
        _MESSAGE("FO4RemixPlugin: Present hook installed successfully");
        g_hookInstalled = true;
    } else {
        _MESSAGE("FO4RemixPlugin: ERROR - Failed to install Present hook");
    }
}

void OnF4SEMessage(F4SEMessagingInterface::Message* msg) {
    _MESSAGE("FO4RemixPlugin: Received F4SE message type=%d, dataLen=%d", msg->type, msg->dataLen);

    switch (msg->type) {
    case F4SEMessagingInterface::kMessage_GameDataReady:
        // data IS the readiness flag: F4SE dispatches (void*)isReady, false
        // BEFORE the form DB loads and true when it finishes
        // (Hooks_GameData.cpp). Treating the first (false) dispatch as
        // ready opened the extraction gate while LookupFormByID still
        // returned null -- exactly the mid-load window the gate exists for.
        // A false re-dispatch (data rebuild) closes the gate again.
        _MESSAGE("FO4RemixPlugin: GameDataReady (data=%p)", msg->data);
        LongModLists::Report();
        g_gameDataReady = (msg->data != nullptr);
        TryInstallHook();
        if (msg->data) LoadingMenuWatch::TryInstall();
        break;
    case F4SEMessagingInterface::kMessage_GameLoaded:
        _MESSAGE("FO4RemixPlugin: GameLoaded");
        TryInstallHook();
        LoadingMenuWatch::TryInstall();
        LoadingFade::TryInstall();
#ifdef FO4RTX_TEST_DRIVER
        TestDriver::Start();
#endif
        break;
    case F4SEMessagingInterface::kMessage_InputLoaded:
        _MESSAGE("FO4RemixPlugin: InputLoaded");
        TryInstallHook();
        LoadingMenuWatch::TryInstall();
        break;
    case F4SEMessagingInterface::kMessage_PreLoadGame:
        _MESSAGE("FO4RemixPlugin: PreLoadGame - resetting extraction state");
        // PostLoadGame lifts the gate.
        WorldReset::Run(/*gateResolves=*/true);
        break;
    case F4SEMessagingInterface::kMessage_NewGame:
        // New Game is a world swap too, but F4SE dispatches it INSTEAD of
        // PreLoadGame/PostLoadGame (LoadGame_Hook never runs), so without
        // this case the entire reset wave was skipped: stale captured pool
        // offsets served across the swap were exactly run-3's progressive
        // geometry corruption. Same wave as PreLoadGame EXCEPT the resolve
        // gate: nothing would ever lift it (PostLoadGame doesn't fire for
        // New Game) and a stuck gate blanks extraction for the ~60s
        // failsafe window.
        _MESSAGE("FO4RemixPlugin: NewGame - resetting extraction state");
        WorldReset::Run(/*gateResolves=*/false);
        WeatherBridge::SignalWorldChange("new game");
        LoadingMenuWatch::NotifyNewGame();
        break;
    case F4SEMessagingInterface::kMessage_PostLoadGame:
        // data is a bool: true = load succeeded, false = load failed/aborted.
        // Lift the gate either way -- whatever world is now active is stable.
        _MESSAGE("FO4RemixPlugin: PostLoadGame (success=%d) - resuming resolves",
                 msg->data ? 1 : 0);
        WorldReset::EndLoad();
        WeatherBridge::SignalWorldChange("save loaded");
        break;
    }
}

extern "C" {

__declspec(dllexport) F4SEPluginVersionData F4SEPlugin_Version = {
    F4SEPluginVersionData::kVersion,

    1,                          // plugin version
    "FO4RemixPlugin",           // plugin name
    "FO4Remix",                 // author

    // Address-independent by signatures (2026-10-14): no hook, call or
    // read uses an address that GameAddr::Init() has not resolved and
    // checked for the running exe (game_addresses.h: a built-in table per
    // version, an address file from tools/add_game_version.py, or byte
    // signatures; the F4SE SDK's own hardcoded 1.11.191 addresses are not
    // linked). The flag lets F4SE (0.7.7 for 1.11.191, 0.7.9 for 1.11.240,
    // and later ones) load the DLL on a game patch it was not built for,
    // so an address file can add that patch without a rebuild; Init()
    // then turns off whatever fails its check, and F4SEPlugin_Load returns
    // false if Core does. Not the Address Library flag: that one makes
    // F4SE require the library's bin, which the plugin does not read.
    // compatibleVersions lists the versions with a built-in table (what
    // F4SE matches against for a plugin without independence flags).
    F4SEPluginVersionData::kAddressIndependence_Signatures,
    F4SEPluginVersionData::kStructureIndependence_1_11_137Layout,
    {
        RUNTIME_VERSION_1_11_191,
#define FO4_COMPATIBLE_VERSION(tag, packed, text, from) packed,
        FO4_GAME_VERSIONS(FO4_COMPATIBLE_VERSION)
#undef FO4_COMPATIBLE_VERSION
        0
    },

    0,  // minimum F4SE version
    0, 0, {}  // reserved
};

// F4SE 0.6.x (the pre-Next-Gen runtimes, e.g. 1.10.163 = GOG GOTY) ignores
// F4SEPlugin_Version and loads a plugin only through this query; 0.7.x never
// calls it. No version check here: F4SEPlugin_Load's GameAddr::Init()
// decides for every runtime, as it does under 0.7.x.
__declspec(dllexport) bool F4SEPlugin_Query(const F4SEInterface* f4se, PluginInfo* info) {
    info->infoVersion = PluginInfo::kInfoVersion;
    info->name        = "FO4RemixPlugin";
    info->version     = 1;
    return !f4se->isEditor;
}

__declspec(dllexport) bool F4SEPlugin_Load(const F4SEInterface* f4se) {
    g_pluginHandle = f4se->GetPluginHandle();

    // Before the first log line: the session report moves the previous
    // session's FO4RemixPlugin.log aside before _MESSAGE reopens (truncates) it.
    Report::Stage();

    _MESSAGE("FO4RemixPlugin: Loading (F4SE v%d, runtime v%08X)",
             f4se->f4seVersion, f4se->runtimeVersion);

    LoadConfig();

    // Every game address the plugin uses, from one table (game_addresses.h),
    // resolved for the running Fallout4.exe version and checked before
    // anything below can read or hook one. A Core entry failing (or an
    // unknown version with no address file and no signature match) means
    // the plugin cannot run: nothing is installed yet.
    if (!GameAddr::Init(f4se->runtimeVersion)) {
        _MESSAGE("FO4RemixPlugin: ERROR - core game addresses unusable on this executable; "
                 "plugin disabled (see [AddrCheck] above). Not loading.");
        Report::FaultReport::CoreAddressesFailed(GameAddr::GameVersionText());
        Report::Abandon();
        return false;
    }

    // Interface checks FIRST: returning false makes F4SE FreeLibrary this
    // DLL (PluginManager.cpp), so every process-global install below --
    // set_terminate, the vectored handler, the MinHook exit detours, the
    // engine hooks -- would be left pointing into unmapped memory, and the
    // next exception dispatch or process exit would jump into freed pages.
    // Nothing irreversible may precede this block.
    g_messaging = static_cast<F4SEMessagingInterface*>(
        f4se->QueryInterface(kInterface_Messaging));
    if (!g_messaging) {
        _MESSAGE("FO4RemixPlugin: ERROR - Could not get messaging interface");
        Report::Abandon();
        return false;
    }

    // The lens flare sprites must be on disk before the renderer loads its effects.
    LensFlares::WriteTextures();
    // And the game's colour tables, for the fo4_imagespace effect.
    GameLut::WriteTextures();

    // Uncaught-C++-exception breadcrumb (2026-07-12). WER events from the
    // 0xc0000409 fast-fail class resolve to abort() in THIS module's static
    // CRT (linker map): some thread's uncaught exception reached
    // std::terminate, and the default handler dies without saying which
    // thread or what it was unwinding. abort() runs through this module's
    // CRT precisely because the throw traversed our EH frames, so OUR
    // set_terminate handler is the one invoked: log the thread, write an
    // all-thread-stacks dump, then die as before.
    std::set_terminate([]() {
        _MESSAGE("FO4RemixPlugin: [Terminate] uncaught C++ exception on "
                 "thread %lu -- writing diagnostic dump", GetCurrentThreadId());
        RemixRenderer::WriteDiagDump("terminate");
        std::abort();
    });

    // Breadcrumbs for the deaths that leave NOTHING (no WER, no terminate,
    // log just stops): stack overflow / heap corruption via a vectored
    // handler, and deliberate ExitProcess/TerminateProcess calls with the
    // caller identified. See crash_diag.h for the full ladder.
    CrashDiag::Install();

    // The tester reporting kit (src/report/report.h): build and environment
    // lines, install problems, the crash log's hook, the session report's
    // archive / heartbeat / hang threads and FO4RTX-Reporter.exe.
    Report::Start(f4se->f4seVersion);

    // [Diagnostics] HookChainTest: the test detour goes in before any engine
    // hook (hook_chain_probe.h). Off by default.
    HookChainProbe::BeforeHooks();

    // [Performance] SkipMissingIniFiles, MaxOpenFiles.
    LongModLists::Install();

    // [Displacement]: the height map loader indexes the BA2 archives on its
    // own thread, so the index is ready before the first cell resolves.
    if (g_config.heightmapsEnabled) HeightMaps::Start();

    // Phase 1A: install BSLightingShaderProperty event-capture hook if
    // [SemanticCapture] Enabled=1. No-op when disabled (default).
    // Builds DrawableMap with TTL eviction; no Remix submission yet.
    SemanticCapture::Install();

    // [GameSide] engine render-pass skips: hooks verified against the
    // running version's prologues and installed always; the ini keys gate
    // them live.
    GameSidePatches::Install();

    // [Overlay] Interface3DCapture: the Power Armor HUD's main-screen pass
    // (verified prologue, installed always; the ini keys gate it live).
    Interface3DCapture::Install();

    // [Overlay] MenuScreenProjector: the Interface3D screen-shape tag (verified
    // prologue, game 1.10.163, 1.10.984, 1.11.191 and 1.11.240 only).
    MenuScreenProjector::Install();

    // [Overlay] ScreenSpaceMenuCapture: the UI's screen-space menu pass (the
    // mouse cursor; verified prologue, installed always; the ini key gates it
    // live).
    ScreenMenuCapture::Install();

    // [Performance] RasterSuppressFailSafe: the Scaleform HAL scene scope,
    // the detection-free UI signal (verified prologues, installed always).
    RasterSuppress::InstallScaleformHooks();

    g_messaging->RegisterListener(g_pluginHandle, "F4SE", OnF4SEMessage);
    _MESSAGE("FO4RemixPlugin: Registered for F4SE messages");
    return true;
}

} // extern "C"
