// Palette rows per part of a mesh (src/palette_row_groups.h).

#include "palette_row_groups.h"

#include <cstdio>
#include <vector>

namespace {
using namespace PaletteRowGroups;
int g_checks = 0, g_failed = 0;

void Check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) { ++g_failed; std::printf("FAILED: %s\n", what); }
}

// A palette that runs evenly from black to white.
float Even(uint8_t a, uint8_t b) { return std::fabs((float)a - (float)b) / 255.0f; }
// A palette of ten bands, as the painted wood palettes are.
float Bands(uint8_t a, uint8_t b) { return a / 26 == b / 26 ? 0.0f : 0.3f; }

struct Point { float p[3]; };
}  // namespace

int main() {
    Check(MiddleRow(1, 2, 3) == 2 && MiddleRow(3, 1, 2) == 2 && MiddleRow(2, 3, 1) == 2 && MiddleRow(3, 2, 1) == 2, "middle corner");
    Check(MiddleRow(229, 255, 229) == 229 && MiddleRow(255, 255, 0) == 255, "two corners that agree win");

    {   // Merged parts bring their row as a factor. Triangles 0-1 belong to part 0, 2-3 to part 1; triangle 1 is a filler.
        const uint32_t ix[] = { 0, 1, 2,  0, 0, 5,  3, 4, 5,  4, 5, 6 };
        const float factor[] = { 0.9f, 1.0f };
        const auto part = [](size_t t) { return t / 2; };
        const auto of = [&](size_t r) { return factor[r]; };
        std::vector<uint8_t> rows;
        const uint8_t most = ScaleRows(ix, 12, 8, 255, rows, part, of);
        Check(most == 255 && rows.size() == 8 && rows[0] == 230 && rows[2] == 230 && rows[5] == 255 && rows[7] == 255, "a row per part");
        rows.clear();
        Check(ScaleRows(ix, 6, 3, 255, rows, part, of) == 230 && rows.empty(), "one part, one row");
        rows = { 255, 128, 255 };
        Check(ScaleRows(ix, 3, 3, 255, rows, part, of) == 230 && rows[1] == 115, "painted rows inside a part");
        rows.clear();
        Check(ScaleRows(ix, 6, 3, 200, rows, part, [](size_t) { return -5.0f; }) == 200 && rows.empty(), "no factor: unchanged");
    }

    {   // The black trim beside white wood: two rows, two groups, the base stays group 0.
        double w[256] = {};
        w[255] = 10.0; w[229] = 4.0;
        const Groups g = Build(w, 255, Bands);
        Check(g.count == 2 && g.row[0] == 255 && g.row[1] == 229, "two rows");
        Check(g.groupOf[255] == 0 && g.groupOf[229] == 1, "two rows, each in its group");
    }
    {   // 251..255 are one row in practice.
        double w[256] = {};
        for (int b = 251; b < 256; ++b) w[b] = 1.0;
        Check(Build(w, 255, Even).count == 1, "neighbouring bytes are one row");
    }
    {   // One row, and no triangles at all.
        double w[256] = {};
        Check(Build(w, 90, Even).count == 1 && Build(w, 90, Even).row[0] == 90, "empty mesh");
        w[90] = 5.0;
        Check(Build(w, 90, Even).count == 1, "one row");
        w[90] = 0.0; w[200] = 5.0;
        const Groups g = Build(w, 90, Even);
        Check(g.count == 2 && g.groupOf[200] == 1, "a base row that no triangle has");
    }
    {   // A smooth run: at most six groups, and each row goes to the nearest of them.
        double w[256];
        for (double& x : w) x = 1.0;
        const Groups g = Build(w, 128, Even);
        Check(g.count == kMaxGroups, "upper limit of groups");
        bool nearest = true;
        float worst = 0.0f;
        for (int b = 0; b < 256; ++b) {
            const float own = Even((uint8_t)b, g.row[g.groupOf[b]]);
            for (int i = 0; i < g.count; ++i) nearest = nearest && own <= Even((uint8_t)b, g.row[i]) + 1e-6f;
            worst = (std::max)(worst, own);
        }
        Check(nearest, "every row in the nearest group");
        Check(worst < 0.3f, "the groups cover the run");
        Check(Build(w, 128, Even, kTolerance, 1).count == 1, "a limit of one group");
    }
    {   // A speck of another row joins the nearest group; a small but visible part does not.
        double w[256] = {};
        w[255] = 1000.0; w[100] = 200.0; w[60] = 1.0;
        const Groups g = Build(w, 255, Even);
        Check(g.count == 2 && g.row[1] == 100 && g.groupOf[60] == 1, "a speck joins the nearest group");
        w[60] = 5.0;
        Check(Build(w, 255, Even).count == 3, "a small part has its own group");
    }

    // Two squares side by side, rows 0 and 255, a filler triangle and an index past the end.
    const std::vector<Point> at = { { { 0, 0, 0 } }, { { 1, 0, 0 } }, { { 1, 1, 0 } }, { { 0, 1, 0 } },
                                    { { 2, 0, 0 } }, { { 4, 0, 0 } }, { { 4, 2, 0 } }, { { 2, 2, 0 } } };
    const std::vector<uint8_t> rows = { 0, 0, 0, 0, 255, 255, 255, 255 };
    const std::vector<uint32_t> tris = { 0, 1, 2,  4, 5, 6,  3, 3, 3,  0, 2, 3,  4, 6, 7,  0, 1, 99 };
    double area[256];
    uint32_t number[256];
    Weigh(tris.data(), tris.size(), rows.data(), rows.size(), [&](uint32_t i) { return at[i].p; }, area, number);
    Check(area[0] == 2.0 && area[255] == 8.0, "area per row");
    Check(number[0] == 2 && number[255] == 2, "triangles per row, fillers left out");

    const Groups g = Build(area, 255, Even);
    Check(g.count == 2, "groups of the two squares");
    {
        const Piece p = PieceOf(tris.data(), tris.size(), rows.data(), rows.size(), g, true);
        Check(p.groups.size() == 2 && p.groups[0] == 0 && p.partOf.size() == 6, "both squares: base first");
        Check(p.partOf[0] == 1 && p.partOf[1] == 0 && p.partOf[3] == 1 && p.partOf[4] == 0 && p.partOf[5] == 0, "part of each triangle");
        std::vector<uint32_t> from, idx;
        size_t kept = 0;
        for (uint8_t part = 0; part < 2; ++part) {
            TakePart(tris.data(), tris.size(), p.partOf, part, rows.size(), from, idx);
            kept += idx.size() / 3;
            bool same = true;
            for (uint32_t i : idx) same = same && i < from.size();
            Check(same, "indices of a part stay inside its vertices");
            if (part == 0) {
                Check(from.size() == 4 && idx.size() == 6, "a part has only its own vertices");
                Check(from[idx[0]] == 4 && from[idx[1]] == 5 && from[idx[2]] == 6, "corner order stays");
            }
        }
        Check(kept == 5, "no triangle is dropped but the one with a broken index");
    }
    {   // A piece that is only the other square takes that row whole.
        const std::vector<uint32_t> one = { 0, 1, 2, 0, 2, 3 };
        const Piece p = PieceOf(one.data(), one.size(), rows.data(), rows.size(), g, true);
        Check(p.groups.size() == 1 && p.groups[0] == 1 && p.partOf.empty(), "a piece of one row is not split");
    }
    {   // The larger share is the piece's own material when the base need not stay.
        const std::vector<uint32_t> more = { 0, 1, 2, 0, 2, 3, 4, 5, 6 };
        Check(PieceOf(more.data(), more.size(), rows.data(), rows.size(), g, false).groups[0] == 1, "largest group first");
        Check(PieceOf(more.data(), more.size(), rows.data(), rows.size(), g, true).groups[0] == 0, "base group kept");
        Check(PieceOf(nullptr, 0, rows.data(), rows.size(), g, false).groups.size() == 1, "a piece without triangles");
    }
    {   // The look of two rows.
        RowLook a = {}, b = {};
        for (int i = 0; i < kSamples; ++i) { b.value[i][0] = 0.3f; b.value[i][3] = 0.8f; }
        Check(std::fabs(Difference(a, b, false) - 0.1f) < 1e-5f, "colour difference");
        Check(std::fabs(Difference(a, b, true) - 0.2f) < 1e-5f, "gloss counts a quarter");
    }

    std::printf("palette_row_groups: %d checks, %d failed: %s\n", g_checks, g_failed, g_failed ? "FAIL" : "PASS");
    return g_failed ? 1 : 0;
}
