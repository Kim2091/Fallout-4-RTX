// RemixRenderer, part 2 of 5: SEH / C++ guards around Remix API calls and
// the faulting-context minidump. Moved verbatim from remix_renderer.cpp.
#include "remix_renderer_internal.h"

#pragma comment(lib, "dbghelp.lib")

namespace RemixRenderer {
namespace detail {

// ---------------------------------------------------------------------------
// First-N-catches-per-callsite logger for C++ exceptions out of dxvk-remix
// API calls. We saw 3277 caught C++ exceptions out of SubmitDrawable in the
// last session; logging every one would balloon the log to MB. First 16 per
// call site is enough to spot patterns and learn what's actually being thrown.
// ---------------------------------------------------------------------------
std::atomic<int> g_cxxLogCount_SubmitDrawable{0};

static std::atomic<int> g_cxxLogCount_DrawInstance{0};

// ---------------------------------------------------------------------------
// SEH wrapper for api->DrawInstance. The OnFrame draw loop iterates
// g_drawables under g_renderStateMutex (lock_guard's destructor would
// conflict with __try, C2712), so we isolate the API call here. Returns
// 0 on normal completion (with *outErr set to the API status); 1 on
// SEH catch with *outExceptionCode set.
// ---------------------------------------------------------------------------
// Inner C++ helper: catches C++ exceptions thrown out of DrawInstance and
// logs e.what() for the first kCxxLogCap occurrences. Returns 0 on clean
// success (with *outErr set to API status), 2 if a C++ exception was
// caught and swallowed (with *outErr forced to GENERAL_FAILURE).
// Factored out so the outer CallDrawInstanceGuarded can wrap it in __try
// without MSVC complaining about mixed EH forms in the same function (C2713).
static int CallDrawInstanceCxxGuarded(remixapi_Interface* api,
                                      const remixapi_InstanceInfo* instance,
                                      remixapi_ErrorCode* outErr) {
    try {
        *outErr = api->DrawInstance(instance);
        return 0;
    } catch (const std::exception& e) {
        int n = g_cxxLogCount_DrawInstance.fetch_add(1, std::memory_order_relaxed);
        if (n < kCxxLogCap) {
            _MESSAGE("FO4RemixPlugin: [OnFrame] DrawInstance C++ exception #%d what=%s",
                     n, e.what());
        }
        *outErr = REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
        return 2;
    } catch (...) {
        int n = g_cxxLogCount_DrawInstance.fetch_add(1, std::memory_order_relaxed);
        if (n < kCxxLogCap) {
            _MESSAGE("FO4RemixPlugin: [OnFrame] DrawInstance unknown C++ exception #%d", n);
        }
        *outErr = REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
        return 2;
    }
}

int CallDrawInstanceGuarded(remixapi_Interface* api,
                                   const remixapi_InstanceInfo* instance,
                                   remixapi_ErrorCode* outErr,
                                   unsigned long* outExceptionCode) {
    __try {
        return CallDrawInstanceCxxGuarded(api, instance, outErr);
    } __except (WriteGuardDumpFilter(GetExceptionInformation())) {
        *outExceptionCode = GetExceptionCode();
        return 1;
    }
}

// ---------------------------------------------------------------------------
// Generic guard for every remixapi call on the frame path (2026-07-09
// Boston-Airport terminate fix). dxvk-remix (/MD) throws std::out_of_range
// from internal resource-map .at() lookups when a stale/destroyed handle
// reaches the API; the July-8 crash dumps (three identical) show that
// exception propagating out of an UNGUARDED OnFrame call site, crossing into
// this /MT module uncaught, and killing the process via terminate ->
// __fastfail(7). With the guard, a bad handle costs one skipped call plus a
// capped log line. Same inner/outer split as CallDrawInstanceGuarded (SEH
// cannot share a frame with unwindable objects, C2712); the callable is
// passed by reference so the __try frame owns nothing unwindable.
// Returns 0 = clean, 1 = SEH caught, 2 = C++ exception caught.
std::atomic<int> g_remixGuardLogCount{0};

// ---------------------------------------------------------------------------
// Minidump at the SEH filter (2026-07-12). The CreateMesh AV that kills
// sessions happens INSIDE dxvk-remix (d3d9.dll) and leaves no trace: dxvk's
// log is clean, and WER records nothing because the process dies moments
// later on a DIFFERENT thread (the runtime's internals are left half-mutated
// by the unwound-through fault). The only place the true faulting stack
// exists is right here, in the filter, with the original context -- so write
// the dump now. Capped at 2 per session; C++ exceptions (0xE06D7363) are
// excluded (they carry no faulting context worth a dump and would burn the
// budget on out_of_range noise).
// ---------------------------------------------------------------------------
static std::atomic<int> g_guardDumpCount{0};

LONG WriteGuardDumpFilter(EXCEPTION_POINTERS* xp) {
    if (!xp || !xp->ExceptionRecord ||
        xp->ExceptionRecord->ExceptionCode == 0xE06D7363UL) {
        return EXCEPTION_EXECUTE_HANDLER;
    }
    const int n = g_guardDumpCount.fetch_add(1, std::memory_order_relaxed);
    if (n >= 2) return EXCEPTION_EXECUTE_HANDLER;

    // Log the faulting site FIRST -- module-relative, so the crash location
    // is recoverable from the log alone. Field lesson (2026-07-12 second
    // crash): the first dump attempt died mid-MiniDumpWriteDump (0-byte
    // file, no log line) because the heavyweight dump type gave the other
    // poisoned runtime threads ~seconds to kill the process. The log write
    // and a stacks-only dump fit inside the window.
    void* addr = xp->ExceptionRecord->ExceptionAddress;
    char modName[MAX_PATH] = "?";
    uintptr_t modOff = 0;
    HMODULE mod = nullptr;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)addr, &mod) && mod) {
        GetModuleFileNameA(mod, modName, sizeof(modName));
        modOff = (uintptr_t)addr - (uintptr_t)mod;
    }
    _MESSAGE("FO4RemixPlugin: [RemixGuard] SEH fault code=0x%08lX addr=%p "
             "module=%s +0x%llX -- writing dump",
             xp->ExceptionRecord->ExceptionCode, addr, modName,
             (unsigned long long)modOff);

    char dir[MAX_PATH] = {};
    if (!GetEnvironmentVariableA("LOCALAPPDATA", dir, sizeof(dir))) {
        return EXCEPTION_EXECUTE_HANDLER;
    }
    char path[MAX_PATH];
    sprintf_s(path, "%s\\CrashDumps\\FO4RemixGuard_%lu_%d.dmp",
              dir, GetCurrentProcessId(), n);

    HANDLE file = CreateFileA(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file != INVALID_HANDLE_VALUE) {
        MINIDUMP_EXCEPTION_INFORMATION mei = {};
        mei.ThreadId          = GetCurrentThreadId();
        mei.ExceptionPointers = xp;
        mei.ClientPointers    = FALSE;
        // Stacks + modules only: a few MB written in tens of ms. The fat
        // IndirectlyReferencedMemory dump never completed (above).
        const BOOL ok = MiniDumpWriteDump(
            GetCurrentProcess(), GetCurrentProcessId(), file,
            (MINIDUMP_TYPE)(MiniDumpNormal | MiniDumpWithThreadInfo |
                            MiniDumpWithUnloadedModules),
            &mei, nullptr, nullptr);
        FlushFileBuffers(file);
        CloseHandle(file);
        _MESSAGE("FO4RemixPlugin: [RemixGuard] dump %s: %s",
                 ok ? "written" : "FAILED", path);
    }
    return EXCEPTION_EXECUTE_HANDLER;
}

}  // namespace detail
}  // namespace RemixRenderer

// Diagnostic dump with the CURRENT context (no exception pointers): all
// thread stacks as they are right now. Used by the std::terminate handler --
// abort() fast-fails through THIS module's static CRT, so our handler is the
// one that runs, and the dump names the thread whose uncaught exception is
// killing the process (the WER event only says "abort, this DLL").
void RemixRenderer::WriteDiagDump(const char* tag) {
    char dir[MAX_PATH] = {};
    if (!GetEnvironmentVariableA("LOCALAPPDATA", dir, sizeof(dir))) return;
    char path[MAX_PATH];
    // Nothing else guarantees this folder exists (WER only creates it if
    // LocalDumps ran); without it every CreateFileA below fails silently
    // on a fresh install. Idempotent.
    sprintf_s(path, "%s\\CrashDumps", dir);
    CreateDirectoryA(path, nullptr);
    sprintf_s(path, "%s\\CrashDumps\\FO4Remix_%s_%lu.dmp",
              dir, tag, GetCurrentProcessId());
    HANDLE file = CreateFileA(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    const BOOL ok = MiniDumpWriteDump(
        GetCurrentProcess(), GetCurrentProcessId(), file,
        (MINIDUMP_TYPE)(MiniDumpNormal | MiniDumpWithThreadInfo |
                        MiniDumpWithUnloadedModules),
        nullptr, nullptr, nullptr);
    FlushFileBuffers(file);
    CloseHandle(file);
    _MESSAGE("FO4RemixPlugin: [%s] dump %s: %s (thread=%lu)",
             tag, ok ? "written" : "FAILED", path, GetCurrentThreadId());
}
