#include "crash_log.h"

#include <windows.h>
#include <psapi.h>
#pragma warning(push)
#pragma warning(disable : 4091)
#include <dbghelp.h>
#pragma warning(pop)


#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "build_info.h"
#include "config.h"
#include "game_addresses.h"
#include "hook_chain.h"
#include "report.h"
#include "session_files.h"

namespace Report {
namespace CrashLog {

namespace {

constexpr DWORD kWaitMs = 20000;    // the crashing thread's wait for the writer
constexpr LONG kMaxLogs = 5;        // per session (a handler may resume the game)
constexpr uint32_t kScanSlots = 512;  // stack slots from RSP (4 KiB)
constexpr uint32_t kMaxHits = 96;   // stack slots listed
constexpr uint32_t kMaxFrames = 64;
constexpr size_t kBufSize = 64u << 10;
constexpr size_t kMaxModules = 1024;
constexpr size_t kNameLen = 96;
constexpr size_t kTextLen = 512;
constexpr size_t kMaxTally = 64;
constexpr size_t kPluginNameLen = 64;
constexpr size_t kLightPlugins = 4096;

// Fallout4.exe layouts (src/layout, F4SE GameForms.h / GameData.h /
// GameReferences.h / NiObjects.h): TESForm {vtable, Data* files at +8, u32
// flags at +0x10, u32 form ID at +0x14, u8 form type at +0x1A}; the files
// array {ModInfo** entries, u32 count}; ModInfo's name (char[260]) at +0x70;
// TESFullName {vtable, BSFixedString name at +8}; a BSFixedString's pool entry
// keeps its characters at +0x18; TESObjectREFR: parent cell at +0xB8, base
// form at +0xE0; NiObjectNET's name (a BSFixedString) at +0x10.
constexpr uint32_t kFormFiles = 0x08;
constexpr uint32_t kFormFlags = 0x10;
constexpr uint32_t kFormId = 0x14;
constexpr uint32_t kFormType = 0x1A;
constexpr uint32_t kFormFlagDeleted = 0x20;
constexpr uint32_t kFormFlagDisabled = 0x800;
constexpr uint32_t kModInfoName = 0x70;
constexpr uint32_t kFullNameString = 0x08;
constexpr uint32_t kFixedStringChars = 0x18;
constexpr uint32_t kRefrParentCell = 0xB8;
constexpr uint32_t kRefrBaseForm = 0xE0;
constexpr uint32_t kNiObjectNetName = 0x10;

constexpr DWORD kReadable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                            PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
constexpr DWORD kExecutable = PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;

// ---- Set up at startup ----

using GetThreadDescriptionFn = HRESULT(WINAPI*)(HANDLE, PWSTR*);

struct Dbghelp {
    decltype(&SymInitializeW) init = nullptr;
    decltype(&SymCleanup) cleanup = nullptr;
    decltype(&SymGetOptions) get_options = nullptr;
    decltype(&SymSetOptions) set_options = nullptr;
    decltype(&SymFromAddr) from_addr = nullptr;
    decltype(&SymGetLineFromAddr64) line_from_addr = nullptr;
    decltype(&SymGetModuleInfo64) module_info = nullptr;

    bool ok() const { return init && cleanup && get_options && set_options && from_addr; }
};

using UefFn = LONG(WINAPI*)(EXCEPTION_POINTERS*);
UefFn g_orig_uef = nullptr;

bool g_enabled = false;
HANDLE g_request = nullptr;  // auto-reset: describe the crash in g_ep
HANDLE g_done = nullptr;     // auto-reset: described
HANDLE g_worker = nullptr;
HANDLE g_process = nullptr;  // this process, a handle dbghelp's session gets alone
Dbghelp g_dbg;
GetThreadDescriptionFn g_thread_description = nullptr;
wchar_t g_dir[MAX_PATH] = {};
wchar_t g_windir[MAX_PATH] = {};
char g_game[200] = {};
volatile DWORD g_render_tid = 0;
std::atomic<bool> g_crashed{ false };

// ---- Load order and place, kept current while the game runs ----

char g_plugins[256][kPluginNameLen] = {};
bool g_plugin_known[256] = {};
char g_light[kLightPlugins][kPluginNameLen] = {};
bool g_light_known[kLightPlugins] = {};
volatile LONG g_plugin_count = 0;
char g_place[256] = {};
volatile LONG g_place_valid = 0;
volatile ULONGLONG g_place_tick = 0;

// ---- The crash being described ----

volatile LONG g_busy = 0;
volatile LONG g_logs = 0;
volatile LONG g_finished = 0;
volatile LONG g_opened = 0;
EXCEPTION_POINTERS* g_ep = nullptr;
EXCEPTION_RECORD g_rec = {};
CONTEXT g_ctx = {};
bool g_have_ctx = false;
DWORD g_tid = 0;
HANDLE g_thread = nullptr;
uintptr_t g_stack_lo = 0, g_stack_hi = 0;
char g_name[64] = {};
HANDLE g_file = INVALID_HANDLE_VALUE;
char* g_buf = nullptr;
size_t g_len = 0;

struct Module {
    uintptr_t base, end;
    char name[64];
    wchar_t path[MAX_PATH];
};
Module g_mods[kMaxModules];
size_t g_mod_count = 0;
HMODULE g_handles[kMaxModules];

// The plugins whose forms were found: the order found and how often.
struct Tally {
    char name[kPluginNameLen];
    uint16_t rank;
    uint16_t forms;
};
Tally g_tally[kMaxTally] = {};
uint32_t g_tally_count = 0;

const char* const kRegNames[] = { "RAX", "RBX", "RCX", "RDX", "RSI", "RDI", "RBP", "RSP", "R8 ",
                                  "R9 ", "R10", "R11", "R12", "R13", "R14", "R15", "RIP" };
constexpr size_t kRegCount = sizeof(kRegNames) / sizeof(kRegNames[0]);
char g_reg_text[kRegCount][kTextLen];

struct Hit {
    uint32_t offset;  // from RSP
    uintptr_t value;
    char text[kTextLen];
};
Hit g_hits[kMaxHits];
uint32_t g_hit_count = 0;
uint32_t g_scanned = 0;
uintptr_t g_seen[kScanSlots];

wchar_t g_sympath[16384];
alignas(8) uint8_t g_symbol[sizeof(SYMBOL_INFO) + 256];
IMAGEHLP_MODULE64 g_modinfo;

// ---- Output: a buffer written to the file section by section ----

void flush() {
    if (g_file != INVALID_HANDLE_VALUE && g_len) {
        DWORD written = 0;
        WriteFile(g_file, g_buf, static_cast<DWORD>(g_len), &written, nullptr);
    }
    g_len = 0;
}

void out(_Printf_format_string_ const char* fmt, ...) {
    if (!g_buf) return;
    for (int attempt = 0; attempt < 2; attempt++) {
        va_list ap;
        va_start(ap, fmt);
        const int n = _vsnprintf_s(g_buf + g_len, kBufSize - g_len, _TRUNCATE, fmt, ap);
        va_end(ap);
        if (n >= 0) {
            g_len += static_cast<size_t>(n);
            return;
        }
        if (g_len == 0) {
            // One line longer than the buffer: cut.
            g_len = strnlen(g_buf, kBufSize - 1);
            return;
        }
        flush();
    }
}

// Appends to a fixed buffer; cuts what does not fit.
void append(char* dst, size_t n, _Printf_format_string_ const char* fmt, ...) {
    const size_t used = strnlen(dst, n);
    if (used + 1 >= n) return;
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf_s(dst + used, n - used, _TRUNCATE, fmt, ap);
    va_end(ap);
}

// ---- Guarded reads ----

bool readable(uintptr_t p, size_t n) {
    if (p < 0x10000 || n == 0 || p + n < p) return false;
    const uintptr_t end = p + n;
    while (p < end) {
        MEMORY_BASIC_INFORMATION m = {};
        if (!VirtualQuery(reinterpret_cast<LPCVOID>(p), &m, sizeof(m))) return false;
        if (m.State != MEM_COMMIT || (m.Protect & (PAGE_GUARD | PAGE_NOACCESS)) || !(m.Protect & kReadable)) return false;
        const uintptr_t next = reinterpret_cast<uintptr_t>(m.BaseAddress) + m.RegionSize;
        if (next <= p) return false;
        p = next;
    }
    return true;
}

bool read_raw(uintptr_t p, void* out_data, size_t n) {
    if (!readable(p, n)) return false;
    __try {
        memcpy(out_data, reinterpret_cast<const void*>(p), n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

template <class T>
bool rd(uintptr_t p, T& v) {
    return read_raw(p, &v, sizeof(T));
}

bool is_code(uintptr_t p) {
    MEMORY_BASIC_INFORMATION m = {};
    return VirtualQuery(reinterpret_cast<LPCVOID>(p), &m, sizeof(m)) && m.State == MEM_COMMIT &&
           m.Type == MEM_IMAGE && (m.Protect & kExecutable);
}

// A C string at `p`, at most n - 1 characters; anything unprintable is '?'.
bool read_cstr(uintptr_t p, char* dst, size_t n, size_t min_len) {
    dst[0] = '\0';
    if (n < 2) return false;
    size_t got = n - 1;
    if (!read_raw(p, dst, got)) {
        got = 16 < n - 1 ? 16 : n - 1;
        if (!read_raw(p, dst, got)) return false;
    }
    size_t len = 0;
    while (len < got && dst[len]) len++;
    dst[len] = '\0';
    if (len < min_len) return false;
    for (size_t i = 0; i < len; i++)
        if (static_cast<unsigned char>(dst[i]) < 0x20 || static_cast<unsigned char>(dst[i]) == 0x7F) dst[i] = '?';
    return true;
}

// A plain text: printable ASCII only, NUL-terminated within the read.
bool read_text(uintptr_t p, char* dst, size_t n) {
    char tmp[72] = {};
    const size_t want = (std::min)(sizeof(tmp) - 1, n - 1);
    if (!read_raw(p, tmp, want) && !read_raw(p, tmp, 8)) return false;
    size_t len = 0;
    while (len < want && tmp[len] >= 0x20 && tmp[len] < 0x7F) len++;
    if (len < 4 || (len < want && tmp[len] != '\0')) return false;
    memcpy(dst, tmp, len);
    dst[len] = '\0';
    return true;
}

// A BSFixedString (a pointer to its pool entry) at `p`.
bool read_fixed_string(uintptr_t p, char* dst, size_t n) {
    uintptr_t entry = 0;
    return rd(p, entry) && entry && read_cstr(entry + kFixedStringChars, dst, n, 1);
}

// ---- Modules ----

void set_module_name(Module& m) {
    const wchar_t* slash = wcsrchr(m.path, L'\\');
    const wchar_t* base = slash ? slash + 1 : m.path;
    if (!WideCharToMultiByte(CP_UTF8, 0, base, -1, m.name, static_cast<int>(sizeof(m.name)), nullptr, nullptr))
        strcpy_s(m.name, "?");
    m.name[sizeof(m.name) - 1] = '\0';
}

// EnumProcessModules and its siblings read the loader's list without taking
// the loader lock, which the crashing thread may hold.
void load_modules() {
    g_mod_count = 0;
    DWORD need = 0;
    if (!EnumProcessModules(GetCurrentProcess(), g_handles, static_cast<DWORD>(sizeof(g_handles)), &need)) return;
    const size_t n = (std::min)(static_cast<size_t>(need / sizeof(HMODULE)), kMaxModules);
    for (size_t i = 0; i < n; i++) {
        MODULEINFO mi = {};
        if (!GetModuleInformation(GetCurrentProcess(), g_handles[i], &mi, sizeof(mi))) continue;
        Module& m = g_mods[g_mod_count];
        m.base = reinterpret_cast<uintptr_t>(mi.lpBaseOfDll);
        m.end = m.base + mi.SizeOfImage;
        if (!GetModuleFileNameExW(GetCurrentProcess(), g_handles[i], m.path, MAX_PATH)) m.path[0] = L'\0';
        m.path[MAX_PATH - 1] = L'\0';
        set_module_name(m);
        g_mod_count++;
    }
}

// The module that holds `p`. An image the list does not have (or before the
// list is read) is added from VirtualQuery, its name from the mapped file.
const Module* module_at(uintptr_t p) {
    for (size_t i = 0; i < g_mod_count; i++)
        if (p >= g_mods[i].base && p < g_mods[i].end) return &g_mods[i];
    MEMORY_BASIC_INFORMATION m = {};
    if (p < 0x10000 || !VirtualQuery(reinterpret_cast<LPCVOID>(p), &m, sizeof(m)) || m.Type != MEM_IMAGE ||
        !m.AllocationBase || g_mod_count >= kMaxModules)
        return nullptr;
    Module& mod = g_mods[g_mod_count];
    mod.base = reinterpret_cast<uintptr_t>(m.AllocationBase);
    mod.end = reinterpret_cast<uintptr_t>(m.BaseAddress) + m.RegionSize;
    IMAGE_DOS_HEADER dos = {};
    IMAGE_NT_HEADERS nt = {};
    if (rd(mod.base, dos) && dos.e_magic == IMAGE_DOS_SIGNATURE && rd(mod.base + dos.e_lfanew, nt) &&
        nt.Signature == IMAGE_NT_SIGNATURE)
        mod.end = mod.base + nt.OptionalHeader.SizeOfImage;
    if (!GetMappedFileNameW(GetCurrentProcess(), m.AllocationBase, mod.path, MAX_PATH)) mod.path[0] = L'\0';
    mod.path[MAX_PATH - 1] = L'\0';
    set_module_name(mod);
    if (p < mod.base || p >= mod.end) return nullptr;
    return &g_mods[g_mod_count++];
}

// "Fallout4.exe+0x5A1234", or the bare address outside every module.
void location(uintptr_t p, char* dst, size_t n) {
    if (const Module* m = module_at(p)) _snprintf_s(dst, n, _TRUNCATE, "%s+0x%IX", m->name, p - m->base);
    else _snprintf_s(dst, n, _TRUNCATE, "0x%016IX", p);
}

// ---- MSVC RTTI (x64: the locator's references are image-relative) ----

// ".?AVTESObjectREFR@@" -> "TESObjectREFR", ".?AVfoo@bar@@" -> "bar::foo".
// Templates and other decorated names keep their decoration.
void demangle(const char* raw, char* dst, size_t n) {
    if (!(raw[0] == '.' && raw[1] == '?' && raw[2] == 'A' && (raw[3] == 'V' || raw[3] == 'U')) || raw[4] == '?') {
        strncpy_s(dst, n, raw, _TRUNCATE);
        return;
    }
    const char* parts[8];
    size_t lens[8];
    size_t count = 0;
    const char* s = raw + 4;
    while (*s && count < 8) {
        const char* start = s;
        while (*s && *s != '@') s++;
        parts[count] = start;
        lens[count] = static_cast<size_t>(s - start);
        count++;
        if (*s != '@') break;
        s++;
        if (*s == '@' || *s == '\0') break;
    }
    dst[0] = '\0';
    for (size_t i = count; i-- > 0;) {
        const size_t used = strnlen(dst, n);
        _snprintf_s(dst + used, n - used, _TRUNCATE, "%s%.*s", i + 1 == count ? "" : "::", static_cast<int>(lens[i]),
                    parts[i]);
    }
}

// The decorated name in a TypeDescriptor {vtable, spare, name}.
bool type_name(uintptr_t td, char (&raw)[kNameLen]) {
    raw[0] = '\0';
    if (!module_at(td) || !read_cstr(td + 16, raw, kNameLen, 4)) return false;
    return raw[0] == '.' && raw[1] == '?' && raw[2] == 'A';
}

// The type is `name` ("TESForm@@"), class or struct.
bool type_is(const char* raw, const char* name) {
    return raw[0] == '.' && raw[1] == '?' && raw[2] == 'A' && (raw[3] == 'V' || raw[3] == 'U') &&
           strcmp(raw + 4, name) == 0;
}

// The complete-object locator just before a vtable: {signature 1, offset,
// constructor displacement, TypeDescriptor RVA, ClassHierarchyDescriptor RVA,
// the locator's own RVA}.
struct Col {
    uint32_t signature, offset, cd_offset;
    int32_t type, hierarchy, self;
};

bool col_of_vtable(uintptr_t vt, Col& c, uintptr_t& image) {
    if ((vt & 7) || !module_at(vt)) return false;
    uintptr_t at = 0;
    if (!rd(vt - 8, at) || (at & 3) || !module_at(at)) return false;
    if (!rd(at, c) || c.signature != 1) return false;
    image = at - static_cast<uintptr_t>(static_cast<intptr_t>(c.self));
    return module_at(image + c.type) && module_at(image + c.hierarchy);
}

struct Object {
    uintptr_t complete;  // the whole object (the pointer minus the locator's offset)
    uintptr_t hierarchy;
    uintptr_t image;
    char raw[kNameLen];
    char name[kNameLen];
};

bool object_at(uintptr_t p, Object& o) {
    if (p < 0x10000 || (p & 7)) return false;
    uintptr_t vt = 0;
    Col c = {};
    uintptr_t image = 0;
    if (!rd(p, vt) || !col_of_vtable(vt, c, image) || !type_name(image + c.type, o.raw)) return false;
    o.complete = p - c.offset;
    o.hierarchy = image + c.hierarchy;
    o.image = image;
    demangle(o.raw, o.name, sizeof(o.name));
    return true;
}

// Where base class `name` ("TESForm@@") sits in the object, from the
// ClassHierarchyDescriptor {signature, attributes, count, BaseClassArray RVA};
// a BaseClassDescriptor is {TypeDescriptor RVA, contained bases, mdisp, pdisp,
// vdisp, attributes, ClassHierarchyDescriptor RVA}.
bool base_at(const Object& o, const char* name, uintptr_t& at) {
    uint32_t h[4] = {};
    if (!rd(o.hierarchy, h)) return false;
    const uint32_t count = (std::min)(h[2], 64u);
    for (uint32_t i = 0; i < count; i++) {
        int32_t bcd = 0;
        int32_t b[5] = {};
        char raw[kNameLen];
        if (!rd(o.image + h[3] + 4 * i, bcd) || !rd(o.image + bcd, b) || !type_name(o.image + b[0], raw) ||
            !type_is(raw, name))
            continue;
        if (b[3] != -1) return false;  // a virtual base: not followed
        at = o.complete + b[2];
        return true;
    }
    return false;
}

// ---- Forms ----

// The name of the plugin a form ID's top byte (or, for FE, its light index)
// names in the load order.
void plugin_by_id(uint32_t id, char* dst, size_t n) {
    const uint32_t index = id >> 24;
    if (index == 0xFF) _snprintf_s(dst, n, _TRUNCATE, "created in game (0xFF, kept in the save)");
    else if (index == 0xFE) {
        const uint32_t light = (id >> 12) & 0xFFF;
        if (g_light_known[light]) _snprintf_s(dst, n, _TRUNCATE, "%s", g_light[light]);
        else _snprintf_s(dst, n, _TRUNCATE, "light plugin FE:%03X%s", light, g_plugin_count ? ", not in the load order" : "");
    } else if (g_plugin_known[index]) _snprintf_s(dst, n, _TRUNCATE, "%s", g_plugins[index]);
    else if (g_plugin_count) _snprintf_s(dst, n, _TRUNCATE, "plugin 0x%02X, not in the load order", index);
    else _snprintf_s(dst, n, _TRUNCATE, "plugin 0x%02X (load order not read)", index);
}

// A plugin file's name from a ModInfo* (TESFile).
bool mod_name(uintptr_t mod, char* dst, size_t n) {
    return mod && read_cstr(mod + kModInfoName, dst, n, 4);
}

void tally(const char* plugin) {
    for (uint32_t i = 0; i < g_tally_count; i++)
        if (_stricmp(g_tally[i].name, plugin) == 0) {
            if (g_tally[i].forms < 0xFFFF) g_tally[i].forms++;
            return;
        }
    if (g_tally_count >= kMaxTally) return;
    Tally& t = g_tally[g_tally_count];
    strncpy_s(t.name, plugin, _TRUNCATE);
    t.rank = static_cast<uint16_t>(++g_tally_count);
    t.forms = 1;
}

struct Form {
    uintptr_t at;
    uint32_t id;
    uint32_t flags;
    uint8_t type;
    bool ref;
    char name[72];
    char defined[kPluginNameLen];  // the plugin that defines it
    char changed[kPluginNameLen];  // the last plugin that changes it, when another
};

bool form_of(const Object& o, Form& f) {
    uintptr_t at = 0;
    uint8_t head[0x1C] = {};
    if (!base_at(o, "TESForm@@", at) || !read_raw(at, head, sizeof(head))) return false;
    f.at = at;
    f.type = head[kFormType];
    memcpy(&f.flags, head + kFormFlags, 4);
    memcpy(&f.id, head + kFormId, 4);
    f.name[0] = f.defined[0] = f.changed[0] = '\0';
    uintptr_t full = 0;
    if (base_at(o, "TESFullName@@", full) && !read_fixed_string(full + kFullNameString, f.name, sizeof(f.name)))
        f.name[0] = '\0';
    uintptr_t files = 0;
    uintptr_t entries = 0;
    uint32_t count = 0;
    if (rd(at + kFormFiles, files) && files && rd(files, entries) && rd(files + 8, count) && entries && count &&
        count < 256) {
        uintptr_t first = 0, last = 0;
        if (rd(entries, first)) mod_name(first, f.defined, sizeof(f.defined));
        if (count > 1 && rd(entries + 8 * (count - 1), last) && last != first)
            mod_name(last, f.changed, sizeof(f.changed));
    }
    if (!f.defined[0]) plugin_by_id(f.id, f.defined, sizeof(f.defined));
    uintptr_t refr = 0;
    f.ref = base_at(o, "TESObjectREFR@@", refr);
    return true;
}

void count_form(const Form& f) {
    tally(f.defined);
    if (f.changed[0]) tally(f.changed);
}

// "[Defined.esp]" or "[Defined.esp, last changed by Other.esp]".
void plugin_label(const Form& f, char* dst, size_t n) {
    if (f.changed[0]) _snprintf_s(dst, n, _TRUNCATE, "[%s, last changed by %s]", f.defined, f.changed);
    else _snprintf_s(dst, n, _TRUNCATE, "[%s]", f.defined);
}

// `TESNPC 0x0001234A "Name" [Mod.esp]`, for a pointer to a form.
void form_brief(uintptr_t p, char* dst, size_t n) {
    Object o;
    Form f;
    if (!p) {
        _snprintf_s(dst, n, _TRUNCATE, "none");
        return;
    }
    if (!object_at(p, o) || !form_of(o, f)) {
        _snprintf_s(dst, n, _TRUNCATE, "0x%016IX (not a readable form)", p);
        return;
    }
    count_form(f);
    char plugin[kPluginNameLen * 2 + 32];
    plugin_label(f, plugin, sizeof(plugin));
    _snprintf_s(dst, n, _TRUNCATE, "%s 0x%08X%s%s%s %s", o.name, f.id, f.name[0] ? " \"" : "", f.name,
                f.name[0] ? "\"" : "", plugin);
}

void describe_object(const Object& o, uintptr_t p, char* dst, size_t n) {
    Form f;
    if (form_of(o, f)) {
        count_form(f);
        char plugin[kPluginNameLen * 2 + 32];
        plugin_label(f, plugin, sizeof(plugin));
        _snprintf_s(dst, n, _TRUNCATE, "%s form 0x%08X%s%s%s %s (form type 0x%02X%s%s)", o.name, f.id,
                    f.name[0] ? " \"" : "", f.name, f.name[0] ? "\"" : "", plugin, static_cast<unsigned>(f.type),
                    (f.flags & kFormFlagDeleted) ? ", deleted" : "", (f.flags & kFormFlagDisabled) ? ", disabled" : "");
        if (f.ref) {
            uintptr_t base = 0, cell = 0;
            char text[200];
            if (rd(f.at + kRefrBaseForm, base)) {
                form_brief(base, text, sizeof(text));
                append(dst, n, " | base: %s", text);
            }
            if (rd(f.at + kRefrParentCell, cell) && cell) {
                form_brief(cell, text, sizeof(text));
                append(dst, n, " | cell: %s", text);
            }
        }
    } else {
        _snprintf_s(dst, n, _TRUNCATE, "%s", o.name);
        uintptr_t net = 0;
        char name[64];
        if (base_at(o, "NiObjectNET@@", net) && read_fixed_string(net + kNiObjectNetName, name, sizeof(name)))
            append(dst, n, " \"%s\"", name);
    }
    if (p != o.complete) append(dst, n, " (0x%IX into it)", p - o.complete);
}

// What a register or stack value points at. True when it is worth listing from
// the stack: an object, a form, a vtable or code.
bool describe(uintptr_t v, char* dst, size_t n, bool full) {
    dst[0] = '\0';
    if (v < 0x10000) return false;
    Object o;
    if (const Module* m = module_at(v)) {
        const uintptr_t off = v - m->base;
        if (is_code(v)) {
            _snprintf_s(dst, n, _TRUNCATE, "%s+0x%IX (code)", m->name, off);
            return true;
        }
        Col c = {};
        uintptr_t image = 0;
        char raw[kNameLen], name[kNameLen];
        if (col_of_vtable(v, c, image) && type_name(image + c.type, raw)) {
            demangle(raw, name, sizeof(name));
            _snprintf_s(dst, n, _TRUNCATE, "%s+0x%IX (vtable of %s)", m->name, off, name);
            return true;
        }
        if (object_at(v, o)) {
            char text[kTextLen];
            describe_object(o, v, text, sizeof(text));
            _snprintf_s(dst, n, _TRUNCATE, "%s+0x%IX (static object: %s)", m->name, off, text);
            return true;
        }
        _snprintf_s(dst, n, _TRUNCATE, "%s+0x%IX (data)", m->name, off);
        return false;
    }
    if (object_at(v, o)) {
        describe_object(o, v, dst, n);
        return true;
    }
    if (!full) return false;
    if (v >= g_stack_lo && v < g_stack_hi && g_have_ctx) {
        if (v >= g_ctx.Rsp) _snprintf_s(dst, n, _TRUNCATE, "the stack (RSP+0x%IX)", static_cast<uintptr_t>(v - g_ctx.Rsp));
        else _snprintf_s(dst, n, _TRUNCATE, "the stack (RSP-0x%IX)", static_cast<uintptr_t>(g_ctx.Rsp - v));
        return false;
    }
    char text[64];
    if (read_text(v, text, sizeof(text))) {
        _snprintf_s(dst, n, _TRUNCATE, "text \"%s\"", text);
        return false;
    }
    MEMORY_BASIC_INFORMATION m = {};
    if (!VirtualQuery(reinterpret_cast<LPCVOID>(v), &m, sizeof(m)) || m.State == MEM_FREE)
        _snprintf_s(dst, n, _TRUNCATE, "free memory");
    else if (m.State == MEM_RESERVE)
        _snprintf_s(dst, n, _TRUNCATE, "reserved memory (not committed)");
    else if (!readable(v, 8))
        _snprintf_s(dst, n, _TRUNCATE, "unreadable memory (protection 0x%lX)", m.Protect);
    return false;
}

// ---- Sections ----

const char* exception_name(DWORD code) {
    switch (code) {
    case EXCEPTION_ACCESS_VIOLATION: return "EXCEPTION_ACCESS_VIOLATION";
    case EXCEPTION_IN_PAGE_ERROR: return "EXCEPTION_IN_PAGE_ERROR";
    case EXCEPTION_ILLEGAL_INSTRUCTION: return "EXCEPTION_ILLEGAL_INSTRUCTION";
    case EXCEPTION_PRIV_INSTRUCTION: return "EXCEPTION_PRIV_INSTRUCTION";
    case EXCEPTION_STACK_OVERFLOW: return "EXCEPTION_STACK_OVERFLOW";
    case EXCEPTION_INT_DIVIDE_BY_ZERO: return "EXCEPTION_INT_DIVIDE_BY_ZERO";
    case EXCEPTION_INT_OVERFLOW: return "EXCEPTION_INT_OVERFLOW";
    case EXCEPTION_FLT_DIVIDE_BY_ZERO: return "EXCEPTION_FLT_DIVIDE_BY_ZERO";
    case EXCEPTION_FLT_INVALID_OPERATION: return "EXCEPTION_FLT_INVALID_OPERATION";
    case EXCEPTION_FLT_OVERFLOW: return "EXCEPTION_FLT_OVERFLOW";
    case EXCEPTION_FLT_UNDERFLOW: return "EXCEPTION_FLT_UNDERFLOW";
    case EXCEPTION_FLT_STACK_CHECK: return "EXCEPTION_FLT_STACK_CHECK";
    case EXCEPTION_FLT_DENORMAL_OPERAND: return "EXCEPTION_FLT_DENORMAL_OPERAND";
    case EXCEPTION_FLT_INEXACT_RESULT: return "EXCEPTION_FLT_INEXACT_RESULT";
    case EXCEPTION_ARRAY_BOUNDS_EXCEEDED: return "EXCEPTION_ARRAY_BOUNDS_EXCEEDED";
    case EXCEPTION_DATATYPE_MISALIGNMENT: return "EXCEPTION_DATATYPE_MISALIGNMENT";
    case EXCEPTION_NONCONTINUABLE_EXCEPTION: return "EXCEPTION_NONCONTINUABLE_EXCEPTION";
    case EXCEPTION_INVALID_DISPOSITION: return "EXCEPTION_INVALID_DISPOSITION";
    case EXCEPTION_GUARD_PAGE: return "EXCEPTION_GUARD_PAGE";
    case EXCEPTION_INVALID_HANDLE: return "EXCEPTION_INVALID_HANDLE";
    case EXCEPTION_BREAKPOINT: return "EXCEPTION_BREAKPOINT";
    case EXCEPTION_SINGLE_STEP: return "EXCEPTION_SINGLE_STEP";
    case 0xC0000017: return "STATUS_NO_MEMORY";
    case 0xC0000374: return "STATUS_HEAP_CORRUPTION";
    case 0xC0000409: return "STATUS_STACK_BUFFER_OVERRUN";
    case 0x40000015: return "STATUS_FATAL_APP_EXIT (abort)";
    case 0xE06D7363: return "C++ exception";
    default: return "unknown exception";
    }
}

DWORD64 reg_value(size_t i) {
    const DWORD64 regs[kRegCount] = { g_ctx.Rax, g_ctx.Rbx, g_ctx.Rcx, g_ctx.Rdx, g_ctx.Rsi, g_ctx.Rdi,
                                      g_ctx.Rbp, g_ctx.Rsp, g_ctx.R8,  g_ctx.R9,  g_ctx.R10, g_ctx.R11,
                                      g_ctx.R12, g_ctx.R13, g_ctx.R14, g_ctx.R15, g_ctx.Rip };
    return regs[i];
}

// The registers and the stack, annotated. Plugins are counted in the order a
// form turns up: RCX (the object a member function runs on) first, then the
// argument registers, the others, then the stack from its top.
void analyse() {
    g_hit_count = 0;
    g_scanned = 0;
    for (auto& r : g_reg_text) r[0] = '\0';
    if (!g_have_ctx) return;
    static constexpr size_t kOrder[] = { 2, 3, 8, 9, 0, 1, 4, 5, 6, 10, 11, 12, 13, 14, 15, 16, 7 };
    for (const size_t i : kOrder) describe(static_cast<uintptr_t>(reg_value(i)), g_reg_text[i], kTextLen, true);

    const uintptr_t rsp = g_ctx.Rsp;
    if (rsp < g_stack_lo || rsp >= g_stack_hi) return;
    for (uint32_t slot = 0; slot < kScanSlots && g_hit_count < kMaxHits; slot++) {
        const uintptr_t at = rsp + slot * 8;
        if (at + 8 > g_stack_hi) break;
        uintptr_t v = 0;
        if (!rd(at, v)) break;
        g_scanned = slot + 1;
        bool seen = false;
        for (uint32_t k = 0; k < slot && !seen; k++) seen = g_seen[k] == v;
        g_seen[slot] = v;
        if (seen) continue;
        Hit& h = g_hits[g_hit_count];
        if (!describe(v, h.text, sizeof(h.text), false)) continue;
        h.offset = slot * 8;
        h.value = v;
        g_hit_count++;
    }
}

void section_summary() {
    char where[kNameLen + 32];
    location(reinterpret_cast<uintptr_t>(g_rec.ExceptionAddress), where, sizeof(where));
    out("Crashed in: %s (%s)\n", where, exception_name(g_rec.ExceptionCode));

    out("Plugins involved: the plugins whose forms are in the registers and on the stack, in the order they turn up\n"
        "(the game's own Fallout4.esm and DLC .esm files are in most crashes; look at the others first):\n");
    uint32_t listed = 0;
    for (uint32_t rank = 1; rank <= g_tally_count; rank++)
        for (uint32_t i = 0; i < g_tally_count; i++) {
            if (g_tally[i].rank != rank) continue;
            out("  %u. %s: %u form%s\n", ++listed, g_tally[i].name, static_cast<unsigned>(g_tally[i].forms),
                g_tally[i].forms == 1 ? "" : "s");
        }
    if (!listed) out("  none: no game form in the registers or on the stack.\n");
}

void section_exception() {
    out("\n[Exception]\n");
    char where[kNameLen + 32];
    const uintptr_t addr = reinterpret_cast<uintptr_t>(g_rec.ExceptionAddress);
    location(addr, where, sizeof(where));
    out("  Code:    0x%08lX %s%s\n", g_rec.ExceptionCode, exception_name(g_rec.ExceptionCode),
        (g_rec.ExceptionFlags & EXCEPTION_NONCONTINUABLE) ? " (noncontinuable)" : "");
    out("  Address: 0x%016IX %s\n", addr, where);
    if ((g_rec.ExceptionCode == EXCEPTION_ACCESS_VIOLATION || g_rec.ExceptionCode == EXCEPTION_IN_PAGE_ERROR) &&
        g_rec.NumberParameters >= 2) {
        const ULONG_PTR kind = g_rec.ExceptionInformation[0];
        const uintptr_t target = g_rec.ExceptionInformation[1];
        const char* verb = kind == 0 ? "reading" : kind == 1 ? "writing" : kind == 8 ? "executing (DEP)" : "touching";
        char text[kTextLen];
        if (target < 0x10000) _snprintf_s(text, _TRUNCATE, "a null pointer plus 0x%IX", target);
        else describe(target, text, sizeof(text), true);
        out("  Access:  %s 0x%016IX%s%s\n", verb, target, text[0] ? ", " : "", text);
    }
    if (g_rec.ExceptionCode == 0xE06D7363) {
        char cxx[kTextLen];
        DescribeCxxException(&g_rec, cxx, sizeof(cxx));
        out("  C++:     %s\n", cxx);
    }

    char name[128] = {};
    if (g_thread_description && g_thread) {
        PWSTR w = nullptr;
        if (SUCCEEDED(g_thread_description(g_thread, &w)) && w) {
            if (w[0]) WideCharToMultiByte(CP_UTF8, 0, w, -1, name, static_cast<int>(sizeof(name) - 1), nullptr, nullptr);
            LocalFree(w);
        }
    }
    out("  Thread:  %lu%s%s%s%s\n", g_tid, name[0] ? " \"" : "", name, name[0] ? "\"" : "",
        g_tid == g_render_tid ? ", the game's main thread (it presents the frames)" : "");
    if (g_have_ctx)
        out("  Stack:   RSP 0x%016llX in 0x%016IX-0x%016IX (%Iu KiB used)\n", g_ctx.Rsp, g_stack_lo, g_stack_hi,
            g_ctx.Rsp >= g_stack_lo && g_ctx.Rsp < g_stack_hi ? static_cast<uintptr_t>((g_stack_hi - g_ctx.Rsp) >> 10)
                                                              : uintptr_t(0));
}

void section_registers() {
    out("\n[Registers]\n");
    if (!g_have_ctx) {
        out("  no context record\n");
        return;
    }
    for (size_t i = 0; i < kRegCount; i++) out("  %s 0x%016llX  %s\n", kRegNames[i], reg_value(i), g_reg_text[i]);
    out("  EFLAGS 0x%08lX\n", g_ctx.EFlags);
}

// The folders of the loaded modules (Windows' own left out): PDBs next to
// their module are found, and no symbol server is asked.
void build_symbol_path() {
    g_sympath[0] = L'\0';
    size_t used = 0;
    const size_t windir_len = wcslen(g_windir);
    for (size_t i = 0; i < g_mod_count; i++) {
        const wchar_t* path = g_mods[i].path;
        const wchar_t* slash = wcsrchr(path, L'\\');
        if (!slash || path[0] == L'\\') continue;
        const size_t len = static_cast<size_t>(slash - path);
        if (windir_len && len >= windir_len && _wcsnicmp(path, g_windir, windir_len) == 0) continue;
        bool dup = false;
        for (size_t k = 0; k < i && !dup; k++) {
            const wchar_t* other = g_mods[k].path;
            const wchar_t* other_slash = wcsrchr(other, L'\\');
            dup = other_slash && static_cast<size_t>(other_slash - other) == len && _wcsnicmp(other, path, len) == 0;
        }
        if (dup || used + len + 2 >= sizeof(g_sympath) / sizeof(g_sympath[0])) continue;
        if (used) g_sympath[used++] = L';';
        wmemcpy(g_sympath + used, path, len);
        used += len;
        g_sympath[used] = L'\0';
    }
}

void frame_line(uint32_t index, DWORD64 pc, bool symbols) {
    char where[kNameLen + 32];
    location(static_cast<uintptr_t>(pc), where, sizeof(where));
    char sym[400] = {};
    if (symbols) {
        // A return address is just past its call: look up the call.
        const DWORD64 at = index ? pc - 1 : pc;
        auto* s = reinterpret_cast<SYMBOL_INFO*>(g_symbol);
        memset(g_symbol, 0, sizeof(g_symbol));
        s->SizeOfStruct = sizeof(SYMBOL_INFO);
        s->MaxNameLen = 255;
        DWORD64 disp = 0;
        if (g_dbg.from_addr(g_process, at, &disp, s)) {
            memset(&g_modinfo, 0, sizeof(g_modinfo));
            g_modinfo.SizeOfStruct = sizeof(g_modinfo);
            const bool exported =
                g_dbg.module_info && g_dbg.module_info(g_process, at, &g_modinfo) && g_modinfo.SymType == SymExport;
            // The nearest export of a module without a PDB is often another function.
            if (!exported || disp < 0x1000)
                _snprintf_s(sym, _TRUNCATE, " %s+0x%llX%s", s->Name, disp, exported ? " (nearest export)" : "");
        }
        IMAGEHLP_LINE64 line = {};
        line.SizeOfStruct = sizeof(line);
        DWORD line_disp = 0;
        if (g_dbg.line_from_addr && g_dbg.line_from_addr(g_process, at, &line_disp, &line) && line.FileName)
            append(sym, sizeof(sym), " (%s:%lu)", line.FileName, line.LineNumber);
    }
    out("  #%02u 0x%016llX %s%s\n", index, pc, where, sym);
}

// The return addresses from the unwind data (RtlVirtualUnwind), the way the
// system's own exception dispatch walks the stack.
uint32_t walk_stack(DWORD64 (&pcs)[kMaxFrames]) {
    CONTEXT ctx = g_ctx;
    uint32_t count = 0;
    while (count < kMaxFrames && ctx.Rip) {
        pcs[count++] = ctx.Rip;
        DWORD64 image = 0;
        PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(ctx.Rip, &image, nullptr);
        if (!fn) {
            // A leaf function: the return address is at the top of the stack.
            uintptr_t ret = 0;
            if (!rd(static_cast<uintptr_t>(ctx.Rsp), ret)) break;
            ctx.Rip = ret;
            ctx.Rsp += 8;
        } else {
            PVOID handler_data = nullptr;
            DWORD64 establisher = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, ctx.Rip, fn, &ctx, &handler_data, &establisher, nullptr);
        }
        if (ctx.Rsp < g_stack_lo || ctx.Rsp >= g_stack_hi) break;
        if (ctx.Rip && !is_code(static_cast<uintptr_t>(ctx.Rip))) break;
    }
    return count;
}

void section_call_stack() {
    if (!g_have_ctx) {
        out("\n[Call stack]\n  no context record\n");
        return;
    }
    DWORD64 pcs[kMaxFrames] = {};
    const uint32_t count = walk_stack(pcs);

    bool symbols = false;
    DWORD old_options = 0;
    if (g_dbg.ok() && g_process) {
        old_options = g_dbg.get_options();
        g_dbg.set_options(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_FAIL_CRITICAL_ERRORS | SYMOPT_NO_PROMPTS |
                          SYMOPT_LOAD_LINES);
        build_symbol_path();
        symbols = g_dbg.init(g_process, g_sympath[0] ? g_sympath : nullptr, TRUE) != FALSE;
        if (!symbols) g_dbg.set_options(old_options);
    }

    out("\n[Call stack] %u frames (unwind data; function names where a PDB is next to the module%s)\n", count,
        symbols ? "" : ", none: dbghelp.dll is not available");
    char seen[16][64];
    uint32_t seen_count = 0;
    out("  Modules on it:");
    for (uint32_t i = 0; i < count; i++) {
        const Module* m = module_at(static_cast<uintptr_t>(pcs[i]));
        const char* name = m ? m->name : "?";
        bool dup = false;
        for (uint32_t k = 0; k < seen_count && !dup; k++) dup = _stricmp(seen[k], name) == 0;
        if (dup || seen_count >= 16) continue;
        strcpy_s(seen[seen_count++], name);
        out("%s %s", seen_count == 1 ? "" : ",", name);
    }
    out("\n");
    flush();
    for (uint32_t i = 0; i < count; i++) frame_line(i, pcs[i], symbols);

    if (symbols) {
        g_dbg.cleanup(g_process);
        g_dbg.set_options(old_options);
    }
}

void section_stack() {
    out("\n[Stack] objects, forms, vtables and code addresses in the top %u slots from RSP (%u read), each value once\n",
        kScanSlots, g_scanned);
    for (uint32_t i = 0; i < g_hit_count; i++)
        out("  RSP+0x%04X 0x%016IX  %s\n", g_hits[i].offset, g_hits[i].value, g_hits[i].text);
    if (!g_hit_count) out("  none\n");
}

void section_session() {
    out("\n[Session]\n");
    out("  %s: release %s, commit %s\n", FO4RTX_PRODUCT_NAME, FO4RTX_RELEASE, FO4RTX_COMMIT);
    out("  Game: %s\n", g_game);
    FILETIME created, exited, kernel, user, now;
    GetSystemTimeAsFileTime(&now);
    if (GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) {
        const uint64_t c = SessionFiles::ft64(created);
        const uint64_t t = SessionFiles::ft64(now);
        if (t > c) out("  Running for: %llu s\n", (t - c) / 10000000ull);
    }
    if (g_place_valid) {
        const ULONGLONG ago = (GetTickCount64() - g_place_tick) / 1000;
        out("  Place: %.255s, read %llu s before the crash\n", g_place, ago);
    } else {
        out("  Place: unknown (no player in a cell yet)\n");
    }
    MEMORYSTATUSEX ms = {};
    ms.dwLength = sizeof(ms);
    PROCESS_MEMORY_COUNTERS_EX pmc = {};
    pmc.cb = sizeof(pmc);
    if (GlobalMemoryStatusEx(&ms) &&
        GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc)))
        out("  Memory: process private %llu MiB, working set %llu MiB | system RAM %llu of %llu MiB free, commit %llu "
            "of %llu MiB free\n",
            static_cast<unsigned long long>(pmc.PrivateUsage >> 20),
            static_cast<unsigned long long>(pmc.WorkingSetSize >> 20), ms.ullAvailPhys >> 20, ms.ullTotalPhys >> 20,
            ms.ullAvailPageFile >> 20, ms.ullTotalPageFile >> 20);
    out("  FO4RemixPlugin.log, f4se.log, remix-dxvk.log and loadorder.txt (with every F4SE plugin and DLL) are in the\n"
        "  session's zip in rtx-remix\\logs\\archive.\n");
}

void section_load_order() {
    uint32_t known = 0;
    for (const bool k : g_plugin_known) known += k ? 1u : 0u;
    uint32_t light = 0;
    for (const bool k : g_light_known) light += k ? 1u : 0u;
    if (!known && !light) {
        out("\n[Load order] not read (the game's data was not loaded yet)\n");
        return;
    }
    out("\n[Load order] %u plugins and %u light plugins, the engine's list\n", known, light);
    for (uint32_t i = 0; i < 256; i++)
        if (g_plugin_known[i]) out("  %02X     %s\n", i, g_plugins[i]);
    for (uint32_t i = 0; i < kLightPlugins; i++)
        if (g_light_known[i]) out("  FE:%03X %s\n", i, g_light[i]);
    flush();
}

// The file version in the module's version resource (VS_FIXEDFILEINFO).
bool file_version(uintptr_t base, char* dst, size_t n) {
    __try {
        const HMODULE m = reinterpret_cast<HMODULE>(base);
        const HRSRC r = FindResourceW(m, MAKEINTRESOURCEW(VS_VERSION_INFO), MAKEINTRESOURCEW(16));
        const HGLOBAL g = r ? LoadResource(m, r) : nullptr;
        const auto* p = g ? static_cast<const uint8_t*>(LockResource(g)) : nullptr;
        const DWORD size = r ? SizeofResource(m, r) : 0;
        if (!p || size < sizeof(VS_FIXEDFILEINFO)) return false;
        for (DWORD at = 0; at + sizeof(VS_FIXEDFILEINFO) <= size && at < 256; at += 4) {
            const auto* fi = reinterpret_cast<const VS_FIXEDFILEINFO*>(p + at);
            if (fi->dwSignature != 0xFEEF04BD) continue;
            _snprintf_s(dst, n, _TRUNCATE, "%u.%u.%u.%u", static_cast<unsigned>(HIWORD(fi->dwFileVersionMS)),
                        static_cast<unsigned>(LOWORD(fi->dwFileVersionMS)),
                        static_cast<unsigned>(HIWORD(fi->dwFileVersionLS)),
                        static_cast<unsigned>(LOWORD(fi->dwFileVersionLS)));
            return true;
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void section_modules() {
    out("\n[Modules] %Iu loaded (base-end, name, file version, path)\n", g_mod_count);
    for (size_t i = 0; i < g_mod_count; i++) {
        const Module& m = g_mods[i];
        char version[48];
        if (!file_version(m.base, version, sizeof(version))) strcpy_s(version, "-");
        char path[MAX_PATH * 3];
        if (!WideCharToMultiByte(CP_UTF8, 0, m.path, -1, path, static_cast<int>(sizeof(path)), nullptr, nullptr))
            path[0] = '\0';
        out("  0x%016IX-0x%016IX %s %s %s\n", m.base, m.end, m.name, version, path);
        if (g_len > kBufSize / 2) flush();
    }
}

// ---- The writer ----

using Section = void (*)();

void run(Section s) {
    __try {
        s();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out("\n  (this part stopped at exception 0x%08lX inside the crash log writer)\n", GetExceptionCode());
    }
    flush();
}

void copy_exception() {
    __try {
        g_rec = *g_ep->ExceptionRecord;
        g_have_ctx = g_ep->ContextRecord != nullptr;
        if (g_have_ctx) g_ctx = *g_ep->ContextRecord;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_have_ctx = false;
    }
}

void write_log() {
    copy_exception();
    wchar_t path[MAX_PATH + 64];
    _snwprintf_s(path, _TRUNCATE, L"%s%S", g_dir, g_name);
    g_file = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (g_file == INVALID_HANDLE_VALUE) return;
    InterlockedExchange(&g_opened, 1);
    g_len = 0;
    memset(g_tally, 0, sizeof(g_tally));
    g_tally_count = 0;

    SYSTEMTIME t;
    GetLocalTime(&t);
    out("%s crash log, %04u-%02u-%02u %02u:%02u:%02u\n", FO4RTX_PRODUCT_NAME, static_cast<unsigned>(t.wYear),
        static_cast<unsigned>(t.wMonth), static_cast<unsigned>(t.wDay), static_cast<unsigned>(t.wHour),
        static_cast<unsigned>(t.wMinute), static_cast<unsigned>(t.wSecond));
    out("Written by FO4RemixPlugin.dll when the game crashed; any other crash logger runs after it. Send the\n"
        "session's zip from rtx-remix\\logs\\archive (FO4RTX-Reporter.exe writes it when the game closes).\n\n");
    flush();

    run(load_modules);
    run(analyse);
    run(section_summary);
    run(section_exception);
    run(section_registers);
    run(section_call_stack);
    run(section_stack);
    run(section_session);
    run(section_load_order);
    run(section_modules);
    out("\n[End]\n");
    flush();
    FlushFileBuffers(g_file);
    CloseHandle(g_file);
    g_file = INVALID_HANDLE_VALUE;
}

void write_guarded() {
    __try {
        write_log();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    InterlockedExchange(&g_finished, 1);
}

DWORD WINAPI writer_thread(LPVOID) {
    // Loaded now: loading a DLL at the crash could wait on the loader lock the
    // crashing thread holds.
    if (const HMODULE h = LoadLibraryExW(L"dbghelp.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)) {
        g_dbg.init = reinterpret_cast<decltype(g_dbg.init)>(GetProcAddress(h, "SymInitializeW"));
        g_dbg.cleanup = reinterpret_cast<decltype(g_dbg.cleanup)>(GetProcAddress(h, "SymCleanup"));
        g_dbg.get_options = reinterpret_cast<decltype(g_dbg.get_options)>(GetProcAddress(h, "SymGetOptions"));
        g_dbg.set_options = reinterpret_cast<decltype(g_dbg.set_options)>(GetProcAddress(h, "SymSetOptions"));
        g_dbg.from_addr = reinterpret_cast<decltype(g_dbg.from_addr)>(GetProcAddress(h, "SymFromAddr"));
        g_dbg.line_from_addr = reinterpret_cast<decltype(g_dbg.line_from_addr)>(GetProcAddress(h, "SymGetLineFromAddr64"));
        g_dbg.module_info = reinterpret_cast<decltype(g_dbg.module_info)>(GetProcAddress(h, "SymGetModuleInfo64"));
    }
    for (;;) {
        if (WaitForSingleObject(g_request, INFINITE) != WAIT_OBJECT_0) return 0;
        write_guarded();
        SetEvent(g_done);
    }
}

// Writes the crash log once (again after a handler resumed the game, up to
// kMaxLogs per session) and returns its file name, or null when none was
// written. Allocates nothing on this thread.
const char* on_crash(EXCEPTION_POINTERS* ep) {
    if (!g_enabled || !ep || !ep->ExceptionRecord || g_logs >= kMaxLogs) return nullptr;
    if (InterlockedExchange(&g_busy, 1) != 0) return nullptr;
    const LONG n = InterlockedIncrement(&g_logs);

    g_ep = ep;
    g_tid = GetCurrentThreadId();
    const auto* tib = reinterpret_cast<const NT_TIB*>(NtCurrentTeb());
    g_stack_lo = reinterpret_cast<uintptr_t>(tib->StackLimit);
    g_stack_hi = reinterpret_cast<uintptr_t>(tib->StackBase);
    g_thread = nullptr;
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_thread, 0, FALSE,
                    DUPLICATE_SAME_ACCESS);
    SYSTEMTIME t;
    GetLocalTime(&t);
    _snprintf_s(g_name, _TRUNCATE, "crash-%04u-%02u-%02u_%02u-%02u-%02u", static_cast<unsigned>(t.wYear),
                static_cast<unsigned>(t.wMonth), static_cast<unsigned>(t.wDay), static_cast<unsigned>(t.wHour),
                static_cast<unsigned>(t.wMinute), static_cast<unsigned>(t.wSecond));
    // A second log in one session (a handler resumed the game after the first) gets a number.
    if (n > 1) append(g_name, sizeof(g_name), "-%ld", n);
    append(g_name, sizeof(g_name), ".txt");
    InterlockedExchange(&g_finished, 0);
    InterlockedExchange(&g_opened, 0);

    // The writer thread does the work; when it is gone (the process is
    // exiting), this thread does.
    bool here = !g_worker || WaitForSingleObject(g_worker, 0) == WAIT_OBJECT_0;
    if (!here) {
        SetEvent(g_request);
        const HANDLE handles[] = { g_done, g_worker };
        const DWORD r = WaitForMultipleObjects(2, handles, FALSE, kWaitMs);
        here = r == WAIT_OBJECT_0 + 1 && !g_finished && g_file == INVALID_HANDLE_VALUE;
    }
    if (here) write_guarded();
    return g_opened ? g_name : nullptr;
}

// One line in FO4RemixPlugin.log without taking the stream's lock, which the
// crashing thread may hold.
void plugin_log_line(const char* text) {
    FILE* f = F4SECompat::GetLogFile();
    if (!f) return;
    char line[512];
    const int n = _snprintf_s(line, _TRUNCATE, "FO4RemixPlugin: [Crash] %s\n", text);
    if (n > 0) _fwrite_nolock(line, 1, static_cast<size_t>(n), f);
    _fflush_nolock(f);
}

// After the next handler returned `verdict`: a handler that resumed the game
// (EXCEPTION_CONTINUE_EXECUTION) is noted at the end of the log, and the next
// crash gets a log of its own.
void after_chain(LONG verdict) {
    // Only the thread whose crash was written; and not while the writer still
    // runs (it timed out): it owns the file and the state.
    if (!g_enabled || !g_busy || g_tid != GetCurrentThreadId() || !g_finished) return;
    if (g_thread) {
        CloseHandle(g_thread);
        g_thread = nullptr;
    }
    if (verdict != EXCEPTION_CONTINUE_EXECUTION || !g_opened) return;

    wchar_t path[MAX_PATH + 64];
    _snwprintf_s(path, _TRUNCATE, L"%s%S", g_dir, g_name);
    const HANDLE f = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                 FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        static const char kLine[] = "\nA crash handler resumed the game after this exception; the game kept running.\n";
        DWORD written = 0;
        WriteFile(f, kLine, static_cast<DWORD>(sizeof(kLine) - 1), &written, nullptr);
        CloseHandle(f);
    }
    // The next crash gets its own log.
    InterlockedExchange(&g_busy, 0);
}

// The game's own fault while it shuts down (1.11.240): every quit, with or
// without this plugin (A/B test runs, 2026-12-02), faults at
// Fallout4.exe+0x4CB273 reading +0x50 of a global (RVA 0x30EB310) the
// teardown has already cleared. Reported as a crash, it made every launch
// say "the game crashed last time". Only with that global null, so the same
// address faulting while the game runs is still a crash.
// The other versions' addresses (game_addresses.h, feature QuitFault) are
// mapped from the code only; the fault on quit itself was seen on 1.11.240.
bool is_game_exit_fault(const EXCEPTION_POINTERS* ep, uintptr_t* faultRvaOut) {
    const uintptr_t site = GameAddr::Addr(GameAddr::QuitFault_Read);
    const uintptr_t global = GameAddr::Addr(GameAddr::QuitFault_Global);
    if (!site || !global) return false;
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) return false;
    if (reinterpret_cast<uintptr_t>(ep->ExceptionRecord->ExceptionAddress) != site) return false;
    *faultRvaOut = GameAddr::Rva(GameAddr::QuitFault_Read);
    __try {
        return *reinterpret_cast<const uintptr_t*>(global) == 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Set once the game's own exit fault was seen and the process is being ended.
std::atomic<bool> g_exiting{ false };

// Another thread faulted while the process is being ended. The game's texture
// streaming thread does this: the teardown never stopped it, and it reads
// memory that is already released (Fallout4.exe+0x17CDF80 on 1.11.240, test run
// of 2026-12-26). It is part of the same quit, so it is no crash: hold the
// thread until the process ends. If the end takes too long, end it from here.
void hold_thread_while_exiting(const EXCEPTION_POINTERS* ep) {
    char line[160];
    _snprintf_s(line, _TRUNCATE, "thread %lu faulted at 0x%IX while the game was exiting: not reported as a crash",
                GetCurrentThreadId(), reinterpret_cast<uintptr_t>(ep->ExceptionRecord->ExceptionAddress));
    plugin_log_line(line);
    Sleep(10000);
    TerminateProcess(GetCurrentProcess(), 0);
}

// UnhandledExceptionFilter: runs for every exception no frame handled, before
// the registered top-level filter (which the original then calls).
LONG WINAPI hk_unhandled_exception_filter(EXCEPTION_POINTERS* ep) {
    if (ep && ep->ExceptionRecord && g_exiting.load(std::memory_order_acquire)) hold_thread_while_exiting(ep);
    uintptr_t exitFaultRva = 0;
    if (ep && ep->ExceptionRecord && is_game_exit_fault(ep, &exitFaultRva)) {
        g_exiting.store(true, std::memory_order_release);
        // The game was exiting: end it as the exit would have, cleanly.
        char exitLine[128];
        _snprintf_s(exitLine, _TRUNCATE, "the game's own fault while exiting (Fallout4.exe+0x%IX, teardown): "
                    "ended as a normal exit", exitFaultRva);
        plugin_log_line(exitLine);
        Report::OnProcessExit("game exit fault", 0);
        TerminateProcess(GetCurrentProcess(), 0);
    }
    if (ep && ep->ExceptionRecord) {
        g_crashed.store(true, std::memory_order_release);
        const char* file = on_crash(ep);
        char line[256];
        char where[kNameLen + 32] = "?";
        HMODULE mod = nullptr;
        char mod_name[MAX_PATH] = "?";
        const void* addr = ep->ExceptionRecord->ExceptionAddress;
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               static_cast<LPCSTR>(addr), &mod) &&
            mod && GetModuleFileNameA(mod, mod_name, MAX_PATH)) {
            const char* slash = strrchr(mod_name, '\\');
            _snprintf_s(where, _TRUNCATE, "%s+0x%IX", slash ? slash + 1 : mod_name,
                        reinterpret_cast<uintptr_t>(addr) - reinterpret_cast<uintptr_t>(mod));
        }
        _snprintf_s(line, _TRUNCATE, "unhandled exception 0x%08lX at %s, thread %lu%s%s",
                    ep->ExceptionRecord->ExceptionCode, where, GetCurrentThreadId(),
                    file ? "; crash log rtx-remix\\logs\\" : "", file ? file : "");
        plugin_log_line(line);
    }
    const LONG verdict = g_orig_uef ? g_orig_uef(ep) : EXCEPTION_CONTINUE_SEARCH;
    after_chain(verdict);
    return verdict;
}

// Hooks one function through HookChain; false when it could not be hooked.
bool install_hook(void* target, void* detour, void** original, const char* name) {
    const bool ok = HookChain::HookEntry(target, detour, original,
                                         { "Session", name, "[SessionReport] CrashLog" });
    _MESSAGE("FO4RemixPlugin: [Session] crash log hook on %s: %s", name, ok ? "installed" : "FAILED");
    return ok;
}

}  // namespace

void DescribeCxxException(const EXCEPTION_RECORD* er, char* out_text, size_t out_n) {
    // MSVC C++ exception (x64): ExceptionInformation holds the magic number, the
    // thrown object, its ThrowInfo and the image base the ThrowInfo's
    // references are relative to.
    __try {
        if (er->NumberParameters < 4 || er->ExceptionInformation[0] < 0x19930520 ||
            er->ExceptionInformation[0] > 0x19930522) {
            _snprintf_s(out_text, out_n, _TRUNCATE, "C++ exception with an unknown layout");
            return;
        }
        const auto* object = reinterpret_cast<const uint8_t*>(er->ExceptionInformation[1]);
        const auto* info = reinterpret_cast<const int32_t*>(er->ExceptionInformation[2]);
        const uintptr_t image = er->ExceptionInformation[3];
        if (!info) {
            _snprintf_s(out_text, out_n, _TRUNCATE,
                        "C++ rethrow with no exception in flight (a bare 'throw;'), which ends the process");
            return;
        }
        // ThrowInfo {attributes, unwind, forward compat, CatchableTypeArray};
        // CatchableTypeArray {count, CatchableType[]}; CatchableType
        // {properties, TypeDescriptor, ...}; TypeDescriptor's name at +16.
        const auto* types = reinterpret_cast<const int32_t*>(image + info[3]);
        const int count = info[3] ? types[0] : 0;
        const char* name = "?";
        bool is_std_exception = false;
        for (int i = 0; i < count && i < 16; i++) {
            const auto* ct = reinterpret_cast<const int32_t*>(image + types[1 + i]);
            const char* n = reinterpret_cast<const char*>(image + ct[1] + 16);
            if (i == 0) name = n;
            if (strcmp(n, ".?AVexception@std@@") == 0) is_std_exception = true;
        }
        char where[kNameLen + 32];
        location(reinterpret_cast<uintptr_t>(info), where, sizeof(where));
        _snprintf_s(out_text, out_n, _TRUNCATE, "C++ exception %.120s thrown by %s", name, where);
        // MSVC std::exception: the vftable, then the what() string.
        if (is_std_exception && object) {
            const char* what = *reinterpret_cast<const char* const*>(object + sizeof(void*));
            if (what) append(out_text, out_n, ", what() \"%.160s\"", what);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        _snprintf_s(out_text, out_n, _TRUNCATE, "C++ exception (its type could not be read)");
    }
}

void Start() {
    g_enabled = g_config.sessionCrashLog;
    if (!g_enabled) {
        _MESSAGE("FO4RemixPlugin: [Session] crash log off ([SessionReport] CrashLog=0)");
        return;
    }
    g_buf = static_cast<char*>(VirtualAlloc(nullptr, kBufSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    g_request = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!g_buf || !g_request || !g_done) {
        g_enabled = false;
        return;
    }
    wcsncpy_s(g_dir, SessionFiles::logs_dir().c_str(), _TRUNCATE);
    GetWindowsDirectoryW(g_windir, MAX_PATH);
    DuplicateHandle(GetCurrentProcess(), GetCurrentProcess(), GetCurrentProcess(), &g_process, 0, FALSE,
                    DUPLICATE_SAME_ACCESS);
    if (const HMODULE k32 = GetModuleHandleW(L"kernel32.dll"))
        g_thread_description = reinterpret_cast<GetThreadDescriptionFn>(GetProcAddress(k32, "GetThreadDescription"));
    _snprintf_s(g_game, _TRUNCATE, "Fallout4.exe %s, addresses from %s", GameAddr::GameVersionText(),
                GameAddr::AddressSourceText());
    g_worker = CreateThread(nullptr, 0, writer_thread, nullptr, 0, nullptr);

    HMODULE kb = GetModuleHandleW(L"kernelbase.dll");
    void* target = kb ? reinterpret_cast<void*>(GetProcAddress(kb, "UnhandledExceptionFilter")) : nullptr;
    if (!target) {
        const HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
        target = k32 ? reinterpret_cast<void*>(GetProcAddress(k32, "UnhandledExceptionFilter")) : nullptr;
    }
    if (!install_hook(target, reinterpret_cast<void*>(&hk_unhandled_exception_filter),
                      reinterpret_cast<void**>(&g_orig_uef), "UnhandledExceptionFilter"))
        g_enabled = false;
}

void NoteRenderThread() {
    g_render_tid = GetCurrentThreadId();
}

void SetLoadOrder(const std::string& lines) {
    size_t at = 0;
    LONG count = 0;
    while (at < lines.size()) {
        size_t eol = lines.find('\n', at);
        if (eol == std::string::npos) eol = lines.size();
        std::string line = lines.substr(at, eol - at);
        at = eol + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        // "XX Name.esp" or "FE:XXX Name.esl".
        if (line.size() > 7 && line[0] == 'F' && line[1] == 'E' && line[2] == ':' && line[6] == ' ') {
            const unsigned long light = strtoul(line.substr(3, 3).c_str(), nullptr, 16);
            if (light < kLightPlugins) {
                strncpy_s(g_light[light], line.c_str() + 7, _TRUNCATE);
                g_light_known[light] = true;
                count++;
            }
            continue;
        }
        if (line.size() < 4 || line[2] != ' ') continue;
        char* end = nullptr;
        const char hex[3] = { line[0], line[1], '\0' };
        const unsigned long index = strtoul(hex, &end, 16);
        if (!end || *end || index > 0xFD) continue;
        strncpy_s(g_plugins[index], line.c_str() + 3, _TRUNCATE);
        g_plugin_known[index] = true;
        count++;
    }
    InterlockedExchange(&g_plugin_count, count);
}

void NotePlace(const char* text) {
    InterlockedExchange(&g_place_valid, 0);
    strncpy_s(g_place, text ? text : "", _TRUNCATE);
    g_place_tick = GetTickCount64();
    InterlockedExchange(&g_place_valid, 1);
}

bool Crashed() {
    return g_crashed.load(std::memory_order_acquire);
}

}  // namespace CrashLog
}  // namespace Report
