// FO4RTXTestDriver.dll (2026-12-02): the test driver as its own F4SE plugin,
// for A/B runs without FO4RemixPlugin ("is this crash ours?"). Built only
// with -DFO4RTX_TEST_DRIVER=ON; installed into the game only for such runs.
// Inert unless FO4RTX_TEST_SCRIPT is set. See test_driver.h.
#include "test_driver.h"

#include "f4se_common/f4se_version.h"
#include "f4se/PluginAPI.h"
#include "game_addresses_versions.h"

extern "C" {

__declspec(dllexport) F4SEPluginVersionData F4SEPlugin_Version = {
    F4SEPluginVersionData::kVersion,
    1,
    "FO4RTXTestDriver",
    "FO4Remix",
    F4SEPluginVersionData::kAddressIndependence_Signatures,
    F4SEPluginVersionData::kStructureIndependence_1_11_137Layout,
    {
        RUNTIME_VERSION_1_11_191,
#define FO4_COMPATIBLE_VERSION(tag, packed, text, from) packed,
        FO4_GAME_VERSIONS(FO4_COMPATIBLE_VERSION)
#undef FO4_COMPATIBLE_VERSION
        0
    },
    0,
    0, 0, {}
};

__declspec(dllexport) bool F4SEPlugin_Query(const F4SEInterface* f4se, PluginInfo* info) {
    info->infoVersion = PluginInfo::kInfoVersion;
    info->name        = "FO4RTXTestDriver";
    info->version     = 1;
    return !f4se->isEditor;
}

__declspec(dllexport) bool F4SEPlugin_Load(const F4SEInterface* f4se) {
    if (f4se->isEditor) return false;
    TestDriver::Start();
    return true;
}

}
