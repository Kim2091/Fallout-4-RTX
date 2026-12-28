#pragma once

#include "hook_forms.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// Every hook the plugin puts on code it does not own goes through this
// module, so the plugin and other mods (F4SE plugins, overlays, ASI and DLL
// mods) can hook the same function in either order (docs/hook-compat.md). It
// decides from the bytes found at the site, never from a module's name.
//
// A function entry holds one of:
//   - Vanilla: the bytes the address table expects (GameAddr), or, for a
//     function outside the table (D3D11, DXGI, the OS), anything that is not
//     a detour. The plugin hooks it.
//   - Chained: another module's detour into executable code (hook_forms.h).
//     The plugin hooks in front of it: MinHook builds the trampoline from what
//     is there, so the plugin's detour runs first, then that module's, then
//     the function. One INFO line names the module.
//   - Foreign: anything else (a partial overwrite, a patch inside the
//     prologue, a jump into memory that is not code). Nothing is written; one
//     WARN line shows the bytes, and the feature that needed the hook turns
//     off ([Problem] feature-off line).
//
// The plugin's own writes are MinHook's: a plain E9 rel32 at the entry to a
// relay MinHook allocates within 2 GB of it, so a module that hooks later
// finds a jump it can chain from. Every site is tracked; OnPresent() rechecks
// them and logs a later change once, naming the module. Nothing is ever
// written back, and no hook is ever removed.
namespace HookChain {

enum class State : uint8_t {
    Vanilla,   // the function's own code
    Chained,   // another module's detour into executable code
    Foreign,   // anything else
};

struct Site {
    State            state  = State::Foreign;
    uintptr_t        target = 0;   // where the site leads; 0 when foreign
    std::string      owner;        // the module that holds `target`
    std::string      bytes;        // the site's first bytes, as hex
    HookForms::Form  form   = HookForms::Form::None;
};

// The bytes a site must hold to be vanilla. `skip` (may be null) marks bytes
// that are not compared. len 0: no bytes to compare, so anything that is not
// a detour counts as the function's own code.
struct Expect {
    const uint8_t* bytes = nullptr;
    const bool*    skip  = nullptr;
    size_t         len   = 0;
};

// Names a hook for its log lines and its feature-off line.
struct Hook {
    const char* tag;       // log tag, e.g. "GameSide"
    const char* what;      // the site, e.g. "Godrays_ApplyLighting"
    const char* feature;   // what turns off when the site cannot be hooked
};

// Reads the function entry at `addr` against `expect`.
Site InspectEntry(uintptr_t addr, const Expect& expect);

// Hooks the function at `addr` through MinHook when its entry is vanilla or
// holds another module's detour; `*original` then calls whatever ran there
// before. Logs one line when chained or when it cannot hook, and tracks the
// site. False when foreign or MinHook fails: nothing is written, the feature-
// off problem is raised, and the caller's feature stays off.
bool HookEntry(uintptr_t addr, const Expect& expect, void* detour, void** original, const Hook& h);

// The same for a function outside the address table (D3D11, DXGI, the OS).
bool HookEntry(void* addr, void* detour, void** original, const Hook& h);

// True when HookEntry would hook the site. Logs the WARN line, records the
// site and raises the feature-off problem when it would not. Callers that
// hook several entries all or none check each one first.
bool Hookable(uintptr_t addr, const Expect& expect, const Hook& h);

// The file name of the module that holds `addr`. Memory outside a module is
// followed through up to four jumps (a MinHook relay, a jump stub) to the
// module they lead to; "allocated memory" when they lead to none.
std::string OwnerOf(uintptr_t addr);

// Decodes the start of a function at `at` from `p` (`n` of its bytes). True
// when it is another module's detour into executable code; a call into the
// function's own module is not one.
bool DecodeDetour(uintptr_t at, const uint8_t* p, size_t n, HookForms::Decoded& d);

// True when `addr` is committed executable memory.
bool Executable(uintptr_t addr);

// Copies `n` bytes from `addr`; false when they are not committed, readable
// memory.
bool ReadMemory(uintptr_t addr, void* out, size_t n);

// `n` bytes as hex.
std::string Hex(const uint8_t* p, size_t n);

// What became of a site, for the integrity report.
enum class Status : uint8_t {
    Ours,          // the plugin's hook, in front of the function
    OursChained,   // the plugin's hook, in front of another module's
    PatchedAfter,  // another module replaced the plugin's jump with its own
    Overwritten,   // the plugin's jump was replaced by something that is not a jump
    Foreign,       // another module's code that the plugin left alone
    Failed,        // MinHook could not hook it
};

struct Record {
    uintptr_t   at;
    uintptr_t   ours;           // where the plugin's jump leads (MinHook's relay)
    uintptr_t   previous;       // where the site led before the plugin's hook
    std::string previous_owner;
    uintptr_t   now;            // where the site leads after a change, 0 = not code
    std::string now_owner;
    std::string bytes;          // the site's bytes when it was refused or changed
    const char* tag;
    const char* what;
    const char* feature;
    Status      status;
};

// The integrity report's label for one record: "ours", "ours, chained after
// X", "patched after us by X", "overwritten after us [bytes]", "foreign
// [bytes]" or "not hooked (MinHook ...)".
std::string Label(const Record& r);

// A copy of every record, in install order.
std::vector<Record> Records();

// At the first Present and every 600 frames after: every hooked site is
// checked against the plugin's jump. The first call, and any check that finds
// a change, logs the integrity report (one line per site). Nothing is written
// back.
void OnPresent();

// Logs the integrity report: one line per site with its label.
void LogReport();

}  // namespace HookChain
