#include "shape_keys.h"

#include "config.h"
#include "placed_shapes.h"
#include "f4se_common/f4se_version.h"
#include "f4se_common/Relocation.h"
#include "f4se/PluginAPI.h"  // _MESSAGE

#include <algorithm>
#include <fstream>
#include <functional>
#include <mutex>
#include <vector>

#include <windows.h>

namespace ShapeKeys {
namespace {

// Reads every list in a folder below Data\FO4Remix.
template <typename AnyTable>
void Load(const char* folder, AnyTable& table) {
    char exe[MAX_PATH] = "";
    if (!GetModuleFileNameA(nullptr, exe, MAX_PATH)) return;
    std::string root(exe);
    const size_t slash = root.find_last_of("\\/");
    if (slash != std::string::npos) root.erase(slash);
    root += "\\Data\\FO4Remix\\";
    root += folder;

    std::vector<std::string> names;
    WIN32_FIND_DATAA fd;
    const HANDLE h = FindFirstFileA((root + "\\*.txt").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) names.push_back(fd.cFileName);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    std::sort(names.begin(), names.end());

    for (const std::string& name : names) {
        std::ifstream in(root + "\\" + name);
        size_t rejected = 0;
        const size_t rows = in ? table.Read(in, rejected) : 0;
        _MESSAGE("FO4RemixPlugin: [%s] %s: %zu shapes, %zu lines skipped", folder, name.c_str(), rows, rejected);
    }
}

// Read on first use, unchanged after that.
const Table& Names() {
    static Table table;
    static std::once_flag once;
    std::call_once(once, [] { Load("ShapeKeys", table); });
    return table;
}

const Table& SolidShapes() {
    static Table table;
    static std::once_flag once;
    std::call_once(once, [] { Load("SolidShapes", table); });
    return table;
}

const PlacedShapes::Table& PlacedTable() {
    static PlacedShapes::Table table;
    static std::once_flag once;
    std::call_once(once, [] { Load("PlacedShapes", table); });
    return table;
}

}  // namespace

const std::string* Find(uint64_t fingerprint, const char* diffuse) {
    return Names().Find(fingerprint, diffuse);
}

bool Lists(const char* diffuse) {
    return Names().Lists(diffuse);
}

bool Any() {
    return g_config.stableMeshKeys && !Names().empty();
}

bool Solid(uint64_t fingerprint, const char* diffuse) {
    return SolidShapes().Find(fingerprint, diffuse) != nullptr;
}

bool AnySolid() {
    return g_config.solidShapes && !SolidShapes().empty();
}

const PlacedShapes::Table* Placed() {
    if (!g_config.stableMeshKeys || !g_config.splitPlacedShapes) return nullptr;
    const PlacedShapes::Table& table = PlacedTable();
    return table.empty() ? nullptr : &table;
}

}  // namespace ShapeKeys
