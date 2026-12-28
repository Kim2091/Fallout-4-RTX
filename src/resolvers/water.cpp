#include "water.h"
#include "water_medium.h"
#include "wave_field.h"

#include "../bs_extraction.h"
#include "../semantic_capture.h"
#include "../remix_api.h"
#include "../remix_renderer.h"
#include "../config.h"
#include "../fo4_diagnostics.h"
#include "../camera.h"
#include "../alpha_census.h"  // [Diagnostics] material census
#include "f4se/NiObjects.h"
#include "f4se/BSGeometry.h"
#include "f4se/NiMaterials.h"  // BSWaterShaderMaterial
#include "f4se/NiProperties.h" // BSShaderProperty (live material re-fetch)
#include "f4se/PluginAPI.h"  // _MESSAGE
#include "../game_addresses.h"  // TESWaterSystem, water height lookup
#include "../layout/tes.h"
#include "../layout/tes_water_system.h"
#include "lighting_static.h"  // for Resolvers::Trace

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace Resolvers {
namespace Water {

// Sentinel hash for the synthetic 1x1 RGBA8 blue diffuse texture. Stable
// across runs so toolkit USD replacement targets a known hash. All water
// drawables share this same texture handle (refcounted in g_textureHandles).
constexpr uint64_t kSyntheticDiffuseHash = 0xFA11FA11FA11FA11ULL;
constexpr uint64_t kWaveFieldHash        = 0x5741564546494C44ULL;  // 'WAVEFILD'

namespace {

// [Water] CalmWaves: the wave field as a texture, null until a thread of its own has made it (a
// tenth of a second). Both are never freed: the game may end while the thread still works.
std::shared_ptr<const ExtractedTexture> WaveFieldTexture() {
    static std::atomic<const std::shared_ptr<const ExtractedTexture>*> s_made{nullptr};
    static std::atomic<bool> s_started{false};
    if (const auto* made = s_made.load(std::memory_order_acquire)) return *made;
    if (!s_started.exchange(true, std::memory_order_relaxed)) {
        // The second sample is a swell of its own, so it needs no extra blur (New Vegas RTX sets this too).
        RemixRenderer::QueueConfigVariable("rtx.translucentMaterial.animatedWaterSecondaryNormalLodBias", "0");
        std::thread([] {
            WaveFieldMap map = BuildWaveField();
            auto tex = std::make_shared<ExtractedTexture>();
            tex->hash = kWaveFieldHash;
            tex->width = tex->height = map.size;
            tex->mipLevels = map.mips;
            tex->dxgiFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
            tex->pixels = std::move(map.rgba);
            s_made.store(new std::shared_ptr<const ExtractedTexture>(std::move(tex)), std::memory_order_release);
        }).detach();
    }
    return nullptr;
}

// ---- Water form layer parameters (BSWaterShaderMaterial) ----
// F4SE layout: kNormalsScroll1 (+0x108) = layer 1 xy, layer 2 zw;
// kNormalsScroll2 (+0x118) = layer 3 xy; kNormalsScale (+0x128) and
// kNormalsAmplitude (+0x138) = layers 1..3 in xyz. Semantics: see
// the research notes.
struct LayerParams {
    float scroll[3][2] = {};
    float scale[3]     = {};
    float amplitude[3] = {};
};

float Finite(float v) { return std::isfinite(v) ? v : 0.0f; }

LayerParams ReadLayerParams(const BSWaterShaderMaterial& m) {
    LayerParams p;
    p.scroll[0][0] = Finite(m.kNormalsScroll1.r);
    p.scroll[0][1] = Finite(m.kNormalsScroll1.g);
    p.scroll[1][0] = Finite(m.kNormalsScroll1.b);
    p.scroll[1][1] = Finite(m.kNormalsScroll1.a);
    p.scroll[2][0] = Finite(m.kNormalsScroll2.r);
    p.scroll[2][1] = Finite(m.kNormalsScroll2.g);
    p.scale[0]     = Finite(m.kNormalsScale.r);
    p.scale[1]     = Finite(m.kNormalsScale.g);
    p.scale[2]     = Finite(m.kNormalsScale.b);
    p.amplitude[0] = Finite(m.kNormalsAmplitude.r);
    p.amplitude[1] = Finite(m.kNormalsAmplitude.g);
    p.amplitude[2] = Finite(m.kNormalsAmplitude.b);
    return p;
}

// Fallback when neither the ini nor the water form gives a usable size.
constexpr float kDefaultTileSize = 1024.0f;

// Form scale value -> world units per tile. The WATR noise layers author
// "UV Scale" in world units per tile (Fallout4.esm: 145..3333, e.g. the
// Sanctuary creek 870/870/362); accept a reciprocal encoding too.
float LayerScaleToTile(float s) { return s >= 1.0f ? s : 1.0f / s; }

// World units per tile of normal layer `i`, or 0 when the form value is
// unusable.
float LayerTileSize(const LayerParams& p, int i) {
    const float s = p.scale[i];
    if (!(s > 0.0f)) return 0.0f;
    const float tile = LayerScaleToTile(s);
    return (tile >= 16.0f && tile <= 65536.0f) ? tile : 0.0f;
}

float PrimaryTileSize(const LayerParams& p) {
    if (g_config.waterUvTileSize > 0.0f) return g_config.waterUvTileSize;
    const float t = LayerTileSize(p, 0);
    return t > 0.0f ? t : kDefaultTileSize;
}

// ---- UV diagnostics + world-planar UVs ----
struct UvStats {
    bool  hasUVs = false;
    float minU = 0.0f, maxU = 0.0f, minV = 0.0f, maxV = 0.0f;
    float minX = 0.0f, maxX = 0.0f, minY = 0.0f, maxY = 0.0f;  // local positions
};

UvStats MeasureUvs(const std::vector<remixapi_HardcodedVertex>& verts, uint64_t vertexDesc) {
    UvStats s;
    s.hasUVs = (vertexDesc & BSGeometry::kFlag_UVs) != 0;
    if (verts.empty()) return s;
    s.minU = s.maxU = verts[0].texcoord[0];
    s.minV = s.maxV = verts[0].texcoord[1];
    s.minX = s.maxX = verts[0].position[0];
    s.minY = s.maxY = verts[0].position[1];
    for (const auto& v : verts) {
        s.minU = (std::min)(s.minU, v.texcoord[0]); s.maxU = (std::max)(s.maxU, v.texcoord[0]);
        s.minV = (std::min)(s.minV, v.texcoord[1]); s.maxV = (std::max)(s.maxV, v.texcoord[1]);
        s.minX = (std::min)(s.minX, v.position[0]); s.maxX = (std::max)(s.maxX, v.position[0]);
        s.minY = (std::min)(s.minY, v.position[1]); s.maxY = (std::max)(s.maxY, v.position[1]);
    }
    return s;
}

// Texcoords from the vertex's Bethesda world XY, the mapping the game's
// water shader uses for its normal layers. Adjacent water shapes therefore
// tile seamlessly, the tiling has the world-space size the form asks for,
// and the UV gradient is non-degenerate everywhere, so the runtime's
// UV-derived tangent frame is valid. An integer tile offset (from the shape
// origin) keeps the float values small; whole tiles do not change a
// wrapping texture's lookup. Engine convention: world = v * rot * s + t
// (row-vector, see BuildRemixTransform).
void ApplyWorldPlanarUvs(std::vector<remixapi_HardcodedVertex>& verts,
                         const NiTransform& xf, float tile) {
    const float inv = 1.0f / tile;
    const float offU = std::floor(xf.pos.x * inv);
    const float offV = std::floor(xf.pos.y * inv);
    const float s = xf.scale;
    for (auto& v : verts) {
        const float lx = v.position[0] * s, ly = v.position[1] * s, lz = v.position[2] * s;
        const float wx = lx * xf.rot.data[0][0] + ly * xf.rot.data[1][0] + lz * xf.rot.data[2][0] + xf.pos.x;
        const float wy = lx * xf.rot.data[0][1] + ly * xf.rot.data[1][1] + lz * xf.rot.data[2][1] + xf.pos.y;
        // Relative to the shape origin before scaling, so large world
        // coordinates lose no precision.
        v.texcoord[0] = (wx - xf.pos.x) * inv + (xf.pos.x * inv - offU);
        v.texcoord[1] = (wy - xf.pos.y) * inv + (xf.pos.y * inv - offV);
    }
}

// ---- BSWaterShaderProperty flags (+0x70; static RE, the research notes) ----
// Same bits as the NIF's water-shader flags. 0x1 = wading/displacement
// quad (the per-actor ripple-simulation clones of Water2048.nif, drawn into
// the displacement target, not a visible surface), 0x2 = LOD water (terrain
// LOD chunk children), 0x100 = Vertex UV (shader uses the mesh UVs; clear on
// every stock water mesh, which then get world-space UVs).
constexpr uintptr_t kOffWaterPropFlags = 0x70;
constexpr uint32_t  kWaterFlagDisplacement = 0x1;
constexpr uint32_t  kWaterFlagLod          = 0x2;
constexpr uint32_t  kWaterFlagVertexUV     = 0x100;

uint32_t ReadWaterPropertyFlags(NiProperty* prop) {
    uint32_t v = 0;
    if (prop) {
        std::memcpy(&v, reinterpret_cast<const uint8_t*>(prop) + kOffWaterPropFlags, sizeof(v));
    }
    return v;
}

// ---- LOD water ----
// 0x1407D0EF0 builds a BSWaterShaderProperty (flag 0x2) for every child of a
// terrain LOD chunk's water node, under the level roots "4"/"8"/"16"/"32".
// The level root is a few parents up; look for it by name.
const char* NodeName(void* node) {
    return node ? static_cast<NiAVObject*>(node)->m_name.c_str() : nullptr;
}

float LodLevelFromAncestors(NiAVObject* leaf) {
    NiAVObject* n = leaf;
    for (int depth = 0; depth < 6 && n; ++depth) {
        n = reinterpret_cast<NiAVObject*>(n->m_parent);  // NiNode derives from NiAVObject
        const char* nm = n ? n->m_name.c_str() : nullptr;
        if (!nm) continue;
        if (std::strcmp(nm, "4") == 0)  return 4.0f;
        if (std::strcmp(nm, "8") == 0)  return 8.0f;
        if (std::strcmp(nm, "16") == 0) return 16.0f;
        if (std::strcmp(nm, "32") == 0) return 32.0f;
    }
    return 0.0f;
}

// Beth-world XY bounds of the shape (its footprint for the chunk filters).
void WorldXYBounds(const std::vector<remixapi_HardcodedVertex>& verts, const NiTransform& xf,
                   float& minX, float& minY, float& maxX, float& maxY) {
    minX = minY = 1.0e30f;
    maxX = maxY = -1.0e30f;
    const float s = xf.scale;
    for (const auto& v : verts) {
        const float lx = v.position[0] * s, ly = v.position[1] * s, lz = v.position[2] * s;
        const float wx = lx * xf.rot.data[0][0] + ly * xf.rot.data[1][0] + lz * xf.rot.data[2][0] + xf.pos.x;
        const float wy = lx * xf.rot.data[0][1] + ly * xf.rot.data[1][1] + lz * xf.rot.data[2][1] + xf.pos.y;
        minX = (std::min)(minX, wx); maxX = (std::max)(maxX, wx);
        minY = (std::min)(minY, wy); maxY = (std::max)(maxY, wy);
    }
}

// ---- LOD water cut ([Culling] LodEngineResidency) ----
// Leaves out of mesh.indices what the engine does not draw of a LOD water
// shape and records the signature on state.segMaskSubmitted (Tick compares
// it with the live one and asks for a shadow resolve when they differ):
//   chunkKind 2 (segmented): the hidden per-cell segments, exactly as the
//     lighting resolver does for object LOD (index ranges map straight onto
//     the parsed index buffer; any misfit: sent whole). With no segment
//     hidden, the loaded-area cut of object LOD ([Culling]
//     LodCoverLoadedArea): triangles whose centroid lies inside the
//     loaded-area rectangle.
//   chunkKind 1: triangles whose centroid lies inside the attached grid.
// Everything hidden (or a misfit) sends the shape whole: the chain verdict
// or the loaded-area cut (lodCutEmpty) hides it, and it is right again when
// the cells detach.
void ApplyLodCut(SemanticCapture::DrawableState& state, BSTriShape* tri, ExtractedMesh& mesh) {
    const uint64_t prev = state.segMaskSubmitted;
    state.segMaskSubmitted = 0;
    state.lodCutEmpty = false;
    if (!g_config.cullingLodEngineResidency) {
        if (prev != 0) mesh.geometryChanged = true;
        return;
    }
    const size_t nIdx = mesh.indices.size();
    if (state.chunkKind == 2 && state.chunkSegmented) {
        static std::vector<std::pair<uint32_t, uint32_t>> s_visible;  // game thread only
        const uint64_t sig = SemanticCapture::LodSegmentVisibleRanges(tri, s_visible);
        if (sig != 0 && !s_visible.empty() && nIdx == (size_t)tri->numTriangles * 3u) {
            std::vector<uint32_t> kept;
            kept.reserve(nIdx);
            bool ok = true;
            for (const auto& r : s_visible) {
                const size_t first = r.first;
                const size_t count = (size_t)r.second * 3u;
                if (first % 3 != 0 || first + count > nIdx) { ok = false; break; }
                kept.insert(kept.end(), mesh.indices.begin() + first,
                            mesh.indices.begin() + first + count);
            }
            if (ok && !kept.empty()) mesh.indices.swap(kept);
        }
        state.segMaskSubmitted = sig;
        if (sig == 0) {
            float rect[4] = {};
            const uint64_t cut = SemanticCapture::ObjectLodCut(state, tri, rect);
            if (cut != 0) {
                state.lodCutEmpty =
                    !SemanticCapture::CutTrianglesInRect(tri->m_worldTransform, mesh, rect);
            }
            state.segMaskSubmitted = cut;
        }
    } else if (state.chunkKind == 1 && state.chunkExtent > 0.0f) {
        float rect[4] = {};
        const uint64_t sig = SemanticCapture::TerrainLodCut(state, rect);
        if (sig != 0) SemanticCapture::CutTrianglesInRect(tri->m_worldTransform, mesh, rect);
        state.segMaskSubmitted = sig;
    }
    if (state.segMaskSubmitted != prev) mesh.geometryChanged = true;
    static std::atomic<int> s_logs{0};
    if (state.segMaskSubmitted != 0 && s_logs.fetch_add(1, std::memory_order_relaxed) < 16) {
        _MESSAGE("FO4RemixPlugin: [Water] LOD cut kind=%u segmented=%d sig=%016llX "
                 "indices %zu -> %zu",
                 (unsigned)state.chunkKind, state.chunkSegmented ? 1 : 0,
                 (unsigned long long)state.segMaskSubmitted, nIdx, mesh.indices.size());
    }
}

// ---- Animation sync ----
// The runtime animates every AnimatedWater translucent surface with one
// global pair of samples (rtx.translucentMaterial.animatedWater*). FO4 keeps
// no scroll SPEED on the material: kNormalsScroll1/2 are per-layer offsets
// the water system accumulates every frame (0x1407EB620:
// offset_i += sincos(windDir_i) * windSpeed_i * dt, wrapped to [0,1)), in
// units of each layer's own tiling. Tick measures their rate on the most
// recently resolved (per-form, long-lived) material and hands the runtime
// layer 1 -> primary velocity, layer 2 -> secondary velocity + UV scale
// (layer 1 tile / layer 2 tile, the runtime's animatedWaterSecondaryNormalScale).
struct AnimTarget {
    bool  valid = false;
    float primary[2] = {};
    float secondary[2] = {};
    float secondaryScale = 1.0f;
};

struct AnimSource {
    const void* mat = nullptr;     // BSWaterShaderMaterial (form-cached, lives with the form)
    float secondaryScale = 1.0f;
};

std::mutex g_animMutex;
AnimSource g_animSource;           // guarded by g_animMutex
std::atomic<uint64_t> g_waterShapesLogged{0};

void NoteWaterMaterial(const LayerParams& p, float tile, const BSWaterShaderMaterial* mat,
                       bool isLod) {
    // LOD water carries a default-constructed material: no form scroll/scale.
    const float tile2 = LayerTileSize(p, 1);
    if (!isLod && LayerTileSize(p, 0) > 0.0f) {
        AnimSource src;
        src.mat = mat;
        src.secondaryScale = tile2 > 0.0f
            ? std::clamp(tile / tile2, 1.0f / 64.0f, 64.0f) : 1.0f;
        std::lock_guard<std::mutex> lk(g_animMutex);
        g_animSource = src;
    }
    // One line per distinct material (capped) -- the in-game check that the
    // form values decode as documented.
    static std::mutex s_seenMutex;
    static std::vector<const void*> s_seen;
    std::lock_guard<std::mutex> lk(s_seenMutex);
    if (s_seen.size() >= 16 ||
        std::find(s_seen.begin(), s_seen.end(), mat) != s_seen.end()) {
        return;
    }
    s_seen.push_back(mat);
    _MESSAGE("FO4RemixPlugin: [Water] material %p lod=%d scale=(%.4g,%.4g,%.4g) "
             "scrollOffsets=(%.4g,%.4g | %.4g,%.4g | %.4g,%.4g) amp=(%.4g,%.4g,%.4g) "
             "-> tile=%.1f layer2Tile=%.1f",
             mat, isLod ? 1 : 0, p.scale[0], p.scale[1], p.scale[2],
             p.scroll[0][0], p.scroll[0][1], p.scroll[1][0], p.scroll[1][1],
             p.scroll[2][0], p.scroll[2][1],
             p.amplitude[0], p.amplitude[1], p.amplitude[2], tile, tile2);
}

// One line per distinct material (capped): the absorption the water gets.
void NoteWaterMedium(const void* mat, const float shallow[3], const float deep[3], float fogDepth,
                     const WaterMedium& m, bool isLod) {
    static std::mutex s_mutex;
    static std::vector<const void*> s_seen;
    std::lock_guard<std::mutex> lk(s_mutex);
    if (s_seen.size() >= 32 || std::find(s_seen.begin(), s_seen.end(), mat) != s_seen.end()) {
        return;
    }
    s_seen.push_back(mat);
    _MESSAGE("FO4RemixPlugin: [Water] medium %p lod=%d shallow=(%.3f,%.3f,%.3f) "
             "deep=(%.3f,%.3f,%.3f) fogDepth=%.0f -> transmittance (%.3f,%.3f,%.3f) over %.0f units%s%s; "
             "red light left after 10/50/200 units: %.2f/%.2f/%.2f",
             mat, isLod ? 1 : 0, shallow[0], shallow[1], shallow[2], deep[0], deep[1], deep[2],
             fogDepth, m.color[0], m.color[1], m.color[2], m.distance,
             m.fallbackColor ? " (no colour: default)" : "",
             m.fallbackDepth ? " (no fog depth: default)" : "",
             WaterTransmittanceAt(m, 0, 10.0f), WaterTransmittanceAt(m, 0, 50.0f),
             WaterTransmittanceAt(m, 0, 200.0f));
}

// SEH-guarded read of kNormalsScroll1 (+0x108, 16 bytes). No C++ objects
// in this frame (required for __try).
bool ReadScrollOffsets(const void* mat, float out[4]) {
    __try {
        std::memcpy(out, reinterpret_cast<const uint8_t*>(mat) + 0x108, 4 * sizeof(float));
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Offset delta across the [0,1) wrap: the per-tick step is far below half
// a tile, so the shortest signed difference is the real one.
float WrappedDelta(float now, float prev) {
    float d = now - prev;
    if (d > 0.5f) d -= 1.0f;
    else if (d < -0.5f) d += 1.0f;
    return d;
}

void LogWaterShape(NiAVObject* obj, BSTriShape* tri, const SemanticCapture::DrawableState& st,
                   const LayerParams& p, float tile, const UvStats& uv, float lodLevel,
                   uint32_t waterFlags, bool worldUVs) {
    const uint64_t n = g_waterShapesLogged.fetch_add(1, std::memory_order_relaxed);
    if (n >= 24 && !g_config.logShapeInfo) return;
    const char* p1 = NodeName(st.parent1);
    const char* p2 = NodeName(st.parent2);
    _MESSAGE("FO4RemixPlugin: [Water] shape #%llu \"%s\" parents=\"%s\"/\"%s\" flags=0x%X lod=%.0f "
             "desc=%016llX nV=%u nT=%u scale=%.3f pos=(%.0f,%.0f,%.0f) "
             "local=[%.0f..%.0f]x[%.0f..%.0f] meshUV(has=%d)=[%.3f..%.3f]x[%.3f..%.3f] "
             "worldUVs=%d tile=%.1f layerScale=(%.4g,%.4g,%.4g)",
             (unsigned long long)n,
             obj->m_name.c_str() ? obj->m_name.c_str() : "",
             p1 ? p1 : "", p2 ? p2 : "", waterFlags, lodLevel,
             (unsigned long long)tri->vertexDesc, (unsigned)tri->numVertices,
             (unsigned)tri->numTriangles, tri->m_worldTransform.scale,
             tri->m_worldTransform.pos.x, tri->m_worldTransform.pos.y,
             tri->m_worldTransform.pos.z,
             uv.minX, uv.maxX, uv.minY, uv.maxY, uv.hasUVs ? 1 : 0,
             uv.minU, uv.maxU, uv.minV, uv.maxV,
             worldUVs ? 1 : 0, tile, p.scale[0], p.scale[1], p.scale[2]);
}

// ---- Underwater camera ([Water] UnderwaterMedium) ----
// TESWaterSystem (*0x1430DDA38; TESWaterSystem_UpdateAndRender 0x1407EC140,
// static 2026-09-27): +0xA8 u8 water system active (the update bails out,
// clearing +0xB0, when 0); +0xB1 u8 = "camera below the water surface",
// rewritten every frame from 0x1407F3340(camera, &waterRef, &height), which
// looks up the water height at the camera (cell water or a placed water
// plane, 0x1404CAB20) and returns camera.z <= height; +0xB8 f32 = that
// height, written only while +0xB1 is set (stale otherwise). The engine
// derives its own underwater fog fraction (0x143E47708) from them.
const GameAddr::Global<uintptr_t> s_waterSystem(GameAddr::TESWaterSystemSingleton);

struct WaterSystemRead {
    bool  valid  = false;  // singleton present and active
    bool  below  = false;  // +0xB1
    float height = 0.0f;   // +0xB8 (meaningful when below)
};

// Water height at a point while the camera is above water (+0xB8 is only
// written while it is below): the engine's own lookup, 0x1404CAB20(cell,
// pos, &height, &waterRefHandle) -> cell water height or a placed water
// plane, -FLT_MAX when the cell has none. Cell: TES+0x58 (interior) or the
// worldspace (TES+0xD8) cell at pos via 0x1405748B0. Game thread only.
using CellWaterHeight_t = char (*)(void* cell, const float* pos, float* outHeight, void* outHandle);
using WorldCellAt_t     = void* (*)(void* worldspace, const float* pos);
const GameAddr::Function<CellWaterHeight_t> s_cellWaterHeight(GameAddr::Cell_GetWaterHeight);
const GameAddr::Function<WorldCellAt_t>     s_worldCellAt(GameAddr::Worldspace_GetCellAt);
const GameAddr::Global<uintptr_t>           s_tesForWater(GameAddr::TESSingleton);

// SEH-guarded; no C++ objects in this frame.
bool WaterHeightAtRaw(uintptr_t tesPP, const float* pos, CellWaterHeight_t heightFn,
                      WorldCellAt_t cellFn, float* out) {
    __try {
        const uintptr_t tes = *reinterpret_cast<const uintptr_t*>(tesPP);
        if (!tes) return false;
        void* cell = *reinterpret_cast<void* const*>(tes + Layout::TES::kInteriorCell);
        if (!cell) {
            void* ws = *reinterpret_cast<void* const*>(tes + Layout::TES::kWorldSpace);
            if (!ws) return false;
            cell = cellFn(ws, pos);
        }
        if (!cell) return false;
        float h = -3.4028235e38f;
        uint64_t handle = 0;
        heightFn(cell, pos, &h, &handle);
        *out = h;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// SEH-guarded; no C++ objects in this frame.
bool ReadWaterSystemRaw(uintptr_t pp, WaterSystemRead* out) {
    __try {
        const uintptr_t ws = *reinterpret_cast<const uintptr_t*>(pp);
        if (!ws) return false;
        const uint8_t active = *reinterpret_cast<const uint8_t*>(ws + Layout::TESWaterSystem::kActive);
        out->valid  = active != 0;
        out->below  = *reinterpret_cast<const uint8_t*>(ws + Layout::TESWaterSystem::kBelow) != 0;
        out->height = *reinterpret_cast<const float*>(ws + Layout::TESWaterSystem::kHeight);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

}  // namespace

void UnderwaterTick() {
    // Hysteresis: enter only once the engine says the camera is below the
    // surface AND the eye is kEnterDepth under it; leave once the eye is
    // kExitDepth above the last known surface height, or the engine has not
    // said "below" for kAboveTicks ticks (moved off the water body, a
    // teleport, the water system going inactive). The ~5-unit band plus the
    // tick debounce keeps a camera bobbing at the surface from flickering.
    constexpr float    kEnterDepth = 2.0f;
    constexpr float    kExitDepth  = 3.0f;
    constexpr uint32_t kAboveTicks = 20;
    // Surface height pushed to rtx.underwater.surfaceHeight again only when
    // it moves this far (a different water body).
    constexpr float    kHeightEpsilon = 8.0f;

    static bool     s_under = false;
    static bool     s_haveHeight = false;
    static float    s_height = 0.0f;
    static uint32_t s_notBelowTicks = 0;
    static int      s_pushedMedium = -1;   // -1 never pushed, 0 cleared, 1 set
    static float    s_pushedColor[3] = {};
    static float    s_pushedDistance = 0.0f;
    static int      s_pushedEnable = -1;
    static bool     s_havePushedHeight = false;
    static float    s_pushedHeight = 0.0f;

    const bool on = g_config.waterUnderwaterMedium;
    // rtx.underwater.enable follows the setting (the runtime's underwater
    // look applies only to surfaces seen through the camera medium anyway).
    // Untouched until the setting is first on, so a runtime without the
    // option is never written to with it off.
    if ((on ? 1 : 0) != s_pushedEnable && (on || s_pushedEnable == 1)) {
        RemixRenderer::QueueConfigVariable("rtx.underwater.enable", on ? "True" : "False");
        s_pushedEnable = on ? 1 : 0;
    }
    if (!on) {
        if (s_pushedMedium == 1) {
            RemixRenderer::QueueCameraMedium(false, nullptr, 0.0f);
            s_pushedMedium = 0;
        }
        s_under = false;
        s_notBelowTicks = 0;
        return;
    }

    WaterSystemRead ws;
    void* pp = s_waterSystem.GetPtr();
    const bool read = pp && ReadWaterSystemRaw(reinterpret_cast<uintptr_t>(pp), &ws);
    const bool engineBelow = read && ws.valid && ws.below && std::isfinite(ws.height);
    if (engineBelow) {
        s_height = ws.height;
        s_haveHeight = true;
    }
    const CameraState cam = Camera::Get();
    const float eyeZ = cam.rawPos[2];
    const float depth = (s_haveHeight && cam.valid) ? s_height - eyeZ : -1.0e9f;

    const bool wasUnder = s_under;
    if (!s_under) {
        if (engineBelow && depth >= kEnterDepth) s_under = true;
        s_notBelowTicks = 0;
    } else {
        s_notBelowTicks = engineBelow ? 0 : s_notBelowTicks + 1;
        if (!read || !ws.valid || !cam.valid || depth <= -kExitDepth ||
            s_notBelowTicks >= kAboveTicks) {
            s_under = false;
        }
    }
    if (s_under != wasUnder) {
        static std::atomic<int> s_logs{0};
        if (s_logs.fetch_add(1, std::memory_order_relaxed) < 64) {
            _MESSAGE("FO4RemixPlugin: [Water] underwater %s: eyeZ=%.1f surface=%.1f depth=%.1f "
                     "engineBelow=%d active=%d",
                     s_under ? "ENTER" : "EXIT", eyeZ, s_height, depth,
                     engineBelow ? 1 : 0, (read && ws.valid) ? 1 : 0);
        }
    }

    // Surface height for the runtime's depth murk / caustics
    // (rtx.underwater.surfaceHeight, world units, Z up), pushed only when
    // the water body under the camera changes: under water from the engine
    // (+0xB8); above water (the runtime also darkens a river bed seen from
    // the bank) from the engine's height lookup, every kAboveProbeTicks.
    constexpr uint32_t kAboveProbeTicks = 15;
    static uint32_t s_probeTick = 0;
    if (!s_under && cam.valid && ++s_probeTick >= kAboveProbeTicks) {
        s_probeTick = 0;
        void* tp = s_tesForWater.GetPtr();
        float h = 0.0f;
        if (tp && s_cellWaterHeight && s_worldCellAt && WaterHeightAtRaw(reinterpret_cast<uintptr_t>(tp), cam.rawPos, s_cellWaterHeight,
                                   s_worldCellAt, &h) &&
            std::isfinite(h) && h > -1.0e30f && std::fabs(h) < 1.0e7f) {
            s_height = h;
            s_haveHeight = true;
        }
    }
    if (s_haveHeight && (!s_havePushedHeight || std::fabs(s_height - s_pushedHeight) > kHeightEpsilon)) {
        // The renderer pushes it in render space (relative to the render origin).
        RemixRenderer::SetWaterSurfaceHeight(s_height);
        s_pushedHeight = s_height;
        s_havePushedHeight = true;
    }

    // Camera medium: queued only when the state or the medium settings change.
    const float* col = g_config.waterUnderwaterColor;
    const float dist = g_config.waterUnderwaterDistance;
    const bool paramsChanged = col[0] != s_pushedColor[0] || col[1] != s_pushedColor[1] ||
                               col[2] != s_pushedColor[2] || dist != s_pushedDistance;
    if (s_under && (s_pushedMedium != 1 || paramsChanged)) {
        RemixRenderer::QueueCameraMedium(true, col, dist);
        s_pushedMedium = 1;
        std::memcpy(s_pushedColor, col, sizeof(s_pushedColor));
        s_pushedDistance = dist;
    } else if (!s_under && s_pushedMedium == 1) {
        RemixRenderer::QueueCameraMedium(false, nullptr, 0.0f);
        s_pushedMedium = 0;
    }
}

void Tick() {
    // Measure the tracked material's scroll rate over ~1 s windows and push
    // it to the runtime when it changes (queued; applied on the Remix
    // thread). Game-thread only (called from SemanticCapture::Tick, which
    // also runs the resolvers that update g_animSource).
    using Clock = std::chrono::steady_clock;
    static const void* s_mat = nullptr;
    static float s_prev[4] = {};
    static float s_accum[4] = {};
    static Clock::time_point s_windowStart;
    static bool s_havePrev = false;
    static AnimTarget s_pushed;
    static float s_pushedSpeed = -1.0f;

    if (!g_config.waterSyncAnimation) {
        s_havePrev = false;
        s_pushed.valid = false;  // re-push when turned back on
        return;
    }
    AnimSource src;
    {
        std::lock_guard<std::mutex> lk(g_animMutex);
        src = g_animSource;
    }
    if (!src.mat) return;
    const Clock::time_point now = Clock::now();
    if (src.mat != s_mat) {
        // New material: validate its class once, then restart the window.
        char leaf[64] = "";
        SemanticCapture::GetLeafClassName(const_cast<void*>(src.mat), leaf, sizeof(leaf));
        if (std::strcmp(leaf, "BSWaterShaderMaterial") != 0) {
            std::lock_guard<std::mutex> lk(g_animMutex);
            if (g_animSource.mat == src.mat) g_animSource.mat = nullptr;
            return;
        }
        s_mat = src.mat;
        s_havePrev = false;
    }
    float cur[4];
    if (!ReadScrollOffsets(s_mat, cur)) {
        std::lock_guard<std::mutex> lk(g_animMutex);
        if (g_animSource.mat == s_mat) g_animSource.mat = nullptr;
        s_mat = nullptr;
        return;
    }
    for (float& v : cur) v = std::isfinite(v) ? v : 0.0f;
    if (!s_havePrev) {
        std::memcpy(s_prev, cur, sizeof(s_prev));
        std::memset(s_accum, 0, sizeof(s_accum));
        s_windowStart = now;
        s_havePrev = true;
        return;
    }
    for (int i = 0; i < 4; ++i) {
        s_accum[i] += WrappedDelta(cur[i], s_prev[i]);
        s_prev[i] = cur[i];
    }
    const float elapsed = std::chrono::duration<float>(now - s_windowStart).count();
    if (elapsed < 1.0f) return;

    const bool moved = s_accum[0] != 0.0f || s_accum[1] != 0.0f ||
                       s_accum[2] != 0.0f || s_accum[3] != 0.0f;
    AnimTarget t;
    t.valid = true;
    for (int i = 0; i < 2; ++i) {
        t.primary[i]   = s_accum[i] / elapsed;
        t.secondary[i] = s_accum[2 + i] / elapsed;
    }
    t.secondaryScale = src.secondaryScale;
    std::memset(s_accum, 0, sizeof(s_accum));
    s_windowStart = now;
    // Nothing moved (paused, menu, water not updated this window): keep the
    // last pushed values rather than freezing the water.
    if (!moved) return;

    const float speed = g_config.waterAnimationSpeed;
    auto approx = [](float a, float b) {
        return std::fabs(a - b) <= 0.0005f + 0.05f * std::fabs(b);
    };
    if (s_pushed.valid && speed == s_pushedSpeed &&
        approx(t.primary[0], s_pushed.primary[0]) && approx(t.primary[1], s_pushed.primary[1]) &&
        approx(t.secondary[0], s_pushed.secondary[0]) && approx(t.secondary[1], s_pushed.secondary[1]) &&
        t.secondaryScale == s_pushed.secondaryScale) {
        return;
    }
    char buf[96];
    std::snprintf(buf, sizeof(buf), "%.6f, %.6f", t.primary[0] * speed, t.primary[1] * speed);
    RemixRenderer::QueueConfigVariable("rtx.translucentMaterial.animatedWaterPrimaryNormalMotion", buf);
    std::snprintf(buf, sizeof(buf), "%.6f, %.6f", t.secondary[0] * speed, t.secondary[1] * speed);
    RemixRenderer::QueueConfigVariable("rtx.translucentMaterial.animatedWaterSecondaryNormalMotion", buf);
    std::snprintf(buf, sizeof(buf), "%.6f", t.secondaryScale);
    RemixRenderer::QueueConfigVariable("rtx.translucentMaterial.animatedWaterSecondaryNormalScale", buf);
    static std::atomic<int> s_logs{0};
    if (s_logs.fetch_add(1, std::memory_order_relaxed) < 12) {
        _MESSAGE("FO4RemixPlugin: [Water] animation sync material=%p primary=(%.4f,%.4f) "
                 "secondary=(%.4f,%.4f) secondaryScale=%.3f speed=%.2f",
                 s_mat, t.primary[0], t.primary[1], t.secondary[0], t.secondary[1],
                 t.secondaryScale, speed);
    }
    s_pushed = t;
    s_pushedSpeed = speed;
}

bool TryResolve(SemanticCapture::DrawableState& state,
                uint64_t hash,
                ID3D11Device* device) {
    // Shadow re-resolve (LOD water whose engine segment state changed, see
    // ApplyLodCut): rebuild a SUBMITTED shape in place. Anything else that
    // is already submitted is done.
    const bool shadowResolve = state.submittedToRemix && state.shadowResolveRequested;
    state.shadowResolveRequested = false;
    if (state.submittedToRemix && !shadowResolve) return true;

    Resolvers::Trace::SetStep(Resolvers::Trace::kEntered);

    NiAVObject* obj = static_cast<NiAVObject*>(state.geometry);
    if (!obj) return false;

    BSTriShape* tri = obj->GetAsBSTriShape();
    if (!tri) return false;

    // Skip skinned (out of scope; lighting resolver same).
    if (tri->vertexDesc & BSGeometry::kFlag_Skinned) {
        Resolvers::Trace::SetStep(Resolvers::Trace::kSkinSkipped);
        return false;
    }

    Resolvers::Trace::SetStep(Resolvers::Trace::kCastOK);

    // Re-fetch the water material from the LIVE shader property on every
    // attempt instead of trusting the detour-captured state.material: the
    // engine can swap or free a material between the hot-path capture and a
    // (possibly much later) resolve, and a stale-but-mapped pointer reads as
    // garbage kDeepColor / a dangling spNormalMap01 with nothing to catch it.
    // The lighting resolver re-fetches live for exactly this reason
    // (BsExtraction::GetLightingMaterial). Gate on the RTTI leaf class, not
    // GetFeature(): feature values are build-dependent, the class name isn't.
    BSWaterShaderMaterial* waterMat = nullptr;
    if (NiProperty* prop = tri->shaderProperty) {
        BSShaderMaterial* liveMat =
            static_cast<BSShaderProperty*>(prop)->shaderMaterial;
        if (liveMat) {
            char leaf[64] = "";
            SemanticCapture::GetLeafClassName(liveMat, leaf, sizeof(leaf));
            if (std::strcmp(leaf, "BSWaterShaderMaterial") == 0) {
                waterMat = static_cast<BSWaterShaderMaterial*>(liveMat);
            }
        }
    }
    Resolvers::Trace::SetStep(Resolvers::Trace::kMaterialFetched);
    // No live water material (mid-swap or an unexpected class): retry later
    // rather than submitting. The path below would ship the geometry as an
    // OPAQUE mesh (isWater false) textured with the synthetic blue diffuse --
    // a solid blue slab -- and mark it submitted for good.
    if (!waterMat) return false;

    // Wading/displacement quads (property flag 0x1): per-actor clones of
    // Water2048.nif that the engine renders into its ripple-displacement
    // target. Submitted as water they are extra water planes riding each
    // wading actor, coplanar with the real surface -> z-fight flashing.
    const uint32_t waterFlags = ReadWaterPropertyFlags(tri->shaderProperty);
    if (g_config.waterSkipDisplacement && (waterFlags & kWaterFlagDisplacement)) {
        static std::atomic<int> sSkipLogs{0};
        if (sSkipLogs.fetch_add(1, std::memory_order_relaxed) < 4) {
            _MESSAGE("FO4RemixPlugin: [Water] skipping displacement quad \"%s\" flags=0x%X",
                     obj->m_name.c_str() ? obj->m_name.c_str() : "", waterFlags);
        }
        return false;
    }
    const bool isLodWater = (waterFlags & kWaterFlagLod) != 0;

    // Ripple normal map, probed BEFORE the geometry parse. The async texture
    // pipeline returns 0-and-pending on the first attempt(s) for any
    // not-yet-cached texture, and water's synthetic diffuse always passes
    // SubmitDrawable's diffuse gate -- so submitting while the normal decode
    // was still in flight made the submission PERMANENT with
    // normalTextureHash == 0 (no re-resolve poll exists for water), silently
    // killing the ripple feature on the common path. Pending -> retry next
    // tick via the normal backoff; probing here costs no parse. A 0 hash
    // with pending == false means the slot genuinely has no extractable
    // texture -- submit flat as before.
    TextureSupply newTextures;
    uint64_t normalHash = 0;
    // Water that keeps its mesh's coordinates keeps the game's picture too: the size of a wave on
    // it is not known.
    const bool calm = g_config.waterCalmWaves && g_config.waterWorldUVs && !(waterFlags & kWaterFlagVertexUV) &&
                      RemixAPI::SupportsWaterWaves();
    if (calm) {
        std::shared_ptr<const ExtractedTexture> field = WaveFieldTexture();
        if (!field) {
            Resolvers::Trace::SetStep(Resolvers::Trace::kPendingDefer);
            return false;
        }
        normalHash = field->hash;
        newTextures.push_back(std::move(field));
    } else if (waterMat) {
        bool pendNormal = false;
        normalHash = BsExtraction::ExtractMaterialTexture(
            waterMat->spNormalMap01, "water_normal", device, newTextures,
            TexturePostProcess::Octahedral,
            /*minRoughness=*/0, /*albedoLumFloor=*/0, /*tintRGB=*/0xFFFFFFu,
            /*paletteLut=*/nullptr, /*paletteRowV=*/0.0f, &pendNormal);
        if (pendNormal) {
            // Async decode in flight: fast-retry class (see kPendingDefer).
            Resolvers::Trace::SetStep(Resolvers::Trace::kPendingDefer);
            return false;
        }
    }

    // Parse vertex / index data (shader-agnostic).
    Resolvers::Trace::SetStep(Resolvers::Trace::kParseStart);
    ParsedGeometry parsed;
    if (!BsExtraction::ParseShapeGeometry(tri, parsed,
                                          /*logRejections=*/g_config.logRejections)) {
        return false;
    }

    constexpr float kMaxExtent = 1.0e6f;
    for (const auto& v : parsed.vertices) {
        if (std::abs(v.position[0]) > kMaxExtent ||
            std::abs(v.position[1]) > kMaxExtent ||
            std::abs(v.position[2]) > kMaxExtent) {
            Resolvers::Trace::SetStep(Resolvers::Trace::kExtentRejected);
            return false;
        }
    }

    Resolvers::Trace::SetStep(Resolvers::Trace::kParseOK);

    const LayerParams layers = ReadLayerParams(*waterMat);
    const float tile = calm && !(g_config.waterUvTileSize > 0.0f) ? kWaveFieldTile : PrimaryTileSize(layers);
    const UvStats meshUv = MeasureUvs(parsed.vertices, tri->vertexDesc);
    // Stock water meshes carry 0..1 UVs across the whole shape (a cell plane
    // is a 4096-unit quad) and leave Vertex UV (0x100) clear, so the game
    // maps them in world space; only a Vertex-UV shape keeps its mesh UVs.
    const bool worldUVs = g_config.waterWorldUVs && !(waterFlags & kWaterFlagVertexUV);
    if (worldUVs) {
        ApplyWorldPlanarUvs(parsed.vertices, tri->m_worldTransform, tile);
    }
    NoteWaterMaterial(layers, tile, waterMat, isLodWater);

    // LOD water footprint, from the parsed vertices before they move.
    float lodMinX = 0.0f, lodMinY = 0.0f, lodMaxX = 0.0f, lodMaxY = 0.0f;
    float lodLevel = isLodWater ? LodLevelFromAncestors(obj) : 0.0f;
    // LOD water hangs under "WaterLOD", not the named level roots; its
    // world scale is the level (4/8/16/32 cells per 4096-unit mesh).
    if (isLodWater && lodLevel <= 0.0f) lodLevel = tri->m_worldTransform.scale;
    const bool tagLod = isLodWater && g_config.waterLodResidency && !parsed.vertices.empty();
    if (tagLod) {
        WorldXYBounds(parsed.vertices, tri->m_worldTransform, lodMinX, lodMinY, lodMaxX, lodMaxY);
    }

    // Build mesh -- plain opaque, synthetic blue diffuse.
    const uint64_t prevSegMaskSubmitted = state.segMaskSubmitted;
    const bool     prevLodCutEmpty      = state.lodCutEmpty;
    ExtractedMesh mesh{};
    mesh.hash = hash;
    mesh.vertices = std::move(parsed.vertices);
    mesh.indices  = std::move(parsed.indices);
    SemanticCapture::BuildRemixTransform(tri->m_worldTransform, mesh.worldTransform);

    // LOD water (0x1407D0EF0: children of the terrain LOD chunks' water
    // nodes, property flag 0x2) sits at the same height as the loaded
    // cells' own water. Each shape is a BSSubIndexTriShape with one segment
    // per cell, and the engine hides the segments of attached cells
    // (TerrainNode_HideWaterSegmentsUnderAttachedCells 0x1407DAF50) -- the
    // same per-cell segment scheme as object LOD. So a segmented shape is
    // tagged like an object LOD block (chunkKind 2): the engine's chain
    // state hides it whole, its segment state cuts the covered cells out
    // (ApplyLodCut, re-run by a shadow resolve when it changes). An
    // unsegmented one falls back to the terrain rules (chunkKind 1: loaded
    // grid cover and cut).
    if (tagLod) {
        mesh.isLODChunk    = true;
        mesh.chunkOriginX  = lodMinX;
        mesh.chunkOriginY  = lodMinY;
        mesh.chunkExtent   = (std::max)(lodMaxX - lodMinX, lodMaxY - lodMinY);
        state.isLODChunk   = true;
        state.chunkSegmented = SemanticCapture::IsSubIndexTriShape(tri);
        state.chunkKind    = state.chunkSegmented ? 2 : 1;
        state.chunkOriginX = mesh.chunkOriginX;
        state.chunkOriginY = mesh.chunkOriginY;
        state.chunkExtent  = mesh.chunkExtent;
        state.lodResolvedPos[0] = tri->m_worldTransform.pos.x;
        state.lodResolvedPos[1] = tri->m_worldTransform.pos.y;
        state.lodResolvedPos[2] = tri->m_worldTransform.pos.z;
        state.lodResolvedPosValid = true;
        ApplyLodCut(state, tri, mesh);
    }
    // Consumed either way: a shape that is no longer LOD-tagged must not
    // keep asking for rebuilds.
    state.segRefreshPending = false;
    LogWaterShape(obj, tri, state, layers, tile, meshUv, lodLevel, waterFlags, worldUVs);

    // Force opaque. BSWaterShaderProperty drawables don't carry NiAlphaProperty,
    // so the defaults from BsExtraction::ExtractAlphaState would already give
    // alphaTestEnabled=false / alphaBlendEnabled=false -- but we set them
    // explicitly here for clarity. dxvk-remix's path-tracer pipeline cannot
    // consume per-instance alpha-blend state (see spec's "What we tried and
    // reverted" section); plain opaque is the only viable mode.
    mesh.alphaTestEnabled  = false;
    mesh.alphaBlendEnabled = false;

    Resolvers::Trace::SetStep(Resolvers::Trace::kBuildMeshOK);

    // spNormalMap01 (probed and extracted above) goes into the actual normal
    // slot so the path tracer reads ripple bump as surface perturbation
    // (Fresnel glints, refraction angle variation) instead of as flat
    // diffuse color. Hash is content-derived inside ExtractMaterialTexture
    // (deterministic over the .dds bytes), so it stays stable across game
    // restarts -- toolkit USD replacements keyed by this hash keep working
    // session-to-session.
    //
    // Post-process: Octahedral. dxvk-remix's translucent and opaque material
    // shaders both unconditionally octahedral-decode normalSample.xy via
    // unsignedOctahedralToHemisphereDirection (see translucent_surface_
    // material_interaction.slangh). Submitting raw tangent-space normals
    // gives the BRDF an arbitrary direction that happens to look "wave-ish"
    // at oblique angles but is wrong everywhere else -- and it blocks the
    // animated-water path because the dual-layer normal blend (normalBlendRNM)
    // expects properly decoded hemisphere normals. ConvertNormalToOctahedral
    // works on standard tangent-space DDS input (BC5 or RGB) and emits the
    // RG-only octahedral encoding the shader expects.
    //
    // Diffuse always gets the synthetic 1x1 blue. Path-tracer translucent
    // BRDF (useDiffuseLayer=0 in SubmitDrawable below) won't sample it, but
    // SubmitDrawable's diffuse-loaded gate requires a non-zero hash; the
    // synth keeps that gate passing without leaking color into the water
    // surface. The g_textureHandles cache dedupes the synth across all
    // water drawables, so pushing it every call is essentially free.
    if (waterMat) {
        mesh.normalTextureHash = normalHash;
        mesh.isWater             = true;
        mesh.waterCalm           = calm;
        // Absorption from the water type ([Water] Clarity, water_medium.h).
        // kDeepColor used to go in as the transmittance as it was: it is the
        // game's linear fog colour (ExtPuddleWater (0.038,0.034,0.018)), and
        // every type had the same 500 units, so lakes and creeks were nearly
        // black a few metres down. ComputeWaterMedium
        // clamps junk floats from a mid-frame material swap.
        const float shallow[3] = { waterMat->kShallowColor.r, waterMat->kShallowColor.g,
                                   waterMat->kShallowColor.b };
        const float deep[3]    = { waterMat->kDeepColor.r, waterMat->kDeepColor.g,
                                   waterMat->kDeepColor.b };
        const WaterMedium medium =
            ComputeWaterMedium(shallow, deep, waterMat->kWaterParams.a, g_config.waterClarity);
        mesh.waterTransmittanceR      = medium.color[0];
        mesh.waterTransmittanceG      = medium.color[1];
        mesh.waterTransmittanceB      = medium.color[2];
        mesh.waterMeasurementDistance = medium.distance;
        NoteWaterMedium(waterMat, shallow, deep, waterMat->kWaterParams.a, medium, isLodWater);
    }
    {
        auto synth = std::make_shared<ExtractedTexture>();
        synth->width      = 1;
        synth->height     = 1;
        synth->dxgiFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
        synth->pixels     = { 64, 96, 160, 255 };  // RGBA(0.25, 0.38, 0.63, 1.0) -- solid blue
        synth->hash       = kSyntheticDiffuseHash;
        newTextures.push_back(std::move(synth));
        mesh.diffuseTextureHash = kSyntheticDiffuseHash;
    }

    Resolvers::Trace::SetStep(Resolvers::Trace::kTexturesExtracted);

    // Submit.
    Resolvers::Trace::SetStep(Resolvers::Trace::kSubmitStart);
    if (g_config.alphaCensus) {
        AlphaCensus::MaterialInfo ci;
        ci.shaderClass = "BSWaterShaderProperty";
        ci.property = state.property;
        ci.geometry = tri;
        ci.diffuseName = "<synthetic water albedo>";
        ci.shape = obj->m_name.c_str();
        ci.water = true;
        ci.variant = isLodWater ? "LOD water" : nullptr;
        const AlphaCensus::Range r{ 0, (uint32_t)(mesh.indices.size() / 3), 1 };
        AlphaCensus::NoteMaterial(hash, ci, mesh, &r, 1);
    }
    // Geometry moved (last use); newTextures is copied -- shared_ptr views,
    // and its hashes are recorded into the state below.
    auto status = RemixRenderer::QueueDrawable(hash, std::move(mesh), newTextures);
    if (status != RemixRenderer::SubmitStatus::kQueued) {
        // Rate-limited failure log: this used to fail silently, and a
        // persistently-failing water drawable re-parses its whole geometry
        // on every poll with nothing in the log to say why water is absent.
        static std::atomic<int> sFailLogs{0};
        const int n = sFailLogs.fetch_add(1, std::memory_order_relaxed);
        if (n < 12) {
            _MESSAGE("FO4RemixPlugin: [ResolverWater] SubmitDrawable FAILED #%d "
                     "hash=0x%llX name=\"%s\"",
                     n, (unsigned long long)hash,
                     obj->m_name.c_str() ? obj->m_name.c_str() : "(null)");
        }
        Resolvers::Trace::SetStep(Resolvers::Trace::kSubmitFailed);
        // The runtime still has the previous cut: keep Tick asking.
        state.segMaskSubmitted = prevSegMaskSubmitted;
        state.lodCutEmpty      = prevLodCutEmpty;
        return false;
    }
    Resolvers::Trace::SetStep(Resolvers::Trace::kSubmitOK);

    state.submittedToRemix = true;
    ++state.submitSerial;
    state.meshHash = hash;
    for (const auto& t : newTextures) {
        state.textureHashes.insert(t->hash);
    }

    // Same gate as the lighting resolver's per-submit line: unthrottled, this
    // logged every water shape of every cell attach.
    if (g_config.logShapeInfo) {
        _MESSAGE("FO4RemixPlugin: [ResolverWater] submitted hash=0x%llX name=\"%s\" "
                 "pos=(%.1f,%.1f,%.1f)",
                 (unsigned long long)hash,
                 obj->m_name.c_str() ? obj->m_name.c_str() : "(null)",
                 tri->m_worldTransform.pos.x,
                 tri->m_worldTransform.pos.y,
                 tri->m_worldTransform.pos.z);
    }

    Resolvers::Trace::SetStep(Resolvers::Trace::kIdle);
    return true;
}

}  // namespace Water
}  // namespace Resolvers
