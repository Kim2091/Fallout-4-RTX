// Standalone x64 test of src/hook_chain: hooks stand-in engine functions
// that already carry another module's detour (E9 rel32, FF 25 [rip],
// mov rax/jmp rax, mov r11/jmp r11, push/ret, push/mov/ret, a call into
// another module) and checks that the plugin's hook runs first, then the
// other module's, then the function. Also checks vanilla entries (one with a
// RIP-relative prologue MinHook must relocate), a hook added after the
// plugin's, foreign entries that must be left alone, a recognised detour
// MinHook cannot chain, the Present checks and the integrity report's labels.
// Built by build_test.bat; not part of the plugin.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <MinHook.h>

#include "hook_chain.h"
#include "report/fault_report.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {
std::vector<std::string> g_log;
std::vector<std::string> g_off;   // feature-off details
}  // namespace

void TestLog(const char* fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    g_log.emplace_back(buf);
    std::printf("    log %s\n", buf);
}

namespace Report::FaultReport {
void Raise(Fault fault, const std::string& detail) {
    if (fault == Fault::FeatureOff) g_off.push_back(detail);
    std::printf("    problem feature-off %s\n", detail.c_str());
}
}  // namespace Report::FaultReport

namespace {

int g_failures = 0;
std::string g_order;

void expect(bool ok, const std::string& what) {
    std::printf("  %s %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok) ++g_failures;
}

std::string fmt(const char* f, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, f);
    std::vsnprintf(buf, sizeof(buf), f, ap);
    va_end(ap);
    return buf;
}

size_t lines_with(const char* a, const char* b = "") {
    size_t n = 0;
    for (const auto& l : g_log)
        if (l.find(a) != std::string::npos && l.find(b) != std::string::npos) ++n;
    return n;
}

void record(int c) { g_order += static_cast<char>(c); }

// ---- Executable memory ---------------------------------------------------

struct Arena {
    uint8_t* base = nullptr;
    size_t   used = 0;
};
Arena g_code;   // anywhere
Arena g_low;    // below 2 GB, for push imm32 targets

uint8_t* take(Arena& a, size_t n) {
    uint8_t* p = a.base + a.used;
    a.used = (a.used + n + 15) & ~size_t{ 15 };
    return p;
}

bool init_arenas() {
    g_code.base = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, 1 << 20, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    for (uintptr_t a = 0x10000000; a < 0x7FF00000 && !g_low.base; a += 0x10000)
        g_low.base = static_cast<uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(a), 0x10000,
                                                        MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    return g_code.base && g_low.base;
}

void put32(uint8_t*& p, uint32_t v) { std::memcpy(p, &v, 4); p += 4; }
void put64(uint8_t*& p, uint64_t v) { std::memcpy(p, &v, 8); p += 8; }

uint8_t* emit_rel32(uint8_t* p, uint8_t op, uintptr_t to) {
    *p++ = op;
    put32(p, static_cast<uint32_t>(static_cast<int32_t>(to - reinterpret_cast<uintptr_t>(p + 4))));
    return p;
}

// jmp [rip+0] ; dq to
uint8_t* emit_jmp_abs(uint8_t* p, uintptr_t to) {
    *p++ = 0xFF; *p++ = 0x25;
    put32(p, 0);
    put64(p, to);
    return p;
}

void flush(void* p, size_t n) { FlushInstructionCache(GetCurrentProcess(), p, n); }

using Fn = int (*)(int);

int call(uint8_t* f, int x) {
    g_order.clear();
    return reinterpret_cast<Fn>(f)(x);
}

// A stand-in engine function: int f(int x) { record('O'); return x + 1000 + r10d; }.
// Its 16-byte prologue sets r10d: xor r10d, r10d and 13 NOPs (plain), or
// mov rax, [rip+slot] ; mov r10, rax and 6 NOPs with the slot holding 7
// (RIP-relative). 16 bytes of CC padding come before it.
struct Dummy {
    uint8_t*          f = nullptr;
    uint8_t           vanilla[16] = {};
    HookChain::Expect expect;
    uintptr_t at() const { return reinterpret_cast<uintptr_t>(f); }
};

void make_original(Dummy& d, bool rip = false) {
    uint8_t* base = take(g_code, 128);
    std::memset(base, 0xCC, 16);
    uint8_t* f = base + 16;
    uint8_t* p = f;
    if (rip) {
        auto* slot = reinterpret_cast<uint64_t*>(take(g_code, 8));
        *slot = 7;
        *p++ = 0x48; *p++ = 0x8B; *p++ = 0x05;                     // mov rax, [rip+slot]
        put32(p, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(slot) - reinterpret_cast<uintptr_t>(p + 4)));
        *p++ = 0x49; *p++ = 0x89; *p++ = 0xC2;                     // mov r10, rax
    } else {
        *p++ = 0x45; *p++ = 0x31; *p++ = 0xD2;                     // xor r10d, r10d
    }
    while (p < f + 16) *p++ = 0x90;                                // nop
    *p++ = 0x53;                                                   // push rbx
    *p++ = 0x56;                                                   // push rsi
    *p++ = 0x89; *p++ = 0xCB;                                      // mov ebx, ecx
    *p++ = 0x44; *p++ = 0x89; *p++ = 0xD6;                         // mov esi, r10d
    *p++ = 0x48; *p++ = 0x83; *p++ = 0xEC; *p++ = 0x28;            // sub rsp, 40
    *p++ = 0xB9; put32(p, 'O');                                    // mov ecx, 'O'
    *p++ = 0x48; *p++ = 0xB8; put64(p, reinterpret_cast<uint64_t>(&record));   // mov rax, record
    *p++ = 0xFF; *p++ = 0xD0;                                      // call rax
    *p++ = 0x8D; *p++ = 0x83; put32(p, 1000);                      // lea eax, [rbx+1000]
    *p++ = 0x01; *p++ = 0xF0;                                      // add eax, esi
    *p++ = 0x48; *p++ = 0x83; *p++ = 0xC4; *p++ = 0x28;            // add rsp, 40
    *p++ = 0x5E;                                                   // pop rsi
    *p++ = 0x5B;                                                   // pop rbx
    *p++ = 0xC3;                                                   // ret
    flush(base, 128);
    d.f = f;
    std::memcpy(d.vanilla, f, 16);
    d.expect = { d.vanilla, nullptr, 16 };
}

// ---- Another module's hooks ------------------------------------------------

template <int N>
struct Theirs {
    static inline Fn original = nullptr;
    static int hook(int x) {
        record('T');
        return original(x) + 100;
    }
};

enum class Form { E9, FF25, MovRax, MovR11, PushRet, PushMovRet, CallE8 };

size_t form_len(Form f) {
    switch (f) {
    case Form::E9: case Form::CallE8: return 5;
    case Form::FF25: case Form::PushRet: return 6;
    case Form::MovRax: return 12;
    case Form::MovR11: return 13;
    case Form::PushMovRet: return 14;
    }
    return 0;
}

// Writes another module's detour of the given form at the plain function
// `d`, with a trampoline that runs the vanilla bytes it covered and jumps
// back. Returns where the detour leads.
template <int N>
uintptr_t install_theirs(Dummy& d, Form form) {
    const size_t cover = (std::max)(form_len(form), size_t{ 3 });   // the first instruction is 3 bytes
    uint8_t* tramp = take(g_code, 32);
    std::memcpy(tramp, d.vanilla, cover);
    emit_jmp_abs(tramp + cover, d.at() + cover);
    Theirs<N>::original = reinterpret_cast<Fn>(tramp);

    const uintptr_t hook = reinterpret_cast<uintptr_t>(&Theirs<N>::hook);
    uint8_t* relay = take(g_code, 16);
    emit_jmp_abs(relay, hook);
    uint8_t* low = take(g_low, 16);
    emit_jmp_abs(low, hook);
    flush(g_code.base, 1 << 20);
    flush(g_low.base, 0x10000);

    uint8_t* p = d.f;
    uintptr_t to = 0;
    switch (form) {
    case Form::E9:
        emit_rel32(p, 0xE9, reinterpret_cast<uintptr_t>(relay));
        to = reinterpret_cast<uintptr_t>(relay);
        break;
    case Form::FF25: {
        auto* slot = reinterpret_cast<uint64_t*>(take(g_code, 8));
        *slot = hook;
        *p++ = 0xFF; *p++ = 0x25;
        put32(p, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(slot) - reinterpret_cast<uintptr_t>(p + 4)));
        to = hook;
        break;
    }
    case Form::MovRax:
        *p++ = 0x48; *p++ = 0xB8; put64(p, hook); *p++ = 0xFF; *p++ = 0xE0;
        to = hook;
        break;
    case Form::MovR11:
        *p++ = 0x49; *p++ = 0xBB; put64(p, hook); *p++ = 0x41; *p++ = 0xFF; *p++ = 0xE3;
        to = hook;
        break;
    case Form::PushRet:
        *p++ = 0x68; put32(p, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(low))); *p++ = 0xC3;
        to = reinterpret_cast<uintptr_t>(low);
        break;
    case Form::PushMovRet:
        *p++ = 0x68; put32(p, static_cast<uint32_t>(hook));
        *p++ = 0xC7; *p++ = 0x44; *p++ = 0x24; *p++ = 0x04; put32(p, static_cast<uint32_t>(hook >> 32));
        *p++ = 0xC3;
        to = hook;
        break;
    case Form::CallE8: {
        // The call's stub drops the return address and jumps to the hook.
        uint8_t* stub = take(g_code, 16);
        stub[0] = 0x41; stub[1] = 0x5B;                            // pop r11
        emit_jmp_abs(stub + 2, hook);
        flush(stub, 16);
        emit_rel32(p, 0xE8, reinterpret_cast<uintptr_t>(stub));
        to = reinterpret_cast<uintptr_t>(stub);
        break;
    }
    }
    flush(d.f, 16);
    return to;
}

// ---- The plugin's hooks ----------------------------------------------------

template <int N>
struct Ours {
    static inline Fn original = nullptr;
    static int hook(int x) {
        record('W');
        return original(x) + 10;
    }
};

template <int N>
bool hook_ours(Dummy& d, const char* name) {
    return HookChain::HookEntry(d.at(), d.expect, reinterpret_cast<void*>(&Ours<N>::hook),
                                reinterpret_cast<void**>(&Ours<N>::original), { "Test", name, "test feature" });
}

template <int N>
void chained_entry(Form form, const char* name) {
    std::printf("\n%s at the entry, then the plugin's hook\n", name);
    Dummy d;
    make_original(d);
    const uintptr_t want = install_theirs<N>(d, form);
    const int alone = call(d.f, 1);
    expect(alone == 1101 && g_order == "TO", fmt("before: their hook alone: %s = %d", g_order.c_str(), alone));
    const HookChain::Site s = HookChain::InspectEntry(d.at(), d.expect);
    expect(s.state == HookChain::State::Chained && s.target == want,
           fmt("InspectEntry: chained to their code (%s)", HookForms::Name(s.form)));
    const size_t before = lines_with("[Test]", "goes in front");
    expect(hook_ours<N>(d, name), "HookEntry installed");
    expect(lines_with("[Test]", "goes in front") == before + 1, "one INFO line naming the module");
    const int r = call(d.f, 1);
    expect(r == 1111 && g_order == "WTO", fmt("order ours -> theirs -> original: %s = %d", g_order.c_str(), r));
    expect(d.f[0] == 0xE9, "the entry holds a plain E9 to the plugin's relay");
}

}  // namespace

int main() {
    if (!init_arenas()) {
        std::printf("could not allocate executable memory\n");
        return 2;
    }

    // 1. Vanilla entries: hooked directly, no log line.
    {
        std::printf("\nvanilla entry\n");
        Dummy d;
        make_original(d);
        expect(HookChain::InspectEntry(d.at(), d.expect).state == HookChain::State::Vanilla, "InspectEntry: vanilla");
        const size_t lines = g_log.size();
        expect(hook_ours<0>(d, "vanilla"), "HookEntry installed");
        expect(g_log.size() == lines, "no log line for a vanilla entry");
        const int r = call(d.f, 1);
        expect(r == 1011 && g_order == "WO", fmt("order ours -> original: %s = %d", g_order.c_str(), r));
    }
    {
        std::printf("\nvanilla entry with a RIP-relative prologue\n");
        Dummy d;
        make_original(d, true);
        expect(call(d.f, 1) == 1008, "before: the prologue reads its slot (1 + 1000 + 7)");
        expect(hook_ours<1>(d, "rip-relative"), "HookEntry installed");
        const int r = call(d.f, 1);
        expect(r == 1018 && g_order == "WO", fmt("MinHook relocated the RIP-relative load: %s = %d", g_order.c_str(), r));
    }
    {
        std::printf("\nfunction outside the table: anything but a detour is its own code\n");
        Dummy d;
        make_original(d);
        d.f[10] = 0xFC;   // cld in place of a nop: the bytes no longer match the table's
        flush(d.f, 16);
        const int r0 = call(d.f, 1);
        expect(HookChain::HookEntry(d.f, reinterpret_cast<void*>(&Ours<2>::hook),
                                    reinterpret_cast<void**>(&Ours<2>::original), { "Test", "outside", "test feature" }),
               "HookEntry(void*) installed");
        const int r = call(d.f, 1);
        expect(r == r0 + 10 && g_order == "WO", fmt("order ours -> original: %s = %d", g_order.c_str(), r));
    }

    // 2. Another module's detour first, in each recognised form.
    chained_entry<10>(Form::E9, "E9 rel32 detour");
    chained_entry<11>(Form::FF25, "FF 25 [rip] detour");
    chained_entry<12>(Form::MovRax, "mov rax/jmp rax detour");
    chained_entry<13>(Form::MovR11, "mov r11/jmp r11 detour");
    chained_entry<14>(Form::PushRet, "push/ret detour");
    chained_entry<15>(Form::PushMovRet, "push/mov/ret detour");
    chained_entry<16>(Form::CallE8, "E8 call into another module");

    // 3. A module that hooks after the plugin and relocates the jump it finds.
    Dummy after;
    {
        std::printf("\nthe plugin's hook, then another module's after it\n");
        make_original(after);
        expect(hook_ours<20>(after, "hooked after the plugin"), "HookEntry installed");
        uint8_t now[16];
        std::memcpy(now, after.f, sizeof(now));
        const HookForms::Decoded d = HookForms::Decode(now, sizeof(now), after.at(), &HookChain::ReadMemory);
        expect(d.form == HookForms::Form::JmpRel32 && HookChain::Executable(d.target),
               "a later module finds a plain E9 into executable code");
        uint8_t* t = take(g_code, 16);
        emit_jmp_abs(t, d.target);
        Theirs<20>::original = reinterpret_cast<Fn>(t);
        uint8_t* relay = take(g_code, 16);
        emit_jmp_abs(relay, reinterpret_cast<uintptr_t>(&Theirs<20>::hook));
        flush(g_code.base, 1 << 20);
        emit_rel32(after.f, 0xE9, reinterpret_cast<uintptr_t>(relay));
        flush(after.f, 5);
        const int r = call(after.f, 1);
        expect(r == 1111 && g_order == "TWO", fmt("order theirs -> ours -> original: %s = %d", g_order.c_str(), r));
    }

    // 4. The plugin's hook, then another module writes the vanilla bytes back.
    Dummy unhooked;
    {
        std::printf("\nthe plugin's hook, then overwritten\n");
        make_original(unhooked);
        expect(hook_ours<21>(unhooked, "overwritten after the plugin"), "HookEntry installed");
        std::memcpy(unhooked.f, unhooked.vanilla, 5);
        flush(unhooked.f, 5);
    }

    // 5. Foreign entries: no write, feature off.
    {
        std::printf("\nforeign entries\n");
        uint8_t* data = static_cast<uint8_t*>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        struct Case { const char* name; std::vector<uint8_t> bytes; };
        std::vector<uint8_t> movData = { 0x48, 0xB8 };
        for (int i = 0; i < 8; ++i) movData.push_back(static_cast<uint8_t>(reinterpret_cast<uintptr_t>(data) >> (8 * i)));
        movData.push_back(0xFF);
        movData.push_back(0xE0);
        std::vector<uint8_t> xchg = { 0x50, 0x48, 0xB8 };
        const uintptr_t h = reinterpret_cast<uintptr_t>(&Theirs<30>::hook);
        for (int i = 0; i < 8; ++i) xchg.push_back(static_cast<uint8_t>(h >> (8 * i)));
        for (int b : { 0x48, 0x87, 0x04, 0x24, 0xC3 }) xchg.push_back(static_cast<uint8_t>(b));
        const Case cases[] = {
            { "short jmp to itself", { 0xEB, 0xFE } },
            { "E9 into unmapped memory", { 0xE9, 0x00, 0x00, 0x00, 0x70 } },
            { "a patch inside the prologue", { 0x45, 0x31, 0xD2, 0x90, 0xCC } },
            { "push/ret into unmapped memory", { 0x68, 0x00, 0x10, 0x00, 0x00, 0xC3 } },
            { "mov rax/jmp rax into data", movData },
            { "push rax/mov rax/xchg/ret", xchg },
        };
        for (const Case& c : cases) {
            Dummy d;
            make_original(d);
            std::memcpy(d.f, c.bytes.data(), c.bytes.size());
            flush(d.f, 16);
            uint8_t before[16];
            std::memcpy(before, d.f, sizeof(before));
            const size_t warns = lines_with("[Test] WARNING", "leaves it alone");
            const size_t offs = g_off.size();
            void* orig = nullptr;
            const bool ok = HookChain::HookEntry(d.at(), d.expect, reinterpret_cast<void*>(&Ours<31>::hook), &orig,
                                                 { "Test", c.name, "test feature" });
            expect(!ok && std::memcmp(before, d.f, sizeof(before)) == 0 &&
                       lines_with("[Test] WARNING", "leaves it alone") == warns + 1 && g_off.size() == offs + 1,
                   fmt("%s: left alone, one WARN line, one feature-off line", c.name));
        }
        Dummy d;
        make_original(d);
        d.f[4] = 0xCC;
        flush(d.f, 16);
        expect(!HookChain::Hookable(d.at(), d.expect, { "Test", "Hookable on a foreign entry", "test feature" }),
               "Hookable: false on a foreign entry");
        Dummy v;
        make_original(v);
        const size_t recs = HookChain::Records().size();
        expect(HookChain::Hookable(v.at(), v.expect, { "Test", "Hookable on a vanilla entry", "test feature" }) &&
                   HookChain::Records().size() == recs,
               "Hookable: true on a vanilla entry, nothing recorded");
    }

    // 6. A recognised detour MinHook cannot chain: a short jump to a long jump
    //    above the function leaves MinHook too few bytes. Nothing is written.
    {
        std::printf("\nshort jmp to a long jmp above the function\n");
        Dummy d;
        make_original(d);
        uint8_t* relay = take(g_code, 16);
        emit_jmp_abs(relay, reinterpret_cast<uintptr_t>(&Theirs<40>::hook));
        emit_rel32(d.f - 5, 0xE9, reinterpret_cast<uintptr_t>(relay));
        d.f[0] = 0xEB;
        d.f[1] = 0xF9;
        flush(d.f - 16, 32);
        const HookChain::Site s = HookChain::InspectEntry(d.at(), d.expect);
        expect(s.state == HookChain::State::Chained && s.form == HookForms::Form::JmpShort &&
                   s.target == reinterpret_cast<uintptr_t>(relay),
               "InspectEntry: chained through the short jump");
        uint8_t before[32];
        std::memcpy(before, d.f - 16, sizeof(before));
        const size_t offs = g_off.size();
        void* orig = nullptr;
        const bool ok = HookChain::HookEntry(d.at(), d.expect, reinterpret_cast<void*>(&Ours<41>::hook), &orig,
                                             { "Test", "hot-patch jump", "test feature" });
        expect(!ok && std::memcmp(before, d.f - 16, sizeof(before)) == 0 && g_off.size() == offs + 1 &&
                   lines_with("hot-patch jump", "MinHook could not hook it") == 1,
               "MinHook refuses it: no write, one WARN line, one feature-off line");
    }

    // 7. Present checks and the integrity report.
    {
        std::printf("\nPresent checks\n");
        HookChain::OnPresent();   // first Present: changes since install, then the report
        expect(lines_with("hooked after the plugin", "patched it after the plugin") == 1 &&
                   lines_with("hooked after the plugin", "hook_chain_test.exe") >= 1,
               "first Present: the entry hooked after the plugin is logged once, naming the module");
        expect(lines_with("[Test] WARNING", "no longer holds the plugin's hook") == 1,
               "first Present: the overwritten entry is one WARN line");
        expect(lines_with("[HookChain] integrity") == 1, "first Present: one integrity report");
        const size_t after_first = g_log.size();
        for (int i = 0; i < 599; ++i) HookChain::OnPresent();
        expect(g_log.size() == after_first, "no check between intervals");
        HookChain::OnPresent();
        for (int i = 0; i < 1200; ++i) HookChain::OnPresent();
        expect(g_log.size() == after_first, "each change logged once, never again");
    }

    // 8. Labels.
    {
        std::printf("\nintegrity labels\n");
        size_t ours = 0, chained = 0, patched = 0, overwritten = 0, foreign = 0, failed = 0;
        bool namedE9 = false;
        for (const HookChain::Record& r : HookChain::Records()) {
            const std::string l = HookChain::Label(r);
            std::printf("    %-32s %s\n", r.what, l.c_str());
            ours += l == "ours";
            chained += l.rfind("ours, chained after ", 0) == 0;
            patched += l == "patched after us by hook_chain_test.exe";
            overwritten += l.rfind("overwritten after us [", 0) == 0;
            foreign += l.rfind("foreign [", 0) == 0;
            failed += l.rfind("not hooked: MinHook could not hook it", 0) == 0;
            if (std::string(r.what) == "E9 rel32 detour") namedE9 = l == "ours, chained after hook_chain_test.exe";
        }
        expect(ours == 3, fmt("3 sites ours: %zu", ours));
        expect(chained == 7 && namedE9, fmt("7 sites chained after another module, E9 one named: %zu", chained));
        expect(patched == 1, "1 site patched after us, naming the module");
        expect(overwritten == 1, "1 site overwritten after us");
        expect(foreign == 7, fmt("7 foreign sites (6 refused + Hookable): %zu", foreign));
        expect(failed == 1, "1 site MinHook could not hook");
    }

    std::printf("\n%s: %d failure(s)\n", g_failures ? "FAILED" : "ALL PASSED", g_failures);
    return g_failures ? 1 : 0;
}
