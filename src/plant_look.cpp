#include "plant_look.h"

#include "f4se/PluginAPI.h"  // _MESSAGE

#include "config.h"
#include "plant_look_rules.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <fstream>
#include <iterator>
#include <string>

namespace {

uint32_t s_applied = PlantLookRules::kNoLook;

std::string ModFolder() {
    char exe[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameA(nullptr, exe, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return {};
    const std::string path(exe, n);
    const size_t slash = path.find_last_of('\\');
    if (slash == std::string::npos) return {};
    return path.substr(0, slash) + "\\rtx-remix\\mods\\FO4RTX-Plants\\";
}

bool Exists(const std::string& path) {
    const DWORD a = GetFileAttributesA(path.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

}  // namespace

namespace PlantLook {

void Apply() {
    const uint32_t look = g_config.plantLook;
    s_applied = look;
    const std::string folder = ModFolder();
    const std::string file = folder + "mod.usda";
    if (folder.empty() || !Exists(file)) {
        return;  // the plant mod is not installed
    }
    const char* name = PlantLookRules::kLookNames[look < PlantLookRules::kLookCount ? look : 0];

    std::string text;
    {
        std::ifstream in(file, std::ios::binary);
        text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    size_t at = 0;
    const uint32_t current = PlantLookRules::FindLook(text, at);
    if (current == PlantLookRules::kNoLook) {
        _MESSAGE("FO4RemixPlugin: [PlantLook] mod.usda of FO4RTX-Plants names no look of ours, left as it is");
        return;
    }
    const std::string changed = PlantLookRules::WithLook(text, look);
    if (changed.empty()) {
        _MESSAGE("FO4RemixPlugin: [PlantLook] %s", name);
        return;
    }
    if (!Exists(folder + PlantLookRules::LayerFile(look))) {
        _MESSAGE("FO4RemixPlugin: [PlantLook] the mod has no %s look, the plants stay %s", name,
                 PlantLookRules::kLookNames[current]);
        return;
    }

    // Written beside the old file and moved over it, so Remix never reads half a file.
    const std::string next = folder + "mod.usda.new";
    bool ok = false;
    {
        std::ofstream out(next, std::ios::binary | std::ios::trunc);
        out.write(changed.data(), (std::streamsize)changed.size());
        out.close();
        ok = !out.fail();
    }
    ok = ok && MoveFileExA(next.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING);
    if (!ok) {
        _MESSAGE("FO4RemixPlugin: [PlantLook] could not write mod.usda (error %lu), the plants stay %s",
                 GetLastError(), PlantLookRules::kLookNames[current]);
        DeleteFileA(next.c_str());
        return;
    }
    _MESSAGE("FO4RemixPlugin: [PlantLook] %s, was %s", name, PlantLookRules::kLookNames[current]);
}

void OnPresent() {
    if (g_config.plantLook != s_applied) {
        Apply();
    }
}

}  // namespace PlantLook
