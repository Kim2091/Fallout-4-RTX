#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

// The x64 instruction forms a hook leaves at the start of a function, decoded
// from the bytes there. Used by the hook installer (hook_chain.h) and the
// startup address check (game_addresses.cpp), so both read a site the same
// way (docs/hook-compat.md).
namespace HookForms {

enum class Form : uint8_t {
    None,          // none of the forms below
    CallRel32,     // E8 rel32
    JmpRel32,      // E9 rel32
    JmpShort,      // EB rel8 to one of the long jumps below (a hot-patch jump)
    JmpRip,        // FF 25 disp32: jmp [rip+disp32]
    CallRip,       // FF 15 disp32: call [rip+disp32]
    MovRaxJmp,     // 48 B8 imm64 ; FF E0: mov rax, imm64 ; jmp rax
    MovR11Jmp,     // 49 BB imm64 ; 41 FF E3: mov r11, imm64 ; jmp r11
    PushRet,       // 68 imm32 ; C3: push imm32 (sign-extended) ; ret
    PushMovRet,    // 68 imm32 ; C7 44 24 04 imm32 ; C3: push lo ; mov [rsp+4], hi ; ret
};

struct Decoded {
    Form      form   = Form::None;
    uintptr_t target = 0;   // where control goes; 0 when it cannot be read
    uint8_t   len    = 0;   // the bytes the form covers at the site
};

// Copies `n` bytes from `addr`; false when they are not readable.
using Read = bool (*)(uintptr_t addr, void* out, size_t n);

namespace detail {

inline Decoded DecodeLong(const uint8_t* p, size_t n, uintptr_t at, Read read) {
    Decoded d;
    if (n >= 5 && (p[0] == 0xE8 || p[0] == 0xE9)) {
        int32_t rel = 0;
        std::memcpy(&rel, p + 1, 4);
        d.form = p[0] == 0xE8 ? Form::CallRel32 : Form::JmpRel32;
        d.target = at + 5 + static_cast<intptr_t>(rel);
        d.len = 5;
    } else if (n >= 6 && p[0] == 0xFF && (p[1] == 0x25 || p[1] == 0x15)) {
        int32_t disp = 0;
        std::memcpy(&disp, p + 2, 4);
        const uintptr_t slot = at + 6 + static_cast<intptr_t>(disp);
        uint64_t dst = 0;
        d.form = p[1] == 0x25 ? Form::JmpRip : Form::CallRip;
        d.target = read && read(slot, &dst, sizeof(dst)) ? static_cast<uintptr_t>(dst) : 0;
        d.len = 6;
    } else if (n >= 12 && p[0] == 0x48 && p[1] == 0xB8 && p[10] == 0xFF && p[11] == 0xE0) {
        uint64_t v = 0;
        std::memcpy(&v, p + 2, 8);
        d.form = Form::MovRaxJmp;
        d.target = static_cast<uintptr_t>(v);
        d.len = 12;
    } else if (n >= 13 && p[0] == 0x49 && p[1] == 0xBB && p[10] == 0x41 && p[11] == 0xFF &&
               p[12] == 0xE3) {
        uint64_t v = 0;
        std::memcpy(&v, p + 2, 8);
        d.form = Form::MovR11Jmp;
        d.target = static_cast<uintptr_t>(v);
        d.len = 13;
    } else if (n >= 14 && p[0] == 0x68 && p[5] == 0xC7 && p[6] == 0x44 && p[7] == 0x24 &&
               p[8] == 0x04 && p[13] == 0xC3) {
        uint32_t lo = 0, hi = 0;
        std::memcpy(&lo, p + 1, 4);
        std::memcpy(&hi, p + 9, 4);
        d.form = Form::PushMovRet;
        d.target = static_cast<uintptr_t>((static_cast<uint64_t>(hi) << 32) | lo);
        d.len = 14;
    } else if (n >= 6 && p[0] == 0x68 && p[5] == 0xC3) {
        int32_t v = 0;
        std::memcpy(&v, p + 1, 4);
        d.form = Form::PushRet;
        d.target = static_cast<uintptr_t>(static_cast<intptr_t>(v));
        d.len = 6;
    }
    return d;
}

}  // namespace detail

// Decodes the form at `at` from `p`, a copy of `n` of its bytes. Indirect
// jumps read their pointer through `read`; a short jump reads the long jump
// it leads to through it as well.
inline Decoded Decode(const uint8_t* p, size_t n, uintptr_t at, Read read) {
    if (n >= 2 && p[0] == 0xEB) {
        const uintptr_t to = at + 2 + static_cast<intptr_t>(static_cast<int8_t>(p[1]));
        uint8_t q[16] = {};
        if (!read || !read(to, q, sizeof(q))) return {};
        Decoded d = detail::DecodeLong(q, sizeof(q), to, read);
        if (d.form == Form::None || d.form == Form::CallRel32 || d.form == Form::CallRip) return {};
        d.form = Form::JmpShort;
        d.len = 2;
        return d;
    }
    return detail::DecodeLong(p, n, at, read);
}

// A form that replaces a function's start with a transfer to other code.
inline bool IsDetour(Form f) {
    return f != Form::None && f != Form::CallRip;
}

inline const char* Name(Form f) {
    switch (f) {
    case Form::CallRel32:  return "call rel32";
    case Form::JmpRel32:   return "jmp rel32";
    case Form::JmpShort:   return "short jmp to a long jmp";
    case Form::JmpRip:     return "jmp [rip]";
    case Form::CallRip:    return "call [rip]";
    case Form::MovRaxJmp:  return "mov rax/jmp rax";
    case Form::MovR11Jmp:  return "mov r11/jmp r11";
    case Form::PushRet:    return "push/ret";
    case Form::PushMovRet: return "push/mov/ret";
    default:               return "none";
    }
}

}  // namespace HookForms
