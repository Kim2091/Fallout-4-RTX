#include "placed_shapes.h"

#include "shape_keys.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace PlacedShapes {
namespace {

const float* At(const float* base, size_t stride, size_t i) {
    return reinterpret_cast<const float*>(reinterpret_cast<const char*>(base) + stride * i);
}

// The unit quaternion that turns the source points onto the placed ones best
// (Horn 1987): the eigenvector of the largest eigenvalue of a symmetric 4x4
// matrix, found with Jacobi rotations.
void BestTurn(const double S[3][3], double q[4]) {
    double A[4][4] = {
        { S[0][0] + S[1][1] + S[2][2], S[1][2] - S[2][1], S[2][0] - S[0][2], S[0][1] - S[1][0] },
        { S[1][2] - S[2][1], S[0][0] - S[1][1] - S[2][2], S[0][1] + S[1][0], S[2][0] + S[0][2] },
        { S[2][0] - S[0][2], S[0][1] + S[1][0], S[1][1] - S[0][0] - S[2][2], S[1][2] + S[2][1] },
        { S[0][1] - S[1][0], S[2][0] + S[0][2], S[1][2] + S[2][1], S[2][2] - S[0][0] - S[1][1] } };
    double V[4][4] = { { 1, 0, 0, 0 }, { 0, 1, 0, 0 }, { 0, 0, 1, 0 }, { 0, 0, 0, 1 } };
    for (int sweep = 0; sweep < 24; ++sweep) {
        double off = 0.0, all = 0.0;
        for (int i = 0; i < 4; ++i) {
            for (int j = 0; j < 4; ++j) { all += A[i][j] * A[i][j]; if (i != j) off += A[i][j] * A[i][j]; }
        }
        if (off <= 1e-24 * all) break;
        for (int p = 0; p < 3; ++p) {
            for (int r = p + 1; r < 4; ++r) {
                if (A[p][r] == 0.0) continue;
                const double theta = (A[r][r] - A[p][p]) / (2.0 * A[p][r]);
                const double t = (theta >= 0.0 ? 1.0 : -1.0) / (std::fabs(theta) + std::sqrt(theta * theta + 1.0));
                const double c = 1.0 / std::sqrt(t * t + 1.0), s = t * c;
                for (int k = 0; k < 4; ++k) { const double a = A[k][p], b = A[k][r]; A[k][p] = c * a - s * b; A[k][r] = s * a + c * b; }
                for (int k = 0; k < 4; ++k) { const double a = A[p][k], b = A[r][k]; A[p][k] = c * a - s * b; A[r][k] = s * a + c * b; }
                for (int k = 0; k < 4; ++k) { const double a = V[k][p], b = V[k][r]; V[k][p] = c * a - s * b; V[k][r] = s * a + c * b; }
            }
        }
    }
    int best = 0;
    for (int i = 1; i < 4; ++i) { if (A[i][i] > A[best][best]) best = i; }
    for (int k = 0; k < 4; ++k) q[k] = V[k][best];
}

// Fits turn, shift and scale. Returns the largest distance of a point from its place, or a negative number when there is no fit.
double Fit(const std::vector<std::array<float, 3>>& source, const std::vector<std::array<float, 3>>& placed, Part& out, double& size) {
    const size_t n = source.size();
    double a[3] = {}, b[3] = {};
    for (size_t i = 0; i < n; ++i) { for (int k = 0; k < 3; ++k) { a[k] += source[i][k]; b[k] += placed[i][k]; } }
    for (int k = 0; k < 3; ++k) { a[k] /= (double)n; b[k] /= (double)n; }
    double S[3][3] = {}, aa = 0.0, bb = 0.0;
    for (size_t i = 0; i < n; ++i) {
        for (int j = 0; j < 3; ++j) {
            const double x = source[i][j] - a[j], y = placed[i][j] - b[j];
            aa += x * x;
            bb += y * y;
            for (int k = 0; k < 3; ++k) S[j][k] += x * (placed[i][k] - b[k]);
        }
    }
    if (!(aa > 1e-6) || !(bb > 1e-6)) return -1.0;
    const double scale = std::sqrt(bb / aa);
    if (!(scale > 0.02) || !(scale < 19.0)) return -1.0;
    double q[4];
    BestTurn(S, q);
    const double w = q[0], x = q[1], y = q[2], z = q[3];
    const double R[9] = { w * w + x * x - y * y - z * z, 2 * (x * y - w * z), 2 * (x * z + w * y),
                          2 * (x * y + w * z), w * w - x * x + y * y - z * z, 2 * (y * z - w * x),
                          2 * (x * z - w * y), 2 * (y * z + w * x), w * w - x * x - y * y + z * z };
    for (int i = 0; i < 9; ++i) out.turn[i] = (float)R[i];
    out.scale = (float)scale;
    for (int k = 0; k < 3; ++k) out.shift[k] = (float)(b[k] - scale * (R[k * 3] * a[0] + R[k * 3 + 1] * a[1] + R[k * 3 + 2] * a[2]));
    double worst = 0.0;
    size = std::sqrt(bb / (double)n);
    for (size_t i = 0; i < n; ++i) {
        double d = 0.0;
        for (int k = 0; k < 3; ++k) {
            const double e = scale * (R[k * 3] * source[i][0] + R[k * 3 + 1] * source[i][1] + R[k * 3 + 2] * source[i][2]) + out.shift[k] - placed[i][k];
            d += e * e;
        }
        worst = (std::max)(worst, std::sqrt(d));
    }
    return worst;
}

}  // namespace

uint64_t HashUvs(const Vertices& v, size_t first, size_t count) {
    uint64_t h = 0xCBF29CE484222325ULL;
    for (size_t i = first; i < first + count; ++i) {
        const float* uv = At(v.uv, v.stride, i);
        for (int k = 0; k < 2; ++k) {
            const float f = uv[k] + 0.0f;  // -0 counts as 0
            uint32_t w;
            std::memcpy(&w, &f, 4);
            h = (h ^ w) * 0x100000001B3ULL;
        }
    }
    return h;
}

size_t Table::Read(std::istream& in, size_t& rejected) {
    size_t rows = 0;
    std::string line;
    while (std::getline(in, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        std::vector<std::string> f;
        for (size_t a = 0;;) {
            const size_t b = line.find('|', a);
            f.push_back(line.substr(a, b == std::string::npos ? std::string::npos : b - a));
            if (b == std::string::npos) break;
            a = b + 1;
        }
        Row row;
        bool ok = f.size() == 8 && f[1].size() == 16 && f[2].size() == 16 && !f[3].empty() && !f[4].empty();
        if (ok) {
            row.vertices = (uint32_t)strtoul(f[0].c_str(), nullptr, 10);
            row.all = strtoull(f[2].c_str(), nullptr, 16);
            row.name = f[4] + "|" + f[5] + "|" + f[6];
            const char* p = f[7].c_str();
            while (ok && *p) {
                char* end = nullptr;
                const uint32_t index = (uint32_t)strtoul(p, &end, 10);
                std::array<float, 3> at{};
                ok = end != p && index < row.vertices;
                for (int k = 0; ok && k < 3; ++k) {
                    ok = *end == ',';
                    if (!ok) break;
                    p = end + 1;
                    at[k] = strtof(p, &end);
                    ok = end != p && std::isfinite(at[k]);
                }
                if (!ok || (*end && *end != ';')) { ok = false; break; }
                row.index.push_back(index);
                row.position.push_back(at);
                p = *end ? end + 1 : end;
            }
            ok = ok && row.vertices >= kStart && row.index.size() >= 4;
        }
        if (!ok) {
            ++rejected;
            continue;
        }
        m_pictures[ShapeKeys::DiffusePart(f[3])][strtoull(f[1].c_str(), nullptr, 16)].push_back(std::move(row));
        ++rows;
    }
    m_rows += rows;
    return rows;
}

std::vector<Part> Table::Split(const Vertices& v, const char* diffuse) const {
    std::vector<Part> found;
    if (!diffuse || !v.position || !v.uv || v.count < kStart || m_rows == 0) return found;
    const auto picture = m_pictures.find(ShapeKeys::DiffusePart(diffuse));
    if (picture == m_pictures.end()) return found;
    std::vector<std::array<float, 3>> placed;
    for (size_t at = 0; at + kStart <= v.count;) {
        const auto start = picture->second.find(HashUvs(v, at, kStart));
        Part best;
        double bestError = 0.0;
        if (start != picture->second.end()) {
            uint32_t hashed = 0;
            uint64_t hash = 0;
            for (const Row& row : start->second) {
                if (at + row.vertices > v.count) continue;
                if (hashed != row.vertices) {
                    hashed = row.vertices;
                    hash = HashUvs(v, at, hashed);
                }
                if (hash != row.all) continue;
                placed.clear();
                for (uint32_t i : row.index) {
                    const float* p = At(v.position, v.stride, at + i);
                    placed.push_back({ p[0], p[1], p[2] });
                }
                Part part;
                double size = 0.0;
                const double error = Fit(row.position, placed, part, size);
                // Baked positions are 16-bit floats: up to half a unit off, some 500 units from the mesh's middle.
                if (error < 0.0 || error > 0.6 + 0.004 * size) continue;
                // Of shapes with the same picture layout the best fit wins, and the longer one over its own beginning.
                if (best.vertexCount == 0 || row.vertices > best.vertexCount ||
                    (row.vertices == best.vertexCount && error < bestError - 0.05)) {
                    part.name = row.name;
                    part.firstVertex = (uint32_t)at;
                    part.vertexCount = row.vertices;
                    best = std::move(part);
                    bestError = error;
                }
            }
        }
        if (best.vertexCount == 0) {
            ++at;
            continue;
        }
        at += best.vertexCount;
        found.push_back(std::move(best));
    }
    return found;
}

void Unplace(const Part& part, float position[3], float normal[3]) {
    const float* R = part.turn;
    const float p[3] = { position[0] - part.shift[0], position[1] - part.shift[1], position[2] - part.shift[2] };
    const float n[3] = { normal[0], normal[1], normal[2] };
    for (int k = 0; k < 3; ++k) {
        position[k] = (R[k] * p[0] + R[3 + k] * p[1] + R[6 + k] * p[2]) / part.scale;
        normal[k] = R[k] * n[0] + R[3 + k] * n[1] + R[6 + k] * n[2];
    }
}

}  // namespace PlacedShapes
