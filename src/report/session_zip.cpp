#include "session_zip.h"

#include <shlobj.h>

#include <algorithm>
#include <array>
#include <cwctype>
#include <utility>

#include "session_files.h"
#include "zip_store.h"

namespace Report {
namespace SessionZip {

using namespace SessionFiles;

namespace {

// A file written up to this long before the recorded start still belongs to
// the session (the start is taken when the plugin loads, after F4SE and the
// launcher may have written).
constexpr uint64_t kSlack = 60 * kFtSecond;
constexpr size_t kMaxText = 64u << 20;
constexpr size_t kMaxDump = 64u << 20;
constexpr size_t kPiece = 1u << 20;
// Other crash loggers' logs taken from the F4SE log folder, newest first.
constexpr size_t kMaxForeignCrashLogs = 3;

// Written during the session: not before its start (when known), not at or
// after the next one's.
bool in_window(const Source& s, uint64_t t) {
    return t && (!s.start || t + kSlack >= s.start) && t < s.end;
}

// A log is the session's when it is not older than its start; its owner may
// still have written to it after the next session began.
bool own_log_of(const Source& s, uint64_t t) {
    return t && (!s.start || t + kSlack >= s.start);
}

// ---- The user name scrub (the zip's copies only) ----

struct Scrub {
    std::vector<std::string> text;  // replaced by <user> in text files, longest first
    std::wstring name;              // the user name, masked in dumps
};

Scrub make_scrub() {
    Scrub s;
    wchar_t profile[MAX_PATH] = {};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_PROFILE, nullptr, SHGFP_TYPE_CURRENT, profile)) && profile[0]) {
        const std::string p = utf8(profile);
        std::string fwd = p, json;
        std::replace(fwd.begin(), fwd.end(), '\\', '/');
        for (const char c : p) {
            json += c;
            if (c == '\\') json += '\\';
        }
        s.text = { json, p, fwd };
    }
    wchar_t user[256] = {};
    DWORD n = static_cast<DWORD>(sizeof(user) / sizeof(user[0]));
    if (GetUserNameW(user, &n) && user[0]) s.name = user;
    // A name this short would hit ordinary words.
    if (s.name.size() >= 3) s.text.push_back(utf8(s.name));
    std::sort(s.text.begin(), s.text.end(), [](const std::string& a, const std::string& b) { return a.size() > b.size(); });
    return s;
}

char ascii_lower(char c) {
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
}

bool starts_ci(const char* p, size_t left, const std::string& needle) {
    if (needle.empty() || needle.size() > left) return false;
    for (size_t i = 0; i < needle.size(); i++)
        if (ascii_lower(p[i]) != ascii_lower(needle[i])) return false;
    return true;
}

// The bytes a match can need past its first one: a piece holds them back for
// the next.
size_t text_hold(const Scrub& s) {
    return s.text.empty() ? 0 : s.text.front().size() - 1;
}

size_t dump_hold(const Scrub& s) {
    return s.name.size() < 3 ? 0 : 2 * s.name.size() - 1;
}

// The names in `in` from its start up to `limit` (a match may run past it)
// replaced by <user>, appended to `out`. Returns where it stopped.
size_t scrub_text(const std::string& in, size_t limit, const Scrub& s, std::string& out) {
    size_t i = 0;
    while (i < limit && i < in.size()) {
        bool hit = false;
        for (const std::string& n : s.text) {
            if (!starts_ci(in.data() + i, in.size() - i, n)) continue;
            out += "<user>";
            i += n.size();
            hit = true;
            break;
        }
        if (!hit) out += in[i++];
    }
    return i;
}

// The user name in a dump (module paths, environment), as 8-bit and UTF-16
// text, overwritten with as many 'x', at the positions before `limit`: the
// dump's layout stays the same.
void mask_dump(std::string& d, size_t limit, const Scrub& s) {
    if (s.name.size() < 3) return;
    const std::wstring& w = s.name;
    bool ascii = true;
    for (const wchar_t c : w)
        if (c >= 0x80) ascii = false;
    const size_t n = w.size();
    for (size_t i = 0; i < limit && i < d.size(); i++) {
        if (ascii && i + n <= d.size()) {
            size_t k = 0;
            while (k < n && ascii_lower(d[i + k]) == ascii_lower(static_cast<char>(w[k]))) k++;
            if (k == n) {
                for (k = 0; k < n; k++) d[i + k] = 'x';
                continue;
            }
        }
        if (i + 2 * n <= d.size()) {
            size_t k = 0;
            for (; k < n; k++) {
                const wchar_t c = static_cast<wchar_t>(static_cast<uint8_t>(d[i + 2 * k]) |
                                                       (static_cast<uint8_t>(d[i + 2 * k + 1]) << 8));
                if (towlower(c) != towlower(w[k])) break;
            }
            if (k == n)
                for (k = 0; k < n; k++) {
                    d[i + 2 * k] = 'x';
                    d[i + 2 * k + 1] = '\0';
                }
        }
    }
}

// ---- What goes into the zip ----

enum class Kind : uint8_t { Text, Binary, Dump, CrashLog, ForeignCrashLog };

struct Item {
    std::string zip_name;
    std::wstring path;
    Kind kind;
    uint64_t mtime;
};

// The session's own files from `src.dir`, and the files in the logs folder and
// the F4SE log folder written during it.
std::vector<Item> collect(const Source& src, const Settings& s) {
    const std::wstring& dir = s.logs;
    std::vector<Item> items;
    for (const wchar_t* name : kLogs) {
        const std::wstring path = src.dir + name + L".prev.log";
        const uint64_t t = mtime(path);
        if (own_log_of(src, t)) items.push_back({ utf8(name) + ".log", path, Kind::Text, t });
        for (const std::wstring& pid : pid_logs(src.dir, name, L".prev.log")) {
            const uint64_t pt = mtime(src.dir + pid);
            if (own_log_of(src, pt))
                items.push_back({ utf8(pid.substr(0, pid.size() - 9)) + ".log", src.dir + pid, Kind::Text, pt });
        }
    }
    // Other logs in the folder written during the session.
    each_file(dir, L"*.log", [&](const std::wstring& name, uint64_t t) {
        const std::wstring l = lower(name);
        if (!EndsWith(l, L".log") || EndsWith(l, L".prev.log") || !in_window(src, t)) return;
        for (const wchar_t* own : kLogs)
            if (l == lower(std::wstring(own) + L".log") || is_pid_log(name, own, L".log")) return;
        items.push_back({ utf8(name), dir + name, Kind::Text, t });
    });
    for (const Sidecar& sc : kSidecars) {
        const std::wstring path = src.dir + sc.prev;
        const uint64_t t = mtime(path);
        if (in_window(src, t)) items.push_back({ sc.zip_name, path, Kind::Text, t });
    }
    // The config folder holds this session's copies only (the next start
    // clears config.prev and moves config there).
    const std::wstring config = src.dir + L"config.prev\\";
    each_file(config, L"*", [&](const std::wstring& name, uint64_t t) {
        items.push_back({ "config/" + utf8(name), config + name, Kind::Text, t });
    });
    each_file(dir, L"hang-*.dmp", [&](const std::wstring& name, uint64_t t) {
        if (in_window(src, t)) items.push_back({ utf8(name), dir + name, Kind::Dump, t });
    });
    // The plugin's own crash logs (crash_log.h).
    each_file(dir, L"crash-*.txt", [&](const std::wstring& name, uint64_t t) {
        if (in_window(src, t)) items.push_back({ utf8(name), dir + name, Kind::CrashLog, t });
    });
    // The runtime's crash dumps: its crashpad handler writes one when the renderer crashes.
    const std::wstring reports = dir + L".sentry-native\\reports\\";
    each_file(reports, L"*.dmp", [&](const std::wstring& name, uint64_t t) {
        if (in_window(src, t)) items.push_back({ "renderer-crash/" + utf8(name), reports + name, Kind::Dump, t });
    });
    each_file(dir + L"screenshots\\", L"*.png", [&](const std::wstring& name, uint64_t t) {
        if (in_window(src, t))
            items.push_back({ "screenshots/" + utf8(name), dir + L"screenshots\\" + name, Kind::Binary, t });
    });
    // Crash logs other F4SE plugins write into the F4SE log folder when the
    // game crashes (crash-<time>.log), the newest few of the session.
    if (!s.f4se_logs.empty()) {
        std::vector<Item> foreign;
        each_file(s.f4se_logs, L"crash-*", [&](const std::wstring& name, uint64_t t) {
            const std::wstring l = lower(name);
            if ((EndsWith(l, L".log") || EndsWith(l, L".txt")) && in_window(src, t))
                foreign.push_back({ "crash-logs/" + utf8(name), s.f4se_logs + name, Kind::ForeignCrashLog, t });
        });
        std::sort(foreign.begin(), foreign.end(), [](const Item& a, const Item& b) { return a.mtime > b.mtime; });
        if (foreign.size() > kMaxForeignCrashLogs) foreign.resize(kMaxForeignCrashLogs);
        items.insert(items.end(), foreign.begin(), foreign.end());
    }
    return items;
}

// The plugin's exit and fault dumps of process `pid` in
// %LOCALAPPDATA%\CrashDumps (FO4Remix_<tag>_<pid>.dmp, FO4RemixGuard_<pid>_<n>.dmp).
void collect_diag_dumps(const Source& src, uint64_t pid, std::vector<Item>& items) {
    if (!pid) return;
    wchar_t local[MAX_PATH] = {};
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, SHGFP_TYPE_CURRENT, local)) || !local[0]) return;
    const std::wstring dumps = std::wstring(local) + L"\\CrashDumps\\";
    const std::wstring tag = FmtW(L"_%llu", static_cast<unsigned long long>(pid));
    each_file(dumps, L"FO4Remix*.dmp", [&](const std::wstring& name, uint64_t t) {
        const size_t at = name.find(tag);
        if (at == std::wstring::npos || !in_window(src, t)) return;
        const wchar_t next = at + tag.size() < name.size() ? name[at + tag.size()] : L'\0';
        if (next != L'.' && next != L'_') return;
        items.push_back({ "plugin-dumps/" + utf8(name), dumps + name, Kind::Dump, t });
    });
}

// A text file or dump streamed into the zip in pieces, with the user name
// scrubbed (text) or masked (dump). A file over `max` is left out.
bool add_scrubbed(ZipStore::writer& zip, const Item& item, const Scrub& s, uint64_t max) {
    const HANDLE in = CreateFileW(item.path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (in == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size = {};
    const bool text = item.kind != Kind::Dump;
    // "<user>" is longer than a short user name.
    bool ok = GetFileSizeEx(in, &size) && static_cast<uint64_t>(size.QuadPart) <= max &&
              zip.begin_entry(item.zip_name, ft(item.mtime), 2 * static_cast<uint64_t>(size.QuadPart) + 64);
    const size_t hold = text ? text_hold(s) : dump_hold(s);
    std::string buf, out;
    std::vector<char> piece(kPiece);
    // The size read now bounds the copy; a file still being written may end up
    // shorter.
    uint64_t left = ok ? static_cast<uint64_t>(size.QuadPart) : 0;
    const bool began = ok;
    while (ok) {
        DWORD got = 0;
        const DWORD want = static_cast<DWORD>((std::min)(static_cast<uint64_t>(kPiece), left));
        if (want && !ReadFile(in, piece.data(), want, &got, nullptr)) got = 0;
        left -= got;
        buf.append(piece.data(), got);
        const bool last = got == 0 || left == 0;
        const size_t limit = last ? buf.size() : (buf.size() > hold ? buf.size() - hold : 0);
        size_t done = 0;
        if (text) {
            out.clear();
            done = scrub_text(buf, limit, s, out);
            ok = zip.write_entry(out.data(), out.size());
        } else {
            mask_dump(buf, limit, s);
            done = limit;
            ok = zip.write_entry(buf.data(), done);
        }
        buf.erase(0, done);
        if (last) break;
    }
    CloseHandle(in);
    return began && zip.end_entry() && ok;
}

// Whether the file holds `needle`, read in pieces (a match may cross two).
bool file_holds(const std::wstring& path, const std::string& needle, bool& read) {
    read = false;
    const HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                 nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    read = true;
    bool found = false;
    std::string buf;
    std::vector<char> piece(kPiece);
    while (!found) {
        DWORD got = 0;
        if (!ReadFile(h, piece.data(), static_cast<DWORD>(piece.size()), &got, nullptr) || got == 0) break;
        buf.append(piece.data(), got);
        found = buf.find(needle) != std::string::npos;
        if (buf.size() > needle.size()) buf.erase(0, buf.size() - needle.size());
    }
    CloseHandle(h);
    return found;
}

// The release tag the session recorded, else the caller's.
std::string version_of(const Source& src, const Settings& s) {
    std::string v = json_string(src.json, "mod_version");
    if (v.empty()) v = s.version;
    for (char& c : v) {
        const bool keep = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '.' ||
                          c == '-' || c == '_';
        if (!keep) c = '_';
    }
    return v.empty() ? std::string("unknown") : v;
}

struct Ending {
    std::string end;
    std::string detail;
};

std::string exit_text(int64_t code) {
    const char* what = nullptr;
    switch (static_cast<uint32_t>(code)) {
    case 0xC0000409: what = "a fail-fast: the process stopped itself (a security check, an abort or a fatal runtime error)"; break;
    case 0xC0000005: what = "an access violation"; break;
    case 0xC00000FD: what = "a stack overflow"; break;
    case 0xC0000374: what = "heap corruption"; break;
    case 0xC0000017: what = "out of memory"; break;
    case 0xC000001D: what = "an illegal instruction"; break;
    case 0x40000015: what = "abort() or std::terminate"; break;
    default: break;
    }
    if (code > 0xFFFF)
        return what ? Fmt("0x%08X, %s", static_cast<uint32_t>(code), what) : Fmt("0x%08X", static_cast<uint32_t>(code));
    return std::to_string(code);
}

// `crash_logs`: the plugin's crash logs of the session, oldest first;
// `foreign`: other crash loggers' logs. `exit_code`: the process's, -1 when
// unknown.
Ending ending(const std::string& json, bool hang_dump, const std::vector<std::string>& crash_logs,
              const std::vector<std::string>& foreign, int64_t exit_code) {
    const std::string end = json_string(json, "end");
    const std::string code = exit_code < 0 ? std::string() : Fmt(" (process exit code %s)", exit_text(exit_code).c_str());
    std::string logs;
    if (!crash_logs.empty()) logs = crash_logs.back();
    if (!foreign.empty()) logs += (logs.empty() ? "" : " and ") + foreign.front();
    if (!logs.empty()) {
        // Without session.json the session's start is unknown, so the crash
        // logs may belong to an earlier session.
        if (json.empty())
            return { "unknown", Fmt("the session wrote no session.json; crash logs found (they may be older than "
                                    "the session): %s%s",
                                    logs.c_str(), code.c_str()) };
        if (end == "clean")
            return { "clean", Fmt("the process exited normally; %zu exception(s) went unhandled and another crash "
                                  "handler resumed the game (see %s)%s",
                                  crash_logs.size() + foreign.size(), logs.c_str(), code.c_str()) };
        return { "crash", Fmt("the game crashed: see %s%s", logs.c_str(), code.c_str()) };
    }
    if (end == "running") {
        // "no": the frames came back after the dump. Older session files do not say.
        if (hang_dump && json_string(json, "hung") != "no")
            return { "hang", "the game stopped presenting frames (a hang dump was written) and the process ended "
                             "without its exit step" + code };
        if (is_exception_exit(exit_code))
            return { "crash", "the process ended on an exception without a crash log" + code };
        if (exit_code == 0)
            return { "unknown", "the process exited (code 0) without the plugin seeing its exit: a fast exit by "
                                "another mod, or the session file was not updated" };
        return { "crash", "the process ended without its exit step: a crash, a forced kill, or a hang that ended it" +
                              code };
    }
    if (end == "clean") {
        const std::string how = json_string(json, "exit_api");
        return { "clean", Fmt("the process exited normally%s%s%s", how.empty() ? "" : " (", how.c_str(),
                              how.empty() ? "" : ")") + code };
    }
    return { "unknown", "the session wrote no session.json" + code };
}

// The session.json with its end state settled and what the runtime's log says
// about the renderer's shutdown added.
std::string archived_json(const std::string& json, const Ending& e, const std::string& renderer_clean,
                          const std::vector<std::string>& crash_logs, const std::vector<std::string>& foreign,
                          int64_t exit_code) {
    std::string body = json;
    // session.json has one field per line, "end" on its own.
    const size_t at = body.find("\n  \"end\": ");
    if (at != std::string::npos) {
        const size_t eol = body.find('\n', at + 1);
        body.erase(at, eol == std::string::npos ? std::string::npos : eol - at);
    }
    const size_t brace = body.find('{');
    const std::string rest =
        brace == std::string::npos ? std::string("\n  \"session_json\": false\n}\n") : body.substr(brace + 1);
    auto list = [](const std::vector<std::string>& v) {
        std::string s = "[";
        for (size_t i = 0; i < v.size(); i++) s += Fmt("%s\"%s\"", i ? ", " : "", json_escape(v[i]).c_str());
        return s + "]";
    };
    const std::string last =
        crash_logs.empty() ? std::string("null") : Fmt("\"%s\"", json_escape(crash_logs.back()).c_str());
    return Fmt("{\n  \"end\": \"%s\",\n  \"end_detail\": \"%s\",\n  \"crash_log\": %s,\n  \"crash_logs\": %s,\n"
               "  \"other_crash_logs\": %s,\n  \"renderer_clean_shutdown\": %s,\n  \"exit_code\": %s,",
               e.end.c_str(), json_escape(e.detail).c_str(), last.c_str(), list(crash_logs).c_str(),
               list(foreign).c_str(), renderer_clean.c_str(),
               exit_code < 0 ? "null" : std::to_string(exit_code).c_str()) +
           rest;
}

}  // namespace

Result zip(const Settings& s, const Request& r) {
    Result res;
    const Source& src = r.src;
    std::vector<Item> items = collect(src, s);

    bool hang_dump = false;
    uint64_t newest = 0;
    std::vector<std::pair<uint64_t, std::string>> crashes;
    std::vector<std::string> foreign;
    for (const Item& i : items) {
        if (i.kind == Kind::Dump) hang_dump = hang_dump || StartsWith(i.zip_name, "hang-");
        if (i.kind == Kind::CrashLog) crashes.emplace_back(i.mtime, i.zip_name);
        if (i.kind == Kind::ForeignCrashLog) foreign.push_back(i.zip_name);
        newest = (std::max)(newest, i.mtime);
    }
    std::sort(crashes.begin(), crashes.end());
    std::vector<std::string> crash_logs;
    for (const auto& c : crashes) crash_logs.push_back(c.second);
    const Ending e = ending(src.json, hang_dump, crash_logs, foreign, r.exit_code);
    res.end = e.end;
    // The plugin's exit and fault dumps help only when the session did not end cleanly.
    if (e.end != "clean") collect_diag_dumps(src, json_u64(src.json, "pid"), items);

    // The runtime writes "[Session] clean shutdown" into its log when it shuts
    // down normally. A runtime that found remix-dxvk.log still open in another
    // process wrote remix-dxvk.<process id>.log, the newest of which is read.
    std::string renderer_clean = "null";
    {
        std::wstring rt = src.dir + L"remix-dxvk.prev.log";
        uint64_t newest_pid = 0;
        for (const std::wstring& pid : pid_logs(src.dir, L"remix-dxvk", L".prev.log")) {
            const uint64_t t = mtime(src.dir + pid);
            if (own_log_of(src, t) && t > newest_pid) {
                newest_pid = t;
                rt = src.dir + pid;
            }
        }
        bool read = false;
        if (own_log_of(src, mtime(rt))) {
            const bool found = file_holds(rt, "[Session] clean shutdown", read);
            if (read) renderer_clean = found ? "true" : "false";
        }
    }

    const std::string version = version_of(src, s);
    const uint64_t start = src.start ? src.start : newest;
    res.name = Fmt("%s%s_%s.zip", utf8(kZipPrefix).c_str(), version.c_str(),
                   start ? local_text(start, true).c_str() : "unknown");
    const std::wstring adir = s.logs + L"archive\\";
    CreateDirectoryW(adir.c_str(), nullptr);
    res.path = adir + wide(res.name);
    const std::wstring tmp_path = res.path + L".tmp";

    const Scrub scrub = s.scrub_user_name ? make_scrub() : Scrub{};
    ZipStore::writer zip;
    if (r.deadline_ms) zip.set_deadline(r.deadline_ms);
    if (!zip.open(tmp_path)) {
        res.warn = true;
        res.line = Fmt("could not create rtx-remix\\logs\\archive\\%s (error %lu): %s is not archived", res.name.c_str(),
                       GetLastError(), r.what);
        return res;
    }

    uint32_t skipped = 0;
    std::string json;
    scrub_text(archived_json(src.json, e, renderer_clean, crash_logs, foreign, r.exit_code), SIZE_MAX, scrub, json);
    if (!zip.add("session.json", json.data(), json.size(), ft(start ? start : now_ft()))) skipped++;
    for (const Item& i : items) {
        if (zip.timed_out()) break;
        bool ok = false;
        if (i.kind == Kind::Binary)
            // Screenshots are PNGs, compressed already.
            ok = zip.add_file(i.zip_name, i.path, ZipStore::Method::Store);
        else if (s.scrub_user_name)
            // A dump is copied only with the user name masked.
            ok = add_scrubbed(zip, i, scrub, i.kind == Kind::Dump ? kMaxDump : kMaxText);
        else
            ok = zip.add_file(i.zip_name, i.path, ZipStore::Method::Deflate);
        if (!ok) skipped++;
    }
    const size_t entries = zip.entries();
    const uint64_t bytes = zip.bytes();
    const uint64_t raw = zip.raw_bytes();
    const bool timed_out = zip.timed_out();
    if (timed_out || !zip.close() || !MoveFileExW(tmp_path.c_str(), res.path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        const DWORD error = GetLastError();
        zip.close();
        DeleteFileW(tmp_path.c_str());
        res.warn = true;
        res.line = timed_out ? Fmt("rtx-remix\\logs\\archive\\%s was not done in time: %s is not archived yet",
                                   res.name.c_str(), r.what)
                             : Fmt("writing rtx-remix\\logs\\archive\\%s failed (error %lu): %s is not archived",
                                   res.name.c_str(), error, r.what);
        return res;
    }
    res.ok = true;
    res.warn = e.end != "clean";
    res.line = Fmt("%s (release %s, started %s): ended %s (%s); renderer shut down cleanly: %s | archived to "
                   "rtx-remix\\logs\\archive\\%s: %zu files, %.1f MiB (%.1f MiB unpacked)%s%s",
                   r.what, version.c_str(), start ? local_text(start).c_str() : "unknown", e.end.c_str(),
                   e.detail.c_str(), renderer_clean == "null" ? "unknown (no runtime log)" : renderer_clean.c_str(),
                   res.name.c_str(), entries, static_cast<double>(bytes) / (1024.0 * 1024.0),
                   static_cast<double>(raw) / (1024.0 * 1024.0),
                   skipped ? Fmt(", %u files could not be added", skipped).c_str() : "",
                   s.scrub_user_name ? ", user name scrubbed" : "");
    return res;
}

void prune(const std::wstring& archive_dir, int keep) {
    std::vector<std::pair<uint64_t, std::wstring>> zips;
    each_file(archive_dir, (std::wstring(kZipPrefix) + L"*.zip").c_str(),
              [&](const std::wstring& name, uint64_t t) { zips.emplace_back(zip_time(name, t), name); });
    std::sort(zips.begin(), zips.end(), [](const std::pair<uint64_t, std::wstring>& a,
                                           const std::pair<uint64_t, std::wstring>& b) { return a.first > b.first; });
    for (size_t i = static_cast<size_t>((std::max)(keep, 1)); i < zips.size(); i++)
        DeleteFileW((archive_dir + zips[i].second).c_str());
    // A zip left half-written by a crash during archiving. One being written
    // now is open without delete sharing and stays.
    each_file(archive_dir, L"*.tmp", [&](const std::wstring& name, uint64_t) { DeleteFileW((archive_dir + name).c_str()); });
}

void remove_archived(const std::wstring& dir, uint64_t cutoff) {
    for (const wchar_t* pattern : { L"hang-*.dmp", L"crash-*.txt" })
        each_file(dir, pattern, [&](const std::wstring& name, uint64_t t) {
            if (t < cutoff) DeleteFileW((dir + name).c_str());
        });
    const std::wstring shots = dir + L"screenshots\\";
    each_file(shots, L"*.png", [&](const std::wstring& name, uint64_t t) {
        if (t < cutoff) DeleteFileW((shots + name).c_str());
    });
}

std::wstring held_folder(const std::wstring& logs, uint64_t start) {
    return logs + kHeldDir + FmtW(L"%020llu", static_cast<unsigned long long>(start ? start : now_ft())) + L"\\";
}

HANDLE mark_zipping(const std::wstring& held) {
    const std::wstring folder = held.substr(0, held.size() - 1);
    CreateDirectoryW(folder.substr(0, folder.find_last_of(L'\\')).c_str(), nullptr);
    return CreateFileW((folder + kZippingSuffix).c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS,
                       FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
}

bool zipping(const std::wstring& held) {
    return exists(held.substr(0, held.size() - 1) + kZippingSuffix);
}

bool move_aside(const std::wstring& from, const std::wstring& to) {
    if (!exists(from)) return false;
    if (MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING)) return true;
    const DWORD error = GetLastError();
    return (error == ERROR_SHARING_VIOLATION || error == ERROR_ACCESS_DENIED) && CopyFileW(from.c_str(), to.c_str(), FALSE);
}

void copy_f4se_logs(const std::wstring& f4se_logs, const std::wstring& dir, uint64_t since) {
    if (f4se_logs.empty()) return;
    for (const wchar_t* name : kF4seLogs) {
        const std::wstring from = f4se_logs + name + L".log";
        const uint64_t t = mtime(from);
        if (!t || (since && t + kSlack < since)) continue;
        CopyFileW(from.c_str(), (dir + name + L".prev.log").c_str(), FALSE);
    }
}

void hold_current(const std::wstring& logs, const std::wstring& held, uint64_t end, const std::wstring& f4se_logs,
                  uint64_t start) {
    CreateDirectoryW((logs + kHeldDir).c_str(), nullptr);
    CreateDirectoryW(held.c_str(), nullptr);
    for (const wchar_t* name : kLogs) {
        move_aside(logs + name + L".log", held + name + L".prev.log");
        for (const std::wstring& pid : pid_logs(logs, name, L".log"))
            move_aside(logs + pid, held + pid.substr(0, pid.size() - 4) + L".prev.log");
    }
    copy_f4se_logs(f4se_logs, held, start);
    move_aside(logs + L"session.json", held + L"session.prev.json");
    for (const Sidecar& sc : kSidecars) move_aside(logs + sc.now, held + sc.prev);
    MoveFileExW((logs + L"config").c_str(), (held + L"config.prev").c_str(), 0);
    write_file(held + kHeldEnd, std::to_string(end));
}

void unhold(const std::wstring& held, const std::wstring& logs) {
    each_file(held, L"*", [&](const std::wstring& name, uint64_t) {
        if (name != kHeldEnd) MoveFileExW((held + name).c_str(), (logs + name).c_str(), MOVEFILE_REPLACE_EXISTING);
    });
    if (exists(held + L"config.prev")) {
        remove_tree(logs + L"config.prev");
        MoveFileExW((held + L"config.prev").c_str(), (logs + L"config.prev").c_str(), 0);
    }
    remove_tree(held);
}

bool is_exception_exit(int64_t code) {
    return code >= 0xC0000000ll && code <= 0xFFFFFFFFll;
}

uint64_t zip_time(const std::wstring& name, uint64_t modified) {
    // YYYY-MM-DD_HH-MM-SS is 19 characters.
    auto digits = [&](size_t at, size_t count) {
        for (size_t i = at; i < at + count; i++)
            if (name[i] < L'0' || name[i] > L'9') return false;
        return true;
    };
    auto number = [&](size_t at, size_t count) {
        WORD v = 0;
        for (size_t i = at; i < at + count; i++) v = static_cast<WORD>(v * 10 + (name[i] - L'0'));
        return v;
    };
    for (size_t at = name.size() < 19 ? 0 : name.size() - 19 + 1; at-- > 0;) {
        if (at + 19 > name.size()) continue;
        if (!digits(at, 4) || name[at + 4] != L'-' || !digits(at + 5, 2) || name[at + 7] != L'-' || !digits(at + 8, 2) ||
            name[at + 10] != L'_' || !digits(at + 11, 2) || name[at + 13] != L'-' || !digits(at + 14, 2) ||
            name[at + 16] != L'-' || !digits(at + 17, 2))
            continue;
        SYSTEMTIME local = {}, utc = {};
        local.wYear = number(at, 4);
        local.wMonth = number(at + 5, 2);
        local.wDay = number(at + 8, 2);
        local.wHour = number(at + 11, 2);
        local.wMinute = number(at + 14, 2);
        local.wSecond = number(at + 17, 2);
        FILETIME f;
        if (TzSpecificLocalTimeToSystemTime(nullptr, &local, &utc) && SystemTimeToFileTime(&utc, &f)) return ft64(f);
        break;
    }
    return modified;
}

// ---- Who zips ----

HANDLE take_lock(const std::wstring& logs) {
    return CreateFileW((logs + kLockFile).c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS,
                       FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
}

HANDLE mark_reporter_busy(const std::wstring& logs) {
    return CreateFileW((logs + kReporterBusyFile).c_str(), GENERIC_READ | GENERIC_WRITE,
                       FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS,
                       FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
}

bool reporter_busy(const std::wstring& logs) {
    return exists(logs + kReporterBusyFile);
}

void mark_archived(const std::wstring& logs, uint64_t start, const std::string& name, const std::string& end) {
    write_file(logs + kArchivedFile, Fmt("%llu\n%s\n%s\n", static_cast<unsigned long long>(start), name.c_str(),
                                         end.c_str()));
}

std::string archived(const std::wstring& logs, uint64_t start, std::string* end) {
    const std::wstring path = logs + kArchivedFile;
    std::string text;
    if (!start || !read_file(path, text, 4096)) return {};
    const size_t eol = text.find('\n');
    if (eol == std::string::npos || _strtoui64(text.c_str(), nullptr, 10) != start) return {};
    std::string rest = text.substr(eol + 1);
    const size_t eol2 = rest.find('\n');
    std::string name = rest.substr(0, eol2);
    std::string how = eol2 == std::string::npos ? std::string() : rest.substr(eol2 + 1);
    while (!name.empty() && (name.back() == '\n' || name.back() == '\r')) name.pop_back();
    while (!how.empty() && (how.back() == '\n' || how.back() == '\r')) how.pop_back();
    const uint64_t at = mtime(path);
    bool newer = false;
    for (const wchar_t* pattern : { L"crash-*.txt", L"hang-*.dmp" })
        each_file(logs, pattern, [&](const std::wstring&, uint64_t t) { newer = newer || t > at; });
    if (newer) return {};
    if (end) *end = how;
    return name;
}

// ---- Files ----

void each_file(const std::wstring& dir, const wchar_t* pattern,
               const std::function<void(const std::wstring& name, uint64_t mtime)>& f) {
    WIN32_FIND_DATAW fd;
    const HANDLE h = FindFirstFileW((dir + pattern).c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) f(std::wstring(fd.cFileName), ft64(fd.ftLastWriteTime));
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

std::vector<std::wstring> folders(const std::wstring& dir) {
    std::vector<std::wstring> out;
    WIN32_FIND_DATAW fd;
    const HANDLE h = FindFirstFileW((dir + L"*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        const std::wstring name = fd.cFileName;
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && name != L"." && name != L"..") out.push_back(name);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    std::sort(out.begin(), out.end());
    return out;
}

void remove_tree(const std::wstring& dir) {
    std::wstring d = dir;
    if (!d.empty() && d.back() != L'\\') d += L'\\';
    if (!exists(d)) return;
    for (const std::wstring& sub : folders(d)) remove_tree(d + sub + L"\\");
    each_file(d, L"*", [&](const std::wstring& name, uint64_t) {
        const std::wstring p = d + name;
        SetFileAttributesW(p.c_str(), FILE_ATTRIBUTE_NORMAL);
        DeleteFileW(p.c_str());
    });
    RemoveDirectoryW(d.substr(0, d.size() - 1).c_str());
}

bool is_pid_log(const std::wstring& name, const wchar_t* base, const wchar_t* suffix) {
    const std::wstring l = lower(name);
    const std::wstring head = lower(std::wstring(base)) + L".";
    const std::wstring tail = lower(std::wstring(suffix));
    if (l.size() <= head.size() + tail.size() || !StartsWith(l, head.c_str()) || !EndsWith(l, tail.c_str())) return false;
    for (size_t i = head.size(); i < l.size() - tail.size(); i++)
        if (l[i] < L'0' || l[i] > L'9') return false;
    return true;
}

std::vector<std::wstring> pid_logs(const std::wstring& dir, const wchar_t* base, const wchar_t* suffix) {
    std::vector<std::wstring> out;
    each_file(dir, (std::wstring(base) + L".*" + suffix).c_str(), [&](const std::wstring& name, uint64_t) {
        if (is_pid_log(name, base, suffix)) out.push_back(name);
    });
    return out;
}

// ---- Where the files really are ----

std::wstring final_path(const std::wstring& path) {
    const HANDLE h = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                 nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return path;
    wchar_t buf[1024] = {};
    const DWORD n = GetFinalPathNameByHandleW(h, buf, static_cast<DWORD>(sizeof(buf) / sizeof(buf[0])),
                                              FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    CloseHandle(h);
    if (n == 0 || n >= sizeof(buf) / sizeof(buf[0])) return path;
    std::wstring out(buf, n);
    if (StartsWith(out, L"\\\\?\\UNC\\")) out = L"\\\\" + out.substr(8);
    else if (StartsWith(out, L"\\\\?\\")) out = out.substr(4);
    return out;
}

bool vfs_loaded() {
    return GetModuleHandleW(L"usvfs_x64.dll") != nullptr;
}

std::wstring real_path(const std::wstring& path, bool& unknown) {
    unknown = vfs_loaded();
    return unknown ? path : final_path(path);
}

}  // namespace SessionZip
}  // namespace Report
