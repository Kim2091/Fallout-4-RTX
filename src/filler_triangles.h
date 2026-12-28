#pragma once

// The engine rounds the triangle count of every piece in a merged
// (precombined) shape up to a multiple of 32. The extra triangles use one
// vertex three times, usually vertex 0 of the whole merged shape, which
// belongs to another object.

#include <cstddef>
#include <cstdint>
#include <vector>

namespace FillerTriangles {
    // Removes the triangles that use a vertex more than once and keeps the
    // order of the others. Returns how many were removed.
    inline size_t Drop(std::vector<uint32_t>& indices) {
        const size_t count = indices.size() / 3;
        size_t kept = 0;
        for (size_t t = 0; t < count; ++t) {
            const uint32_t a = indices[t * 3], b = indices[t * 3 + 1], c = indices[t * 3 + 2];
            if (a == b || b == c || a == c) continue;
            indices[kept * 3] = a;
            indices[kept * 3 + 1] = b;
            indices[kept * 3 + 2] = c;
            ++kept;
        }
        indices.resize(kept * 3);
        return count - kept;
    }
}
