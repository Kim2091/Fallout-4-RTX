#include "report.h"

#include <atomic>

#include "crash_log.h"
#include "fault_report.h"
#include "session_log.h"
#include "session_report.h"

namespace Report {

namespace {
std::atomic<bool> g_exit_seen{ false };
}

void Stage() {
    SessionReport::Stage();
}

void Start(uint32_t f4se_version) {
    SessionLog::OnLoad(f4se_version);
    FaultReport::OnLoad(f4se_version);
    CrashLog::Start();
    SessionReport::Start();
}

void Abandon() {
    SessionReport::Abandon();
}

void OnPresent(double frame_ms, double hook_ms, double present_ms) {
    SessionReport::OnPresent();
    SessionLog::OnPresent(frame_ms, hook_ms, present_ms);
    FaultReport::OnPresent();
}

void OnProcessExit(const char* api, uint32_t code) {
    // ExitProcess reaches RtlExitUserProcess and NtTerminateProcess too: the first call counts.
    if (g_exit_seen.exchange(true)) return;
    if (!CrashLog::Crashed()) SessionLog::OnExit();
    SessionReport::OnProcessExit(api, code);
}

}  // namespace Report
