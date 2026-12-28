#pragma once

#include <cstdint>
#include <string>
#include <vector>

// What a tester sends with a bug report: one zip per game session, plus files
// that say what the session ran with. All files are in <game>\rtx-remix\logs\
// ([SessionReport] in FO4RemixPlugin.ini):
//   - session.json: the release and commit, the start time, the end state
//     ("running" while the game runs; "clean" once the process exits through
//     an exit call with no unhandled exception), a heartbeat every 10 s (time,
//     duration, frame count, game state, the player's cell, worldspace and
//     position), mark count, hang dumps and known-incompatible mods;
//   - loadorder.txt: the engine's plugins in load order (or plugins.txt when
//     the engine's list cannot be read), the F4SE plugin DLLs and every other
//     DLL in the process with its file version, product name and path;
//     loadorder-changes.txt: what was added, removed, moved or updated since
//     the previous session (loadorder.prev.txt);
//   - config\: the game's INIs as the game reads them (Mod Organizer 2's
//     profile INIs included), rtx.conf, user.conf, dxvk.conf and
//     FO4RemixPlugin.ini;
//   - crash-<time>.txt: the readable crash log (crash_log.h);
//   - hang-<time>.dmp: a small dump written when no frame came for
//     HangSeconds while the game was in front and not loading;
//   - the mark key writes "[Mark] #N" to FO4RemixPlugin.log and asks the
//     runtime for a screenshot (screenshots\<stem>.png).
//
// Each session's logs (remix-dxvk.log, FO4RemixPlugin.log, f4se.log), these
// files, its crash logs, hang dumps, renderer crash dumps, screenshots, other
// crash loggers' crash-*.log from the F4SE log folder and, when it did not end
// cleanly, the plugin's exit and fault dumps are zipped into
// archive\FO4RTX-<version>_<start time>.zip by the first of (session_zip.h):
//   - FO4RTX-Reporter.exe ([SessionReport] Reporter), which the plugin starts
//     and which zips the session once the game process has ended, whatever
//     ended it (crash, fail-fast, Task Manager, a killed hang), and then shows
//     the zip's path after a crash or hang;
//   - the next start: before the plugin opens its log, the previous session's
//     logs are moved to *.prev.log and its session files to *.prev.*, and a
//     thread zips them unless that session already has its zip.
// The newest zip goes to the runtime as rtx.gui.reportFile, which the log
// section of the Remix menu names with a button that shows it. A lock file
// keeps a second game instance from touching the files. Nothing here can stop
// the game from starting: a failure is logged and skipped.
namespace Report {
namespace SessionReport {

// F4SEPlugin_Load, before the plugin's first log line: takes the lock, moves
// the previous session's files aside and writes this session's session.json.
// Never waits.
void Stage();

// F4SEPlugin_Load, after the config is loaded: starts the archive thread and
// the heartbeat / hang watchdog thread (which starts the reporter), or, after
// the reporter held the lock, a thread that takes the lock over and starts
// them then.
void Start();

// F4SEPlugin_Load is returning false: lets go of the lock.
void Abandon();

// Present, on the game thread: the frame count, the place for the heartbeat,
// the mark and debug keys and the load-order snapshot once the game's data is
// loaded.
void OnPresent();

// An exit call ended the process (`api` names it). Without an unhandled
// exception before it, session.json says "clean".
void OnProcessExit(const char* api, uint32_t code);

// The player's place and the game state as last read, one line each, for the
// status lines.
std::string PlaceText();
const char* GameState();

// The file names of the engine's plugins, full ones first, each kind in load
// order. Empty until the game has read them. Game thread.
std::vector<std::string> PluginNames();

}  // namespace SessionReport
}  // namespace Report
