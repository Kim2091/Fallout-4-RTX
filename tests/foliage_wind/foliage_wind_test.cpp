// [Foliage] WindAnimation / WindGrass: the plugin's side of
// remixapi_InstanceInfoWindEXT (src/foliage_wind_math.h).
//   1. Struct layout: revision 1 body 64 bytes, revision 2 body 104 (the
//      static_asserts in the header, repeated here as checks with numbers).
//   2. Trees: the struct the plugin fills, run through the runtime's formula
//      (remix_c.h, REMIXAPI_WIND_MODEL_FO4_TREE), lands where the game's
//      shader puts the vertex (tools/foliage_wind/wind_ref.py vectors), in
//      the plugin's output space (x/y swap, unit scale, render origin).
//   3. Grass: the weight fit on a synthetic two-row card is 0 at the base and
//      has the right gradient; meshes without colour or with alpha 0 get no
//      wind; the fitted weights through the runtime's shear (PLAN-20261215
//      section 4.1) match the game's grass shader per vertex.
#include "foliage_wind_math.h"

#include <cmath>
#include <cstdio>
#include <cstring>

#include "wind_vectors.inc"

using namespace FoliageWind;

static int g_fail = 0;
static int g_checks = 0;

static void Check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) {
        std::printf("FAIL %s\n", what);
        ++g_fail;
    }
}

static const double kPi = 3.14159265358979323846;

// Game object-to-world (column form, rows of 3x4) -> output (render) space:
// P (swap rows 0 and 1) times s, minus the render origin.
static void ToRender(const double G[3][4], double s, const double origin[3], double out[3][4]) {
    for (int r = 0; r < 3; ++r) {
        const int src = r == 0 ? 1 : (r == 1 ? 0 : 2);
        for (int c = 0; c < 4; ++c) out[r][c] = G[src][c] * s;
        out[r][3] -= origin[r];
    }
}

static void Inverse3(const double M[3][4], double inv[3][3]) {
    const double a = M[0][0], b = M[0][1], c = M[0][2], d = M[1][0], e = M[1][1], f = M[1][2], g = M[2][0],
                 h = M[2][1], i = M[2][2];
    const double det = a * (e * i - f * h) - b * (d * i - f * g) + c * (d * h - e * g);
    inv[0][0] = (e * i - f * h) / det; inv[0][1] = (c * h - b * i) / det; inv[0][2] = (b * f - c * e) / det;
    inv[1][0] = (f * g - d * i) / det; inv[1][1] = (a * i - c * g) / det; inv[1][2] = (c * d - a * f) / det;
    inv[2][0] = (d * h - e * g) / det; inv[2][1] = (b * g - a * h) / det; inv[2][2] = (a * e - b * d) / det;
}

// The runtime's tree model (remix_c.h comment of remixapi_InstanceInfoWindEXT),
// in double. M: render object-to-world. Returns the moved mesh-space position.
static void RuntimeTree(const remixapi_InstanceInfoWindEXT& w, const double M[3][4], const float p[3],
                        const float n[3], float weight, double out[3]) {
    double nn[3] = { n[0], n[1], n[2] };
    const double nl = std::sqrt(nn[0] * nn[0] + nn[1] * nn[1] + nn[2] * nn[2]);
    for (double& v : nn) v /= nl;
    const double a = w.amplitude, ww = weight;
    const double L = (std::sin((double)w.leafPhase + (nn[0] + nn[1] + nn[2]) * 3.0) * w.ampHalf + w.ampMin) *
                     w.leafScale * ww * a;
    const double q[3] = { p[0] + nn[0] * L, p[1] + nn[1] * L, p[2] + nn[2] * L };
    double d[3];
    for (int r = 0; r < 3; ++r) d[r] = M[r][0] * q[0] + M[r][1] * q[1] + M[r][2] * q[2];
    const double h = (d[0] + d[1] + d[2]) * w.invHeight;
    const double sv = std::sin((double)w.bendPhase - 1.5 * h);
    const double B = h * ((std::sin(kPi * sv) * 0.3 + std::sin(2.0 * kPi * sv) + 2.0) * w.ampHalf + w.ampMin) /
                     3.0 * ww * a;
    const double len = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
    double dd[3];
    for (int r = 0; r < 3; ++r) dd[r] = d[r] + w.direction[r] * B;
    const double dl = std::sqrt(dd[0] * dd[0] + dd[1] * dd[1] + dd[2] * dd[2]);
    for (double& v : dd) v = v / dl * len;
    double inv[3][3];
    Inverse3(M, inv);
    for (int r = 0; r < 3; ++r) out[r] = inv[r][0] * dd[0] + inv[r][1] * dd[1] + inv[r][2] * dd[2];
}

static void TestLayout() {
    std::printf("struct: header %zu, revision 1 body %u, revision 2 body %u, sizeof %zu\n",
                offsetof(remixapi_InstanceInfoWindEXT, bodySize), kBodySizeRev1, kBodySizeRev2,
                sizeof(remixapi_InstanceInfoWindEXT));
    Check(offsetof(remixapi_InstanceInfoWindEXT, bodySize) == 16, "bodySize at 16");
    Check(FO4_WIND_BODY_OFFSET(direction) == 44, "direction at body 44");
    Check(FO4_WIND_BODY_OFFSET(reserved) + 8 == 64, "revision 1 body 64");
    Check(FO4_WIND_BODY_OFFSET(time) == 64, "time at body 64");
    Check(FO4_WIND_BODY_OFFSET(weight) == 76, "weight at body 76");
    Check(FO4_WIND_BODY_OFFSET(reserved2) + 4 == 104, "revision 2 body 104");
    Check(sizeof(remixapi_InstanceInfoWindEXT) >= 120, "struct holds revision 2");
    Check(kStructType == 0x4E56100Bu, "struct id 0x4E56100B");
    GameWind g;
    const float tree[4] = { 1000.0f, 0.0f, 1.0f, 0.5f };
    const remixapi_InstanceInfoWindEXT t = MakeTreeWind(g, tree, 0.0, 1.0f, 1.0f);
    Check((uint32_t)t.sType == 0x4E56100Bu && t.bodySize == 64 && t.revision == 1 && t.model == 1 && t.flags == 0 &&
              t.pNext == nullptr,
          "tree struct header: id, body 64, revision 1, model FO4_TREE, flags 0");
    const float wgt[4] = { 0.0f, 0.0f, 0.0f, 0.01f };
    const remixapi_InstanceInfoWindEXT gr = MakeGrassWind(g, wgt, 0.0, 1.0f, 1.0f);
    Check((uint32_t)gr.sType == 0x4E56100Bu && gr.bodySize == 104 && gr.revision == 2 && gr.model == 2 &&
              gr.flags == 0 && gr.amplitude == 1.0f,
          "grass struct header: id, body 104, revision 2, model FO4_GRASS, flags 0, amplitude 1");
}

static void TestTrees() {
    const double scales[2] = { 1.0, 1.428571 };
    const double origin[3] = { 4096.0 * 7, -4096.0 * 3, 4096.0 };
    double worst = 0.0, worstMoved = 0.0;
    int n = 0;
    for (double s : scales) {
        for (const TreeCase& c : kTreeCases) {
            double G[3][4];
            for (int r = 0; r < 3; ++r)
                for (int k = 0; k < 4; ++k) G[r][k] = c.world[r][k];
            double M[3][4];
            ToRender(G, s, origin, M);
            GameWind g;
            g.angle = kWind[0];
            g.time = kWind[3];
            g.timePrev = kWind[2];
            g.ampMin = kWindParams[0];
            g.ampMax = kWindParams[1];
            g.speed = kWindParams[2];
            // What OnFrame sends: the plugin's Remix-space translation sum
            // (the swap keeps the sum) is the game's.
            const double originSum = G[0][3] + G[1][3] + G[2][3];
            const remixapi_InstanceInfoWindEXT w = MakeTreeWind(g, c.tree, originSum, (float)s, 1.0f);
            double got[3];
            RuntimeTree(w, M, c.pos, c.n, c.w, got);
            // Expected: the game's world position back in mesh space.
            double inv[3][3];
            Inverse3(G, inv);
            double rel[3] = { c.out[0] - G[0][3], c.out[1] - G[1][3], c.out[2] - G[2][3] };
            double want[3];
            for (int r = 0; r < 3; ++r) want[r] = inv[r][0] * rel[0] + inv[r][1] * rel[1] + inv[r][2] * rel[2];
            double err = 0.0, moved = 0.0;
            for (int r = 0; r < 3; ++r) {
                err = std::fmax(err, std::fabs(got[r] - want[r]));
                moved = std::fmax(moved, std::fabs(want[r] - c.pos[r]));
            }
            worst = std::fmax(worst, err);
            worstMoved = std::fmax(worstMoved, moved);
            ++n;
        }
    }
    std::printf("trees: %d cases (scale 1 and 1.428571, render origin set): largest error %.6f units, "
                "largest game offset %.3f units\n", n, worst, worstMoved);
    Check(worstMoved > 1.0, "the vectors move vertices (not a rest-pose test)");
    Check(worst < 0.01, "tree struct through the runtime formula matches the game shader (< 0.01 units)");

    // Amplitude 0 is the rest pose.
    {
        double G[3][4] = { { 1, 0, 0, 100 }, { 0, 1, 0, 200 }, { 0, 0, 1, 0 } }, M[3][4];
        const double o[3] = { 0, 0, 0 };
        ToRender(G, 1.0, o, M);
        GameWind g;
        g.angle = 0.3f; g.time = 5.0; g.ampMin = 100.0f; g.ampMax = 200.0f; g.speed = 1.0f;
        const float tree[4] = { 1000.0f, 0.0f, 1.0f, 0.5f };
        const remixapi_InstanceInfoWindEXT w = MakeTreeWind(g, tree, 300.0, 1.0f, 0.0f);
        const float p[3] = { 10.0f, 20.0f, 500.0f }, nrm[3] = { 0.0f, 0.0f, 1.0f };
        double got[3];
        RuntimeTree(w, M, p, nrm, 1.0f, got);
        Check(std::fabs(got[0] - p[0]) < 1e-4 && std::fabs(got[1] - p[1]) < 1e-4 && std::fabs(got[2] - p[2]) < 1e-4,
              "tree amplitude 0 is the rest pose");
    }
    // No fade node (TreeParams.x = FLT_MAX): no bend.
    {
        GameWind g;
        g.ampMin = 100.0f; g.ampMax = 200.0f;
        const float tree[4] = { 3.402823466e+38f, 0.0f, 0.0f, 1.0f };
        const remixapi_InstanceInfoWindEXT w = MakeTreeWind(g, tree, 0.0, 1.428571f, 1.0f);
        Check(std::isfinite(w.invHeight) && w.invHeight >= 0.0f && w.invHeight < 1e-30f,
              "no height scale: invHeight 0 (no bend)");
    }
    // Leaf flutter fade by distance.
    Check(LeafAmplitudeAt(2.0f, 100.0f, 500.0f, 1500.0f) == 2.0f, "leaf amplitude full before fadeStart");
    Check(std::fabs(LeafAmplitudeAt(2.0f, 1000.0f, 500.0f, 1500.0f) - 1.0f) < 1e-6f, "leaf amplitude half way");
    Check(LeafAmplitudeAt(2.0f, 2000.0f, 500.0f, 1500.0f) == 0.0f, "leaf amplitude 0 after fadeEnd");
    // The game's maxss/minss order (0x142206E3A): a negative amplitude passes
    // unfaded at every distance.
    Check(LeafAmplitudeAt(-7.3f, 100.0f, 500.0f, 1500.0f) == -7.3f, "negative leaf amplitude passes (near)");
    Check(LeafAmplitudeAt(-7.3f, 2000.0f, 500.0f, 1500.0f) == -7.3f, "negative leaf amplitude passes (far)");
    double worstZ = 0.0;
    for (const LeafAmpCase& c : kLeafAmpCases)
        worstZ = std::fmax(worstZ, std::fabs(LeafAmplitudeAt(c.gust * c.raw, c.dist, c.fadeStart, c.fadeEnd) - c.z));
    Check(worstZ < 1e-5, "TreeParams.z (gust x leaf amplitude, faded) matches wind_ref");
}

// The leaf gust: wind_ref.leaf_gust replays the leaf manager's instructions
// (0x1406F55A2..0x1406F56B6, including the splat shuffle), so this pins
// FoliageWind::LeafGustScale to the disassembly.
static void TestGust() {
    double worst = 0.0, peak = 0.0;
    for (const GustCase& c : kGustCases) {
        worst = std::fmax(worst, std::fabs((double)LeafGustScale(c.timer) - c.gust));
        peak = std::fmax(peak, std::fabs(c.gust));
    }
    std::printf("gust: %zu cases, largest error %.8f, largest |gust| %.4f\n", sizeof(kGustCases) / sizeof(kGustCases[0]),
                worst, peak);
    Check(peak > 0.5, "the gust vectors are not all near 0");
    Check(worst < 1e-5, "LeafGustScale matches the game's leaf manager (wind_ref.leaf_gust)");
    // Range and period: +-0.735, fundamental 1 / (2 x 0.03) s = 66.67 s.
    double lo = 0.0, hi = 0.0;
    for (int i = 0; i < 20000; ++i) {
        const double g = LeafGustScale(i * 0.01);
        lo = std::fmin(lo, g);
        hi = std::fmax(hi, g);
    }
    Check(hi > 0.73 && hi < 0.74 && lo < -0.73 && lo > -0.74, "gust swings about +-0.735");
    Check(std::fabs(LeafGustScale(5.0) - LeafGustScale(5.0 + 200.0 / 3.0)) < 1e-4, "gust period 66.67 s");
}

struct CardVertex {
    float p[3];
    uint8_t a;
};

static GrassFit FitCard(const CardVertex* v, size_t n, const uint32_t* idx, size_t ni, bool color) {
    return FitGrassWeights(color, n, idx, ni, [&](size_t i, float p[3]) { std::memcpy(p, v[i].p, sizeof(float) * 3); },
                           [&](size_t i) { return (uint32_t)v[i].a; });
}

static void TestGrassFit() {
    CardVertex card[4];
    for (int i = 0; i < 4; ++i) {
        for (int k = 0; k < 3; ++k) card[i].p[k] = kCard[i][k];
        card[i].a = (uint8_t)kCard[i][3];
    }
    const uint32_t idx[6] = { 0, 1, 2, 2, 1, 3 };
    const GrassFit fit = FitCard(card, 4, idx, 6, true);
    const double tip = (kTipAlpha / 255.0) * (kTipAlpha / 255.0) * 0.5;
    const double gz = tip / 32.0;
    std::printf("grass fit (two-row card, tip alpha %.0f): weight = (%.6f, %.6f, %.6f, %.6f), want (0, 0, 0, %.6f); "
                "rms %.2e\n", kTipAlpha, fit.weight[0], fit.weight[1], fit.weight[2], fit.weight[3], gz, fit.rms);
    Check(fit.wind, "two-row card has wind");
    for (int i = 0; i < 2; ++i) {
        const double w = fit.weight[0] + fit.weight[1] * card[i].p[0] + fit.weight[2] * card[i].p[1] +
                         fit.weight[3] * card[i].p[2];
        Check(std::fabs(w) < 1e-6, "weight 0 at the base row");
    }
    Check(std::fabs(fit.weight[3] - gz) < 1e-6 && std::fabs(fit.weight[1]) < 1e-7 && std::fabs(fit.weight[2]) < 1e-7,
          "gradient along z = tip weight / height, none across");
    Check(fit.rms < 1e-6f, "an affine card fits exactly");

    // A flat card (every y = 0): the y gradient is not determined; the ridge
    // keeps it 0 and the fit is still exact.
    CardVertex flat[4] = { { { -5, 0, 0 }, 0 }, { { 5, 0, 0 }, 0 }, { { -5, 0, 20 }, 255 }, { { 5, 0, 20 }, 255 } };
    const GrassFit ff = FitCard(flat, 4, idx, 6, true);
    Check(ff.wind && std::fabs(ff.weight[2]) < 1e-7 && std::fabs(ff.weight[3] - 0.5 / 20.0) < 1e-6 &&
              std::fabs(ff.weight[0]) < 1e-6,
          "flat card: base 0, gradient 0.5/20 along z, 0 across the plane");

    // Unused vertices do not count (fit.py's used_vertices).
    CardVertex extra[5] = { card[0], card[1], card[2], card[3], { { 0, 0, 100 }, 0 } };
    const GrassFit fe = FitCard(extra, 5, idx, 6, true);
    Check(fe.wind && std::fabs(fe.weight[3] - gz) < 1e-6, "a vertex no triangle uses is ignored");

    // No wind: no colour stream, every alpha 0, no vertices.
    Check(!FitCard(card, 4, idx, 6, false).wind, "no colour stream: no wind");
    CardVertex zero[4] = { card[0], card[1], card[2], card[3] };
    for (CardVertex& v : zero) v.a = 0;
    Check(!FitCard(zero, 4, idx, 6, true).wind, "every alpha 0: no wind");
    Check(!FitCard(card, 0, nullptr, 0, true).wind, "no vertices: no wind");
}

// The runtime's grass shear (PLAN-20261215 section 4.1) on one placement, in
// double. M: the placement's render object-to-world. Returns render position.
static void RuntimeGrass(const remixapi_InstanceInfoWindEXT& w, const double M[3][4], const double origin[3],
                         const float p[3], bool prev, double out[3]) {
    const double gameSum = (M[0][3] + M[1][3] + origin[0] + origin[1]) * w.gameScale;
    const double localSum128 = gameSum / 128.0 - w.phaseOffset;
    const double ph = ((prev ? w.timePrev : w.time) - localSum128) * w.speed;
    const double sn = std::sin(ph), cs = std::cos(ph);
    const double f = (std::sin(sn * kPi) + std::sin(sn * 2.0 * kPi)) * 0.3 + std::cos(cs * kPi) * 0.2 + 1.0;
    const double amp = f * w.ampHalf + w.ampMin;
    const double weight = w.weight[0] + w.weight[1] * p[0] + w.weight[2] * p[1] + w.weight[3] * p[2];
    for (int r = 0; r < 3; ++r) {
        out[r] = M[r][0] * p[0] + M[r][1] * p[1] + M[r][2] * p[2] + M[r][3] + w.direction[r] * amp * weight;
    }
}

static void TestGrassShear() {
    CardVertex card[4];
    for (int i = 0; i < 4; ++i) {
        for (int k = 0; k < 3; ++k) card[i].p[k] = kCard[i][k];
        card[i].a = (uint8_t)kCard[i][3];
    }
    const uint32_t idx[6] = { 0, 1, 2, 2, 1, 3 };
    const GrassFit fit = FitCard(card, 4, idx, 6, true);
    const double scales[2] = { 1.0, 1.428571 };
    const double origin[3] = { -4096.0 * 5, 4096.0 * 9, -4096.0 };
    double worst = 0.0, worstBase = 0.0, worstMoved = 0.0;
    int n = 0;
    for (double s : scales) {
        GameWind g;
        g.angle = kGrassWind[0];
        g.time = kGrassWind[3];
        g.timePrev = kGrassWind[2];
        g.ampMin = kGrassWindParams[0];
        g.ampMax = kGrassWindParams[1];
        g.speed = kGrassWindParams[2];
        const double blockSum = (double)kBlock[0][3] + (double)kBlock[1][3];
        const remixapi_InstanceInfoWindEXT w = MakeGrassWind(g, fit.weight, blockSum, (float)s, 1.0f);
        for (const GrassCase& c : kGrassCases) {
            // The placement's game object-to-world: block (identity rotation)
            // times the record (rotation about z, translation).
            const double cy = std::cos((double)c.yaw), sy = std::sin((double)c.yaw);
            double G[3][4] = { { cy, -sy, 0, (double)kBlock[0][3] + c.instPos[0] },
                               { sy, cy, 0, (double)kBlock[1][3] + c.instPos[1] },
                               { 0, 0, 1, (double)kBlock[2][3] + c.instPos[2] } };
            double M[3][4];
            ToRender(G, s, origin, M);
            double r[3];
            RuntimeGrass(w, M, origin, card[c.vertex].p, c.prev, r);
            // Render -> game: Remix = (render + origin) / s, game = swap.
            const double remix[3] = { (r[0] + origin[0]) / s, (r[1] + origin[1]) / s, (r[2] + origin[2]) / s };
            const double got[3] = { remix[1], remix[0], remix[2] };
            double rest[3];
            for (int k = 0; k < 3; ++k)
                rest[k] = G[k][0] * card[c.vertex].p[0] + G[k][1] * card[c.vertex].p[1] + G[k][2] * card[c.vertex].p[2] + G[k][3];
            double err = 0.0, moved = 0.0;
            for (int k = 0; k < 3; ++k) {
                err = std::fmax(err, std::fabs(got[k] - c.out[k]));
                moved = std::fmax(moved, std::fabs(c.out[k] - rest[k]));
            }
            worst = std::fmax(worst, err);
            worstMoved = std::fmax(worstMoved, moved);
            if (c.vertex < 2) worstBase = std::fmax(worstBase, moved);
            ++n;
        }
    }
    std::printf("grass: %d vertex cases (current and previous time, scale 1 and 1.428571): largest error %.6f units, "
                "largest game offset %.3f, base row offset %.6f\n", n, worst, worstMoved, worstBase);
    Check(worstMoved > 1.0, "the grass vectors move the tips");
    Check(worstBase < 1e-6, "the game keeps the base row still");
    Check(worst < 1e-3, "fit + shear + phase offset match the game's grass shader (< 0.001 units)");
}

int main() {
    TestLayout();
    TestTrees();
    TestGust();
    TestGrassFit();
    TestGrassShear();
    std::printf("%d checks, %d failed\n", g_checks, g_fail);
    std::printf(g_fail ? "FAILED\n" : "PASS\n");
    return g_fail ? 1 : 0;
}
