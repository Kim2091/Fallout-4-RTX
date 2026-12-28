#pragma once

#include <windows.h>

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

// One game session's zip, rtx-remix\logs\archive\FO4RTX-<version>_<start>.zip
// (session_report.h lists what goes in), and the files that say who makes it.
// Shared by the plugin (session_archive.cpp) and FO4RTX-Reporter.exe
// (src/reporter): nothing here reads the plugin's config or writes its log;
// the caller passes the settings and logs the line it gets back.
//
// A session's zip is written once, by the first of:
//   1. the reporter, once the game process has ended in any way;
//   2. the next start's archive thread (session_archive.cpp), when the
//      reporter did not run or failed.
// session.archived names the session that has its zip, the zip and how the
// session ended, so the later one only moves its files aside. It does not
// count once a crash log or hang dump is newer than it: that session is
// zipped again under the same name.
//
// Only the holder of session.lock touches a session's files under their
// current names: the game for its whole life, then the reporter for the
// moment it moves them aside. The reporter creates reporter.busy, takes the
// lock, moves the session's files to unarchived\<start>\ under their *.prev
// names (with unarchived\<start>.zipping held beside the folder), lets go of
// the lock and zips the folder. Once the zip is written it moves the files
// back to their *.prev names in rtx-remix\logs and removes the folder; when it
// fails, the folder stays for the next start's archive thread, which zips held
// folders and waits (bounded) for one that is still .zipping. A game that took
// the lock first leaves the reporter nothing to do, and zips that session
// itself as its previous one. A game that starts in the moment the reporter
// holds the lock takes the lock and the session report over from a background
// thread within kReporterWaitMs (session_archive.h).
namespace Report {
namespace SessionZip {

// The session's logs, <name>.prev.log in a session's folder once the session
// has ended. The runtime writes remix-dxvk.log into rtx-remix\logs; the
// others are copied in when the session is moved aside (kF4seLogs) or written
// there by the reporter.
inline constexpr const wchar_t* kLogs[] = { L"remix-dxvk", L"FO4RemixPlugin", L"f4se", L"reporter" };

// The logs that live in Documents\My Games\Fallout4\F4SE\ under <name>.log.
// F4SE truncates both when the game starts, so they are copied as soon as the
// session ends.
inline constexpr const wchar_t* kF4seLogs[] = { L"FO4RemixPlugin", L"f4se" };

// The session's own files besides the logs, and their names in the zip.
struct Sidecar {
    const wchar_t* now;
    const wchar_t* prev;
    const char* zip_name;
};
inline constexpr Sidecar kSidecars[] = {
    { L"loadorder.txt", L"loadorder.prev.txt", "loadorder.txt" },
    { L"loadorder-changes.txt", L"loadorder-changes.prev.txt", "loadorder-changes.txt" },
};

inline constexpr const wchar_t* kLockFile = L"session.lock";
inline constexpr const wchar_t* kReporterBusyFile = L"reporter.busy";
inline constexpr const wchar_t* kArchivedFile = L"session.archived";
// Sessions whose zip was not made yet, one folder each, named by the start.
inline constexpr const wchar_t* kHeldDir = L"unarchived\\";
// The start of the session after a held one, in its folder.
inline constexpr const wchar_t* kHeldEnd = L"next-start.txt";
// Beside a held folder (unarchived\<start>.zipping) while the reporter zips it.
inline constexpr const wchar_t* kZippingSuffix = L".zipping";
// The zips' file names start with this.
inline constexpr const wchar_t* kZipPrefix = L"FO4RTX-";

// A game that started while the reporter held session.lock takes it over from
// a background thread within this long.
inline constexpr DWORD kReporterWaitMs = 10000;
// The archive thread waits this long for a held folder the reporter zips.
inline constexpr DWORD kZippingWaitMs = 60000;

struct Settings {
    std::wstring logs;       // rtx-remix\logs\, with a trailing backslash
    std::wstring game;       // the game folder, with a trailing backslash
    std::wstring f4se_logs;  // Documents\My Games\Fallout4\F4SE\, with a trailing backslash; empty: unknown
    bool scrub_user_name = true;  // [SessionReport] ScrubUserName
    std::string version;     // the release tag, when the session's own files name none
};

// One ended session's files.
struct Source {
    std::wstring dir;   // the folder with the session's *.prev files
    std::string json;   // its session.json
    uint64_t start = 0; // UTC file time; 0: unknown
    uint64_t end = 0;   // files written at or after this are not the session's
};

struct Request {
    Source src;
    const char* what = "session";  // names the session in the log line
    int64_t exit_code = -1;        // the game process's exit code; -1: unknown
    uint64_t deadline_ms = 0;      // GetTickCount64() time the zip must be done by; 0: none
};

struct Result {
    bool ok = false;
    std::wstring path;   // the zip, as this process names it
    std::string name;    // its file name
    std::string end;     // clean / crash / hang / unknown
    std::string line;    // the log line
    bool warn = false;   // log the line as a warning
};

// Zips one session into Settings::logs + archive\. The zip is written as
// <name>.tmp and renamed when complete.
Result zip(const Settings& s, const Request& r);

// Deletes all but the newest `keep` zips in `archive_dir`, and the *.tmp zips
// that were left half-written.
void prune(const std::wstring& archive_dir, int keep);

// Deletes the hang dumps, crash logs and screenshots in the logs folder `dir`
// written before `cutoff`.
void remove_archived(const std::wstring& dir, uint64_t cutoff);

// When a zip's session started, read from the last local date and time in its
// file name, as a UTC file time. A file's own modified time changes when a mod
// manager copies the file, so it is used only for a name without a date.
uint64_t zip_time(const std::wstring& name, uint64_t modified);

// A process exit code that is an NTSTATUS error: the process ended on an
// exception (a fail-fast included), not by an exit call.
bool is_exception_exit(int64_t code);

// ---- Who zips ----

// session.lock in `logs`, held without sharing and deleted when closed.
// INVALID_HANDLE_VALUE: another process holds it.
HANDLE take_lock(const std::wstring& logs);

// reporter.busy in `logs`, deleted when closed.
HANDLE mark_reporter_busy(const std::wstring& logs);
bool reporter_busy(const std::wstring& logs);

// Records that the session that started at `start` has its zip `name` and
// ended as `end`.
void mark_archived(const std::wstring& logs, uint64_t start, const std::string& name, const std::string& end);

// The zip session.archived names for the session that started at `start`,
// and in `end` how it ended; empty when it names another session, or a crash
// log or hang dump is newer than it.
std::string archived(const std::wstring& logs, uint64_t start, std::string* end = nullptr);

// unarchived\<start>\ in `logs`, with a trailing backslash.
std::wstring held_folder(const std::wstring& logs, uint64_t start);

// unarchived\<start>.zipping beside `held`, held without sharing and deleted
// when closed; zipping() says whether it stands.
HANDLE mark_zipping(const std::wstring& held);
bool zipping(const std::wstring& held);

// Copies the kF4seLogs from `f4se_logs` into `dir` as <name>.prev.log, each
// only when it was written after `since` (UTC file time; 0: always).
void copy_f4se_logs(const std::wstring& f4se_logs, const std::wstring& dir, uint64_t since);

// Moves the session's own files from their current names in `logs` into
// `held` under their *.prev names, as the next start would move them aside:
// the logs (the <name>.<process id>.log ones too), session.json,
// loadorder*.txt and config\, copies the kF4seLogs in, and writes `end` (the
// time its files stop being the session's) as next-start.txt.
void hold_current(const std::wstring& logs, const std::wstring& held, uint64_t end, const std::wstring& f4se_logs,
                  uint64_t start);

// Moves a held session's files back to their *.prev names in `logs`,
// replacing what is there, and removes `held`.
void unhold(const std::wstring& held, const std::wstring& logs);

// Renames `from` to `to`, replacing it. A file another process holds open
// without delete sharing is copied, and its owner keeps the original.
bool move_aside(const std::wstring& from, const std::wstring& to);

// ---- Files ----

// Every file in `dir` (trailing backslash) that matches `pattern`, with its
// last write time.
void each_file(const std::wstring& dir, const wchar_t* pattern,
               const std::function<void(const std::wstring& name, uint64_t mtime)>& f);

// The folders in `dir` (trailing backslash), sorted by name.
std::vector<std::wstring> folders(const std::wstring& dir);

// Removes `dir` and everything in it.
void remove_tree(const std::wstring& dir);

// `name` is <base>.<process id><suffix>, the log of a component that found
// <base>.log still open in another process when it started.
bool is_pid_log(const std::wstring& name, const wchar_t* base, const wchar_t* suffix);

// The names of the <base>.<process id><suffix> logs in `dir`.
std::vector<std::wstring> pid_logs(const std::wstring& dir, const wchar_t* base, const wchar_t* suffix);

// ---- Where the files really are ----

// `path` as the file system resolves it (junctions, symbolic links, subst
// drives), without the \\?\ prefix; `path` itself when it cannot.
std::wstring final_path(const std::wstring& path);

// Mod Organizer 2's virtual file system (usvfs) is loaded in this process. Its
// redirections are never queried: calling into usvfs from a process it hooks
// can leave the game without the files MO2 provides.
bool vfs_loaded();

// `path` as Explorer finds it: its final path, or `path` itself with
// `unknown` true under Mod Organizer 2, which may keep the file in its
// Overwrite folder.
std::wstring real_path(const std::wstring& path, bool& unknown);

}  // namespace SessionZip
}  // namespace Report
