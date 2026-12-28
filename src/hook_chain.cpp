#include "hook_chain.h"

#include "report/fault_report.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <MinHook.h>

#include <algorithm>
#include <cstdio>

// See hook_chain.h and docs/hook-compat.md.

namespace HookChain {
namespace {

constexpr uint32_t kCheckWindow = 600;
constexpr size_t   kSiteBytes   = 32;

struct Tracked {
    Record rec;
    bool   reported = false;   // a change was logged; the site is not checked again
};

// Written by the installers (the load thread, the render thread), read by
// OnPresent and Records.
SRWLOCK              g_lock = SRWLOCK_INIT;
std::vector<Tracked> g_tracked;
uint32_t             g_window = 0;
bool                 g_reportLogged = false;

bool Readable(uintptr_t addr, size_t n) {
    MEMORY_BASIC_INFORMATION mbi = {};
    if (!addr || !VirtualQuery(reinterpret_cast<const void*>(addr), &mbi, sizeof(mbi))) return false;
    if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS))) return false;
    constexpr DWORD kRead = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                            PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    if (!(mbi.Protect & kRead)) return false;
    return addr + n <= reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
}

// Copies up to `cap` bytes from `addr`, fewer at the end of a region.
size_t Copy(uintptr_t addr, uint8_t* out, size_t cap) {
    size_t n = cap;
    while (n && !Readable(addr, n)) --n;
    if (n) std::memcpy(out, reinterpret_cast<const void*>(addr), n);
    return n;
}

HMODULE ModuleOf(uintptr_t addr) {
    HMODULE m = nullptr;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCSTR>(addr), &m))
        return nullptr;
    return m;
}

std::string ModuleName(HMODULE m) {
    char path[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameA(m, path, MAX_PATH);
    const std::string p(path, n);
    const size_t slash = p.find_last_of("\\/");
    return slash == std::string::npos ? p : p.substr(slash + 1);
}

// "Fallout4.exe+0x2212AB0", or the address alone outside a module.
std::string Where(uintptr_t addr) {
    char buf[96];
    if (const HMODULE m = ModuleOf(addr))
        std::snprintf(buf, sizeof(buf), "%s+0x%llX", ModuleName(m).c_str(),
                      static_cast<unsigned long long>(addr - reinterpret_cast<uintptr_t>(m)));
    else
        std::snprintf(buf, sizeof(buf), "0x%llX", static_cast<unsigned long long>(addr));
    return buf;
}

bool Matches(const uint8_t* p, size_t n, const Expect& e) {
    if (!e.len || n < e.len) return false;
    for (size_t i = 0; i < e.len; ++i)
        if (!(e.skip && e.skip[i]) && p[i] != e.bytes[i]) return false;
    return true;
}

Site Classify(uintptr_t at, const uint8_t* p, size_t n, const Expect& e) {
    Site s;
    s.bytes = Hex(p, (std::min)(n, e.len ? (std::min)(e.len, size_t{ 16 }) : size_t{ 14 }));
    if (n < 5) return s;
    if (Matches(p, n, e)) {
        s.state = State::Vanilla;
        s.target = at;
        s.owner = OwnerOf(at);
        return s;
    }
    HookForms::Decoded d;
    const bool detour = DecodeDetour(at, p, n, d);
    s.form = d.form;
    if (detour) {
        s.state = State::Chained;
        s.target = d.target;
        s.owner = OwnerOf(d.target);
        return s;
    }
    if (!e.len) {
        s.state = State::Vanilla;
        s.target = at;
        s.owner = OwnerOf(at);
    }
    return s;
}

// Where a hooked site leads now, when that is executable code; 0 otherwise.
uintptr_t LeadsTo(uintptr_t at, const uint8_t* p, size_t n) {
    const HookForms::Decoded d = HookForms::Decode(p, n, at, &ReadMemory);
    return HookForms::IsDetour(d.form) && Executable(d.target) ? d.target : 0;
}

void Track(const Record& r) {
    AcquireSRWLockExclusive(&g_lock);
    g_tracked.push_back({ r, false });
    ReleaseSRWLockExclusive(&g_lock);
}

Record MakeRecord(uintptr_t at, const Site& s, const Hook& h, Status status) {
    Record r = {};
    r.at = at;
    r.previous = s.target;
    r.previous_owner = s.state == State::Chained ? s.owner : std::string();
    r.bytes = s.bytes;
    r.tag = h.tag;
    r.what = h.what;
    r.feature = h.feature;
    r.status = status;
    return r;
}

void FeatureOff(const Hook& h, const char* why) {
    Report::FaultReport::Raise(Report::FaultReport::Fault::FeatureOff,
                               std::string(h.feature) + " (" + h.what + ": " + why + ")");
}

void Refuse(uintptr_t at, const Site& s, const Expect& e, const Hook& h) {
    const std::string expected =
        e.len ? "the engine's [" + Hex(e.bytes, (std::min)(e.len, size_t{ 16 })) + "] or " : std::string();
    _MESSAGE("FO4RemixPlugin: [%s] WARNING: %s (%s) holds [%s], expected %sanother module's jump into "
             "executable code -- another module rewrote it, so the plugin leaves it alone; off: %s",
             h.tag, h.what, Where(at).c_str(), s.bytes.c_str(), expected.c_str(), h.feature);
    Track(MakeRecord(at, s, h, Status::Foreign));
    FeatureOff(h, "another module's code at the hook site");
}

void Failed(uintptr_t at, const Site& s, const Hook& h, const char* why) {
    _MESSAGE("FO4RemixPlugin: [%s] WARNING: %s (%s): %s -- not hooked; off: %s", h.tag, h.what,
             Where(at).c_str(), why, h.feature);
    Record r = MakeRecord(at, s, h, Status::Failed);
    r.bytes = why;
    Track(r);
    FeatureOff(h, why);
}

bool EnsureMinHook() {
    static const MH_STATUS s_init = MH_Initialize();
    return s_init == MH_OK || s_init == MH_ERROR_ALREADY_INITIALIZED;
}

bool HookAt(uintptr_t at, const Expect& e, void* detour, void** original, const Hook& h) {
    uint8_t p[kSiteBytes] = {};
    const size_t n = Copy(at, p, sizeof(p));
    const Site s = Classify(at, p, n, e);
    if (s.state == State::Foreign) {
        Refuse(at, s, e, h);
        return false;
    }
    if (!EnsureMinHook()) {
        Failed(at, s, h, "MinHook could not start");
        return false;
    }
    auto* target = reinterpret_cast<LPVOID>(at);
    MH_STATUS st = MH_CreateHook(target, detour, original);
    if (st != MH_OK) {
        char why[96];
        std::snprintf(why, sizeof(why), "MinHook could not hook it (%s)", MH_StatusToString(st));
        Failed(at, s, h, why);
        return false;
    }
    // MinHook moves a jmp [rip] into its trampoline with a new displacement;
    // the trampoline must still read the other module's pointer.
    if (s.state == State::Chained && s.form == HookForms::Form::JmpRip) {
        uint8_t t[16] = {};
        const uintptr_t tramp = reinterpret_cast<uintptr_t>(*original);
        const size_t tn = Copy(tramp, t, sizeof(t));
        const HookForms::Decoded d = HookForms::Decode(t, tn, tramp, &ReadMemory);
        if (d.form != HookForms::Form::JmpRip || d.target != s.target) {
            MH_RemoveHook(target);
            *original = nullptr;
            Failed(at, s, h, "MinHook's trampoline cannot reach the other module's jump pointer");
            return false;
        }
    }
    st = MH_EnableHook(target);
    if (st != MH_OK) {
        MH_RemoveHook(target);
        *original = nullptr;
        char why[96];
        std::snprintf(why, sizeof(why), "MinHook could not enable it (%s)", MH_StatusToString(st));
        Failed(at, s, h, why);
        return false;
    }
    uint8_t now[kSiteBytes] = {};
    const size_t nn = Copy(at, now, sizeof(now));
    Record r = MakeRecord(at, s, h, s.state == State::Chained ? Status::OursChained : Status::Ours);
    r.ours = LeadsTo(at, now, nn);
    r.bytes.clear();
    Track(r);
    if (s.state == State::Chained) {
        const std::string engine =
            e.len ? " instead of the engine's [" + Hex(e.bytes, (std::min)(e.len, size_t{ 16 })) +
                        "]: another module hooked it;"
                  : ";";
        _MESSAGE("FO4RemixPlugin: [%s] %s (%s) starts with a %s to 0x%llX in %s [%s]%s the plugin's hook goes "
                 "in front and continues there",
                 h.tag, h.what, Where(at).c_str(), HookForms::Name(s.form),
                 static_cast<unsigned long long>(s.target), s.owner.c_str(), s.bytes.c_str(), engine.c_str());
    }
    return true;
}

// True when the site changed since the last check.
bool Check(Tracked& t) {
    Record& r = t.rec;
    if (t.reported || (r.status != Status::Ours && r.status != Status::OursChained)) return false;
    uint8_t p[kSiteBytes] = {};
    const size_t n = Copy(r.at, p, sizeof(p));
    if (!n) return false;
    const uintptr_t now = LeadsTo(r.at, p, n);
    if (now && now == r.ours) return false;
    t.reported = true;
    r.now = now;
    r.bytes = Hex(p, (std::min)(n, size_t{ 14 }));
    if (now) {
        r.status = Status::PatchedAfter;
        r.now_owner = OwnerOf(now);
        _MESSAGE("FO4RemixPlugin: [%s] %s (%s) now leads to 0x%llX in %s [%s]: another module patched it "
                 "after the plugin; the plugin's hook still runs only if that module calls what it replaced (%s)",
                 r.tag, r.what, Where(r.at).c_str(), static_cast<unsigned long long>(now), r.now_owner.c_str(),
                 r.bytes.c_str(), r.feature);
    } else {
        r.status = Status::Overwritten;
        _MESSAGE("FO4RemixPlugin: [%s] WARNING: %s (%s) no longer holds the plugin's hook: it holds [%s]; "
                 "nothing is written back, so %s may not run",
                 r.tag, r.what, Where(r.at).c_str(), r.bytes.c_str(), r.feature);
    }
    return true;
}

}  // namespace

bool Executable(uintptr_t addr) {
    MEMORY_BASIC_INFORMATION mbi = {};
    if (!addr || !VirtualQuery(reinterpret_cast<const void*>(addr), &mbi, sizeof(mbi))) return false;
    if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS))) return false;
    return (mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                           PAGE_EXECUTE_WRITECOPY)) != 0;
}

bool DecodeDetour(uintptr_t at, const uint8_t* p, size_t n, HookForms::Decoded& d) {
    d = HookForms::Decode(p, n, at, &ReadMemory);
    if (!HookForms::IsDetour(d.form) || !Executable(d.target)) return false;
    // A call into the function's own module is the function's code, not a hook.
    if (d.form == HookForms::Form::CallRel32) {
        const HMODULE m = ModuleOf(d.target);
        if (m && m == ModuleOf(at)) return false;
    }
    return true;
}

bool ReadMemory(uintptr_t addr, void* out, size_t n) {
    if (!Readable(addr, n)) return false;
    std::memcpy(out, reinterpret_cast<const void*>(addr), n);
    return true;
}

std::string Hex(const uint8_t* p, size_t n) {
    std::string s;
    char b[4];
    for (size_t i = 0; i < n; ++i) {
        std::snprintf(b, sizeof(b), i ? " %02X" : "%02X", p[i]);
        s += b;
    }
    return s;
}

std::string OwnerOf(uintptr_t addr) {
    for (int hop = 0; hop < 5 && addr; ++hop) {
        if (const HMODULE m = ModuleOf(addr)) return ModuleName(m);
        uint8_t p[16] = {};
        const size_t n = Copy(addr, p, sizeof(p));
        const HookForms::Decoded d = HookForms::Decode(p, n, addr, &ReadMemory);
        if (d.form == HookForms::Form::None || d.form == HookForms::Form::CallRel32 ||
            d.form == HookForms::Form::CallRip)
            break;
        addr = d.target;
    }
    return "allocated memory";
}

Site InspectEntry(uintptr_t addr, const Expect& expect) {
    uint8_t p[kSiteBytes] = {};
    const size_t n = addr ? Copy(addr, p, sizeof(p)) : 0;
    return Classify(addr, p, n, expect);
}

bool HookEntry(uintptr_t addr, const Expect& expect, void* detour, void** original, const Hook& h) {
    return addr && HookAt(addr, expect, detour, original, h);
}

bool HookEntry(void* addr, void* detour, void** original, const Hook& h) {
    return addr && HookAt(reinterpret_cast<uintptr_t>(addr), Expect{}, detour, original, h);
}

bool Hookable(uintptr_t addr, const Expect& expect, const Hook& h) {
    if (!addr) return false;
    const Site s = InspectEntry(addr, expect);
    if (s.state != State::Foreign) return true;
    Refuse(addr, s, expect, h);
    return false;
}

std::string Label(const Record& r) {
    switch (r.status) {
    case Status::Ours:         return "ours";
    case Status::OursChained:  return "ours, chained after " + r.previous_owner;
    case Status::PatchedAfter: return "patched after us by " + r.now_owner;
    case Status::Overwritten:  return "overwritten after us [" + r.bytes + "]";
    case Status::Foreign:      return "foreign [" + r.bytes + "], left alone";
    case Status::Failed:       return "not hooked: " + r.bytes;
    }
    return "?";
}

std::vector<Record> Records() {
    AcquireSRWLockShared(&g_lock);
    std::vector<Record> out;
    out.reserve(g_tracked.size());
    for (const Tracked& t : g_tracked) out.push_back(t.rec);
    ReleaseSRWLockShared(&g_lock);
    return out;
}

void LogReport() {
    const std::vector<Record> recs = Records();
    size_t ours = 0, chained = 0, changed = 0, refused = 0;
    for (const Record& r : recs) {
        ours += r.status == Status::Ours;
        chained += r.status == Status::OursChained;
        changed += r.status == Status::PatchedAfter || r.status == Status::Overwritten;
        refused += r.status == Status::Foreign || r.status == Status::Failed;
    }
    _MESSAGE("FO4RemixPlugin: [HookChain] integrity: %zu sites: %zu ours, %zu chained after another module, "
             "%zu changed after us, %zu not hooked",
             recs.size(), ours, chained, changed, refused);
    for (const Record& r : recs)
        _MESSAGE("FO4RemixPlugin: [HookChain]   %-10s %s (%s): %s", r.tag, r.what, Where(r.at).c_str(),
                 Label(r).c_str());
}

void OnPresent() {
    if (g_window == 0) {
        bool changed = false;
        AcquireSRWLockExclusive(&g_lock);
        for (Tracked& t : g_tracked) changed |= Check(t);
        ReleaseSRWLockExclusive(&g_lock);
        if (changed || !g_reportLogged) {
            g_reportLogged = true;
            LogReport();
        }
    }
    if (++g_window >= kCheckWindow) g_window = 0;
}

}  // namespace HookChain
