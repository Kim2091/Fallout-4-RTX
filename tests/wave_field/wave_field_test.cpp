// The wave field of the water (src/resolvers/wave_field.h): how steep it is, that it has no seam, that every size of wave
// takes part, and that far water gets calmer.
#include "resolvers/wave_field.h"

#include <chrono>
#include <cstdio>

using namespace Resolvers::Water;

static int g_fail = 0;
static void Check(bool ok, const char* what, double value) {
    std::printf("%s %s (%.4f)\n", ok ? "PASS" : "FAIL", what, value);
    if (!ok) ++g_fail;
}

struct Slope { double x, y; };
static Slope At(const uint8_t* p) {  // as the runtime reads it
    const double a = p[0] / 127.5 - 1.0, b = p[1] / 127.5 - 1.0, x = (a + b) * 0.5, y = (a - b) * 0.5;
    const double z = 1.0 - std::fabs(x) - std::fabs(y);
    return { -x / z, -y / z };
}

int main() {
    const auto t0 = std::chrono::steady_clock::now();
    const WaveFieldMap m = BuildWaveField();
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    Check(m.size == 1024 && m.mips == 11, "size and levels", m.mips);
    size_t bytes = 0;
    for (uint32_t w = m.size; w; w /= 2) bytes += (size_t)w * w * 4;
    Check(m.rgba.size() == bytes, "all levels are there", (double)m.rgba.size());
    size_t at = 0;
    double before = 1.0, rms[11] = {};
    int level = 0;
    for (uint32_t w = m.size; w; w /= 2, ++level) {
        double sum = 0.0, mx = 0.0, my = 0.0;
        for (size_t i = 0; i < (size_t)w * w; ++i) {
            const Slope s = At(&m.rgba[at + i * 4]);
            sum += s.x * s.x + s.y * s.y; mx += s.x; my += s.y;
        }
        rms[level] = std::sqrt(sum / ((double)w * w));
        if (level == 0) {
            Check(std::fabs(rms[0] - kWaveFieldSlope) < 0.02, "steepness", rms[0]);
            Check(std::hypot(mx, my) / ((double)w * w) < 0.005, "level on the whole", std::hypot(mx, my) / ((double)w * w));
            // Across the border as smooth as inside.
            double in = 0.0, over = 0.0;
            for (uint32_t y = 0; y < w; ++y) {
                const Slope a = At(&m.rgba[((size_t)y * w + w - 1) * 4]), b = At(&m.rgba[(size_t)y * w * 4]);
                const Slope c = At(&m.rgba[((size_t)y * w + 500) * 4]), d = At(&m.rgba[((size_t)y * w + 501) * 4]);
                over += std::fabs(a.x - b.x) + std::fabs(a.y - b.y); in += std::fabs(c.x - d.x) + std::fabs(c.y - d.y);
            }
            Check(over < 1.3 * in && over > 0.7 * in, "no seam", over / in);
        } else if (w >= 4) {
            Check(rms[level] < before + 0.003, "far water is calmer", rms[level]);
        }
        before = rms[level];
        at += (size_t)w * w * 4;
    }
    // Each halving below the shortest wave takes some of the slope and none takes most of it.
    Check(rms[3] / rms[0] > 0.6 && rms[5] / rms[0] < 0.75 && rms[5] / rms[0] > 0.3, "waves of every size", rms[5] / rms[0]);
    std::printf("made in %.0f ms\n", ms);
    std::printf(g_fail ? "%d FAILED\n" : "all passed\n", g_fail);
    return g_fail != 0;
}
