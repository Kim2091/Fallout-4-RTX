// Standalone test of src/particle_upload_math.h ([Effects] CheapParticleUpdates):
// how many quads a particle system sends per frame.
//
//   particle_upload_test
//
// Exit code 0 = all passed. Not part of the plugin.

#include "particle_upload_math.h"

#include <cstdio>
#include <string>

using namespace ParticleUpload;

namespace {

int g_checks = 0;
int g_failures = 0;

void Check(bool ok, const std::string& what) {
    ++g_checks;
    if (!ok) {
        ++g_failures;
        std::printf("FAIL: %s\n", what.c_str());
    }
}

void TestBasics() {
    Check(NextPow2(1) == 1 && NextPow2(16) == 16 && NextPow2(17) == 32 && NextPow2(1000) == 1024, "NextPow2");
    Check(ChooseQuads(5, 0, 0) == 0, "an empty system sends nothing");
    Check(ChooseQuads(1, 0, 2048) == kMinQuads, "the first refresh sends at least the minimum step");
    Check(ChooseQuads(100, 0, 2048) == 128, "the first refresh rounds the live count up to a power of two");
    Check(ChooseQuads(100, 0, 100) == 100, "never more than the system's own size");
    Check(ChooseQuads(5, 0, 8) == 8, "a system smaller than the minimum step sends its size");
    Check(ChooseQuads(5000, 0, 2048) == 2048, "live counts above the size are clamped");
    Check(ChooseQuads(10, 4096, 2048) == 16, "a count above the size (size lowered) starts again");
}

void TestHysteresis() {
    Check(ChooseQuads(129, 128, 2048) == 256, "grows at once when the live particles no longer fit");
    Check(ChooseQuads(128, 128, 2048) == 128, "a full step stays");
    Check(ChooseQuads(33, 128, 2048) == 128, "more than a quarter full stays");
    Check(ChooseQuads(32, 128, 2048) == 64, "a quarter full shrinks to twice the live step");
    Check(ChooseQuads(200, 1024, 2048) == 512, "shrinks to twice the step, not to the step");
    Check(ChooseQuads(1, 16, 2048) == 16, "never below the minimum step");
    Check(ChooseQuads(3, 32, 2048) == 32, "the shrink never lands at or above the current count");
}

// A system whose live count rises and falls: the count sent always holds the
// live particles, wastes at most 4x (or the minimum step), and changes rarely.
void TestStream() {
    const uint32_t capacity = 2048;
    uint32_t current = 0;
    uint32_t changes = 0;
    bool ok = true;
    bool bounded = true;
    for (uint32_t frame = 0; frame < 4000; ++frame) {
        // A burst: up to ~1500 particles, then a slow fall, with per-frame jitter.
        const uint32_t phase = frame % 1000;
        uint32_t live = phase < 100 ? phase * 15 : (phase < 900 ? 1500 - (phase - 100) * 15 / 8 : 10);
        live += (frame * 7919u) % 23u;
        if (live == 0) live = 1;
        const uint32_t next = ChooseQuads(live, current, capacity);
        if (current != 0 && next != current) ++changes;
        current = next;
        if (current < (live < capacity ? live : capacity)) ok = false;
        if (current > 4 * live && current > kMinQuads * 2) bounded = false;
    }
    Check(ok, "the count sent always holds the live particles");
    Check(bounded, "the count sent stays within 4x the live particles");
    Check(changes < 60, "the count changes rarely (" + std::to_string(changes) + " changes in 4000 frames)");
}

void TestBytes() {
    Check(RefreshBytes(1, 64) == 4 * 64 + 6 * 4, "one quad is 4 vertices and 6 indices");
    Check(RefreshBytes(2048, 64) == 2048ull * 280, "a full 2048-quad system");
}

}  // namespace

int main() {
    TestBasics();
    TestHysteresis();
    TestStream();
    TestBytes();
    std::printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
