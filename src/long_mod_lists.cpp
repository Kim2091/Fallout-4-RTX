#include "long_mod_lists.h"

#include "config.h"
#include "f4se/PluginAPI.h"  // _MESSAGE

#include <windows.h>

#include <atomic>
#include <cstring>

namespace LongModLists {
namespace {

using IntFn = UINT(WINAPI*)(LPCSTR, LPCSTR, INT, LPCSTR);
using StringFn = DWORD(WINAPI*)(LPCSTR, LPCSTR, LPCSTR, LPSTR, DWORD, LPCSTR);

IntFn g_int = nullptr;
StringFn g_string = nullptr;
std::atomic<uint32_t> g_answered { 0 }, g_files { 0 };

// The game asks file by file, so the last one is all there is to remember. It counts for a second: a file may be written meanwhile.
bool Missing(const char* file) {
    // Without a folder in its name it is a file of Windows itself, wherever that looks for it.
    if (!file || !std::strpbrk(file, "\\/")) return false;
    thread_local char s_file[MAX_PATH] = {};
    thread_local ULONGLONG s_until = 0;
    const ULONGLONG now = GetTickCount64();
    if (now < s_until && std::strcmp(file, s_file) == 0) return true;
    const size_t length = std::strlen(file);
    if (length >= sizeof(s_file)) return false;
    if (GetFileAttributesA(file) != INVALID_FILE_ATTRIBUTES) return false;
    const DWORD why = GetLastError();
    if (why != ERROR_FILE_NOT_FOUND && why != ERROR_PATH_NOT_FOUND) return false;
    if (std::strcmp(file, s_file) != 0) g_files.fetch_add(1, std::memory_order_relaxed);
    std::memcpy(s_file, file, length + 1);
    s_until = now + 1000;
    return true;
}

UINT WINAPI IntHook(LPCSTR section, LPCSTR key, INT fallback, LPCSTR file) {
    if (section && key && Missing(file)) {
        g_answered.fetch_add(1, std::memory_order_relaxed);
        SetLastError(ERROR_FILE_NOT_FOUND);
        return static_cast<UINT>(fallback);
    }
    return g_int(section, key, fallback, file);
}

DWORD WINAPI StringHook(LPCSTR section, LPCSTR key, LPCSTR fallback, LPSTR out, DWORD size, LPCSTR file) {
    // Without a section or key it is a question for a list of names.
    if (section && key && out && size && Missing(file)) {
        g_answered.fetch_add(1, std::memory_order_relaxed);
        size_t n = fallback ? std::strlen(fallback) : 0;
        while (n && fallback[n - 1] == ' ') --n;  // as Windows does with the default
        if (n > size - 1) n = size - 1;
        if (n) std::memmove(out, fallback, n);
        out[n] = 0;
        SetLastError(ERROR_FILE_NOT_FOUND);
        return static_cast<DWORD>(n);
    }
    return g_string(section, key, fallback, out, size, file);
}

// Puts `to` into the program's import table where `name` stands and returns what stood there.
void* Redirect(HMODULE program, const char* name, void* to) {
    auto* base = reinterpret_cast<uint8_t*>(program);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return nullptr;
    for (const auto* lib = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); lib->Name; ++lib) {
        if (!lib->OriginalFirstThunk) continue;
        const auto* names = reinterpret_cast<const IMAGE_THUNK_DATA64*>(base + lib->OriginalFirstThunk);
        auto* slots = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + lib->FirstThunk);
        for (; names->u1.AddressOfData; ++names, ++slots) {
            if (IMAGE_SNAP_BY_ORDINAL64(names->u1.Ordinal)) continue;
            const auto* entry = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData);
            if (std::strcmp(reinterpret_cast<const char*>(entry->Name), name) != 0) continue;
            void* const before = reinterpret_cast<void*>(slots->u1.Function);
            DWORD old = 0;
            if (!before || !VirtualProtect(&slots->u1.Function, sizeof(void*), PAGE_READWRITE, &old)) return nullptr;
            // Ours calls on through g_int and g_string: they must stand before the first call can come.
            if (to == reinterpret_cast<void*>(&IntHook)) g_int = reinterpret_cast<IntFn>(before);
            else g_string = reinterpret_cast<StringFn>(before);
            InterlockedExchangePointer(reinterpret_cast<void* volatile*>(&slots->u1.Function), to);
            VirtualProtect(&slots->u1.Function, sizeof(void*), old, &old);
            return before;
        }
    }
    return nullptr;
}

// In the C library the game uses: ours is a separate one, linked into this module.
// `most` is the highest number the library takes: it ends the program at once, without any log line, when asked for more.
void AllowOpenFiles(const wchar_t* library, int most, int wanted) {
    HMODULE crt = GetModuleHandleW(library);
    if (!crt || wanted <= 0) return;
    const auto get = reinterpret_cast<int(__cdecl*)()>(GetProcAddress(crt, "_getmaxstdio"));
    const auto set = reinterpret_cast<int(__cdecl*)(int)>(GetProcAddress(crt, "_setmaxstdio"));
    if (!get || !set) return;
    const int before = get();
    if (wanted > most) wanted = most;
    if (wanted > before) set(wanted);
    _MESSAGE("FO4RemixPlugin: [LongModLists] %ls: open files allowed: %d (before: %d)", library, get(), before);
}

} // namespace

void Install() {
    AllowOpenFiles(L"ucrtbase.dll", 8192, g_config.maxOpenFiles);  // 1.10.980 and later
    AllowOpenFiles(L"msvcr110.dll", 2048, g_config.maxOpenFiles);  // 1.10.163; later versions load it for the god rays library
    if (!g_config.skipMissingIniFiles) return;
    HMODULE program = GetModuleHandleW(nullptr);
    const bool a = Redirect(program, "GetPrivateProfileIntA", reinterpret_cast<void*>(&IntHook)) != nullptr;
    const bool b = Redirect(program, "GetPrivateProfileStringA", reinterpret_cast<void*>(&StringHook)) != nullptr;
    if (!a || !b) _MESSAGE("FO4RemixPlugin: [LongModLists] not found in the program: whole numbers %d, texts %d", a, b);
}

void Report() {
    if (const uint32_t n = g_answered.load(std::memory_order_relaxed))
        _MESSAGE("FO4RemixPlugin: [LongModLists] %u questions about %u settings files that are not there, answered at once", n, g_files.load(std::memory_order_relaxed));
}

} // namespace LongModLists
