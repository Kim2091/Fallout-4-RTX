#include "menu_screen_projector.h"

#include "bs_extraction.h"  // GetPlayerFirstPersonRootPtr, ParseScreenShapeGeometry
#include "config.h"
#include "game_addresses.h"
#include "hook_chain_game.h"
#include "layout/bs_fixed_string.h"
#include "layout/bs_geometry.h"
#include "layout/interface3d_renderer.h"
#include "layout/ni_alpha_property.h"
#include "layout/ni_av_object.h"
#include "layout/ni_camera.h"
#include "loading_menu_watch.h"
#include "present_hook.h"
#include "raster_suppress.h"  // PluginDrawScope
#include "f4se/BSGeometry.h"  // class BSTriShape, so ParseScreenShapeGeometry links
#include "f4se/PluginAPI.h"   // _MESSAGE

#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <windows.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace MenuScreenProjector {
namespace {

namespace R = Layout::Interface3DRenderer;
namespace AV = Layout::NiAVObject;
namespace G = Layout::BSGeometry;
namespace C = Layout::NiCamera;

// BSTriShape fields (F4SE BSGeometry.h, STATIC_ASSERT-anchored there).
constexpr uintptr_t kRendererData = 0x148;  // BSGraphics::TriShape*
constexpr uintptr_t kVertexDesc = 0x150;    // u64
constexpr uintptr_t kNumTriangles = 0x160;  // u32
constexpr uintptr_t kNumVertices = 0x164;   // u16
constexpr uint8_t kTypeTriShape = 3, kTypeDynamicTriShape = 4;
constexpr uint64_t kDescSkinned = 1ull << 50;

// MenuCursor (GameAddr::MenuCursorSingleton points to it): cursor position
// in UI buffer pixels, as Pick_ScreenUV passes it to WindowPointToRay.
constexpr uintptr_t kCursorX = 0x24, kCursorY = 0x28;  // int32
// Pick_ScreenUV writes this bit pattern to both UV floats on a miss.
constexpr uint32_t kPickMissBits = 0x00800000u;
constexpr uint64_t kSelfCheckPeriod = 60;

// void (Interface3D::Renderer* r, BSGeometry* shape): tags `shape` as the
// menu's screen when its name or material matches the renderer's screen
// names, appending it to the renderer's screen-shape list.
using TagFn = void(__fastcall*)(void* renderer, void* shape);
TagFn g_original = nullptr;
bool g_hooked = false;

// Which camera the game views a screen shape with.
enum class Under : uint8_t { Main, World, FirstPerson };

const char* UnderName(Under u) {
    switch (u) {
    case Under::Main:        return "main";
    case Under::World:       return "world";
    case Under::FirstPerson: return "1P";
    }
    return "?";
}

// A screen shape's geometry in its own space.
struct ShapeGeometry {
    std::vector<float> pos;      // xyz per vertex
    std::vector<float> uv;       // uv per vertex
    std::vector<uint32_t> idx;   // triangle list
};

// Geometry cache entry, keyed by shape pointer. The key fields tell a
// changed shape (or a new shape at a recycled address) from the cached one.
struct CachedGeometry {
    uintptr_t rendererData = 0;
    uint64_t vertexDesc = 0;
    uint32_t numTriangles = 0, numVertices = 0;
    std::shared_ptr<const ShapeGeometry> geo;  // null: the shape cannot be drawn
    const char* why = nullptr;                 // why not, for the log
    uint64_t lastFrame = 0;
};

// One tagged shape as the engine left it this frame.
struct Tag {
    void* renderer = nullptr;
    void* shape = nullptr;
    uint32_t mode = 0, sizeClass = 0;
    uint8_t geomMode = 0, useFar = 0;
    bool blend = false;  // the shape's alpha property blends
    void* mainGeometry = nullptr;
    Under under = Under::World;
    void* camera = nullptr;  // the renderer's camera (Under::Main), else unused
    float rot[3][3] = {};    // world rotation rows (row-vector basis)
    float pos[3] = {};
    float scale = 1.0f;
    std::shared_ptr<const ShapeGeometry> geo;
    char rendererName[48] = "";
    char shapeName[64] = "";
};

// What the last log line said about a shape.
struct Logged {
    void* shape;
    void* renderer;
    void* camera;
    uint32_t mode, sizeClass;
    uint8_t geomMode;
    Under under;
    bool drawable;
};

struct State {
    std::mutex mx;
    std::vector<Tag> frameTags;    // tags since the last Present
    std::vector<Tag> presentTags;  // tags of the frame being presented
    uint32_t heldFrames = 0;       // presents presentTags was kept over a frame with no tags
    std::unordered_map<uintptr_t, CachedGeometry> cache;
    Logged logged[32] = {};
    int loggedCount = 0;
    int logLines = 0;
    uint64_t frame = 0;
    uint32_t tagsInPeriod = 0;

    // GPU (render thread only).
    ID3D11Device* device = nullptr;  // identity only
    bool pipeTried = false, pipeOk = false;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11InputLayout> layout;
    ComPtr<ID3D11SamplerState> sampler;
    ComPtr<ID3D11RasterizerState> raster;
    ComPtr<ID3DDeviceContextState> ctxState;
    ComPtr<ID3D11Buffer> vb;
    uint32_t vbVerts = 0;
    uint32_t outW = 0, outH = 0;
    ComPtr<ID3D11Texture2D> outTex;
    ComPtr<ID3D11RenderTargetView> outRtv;
    uint32_t srcW = 0, srcH = 0;
    DXGI_FORMAT srcFormat = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D11Texture2D> srcCopy;
    ComPtr<ID3D11ShaderResourceView> srcSrv;
    bool targetsFailed = false;
    DXGI_FORMAT loggedBadFormat = DXGI_FORMAT_UNKNOWN;

    // Stats for the periodic log.
    uint32_t drawnFrames = 0, emptyFrames = 0, trianglesOnScreen = 0;
    bool loggedFirstDraw = false;
};
State g_s;

constexpr uint32_t kMaxTags = 32;
constexpr uint32_t kMaxVerts = 3 * 65536;
constexpr uint64_t kCacheTtlFrames = 600;

// Characters of a BSFixedString field, copied into `out` ("" when unreadable).
void CopyFixedString(uintptr_t field, char* out, size_t cap) {
    out[0] = 0;
    __try {
        const uintptr_t entry = *reinterpret_cast<const uintptr_t*>(field);
        if (!entry) return;
        const char* s = reinterpret_cast<const char*>(entry + Layout::BSFixedString::kEntryChars);
        size_t i = 0;
        for (; i + 1 < cap && s[i]; ++i) out[i] = s[i];
        out[i] = 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out[0] = 0;
    }
}

// The renderer's screen-shape list holds `shape`: the original call tagged it.
bool InScreenList(uintptr_t r, void* shape) {
    __try {
        void* const* data = *reinterpret_cast<void* const* const*>(r + R::kScreenShapes);
        const uint32_t n = *reinterpret_cast<const uint32_t*>(r + R::kScreenShapeCount);
        if (!data || n > 256) return false;
        for (uint32_t i = 0; i < n; ++i) {
            if (data[i] == shape) return true;
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Where `shape` sits: under `mainGeometry`, under the first-person root, or
// elsewhere. Walks the parent chain.
Under Classify(uintptr_t shape, uintptr_t mainGeometry, uintptr_t fpRoot) {
    __try {
        uintptr_t node = shape;
        for (int depth = 0; node && depth < 64; ++depth) {
            if (mainGeometry && node == mainGeometry) return Under::Main;
            if (fpRoot && node == fpRoot) return Under::FirstPerson;
            node = *reinterpret_cast<const uintptr_t*>(node + AV::kParent);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return Under::World;
}

void* ReadGlobalPtr(GameAddr::Id id) {
    const uintptr_t a = GameAddr::Addr(id);
    if (!a) return nullptr;
    __try {
        return *reinterpret_cast<void* const*>(a);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

// The fields that identify a shape's geometry, and whether it can be drawn.
struct GeometryKey {
    uintptr_t rendererData;
    uint64_t vertexDesc;
    uint32_t numTriangles, numVertices;
    uint8_t type;
    bool skinned;
};

bool ReadGeometryKey(uintptr_t s, GeometryKey* k) {
    __try {
        k->rendererData = *reinterpret_cast<const uintptr_t*>(s + kRendererData);
        k->vertexDesc = *reinterpret_cast<const uint64_t*>(s + kVertexDesc);
        k->type = *reinterpret_cast<const uint8_t*>(s + G::kGeometryType);
        k->numTriangles = *reinterpret_cast<const uint32_t*>(s + kNumTriangles);
        k->numVertices = *reinterpret_cast<const uint16_t*>(s + kNumVertices);
        k->skinned = (k->vertexDesc & kDescSkinned) != 0 ||
                     *reinterpret_cast<void* const*>(s + G::kSkinInstance) != nullptr;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool ParseGuarded(void* shape, ParsedGeometry* out) {
    __try {
        return BsExtraction::ParseScreenShapeGeometry(static_cast<BSTriShape*>(shape), *out);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// The cached geometry of `shape`, parsed again when its key changed. Caller
// holds g_s.mx.
const CachedGeometry& GeometryOf(void* shape) {
    const uintptr_t s = reinterpret_cast<uintptr_t>(shape);
    CachedGeometry& c = g_s.cache[s];
    c.lastFrame = g_s.frame;
    GeometryKey k = {};
    if (!ReadGeometryKey(s, &k)) {
        c = {};
        c.why = "unreadable";
        c.lastFrame = g_s.frame;
        return c;
    }
    if ((c.geo || c.why) && c.rendererData == k.rendererData && c.vertexDesc == k.vertexDesc &&
        c.numTriangles == k.numTriangles && c.numVertices == k.numVertices) {
        return c;
    }
    c.rendererData = k.rendererData;
    c.vertexDesc = k.vertexDesc;
    c.numTriangles = k.numTriangles;
    c.numVertices = k.numVertices;
    c.geo.reset();
    c.why = nullptr;
    if (k.type != kTypeTriShape && k.type != kTypeDynamicTriShape) {
        c.why = "not a triangle shape";
    } else if (k.skinned) {
        c.why = "skinned";
    } else {
        ParsedGeometry parsed;
        if (!ParseGuarded(shape, &parsed) || parsed.vertices.empty() || parsed.indices.empty()) {
            c.why = "no readable vertex data";
        } else {
            auto g = std::make_shared<ShapeGeometry>();
            g->pos.resize(parsed.vertices.size() * 3);
            g->uv.resize(parsed.vertices.size() * 2);
            for (size_t i = 0; i < parsed.vertices.size(); ++i) {
                const auto& v = parsed.vertices[i];
                g->pos[i * 3 + 0] = v.position[0];
                g->pos[i * 3 + 1] = v.position[1];
                g->pos[i * 3 + 2] = v.position[2];
                g->uv[i * 2 + 0] = v.texcoord[0];
                g->uv[i * 2 + 1] = v.texcoord[1];
            }
            g->idx = std::move(parsed.indices);
            c.geo = std::move(g);
        }
    }
    return c;
}

bool ReadTag(void* renderer, void* shape, Tag* t) {
    const uintptr_t r = reinterpret_cast<uintptr_t>(renderer);
    const uintptr_t s = reinterpret_cast<uintptr_t>(shape);
    t->renderer = renderer;
    t->shape = shape;
    __try {
        t->mode = *reinterpret_cast<const uint32_t*>(r + R::kMode);
        t->sizeClass = *reinterpret_cast<const uint32_t*>(r + R::kSizeClass);
        t->geomMode = *reinterpret_cast<const uint8_t*>(r + R::kScreenGeometryMode);
        t->useFar = *reinterpret_cast<const uint8_t*>(r + R::kUseFarCamera);
        t->mainGeometry = *reinterpret_cast<void* const*>(r + R::kMainGeometry);
        for (int i = 0; i < 3; ++i) {
            for (int j = 0; j < 3; ++j) {
                t->rot[i][j] = *reinterpret_cast<const float*>(s + AV::kWorldRotate + i * 0x10 + j * 4);
            }
            t->pos[i] = *reinterpret_cast<const float*>(s + AV::kWorldTranslate + i * 4);
        }
        t->scale = *reinterpret_cast<const float*>(s + AV::kWorldScale);
        const uintptr_t alpha = *reinterpret_cast<const uintptr_t*>(s + G::kAlphaProperty);
        t->blend = alpha &&
                   (*reinterpret_cast<const uint16_t*>(alpha + Layout::NiAlphaProperty::kFlags) & 1u) != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    t->under = Classify(s, reinterpret_cast<uintptr_t>(t->mainGeometry),
                        BsExtraction::GetPlayerFirstPersonRootPtr());
    switch (t->under) {
    case Under::Main:
        __try {
            t->camera = *reinterpret_cast<void* const*>(
                r + (t->useFar ? R::kCameraNativeFar : R::kCameraNative));
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            t->camera = nullptr;
        }
        break;
    case Under::FirstPerson:
        t->camera = ReadGlobalPtr(GameAddr::Rend1stPersonCamera);
        break;
    case Under::World:
        t->camera = ReadGlobalPtr(GameAddr::RendMainCamera);
        break;
    }
    CopyFixedString(r + R::kName, t->rendererName, sizeof(t->rendererName));
    CopyFixedString(s + AV::kName, t->shapeName, sizeof(t->shapeName));
    return true;
}

// One line per shape whenever its renderer, fields, placement, camera or
// drawability change (capped). Caller holds g_s.mx.
void LogOnChange(const Tag& t, const char* why) {
    Logged now = { t.shape, t.renderer, t.camera, t.mode, t.sizeClass, t.geomMode, t.under,
                   why == nullptr };
    int slot = -1;
    for (int i = 0; i < g_s.loggedCount; ++i) {
        if (g_s.logged[i].shape == t.shape) { slot = i; break; }
    }
    if (slot >= 0) {
        const Logged& o = g_s.logged[slot];
        if (o.renderer == now.renderer && o.camera == now.camera && o.mode == now.mode &&
            o.sizeClass == now.sizeClass && o.geomMode == now.geomMode && o.under == now.under &&
            o.drawable == now.drawable) {
            return;
        }
    }
    if (slot < 0) {
        slot = g_s.loggedCount < 32 ? g_s.loggedCount++ : (int)(g_s.frame % 32);
    }
    g_s.logged[slot] = now;
    if (g_s.logLines >= 200) return;
    ++g_s.logLines;
    char geo[64];
    if (why) {
        snprintf(geo, sizeof(geo), "not drawn: %s", why);
    } else {
        snprintf(geo, sizeof(geo), "%u tris%s", t.geo ? (unsigned)(t.geo->idx.size() / 3) : 0u,
                 t.blend ? ", blended" : "");
    }
    _MESSAGE("FO4RemixPlugin: [MenuProj] renderer \"%s\" mode=%u size=%u geomMode=%u shape \"%s\" %p "
             "under=%s cam=%p (useFar=%u main=%p pos=(%.1f, %.1f, %.1f) scale=%.3f; %s)",
             t.rendererName, t.mode, t.sizeClass, t.geomMode, t.shapeName, t.shape,
             UnderName(t.under), t.camera, t.useFar, t.mainGeometry, t.pos[0], t.pos[1], t.pos[2],
             t.scale, geo);
}

void __fastcall hkTagScreenShape(void* renderer, void* shape) {
    g_original(renderer, shape);
    if (!renderer || !shape) return;
    if (!InScreenList(reinterpret_cast<uintptr_t>(renderer), shape)) return;
    Tag t;
    if (!ReadTag(renderer, shape, &t)) return;
    std::lock_guard<std::mutex> lk(g_s.mx);
    ++g_s.tagsInPeriod;
    const CachedGeometry& c = GeometryOf(shape);
    t.geo = c.geo;
    for (Tag& old : g_s.frameTags) {
        if (old.shape == shape && old.renderer == renderer) {
            old = t;
            return;
        }
    }
    if (g_s.frameTags.size() < kMaxTags) g_s.frameTags.push_back(t);
    LogOnChange(t, c.why);
}

// ---- Projection ----

// A camera as NiCamera::WindowPointToRay reads it: world rotation rows (0 =
// view direction, 1 = up, 2 = right), position, frustum and viewport port.
struct CameraView {
    float rot[3][3];
    float pos[3];
    float frL, frR, frT, frB, frN, frF;
    bool ortho;
    float portL, portR, portT, portB;
};

bool ReadCamera(void* camera, CameraView* v) {
    if (!camera) return false;
    const uintptr_t c = reinterpret_cast<uintptr_t>(camera);
    __try {
        for (int i = 0; i < 3; ++i) {
            for (int j = 0; j < 3; ++j) {
                v->rot[i][j] = *reinterpret_cast<const float*>(c + AV::kWorldRotate + i * 0x10 + j * 4);
            }
            v->pos[i] = *reinterpret_cast<const float*>(c + AV::kWorldTranslate + i * 4);
        }
        const float* fr = reinterpret_cast<const float*>(c + C::kFrustum);
        v->frL = fr[0]; v->frR = fr[1]; v->frT = fr[2]; v->frB = fr[3]; v->frN = fr[4]; v->frF = fr[5];
        v->ortho = *reinterpret_cast<const uint8_t*>(c + C::kFrustumOrtho) != 0;
        const float* port = reinterpret_cast<const float*>(c + C::kPort);
        v->portL = port[0]; v->portR = port[1]; v->portT = port[2]; v->portB = port[3];
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    const float vals[] = { v->frL, v->frR, v->frT, v->frB, v->frN, v->portL, v->portR, v->portT,
                           v->portB, v->pos[0], v->pos[1], v->pos[2] };
    for (float f : vals) {
        if (!std::isfinite(f)) return false;
    }
    return std::fabs(v->frR - v->frL) > 1e-6f && std::fabs(v->frT - v->frB) > 1e-6f &&
           std::fabs(v->portR - v->portL) > 1e-6f && std::fabs(v->portT - v->portB) > 1e-6f;
}

// Maps camera-space (depth along the view direction, up, right) to D3D clip
// space with the camera's frustum and port, the inverse of WindowPointToRay:
// a unit-depth slope fx (right) / fy (up) lands at port x / y (0..1, y up),
// which the window shows at x * width, (1 - y) * height.
struct ClipMap {
    float ax, bx, ay, by, nearZ;
    bool ortho;
};

ClipMap MakeClipMap(const CameraView& v) {
    ClipMap m;
    const float sx = (v.portR - v.portL) / (v.frR - v.frL);
    const float sy = (v.portT - v.portB) / (v.frT - v.frB);
    m.ax = 2.0f * v.portL - 1.0f - 2.0f * v.frL * sx;
    m.bx = 2.0f * sx;
    m.ay = 2.0f * v.portB - 1.0f - 2.0f * v.frB * sy;
    m.by = 2.0f * sy;
    m.nearZ = v.frN > 0.0f ? v.frN : 0.01f;
    m.ortho = v.ortho;
    return m;
}

struct Vertex {
    float clip[4];
    float uv[2];
    float opaque;
};

// World position of a shape-space point: (p * rot) * scale + pos.
void WorldPoint(const Tag& t, const float* p, float w[3]) {
    for (int j = 0; j < 3; ++j) {
        w[j] = t.scale * (p[0] * t.rot[0][j] + p[1] * t.rot[1][j] + p[2] * t.rot[2][j]) + t.pos[j];
    }
}

// Projects one tag's triangles into `out`; returns how many of them lie in
// front of the camera and overlap the screen.
uint32_t ProjectTag(const Tag& t, const CameraView& cam, std::vector<Vertex>& out) {
    const ShapeGeometry& g = *t.geo;
    const ClipMap m = MakeClipMap(cam);
    const size_t nv = g.pos.size() / 3;
    std::vector<Vertex> verts(nv);
    std::vector<uint8_t> front(nv);
    for (size_t i = 0; i < nv; ++i) {
        float w[3], d[3];
        WorldPoint(t, &g.pos[i * 3], w);
        for (int j = 0; j < 3; ++j) d[j] = w[j] - cam.pos[j];
        const float xc = d[0] * cam.rot[0][0] + d[1] * cam.rot[0][1] + d[2] * cam.rot[0][2];
        const float yc = d[0] * cam.rot[1][0] + d[1] * cam.rot[1][1] + d[2] * cam.rot[1][2];
        const float zc = d[0] * cam.rot[2][0] + d[1] * cam.rot[2][1] + d[2] * cam.rot[2][2];
        Vertex& v = verts[i];
        if (m.ortho) {
            v.clip[0] = m.ax + m.bx * zc;
            v.clip[1] = m.ay + m.by * yc;
            v.clip[2] = 0.5f;
            v.clip[3] = 1.0f;
            front[i] = 1;
        } else {
            v.clip[0] = m.ax * xc + m.bx * zc;
            v.clip[1] = m.ay * xc + m.by * yc;
            v.clip[2] = xc - m.nearZ;
            v.clip[3] = xc;
            front[i] = xc > m.nearZ ? 1 : 0;
        }
        v.uv[0] = g.uv[i * 2 + 0];
        v.uv[1] = g.uv[i * 2 + 1];
        v.opaque = t.blend ? 0.0f : 1.0f;
    }
    uint32_t onScreen = 0;
    for (size_t k = 0; k + 2 < g.idx.size(); k += 3) {
        const uint32_t a = g.idx[k], b = g.idx[k + 1], c = g.idx[k + 2];
        if (a >= nv || b >= nv || c >= nv) continue;
        if (out.size() + 3 > kMaxVerts) break;
        out.push_back(verts[a]);
        out.push_back(verts[b]);
        out.push_back(verts[c]);
        if (!front[a] || !front[b] || !front[c]) continue;
        float x[3], y[3];
        const uint32_t tri[3] = { a, b, c };
        for (int j = 0; j < 3; ++j) {
            x[j] = verts[tri[j]].clip[0] / verts[tri[j]].clip[3];
            y[j] = verts[tri[j]].clip[1] / verts[tri[j]].clip[3];
        }
        const float area = (x[1] - x[0]) * (y[2] - y[0]) - (x[2] - x[0]) * (y[1] - y[0]);
        const float minX = (std::min)(x[0], (std::min)(x[1], x[2]));
        const float maxX = (std::max)(x[0], (std::max)(x[1], x[2]));
        const float minY = (std::min)(y[0], (std::min)(y[1], y[2]));
        const float maxY = (std::max)(y[0], (std::max)(y[1], y[2]));
        if (std::fabs(area) > 1e-9f && maxX > -1.0f && minX < 1.0f && maxY > -1.0f && minY < 1.0f) {
            ++onScreen;
        }
    }
    return onScreen;
}

// ---- Self-check: the cursor ray against the projected shapes ----

// The world ray through port point (px, py) (0..1, y up), as
// NiCamera::WindowPointToRay builds it. False outside the port.
bool CameraRay(const CameraView& c, float px, float py, float o[3], float d[3]) {
    if (px < c.portL || px > c.portR || py < c.portB || py > c.portT) return false;
    const float fx = (px - c.portL) / (c.portR - c.portL) * (c.frR - c.frL) + c.frL;
    const float fy = (py - c.portB) / (c.portT - c.portB) * (c.frT - c.frB) + c.frB;
    for (int j = 0; j < 3; ++j) {
        if (c.ortho) {
            o[j] = c.pos[j] + fy * c.rot[1][j] + fx * c.rot[2][j];
            d[j] = c.rot[0][j];
        } else {
            o[j] = c.pos[j];
            d[j] = c.rot[0][j] + fy * c.rot[1][j] + fx * c.rot[2][j];
        }
    }
    return true;
}

// Nearest hit of the ray on the tag's triangles closer than *bestT: updates
// *bestT and the interpolated UV.
bool PickTag(const Tag& t, const float o[3], const float d[3], float* bestT, float* u, float* v) {
    const ShapeGeometry& g = *t.geo;
    const size_t nv = g.pos.size() / 3;
    bool hit = false;
    for (size_t k = 0; k + 2 < g.idx.size(); k += 3) {
        const uint32_t ia = g.idx[k], ib = g.idx[k + 1], ic = g.idx[k + 2];
        if (ia >= nv || ib >= nv || ic >= nv) continue;
        float a[3], b[3], c[3];
        WorldPoint(t, &g.pos[ia * 3], a);
        WorldPoint(t, &g.pos[ib * 3], b);
        WorldPoint(t, &g.pos[ic * 3], c);
        const float e1[3] = { b[0] - a[0], b[1] - a[1], b[2] - a[2] };
        const float e2[3] = { c[0] - a[0], c[1] - a[1], c[2] - a[2] };
        const float pv[3] = { d[1] * e2[2] - d[2] * e2[1], d[2] * e2[0] - d[0] * e2[2],
                              d[0] * e2[1] - d[1] * e2[0] };
        const float det = e1[0] * pv[0] + e1[1] * pv[1] + e1[2] * pv[2];
        if (std::fabs(det) < 1e-12f) continue;
        const float inv = 1.0f / det;
        const float tv[3] = { o[0] - a[0], o[1] - a[1], o[2] - a[2] };
        const float bu = (tv[0] * pv[0] + tv[1] * pv[1] + tv[2] * pv[2]) * inv;
        if (bu < 0.0f || bu > 1.0f) continue;
        const float qv[3] = { tv[1] * e1[2] - tv[2] * e1[1], tv[2] * e1[0] - tv[0] * e1[2],
                              tv[0] * e1[1] - tv[1] * e1[0] };
        const float bv = (d[0] * qv[0] + d[1] * qv[1] + d[2] * qv[2]) * inv;
        if (bv < 0.0f || bu + bv > 1.0f) continue;
        const float tt = (e2[0] * qv[0] + e2[1] * qv[1] + e2[2] * qv[2]) * inv;
        if (tt <= 0.0f || tt >= *bestT) continue;
        *bestT = tt;
        const float bw = 1.0f - bu - bv;
        *u = bw * g.uv[ia * 2] + bu * g.uv[ib * 2] + bv * g.uv[ic * 2];
        *v = bw * g.uv[ia * 2 + 1] + bu * g.uv[ib * 2 + 1] + bv * g.uv[ic * 2 + 1];
        hit = true;
    }
    return hit;
}

// What Pick_ScreenUV left for the last mouse event, and where the cursor is.
struct GamePick {
    int cursorX, cursorY, bufW, bufH;
    float u, v;
    bool uvValid;
    uint8_t hit;
    void* target;
};

bool ReadGamePick(GamePick* p) {
    const uintptr_t cursor = GameAddr::Addr(GameAddr::MenuCursorSingleton);
    const uintptr_t buf = GameAddr::Addr(GameAddr::UiBufferSize);
    const uintptr_t uv = GameAddr::Addr(GameAddr::PickScreenUV);
    const uintptr_t hit = GameAddr::Addr(GameAddr::PickHit);
    const uintptr_t target = GameAddr::Addr(GameAddr::PickTargetGeometry);
    if (!cursor || !buf || !uv || !hit || !target) return false;
    __try {
        const uintptr_t mc = *reinterpret_cast<const uintptr_t*>(cursor);
        if (!mc) return false;
        p->cursorX = *reinterpret_cast<const int32_t*>(mc + kCursorX);
        p->cursorY = *reinterpret_cast<const int32_t*>(mc + kCursorY);
        p->bufW = *reinterpret_cast<const int32_t*>(buf);
        p->bufH = *reinterpret_cast<const int32_t*>(buf + 4);
        const uint32_t ub = *reinterpret_cast<const uint32_t*>(uv);
        const uint32_t vb = *reinterpret_cast<const uint32_t*>(uv + 4);
        p->uvValid = ub != kPickMissBits && vb != kPickMissBits;
        std::memcpy(&p->u, &ub, 4);
        std::memcpy(&p->v, &vb, 4);
        p->hit = *reinterpret_cast<const uint8_t*>(hit);
        p->target = *reinterpret_cast<void* const*>(target);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return p->bufW > 0 && p->bufH > 0;
}

// While the cursor menu is open, every kSelfCheckPeriod frames: casts the
// cursor through the projected shapes the way Pick_ScreenUV does and logs
// the distance to the game's own pick, in menu-target pixels. The game's
// target geometry is preferred when it is one of the tagged shapes.
void SelfCheck(const std::vector<Tag>& tags, uint32_t srcW, uint32_t srcH) {
    if (!LoadingMenuWatch::CursorOpen() || (g_s.frame % kSelfCheckPeriod) != 0) return;
    GamePick gp = {};
    if (!ReadGamePick(&gp)) return;
    const float px = (float)gp.cursorX / (float)gp.bufW;
    const float py = 1.0f - (float)gp.cursorY / (float)gp.bufH;
    bool targetTagged = false, anyShape = false;
    for (const Tag& t : tags) {
        const bool drawable = t.geo && t.mode == R::kModePooledMenu;
        anyShape |= drawable;
        targetTagged |= drawable && t.shape == gp.target;
    }
    if (!anyShape) return;
    float bestT = 3.0e38f, u = 0.0f, v = 0.0f;
    const Tag* hitTag = nullptr;
    for (const Tag& t : tags) {
        if (t.mode != R::kModePooledMenu || !t.geo) continue;
        if (targetTagged && t.shape != gp.target) continue;
        void* camera = t.camera;
        if (t.under == Under::FirstPerson) camera = ReadGlobalPtr(GameAddr::Rend1stPersonCamera);
        if (t.under == Under::World) camera = ReadGlobalPtr(GameAddr::RendMainCamera);
        CameraView cam;
        float o[3], d[3];
        if (!ReadCamera(camera, &cam) || !CameraRay(cam, px, py, o, d)) continue;
        if (PickTag(t, o, d, &bestT, &u, &v)) hitTag = &t;
    }
    char game[48], ours[48], dist[24];
    if (gp.uvValid) snprintf(game, sizeof(game), "(%.4f, %.4f)", gp.u, gp.v);
    else snprintf(game, sizeof(game), "miss");
    if (hitTag) snprintf(ours, sizeof(ours), "(%.4f, %.4f)", u, v);
    else snprintf(ours, sizeof(ours), "miss");
    if (gp.uvValid && hitTag) {
        const float du = (u - gp.u) * (float)srcW, dv = (v - gp.v) * (float)srcH;
        snprintf(dist, sizeof(dist), "%.1fpx", std::sqrt(du * du + dv * dv));
    } else {
        snprintf(dist, sizeof(dist), "n/a");
    }
    _MESSAGE("FO4RemixPlugin: [MenuProj] pick game=%s ours=%s d=%s (cursor %d,%d of %dx%d, game hit=%u, "
             "shape \"%s\" under=%s, target %s, menu target %ux%u)", game, ours, dist, gp.cursorX,
             gp.cursorY, gp.bufW, gp.bufH, (unsigned)gp.hit, hitTag ? hitTag->shapeName : "",
             hitTag ? UnderName(hitTag->under) : "-",
             targetTagged ? "tagged" : (gp.target ? "not tagged" : "none"), srcW, srcH);
}

// ---- GPU ----

// Coverage: opaque where a triangle is drawn; a blended shape's alpha is the
// brightest channel (the menu is bright glyphs on black). The menu target
// holds premultiplied color, so the color goes out unchanged.
constexpr char kShaderSrc[] = R"HLSL(
Texture2D<float4> gSrc : register(t0);
SamplerState gSamp : register(s0);
struct VSIn { float4 pos : POSITION; float2 uv : TEXCOORD0; float opaque : TEXCOORD1; };
struct VSOut {
    float4 pos : SV_Position;
    float2 uv : TEXCOORD0;
    nointerpolation float opaque : TEXCOORD1;
};
VSOut VSMain(VSIn i) {
    VSOut o;
    o.pos = i.pos;
    o.uv = i.uv;
    o.opaque = i.opaque;
    return o;
}
float4 PSMain(VSOut i) : SV_Target {
    float3 c = gSrc.Sample(gSamp, i.uv).rgb;
    float a = i.opaque > 0.5 ? 1.0 : max(c.r, max(c.g, c.b));
    return float4(c, a);
}
)HLSL";

using PFN_D3DCompile = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*,
                                        ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT,
                                        ID3DBlob**, ID3DBlob**);

bool EnsurePipeline(ID3D11Device* device) {
    if (g_s.pipeTried && g_s.device == device) return g_s.pipeOk;
    g_s.pipeTried = true;
    g_s.pipeOk = false;
    g_s.device = device;
    g_s.vs.Reset(); g_s.ps.Reset(); g_s.layout.Reset(); g_s.sampler.Reset(); g_s.raster.Reset();
    g_s.ctxState.Reset(); g_s.vb.Reset(); g_s.vbVerts = 0;
    g_s.outTex.Reset(); g_s.outRtv.Reset(); g_s.outW = g_s.outH = 0;
    g_s.srcCopy.Reset(); g_s.srcSrv.Reset(); g_s.srcW = g_s.srcH = 0;
    g_s.targetsFailed = false;
    HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll");
    auto compile = dc ? reinterpret_cast<PFN_D3DCompile>(GetProcAddress(dc, "D3DCompile")) : nullptr;
    if (!compile) {
        _MESSAGE("FO4RemixPlugin: [MenuProj] D3DCompile unavailable -- menus show as panels");
        return false;
    }
    ComPtr<ID3DBlob> vsb, psb, err;
    if (FAILED(compile(kShaderSrc, sizeof(kShaderSrc) - 1, "fo4remix_menu_projector", nullptr, nullptr,
                       "VSMain", "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vsb, &err)) ||
        FAILED(compile(kShaderSrc, sizeof(kShaderSrc) - 1, "fo4remix_menu_projector", nullptr, nullptr,
                       "PSMain", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &psb, &err))) {
        _MESSAGE("FO4RemixPlugin: [MenuProj] shader compile failed: %s -- menus show as panels",
                 err ? (const char*)err->GetBufferPointer() : "?");
        return false;
    }
    const D3D11_INPUT_ELEMENT_DESC il[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 1, DXGI_FORMAT_R32_FLOAT, 0, 24, D3D11_INPUT_PER_VERTEX_DATA, 0 },
    };
    D3D11_SAMPLER_DESC sd = {};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    D3D11_RASTERIZER_DESC rd = {};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    if (FAILED(device->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &g_s.vs)) ||
        FAILED(device->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &g_s.ps)) ||
        FAILED(device->CreateInputLayout(il, 3, vsb->GetBufferPointer(), vsb->GetBufferSize(), &g_s.layout)) ||
        FAILED(device->CreateSamplerState(&sd, &g_s.sampler)) ||
        FAILED(device->CreateRasterizerState(&rd, &g_s.raster))) {
        _MESSAGE("FO4RemixPlugin: [MenuProj] pipeline creation failed -- menus show as panels");
        return false;
    }
    // Private context state: the pass swaps it in and the engine's bindings
    // come back untouched.
    ComPtr<ID3D11Device1> dev1;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dev1)))) {
        _MESSAGE("FO4RemixPlugin: [MenuProj] no ID3D11Device1 -- menus show as panels");
        return false;
    }
    const D3D_FEATURE_LEVEL fl = device->GetFeatureLevel();
    D3D_FEATURE_LEVEL chosen = fl;
    if (FAILED(dev1->CreateDeviceContextState(0, &fl, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device),
                                              &chosen, &g_s.ctxState))) {
        _MESSAGE("FO4RemixPlugin: [MenuProj] CreateDeviceContextState failed -- menus show as panels");
        return false;
    }
    g_s.pipeOk = true;
    return true;
}

// The typeless format a source of `f` is copied into, and the view format
// it is sampled with; false for formats the pass does not take.
bool CopyFormats(DXGI_FORMAT f, DXGI_FORMAT* copy, DXGI_FORMAT* view) {
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        *copy = DXGI_FORMAT_R8G8B8A8_TYPELESS;
        *view = DXGI_FORMAT_R8G8B8A8_UNORM;
        return true;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        *copy = DXGI_FORMAT_B8G8R8A8_TYPELESS;
        *view = DXGI_FORMAT_B8G8R8A8_UNORM;
        return true;
    default:
        return false;
    }
}

bool EnsureTargets(ID3D11Device* device, const D3D11_TEXTURE2D_DESC& src, uint32_t outW, uint32_t outH) {
    DXGI_FORMAT copyFmt, viewFmt;
    if (!CopyFormats(src.Format, &copyFmt, &viewFmt) || src.SampleDesc.Count != 1 || src.ArraySize != 1) {
        if (g_s.loggedBadFormat != src.Format) {
            g_s.loggedBadFormat = src.Format;
            _MESSAGE("FO4RemixPlugin: [MenuProj] menu target %ux%u fmt=%u samples=%u is not a "
                     "single-sample 8-bit RGBA target -- it shows as a panel", src.Width, src.Height,
                     (unsigned)src.Format, src.SampleDesc.Count);
        }
        return false;
    }
    if (g_s.outTex && g_s.outW == outW && g_s.outH == outH && g_s.srcCopy && g_s.srcW == src.Width &&
        g_s.srcH == src.Height && g_s.srcFormat == copyFmt) {
        return true;
    }
    if (g_s.targetsFailed && g_s.outW == outW && g_s.outH == outH && g_s.srcW == src.Width &&
        g_s.srcH == src.Height && g_s.srcFormat == copyFmt) {
        return false;
    }
    g_s.outTex.Reset(); g_s.outRtv.Reset(); g_s.srcCopy.Reset(); g_s.srcSrv.Reset();
    g_s.outW = outW; g_s.outH = outH;
    g_s.srcW = src.Width; g_s.srcH = src.Height; g_s.srcFormat = copyFmt;
    g_s.targetsFailed = true;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = outW;
    td.Height = outH;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    D3D11_TEXTURE2D_DESC cd = td;
    cd.Width = src.Width;
    cd.Height = src.Height;
    cd.Format = copyFmt;
    cd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SHADER_RESOURCE_VIEW_DESC vd = {};
    vd.Format = viewFmt;
    vd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    vd.Texture2D.MipLevels = 1;
    if (FAILED(device->CreateTexture2D(&td, nullptr, &g_s.outTex)) ||
        FAILED(device->CreateRenderTargetView(g_s.outTex.Get(), nullptr, &g_s.outRtv)) ||
        FAILED(device->CreateTexture2D(&cd, nullptr, &g_s.srcCopy)) ||
        FAILED(device->CreateShaderResourceView(g_s.srcCopy.Get(), &vd, &g_s.srcSrv))) {
        _MESSAGE("FO4RemixPlugin: [MenuProj] targets %ux%u / %ux%u could not be created -- menus "
                 "show as panels", outW, outH, src.Width, src.Height);
        g_s.outTex.Reset(); g_s.outRtv.Reset(); g_s.srcCopy.Reset(); g_s.srcSrv.Reset();
        return false;
    }
    g_s.targetsFailed = false;
    _MESSAGE("FO4RemixPlugin: [MenuProj] layer %ux%u, menu target %ux%u fmt=%u", outW, outH,
             src.Width, src.Height, (unsigned)src.Format);
    return true;
}

bool EnsureVertexBuffer(ID3D11Device* device, uint32_t verts) {
    if (g_s.vb && g_s.vbVerts >= verts) return true;
    uint32_t n = 1024;
    while (n < verts) n *= 2;
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = n * (UINT)sizeof(Vertex);
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    g_s.vb.Reset();
    g_s.vbVerts = 0;
    if (FAILED(device->CreateBuffer(&bd, nullptr, &g_s.vb))) return false;
    g_s.vbVerts = n;
    return true;
}

bool RunPass(ID3D11DeviceContext* ctx, ID3D11Texture2D* source, const std::vector<Vertex>& verts) {
    ComPtr<ID3D11DeviceContext1> ctx1;
    if (FAILED(ctx->QueryInterface(IID_PPV_ARGS(&ctx1)))) return false;
    RasterSuppress::PluginDrawScope pluginDraw;
    D3D11_MAPPED_SUBRESOURCE m = {};
    if (FAILED(ctx->Map(g_s.vb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return false;
    std::memcpy(m.pData, verts.data(), verts.size() * sizeof(Vertex));
    ctx->Unmap(g_s.vb.Get(), 0);
    ctx->CopyResource(g_s.srcCopy.Get(), source);

    ComPtr<ID3DDeviceContextState> prev;
    ctx1->SwapDeviceContextState(g_s.ctxState.Get(), &prev);
    ctx1->ClearState();
    const float zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    ctx1->ClearRenderTargetView(g_s.outRtv.Get(), zero);
    ID3D11RenderTargetView* rtv = g_s.outRtv.Get();
    ctx1->OMSetRenderTargets(1, &rtv, nullptr);
    D3D11_VIEWPORT vp = { 0.0f, 0.0f, (float)g_s.outW, (float)g_s.outH, 0.0f, 1.0f };
    ctx1->RSSetViewports(1, &vp);
    ctx1->RSSetState(g_s.raster.Get());
    ctx1->IASetInputLayout(g_s.layout.Get());
    ctx1->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11Buffer* vb = g_s.vb.Get();
    const UINT stride = sizeof(Vertex), offset = 0;
    ctx1->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
    ctx1->VSSetShader(g_s.vs.Get(), nullptr, 0);
    ctx1->PSSetShader(g_s.ps.Get(), nullptr, 0);
    ID3D11SamplerState* samp = g_s.sampler.Get();
    ctx1->PSSetSamplers(0, 1, &samp);
    ID3D11ShaderResourceView* srv = g_s.srcSrv.Get();
    ctx1->PSSetShaderResources(0, 1, &srv);
    ctx1->Draw((UINT)verts.size(), 0);
    ID3D11ShaderResourceView* nullSrv = nullptr;
    ctx1->PSSetShaderResources(0, 1, &nullSrv);
    ID3D11RenderTargetView* nullRtv = nullptr;
    ctx1->OMSetRenderTargets(1, &nullRtv, nullptr);
    ctx1->SwapDeviceContextState(prev.Get(), nullptr);
    return true;
}

}  // namespace

void Install() {
    static bool s_done = false;
    if (s_done) return;
    s_done = true;
    if (!R::ScreenFieldsKnown()) {
        _MESSAGE("FO4RemixPlugin: [MenuProj] SKIP: the Interface3D renderer fields are known for game "
                 "%s only (running %s); menus on screen meshes show as panels",
                 R::kScreenFieldsVersions, GameAddr::GameVersionText());
        return;
    }
    if (!GameAddr::Addr(GameAddr::Interface3D_TagScreenShape)) {
        _MESSAGE("FO4RemixPlugin: [MenuProj] SKIP: the MenuProj addresses did not pass the address "
                 "check ([AddrCheck]); menus on screen meshes show as panels");
        return;
    }
    void* original = nullptr;
    if (!HookChain::HookEntry(GameAddr::Interface3D_TagScreenShape,
                              reinterpret_cast<void*>(&hkTagScreenShape), &original,
                              { "MenuProj", "Interface3D_TagScreenShape",
                                "[Overlay] MenuScreenProjector" })) {
        _MESSAGE("FO4RemixPlugin: [MenuProj] hook FAILED (RVA 0x%08X)",
                 (unsigned)GameAddr::Rva(GameAddr::Interface3D_TagScreenShape));
        return;
    }
    g_original = reinterpret_cast<TagFn>(original);
    g_hooked = true;
    _MESSAGE("FO4RemixPlugin: [MenuProj] hooked the Interface3D screen-shape tag (RVA 0x%08X); "
             "MenuScreenProjector=%d", (unsigned)GameAddr::Rva(GameAddr::Interface3D_TagScreenShape),
             g_config.menuScreenProjector ? 1 : 0);
}

void OnPresent() {
    if (!g_hooked) return;
    std::lock_guard<std::mutex> lk(g_s.mx);
    // A frame in which the renderer did not tag its screen (its offscreen pass
    // did not run) keeps the last tags for up to two presents, so the menu
    // does not drop to the panel for a frame.
    if (!g_s.frameTags.empty() || ++g_s.heldFrames > 2) {
        g_s.presentTags.swap(g_s.frameTags);
        g_s.frameTags.clear();
        g_s.heldFrames = 0;
    }
    ++g_s.frame;
    if ((g_s.frame % 600) != 0) return;
    for (auto it = g_s.cache.begin(); it != g_s.cache.end();) {
        if (g_s.frame - it->second.lastFrame > kCacheTtlFrames) {
            it = g_s.cache.erase(it);
        } else {
            ++it;
        }
    }
    if (g_s.tagsInPeriod == 0 && g_s.drawnFrames == 0 && g_s.emptyFrames == 0) return;
    _MESSAGE("FO4RemixPlugin: [MenuProj] last 600 frames: %u screen-shape tag(s); projected %u "
             "frame(s) (%u triangles on screen), %u frame(s) with a menu target but nothing on "
             "screen (panel)", g_s.tagsInPeriod, g_s.drawnFrames, g_s.trianglesOnScreen,
             g_s.emptyFrames);
    g_s.tagsInPeriod = g_s.drawnFrames = g_s.emptyFrames = g_s.trianglesOnScreen = 0;
}

bool Draw(ID3D11Device* device, ID3D11DeviceContext* ctx, ID3D11Texture2D* source,
          uint32_t outW, uint32_t outH) {
    if (!g_hooked || !g_config.menuScreenProjector || !device || !ctx || !source || !outW || !outH) {
        return false;
    }
    std::vector<Tag> tags;
    {
        std::lock_guard<std::mutex> lk(g_s.mx);
        tags = g_s.presentTags;
    }
    std::vector<Vertex> verts;
    uint32_t onScreen = 0;
    for (const Tag& t : tags) {
        if (t.mode != R::kModePooledMenu || !t.geo) continue;
        void* camera = t.camera;
        if (t.under == Under::FirstPerson) camera = ReadGlobalPtr(GameAddr::Rend1stPersonCamera);
        if (t.under == Under::World) camera = ReadGlobalPtr(GameAddr::RendMainCamera);
        CameraView cam;
        if (!ReadCamera(camera, &cam)) continue;
        onScreen += ProjectTag(t, cam, verts);
    }
    D3D11_TEXTURE2D_DESC sd = {};
    source->GetDesc(&sd);
    SelfCheck(tags, sd.Width, sd.Height);
    if (onScreen == 0 || verts.empty()) {
        ++g_s.emptyFrames;
        return false;
    }
    if (!EnsurePipeline(device) || !EnsureTargets(device, sd, outW, outH) ||
        !EnsureVertexBuffer(device, (uint32_t)verts.size()) || !RunPass(ctx, source, verts)) {
        ++g_s.emptyFrames;
        return false;
    }
    PresentHook::AddCapturedUiLayer(g_s.outTex.Get());
    ++g_s.drawnFrames;
    g_s.trianglesOnScreen += onScreen;
    if (!g_s.loggedFirstDraw) {
        g_s.loggedFirstDraw = true;
        _MESSAGE("FO4RemixPlugin: [MenuProj] first projection: %u triangle(s) on screen from %u "
                 "shape(s), composited as UI layer %p (%ux%u)", onScreen, (unsigned)tags.size(),
                 (void*)g_s.outTex.Get(), outW, outH);
    }
    return true;
}

}  // namespace MenuScreenProjector
