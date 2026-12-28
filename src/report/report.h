#pragma once

#include <cstdint>

// The tester reporting kit: the session report and its zip
// (session_report.h), the [Session] / [Perf] lines (session_log.h), the crash
// log (crash_log.h), the [Problem] lines and the runtime's problem notice
// (fault_report.h) and the game-thread sampler (sampler.h). The plugin calls
// these entry points; each one forwards to the parts it concerns.
namespace Report {

// F4SEPlugin_Load, before the plugin's first log line: takes the session lock
// and moves the previous session's files aside (the plugin's own log among
// them, before it is reopened).
void Stage();

// F4SEPlugin_Load once the config is loaded and GameAddr::Init succeeded:
// logs the build, the game version and F4SE's, raises the install problems,
// and starts the session report threads and the crash log.
void Start(uint32_t f4se_version);

// F4SEPlugin_Load is returning false: the session lock goes, and nothing else
// starts.
void Abandon();

// Present, on the game thread (hkPresent's timing, in milliseconds).
void OnPresent(double frame_ms, double hook_ms, double present_ms);

// An exit call ends the process (CrashDiag's exit hooks); `api` names it.
void OnProcessExit(const char* api, uint32_t code);

}  // namespace Report
