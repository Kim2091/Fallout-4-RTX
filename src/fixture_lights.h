#pragma once

// [Lights] FixtureLights (docs/LIGHTS.md): the emitters of the vanilla
// fixtures, at what glows in them. Pure data types and math, with no game
// memory access (tests/fixture_lights). fixture_lights_game.h reads the game.

#include "light_follow.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

namespace FixtureLights {

enum class Shape : uint8_t { Sphere, Disk, Rect, Cylinder };

// In the fixture's space at scale 1. axis is the way a disk or a rect emits
// and a cylinder's long axis. size is the radius, then a cylinder's length. A
// rect's is its two full sides, along xAxis and across it.
struct Emitter {
    Shape shape;
    float center[3];
    float axis[3];
    float xAxis[3];
    float size[2];
    float k;  // radiance = the sphere's x k x its radius squared / the scale squared
};

// A shape of the fixture's model. Its counts and bound tell the vanilla mesh
// from a replaced or modified one. center and radius are the model bound, in
// the space of the node that holds the fixture's shapes.
struct CheckShape {
    const char* name;
    uint32_t    triangles;
    uint16_t    vertices;
    float       center[3];
    float       radius;
};

// How a row's radiance follows a light that a file puts elsewhere on the same mesh.
enum class Balance : uint8_t {
    Same,   // the far field: unchanged
    Past,   // the receiver stays `reach` past the light
    Below,  // the receiver stays on the ground, at height `reach`
};

// A light that a model makes: an attach point, an addon node, a stored light.
// The fixture's space is that of the node that holds its shapes, so the
// emitters sit on the mesh wherever the light hangs.
struct Attached {
    const char* anchor;  // the light's parent node, lowercase
    uint8_t     levels;  // from that node up to the node that holds the fixture's shapes
    bool        spot;
    Balance     balance;
    float       reach;
    float       light[3];  // the vanilla NiLight in the fixture's space
    float       mid[3];    // the middle of the emitters
    uint32_t    firstShape, shapeCount;
    uint32_t    firstEmitter, emitterCount;
};

// A form as AssetKeys::FormName names it, with the plugin as a table index.
struct Form {
    uint16_t plugin;
    uint32_t local;
};

inline constexpr bool operator==(const Form& a, const Form& b) {
    return a.plugin == b.plugin && a.local == b.local;
}
inline constexpr bool operator<(const Form& a, const Form& b) {
    return a.plugin != b.plugin ? a.plugin < b.plugin : a.local < b.local;
}

// A fixture's model file and the HashBytes of the vanilla file.
struct FixtureModel {
    const char* path;  // lowercase, backslashes, from Data
    uint64_t    hash;
};

// A placed light's separate fixture reference.
struct Link {
    Form     fixture;
    Form     base;
    uint16_t model;
    uint32_t firstEmitter, emitterCount;
    float    gain;      // times each emitter's k
    float    light[3];  // the light in the fixture's space
};

// A placed LIGH reference that serves separate fixtures.
struct Placed {
    Form     light;
    bool     spot;
    uint32_t firstLink, linkCount;
};

// ---- math ----

inline float Dot(const float a[3], const float b[3]) {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

// A fixture's axes in Remix space (game X/Y swapped) and its scale. rows are
// the images of local +X, +Y and +Z. The swap makes them left-handed.
struct Frame {
    float rows[3][3];
    float scale;
};

// rowX and rowZ are rows 0 and 2 of a game world rotation, the world images of
// the local +X and +Z axes. False when they are not a usable rotation or scale.
inline bool FrameFromWorld(const float rowX[3], const float rowZ[3], float scale, Frame* out) {
    if (!(scale > 0.01f && scale < 100.0f)) return false;
    const float zLen2 = Dot(rowZ, rowZ);
    if (!(zLen2 > 0.81f && zLen2 < 1.21f)) return false;
    const float zLen = std::sqrt(zLen2);
    const float z[3] = { rowZ[0] / zLen, rowZ[1] / zLen, rowZ[2] / zLen };

    const float dot = Dot(rowX, z);
    float x[3] = { rowX[0] - dot * z[0], rowX[1] - dot * z[1], rowX[2] - dot * z[2] };
    const float xLen2 = Dot(x, x);
    if (!(xLen2 > 0.81f && xLen2 < 1.21f)) return false;
    const float xLen = std::sqrt(xLen2);
    for (float& v : x) v /= xLen;

    const float y[3] = { z[1] * x[2] - z[2] * x[1],
                         z[2] * x[0] - z[0] * x[2],
                         z[0] * x[1] - z[1] * x[0] };
    const float* const axes[3] = { x, y, z };
    for (int r = 0; r < 3; ++r) {
        out->rows[r][0] = axes[r][1];
        out->rows[r][1] = axes[r][0];
        out->rows[r][2] = axes[r][2];
    }
    out->scale = scale;
    return true;
}

// A reference's frame from its angles: clockwise, about Z first, then Y, then X.
inline bool FrameFromAngles(const float rot[3], float scale, Frame* out) {
    const float sx = std::sin(rot[0]), cx = std::cos(rot[0]);
    const float sy = std::sin(rot[1]), cy = std::cos(rot[1]);
    const float sz = std::sin(rot[2]), cz = std::cos(rot[2]);
    const float rowX[3] = { cy * cz, sx * sy * cz - cx * sz, sx * sz + cx * sy * cz };
    const float rowZ[3] = { -sy, sx * cy, cx * cy };
    return FrameFromWorld(rowX, rowZ, scale, out);
}

// A fixture-space vector in Remix space, without the scale.
inline void Rotate(const Frame& f, const float v[3], float out[3]) {
    for (int k = 0; k < 3; ++k) out[k] = v[0] * f.rows[0][k] + v[1] * f.rows[1][k] + v[2] * f.rows[2][k];
}

// A game-space point in the fixture's space. origin is the fixture's, in game space.
inline void ToLocal(const Frame& f, const float origin[3], const float point[3], float out[3]) {
    const float d[3] = { point[1] - origin[1], point[0] - origin[0], point[2] - origin[2] };
    for (int r = 0; r < 3; ++r) out[r] = Dot(d, f.rows[r]) / f.scale;
}

// True when the fixture turned (LightFollow::kMinTurn) or changed scale.
inline bool FrameChanged(const Frame& a, const Frame& b) {
    return LightFollow::Turned(a.rows[0], b.rows[0]) || LightFollow::Turned(a.rows[2], b.rows[2]) ||
           std::fabs(a.scale - b.scale) > 0.001f;
}

// ---- matching ----

constexpr float kLightSlack  = 1.25f;  // the light in the fixture's space, with its flicker's sway
constexpr float kMovedSlack  = 32.0f;  // how much farther from its glow a moved light may hang
constexpr float kCenterSlack = 0.75f;  // a check shape's bound center
constexpr float kRadiusSlack = 0.02f;  // of a check shape's bound radius
constexpr float kPlacedSlack = 1.5f;   // a placed light from its fixture

inline bool Within(const float a[3], const float b[3], float slack) {
    return std::fabs(a[0] - b[0]) <= slack && std::fabs(a[1] - b[1]) <= slack &&
           std::fabs(a[2] - b[2]) <= slack;
}

inline float Distance(const float a[3], const float b[3]) {
    const float d[3] = { a[0] - b[0], a[1] - b[1], a[2] - b[2] };
    return std::sqrt(Dot(d, d));
}

// The radiance factor for an omni light that a file puts at `light` on the
// vanilla mesh, which keeps the illumination that light gives at the row's
// receiver. False when it is too far off to be the fixture's light.
inline bool MovedGain(const Attached& row, const float light[3], float* gain) {
    if (row.spot) return false;
    const float was = Distance(row.light, row.mid);
    const float now = Distance(light, row.mid);
    if (!(now <= was + kMovedSlack)) return false;
    float ratio = 1.0f;
    if (row.balance == Balance::Past) {
        ratio = (row.reach + now) / (row.reach + was);
    } else if (row.balance == Balance::Below) {
        const float height = light[2] - row.reach;
        if (!(height > 16.0f)) return false;
        ratio = (row.light[2] - row.reach) / height;
    }
    *gain = ratio * ratio;
    return true;
}

inline bool ShapeFits(const CheckShape& want, uint32_t triangles, uint16_t vertices,
                      const float center[3], float radius) {
    if (triangles != want.triangles || vertices != want.vertices) return false;
    const float slack = kRadiusSlack * want.radius > 0.25f ? kRadiusSlack * want.radius : 0.25f;
    return std::fabs(radius - want.radius) <= slack && Within(center, want.center, kCenterSlack);
}

// The model file check: FNV-1a 64 over eight bytes at a time, then the rest by byte.
inline uint64_t HashBytes(const void* data, size_t size) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    uint64_t h = 0xCBF29CE484222325ull;
    for (; size >= 8; size -= 8, p += 8) {
        uint64_t word;
        std::memcpy(&word, p, 8);
        h = (h ^ word) * 0x100000001B3ull;
    }
    for (; size; --size, ++p) h = (h ^ *p) * 0x100000001B3ull;
    return h;
}

// ---- placement ----

// The emitters of one fixture where it stands.
struct Part {
    const Emitter* emitters = nullptr;
    uint32_t       count = 0;
    float          gain = 1.0f;
    uint8_t        levels = 0;     // an attached part's node, up from the light's parent
    float          origin[3] = {};  // the fixture's origin in Remix space and game units
    Frame          frame = {};
};

// A light's fixtures. An attached part follows the fixture's node, which may
// itself swing with the light below it. A placed
// light's parts are static and shared between copies of the snapshot.
struct Placement {
    Part attached;
    std::shared_ptr<const std::vector<Part>> placed;

    uint32_t Count() const {
        uint32_t n = attached.count;
        if (placed) {
            for (const Part& p : *placed) n += p.count;
        }
        return n;
    }

    const Emitter* Get(uint32_t index, const Part** part) const {
        if (index < attached.count) {
            *part = &attached;
            return &attached.emitters[index];
        }
        index -= attached.count;
        if (placed) {
            for (const Part& p : *placed) {
                if (index < p.count) {
                    *part = &p;
                    return &p.emitters[index];
                }
                index -= p.count;
            }
        }
        return nullptr;
    }
};

struct Derived {
    Shape shape;
    float center[3];
    float axis[3];   // a disk's or rect's direction, a cylinder's long axis
    float xAxis[3];  // xAxis x yAxis = axis in Remix space
    float yAxis[3];
    float size[2];
    float radianceScale;  // times the sphere's radiance
};

// sphereRadius is the emitter radius of the sphere that the fixture's emitters
// stand in for. That sphere's radiance times its radius squared does not depend
// on the radius, so the radius multiplier changes no emitter.
inline Derived Derive(const Emitter& e, const Part& part, float sphereRadius) {
    Derived d = {};
    d.shape = e.shape;
    const Frame& f = part.frame;
    float moved[3];
    Rotate(f, e.center, moved);
    for (int k = 0; k < 3; ++k) d.center[k] = part.origin[k] + moved[k] * f.scale;
    Rotate(f, e.axis, d.axis);
    Rotate(f, e.xAxis, d.xAxis);
    const float* a = d.axis;
    const float* x = d.xAxis;
    d.yAxis[0] = a[1] * x[2] - a[2] * x[1];
    d.yAxis[1] = a[2] * x[0] - a[0] * x[2];
    d.yAxis[2] = a[0] * x[1] - a[1] * x[0];
    d.size[0] = e.size[0] * f.scale;
    d.size[1] = e.size[1] * f.scale;
    const float ratio = sphereRadius / f.scale;
    d.radianceScale = e.k * part.gain * ratio * ratio;
    return d;
}

// The hash of one of a light's emitters. The first keeps the light's own.
inline uint64_t EmitterHash(uint64_t lightHash, uint32_t index) {
    if (index == 0) return lightHash;
    uint64_t h = lightHash ^ ((uint64_t)index * 0x9E3779B97F4A7C15ull);
    h = (h ^ (h >> 30)) * 0xBF58476D1CE4E5B9ull;
    h = (h ^ (h >> 27)) * 0x94D049BB133111EBull;
    h ^= h >> 31;
    return h ? h : 1;
}

}  // namespace FixtureLights
