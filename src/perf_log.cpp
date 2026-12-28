// [Diagnostics] PerfLogging -- see perf_log.h for what each line holds.

#include "perf_log.h"

#include "config.h"
#include "fo4_diagnostics.h"
#include "semantic_capture.h"
#include "f4se/PluginAPI.h"  // _MESSAGE

#include <algorithm>
#include <array>
#include <cstdarg>
#include <cstdio>
#include <string>
#include <vector>

namespace PerfLog {

std::atomic<bool> g_enabled { false };

namespace {

constexpr uint32_t kPhases = uint32_t(Phase::Count);
constexpr uint32_t kLocks  = uint32_t(Lock::Count);
constexpr uint32_t kApis   = uint32_t(Api::Count);
constexpr uint32_t kCounts = uint32_t(Count::Count_);
constexpr uint32_t kMeshPaths = uint32_t(MeshPath::Count);
constexpr uint32_t kTexPaths = uint32_t(TexPath::Count);
constexpr double kMiB = 1024.0 * 1024.0;

std::atomic<uint64_t> s_phaseNs[kPhases];
std::atomic<uint64_t> s_lockNs[kLocks];
std::atomic<uint64_t> s_lockHits[kLocks];
std::atomic<uint64_t> s_lockMaxNs[kLocks];
std::atomic<uint64_t> s_apiCalls[kApis];
std::atomic<uint64_t> s_apiNs[kApis];
std::atomic<uint64_t> s_apiItems[kApis];
std::atomic<uint64_t> s_apiMaxNs[kApis];
std::atomic<uint64_t> s_counts[kCounts];
std::atomic<uint64_t> s_meshCount[kMeshPaths];
std::atomic<uint64_t> s_meshNs[kMeshPaths];
std::atomic<uint64_t> s_meshBytes[kMeshPaths];
std::atomic<uint64_t> s_meshMaxNs[kMeshPaths];
std::atomic<uint64_t> s_meshGateNs;
// [PluginTexture], per frame. Conversion index 0 = CPU decode, 1 = as stored.
std::atomic<uint64_t> s_texCount[kTexPaths];
std::atomic<uint64_t> s_texBytes[kTexPaths];
std::atomic<uint64_t> s_texVnextCount, s_texVnextBytes, s_texVnextRgba8;
std::atomic<uint64_t> s_texConvNs[2], s_texConvCount[2], s_texConvMaxNs[2];
std::atomic<uint64_t> s_texStreamNs, s_texStreamUpgrades;

// Session texture totals, kept with perf logging off too.
struct SessionTextures {
    std::atomic<uint64_t> count[kTexPaths], bytes[kTexPaths], rgba8[kTexPaths];
    std::atomic<uint64_t> vnextCount, vnextBytes, vnextRgba8;
    std::atomic<uint64_t> convNs[2], convCount[2];
    std::atomic<uint64_t> firstNs;
    std::atomic<bool> logged;
};
SessionTextures s_session;
constexpr uint64_t kTextureSummaryDelayNs = 600ull * 1000000000ull;  // 10 minutes

void AtomicMax(std::atomic<uint64_t>& a, uint64_t v) {
    uint64_t cur = a.load(std::memory_order_relaxed);
    while (v > cur && !a.compare_exchange_weak(cur, v, std::memory_order_relaxed)) {}
}

struct Pct { double p50 = 0, p95 = 0, p99 = 0, max = 0, avg = 0; };

Pct Percentiles(const std::vector<float>& values) {
    Pct r;
    if (values.empty()) return r;
    std::vector<float> v = values;
    std::sort(v.begin(), v.end());
    auto at = [&](double q) { return (double)v[(std::min)(v.size() - 1, (size_t)(q * (double)(v.size() - 1) + 0.5))]; };
    r.p50 = at(0.50); r.p95 = at(0.95); r.p99 = at(0.99); r.max = v.back();
    double s = 0;
    for (float x : v) s += x;
    r.avg = s / (double)v.size();
    return r;
}

void Append(std::string& s, const char* fmt, ...) {
    char buf[2048];
    va_list args;
    va_start(args, fmt);
    const int n = vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    if (n > 0) s.append(buf, (size_t)(std::min)(n, (int)sizeof(buf) - 1));
}

// _MESSAGE is an unbounded fprintf to the plugin log (f4se_compat.h).
void Emit(const std::string& line) {
    _MESSAGE("FO4RemixPlugin: %s", line.c_str());
}

struct FrameRec {
    uint64_t frameId = 0;
    float frameMs = 0, hookMs = 0, presentMs = 0, outsideMs = 0, medianMs = 0;
    float phaseMs[kPhases] = {};
    float lockMs[kLocks] = {};
    uint32_t apiCalls[kApis] = {};
    float apiMs = 0;
    uint32_t counts[kCounts] = {};
    uint32_t fires = 0;
    float fireMs = 0;
    uint32_t meshes[kMeshPaths] = {};
    float meshMs[kMeshPaths] = {};
    uint64_t meshBytes[kMeshPaths] = {};
    float gateMs = 0;
    uint32_t textures[kTexPaths] = {};
    uint64_t texBytes[kTexPaths] = {};
    uint32_t vnextTextures = 0;
    uint64_t vnextBytes = 0, vnextRgba8 = 0;
    float convMs[2] = {};
    uint32_t convCount[2] = {};
    float streamMs = 0;
    uint32_t streamUpgrades = 0;
};

struct Window {
    uint32_t frames = 0;
    uint64_t firstFrame = 0;
    std::vector<float> frameMs, hookMs, presentMs, outsideMs, apiMs, fireMs, fires;
    std::vector<float> phaseMs[kPhases];
    std::vector<float> lockMs[kLocks];
    std::vector<float> counts[kCounts];
    uint64_t lockHits[kLocks] = {};
    uint64_t lockMaxNs[kLocks] = {};
    uint64_t apiCalls[kApis] = {};
    uint64_t apiItems[kApis] = {};
    double apiNs[kApis] = {};
    uint64_t apiMaxNs[kApis] = {};
    uint32_t spikes = 0, spikesLogged = 0;
    // [PluginMesh]
    std::vector<float> meshesPerFrame[kMeshPaths], meshMsPerFrame[kMeshPaths], meshMiBPerFrame[kMeshPaths];
    std::vector<float> gateMs;
    uint64_t meshTotal[kMeshPaths] = {};
    uint64_t meshBytesTotal[kMeshPaths] = {};
    double meshMsTotal[kMeshPaths] = {};
    uint64_t meshMaxNs[kMeshPaths] = {};
    // Streaming bursts that ended in this window.
    uint32_t bursts = 0;
    uint32_t burstFramesMax = 0;
    double burstDurMsMax = 0, burstDurMsSum = 0, burstCpuMsMax = 0, burstCpuMsSum = 0;
    uint64_t burstMeshesMax = 0, burstBytesMax = 0;
    // [PluginTexture]
    std::vector<float> texPerFrame[kTexPaths], texMiBPerFrame[kTexPaths];
    uint64_t texTotal[kTexPaths] = {};
    uint64_t texBytesTotal[kTexPaths] = {};
    uint64_t vnextTotal = 0, vnextBytes = 0, vnextRgba8 = 0;
    std::vector<float> convMsPerFrame[2];
    uint64_t convTotal[2] = {};
    double convMsTotal[2] = {};
    uint64_t convMaxNs[2] = {};
    std::vector<float> streamMs;
    uint64_t streamUpgrades = 0;
    // Texture bursts that ended in this window.
    uint32_t texBursts = 0;
    uint32_t texBurstFramesMax = 0;
    double texBurstDurMsMax = 0, texBurstDurMsSum = 0, texBurstConvMsMax = 0, texBurstConvMsSum = 0;
    uint64_t texBurstTexturesMax = 0, texBurstBytesMax = 0;
};

// The streaming burst in progress: consecutive frames that create meshes. Kept
// across windows; it is booked into the window in which it ends.
struct Burst {
    bool active = false;
    uint32_t frames = 0;
    double durMs = 0, cpuMs = 0;
    uint64_t meshes = 0, bytes = 0;
};
Burst s_burst;

// The texture burst in progress: consecutive frames that create textures or
// finish streamed upgrades. convMs is the decode-worker time that finished in
// those frames (CPU decode and as-stored packing).
struct TexBurst {
    bool active = false;
    uint32_t frames = 0;
    double durMs = 0, convMs = 0;
    uint64_t textures = 0, bytes = 0;
};
TexBurst s_texBurst;

Window s_w;
bool s_started = false;
SemanticCapture::PerfCounters s_lastGame {};
std::array<float, 61> s_recent {};
uint32_t s_recentCount = 0;

void EmitSpike(const FrameRec& r, const char* reason) {
    std::string s;
    Append(s, "[PluginSpike] frame=%llu reason=%s frameMs=%.2f median=%.2f hookMs=%.2f presentMs=%.2f outsideMs=%.2f |",
           (unsigned long long)r.frameId, reason, r.frameMs, r.medianMs, r.hookMs, r.presentMs, r.outsideMs);
    for (uint32_t i = 0; i < kPhases; ++i) {
        if (r.phaseMs[i] >= 0.05f) Append(s, " %s=%.2f", kPhaseNames[i], r.phaseMs[i]);
    }
    Append(s, " | captureFires=%u captureMs=%.2f |", r.fires, r.fireMs);
    bool anyLock = false;
    for (uint32_t i = 0; i < kLocks; ++i) {
        if (r.lockMs[i] >= 0.01f) { Append(s, " wait.%s=%.2f", kLockNames[i], r.lockMs[i]); anyLock = true; }
    }
    if (!anyLock) s += " locks: no contention";
    Append(s, " | meshes");
    for (uint32_t i = 0; i < kMeshPaths; ++i) {
        Append(s, " %s=%u/%.2fms", kMeshPathNames[i], r.meshes[i], r.meshMs[i]);
    }
    Append(s, " gateMs=%.2f", r.gateMs);
    Append(s, " | textures");
    for (uint32_t i = 0; i < kTexPaths; ++i) {
        Append(s, " %s=%u/%.1fMiB", kTexPathNames[i], r.textures[i], (double)r.texBytes[i] / kMiB);
    }
    Append(s, " decodeMs=%.2f asIsMs=%.2f streamMs=%.2f", r.convMs[0], r.convMs[1], r.streamMs);
    Append(s, " | apiMs=%.2f", r.apiMs);
    for (uint32_t i = 0; i < kApis; ++i) {
        if (r.apiCalls[i]) Append(s, " %s=%u", kApiNames[i], r.apiCalls[i]);
    }
    s += " |";
    for (uint32_t i = 0; i < kCounts; ++i) Append(s, " %s=%u", kCountNames[i], r.counts[i]);
    Emit(s);
}

void LogInterval(uint64_t lastFrame) {
    Window& w = s_w;
    const double n = (std::max)(1.0, (double)w.frames);
    const Pct f = Percentiles(w.frameMs), h = Percentiles(w.hookMs), p = Percentiles(w.presentMs), o = Percentiles(w.outsideMs);
    std::string s;
    Append(s, "[PluginPerf] frames=%u ids=%llu-%llu | frameMs p50=%.2f p95=%.2f p99=%.2f max=%.2f avg=%.2f fps=%.2f"
              " | hookMs p50=%.2f p95=%.2f max=%.2f avg=%.2f | gamePresentMs p50=%.2f p95=%.2f max=%.2f avg=%.2f"
              " | outsidePluginMs p50=%.2f p95=%.2f max=%.2f avg=%.2f | spikes=%u logged=%u",
           w.frames, (unsigned long long)w.firstFrame, (unsigned long long)lastFrame,
           f.p50, f.p95, f.p99, f.max, f.avg, 1000.0 / (std::max)(0.001, f.avg),
           h.p50, h.p95, h.max, h.avg, p.p50, p.p95, p.max, p.avg, o.p50, o.p95, o.max, o.avg,
           w.spikes, w.spikesLogged);
    const Pct fi = Percentiles(w.fires), fm = Percentiles(w.fireMs);
    Append(s, " | captureHook firesPerFrame p50=%.0f max=%.0f msPerFrame p50=%.3f p95=%.3f max=%.3f avg=%.3f",
           fi.p50, fi.max, fm.p50, fm.p95, fm.max, fm.avg);
    for (uint32_t i = 0; i < kCounts; ++i) {
        const Pct c = Percentiles(w.counts[i]);
        Append(s, " %s=%.0f/%.0f/%.0f", kCountNames[i], c.p50, c.p95, c.max);
    }
    Emit(s);

    std::string ph;
    Append(ph, "[PluginPhase] frames=%u (name=p50/p95/max/avg ms; tick.* are inside tick, onFrame.* inside onFrame,"
               " tick.resolve.* inside tick.resolve)", w.frames);
    for (uint32_t i = 0; i < kPhases; ++i) {
        const Pct q = Percentiles(w.phaseMs[i]);
        if (q.max < 0.001) continue;
        Append(ph, " %s=%.3f/%.3f/%.3f/%.3f", kPhaseNames[i], q.p50, q.p95, q.max, q.avg);
    }
    Emit(ph);

    std::string lk;
    Append(lk, "[PluginLocks] frames=%u (contended acquires only: name=hits/frame,waitMsPerFrame p50/p95/max,maxSingleMs)", w.frames);
    for (uint32_t i = 0; i < kLocks; ++i) {
        const Pct q = Percentiles(w.lockMs[i]);
        Append(lk, " %s=%.2f,%.3f/%.3f/%.3f,%.3f", kLockNames[i], (double)w.lockHits[i] / n, q.p50, q.p95, q.max,
               (double)w.lockMaxNs[i] / 1e6);
    }
    Emit(lk);

    std::string api;
    Append(api, "[PluginApi] frames=%u (name=calls/frame,us/frame,maxUs[,items/frame])", w.frames);
    double totalUs = 0;
    for (uint32_t i = 0; i < kApis; ++i) {
        if (!w.apiCalls[i]) continue;
        totalUs += w.apiNs[i] / 1000.0;
        Append(api, " %s=%.2f,%.2f,%.1f", kApiNames[i], (double)w.apiCalls[i] / n, w.apiNs[i] / 1000.0 / n,
               (double)w.apiMaxNs[i] / 1000.0);
        if (w.apiItems[i] != w.apiCalls[i]) Append(api, ",%.2f", (double)w.apiItems[i] / n);
    }
    Append(api, " | totalUsPerFrame=%.2f", totalUs / n);
    Emit(api);

    std::string me;
    Append(me, "[PluginMesh] frames=%u (per path: meshes/frame p50/p95/max, cpuMs/frame p50/p95/max,"
               " us/mesh avg/max, MiB/frame avg/max, total meshes/MiB)", w.frames);
    for (uint32_t i = 0; i < kMeshPaths; ++i) {
        const Pct c = Percentiles(w.meshesPerFrame[i]);
        const Pct t = Percentiles(w.meshMsPerFrame[i]);
        const Pct b = Percentiles(w.meshMiBPerFrame[i]);
        const double perMeshUs = w.meshTotal[i] ? w.meshMsTotal[i] * 1000.0 / (double)w.meshTotal[i] : 0.0;
        Append(me, " %s=%.0f/%.0f/%.0f,%.3f/%.3f/%.3f,%.1f/%.1f,%.3f/%.3f,%llu/%.2f", kMeshPathNames[i],
               c.p50, c.p95, c.max, t.p50, t.p95, t.max, perMeshUs, (double)w.meshMaxNs[i] / 1000.0,
               b.avg, b.max, (unsigned long long)w.meshTotal[i], (double)w.meshBytesTotal[i] / (1024.0 * 1024.0));
    }
    const Pct g = Percentiles(w.gateMs);
    Append(me, " | gateMs/frame p50/p95/max=%.3f/%.3f/%.3f", g.p50, g.p95, g.max);
    Append(me, " | bursts=%u durMs max/avg=%.1f/%.1f frames max=%u cpuMs max/avg=%.2f/%.2f meshes max=%llu"
               " MiB max=%.1f",
           w.bursts, w.burstDurMsMax, w.bursts ? w.burstDurMsSum / w.bursts : 0.0, w.burstFramesMax,
           w.burstCpuMsMax, w.bursts ? w.burstCpuMsSum / w.bursts : 0.0,
           (unsigned long long)w.burstMeshesMax, (double)w.burstBytesMax / (1024.0 * 1024.0));
    Emit(me);

    std::string tx;
    Append(tx, "[PluginTexture] frames=%u VNextTextures=%d (per path: textures/frame p50/p95/max, MiB/frame avg/max,"
               " total textures/MiB)", w.frames, g_config.vnextTextures ? 1 : 0);
    for (uint32_t i = 0; i < kTexPaths; ++i) {
        const Pct c = Percentiles(w.texPerFrame[i]);
        const Pct b = Percentiles(w.texMiBPerFrame[i]);
        Append(tx, " %s=%.0f/%.0f/%.0f,%.3f/%.3f,%llu/%.2f", kTexPathNames[i], c.p50, c.p95, c.max, b.avg, b.max,
               (unsigned long long)w.texTotal[i], (double)w.texBytesTotal[i] / kMiB);
    }
    Append(tx, " | vnext asStored=%llu MiB=%.2f asRGBA8=%.2f saved=%.2f", (unsigned long long)w.vnextTotal,
           (double)w.vnextBytes / kMiB, (double)w.vnextRgba8 / kMiB,
           (double)(w.vnextRgba8 > w.vnextBytes ? w.vnextRgba8 - w.vnextBytes : 0) / kMiB);
    static const char* const kConvNames[2] = { "decode", "asIsPack" };
    for (uint32_t i = 0; i < 2; ++i) {
        const Pct m = Percentiles(w.convMsPerFrame[i]);
        Append(tx, " | %s chains=%llu workerMs/frame p50/p95/max=%.3f/%.3f/%.3f ms/chain avg/max=%.3f/%.3f",
               kConvNames[i], (unsigned long long)w.convTotal[i], m.p50, m.p95, m.max,
               w.convTotal[i] ? w.convMsTotal[i] / (double)w.convTotal[i] : 0.0, (double)w.convMaxNs[i] / 1e6);
    }
    const Pct st = Percentiles(w.streamMs);
    Append(tx, " | stream ms/frame p95/max=%.3f/%.3f upgrades=%llu", st.p95, st.max,
           (unsigned long long)w.streamUpgrades);
    Append(tx, " | bursts=%u durMs max/avg=%.1f/%.1f frames max=%u workerMs max/avg=%.2f/%.2f textures max=%llu"
               " MiB max=%.1f",
           w.texBursts, w.texBurstDurMsMax, w.texBursts ? w.texBurstDurMsSum / w.texBursts : 0.0,
           w.texBurstFramesMax, w.texBurstConvMsMax, w.texBursts ? w.texBurstConvMsSum / w.texBursts : 0.0,
           (unsigned long long)w.texBurstTexturesMax, (double)w.texBurstBytesMax / kMiB);
    const uint64_t sessRgba8 = s_session.vnextRgba8.load(std::memory_order_relaxed);
    const uint64_t sessBytes = s_session.vnextBytes.load(std::memory_order_relaxed);
    Append(tx, " | session vnext saved MiB=%.1f cpu MiB=%.1f",
           (double)(sessRgba8 > sessBytes ? sessRgba8 - sessBytes : 0) / kMiB,
           (double)s_session.bytes[uint32_t(TexPath::Cpu)].load(std::memory_order_relaxed) / kMiB);
    Emit(tx);
}

void EndTexBurst(Window& w) {
    if (!s_texBurst.active) return;
    w.texBursts++;
    w.texBurstFramesMax = (std::max)(w.texBurstFramesMax, s_texBurst.frames);
    w.texBurstDurMsMax = (std::max)(w.texBurstDurMsMax, s_texBurst.durMs);
    w.texBurstDurMsSum += s_texBurst.durMs;
    w.texBurstConvMsMax = (std::max)(w.texBurstConvMsMax, s_texBurst.convMs);
    w.texBurstConvMsSum += s_texBurst.convMs;
    w.texBurstTexturesMax = (std::max)(w.texBurstTexturesMax, s_texBurst.textures);
    w.texBurstBytesMax = (std::max)(w.texBurstBytesMax, s_texBurst.bytes);
    s_texBurst = TexBurst();
}

// [VNextTextures] session summary: what the session created per path and what
// keeping textures as stored saved against decoding them to RGBA8. Counts are
// creations (a texture re-created after its handle was released counts again),
// not what is resident at the end.
void LogTextureSummary() {
    std::string s;
    Append(s, "[VNextTextures] session summary (10 minutes after the first texture; VNextTextures=%d):",
           g_config.vnextTextures ? 1 : 0);
    for (uint32_t i = 0; i < kTexPaths; ++i) {
        Append(s, " %s=%llu textures/%.1f MiB (as RGBA8 %.1f MiB)", kTexPathNames[i],
               (unsigned long long)s_session.count[i].load(std::memory_order_relaxed),
               (double)s_session.bytes[i].load(std::memory_order_relaxed) / kMiB,
               (double)s_session.rgba8[i].load(std::memory_order_relaxed) / kMiB);
    }
    const uint64_t rgba8 = s_session.vnextRgba8.load(std::memory_order_relaxed);
    const uint64_t bytes = s_session.vnextBytes.load(std::memory_order_relaxed);
    Append(s, " | kept as stored by VNextTextures: %llu textures, %.1f MiB instead of %.1f MiB as RGBA8,"
              " estimated VRAM saved %.1f MiB",
           (unsigned long long)s_session.vnextCount.load(std::memory_order_relaxed), (double)bytes / kMiB,
           (double)rgba8 / kMiB, (double)(rgba8 > bytes ? rgba8 - bytes : 0) / kMiB);
    Append(s, " | decode workers: %llu chains decoded in %.2f s, %llu packed as stored in %.2f s",
           (unsigned long long)s_session.convCount[0].load(std::memory_order_relaxed),
           (double)s_session.convNs[0].load(std::memory_order_relaxed) / 1e9,
           (unsigned long long)s_session.convCount[1].load(std::memory_order_relaxed),
           (double)s_session.convNs[1].load(std::memory_order_relaxed) / 1e9);
    Emit(s);
}

void MaybeLogTextureSummary() {
    if (s_session.logged.load(std::memory_order_relaxed)) return;
    const uint64_t first = s_session.firstNs.load(std::memory_order_relaxed);
    if (first == 0 || NowNs() - first < kTextureSummaryDelayNs) return;
    if (s_session.logged.exchange(true)) return;
    LogTextureSummary();
}

void EndBurst(Window& w) {
    if (!s_burst.active) return;
    w.bursts++;
    w.burstFramesMax = (std::max)(w.burstFramesMax, s_burst.frames);
    w.burstDurMsMax = (std::max)(w.burstDurMsMax, s_burst.durMs);
    w.burstDurMsSum += s_burst.durMs;
    w.burstCpuMsMax = (std::max)(w.burstCpuMsMax, s_burst.cpuMs);
    w.burstCpuMsSum += s_burst.cpuMs;
    w.burstMeshesMax = (std::max)(w.burstMeshesMax, s_burst.meshes);
    w.burstBytesMax = (std::max)(w.burstBytesMax, s_burst.bytes);
    s_burst = Burst();
}

} // namespace

void AddPhaseNs(Phase ph, uint64_t ns) {
    s_phaseNs[uint32_t(ph)].fetch_add(ns, std::memory_order_relaxed);
}

void AddLockWaitNs(Lock l, uint64_t ns) {
    s_lockNs[uint32_t(l)].fetch_add(ns, std::memory_order_relaxed);
    s_lockHits[uint32_t(l)].fetch_add(1, std::memory_order_relaxed);
    AtomicMax(s_lockMaxNs[uint32_t(l)], ns);
}

void CountApi(Api a, uint64_t ns, uint32_t items) {
    s_apiCalls[uint32_t(a)].fetch_add(1, std::memory_order_relaxed);
    s_apiNs[uint32_t(a)].fetch_add(ns, std::memory_order_relaxed);
    s_apiItems[uint32_t(a)].fetch_add(items, std::memory_order_relaxed);
    AtomicMax(s_apiMaxNs[uint32_t(a)], ns);
}

void AddMeshCreate(MeshPath p, uint64_t cpuNs, uint64_t bytes) {
    if (!Enabled()) return;
    const uint32_t i = uint32_t(p);
    s_meshCount[i].fetch_add(1, std::memory_order_relaxed);
    s_meshNs[i].fetch_add(cpuNs, std::memory_order_relaxed);
    s_meshBytes[i].fetch_add(bytes, std::memory_order_relaxed);
    AtomicMax(s_meshMaxNs[i], cpuNs);
}

void AddMeshGateNs(uint64_t ns) {
    if (Enabled()) s_meshGateNs.fetch_add(ns, std::memory_order_relaxed);
}

void AddTextureCreate(TexPath p, uint64_t bytes, uint64_t rgba8Bytes, bool vnext) {
    const uint32_t i = uint32_t(p);
    uint64_t none = 0;
    s_session.firstNs.compare_exchange_strong(none, NowNs(), std::memory_order_relaxed);
    s_session.count[i].fetch_add(1, std::memory_order_relaxed);
    s_session.bytes[i].fetch_add(bytes, std::memory_order_relaxed);
    s_session.rgba8[i].fetch_add(rgba8Bytes, std::memory_order_relaxed);
    if (vnext) {
        s_session.vnextCount.fetch_add(1, std::memory_order_relaxed);
        s_session.vnextBytes.fetch_add(bytes, std::memory_order_relaxed);
        s_session.vnextRgba8.fetch_add(rgba8Bytes, std::memory_order_relaxed);
    }
    if (!Enabled()) return;
    s_texCount[i].fetch_add(1, std::memory_order_relaxed);
    s_texBytes[i].fetch_add(bytes, std::memory_order_relaxed);
    if (vnext) {
        s_texVnextCount.fetch_add(1, std::memory_order_relaxed);
        s_texVnextBytes.fetch_add(bytes, std::memory_order_relaxed);
        s_texVnextRgba8.fetch_add(rgba8Bytes, std::memory_order_relaxed);
    }
}

void AddTextureConvertNs(uint64_t ns, bool asIs) {
    const uint32_t i = asIs ? 1u : 0u;
    s_session.convNs[i].fetch_add(ns, std::memory_order_relaxed);
    s_session.convCount[i].fetch_add(1, std::memory_order_relaxed);
    if (!Enabled()) return;
    s_texConvNs[i].fetch_add(ns, std::memory_order_relaxed);
    s_texConvCount[i].fetch_add(1, std::memory_order_relaxed);
    AtomicMax(s_texConvMaxNs[i], ns);
}

void AddTextureStreamTick(uint64_t ns, uint32_t upgrades) {
    if (!Enabled()) return;
    s_texStreamNs.fetch_add(ns, std::memory_order_relaxed);
    s_texStreamUpgrades.fetch_add(upgrades, std::memory_order_relaxed);
}

void AddCount(Count c, uint64_t n) {
    if (Enabled()) s_counts[uint32_t(c)].fetch_add(n, std::memory_order_relaxed);
}

void EndFrame(double frameMs, double hookMs, double presentMs) {
    MaybeLogTextureSummary();
    const bool enabled = g_config.perfLogging;
    g_enabled.store(enabled, std::memory_order_relaxed);
    if (!enabled) {
        s_started = false;
        s_burst = Burst();
        s_texBurst = TexBurst();
        return;
    }

    FrameRec r;
    r.frameId = Diagnostics::CurrentFrameIndex();
    r.frameMs = (float)frameMs;
    r.hookMs = (float)hookMs;
    r.presentMs = (float)presentMs;
    r.outsideMs = (float)(std::max)(0.0, frameMs - hookMs - presentMs);
    for (uint32_t i = 0; i < kPhases; ++i) r.phaseMs[i] = (float)(s_phaseNs[i].exchange(0, std::memory_order_relaxed) / 1e6);
    {
        // onFrame.other = OnFrame minus its timed top-level children.
        const float of = r.phaseMs[uint32_t(Phase::OnFrame)];
        if (of > 0.f) {
            const float kids = r.phaseMs[uint32_t(Phase::OfPre)] + r.phaseMs[uint32_t(Phase::OfSnap)] +
                               r.phaseMs[uint32_t(Phase::OfBucket)] + r.phaseMs[uint32_t(Phase::OfDraw)] +
                               r.phaseMs[uint32_t(Phase::OfLights)] + r.phaseMs[uint32_t(Phase::OfRender)];
            r.phaseMs[uint32_t(Phase::OfOther)] = (std::max)(0.f, of - kids);
        }
    }
    uint64_t lockHits[kLocks], lockMax[kLocks];
    for (uint32_t i = 0; i < kLocks; ++i) {
        r.lockMs[i] = (float)(s_lockNs[i].exchange(0, std::memory_order_relaxed) / 1e6);
        lockHits[i] = s_lockHits[i].exchange(0, std::memory_order_relaxed);
        lockMax[i] = s_lockMaxNs[i].exchange(0, std::memory_order_relaxed);
    }
    uint64_t apiNs[kApis], apiItems[kApis], apiMax[kApis];
    double apiTotalNs = 0;
    for (uint32_t i = 0; i < kApis; ++i) {
        r.apiCalls[i] = (uint32_t)s_apiCalls[i].exchange(0, std::memory_order_relaxed);
        apiNs[i] = s_apiNs[i].exchange(0, std::memory_order_relaxed);
        apiItems[i] = s_apiItems[i].exchange(0, std::memory_order_relaxed);
        apiMax[i] = s_apiMaxNs[i].exchange(0, std::memory_order_relaxed);
        apiTotalNs += (double)apiNs[i];
    }
    r.apiMs = (float)(apiTotalNs / 1e6);
    for (uint32_t i = 0; i < kCounts; ++i) r.counts[i] = (uint32_t)s_counts[i].exchange(0, std::memory_order_relaxed);
    uint64_t meshMax[kMeshPaths];
    for (uint32_t i = 0; i < kMeshPaths; ++i) {
        r.meshes[i] = (uint32_t)s_meshCount[i].exchange(0, std::memory_order_relaxed);
        r.meshMs[i] = (float)(s_meshNs[i].exchange(0, std::memory_order_relaxed) / 1e6);
        r.meshBytes[i] = s_meshBytes[i].exchange(0, std::memory_order_relaxed);
        meshMax[i] = s_meshMaxNs[i].exchange(0, std::memory_order_relaxed);
    }
    r.gateMs = (float)(s_meshGateNs.exchange(0, std::memory_order_relaxed) / 1e6);
    for (uint32_t i = 0; i < kTexPaths; ++i) {
        r.textures[i] = (uint32_t)s_texCount[i].exchange(0, std::memory_order_relaxed);
        r.texBytes[i] = s_texBytes[i].exchange(0, std::memory_order_relaxed);
    }
    r.vnextTextures = (uint32_t)s_texVnextCount.exchange(0, std::memory_order_relaxed);
    r.vnextBytes = s_texVnextBytes.exchange(0, std::memory_order_relaxed);
    r.vnextRgba8 = s_texVnextRgba8.exchange(0, std::memory_order_relaxed);
    uint64_t convMax[2];
    for (uint32_t i = 0; i < 2; ++i) {
        r.convMs[i] = (float)(s_texConvNs[i].exchange(0, std::memory_order_relaxed) / 1e6);
        r.convCount[i] = (uint32_t)s_texConvCount[i].exchange(0, std::memory_order_relaxed);
        convMax[i] = s_texConvMaxNs[i].exchange(0, std::memory_order_relaxed);
    }
    r.streamMs = (float)(s_texStreamNs.exchange(0, std::memory_order_relaxed) / 1e6);
    r.streamUpgrades = (uint32_t)s_texStreamUpgrades.exchange(0, std::memory_order_relaxed);
    const SemanticCapture::PerfCounters game = SemanticCapture::GetPerfCounters();
    r.fires = (uint32_t)(game.fires - s_lastGame.fires);
    r.fireMs = (float)((game.fireNs - s_lastGame.fireNs) / 1e6);
    s_lastGame = game;

    if (!s_started) {
        // First frame after enabling: counters held everything since startup; drop them.
        s_started = true;
        s_w = Window();
        s_w.firstFrame = r.frameId;
        s_burst = Burst();
        s_texBurst = TexBurst();
        _MESSAGE("FO4RemixPlugin: [PluginPerf] perf logging on: interval %u frames, spike > max(%.0f ms, 2 x median) "
                 "or hkPresent work > %.0f ms",
                 g_config.perfLogIntervalFrames, g_config.perfSpikeMs, g_config.perfHookSpikeMs);
        return;
    }

    s_recent[s_recentCount++ % s_recent.size()] = r.frameMs;
    const size_t cnt = (std::min<size_t>)(s_recentCount, s_recent.size());
    std::array<float, 61> tmp = s_recent;
    std::nth_element(tmp.begin(), tmp.begin() + cnt / 2, tmp.begin() + cnt);
    r.medianMs = tmp[cnt / 2];

    Window& w = s_w;
    w.frames++;
    w.frameMs.push_back(r.frameMs);
    w.hookMs.push_back(r.hookMs);
    w.presentMs.push_back(r.presentMs);
    w.outsideMs.push_back(r.outsideMs);
    w.apiMs.push_back(r.apiMs);
    w.fires.push_back((float)r.fires);
    w.fireMs.push_back(r.fireMs);
    for (uint32_t i = 0; i < kPhases; ++i) w.phaseMs[i].push_back(r.phaseMs[i]);
    for (uint32_t i = 0; i < kLocks; ++i) {
        w.lockMs[i].push_back(r.lockMs[i]);
        w.lockHits[i] += lockHits[i];
        w.lockMaxNs[i] = (std::max)(w.lockMaxNs[i], lockMax[i]);
    }
    for (uint32_t i = 0; i < kApis; ++i) {
        w.apiCalls[i] += r.apiCalls[i];
        w.apiItems[i] += apiItems[i];
        w.apiNs[i] += (double)apiNs[i];
        w.apiMaxNs[i] = (std::max)(w.apiMaxNs[i], apiMax[i]);
    }
    for (uint32_t i = 0; i < kCounts; ++i) w.counts[i].push_back((float)r.counts[i]);
    uint64_t frameMeshes = 0, frameMeshBytes = 0;
    float frameMeshMs = 0.f;
    for (uint32_t i = 0; i < kMeshPaths; ++i) {
        w.meshesPerFrame[i].push_back((float)r.meshes[i]);
        w.meshMsPerFrame[i].push_back(r.meshMs[i]);
        w.meshMiBPerFrame[i].push_back((float)((double)r.meshBytes[i] / (1024.0 * 1024.0)));
        w.meshTotal[i] += r.meshes[i];
        w.meshMsTotal[i] += r.meshMs[i];
        w.meshBytesTotal[i] += r.meshBytes[i];
        w.meshMaxNs[i] = (std::max)(w.meshMaxNs[i], meshMax[i]);
        frameMeshes += r.meshes[i];
        frameMeshBytes += r.meshBytes[i];
        frameMeshMs += r.meshMs[i];
    }
    w.gateMs.push_back(r.gateMs);
    if (frameMeshes != 0) {
        s_burst.active = true;
        s_burst.frames++;
        s_burst.durMs += r.frameMs;
        s_burst.cpuMs += frameMeshMs;
        s_burst.meshes += frameMeshes;
        s_burst.bytes += frameMeshBytes;
    } else {
        EndBurst(w);
    }
    uint64_t frameTextures = r.streamUpgrades, frameTexBytes = 0;
    for (uint32_t i = 0; i < kTexPaths; ++i) {
        w.texPerFrame[i].push_back((float)r.textures[i]);
        w.texMiBPerFrame[i].push_back((float)((double)r.texBytes[i] / kMiB));
        w.texTotal[i] += r.textures[i];
        w.texBytesTotal[i] += r.texBytes[i];
        frameTextures += r.textures[i];
        frameTexBytes += r.texBytes[i];
    }
    w.vnextTotal += r.vnextTextures;
    w.vnextBytes += r.vnextBytes;
    w.vnextRgba8 += r.vnextRgba8;
    for (uint32_t i = 0; i < 2; ++i) {
        w.convMsPerFrame[i].push_back(r.convMs[i]);
        w.convTotal[i] += r.convCount[i];
        w.convMsTotal[i] += r.convMs[i];
        w.convMaxNs[i] = (std::max)(w.convMaxNs[i], convMax[i]);
    }
    w.streamMs.push_back(r.streamMs);
    w.streamUpgrades += r.streamUpgrades;
    if (frameTextures != 0) {
        s_texBurst.active = true;
        s_texBurst.frames++;
        s_texBurst.durMs += r.frameMs;
        s_texBurst.convMs += r.convMs[0] + r.convMs[1];
        s_texBurst.textures += frameTextures;
        s_texBurst.bytes += frameTexBytes;
    } else {
        EndTexBurst(w);
    }

    const double threshold = (std::max)((double)g_config.perfSpikeMs, 2.0 * r.medianMs);
    const char* reason = nullptr;
    if (s_recentCount > 15 && r.frameMs > threshold) reason = "frame";
    else if (g_config.perfHookSpikeMs > 0.f && r.hookMs > g_config.perfHookSpikeMs) reason = "hkPresent";
    if (reason) {
        w.spikes++;
        if (w.spikesLogged < 5) {
            w.spikesLogged++;
            EmitSpike(r, reason);
        }
    }

    if (w.frames >= (std::max)(1u, g_config.perfLogIntervalFrames)) {
        LogInterval(r.frameId);
        s_w = Window();
        s_w.firstFrame = r.frameId + 1;
    }
}

} // namespace PerfLog
