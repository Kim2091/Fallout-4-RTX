#include "texture_stamp.h"

#include "game_files.h"
#include "report/session_report.h"

#include <windows.h>

#include <unordered_map>

namespace TextureStamp {
namespace {

uint64_t Time(const FILETIME& t) { return ((uint64_t)t.dwHighDateTime << 32) | t.dwLowDateTime; }

// "<game folder>\Data\".
const std::string& DataFolder() {
    static const std::string s_dir = [] {
        char exe[MAX_PATH] = {};
        const DWORD n = GetModuleFileNameA(nullptr, exe, MAX_PATH);
        std::string s(exe, n < MAX_PATH ? n : 0);
        const size_t slash = s.find_last_of("\\/");
        return slash == std::string::npos ? std::string("Data\\") : s.substr(0, slash + 1) + "Data\\";
    }();
    return s_dir;
}

const std::vector<Archive>& Archives() {
    static const std::vector<Archive> s_list = [] {
        std::vector<Archive> list;
        WIN32_FIND_DATAA fd = {};
        HANDLE h = FindFirstFileA((DataFolder() + "*.ba2").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) return list;
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            list.push_back({ fd.cFileName, ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow,
                             Time(fd.ftLastWriteTime) });
        } while (FindNextFileA(h, &fd));
        FindClose(h);
        return list;
    }();
    return s_list;
}

// False until the game knows its plugins: the number is right for the archives
// then, not yet for their order.
bool ArchivesStamp(uint64_t& out) {
    static uint64_t s_stamp = 0;
    static bool s_final = false;
    if (!s_final) {
        const std::vector<std::string> plugins = Report::SessionReport::PluginNames();
        s_stamp = OfArchives(Archives(), plugins);
        s_final = !plugins.empty();
        if (s_final) {
            _MESSAGE("FO4RemixPlugin: [TexCache] %zu archives, %zu plugins, stamp %016llX",
                     Archives().size(), plugins.size(), (unsigned long long)s_stamp);
        }
    }
    out = s_stamp;
    return s_final;
}

}  // namespace

uint64_t Of(const char* name) {
    if (!name || !name[0]) return 0;
    static std::unordered_map<std::string, uint64_t> s_known;
    const auto it = s_known.find(name);
    if (it != s_known.end()) return it->second;

    uint64_t stamp = 0;
    bool final = true;
    const std::string path = GameFiles::NormalizePath(name, "textures\\");
    WIN32_FILE_ATTRIBUTE_DATA fa = {};
    if (!path.empty() && GetFileAttributesExA((DataFolder() + path).c_str(), GetFileExInfoStandard, &fa) &&
        !(fa.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        stamp = OfFile(((uint64_t)fa.nFileSizeHigh << 32) | fa.nFileSizeLow, Time(fa.ftLastWriteTime));
    } else {
        final = ArchivesStamp(stamp);
    }
    if (final) s_known.emplace(name, stamp);
    return stamp;
}

}  // namespace TextureStamp
