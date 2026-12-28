#pragma once

#include <string>
#include <vector>

// The DLLs loaded in the game process, for the [Session] lines and
// loadorder.txt.
namespace Report {

struct ModuleInfo {
    std::string name, version, product, path;
};

// Every module in the process but the executable: F4SE plugins (any DLL in an
// F4SE\Plugins folder, which under Mod Organizer 2 is the mod's own), the rest
// of the game folder, the rest, and those from the Windows folder; each sorted
// by name, with its file version and product name.
void ListModules(std::vector<ModuleInfo>& f4se, std::vector<ModuleInfo>& game, std::vector<ModuleInfo>& other,
                 std::vector<ModuleInfo>& windows);

// "name version [product], ..." for the [Session] lines; "none" when empty.
std::string ModuleSummary(const std::vector<ModuleInfo>& v);

}  // namespace Report
