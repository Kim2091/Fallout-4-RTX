#pragma once

#include <cstdint>
#include <string>

// Problems that most likely come from another mod or a broken install. Each
// kind is written once per session as a [Problem] line in FO4RemixPlugin.log
// and sent to the runtime's problem notice (rtx.faultNotice.hostReport, one
// "id|text" line per kind), which shows it on top of the game with the help
// link from rtx.conf.
//
// The code that detects a problem calls Raise() where it detects it.
// OnPresent() checks the per-frame signals (an empty scene, the plugin's read
// faults, the runtime's API version) and the previous session's end, which is
// reported once that session's zip is known, naming it as the file to upload.
// The notice lists the kinds in the order of Fault: install problems first.
namespace Report {
namespace FaultReport {

enum class Fault : uint8_t {
    F4seOld,          // F4SE older than the oldest this plugin was built against
    UnknownExe,       // Fallout4.exe has no address table: signatures or an address file stand in
    RuntimeMismatch,  // the Remix runtime (d3d9.dll) and the plugin come from different releases
    FeatureOff,       // another mod changed game code a feature relies on: that feature is off
    IncompatibleDll,  // a mod known not to work with this one is loaded (warn only)
    EmptyScene,       // the world is not reaching the path tracer
    PluginReadFaults, // the plugin's guarded game reads keep faulting
    GameCrashed,      // the previous session crashed or hung
    Count
};

// Logs the problem and sends it to the runtime. A kind already reported only
// takes a detail it does not hold yet, added to its line.
void Raise(Fault fault, const std::string& detail = {});

// Reports a mod that is known not to work with this one
// (docs/INCOMPATIBLE_MODS.md), by a loaded DLL's file name or product name
// (either may be null; `in_game_folder`: the DLL is loaded from the game
// folder). Returns the mod's name, or null when the file is not on the list.
const char* CheckModule(const char* file, const char* product, bool in_game_folder);

// F4SEPlugin_Load: the install checks that need nothing but the loader (F4SE's
// version, the address table's source, features whose game code did not match;
// a feature the game version has no addresses for is left to the log).
void OnLoad(uint32_t f4se_version);

// F4SEPlugin_Load when the core addresses failed: the plugin is not going to
// run, and the runtime will never show a notice. Tells the player in a message
// box, then returns.
void CoreAddressesFailed(const char* game_version);

// RemixAPI::Initialize could not load or initialize d3d9.dll: no notice can be
// shown, so a message box names the files.
void RuntimeLoadFailed(int status);

// The guarded read faults counted so far.
uint64_t ReadFaults();

// A first-chance access violation inside FO4RemixPlugin.dll: one of its
// guarded reads of game memory faulted. Any thread; allocation free.
void NoteReadFault();

// Present: the per-frame checks, and the report sent once the runtime is up.
void OnPresent();

}  // namespace FaultReport
}  // namespace Report
