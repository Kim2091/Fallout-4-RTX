#pragma once

#include <cstdint>
#include <string>

// A sampling profiler for the game thread (the thread that presents), always
// on, for the [Perf] lines. A background thread wakes 25 times a second (30 to
// 50 ms apart), and while the game is in game (not menus or loading) it
// suspends the game thread, reads its instruction pointer and the top 4 KiB of
// its stack, resumes it, and then counts the sample:
//   - in a module's own code: by module, and by 256-byte block of that
//     module's code (module+RVA, resolved offline against the exe's or a
//     plugin's PDB or a disassembly);
//   - in system code (ntdll, kernel32, kernelbase, win32u, user32, the CRT):
//     by kind (sleep, wait, lock, message wait, file I/O, other kernel call or
//     plain system code) and by the first return address on the stack that is
//     in a non-system module, the caller.
// A sample is held until the frame it falls in ends: FrameDone() adds it to
// the window when that frame is counted in game, and drops it otherwise, so
// the profile covers the same frames as the window's frame times.
// While the game thread is suspended the sampler only calls GetThreadContext
// and copies stack memory inside the thread's committed stack range: no
// allocation, no locks, no logging. A 30 s window holds about 750 samples.
// Under Wine a pause lasts milliseconds; the sampler then rests so that the
// pauses stay below 1% of the time, and a window holds fewer samples.
namespace Report {
namespace Sampler {

// The first Present: starts the sampler, on this thread for now.
void Start();

// Each Present in game: samples the calling thread from now on. Skyrim's first
// Present comes from another thread than the ones in game. True when the
// thread changed.
bool Follow();

// Each Present: samples are taken only while `on`.
void SetActive(bool on);

// Each Present: the samples taken since the last one go into the window when
// the frame that just ended is `counted`, else they are dropped.
void FrameDone(bool counted);

// Starts a [Perf] window.
void BeginWindow();

struct Text {
    std::string compact;  // for [Perf]
    std::string detail;   // for [PerfSlow]
};

// Ends a [Perf] window of `frames` frames over `seconds`, and adds it to the
// session totals.
Text EndWindow(uint32_t frames, double seconds);

// The session totals for [PerfSummary].
std::string SessionDetail();

// Process exit: takes no more samples.
void Stop();

}  // namespace Sampler
}  // namespace Report
