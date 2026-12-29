// FO4RTX-Setup.exe: checks the downloaded parts of a release, downloads the missing ones when the release has a direct address, and joins them into one
// zip laid out for Vortex (or a manual install) or for Mod Organizer 2 with Root Builder. The packed files are copied as they are, so nothing is
// compressed again. The parts are listed in parts.txt, which the build puts into the program (docs/setup-program.md).
// Without a window, for tests and scripts: /make vortex|mo2 [/parts <folder>] [/out <folder>], /check <zip>, /version. Exit code 0 when all is well.
#include <windows.h>
#include <bcrypt.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <winhttp.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "resource.h"
#include "version.h"

namespace {

struct Part {
  std::wstring name;
  uint64_t size = 0;
  std::string sha256;
};

struct Made {
  std::string name;  // "vortex" or "mo2"
  uint64_t size = 0;
  std::string sha256;
};

struct Release {
  std::wstring zipName;  // the start of the finished zip's name
  std::wstring page;     // where a person downloads the parts
  std::wstring direct;   // address in front of a part's name, empty when the program cannot download by itself
  std::vector<Part> parts;
  std::vector<Made> made;  // what the finished zips have to be: the same parts always give the same zip
};

struct Failure : std::runtime_error { using std::runtime_error::runtime_error; };
struct ConnectionLost : Failure { using Failure::Failure; };  // worth another try
struct Cancelled {};

constexpr const wchar_t* kReportName = L"FO4RTX-Setup-report.txt";

std::atomic<bool> g_cancel{false};

std::wstring widen(const std::string& s) {
  const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
  std::wstring w(size_t(n), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), n);
  return w;
}

std::string narrow(const std::wstring& w) {
  const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr);
  std::string s(size_t(n), '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), s.data(), n, nullptr, nullptr);
  return s;
}

// The list inside the program: "zip <name>", "page <address>", "direct <address>", "part <name> <bytes> <sha256>",
// "made vortex|mo2 <bytes> <sha256>".
Release readRelease() {
  const HRSRC found = FindResourceW(nullptr, MAKEINTRESOURCEW(IDR_PARTS), RT_RCDATA);
  const HGLOBAL loaded = found ? LoadResource(nullptr, found) : nullptr;
  if (!loaded) throw Failure("The list of parts is missing in this program.");
  const std::string text(static_cast<const char*>(LockResource(loaded)), SizeofResource(nullptr, found));
  Release r;
  for (size_t at = 0; at < text.size();) {
    const size_t end = std::min(text.find('\n', at), text.size());
    std::string line = text.substr(at, end - at);
    at = end + 1;
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
    const size_t space = line.find(' ');
    if (line.empty() || line[0] == '#' || space == std::string::npos) continue;
    const std::string key = line.substr(0, space), value = line.substr(space + 1);
    if (key == "zip") r.zipName = widen(value);
    else if (key == "page") r.page = widen(value);
    else if (key == "direct") r.direct = widen(value);
    else if (key == "part" || key == "made") {
      char name[256] = {}, sha[65] = {};
      unsigned long long size = 0;
      if (sscanf_s(value.c_str(), "%255s %llu %64s", name, unsigned(sizeof(name)), &size, sha, unsigned(sizeof(sha))) != 3 || strlen(sha) != 64)
        throw Failure("The list of parts in this program cannot be read.");
      if (key == "made") r.made.push_back({name, size, sha});
      else r.parts.push_back({widen(name), size, sha});
    }
  }
  if (r.zipName.empty() || r.parts.empty()) throw Failure("The list of parts in this program is empty.");
  return r;
}

// "Access is denied. (Windows error 5)"
std::string windowsError(DWORD code) {
  wchar_t text[512] = {};
  DWORD n = FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, code, 0, text, 512, nullptr);
  while (n && (text[n - 1] == L'\r' || text[n - 1] == L'\n' || text[n - 1] == L' ')) text[--n] = 0;
  return narrow(text) + (n ? " " : "") + "(Windows error " + std::to_string(code) + ")";
}

class File {
public:
  File(const std::wstring& path, bool write, bool append = false) : m_path(path) {
    m_handle = CreateFileW(path.c_str(), write ? GENERIC_WRITE : GENERIC_READ, FILE_SHARE_READ, nullptr,
                           write ? (append ? OPEN_ALWAYS : CREATE_ALWAYS) : OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (m_handle == INVALID_HANDLE_VALUE) throw Failure("Cannot open " + narrow(path) + ": " + windowsError(GetLastError()));
    if (append) seek(size());
  }
  ~File() { close(); }
  File(const File&) = delete;
  File& operator=(const File&) = delete;
  void close() {
    if (m_handle != INVALID_HANDLE_VALUE) CloseHandle(m_handle);
    m_handle = INVALID_HANDLE_VALUE;
  }
  uint64_t size() const {
    LARGE_INTEGER n{};
    GetFileSizeEx(m_handle, &n);
    return uint64_t(n.QuadPart);
  }
  void seek(uint64_t to) {
    LARGE_INTEGER n;
    n.QuadPart = LONGLONG(to);
    if (!SetFilePointerEx(m_handle, n, nullptr, FILE_BEGIN)) throw Failure("Cannot read " + narrow(m_path) + ": " + windowsError(GetLastError()));
  }
  size_t readSome(void* to, size_t n) {
    DWORD got = 0;
    if (!ReadFile(m_handle, to, DWORD(n), &got, nullptr)) throw Failure("Cannot read " + narrow(m_path) + ": " + windowsError(GetLastError()));
    return got;
  }
  void read(void* to, size_t n) {
    if (readSome(to, n) != n) throw Failure(narrow(m_path) + " ends too early.");
  }
  void write(const void* from, size_t n) {
    DWORD put = 0;
    if (!WriteFile(m_handle, from, DWORD(n), &put, nullptr) || put != n) {
      const DWORD error = GetLastError();
      throw Failure(error == ERROR_DISK_FULL ? "The drive is full." : "Cannot write " + narrow(m_path) + ": " + windowsError(error));
    }
  }
  // Everything has to be on the drive, not only in memory.
  void flush() {
    if (!FlushFileBuffers(m_handle)) throw Failure("Cannot write " + narrow(m_path) + ": " + windowsError(GetLastError()));
  }

private:
  std::wstring m_path;
  HANDLE m_handle = INVALID_HANDLE_VALUE;
};

std::wstring programFolder() {
  std::wstring path(32768, L'\0');
  path.resize(GetModuleFileNameW(nullptr, path.data(), DWORD(path.size())));
  return path.substr(0, path.find_last_of(L'\\'));
}

// The report a person can send when something goes wrong: a text file beside this program, or in the temp folder when that one cannot be written.
// The name of the person's own folder is left out.
std::wstring g_report;

void report(const std::string& line) {
  if (g_report.empty()) return;
  std::string text = line;
  wchar_t home[MAX_PATH] = {};
  if (const DWORD n = GetEnvironmentVariableW(L"USERPROFILE", home, MAX_PATH); n > 3 && n < MAX_PATH) {
    const std::string own = narrow(home);
    for (size_t at; (at = text.find(own)) != std::string::npos;) text.replace(at, own.size(), "<my folder>");
  }
  SYSTEMTIME t;
  GetLocalTime(&t);
  char stamp[40];
  sprintf_s(stamp, "%04u-%02u-%02u %02u:%02u:%02u  ", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
  text = stamp + text + "\r\n";
  const HANDLE f = CreateFileW(g_report.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f == INVALID_HANDLE_VALUE) return;
  DWORD put = 0;
  WriteFile(f, text.data(), DWORD(text.size()), &put, nullptr);
  CloseHandle(f);
}

void startReport() {
  wchar_t temp[MAX_PATH + 1] = {};
  GetTempPathW(MAX_PATH, temp);
  for (const std::wstring& path : {programFolder() + L"\\" + kReportName, std::wstring(temp) + kReportName}) {
    const HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) continue;
    // Earlier tries stay in the report, up to a size that fits into a message.
    LARGE_INTEGER size{};
    if (GetFileSizeEx(f, &size) && size.QuadPart > (256 << 10)) SetEndOfFile(f);
    CloseHandle(f);
    g_report = path;
    break;
  }
  DWORD bytes = 64;
  wchar_t build[32] = L"?";
  RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", L"CurrentBuildNumber", RRF_RT_REG_SZ, nullptr, build, &bytes);
  report(std::string("---- FO4RTX-Setup ") + SETUP_VERSION + ", Windows build " + narrow(build));
}

void reportFolder(const std::wstring& folder) {
  wchar_t root[MAX_PATH + 1] = {}, system[32] = {};
  ULARGE_INTEGER free{};
  GetVolumePathNameW(folder.c_str(), root, MAX_PATH);
  GetVolumeInformationW(root, nullptr, 0, nullptr, nullptr, nullptr, system, 32);
  GetDiskFreeSpaceExW(folder.c_str(), &free, nullptr, nullptr);
  report("Folder " + narrow(folder) + " on a " + narrow(system) + " drive (type " + std::to_string(GetDriveTypeW(root)) + "), " + std::to_string(free.QuadPart / 1000000) + " MB free");
}

constexpr size_t kBlock = 4u << 20;
using Progress = std::function<void(uint64_t done, uint64_t total)>;

void checkCancel() {
  if (g_cancel) throw Cancelled{};
}

class Sha256 {
public:
  Sha256() {
    if (BCryptOpenAlgorithmProvider(&m_algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0 || BCryptCreateHash(m_algorithm, &m_hash, nullptr, 0, nullptr, 0, 0) < 0) {
      close();
      throw Failure("Windows could not start the check of the files.");
    }
  }
  ~Sha256() { close(); }
  Sha256(const Sha256&) = delete;
  Sha256& operator=(const Sha256&) = delete;
  void add(const void* from, size_t n) {
    if (BCryptHashData(m_hash, static_cast<PUCHAR>(const_cast<void*>(from)), ULONG(n), 0) < 0) throw Failure("Windows could not check the files.");
  }
  std::string text() {
    uint8_t digest[32];
    if (BCryptFinishHash(m_hash, digest, sizeof(digest), 0) < 0) throw Failure("Windows could not check the files.");
    std::string s;
    for (uint8_t b : digest) {
      s += "0123456789abcdef"[b >> 4];
      s += "0123456789abcdef"[b & 15];
    }
    return s;
  }

private:
  void close() {
    if (m_hash) BCryptDestroyHash(m_hash);
    if (m_algorithm) BCryptCloseAlgorithmProvider(m_algorithm, 0);
  }
  BCRYPT_ALG_HANDLE m_algorithm = nullptr;
  BCRYPT_HASH_HANDLE m_hash = nullptr;
};

// Reads past the memory cache of Windows, so that the check sees what is really on the drive.
std::string sha256Of(const std::wstring& path, const Progress& progress) {
  const HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_NO_BUFFERING | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
  if (f == INVALID_HANDLE_VALUE) throw Failure("Cannot open " + narrow(path) + ": " + windowsError(GetLastError()));
  std::unique_ptr<void, void (*)(void*)> closeFile(f, [](void* h) { CloseHandle(h); });
  // Memory from VirtualAlloc starts at a page, as reading without the cache needs it.
  std::unique_ptr<void, void (*)(void*)> block(VirtualAlloc(nullptr, kBlock, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE), [](void* m) { VirtualFree(m, 0, MEM_RELEASE); });
  if (!block) throw Failure("Not enough memory.");
  LARGE_INTEGER total{};
  GetFileSizeEx(f, &total);
  Sha256 hash;
  for (uint64_t done = 0; done < uint64_t(total.QuadPart);) {
    checkCancel();
    DWORD n = 0;
    if (!ReadFile(f, block.get(), DWORD(kBlock), &n, nullptr) || !n) throw Failure("Cannot read " + narrow(path) + ": " + windowsError(GetLastError()));
    hash.add(block.get(), n);
    progress(done += n, uint64_t(total.QuadPart));
  }
  return hash.text();
}

uint64_t fileSize(const std::wstring& path) {
  WIN32_FILE_ATTRIBUTE_DATA d;
  if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &d) || (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return UINT64_MAX;
  return (uint64_t(d.nFileSizeHigh) << 32) | d.nFileSizeLow;
}

// ---- the zip files ----

struct Entry {
  std::string name;
  size_t part = 0;
  uint16_t method = 0, time = 0, date = 0;
  uint32_t crc = 0, packed = 0, size = 0, offset = 0;
};

uint16_t u16(const uint8_t* p) { return uint16_t(p[0] | p[1] << 8); }
uint32_t u32(const uint8_t* p) { return uint32_t(u16(p)) | uint32_t(u16(p + 2)) << 16; }
void put16(std::vector<uint8_t>& o, uint16_t v) { o.push_back(uint8_t(v)); o.push_back(uint8_t(v >> 8)); }
void put32(std::vector<uint8_t>& o, uint32_t v) { put16(o, uint16_t(v)); put16(o, uint16_t(v >> 16)); }
void put64(std::vector<uint8_t>& o, uint64_t v) { put32(o, uint32_t(v)); put32(o, uint32_t(v >> 32)); }

// A zip holds positions from this one on, and this many files or more, only in the Zip64 fields. Windows, Vortex and Mod Organizer 2 read those too.
constexpr uint64_t kZip64From = 0xffffffffull;
constexpr size_t kZip64Files = 0xffffu;

std::vector<Entry> listZip(File& in, size_t part, const std::string& name) {
  const Failure bad(name + " is not a zip this program can read.");
  const uint64_t total = in.size();
  if (total < 22) throw bad;
  std::vector<uint8_t> tail(size_t(std::min<uint64_t>(total, 22 + 65535)));
  in.seek(total - tail.size());
  in.read(tail.data(), tail.size());
  size_t end = tail.size() - 22;
  while (u32(&tail[end]) != 0x06054b50u) {
    if (end-- == 0) throw bad;
  }
  const uint32_t count = u16(&tail[end + 10]), bytes = u32(&tail[end + 12]), start = u32(&tail[end + 16]);
  if (count == 0xffffu || start == 0xffffffffu || uint64_t(start) + bytes > total) throw bad;
  std::vector<uint8_t> list(bytes);
  in.seek(start);
  in.read(list.data(), list.size());
  std::vector<Entry> entries;
  for (size_t at = 0, i = 0; i < count; ++i) {
    if (at + 46 > list.size() || u32(&list[at]) != 0x02014b50u) throw bad;
    const uint8_t* h = &list[at];
    const size_t nameBytes = u16(h + 28), more = size_t(u16(h + 30)) + u16(h + 32);
    if (at + 46 + nameBytes + more > list.size() || (u16(h + 8) & 1)) throw bad;
    Entry e;
    e.name.assign(reinterpret_cast<const char*>(h + 46), nameBytes);
    e.part = part;
    e.method = u16(h + 10); e.time = u16(h + 12); e.date = u16(h + 14);
    e.crc = u32(h + 16); e.packed = u32(h + 20); e.size = u32(h + 24); e.offset = u32(h + 42);
    if (e.packed == 0xffffffffu || e.size == 0xffffffffu || e.offset == 0xffffffffu) throw bad;
    at += 46 + nameBytes + more;
    if (!e.name.empty() && e.name.back() != '/') entries.push_back(std::move(e));
  }
  return entries;
}

bool startsWith(const std::string& s, const char* with) { return s.rfind(with, 0) == 0; }

// The parts are laid out like the game folder. Mod Organizer 2 wants the contents of Data at the top and the game folder's files under Root, where Root
// Builder takes them from. Returns an empty name for a file that kind of zip does not have.
std::string placeInZip(const std::string& name, bool mo2) {
  if (!mo2) return name;
  if (startsWith(name, "Data/")) return name.substr(5);
  if (name == "FILES.txt" || name == "vortex_override_instructions.json") return {};
  if (startsWith(name, "Licenses/") || (name.find('/') == std::string::npos && (startsWith(name, "README") || startsWith(name, "CHANGELOG") || name == "VERSION.txt")))
    return name;
  return "Root/" + name;
}

using Say = std::function<void(const std::wstring&)>;

void joinParts(const Release& release, const std::vector<std::wstring>& paths, const std::wstring& target, bool mo2, const Say& say, const Progress& progress) {
  std::vector<std::unique_ptr<File>> parts;
  std::vector<Entry> entries;
  std::set<std::string> names;
  uint64_t total = 0, headers = 22 + 56 + 20;
  for (const std::wstring& path : paths) {
    parts.push_back(std::make_unique<File>(path, false));
    for (Entry& e : listZip(*parts.back(), parts.size() - 1, narrow(path))) {
      const std::string place = placeInZip(e.name, mo2);
      if (place.empty() || !names.insert(place).second) continue;  // a small file that several parts carry
      total += e.packed;
      headers += 30 + 46 + 12 + 2 * place.size();
      entries.push_back(std::move(e));
    }
  }
  report("Putting " + std::to_string(entries.size()) + " files together, " + std::to_string(total) + " bytes");
  ULARGE_INTEGER free{};
  const std::wstring folder = target.substr(0, target.find_last_of(L"\\/") + 1);
  if (GetDiskFreeSpaceExW(folder.c_str(), &free, nullptr, nullptr) && free.QuadPart < total + headers)
    throw Failure("Not enough free space: the zip needs " + std::to_string((total + headers) / 1000000 + 1) + " MB in " + narrow(folder) + ".");

  const std::wstring unfinished = target + L".unfinished";
  try {
    File out(unfinished, true);
    Sha256 written;
    const auto put = [&](const void* from, size_t n) {
      out.write(from, n);
      written.add(from, n);
    };
    std::vector<uint8_t> block(kBlock), list;
    uint64_t done = 0, at = 0;
    for (const Entry& e : entries) {
      File& in = *parts[e.part];
      const std::string place = placeInZip(e.name, mo2);
      uint8_t local[30];
      in.seek(e.offset);
      in.read(local, sizeof(local));
      if (u32(local) != 0x04034b50u) throw Failure("A part is damaged at " + e.name + ".");
      const uint64_t from = uint64_t(e.offset) + 30 + u16(local + 26) + u16(local + 28);
      if (from + e.packed > in.size()) throw Failure("A part is damaged at " + e.name + ".");
      in.seek(from);
      // Both headers hold the same fields. Bit 11: the name is UTF-8.
      std::vector<uint8_t> fields, header;
      put16(fields, 20); put16(fields, 0x0800); put16(fields, e.method); put16(fields, e.time); put16(fields, e.date);
      put32(fields, e.crc); put32(fields, e.packed); put32(fields, e.size); put16(fields, uint16_t(place.size())); put16(fields, 0);
      put32(header, 0x04034b50u);
      header.insert(header.end(), fields.begin(), fields.end());
      header.insert(header.end(), place.begin(), place.end());
      put(header.data(), header.size());
      // Only a file that starts beyond 4 GB gets a Zip64 field, so that a smaller zip stays the same as before.
      const bool beyond = at >= kZip64From;
      if (beyond) {
        fields[0] = 45;
        fields[fields.size() - 2] = 12;
      }
      put32(list, 0x02014b50u); put16(list, beyond ? 45 : 20);
      list.insert(list.end(), fields.begin(), fields.end());
      put16(list, 0); put16(list, 0); put16(list, 0); put32(list, 0); put32(list, beyond ? 0xffffffffu : uint32_t(at));
      list.insert(list.end(), place.begin(), place.end());
      if (beyond) {
        put16(list, 1); put16(list, 8); put64(list, at);
      }
      for (uint64_t left = e.packed; left;) {
        checkCancel();
        const size_t n = size_t(std::min<uint64_t>(left, block.size()));
        in.read(block.data(), n);
        put(block.data(), n);
        left -= n;
        progress(done += n, total);
      }
      at += header.size() + e.packed;
    }
    std::vector<uint8_t> end;
    if (at >= kZip64From || entries.size() >= kZip64Files) {
      put32(end, 0x06064b50u); put64(end, 44); put16(end, 45); put16(end, 45); put32(end, 0); put32(end, 0);
      put64(end, entries.size()); put64(end, entries.size()); put64(end, list.size()); put64(end, at);
      put32(end, 0x07064b50u); put32(end, 0); put64(end, at + list.size()); put32(end, 1);
    }
    const uint16_t files = uint16_t(std::min(entries.size(), kZip64Files));
    put32(end, 0x06054b50u); put16(end, 0); put16(end, 0); put16(end, files); put16(end, files);
    put32(end, uint32_t(list.size())); put32(end, uint32_t(std::min(at, kZip64From))); put16(end, 0);
    put(list.data(), list.size());
    put(end.data(), end.size());
    out.flush();
    out.close();
    const std::string expected = written.text();
    say(L"Checking the finished zip");
    const std::string found = sha256Of(unfinished, progress);
    report("Zip: " + std::to_string(entries.size()) + " files, " + std::to_string(fileSize(unfinished)) + " bytes, sha256 " + found);
    if (found != expected) {
      report("NOT the same as what was written: sha256 " + expected);
      throw Failure("The finished zip is damaged: the drive did not keep what was written. Try a folder on another drive.");
    }
    for (const Made& m : release.made) {
      if (m.name == (mo2 ? "mo2" : "vortex") && m.sha256 != found) throw Failure("The finished zip is not what it has to be. Please send us the report.");
    }
    if (!MoveFileExW(unfinished.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING))
      throw Failure("Cannot write " + narrow(target) + ". Is it open in another program? " + windowsError(GetLastError()));
  } catch (...) {
    DeleteFileW(unfinished.c_str());
    throw;
  }
}

// ---- downloads ----

struct HttpCloser {
  void operator()(void* h) const { WinHttpCloseHandle(h); }
};
using Http = std::unique_ptr<void, HttpCloser>;

// Downloads one part into the folder and goes on where an interrupted download stopped. The caller checks what arrived.
void downloadOnce(const std::wstring& address, const std::wstring& target, uint64_t size, const Progress& progress) {
  const std::wstring unfinished = target + L".unfinished";
  URL_COMPONENTS u{};
  u.dwStructSize = sizeof(u);
  wchar_t host[256] = {}, path[2048] = {};
  u.lpszHostName = host; u.dwHostNameLength = 256;
  u.lpszUrlPath = path; u.dwUrlPathLength = 2048;
  if (!WinHttpCrackUrl(address.c_str(), 0, 0, &u)) throw Failure("The download address cannot be read.");
  const auto lost = [](const char* where) {
    const DWORD code = GetLastError();
    report(std::string("Connection lost while ") + where + ", WinHTTP error " + std::to_string(code));
    return ConnectionLost("The download stopped. Check your connection and press the button again: it goes on where it stopped. You can also download the parts "
                          "in your browser and put them into the same folder.");
  };
  Http session(WinHttpOpen(L"FO4RTX-Setup/" SETUP_VERSION, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr, 0));
  if (!session) throw lost("starting");
  WinHttpSetTimeouts(session.get(), 30000, 30000, 30000, 60000);
  Http connection(WinHttpConnect(session.get(), host, u.nPort, 0));
  if (!connection) throw lost("starting");
  Http request(WinHttpOpenRequest(connection.get(), L"GET", path, nullptr, nullptr, nullptr, u.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0));
  if (!request) throw lost("starting");
  uint64_t have = fileSize(unfinished);
  if (have == UINT64_MAX || have >= size) have = 0;
  const std::wstring range = L"Range: bytes=" + std::to_wstring(have) + L"-";
  if (!WinHttpSendRequest(request.get(), have ? range.c_str() : nullptr, have ? DWORD(-1) : 0, nullptr, 0, 0, 0)) throw lost("connecting");
  if (!WinHttpReceiveResponse(request.get(), nullptr)) throw lost("waiting for the server");
  DWORD status = 0, bytes = sizeof(status);
  WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &bytes, nullptr);
  report("Server answered " + std::to_string(status) + ", " + std::to_string(have) + " of " + std::to_string(size) + " bytes were here already");
  if (status == 206) {
    // The answer has to go on exactly where the file ends: "bytes 1000-1999/2000".
    wchar_t text[128] = {};
    bytes = sizeof(text) - sizeof(wchar_t);
    unsigned long long from = 0;
    if (!WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_CONTENT_RANGE, nullptr, text, &bytes, nullptr) || swscanf_s(text, L"bytes %llu", &from) != 1 || from != have) {
      DeleteFileW(unfinished.c_str());
      throw ConnectionLost("The download server sent the wrong piece of the file.");
    }
  } else if (status == 416) {
    DeleteFileW(unfinished.c_str());
    throw ConnectionLost("The download server could not go on with the file.");
  } else if (status == 408 || status == 429 || status >= 500) {
    throw ConnectionLost("The download server is busy (error " + std::to_string(status) + "). Try again later, or download the parts in your browser.");
  } else if (status == 200) {
    have = 0;
  } else {
    throw Failure("The download server answered with error " + std::to_string(status) + ". Download the parts in your browser instead.");
  }
  {
    File out(unfinished, true, have > 0);
    std::vector<uint8_t> block(256u << 10);
    for (DWORD n = 0;;) {
      checkCancel();
      if (!WinHttpReadData(request.get(), block.data(), DWORD(block.size()), &n)) throw lost("downloading");
      if (!n) break;
      have += n;
      if (have > size) {
        out.close();
        DeleteFileW(unfinished.c_str());
        throw Failure("The file on the download server is not the expected one. Get the newest setup program from the download page.");
      }
      out.write(block.data(), n);
      progress(have, size);
    }
    if (have != size) {
      SetLastError(0);
      throw lost("downloading, the file ended too early");
    }
    out.flush();
  }
  if (!MoveFileExW(unfinished.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING)) throw Failure("Cannot write " + narrow(target) + ": " + windowsError(GetLastError()));
}

// Tries again by itself after a lost connection. Only tries that brought nothing new count, so a bad line still gets there.
void download(const std::wstring& address, const std::wstring& target, uint64_t size, const Say& say, const std::wstring& what, const Progress& progress) {
  const auto arrived = [&] {
    const uint64_t n = fileSize(target + L".unfinished");
    return n == UINT64_MAX ? 0 : n;
  };
  for (int failures = 0;;) {
    const uint64_t before = arrived();
    say(what);
    try {
      downloadOnce(address, target, size, progress);
      return;
    } catch (const ConnectionLost&) {
      failures = arrived() > before ? 1 : failures + 1;
      if (failures >= 5) throw;
      say(L"The connection was lost. Trying again in a moment");
      for (int i = 0; i < failures * 30; ++i) {
        checkCancel();
        Sleep(100);
      }
    }
  }
}

// ---- the work, shared by the window and the command line ----

// Before a long download: is there room for the missing parts and the zip?
void checkSpace(const Release& release, const std::wstring& parts, const std::wstring& out, bool mo2) {
  uint64_t missing = 0, zip = 0;
  for (const Part& p : release.parts) {
    zip += p.size;
    if (fileSize(parts + L"\\" + p.name) == p.size) continue;
    const uint64_t begun = fileSize(parts + L"\\" + p.name + L".unfinished");
    missing += p.size - (begun == UINT64_MAX ? 0 : std::min(begun, p.size));
  }
  for (const Made& m : release.made) {
    if (m.name == (mo2 ? "mo2" : "vortex")) zip = m.size;
  }
  // Said before a long download: such a drive takes no file of 4 GB or more.
  wchar_t root[MAX_PATH + 1] = {}, system[32] = {};
  GetVolumePathNameW(out.c_str(), root, MAX_PATH);
  if (zip >= kZip64From && GetVolumeInformationW(root, nullptr, 0, nullptr, nullptr, nullptr, system, 32) && startsWith(narrow(system), "FAT"))
    throw Failure("The finished zip is larger than 4 GB, and the drive of " + narrow(out) + " (" + narrow(system) + ") cannot hold such a file. Use a folder on another drive.");
  const auto room = [](const std::wstring& folder, uint64_t needed) {
    ULARGE_INTEGER free{};
    if (!GetDiskFreeSpaceExW(folder.c_str(), &free, nullptr, nullptr) || free.QuadPart >= needed) return;
    throw Failure("Not enough free space: " + std::to_string(needed / 1000000 + 1) + " MB are needed in " + narrow(folder) + ", " +
                  std::to_string(free.QuadPart / 1000000) + " MB are free.");
  };
  if (out == parts) {
    room(out, missing + zip);
  } else {
    room(parts, missing);
    room(out, zip);
  }
}

// Is this one of the finished zips, whole and undamaged? Returns the sentence for the person; damaged zips are a Failure.
std::wstring checkZip(const Release& release, const std::wstring& path, const Say& say, const Progress& progress) {
  const uint64_t size = fileSize(path);
  report("Checking the zip " + narrow(path) + ", " + (size == UINT64_MAX ? "which cannot be read" : std::to_string(size) + " bytes"));
  if (release.made.empty()) throw Failure("This setup program does not know what the finished zip has to be.");
  say(L"Checking the zip");
  const std::string found = sha256Of(path, progress);
  report("sha256 " + found);
  for (const Made& m : release.made) {
    if (m.sha256 != found) continue;
    report("It is right, made for " + m.name);
    return m.name == "mo2" ? L"This zip is fine. It is the one for Mod Organizer 2 (with Root Builder), not for Vortex."
                           : L"This zip is fine. It is the one for Vortex or a manual install, not for Mod Organizer 2.";
  }
  for (const Part& p : release.parts) {
    if (p.sha256 == found) throw Failure("This is only one of the parts, not the finished zip. Press the big button to make the zip.");
  }
  throw Failure("This zip is damaged, not complete, or from another version. Make it again with this program.");
}

// Returns the path of the finished zip.
std::wstring makeZip(const Release& release, const std::wstring& parts, const std::wstring& out, bool mo2, const Say& say, const Progress& progress) {
  std::vector<std::wstring> paths;
  report(std::string("Making the zip for ") + (mo2 ? "Mod Organizer 2" : "Vortex or a manual install"));
  reportFolder(parts);
  if (out != parts) reportFolder(out);
  checkSpace(release, parts, out, mo2);
  for (size_t i = 0; i < release.parts.size(); ++i) {
    const Part& p = release.parts[i];
    const std::wstring path = parts + L"\\" + p.name, number = std::to_wstring(i + 1) + L" of " + std::to_wstring(release.parts.size());
    for (int attempt = 1;; ++attempt) {
      const uint64_t have = fileSize(path);
      if (have != p.size) {
        report(narrow(p.name) + (have == UINT64_MAX ? " is missing" : " has " + std::to_string(have) + " bytes instead of " + std::to_string(p.size)));
        if (release.direct.empty())
          throw Failure(narrow(p.name) + (have == UINT64_MAX ? " is missing." : " is not complete. Download it again."));
        download(release.direct + p.name, path, p.size, say, L"Downloading part " + number, progress);
      }
      say(L"Checking part " + number);
      const std::string found = sha256Of(path, progress);
      report(narrow(p.name) + (found == p.sha256 ? " is right" : " is DAMAGED: sha256 " + found));
      if (found == p.sha256) break;
      // A damaged part is downloaded once more. Damaged again means that the drive, the memory or the connection is at fault.
      if (attempt == 2 || release.direct.empty() || !DeleteFileW(path.c_str()))
        throw Failure(narrow(p.name) + " is damaged or from another version. Delete it and download it again, or try a folder on another drive.");
    }
    paths.push_back(path);
  }
  const std::wstring target = out + L"\\" + release.zipName + (mo2 ? L"-MO2.zip" : L"-Vortex.zip");
  say(L"Putting the zip together");
  joinParts(release, paths, target, mo2, say, progress);
  report("Finished: " + narrow(target));
  return target;
}

// ---- the window ----

enum : UINT { WM_WORK_SAY = WM_APP + 1, WM_WORK_PROGRESS, WM_WORK_DONE };
enum : int { ID_VORTEX = 100, ID_MO2, ID_FOLDER, ID_PAGE, ID_MAKE, ID_SHOW, ID_CHECK, ID_COPY };

struct Window {
  HWND self = nullptr, intro = nullptr, vortex = nullptr, mo2 = nullptr, parts = nullptr, folder = nullptr, page = nullptr, status = nullptr, bar = nullptr, make = nullptr, show = nullptr, check = nullptr, copy = nullptr;
  HFONT font = nullptr;
  Release release;
  std::wstring where, finished;
  std::thread worker;
  bool working = false, closing = false, failed = false;
} g;

struct Result {
  std::wstring zip, good, error;  // the finished zip, or what a check found, or what went wrong
};

int scaled(int v) { return MulDiv(v, int(GetDpiForWindow(g.self)), 96); }

HWND add(const wchar_t* kind, const wchar_t* text, DWORD style, int x, int y, int w, int h, int id = 0) {
  const HWND c = CreateWindowExW(0, kind, text, WS_CHILD | WS_VISIBLE | style, scaled(x), scaled(y), scaled(w), scaled(h), g.self, HMENU(INT_PTR(id)), GetModuleHandleW(nullptr), nullptr);
  SendMessageW(c, WM_SETFONT, WPARAM(g.font), TRUE);
  return c;
}

bool showParts() {
  std::wstring text = L"Folder: " + g.where + L"\n";
  bool all = true;
  for (const Part& p : g.release.parts) {
    const uint64_t have = fileSize(g.where + L"\\" + p.name);
    const bool here = have == p.size;
    all &= here;
    text += L"\n" + p.name + L"  (" + std::to_wstring(p.size / 1000000) + L" MB):  " + (here ? L"downloaded" : have == UINT64_MAX ? L"missing" : L"not complete");
  }
  SetWindowTextW(g.parts, text.c_str());
  return all;
}

void refresh() {
  const bool all = showParts(), direct = !g.release.direct.empty();
  EnableWindow(g.make, g.working || all || direct);
  SetWindowTextW(g.make, g.working ? L"Cancel" : all ? L"Make the zip" : direct ? L"Download the parts and make the zip" : L"Make the zip");
  for (HWND c : {g.vortex, g.mo2, g.folder, g.page, g.check}) EnableWindow(c, !g.working);
  ShowWindow(g.show, g.finished.empty() ? SW_HIDE : SW_SHOW);
  ShowWindow(g.copy, g_report.empty() || g.working ? SW_HIDE : SW_SHOW);
  if (!g.working && g.finished.empty() && !g.failed)
    SetWindowTextW(g.status, all ? L"All parts are here." : direct ? L"Missing parts are downloaded into the folder above."
                                 : L"Open the download page, download the missing parts into the folder above, then come back here.");
}

// Puts the report on the clipboard as a file (Discord, a mail, a folder) and as text (everything else).
bool copyReport() {
  std::string text;
  try {
    File in(g_report, false);
    text.resize(size_t(std::min<uint64_t>(in.size(), 1u << 20)));
    in.read(text.data(), text.size());
  } catch (const Failure&) {
    return false;
  }
  const std::wstring wide = widen(text);
  if (!OpenClipboard(g.self)) return false;
  EmptyClipboard();
  const auto give = [](UINT format, const void* head, size_t headBytes, const void* body, size_t bodyBytes) {
    const HGLOBAL m = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, headBytes + bodyBytes + 2 * sizeof(wchar_t));
    uint8_t* to = m ? static_cast<uint8_t*>(GlobalLock(m)) : nullptr;
    if (!to) return false;
    if (headBytes) memcpy(to, head, headBytes);
    memcpy(to + headBytes, body, bodyBytes);
    GlobalUnlock(m);
    if (SetClipboardData(format, m)) return true;
    GlobalFree(m);
    return false;
  };
  DROPFILES files{};
  files.pFiles = sizeof(files);
  files.fWide = TRUE;
  const bool file = give(CF_HDROP, &files, sizeof(files), g_report.data(), g_report.size() * sizeof(wchar_t));
  const bool words = give(CF_UNICODETEXT, nullptr, 0, wide.data(), wide.size() * sizeof(wchar_t));
  CloseClipboard();
  return file || words;
}

void showInFolder(const std::wstring& path) {
  ShellExecuteW(g.self, nullptr, L"explorer.exe", (L"/select,\"" + path + L"\"").c_str(), nullptr, SW_SHOWNORMAL);
}

constexpr const wchar_t* kTitle = L"Fallout 4 RTX Remix setup " SETUP_VERSION;
constexpr const wchar_t* kCopied = L"Copied. Paste it (Ctrl+V) into a message to us on Discord.";

// The window for an error. "Copy the report" leaves it open and says what to do next.
void showError(const std::wstring& what) {
  enum : int { COPY = 1000, SHOW };
  const TASKDIALOG_BUTTON buttons[] = {{COPY, L"Copy the report"}, {SHOW, L"Show the report file"}};
  TASKDIALOGCONFIG c{};
  c.cbSize = sizeof(c);
  c.hwndParent = g.self;
  c.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_SIZE_TO_CONTENT;
  c.dwCommonButtons = TDCBF_CLOSE_BUTTON;
  c.pszWindowTitle = kTitle;
  c.pszMainIcon = TD_ERROR_ICON;
  c.pszMainInstruction = L"Something went wrong";
  c.pszContent = what.c_str();
  if (!g_report.empty()) {
    c.pButtons = buttons;
    c.cButtons = 2;
    c.nDefaultButton = COPY;
    c.pszFooter = L"If you need help, copy the report and send it to us on Discord. It does not hold any files of yours.";
  }
  c.pfCallback = [](HWND h, UINT message, WPARAM w, LPARAM, LONG_PTR) -> HRESULT {
    if (message != TDN_BUTTON_CLICKED || (w != COPY && w != SHOW)) return S_OK;
    if (w == SHOW) showInFolder(g_report);
    else SendMessageW(h, TDM_SET_ELEMENT_TEXT, TDE_FOOTER, LPARAM(copyReport() ? kCopied : L"The report could not be copied. Use \"Show the report file\" and send that file."));
    return S_FALSE;  // stays open
  };
  if (FAILED(TaskDialogIndirect(&c, nullptr, nullptr, nullptr))) MessageBoxW(g.self, what.c_str(), kTitle, MB_ICONERROR);
}

using Work = std::function<void(Result&, const Say&, const Progress&)>;

// Runs the work beside the window, keeps the computer awake for it, and turns every error into a sentence and a line in the report.
void startWork(Work work) {
  if (g.worker.joinable()) g.worker.join();
  g_cancel = false;
  g.finished.clear();
  g.failed = false;
  g.working = true;
  startReport();
  refresh();
  g.worker = std::thread([work = std::move(work), window = g.self] {
    SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED);
    auto result = std::make_unique<Result>();
    try {
      int last = -1;
      work(*result, [&](const std::wstring& s) { last = -1; PostMessageW(window, WM_WORK_SAY, 0, LPARAM(new std::wstring(s))); },
           [&](uint64_t done, uint64_t total) {
             const int now = total ? int(done * 1000 / total) : 0;
             if (now != last) PostMessageW(window, WM_WORK_PROGRESS, WPARAM(last = now), 0);
           });
    } catch (const Cancelled&) {
      report("Cancelled");
      result->good = L"Cancelled. What was downloaded stays, and the next try goes on from there.";
    } catch (const std::bad_alloc&) {
      report("FAILED: not enough memory");
      result->error = L"There is not enough free memory. Close other programs and try again.";
    } catch (const std::exception& e) {
      report(std::string("FAILED: ") + e.what());
      result->error = widen(e.what());
    }
    PostMessageW(window, WM_WORK_DONE, 0, LPARAM(result.release()));
  });
}

void startMaking() {
  const bool mo2 = SendMessageW(g.mo2, BM_GETCHECK, 0, 0) == BST_CHECKED;
  startWork([mo2, release = g.release, where = g.where](Result& r, const Say& say, const Progress& progress) { r.zip = makeZip(release, where, where, mo2, say, progress); });
}

void startChecking() {
  wchar_t path[32768] = {};
  OPENFILENAMEW o{};
  o.lStructSize = sizeof(o);
  o.hwndOwner = g.self;
  o.lpstrFilter = L"Zip files\0*.zip\0";
  o.lpstrFile = path;
  o.nMaxFile = 32768;
  o.lpstrInitialDir = g.where.c_str();
  o.lpstrTitle = L"Which zip do you want to check?";
  o.Flags = OFN_FILEMUSTEXIST | OFN_HIDEREADONLY | OFN_NOCHANGEDIR;
  if (!GetOpenFileNameW(&o)) return;
  startWork([zip = std::wstring(path), release = g.release](Result& r, const Say& say, const Progress& progress) { r.good = checkZip(release, zip, say, progress); });
}

void chooseFolder() {
  IFileOpenDialog* d = nullptr;
  if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&d)))) return;
  d->SetOptions(FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
  d->SetTitle(L"Choose the folder with the downloaded parts");
  IShellItem* item = nullptr;
  if (SUCCEEDED(d->Show(g.self)) && SUCCEEDED(d->GetResult(&item))) {
    PWSTR path = nullptr;
    if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
      g.where = path;
      g.finished.clear();
      g.failed = false;
      CoTaskMemFree(path);
    }
    item->Release();
  }
  d->Release();
  refresh();
}

LRESULT CALLBACK windowProc(HWND h, UINT message, WPARAM w, LPARAM l) {
  switch (message) {
  case WM_CTLCOLORSTATIC:
    SetBkMode(HDC(w), TRANSPARENT);
    return LRESULT(GetSysColorBrush(COLOR_WINDOW));
  case WM_ACTIVATE:  // parts may have arrived while the person was in the browser
    if (LOWORD(w) != WA_INACTIVE && g.make && !g.working) refresh();
    break;
  case WM_COMMAND:
    switch (LOWORD(w)) {
    case ID_FOLDER: chooseFolder(); break;
    case ID_PAGE: ShellExecuteW(h, L"open", g.release.page.c_str(), nullptr, nullptr, SW_SHOWNORMAL); break;
    case ID_MAKE:
      if (g.working) g_cancel = true;
      else startMaking();
      break;
    case ID_SHOW: showInFolder(g.finished); break;
    case ID_CHECK: startChecking(); break;
    case ID_COPY: SetWindowTextW(g.status, copyReport() ? kCopied : (L"The report could not be copied. It is this file: " + g_report).c_str()); break;
    }
    return 0;
  case WM_WORK_SAY: {
    std::unique_ptr<std::wstring> text(reinterpret_cast<std::wstring*>(l));
    SetWindowTextW(g.status, (*text + L"...").c_str());
    return 0;
  }
  case WM_WORK_PROGRESS: SendMessageW(g.bar, PBM_SETPOS, w, 0); return 0;
  case WM_WORK_DONE: {
    std::unique_ptr<Result> result(reinterpret_cast<Result*>(l));
    g.working = false;
    if (g.closing) {
      DestroyWindow(h);
      return 0;
    }
    g.finished = result->zip;
    g.failed = !result->error.empty() && !g.closing;
    refresh();
    const bool mo2 = SendMessageW(g.mo2, BM_GETCHECK, 0, 0) == BST_CHECKED;
    SendMessageW(g.bar, PBM_SETPOS, result->zip.empty() ? 0 : 1000, 0);
    if (!result->good.empty()) {
      SetWindowTextW(g.status, result->good.c_str());
      return 0;
    }
    SetWindowTextW(g.status, !result->error.empty() ? result->error.c_str()
      : mo2 ? L"Finished. In Mod Organizer 2, choose \"Install a new mod from an archive\" and pick the zip. You need the Root Builder plugin. The parts can be deleted."
            : L"Finished. In Vortex, drop the zip on the Mods page, install it and deploy. For a manual install, extract it into the game folder. The parts can be deleted.");
    if (g.failed) showError(result->error);
    return 0;
  }
  case WM_CLOSE:
    if (g.working) {
      g.closing = true;
      g_cancel = true;
      return 0;
    }
    break;
  case WM_DESTROY: PostQuitMessage(0); return 0;
  }
  return DefWindowProcW(h, message, w, l);
}

int showWindow(HINSTANCE instance) {
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_SYSTEM_AWARE);
  INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_PROGRESS_CLASS | ICC_STANDARD_CLASSES};
  InitCommonControlsEx(&controls);
  WNDCLASSW c{};
  c.lpfnWndProc = windowProc;
  c.hInstance = instance;
  c.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  c.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
  c.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
  c.lpszClassName = L"FO4RTXSetup";
  RegisterClassW(&c);
  const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
  g.self = CreateWindowExW(0, c.lpszClassName, kTitle, style, CW_USEDEFAULT, CW_USEDEFAULT, 100, 100, nullptr, nullptr, instance, nullptr);
  if (!g.self) return 1;
  NONCLIENTMETRICSW metrics{};
  metrics.cbSize = sizeof(metrics);
  SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0);
  g.font = CreateFontIndirectW(&metrics.lfMessageFont);
  const int list = 48 + 18 * int(g.release.parts.size());
  g.intro = add(L"STATIC", (L"This makes one zip of " + g.release.zipName + L" that you install with your mod manager.").c_str(), 0, 20, 16, 600, 20);
  add(L"STATIC", L"Which one do you use?", 0, 20, 46, 600, 20);
  g.vortex = add(L"BUTTON", L"Vortex, or a manual install", BS_AUTORADIOBUTTON | WS_TABSTOP | WS_GROUP, 20, 68, 280, 22, ID_VORTEX);
  g.mo2 = add(L"BUTTON", L"Mod Organizer 2 (with Root Builder)", BS_AUTORADIOBUTTON, 310, 68, 310, 22, ID_MO2);
  SendMessageW(g.vortex, BM_SETCHECK, BST_CHECKED, 0);
  g.parts = add(L"STATIC", L"", SS_NOPREFIX, 20, 104, 600, list);
  int y = 104 + list + 8;
  g.page = add(L"BUTTON", L"Open the download page", WS_TABSTOP | WS_GROUP, 20, y, 200, 30, ID_PAGE);
  g.folder = add(L"BUTTON", L"The parts are in another folder", WS_TABSTOP, 230, y, 230, 30, ID_FOLDER);
  g.check = add(L"BUTTON", L"Check a zip", WS_TABSTOP, 470, y, 150, 30, ID_CHECK);
  if (g.release.made.empty()) ShowWindow(g.check, SW_HIDE);
  if (g.release.page.empty()) ShowWindow(g.page, SW_HIDE);
  g.bar = add(PROGRESS_CLASSW, L"", 0, 20, y + 44, 600, 16);
  SendMessageW(g.bar, PBM_SETRANGE32, 0, 1000);
  g.status = add(L"STATIC", L"", SS_NOPREFIX, 20, y + 68, 600, 56);
  g.make = add(L"BUTTON", L"", BS_DEFPUSHBUTTON | WS_TABSTOP, 20, y + 130, 290, 34, ID_MAKE);
  g.show = add(L"BUTTON", L"Show the zip", WS_TABSTOP, 320, y + 130, 140, 34, ID_SHOW);
  g.copy = add(L"BUTTON", L"Copy the report", WS_TABSTOP, 470, y + 130, 150, 34, ID_COPY);
  ShowWindow(g.copy, SW_HIDE);
  RECT size{0, 0, scaled(640), scaled(y + 180)};
  AdjustWindowRectExForDpi(&size, style, FALSE, 0, GetDpiForWindow(g.self));
  SetWindowPos(g.self, nullptr, 0, 0, size.right - size.left, size.bottom - size.top, SWP_NOMOVE | SWP_NOZORDER);
  refresh();
  ShowWindow(g.self, SW_SHOWNORMAL);
  MSG m;
  while (GetMessageW(&m, nullptr, 0, 0) > 0) {
    if (IsDialogMessageW(g.self, &m)) continue;
    TranslateMessage(&m);
    DispatchMessageW(&m);
  }
  if (g.worker.joinable()) g.worker.join();
  return 0;
}

int commandLine(int count, wchar_t** words, const Release& release, const std::wstring& here) {
  std::wstring kind, parts = here, out, check;
  for (int i = 1; i + 1 < count; i += 2) {
    const std::wstring w = words[i];
    if (w == L"/make") kind = words[i + 1];
    else if (w == L"/parts") parts = words[i + 1];
    else if (w == L"/out") out = words[i + 1];
    else if (w == L"/check") check = words[i + 1];
  }
  const auto print = [](const std::wstring& s) {
    const std::string line = narrow(s) + "\r\n";
    DWORD n = 0;
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), line.data(), DWORD(line.size()), &n, nullptr);
  };
  if (count == 2 && std::wstring(words[1]) == L"/version") {
    print(widen(SETUP_VERSION));
    return 0;
  }
  if (check.empty() && kind != L"vortex" && kind != L"mo2") {
    print(L"/make vortex|mo2 [/parts <folder>] [/out <folder>], /check <zip>, /version");
    return 2;
  }
  try {
    startReport();
    if (!check.empty()) {
      print(checkZip(release, check, print, [](uint64_t, uint64_t) {}));
      return 0;
    }
    print(L"Made " + makeZip(release, parts, out.empty() ? parts : out, kind == L"mo2", print, [](uint64_t, uint64_t) {}));
    return 0;
  } catch (const std::exception& e) {
    report(std::string("FAILED: ") + e.what());
    print(widen(e.what()));
    return 1;
  }
}

}  // namespace

// The last words of the program when it crashes: a line in the report and a window that says where it is.
LONG WINAPI onCrash(EXCEPTION_POINTERS* e) {
  char line[96];
  sprintf_s(line, "CRASHED: error %08lX at +%llX", e->ExceptionRecord->ExceptionCode,
            static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(e->ExceptionRecord->ExceptionAddress) - reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr))));
  report(line);
  if (g.self) MessageBoxW(nullptr, (L"The setup program crashed. Please send us this file on Discord:\n" + g_report).c_str(), kTitle, MB_ICONERROR);
  return EXCEPTION_EXECUTE_HANDLER;
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
  if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE))) return 1;
  SetUnhandledExceptionFilter(onCrash);
  int count = 0;
  wchar_t** words = CommandLineToArgvW(GetCommandLineW(), &count);
  try {
    g.release = readRelease();
    g.where = programFolder();
  } catch (const std::exception& e) {
    MessageBoxW(nullptr, widen(e.what()).c_str(), kTitle, MB_ICONERROR);
    return 1;
  }
  if (words && count > 1) return commandLine(count, words, g.release, g.where);
  // Two at once would write the same files.
  const HANDLE only = CreateMutexW(nullptr, FALSE, L"FO4RTX-Setup-is-running");
  if (only && GetLastError() == ERROR_ALREADY_EXISTS) {
    MessageBoxW(nullptr, L"The setup program is already open.", kTitle, MB_ICONINFORMATION);
    return 0;
  }
  // Started from inside a downloaded archive, the program sits in the temp folder, and so would everything it makes.
  wchar_t temp[MAX_PATH + 1] = {}, whole[MAX_PATH + 1] = {};
  if (GetTempPathW(MAX_PATH, temp) && GetLongPathNameW(temp, whole, MAX_PATH) && _wcsnicmp((g.where + L"\\").c_str(), whole, wcslen(whole)) == 0)
    MessageBoxW(nullptr, L"This program was started from a temporary folder. Close it, put it into a folder of its own, and start it there. Otherwise the zip gets lost.",
                kTitle, MB_ICONWARNING);
  return showWindow(instance);
}
