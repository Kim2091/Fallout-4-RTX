#pragma once

#include <cstdint>

// [Session] and [Perf] lines in FO4RemixPlugin.log for bug reports, all cheap:
//   - at plugin load: the build (release tag and commit), Fallout4.exe's
//     version and which address table resolved, F4SE's version;
//   - once, at the first Present: Windows version, GPU, driver and VRAM, the
//     desktop mode, and every DLL loaded from the game folder and from
//     Data\F4SE\Plugins (ENB, ReShade and other D3D11 / DXGI chains) with its
//     file version and product name;
//   - every 60 s one status line: frame rate, average and worst frame time,
//     game state, cell and worldspace, weather, lights and instances sent,
//     the process's memory and the runtime's VRAM, guarded read faults and the
//     warnings since the previous status line;
//   - every 30 s of in-game frames one [Perf] line: a verdict (the game
//     thread or the renderer holds the frame rate), frame time percentiles,
//     the game thread's frame split into engine, the plugin's work in Present
//     and the wait in the game's Present, the thread's CPU time, a sampled
//     profile of the game thread by module, wait and hot code block
//     (sampler.h), and the place; a slow window adds one [PerfSlow] line (a
//     few per session) with the detailed profile, and [PerfSummary] sums up
//     every 10 minutes and at exit.
// Per frame it costs one GetThreadTimes call, a vector append and a few
// compares.
namespace Report {
namespace SessionLog {

// F4SEPlugin_Load, after GameAddr::Init.
void OnLoad(uint32_t f4se_version);

// Present, on the game thread: the frame that just ended took `frame_ms`
// (present to present), of which `hook_ms` was the plugin's work before the
// game's Present and `present_ms` the time inside the game's Present.
void OnPresent(double frame_ms, double hook_ms, double present_ms);

// Process exit, without a crash: writes [PerfSummary].
void OnExit();

}  // namespace SessionLog
}  // namespace Report
