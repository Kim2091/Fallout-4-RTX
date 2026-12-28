#include "session_archive.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <vector>

#include "build_info.h"
#include "config.h"
#include "session_files.h"

namespace Report {
namespace SessionArchive {

using namespace SessionFiles;
using SessionZip::kHeldDir;
using SessionZip::kHeldEnd;
using SessionZip::kLogs;
using SessionZip::kSidecars;
using SessionZip::move_aside;

namespace {

constexpr uint64_t kSlack = 60 * kFtSecond;

// Stands while *.prev files wait for their zip.
constexpr const wchar_t* kPending = L"archive.pending";
constexpr size_t kMaxHeld = 3;

HANDLE g_lock = INVALID_HANDLE_VALUE;
bool g_took_over = false;
std::string g_prev_json;
uint64_t g_prev_start = 0;
uint64_t g_this_start = 0;
bool g_have_prev = false;
// The previous session's zip, made when it ended, and how it ended.
std::string g_prev_zip;
std::string g_prev_end_recorded;

// What the archive thread found or made for the previous session, under g_mutex.
std::mutex g_mutex;
std::string g_prev_end;
std::wstring g_prev_zip_path;
std::wstring g_archive_real;
bool g_folder_unknown = false;
std::atomic<bool> g_finished{ false };

void log_line(const std::string& line, bool warn) {
    _MESSAGE("FO4RemixPlugin: [Session] %s%s", warn ? "WARNING: " : "", line.c_str());
}

// The real archive folder and zip path, and one line when Mod Organizer 2's
// virtual file system may keep rtx-remix\logs in its Overwrite folder.
void locate() {
    const std::wstring& dir = logs_dir();
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!SessionZip::vfs_loaded()) {
        g_archive_real = SessionZip::final_path(dir + L"archive") + L"\\";
        if (!g_prev_zip_path.empty()) g_prev_zip_path = SessionZip::final_path(g_prev_zip_path);
        return;
    }
    g_folder_unknown = true;
    g_archive_real = dir + L"archive\\";
    log_line("Mod Organizer 2's virtual file system is active: new files in rtx-remix\logs may be in MO2's "
             "Overwrite folder",
             false);
}

// Zips one session; `what` names it in the log line. True when the zip was
// written.
bool archive_one(const SessionZip::Source& src, const char* what, bool previous) {
    SessionZip::Request r;
    r.src = src;
    r.what = what;
    const SessionZip::Result res = SessionZip::zip(Settings(), r);
    log_line(res.line, res.warn);
    if (!res.ok) return false;
    if (previous) {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_prev_end = res.end;
        g_prev_zip_path = res.path;
    }
    return true;
}

// Zips the held sessions, then the previous one, and clears what the zips now
// hold. archive.pending goes once every session is zipped.
void archive_all() {
    const std::wstring& dir = logs_dir();
    const std::wstring held_root = dir + kHeldDir;
    if (g_took_over)
        log_line("FO4RTX-Reporter.exe held rtx-remix\\logs\\session.lock at startup: this session's report started "
                 "once it let go",
                 false);
    if (!g_config.sessionArchive) {
        SessionZip::remove_tree(held_root);
        DeleteFileW((dir + kPending).c_str());
        return;
    }

    // Files older than the newest earlier session's start belong to sessions
    // whose zip exists; that session's own stay one start longer.
    uint64_t newest_start = g_prev_start;
    for (const std::wstring& name : SessionZip::folders(held_root))
        newest_start = (std::max)(newest_start, _wcstoui64(name.c_str(), nullptr, 10));
    uint64_t cutoff = newest_start > kSlack ? newest_start - kSlack : 0;
    bool all = true;
    for (const std::wstring& name : SessionZip::folders(held_root)) {
        SessionZip::Source held;
        held.dir = held_root + name + L"\\";
        // The reporter zips this one: its zip, or the folder back when it fails.
        if (SessionZip::zipping(held.dir)) {
            const uint64_t until = GetTickCount64() + SessionZip::kZippingWaitMs;
            while (SessionZip::zipping(held.dir) && GetTickCount64() < until) Sleep(250);
            if (SessionZip::zipping(held.dir)) {
                log_line(Fmt("FO4RTX-Reporter.exe still zips the session in rtx-remix\\logs\\unarchived\\%s: it is "
                             "left to it",
                             utf8(name).c_str()),
                         true);
                all = false;
                continue;
            }
            if (!exists(held.dir)) {
                log_line("FO4RTX-Reporter.exe zipped the previous session when it ended", false);
                continue;
            }
        }
        read_file(held.dir + L"session.prev.json", held.json, 1u << 20);
        held.start = json_u64(held.json, "start_filetime");
        std::string end;
        if (read_file(held.dir + kHeldEnd, end, 64)) held.end = _strtoui64(end.c_str(), nullptr, 10);
        if (!held.end) held.end = g_prev_start ? g_prev_start : g_this_start;
        if (archive_one(held, "an earlier session that was not archived yet", held.start && held.start == g_prev_start))
            SessionZip::remove_tree(held.dir);
        else {
            all = false;
            cutoff = (std::min)(cutoff, held.start > kSlack ? held.start - kSlack : 0);
        }
    }
    RemoveDirectoryW(held_root.c_str());

    if (!g_prev_zip.empty()) {
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            g_prev_end = g_prev_end_recorded;
            g_prev_zip_path = dir + L"archive\\" + wide(g_prev_zip);
        }
        log_line(Fmt("previous session (started %s): zipped when it ended (%s), rtx-remix\\logs\\archive\\%s",
                     local_text(g_prev_start).c_str(),
                     g_prev_end_recorded.empty() ? "end not recorded" : g_prev_end_recorded.c_str(), g_prev_zip.c_str()),
                 false);
    } else if (g_have_prev) {
        SessionZip::Source prev;
        prev.dir = dir;
        prev.json = g_prev_json;
        prev.start = g_prev_start;
        prev.end = g_this_start;
        if (!archive_one(prev, "previous session", true)) {
            all = false;
            cutoff = 0;
        }
    } else {
        log_line("no previous session files to archive", false);
    }

    SessionZip::prune(dir + L"archive\\", g_config.sessionArchiveKeep);
    if (cutoff) SessionZip::remove_archived(dir, cutoff);
    if (all) DeleteFileW((dir + kPending).c_str());
}

// Begin(): the *.prev files of a session whose zip was not made move to
// unarchived\<start>\, with the next session's start beside them.
void hold_unarchived(const std::wstring& dir) {
    std::string json;
    read_file(dir + L"session.prev.json", json, 1u << 20);
    const uint64_t start = json_u64(json, "start_filetime");
    const std::wstring root = dir + kHeldDir;
    const std::wstring held = SessionZip::held_folder(dir, start);
    CreateDirectoryW(root.c_str(), nullptr);
    CreateDirectoryW(held.c_str(), nullptr);
    for (const wchar_t* name : kLogs) {
        move_aside(dir + name + L".prev.log", held + name + L".prev.log");
        for (const std::wstring& pid : SessionZip::pid_logs(dir, name, L".prev.log")) move_aside(dir + pid, held + pid);
    }
    move_aside(dir + L"session.prev.json", held + L"session.prev.json");
    for (const SessionZip::Sidecar& s : kSidecars) move_aside(dir + s.prev, held + s.prev);
    MoveFileExW((dir + L"config.prev").c_str(), (held + L"config.prev").c_str(), 0);
    write_file(held + kHeldEnd, std::to_string(g_prev_start ? g_prev_start : g_this_start));

    // The oldest go when sessions keep ending before their zip is made (not one
    // the reporter zips now).
    const std::vector<std::wstring> all = SessionZip::folders(root);
    for (size_t i = 0; i + kMaxHeld < all.size(); i++)
        if (!SessionZip::zipping(root + all[i] + L"\\")) SessionZip::remove_tree(root + all[i] + L"\\");
}

// With session.lock taken: keeps the previous session.json in memory and moves
// the previous session's files aside. `own_pid_log`: this process writes
// <name>.<its id>.log already, which stays.
void move_previous(bool own_pid_log) {
    const std::wstring& dir = logs_dir();
    read_file(dir + L"session.json", g_prev_json, 1u << 20);
    g_prev_start = json_u64(g_prev_json, "start_filetime");
    if (g_prev_json.empty()) {
        // The reporter zipped the previous session and left its files under
        // their *.prev names: session.archived names it by that start.
        std::string zipped_json;
        read_file(dir + L"session.prev.json", zipped_json, 1u << 20);
        const uint64_t zipped_start = json_u64(zipped_json, "start_filetime");
        g_prev_zip = SessionZip::archived(dir, zipped_start, &g_prev_end_recorded);
        if (!g_prev_zip.empty()) g_prev_start = zipped_start;
    } else {
        g_prev_zip = SessionZip::archived(dir, g_prev_start, &g_prev_end_recorded);
    }
    DeleteFileW((dir + SessionZip::kArchivedFile).c_str());
    if (exists(dir + kPending)) hold_unarchived(dir);

    const std::wstring own = FmtW(L".%lu.log", GetCurrentProcessId());
    bool moved = false;
    for (const wchar_t* name : kLogs) {
        if (move_aside(dir + name + L".log", dir + name + L".prev.log")) moved = true;
        // A component that found <name>.log still open in another process wrote
        // <name>.<process id>.log. Those of earlier sessions are in their zips or
        // were held above.
        for (const std::wstring& pid : SessionZip::pid_logs(dir, name, L".prev.log")) DeleteFileW((dir + pid).c_str());
        for (const std::wstring& pid : SessionZip::pid_logs(dir, name, L".log")) {
            if (own_pid_log && EndsWith(pid, own.c_str())) continue;
            if (move_aside(dir + pid, dir + pid.substr(0, pid.size() - 4) + L".prev.log")) moved = true;
        }
    }
    // The plugin's log of a session nobody zipped, before this process opens
    // (and truncates) its own. f4se.log is already this session's.
    if (g_prev_zip.empty() && !g_prev_json.empty()) {
        const std::wstring f4se = f4se_logs_dir();
        const std::wstring from = f4se + L"FO4RemixPlugin.log";
        const uint64_t t = mtime(from);
        if (!f4se.empty() && t && (!g_prev_start || t + kSlack >= g_prev_start) &&
            CopyFileW(from.c_str(), (dir + L"FO4RemixPlugin.prev.log").c_str(), FALSE))
            moved = true;
    }
    move_aside(dir + L"session.json", dir + L"session.prev.json");
    for (const auto& s : kSidecars)
        if (move_aside(dir + s.now, dir + s.prev)) moved = true;
    SessionZip::remove_tree(dir + L"config.prev");
    MoveFileExW((dir + L"config").c_str(), (dir + L"config.prev").c_str(), 0);
    // A session zipped when it ended has nothing left waiting for a zip.
    g_have_prev = g_prev_zip.empty() && (moved || !g_prev_json.empty());
    if (g_have_prev) write_file(dir + kPending, std::to_string(g_prev_start));
}

}  // namespace

SessionZip::Settings Settings() {
    SessionZip::Settings s;
    s.logs = logs_dir();
    s.game = game_dir();
    s.f4se_logs = f4se_logs_dir();
    s.scrub_user_name = g_config.sessionScrubUserName;
    s.version = FO4RTX_RELEASE;
    return s;
}

Stage Begin(uint64_t this_start) {
    g_this_start = this_start;
    const std::wstring& dir = logs_dir();
    // Held for the whole process; the system deletes the file when the process
    // ends, crash or not.
    g_lock = SessionZip::take_lock(dir);
    if (g_lock == INVALID_HANDLE_VALUE) return SessionZip::reporter_busy(dir) ? Stage::Reporter : Stage::Other;
    move_previous(false);
    return Stage::Owner;
}

bool TakeOver() {
    const std::wstring& dir = logs_dir();
    const uint64_t until = GetTickCount64() + SessionZip::kReporterWaitMs;
    while ((g_lock = SessionZip::take_lock(dir)) == INVALID_HANDLE_VALUE && GetTickCount64() < until) Sleep(50);
    if (g_lock == INVALID_HANDLE_VALUE) return false;
    g_took_over = true;
    // The reporter moved its session's files to unarchived\ and back to their
    // *.prev names once zipped; what has the plain names without a session.json
    // is this process's own (a log opened meanwhile).
    if (exists(dir + L"session.json")) move_previous(true);
    else if (exists(dir + kPending)) hold_unarchived(dir);
    return true;
}

void Release() {
    if (g_lock != INVALID_HANDLE_VALUE) CloseHandle(g_lock);
    g_lock = INVALID_HANDLE_VALUE;
}

void ArchivePrevious() {
    try {
        archive_all();
    } catch (const std::exception& ex) {
        log_line(Fmt("archiving the previous session failed: %s", ex.what()), true);
    } catch (...) {
        log_line("archiving the previous session failed", true);
    }
    try {
        locate();
    } catch (...) {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_archive_real = logs_dir() + L"archive\\";
    }
    g_finished.store(true, std::memory_order_release);
}

void Skip() {
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_archive_real = logs_dir() + L"archive\\";
    }
    g_finished.store(true, std::memory_order_release);
}

bool Finished() {
    return g_finished.load(std::memory_order_acquire);
}

void PreviousEnd(std::string& end, std::wstring& zip) {
    std::lock_guard<std::mutex> lock(g_mutex);
    end = g_prev_end;
    zip = g_prev_zip_path;
}

std::wstring ArchiveFolder() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!Finished() || g_archive_real.empty()) return logs_dir() + L"archive\\";
    return g_archive_real;
}

bool FolderUnknown() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return Finished() && g_folder_unknown;
}

std::wstring NewestZip() {
    std::wstring name;
    uint64_t newest = 0;
    SessionZip::each_file(logs_dir() + L"archive\\", (std::wstring(SessionZip::kZipPrefix) + L"*.zip").c_str(),
                          [&](const std::wstring& n, uint64_t t) {
                              const uint64_t when = SessionZip::zip_time(n, t);
                              if (when >= newest) {
                                  newest = when;
                                  name = n;
                              }
                          });
    return name.empty() ? std::wstring() : ArchiveFolder() + name;
}

}  // namespace SessionArchive
}  // namespace Report
