// Standalone test of src/fixture_lights.h and the generated table: the street
// lamp's confirmed disk, the string of bulbs, the reference bulb, turned and
// scaled fixtures, the model checks and the table's invariants.
// Built by build_test.bat; not part of the plugin.

#include "fixture_lights.h"

#include <cstdio>
#include <iterator>
#include <set>

namespace FixtureLights {
namespace {
#include "fixture_lights_data.inc"
}  // namespace
}  // namespace FixtureLights

namespace {

using namespace FixtureLights;

int g_failures = 0;

void ExpectClose(const char* what, float got, float want, float eps) {
    if (std::fabs(got - want) <= eps) return;
    std::printf("FAIL %s: got %.5f, want %.5f\n", what, got, want);
    ++g_failures;
}

void Check(const char* what, bool ok) {
    if (ok) return;
    std::printf("FAIL %s\n", what);
    ++g_failures;
}

// The attached row with this check shape, or null.
const Attached* RowWithShape(const char* shape) {
    for (const Attached& row : kAttached) {
        for (uint32_t i = 0; i < row.shapeCount; ++i) {
            if (std::strcmp(kCheckShapes[row.firstShape + i].name, shape) == 0) return &row;
        }
    }
    return nullptr;
}

// origin is the fixture's, in game space.
Part PartOf(const Attached& row, const Frame& frame, const float origin[3]) {
    Part part;
    part.emitters = kEmitters + row.firstEmitter;
    part.count = row.emitterCount;
    part.levels = row.levels;
    part.origin[0] = origin[1];
    part.origin[1] = origin[0];
    part.origin[2] = origin[2];
    part.frame = frame;
    return part;
}

void CheckAxes(const char* what, const Derived& d) {
    ExpectClose(what, Dot(d.xAxis, d.yAxis), 0.0f, 1e-3f);
    ExpectClose(what, Dot(d.xAxis, d.axis), 0.0f, 1e-3f);
    ExpectClose(what, Dot(d.yAxis, d.axis), 0.0f, 1e-3f);
    const float* x = d.xAxis;
    const float* y = d.yAxis;
    const float cross[3] = { x[1] * y[2] - x[2] * y[1],
                             x[2] * y[0] - x[0] * y[2],
                             x[0] * y[1] - x[1] * y[0] };
    ExpectClose(what, Dot(cross, d.axis), 1.0f, 2e-3f);
}

// rot holds the world images of local X, Y and Z, as NiAVObject does.
void TestLamp(const float rot[3][3], float scale) {
    const Attached* row = RowWithShape("LightOn002:1");
    Check("lamp row", row != nullptr);
    if (!row) return;
    Check("lamp anchor", std::strcmp(row->anchor, "p-attachlight") == 0 && !row->spot);
    Check("lamp emitters", row->emitterCount == 1 && kEmitters[row->firstEmitter].shape == Shape::Disk);

    constexpr float kLightHeight = 212.71f, kDiskHeight = 300.0f, kDiskRadius = 25.0f;
    const float ref[3] = { -78492.0f, 90717.0f, 7822.0f };
    float game[3], want[3];
    for (int k = 0; k < 3; ++k) {
        game[k] = ref[k] + rot[2][k] * kLightHeight * scale;
        want[k] = ref[k] + rot[2][k] * kDiskHeight * scale;
    }

    Frame frame = {};
    Check("frame", FrameFromWorld(rot[0], rot[2], scale, &frame));
    float atLight[3];
    ToLocal(frame, ref, game, atLight);
    Check("lamp light in place", Within(atLight, row->light, 0.05f));
    const Part part = PartOf(*row, frame, ref);
    const Derived d = Derive(part.emitters[0], part, 24.0f);

    ExpectClose("center x", d.center[0], want[1], 0.05f);
    ExpectClose("center y", d.center[1], want[0], 0.05f);
    ExpectClose("center z", d.center[2], want[2], 0.05f);
    ExpectClose("radius", d.size[0], kDiskRadius * scale, 1e-3f);

    for (int k = 0; k < 3; ++k) {
        const int gameAxis = k == 0 ? 1 : k == 1 ? 0 : 2;
        ExpectClose("x axis", d.xAxis[k], rot[0][gameAxis], 1e-3f);
        ExpectClose("y axis", d.yAxis[k], rot[1][gameAxis], 1e-3f);
        ExpectClose("down", d.axis[k], -rot[2][gameAxis], 1e-3f);
    }
    CheckAxes("lamp axes", d);

    // Irradiance straight below, without the shared pi.
    const float h = kLightHeight * scale;
    const float dist = kDiskHeight * scale;
    const float sphereE = 24.0f * 24.0f / (h * h);
    const float diskE = d.radianceScale * d.size[0] * d.size[0] / (dist * dist + d.size[0] * d.size[0]);
    ExpectClose("irradiance", diskE / sphereE, 1.0f, 2e-4f);
    if (scale == 1.0f) ExpectClose("radiance scale", d.radianceScale, 1.8459f, 1e-3f);
}

void TestString(const float rot[3][3], float scale) {
    const Attached* row = RowWithShape("WorkshopStringofLightbulbs01:3");
    Check("string row", row != nullptr);
    if (!row) return;
    Check("string anchor", std::strcmp(row->anchor, "workshopstringoflightbulbs01") == 0);
    Check("string has four bulbs", row->emitterCount == 4);

    const float ref[3] = { -77560.0f, 84471.0f, 7628.0f };
    Frame frame = {};
    Check("string frame", FrameFromWorld(rot[0], rot[2], scale, &frame));
    Placement placement;
    placement.attached = PartOf(*row, frame, ref);
    Check("string count", placement.Count() == 4);

    float flux = 0.0f;
    for (uint32_t i = 0; i < 4; ++i) {
        const Part* part = nullptr;
        const Emitter* e = placement.Get(i, &part);
        Check("bulb", e && e->shape == Shape::Sphere && part == &placement.attached);
        if (!e) return;
        const Derived d = Derive(*e, *part, 24.0f);
        // The bulbs hang under the wire, 10 to 26 below the game's light.
        const float game[3] = { d.center[1], d.center[0], d.center[2] };
        float local[3];
        ToLocal(frame, ref, game, local);
        Check("bulb on the string", std::fabs(local[0]) < 4.5f && local[1] > -52.0f && local[1] < 39.0f &&
                                        local[2] < -10.0f && local[2] > -26.5f);
        Check("bulb size", d.size[0] > 2.0f * scale && d.size[0] < 6.5f * scale);
        flux += d.radianceScale * d.size[0] * d.size[0];
    }
    ExpectClose("flux conserved", flux / (24.0f * 24.0f), 1.0f, 1e-3f);

    std::set<uint64_t> hashes;
    for (uint32_t i = 0; i < 4; ++i) hashes.insert(EmitterHash(0x396BFEE00F313384ull, i));
    Check("distinct hashes", hashes.size() == 4);
    Check("first keeps the hash", EmitterHash(0x396BFEE00F313384ull, 0) == 0x396BFEE00F313384ull);
    Check("stable hash", EmitterHash(5, 2) == EmitterHash(5, 2));
    const Part* none = nullptr;
    Check("past the end", placement.Get(4, &none) == nullptr);
}

void TestRadiusMultiplier(const Frame& frame) {
    // The sphere's radiance falls with its radius squared, so the emitter's does not change.
    const Attached* row = RowWithShape("LightOn002:1");
    if (!row) return;
    const float origin[3] = { 2.0f, 1.0f, 3.0f };
    const Part part = PartOf(*row, frame, origin);
    const Derived a = Derive(part.emitters[0], part, 24.0f);
    const Derived b = Derive(part.emitters[0], part, 48.0f);
    ExpectClose("radius multiplier", a.radianceScale / (24.0f * 24.0f) / (b.radianceScale / (48.0f * 48.0f)),
                1.0f, 1e-5f);
    ExpectClose("radius multiplier size", a.size[0], b.size[0], 0.0f);
}

void TestAngles() {
    const float rot[3] = { 0.3f, -0.5f, 1.2f };
    // The images of local X, Y and Z, from the generator's euler_matrix.
    const float want[3][3] = { { 0.31799885f, -0.94174977f, 0.10947193f },
                               { 0.81794125f, 0.21412235f, -0.53396979f },
                               { 0.47942554f, 0.25934338f, 0.83838664f } };
    Frame a = {};
    Check("angles", FrameFromAngles(rot, 1.25f, &a));
    for (int r = 0; r < 3; ++r) {
        ExpectClose("angles x", a.rows[r][0], want[r][1], 1e-5f);
        ExpectClose("angles y", a.rows[r][1], want[r][0], 1e-5f);
        ExpectClose("angles z", a.rows[r][2], want[r][2], 1e-5f);
    }

    const float origin[3] = { 5000.0f, -3000.0f, 700.0f };
    const float local[3] = { 4.0f, -7.0f, 153.8f };
    float moved[3], back[3];
    Rotate(a, local, moved);
    const float game[3] = { origin[0] + moved[1] * 1.25f, origin[1] + moved[0] * 1.25f,
                            origin[2] + moved[2] * 1.25f };
    ToLocal(a, origin, game, back);
    Check("to local", Within(back, local, 2e-3f));
}

void TestPlacedParts() {
    const Emitter e[2] = { { Shape::Sphere, { 0, 0, 10 }, { 0, 0, -1 }, { 1, 0, 0 }, { 1, 0 }, 0.5f },
                           { Shape::Rect, { 0, 4, 10 }, { 0, -1, 0 }, { 1, 0, 0 }, { 8, 2 }, 0.25f } };
    const float upX[3] = { 1, 0, 0 }, upZ[3] = { 0, 0, 1 };
    Part first;
    first.emitters = e;
    first.count = 1;
    FrameFromWorld(upX, upZ, 1.0f, &first.frame);
    Part second = first;
    second.emitters = e + 1;
    second.gain = 4.0f;
    second.origin[0] = 100.0f;
    second.origin[1] = 200.0f;
    second.origin[2] = 298.0f;
    Placement p;
    p.placed = std::make_shared<const std::vector<Part>>(std::vector<Part>{ first, second });
    Check("placed count", p.Count() == 2);
    const Part* part = nullptr;
    const Emitter* got = p.Get(1, &part);
    Check("second link", got == e + 1 && part && part->gain == 4.0f);
    if (!got) return;
    const Derived d = Derive(*got, *part, 3.0f);
    ExpectClose("linked x", d.center[0], 104.0f, 1e-4f);
    ExpectClose("linked z", d.center[2], 308.0f, 1e-4f);
    ExpectClose("linked radiance", d.radianceScale, 0.25f * 4.0f * 9.0f, 1e-4f);
    CheckAxes("rect axes", d);
}

void TestMovedLight() {
    const Attached* lamp = RowWithShape("LightOn002:1");
    if (!lamp) return;
    float gain = 0.0f;
    const float higher[3] = { 0, 0, 260.0f }, far[3] = { 0, 0, -20.0f };
    Check("moved lamp light", lamp->balance == Balance::Below && MovedGain(*lamp, higher, &gain));
    ExpectClose("moved lamp gain", gain, (212.71f / 260.0f) * (212.71f / 260.0f), 1e-4f);
    Check("light off the fixture", !MovedGain(*lamp, far, &gain));

    Attached row = *lamp;
    row.balance = Balance::Past;
    row.reach = 128.0f;
    row.mid[0] = row.mid[1] = row.mid[2] = 0.0f;
    row.light[0] = row.light[1] = 0.0f;
    row.light[2] = -120.0f;
    const float closer[3] = { 0, 0, -56.0f };
    Check("closer light", MovedGain(row, closer, &gain));
    ExpectClose("closer gain", gain, (184.0f / 248.0f) * (184.0f / 248.0f), 1e-4f);
    row.spot = true;
    Check("moved spot", !MovedGain(row, closer, &gain));
}

void TestFollow() {
    constexpr float kDeg = 3.14159265f / 180.0f;
    constexpr float kStepMax = LightFollow::kMinTurn / kDeg;
    // A still node: float noise alone never sends an update.
    const float still[3] = { 0.6f, 0.0f, 0.8f };
    bool quiet = true;
    for (int i = 0; i < 4096; ++i) {
        const float n = (i % 7 - 3) * 1.2e-7f;
        const float noisy[3] = { still[0] + n, still[1] - n, still[2] + n };
        quiet &= !LightFollow::Turned(still, noisy);
    }
    Check("still spot sends nothing", quiet);

    // A turning one steps by a frame's turn, and by no more than the threshold more.
    const float rates[] = { 0.25f, 2.0f, 10.0f, 60.0f, 240.0f };
    const float fps[] = { 30.0f, 60.0f, 132.0f, 240.0f };
    for (float rate : rates) {
        for (float hz : fps) {
            const float perFrame = rate / hz;
            float sent[3] = { 1.0f, 0.0f, 0.0f };
            float sentAt = 0.0f, worst = 0.0f;
            const int frames = static_cast<int>(hz * 8.0f);
            for (int i = 1; i <= frames; ++i) {
                const float at = perFrame * i;
                const float now[3] = { std::cos(at * kDeg), std::sin(at * kDeg), 0.0f };
                if (LightFollow::Turned(sent, now)) {
                    worst = at - sentAt > worst ? at - sentAt : worst;
                    sentAt = at;
                    std::memcpy(sent, now, sizeof(sent));
                }
            }
            Check("turning spot follows", sentAt > 0.0f);
            Check("turning spot steps smoothly", worst <= kStepMax * 1.05f + perFrame);
        }
    }

    Frame a = {}, b = {};
    const float x0[3] = { 1.0f, 0.0f, 0.0f }, z[3] = { 0.0f, 0.0f, 1.0f };
    const float x1[3] = { std::cos(0.05f * kDeg), std::sin(0.05f * kDeg), 0.0f };
    Check("fixture frames", FrameFromWorld(x0, z, 1.0f, &a) && FrameFromWorld(x1, z, 1.0f, &b));
    Check("a fixture turned 0.05 degrees follows", FrameChanged(a, b));
    Check("a still fixture", !FrameChanged(a, a));
}

// The renderer multiplies the sphere's radiance by [Lights] Intensity, then
// scales it, so a fixture keeps its share of the sphere's light at any setting.
void TestIntensity() {
    Part part;
    const float x[3] = { 1.0f, 0.0f, 0.0f }, z[3] = { 0.0f, 0.0f, 1.0f };
    FrameFromWorld(x, z, 1.0f, &part.frame);
    const float multipliers[] = { 0.25f, 1.0f, 4.0f, 64.0f };
    const float radii[] = { 3.0f, 24.0f };
    for (float rs : radii) {
        for (float m : multipliers) {
            const float sphere = 2.5f * (24.0f * 24.0f) / (rs * rs) * m;
            const Derived d = Derive(kEmitters[0], part, rs);
            const float share = sphere * d.radianceScale / (2.5f * 24.0f * 24.0f * m);
            ExpectClose("intensity keeps the share", share, kEmitters[0].k, kEmitters[0].k * 1e-4f);
        }
    }
}

void TestMeshCheck() {
    const CheckShape want = { "Bulb:3", 104, 57, { 0, 0, 32.75f }, 4.5f };
    const float at[3] = { 0.1f, -0.1f, 32.7f }, moved[3] = { 0, 0, 36.0f };
    Check("vanilla shape", ShapeFits(want, 104, 57, at, 4.52f));
    Check("other triangles", !ShapeFits(want, 208, 57, at, 4.5f));
    Check("other vertices", !ShapeFits(want, 104, 60, at, 4.5f));
    Check("moved mesh", !ShapeFits(want, 104, 57, moved, 4.5f));
    Check("resized mesh", !ShapeFits(want, 104, 57, at, 6.0f));

    const char text[] = "fixture lights test";
    Check("file hash", HashBytes(text, sizeof(text) - 1) == 0x3B392E841024AD59ull);
    Check("empty hash", HashBytes(text, 0) == 0xCBF29CE484222325ull);
}

void TestTable() {
    const uint32_t emitters = static_cast<uint32_t>(std::size(kEmitters));
    const uint32_t shapes = static_cast<uint32_t>(std::size(kCheckShapes));
    const uint32_t links = static_cast<uint32_t>(std::size(kLinks));
    const uint32_t models = static_cast<uint32_t>(std::size(kFixtureModels));
    const uint32_t plugins = static_cast<uint32_t>(std::size(kPlugins));

    bool ok = true, spots = true, sorted = true, lowered = true;
    const Attached* last = nullptr;
    for (const Attached& row : kAttached) {
        ok &= row.emitterCount > 0 && row.firstEmitter + row.emitterCount <= emitters;
        ok &= row.shapeCount > 0 && row.shapeCount <= 8 && row.firstShape + row.shapeCount <= shapes;
        for (const char* c = row.anchor; *c; ++c) lowered &= !(*c >= 'A' && *c <= 'Z');
        for (uint32_t i = 0; row.spot && i < row.emitterCount; ++i) {
            spots &= kEmitters[row.firstEmitter + i].shape == Shape::Sphere;
        }
        // The plugin searches with a case-insensitive compare.
        if (last) sorted &= _stricmp(last->anchor, row.anchor) <= 0;
        last = &row;
    }
    Check("attached ranges", ok);
    Check("attached sorted", sorted);
    Check("anchors lowercase", lowered);
    Check("spots are spheres", spots);

    ok = true;
    bool ordered = true;
    const Placed* prev = nullptr;
    for (const Placed& row : kPlaced) {
        ok &= row.linkCount > 0 && row.firstLink + row.linkCount <= links && row.light.plugin < plugins;
        if (prev) ordered &= prev->light < row.light;
        prev = &row;
    }
    Check("placed ranges", ok);
    Check("placed sorted", ordered);

    ok = true;
    for (const Link& l : kLinks) {
        ok &= l.model < models && l.emitterCount > 0 && l.firstEmitter + l.emitterCount <= emitters &&
              l.gain > 0.0f && l.fixture.plugin < plugins && l.base.plugin < plugins;
    }
    Check("links", ok);

    const float upX[3] = { 1, 0, 0 }, upZ[3] = { 0, 0, 1 }, origin[3] = { 0, 0, 0 };
    Part part;
    std::memcpy(part.origin, origin, sizeof(part.origin));
    FrameFromWorld(upX, upZ, 1.0f, &part.frame);
    for (const Emitter& e : kEmitters) {
        const Derived d = Derive(e, part, 1.0f);
        CheckAxes("table axes", d);
        const bool sized = e.size[0] > 0.0f && e.k > 0.0f && std::isfinite(e.k) &&
                           ((e.shape != Shape::Rect && e.shape != Shape::Cylinder) || e.size[1] > 0.0f);
        Check("table size", sized);
    }
}

}  // namespace

int main() {
    const float upright[3][3] = { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } };
    const float yaw[3][3] = { { 0, 1, 0 }, { -1, 0, 0 }, { 0, 0, 1 } };
    const float tilt[3][3] = { { 0.8f, 0, 0.6f }, { 0, 1, 0 }, { -0.6f, 0, 0.8f } };
    const float yawTilt[3][3] = { { 0, 0.8f, 0.6f }, { -1, 0, 0 }, { 0, -0.6f, 0.8f } };
    TestLamp(upright, 1.0f);
    TestLamp(yaw, 1.0f);
    TestLamp(tilt, 1.0f);
    TestLamp(yawTilt, 1.0f);
    TestLamp(upright, 1.5f);
    TestLamp(yawTilt, 0.5f);
    TestString(upright, 1.0f);
    TestString(yaw, 1.0f);
    TestString(yawTilt, 0.75f);
    TestString(tilt, 1.5f);

    // The hanging bulb keeps the game's sphere.
    bool bulbListed = RowWithShape("BulbGlow:2") != nullptr;
    for (const CheckShape& shape : kCheckShapes) {
        bulbListed |= shape.triangles == 174 && std::strcmp(shape.name, "Bulb001:3") == 0;
    }
    Check("hanging bulb", !bulbListed);

    Frame a = {}, b = {};
    const float zero[3] = { 0, 0, 0 };
    Check("zero rotation", !FrameFromWorld(zero, zero, 1.0f, &a));
    Check("zero scale", !FrameFromWorld(upright[0], upright[2], 0.0f, &a));
    FrameFromWorld(upright[0], upright[2], 1.0f, &a);
    FrameFromWorld(tilt[0], tilt[2], 1.0f, &b);
    Check("same frame", !FrameChanged(a, a));
    Check("tilt seen", FrameChanged(a, b));
    FrameFromWorld(upright[0], upright[2], 1.1f, &b);
    Check("scale seen", FrameChanged(a, b));
    TestRadiusMultiplier(a);

    TestAngles();
    TestPlacedParts();
    TestMovedLight();
    TestFollow();
    TestIntensity();
    TestMeshCheck();
    TestTable();

    std::printf("%d failure(s); %u attached, %u placed, %u emitters\n", g_failures,
                static_cast<unsigned>(std::size(kAttached)), static_cast<unsigned>(std::size(kPlaced)),
                static_cast<unsigned>(std::size(kEmitters)));
    return g_failures ? 1 : 0;
}
