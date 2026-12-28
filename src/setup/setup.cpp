// FO4RTX-Setup.exe: checks the downloaded parts of a release, downloads the missing ones when the release has a direct address, and joins them into one
// zip laid out for Vortex (or a manual install) or for Mod Organizer 2 with Root Builder. The packed files are copied as they are, so nothing is
// compressed again. The parts are listed in parts.txt, which the build puts into the program (docs/setup-program.md).
// Without a window, for tests and scripts: FO4RTX-Setup.exe /make vortex|mo2 [/parts <folder>] [/out <folder>], exit code 0 when the zip was made.
#include <windows.h>
#include <bcrypt.h>
#include <commctrl.h>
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

namespace {

struct Part {
  std::wstring name;
  uint64_t size = 0;
  std::string sha256;
};

struct Release {
  std::wstring zipName;  // the start of the finished zip's name
  std::wstring page;     // where a person downloads the parts
  std::wstring direct;   // address in front of a part's name, empty when the program cannot download by itself
  std::vector<Part> parts;
};

struct Failure : std::runtime_error { using std::runtime_error::runtime_error; };
struct Cancelled {};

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

// The list inside the program: "zip <name>", "page <address>", "direct <address>", "part <name> <bytes> <sha256>".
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
    else if (key == "part") {
      char name[256] = {}, sha[65] = {};
      unsigned long long size = 0;
      if (sscanf_s(value.c_str(), "%255s %llu %64s", name, unsigned(sizeof(name)), &size, sha, unsigned(sizeof(sha))) != 3 || strlen(sha) != 64)
        throw Failure("The list of parts in this program cannot be read.");
      r.parts.push_back({widen(name), size, sha});
    }
  }
  if (r.zipName.empty() || r.parts.empty()) throw Failure("The list of parts in this program is empty.");
  return r;
}

class File {
public:
  File(const std::wstring& path, bool write, bool append = false) : m_path(path) {
    m_handle = CreateFileW(path.c_str(), write ? GENERIC_WRITE : GENERIC_READ, FILE_SHARE_READ, nullptr,
                           write ? (append ? OPEN_ALWAYS : CREATE_ALWAYS) : OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (m_handle == INVALID_HANDLE_VALUE) throw Failure("Cannot open " + narrow(path) + " (Windows error " + std::to_string(GetLastError()) + ").");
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
    if (!SetFilePointerEx(m_handle, n, nullptr, FILE_BEGIN)) throw Failure("Cannot read " + narrow(m_path) + ".");
  }
  size_t readSome(void* to, size_t n) {
    DWORD got = 0;
    if (!ReadFile(m_handle, to, DWORD(n), &got, nullptr)) throw Failure("Cannot read " + narrow(m_path) + ".");
    return got;
  }
  void read(void* to, size_t n) {
    if (readSome(to, n) != n) throw Failure(narrow(m_path) + " ends too early.");
  }
  void write(const void* from, size_t n) {
    DWORD put = 0;
    if (!WriteFile(m_handle, from, DWORD(n), &put, nullptr) || put != n)
      throw Failure(GetLastError() == ERROR_DISK_FULL ? "The drive is full." : "Cannot write " + narrow(m_path) + ".");
  }

private:
  std::wstring m_path;
  HANDLE m_handle = INVALID_HANDLE_VALUE;
};

constexpr size_t kBlock = 4u << 20;
using Progress = std::function<void(uint64_t done, uint64_t total)>;

void checkCancel() {
  if (g_cancel) throw Cancelled{};
}

std::string sha256Of(const std::wstring& path, const Progress& progress) {
  File in(path, false);
  BCRYPT_ALG_HANDLE algorithm = nullptr;
  BCRYPT_HASH_HANDLE hash = nullptr;
  if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0 || BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0) < 0)
    throw Failure("Windows could not start the check of the files.");
  std::unique_ptr<void, void (*)(void*)> closeAlgorithm(algorithm, [](void* a) { BCryptCloseAlgorithmProvider(a, 0); });
  std::unique_ptr<void, void (*)(void*)> closeHash(hash, [](void* h) { BCryptDestroyHash(h); });
  std::vector<uint8_t> block(kBlock);
  const uint64_t total = in.size();
  for (uint64_t done = 0; size_t n = in.readSome(block.data(), block.size());) {
    checkCancel();
    if (BCryptHashData(hash, block.data(), ULONG(n), 0) < 0) throw Failure("The check of " + narrow(path) + " failed.");
    progress(done += n, total);
  }
  uint8_t digest[32];
  if (BCryptFinishHash(hash, digest, sizeof(digest), 0) < 0) throw Failure("The check of " + narrow(path) + " failed.");
  std::string text;
  for (uint8_t b : digest) {
    text += "0123456789abcdef"[b >> 4];
    text += "0123456789abcdef"[b & 15];
  }
  return text;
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

void joinParts(const std::vector<std::wstring>& paths, const std::wstring& target, bool mo2, const Progress& progress) {
  std::vector<std::unique_ptr<File>> parts;
  std::vector<Entry> entries;
  std::set<std::string> names;
  uint64_t total = 0, headers = 22;
  for (const std::wstring& path : paths) {
    parts.push_back(std::make_unique<File>(path, false));
    for (Entry& e : listZip(*parts.back(), parts.size() - 1, narrow(path))) {
      const std::string place = placeInZip(e.name, mo2);
      if (place.empty() || !names.insert(place).second) continue;  // a small file that several parts carry
      total += e.packed;
      headers += 30 + 46 + 2 * place.size();
      entries.push_back(std::move(e));
    }
  }
  if (total + headers >= 0xffffffffull || entries.size() >= 0xffffu) throw Failure("The finished zip would be too large.");
  ULARGE_INTEGER free{};
  const std::wstring folder = target.substr(0, target.find_last_of(L"\\/") + 1);
  if (GetDiskFreeSpaceExW(folder.c_str(), &free, nullptr, nullptr) && free.QuadPart < total + headers)
    throw Failure("Not enough free space: the zip needs " + std::to_string((total + headers) / 1000000 + 1) + " MB in " + narrow(folder) + ".");

  const std::wstring unfinished = target + L".unfinished";
  try {
    File out(unfinished, true);
    std::vector<uint8_t> block(kBlock), list;
    uint64_t done = 0, at = 0;
    for (const Entry& e : entries) {
      File& in = *parts[e.part];
      const std::string place = placeInZip(e.name, mo2);
      uint8_t local[30];
      in.seek(e.offset);
      in.read(local, sizeof(local));
      if (u32(local) != 0x04034b50u) throw Failure("A part is damaged at " + e.name + ".");
      in.seek(uint64_t(e.offset) + 30 + u16(local + 26) + u16(local + 28));
      // Both headers hold the same fields. Bit 11: the name is UTF-8.
      std::vector<uint8_t> fields, header;
      put16(fields, 20); put16(fields, 0x0800); put16(fields, e.method); put16(fields, e.time); put16(fields, e.date);
      put32(fields, e.crc); put32(fields, e.packed); put32(fields, e.size); put16(fields, uint16_t(place.size())); put16(fields, 0);
      put32(header, 0x04034b50u);
      header.insert(header.end(), fields.begin(), fields.end());
      header.insert(header.end(), place.begin(), place.end());
      out.write(header.data(), header.size());
      put32(list, 0x02014b50u); put16(list, 20);
      list.insert(list.end(), fields.begin(), fields.end());
      put16(list, 0); put16(list, 0); put16(list, 0); put32(list, 0); put32(list, uint32_t(at));
      list.insert(list.end(), place.begin(), place.end());
      for (uint64_t left = e.packed; left;) {
        checkCancel();
        const size_t n = size_t(std::min<uint64_t>(left, block.size()));
        in.read(block.data(), n);
        out.write(block.data(), n);
        left -= n;
        progress(done += n, total);
      }
      at += header.size() + e.packed;
    }
    std::vector<uint8_t> end;
    put32(end, 0x06054b50u); put16(end, 0); put16(end, 0); put16(end, uint16_t(entries.size())); put16(end, uint16_t(entries.size()));
    put32(end, uint32_t(list.size())); put32(end, uint32_t(at)); put16(end, 0);
    out.write(list.data(), list.size());
    out.write(end.data(), end.size());
    out.close();
    if (!MoveFileExW(unfinished.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING)) throw Failure("Cannot write " + narrow(target) + ". Is it open in another program?");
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
void download(const std::wstring& address, const std::wstring& target, uint64_t size, const Progress& progress) {
  const std::wstring unfinished = target + L".unfinished";
  URL_COMPONENTS u{};
  u.dwStructSize = sizeof(u);
  wchar_t host[256] = {}, path[2048] = {};
  u.lpszHostName = host; u.dwHostNameLength = 256;
  u.lpszUrlPath = path; u.dwUrlPathLength = 2048;
  if (!WinHttpCrackUrl(address.c_str(), 0, 0, &u)) throw Failure("The download address cannot be read.");
  const Failure lost("The download stopped. Press the button again, and it goes on where it stopped.");
  Http session(WinHttpOpen(L"FO4RTX-Setup", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr, 0));
  Http connection(session ? WinHttpConnect(session.get(), host, u.nPort, 0) : nullptr);
  Http request(connection ? WinHttpOpenRequest(connection.get(), L"GET", path, nullptr, nullptr, nullptr,
                                               u.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0) : nullptr);
  if (!request) throw lost;
  uint64_t have = fileSize(unfinished);
  if (have == UINT64_MAX || have >= size) have = 0;
  const std::wstring range = L"Range: bytes=" + std::to_wstring(have) + L"-";
  if (!WinHttpSendRequest(request.get(), have ? range.c_str() : nullptr, have ? DWORD(-1) : 0, nullptr, 0, 0, 0) || !WinHttpReceiveResponse(request.get(), nullptr))
    throw Failure("The download server cannot be reached. Check your connection, or download the parts by hand.");
  DWORD status = 0, bytes = sizeof(status);
  WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &bytes, nullptr);
  if (status != 200 && status != 206) throw Failure("The download server answered with error " + std::to_string(status) + ". Download the parts by hand instead.");
  if (status == 200) have = 0;
  {
    File out(unfinished, true, have > 0);
    std::vector<uint8_t> block(256u << 10);
    for (DWORD n = 0;;) {
      checkCancel();
      if (!WinHttpReadData(request.get(), block.data(), DWORD(block.size()), &n)) throw lost;
      if (!n) break;
      out.write(block.data(), n);
      have += n;
      if (have > size) throw Failure("The file on the download server is not the expected one.");
      progress(have, size);
    }
  }
  if (have != size) throw lost;
  if (!MoveFileExW(unfinished.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING)) throw Failure("Cannot write " + narrow(target) + ".");
}

// ---- the work, shared by the window and the command line ----

using Say = std::function<void(const std::wstring&)>;

// Returns the path of the finished zip.
std::wstring makeZip(const Release& release, const std::wstring& parts, const std::wstring& out, bool mo2, const Say& say, const Progress& progress) {
  std::vector<std::wstring> paths;
  for (size_t i = 0; i < release.parts.size(); ++i) {
    const Part& p = release.parts[i];
    const std::wstring path = parts + L"\\" + p.name, number = std::to_wstring(i + 1) + L" of " + std::to_wstring(release.parts.size());
    const uint64_t have = fileSize(path);
    if (have != p.size) {
      if (release.direct.empty())
        throw Failure(narrow(p.name) + (have == UINT64_MAX ? " is missing." : " is not complete. Download it again.") );
      say(L"Downloading part " + number);
      download(release.direct + p.name, path, p.size, progress);
    }
    say(L"Checking part " + number);
    if (sha256Of(path, progress) != p.sha256) throw Failure(narrow(p.name) + " is damaged or from another version. Delete it and download it again.");
    paths.push_back(path);
  }
  const std::wstring target = out + L"\\" + release.zipName + (mo2 ? L"-MO2.zip" : L"-Vortex.zip");
  say(L"Putting the zip together");
  joinParts(paths, target, mo2, progress);
  return target;
}

// ---- the window ----

enum : UINT { WM_WORK_SAY = WM_APP + 1, WM_WORK_PROGRESS, WM_WORK_DONE };
enum : int { ID_VORTEX = 100, ID_MO2, ID_FOLDER, ID_PAGE, ID_MAKE, ID_SHOW };

struct Window {
  HWND self = nullptr, intro = nullptr, vortex = nullptr, mo2 = nullptr, parts = nullptr, folder = nullptr, page = nullptr, status = nullptr, bar = nullptr, make = nullptr, show = nullptr;
  HFONT font = nullptr;
  Release release;
  std::wstring where, finished;
  std::thread worker;
  bool working = false, closing = false;
} g;

struct Result {
  std::wstring zip, error;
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
  for (HWND c : {g.vortex, g.mo2, g.folder, g.page}) EnableWindow(c, !g.working);
  ShowWindow(g.show, g.finished.empty() ? SW_HIDE : SW_SHOW);
  if (!g.working && g.finished.empty())
    SetWindowTextW(g.status, all ? L"All parts are here." : direct ? L"Missing parts are downloaded into the folder above."
                                 : L"Open the download page, download the missing parts into the folder above, then come back here.");
}

void startWork() {
  if (g.worker.joinable()) g.worker.join();
  g_cancel = false;
  g.finished.clear();
  g.working = true;
  const bool mo2 = SendMessageW(g.mo2, BM_GETCHECK, 0, 0) == BST_CHECKED;
  refresh();
  g.worker = std::thread([mo2, release = g.release, where = g.where, window = g.self] {
    auto* result = new Result;
    try {
      int last = -1;
      result->zip = makeZip(release, where, where, mo2, [&](const std::wstring& s) { last = -1; PostMessageW(window, WM_WORK_SAY, 0, LPARAM(new std::wstring(s))); },
                            [&](uint64_t done, uint64_t total) {
                              const int now = total ? int(done * 1000 / total) : 0;
                              if (now != last) PostMessageW(window, WM_WORK_PROGRESS, WPARAM(last = now), 0);
                            });
    } catch (const Cancelled&) {
      result->error = L"Cancelled.";
    } catch (const std::exception& e) {
      result->error = widen(e.what());
    }
    PostMessageW(window, WM_WORK_DONE, 0, LPARAM(result));
  });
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
      else startWork();
      break;
    case ID_SHOW: ShellExecuteW(h, nullptr, L"explorer.exe", (L"/select,\"" + g.finished + L"\"").c_str(), nullptr, SW_SHOWNORMAL); break;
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
    refresh();
    const bool mo2 = SendMessageW(g.mo2, BM_GETCHECK, 0, 0) == BST_CHECKED;
    SendMessageW(g.bar, PBM_SETPOS, result->zip.empty() ? 0 : 1000, 0);
    SetWindowTextW(g.status, !result->error.empty() ? result->error.c_str()
      : mo2 ? L"Finished. In Mod Organizer 2, choose \"Install a new mod from an archive\" and pick the zip. You need the Root Builder plugin. The parts can be deleted."
            : L"Finished. In Vortex, drop the zip on the Mods page, install it and deploy. For a manual install, extract it into the game folder. The parts can be deleted.");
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
  g.self = CreateWindowExW(0, c.lpszClassName, L"Fallout 4 RTX Remix setup", style, CW_USEDEFAULT, CW_USEDEFAULT, 100, 100, nullptr, nullptr, instance, nullptr);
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
  if (g.release.page.empty()) ShowWindow(g.page, SW_HIDE);
  g.bar = add(PROGRESS_CLASSW, L"", 0, 20, y + 44, 600, 16);
  SendMessageW(g.bar, PBM_SETRANGE32, 0, 1000);
  g.status = add(L"STATIC", L"", SS_NOPREFIX, 20, y + 68, 600, 56);
  g.make = add(L"BUTTON", L"", BS_DEFPUSHBUTTON | WS_TABSTOP, 20, y + 130, 290, 34, ID_MAKE);
  g.show = add(L"BUTTON", L"Show the zip", WS_TABSTOP, 320, y + 130, 140, 34, ID_SHOW);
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

std::wstring programFolder() {
  std::wstring path(32768, L'\0');
  path.resize(GetModuleFileNameW(nullptr, path.data(), DWORD(path.size())));
  return path.substr(0, path.find_last_of(L'\\'));
}

int commandLine(int count, wchar_t** words, const Release& release, const std::wstring& here) {
  std::wstring kind, parts = here, out;
  for (int i = 1; i + 1 < count; i += 2) {
    const std::wstring w = words[i];
    if (w == L"/make") kind = words[i + 1];
    else if (w == L"/parts") parts = words[i + 1];
    else if (w == L"/out") out = words[i + 1];
  }
  const auto print = [](const std::wstring& s) {
    const std::string line = narrow(s) + "\r\n";
    DWORD n = 0;
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), line.data(), DWORD(line.size()), &n, nullptr);
  };
  if (kind != L"vortex" && kind != L"mo2") {
    print(L"/make vortex|mo2 [/parts <folder>] [/out <folder>]");
    return 2;
  }
  try {
    print(L"Made " + makeZip(release, parts, out.empty() ? parts : out, kind == L"mo2", print, [](uint64_t, uint64_t) {}));
    return 0;
  } catch (const std::exception& e) {
    print(widen(e.what()));
    return 1;
  }
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
  if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE))) return 1;
  int count = 0;
  wchar_t** words = CommandLineToArgvW(GetCommandLineW(), &count);
  try {
    g.release = readRelease();
    g.where = programFolder();
  } catch (const std::exception& e) {
    MessageBoxW(nullptr, widen(e.what()).c_str(), L"Fallout 4 RTX Remix setup", MB_ICONERROR);
    return 1;
  }
  return words && count > 1 ? commandLine(count, words, g.release, g.where) : showWindow(instance);
}
