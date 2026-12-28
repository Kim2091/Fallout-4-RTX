#pragma once

#include <cstdint>
#include <string>

#include "session_zip.h"

// The previous session's files: moved aside at startup and zipped by a thread
// (session_report.h describes the files, session_zip.h who zips a session).
namespace Report {
namespace SessionArchive {

enum class Stage : uint8_t {
    Owner,     // this process holds session.lock and moved the previous session aside
    Reporter,  // FO4RTX-Reporter.exe holds the lock for a moment: TakeOver() later
    Other,     // another game instance holds it: nothing is touched
};

// F4SEPlugin_Load, before the plugin's first log line; never waits. Takes
// rtx-remix\logs\session.lock for this process, keeps the previous
// session.json in memory and moves the previous session's files to their
// *.prev names: the runtime's log (the runtime does not rotate it while
// session.lock or archive.pending stands), the plugin's log from the F4SE log
// folder (copied before this process opens its own), session.json,
// loadorder.txt, loadorder-changes.txt and the folder config\ itself.
//
// A session zipped when it ended (session.archived names it) has its files
// moved aside the same way, and nothing waits for a zip.
//
// rtx-remix\logs\archive.pending stands while *.prev files wait for their zip.
// When it is still there at the next start (the archive thread did not
// finish), those files move to unarchived\<start>\ before the new ones take
// their names, and the next archive thread zips them first.
Stage Begin(uint64_t this_start);

// A background thread, after Begin() returned Stage::Reporter (the reporter
// moves its session's files aside under the lock, a matter of milliseconds):
// waits up to kReporterWaitMs for session.lock, then does what Begin() does.
// False: the lock stayed held; nothing is touched.
bool TakeOver();

// Lets go of session.lock (the plugin is not going to run).
void Release();

// Archive thread: zips each held unarchived\ session, then what Begin() moved
// aside unless it was zipped when it ended, into
// archive\FO4RTX-<version>_<start>.zip, keeps the newest [SessionReport]
// ArchiveKeep zips and logs one line per zip. Under Mod Organizer 2's virtual
// file system it also logs where rtx-remix\logs really is.
void ArchivePrevious();

// No archive thread runs in this process (another instance owns the logs).
void Skip();

// The archive thread is done, or never runs: PreviousEnd() is final.
bool Finished();

// How the previous session ended ("clean", "crash", "hang", "unknown"; empty
// when there was none) and its zip as Explorer finds it (empty when none).
void PreviousEnd(std::string& end, std::wstring& zip);

// The archive folder as Explorer finds it, with a trailing backslash.
std::wstring ArchiveFolder();

// The newest zip in the archive folder by the session time in its name, as
// Explorer finds it; empty when there is none.
std::wstring NewestZip();

// Mod Organizer 2's virtual file system is loaded and its redirections could
// not be read, so the real folder of new files is unknown.
bool FolderUnknown();

// The zip settings from [SessionReport] and this process's folders.
SessionZip::Settings Settings();

}  // namespace SessionArchive
}  // namespace Report
