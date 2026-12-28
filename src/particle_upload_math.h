#pragma once

// How many quads a particle system sends to Remix each frame ([Effects]
// CheapParticleUpdates), kept free of game and Windows headers so
// tests/particle_upload can run it.
//
// A system's mesh is refreshed every frame under the same handle. Sending all
// `capacity` quads (up to [Effects] MaxParticles) with the dead ones collapsed
// to zero area costs copies, uploads and BVH work for quads nobody sees.
// Sending exactly the live quads would change the vertex count almost every
// frame, and the runtime rebuilds geometry whose counts change. So the count
// moves in power-of-two steps: it grows at once when the live particles no
// longer fit, and shrinks only when they fill a quarter of it or less, to
// twice their step. Counts then change rarely, and the padding stays below
// 4x the live count (plus the minimum step).

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace ParticleUpload {

constexpr uint32_t kMinQuads = 16;

// The smallest power of two >= n (n >= 1).
inline uint32_t NextPow2(uint32_t n) {
    uint32_t p = 1;
    while (p < n && p < 0x80000000u) p <<= 1;
    return p;
}

// Quads to send this frame for `live` particles in a system of `capacity`,
// given the count sent last frame (`current`, 0 = none yet).
inline uint32_t ChooseQuads(uint32_t live, uint32_t current, uint32_t capacity) {
    if (capacity == 0) return 0;
    live = (std::min)(live, capacity);
    const uint32_t step = (std::min)(NextPow2((std::max)(live, kMinQuads)), capacity);
    if (current == 0 || current > capacity) return step;
    if (live > current) return step;
    if ((uint64_t)live * 4 <= current) {
        const uint32_t target = (std::min)(step * 2, capacity);
        return (std::min)(target, current);
    }
    return current;
}

// Bytes one refresh of `quads` quads sends: 4 vertices of `vertexBytes` and 6
// 32-bit indices per quad.
inline uint64_t RefreshBytes(uint32_t quads, size_t vertexBytes) {
    return (uint64_t)quads * (4 * (uint64_t)vertexBytes + 6 * sizeof(uint32_t));
}

}  // namespace ParticleUpload
