#pragma once

// Per-step timing of one resolve attempt ([Performance] ResolveSlowLogMs).
//
// The resolve budget is checked only between items, so a single attempt that
// blocks (a lock held by the Remix thread, a D3D11 Map that waits for the
// command-stream thread, a runtime call that waits for the GPU) shows up in
// the [ResolveBudget] line only as "tick spent 39ms, attempted=2". This
// records where inside the attempt the time went. Game thread only: every
// step it times runs on the thread that calls SemanticCapture::Tick.
//
// Steps nest (a readback is timed inside the texture probe that issued it),
// so the breakdown is read as "total per step", not as a partition.

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "fo4_tracy.h"

namespace ResolveTiming {

enum Step : int {
    kParse,           // mesh snapshot / parse
    kTexProbe,        // texture probe pass (all slots)
    kTexSupply,       // texture supply pass (all slots)
    kReadbackIssue,   //   staging create + copy (inside probe)
    kReadbackMap,     //   staging Map + memcpy (inside probe)
    kGpuImport,       //   PrepareD3D11Texture (inside probe/supply)
    kHandleCheck,     //   HasTextureHandle (lock shared with the Remix thread)
    kDiskProbe,       //   disk texture-cache existence check
    kPaletteLut,      // palette LUT readback/sample
    kMergeRead,       // merge-instance records / t7 table / chunk bake
    kQueue,           // QueueDrawable
    kRelease,         // release before an upgrade re-resolve
    kStepCount
};

inline const char* StepName(int s) {
    static const char* const kNames[kStepCount] = {
        "parse", "texProbe", "texSupply", "rbIssue", "rbMap", "gpuPrepare",
        "handleCheck", "diskProbe", "paletteLut", "mergeRead", "queue", "release" };
    return (s >= 0 && s < kStepCount) ? kNames[s] : "?";
}

using Clock = std::chrono::steady_clock;

struct State {
    bool   active = false;
    Clock::time_point t0{};
    double ms[kStepCount] = {};
    char   shape[64] = "";
    char   diffuse[96] = "";
};

// thread_local: the timed helpers (HasTextureHandle, readbacks) can also be
// reached from other threads; only the game thread ever sets `active`.
inline State& Get() {
    static thread_local State s;
    return s;
}

inline double MsSince(Clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
}

inline void BeginAttempt(bool enabled) {
    State& s = Get();
    s.active = enabled;
    if (!enabled) return;
    for (double& v : s.ms) v = 0.0;
    s.t0 = Clock::now();
    s.shape[0] = '\0';
    s.diffuse[0] = '\0';
}

inline void EndAttempt() { Get().active = false; }

inline double AttemptMs() { return MsSince(Get().t0); }

// Time not covered by a top-level step (nested steps are excluded so the
// remainder is not double-subtracted).
inline double UnattributedMs(double totalMs) {
    const State& s = Get();
    const double top = s.ms[kParse] + s.ms[kTexProbe] + s.ms[kTexSupply] +
                       s.ms[kPaletteLut] + s.ms[kMergeRead] + s.ms[kQueue] +
                       s.ms[kRelease];
    return totalMs > top ? totalMs - top : 0.0;
}

inline void NoteNames(const char* shape, const char* diffuse) {
    State& s = Get();
    if (!s.active) return;
    if (shape)   strncpy_s(s.shape, shape, _TRUNCATE);
    if (diffuse) strncpy_s(s.diffuse, diffuse, _TRUNCATE);
}

// Formats the non-zero steps as " name=1.23" pairs into out.
inline void FormatSteps(char* out, size_t cap) {
    State& s = Get();
    size_t p = 0;
    out[0] = '\0';
    for (int i = 0; i < kStepCount && p + 1 < cap; ++i) {
        if (s.ms[i] < 0.05) continue;
        const int n = snprintf(out + p, cap - p, " %s=%.2f", StepName(i), s.ms[i]);
        if (n <= 0) break;
        p += (size_t)n;
    }
}

class Scope {
public:
    explicit Scope(Step step) : m_step(step), m_on(Get().active) {
        if (m_on) m_t0 = Clock::now();
    }
    ~Scope() { Stop(); }
    // Ends the timed region early (the destructor then records nothing).
    void Stop() {
        if (m_on) Get().ms[m_step] += MsSince(m_t0);
        m_on = false;
    }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
private:
    Step              m_step;
    bool              m_on;
    Clock::time_point m_t0{};
};

}  // namespace ResolveTiming

// Times the enclosing scope into `step` and opens a Tracy zone of the same
// name (compiled out unless FO4REMIX_ENABLE_TRACY).
#define RESOLVE_STEP_CAT2(a, b) a##b
#define RESOLVE_STEP_CAT(a, b) RESOLVE_STEP_CAT2(a, b)
#define RESOLVE_STEP(step, name_literal)                                   \
    FO4_TRACY_SCOPE(name_literal);                                         \
    ::ResolveTiming::Scope RESOLVE_STEP_CAT(resolveStep_, __LINE__)(step)
