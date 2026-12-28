#pragma once

#include <windows.h>

// Plugin settings as live controls in the Remix developer menu's "Host
// Settings" tab (runtime exports remixapi_*HostSetting*). Every exposed ini
// key is registered with its current value; a menu change updates g_config
// (settings that only apply at startup are written to the ini only) and is
// written back to FO4RemixPlugin.ini so it persists.
namespace HostSettings {
    // Register every setting. Call once the Remix DLL is initialized; a
    // runtime without the exports is logged and skipped.
    void Register(HMODULE remixDll);

    // Apply menu changes. Cheap when nothing changed (one call returning a
    // generation counter). Call once per frame from any single thread.
    void Poll();

#ifdef FO4RTX_TEST_DRIVER
    // Changes one setting as the menu would, including the ini. Section "action" presses a button of the menu
    // (its key, e.g. FO4.Action.ReresolveMaterials). False when there is no such setting.
    bool Change(const char* iniSection, const char* iniKey, double value);
#endif

    // Drop the registrations and forget the DLL (before it is unloaded).
    void Shutdown();

    // Statistics section ([Diagnostics] StatsPanel): set the text of one
    // read-only row (PluginStats::Row). Registered first, so the section sits
    // at the top of the tab. Re-registers the row only when the text changed.
    void SetStatRow(int row, const char* text);
}
