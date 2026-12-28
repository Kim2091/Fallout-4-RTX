#include "module_list.h"

#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <cstdint>

#include "session_files.h"

#pragma comment(lib, "version.lib")

namespace Report {

using namespace SessionFiles;

namespace {

void version_info(const std::wstring& path, ModuleInfo& m) {
    DWORD handle = 0;
    const DWORD size = GetFileVersionInfoSizeW(path.c_str(), &handle);
    if (!size) return;
    std::vector<uint8_t> buf(size);
    if (!GetFileVersionInfoW(path.c_str(), 0, size, buf.data())) return;
    VS_FIXEDFILEINFO* fi = nullptr;
    UINT len = 0;
    if (VerQueryValueW(buf.data(), L"\\", reinterpret_cast<void**>(&fi), &len) && fi && len >= sizeof(*fi))
        m.version = Fmt("%u.%u.%u.%u", HIWORD(fi->dwFileVersionMS), LOWORD(fi->dwFileVersionMS),
                        HIWORD(fi->dwFileVersionLS), LOWORD(fi->dwFileVersionLS));
    struct Translation {
        WORD language, codepage;
    };
    Translation* tr = nullptr;
    if (VerQueryValueW(buf.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<void**>(&tr), &len) && tr &&
        len >= sizeof(*tr)) {
        wchar_t* text = nullptr;
        const std::wstring key = FmtW(L"\\StringFileInfo\\%04x%04x\\ProductName", tr->language, tr->codepage);
        if (VerQueryValueW(buf.data(), key.c_str(), reinterpret_cast<void**>(&text), &len) && text && len)
            m.product = utf8(std::wstring(text, wcsnlen(text, len)));
    }
}

}  // namespace

void ListModules(std::vector<ModuleInfo>& f4se, std::vector<ModuleInfo>& game, std::vector<ModuleInfo>& other,
                 std::vector<ModuleInfo>& windows) {
    std::vector<HMODULE> mods(1024);
    DWORD need = 0;
    if (!EnumProcessModules(GetCurrentProcess(), mods.data(), static_cast<DWORD>(mods.size() * sizeof(HMODULE)), &need))
        return;
    if (need > mods.size() * sizeof(HMODULE)) {
        mods.resize(need / sizeof(HMODULE) + 64);
        if (!EnumProcessModules(GetCurrentProcess(), mods.data(), static_cast<DWORD>(mods.size() * sizeof(HMODULE)),
                                &need))
            return;
    }
    const size_t count = (std::min)(static_cast<size_t>(need / sizeof(HMODULE)), mods.size());

    wchar_t win[MAX_PATH] = {};
    GetWindowsDirectoryW(win, MAX_PATH);
    const std::wstring windir = lower(std::wstring(win)) + L"\\";
    const std::wstring root = lower(game_dir());
    for (size_t i = 0; i < count; i++) {
        std::wstring path(32768, L'\0');
        const DWORD n = GetModuleFileNameW(mods[i], &path[0], static_cast<DWORD>(path.size()));
        path.resize(n < path.size() ? n : 0);
        if (path.empty()) continue;
        const std::wstring l = lower(path);
        if (EndsWith(l, L".exe")) continue;
        const size_t slash = path.find_last_of(L"\\/");
        ModuleInfo m;
        m.name = utf8(slash == std::wstring::npos ? path : path.substr(slash + 1));
        m.path = utf8(path);
        version_info(path, m);
        if (l.find(L"\\f4se\\plugins\\") != std::wstring::npos) f4se.push_back(std::move(m));
        else if (!root.empty() && StartsWith(l, root.c_str())) game.push_back(std::move(m));
        else if (StartsWith(l, windir.c_str())) windows.push_back(std::move(m));
        else other.push_back(std::move(m));
    }
    for (auto* v : { &f4se, &game, &other, &windows })
        std::sort(v->begin(), v->end(),
                  [](const ModuleInfo& a, const ModuleInfo& b) { return lower(a.name) < lower(b.name); });
}

std::string ModuleSummary(const std::vector<ModuleInfo>& v) {
    std::string s;
    for (const ModuleInfo& m : v) {
        s += Fmt("%s%s %s", s.empty() ? "" : ", ", m.name.c_str(), m.version.empty() ? "-" : m.version.c_str());
        if (!m.product.empty()) s += Fmt(" [%s]", m.product.c_str());
    }
    return s.empty() ? std::string("none") : s;
}

}  // namespace Report
