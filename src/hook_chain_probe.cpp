#include "hook_chain_probe.h"

#include "config.h"
#include "game_addresses.h"
#include "hook_chain.h"
#include "f4se/PluginAPI.h"  // _MESSAGE

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <hde64.h>  // MinHook's length disassembler

#include <cstdint>
#include <cstring>

// See hook_chain_probe.h.

namespace HookChainProbe {
namespace {

constexpr uint32_t kAfterPresent = 300;
constexpr uint32_t kLogWindow    = 600;

// The test detour's page: [0] call count, [8] jmp [rip] pointer, [16] the
// detour, [64] the trampoline.
uint8_t*       g_page    = nullptr;
volatile LONG64* g_count = nullptr;
uintptr_t      g_site    = 0;
const char*    g_name    = nullptr;
uint32_t       g_presents = 0;

// Committed RWX memory within 1 GB of `origin`, so rel32 and RIP-relative
// operands reach both ways; null when there is none.
uint8_t* AllocNear(uintptr_t origin) {
    SYSTEM_INFO si = {};
    GetSystemInfo(&si);
    const uintptr_t gran = si.dwAllocationGranularity;
    const uintptr_t lo = origin > 0x40000000 ? origin - 0x40000000 : gran;
    const uintptr_t hi = origin + 0x40000000;
    for (int up = 0; up < 2; ++up) {
        uintptr_t a = origin & ~(gran - 1);
        while (up ? a < hi : a > lo) {
            MEMORY_BASIC_INFORMATION mbi = {};
            if (!VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof(mbi))) break;
            if (mbi.State == MEM_FREE) {
                if (void* p = VirtualAlloc(reinterpret_cast<void*>(a), 0x1000, MEM_COMMIT | MEM_RESERVE,
                                           PAGE_EXECUTE_READWRITE))
                    return static_cast<uint8_t*>(p);
            }
            const uintptr_t base = reinterpret_cast<uintptr_t>(mbi.AllocationBase ? mbi.AllocationBase
                                                                                  : mbi.BaseAddress);
            a = up ? ((reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize + gran - 1) & ~(gran - 1))
                   : ((base & ~(gran - 1)) - gran);
        }
    }
    return nullptr;
}

void Put32(uint8_t*& p, uint32_t v) { std::memcpy(p, &v, 4); p += 4; }
void Put64(uint8_t*& p, uint64_t v) { std::memcpy(p, &v, 8); p += 8; }

// jmp [rip+0] ; dq to
uint8_t* JmpAbs(uint8_t* p, uintptr_t to) {
    *p++ = 0xFF; *p++ = 0x25;
    Put32(p, 0);
    Put64(p, to);
    return p;
}

// Copies whole instructions from `src` covering at least `need` bytes to
// `dst`, moving RIP-relative operands and turning a leading jmp rel32 into an
// absolute jump, then jumps back to the first byte not copied. Returns the
// bytes covered; 0 when an instruction cannot be moved (a short or
// conditional branch, a call, a return, an operand out of reach).
size_t Relocate(uintptr_t src, size_t need, uint8_t* dst) {
    size_t at = 0;
    uint8_t* d = dst;
    while (at < need) {
        const uint8_t* ip = reinterpret_cast<const uint8_t*>(src + at);
        hde64s hs = {};
        const unsigned len = hde64_disasm(ip, &hs);
        if (hs.flags & F_ERROR) return 0;
        if (hs.opcode == 0xE9) {
            JmpAbs(d, src + at + len + static_cast<intptr_t>(static_cast<int32_t>(hs.imm.imm32)));
            return at + len;
        }
        if (hs.opcode == 0xE8 || hs.opcode == 0xEB || hs.opcode == 0xC3 || hs.opcode == 0xC2 ||
            (hs.opcode & 0xF0) == 0x70 || (hs.opcode & 0xFC) == 0xE0 ||
            (hs.opcode == 0x0F && (hs.opcode2 & 0xF0) == 0x80))
            return 0;
        std::memcpy(d, ip, len);
        if ((hs.flags & F_MODRM) && (hs.modrm & 0xC7) == 0x05) {
            const size_t imm = (hs.flags & 0x3C) >> 2;
            const int64_t target = static_cast<int64_t>(src + at + len) + static_cast<int32_t>(hs.disp.disp32);
            const int64_t disp = target - static_cast<int64_t>(reinterpret_cast<uintptr_t>(d) + len);
            if (disp != static_cast<int32_t>(disp)) return 0;
            const int32_t v = static_cast<int32_t>(disp);
            std::memcpy(d + len - imm - 4, &v, 4);
        }
        d += len;
        at += len;
    }
    JmpAbs(d, src + at);
    return at;
}

bool WriteCode(uintptr_t at, const uint8_t* bytes, size_t n) {
    DWORD old = 0;
    if (!VirtualProtect(reinterpret_cast<void*>(at), n, PAGE_EXECUTE_READWRITE, &old)) return false;
    std::memcpy(reinterpret_cast<void*>(at), bytes, n);
    VirtualProtect(reinterpret_cast<void*>(at), n, old, &old);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(at), n);
    return true;
}

// Builds the counting detour and its trampoline for the site's current
// bytes, then writes the test mode's jump. False when the site cannot take it.
bool Patch(uint32_t mode) {
    if (!g_page) g_page = AllocNear(g_site);
    if (!g_page) {
        _MESSAGE("FO4RemixPlugin: [HookChainTest] WARNING: no memory near %s; not patched", g_name);
        return false;
    }
    g_count = reinterpret_cast<volatile LONG64*>(g_page);
    *g_count = 0;
    uint8_t* tramp = g_page + 64;
    const size_t need = mode == 2 ? 6 : mode == 3 ? 16 : 5;
    if (!Relocate(g_site, need, tramp)) {
        _MESSAGE("FO4RemixPlugin: [HookChainTest] WARNING: %s starts with code the test cannot move; not patched",
                 g_name);
        return false;
    }
    // lock inc qword [rip -> count] ; jmp [rip+0] -> trampoline
    uint8_t* detour = g_page + 16;
    uint8_t* p = detour;
    *p++ = 0xF0; *p++ = 0x48; *p++ = 0xFF; *p++ = 0x05;
    Put32(p, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(g_page) - reinterpret_cast<uintptr_t>(p + 4)));
    JmpAbs(p, reinterpret_cast<uintptr_t>(tramp));
    std::memcpy(g_page + 8, &detour, sizeof(detour));
    FlushInstructionCache(GetCurrentProcess(), g_page, 0x1000);

    uint8_t code[16] = {};
    size_t n = 0;
    p = code;
    if (mode == 2) {
        *p++ = 0xFF; *p++ = 0x25;   // jmp [rip -> page+8]
        Put32(p, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(g_page + 8) - (g_site + 6)));
    } else if (mode == 3) {
        *p++ = 0x50;                                    // push rax
        *p++ = 0x48; *p++ = 0xB8;                       // mov rax, detour
        Put64(p, reinterpret_cast<uint64_t>(detour));
        *p++ = 0x48; *p++ = 0x87; *p++ = 0x04; *p++ = 0x24;   // xchg [rsp], rax
        *p++ = 0xC3;                                    // ret
    } else {
        *p++ = 0xE9;                                    // jmp rel32 detour
        Put32(p, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(detour) - (g_site + 5)));
    }
    n = static_cast<size_t>(p - code);
    if (!WriteCode(g_site, code, n)) {
        _MESSAGE("FO4RemixPlugin: [HookChainTest] WARNING: %s could not be made writable; not patched", g_name);
        return false;
    }
    _MESSAGE("FO4RemixPlugin: [HookChainTest] mode %u: wrote [%s] at %s (0x%llX), test detour at %p",
             mode, HookChain::Hex(code, n).c_str(), g_name, static_cast<unsigned long long>(g_site), detour);
    return true;
}

}  // namespace

void BeforeHooks() {
    const uint32_t mode = g_config.hookChainTest;
    if (!mode) return;
    if (mode > 4) {
        _MESSAGE("FO4RemixPlugin: [HookChainTest] WARNING: HookChainTest=%u is not a mode (1-4); off", mode);
        return;
    }
    for (int i = 0; i < GameAddr::kCount; ++i) {
        const auto id = static_cast<GameAddr::Id>(i);
        if (_stricmp(GameAddr::Info(id).name, g_config.hookChainTestSite) != 0) continue;
        if (GameAddr::Info(id).kind != GameAddr::Kind::Function || !GameAddr::Addr(id)) break;
        g_site = GameAddr::Addr(id);
        g_name = GameAddr::Info(id).name;
    }
    if (!g_site) {
        _MESSAGE("FO4RemixPlugin: [HookChainTest] WARNING: HookChainTestSite=%s is not a function entry that "
                 "passed the address check; off", g_config.hookChainTestSite);
        return;
    }
    if (mode <= 3) Patch(mode);
}

void OnPresent() {
    if (!g_site) return;
    ++g_presents;
    if (g_config.hookChainTest == 4 && g_presents == kAfterPresent) Patch(4);
    if (g_count && g_presents % kLogWindow == 0)
        _MESSAGE("FO4RemixPlugin: [HookChainTest] %s: the test detour ran %lld times",
                 g_name, static_cast<long long>(*g_count));
}

}  // namespace HookChainProbe
