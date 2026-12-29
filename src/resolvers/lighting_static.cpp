#include "lighting_static.h"
#include "lighting_static_internal.h"

#include "../bs_extraction.h"
#include "../layout/bs_shader_property.h"
#include "../semantic_capture.h"
#include "../remix_renderer.h"
#include "../skinned_meshes.h"
#include "../config.h"
#include "../weather_bridge.h"
#include "../draw_capture.h"
#include "../fo4_diagnostics.h"
#include "../remix_api.h"     // SupportsSpecGlossMaterials
#include "../perf_log.h"      // [PluginMesh] v-next gate hashing
#include "../resolve_timing.h"
#include "../terrain_bake.h"
#include "../mesh_override.h"  // [Foliage] MeshOverrides
#include "../asset_keys.h"     // [Replacements] stable asset names
#include "../shape_keys.h"     // [Replacements] names of merged pieces and grass
#include "../picture_holes.h"  // [Materials] OpaqueWithoutHoles
#include "../filler_triangles.h"
#include "../effects.h"
#include "../alpha_census.h"   // [Diagnostics] AlphaCensus
#include "../foliage_wind_capture.h"  // [Foliage] WindAnimation
#include "../foliage_wind_math.h"     // [Foliage] WindGrass weight fit
#include "../heightmaps.h"     // [Displacement] height maps
#include "../palette_gloss.h"  // [Materials] PaletteGloss
#include "../glass.h"          // [Materials] TranslucentGlass
#include "../palette_vertex_rows.h"  // [Effects] PaletteVertexRows
#include "../palette_row_groups.h"   // [Materials] PaletteRowsPerPart
#include "../texture_alpha_scale.h"  // [Glass] DirtStrength
#include "../window_lights_game.h"  // [Lights] WindowLights
#include "../material_layers.h"     // [Materials] MaterialTable
#include "../picture_colour.h"      // [Materials] SurfaceLayers
#include "../decal_solid.h"         // [Materials] DecalSolidSurfaces
#include "../interface3d_capture.h"  // [Overlay] KeepInterface3DOutOfWorld
#include "f4se/NiObjects.h"
#include "f4se/NiNodes.h"      // NiNode (parent-chain walk in InstDiag)
#include "f4se/NiExtraData.h"  // NiExtraData (InstDiag extra-data peek)
#include "f4se/BSGeometry.h"
#include "f4se/NiMaterials.h"
#include "f4se/PluginAPI.h"  // _MESSAGE

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <array>
#include <cmath>
#include <cstring>


// [TreeCensus]: RTTI names of up to 8 ancestors of `obj`, '|'-joined into
// out; true when one of them is BSTreeNode. SEH-guarded raw reads.
static bool TreeCensusChain(void* obj, char* out, size_t cap) {
    bool tree = false;
    size_t o = 0;
    out[0] = 0;
    __try {
        const uintptr_t modBase = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
        void* cur = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(obj) + 0x28);
        for (int i = 0; i < 8 && cur; ++i) {
            void* vt = *reinterpret_cast<void**>(cur);
            void* col = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(vt) - 8);
            const char* p = reinterpret_cast<const char*>(
                modBase + *reinterpret_cast<uint32_t*>(reinterpret_cast<uintptr_t>(col) + 0x0C) + 0x10);
            if (p[0] == '.' && p[1] == '?' && p[2] == 'A') p += 4;
            if (std::strncmp(p, "BSTreeNode@", 11) == 0) tree = true;
            if (o && o + 1 < cap) out[o++] = '|';
            for (size_t k = 0; p[k] && p[k] != '@' && o + 1 < cap; ++k) out[o++] = p[k];
            out[o] = 0;
            cur = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(cur) + 0x28);
        }
    } __except (1) {
        out[o] = 0;
    }
    return tree;
}

namespace Resolvers {

// In-flight resolver state. Updated at each gate inside TryResolveStatic
// AND inside RemixRenderer::SubmitDrawable (via Trace::SetStep). Read by
// the SEH handler in semantic_capture.cpp's Tick when an access violation
// is caught -- tells us exactly which drawable + step crashed.
//
// The Step enum lives in lighting_static.h so other TUs (remix_renderer,
// semantic_capture) can name the inside-SubmitDrawable / gate constants
// when calling Trace::SetStep.
namespace ResolverTrace {
    std::atomic<int>      g_lastStep{Trace::kIdle};
    std::atomic<uint64_t> g_lastHash{0};

    const char* StepName(int s) {
        switch (s) {
            case Trace::kIdle:                       return "idle";
            case Trace::kEntered:                    return "entered";
            case Trace::kCastOK:                     return "cast_ok";
            case Trace::kSkinSkipped:                return "skin_skipped";
            case Trace::kParseStart:                 return "parse_start";
            case Trace::kParseOK:                    return "parse_ok";
            case Trace::kExtentRejected:             return "extent_rejected";
            case Trace::kBuildMeshOK:                return "build_mesh_ok";
            case Trace::kMaterialFetched:            return "material_fetched";
            case Trace::kLandscapeSkipped:           return "landscape_skipped";
            case Trace::kTexturesExtracted:          return "textures_extracted";
            case Trace::kSubmitStart:                return "submit_start";
            case Trace::kSubmitOK:                   return "submit_ok";
            case Trace::kSubmitFailed:               return "submit_failed";
            case Trace::kSubmit_BeforeTextureCreate:  return "submit_before_texture_create";
            case Trace::kSubmit_AfterTextureCreate:   return "submit_after_texture_create";
            case Trace::kSubmit_BeforeMaterialCreate: return "submit_before_material_create";
            case Trace::kSubmit_AfterMaterialCreate:  return "submit_after_material_create";
            case Trace::kSubmit_BeforeMeshCreate:     return "submit_before_mesh_create";
            case Trace::kSubmit_AfterMeshCreate:      return "submit_after_mesh_create";
            case Trace::kSubmit_GateInputEmpty:       return "submit_gate_input_empty";
            case Trace::kSubmit_GateVram:             return "submit_gate_vram";
            case Trace::kSubmit_GateBudget:           return "submit_gate_budget";
            case Trace::kLODSkipped:                  return "lod_skipped";
            case Trace::kTopFadeNodeSkipped:          return "topfadenode_skipped";
            case Trace::kWorldLODChunkSkipped:        return "world_lod_chunk_skipped";
            case Trace::kPendingDefer:                return "pending_defer";
            case Trace::kInterfaceSkipped:            return "interface_skipped";
            default: return "unknown";
        }
    }
}

namespace Lighting {

// Synthetic 1x1 white albedo for untextured effect emitters ([Emissive]
// EffectEmitters): SubmitDrawable needs a diffuse, and the emission comes
// from the material's constant colour. Stable across runs, shared by all.
constexpr uint64_t kEffectEmitterWhiteHash = 0xEFFEC7E1A1717E00ULL;

// Synthetic 1x1 grey for a lit object whose own picture cannot be had: a mod's file is missing or of a kind nothing reads. The
// game draws such an object too, in a colour of its own.
constexpr uint64_t kStandInGreyHash = 0xEFFEC7E1A1717E01ULL;
// After this many tries: about eight seconds at 60 frames per second. The game streams its pictures, and what is still loading has
// come by then.
constexpr uint32_t kStandInAttempts = 16;
constexpr uint32_t kStandInAttemptsUnreadable = 2;

std::shared_ptr<const ExtractedTexture> SolidPicture(uint64_t hash, uint8_t level) {
    auto t = std::make_shared<ExtractedTexture>();
    t->width      = 1;
    t->height     = 1;
    t->dxgiFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    t->pixels     = { level, level, level, 255 };
    t->hash       = hash;
    return t;
}

// Phase-1 output cached across texture-pending retries (2026-07-09 pop-in
// speed; stored type-erased in DrawableState::resolveCache). Holds the fully
// built mesh (vertices/indices/transform/flags/skinning; texture-hash fields
// are refreshed every attempt by the extraction calls) plus the small tint
// derivation results, so a retry whose textures are still in the async
// readback/decode pipeline skips the per-vertex parse work entirely.
struct ResolveCache {
    ExtractedMesh mesh;
    uint8_t  albedoLumFloor = 0;
    // Tint from the skin/hair branch, or 0xFFFFFF. For palette meshes this
    // stays 0xFFFFFF (the branches are exclusive); the LUT fallback tint is
    // re-sampled per attempt from paletteRowByte below.
    uint32_t diffuseTint    = 0xFFFFFFu;
    float    diffuseTintGain = 1.0f;  // gamma-space factor on diffuseTint (skin tint gain)
    bool     paletteBranch  = false;  // grayscale-to-palette branch was taken
    uint32_t paletteRowByte = 255;    // per-mesh MODE of the vc red byte
    // [Terrain] BlendLayers: per-vertex layer weights read from the engine
    // VB in phase 1 (the VB copy is gone on cached retries).
    std::vector<float> terrainWeights;  // numVertices * TerrainBake::kMaxLayers
    // [Effects] PaletteVertexRows: each vertex's palette row byte (the colour
    // stream's red), read from the engine VB in phase 1. Empty = all 255.
    std::vector<uint8_t> paletteVertexRows;
    // [Materials] PaletteRowsPerPart: each vertex's row byte of a lit palette
    // mesh with more than one, and the groups made from them. Empty = one row.
    std::vector<uint8_t> partRows;
    PaletteRowGroups::Groups rowGroups;
};

// The game's soft light ([Foliage] LeafLight): it adds smoothstep((cos + r) /
// (1 + r)) - smoothstep(cos) to the light, r being the material's subsurface
// roll-off. The game's leaves, needles and grass have 1 to 5; bark, walls and
// cloth keep the default 0.3.
// The light on the far side of the leaf as a share of the near side's: the
// game's term averaged over all directions, both in real light, for a mask of
// 0.45 (the usual leaf picture). 0.03 at a roll-off of 1, 0.10 at 2, 0.24 at 5
// (cattails), 0.16 at 3 (vines, flowers), 0.20 at 4 (marsh and beach grass).
float LeafTransmission(float rolloff) {
    if (!(rolloff > 0.0f)) return 0.0f;
    const float x = rolloff / (1.0f + rolloff);
    return 0.5f * x * x * x * x;
}

// Retry-backoff ceiling for keeping the phase-1 cache alive. Beyond this
// many failed attempts the delays go exponential (seconds-scale waits), and
// holding a full vertex copy for a drawable that may never resolve isn't
// worth the memory -- the eventual retry just re-parses.
constexpr uint32_t kResolveCacheMaxAttempts = 12;

// The ExtractedMesh scalars TryResolveStatic's post-submit diagnostics log.
// Captured before the submit so the geometry itself can be MOVED into the
// queue instead of deep-copied (vertices, indices, skin arrays).
struct SubmitLogFields {
    bool     hasSkinning         = false;
    uint32_t boneCount           = 0;
    uint64_t diffuseTextureHash  = 0;
    bool     isDecal             = false;
    bool     alphaTestEnabled    = false;
    bool     alphaBlendEnabled   = false;
    uint32_t srcColorBlendFactor = 0;
    uint32_t dstColorBlendFactor = 0;

    void Capture(const ExtractedMesh& m) {
        hasSkinning         = m.hasSkinning;
        boneCount           = m.boneCount;
        diffuseTextureHash  = m.diffuseTextureHash;
        isDecal             = m.isDecal;
        alphaTestEnabled    = m.alphaTestEnabled;
        alphaBlendEnabled   = m.alphaBlendEnabled;
        srcColorBlendFactor = m.srcColorBlendFactor;
        dstColorBlendFactor = m.dstColorBlendFactor;
    }
};

// The palette row (v) the game samples for a grayscale-to-palette mesh:
// GrayscaleToPaletteScale (fLookupScale, material+0xB8) - 1 + vertex red.
// The lighting vertex shader raises the colour stream to 2.2 and the pixel
// shader takes it back to 1/2.2, so the red byte counts as authored (until
// 2026-12-13 only the second half was applied, and every row but 255 came out
// too high). Pre-combined meshes agree: the game bakes the material's scale
// into their red as scale * 255 (StationWagon01LGrad: 0.235 -> 60, 0.36 -> 92).
// An implausible scale counts as 1.
static float PaletteRowV(float scale, uint32_t rowByte) {
    if (!(scale >= 0.0f && scale <= 2.0f)) scale = 1.0f;
    return (std::clamp)(scale - 1.0f + rowByte / 255.0f, 0.0f, 1.0f);
}

// [Materials] HairCards: a hair shape that is alpha tested or blended, and
// not a decal, becomes a hair card. A blended one drops its blend and cuts at
// alpha 128, or its own higher test. The runtime traces a blended texel below
// opacity 0.95 as a stochastic alpha surface, which takes its light from a
// nearby pixel of the same object with a similar normal and depth, or else
// from the dim froxel radiance; layered strand cards often find no such
// pixel and come out dark. At 128 a texel passes where the game's blend
// shows it as mostly covered. A test-only hair shape keeps the game's test.
static void ApplyHairCard(ExtractedMesh& mesh, BSTriShape* tri) {
    if (!mesh.isHair || mesh.isDecal || mesh.isEffect) return;
    if (!mesh.alphaTestEnabled && !mesh.alphaBlendEnabled) return;
    // A hair card is always cut. A test-only shape whose test passes every
    // texel draws solid in the game and stays as it is.
    constexpr uint32_t kVkAlways = 7;
    if (!mesh.alphaBlendEnabled && mesh.alphaTestType == kVkAlways) return;
    constexpr uint8_t kHairCutoutRef = 128;
    constexpr uint32_t kVkGreaterOrEqual = 6;
    const bool wasBlended = mesh.alphaBlendEnabled;
    const bool hadTest = mesh.alphaTestEnabled;
    const uint8_t refBefore = mesh.alphaTestRef;
    if (wasBlended) {
        mesh.alphaBlendEnabled   = false;
        mesh.srcColorBlendFactor = 1;  // VK_BLEND_FACTOR_ONE
        mesh.dstColorBlendFactor = 0;  // VK_BLEND_FACTOR_ZERO
        mesh.alphaTestRef  = hadTest ? (std::max)(mesh.alphaTestRef, kHairCutoutRef) : kHairCutoutRef;
        mesh.alphaTestType = kVkGreaterOrEqual;
        mesh.alphaTestEnabled = true;
    }
    mesh.isHairCard = true;
    static std::atomic<int> sHairCardLogs{0};
    if (sHairCardLogs.fetch_add(1, std::memory_order_relaxed) < 32) {
        _MESSAGE("FO4RemixPlugin: [HairCard] shape=\"%s\" blend=%d test=%d(ref %u) -> cutout ref %u "
                 "vtxAlpha=%d",
                 (tri && tri->m_name.c_str()) ? tri->m_name.c_str() : "", wasBlended ? 1 : 0,
                 hadTest ? 1 : 0, (unsigned)refBefore, (unsigned)mesh.alphaTestRef,
                 mesh.vertexAlphaModulate ? 1 : 0);
    }
}

// [Materials] MaterialUvTransform: the lighting vertex shader draws with
// raw * scale + offset (MaterialUvTransform). Few materials tile (37 of 6616
// vanilla BGSMs): stubble.bgsm tiles hairshaved04_d 3x3, without it the
// stubble is 3x too coarse. Terrain applies the transform per layer itself.
// FaceGen parts keep their scale only: the game animates the eyes' offset to
// aim the iris, which a transform baked into the vertices at resolve time
// cannot follow.
static void ApplyMaterialUvTransform(ExtractedMesh& mesh, BSLightingShaderMaterialBase* mat,
                                     BSTriShape* tri, bool faceGenPart) {
    if (!g_config.materialUvTransform || !mat || mesh.uvTransformApplied) return;
    mesh.uvTransformApplied = true;
    float off[2], scl[2];
    MaterialUvTransform(mat, off, scl);
    if (faceGenPart) off[0] = off[1] = 0.0f;
    if (off[0] == 0.0f && off[1] == 0.0f && scl[0] == 1.0f && scl[1] == 1.0f) return;
    for (auto& v : mesh.vertices) {
        v.texcoord[0] = v.texcoord[0] * scl[0] + off[0];
        v.texcoord[1] = v.texcoord[1] * scl[1] + off[1];
    }
    static std::atomic<int> sUvLogs{0};
    if (sUvLogs.fetch_add(1, std::memory_order_relaxed) < 32) {
        _MESSAGE("FO4RemixPlugin: [UvTransform] shape=\"%s\" scale=(%.3f,%.3f) "
                 "offset=(%.3f,%.3f) faceGen=%d verts=%zu",
                 (tri && tri->m_name.c_str()) ? tri->m_name.c_str() : "", scl[0], scl[1],
                 off[0], off[1], faceGenPart ? 1 : 0, mesh.vertices.size());
    }
}

// [GeomSpread] Logs a non-skinned shape whose decoded triangle vertices
// reach well past the engine's own model bound (BSGeometry::kModelBound):
// the decode, not the engine data, put them there. At most 16 lines a
// minute and 500 a session.
static void CheckGeometrySpread(BSTriShape* tri, uint64_t hash, const ParsedGeometry& parsed,
                                const char* diffuseName) {
    const NiBound& b = tri->kModelBound;
    const float r = b.m_fRadius;
    if (!(r > 0.0f && r < 1.0e6f) || !std::isfinite(b.m_kCenter.x) ||
        !std::isfinite(b.m_kCenter.y) || !std::isfinite(b.m_kCenter.z)) {
        return;
    }
    const float reach = 1.5f * r + 64.0f;
    const float reachSq = reach * reach;
    const auto& verts = parsed.vertices;
    uint32_t outside = 0, worst = UINT32_MAX;
    float worstSq = reachSq;
    for (const uint32_t ix : parsed.indices) {
        if (ix >= verts.size()) continue;
        const float* p = verts[ix].position;
        const float dx = p[0] - b.m_kCenter.x, dy = p[1] - b.m_kCenter.y, dz = p[2] - b.m_kCenter.z;
        // A non-finite position counts as the farthest.
        const float dSq = std::isfinite(dx * dx + dy * dy + dz * dz)
            ? dx * dx + dy * dy + dz * dz : INFINITY;
        if (dSq <= reachSq) continue;
        ++outside;
        if (dSq > worstSq) { worstSq = dSq; worst = ix; }
    }
    if (outside == 0 || worst == UINT32_MAX) return;
    static uint64_t s_windowStart = 0;
    static int s_inWindow = 0, s_total = 0;
    const uint64_t now = GetTickCount64();
    if (now - s_windowStart >= 60000) { s_windowStart = now; s_inWindow = 0; }
    if (s_inWindow >= 16 || s_total >= 500) return;
    ++s_inWindow;
    ++s_total;
    char leaf[64] = "";
    SemanticCapture::GetLeafClassName(tri, leaf, sizeof(leaf));
    const float* wp = verts[worst].position;
    _MESSAGE("FO4RemixPlugin: [GeomSpread] hash=0x%llX shape=\"%s\" class=%s tex=%s desc=%016llX "
             "verts=%zu tris=%zu: %u triangle corners past %.0f of the model bound (center "
             "(%.0f,%.0f,%.0f) radius %.0f); farthest vertex %u at (%.0f,%.0f,%.0f), %.0f away; "
             "engine records kept=%d; shape at (%.0f,%.0f,%.0f)",
             (unsigned long long)hash, tri->m_name.c_str() ? tri->m_name.c_str() : "", leaf,
             diffuseName ? diffuseName : "?", (unsigned long long)parsed.vertexDesc,
             verts.size(), parsed.indices.size() / 3, outside, reach,
             b.m_kCenter.x, b.m_kCenter.y, b.m_kCenter.z, r, worst, wp[0], wp[1], wp[2],
             std::sqrt(worstSq), parsed.engineSource ? 1 : 0,
             tri->m_worldTransform.pos.x, tri->m_worldTransform.pos.y, tri->m_worldTransform.pos.z);
}

// [TerrainCheck]: a terrain mesh whose triangles reach past the area the
// terrain piece covers. A full-detail quadrant is a 17x17 grid over 2048
// units (128-unit cells); a terrain LOD chunk covers level x 4096 units.
// A quadrant edge may span 4 grid cells; a LOD chunk is decimated, so one
// edge may cross the whole chunk, up to its diagonal.
// Positions go to world XY with the live transform. Logged at most 3 times
// per key and 64 times per session.
static void CheckTerrainFootprint(BSTriShape* tri, const SemanticCapture::DrawableState& state,
                                  uint64_t hash, const ExtractedMesh& mesh, const char* path) {
    const bool quadrant = (tri->vertexDesc & (1ull << 51)) != 0 && state.chunkKind == 0;
    const bool lodTerrain = state.chunkKind == 1 && state.chunkExtent > 0.0f;
    if (!quadrant && !lodTerrain) return;
    constexpr float kQuadSize = 2048.0f;
    constexpr float kQuadGrid = kQuadSize / 16.0f;
    const float expected = quadrant ? kQuadSize : state.chunkExtent;
    const float spanLimit = expected * 1.05f + 64.0f;
    const float edgeLimit = quadrant ? kQuadGrid * 4.0f : expected * 1.4143f * 1.05f + 64.0f;
    const NiTransform& W = tri->m_worldTransform;
    auto toWorld = [&](const float* p, float out[2]) {
        for (int a = 0; a < 2; ++a) {
            out[a] = (p[0] * W.rot.data[0][a] + p[1] * W.rot.data[1][a] + p[2] * W.rot.data[2][a]) *
                     W.scale + (&W.pos.x)[a];
        }
    };
    float mn[2] = { 3.4e38f, 3.4e38f }, mx[2] = { -3.4e38f, -3.4e38f };
    float worstEdge = 0.0f;
    size_t worstTri = 0;
    float worstA[2] = {}, worstB[2] = {};
    const size_t nV = mesh.vertices.size();
    for (size_t t = 0; t + 2 < mesh.indices.size(); t += 3) {
        float w[3][2];
        bool bad = false;
        for (int c = 0; c < 3; ++c) {
            const uint32_t vi = mesh.indices[t + c];
            if (vi >= nV) { bad = true; break; }
            toWorld(mesh.vertices[vi].position, w[c]);
            for (int a = 0; a < 2; ++a) {
                mn[a] = (std::min)(mn[a], w[c][a]);
                mx[a] = (std::max)(mx[a], w[c][a]);
            }
        }
        if (bad) continue;
        for (int c = 0; c < 3; ++c) {
            const float* p = w[c];
            const float* q = w[(c + 1) % 3];
            const float e = std::sqrt((p[0] - q[0]) * (p[0] - q[0]) + (p[1] - q[1]) * (p[1] - q[1]));
            if (e > worstEdge) {
                worstEdge = e;
                worstTri = t / 3;
                worstA[0] = p[0]; worstA[1] = p[1];
                worstB[0] = q[0]; worstB[1] = q[1];
            }
        }
    }
    if (mx[0] < mn[0]) return;
    const float span[2] = { mx[0] - mn[0], mx[1] - mn[1] };
    const bool spanBad = span[0] > spanLimit || span[1] > spanLimit;
    const bool edgeBad = worstEdge > edgeLimit;
    if (!spanBad && !edgeBad) return;

    static std::mutex s_mx;
    static std::unordered_map<uint64_t, int> s_perKey;
    static int s_total = 0;
    {
        std::lock_guard<std::mutex> lk(s_mx);
        if (s_total >= 64) return;
        int& n = s_perKey[hash];
        if (n >= 3) return;
        ++n;
        ++s_total;
    }
    char lodLevel[24] = "quadrant";
    if (lodTerrain) {
        std::snprintf(lodLevel, sizeof(lodLevel), "LOD level %.0f", state.chunkExtent / 4096.0f);
    }
    _MESSAGE("FO4RemixPlugin: [TerrainCheck] key=0x%llX %s cell (%d,%d) origin (%.0f,%.0f,%.0f) "
             "path=%s geo=%p rendererData=%p verts=%zu tris=%zu: world XY span %.0f x %.0f "
             "(expected <= %.0f)%s, longest edge %.0f (limit %.0f) on triangle %zu "
             "(%.0f,%.0f)-(%.0f,%.0f)%s",
             (unsigned long long)hash, lodLevel,
             (int)std::floor(W.pos.x / 4096.0f), (int)std::floor(W.pos.y / 4096.0f),
             W.pos.x, W.pos.y, W.pos.z, path, (void*)tri, (void*)tri->pRendererData, nV,
             mesh.indices.size() / 3, span[0], span[1], spanLimit, spanBad ? " TOO WIDE" : "",
             worstEdge, edgeLimit, worstTri, worstA[0], worstA[1], worstB[0], worstB[1],
             edgeBad ? " TOO LONG" : "");
}

bool TryResolveStatic(SemanticCapture::DrawableState& state,
                      uint64_t hash,
                      ID3D11Device* device) {
    // Shadow-resolve door (2026-07-18 v2): the shadow-refresh polls (live-RT
    // textures, Pip-Boy screen feed) re-run the resolver on a SUBMITTED
    // drawable so SubmitDrawable can swap its handles in place. Without the
    // flag this early-return made every shadow attempt a silent no-op -- the
    // 0c0c9e7 live-refresh machinery never actually executed.
    const bool shadowResolve =
        state.submittedToRemix && state.shadowResolveRequested;
    state.shadowResolveRequested = false;
    if (state.submittedToRemix && !shadowResolve) return true;

    // Mark in-flight immediately so an SEH catch on an early-step crash
    // still reports the right hash.
    ResolverTrace::g_lastHash.store(hash, std::memory_order_relaxed);
    ResolverTrace::g_lastStep.store(Trace::kEntered, std::memory_order_relaxed);

    // state.geometry is void* (set by the hot-path detour). Cast through
    // NiAVObject* so we can use Bethesda's RTTI helper to filter non-BSTriShape
    // geometry (particle systems, etc.) that might also hit BSLightingShaderProperty.
    NiAVObject* obj = static_cast<NiAVObject*>(state.geometry);
    if (!obj) return false;

    BSTriShape* tri = obj->GetAsBSTriShape();
    if (!tri) return false;  // not a BSTriShape (particle system, segmented shape, ...)

    // A shape in an Interface3D renderer's own scene graph (the HUD glass and
    // shadow quads) that became a drawable before its renderer's root was
    // known: never a world mesh. The capture hook keeps later ones out.
    if (!state.submittedToRemix && Interface3DCapture::IsInterfaceGeometry(tri)) {
        ResolverTrace::g_lastStep.store(Trace::kInterfaceSkipped, std::memory_order_relaxed);
        return false;
    }

    // Engine grass ([Grass] ExpandInstances): one model + placement streams.
    const bool isGrassShape =
        g_config.grassInstances && BsExtraction::IsMultiStreamInstanceShape(tri);
    state.isGrass = isGrassShape;

    // Skinned meshes (revived 2026-07-08 behind [Skinning] Enabled): parsed
    // with blend weights/indices, registered with SkinnedMeshes for per-Tick
    // bone updates, and submitted with the bare mirror-P instance transform
    // (bones produce Beth world coordinates). See skinned_meshes.h for the
    // composition math and the post-mortem of the retired pre-1B module.
    const bool isSkinned = (tri->vertexDesc & BSGeometry::kFlag_Skinned) != 0;

    // Face parts need to opt out of several prop-oriented material paths; see
    // IsFaceGenPart and the kType_Envmap exclusion below.
    const bool isFaceGenPart = IsFaceGenPart(state);

    if (isSkinned && !g_config.skinningEnabled) {
        ResolverTrace::g_lastStep.store(Trace::kSkinSkipped, std::memory_order_relaxed);
        return false;
    }

    // Drop engine LOD chunks. NiAVObject::kFlagIsMeshLOD (1<<12) is set at NIF
    // load time on level-of-detail meshes; the engine fires GetRenderPasses
    // for them concurrently with full-detail counterparts during streaming and
    // at distance, producing visible LOD-over-full-detail overlap. Diagnostic
    // run on 2026-04-28 measured 25-45% of all active drawables flagged as
    // LOD across multiple cells. Filtering at submit means these never become
    // Remix mesh handles. Visible cost: cells outside uGridsToLoad render no
    // distant geometry (path tracer handles atmospheric distance).
    //
    // 2026-04-29: DISABLED. The pendingByGate breakdown showed lod=2016 of
    // pending drawables near the player at Concord -- ~40% of all rejections.
    // Visual symptom: HQ structural meshes (walls/floors/roofs) absent while
    // clutter/debris/doors are submitted normally. Hypothesis under test:
    // kFlagIsMeshLOD on FO4 means "geometry participates in the LOD system,"
    // not "geometry IS a low-detail variant" -- so the engine sets it on HQ
    // statics that have LOD counterparts, and our blanket filter dropped them.
    // The chunk-spatial filter (in OnFrame) handles the worldspace-LOD-overlap
    // case this filter was originally added for. If overlap returns visibly,
    // we'll add a smarter discriminator (e.g., require chunk parent metadata).
    // if (state.initialFlags & (1ULL << 12)) {
    //     ResolverTrace::g_lastStep.store(Trace::kLODSkipped, std::memory_order_relaxed);
    //     return false;
    // }

    // NOTE (2026-04-28): two additional filters were tried and reverted.
    //   1. Filter on parent1 kFlagTopFadeNode (bit 14) -- killed buildings,
    //      because TopFadeNode is the engine's general fade-management for
    //      most static refs, not specifically LOD-swap groups.
    //   2. Filter on parent name "chunk" / "obj" -- killed worldspace LOD
    //      chunks (BTR/BTO) which are the WANTED distant rendering, not
    //      the unwanted close-up overlap.
    // The up-close low-quality+low-quality-texture overlap user reports
    // remains unidentified. Hypothesis space narrowed but not resolved.

    ResolverTrace::g_lastStep.store(Trace::kCastOK, std::memory_order_relaxed);

    // Shader-property flag word, read BEFORE the parse because the vertex-
    // color gate below needs it. BSLightingShaderProperty::flags (UInt64 at
    // +0x30) packs shader-flags-1 in the low 32 bits, shader-flags-2 high.
    uint64_t propFlagsEarly = 0;
    if (state.property) {
        propFlagsEarly = *reinterpret_cast<uint64_t*>(
            reinterpret_cast<uintptr_t>(state.property) + 0x30);
    }

    // Vertex-color gate. FO4 meshes routinely CARRY a vertex-color stream
    // that the vanilla shader only multiplies in when SLSF2_Vertex_Colors
    // (flags2 bit 5 -> merged bit 37; layout anchored by kTwoSided = bit 36
    // and kDecal = bit 26, both independently confirmed) is set -- the data
    // is otherwise a shader-specific mask (AO paint, blend weights), often
    // near-black. Baking it unconditionally rendered whole objects black
    // (power-armor stands, chain-link fences, workstations) while their
    // textures loaded fine: the log's WorkstationChemistry propFlags
    // 0x8180400281 has bit 37 CLEAR, yet its painted colors were applied.
    // Merged bit 37 (flags2 bit 5) means "geometry HAS a vertex-color stream"
    // -- verified for this build (SetFlag(prop,0x25,...) driven by the
    // vertexDesc color nibble; the research notes). The vanilla
    // combine is a straight albedo.rgb *= vertexColor.rgb.
    constexpr uint64_t kFlag_VertexColors = 1ULL << 37;
    // SLSF1 GrayscaleToPaletteColor (merged bit 4, mask 0x10): the diffuse is
    // GRAYSCALE and vertexColor.x is a PALETTE-ROW selector into spLookupTexture
    // -- NOT a tint. Multiplying that near-gray selector into the grayscale
    // diffuse is what turned blue denim (and clothing/clutter generally) gray
    // (2026-07-08). For these meshes DON'T multiply the vertex color; the real
    // color is applied below as a LUT-sampled diffuse tint.
    constexpr uint64_t kFlag_GrayscaleToPalette = 0x10ULL;
    const bool isGrayscaleToPalette = (propFlagsEarly & kFlag_GrayscaleToPalette) != 0;
    const bool applyVertexColors =
        (propFlagsEarly & kFlag_VertexColors) != 0 && !isGrayscaleToPalette;

    // ---- Material fetch (hoisted above the parse 2026-07-09: both the
    // phase-1 path and the cached-retry path below need it) ----
    auto* mat = BsExtraction::GetLightingMaterial(tri);
    // Effect-shader light source ([Emissive] EffectEmitters, 2026-09-24): the
    // effect hook's drawables come through here with no lighting material.
    // `mat` stays null for them; every lighting-material step below is
    // skipped or takes its effect equivalent (base texture as diffuse and
    // emissive, base colour x scale as the emission).
    BsExtraction::EffectEmitterInfo effInfo;
    // A first-person sight reticle is always a visual effect, with [Effects]
    // on or off.
    const bool sightReticle = !mat &&
        state.resolverKind == SemanticCapture::ResolverKind::Effect &&
        Effects::IsViewModelReticle(tri->shaderProperty, tri, tri->m_name.c_str());
    const bool emitterCandidate = !mat && !sightReticle &&
        state.resolverKind == SemanticCapture::ResolverKind::Effect &&
        g_config.effectEmitters &&
        BsExtraction::ClassifyEffectEmitter(tri->shaderProperty, /*full=*/true, &effInfo,
                                           tri->m_name.c_str());
    // With [Effects] on, a bright effect that moves with the player, an
    // actor or a projectile (a plasma bolt, a laser beam, a weapon's glow)
    // is a visual effect, not a room light: it must follow the engine's
    // draws and keep its blend instead of becoming a retained opaque emitter.
    const bool emitterIsFx = emitterCandidate && g_config.effectsEnabled &&
        g_config.effectsMeshes &&
        (Effects::IsWeaponEffectName(effInfo.textureName) ||
         Effects::IsWeaponEffectName(tri->m_name.c_str()) ||
         SemanticCapture::IsViewModelGeometry(tri) ||
         SemanticCapture::FindActorOwner(tri) != 0);
    const bool isEffect = emitterCandidate && !emitterIsFx;
    // Visual effect ([Effects] Meshes, 2026-09-26): every other effect-shader
    // shape the hook passed -- muzzle flashes, beams, flame cards, explosion
    // shells. Drawn per frame while the engine draws it, blended as the
    // engine blends it; additive ones glow through the runtime's emissive
    // blend translation.
    Effects::FxInfo fxInfo;
    const bool isEffectFx = !mat && !isEffect &&
        state.resolverKind == SemanticCapture::ResolverKind::Effect &&
        ((g_config.effectsEnabled && g_config.effectsMeshes) || sightReticle) &&
        Effects::ClassifyFx(tri->shaderProperty, /*isParticles=*/false, tri->m_name.c_str(),
                            /*full=*/true, &fxInfo, tri);
    if (!mat && !isEffect && !isEffectFx) {
        return false;
    }
    // Either kind of effect-shader shape (no lighting material).
    const bool anyEffect = isEffect || isEffectFx;

    // [Lights] WindowLights: an open window's black backing and lit sheet are
    // left out and its glow card becomes clear glass, so the sky comes in
    // through the opening. A shut window's glow card and lit sheet glow less,
    // as its window light lights the room, and dim at night.
    bool windowGlass = false;
    float windowGlowScale = 1.0f;
    {
        const char* matName = "";
        if (NiProperty* prop = tri->shaderProperty) {
            const char* pn = static_cast<NiObjectNET*>(prop)->m_name.c_str();
            if (pn) matName = pn;
        }
        constexpr uint64_t kSLSF1_OwnEmit = 1ULL << 22;
        bool windowOpen = false;
        const WindowLights::ShapeRole role = WindowLights::ShapeRoleFor(
            tri, matName, tri->m_name.c_str(), anyEffect, mat && (propFlagsEarly & kSLSF1_OwnEmit), &windowOpen,
            &windowGlowScale);
        if (windowOpen && (role == WindowLights::ShapeRole::Backing || role == WindowLights::ShapeRole::Sheet ||
                           (role == WindowLights::ShapeRole::Glow && !g_config.lightsWindowGlass))) {
            return false;
        }
        windowGlass = windowOpen && role == WindowLights::ShapeRole::Glow;
    }

    // Diffuse source: the lighting material's diffuse, or the effect's base
    // texture (null = emit the base colour on a synthetic white albedo).
    // (Not a ?: -- that would copy the NiPointer, whose IncRef is not linked.)
    NiTexture* diffuseSrc = isEffectFx ? fxInfo.baseTexture : effInfo.texture;
    if (mat) diffuseSrc = mat->spDiffuseTexture;
    NiTexture* normalSrc = nullptr;
    if (mat) normalSrc = mat->spNormalTexture;

    // [NamelessTex] A lighting material whose diffuse texture has no name:
    // the shape and its material path, once per shader property, at most 24
    // lines a session. The texture itself is keyed by resource identity
    // (BsExtraction::ExtractMaterialTexture).
    if (mat && diffuseSrc && !shadowResolve) {
        const char* dn = diffuseSrc->name.c_str();
        if (!(dn && dn[0])) {
            static std::atomic<int> sLogs{0};
            static std::mutex s_mx;
            static std::unordered_set<const void*> s_seen;
            bool first = false;
            if (sLogs.load(std::memory_order_relaxed) < 24) {
                std::lock_guard<std::mutex> lk(s_mx);
                first = s_seen.insert(state.property).second;
            }
            if (first && sLogs.fetch_add(1, std::memory_order_relaxed) < 24) {
                char leaf[64] = "";
                SemanticCapture::GetLeafClassName(tri, leaf, sizeof(leaf));
                const char* propName = "";
                if (state.property) {
                    const char* pn = static_cast<NiObjectNET*>(
                        static_cast<NiProperty*>(state.property))->m_name.c_str();
                    if (pn) propName = pn;
                }
                const char* nn = normalSrc ? normalSrc->name.c_str() : nullptr;
                _MESSAGE("FO4RemixPlugin: [NamelessTex] shape=\"%s\" class=%s mat=\"%s\" "
                         "diffuse=%p (no name) normal=\"%s\" at (%.0f,%.0f,%.0f)",
                         tri->m_name.c_str() ? tri->m_name.c_str() : "", leaf, propName,
                         (void*)diffuseSrc, nn ? nn : "",
                         tri->m_worldTransform.pos.x, tri->m_worldTransform.pos.y,
                         tri->m_worldTransform.pos.z);
            }
        }
    }

    // ---- Lighting-shader effect geometry ([Effects], 2026-09-26 run 36) ----
    // Explosions and impacts also carry BSLightingShaderProperty shapes:
    //  - Refraction shells (SLSF1 bit 15; ExplosionGrenadePlasma: empty
    //    diffuse, DarkSwirlsInvertTile_n, refraction strength 0.8). The
    //    engine only warps the scene behind them; submitted they drew as
    //    solid purple spheres, with [Effects] on or off.
    //  - Dissolving meshes: an NiAlphaProperty driven by a controller
    //    (BSNiAlphaPropertyTestRefController; AshPilePlasmaGoo: threshold
    //    219 on a 0.5-alpha property, animated so the goo grows in and
    //    dissolves). Submitted with the threshold frozen at resolve they were
    //    solid blobs. With [Effects] they become visual effects that take the
    //    live threshold every frame; without it they are left out.
    bool animatedAlphaFx = false;
    if (mat) {
        constexpr uint64_t kSLSF1_Refraction = 1ULL << 15;
        auto logFxLit = [&](const char* what) {
            if (!g_config.effectsLog) return;
            static std::atomic<int> sLogs{0};
            static std::mutex s_mx;
            static std::unordered_set<uint64_t> s_seen;
            bool first = false;
            {
                std::lock_guard<std::mutex> lk(s_mx);
                first = s_seen.size() < 4096 && s_seen.insert(hash).second;
            }
            if (first && sLogs.fetch_add(1, std::memory_order_relaxed) < 64) {
                NiTexture* dt = diffuseSrc;
                _MESSAGE("FO4RemixPlugin: [Effects] lit shape=\"%s\" diffuse=\"%s\" flags=%016llX -- %s",
                         tri->m_name.c_str() ? tri->m_name.c_str() : "",
                         (dt && dt->name.c_str()) ? dt->name.c_str() : "",
                         (unsigned long long)propFlagsEarly, what);
            }
        };
        if (g_config.effectsSkipRefraction && (propFlagsEarly & kSLSF1_Refraction)) {
            logFxLit("refraction shell, skipped");
            return false;
        }
        if (g_config.effectsAnimatedAlpha) {
            NiProperty* alphaProp = tri->effectState;
            const uintptr_t ap = reinterpret_cast<uintptr_t>(alphaProp);
            if (ap && *reinterpret_cast<const uintptr_t*>(ap + 0x18)) {
                if (!g_config.effectsEnabled) {
                    logFxLit("animated alpha, left out ([Effects] Enabled=0)");
                    return false;
                }
                logFxLit("animated alpha, drawn as an effect");
                animatedAlphaFx = true;
            }
        }
    }
    // 1B scope: skip landscape (terrain regression accepted; Phase 5 revives).
    if (mat && mat->GetType() == BSLightingShaderMaterialBase::kType_Landscape) {
        ResolverTrace::g_lastStep.store(Trace::kLandscapeSkipped, std::memory_order_relaxed);
        return false;
    }
    // Full-detail landscape quadrant ([Terrain] BlendLayers). Identified by
    // class: this build's landscape material reports GetType() 0x13
    // (vtable 0x14290A2C0 slot 5), not F4SE's kType_Landscape (8), so the
    // skip above never fired and quadrants rendered with layer 0 only.
    bool isLandscapeMat = false;
    if (g_config.terrainBlendLayers && mat) {
        char mleaf[64] = "";
        SemanticCapture::GetLeafClassName(mat, mleaf, sizeof(mleaf));
        isLandscapeMat = std::strcmp(mleaf, "BSLightingShaderMaterialLandscape") == 0;
    }
    std::vector<float> terrainWeights;  // 4 per vertex, phase 1 or the cache
    std::vector<uint8_t> paletteVertexRows;  // [Effects] PaletteVertexRows, phase 1 or the cache
    std::vector<uint8_t> partRows;           // [Materials] PaletteRowsPerPart, phase 1 or the cache
    PaletteRowGroups::Groups rowGroups;      // made once per parse, when the palette is there

    // Eye "wet" overlay (2026-07-31). FemaleEyesHumanWet / MaleEyesHumanWet is
    // a raster-era trick: a 36-vertex shell over the eyeball carrying
    // BSLightingShaderMaterialEnvmap with diffuse "Textures\Shared\
    // FlatGray01_d.DDS" and vertex alpha ~50/255, which the engine draws as a
    // near-transparent environment-mapped highlight. Submitted to a path tracer
    // as an ordinary surface it is just a grey disc laid over the iris -- the
    // milky, washed-out eyes reported 2026-07-31. Remix derives a corneal
    // highlight from the eyeball's own smoothness/specular, so the shell is
    // redundant here rather than merely mis-shaded.
    //
    // Off by default via [Materials] EyeWetOverlay=0. Set it to 1 to submit the
    // shell anyway (it will read as a grey film until it is given a genuinely
    // translucent material).
    // [Skin] Cornea: while skin SSS is on, the shell is submitted as a
    // thin-walled translucent cornea instead (see ClassifySkinTier and the
    // cornea branch in RemixRenderer's material build).
    const bool corneaShell = g_config.skinEnabled && g_config.skinCornea;
    if (!g_config.eyeWetOverlay && !corneaShell && isFaceGenPart &&
        NameContainsCI(tri->m_name.c_str(), "eyes") &&
        NameContainsCI(tri->m_name.c_str(), "wet")) {
        // Unconditional (capped at 8) so "did the skip actually fire" is
        // always answerable from the log.
        static std::atomic<int> sWetSkips{0};
        const int wn = sWetSkips.fetch_add(1, std::memory_order_relaxed);
        if (wn < 8) {
            _MESSAGE("FO4RemixPlugin: [EyeWet] #%d skipped \"%s\" hash=%016llX",
                     wn, tri->m_name.c_str() ? tri->m_name.c_str() : "",
                     (unsigned long long)hash);
        }
        return false;
    }

    ResolverTrace::g_lastStep.store(Trace::kMaterialFetched, std::memory_order_relaxed);
    if (ResolveTiming::Get().active) {
        NiTexture* dt = diffuseSrc;
        ResolveTiming::NoteNames(tri->m_name.c_str(),
                                 (dt && dt->name.c_str()) ? dt->name.c_str() : "");
    }

    // Shared phase-1 outputs: produced fresh below, or restored from the
    // cache a prior texture-pending attempt left behind.
    ExtractedMesh mesh{};
    // Scalars the post-submit diagnostics read, captured before the plain
    // path moves `mesh` into the submit queue.
    SubmitLogFields postLog;
    uint8_t  albedoLumFloor = 0;
    uint32_t diffuseTint    = 0xFFFFFFu;
    float    diffuseTintGain = 1.0f;
    NiTexture* paletteLut   = nullptr;  // grayscale-to-palette per-pixel remap
    float    paletteRowV    = 0.0f;     // final engine LUT row (scale+pow applied)
    bool     paletteBranch  = false;
    uint32_t paletteRowByte = 255;

    // ---- Cached-retry fast path (2026-07-09) ----
    // Ownership moves OUT of the state immediately: if this attempt crashes
    // (SEH catch in Tick) the cache is already gone and the next attempt
    // re-parses cleanly instead of resuming from a moved-from mesh. Pending
    // returns below re-stash it.
    std::shared_ptr<void> cacheHolder = std::move(state.resolveCache);
    ResolveCache* cached = static_cast<ResolveCache*>(cacheHolder.get());
    if (cached) {
        mesh           = std::move(cached->mesh);
        albedoLumFloor = cached->albedoLumFloor;
        diffuseTint    = cached->diffuseTint;
        diffuseTintGain = cached->diffuseTintGain;
        paletteBranch  = cached->paletteBranch;
        paletteRowByte = cached->paletteRowByte;
        terrainWeights = cached->terrainWeights;  // copy: the cache may be re-stashed
        paletteVertexRows = cached->paletteVertexRows;
        partRows  = cached->partRows;
        rowGroups = cached->rowGroups;
        if (paletteBranch && mat) {
            // Re-sample the palette LUT from the cached row byte (the
            // histogram over the engine VB was phase-1 work); the LUT decode
            // itself is cached inside SampleLookupColor after the first hit.
            const float v = PaletteRowV(mat->fLookupScale, paletteRowByte);
            uint32_t pal = 0xFFFFFFu;
            const int st = BsExtraction::SampleLookupColor(
                mat->spLookupTexture, device, /*u=*/0.75f, v, pal);
            if (st == 1) {
                // Same attempt cap as stashPhase1Cache: without it a LUT
                // that never reads back keeps a full vertex copy pinned in
                // the cache for this drawable indefinitely.
                if (state.resolveAttempts <= kResolveCacheMaxAttempts) {
                    cached->mesh = std::move(mesh);
                    state.resolveCache = std::move(cacheHolder);
                }
                ResolverTrace::g_lastStep.store(Trace::kPendingDefer,
                                                std::memory_order_relaxed);
                return false;
            }
            if (st == 0) {
                diffuseTint = pal;                   // fallback (BC7 diffuse)
                paletteLut  = mat->spLookupTexture;  // per-pixel engine remap
                paletteRowV = v;
            }
        }
    }
    // [Materials] WetFilmOverlays: set in phase 1 and again after it (the
    // cached-retry path skips phase 1 but keeps the mesh flags it reads).
    bool wetFilm = false;
    if (!cached) {
    // ==================================================================
    // PHASE 1: parse + mesh build + tint derivation. Skipped entirely on
    // cached retries (the dominant retry class: textures still in the
    // async readback/decode pipeline). Kept at original indentation to
    // preserve diff/blame history.
    // ==================================================================

    // ---- Parse vertex / index data ----
    // Async by default (2026-07-21, [Performance] AsyncMeshParse): the
    // per-vertex decode was the dominant always-on game-thread cost of a
    // resolve (the [ResolveBudget] 35ms single-item hitches). First attempt
    // snapshots the raw VB/IB bytes here (bounded memcpy, still under the
    // caller's SEH frame -- the only step that touches engine memory) and
    // decodes on the mesh worker pool; the kPendingDefer fast-poll
    // rendezvouses the finished ParsedGeometry by PassKey a tick or two
    // later, exactly like an in-flight texture decode.
    ResolverTrace::g_lastStep.store(Trace::kParseStart, std::memory_order_relaxed);
    ParsedGeometry parsed;
    ResolveTiming::Scope parseScope(ResolveTiming::kParse);
    // Visual effects parse inline: they are small, and many live only a few
    // frames (a muzzle flash is a fresh clone per shot), so a tick of async
    // latency would cost most of their lifetime.
    if (g_config.asyncMeshParse && !isEffectFx) {
        const auto ps = BsExtraction::ParseShapeGeometryAsync(
            tri, hash, parsed, /*logRejections=*/g_config.logRejections,
            applyVertexColors, /*parseSkinning=*/isSkinned);
        if (ps == BsExtraction::MeshParseStatus::kPending) {
            ResolverTrace::g_lastStep.store(Trace::kPendingDefer,
                                            std::memory_order_relaxed);
            return false;
        }
        if (ps == BsExtraction::MeshParseStatus::kFailed) {
            return false;
        }
    } else if (!BsExtraction::ParseShapeGeometry(tri, parsed,
                                          /*logRejections=*/g_config.logRejections,
                                          applyVertexColors,
                                          /*parseSkinning=*/isSkinned)) {
        return false;
    }
    parseScope.Stop();
    if (isSkinned && !parsed.hasSkinning) {
        // Desc says skinned but the skinning attribute didn't fit the
        // stride: without weights the mesh would render as a model-space
        // blob. Skip permanently-ish (retries are cheap and keep the log
        // line from ParseShapeGeometry capped by logRejections).
        return false;
    }

    // Reject shapes with garbage extents (defensive guard against malformed
    // input). Written so a non-finite position fails the test too.
    constexpr float kMaxExtent = 1.0e6f;
    for (const auto& v : parsed.vertices) {
        if (!(std::abs(v.position[0]) <= kMaxExtent) ||
            !(std::abs(v.position[1]) <= kMaxExtent) ||
            !(std::abs(v.position[2]) <= kMaxExtent)) {
            ResolverTrace::g_lastStep.store(Trace::kExtentRejected, std::memory_order_relaxed);
            return false;
        }
    }
    if (!isSkinned && !isGrassShape && !shadowResolve) {
        CheckGeometrySpread(tri, hash, parsed, diffuseSrc ? diffuseSrc->name.c_str() : nullptr);
    }

    ResolverTrace::g_lastStep.store(Trace::kParseOK, std::memory_order_relaxed);

    // ---- Build mesh ---- (declared at function scope above; filled here)
    mesh.hash = hash;
    {
        const char* nm = tri->m_name.c_str();
        strncpy_s(mesh.debugName, nm ? nm : "", _TRUNCATE);
        const char* tn = diffuseSrc ? diffuseSrc->name.c_str() : nullptr;
        strncpy_s(mesh.debugTexture, tn ? tn : "", _TRUNCATE);
    }
    mesh.vertices = std::move(parsed.vertices);
    mesh.indices  = std::move(parsed.indices);
    // v-next mesh path: the engine records these vertices were decoded from.
    if (parsed.engineSource && parsed.engineSource->vertexCount == mesh.vertices.size()) {
        mesh.engineSource     = parsed.engineSource;
        mesh.engineVertexHash = parsed.engineSource->decodedHash;
        mesh.engineRemap.clear();
    }
    // Occlusion key (engine IB identity). Merge-baked meshes take a
    // different build path (below) and never reach here, so they keep the
    // default 0 = exempt.
    mesh.engineIbPtr    = parsed.engineIbPtr;
    mesh.engineIbOffset = parsed.engineIbOffset;
    SemanticCapture::BuildRemixTransform(tri->m_worldTransform, mesh.worldTransform);
    BsExtraction::ExtractAlphaState(tri, mesh);

    // ---- Texture clamp ([Materials] HonorTextureClamp, 2026-09-24) ----
    // BSLightingShaderMaterialBase::eTextureClampMode (+0x70), set from the
    // BGSM tile flags: 0 = clamp both, 1 = clamp U / wrap V, 2 = wrap U /
    // clamp V, 3 = wrap both (Gamebryo TexClampMode, S = U). Every material
    // used to be submitted as repeat. TrueGrass's GrassPlane054 cards
    // (DriedGrassObj01 / TG_GreenGrassSimple01 / TG_HeadGrass BGSMs, tile 0 =
    // clamp) carry UVs from -0.18 to 1.27: repeating wraps those parts onto
    // the opposite side of the atlas, where the texture is opaque, and the
    // cards drew solid triangles of blades and background -- through the
    // alpha test, which passed (the texel really is opaque there). Landscape
    // quadrants keep repeat: their layers tile across the quadrant.
    mesh.wrapU = mesh.wrapV = true;
    if (g_config.honorTextureClamp && !isLandscapeMat) {
        uint32_t clampMode = 3;
        if (mat) {
            std::memcpy(&clampMode, reinterpret_cast<const uint8_t*>(mat) + 0x70, sizeof(clampMode));
        } else {
            // BSEffectShaderMaterial::uTextureClampMode
            clampMode = isEffectFx ? fxInfo.clampMode : effInfo.clampMode;
        }
        if (clampMode <= 3) {
            mesh.wrapU = (clampMode & 2u) != 0;
            mesh.wrapV = (clampMode & 1u) != 0;
        }
        static std::atomic<int> sClampLogs{0};
        if (clampMode != 3 && sClampLogs.fetch_add(1, std::memory_order_relaxed) < 32) {
            const NiTexture* dt = diffuseSrc;
            _MESSAGE("FO4RemixPlugin: [TexClamp] shape=\"%s\" diffuse=\"%s\" clampMode=%u -> wrapU=%d wrapV=%d",
                     tri->m_name.c_str() ? tri->m_name.c_str() : "",
                     (dt && dt->name.c_str()) ? dt->name.c_str() : "", clampMode,
                     mesh.wrapU ? 1 : 0, mesh.wrapV ? 1 : 0);
        }
    }

    // (Merge-instanced transform read happens just before submit, after the
    // material/texture gates -- a retrying shape shouldn't pay the staging-
    // buffer readback stall on every backoff attempt.)

    // Decal tag. The decal bit is in flags1: bit 26, mask 0x04000000.
    // Confirmed for FO4 1.10.980 by static analysis of the BGSM flag-applier
    // at VA 0x142163480 (called from BSLightingShaderProperty::SetMaterial at
    // 0x142162D7C): it passes bit index 0x1A to SetFlag (RVA 0x02161950) for
    // the decal path, gated on the same source byte that drives bit 27
    // (Dynamic_Decal, 0x08000000). Matches Skyrim's SLSF1_Decal layout.
    // F4SE's published kShaderFlags_* enum at NiProperties.h:125-129 omits
    // this flag. (propFlagsEarly is read above the parse, before the
    // vertex-color gate.)
    {
        constexpr uint64_t kSLSF1_Decal = 0x0000000004000000ULL;
        // Two-sided: bit 36 of the merged 64-bit flag word (flags2 bit 4).
        // CommonLibF4 BSShaderProperty::EShaderPropertyFlag kTwoSided = 1<<36;
        // layout cross-checked against kOwnEmit (22) and kDecal (26), both of
        // which match our independently confirmed bits.
        constexpr uint64_t kFlag_TwoSided = 0x0000001000000000ULL;
        if (propFlagsEarly & kSLSF1_Decal) {
            mesh.isDecal = true;
        }
        // [Materials] DecalFix: Dynamic_Decal (bit 27) is set from the same
        // BGSM bDecal byte (param-gated, kb.h BGSM_FlagApplier) -- a decal
        // carrying only it is a decal all the same. Vertex_Alpha (SLSF1
        // bit 3): the shader multiplies vertex alpha into the opacity.
        if (g_config.decalFix) {
            constexpr uint64_t kSLSF1_DynamicDecal = 0x0000000008000000ULL;
            constexpr uint64_t kSLSF1_VertexAlpha  = 0x0000000000000008ULL;
            if (g_config.decalDynamicFlag && (propFlagsEarly & kSLSF1_DynamicDecal)) mesh.isDecal = true;
            mesh.vertexAlphaModulate = g_config.decalVertexAlpha && mesh.isDecal &&
                (propFlagsEarly & kSLSF1_VertexAlpha) != 0 && applyVertexColors;
        }
        if (propFlagsEarly & kFlag_TwoSided) {
            mesh.isTwoSided = true;
        }
    }
    // [Materials] DecalSolidSurfaces (2026-12-16, src/decal_solid.h): a
    // decal-flagged lighting shape the game draws fully opaque (no blend, no
    // effective alpha test) is a ground or foundation mesh, not a decal. As a
    // decal the runtime gave it no surface (unordered TLAS, never opaque) and
    // the terrain below showed through: Diamond City's market ground
    // (CommonwealthDefault01_d, alpha test at 0), puddles floating over it.
    // It stays solid geometry; the test is dropped since it cuts nothing.
    if (g_config.decalSolidSurfaces && mesh.isDecal && mat && !isEffect && !isEffectFx &&
        DecalSolid::DrawsSolid(mesh.alphaBlendEnabled, mesh.alphaTestEnabled, mesh.alphaTestType,
                               mesh.alphaTestRef)) {
        const bool hadTest = mesh.alphaTestEnabled;
        const uint8_t refBefore = mesh.alphaTestRef;
        mesh.isDecal = false;
        mesh.vertexAlphaModulate = false;
        mesh.alphaTestEnabled = false;
        mesh.alphaTestType = DecalSolid::kVkAlways;
        static std::atomic<int> sSolidLogs{0};
        if (sSolidLogs.fetch_add(1, std::memory_order_relaxed) < 32) {
            NiTexture* dt = diffuseSrc;
            _MESSAGE("FO4RemixPlugin: [Decal] solid surface kept as geometry (the game draws it opaque): "
                     "shape=\"%s\" diffuse=\"%s\" propFlags=%016llX alphaTest=%d(ref %u) at (%.0f,%.0f,%.0f)",
                     tri->m_name.c_str() ? tri->m_name.c_str() : "",
                     (dt && dt->name.c_str()) ? dt->name.c_str() : "",
                     (unsigned long long)propFlagsEarly, hadTest ? 1 : 0, (unsigned)refBefore,
                     tri->m_worldTransform.pos.x, tri->m_worldTransform.pos.y,
                     tri->m_worldTransform.pos.z);
        }
    }
    // Effect emitters: the effect property's bits 26/27 are not the lighting
    // decal flags (the fluorescent tube carries both), and the decal path
    // would strip the emission. Opacity: the emitter is a solid light
    // surface. A blended source keeps its texture's coverage as a cutout
    // (InsLights01 draws the strips out of InstitutePanel02_d); without a
    // texture it is opaque. Additive / blended emissive instances are not
    // light sources to the path tracer.
    if (isEffect) {
        mesh.isDecal = false;
        mesh.vertexAlphaModulate = false;
        // A light source lights the room whether or not the camera sees it:
        // exempt from the engine-draw occlusion signal.
        mesh.engineIbPtr    = 0;
        mesh.engineIbOffset = 0;
        if (mesh.alphaBlendEnabled) {
            mesh.alphaBlendEnabled = false;
            if (effInfo.texture) {
                mesh.alphaTestEnabled = true;
                mesh.alphaTestType    = 4;    // VK_COMPARE_OP_GREATER
                mesh.alphaTestRef     = 127;
            }
        }
        if (!effInfo.texture) mesh.alphaTestEnabled = false;
    }
    // Visual effects keep the engine's blend. The effect property's bits
    // 26/27 are not the lighting decal flags. Opacity takes the vertex alpha
    // when the shape carries a colour stream (fades at card edges and along
    // beams). No OMM (texture animation and one-frame lifetimes make a bake
    // pointless) and exempt from the engine-draw occlusion signal (the
    // renderer already gates effects on the engine drawing them).
    // Dissolving lighting mesh: a visual effect with its material otherwise
    // intact (decal tags, vertex alpha and emission stay as resolved).
    if (animatedAlphaFx) {
        mesh.isEffect = true;
        mesh.animatedAlpha = true;
        mesh.ignoreOpacityMicromap = true;
        mesh.engineIbPtr    = 0;
        mesh.engineIbOffset = 0;
        state.isEffectFx = true;
        state.animatedAlpha = true;
    }
    if (isEffectFx) {
        mesh.isEffect = true;
        mesh.isDecal = false;
        mesh.isTwoSided = true;
        mesh.ignoreOpacityMicromap = true;
        mesh.engineIbPtr    = 0;
        mesh.engineIbOffset = 0;
        mesh.vertexAlphaModulate = applyVertexColors &&
            (mesh.alphaBlendEnabled || mesh.alphaTestEnabled);
        state.isEffectFx = true;
        // Animated effect (a controller on the property): the engine fades
        // it through the material alpha and the property alpha, so it takes
        // their live product every frame ([Effects] AnimatedAlpha), and is
        // left out while it is 0 (the chargen mirror's steam streaks).
        if (g_config.effectsAnimatedAlpha && !fxInfo.sightReticle &&
            *reinterpret_cast<const uintptr_t*>(reinterpret_cast<uintptr_t>(static_cast<NiProperty*>(tri->shaderProperty)) +
                                                Layout::NiObjectNET::kController)) {
            mesh.animatedAlpha = true;
            state.animatedAlpha = true;
        }
        // The effect shader maps a mesh's UVs through the material's offset
        // and scale (the Fat Man's BlastWave tiles its smoke 6 x 4 across the
        // shockwave). Particles apply them in Effects::CaptureParticles.
        mesh.fxUvScale[0]  = fxInfo.uvScale[0];
        mesh.fxUvScale[1]  = fxInfo.uvScale[1];
        mesh.fxUvOffset[0] = fxInfo.uvOffset[0];
        mesh.fxUvOffset[1] = fxInfo.uvOffset[1];
        if (fxInfo.uvScale[0] != 1.0f || fxInfo.uvScale[1] != 1.0f ||
            fxInfo.uvOffset[0] != 0.0f || fxInfo.uvOffset[1] != 0.0f) {
            for (auto& v : mesh.vertices) {
                v.texcoord[0] = v.texcoord[0] * fxInfo.uvScale[0] + fxInfo.uvOffset[0];
                v.texcoord[1] = v.texcoord[1] * fxInfo.uvScale[1] + fxInfo.uvOffset[1];
            }
        }
    }

    // ---- Lit vertex alpha ([Materials] LitVertexAlpha, 2026-12-05) ----
    // The lighting pixel shader multiplies the vertex-colour alpha into the
    // diffuse alpha before the alpha test and the blend whenever the shape
    // applies its colour stream, not only for decals with SLSF1 Vertex_Alpha:
    // leaf piles (LeafPile01-04, FallenLeaves01AlphaNoDecal.bgsm, test
    // Greater 115) carry texture alpha 125-255, which never fails, and cut
    // their edges with vertex alpha 37-255 (SLSF1 bit 3 clear). Without the
    // multiply the piles drew as solid slabs. A stream whose alpha is all 255
    // changes nothing and is left alone (material keys stay the same).
    // Decals keep [Materials] DecalVertexAlpha (SLSF1 Vertex_Alpha gated).
    // Only materials named in [Materials] LitVertexAlphaMaterials (comma-
    // separated substrings of the material path): trees, gore caps and other
    // lit meshes keep unrelated data in their vertex alpha, and multiplying
    // it chopped tree branches into pieces.
    // Facial hair outside the palette technique (stubble.bgsm on Beard01: a
    // blended HairTint decal, SLSF1 bit 3 clear) always fades by it: the
    // stubble texture tiles over the whole mesh and only the vertex alpha
    // (0 at 110 of 676 vertices) ends it softly on the cheeks and neck.
    const bool hairVa = g_config.litVertexAlpha && mat && !isGrayscaleToPalette &&
        mat->GetType() == BSLightingShaderMaterialBase::kType_HairTint;
    bool litVaMaterial = hairVa;
    if (!hairVa && g_config.litVertexAlpha && g_config.litVertexAlphaMaterials[0]) {
        const char* vaMat = "";
        if (NiProperty* prop = tri->shaderProperty) {
            const char* pn = static_cast<NiObjectNET*>(prop)->m_name.c_str();
            if (pn) vaMat = pn;
        }
        const char* list = g_config.litVertexAlphaMaterials;
        while (*list && !litVaMaterial) {
            const char* end = list;
            while (*end && *end != ',') ++end;
            char needle[64];
            size_t n = static_cast<size_t>(end - list);
            while (n && list[n - 1] == ' ') --n;
            while (n && *list == ' ') { ++list; --n; }
            if (n && n < sizeof(needle)) {
                std::memcpy(needle, list, n);
                needle[n] = 0;
                litVaMaterial = NameContainsCI(vaMat, needle);
            }
            list = *end ? end + 1 : end;
        }
    }
    if (litVaMaterial && !isEffect && !isEffectFx && (hairVa || !mesh.isDecal) && applyVertexColors &&
        !mesh.vertexAlphaModulate && !mesh.vertexAlphaOnly &&
        (mesh.alphaTestEnabled || mesh.alphaBlendEnabled) && !mesh.vertices.empty()) {
        uint32_t partial = 0;
        for (const auto& v : mesh.vertices) {
            if (((v.color >> 24) & 0xFFu) != 0xFFu) ++partial;
        }
        if (partial != 0) {
            mesh.vertexAlphaModulate = true;
            static std::atomic<int> sLitVaLogs{0};
            const int n = sLitVaLogs.fetch_add(1, std::memory_order_relaxed);
            if (n < 32 || (n & (n - 1)) == 0) {
                _MESSAGE("FO4RemixPlugin: [LitVertexAlpha] #%d shape=\"%s\" test=%d ref=%u blend=%d "
                         "vertices %u of %zu below 255",
                         n, tri->m_name.c_str() ? tri->m_name.c_str() : "", mesh.alphaTestEnabled ? 1 : 0,
                         (unsigned)mesh.alphaTestRef, mesh.alphaBlendEnabled ? 1 : 0, partial,
                         mesh.vertices.size());
            }
        }
    }

    // ---- Palette vertex alpha ([Materials] PaletteVertexAlpha, 2026-09-23
    // "inverted beards" fix) ----
    // Every grayscale-to-palette pixel shader multiplies the diffuse alpha by
    // the vertex-colour alpha before the alpha test and the blend
    // (Shaders011.fxp, e.g. technique 0x04001103: `mad r0.w, t0.a, v6.w,
    // -cb2[1].w ; discard_nz lt`; hair 0x04028103 the same), whatever SLSF1
    // Vertex_Alpha says. Hair and beard cards fade their strand tips and card
    // edges to vertex alpha 0 (Beard01: 110 of 676 vertices; HairMale04_
    // Hairpart2: 63 of 310). The colour stream is not applied to palette
    // meshes (vertex RGB is the row selector), which also dropped the alpha:
    // the faded edges drew solid and filled the gaps between strands. Carry
    // the alpha alone (RGB stays white) and let the instance modulate the
    // texture alpha with it.
    uint32_t paletteVtxAlphaZero = 0, paletteVtxAlphaPartial = 0;
    if (g_config.paletteVertexAlpha && isGrayscaleToPalette && !applyVertexColors &&
        (mesh.alphaTestEnabled || mesh.alphaBlendEnabled) &&
        (parsed.vertexDesc & (1ULL << 49)) != 0 && parsed.vbData &&
        parsed.vertexSize > 0 && parsed.vbCount == mesh.vertices.size()) {
        const uint64_t d = parsed.vertexDesc;
        // Same attribute base as the parser (ParseSnapshotGeometry: facegen
        // BSDynamicTriShape nibbles are already record-relative).
        const uint32_t shift = tri->GetAsBSDynamicTriShape() ? 0u : (uint32_t)((d >> 4) & 0xF);
        const uint32_t oColor = (shift + (uint32_t)((d >> 24) & 0xF)) * 4;
        if (oColor + 4 <= parsed.vertexSize) {
            for (size_t i = 0; i < mesh.vertices.size(); ++i) {
                const uint8_t a = parsed.vbData[i * parsed.vertexSize + oColor + 3];
                if (a == 0) ++paletteVtxAlphaZero;
                else if (a != 255) ++paletteVtxAlphaPartial;
                // Packed B8G8R8A8 (see the parser): alpha in the top byte.
                mesh.vertices[i].color = ((uint32_t)a << 24) | 0x00FFFFFFu;
            }
            if (paletteVtxAlphaZero + paletteVtxAlphaPartial != 0) {
                mesh.vertexAlphaModulate = true;
            } else {
                for (auto& v : mesh.vertices) v.color = 0xFFFFFFFFu;
            }
        }
    }

    // ---- Palette rows per vertex ([Effects] PaletteVertexRows) ----
    // An effect palette's row is the vertex colour's red x the base colour's
    // green, per vertex (the effect palette pixel shaders in Shaders011.fxp).
    // The laser rifle's muzzle ring (RingMesh003, WepLaserRedRingGrad) puts
    // its rim vertices on rows 0..0.13, which are black: its rim fades out.
    // The colour stream is not parsed for palette meshes, so the row bytes
    // are read here and turned into a vertex colour in phase 2.
    if (g_config.effectsPaletteVertexRows && isEffectFx && isGrayscaleToPalette &&
        fxInfo.paletteTexture && (parsed.vertexDesc & (1ULL << 49)) != 0 && parsed.vbData &&
        parsed.vertexSize > 0 && parsed.vbCount == mesh.vertices.size()) {
        const uint64_t d = parsed.vertexDesc;
        const uint32_t shift = tri->GetAsBSDynamicTriShape() ? 0u : (uint32_t)((d >> 4) & 0xF);
        const uint32_t oColor = (shift + (uint32_t)((d >> 24) & 0xF)) * 4;
        if (oColor + 4 <= parsed.vertexSize) {
            bool allFull = true;
            paletteVertexRows.resize(mesh.vertices.size());
            for (size_t i = 0; i < mesh.vertices.size(); ++i) {
                // The stream is R, G, B, A bytes: red is byte 0.
                const uint8_t r = parsed.vbData[i * parsed.vertexSize + oColor];
                paletteVertexRows[i] = r;
                if (r != 255) allFull = false;
            }
            if (allFull) paletteVertexRows.clear();
        }
    }

    // ---- Landscape layer weights ([Terrain] BlendLayers) ----
    // The landscape VS passes TEXCOORD3 -- the vertex's landscape-data
    // attribute (vertexDesc nibble 8, flag bit 44+7) -- straight through as
    // the pixel shader's four layer weights (TEXCOORD7). Four UNORM bytes.
    if (isLandscapeMat && parsed.vbData && parsed.vertexSize > 0 &&
        parsed.vbCount == mesh.vertices.size()) {
        const uint64_t d = parsed.vertexDesc;
        const uint32_t shift = tri->GetAsBSDynamicTriShape() ? 0u : (uint32_t)((d >> 4) & 0xF);
        const uint32_t oLand = (shift + (uint32_t)((d >> 32) & 0xF)) * 4;
        const bool hasLand = (d & (1ULL << 51)) != 0;
        static std::atomic<int> sLandLogs{0};
        if (hasLand && oLand + 4 <= parsed.vertexSize) {
            const size_t n = mesh.vertices.size();
            terrainWeights.resize(n * TerrainBake::kMaxLayers);
            double sumAll = 0.0;
            uint32_t layersUsed = 0;
            for (size_t i = 0; i < n; ++i) {
                const uint8_t* w = parsed.vbData + i * parsed.vertexSize + oLand;
                float s = 0.0f;
                for (uint32_t k = 0; k < TerrainBake::kMaxLayers; ++k) {
                    terrainWeights[i * 4 + k] = w[k] * (1.0f / 255.0f);
                    s += terrainWeights[i * 4 + k];
                    if (w[k]) layersUsed |= 1u << k;
                }
                sumAll += s;
            }
            // The engine's weights sum to ~1 per vertex; anything else means
            // the attribute is not what this decode assumes -- keep layer 0.
            const double meanSum = n ? sumAll / (double)n : 0.0;
            const bool plausible = meanSum > 0.6 && meanSum < 1.4;
            if (sLandLogs.fetch_add(1, std::memory_order_relaxed) < 24) {
                _MESSAGE("FO4RemixPlugin: [Terrain] weights shape=\"%s\" verts=%zu desc=%016llX "
                         "offset=%u meanSum=%.3f layersUsed=0x%X%s",
                         tri->m_name.c_str() ? tri->m_name.c_str() : "", n,
                         (unsigned long long)d, oLand, meanSum, layersUsed,
                         plausible ? "" : " -- implausible, first layer only");
            }
            if (!plausible) terrainWeights.clear();
        } else if (sLandLogs.fetch_add(1, std::memory_order_relaxed) < 24) {
            _MESSAGE("FO4RemixPlugin: [Terrain] shape=\"%s\" has no landscape data "
                     "(desc=%016llX offset=%u stride=%u) -- first layer only",
                     tri->m_name.c_str() ? tri->m_name.c_str() : "", (unsigned long long)d,
                     oLand, (unsigned)parsed.vertexSize);
        }
    }

    // ---- 1st-person viewmodel tag (2026-07-18) ----
    // Descendants of PlayerCharacter::firstPersonSkeleton live in the
    // engine's synthetic origin-local 1P space; OnFrame re-anchors them to
    // the live camera every frame and hides them while the engine has the
    // 1P root culled (see ExtractedMesh::isViewModel). Positive result is
    // cached on the DrawableState -- a live geometry can't migrate between
    // skeletons (despawn/reload replaces the pointers and the map entry).
    if (g_config.viewModelEnabled) {
        if (!state.isViewModel && SemanticCapture::IsViewModelGeometry(tri)) {
            state.isViewModel = true;
        }
        mesh.isViewModel = state.isViewModel;
        mesh.isSightReticle = state.isViewModel && isEffectFx && fxInfo.sightReticle;
        if (state.isViewModel && isEffectFx && fxInfo.hasFalloff) {
            mesh.hasFalloff = true;
            for (int k = 0; k < 4; ++k) mesh.falloff[k] = fxInfo.falloff[k];
        }
        if (state.isViewModel && !mesh.isSightReticle) {
            const char* sn = tri->m_name.c_str();
            mesh.isSightGlass = Effects::IsSightGlassName(sn);
        }
        // Pip-Boy screen feed target (2026-07-18 v2): the 1P "Screen:0"
        // leaf is the display surface the engine paints the Scaleform UI
        // onto via a draw the capture pipeline never sees ([LiveTex]
        // silent). Tag it so the feed override below can replace its
        // textures with the captured UI layer.
        if (g_config.pipboyScreenFeed && state.isViewModel &&
            !state.isPipboyScreen) {
            const char* nm = tri->m_name.c_str();
            if (nm && strcmp(nm, "Screen:0") == 0) {
                state.isPipboyScreen = true;
                SemanticCapture::RegisterPipboyScreenDrawable(hash);
            }
        }
    }

    // World effect shell with view-angle falloff (the Fat Man's fireball
    // dome, CoreSphereMesh; shockwave shells): the effect shader fades it
    // per pixel by the angle to the camera, so its silhouette is soft. OnFrame
    // does the same per vertex every frame, through the vertex alpha.
    // Not for skinned shapes: the per-frame vertex refresh sends the mesh
    // again without its skinning, which drops it out of place.
    if (isEffectFx && fxInfo.hasFalloff && !mesh.isViewModel && g_config.effectsFalloffShells && !isSkinned &&
        (mesh.alphaBlendEnabled || mesh.alphaTestEnabled)) {
        mesh.falloffPerVertex = true;
        for (int k = 0; k < 4; ++k) mesh.falloff[k] = fxInfo.falloff[k];
        mesh.vertexAlphaModulate = true;
    }
    // Animated world effect mesh ([Effects] LiveMeshes): its controllers
    // change the base colour, emissive multiple, alpha and UV offset and
    // scale while it plays (the Fat Man's shockwave turns from blue to
    // orange and fades in half a second; its ring starts black). OnFrame
    // rewrites the vertex colour, alpha and UVs from the live values every
    // frame. The base colour moves from the diffuse tint into the vertex
    // colour, except for palette effects, whose colour is the palette.
    if (isEffectFx && mesh.animatedAlpha && !mesh.isViewModel && !fxInfo.sightReticle && !isSkinned &&
        g_config.effectsLiveMeshes && (mesh.alphaBlendEnabled || mesh.alphaTestEnabled)) {
        mesh.fxLive = true;
        mesh.fxLiveColor = !fxInfo.paletteTexture;
        for (int k = 0; k < 3; ++k) mesh.fxColor[k] = fxInfo.color[k];
        mesh.fxScale = fxInfo.scale;
        mesh.vertexAlphaModulate = true;
    }

    // ---- Rigid actor attachment tag (2026-09-23 animation sync) ----
    // A rigid part whose parent chain reaches an actor's 3D root (equipped
    // weapon + mods, rigid hair, helmets) or the 1P root. Tick re-reads its
    // pose together with the skinned bones ([Skinning] SyncRigidAttachments).
    // Tagged regardless of the setting so it can be switched on live; the
    // positive result is cached like isViewModel (a live geometry does not
    // migrate between owners -- re-equips create new geometry).
    // The owner key (animOwner) groups the part with its actor's skinned
    // parts: bone throttles decide per owner, and the rigid sync holds an
    // owner's attachments on ticks its bones were not sent.
    if (!isSkinned) {
        if (state.isViewModel) {
            state.animOwner = SkinnedMeshes::kViewModelOwner;
        } else if (!state.actorAttached) {
            const uintptr_t owner = SemanticCapture::FindActorOwner(tri);
            if (owner != 0) {
                state.actorAttached = true;
                state.animOwner = owner;
            }
        }
        mesh.isActorAttached = state.actorAttached || state.isViewModel;
        // [Replacements] StableMeshKeys: the reference's model, shape name and
        // shape index. Actor parts and the 1st-person graph are named by
        // their content at submit.
        if (g_config.stableMeshKeys && !mesh.isActorAttached) {
            AssetKeys::MeshPathName(tri, tri->m_name.c_str(), mesh.meshAssetName);
        }
    }

    // ---- Skinned drawable wiring (2026-07-08) ----
    if (isSkinned) {
        uint32_t boneCount = 0;
        if (!SkinnedMeshes::Register(hash, tri, boneCount)) {
            // Skin instance not ready yet (streaming) or failed validation:
            // standard retry-next-tick contract.
            return false;
        }
        // Owner key: parts of one actor throttle together, and its rigid
        // attachments follow its bone ticks (see animOwner).
        if (state.animOwner == 0) {
            state.animOwner = state.isViewModel ? SkinnedMeshes::kViewModelOwner
                                                : SemanticCapture::FindActorOwner(tri);
        }
        SkinnedMeshes::SetOwner(hash, state.animOwner);
        // Blend indices reference the skin instance's bone array; clamp any
        // out-of-range index to bone 0 rather than letting the runtime's
        // skinning shader read a garbage matrix slot. Clamps are LOGGED
        // (capped): a nonzero count means the VB indexes a bigger bone table
        // than Register derived -- the clamp visual is vertices spiking
        // toward the skeleton root, so this must be treated as a bug signal,
        // not sanitization noise.
        uint32_t clamped = 0, maxIdx = 0;
        for (auto& idx : parsed.blendIndices) {
            if (idx > maxIdx) maxIdx = idx;
            if (idx >= boneCount) { idx = 0; ++clamped; }
        }
        if (clamped > 0) {
            static std::atomic<int> sClampLogs{0};
            if (sClampLogs.fetch_add(1, std::memory_order_relaxed) < 12) {
                _MESSAGE("FO4RemixPlugin: [Skinning] shape \"%s\" clamped %u/%zu "
                         "blend indices (max=%u boneCount=%u)",
                         tri->m_name.c_str() ? tri->m_name.c_str() : "",
                         clamped, parsed.blendIndices.size(), maxIdx, boneCount);
            }
        }
        mesh.hasSkinning  = true;
        mesh.boneCount    = boneCount;
        mesh.blendWeights = std::move(parsed.blendWeights);
        mesh.blendIndices = std::move(parsed.blendIndices);
        // Another body than the one drawn now ([Skinning] FollowBodyChanges).
        mesh.skinGeometrySig = parsed.skinGeometrySig;
        if (state.skinGeometrySig != 0 && mesh.skinGeometrySig != state.skinGeometrySig) mesh.geometryChanged = true;
        // Skinned-key side index (Tick's live app-culled refresh + OnFrame's
        // hidden-geometry skip -- hair-under-hats, 2026-07-08).
        state.isSkinnedActor = true;
        // Dismemberment segments ([Skinning] DismemberSegments): actor
        // meshes with segment data; the submit bakes the shown ranges.
        // BSSubIndexTriShape, or a FaceGen BSDynamicTriShape carrying the
        // NIF's segments ([Skinning] FaceGenSegments: the neck gore head
        // part is hidden by segment, Actor_UpdateHeadPartVisibility
        // 0x140506130). ActorSegmentState draws a part whole when its
        // segment pointer is null or implausible.
        state.actorSegmented = SemanticCapture::ActorSegDataOffset(tri) != 0;
        state.actorSegTris   = tri->numTriangles;
        // Heads, mouths, eyes and beards have positions of their own, which the game
        // moves with the expression. Another shape may come under the same entry later.
        const bool movesItsVertices = tri->GetAsBSDynamicTriShape() != nullptr;
        state.watchVertices  = movesItsVertices;
        mesh.gameMovesVertices = movesItsVertices;
        // Instance transform = bare Beth->Remix mirror P. The bone matrices
        // (queued per Tick by SkinnedMeshes::UpdateAndQueue) take bind-pose
        // model space -> Beth WORLD space, so the instance carries only the
        // mirror -- which is also what makes the runtime's facing flip fire
        // (isObjectToWorldMirrored, same mechanism as BatchedMirrorBase).
        static const float kMirrorP[3][4] = {
            { 0.0f, 1.0f, 0.0f, 0.0f },
            { 1.0f, 0.0f, 0.0f, 0.0f },
            { 0.0f, 0.0f, 1.0f, 0.0f },
        };
        std::memcpy(mesh.worldTransform, kMirrorP, sizeof(kMirrorP));
    }

    // Detect FO4 worldspace LOD chunk and tag the mesh so OnFrame can apply
    // a spatial filter (skip-when-player-is-inside-coverage). Two patterns
    // identified by the 2026-04-28 parent-chain diagnostic:
    //   parent1.name == "chunk", parent2.name in {"4","8","16","32"} -> terrain LOD
    //     chunkExtent = level * 4096 (one cell == 4096 Beth units)
    //   parent2.name == "obj"                                        -> object LOD
    //     chunkExtent = 16384 (level-4 equivalent; refine if logs show otherwise)
    {
        const char* p1Name = nullptr;
        const char* p2Name = nullptr;
        if (state.parent1) {
            p1Name = static_cast<NiAVObject*>(state.parent1)->m_name.c_str();
        }
        if (state.parent2) {
            p2Name = static_cast<NiAVObject*>(state.parent2)->m_name.c_str();
        }
        float lodLevel = 0.0f;
        if (p1Name && p2Name && std::strcmp(p1Name, "chunk") == 0) {
            // parent2.name is a digit string identifying LOD level.
            if      (std::strcmp(p2Name, "4")  == 0) lodLevel = 4.0f;
            else if (std::strcmp(p2Name, "8")  == 0) lodLevel = 8.0f;
            else if (std::strcmp(p2Name, "16") == 0) lodLevel = 16.0f;
            else if (std::strcmp(p2Name, "32") == 0) lodLevel = 32.0f;
        } else if (p2Name && std::strcmp(p2Name, "obj") == 0) {
            lodLevel = 4.0f;  // assumed; refine with diagnostic if wrong
        }
        // The name pattern is a guess from parent names; the scene graph is
        // authoritative. A shape whose chain passes the node every attached
        // cell's 3D root hangs under (TES+0x20) is full-detail cell content,
        // and tagging it LOD hands it to the LOD residency rules, which hide
        // a leaf that never reaches a LOD root as "detached" (Diamond City
        // audit 2026-09-23, the research notes).
        if (lodLevel > 0.0f && SemanticCapture::IsUnderCellContainer(tri)) {
            static std::atomic<int> sFullDetailLogs{0};
            if (sFullDetailLogs.fetch_add(1, std::memory_order_relaxed) < 32) {
                _MESSAGE("FO4RemixPlugin: [LodClassify] hash=0x%llX \"%s\" p1=\"%s\" p2=\"%s\" "
                         "matches the LOD name pattern but hangs under the cell container: "
                         "kept as full detail",
                         (unsigned long long)hash,
                         tri->m_name.c_str() ? tri->m_name.c_str() : "",
                         p1Name ? p1Name : "", p2Name ? p2Name : "");
            }
            lodLevel = 0.0f;
        }
        // [Culling] LodEngineResidency: a leaf under the terrain or object
        // LOD tree that the name pattern misses (a deeper block hierarchy)
        // is LOD all the same -- tag it so the engine's LOD state governs
        // it, instead of it drawing as a plain static over full detail.
        // Footprint unknown (extent 0): no loaded-grid test, no
        // replacement hold; the chain and segment tests still apply.
        uint8_t treeKind = 0;
        if (lodLevel <= 0.0f && g_config.cullingLodEngineResidency) {
            treeKind = SemanticCapture::ClassifyLodTree(tri);
        }
        if (lodLevel > 0.0f || treeKind != 0) {
            mesh.isLODChunk   = true;
            mesh.chunkOriginX = tri->m_worldTransform.pos.x;
            mesh.chunkOriginY = tri->m_worldTransform.pos.y;
            mesh.chunkExtent  = lodLevel * 4096.0f;
            // Mirror onto the DrawableState so Tick can maintain the
            // chunk-key index that feeds OnFrame's stale-chunk filter.
            state.isLODChunk  = true;
            state.chunkKind    = treeKind != 0 ? treeKind
                : ((p1Name && std::strcmp(p1Name, "chunk") == 0) ? 1 : 2);
            state.chunkOriginX = mesh.chunkOriginX;
            state.chunkOriginY = mesh.chunkOriginY;
            state.chunkExtent  = mesh.chunkExtent;
            state.chunkSegmented = SemanticCapture::IsSubIndexTriShape(tri);
            // [Culling] LodFollowsMoves: where the leaf was when this mesh,
            // its footprint and its cut were built.
            state.lodResolvedPos[0] = tri->m_worldTransform.pos.x;
            state.lodResolvedPos[1] = tri->m_worldTransform.pos.y;
            state.lodResolvedPos[2] = tri->m_worldTransform.pos.z;
            state.lodResolvedPosValid = true;
        }
    }
    CheckTerrainFootprint(tri, state, hash, mesh,
                          !(g_config.asyncMeshParse && !isEffectFx) ? "sync parse"
                          : mesh.engineSource ? "async parse, engine records"
                                              : "async parse");

    ResolverTrace::g_lastStep.store(Trace::kBuildMeshOK, std::memory_order_relaxed);

    // (Material fetch + landscape gate hoisted above the parse, 2026-07-09 --
    // the cached-retry path needs the material before phase 1 would run.)

    // ---- Metal conversion, take 2 (spec-gloss -> metal-rough, 2026-07-02) ----
    // FO4's "shiny metal" pathway is BSLightingShaderMaterialEnvmap: near-
    // black diffuse + kSpecularColor*fSpecularColorScale + cubemap*
    // fEnvmapScale. The path tracer replicates none of that, so untreated
    // envmap materials render as black dielectric voids. Session 2026-07-02
    // log: every user-reported black class (PArig02 power-armor stands,
    // PicketFenceB LODs, street lamps, workstations) is matType==kType_Envmap
    // with the SLSF1_Environment_Mapping propFlags bit set, while fine-
    // rendering controls (picture frames, TVs, vans) are kType_Default.
    //
    // Take 1 (506e5e7, reverted in bb2a02f) targeted this class but failed
    // three ways, each fixed here:
    //   - Gated on fEnvmapScale > 0.01, which skipped the very objects it
    //     was built for (the PA stand reads envScale ~0). Classify on
    //     GetType() alone; log envScale for diagnostics only.
    //   - metallic = 0.9 * envScale: authored-low scales (ShotgunReceiver
    //     0.20) came out nearly dielectric. envScale is a reflection-
    //     intensity knob, not a metalness signal. Modulate by fSmoothness
    //     instead -- wetness-style envmaps (tree bark is kType_Envmap!)
    //     author low smoothness, real metals author high -- with a 0.2
    //     participation floor so nothing classified is fully dielectric.
    //   - Albedo lift BLENDED toward the spec tint, washing white-spec
    //     weapons toward white/sepia. Replaced by a hue-preserving
    //     luminance floor on the diffuse (dark pixels scaled up keeping
    //     their hue, bright pixels untouched) -- see AlbedoLumFloor_Apply.
    // In-game verification (2026-07-02): the luminance floor is the piece
    // that recovers the black objects; the metallic/roughness constants did
    // NOT help -- Remix's metal BRDF takes F0 from albedo, so floor-lifted
    // albedo x high metallic still reads near-black (the metallic constant
    // fights the floor). Both derivations are therefore opt-in via
    // [Materials] MetalMetallicEnabled / MetalRoughnessEnabled, default OFF;
    // when off, materials keep the legacy constants (metallic 0, rough 0.8).
    // (albedoLumFloor is declared at function scope for the retry cache.)
    // FaceGen parts are excluded: eyeballs and their wet overlay report
    // kType_Envmap (==1) exactly like a power-armor stand, so they were being
    // run through a conversion meant for painted metal. The damage was the
    // albedo luminance floor -- AlbedoLumFloor_Apply multiplies sub-floor
    // pixels by up to 6x with per-channel clamping, then neutral-fills what is
    // still too dark. On an iris that blows the saturated darks toward white
    // (the brightest channel clamps first, destroying the hue ratio) and turns
    // the pupil flat grey: the "white iris" symptom, 2026-07-31.
    // ---- Wet films ([Materials] WetFilmOverlays, 2026-12-02) ----
    // A blended decal with an envmap material is a film of water over the
    // surface: PlayerHouse_ShowerFXWaterMesh (WaterSurfaceDrops_d, mid-grey
    // at ~40% alpha, full gloss, envScale 5) draws the shower's wet sheen.
    // The metal conversion below made it 85% metal with a lifted albedo --
    // dark metallic speckles over the tiles. Water is a dielectric: no metal
    // conversion and no albedo floor, roughness from the gloss channel only
    // (no decal floor, no specular-level ramp), so the sheen survives.
    // Only a decal whose diffuse is water: many glossy painted decals are
    // blended envmap decals too (the vault suit's 111, power armour and door
    // decals), and as films they lost their colour and cutout.
    // A decal with no colour texture of its own (none bound, or the engine's
    // DefaultTexture_* placeholder) is a gloss-only layer, e.g.
    // PA_T51_BodyDECAL: it stays a clear film. As a decal it showed the
    // placeholder as a flat purple plate (2026-12-15).
    const bool wetFilmCandidate = g_config.wetFilmOverlays && !isFaceGenPart && !isEffect && mat &&
                         mesh.isDecal && mesh.alphaBlendEnabled &&
                         mat->GetType() == BSLightingShaderMaterialBase::kType_Envmap;
    const char* wetDiffuse = (wetFilmCandidate && diffuseSrc && diffuseSrc->name.c_str()) ? diffuseSrc->name.c_str() : "";
    // Water words are matched on the file name only, so a folder name (a
    // mod's, or WaterTower signage paths) does not make a painted decal clear.
    const char* wetLeaf = wetDiffuse;
    for (const char* c = wetDiffuse; *c; ++c)
        if (*c == '\\' || *c == '/') wetLeaf = c + 1;
    const bool glossOnly = wetFilmCandidate && (!diffuseSrc || IsEngineDefaultTexture(diffuseSrc));
    wetFilm = wetFilmCandidate &&
              (glossOnly ||
               NameContainsCI(wetLeaf, "water") || NameContainsCI(wetLeaf, "wet") ||
               NameContainsCI(wetLeaf, "drips") || NameContainsCI(wetLeaf, "puddle") ||
               NameContainsCI(wetLeaf, "pond") || NameContainsCI(wetLeaf, "raindrop"));
    if (wetFilmCandidate && !wetFilm) {
        static std::atomic<int> sDryLogs{0};
        if (sDryLogs.fetch_add(1, std::memory_order_relaxed) < 32) {
            _MESSAGE("FO4RemixPlugin: [WetFilm] shape=\"%s\" diffuse=\"%s\" -> not water, kept as a decal",
                     tri->m_name.c_str() ? tri->m_name.c_str() : "", wetDiffuse);
        }
    }
    if (wetFilm) {
        float smooth = std::clamp(mat->fSmoothness, 0.0f, 1.0f);
        mesh.metallicConstant = 0.0f;
        mesh.roughnessConstantOverride = (std::max)(1.0f - smooth, 0.03f);
        // The film is clear water over the surface: a thin-walled translucent
        // layer (IOR 1.33, white transmittance) that keeps its normal map, so
        // the drops show as glossy bumps and the surface's own colour shows
        // through. As a blended decal its grey drop colour replaced the tile's.
        mesh.isWetFilm = true;
        mesh.isGlass = true;
        mesh.glassIor = 1.33f;
        mesh.glassTransmittance[0] = mesh.glassTransmittance[1] = mesh.glassTransmittance[2] = 1.0f;
        mesh.glassDirt = false;
        mesh.isDecal = false;
        mesh.alphaBlendEnabled = false;
        mesh.alphaTestEnabled = false;
        mesh.emissiveTextureHash = 0;
        mesh.emissiveColorR = mesh.emissiveColorG = mesh.emissiveColorB = 0.0f;
        mesh.emissiveIntensity = 0.0f;
        static std::atomic<int> sWetLogs{0};
        if (sWetLogs.fetch_add(1, std::memory_order_relaxed) < 32) {
            _MESSAGE("FO4RemixPlugin: [WetFilm] shape=\"%s\" diffuse=\"%s\" smooth=%.2f envScale=%.2f -> clear thin water (translucent)",
                     tri->m_name.c_str() ? tri->m_name.c_str() : "", wetDiffuse, mat->fSmoothness,
                     static_cast<BSLightingShaderMaterialEnvmap*>(mat)->fEnvmapScale);
        }
    }
    if (g_config.metalConversionEnabled && !wetFilm && !isFaceGenPart && mat &&
        mat->GetType() == BSLightingShaderMaterialBase::kType_Envmap) {
        float smooth = mat->fSmoothness;
        if (smooth < 0.0f) smooth = 0.0f;
        if (smooth > 1.0f) smooth = 1.0f;
        // A *_Dielectric cubemap is Bethesda's reflective non-metal setup
        // (Vault 111 floors and door frames, prewar TVs, bottles, patio
        // furniture: 382 BGSMs). ApplySpecMetal already keeps them dielectric;
        // the constant must not make them 17-85% metal either (2026-12-05).
        NiTexture* const convEnv = static_cast<BSLightingShaderMaterialEnvmap*>(mat)->spEnvTexture;
        const char* const convEnvName = (convEnv && convEnv->name.c_str()) ? convEnv->name.c_str() : "";
        const bool dielectricEnv = g_config.specMetalSkipDielectricEnv && NameContainsCI(convEnvName, "dielectric");
        if (g_config.metalMetallicEnabled && !dielectricEnv) {
            mesh.metallicConstant = g_config.metalMetallic * (0.2f + 0.8f * smooth);
        }

        if (g_config.metalRoughnessEnabled) {
            float rough = 1.0f - smooth;
            if (rough < g_config.metalMinRoughness) rough = g_config.metalMinRoughness;
            if (rough > 0.95f) rough = 0.95f;
            mesh.roughnessConstantOverride = rough;
        }

        float floorF = g_config.metalAlbedoLumFloor;
        if (floorF < 0.0f) floorF = 0.0f;
        if (floorF > 1.0f) floorF = 1.0f;
        albedoLumFloor = (uint8_t)(floorF * 255.0f + 0.5f);

        static std::atomic<int> sMetalLogs{0};
        const int mn = sMetalLogs.fetch_add(1, std::memory_order_relaxed);
        if (mn < 40) {
            const float envScale =
                static_cast<BSLightingShaderMaterialEnvmap*>(mat)->fEnvmapScale;
            // metallic/rough report the APPLIED values (0 / -1 = toggle off,
            // legacy constants in effect).
            _MESSAGE("FO4RemixPlugin: [Metal] #%d shape=\"%s\" envScale=%.2f smooth=%.2f "
                     "spec=(%.2f,%.2f,%.2f)x%.2f -> metallic=%.2f rough=%.2f lumFloor=%u",
                     mn, tri->m_name.c_str() ? tri->m_name.c_str() : "",
                     envScale, mat->fSmoothness,
                     mat->kSpecularColor.r, mat->kSpecularColor.g, mat->kSpecularColor.b,
                     mat->fSpecularColorScale, mesh.metallicConstant,
                     mesh.roughnessConstantOverride, (unsigned)albedoLumFloor);
        }
    }

    // ---- Skin / hair tint (2026-07-08 broken-NPC-colors fix) ----
    // FO4 authors unpigmented/grayscale diffuse maps for tinted body parts and
    // multiplies the real color in at draw time; without it NPCs render pale
    // with gray hair. Two DISTINCT color sources, verified
    // (the research notes):
    //   SKIN -- BSLightingShaderMaterialSkinTint (bodies, hands, rear head):
    //     kTintColor NiColorA at material+0xC0, stored LINEAR. The engine
    //     multiplies it in linear shader space after the sRGB sample decode,
    //     so baking it into the (sRGB-sampled) diffuse needs gamma
    //     compensation t^(1/2.2): srgb_decode(diffuse * t^(1/2.2)) ==
    //     diffuse_linear * t. (User-verified skin colors on this path.)
    //   HAIR -- NPC hair is a BSLightingShaderMaterialGlowmap (type 2) with
    //     the Hair shader flag; the per-NPC hue is NOT in the material, it is
    //     the pEmissiveColor on the PROPERTY (+0xB8, NiColor*) times
    //     fEmitColorScale (+0xC8). Render color = pow(pEmissiveColor*scale,
    //     2.2), i.e. the constant is stored GAMMA -- so baking it into the
    //     sRGB diffuse is a DIRECT multiply, no exponent:
    //     srgb_decode(diffuse * (c*scale)) == diffuse_linear *
    //     pow(c*scale,2.2). (This is why the "teal hair" needed both fixes:
    //     the emissive path is skipped for hair in ExtractEmissiveData, and
    //     the color moves here as a diffuse tint. The shared HairColor_LGrad
    //     LUT's tonal shaping is not yet replicated -- a flat multiply is the
    //     first approximation.)
    // Classes/hair identified by RTTI leaf + the Hair flag, NOT GetType()
    // (live logs showed hair as type 2 where the F4SE enum says HairTint=6).
    // (diffuseTint / paletteLut / paletteRowV are declared at function scope
    // for the retry cache.)
    if (mat) {
        char matLeaf[64] = "";
        SemanticCapture::GetLeafClassName(mat, matLeaf, sizeof(matLeaf));
        const bool isSkinTint =
            std::strcmp(matLeaf, "BSLightingShaderMaterialSkinTint") == 0;
        const bool isHairTintMat =
            std::strcmp(matLeaf, "BSLightingShaderMaterialHairTint") == 0;
        // Hair discriminator: the shared HairColor gradient LUT bound in
        // spLookupTexture. The F4SE kShaderFlags_Hair (bit 46) is WRONG for
        // this build -- it matched landscape terrain and never real hair
        // (2026-07-08 run: 24/24 "hair" tint hits were BSLightingShaderMaterial-
        // Landscape, zero actual hair), the same enum drift that makes hair
        // report GetType()==2. The LUT name is build-independent: exactly one
        // "HairColor_LGrad" texture exists game-wide and only hair binds it.
        const NiTexture* lut = mat->spLookupTexture;
        const char* lutName = (lut && lut->name.c_str()) ? lut->name.c_str() : nullptr;
        const bool isHair = NameContainsCI(lutName, "haircolor");
        mesh.isHair = isHair || isHairTintMat;

        // ---- Hair colour ([Materials] HairColorFromNpc, 2026-09-23
        // facial-hair fix) ----
        // Runs 20/21: every hair, beard and brow shape logged
        // pEmissiveColor = (0,0,0), so the pEmissiveColor branch below baked
        // a BLACK tint (GPU albedo tint 000000): scalp hair rendered black and
        // beards as flat gray blobs (a black albedo lit only by specular).
        // Static analysis (2026-09-23, 1.10.163):
        //   - BSFaceGenUtils::PrepareHeadPartForShaders 0x1406EE750 writes
        //     the hair colour form's remapping index (BGSColorForm +0x30,
        //     only when flags +0x40 bit 1 "remappable" is set; the head
        //     part's own colour at +0x158 wins over TESNPC::GetHairColor
        //     0x140654D80) RAW into material +0xB8 = fLookupScale, for every
        //     head part (hair, beards, brows). Nothing writes pEmissiveColor.
        //   - The technique builder 0x142172540 selects the grayscale-to-
        //     palette technique (0x4000000) when (propFlags & 0x200410) ==
        //     0x10 (GrayscaleToPalette, not FaceGen, not SkinTint) -- hair
        //     included -- and only that technique binds spLookupTexture
        //     (HairColor_LGrad) at t5 with V from fLookupScale.
        //   - HairTint's kTintColor is never uploaded (only SkinTint type 5
        //     uploads a tint).
        // So hair is the palette path the plugin already reproduces, with the
        // engine's per-NPC row sitting in fLookupScale: route it there. Hair
        // (or a HairTint material) outside the palette technique is drawn
        // untinted by the engine, so it stays untinted here -- never black.
        const bool hairLike = (isHair || isHairTintMat) && g_config.hairColorFromNpc;
        const bool hairViaPalette = hairLike && (propFlagsEarly & 0x200410ULL) == 0x10ULL;
        const bool hairUntinted   = hairLike && !hairViaPalette;

        if (hairUntinted) {
            // Engine binds no LUT and uploads no tint for this technique.
        } else if (!hairViaPalette && (isSkinTint || isHairTintMat)) {
            // Material kTintColor, linear-stored -> gamma-compensated bake.
            const float* tc = reinterpret_cast<const float*>(
                reinterpret_cast<uintptr_t>(mat) + 0xC0);
            bool sane = true;
            for (int c = 0; c < 3; ++c)
                if (!(tc[c] >= 0.0f && tc[c] <= 1.0f)) sane = false;
            if (sane) {
                uint32_t packed = 0;
                for (int c = 0; c < 3; ++c) {
                    const float g = std::pow(tc[c], 1.0f / 2.2f);
                    packed = (packed << 8) | (uint32_t)(g * 255.0f + 0.5f);
                }
                diffuseTint = packed;
                // SkinTint textures are authored at about half the brightness
                // the game draws them (FemaleBody_d averages sRGB (104,84,68),
                // a finished FaceGen face (147,122,106), baby Shaun's
                // HeadArms_d (99,72,55)).
                if (isSkinTint && g_config.skinTintSoftLight) {
                    // [Materials] SkinTintSoftLight: the engine's SkinTint
                    // pixel shader (Shaders011.fxp group 8, technique bit
                    // 0x40000) is a W3C soft light in gamma space with
                    // t = kTintColor.rgb as stored (the upload's pow 2.2 and
                    // the shader's pow 1/2.2 cancel) and d = the texel in
                    // gamma, then a linear lerp from the texel by kTintColor.a:
                    //   SL = t < 0.5 ? 2dt + d^2(1 - 2t) : 2d(1 - t) + sqrt(d)(2t - 1)
                    //   albedo = lerp(D, SL^2.2, a)
                    // A material tint can only scale the texel, so the ratio
                    // is taken at the skin textures' average texel. The
                    // per-texel contrast curve is not reproduced.
                    static const float kSkinRef[3] = { 0.41f, 0.33f, 0.27f };
                    const float a = (tc[3] >= 0.0f && tc[3] <= 1.0f) ? tc[3] : 1.0f;
                    float f[3], fmax = 0.0f;
                    for (int c = 0; c < 3; ++c) {
                        const float t = tc[c];
                        const float d = kSkinRef[c];
                        const float sl = t < 0.5f ? 2.0f * d * t + d * d * (1.0f - 2.0f * t)
                                                  : 2.0f * d * (1.0f - t) + std::sqrt(d) * (2.0f * t - 1.0f);
                        // The lerp is linear: blend the linear ratio, then return to gamma.
                        const float linearRatio = 1.0f + a * (std::pow(sl / d, 2.2f) - 1.0f);
                        f[c] = std::pow((std::max)(linearRatio, 0.0f), 1.0f / 2.2f);
                        fmax = (std::max)(fmax, f[c]);
                    }
                    uint32_t fp = 0;
                    for (int c = 0; c < 3; ++c) {
                        fp = (fp << 8) | (uint32_t)((std::min)(1.0f, f[c] / fmax) * 255.0f + 0.5f);
                    }
                    diffuseTint = fp;
                    diffuseTintGain = fmax;
                } else if (isSkinTint) {
                    // [Materials] SkinTintGain: a plain linear gain.
                    diffuseTintGain = std::pow(g_config.skinTintGain, 1.0f / 2.2f);
                }
            }
            static std::atomic<int> sTintLogs{0};
            if (sTintLogs.fetch_add(1, std::memory_order_relaxed) < 96) {
                _MESSAGE("FO4RemixPlugin: [Tint] skin shape=\"%s\" mat=%s "
                         "kTintColor=(%.3f,%.3f,%.3f) a=%.3f -> %06X x%.2f%s",
                         tri->m_name.c_str() ? tri->m_name.c_str() : "",
                         matLeaf, tc[0], tc[1], tc[2], tc[3], diffuseTint, diffuseTintGain,
                         sane ? "" : " (implausible -- ignored)");
            }
        } else if (!hairViaPalette && isHair && state.property) {
            // Property pEmissiveColor * fEmitColorScale, gamma-stored ->
            // direct multiply (no exponent).
            const uintptr_t pp = reinterpret_cast<uintptr_t>(state.property);
            const float* pEmis = *reinterpret_cast<float**>(pp + 0xB8);
            const float scale = *reinterpret_cast<float*>(pp + 0xC8);
            float r = 1.0f, g = 1.0f, b = 1.0f;
            bool sane = false;
            if (pEmis) {
                const float s = (scale >= 0.0f && scale <= 8.0f) ? scale : 1.0f;
                r = pEmis[0] * s; g = pEmis[1] * s; b = pEmis[2] * s;
                sane = (r == r && g == g && b == b);  // reject NaN
                auto clamp01 = [](float v) {
                    return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
                };
                r = clamp01(r); g = clamp01(g); b = clamp01(b);
            }
            if (sane) {
                diffuseTint = ((uint32_t)(r * 255.0f + 0.5f) << 16) |
                              ((uint32_t)(g * 255.0f + 0.5f) << 8) |
                               (uint32_t)(b * 255.0f + 0.5f);
            }
            static std::atomic<int> sHairTintLogs{0};
            if (sHairTintLogs.fetch_add(1, std::memory_order_relaxed) < 24) {
                _MESSAGE("FO4RemixPlugin: [Tint] hair shape=\"%s\" mat=%s "
                         "pEmis=%p emis=(%.3f,%.3f,%.3f) scale=%.3f -> %06X%s",
                         tri->m_name.c_str() ? tri->m_name.c_str() : "", matLeaf,
                         (void*)pEmis, pEmis ? pEmis[0] : 0.0f,
                         pEmis ? pEmis[1] : 0.0f, pEmis ? pEmis[2] : 0.0f, scale,
                         diffuseTint, sane ? "" : " (no color -- untinted)");
            }
        } else if (isGrayscaleToPalette) {
            // General grayscale-to-palette (clothing, clutter, painted wood,
            // vehicles, painted power armor): the diffuse is grayscale and
            // the engine REPLACES the albedo with a palette-LUT fetch.
            // The game's palette PS (blob @0x7b7e68 in Shaders011.fxp,
            // re-disassembled 2026-07-09):
            //   albedo.rgb = LUT(u = pow(diffuse.g, 1/2.2),
            //                    v = GrayscaleToPaletteScale - 1
            //                        + pow(COLOR0.x, 1/2.2))
            // and the lighting VS writes COLOR0 = pow(vertexColor, 2.2) (all
            // 156 lighting vertex shaders with a colour stream), so the two
            // cancel: v = scale - 1 + red byte / 255 (PaletteRowV). Using the
            // mean of the red bytes instead of the mode is wrong (cyan cars,
            // sage "white" picket fences, red T-60 hot-rod paint): the mean
            // of two regions' rows lands
            // BETWEEN palette rows producing colors that exist in no row
            // (bright-purple painted-PA torso).
            //   row: per-mesh MODE of the red byte = dominant palette row
            //     (per-vertex rows can't vary inside one Remix texture).
            //   pixels: ExtractMaterialTexture remaps the diffuse through
            //     the LUT row per-pixel (paletteLut/paletteRowV below) -- a
            //     flat tint can't reproduce the ramp's rust->paint hue
            //     shift. The u=0.75 sample here is only the fallback tint
            //     for undecodable (BC7) diffuses.
            uint32_t rowByte = 255, rowMin = 255, rowMax = 0;
            const bool hasColorStream = (parsed.vertexDesc & (1ULL << 49)) != 0;
            if (hasColorStream && parsed.vbData && parsed.vertexSize > 0) {
                const uint64_t d = parsed.vertexDesc;
                const uint32_t szV = (uint32_t)((d >> 4) & 0xF);
                const uint32_t shift = parsed.isDynamic ? 0u : szV;
                const uint32_t oColor = (shift + (uint32_t)((d >> 24) & 0xF)) * 4;
                if (oColor + 4 <= parsed.vertexSize) {
                    uint32_t histo[256] = {};
                    // vbCount, not tri->numVertices: vbData is the parse-time
                    // COPY (async parse), sized for the snapshot's count.
                    const size_t nV = parsed.vbCount;
                    for (size_t i = 0; i < nV; ++i) {
                        const uint8_t r = parsed.vbData[i * parsed.vertexSize + oColor];
                        ++histo[r];
                        if (r < rowMin) rowMin = r;
                        if (r > rowMax) rowMax = r;
                    }
                    uint32_t best = 0;
                    for (uint32_t b = 0; b < 256; ++b)
                        if (histo[b] > best) { best = histo[b]; rowByte = (uint8_t)b; }
                    // [Materials] PaletteRowsPerPart: kept only when the rows differ.
                    // Hair keeps its one row.
                    if (g_config.paletteRowsPerPart && rowMin < rowMax && !mesh.isHair && nV == mesh.vertices.size()) {
                        partRows.resize(nV);
                        for (size_t i = 0; i < nV; ++i) partRows[i] = parsed.vbData[i * parsed.vertexSize + oColor];
                    }
                }
            }
            // GrayscaleToPaletteScale = fLookupScale (material+0xB8, F4SE
            // NiMaterials.h). The BGSM survey proves it's the load-bearing
            // row selector: every color variant of a shared LUT differs
            // ONLY by this scale (WoodSidingBlue02=0.65, Pink=0.60,
            // GreenLt=0.45 -> the sage row our fences wrongly got, Tan=0.35,
            // White=1.0). 0.0 is authored (T45body01) -- allow it; NaN or
            // out-of-range reads (layout drift) fall back to 1.
            // Record for the retry cache: the cached path re-derives v from
            // this byte + the live material scale instead of re-walking the VB.
            paletteBranch  = true;
            paletteRowByte = rowByte;
            const float scale = mat->fLookupScale;
            const float v = PaletteRowV(scale, rowByte);
            uint32_t pal = 0xFFFFFFu;
            const int st = BsExtraction::SampleLookupColor(
                mat->spLookupTexture, device, /*u=*/0.75f, v, pal);
            if (st == 1) {
                // LUT not read back yet -- retry like any pending texture.
                // Stash phase-1 so the retry skips the parse (mesh is fully
                // built at this point; diffuseTint is still the pre-palette
                // 0xFFFFFF because the tint branches are exclusive).
                if (state.resolveAttempts <= kResolveCacheMaxAttempts) {
                    auto rc = std::make_shared<ResolveCache>();
                    rc->mesh           = std::move(mesh);
                    rc->albedoLumFloor = albedoLumFloor;
                    rc->diffuseTint    = 0xFFFFFFu;
                    rc->paletteBranch  = true;
                    rc->paletteRowByte = rowByte;
                    rc->partRows       = std::move(partRows);
                    state.resolveCache = std::move(rc);
                }
                ResolverTrace::g_lastStep.store(Trace::kPendingDefer,
                                                std::memory_order_relaxed);
                return false;
            }
            if (st == 0) {
                diffuseTint = pal;                   // fallback (BC7 diffuse)
                paletteLut  = mat->spLookupTexture;  // per-pixel engine remap
                paletteRowV = v;
            }
            static std::atomic<int> sGtpLogs{0};
            if (sGtpLogs.fetch_add(1, std::memory_order_relaxed) < 24) {
                const NiTexture* l = mat->spLookupTexture;
                char spread[32] = "no colour stream";
                if (rowMin <= rowMax) std::snprintf(spread, sizeof(spread), "spread %u..%u", rowMin, rowMax);
                _MESSAGE("FO4RemixPlugin: [Tint] palette shape=\"%s\" mat=%s "
                         "rowByte=%u (%s) scale=%.3f v=%.3f "
                         "lut=\"%s\" st=%d fallback=%06X",
                         tri->m_name.c_str() ? tri->m_name.c_str() : "", matLeaf,
                         rowByte, spread, scale, v,
                         (l && l->name.c_str()) ? l->name.c_str() : "",
                         st, diffuseTint);
            }
        }

        // [Tint] hair: what each hair/beard/brow shape got, with the NPC's
        // colour form read independently for comparison (its remapping index
        // should equal fLookupScale on palette hair) and the alpha state.
        if (hairLike) {
            static std::atomic<int> sHairLogs{0};
            if (sHairLogs.fetch_add(1, std::memory_order_relaxed) < 48) {
                const uintptr_t owner =
                    (state.animOwner != 0 && state.animOwner != SkinnedMeshes::kViewModelOwner)
                        ? state.animOwner : SemanticCapture::FindActorOwner(tri);
                float row = -1.0f;
                uint32_t npcRgb = 0, clfmId = 0;
                const int kind = SemanticCapture::ReadNpcHairColor(owner, &row, &npcRgb, &clfmId);
                const NiTexture* dt = mat->spDiffuseTexture;
                _MESSAGE("FO4RemixPlugin: [Tint] hair shape=\"%s\" mat=%s type=%u propFlags=%016llX "
                         "diffuse=\"%s\" fLookupScale=%.3f npcColour=%08X kind=%d index=%.3f "
                         "rowByte=%u v=%.3f lut=%d alphaTest=%d(ref %u) blend=%d %u/%u "
                         "vtxAlpha=%d(zero %u partial %u of %zu) hairShade=%d -> %s tint=%06X",
                         tri->m_name.c_str() ? tri->m_name.c_str() : "", matLeaf,
                         (unsigned)mat->GetType(), (unsigned long long)propFlagsEarly,
                         (dt && dt->name.c_str()) ? dt->name.c_str() : "",
                         mat->fLookupScale, clfmId, kind, row, paletteRowByte, paletteRowV,
                         paletteLut ? 1 : 0, mesh.alphaTestEnabled ? 1 : 0,
                         (unsigned)mesh.alphaTestRef, mesh.alphaBlendEnabled ? 1 : 0,
                         mesh.srcColorBlendFactor, mesh.dstColorBlendFactor,
                         mesh.vertexAlphaModulate ? 1 : 0, paletteVtxAlphaZero,
                         paletteVtxAlphaPartial, mesh.vertices.size(),
                         (g_config.hairBlendShade && paletteLut &&
                          (propFlagsEarly & 0x40000ULL) && (propFlagsEarly & 0x0C000000ULL) &&
                          mesh.alphaBlendEnabled) ? 1 : 0,
                         hairViaPalette ? "palette LUT (engine row)" : "untinted (no palette technique)",
                         diffuseTint);
            }
        }
    }

    // ---- Translucent glass ([Materials] TranslucentGlass, glass.h) ----
    // Effect-shader glass becomes a thin-walled translucent material. Its
    // blend, test and vertex alpha are cleared as for the cornea, which also
    // keeps the diffuse off the luminance-alpha post-process below.
    mesh.isGlass = mesh.isWetFilm;
    float glassShapeOpacity = 1.0f;  // Glass::Result::shapeOpacity, for the dirt below
    const char* glassWhy = "not judged";
    if (g_config.translucentGlass && isEffectFx && !fxInfo.sightReticle) {
        Glass::Input gin;
        gin.propFlags = fxInfo.propFlags;
        gin.blend     = mesh.alphaBlendEnabled;
        gin.vkSrc     = mesh.srcColorBlendFactor;
        gin.vkDst     = mesh.dstColorBlendFactor;
        gin.skinned   = isSkinned;
        // The actor owner found for the bones or the rigid attachment sync.
        gin.onActor   = state.animOwner != 0 && state.animOwner != SkinnedMeshes::kViewModelOwner;
        gin.viewModel = state.isViewModel || SemanticCapture::IsViewModelGeometry(tri);
        const char* matName = "";
        if (NiProperty* prop = tri->shaderProperty) {
            const char* pn = static_cast<NiObjectNET*>(prop)->m_name.c_str();
            if (pn) matName = pn;
        }
        gin.materialPath = matName;
        gin.texturePath  = fxInfo.textureName ? fxInfo.textureName : "";
        gin.shapeName    = tri->m_name.c_str() ? tri->m_name.c_str() : "";
        std::string glassMesh;
        if (AssetKeys::MeshPathName(tri, gin.shapeName, glassMesh)) {
            const size_t bar = glassMesh.find('|');
            if (bar != std::string::npos) glassMesh.resize(bar);
        } else {
            glassMesh.clear();
        }
        gin.meshPath = glassMesh.c_str();
        for (int k = 0; k < 3; ++k) gin.color[k] = fxInfo.color[k];
        gin.alpha = fxInfo.color[3];
        gin.scale = fxInfo.scale;
        gin.hasFalloff = fxInfo.hasFalloff;
        for (int k = 0; k < 4; ++k) gin.falloff[k] = fxInfo.falloff[k];
        if (applyVertexColors && !mesh.vertices.empty()) {
            // Packed B8G8R8A8: alpha 24-31, red 16-23, green 8-15, blue 0-7.
            double sum[4] = {};
            for (const auto& v : mesh.vertices) {
                sum[0] += (v.color >> 24) & 0xFFu;
                sum[1] += (v.color >> 16) & 0xFFu;
                sum[2] += (v.color >> 8) & 0xFFu;
                sum[3] += v.color & 0xFFu;
            }
            const double n = 255.0 * (double)mesh.vertices.size();
            gin.vertexAlpha = (float)(sum[0] / n);
            for (int k = 0; k < 3; ++k) gin.vertexColor[k] = (float)(sum[1 + k] / n);
        }
        Glass::Result gr;
        const bool glass = Glass::Classify(gin, &gr);
        glassWhy = gr.why ? gr.why : "?";
        if (glass) {
            mesh.isGlass = true;
            glassShapeOpacity = gr.shapeOpacity;
            for (int k = 0; k < 3; ++k) mesh.glassTransmittance[k] = gr.transmittance[k];
            mesh.glassIor = gr.ior;
            mesh.alphaBlendEnabled   = false;
            mesh.alphaTestEnabled    = false;
            mesh.vertexAlphaModulate = false;
            mesh.vertexAlphaOnly     = false;
            mesh.isTwoSided          = true;
            // Glass ignores vertex alpha: no per-frame falloff or live
            // colour rewrite of its vertices.
            mesh.falloffPerVertex    = false;
            mesh.fxLive              = false;
        }
    }
    // A glass-named actor part that ClassifyFx let through only as glass.
    // [ActorGlass] names the verdict once per shape.
    if (isEffectFx && fxInfo.actorGlassOnly) {
        static std::atomic<int> sLines{0};
        static std::mutex s_mx;
        static std::unordered_set<uint64_t> s_seen;
        bool first = false;
        if (sLines.load(std::memory_order_relaxed) < 64) {
            std::lock_guard<std::mutex> lk(s_mx);
            first = s_seen.size() < 4096 && s_seen.insert(hash).second;
        }
        if (first && sLines.fetch_add(1, std::memory_order_relaxed) < 64) {
            _MESSAGE("FO4RemixPlugin: [ActorGlass] shape=\"%s\" hash=0x%llX skinned=%d onActor=%d "
                     "-- %s (%s)", tri->m_name.c_str() ? tri->m_name.c_str() : "",
                     (unsigned long long)hash, isSkinned ? 1 : 0,
                     (state.animOwner != 0 && state.animOwner != SkinnedMeshes::kViewModelOwner) ? 1 : 0,
                     mesh.isGlass ? "drawn as glass" : "left out, not glass", glassWhy);
        }
        if (!mesh.isGlass) return false;
    }
    // An open window's glow card: clear glass, or old glass that keeps its
    // scratched texture ([Lights] WindowGlassDirt; window_lights.h).
    mesh.glassDirt = false;
    if (windowGlass && isEffectFx) {
        mesh.isGlass = true;
        mesh.glassDirt = g_config.lightsWindowGlassDirt;
        for (int k = 0; k < 3; ++k) {
            mesh.glassTransmittance[k] = mesh.glassDirt ? WindowLights::kDirtyGlassTransmittance[k]
                                                        : WindowLights::kGlassTransmittance[k];
        }
        mesh.glassIor = WindowLights::kGlassIor;
        mesh.alphaBlendEnabled   = false;
        mesh.alphaTestEnabled    = false;
        mesh.vertexAlphaModulate = false;
        mesh.vertexAlphaOnly     = false;
        mesh.isTwoSided          = true;
    }
    // [Glass] DirtyTextures: classified glass with a dirt or grime texture
    // (the Porta-Diner's dome, portadiner02dirty_d) keeps it as old glass,
    // like a window's pane. Perfectly clean glass in a dim room shows almost
    // nothing, where the game shows a grimy pane.
    if (mesh.isGlass && !mesh.glassDirt && !mesh.isWetFilm && isEffectFx &&
        g_config.glassDirtyTextures && diffuseSrc) {
        const char* tn = diffuseSrc->name.c_str();
        if (tn && (NameContainsCI(tn, "dirt") || NameContainsCI(tn, "grime") || NameContainsCI(tn, "grimy") ||
                   NameContainsCI(tn, "smudge"))) {
            mesh.glassDirt = true;
        }
    }
    // The dirt's alpha scale ([Glass] DirtStrength): a window's pane as tuned,
    // other dirty glass as the game blends it (TextureAlphaScale::DirtAlphaScale).
    mesh.glassDirtAlphaScale = mesh.glassDirt
        ? TextureAlphaScale::DirtAlphaScale(g_config.glassDirtStrength, windowGlass, glassShapeOpacity,
                                            g_config.glassDirtLayer)
        : 1.0f;

    // ==================================================================
    // end PHASE 1
    // ==================================================================
    }

    // [Materials] PaletteRowsPerPart: a merged piece whose parts bring their own palette rows. They were worked out
    // when its records were read (below, "Rows of merged parts"), which put this shape through the resolver once more.
    if (state.mergeRowsKnown && paletteBranch && paletteLut && mat &&
        (state.mergeRows.empty() || state.mergeRows.size() == mesh.vertices.size())) {
        const float v = PaletteRowV(mat->fLookupScale, state.mergeRow);
        uint32_t pal = 0xFFFFFFu;
        if (BsExtraction::SampleLookupColor(mat->spLookupTexture, device, /*u=*/0.75f, v, pal) == 0) {
            if (paletteRowByte != state.mergeRow || partRows != state.mergeRows) rowGroups = PaletteRowGroups::Groups{};
            diffuseTint    = pal;
            paletteRowV    = v;
            paletteRowByte = state.mergeRow;
            partRows       = state.mergeRows;
        }
    }

    TextureSupply newTextures;
    // Alpha-tested and alpha-blended diffuses take the alpha the game samples
    // (DiffuseBC1Alpha): authored alpha, a BC1 cutout's 1-bit alpha, and 1 for
    // a BC1 texture without transparent texels. LOD geometry and effect-shader
    // shapes take luminance alpha instead (DiffuseAlphaFromLuminance): object
    // LOD atlases are BC1 without alpha, and the game draws their background
    // as dark blobs that the path tracer would show as mirror-like cards.
    const NiTexture* const alphaDiffuse = diffuseSrc;
    const char* const alphaDiffuseName =
        (alphaDiffuse && alphaDiffuse->name.c_str()) ? alphaDiffuse->name.c_str() : nullptr;
    // Dirty glass scales its dirt's alpha ([Glass] DirtStrength).
    const TexturePostProcess diffusePostProcess =
        (mesh.isGlass && mesh.glassDirt) ? TexturePostProcess::DiffuseDirtAlpha
        : !(mesh.alphaTestEnabled || mesh.alphaBlendEnabled) ? TexturePostProcess::None
        : (anyEffect || UsesLuminanceAlpha(mesh.isLODChunk, alphaDiffuseName))
            ? TexturePostProcess::DiffuseAlphaFromLuminance
            : TexturePostProcess::DiffuseBC1Alpha;

    // Stash phase-1 output for a retry (the parse is the expensive part of
    // an attempt; textures normally land within a few ticks of async
    // readback + worker decode). Dropped once the backoff goes exponential
    // so a never-resolving drawable doesn't pin its vertex copy in memory.
    auto stashPhase1Cache = [&]() {
        if (state.resolveAttempts > kResolveCacheMaxAttempts) return;
        if (cached) {
            cached->mesh = std::move(mesh);
            cached->rowGroups = rowGroups;
            state.resolveCache = std::move(cacheHolder);
        } else {
            auto rc = std::make_shared<ResolveCache>();
            rc->mesh           = std::move(mesh);
            rc->albedoLumFloor = albedoLumFloor;
            rc->diffuseTint    = paletteBranch ? 0xFFFFFFu : diffuseTint;
            rc->diffuseTintGain = paletteBranch ? 1.0f : diffuseTintGain;
            rc->paletteBranch  = paletteBranch;
            rc->paletteRowByte = paletteRowByte;
            rc->terrainWeights = terrainWeights;
            rc->paletteVertexRows = paletteVertexRows;
            rc->partRows  = partRows;
            rc->rowGroups = rowGroups;
            state.resolveCache = std::move(rc);
        }
    };

    // ---- Engine grass placements ([Grass] ExpandInstances) ----
    // See ReadGrassInstances. Every placement becomes one entry of the
    // drawable's GPU-instance list: the first in worldTransform, the rest in
    // extraInstances. Nearest to the player first; [Grass] MaxDistance,
    // MaxInstancesPerShape and TrimCellSize bound the list (PickGrassPlacements;
    // Tick updates it in place when the player walks away from where it was
    // built, or when cells add/drop grass).
    bool grassComposed = false;
    if (isGrassShape) {
        static std::atomic<uint64_t> sGrassSeen{0}, sGrassSubmitted{0}, sGrassPending{0},
            sGrassEmpty{0}, sGrassFailed{0}, sGrassPlacements{0}, sGrassDropped{0};
        auto grassStats = [&](const char* why) {
            static std::atomic<uint64_t> sLines{0};
            const uint64_t n = sGrassSeen.load(std::memory_order_relaxed);
            if ((n & (n - 1)) == 0 && sLines.fetch_add(1, std::memory_order_relaxed) < 40) {
                _MESSAGE("FO4RemixPlugin: [Grass] attempts=%llu submitted=%llu pending=%llu "
                         "noPlacements=%llu failed=%llu placements=%llu leftOut=%llu (last: %s "
                         "\"%s\")",
                         (unsigned long long)n,
                         (unsigned long long)sGrassSubmitted.load(),
                         (unsigned long long)sGrassPending.load(),
                         (unsigned long long)sGrassEmpty.load(),
                         (unsigned long long)sGrassFailed.load(),
                         (unsigned long long)sGrassPlacements.load(),
                         (unsigned long long)sGrassDropped.load(), why,
                         tri->m_name.c_str() ? tri->m_name.c_str() : "");
            }
        };
        sGrassSeen.fetch_add(1, std::memory_order_relaxed);
        std::vector<std::array<float, 12>> local;
        GrassDecodeStats gs;
        const uint64_t sigNow = GrassStreamSignature(tri);
        const GrassRead gr = ReadGrassInstances(tri, local, gs);
        if (gr == GrassRead::kPending || gr == GrassRead::kNone) {
            // Readback in flight, or the block's cells have not produced
            // their grass yet: poll (no backoff climb).
            (gr == GrassRead::kPending ? sGrassPending : sGrassEmpty)
                .fetch_add(1, std::memory_order_relaxed);
            grassStats(gr == GrassRead::kPending ? "readback pending" : "no placements yet");
            stashPhase1Cache();
            ResolverTrace::g_lastStep.store(Trace::kPendingDefer, std::memory_order_relaxed);
            return false;
        }
        if (gr == GrassRead::kFailed) {
            sGrassFailed.fetch_add(1, std::memory_order_relaxed);
            static std::atomic<int> sFailLogs{0};
            if (sFailLogs.fetch_add(1, std::memory_order_relaxed) < 16) {
                _MESSAGE("FO4RemixPlugin: [Grass] shape=\"%s\" placements unreadable "
                         "(stride=%u, want 32; entries=%u, max %u; desc=%016llX) -- not submitted",
                         tri->m_name.c_str() ? tri->m_name.c_str() : "", gs.stride,
                         gs.streamEntries, kMaxGrassStreamEntries,
                         (unsigned long long)tri->vertexDesc);
            }
            grassStats("unreadable");
            stashPhase1Cache();
            return false;
        }
        // Compose onto the block's world transform, measure from the player.
        const NiTransform& W = tri->m_worldTransform;
        float pl[3] = {};
        BsExtraction::GetPlayerPosition(pl[0], pl[1], pl[2]);
        std::vector<std::array<float, 12>> comps(local.size());
        for (size_t i = 0; i < local.size(); ++i) {
            ComposeLeafInstance(W, local[i].data(), comps[i].data());
        }
        GrassPick pick;
        PickGrassPlacements(comps, pl, state.grassCells, state.grassCellSize, pick);
        const uint32_t outOfRange = pick.outOfRange, capped = pick.capped;
        const uint32_t keptCells = (uint32_t)pick.cells.size();
        StoreGrassPick(state, pick, sigNow, pl);  // keeps pick.kept
        const std::vector<uint32_t>& kept = pick.kept;
        if (kept.empty()) {
            sGrassEmpty.fetch_add(1, std::memory_order_relaxed);
            grassStats("all placements beyond MaxDistance");
            stashPhase1Cache();
            ResolverTrace::g_lastStep.store(Trace::kPendingDefer, std::memory_order_relaxed);
            return false;
        }
        GrassPlacementToRemix(comps[kept[0]], mesh.worldTransform);
        auto extras = std::make_shared<std::vector<std::array<float, 12>>>();
        extras->resize(kept.size() - 1);
        for (size_t i = 1; i < kept.size(); ++i) {
            float m[3][4];
            GrassPlacementToRemix(comps[kept[i]], m);
            std::memcpy((*extras)[i - 1].data(), m, sizeof(m));
        }
        mesh.extraInstances = std::move(extras);
        mesh.composedTransform = true;
        grassComposed = true;
        // Grass cards are thin: both faces, like the engine's grass shader.
        mesh.isTwoSided = true;
        sGrassSubmitted.fetch_add(1, std::memory_order_relaxed);
        sGrassPlacements.fetch_add(kept.size(), std::memory_order_relaxed);
        sGrassDropped.fetch_add(outOfRange + capped + gs.bad, std::memory_order_relaxed);
        static std::atomic<int> sGrassShapeLogs{0};
        if (sGrassShapeLogs.fetch_add(1, std::memory_order_relaxed) < 48) {
            _MESSAGE("FO4RemixPlugin: [Grass] shape=\"%s\" hash=0x%llX tris=%zu entries=%u "
                     "(read %u) records=%u bad=%u yawFallback=%u -> placements=%zu "
                     "(beyond MaxDistance %u, over cap %u, cells %u) first=(%.0f,%.0f,%.0f) "
                     "player=(%.0f,%.0f,%.0f) alphaTest=%d(type %d ref %u) blend=%d decal=%d",
                     tri->m_name.c_str() ? tri->m_name.c_str() : "", (unsigned long long)hash,
                     mesh.indices.size() / 3, gs.entries, gs.entriesRead, gs.records, gs.bad,
                     gs.rzFallback, kept.size(), outOfRange, capped, keptCells,
                     comps[kept[0]][3], comps[kept[0]][7], comps[kept[0]][11],
                     pl[0], pl[1], pl[2], mesh.alphaTestEnabled ? 1 : 0, mesh.alphaTestType,
                     (unsigned)mesh.alphaTestRef, mesh.alphaBlendEnabled ? 1 : 0,
                     mesh.isDecal ? 1 : 0);
        }
        grassStats("submitted");
    }

    // ---- Terrain layer bake ([Terrain] BlendLayers) ----
    // Replaces the layer-0 diffuse/normal/_s with the quadrant's baked blend
    // (ResolveTerrainQuadrant). A layer still streaming in defers the resolve;
    // any other failure keeps the old first-layer path.
    bool terrainBaked = false;
    TerrainOut terrainOut;
    // [Terrain] LayerMode=1: the layers are drawn separately at their own
    // textures (BuildTerrainLayerDraws) instead of baked.
    NiTexture* terrainLayerTex[TerrainBake::kMaxLayers][3] = {};
    uint32_t terrainLayerCount = 0;
    if (isLandscapeMat && !terrainWeights.empty() && g_config.terrainLayerMode == 1) {
        terrainLayerCount = TerrainLayerTextures(mat, terrainLayerTex);
        // Layer 0 is the material's own slots, extracted by the normal path.
        for (uint32_t k = 1; k < terrainLayerCount; ++k) {
            if (!terrainLayerTex[k][0]) { terrainLayerCount = 0; break; }
        }
    }
    const bool terrainLayered = terrainLayerCount > 0;
    uint64_t terrainLayerHash[TerrainBake::kMaxLayers][3] = {};
    if (isLandscapeMat && !terrainWeights.empty() && !terrainLayered) {
        const TerrainStatus ts = ResolveTerrainQuadrant(tri, mat, mesh, terrainWeights, device,
                                                        newTextures, terrainOut);
        if (ts == TerrainStatus::kPending) {
            stashPhase1Cache();
            ResolverTrace::g_lastStep.store(Trace::kPendingDefer, std::memory_order_relaxed);
            return false;
        }
        terrainBaked = ts == TerrainStatus::kReady;
    }
    // Tick re-bakes this quadrant when its layers stream in sharper
    // (terrainLayerRes grows) or the bake self-test fails.
    state.terrainBaked = terrainBaked;
    state.terrainLayerRes = terrainBaked ? terrainOut.layerRes : 0;

    // ---- Texture probe pass (2026-07-09) ----
    // Fill the hash fields and start any not-yet-started readback/decode,
    // but copy NO pixel buffers (supplyPixels=false). Since decode moved to
    // worker threads the four slots complete at DIFFERENT ticks, and the old
    // single consuming pass had two measured failure modes:
    //   - diffuse finishing LAST: every 1-frame retry re-copied the already
    //     decoded sibling chains (~22MB each) into newTextures and threw
    //     them away at the diffuse gate -- multi-ms memcpy per retry that
    //     crowded real submissions out of the ResolveBudget ("slower
    //     pop-in", 2026-07-09);
    //   - diffuse finishing FIRST: the drawable submitted immediately and
    //     PERMANENTLY without its still-decoding normal/roughness/emissive
    //     (a 0 hash was indistinguishable from "slot doesn't exist").
    // Any slot still pending -> cheap retry, no copies. The supplying pass
    // below runs only on the attempt that submits.
    bool pendDiffuse = false, pendNormal = false, pendRough = false,
         pendEmissive = false;
    // Visual effect colour: the effect shader multiplies the base texture by
    // the base colour, or (grayscale-to-palette colour: fire, smoke) replaces
    // its RGB with the palette texture fetched at u = texture green. The
    // palette row comes from the vertex colour in the engine, which one
    // texture cannot follow; the base colour's green (usually 1, the last
    // row) stands in for it.
    // (Untextured effects keep the tint for the material's albedo tint.)
    if (isEffectFx) {
        if (fxInfo.paletteTexture && diffuseSrc) {
            float v = std::clamp(fxInfo.color[1], 0.0f, 1.0f);
            uint32_t pal = 0xFFFFFFu;
            // [Effects] PaletteVertexRows: make sure the palette is decoded,
            // then bake the brightest of the vertices' rows and give every
            // vertex its own row's colour relative to it.
            // Glass (car windows: GlassTile01 with a palette, every vertex on
            // row 0) keeps the one row of the base colour, as do meshes whose
            // vertices all share one row.
            if (PaletteVertexRows::Use(paletteVertexRows.data(), paletteVertexRows.size(),
                                       mesh.isGlass || fxInfo.actorGlassOnly)) {
                const int st0 = BsExtraction::SampleLookupColor(fxInfo.paletteTexture, device, 0.75f, v, pal);
                if (st0 == 1) {
                    stashPhase1Cache();
                    ResolverTrace::g_lastStep.store(Trace::kPendingDefer, std::memory_order_relaxed);
                    return false;
                }
                float rowRgb[256][3];
                bool used[256] = {};
                for (uint8_t r : paletteVertexRows) used[r] = true;
                int brightest = -1;
                float brightestLum = -1.0f;
                bool rowsOk = st0 == 0;
                for (int r = 0; r < 256 && rowsOk; ++r) {
                    if (!used[r]) continue;
                    rowsOk = BsExtraction::PaletteRowMeanColor(
                        fxInfo.paletteTexture, (r / 255.0f) * v, rowRgb[r]);
                    const float lum = 0.2126f * rowRgb[r][0] + 0.7152f * rowRgb[r][1] + 0.0722f * rowRgb[r][2];
                    if (lum > brightestLum) { brightestLum = lum; brightest = r; }
                }
                if (rowsOk && brightest >= 0 && brightestLum > 1e-4f) {
                    const float* ref = rowRgb[brightest];
                    for (size_t i = 0; i < mesh.vertices.size() && i < paletteVertexRows.size(); ++i) {
                        const float* c = rowRgb[paletteVertexRows[i]];
                        const uint32_t rgb = PaletteVertexRows::RelativeColour(c, ref);
                        mesh.vertices[i].color = (mesh.vertices[i].color & 0xFF000000u) | rgb;
                    }
                    v = (brightest / 255.0f) * v;
                    static std::atomic<int> sRowLogs{0};
                    if (sRowLogs.fetch_add(1, std::memory_order_relaxed) < 32) {
                        _MESSAGE("FO4RemixPlugin: [Effects] palette rows per vertex shape=\"%s\" "
                                 "vertices=%zu baked row %.3f",
                                 tri->m_name.c_str() ? tri->m_name.c_str() : "",
                                 mesh.vertices.size(), v);
                    }
                }
                // Kept: a retry from the phase-1 cache applies the same rows again.
            }
            const int st = BsExtraction::SampleLookupColor(fxInfo.paletteTexture, device,
                                                           /*u=*/0.75f, v, pal);
            if (st == 1) {
                stashPhase1Cache();
                ResolverTrace::g_lastStep.store(Trace::kPendingDefer, std::memory_order_relaxed);
                return false;
            }
            if (st == 0) {
                diffuseTint = pal;                       // fallback (BC7 diffuse)
                paletteLut  = fxInfo.paletteTexture;     // per-pixel remap
                paletteRowV = v;
            }
        } else if (mesh.fxLiveColor) {
            // Live colour: the vertex colour carries it (OnFrame refreshes it).
            for (auto& vtx : mesh.vertices) {
                uint32_t c = vtx.color;
                for (int k = 0; k < 3; ++k) {
                    const uint32_t sh = 16u - 8u * (uint32_t)k;
                    const float ch = (float)((c >> sh) & 0xFFu) * std::clamp(fxInfo.color[k], 0.0f, 1.0f);
                    c = (c & ~(0xFFu << sh)) | ((uint32_t)(ch + 0.5f) << sh);
                }
                vtx.color = c;
            }
        } else {
            const auto byte = [](float c) { return (uint32_t)(std::clamp(c, 0.0f, 1.0f) * 255.0f + 0.5f); };
            diffuseTint = (byte(fxInfo.color[0]) << 16) | (byte(fxInfo.color[1]) << 8) | byte(fxInfo.color[2]);
        }
    }
    // Skin/hair tint on the material instead of in the pixels ([Materials]
    // GpuTint, runtime with remixapi_MaterialInfoOpaqueAlbedoTintEXT): the
    // diffuse is extracted UNTINTED -- one shared texture, eligible for GPU
    // import -- and the runtime multiplies the tint in. Only the plain flat
    // tint moves: the palette-remap fallback tint and luminance-floor
    // diffuses compose with CPU-only steps, so they keep the CPU bake.
    // The runtime tints only the surface, and a glow shows its picture as it
    // is: a glowing effect has its colour baked into the picture both use.
    const bool glowingFx = isEffectFx && diffuseSrc && diffuseTint != 0xFFFFFFu &&
        (fxInfo.sightReticle ||
         Effects::ComputeFxEmission(fxInfo, mesh.alphaBlendEnabled, mesh.srcColorBlendFactor,
                                    mesh.dstColorBlendFactor).intensity > 0.0f);
    const bool gpuTint = g_config.gpuTint && (diffuseTint != 0xFFFFFFu || diffuseTintGain != 1.0f) &&
                         !paletteLut && albedoLumFloor == 0 && !glowingFx &&
                         RemixAPI::SupportsMaterialAlbedoTint();
    uint32_t diffuseTexTint = gpuTint ? 0xFFFFFFu : diffuseTint;
    if (!gpuTint && diffuseTint != 0xFFFFFFu && diffuseTintGain != 1.0f) {
        // The CPU bake stores 8-bit texels, so the gain saturates at white.
        uint32_t scaled = 0;
        for (int sh = 16; sh >= 0; sh -= 8) {
            const float v = (float)((diffuseTint >> sh) & 0xFF) * diffuseTintGain;
            scaled = (scaled << 8) | (uint32_t)(std::min)(255.0f, v + 0.5f);
        }
        diffuseTexTint = scaled;
    }
    // Blended hair shading ([Materials] HairBlendShade): the technique
    // builder 0x142172540 maps property bit 18 (0x40000, Hair) to technique
    // bit 0x20000, and a blended decal-flagged (bits 26/27) pass adds 0x8000;
    // those permutations (PS 0x0402800x/0x0402810x in Shaders011.fxp) scale
    // the palette fetch by 1.8 x linear gray. Hairlines, HairTint beards and
    // hair parts. Other hair palette permutations use the plain fetch.
    const bool paletteHairShade = g_config.hairBlendShade && paletteLut != nullptr &&
        (propFlagsEarly & 0x40000ULL) != 0 && (propFlagsEarly & 0x0C000000ULL) != 0 &&
        mesh.alphaBlendEnabled;
    mesh.albedoTintRGB = gpuTint ? diffuseTint : 0xFFFFFFu;
    mesh.albedoTintGain = gpuTint ? diffuseTintGain : 1.0f;
    // [Skin] tier (the research notes). Classified every attempt: it
    // is cheap and follows live [Skin] IncludeCreatures. Only acted on by the
    // renderer while [Skin] Enabled, so the material key is unchanged
    // otherwise. Blended parts are overlays (tattoos, dirt, AO shells) and
    // stay plain, except the cornea shell, which is blended by design.
    {
        const char* skinWhy = "";
        uint8_t tier = ClassifySkinTier(tri, mat, propFlagsEarly, isFaceGenPart, isSkinned, &skinWhy);
        if (tier != kSkinTier_None && tier != kSkinTier_Cornea && mesh.alphaBlendEnabled) {
            tier = kSkinTier_None;
            skinWhy = "blended overlay";
        }
        mesh.skinTier = tier;
        // Skin parts other than the baked FaceGen face, with the tint that is
        // actually applied (GPU tint or the CPU bake): a part with no tint
        // draws the half-bright body texture as is, dark grey next to a
        // tinted part (Jun Long's neck below the face, 2026-12-15). The back
        // of the head hangs off the FaceGen node too, so only the face itself
        // (Face flag, or a FaceCustomization diffuse) is left out, and
        // creatures matched by name are skipped. Once per shape name.
        {
            const char* dn = (diffuseSrc && diffuseSrc->name.c_str()) ? diffuseSrc->name.c_str() : "";
            const bool bakedFace = (propFlagsEarly & (1ULL << 10)) != 0 || NameContainsCI(dn, "FaceCustomization");
            if (tier == kSkinTier_Skin && !bakedFace && std::strcmp(skinWhy, "creature name") != 0) {
                static std::mutex sSkinPartMx;
                static std::unordered_set<std::string> sSkinPartSeen;
                const char* sn = tri->m_name.c_str() ? tri->m_name.c_str() : "";
                bool first = false;
                {
                    std::lock_guard<std::mutex> lk(sSkinPartMx);
                    if (sSkinPartSeen.size() < 128) first = sSkinPartSeen.insert(sn).second;
                }
                if (first) {
                    char leaf[64] = "";
                    if (mat) SemanticCapture::GetLeafClassName(mat, leaf, sizeof(leaf));
                    const bool none = diffuseTint == 0xFFFFFFu;
                    _MESSAGE("FO4RemixPlugin: [Tint] skin part%s shape=\"%s\" mat=%s why=%s faceGen=%d "
                             "propFlags=%016llX tint=%06X gain=%.2f gpuTint=%d baked=%06X diffuse=\"%s\"",
                             none ? " without tint" : "", sn, leaf, skinWhy, isFaceGenPart ? 1 : 0,
                             (unsigned long long)propFlagsEarly, diffuseTint, diffuseTintGain, gpuTint ? 1 : 0,
                             diffuseTexTint, dn);
                }
            }
        }
        // The cornea becomes a translucent material; its raster-era vertex
        // alpha (~50/255) and blend would otherwise put it on the per-instance
        // alpha path. Cleared only while the cornea is actually submitted.
        const bool corneaSubmit = tier == kSkinTier_Cornea && g_config.skinEnabled && g_config.skinCornea;
        if (corneaSubmit) {
            mesh.alphaBlendEnabled   = false;
            mesh.alphaTestEnabled    = false;
            mesh.vertexAlphaModulate = false;
            mesh.vertexAlphaOnly     = false;
        }
        if (g_config.skinEnabled && (tier != kSkinTier_None || skinWhy[0])) {
            static std::atomic<int> sSkinLogs{0};
            if (sSkinLogs.fetch_add(1, std::memory_order_relaxed) < 64) {
                static const char* const kTierNames[] = { "none", "skin", "flesh", "eye", "cornea" };
                char leaf[64] = "";
                if (mat) SemanticCapture::GetLeafClassName(mat, leaf, sizeof(leaf));
                _MESSAGE("FO4RemixPlugin: [Skin] shape=\"%s\" tier=%s (%s) mat=%s propFlags=%016llX "
                         "faceGen=%d skinned=%d blend=%d alphaTest=%d tint=%06X gpuTint=%d",
                         tri->m_name.c_str() ? tri->m_name.c_str() : "",
                         kTierNames[tier < 5 ? tier : 0], skinWhy, leaf,
                         (unsigned long long)propFlagsEarly, isFaceGenPart ? 1 : 0,
                         isSkinned ? 1 : 0, mesh.alphaBlendEnabled ? 1 : 0,
                         mesh.alphaTestEnabled ? 1 : 0, diffuseTint, gpuTint ? 1 : 0);
            }
        }
    }
    // ---- Palette rows per part ([Materials] PaletteRowsPerPart) ----
    // The rows this mesh uses, sorted into groups that look the same: once per
    // parse, kept in the phase-1 cache. Skin, hair, faces and landscape keep
    // one row.
    uint32_t rowTriangles[256] = {};
    const bool rowsWanted = g_config.paletteRowsPerPart && !partRows.empty() && paletteLut && mat && !anyEffect &&
                            !mesh.isHair && !isFaceGenPart && !mesh.gameMovesVertices && mesh.skinTier == kSkinTier_None &&
                            !isLandscapeMat && !terrainBaked && !mesh.isWater && !mesh.animatedAlpha;
    if (rowsWanted && partRows.size() == mesh.vertices.size() && rowGroups.count == 0) {
        double area[256];
        PaletteRowGroups::Weigh(mesh.indices.data(), mesh.indices.size(), partRows.data(), partRows.size(),
                                [&](uint32_t i) { return mesh.vertices[i].position; }, area, rowTriangles);
        std::vector<PaletteRowGroups::RowLook> looks(256);
        bool have[256] = {}, decoded = true;
        const auto lookOf = [&](uint8_t b) -> const PaletteRowGroups::RowLook& {
            if (!have[b]) {
                have[b] = true;
                decoded = BsExtraction::PaletteRowLook(paletteLut, PaletteRowV(mat->fLookupScale, b), looks[b]) && decoded;
            }
            return looks[b];
        };
        const bool withGloss = g_config.paletteGloss == 2 ||
            (g_config.paletteGloss == 1 && mat->GetType() == BSLightingShaderMaterialBase::kType_Envmap);
        rowGroups = PaletteRowGroups::Build(area, (uint8_t)paletteRowByte, [&](uint8_t a, uint8_t b) {
            return PaletteRowGroups::Difference(lookOf(a), lookOf(b), withGloss);
        });
        if (!decoded) rowGroups.count = 1;
        if (rowGroups.count > 1) {
            // One line per split mesh, bounded.
            static std::unordered_set<uint64_t> s_split;
            const bool first = s_split.insert(hash).second;
            const size_t n = s_split.size();
            if (first && (n <= 64 || n % 250 == 0)) {
                uint32_t inGroup[PaletteRowGroups::kMaxGroups] = {};
                for (int b = 0; b < 256; ++b) inGroup[rowGroups.groupOf[b]] += rowTriangles[b];
                std::string text;
                for (int i = 0; i < rowGroups.count; ++i) {
                    char one[48];
                    std::snprintf(one, sizeof(one), "%s%u (%u triangles)", i ? ", " : "", rowGroups.row[i], inGroup[i]);
                    text += one;
                }
                _MESSAGE("FO4RemixPlugin: [PaletteRows] shape=\"%s\" palette=\"%s\" diffuse=\"%s\" scale=%.3f rows: %s "
                         "(%zu shapes with several rows so far)",
                         tri->m_name.c_str() ? tri->m_name.c_str() : "", paletteLut->name.c_str() ? paletteLut->name.c_str() : "",
                         diffuseSrc && diffuseSrc->name.c_str() ? diffuseSrc->name.c_str() : "", mat->fLookupScale,
                         text.c_str(), n);
            }
        } else {
            partRows.clear();  // the rows look the same
        }
    }
    // The maps of each group; the first is the mesh's own, as without the setting.
    struct RowMaps {
        uint64_t diffuse = 0, roughness = 0;
        TextureSupply supply;
    };
    std::vector<RowMaps> rowMaps(rowsWanted && rowGroups.count > 1 ? (size_t)rowGroups.count : 0);
    // Live-RT detection window: any extraction below that sees an RT-backed
    // source sets the sticky flag; checked after the supply pass.
    ResolveTiming::Scope probeScope(ResolveTiming::kTexProbe);
    BsExtraction::ResetLiveRTFlag();
    if (anyEffect && !diffuseSrc) {
        // Untextured effect emitter: synthetic white albedo, supplied below.
        mesh.diffuseTextureHash = kEffectEmitterWhiteHash;
        mesh.normalTextureHash  = 0;
    } else if (!terrainBaked) {
    mesh.diffuseTextureHash = BsExtraction::ExtractMaterialTexture(
        diffuseSrc, "diffuse", device, newTextures, diffusePostProcess,
        /*minRoughness=*/0, albedoLumFloor, diffuseTexTint, paletteLut, paletteRowV,
        &pendDiffuse, /*supplyPixels=*/false, paletteHairShade, /*alphaRamp=*/0,
        mesh.glassDirtAlphaScale);
    mesh.normalTextureHash = BsExtraction::ExtractMaterialTexture(
        normalSrc, "normal", device, newTextures,
        TexturePostProcess::Octahedral,
        /*minRoughness=*/0, /*albedoLumFloor=*/0, /*tintRGB=*/0xFFFFFFu,
        /*paletteLut=*/nullptr, /*paletteRowV=*/0.0f,
        &pendNormal, /*supplyPixels=*/false);
    } else {
        mesh.diffuseTextureHash = terrainOut.albedo;  // [Terrain] baked blend
        mesh.normalTextureHash  = terrainOut.normal;
    }
    // [Displacement] height map (heightmaps.h), read from the game's files:
    // the engine never loads one. Lighting materials only.
    HeightMaps::Source heightSrc;
    bool pendHeight = false;
    mesh.heightTextureHash = 0;
    if (g_config.heightmapsEnabled && mat && !anyEffect && !terrainBaked && !isLandscapeMat && !mesh.isWater) {
        HeightMaps::Describe(mat, state.property, propFlagsEarly,
                             diffuseSrc ? diffuseSrc->name.c_str() : nullptr, heightSrc);
        mesh.heightTextureHash =
            HeightMaps::Resolve(heightSrc, /*supplyPixels=*/false, newTextures, &pendHeight);
    }
    // Smoothness/spec-mask (_s.dds) -> per-pixel roughness, RESTORED
    // 2026-07-07 (removed 2026-07-02 in 74c28b9). The removal fell back to
    // roughnessConstant=0.8, and the [Metal] roughness path derived its
    // constant from the material's fSmoothness SCALAR -- which FO4 authors
    // as a multiplier over the _s map: it reads 1.00 on every sampled
    // material, so 1-fSmoothness clamped at the floor turned the whole
    // envmap class into 0.15-rough chrome (user report: vault interiors
    // "ultra shiny", floor a literal mirror). The real per-pixel smoothness
    // lives in _s.dds G (BC5: R=spec mask, G=smoothness; the InvertRGB
    // decode path inverts G into roughness). The two 07-02 removal blockers
    // are resolved since: mirror DECALS get the >= 0.3 floor below, and the
    // "metal black voids" were the pre-luminance-floor albedo problem (the
    // floor ships on, and interiors now have real lights).
    //
    // 2026-09: the _s map is R = specular, G = gloss for every format. With a
    // runtime that decodes spec/gloss maps (SpecGlossNative), the map goes to
    // Remix untouched and the material says how to read it; the floor then
    // travels on the material instead of being baked into the pixels (so
    // decal and non-decal users share one texture). Otherwise it is converted
    // to a roughness map (gloss from G, see SmoothnessToRoughness).
    uint8_t roughnessFloor = 0;
    const bool specGlossNative =
        g_config.specGlossNative && RemixAPI::SupportsSpecGlossMaterials();
    const TexturePostProcess roughnessPP = specGlossNative
        ? TexturePostProcess::SpecGlossRaw : TexturePostProcess::InvertRGB;
    uint8_t roughnessBakedFloor = 0;
    // [Materials] PaletteGloss: the _s map with its gloss scaled by the
    // palette's alpha (palette_gloss.h), 0 = the plain _s map.
    uint64_t paletteGlossHash = 0;
    bool     paletteGlossTried = false;  // this material takes the palette's alpha
    mesh.roughnessIsSpecGloss = false;
    mesh.specMetalStrength = 0.0f;
    // [Terrain] LayerMode=1: a layer without an _s map keeps this constant.
    const float terrainRoughConstant = mesh.roughnessConstantOverride;
    // 2026-09-27: the _s slot is filtered (engine default textures, terrain
    // LOD) and SpecAwareRoughness folds the material scalars into the floor.
    bool isLodLand = false;
    if (mat && g_config.lodLandRough) {
        char lleaf[64] = "";
        SemanticCapture::GetLeafClassName(mat, lleaf, sizeof(lleaf));
        isLodLand = std::strcmp(lleaf, "BSLightingShaderMaterialLODLandscape") == 0;
    }
    wetFilm = mesh.isWetFilm;
    NiTexture* const specMapTex = MaterialSpecMap(mat, isLodLand);
    // TEST ONLY (BSDF smoothness fallback, never committed): record the material scalars.
    mesh.testSmoothness = -1.0f;
    mesh.testSpecLevel = 0.0f;
    mesh.testSpecFlag = false;
    mesh.testEnvmap = false;
    if (mat && !anyEffect && !mesh.isWater) {
        float ts = mat->fSmoothness;
        mesh.testSmoothness = (ts >= 0.0f && ts <= 100.0f) ? ts : 0.0f;  // NaN / layout drift
        float tm = mat->fSpecularColorScale;
        if (!(tm >= 0.0f && tm <= 100.0f)) tm = 1.0f;
        const float tc = (std::max)({ mat->kSpecularColor.r, mat->kSpecularColor.g, mat->kSpecularColor.b });
        mesh.testSpecLevel = tm * (std::clamp)(tc, 0.0f, 1.0f);
        mesh.testSpecFlag = (propFlagsEarly & 0x1ULL) != 0;
        char tLeaf[64] = "";
        SemanticCapture::GetLeafClassName(mat, tLeaf, sizeof(tLeaf));
        mesh.testEnvmap = std::strcmp(tLeaf, "BSLightingShaderMaterialEnvmap") == 0;
    }
    if (isLodLand && !terrainBaked) {
        mesh.roughnessConstantOverride = g_config.lodLandRoughness;
        mesh.metallicConstant = 0.0f;
    } else if (mat && !specMapTex && !terrainBaked && mesh.roughnessConstantOverride < 0.0f &&
               g_config.noSpecMapRoughness != 0.8f) {
        // Only when changed from the legacy 0.8, so default material keys
        // (roughnessConstantOverride is folded into them) stay the same.
        mesh.roughnessConstantOverride = g_config.noSpecMapRoughness;
    }
    // [Materials] DielectricSpecular: the game's specular strength becomes
    // the F0 of the material's non-metal texels (the runtime multiplies in
    // the _s red channel), so a low level no longer has to be faked with
    // roughness below. Faces, skin and eyes keep Remix's 0.04.
    // [Materials] SpecularFollowsMaterial extends it to every lit material:
    // without an _s map the level is the constant F0, a shader with specular
    // switched off gets the dark floor, and baked terrain carries each
    // layer's level in the bake's _s red channel (floored there). LOD terrain
    // shades no specular map: it gets the terrain floor as its level.
    const bool specMapPath = g_config.roughnessMapsEnabled && !terrainBaked && mat && specMapTex;
    const bool specFollows = g_config.specularFollowsMaterial && mat && !anyEffect && !mesh.isWater;
    bool dielectricF0Active = false;
    mesh.dielectricF0[0] = mesh.dielectricF0[1] = mesh.dielectricF0[2] = 0.0f;
    mesh.dielectricDirectOnly = false;
    if ((specMapPath || specFollows) && g_config.dielectricSpecular && RemixAPI::SupportsDielectricSpecular()) {
        // RTTI leaf, not GetType(): the type enum drifts in this build.
        char f0Leaf[64] = "";
        SemanticCapture::GetLeafClassName(mat, f0Leaf, sizeof(f0Leaf));
        // Eyes outside FaceGen (creatures, non-FaceGen heads): the Eye leaf or
        // shader-flags-1 bit 17 (Eye_Environment_Mapping), as ClassifySkinTier.
        const bool eyeMaterial = std::strcmp(f0Leaf, "BSLightingShaderMaterialEye") == 0 ||
                                 (propFlagsEarly & (1ULL << 17)) != 0;
        const bool skinOrFace = std::strcmp(f0Leaf, "BSLightingShaderMaterialSkinTint") == 0 ||
                                std::strcmp(f0Leaf, "BSLightingShaderMaterialFace") == 0 ||
                                eyeMaterial || (isFaceGenPart && !mesh.isHair);
        // The wet film keeps Remix's 0.04.
        if (!skinOrFace && !wetFilm) {
            float mult = mat->fSpecularColorScale;
            if (!(mult >= 0.0f && mult <= 100.0f)) mult = 1.0f;  // NaN / layout drift
            const float col[3] = { mat->kSpecularColor.r, mat->kSpecularColor.g, mat->kSpecularColor.b };
            // Terrain has no environment map and its level only drives
            // highlights in the game: it stays at the standard 0.04 times its
            // level, so the grazing reflection follows the level (DielectricSpecularScale
            // would put any level above 0.07 at full grazing reflection).
            const bool terrainF0 = specFollows && (terrainBaked || isLodLand || isLandscapeMat);
            const float f0Scale = terrainF0 ? 0.04f : g_config.dielectricSpecularScale;
            for (int c = 0; c < 3; ++c) {
                const float lin = std::pow((std::clamp)(col[c], 0.0f, 1.0f), 2.2f);
                mesh.dielectricF0[c] = (std::min)(1.0f, f0Scale * lin * mult);
            }
            // Shader-flags-1 bit 0 (Specular): off means the game draws no
            // specular for this material at all.
            const bool specularFlag = (propFlagsEarly & 0x1ULL) != 0;
            if (specFollows) {
                if (isLodLand) {
                    for (int c = 0; c < 3; ++c) mesh.dielectricF0[c] *= g_config.specularFollowsMaterialTerrainFloor;
                } else if (!specularFlag && !terrainBaked) {
                    mesh.dielectricF0[0] = mesh.dielectricF0[1] = mesh.dielectricF0[2] = 0.0f;
                }
            }
            // An exact 0 means "standard F0" to the runtime: keep a dark
            // specular dark instead.
            for (int c = 0; c < 3; ++c) mesh.dielectricF0[c] = (std::max)(mesh.dielectricF0[c], 1.0f / 1024.0f);
            dielectricF0Active = true;
            // FO4 reflects the surroundings only through an environment map.
            mesh.dielectricDirectOnly = std::strcmp(f0Leaf, "BSLightingShaderMaterialEnvmap") != 0;
            if (specFollows && !specMapPath) {
                // One counter per case, so LOD terrain cannot hide the others.
                static std::atomic<int> s_sfLogs[3] = {};
                const int sfCase = terrainBaked ? 0 : (isLodLand ? 1 : 2);
                const int n = s_sfLogs[sfCase].fetch_add(1, std::memory_order_relaxed);
                if (n < 12 || (n & (n - 1)) == 0) {
                    _MESSAGE("FO4RemixPlugin: [SpecFollow] #%d shape=\"%s\" mat=%s %s specFlag=%d "
                             "(mult %.2f col %.2f,%.2f,%.2f) F0=(%.4f,%.4f,%.4f)",
                             n, tri->m_name.c_str(), f0Leaf,
                             terrainBaked ? "terrain-bake" : (isLodLand ? "lod-terrain" : "no-_s"),
                             specularFlag ? 1 : 0, mult, col[0], col[1], col[2],
                             mesh.dielectricF0[0], mesh.dielectricF0[1], mesh.dielectricF0[2]);
                }
            }
        }
    }
    // [Materials] SpecularOcclusion: a per-class occlusion constant for the
    // relief the normal map stands for (wood chips, gravel, leaf litter),
    // which the path tracer cannot see. The runtime reduces F0 by it, most at
    // grazing angles (remixapi_MaterialInfoSpecularOcclusionEXT, 1.11).
    mesh.specularOcclusion = 1.0f;
    if (mat && !anyEffect && !mesh.isWater && RemixAPI::SpecularOcclusionActive()) {
        const bool terrainClass = terrainBaked || isLodLand || isLandscapeMat;
        // Foliage: engine grass, or an alpha-tested material whose diffuse
        // lives under a plant folder (Landscape\Trees, \Plants, \Grass, or a
        // Foliage folder). Fences, grates, decals and lashes are alpha-tested
        // too and stay "other".
        const char* folDiffuse = (diffuseSrc && diffuseSrc->name.c_str()) ? diffuseSrc->name.c_str() : nullptr;
        const bool plantTexture = folDiffuse &&
            (NameContainsCI(folDiffuse, "landscape\\trees") || NameContainsCI(folDiffuse, "landscape/trees") ||
             NameContainsCI(folDiffuse, "landscape\\plants") || NameContainsCI(folDiffuse, "landscape/plants") ||
             NameContainsCI(folDiffuse, "landscape\\grass") || NameContainsCI(folDiffuse, "landscape/grass") ||
             NameContainsCI(folDiffuse, "foliage"));
        const bool foliageClass = !terrainClass && !mesh.isHair && !mesh.isHairCard &&
                                  (isGrassShape || (mesh.alphaTestEnabled && plantTexture));
        const bool leafPicture = foliageClass || (mesh.alphaTestEnabled && folDiffuse &&
            (NameContainsCI(folDiffuse, "leaves") || NameContainsCI(folDiffuse, "plant") ||
             NameContainsCI(folDiffuse, "tree") || NameContainsCI(folDiffuse, "grass")));
        mesh.leafTransmission = 0.0f;
        if (leafPicture && mat && !anyEffect && !mesh.isDecal && !mesh.isWater && !mesh.isGlass && !mesh.hasSkinning &&
            std::isfinite(mat->fSubsurfaceLightRolloff) && mat->fSubsurfaceLightRolloff >= 1.0f) {
            mesh.leafTransmission = LeafTransmission(mat->fSubsurfaceLightRolloff) * g_config.leafLight;
        }
        const float so = terrainClass ? g_config.specularOcclusionTerrain
                       : foliageClass ? g_config.specularOcclusionFoliage
                                      : g_config.specularOcclusionOther;
        mesh.specularOcclusion = (std::clamp)(so, 0.0f, 1.0f);
        if (mesh.specularOcclusion < 1.0f) {
            static std::atomic<int> s_soLogs[3] = {};
            const int soCase = terrainClass ? 0 : (foliageClass ? 1 : 2);
            const int n = s_soLogs[soCase].fetch_add(1, std::memory_order_relaxed);
            if (n < 4 || (n & (n - 1)) == 0) {
                _MESSAGE("FO4RemixPlugin: [SpecOcc] #%d shape=\"%s\" class=%s occlusion=%.3f",
                         n, tri->m_name.c_str(), soCase == 0 ? "terrain" : (soCase == 1 ? "foliage" : "other"),
                         mesh.specularOcclusion);
            }
        }
    }
    if (g_config.roughnessMapsEnabled && !terrainBaked && mat && specMapTex) {
        const uint8_t cfgFloor = (uint8_t)(std::clamp(
            g_config.roughnessMapFloor, 0.0f, 1.0f) * 255.0f + 0.5f);
        roughnessFloor =
            (mesh.isDecal && !wetFilm) ? (std::max)(cfgFloor, (uint8_t)76) : cfgFloor;
        float saSmooth = 1.0f, saLevel = 1.0f;
        // Runtime spec/gloss revision 2: the gloss scale and the specular-level
        // ramp are evaluated per texel (G x smoothness, R x spec level) instead
        // of being collapsed into a material floor. Linear ramp only
        // (SpecAwareCurve applies to the floor fallback).
        mesh.specRoughActive = false;
        const bool perTexel = g_config.specAwareRoughness && g_config.specAwarePerTexel &&
                              specGlossNative && RemixAPI::SupportsSpecRoughness();
        uint8_t saFloor = 0;
        if (perTexel) {
            SpecAwareRoughnessFloor(mat, &saSmooth, &saLevel);  // scalars only
            const float thr = g_config.specAwareLevelThreshold;
            mesh.specRoughActive = true;
            mesh.specRoughGloss  = saSmooth;
            mesh.specRoughMax    = (thr > 0.0f && !wetFilm) ? g_config.specAwareRoughMax : 0.0f;
            mesh.specRoughSlope  = (thr > 0.0f && !wetFilm && !dielectricF0Active) ? g_config.specAwareRoughMax * saLevel / thr : 0.0f;
            mesh.specRoughExponent = g_config.specAwareGlossExponent;
            static std::atomic<int> s_ptLogs{0};
            const int n = s_ptLogs.fetch_add(1, std::memory_order_relaxed);
            if (n < 40 || (n & (n - 1)) == 0) {
                const char* sn = specMapTex->name.c_str();
                _MESSAGE("FO4RemixPlugin: [SpecAware] #%d per-texel shape=\"%s\" _s=\"%s\" gloss=%.2f "
                         "specLevel=%.2f -> roughness >= %.2f - %.2f x R",
                         n, tri->m_name.c_str(), sn ? sn : "", saSmooth, saLevel,
                         mesh.specRoughMax, mesh.specRoughSlope);
            }
        } else if (!wetFilm) {
            saFloor = SpecAwareRoughnessFloor(mat, &saSmooth, &saLevel);
            // The specular level is in F0: only the gloss bounds roughness.
            if (dielectricF0Active && saFloor > 0) {
                saFloor = (uint8_t)((1.0f - saSmooth) * 255.0f + 0.5f);
            }
        }
        if (saFloor > roughnessFloor) {
            roughnessFloor = saFloor;
            static std::atomic<int> s_saLogs{0};
            const int n = s_saLogs.fetch_add(1, std::memory_order_relaxed);
            if (n < 40 || (n & (n - 1)) == 0) {
                const char* sn = specMapTex->name.c_str();
                _MESSAGE("FO4RemixPlugin: [SpecAware] #%d shape=\"%s\" _s=\"%s\" smooth=%.2f "
                         "specLevel=%.2f (mult %.2f col %.2f,%.2f,%.2f) -> roughness floor %.2f F0=(%.3f,%.3f,%.3f)",
                         n, tri->m_name.c_str(), sn ? sn : "", saSmooth, saLevel,
                         mat->fSpecularColorScale, mat->kSpecularColor.r,
                         mat->kSpecularColor.g, mat->kSpecularColor.b, saFloor / 255.0f,
                         mesh.dielectricF0[0], mesh.dielectricF0[1], mesh.dielectricF0[2]);
            }
        }
        roughnessBakedFloor = specGlossNative ? 0 : roughnessFloor;
        paletteGlossTried = paletteLut && specGlossNative && !wetFilm && g_config.paletteGloss != 0 &&
            (g_config.paletteGloss == 2 || mat->GetType() == BSLightingShaderMaterialBase::kType_Envmap);
        if (paletteGlossTried) {
            paletteGlossHash = PaletteGloss::Resolve(specMapTex, diffuseSrc, paletteLut, paletteRowV,
                                                     /*supplyPixels=*/false, newTextures, &pendRough);
        }
        mesh.roughnessTextureHash = paletteGlossHash;
        if (paletteGlossHash == 0 && !pendRough) {
            mesh.roughnessTextureHash = BsExtraction::ExtractMaterialTexture(
                specMapTex, "roughness", device, newTextures,
                roughnessPP, roughnessBakedFloor,
                /*albedoLumFloor=*/0, /*tintRGB=*/0xFFFFFFu,
                /*paletteLut=*/nullptr, /*paletteRowV=*/0.0f,
                &pendRough, /*supplyPixels=*/false);
        }
        // Per-pixel roughness supersedes any scalar-derived constant: the
        // constant only exists as the fallback for materials with no _s map.
        if (mesh.roughnessTextureHash != 0) {
            mesh.roughnessConstantOverride = -1.0f;
        }
    }
    // [Materials] PaletteRowsPerPart: the colour and gloss maps of the other
    // groups, made and shared like those of the mesh's own row.
    const auto resolveRowMaps = [&](bool supplyPixels, bool* pendColour, bool* pendGloss) {
        for (size_t g = 1; g < rowMaps.size(); ++g) {
            RowMaps& maps = rowMaps[g];
            maps.supply.clear();
            const float v = PaletteRowV(mat->fLookupScale, rowGroups.row[g]);
            uint32_t flat = diffuseTexTint;  // for a diffuse that cannot be remapped
            BsExtraction::SampleLookupColor(paletteLut, device, /*u=*/0.75f, v, flat);
            maps.diffuse = BsExtraction::ExtractMaterialTexture(
                diffuseSrc, "diffuse", device, maps.supply, diffusePostProcess,
                /*minRoughness=*/0, albedoLumFloor, flat, paletteLut, v,
                pendColour, supplyPixels, paletteHairShade, /*alphaRamp=*/0, mesh.glassDirtAlphaScale);
            maps.roughness = 0;
            if (!g_config.roughnessMapsEnabled || !specMapTex) continue;
            bool waits = false;
            if (paletteGlossTried) {
                maps.roughness = PaletteGloss::Resolve(specMapTex, diffuseSrc, paletteLut, v, supplyPixels, maps.supply,
                                                       pendGloss ? &waits : nullptr);
            }
            if (maps.roughness == 0 && !waits) {
                maps.roughness = BsExtraction::ExtractMaterialTexture(
                    specMapTex, "roughness", device, maps.supply, roughnessPP, roughnessBakedFloor,
                    /*albedoLumFloor=*/0, /*tintRGB=*/0xFFFFFFu, /*paletteLut=*/nullptr, /*paletteRowV=*/0.0f,
                    pendGloss ? &waits : nullptr, supplyPixels);
            }
            if (waits) *pendGloss = true;
        }
    };
    if (!rowMaps.empty()) resolveRowMaps(/*supplyPixels=*/false, &pendDiffuse, &pendRough);
    // Effect emitter emission: the effect shader outputs base texture x base
    // colour x base colour scale. The colour is authored gamma (like the
    // lighting emit colour), the scale is linear HDR. A textured emitter
    // emits its texture (the runtime then ignores the constant colour); an
    // untextured one emits the colour.
    auto applyEffectEmission = [&]() {
        mesh.emissiveTextureHash = effInfo.texture ? mesh.diffuseTextureHash : 0;
        mesh.emissiveColorR = std::pow(effInfo.color[0], 2.2f);
        mesh.emissiveColorG = std::pow(effInfo.color[1], 2.2f);
        mesh.emissiveColorB = std::pow(effInfo.color[2], 2.2f);
        mesh.emissiveIntensity = effInfo.scale * g_config.effectEmitterIntensity;
    };
    // Visual effect emission (Effects::ComputeFxEmission): additive effects
    // glow through the runtime's emissive blend override and carry their base
    // colour scale for rtx.emissiveBlendOverrideScaleByMaterial; self-lit
    // boosted ones emit through the material; the rest are lit surfaces.
    // Daylight band the fx emission below is built for: stored on the
    // state only when the submit is queued (below), so a pending return
    // leaves a stale band stale and the entry stays due for its refresh.
    int8_t fxBandBuilt = -1;
    auto applyFxEmission = [&]() {
        fxBandBuilt = -1;
        // Dirty window glass emits its texture in the game's glow color as
        // the haze of its dust, at the scale for the hour.
        if (mesh.glassDirt) {
            // Only a window's pane glows with the hour's haze; other dirty
            // glass ([Glass] DirtyTextures) is lit by the path tracer.
            const bool haze = windowGlass && windowGlowScale > 0.0f && diffuseSrc;
            mesh.emissiveTextureHash = haze ? mesh.diffuseTextureHash : 0;
            mesh.emissiveColorR = std::pow(fxInfo.color[0], 2.2f);
            mesh.emissiveColorG = std::pow(fxInfo.color[1], 2.2f);
            mesh.emissiveColorB = std::pow(fxInfo.color[2], 2.2f);
            mesh.emissiveIntensity = haze ? windowGlowScale : 0.0f;
            return;
        }
        // Other glass does not emit: its reflection comes from the path tracer.
        if (mesh.isGlass) {
            mesh.emissiveTextureHash = 0;
            mesh.emissiveColorR = mesh.emissiveColorG = mesh.emissiveColorB = 0.0f;
            mesh.emissiveIntensity = 0.0f;
            return;
        }
        Effects::FxEmission e = Effects::ComputeFxEmission(
            fxInfo, mesh.alphaBlendEnabled, mesh.srcColorBlendFactor, mesh.dstColorBlendFactor);
        fxBandBuilt = e.daylightDependent ? (int8_t)WeatherBridge::DaylightBand() : (int8_t)-1;
        // A sight reticle glows whatever its blend: it is the lit dot the
        // player aims with.
        if (fxInfo.sightReticle && !(e.intensity > 0.0f)) {
            for (int k = 0; k < 3; ++k) e.color[k] = std::pow(fxInfo.color[k], 2.2f);
            e.intensity = (std::max)(fxInfo.scale, 1.0f) * g_config.effectsEmissiveIntensity;
        }
        mesh.emissiveTextureHash = (e.intensity > 0.0f && diffuseSrc) ? mesh.diffuseTextureHash : 0;
        mesh.emissiveColorR = e.color[0];
        mesh.emissiveColorG = e.color[1];
        mesh.emissiveColorB = e.color[2];
        mesh.emissiveIntensity = e.intensity * windowGlowScale;
        // Unlit: no light falls on its picture. A metal has no diffuse colour, and particles show
        // no highlight. The lit dot of a gun sight stays as it is.
        constexpr uint32_t kSrcAlpha = 6, kInvSrcAlpha = 7;
        const bool glows = mesh.emissiveIntensity > 0.0f;
        const bool inTheAir = !fxInfo.surfaceDecal && !mesh.isDecal && !fxInfo.sightReticle && !mesh.isWater;
        const bool sheet = inTheAir && mesh.alphaBlendEnabled &&
                           mesh.srcColorBlendFactor == kSrcAlpha && mesh.dstColorBlendFactor == kInvSrcAlpha;
        const bool glowSheet = sheet && glows && g_config.effectsGlowSheets;
        const bool litSheet = sheet && !glows && g_config.effectsLitSheets && fxInfo.lightingInfluence > 0.0f;
        if (glowSheet) mesh.metallicConstant = 1.0f;
        mesh.glowSheet = glowSheet || litSheet;
        mesh.addedSoft = inTheAir && glows && mesh.alphaBlendEnabled && !mesh.isViewModel && fxInfo.softDepth > 0.0f &&
                         Effects::IsAdditiveBlend(mesh.srcColorBlendFactor, mesh.dstColorBlendFactor);
        mesh.softDepth = mesh.glowSheet || mesh.addedSoft ? fxInfo.softDepth : 0.0f;
        // Outdoors the sky lights them too, as it does smoke (ResolveParticleSystem).
        mesh.skyLitParticle = litSheet && g_config.effectsSkyLitParticles && !mesh.isViewModel &&
                              BsExtraction::GetPlayerInteriorState() == 0;
        // A solid surface the game draws unlit (burning logs, coals) only glows: a fire's lamp stands
        // between its logs, and lit by it they were plain white.
        if (inTheAir && glows && g_config.effectsGlowSheets && !mesh.alphaBlendEnabled &&
            mesh.emissiveTextureHash != 0 && !(fxInfo.lightingInfluence > 0.0f)) {
            mesh.albedoTintRGB = 0;
            mesh.albedoTintGain = 1.0f;
        }
        if (e.litAdditive) {
            constexpr uint32_t kSrcColor = 2, kInvSrcColor = 3;
            mesh.srcColorBlendFactor = kSrcColor;
            mesh.dstColorBlendFactor = kInvSrcColor;
        }
    };
    if (isEffect) {
        applyEffectEmission();
    } else if (isEffectFx) {
        applyFxEmission();
    } else {
    BsExtraction::ExtractEmissiveData(tri, mat, device, newTextures,
                                      mesh.emissiveTextureHash,
                                      mesh.emissiveColorR, mesh.emissiveColorG, mesh.emissiveColorB,
                                      mesh.emissiveIntensity,
                                      &pendEmissive, /*supplyPixels=*/false);
    mesh.emissiveIntensity *= windowGlowScale;
    }
    if (mesh.isWetFilm) mesh.emissiveIntensity = 0.0f;  // clear water does not glow
    // [Terrain] LayerMode=1: layers 1..3, extracted like layer 0 (same
    // post-processing, so a texture used as one quadrant's layer 0 and
    // another's layer 2 is one Remix texture).
    for (uint32_t k = 1; k < terrainLayerCount; ++k) {
        terrainLayerHash[k][0] = BsExtraction::ExtractMaterialTexture(
            terrainLayerTex[k][0], "diffuse", device, newTextures, diffusePostProcess,
            /*minRoughness=*/0, albedoLumFloor, diffuseTexTint, /*paletteLut=*/nullptr,
            /*paletteRowV=*/0.0f, &pendDiffuse, /*supplyPixels=*/false);
        terrainLayerHash[k][1] = BsExtraction::ExtractMaterialTexture(
            terrainLayerTex[k][1], "normal", device, newTextures, TexturePostProcess::Octahedral,
            /*minRoughness=*/0, /*albedoLumFloor=*/0, /*tintRGB=*/0xFFFFFFu,
            /*paletteLut=*/nullptr, /*paletteRowV=*/0.0f, &pendNormal, /*supplyPixels=*/false);
        if (g_config.roughnessMapsEnabled) {
            terrainLayerHash[k][2] = BsExtraction::ExtractMaterialTexture(
                terrainLayerTex[k][2], "roughness", device, newTextures, roughnessPP,
                roughnessBakedFloor, /*albedoLumFloor=*/0, /*tintRGB=*/0xFFFFFFu,
                /*paletteLut=*/nullptr, /*paletteRowV=*/0.0f, &pendRough, /*supplyPixels=*/false);
        }
    }
    probeScope.Stop();

    // Any slot still in the async pipeline: retry next tick. Cheap -- the
    // probe made no copies, and the phase-1 stash skips the re-parse.
    if (pendDiffuse || pendNormal || pendRough || pendEmissive || pendHeight) {
        stashPhase1Cache();
        ResolverTrace::g_lastStep.store(Trace::kPendingDefer,
                                        std::memory_order_relaxed);
        return false;
    }

    // An object is never left out for its picture alone: in plain grey after a while. Marks on other surfaces are, they would
    // be blots. A face's picture, which the game draws itself, comes when it is done.
    bool standIn = false;
    state.standInPicture = false;
    if (mesh.diffuseTextureHash == 0 && mat && !anyEffect && !terrainBaked && !mesh.isDecal &&
        !mesh.gameMovesVertices && mat->GetType() != BSLightingShaderMaterialBase::kType_Face) {
        const BsExtraction::Picture look = BsExtraction::LookAtPicture(diffuseSrc);
        standIn = state.resolveAttempts >= (look == BsExtraction::Picture::Unreadable ? kStandInAttemptsUnreadable : kStandInAttempts);
        if (standIn) {
            mesh.diffuseTextureHash = kStandInGreyHash;
            state.standInPicture = look == BsExtraction::Picture::NotThere;
            static std::atomic<int> s_logs{0};
            if (s_logs.fetch_add(1, std::memory_order_relaxed) < 64) {
                const char* const path = diffuseSrc ? diffuseSrc->name.c_str() : nullptr;
                _MESSAGE("FO4RemixPlugin: [Materials] \"%s\" is drawn in plain grey: its picture %s (\"%s\")",
                         tri->m_name.c_str() ? tri->m_name.c_str() : "",
                         look == BsExtraction::Picture::NotThere ? "is missing in the game" : "cannot be read", path ? path : "");
            }
        }
    }

    // No diffuse (and not pending) -> can't render lit; retry via backoff in
    // case the engine backs the resource later.
    if (mesh.diffuseTextureHash == 0) {
        stashPhase1Cache();
        if (isEffect) {
            static std::atomic<int> sEffNoDiffuse{0};
            if (sEffNoDiffuse.fetch_add(1, std::memory_order_relaxed) < 16) {
                _MESSAGE("FO4RemixPlugin: [EffectEmitter] shape=\"%s\" texture=\"%s\" not "
                         "extractable yet -- retry",
                         tri->m_name.c_str() ? tri->m_name.c_str() : "", effInfo.textureName);
            }
        }
        return false;
    }

    // [Materials] SurfaceLayers: the colour and _s pictures as a few texels, read back once per picture. The first material that
    // shows one waits for it like for a texture above, so its layers do not change after it came into view.
    const LevelColour::Grid* colourGrid = nullptr;
    const LevelColour::Grid* specGrid = nullptr;
    if (g_config.materialTable && g_config.surfaceLayers && mat && !anyEffect && !mesh.isWater && !mesh.isGlass && !wetFilm &&
        !terrainBaked && !isLandscapeMat && mesh.skinTier == kSkinTier_None && !mesh.isHair && !mesh.isHairCard) {
        const PictureColour::State c = PictureColour::Of(diffuseSrc, device, &colourGrid);
        const PictureColour::State s = PictureColour::Of(specMapTex, device, &specGrid);
        if (c == PictureColour::State::Waiting || s == PictureColour::State::Waiting) {
            stashPhase1Cache();
            ResolverTrace::g_lastStep.store(Trace::kPendingDefer, std::memory_order_relaxed);
            return false;
        }
    }

    // ---- [Foliage] MeshOverrides (mesh_override.h) ----
    // Alpha-tested static card with generated geometry (matched by the
    // reference's model path, else the geometry fingerprint): wait for the
    // (background) load like a pending texture, then swap geometry (and in
    // opaque mode the material) after the supply pass below. Same instance
    // transforms. Precombine (BSMergeInstancedTriShape) shapes are matched
    // per segment in the merge expansion further down instead. Alpha-tested
    // or blended candidates without an override feed the census log.
    // Opaque shapes too when hand-made loose-path rows exist (Request only
    // looks at shapes of the models those rows name).
    std::shared_ptr<const MeshOverride::Mesh> meshOverride;
    const bool meshOverrideCandidate =
        g_config.foliageMeshOverrides &&
        (mesh.alphaTestEnabled || mesh.alphaBlendEnabled || MeshOverride::WantsNonAlphaShapes()) &&
        !mesh.hasSkinning && !mesh.animatedAlpha && !mesh.isDecal && !mesh.isWater &&
        !anyEffect && !isLandscapeMat && !terrainBaked && !mesh.isViewModel;
    if (meshOverrideCandidate && state.mergeLeafKind < 0) {
        // Same leaf-class probe (and cache) the merge expansion uses below.
        char ovLeaf[64] = "";
        SemanticCapture::GetLeafClassName(reinterpret_cast<void*>(tri), ovLeaf, sizeof(ovLeaf));
        state.mergeLeafKind = (std::strstr(ovLeaf, "MergeInstanced") != nullptr) ? 1 : 0;
    }
    if (meshOverrideCandidate && state.mergeLeafKind != 1) {
        const MeshOverride::Status ms = MeshOverride::Request(
            tri, tri->m_name.c_str(), diffuseSrc ? diffuseSrc->name.c_str() : nullptr,
            mesh.vertices, mesh.indices, mesh.alphaTestEnabled, mesh.alphaBlendEnabled,
            1u, /*segment=*/false, meshOverride);
        if (ms == MeshOverride::Status::kPending) {
            stashPhase1Cache();
            ResolverTrace::g_lastStep.store(Trace::kPendingDefer, std::memory_order_relaxed);
            return false;
        }
        if (ms != MeshOverride::Status::kReady) meshOverride.reset();
    }

    // [Replacements] ShapeKeys: engine grass has no model path. It takes the
    // name listed for its geometry. The fingerprint uses the UVs before the
    // material's transform, as the list does. The pieces of a merged shape
    // are named one by one in the merge expansion below.
    //
    // [Materials] SolidShapes: a listed cutout loses its alpha test right
    // before it is submitted, so that everything decided from the test until
    // then (texture, foliage class) stays as it is.
    const bool solidMaterial = mesh.alphaTestEnabled && !mesh.alphaBlendEnabled && !isSkinned &&
                               !mesh.animatedAlpha && !isEffectFx && !mesh.isHair && !mesh.isHairCard && diffuseSrc;
    const bool anyListed = solidMaterial && ShapeKeys::AnySolid();
    // [Materials] OpaqueWithoutHoles: the same for every shape that shows no
    // hole of its picture, also those of mods. The picture is read once; the
    // shape waits for that, a few frames after its picture is loaded.
    const uint8_t* leastOpacity = nullptr;
    if (g_config.opaqueWithoutHoles && solidMaterial && (mesh.alphaTestType == 4 || mesh.alphaTestType == 6) &&
        mesh.alphaTestRef <= 245 && !mesh.vertexAlphaModulate && !mesh.vertexAlphaOnly && !mesh.isDecal && !mesh.isWater &&
        !anyEffect && !isFaceGenPart && !isLandscapeMat && !terrainBaked && !meshOverride &&
        diffusePostProcess == TexturePostProcess::DiffuseBC1Alpha) {
        const bool waits = PictureHoles::Of(diffuseSrc, &leastOpacity) == PictureHoles::State::Waiting;
        if (waits && !shadowResolve && ++state.holeWaits < 200) {
            stashPhase1Cache();
            ResolverTrace::g_lastStep.store(Trace::kPendingDefer, std::memory_order_relaxed);
            return false;
        }
    }
    // With the vertices as drawn, after the material's texture transform.
    const auto showsNoHole = [&]() {
        return leastOpacity && PictureHoles::SolidThere(leastOpacity, mesh.vertices.data(), mesh.vertices.size(), mesh.indices.data(),
                                                        mesh.indices.size(), mesh.wrapU, mesh.wrapV, 250);
    };
    const bool solidCandidate = anyListed || leastOpacity;
    bool solidShape = false;
    {
        const bool unnamed = mesh.meshAssetName.empty() && !isSkinned && !mesh.isActorAttached && !mesh.isWater &&
                             diffuseSrc && ShapeKeys::Any();
        if (unnamed || anyListed) {
            const uint64_t fingerprint = MeshOverride::Fingerprint(mesh.vertices, mesh.indices);
            if (unnamed) {
                if (const std::string* name = ShapeKeys::Find(fingerprint, diffuseSrc->name.c_str())) {
                    mesh.meshAssetName = *name;
                }
            }
            solidShape = anyListed && !meshOverride && ShapeKeys::Solid(fingerprint, diffuseSrc->name.c_str());
        }
        // [Replacements] SplitPlacedShapes: a baked mesh that holds listed shapes, already placed. Looked for once, with the
        // game's own texture coordinates; the submit below sends each of them on its own.
        if (unnamed && mesh.meshAssetName.empty() && !mesh.placedParts && !mesh.uvTransformApplied && !isGrassShape &&
            !isLandscapeMat && !terrainBaked && !meshOverride && mesh.engineRemap.empty() && !mesh.vertices.empty()) {
            if (const PlacedShapes::Table* table = ShapeKeys::Placed()) {
                const PlacedShapes::Vertices v{ mesh.vertices[0].position, mesh.vertices[0].texcoord,
                                                sizeof(remixapi_HardcodedVertex), mesh.vertices.size() };
                mesh.placedParts = std::make_shared<const std::vector<PlacedShapes::Part>>(table->Split(v, diffuseSrc->name.c_str()));
            }
        }
    }

    // After the override fingerprint (raw UVs) and before the merge bake,
    // which re-applies it to the engine's raw expanded vertices.
    if (!anyEffect && !isLandscapeMat && !terrainBaked && !meshOverride) {
        ApplyMaterialUvTransform(mesh, mat, tri, isFaceGenPart);
    }
    if (!solidShape && showsNoHole()) {
        solidShape = true;
        static uint32_t sSolid = 0;
        if (++sSolid <= 16 || sSolid % 500 == 0) {
            _MESSAGE("FO4RemixPlugin: [Materials] drawn without an opacity test, its picture has no holes there: shape=\"%s\" diffuse=\"%s\" "
                     "(%u so far)", tri->m_name.c_str() ? tri->m_name.c_str() : "", diffuseSrc->name.c_str() ? diffuseSrc->name.c_str() : "", sSolid);
        }
    }

    // ---- Texture supply pass ----
    // Everything is decoded; re-run the extractions with supplyPixels=true so
    // any texture whose Remix-side handle is missing gets its pixels copied
    // into newTextures -- exactly once, on this submitting attempt. Pure
    // cache hits: no readback, no decode, identical hashes.
    ResolveTiming::Scope supplyScope(ResolveTiming::kTexSupply);
    if (anyEffect && !diffuseSrc) {
        // Shared 1x1 white (deduped by hash in the renderer's handle cache).
        newTextures.push_back(SolidPicture(kEffectEmitterWhiteHash, 255));
        mesh.diffuseTextureHash = kEffectEmitterWhiteHash;
        mesh.normalTextureHash  = 0;
    } else if (!terrainBaked) {
    if (standIn) {
        newTextures.push_back(SolidPicture(kStandInGreyHash, 128));
        mesh.diffuseTextureHash = kStandInGreyHash;
    } else {
    mesh.diffuseTextureHash = BsExtraction::ExtractMaterialTexture(
        diffuseSrc, "diffuse", device, newTextures, diffusePostProcess,
        /*minRoughness=*/0, albedoLumFloor, diffuseTexTint, paletteLut, paletteRowV,
        /*outPending=*/nullptr, /*supplyPixels=*/true, paletteHairShade, /*alphaRamp=*/0,
        mesh.glassDirtAlphaScale);
    }
    if (mesh.alphaTestEnabled || mesh.alphaBlendEnabled) BsExtraction::NoteCutoutTexture(mesh.diffuseTextureHash);
    mesh.normalTextureHash = BsExtraction::ExtractMaterialTexture(
        normalSrc, "normal", device, newTextures,
        TexturePostProcess::Octahedral);
    } else {
        // [Terrain] baked blend: the imports were supplied by the bake step;
        // the quadrant samples them through its planar UV.
        mesh.diffuseTextureHash = terrainOut.albedo;
        mesh.normalTextureHash  = terrainOut.normal;
        mesh.roughnessTextureHash = terrainOut.rough;
        if (terrainOut.rough != 0) {
            mesh.roughnessConstantOverride = -1.0f;
            mesh.roughnessIsSpecGloss = terrainOut.roughIsSpecGloss;
            if (terrainOut.roughIsSpecGloss) mesh.roughnessMapFloor = terrainOut.roughFloor;
        }
        for (size_t i = 0; i < mesh.vertices.size() && i < terrainOut.uvs.size(); ++i) {
            mesh.vertices[i].texcoord[0] = terrainOut.uvs[i][0];
            mesh.vertices[i].texcoord[1] = terrainOut.uvs[i][1];
        }
    }
    if (!heightSrc.Empty()) {
        mesh.heightTextureHash =
            HeightMaps::Resolve(heightSrc, /*supplyPixels=*/true, newTextures, /*outPending=*/nullptr);
    }
    if (g_config.roughnessMapsEnabled && !terrainBaked && mat && specMapTex) {
        mesh.roughnessTextureHash = paletteGlossHash == 0 ? 0 : PaletteGloss::Resolve(
            specMapTex, diffuseSrc, paletteLut, paletteRowV, /*supplyPixels=*/true, newTextures,
            /*outPending=*/nullptr);
        if (mesh.roughnessTextureHash == 0) {
            mesh.roughnessTextureHash = BsExtraction::ExtractMaterialTexture(
                specMapTex, "roughness", device, newTextures,
                roughnessPP, roughnessBakedFloor);
        }
        if (mesh.roughnessTextureHash != 0) {
            mesh.roughnessConstantOverride = -1.0f;
            if (specGlossNative) {
                mesh.roughnessIsSpecGloss = true;
                mesh.roughnessMapFloor    = roughnessFloor;
                if (!wetFilm) {
                    const char* matPath = "";
                    if (NiProperty* prop = tri->shaderProperty) {
                        const char* pn = static_cast<NiObjectNET*>(prop)->m_name.c_str();
                        if (pn) matPath = pn;
                    }
                    ApplySpecMetal(mesh, mat, isFaceGenPart, tri->m_name.c_str(), matPath);
                }
            }
        }
    }
    if (standIn || meshOverride) rowMaps.clear();
    if (!rowMaps.empty()) {
        resolveRowMaps(/*supplyPixels=*/true, nullptr, nullptr);
        rowMaps[0].diffuse   = mesh.diffuseTextureHash;
        rowMaps[0].roughness = mesh.roughnessTextureHash;
        for (RowMaps& maps : rowMaps) {
            if (maps.diffuse == 0) {  // not readable: the mesh's own row
                maps.diffuse   = rowMaps[0].diffuse;
                maps.roughness = rowMaps[0].roughness;
                maps.supply.clear();
            }
            if (mesh.alphaTestEnabled || mesh.alphaBlendEnabled) BsExtraction::NoteCutoutTexture(maps.diffuse);
        }
        static std::unordered_set<uint64_t> s_rowTextures;
        const size_t before = s_rowTextures.size();
        for (size_t g = 1; g < rowMaps.size(); ++g) {
            if (rowMaps[g].diffuse != rowMaps[0].diffuse) s_rowTextures.insert(rowMaps[g].diffuse);
        }
        if (s_rowTextures.size() / 25 != before / 25) {
            _MESSAGE("FO4RemixPlugin: [PaletteRows] %zu colour maps made for the other rows of such shapes so far",
                     s_rowTextures.size());
        }
    }
    // Gives `mesh` the maps of the rows its triangles use, and `supply` their pixels.
    const auto takeRows = [&](const PaletteRowGroups::Piece& piece, TextureSupply& supply) {
        mesh.trianglePart = piece.partOf;
        mesh.rowParts.clear();
        mesh.diffuseTextureHash   = rowMaps[piece.groups[0]].diffuse;
        mesh.roughnessTextureHash = rowMaps[piece.groups[0]].roughness;
        for (size_t k = 0; k < piece.groups.size(); ++k) {
            const RowMaps& maps = rowMaps[piece.groups[k]];
            supply.insert(supply.end(), maps.supply.begin(), maps.supply.end());
            if (k > 0) mesh.rowParts.push_back({ maps.diffuse, maps.roughness });
        }
    };
    // [Replacements] StableMaterialKeys: the material's texture file names.
    if (g_config.stableMaterialKeys && mat && !terrainBaked && !isLandscapeMat && !anyEffect &&
        !mesh.isWater) {
        NiTexture* smoothSrc = mat->spSmoothnessSpecMaskTexture;
        AssetKeys::MaterialName(diffuseSrc ? diffuseSrc->name.c_str() : nullptr,
                                normalSrc ? normalSrc->name.c_str() : nullptr,
                                smoothSrc ? smoothSrc->name.c_str() : nullptr, mesh.materialAssetName);
    }
    if (isEffect) {
        applyEffectEmission();
        static std::mutex s_effMx;
        static std::unordered_set<uint64_t> s_effLogged;
        static std::atomic<int> s_effLogs{0};
        bool first = false;
        {
            std::lock_guard<std::mutex> lk(s_effMx);
            first = s_effLogged.size() < 4096 && s_effLogged.insert(hash).second;
        }
        if (first && s_effLogs.fetch_add(1, std::memory_order_relaxed) < 96) {
            _MESSAGE("FO4RemixPlugin: [EffectEmitter] submit shape=\"%s\" hash=0x%llX "
                     "texture=\"%s\" emissiveTex=%d colourLin=(%.2f,%.2f,%.2f) intensity=%.2f "
                     "alphaTest=%d tris=%zu mergeLeafKind=%d",
                     tri->m_name.c_str() ? tri->m_name.c_str() : "", (unsigned long long)hash,
                     effInfo.textureName, mesh.emissiveTextureHash != 0 ? 1 : 0,
                     mesh.emissiveColorR, mesh.emissiveColorG, mesh.emissiveColorB,
                     mesh.emissiveIntensity, mesh.alphaTestEnabled ? 1 : 0,
                     mesh.indices.size() / 3, (int)state.mergeLeafKind);
        }
    } else if (isEffectFx) {
        applyFxEmission();
        if (fxInfo.surfaceDecal && mesh.alphaBlendEnabled && !(mesh.emissiveIntensity > 0.0f)) {
            static std::atomic<int> s_fxDecalLogs{0};
            if (s_fxDecalLogs.fetch_add(1, std::memory_order_relaxed) < 24) {
                _MESSAGE("FO4RemixPlugin: [Decal] effect decal does not glow: shape=\"%s\" texture=\"%s\" "
                         "scale=%.2f at (%.0f,%.0f,%.0f)",
                         tri->m_name.c_str() ? tri->m_name.c_str() : "", fxInfo.textureName, fxInfo.scale,
                         tri->m_worldTransform.pos.x, tri->m_worldTransform.pos.y, tri->m_worldTransform.pos.z);
            }
        }
        if (g_config.effectsLog) {
            static std::mutex s_fxMx;
            static std::unordered_set<uint64_t> s_fxLogged;
            static std::unordered_set<std::string> s_fxNames;
            static int s_fxLogs = 0;
            bool first = false;
            {
                std::lock_guard<std::mutex> lk(s_fxMx);
                if (s_fxLogged.size() < 4096 && s_fxLogged.insert(hash).second) {
                    // The first 96, and later in a session the first of every shape name and picture.
                    first = s_fxNames.size() < 512 &&
                            s_fxNames.insert(std::string(tri->m_name.c_str() ? tri->m_name.c_str() : "") + "|" +
                                             fxInfo.textureName).second;
                    first = ++s_fxLogs <= 96 || first;
                }
            }
            if (first) {
                _MESSAGE("FO4RemixPlugin: [Effects] mesh submit shape=\"%s\" hash=0x%llX "
                         "texture=\"%s\" palette=%d blend=%d %u/%u alphaTest=%d vtxAlpha=%d "
                         "colour=(%.2f,%.2f,%.2f,%.2f)x%.2f lit=%.2f emissive=%.2f vm=%d tris=%zu "
                         "flags=%016llX",
                         tri->m_name.c_str() ? tri->m_name.c_str() : "", (unsigned long long)hash,
                         fxInfo.textureName, paletteLut ? 1 : 0, mesh.alphaBlendEnabled ? 1 : 0,
                         mesh.srcColorBlendFactor, mesh.dstColorBlendFactor,
                         mesh.alphaTestEnabled ? 1 : 0, mesh.vertexAlphaModulate ? 1 : 0,
                         fxInfo.color[0], fxInfo.color[1], fxInfo.color[2], fxInfo.color[3],
                         fxInfo.scale, fxInfo.lightingInfluence, mesh.emissiveIntensity,
                         mesh.isViewModel ? 1 : 0, mesh.indices.size() / 3,
                         (unsigned long long)fxInfo.propFlags);
            }
        }
    } else {
    BsExtraction::ExtractEmissiveData(tri, mat, device, newTextures,
                                      mesh.emissiveTextureHash,
                                      mesh.emissiveColorR, mesh.emissiveColorG, mesh.emissiveColorB,
                                      mesh.emissiveIntensity);
    mesh.emissiveIntensity *= windowGlowScale;
    }
    if (mesh.isWetFilm) mesh.emissiveIntensity = 0.0f;  // clear water does not glow
    // [Terrain] LayerMode=1: supply layers 1..3 (layer 0 is the material's
    // own slots above).
    if (terrainLayered) {
        terrainLayerHash[0][0] = mesh.diffuseTextureHash;
        terrainLayerHash[0][1] = mesh.normalTextureHash;
        terrainLayerHash[0][2] = mesh.roughnessTextureHash;
        for (uint32_t k = 1; k < terrainLayerCount; ++k) {
            terrainLayerHash[k][0] = BsExtraction::ExtractMaterialTexture(
                terrainLayerTex[k][0], "diffuse", device, newTextures, diffusePostProcess,
                /*minRoughness=*/0, albedoLumFloor, diffuseTexTint, /*paletteLut=*/nullptr,
                /*paletteRowV=*/0.0f, /*outPending=*/nullptr, /*supplyPixels=*/true);
            terrainLayerHash[k][1] = BsExtraction::ExtractMaterialTexture(
                terrainLayerTex[k][1], "normal", device, newTextures, TexturePostProcess::Octahedral);
            terrainLayerHash[k][2] = g_config.roughnessMapsEnabled
                ? BsExtraction::ExtractMaterialTexture(terrainLayerTex[k][2], "roughness", device,
                                                       newTextures, roughnessPP, roughnessBakedFloor)
                : 0;
        }
    }
    supplyScope.Stop();

    // ---- [Diagnostics] AlphaCensus: snapshot the alpha-tested geometry
    // before any override replaces it; committed with its instance counts at
    // the submit below. Off = this one flag check.
    AlphaCensus::Sample censusSample;
    if (g_config.alphaCensus && mesh.alphaTestEnabled && diffuseSrc && !terrainBaked &&
        !isEffectFx && !mesh.animatedAlpha && !shadowResolve) {
        AlphaCensus::Capture(censusSample, hash, diffuseSrc, tri->m_name.c_str(), mesh,
                             diffusePostProcess == TexturePostProcess::DiffuseAlphaFromLuminance);
    }

    if (meshOverride && !meshOverride->indices.empty()) {
        MeshOverride::Apply(mesh, *meshOverride, newTextures);
    }

    // ---- Decals ([Materials] DecalFix, 2026-09-23 glowing-decals fix) ----
    // Two routes made decals glow:
    //   1. Emissive colour. ExtractEmissiveData gates on the EmitColor flag
    //      (bit 22), but the property ctor sets it on EVERY lighting property
    //      and no BGSM or technique code clears or reads it (static analysis
    //      2026-09-23); bEmitEnabled (BGSM +0x6C) is read by no flag code
    //      either. The engine emits pEmissiveColor only when the chosen pixel
    //      shader permutation declares the emit constant, which the plugin
    //      cannot see -- so any decal with a colour in pEmissiveColor became a
    //      light here. A decal keeps emission only with a glow map.
    //   2. Blend modes the runtime reads as emissive (rtx_instance_manager:
    //      SRC_ALPHA/ONE, ONE/ONE, premultiplied ONE/ONE_MINUS_SRC_ALPHA,
    //      *_COLOR/ONE, ...) -> kAlphaEmissive / kColorEmissive / kEmissive.
    //      Mapped to the non-emissive equivalent: alpha-driven modes to plain
    //      SRC_ALPHA/ONE_MINUS_SRC_ALPHA, colour-driven ones to SRC_COLOR/
    //      ONE_MINUS_SRC_COLOR (luminance opacity).
    // Alpha-tested-only decals are blended too: the runtime applies its decal
    // category (layering over the surface instead of z-fighting it) only to
    // blended instances.
    if (g_config.decalFix && mesh.isDecal) {
        const float emisBefore = mesh.emissiveIntensity;
        const uint32_t srcBefore = mesh.srcColorBlendFactor;
        const uint32_t dstBefore = mesh.dstColorBlendFactor;
        const bool blendBefore = mesh.alphaBlendEnabled;
        if (g_config.decalStripEmissive && mesh.emissiveTextureHash == 0) {
            mesh.emissiveColorR = mesh.emissiveColorG = mesh.emissiveColorB = 0.0f;
            mesh.emissiveIntensity = 0.0f;
        }
        constexpr uint32_t kOne = 1, kSrcColor = 2, kInvSrcColor = 3,
                           kSrcAlpha = 6, kInvSrcAlpha = 7;
        if (mesh.alphaBlendEnabled) {
            if (g_config.decalBlendRemap) {
                const uint32_t s = mesh.srcColorBlendFactor, d = mesh.dstColorBlendFactor;
                const bool usesAlpha = s == kSrcAlpha || s == kInvSrcAlpha ||
                                       d == kSrcAlpha || d == kInvSrcAlpha;
                const bool emissiveMode =
                    (d == kOne) ||                                   // x / ONE (additive)
                    (s == kOne && (d == kSrcAlpha || d == kInvSrcAlpha ||
                                   d == kSrcColor || d == kInvSrcColor));
                if (emissiveMode) {
                    mesh.srcColorBlendFactor = usesAlpha ? kSrcAlpha : kSrcColor;
                    mesh.dstColorBlendFactor = usesAlpha ? kInvSrcAlpha : kInvSrcColor;
                }
            }
        } else if (g_config.decalAlphaTestBlend) {
            mesh.alphaBlendEnabled   = true;
            mesh.srcColorBlendFactor = kSrcAlpha;
            mesh.dstColorBlendFactor = kInvSrcAlpha;
        }
        static std::atomic<int> sDecalLogs{0};
        if (sDecalLogs.fetch_add(1, std::memory_order_relaxed) < 48) {
            NiTexture* dt = diffuseSrc;
            _MESSAGE("FO4RemixPlugin: [Decal] shape=\"%s\" diffuse=\"%s\" propFlags=%016llX "
                     "matType=%u alphaTest=%d(ref %u) blend %d %u/%u -> %d %u/%u "
                     "emissive %.2f (glowTex=%d) -> %.2f vertexAlpha=%d",
                     tri->m_name.c_str() ? tri->m_name.c_str() : "",
                     (dt && dt->name.c_str()) ? dt->name.c_str() : "",
                     (unsigned long long)propFlagsEarly, mat ? (unsigned)mat->GetType() : 0u,
                     mesh.alphaTestEnabled ? 1 : 0, (unsigned)mesh.alphaTestRef,
                     blendBefore ? 1 : 0, srcBefore, dstBefore,
                     mesh.alphaBlendEnabled ? 1 : 0, mesh.srcColorBlendFactor,
                     mesh.dstColorBlendFactor, emisBefore,
                     mesh.emissiveTextureHash != 0 ? 1 : 0, mesh.emissiveIntensity,
                     mesh.vertexAlphaModulate ? 1 : 0);
        }
    }

    // ---- Pip-Boy screen feed override (2026-07-18 v2) ----
    // Replace the tagged Screen:0 drawable's diffuse AND emissive with the
    // Pip-Boy feed texture (display-ready: tinted, opaque). Its hash is
    // fixed and PipboyScreenFeed re-points it at each new UI frame, so this
    // runs once per published texture, not per frame. The mesh's own UVs
    // are the engine's mapping for exactly this content, so no geometry work
    // is needed. Forced opaque + emissive so the UI reads like a lit screen
    // instead of dark glass. The feed seq is recorded on the DrawableState
    // only at submit success (below) so a failed submit retries on the next
    // Tick.
    uint64_t pipboyFeedSeqUsed = 0;
    if (state.isPipboyScreen && g_config.pipboyScreenFeed) {
        auto feed = SemanticCapture::GetPipboyScreenFeedTexture();
        if (feed) {
            mesh.diffuseTextureHash  = feed->hash;
            mesh.emissiveTextureHash = feed->hash;
            mesh.emissiveColorR = 1.0f;
            mesh.emissiveColorG = 1.0f;
            mesh.emissiveColorB = 1.0f;
            mesh.emissiveIntensity = g_config.pipboyScreenEmissiveScale;
            mesh.alphaBlendEnabled = false;
            mesh.alphaTestEnabled  = false;
            newTextures.push_back(feed);
            pipboyFeedSeqUsed = SemanticCapture::PipboyScreenFeedSeq();
            static std::atomic<int> sPipFeedLogs{0};
            if (sPipFeedLogs.fetch_add(1, std::memory_order_relaxed) < 8) {
                _MESSAGE("FO4RemixPlugin: [PipFeed] Screen:0 material names the feed "
                         "texture hash=0x%llX %ux%u seq=%llu (shadow=%d)",
                         (unsigned long long)feed->hash, feed->width, feed->height,
                         (unsigned long long)pipboyFeedSeqUsed,
                         shadowResolve ? 1 : 0);
            }
        }
    }

    // ---- Material table ([Materials] MaterialTable, material_layers.h) ----
    // The OpenPBR opt-in and the class values (coat, fuzz, ...) for this
    // material, from the engine data in hand. Hard exclusions first
    // (MATERIAL-TABLE-PLAN.md 2.5 step 1): no lighting material or an effect
    // gets nothing; water, glass, the wet film and the terrain bake get class
    // none; so does skin with the diffusion profile (no coat, no fuzz). Off =
    // layers stay inactive and the material key is unchanged.
    mesh.layers = MaterialTable::Layers{};
    if (g_config.materialTable && mat && !anyEffect) {
        MaterialTable::Query mq;
        // Diffuse as the engine names it ("textures\..."), as the offline join and the hack's key.
        if (diffuseSrc && diffuseSrc->name.c_str()) {
            mq.tex = MaterialTable::Normalize(diffuseSrc->name.c_str());
            if (mq.tex.compare(0, 5, "data\\") == 0) mq.tex.erase(0, 5);
        }
        // BGSM/BGEM path from the shader property's name, as "materials\..." (fulljoin.py norm_mat).
        if (NiProperty* prop = tri->shaderProperty) {
            char root[260];
            MaterialTemplateOf(prop, root, sizeof(root));
            mq.root = MaterialTable::Normalize(root);
            const char* pn = static_cast<NiObjectNET*>(prop)->m_name.c_str();
            std::string mp = MaterialTable::Normalize(pn ? pn : "");
            const bool matFile = mp.size() > 5 && (mp.compare(mp.size() - 5, 5, ".bgsm") == 0 ||
                                                    mp.compare(mp.size() - 5, 5, ".bgem") == 0);
            if (matFile) {
                const size_t at = mp.find("materials\\");
                mq.mat = at != std::string::npos ? mp.substr(at) : "materials\\" + mp;
            }
        }
        // Model path of the placed object, as "meshes\..." (empty for precombines, LOD and actor parts).
        {
            char model[512] = "";
            if (AssetKeys::ModelPathOf(tri, model, sizeof(model)) && model[0]) {
                std::string mp = MaterialTable::Normalize(model);
                const size_t at = mp.find("meshes\\");
                mq.mesh = at != std::string::npos ? mp.substr(at) : "meshes\\" + mp;
            }
        }
        mq.shape = tri->m_name.c_str() ? tri->m_name.c_str() : "";
        // Stable material key (docs/modding-replacements.md), with or without [Replacements] StableMaterialKeys.
        {
            std::string keyName = mesh.materialAssetName;
            if (keyName.empty() && !g_config.stableMaterialKeys && !terrainBaked && !isLandscapeMat &&
                !mesh.isWater) {
                NiTexture* smoothSrc = mat->spSmoothnessSpecMaskTexture;
                AssetKeys::MaterialName(diffuseSrc ? diffuseSrc->name.c_str() : nullptr,
                                        normalSrc ? normalSrc->name.c_str() : nullptr,
                                        smoothSrc ? smoothSrc->name.c_str() : nullptr, keyName);
            }
            if (!keyName.empty()) {
                char key[24];
                snprintf(key, sizeof(key), "mat_%016llX", (unsigned long long)AssetKeys::KeyOf(keyName));
                mq.stableKey = key;
            }
        }
        // The engine scalars, guarded against NaN and layout drift.
        const float ms = mat->fSmoothness;
        mq.smoothness = (ms >= 0.0f && ms <= 100.0f) ? ms : 0.0f;
        float mm = mat->fSpecularColorScale;
        if (!(mm >= 0.0f && mm <= 100.0f)) mm = 1.0f;
        const float mc = (std::max)({ mat->kSpecularColor.r, mat->kSpecularColor.g, mat->kSpecularColor.b });
        mq.specLevel = mm * (std::clamp)(mc, 0.0f, 1.0f);
        // Condition flags (MaterialTable::Flag, plan 2.4).
        char mtLeaf[64] = "";
        SemanticCapture::GetLeafClassName(mat, mtLeaf, sizeof(mtLeaf));
        const bool mtEnvmap = std::strcmp(mtLeaf, "BSLightingShaderMaterialEnvmap") == 0;
        bool mtDielectricEnv = false;
        if (mtEnvmap) {
            NiTexture* const env = static_cast<BSLightingShaderMaterialEnvmap*>(mat)->spEnvTexture;
            mtDielectricEnv = env && env->name.c_str() && NameContainsCI(env->name.c_str(), "dielectric");
            if (env && env->name.c_str()) mq.env = MaterialTable::Normalize(env->name.c_str());
        }
        const bool mtLodLand = std::strcmp(mtLeaf, "BSLightingShaderMaterialLODLandscape") == 0;
        const bool mtTerrain = terrainBaked || isLandscapeMat || mtLodLand;
        const char* mtDiffuse = (diffuseSrc && diffuseSrc->name.c_str()) ? diffuseSrc->name.c_str() : nullptr;
        // Foliage as [Materials] SpecularOcclusion classifies it.
        const bool mtPlant = mtDiffuse &&
            (NameContainsCI(mtDiffuse, "landscape\\trees") || NameContainsCI(mtDiffuse, "landscape/trees") ||
             NameContainsCI(mtDiffuse, "landscape\\plants") || NameContainsCI(mtDiffuse, "landscape/plants") ||
             NameContainsCI(mtDiffuse, "landscape\\grass") || NameContainsCI(mtDiffuse, "landscape/grass") ||
             NameContainsCI(mtDiffuse, "foliage"));
        const bool mtFoliage = !mtTerrain && !mesh.isHair && !mesh.isHairCard &&
                               (isGrassShape || (mesh.alphaTestEnabled && mtPlant));
        const bool mtEmissive = mesh.emissiveTextureHash != 0 ||
            (mesh.emissiveIntensity > 0.0f &&
             (mesh.emissiveColorR > 0.0f || mesh.emissiveColorG > 0.0f || mesh.emissiveColorB > 0.0f));
        const bool mtSkin = mesh.skinTier == kSkinTier_Skin || mesh.skinTier == kSkinTier_Flesh;
        const bool mtEye = mesh.skinTier == kSkinTier_Eye || mesh.skinTier == kSkinTier_Cornea;
        uint32_t mf = 0;
        if (propFlagsEarly & 0x1ULL) mf |= MaterialTable::kFlagSpecFlag;
        if (mesh.roughnessTextureHash != 0) mf |= MaterialTable::kFlagSpecMap;
        if ((mtEnvmap && !mtDielectricEnv) || mesh.specMetalStrength > 0.0f || mesh.metallicConstant > 0.0f) {
            mf |= MaterialTable::kFlagMetal;
        }
        if (mtEnvmap) mf |= MaterialTable::kFlagEnvmap;
        if (mtDielectricEnv) mf |= MaterialTable::kFlagDielectricEnv;
        if (mesh.alphaTestEnabled) mf |= MaterialTable::kFlagAlphaTest;
        if (mesh.alphaBlendEnabled) mf |= MaterialTable::kFlagAlphaBlend;
        if (mesh.isDecal) mf |= MaterialTable::kFlagDecal;
        if (mesh.isTwoSided) mf |= MaterialTable::kFlagTwoSided;
        if (isSkinned) mf |= MaterialTable::kFlagSkinned;
        if (mtEmissive) mf |= MaterialTable::kFlagEmissive;
        if (mtSkin) mf |= MaterialTable::kFlagSkin;
        if (mesh.isHair || mesh.isHairCard) mf |= MaterialTable::kFlagHair;
        if (mtEye) mf |= MaterialTable::kFlagEye;
        if (mesh.isWater) mf |= MaterialTable::kFlagWater;
        if (mesh.isGlass) mf |= MaterialTable::kFlagGlass;
        if (mtTerrain) mf |= MaterialTable::kFlagTerrain;
        if (mtFoliage) mf |= MaterialTable::kFlagFoliage;
        mq.flags = mf;

        // Skin, flesh and the eyeball take the diffusion profile while [Skin] is on.
        const bool mtSkinProfile = g_config.skinEnabled &&
            (mtSkin || mesh.skinTier == kSkinTier_Eye);
        const char* excluded = mesh.isWater ? "water"
                             : mesh.isGlass ? "glass"
                             : mesh.isWetFilm ? "wet-film"
                             : terrainBaked ? "terrain-bake"
                             : (mesh.skinTier == kSkinTier_Cornea && g_config.skinEnabled && g_config.skinCornea)
                                 ? "cornea"
                             : mtSkinProfile ? "skin"
                             : nullptr;
        // What the material's own pictures and numbers say (material_signals.h).
        MaterialSignals::Signals signals;
        signals.solid = !mtSkin && !mtEye && !mesh.isHair && !mesh.isHairCard && !mesh.isWater && !mesh.isGlass && !mesh.isWetFilm;
        if (mtTerrain) {
            signals.glossKnown = true;
            signals.gloss = MaterialSignals::kGroundGloss;
        } else if (specGrid) {
            signals.glossKnown = true;
            signals.gloss = LevelColour::MeanChannel(*specGrid, 1) * (std::min)(mq.smoothness, 1.0f);
        }
        if (colourGrid && specGrid) {
            signals.picturesKnown = true;
            if (mesh.specMetalStrength > 0.0f) {
                LevelColour::MetalRule rule;
                rule.peak = (std::max)({ mesh.specMetalTint[0], mesh.specMetalTint[1], mesh.specMetalTint[2] });
                if (rule.peak <= 0.0f) rule.peak = 1.0f;
                rule.low = mesh.specMetalLow;
                rule.high = mesh.specMetalHigh;
                rule.lumMax = mesh.specMetalAlbedoLumMax;
                LevelColour::MeanMetal(*colourGrid, *specGrid, rule, signals.metalColor, signals.metalShare);
            }
        }
        if (colourGrid && paletteLut) {
            // The picture's green picks the colour from the palette.
            uint32_t rgb = 0;
            if (BsExtraction::SampleLookupColor(paletteLut, device, LevelColour::MeanChannel(*colourGrid, 1), paletteRowV, rgb) == 0) {
                signals.clothKnown = true;
                for (int c = 0; c < 3; ++c) signals.clothColor[c] = LevelColour::Linear((uint8_t)(rgb >> (16 - 8 * c)));
            }
        } else if (colourGrid) {
            signals.clothKnown = true;
            LevelColour::Mean(*colourGrid, signals.clothColor);
            for (int c = 0; c < 3; ++c) {
                const float tint = (float)((diffuseTint >> (16 - 8 * c)) & 0xFF) / 255.0f * diffuseTintGain;
                signals.clothColor[c] = (std::min)(signals.clothColor[c] * std::pow(tint, 2.2f), 1.0f);
            }
        }
        mesh.layers = MaterialLayers::Resolve(mq, excluded, signals);
        // Brass, copper, gold: what the metal reflects takes their colour. specMetalTint is a stored (gamma) value.
        for (int c = 0; c < 3; ++c) {
            const float face = mesh.layers.metalFace[c];
            if (face >= 1.0f) continue;
            mesh.specMetalTint[c] *= std::pow(face, 1.0f / 2.2f);
            mesh.dielectricF0[c] *= face;
        }
    }

    // Textures resolved: the phase-1 cache (if any) is consumed by this
    // attempt; cacheHolder frees it at return.

    // Live-RT texture tag (2026-07-18 Pip-Boy screen): the Tick poll
    // shadow-refreshes this drawable so the runtime texture tracks the
    // engine's compositing target instead of freezing the first capture.
    // (Plain shapes only: a merge-instanced drawable's re-submit path
    // appends instance extras, which the in-place replace doesn't reconcile
    // -- and no precombine cluster has an RT-backed texture anyway.)
    if (BsExtraction::LastExtractionSawLiveRT() && !state.hasLiveTexture &&
        state.mergeLeafKind != 1) {
        state.hasLiveTexture = true;
        static std::atomic<int> sLiveTexTagLogs{0};
        if (sLiveTexTagLogs.fetch_add(1, std::memory_order_relaxed) < 8) {
            _MESSAGE("FO4RemixPlugin: [LiveTex] drawable hash=%016llX \"%s\" "
                     "has a live RT texture -- shadow refresh armed",
                     (unsigned long long)hash,
                     tri->m_name.c_str() ? tri->m_name.c_str() : "");
        }
    }

    ResolverTrace::g_lastStep.store(Trace::kTexturesExtracted, std::memory_order_relaxed);

    // Record the resident diffuse resolution this submit captured at, so the
    // Tick's re-capture-on-approach poll can detect when the engine later
    // streams a sharper mip in and re-resolve for the full-res texture (see
    // DrawableState::submittedDiffuseWidth and GetMaterialDiffuseResidentWidth).
    // Must match what ExtractMaterialTexture folded into the diffuse hash --
    // both read the live diffuse resource width, so a later strictly-larger
    // live width is a genuine streamed upgrade. Opt-in; left 0 when off so the
    // Tick poll skips this drawable (and the per-submit GetDesc is avoided).
    // InPlaceTextureUpgrade uses the same nonzero width to mark the drawable
    // as a lighting one for its own (in-place) poll.
    if (g_config.textureUpgradeOnApproach || BsExtraction::InPlaceTextureUpgradeActive()) {
        state.submittedDiffuseWidth = (uint16_t)(std::min)(
            BsExtraction::GetMaterialDiffuseResidentWidth(mat), 0xFFFFu);
    }

    // ---- Merge-instanced transform read (2026-07-03) ----
    // BSMergeInstancedTriShape carries per-instance placements in a
    // structured D3D buffer the parser never sees (see the reader's block
    // comment near the top of this file). Read the raw records here; the
    // submit section below expands the shape into one Remix drawable per
    // instance. Empty instRecords = plain shape OR read fell through
    // validation -> single-draw path, pre-fix behavior. Scoped to
    // MergeInstanced only: BSMultiStreamInstanceTriShape (engine grass) has
    // a different stream layout (v2 probe: 8000.0f fade distance at +0x190)
    // and stays on the single-draw path until sampled properly.
    std::vector<std::array<float, 20>> instRecords;
    bool instRowVector = g_config.mergeInstanceRowVector;
    // Per-segment triangle counts from shape+0x1A0 (4 dwords; zeros = empty
    // slots; the nonzero ones sum to numTriangles on every probe sample).
    // A merged shape is a concatenation of sub-models ("segments" -- tree
    // variants, trunk/canopy parts) sharing one material, and the instance
    // records are partitioned per segment: record dumps showed
    // exact duplicate transform runs (count == placements x segments, e.g.
    // 39 == 13 x 3 with record 13 duplicating record 0). Drawing the WHOLE
    // mesh with EVERY record put segment geometry on other segments'
    // placements: canopy-style geometry (verts authored high) landed on
    // ground-piece records ("floating"), wrong variants on other variants'
    // spots ("upside down"), while single-segment shapes (the fence lines
    // that proved the decode) were perfect.
    uint32_t instSegTris[4] = { 0, 0, 0, 0 };
    void* instBufPtr = nullptr;   // identity only, for DrawCapture matching
    void* instSrvPtr = nullptr;
    // Take-13 exact partition from the engine's CPU-resident u16 table
    // (filled by the take-13 block below when every invariant holds).
    // t7Table[group] = record index for that GS-triangle group; the submit
    // section expands it into one submesh per record.
    std::vector<uint16_t> t7Table;
    uint32_t t7GS = 0;
    bool t7Valid = false;
    const char* t7Reject = nullptr;  // which check the table failed, for the log
    if (g_config.mergeInstanceExpansion && g_config.gpuInstancingEnabled) {
        // Classify once per drawable (state.mergeLeafKind caches the RTTI
        // walk + substring scan; retrying drawables used to re-pay it every
        // attempt).
        if (state.mergeLeafKind < 0) {
            char instLeaf[64] = "";
            SemanticCapture::GetLeafClassName(reinterpret_cast<void*>(tri),
                                              instLeaf, sizeof(instLeaf));
            state.mergeLeafKind =
                (std::strstr(instLeaf, "MergeInstanced") != nullptr) ? 1 : 0;
        }
        if (state.mergeLeafKind == 1) {
            bool recPending = false;
            const bool got = ReadMergeInstanceRecords(tri, instRecords,
                                                      &instBufPtr, &instSrvPtr,
                                                      &recPending);
            if (recPending) {
                // Record readback in flight (async slice): defer the whole
                // resolve like a not-yet-decoded texture. Falling back here
                // instead would submit the single-draw path and lose the
                // instance expansion permanently.
                stashPhase1Cache();
                ResolverTrace::g_lastStep.store(Trace::kPendingDefer,
                                                std::memory_order_relaxed);
                return false;
            }
            if (got) {
                uint64_t segQ[2] = {};
                if (PeekQwordsGuarded(reinterpret_cast<const void*>(
                        reinterpret_cast<uintptr_t>(tri) + 0x1A0), segQ, 2)) {
                    std::memcpy(instSegTris, segQ, sizeof(instSegTris));
                }
                // The segment table is EXACTLY 3 dwords -- verified
                // (2026-07-06 static-RE pass, scripts/merge_partition_
                // research.md): the bake loop at 0x1421E27D0 is literally
                // `while (seg < 3)` writing +0x1A0/+0x1A4/+0x1A8, and +0x1AC
                // is never touched by ctor, bake, clone, or draw -- pure
                // heap junk. (A brief "keep 4 slots when they sum" variant
                // is reverted: any such sum is coincidence.) Segments are
                // up to 3 DISTANCE-DETAIL BANDS of the cluster; near the
                // player the engine draws all of them.
                instSegTris[3] = 0;

                // ---- Take 13: exact partition from the engine's own u16
                // group->record table (2026-07-06, verified).
                // The engine never draws these instanced and keeps no
                // {recordStart,recordCount} table; its vertex shader maps
                // each triangle GROUP (GS consecutive triangles, GS at
                // shape+0x194) to a record index via a u16 table bound at
                // t7 -- and that table's CPU copy is RETAINED on the shape
                // (+0x178 -> wrapper+0x8). Per band s:
                //   recordStart(s) = T[prefix(s)/GS]
                //   recordCount(s) = T[lastGroup(s)] - T[firstGroup(s)] + 1
                // This needs no draw capture and works for off-screen
                // clusters. All reads guarded; every invariant from the
                // research doc gates acceptance -- any violation falls back
                // to the existing capture -> take-5 -> single-record chain.
                // (t7RecStart/t7RecCount/t7NSegs/t7Valid declared at
                // function scope beside instSegTris.)
                {
                    const uint32_t mTris = (uint32_t)(mesh.indices.size() / 3);
                    const char* rej = nullptr;
                    uint64_t strideGs = 0;   // +0x190 stride | +0x194 GS
                    uint64_t w178q = 0, w170q = 0;
                    uint32_t GS = 0, nGroups = 0;
                    std::vector<uint16_t> T;
                    uint32_t recBufCount = 0;
                    uint32_t tFE = 0, tNE = 0;  // SRV slice (GPU path)
                    bool t7Defer = false;
                    do {
                        if (!PeekQwordsGuarded(reinterpret_cast<const void*>(
                                reinterpret_cast<uintptr_t>(tri) + 0x190),
                                &strideGs, 1)) { rej = "peek+0x190"; break; }
                        GS = (uint32_t)(strideGs >> 32);
                        // Upper bound 1024, not 128: the 2026-07-07 live run
                        // shows real GS=256 shapes (vault interiors); the
                        // derivation only proves pow2 >= 16.
                        if (GS < 16 || GS > 1024 || (GS & (GS - 1)) != 0) {
                            rej = "GS"; break;
                        }
                        uint64_t sumSeg = (uint64_t)instSegTris[0] +
                                          instSegTris[1] + instSegTris[2];
                        if (mTris == 0 || sumSeg != mTris ||
                            (mTris % GS) != 0) { rej = "segSum"; break; }
                        bool segMod = false;
                        for (int s = 0; s < 3; ++s) {
                            if (instSegTris[s] % GS) segMod = true;
                        }
                        if (segMod) { rej = "segMod"; break; }
                        nGroups = mTris / GS;
                        if (!PeekQwordsGuarded(reinterpret_cast<const void*>(
                                reinterpret_cast<uintptr_t>(tri) + 0x178),
                                &w178q, 1) || !w178q) { rej = "w178"; break; }
                        if (!PeekQwordsGuarded(reinterpret_cast<const void*>(
                                reinterpret_cast<uintptr_t>(tri) + 0x170),
                                &w170q, 1) || !w170q) { rej = "w170"; break; }
                        // Table acquisition, two paths:
                        // (a) CPU fast path -- valid when the wrapper OWNS a
                        //     retained CPU copy (bake-time shapes; the owned
                        //     flag at +0x4E was verified for the
                        //     CreateDataBuffer bake path).
                        // (b) GPU staging readback of the shape's slice via
                        //     the SRV at wrapper+0x18 -- live sessions show
                        //     BA2-LOADED shapes never set the owned flag
                        //     (60/60 REJECT:owns on 2026-07-07), so shipped
                        //     precombines take this path. In-flight uploads
                        //     DEFER via the pending counter at +0x44 (doc
                        //     invariant 7) instead of rejecting.
                        bool haveT = false;
                        uint8_t owns = 0;
                        if (PeekBytesGuarded(reinterpret_cast<const void*>(
                                (uintptr_t)w178q + 0x4E), &owns, 1) &&
                            owns == 1) {
                            uint32_t usedBytes = 0;
                            uint64_t tPtr = 0;
                            const uint32_t expBytes = (2u * nGroups + 3u) & ~3u;
                            if (PeekBytesGuarded(reinterpret_cast<const void*>(
                                    (uintptr_t)w178q + 0x34), &usedBytes, 4) &&
                                usedBytes == expBytes &&
                                PeekQwordsGuarded(reinterpret_cast<const void*>(
                                    (uintptr_t)w178q + 0x8), &tPtr, 1) &&
                                tPtr && HeapLikePtr(tPtr)) {
                                T.resize(nGroups);
                                haveT = PeekBytesGuarded(
                                    reinterpret_cast<const void*>((uintptr_t)tPtr),
                                    T.data(), nGroups * 2);
                            }
                        }
                        if (!haveT) {
                            // The t7 table lives in a SHARED pool buffer --
                            // reading the ID3D11Buffer from byte 0 returned
                            // the identical pool head for every shape
                            // (half-float vertex data). The shape's slice is
                            // encoded in its SRV (wrapper+0x18): query the
                            // view, take the resource FROM it, read exactly
                            // that slice.
                            //
                            // 2026-07-07 run 1 pinned the slice layout: the
                            // REJECT population split exactly at the 64-
                            // element boundary (numElem is DWORD-granular
                            // over a 256-byte-rounded pool slice, so an
                            // element-vs-group compare rejects every table
                            // over half the granule), and the u32 parse
                            // tripped its range check precisely where a
                            // packed u16 pair first gets a nonzero high
                            // half. The view is dword-shaped; the DATA is
                            // packed u16 -- capacity is checked in BYTES and
                            // the slice is parsed as u16 for every format.
                            uint32_t tPend = 0;
                            if (PeekBytesGuarded(reinterpret_cast<const void*>(
                                    (uintptr_t)w178q + 0x44), &tPend, 4) &&
                                tPend != 0) {
                                // Async upload in flight: the pool bytes are
                                // not the table yet. Defer the resolve (same
                                // contract as a not-yet-ready texture) -- a
                                // reject here would park the shape on the
                                // single-record fallback for the lifetime of
                                // the cell.
                                t7Defer = true; rej = "tPending"; break;
                            }
                            uint64_t tSrvObj = 0, tVtbl = 0;
                            if (!PeekQwordsGuarded(reinterpret_cast<const void*>(
                                    (uintptr_t)w178q + 0x18), &tSrvObj, 1) ||
                                !HeapLikePtr(tSrvObj) ||
                                !PeekQwordsGuarded(reinterpret_cast<const void*>(
                                    (uintptr_t)tSrvObj), &tVtbl, 1) ||
                                !PtrInD3D11(tVtbl)) { rej = "tSrv"; break; }
                            void* rawV = nullptr;
                            if (!QiGuarded(reinterpret_cast<void*>(tSrvObj),
                                           &__uuidof(ID3D11ShaderResourceView),
                                           &rawV)) { rej = "tSrvQi"; break; }
                            ID3D11ShaderResourceView* tSrv =
                                static_cast<ID3D11ShaderResourceView*>(rawV);
                            D3D11_SHADER_RESOURCE_VIEW_DESC svd = {};
                            tSrv->GetDesc(&svd);
                            if (svd.ViewDimension == D3D11_SRV_DIMENSION_BUFFER) {
                                tFE = svd.Buffer.FirstElement;
                                tNE = svd.Buffer.NumElements;
                            } else if (svd.ViewDimension == D3D11_SRV_DIMENSION_BUFFEREX) {
                                tFE = svd.BufferEx.FirstElement;
                                tNE = svd.BufferEx.NumElements;
                            } else {
                                tSrv->Release();
                                rej = "tSrvDim"; break;
                            }
                            ID3D11Resource* tRes = nullptr;
                            tSrv->GetResource(&tRes);
                            tSrv->Release();
                            if (!tRes) { rej = "tRes"; break; }
                            void* rawB = nullptr;
                            const bool qiOk = SUCCEEDED(tRes->QueryInterface(
                                __uuidof(ID3D11Buffer), &rawB)) && rawB;
                            tRes->Release();
                            if (!qiOk) { rej = "tResQi"; break; }
                            ID3D11Buffer* tBuf = static_cast<ID3D11Buffer*>(rawB);
                            uint32_t elemSize = 0;
                            switch (svd.Format) {
                            case DXGI_FORMAT_R16_UINT:
                            case DXGI_FORMAT_R16_TYPELESS: elemSize = 2; break;
                            case DXGI_FORMAT_R32_UINT:
                            case DXGI_FORMAT_R32_TYPELESS:
                            case DXGI_FORMAT_R16G16_UINT:
                            case DXGI_FORMAT_R16G16_TYPELESS: elemSize = 4; break;
                            case DXGI_FORMAT_UNKNOWN: {
                                // Structured view: element size lives on the
                                // buffer desc, not the view format.
                                D3D11_BUFFER_DESC bd = {};
                                tBuf->GetDesc(&bd);
                                elemSize = bd.StructureByteStride;
                                break;
                            }
                            default: break;
                            }
                            if (elemSize != 2 && elemSize != 4) {
                                tBuf->Release();
                                rej = "tSrvFmt"; break;
                            }
                            if ((uint64_t)tNE * elemSize < 2ull * nGroups) {
                                tBuf->Release();
                                rej = "tSrvCap"; break;
                            }
                            std::vector<uint8_t> tBytes;
                            const uint32_t want = nGroups * 2;
                            const SliceStatus tSt = ReadbackBufferSliceAsync(
                                tBuf, tBuf, tFE * elemSize, want, tBytes);
                            tBuf->Release();
                            if (tSt == SliceStatus::kPending) {
                                t7Defer = true; rej = "tReadPend"; break;
                            }
                            if (tSt != SliceStatus::kReady) { rej = "tReadback"; break; }
                            T.resize(nGroups);
                            std::memcpy(T.data(), tBytes.data(), want);
                            haveT = true;
                        }
                        if (T[0] != 0) { rej = "t0"; break; }
                        bool mono = true;
                        for (uint32_t g = 1; g < nGroups; ++g) {
                            const int d = (int)T[g] - (int)T[g - 1];
                            if (d != 0 && d != 1) { mono = false; break; }
                        }
                        if (!mono) { rej = "mono"; break; }
                        // No wrapper tag/count gate: the +0x38 typeTag==2 and
                        // +0x34 elementCount fields are verified only
                        // for the bake-path CreateStructuredBuffer wrapper --
                        // live 2026-07-07, EVERY shipped (BA2-loaded) shape
                        // rejected at tag with a perfectly-formed T, and the
                        // 2026-07-04 live pass had already shown +0x38 is a
                        // REFCOUNT on live wrappers. The count that matters
                        // for correctness is the one the submit loop indexes:
                        // instRecords.size() from the t8 readback (fence-line
                        // proven). T is monotone here, so its last element is
                        // max(T).
                        recBufCount = (uint32_t)instRecords.size();
                        if ((uint32_t)T[nGroups - 1] + 1 != recBufCount) {
                            rej = "recMatch"; break;
                        }
                        // Per-band range validation: contiguity across
                        // ascending active bands and full record coverage
                        // (the per-record expansion happens at submit).
                        uint32_t prefix = 0, expectStart = 0;
                        bool ok = true;
                        for (int s = 0; s < 3 && ok; ++s) {
                            if (!instSegTris[s]) continue;
                            const uint32_t fg = prefix / GS;
                            const uint32_t ng = instSegTris[s] / GS;
                            const uint32_t lg = fg + ng - 1;
                            if (lg >= nGroups) { ok = false; break; }
                            const uint32_t rs = T[fg];
                            const uint32_t rc2 = (uint32_t)T[lg] - rs + 1;
                            if (rs != expectStart) { ok = false; break; }
                            expectStart = rs + rc2;
                            prefix += instSegTris[s];
                        }
                        if (!ok || expectStart != recBufCount) {
                            rej = "ranges"; break;
                        }
                        t7Table = std::move(T);
                        t7GS = GS;
                        t7Valid = true;
                    } while (false);
                    t7Reject = rej;
                    if (t7Defer && state.mergeT7Deferrals < 240) {
                        // Transient by definition (pending-upload counter or
                        // an async table readback in flight); retry the
                        // whole resolve next tick. No log line: deferrals
                        // would burn the capped counters and hide the real
                        // OK/REJECT population. Bounded (~4s of ticks)
                        // because +0x44 is only proven for the bake-path
                        // wrapper -- junk that never clears must fall
                        // through to the capture/fallback chain, not hide
                        // the shape forever. Stash phase-1 so each deferral
                        // tick skips the re-parse (pre-2026-07-13 this
                        // burned a full parse per deferred tick).
                        ++state.mergeT7Deferrals;
                        stashPhase1Cache();
                        ResolverTrace::g_lastStep.store(Trace::kPendingDefer,
                                                        std::memory_order_relaxed);
                        return false;
                    }
                }
                // ---- Rows of merged parts ([Materials] PaletteRowsPerPart) ----
                // The game's vertex shader multiplies the vertex colour by the 17th value of the part's record. For
                // painted things that is the part's palette row, e.g. 0.9 = the dark trim of a house; without it the
                // trim was white. Known only here, after the textures were chosen, so the shape is resolved once more.
                if (g_config.paletteRowsPerPart && paletteBranch && paletteLut && mat && !state.mergeRowsKnown) {
                    bool same = true;
                    for (const auto& rec : instRecords) same = same && std::fabs(rec[16] - instRecords[0][16]) < 0.001f;
                    if (t7Valid || same) {
                        std::vector<uint8_t> rows = partRows;
                        const uint8_t row = PaletteRowGroups::ScaleRows(
                            mesh.indices.data(), mesh.indices.size(), mesh.vertices.size(), (uint8_t)paletteRowByte, rows,
                            [&](size_t t) { return t7Valid ? (size_t)t7Table[t / t7GS] : (size_t)0; },
                            [&](size_t r) { return r < instRecords.size() ? instRecords[r][16] : 1.0f; });
                        const bool changes = row != (uint8_t)paletteRowByte || rows != partRows;
                        state.mergeRowsKnown = true;
                        state.mergeRow       = row;
                        state.mergeRows      = std::move(rows);
                        static std::atomic<uint32_t> sSeen{0}, sChanged{0};
                        const uint32_t seen = sSeen.fetch_add(1, std::memory_order_relaxed) + 1;
                        const uint32_t changed = sChanged.fetch_add(changes ? 1 : 0, std::memory_order_relaxed) + (changes ? 1 : 0);
                        if ((changes && changed <= 32) || seen % 250 == 0) {
                            _MESSAGE("FO4RemixPlugin: [PaletteRows] merged piece diffuse=\"%s\" parts=%zu factor of the first=%.3f "
                                     "row %u -> %u%s (%u of %u merged painted pieces take another row)",
                                     diffuseSrc && diffuseSrc->name.c_str() ? diffuseSrc->name.c_str() : "", instRecords.size(),
                                     instRecords[0][16], paletteRowByte, (unsigned)row,
                                     state.mergeRows.empty() ? "" : " and others", changed, seen);
                        }
                        if (changes) {
                            stashPhase1Cache();
                            ResolverTrace::g_lastStep.store(Trace::kPendingDefer, std::memory_order_relaxed);
                            return false;
                        }
                    }
                }
                // Multi-segment shapes: ask DrawCapture for the engine's own
                // draw parameters (per-sub-model index ranges + record
                // partition). The engine draws the shape within a frame or
                // two of the drawable appearing, so while the capture is
                // pending, defer the whole resolve exactly like a
                // not-yet-ready texture -- the retry path re-enters here.
                // Deliberately placed BEFORE the [MergeInst] logging so
                // deferrals don't burn the capped log counters.
                int nzEarly = 0;
                for (int s = 0; s < 4; ++s) {
                    if (instSegTris[s]) ++nzEarly;
                }
                // Capture deferral only matters when the t7 table did NOT
                // validate -- a t7-partitioned shape resolves immediately.
                if (!t7Valid && nzEarly >= 2 && g_config.mergeInstanceDrawCapture &&
                    instBufPtr) {
                    if (DrawCapture::Query(instBufPtr, instSrvPtr, hash,
                                           (uint32_t)instRecords.size(),
                                           instSegTris) ==
                        DrawCapture::kCapturing) {
                        // Stash phase-1 so the per-tick capture polls skip
                        // the re-parse (pre-2026-07-13 every kCapturing
                        // deferral re-paid the full parse).
                        stashPhase1Cache();
                        ResolverTrace::g_lastStep.store(Trace::kPendingDefer,
                                                        std::memory_order_relaxed);
                        return false;
                    }
                }
            }
            const NiTransform& W = tri->m_worldTransform;
            static std::atomic<int> sInstLogs{0};
            const int n = sInstLogs.fetch_add(1, std::memory_order_relaxed);
            if (n < 40) {
                if (got && !instRecords.empty()) {
                    // Determinant of the stored 3x3 (reading-independent up
                    // to sign conventions): det < 0 = the record MIRRORS the
                    // piece. Mirrored instances would render inside-out with
                    // the shared winding-flipped mesh -- if detNeg shows up
                    // nonzero, that's a real follow-up (split mirrored
                    // instances onto a reversed-winding mesh clone).
                    int detNeg = 0;
                    int tilted = 0;  // records with a significant non-yaw part
                    for (const auto& rec : instRecords) {
                        const float* f = rec.data();
                        const float det =
                            f[0] * (f[5] * f[10] - f[6] * f[9]) -
                            f[1] * (f[4] * f[10] - f[6] * f[8]) +
                            f[2] * (f[4] * f[9]  - f[5] * f[8]);
                        if (det < 0.0f) ++detNeg;
                        if (std::fabs(f[2]) > 0.05f || std::fabs(f[6]) > 0.05f ||
                            std::fabs(f[8]) > 0.05f || std::fabs(f[9]) > 0.05f) {
                            ++tilted;
                        }
                    }
                    const float* f0 = instRecords[0].data();
                    _MESSAGE("FO4RemixPlugin: [MergeInst] #%d hash=0x%llX count=%zu "
                             "leafPos=(%.1f,%.1f,%.1f) t0=(%.1f,%.1f,%.1f) "
                             "conv=%s conj=%d detNeg=%d tilted=%d s0=%.2f "
                             "segTris=[%u,%u,%u,%u]",
                             n, (unsigned long long)hash, instRecords.size(),
                             W.pos.x, W.pos.y, W.pos.z, f0[12], f0[13], f0[14],
                             instRowVector ? "row" : "col",
                             g_config.mergeInstanceConjugate ? 1 : 0,
                             detNeg, tilted, f0[15],
                             instSegTris[0], instSegTris[1], instSegTris[2], instSegTris[3]);
                } else {
                    _MESSAGE("FO4RemixPlugin: [MergeInst] #%d hash=0x%llX stream read "
                             "FAILED -> single-draw fallback leafPos=(%.1f,%.1f,%.1f)",
                             n, (unsigned long long)hash,
                             W.pos.x, W.pos.y, W.pos.z);
                }
            }
        }
    }

    // [Replacements] SplitPlacedShapes: every listed shape in the baked mesh becomes a piece of its own, in its own space and
    // with a placement record, as the pieces of a merge-instanced shape have. What is left is one more piece, unmoved.
    struct PlacedPiece { uint32_t triStart, triCount; const std::string* name; };
    std::vector<PlacedPiece> placedPieces;
    if (instRecords.empty() && mesh.placedParts && !mesh.placedParts->empty() && !mesh.hasSkinning && g_config.gpuInstancingEnabled &&
        g_config.mergeInstanceExpansion) {
        const std::vector<PlacedShapes::Part>& parts = *mesh.placedParts;
        constexpr uint32_t kRest = UINT32_MAX;
        std::vector<uint32_t> partOf(mesh.vertices.size(), kRest);
        for (size_t p = 0; p < parts.size(); ++p) {
            std::fill_n(partOf.begin() + parts[p].firstVertex, parts[p].vertexCount, (uint32_t)p);
        }
        std::vector<std::vector<uint32_t>> triangles(parts.size() + 1);
        bool whole = true;  // no triangle may join two shapes
        for (size_t t = 0; t + 2 < mesh.indices.size() && whole; t += 3) {
            const uint32_t a = mesh.indices[t], b = mesh.indices[t + 1], c = mesh.indices[t + 2];
            if (a == b || b == c || a == c) continue;  // filler
            whole = a < partOf.size() && b < partOf.size() && c < partOf.size() && partOf[a] == partOf[b] && partOf[a] == partOf[c];
            if (whole) {
                std::vector<uint32_t>& to = triangles[partOf[a] == kRest ? parts.size() : partOf[a]];
                to.insert(to.end(), { a, b, c });
            }
        }
        if (whole) {
            mesh.indices.clear();
            size_t rest = 0;
            for (size_t p = 0; p < triangles.size(); ++p) {
                if (triangles[p].empty()) continue;
                std::array<float, 20> record = {};
                record[0] = record[5] = record[10] = record[15] = 1.0f;
                if (p < parts.size()) {
                    const PlacedShapes::Part& part = parts[p];
                    // The records hold row vectors: the turn's columns are their rows.
                    for (int i = 0; i < 3; ++i) {
                        for (int j = 0; j < 3; ++j) record[i * 4 + j] = part.turn[j * 3 + i];
                        record[12 + i] = part.shift[i];
                    }
                    record[15] = part.scale;
                    for (uint32_t v = part.firstVertex; v < part.firstVertex + part.vertexCount; ++v) {
                        PlacedShapes::Unplace(part, mesh.vertices[v].position, mesh.vertices[v].normal);
                    }
                } else {
                    rest = triangles[p].size() / 3;
                }
                placedPieces.push_back({ (uint32_t)(mesh.indices.size() / 3), (uint32_t)(triangles[p].size() / 3),
                                         p < parts.size() ? &parts[p].name : nullptr });
                instRecords.push_back(record);
                mesh.indices.insert(mesh.indices.end(), triangles[p].begin(), triangles[p].end());
            }
            instRowVector = true;
            static uint32_t sMeshes = 0;
            static uint64_t sParts = 0;
            sParts += parts.size();
            if (++sMeshes <= 24 || sMeshes % 200 == 0) {
                _MESSAGE("FO4RemixPlugin: [ShapeKeys] baked mesh split: \"%s\" %zu listed shapes, first \"%s\" scale %.2f, %zu triangles left "
                         "over (%u meshes, %llu shapes so far)", diffuseSrc && diffuseSrc->name.c_str() ? diffuseSrc->name.c_str() : "",
                         parts.size(), parts[0].name.c_str(), parts[0].scale, rest, sMeshes, (unsigned long long)sParts);
            }
        }
    }

    // [Replacements] LogAssetKeys: a shape, or a piece of a merged one, that no mod names although one replaces its texture, and
    // how the shape was split. Each piece once.
    const auto noteUnnamed = [&](uint64_t fingerprint, size_t piece, size_t pieces) {
        static std::unordered_set<uint64_t> s_seen;
        if (!g_config.logAssetKeys || !ShapeKeys::Any() || !diffuseSrc || s_seen.size() >= 600 ||
            !ShapeKeys::Lists(diffuseSrc->name.c_str()) || !s_seen.insert(fingerprint).second) return;
        float low[3] = { 1e30f, 1e30f, 1e30f }, high[3] = { -1e30f, -1e30f, -1e30f };
        for (const auto& v : mesh.vertices) {
            for (int k = 0; k < 3; ++k) { low[k] = (std::min)(low[k], v.position[k]); high[k] = (std::max)(high[k], v.position[k]); }
        }
        char leaf[64] = "";
        SemanticCapture::GetLeafClassName(reinterpret_cast<void*>(tri), leaf, sizeof(leaf));
        _MESSAGE("FO4RemixPlugin: [ShapeKeys] unnamed piece %016llx \"%s\" piece %zu of %zu vertices=%zu triangles=%zu "
                 "low=(%.2f,%.2f,%.2f) high=(%.2f,%.2f,%.2f) shape=0x%llX at (%.0f,%.0f,%.0f) records=%zu bands=[%u,%u,%u] split by %s%s | %s \"%s\"",
                 (unsigned long long)fingerprint, diffuseSrc->name.c_str(), piece, pieces, mesh.vertices.size(), mesh.indices.size() / 3,
                 low[0], low[1], low[2], high[0], high[1], high[2], (unsigned long long)hash,
                 tri->m_worldTransform.pos.x, tri->m_worldTransform.pos.y, tri->m_worldTransform.pos.z, instRecords.size(),
                 instSegTris[0], instSegTris[1], instSegTris[2],
                 instRecords.empty() ? "nothing: no placement records" : t7Valid ? "the game's table" : "guess, table refused: ",
                 instRecords.empty() || t7Valid || !t7Reject ? "" : t7Reject,
                 leaf, tri->m_name.c_str() ? tri->m_name.c_str() : "");
    };
    if (instRecords.empty() && mesh.meshAssetName.empty() && !isSkinned && g_config.logAssetKeys) {
        noteUnnamed(MeshOverride::Fingerprint(mesh.vertices, mesh.indices), 0, 1);
    }

    // ---- Submit to Remix ----
    ResolverTrace::g_lastStep.store(Trace::kSubmitStart, std::memory_order_relaxed);

    // [Diagnostics] AlphaCensus (material census): instance weights. A
    // t7-partitioned merged shape already holds one triangle block per
    // placement (weight 1). Other merged shapes draw each segment with
    // records / segments placements (or the whole mesh with every record
    // when the segments don't validate) -- approximate, the capture/single-
    // record fallbacks can draw fewer. Plain shapes: 1 + extra GPU instances
    // (engine grass).
    AlphaCensus::MaterialInfo censusInfo;
    if (g_config.alphaCensus && !shadowResolve) {
        censusInfo.shaderClass = mat ? "BSLightingShaderProperty" : "BSEffectShaderProperty";
        censusInfo.matType = mat ? (int)mat->GetType() : -1;
        censusInfo.landscape = isLandscapeMat;
        censusInfo.property = state.property;
        censusInfo.geometry = tri;
        censusInfo.diffuse = diffuseSrc;
        censusInfo.normal = normalSrc;
        censusInfo.diffuseName = isEffectFx ? fxInfo.textureName : (isEffect ? effInfo.textureName : nullptr);
        censusInfo.shape = tri->m_name.c_str();
        censusInfo.faceGen = isFaceGenPart;
        censusInfo.effectShader = anyEffect;
        censusInfo.animatedAlpha = animatedAlphaFx;
        censusInfo.variant = isEffect ? "effect emitter" : isEffectFx ? "visual effect" :
                             isGrassShape ? "engine grass" : state.mergeLeafKind == 1 ? "precombined" :
                             mesh.hasSkinning ? "skinned" : nullptr;
    }
    auto censusRanges = [&](uint32_t cTris, AlphaCensus::Range* cr) -> size_t {
        size_t ncr = 0;
        if (!instRecords.empty() && !t7Valid) {
            uint32_t segSum = 0;
            uint32_t nz = 0;
            for (int s = 0; s < 4; ++s) {
                segSum += instSegTris[s];
                if (instSegTris[s]) ++nz;
            }
            const uint32_t recs = (uint32_t)instRecords.size();
            if (nz > 0 && segSum == cTris && recs % nz == 0) {
                uint32_t start = 0;
                for (int s = 0; s < 4; ++s) {
                    if (!instSegTris[s]) continue;
                    cr[ncr++] = { start, instSegTris[s], recs / nz };
                    start += instSegTris[s];
                }
            } else {
                cr[ncr++] = { 0, cTris, recs };
            }
        } else {
            const uint32_t extra = mesh.extraInstances ? (uint32_t)mesh.extraInstances->size() : 0u;
            cr[ncr++] = { 0, cTris, 1u + extra };
        }
        return ncr;
    };
    // [Foliage] WindAnimation (the research notes, section 7):
    // loose Tree_Anim shapes only, never precombined records (the precombined
    // variant bends about the merged shape's origin) and only while the
    // runtime reads the wind struct, so nothing changes without it. The
    // per-model TreeParams are read here, on the game thread, while the
    // engine draws the shape. An in-place rebuild (shadowResolve) needs it
    // too: it replaces the drawable, and with it the wind data.
    if (g_config.windAnimation && RemixAPI::SupportsInstanceWind() && mat &&
        ((propFlagsEarly >> 61) & 1) && !isSkinned && !isGrassShape && state.mergeLeafKind != 1 &&
        instRecords.empty() && !mesh.isEffect && !mesh.vertices.empty() && !meshOverride) {
        FoliageWindCapture::Install();  // once; logs "[WindAnim] wind off" when the decode fails
        bool hasLeaf = false;
        float tp[3];
        const bool gotTree = FoliageWindCapture::GetTreeStatic(tri, tp, &hasLeaf);
        if (gotTree) {
            mesh.windTree = true;
            std::memcpy(mesh.windTreeParams, tp, sizeof(tp));
        }
        // Once per shape, capped: what the wind of this tree is built from.
        // alpha = the per-vertex wind weight the runtime reads (colour >> 24).
        static std::atomic<int> sTreeWindLogs{0};
        if (sTreeWindLogs.fetch_add(1, std::memory_order_relaxed) < 64) {
            uint32_t aMax = 0, aBelow = 0;
            double aSum = 0.0;
            for (const auto& v : mesh.vertices) {
                const uint32_t a = v.color >> 24;
                aMax = (std::max)(aMax, a);
                aSum += a;
                if (a < 255) ++aBelow;
            }
            const size_t nv = mesh.vertices.size();
            const NiTransform& W = tri->m_worldTransform;
            _MESSAGE("FO4RemixPlugin: [WindAnim] tree shape=\"%s\" read=%d height=%.1f leafAmp=%.4f leafFreq=%.4f "
                     "hasLeaf=%d verts=%zu alphaMean=%.3f alphaMax=%.3f alphaBelow1=%u vertexColors=%d "
                     "pos=(%.0f,%.0f,%.0f) scale=%.3f",
                     tri->m_name.c_str() ? tri->m_name.c_str() : "", gotTree ? 1 : 0, gotTree ? tp[0] : 0.0f,
                     gotTree ? tp[1] : 0.0f, gotTree ? tp[2] : 0.0f, hasLeaf ? 1 : 0, nv,
                     nv ? aSum / (255.0 * (double)nv) : 0.0, aMax / 255.0, aBelow,
                     (applyVertexColors && (tri->vertexDesc & BSGeometry::kFlag_VertexColors) != 0) ? 1 : 0,
                     W.pos.x, W.pos.y, W.pos.z, W.scale);
        }
    }
    // [Foliage] WindGrass: the per-model weight fit of the grass wind (alpha^2
    // / 2 as c + g . p), while the option is on and the runtime reads
    // revision 2. A model without a colour stream, or with every alpha 0,
    // does not move in the game and gets no wind (nor does a mesh override).
    if (g_config.windGrass && isGrassShape && grassComposed && RemixAPI::SupportsInstanceWindGrass() &&
        !mesh.vertices.empty() && !meshOverride) {
        const bool hasColor = applyVertexColors && (tri->vertexDesc & BSGeometry::kFlag_VertexColors) != 0;
        const auto& vs = mesh.vertices;
        const FoliageWind::GrassFit fit = FoliageWind::FitGrassWeights(
            hasColor, vs.size(), mesh.indices.data(), mesh.indices.size(),
            [&](size_t i, float p[3]) { p[0] = vs[i].position[0]; p[1] = vs[i].position[1]; p[2] = vs[i].position[2]; },
            [&](size_t i) { return (uint32_t)(vs[i].color >> 24); });
        const NiTransform& W = tri->m_worldTransform;
        mesh.grassWind = fit.wind;
        std::memcpy(mesh.grassWindWeight, fit.weight, sizeof(fit.weight));
        mesh.grassBlockSum = (double)W.pos.x + (double)W.pos.y;
        static std::atomic<int> sGrassWindLogs{0};
        if (sGrassWindLogs.fetch_add(1, std::memory_order_relaxed) < 24) {
            _MESSAGE("FO4RemixPlugin: [WindAnim] grass shape=\"%s\" wind=%d colour=%d weight=(%.4f %.5f %.5f %.5f) "
                     "max=%.3f rms=%.4f block=(%.0f,%.0f)",
                     tri->m_name.c_str() ? tri->m_name.c_str() : "", fit.wind ? 1 : 0, hasColor ? 1 : 0,
                     fit.weight[0], fit.weight[1], fit.weight[2], fit.weight[3], fit.maxWeight, fit.rms,
                     W.pos.x, W.pos.y);
        }
    }
    // [TreeCensus] (foliage wind WP-0, the research notes):
    // TreeAnim drawables, their placements and whether a BSTreeNode drives them.
    if (g_config.alphaCensus && !shadowResolve && mat) {
        AlphaCensus::NoteLightingType((int)mat->GetType() + (((propFlagsEarly >> 61) & 1) ? 100 : 0), propFlagsEarly, tri->m_name.c_str(),
                                      diffuseSrc ? diffuseSrc->name.c_str() : nullptr);
    }
    // FO4 has no TreeAnim material type in practice (trees census as Default /
    // Envmap); the tree technique follows the property's Tree_Anim flag,
    // merged bit 61 (SLSF2 bit 29), which selects VS descriptor bit 10.
    if (g_config.alphaCensus && !shadowResolve && mat && ((propFlagsEarly >> 61) & 1)) {
        AlphaCensus::TreeInfo ti;
        ti.meshHash = mesh.hash;
        ti.vertices = (uint32_t)mesh.vertices.size();
        ti.triangles = (uint32_t)(mesh.indices.size() / 3);
        ti.precombined = state.mergeLeafKind == 1;
        ti.skinned = isSkinned;
        ti.vertexColors = (propFlagsEarly & kFlag_VertexColors) != 0;
        uint64_t alphaSum = 0;
        for (const auto& v : mesh.vertices) {
            const uint32_t a = v.color >> 24;
            alphaSum += a;
            ti.alphaBelow1 += a < 255u;
        }
        ti.alphaMean = mesh.vertices.empty() ? 1.0f : (float)alphaSum / (255.0f * mesh.vertices.size());
        char chain[256] = "";
        ti.treeNode = TreeCensusChain(tri, chain, sizeof(chain));
        ti.chain = chain;
        ti.shape = tri->m_name.c_str();
        const NiTransform& wx = tri->m_worldTransform;
        if (!instRecords.empty()) {
            for (const auto& rec : instRecords) {
                // Record translation (+48) is in the merged shape's space.
                const float lx = rec[12], ly = rec[13], lz = rec[14];
                std::array<float, 3> p;
                for (int r = 0; r < 3; ++r) {
                    const float tr = r == 0 ? wx.pos.x : r == 1 ? wx.pos.y : wx.pos.z;
                    p[r] = tr + wx.scale * (wx.rot.data[r][0] * lx + wx.rot.data[r][1] * ly +
                                                   wx.rot.data[r][2] * lz);
                }
                ti.instancePos.push_back(p);
            }
        } else {
            ti.instancePos.push_back({ wx.pos.x, wx.pos.y, wx.pos.z });
        }
        AlphaCensus::NoteTree(hash, ti);
    }
    uint64_t censusMatKey = 0;
    if (g_config.alphaCensus && !shadowResolve && !terrainLayered) {
        // Terrain LayerMode=1 draws are noted per layer draw below.
        AlphaCensus::Range cr[4];
        const size_t ncr = censusRanges((uint32_t)(mesh.indices.size() / 3), cr);
        censusMatKey = AlphaCensus::NoteMaterial(hash, censusInfo, mesh, cr, ncr);
    }
    if (censusSample.valid && pipboyFeedSeqUsed == 0) {
        AlphaCensus::Range cr[4];
        const size_t ncr = censusRanges((uint32_t)(censusSample.indices.size() / 3), cr);
        censusSample.matKey = censusMatKey;
        AlphaCensus::Commit(std::move(censusSample), cr, ncr);
    }

    // This build draws a merge cluster with the one-record fallback below
    // (stored on the state at the success site).
    bool mergeOneRecordFallback = false;
    if (!instRecords.empty()) {
        // Merge-instanced expansion: one drawable per hardware instance.
        // Drawables of one segment share that segment's sub-mesh -- the
        // content-hash mesh cache collapses them onto one Remix mesh/BLAS
        // and OnFrame batches each bucket via InstanceInfoGpuInstancingEXT.
        // Instance 0 keeps the base hash so every existing bookkeeping path
        // (state.meshHash, retry/backoff, sweeps) is untouched; extras get
        // derived hashes recorded in state.extraMeshHashes.
        //
        // Segments: the merged mesh concatenates up to 4 sub-models whose
        // triangle counts sit at +0x1A0 (see instSegTris above), and the
        // record buffer is partitioned into equal contiguous blocks, one
        // per NONZERO segment, in dword order (record count == placements
        // x segments per the duplicate-run evidence). Each segment's index
        // subrange is submitted only with its own record block. When the
        // segment picture doesn't validate (counts don't sum to the parsed
        // triangle count, or records don't divide evenly), fall back to
        // whole mesh x all records -- correct for single-segment shapes,
        // which is the common case.
        //
        // Transform: records are cluster-local and share the engine's
        // row-vector convention (decode proven by the fence-line check:
        // record row0 tracks consecutive piece positions to <1 degree), so
        // compose instance-then-leaf in Bethesda space and reuse
        // BuildRemixTransform for the one Beth->Remix conversion.
        //
        // Extras that fail (VRAM/budget gates) log and are skipped: the
        // cluster renders partially rather than blocking the base drawable.
        // Base failure returns false BEFORE any extra is submitted, so the
        // normal retry path re-runs the whole expansion.
        struct SegDraw {
            uint32_t triStart, triCount;    // into mesh.indices/3
            size_t   recStart, recCount;    // into instRecords
        };
        SegDraw segs[8];
        int nSegs = 0;
        std::vector<SegDraw> t7Segs;
        {
            uint32_t totalSegTris = 0;
            int nonZero = 0;
            for (int s = 0; s < 4; ++s) {
                totalSegTris += instSegTris[s];
                if (instSegTris[s]) ++nonZero;
            }
            const uint32_t meshTris = (uint32_t)(mesh.indices.size() / 3);
            // Snapshot before the capture path replaces instRecords with a
            // single identity record: the background watch needs the REAL
            // record count for its desc-verified SRV matching.
            const uint32_t realRecCount = (uint32_t)instRecords.size();
            if (!placedPieces.empty()) {
                for (size_t p = 0; p < placedPieces.size(); ++p) {
                    t7Segs.push_back({ placedPieces[p].triStart, placedPieces[p].triCount, p, 1 });
                }
            } else if (t7Valid) {
                // Take 13 (2026-07-06): engine-exact per-RECORD expansion
                // from the CPU-resident u16 group->record table. The
                // engine's VS transforms each GS-triangle group by ITS OWN
                // record (t8[t7[group]]) inside one plain DrawIndexed --
                // the merged mesh already contains one padded triangle
                // block per (band, model, placement). So the correct
                // plugin expansion is one submesh per record: the
                // contiguous group run mapped to that record, drawn once
                // at that record's transform. Capture-free, off-screen-
                // safe, and correct for BOTH multi-band and single-band
                // multi-model shapes (the latter were silently duplicated
                // by the old whole-mesh x all-records semantic).
                t7Segs.reserve(instRecords.size());
                const uint32_t nG = (uint32_t)t7Table.size();
                uint32_t g = 0;
                while (g < nG) {
                    const uint16_t r = t7Table[g];
                    uint32_t gEnd = g + 1;
                    while (gEnd < nG && t7Table[gEnd] == r) ++gEnd;
                    t7Segs.push_back({ g * t7GS, (gEnd - g) * t7GS,
                                       (size_t)r, 1 });
                    g = gEnd;
                }
            }
            if (nonZero >= 2 && !t7Valid) {
                // Preferred: the engine's own draw parameters for this
                // shape, captured off the D3D11 draw stream by matching
                // the instance-record SRV at VS t7/t8 (draw_capture.h).
                // The engine CPU-instances merged shapes -- one plain
                // DrawIndexed per instance, record index via constant
                // buffer -- so a captured frame is a multiset of index
                // ranges: each unique range is a sub-model (offset into a
                // SHARED index buffer; normalize by the smallest start),
                // its repeat count = that sub-model's instance count times
                // the number of render passes k (depth/main/shadow), which
                // divides out. Record blocks are contiguous per sub-model
                // in first-seen draw order. Anything that doesn't validate
                // re-arms the watch for another frame (up to 5) and then
                // falls back to the take-5 path.
                if (nSegs == 0 && g_config.mergeInstanceDrawCapture && instBufPtr) {
                    if (DrawCapture::Query(instBufPtr, instSrvPtr, hash,
                                           (uint32_t)instRecords.size(),
                                           instSegTris) ==
                        DrawCapture::kReady) {
                        // ---- Baked-mesh rebuild (take 10) ----
                        // Preferred: replace our parsed source mesh with
                        // the engine's own baked expanded geometry (see
                        // BuildMeshFromChunks). One drawable, leaf
                        // transform only -- the records are already baked
                        // into the vertices by the engine.
                        DrawCapture::ChunkDraw chunks[64];
                        const int nChunks = DrawCapture::GetChunks(hash, chunks, 64);
                        bool bakedMesh = false;
                        if (nChunks > 0) {
                            std::vector<remixapi_HardcodedVertex> bv;
                            std::vector<uint32_t> bi;
                            int keptChunks = 0;
                            const BakeStatus bs = BuildMeshFromChunks(
                                tri, chunks, nChunks, hash,
                                instRecords, mesh.vertices,
                                bv, bi, keptChunks);
                            if (bs == BakeStatus::kPending) {
                                // Slice copies issued/in flight; re-enter
                                // next tick with the phase-1 cache so the
                                // retry skips the parse.
                                stashPhase1Cache();
                                ResolverTrace::g_lastStep.store(
                                    Trace::kPendingDefer,
                                    std::memory_order_relaxed);
                                return false;
                            }
                            if (bs == BakeStatus::kOk) {
                                mesh.vertices = std::move(bv);
                                rowMaps.clear();  // other vertices: one row
                                mesh.uvTransformApplied = false;
                                ApplyMaterialUvTransform(mesh, mat, tri, isFaceGenPart);
                                mesh.indices = std::move(bi);
                                instRecords.clear();
                                std::array<float, 20> ident = {};
                                ident[0] = ident[5] = ident[10] = ident[15] = 1.0f;
                                instRecords.push_back(ident);
                                segs[0] = { 0, (uint32_t)(mesh.indices.size() / 3),
                                            0, 1 };
                                nSegs = 1;
                                bakedMesh = true;
                                // Mark the accumulated chunk set consumed:
                                // the background hunt keeps merging new
                                // chunk draws (the engine only draws
                                // visible pieces per frame, so a single
                                // capture is a view-dependent SUBSET), and
                                // the upgrade poll re-resolves when the
                                // set grows -- holes fill in as the player
                                // looks around.
                                DrawCapture::MarkConsumed(hash);
                            }
                        }
                        if (!bakedMesh) {
                            // Chunk bake failed validation. The SegDraw
                            // partition rebuild that used to run here was
                            // dead code: draw-time SegDraw sampling was
                            // removed 2026-07-04, so Query returned no draw
                            // list and the path could never validate -- it
                            // only ever routed into Rearm. Rearm wipes the
                            // accumulated union (a failed bake means it held
                            // garbage) and re-arms for a fresh capture, up
                            // to its budget; past the budget it poisons the
                            // watch so the fallback below stops the
                            // release/re-resolve churn.
                            static std::atomic<int> sBakeRearmLogs{0};
                            const int brn = sBakeRearmLogs.fetch_add(
                                1, std::memory_order_relaxed);
                            if (brn < 24) {
                                _MESSAGE("FO4RemixPlugin: [MergeBake] REARM #%d "
                                         "hash=0x%llX chunks=%d failed "
                                         "validation -- recapturing",
                                         brn, (unsigned long long)hash, nChunks);
                            }
                            // Drop the slice cache: the failed bake's bytes
                            // are cached by identity, and the recaptured
                            // chunks usually carry the SAME identities -- a
                            // retry must re-read the live pool (the failure
                            // may be stale pool content), not be re-fed the
                            // cached garbage. Other in-flight shapes just
                            // reissue their copies next tick.
                            ResetSliceCache();
                            if (DrawCapture::Rearm(hash)) {
                                stashPhase1Cache();
                                ResolverTrace::g_lastStep.store(
                                    Trace::kPendingDefer,
                                    std::memory_order_relaxed);
                                return false;
                            }
                        }
                    }
                }
                // Keep the background hunt alive for every real multi-seg
                // shape, whether the capture starved (engine only issues
                // chunk draws for clusters it currently renders -- an
                // off-screen cluster can never capture at initial resolve)
                // or succeeded (a single-frame capture covers only the
                // pieces visible THAT frame). Tick's upgrade poll
                // re-resolves when the accumulated chunk set grows, so the
                // engine-exact geometry appears/completes as the player
                // looks around; DrawCapture's per-watch upgrade budget
                // bounds the resubmission churn.
                // t7-partitioned shapes are already engine-exact -- no
                // background watch or upgrade churn needed for them.
                if (!t7Valid && g_config.mergeInstanceDrawCapture && instBufPtr) {
                    state.mergeCaptureUpgradePending = true;
                    state.mergeWatchBuf = instBufPtr;
                    state.mergeWatchSrv = instSrvPtr;
                    state.mergeWatchRecordCount = realRecCount;
                    std::memcpy(state.mergeWatchSegTris, instSegTris,
                                sizeof(state.mergeWatchSegTris));
                }
                if (nSegs == 0 && totalSegTris == meshTris &&
                    instRecords.size() % (size_t)nonZero == 0) {
                    // Equal contiguous blocks on divisibility alone -- the
                    // take-5 semantics, restored 2026-07-03 after the live
                    // run: requiring bit-identical blocks here (plus the
                    // LOD collapse that followed) REGRESSED hedges, the
                    // one user-verified-correct multi-segment case. The
                    // known cost is the proven silent-wrong shape (15 =
                    // "5/5/5" over a true 8+7) rendering with misassigned
                    // records -- accepted until the real per-segment count
                    // table is pinned.
                    const size_t block = instRecords.size() / (size_t)nonZero;
                    uint32_t triCursor = 0;
                    size_t   recCursor = 0;
                    for (int s = 0; s < 4; ++s) {
                        if (!instSegTris[s]) continue;
                        segs[nSegs++] = { triCursor, instSegTris[s], recCursor, block };
                        triCursor += instSegTris[s];
                        recCursor += block;
                    }
                }
                if (nSegs == 0) {
                    static std::atomic<int> sSegFailLogs{0};
                    const int fn = sSegFailLogs.fetch_add(1, std::memory_order_relaxed);
                    if (fn < 20) {
                        _MESSAGE("FO4RemixPlugin: [MergeSeg] #%d hash=0x%llX partition "
                                 "UNRESOLVED (multi-seg, count=%zu segTris=[%u,%u,%u,%u] "
                                 "meshTris=%u) -> whole-mesh fallback",
                                 fn, (unsigned long long)hash, instRecords.size(),
                                 instSegTris[0], instSegTris[1], instSegTris[2],
                                 instSegTris[3], meshTris);
                    }
                }
            }
            if (nSegs == 0 && t7Segs.empty()) {
                // Unresolved-partition fallback: ONE record (2026-07-06).
                // Whole-mesh x ALL records stacks N copies of the entire
                // cluster mesh onto overlapping placements, and the flat
                // segments in the concatenation z-fight to PURE BLACK in the
                // path tracer -- this was the "black texture bug" (texture
                // content, vertex data, material creation, and the runtime
                // texture table were all verified healthy; single-record
                // submission fixed ~99% of black objects, user-verified).
                // A flatness gate ("3D shapes get all records") was tried
                // and REVERTED same day: multi-segment concatenations mix
                // flat blankets with tall pieces, so shapes classified 3D
                // still contained flat segments that stacked black. Every
                // record-multiplying variant of this fallback re-blackens
                // something. With take 13 (t7 table) most shapes never
                // reach here; the leftovers are invariant-violating shapes
                // where one visible copy remains the safe choice.
                //
                // A material re-resolve of a cluster drawn from a capture
                // (baked or partitioned) must not trade it for this one
                // copy: wait for the capture as pending instead, and past
                // Tick's re-resolve time limit the drawn cluster is kept.
                if (shadowResolve && state.materialRefreshActive &&
                    !state.mergeFallbackSubmitted) {
                    stashPhase1Cache();
                    ResolverTrace::g_lastStep.store(Trace::kPendingDefer,
                                                    std::memory_order_relaxed);
                    return false;
                }
                segs[0] = { 0, meshTris, 0, 1 };
                nSegs = 1;
                mergeOneRecordFallback = true;
            }

            // NOTE(2026-07-03): the LOD-replication collapse that lived here
            // (bit-identical record blocks -> draw only the largest-tri
            // segment) is REMOVED: the live run broke hedges, take 5's one
            // user-verified-correct multi-segment case. The twin-shape LOD
            // evidence it rested on was cross-shape (full-detail twin vs
            // isLOD sibling); within ONE shape, identical blocks evidently
            // include co-placed sub-models sharing placements, where
            // dropping segments loses geometry. Exact-coincident duplicate
            // DRAWS are still skipped per-record in the submit loop below,
            // which is the visually-safe half of that idea.
        }

        postLog.Capture(mesh);
        // Leaf (cluster) world the records compose onto.
        const NiTransform& W = tri->m_worldTransform;
        std::vector<uint64_t> extraHashes;
        extraHashes.reserve(instRecords.size() - 1);
        size_t extrasFailed = 0;
        size_t drawIndex = 0;  // 0 keeps the base hash
        // Merge geometry renders DOUBLE-SIDED (2026-07-07). The submitted
        // transforms are engine-exact -- proven twice: the merge VS DXBC
        // (research doc §7, row-vector v*R, stored rows) and the engine's
        // own per-record bounding spheres (MergeSphere check, row-vector fits
        // every rotation-bearing shape) -- yet Vault 111 still showed a
        // stable per-shape mixed set of inside-out pieces under single-
        // sided culling, through every transform-convention combination.
        // With uniform code, per-shape variance can only be CONTENT: the
        // baked kit models' authored winding is not consistently front-
        // facing (vanilla tolerates it -- cull mode is a per-item material
        // field, doc §6, and the shipped kit materials evidently don't rely
        // on backface culling for these). Until winding-vs-normal stats
        // justify a per-triangle normal-matched re-flip, double-sided is
        // the vanilla-faithful choice; scope is merge shapes only.
        // [Performance] MergeTwoSided=0 is the single-sided experiment: the
        // 2026-07-07 inside-out evidence predated the b112e08 batched-base
        // mirror fix, which may have been the real culprit -- single-sided
        // merges (with the per-instance det flip below re-enabled) would be
        // a real path-tracing perf win if the content winding holds up.
        // With it off, each piece follows its own material, as the game's rasterizer does: signs are two
        // plates in one plane that face opposite ways, and double-sided the back shows through the front.
        if (g_config.mergeTwoSided && placedPieces.empty()) mesh.isTwoSided = true;
        const std::vector<uint32_t> fullIndices = std::move(mesh.indices);
        const std::vector<remixapi_HardcodedVertex> fullVertices = std::move(mesh.vertices);
        const bool fullHasBlend =
            mesh.blendWeights.size() == fullVertices.size() * 4 &&
            mesh.blendIndices.size() == fullVertices.size() * 4;
        const std::vector<float>    fullBlendWeights = fullHasBlend ? std::move(mesh.blendWeights)
                                                                    : std::vector<float>{};
        const std::vector<uint32_t> fullBlendIndices = fullHasBlend ? std::move(mesh.blendIndices)
                                                                    : std::vector<uint32_t>{};
        std::vector<uint32_t> vertexRemap;
        // Compacted sub-meshes of identical kit pieces are byte-identical
        // across buildings. Unless MergeShareSubMeshes is on, keep their mesh
        // sharing inside this shape (the pre-compaction scope). The scope is
        // the full shape's content, not the drawable key: the key hashes
        // engine pointers, so every sub-mesh hash changed each session and
        // captured replacements never matched again (capture diff 2026-09-24).
        uint64_t scope = 0;
        if (!g_config.mergeShareSubMeshes) {
            scope = 0xCBF29CE484222325ULL;
            auto mixWords = [&scope](const void* data, size_t bytes) {
                const uint8_t* p = static_cast<const uint8_t*>(data);
                size_t i = 0;
                for (; i + 8 <= bytes; i += 8) {
                    uint64_t w;
                    memcpy(&w, p + i, 8);
                    scope = (scope ^ w) * 0x9E3779B97F4A7C15ULL;
                    scope ^= scope >> 29;
                }
                for (; i < bytes; ++i) scope = (scope ^ p[i]) * 0x100000001B3ULL;
            };
            mixWords(fullVertices.data(), fullVertices.size() * sizeof(remixapi_HardcodedVertex));
            mixWords(fullIndices.data(), fullIndices.size() * sizeof(uint32_t));
            if (scope == 0) scope = 1;
        }
        mesh.shareScope = scope;
        mesh.isMergedShape = true;
        // A merged shape holds many source shapes: each segment is named by
        // ShapeKeys below, else by its content at submit.
        mesh.meshAssetName.clear();
        // Take 13: the t7 per-record expansion supersedes the fixed segs[]
        // array when the table validated (one submesh per record; count can
        // exceed 8).
        const SegDraw* segArr = t7Segs.empty() ? segs : t7Segs.data();
        const int segN = t7Segs.empty() ? nSegs : (int)t7Segs.size();
        // [Foliage] MeshOverrides: per-segment match state. The segment
        // geometry is one LOD band of one source shape (compacted below), so
        // the fingerprint rows written per band find it; the material state
        // an opaque override changes is restored for every segment.
        const bool segOverrides = meshOverrideCandidate && mesh.alphaTestEnabled && !mesh.alphaBlendEnabled;
        const ExtractedMesh segMatBase = segOverrides ? mesh : ExtractedMesh{};
        const char* segDiffuseName = diffuseSrc ? diffuseSrc->name.c_str() : nullptr;
        // v-next mesh path: the segments keep the shape's engine records, with
        // the compaction order as their remap, when the full vertices are
        // still the parser's decode.
        std::shared_ptr<const EngineVertexSource> segSource;
        if (mesh.engineSource && mesh.engineRemap.empty() &&
            mesh.engineSource->vertexCount == fullVertices.size()) {
            PerfLog::MeshGateScope gate;
            if (RemixRenderer::VertexContentHash(fullVertices) == mesh.engineVertexHash) {
                segSource = mesh.engineSource;
            }
        }
        mesh.engineSource.reset();
        mesh.engineRemap.clear();
        for (int s = 0; s < segN; ++s) {
            const SegDraw& sd = segArr[s];
            mesh.engineRemap.clear();
            // Segment sub-mesh: index subrange (triangle-aligned, winding
            // flip from the parse preserved), with the vertex array COMPACTED
            // to just the vertices that subrange references. Shipping the
            // whole cluster vertex buffer with every segment uploaded (and
            // BLAS-built over) the full buffer once per segment/record, and
            // made identical placement blocks hash differently, so no two
            // records of the same kit piece could ever share a mesh/BLAS.
            // Compaction renumbers in first-reference order, so byte-identical
            // blocks yield byte-identical sub-meshes and ContentHashOf lets
            // them share one Remix mesh through the instancing buckets.
            mesh.indices.assign(fullIndices.begin() + (size_t)sd.triStart * 3,
                                fullIndices.begin() + ((size_t)sd.triStart + sd.triCount) * 3);
            // The fillers use a vertex of another object, which would give the
            // same piece another content key in every merged shape.
            FillerTriangles::Drop(mesh.indices);
            // [Materials] PaletteRowsPerPart: the rows of this piece, before
            // its vertices are renumbered. Most pieces have one row and just
            // take that row's maps.
            const bool pieceRows = !rowMaps.empty() && !mesh.windTree && partRows.size() == fullVertices.size();
            PaletteRowGroups::Piece rowPiece;
            if (pieceRows) {
                rowPiece = PaletteRowGroups::PieceOf(mesh.indices.data(), mesh.indices.size(), partRows.data(),
                                                     partRows.size(), rowGroups, /*keepBase=*/false);
            }
            mesh.trianglePart.clear();
            mesh.rowParts.clear();
            vertexRemap.assign(fullVertices.size(), UINT32_MAX);
            mesh.vertices.clear();
            mesh.blendWeights.clear();
            mesh.blendIndices.clear();
            if (fullVertices.empty()) mesh.indices.clear();
            for (uint32_t& ix : mesh.indices) {
                if (ix >= fullVertices.size()) ix = 0;  // parse validated; defensive
                uint32_t& r = vertexRemap[ix];
                if (r == UINT32_MAX) {
                    r = (uint32_t)mesh.vertices.size();
                    mesh.vertices.push_back(fullVertices[ix]);
                    if (segSource) mesh.engineRemap.push_back(ix);
                    if (fullHasBlend) {
                        mesh.blendWeights.insert(mesh.blendWeights.end(),
                            fullBlendWeights.begin() + (size_t)ix * 4,
                            fullBlendWeights.begin() + (size_t)ix * 4 + 4);
                        mesh.blendIndices.insert(mesh.blendIndices.end(),
                            fullBlendIndices.begin() + (size_t)ix * 4,
                            fullBlendIndices.begin() + (size_t)ix * 4 + 4);
                    }
                }
                ix = r;
            }
            if (mesh.vertices.empty()) continue;
            // [Replacements] ShapeKeys: the piece takes the name of the loose
            // object it was made from, when a mod lists it.
            mesh.meshAssetName.clear();
            const uint64_t pieceFingerprint = ShapeKeys::Any() || anyListed
                ? MeshOverride::Fingerprint(mesh.vertices, mesh.indices) : 0;
            if (ShapeKeys::Any()) {
                if (!placedPieces.empty() && placedPieces[s].name) {
                    mesh.meshAssetName = *placedPieces[s].name;
                } else if (const std::string* name = ShapeKeys::Find(pieceFingerprint, segDiffuseName)) {
                    mesh.meshAssetName = *name;
                } else {
                    noteUnnamed(pieceFingerprint, (size_t)s, (size_t)segN);
                }
            }
            // [Materials] SolidShapes and OpaqueWithoutHoles, piece by piece.
            const bool solidPiece = (anyListed && ShapeKeys::Solid(pieceFingerprint, segDiffuseName)) || showsNoHole();
            if (solidCandidate) mesh.alphaTestEnabled = !solidPiece;
            if (segSource) {
                PerfLog::MeshGateScope gate;
                mesh.engineSource     = segSource;
                mesh.engineVertexHash = RemixRenderer::VertexContentHash(mesh.vertices);
            }
            bool segReplaced = false;  // another mesh is drawn in its place
            if (segOverrides) {
                mesh.alphaTestEnabled = segMatBase.alphaTestEnabled && !solidPiece;
                mesh.alphaTestType = segMatBase.alphaTestType;
                mesh.vertexAlphaModulate = segMatBase.vertexAlphaModulate;
                mesh.ignoreOpacityMicromap = segMatBase.ignoreOpacityMicromap;
                mesh.isTwoSided = segMatBase.isTwoSided;
                mesh.diffuseTextureHash = segMatBase.diffuseTextureHash;
                mesh.normalTextureHash = segMatBase.normalTextureHash;
                mesh.roughnessTextureHash = segMatBase.roughnessTextureHash;
                mesh.heightTextureHash = segMatBase.heightTextureHash;
                mesh.materialAssetName = segMatBase.materialAssetName;
                std::shared_ptr<const MeshOverride::Mesh> segOvr;
                bool segDrop = false;
                const MeshOverride::Status ss = MeshOverride::Request(
                    nullptr, tri->m_name.c_str(), segDiffuseName, mesh.vertices, mesh.indices,
                    true, false, (uint32_t)sd.recCount, /*segment=*/true, segOvr, &segDrop);
                if (ss == MeshOverride::Status::kReady && segDrop) {
                    drawIndex += sd.recCount;   // keep later instance hashes stable
                    continue;                   // band covered by the first band's override
                }
                if (ss == MeshOverride::Status::kReady && segOvr && !segOvr->indices.empty()) {
                    MeshOverride::Apply(mesh, *segOvr, newTextures);
                    segReplaced = true;
                }
            }
            TextureSupply rowSupply;
            const bool ownRows = pieceRows && !segReplaced;
            if (ownRows) {
                rowSupply = newTextures;
                takeRows(rowPiece, rowSupply);
            }
            // Winding parity is PER INSTANCE, not per shape -- the flip (if
            // any) is applied inside the record loop below. Vault-111
            // evidence (2026-07-07): record-0 fallback submissions of wall
            // clusters rendered correct-side-in, the same triangles expanded
            // to other records rendered inside-out (user tcl-verified), and
            // a blanket whole-mesh flip inverted previously-correct
            // geometry. Mirrored placements (negative-determinant record
            // rotations, standard for interior kit walls) add a parity the
            // constant parse-time flip can't see; the composed determinant
            // below decides each instance. This is exactly the "reversed-
            // winding mesh clone" follow-up the detNeg diagnostic predicted.
            bool meshWindingFlipped = false;
            for (size_t k = 0; k < sd.recCount; ++k, ++drawIndex) {
                // Skip exact duplicates within this segment's block: two
                // coincident path-traced instances self-Z-fight; vanilla's
                // rasterizer hid them. (Also collapses the fallback path's
                // repeated LOD sets when the segment picture didn't parse.)
                bool dup = false;
                for (size_t p = 0; p < k && !dup; ++p) {
                    dup = std::memcmp(instRecords[sd.recStart + k].data(),
                                      instRecords[sd.recStart + p].data(),
                                      sizeof(float) * 20) == 0;
                }
                if (dup) continue;
                float m[12], comp[12];
                DecodeInstanceRecord(instRecords[sd.recStart + k].data(), instRowVector,
                                     placedPieces.empty() && g_config.mergeInstanceConjugate, m);
                ComposeLeafInstance(W, m, comp);
                // Mirrored instance (composed 3x3 det < 0): the record adds
                // a reflection on top of the Beth->Remix mirror the parse
                // flip already compensates, so this instance needs its
                // triangles re-flipped or its single-sided faces cull
                // inward (Vault 111 walls). Toggle in place; the content
                // hash covers indices, so flipped instances get their own
                // mesh/BLAS bucket. SKIPPED while the merge renders two-
                // sided (2026-07-10): under double-sided rendering the flip
                // is visually a no-op, but it still burned O(indices) swaps
                // per det-sign change and split otherwise-identical
                // instances into two BLAS/instancing buckets -- defeating
                // the sharing the merge path exists to provide.
                if (!mesh.isTwoSided) {
                    const float detC =
                        comp[0] * (comp[5] * comp[10] - comp[6] * comp[9]) -
                        comp[1] * (comp[4] * comp[10] - comp[6] * comp[8]) +
                        comp[2] * (comp[4] * comp[9]  - comp[5] * comp[8]);
                    const bool needFlip = detC < 0.0f;
                    if (needFlip != meshWindingFlipped) {
                        for (size_t t = 0; t + 2 < mesh.indices.size(); t += 3) {
                            std::swap(mesh.indices[t + 1], mesh.indices[t + 2]);
                        }
                        meshWindingFlipped = needFlip;
                    }
                }
                // Raw buffer instead of `NiTransform xf;`: f4se_minimal
                // declares but does not define NiPoint3's default ctor, so
                // constructing NiTransform directly fails to link.
                alignas(16) unsigned char xfBuf[sizeof(NiTransform)] = {};
                NiTransform& xf = *reinterpret_cast<NiTransform*>(xfBuf);
                for (int r = 0; r < 3; ++r) {
                    for (int c = 0; c < 3; ++c) {
                        xf.rot.data[r][c] = comp[r * 4 + c];
                    }
                }
                xf.pos.x = comp[3];
                xf.pos.y = comp[7];
                xf.pos.z = comp[11];
                xf.scale = 1.0f;  // leaf scale folded by ComposeLeafInstance
                SemanticCapture::BuildRemixTransform(xf, mesh.worldTransform);
                // Instance 0 reuses the base hash, whose live pose is the bare
                // leaf transform: keep OnFrame from overwriting the composition.
                mesh.composedTransform = true;

                const uint64_t instHash = (drawIndex == 0)
                    ? hash
                    : hash ^ (0x9E3779B97F4A7C15ULL * (uint64_t)drawIndex);
                RemixRenderer::SubmitStatus instStatus;
                {
                    RESOLVE_STEP(ResolveTiming::kQueue, "QueueDrawable");
                    instStatus = RemixRenderer::QueueDrawable(instHash, mesh, ownRows ? rowSupply : newTextures);
                }
                if (instStatus == RemixRenderer::SubmitStatus::kQueued) {
                    if (drawIndex > 0) extraHashes.push_back(instHash);
                } else if (drawIndex == 0) {
                    ResolverTrace::g_lastStep.store(Trace::kSubmitFailed,
                                                    std::memory_order_relaxed);
                    return false;
                } else {
                    ++extrasFailed;
                }
            }
        }
        if (extrasFailed > 0) {
            _MESSAGE("FO4RemixPlugin: [MergeInst] hash=0x%llX %zu/%zu extra instances "
                     "failed to submit (cluster renders partially)",
                     (unsigned long long)hash, extrasFailed, instRecords.size() - 1);
        }
        state.extraMeshHashes = std::move(extraHashes);
    } else {
        // Re-read the placement at submit time. mesh.worldTransform was built
        // on the attempt that finished the parse and is restored from the
        // phase-1 cache on every retry while textures are pending; the fire
        // hook's "pose changed" events for this key are drained (and dropped,
        // since no drawable exists yet) every frame meanwhile. Anything that
        // moved during that window -- Havok clutter settling after a cell
        // attach, a door mid-swing -- was otherwise submitted where the first
        // parse saw it and stayed there until it moved again. Skinned meshes
        // carry the fixed mirror P (bones place them) and keep it.
        if (!mesh.hasSkinning && !grassComposed) {
            SemanticCapture::BuildRemixTransform(tri->m_worldTransform, mesh.worldTransform);
        }
        mesh.composedTransform = grassComposed;
        mesh.shareScope = 0;
        mesh.isMergedShape = false;
        // [Culling] LodEngineResidency: an object-LOD block partly under
        // attached cells. The engine draws only its shown per-cell segments
        // (BSSubIndexTriShape draw ranges); the mesh sent to Remix keeps the
        // same triangles, so the hidden cells' LOD does not sit on top of
        // their full-detail objects. Triangle order is the IB's (the parse
        // only swaps corners within a triangle), so a segment's index range
        // maps straight onto mesh.indices. Any mismatch: sent whole.
        const uint64_t prevSegMaskSubmitted = state.segMaskSubmitted;
        state.segMaskSubmitted = 0;
        state.lodCutEmpty = false;
        bool objectCut = false;
        if (g_config.cullingLodEngineResidency && state.chunkSegmented &&
            state.chunkKind == 2 && !mesh.hasSkinning) {
            static std::vector<std::pair<uint32_t, uint32_t>> s_visible;
            const uint64_t sig = SemanticCapture::LodSegmentVisibleRanges(tri, s_visible);
            const size_t nIdx = mesh.indices.size();
            if (sig != 0 && !s_visible.empty() &&
                nIdx == (size_t)tri->numTriangles * 3u) {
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
                if (ok && !kept.empty()) {
                    mesh.indices.swap(kept);
                } else {
                    static std::atomic<int> sSegFail{0};
                    if (sSegFail.fetch_add(1, std::memory_order_relaxed) < 10) {
                        _MESSAGE("FO4RemixPlugin: [LodResidency] hash=0x%llX segment ranges "
                                 "do not fit the index buffer (%zu indices, %zu ranges) -- "
                                 "sent whole", (unsigned long long)hash, nIdx,
                                 s_visible.size());
                    }
                }
            }
            // Recorded even when sent whole (every cell hidden: the chain
            // verdict hides the block; a misfit: nothing better to send), so
            // Tick does not keep asking for the same rebuild.
            state.segMaskSubmitted = sig;
            objectCut = sig == 0;
        } else if (g_config.cullingLodEngineResidency && state.chunkKind == 2 &&
                   !mesh.hasSkinning) {
            objectCut = true;
        } else if (g_config.cullingLodEngineResidency && state.chunkKind == 1 &&
                   state.chunkExtent > 0.0f && !mesh.hasSkinning) {
            // Terrain LOD chunk partly under the attached grid: the engine
            // drops its land there (the full-detail landscape of those cells
            // is drawn instead). Leave out the triangles whose centroid lies
            // inside the grid; LOD vertices sit on the cell lattice, so the
            // cut follows the cell borders. Nothing left: the chunk is
            // covered, the chain verdict hides it, and it goes in whole for
            // when the grid moves on.
            float rect[4] = {};
            const uint64_t sig = SemanticCapture::TerrainLodCut(state, rect);
            if (sig != 0) SemanticCapture::CutTrianglesInRect(tri->m_worldTransform, mesh, rect);
            state.segMaskSubmitted = sig;
        }
        // [Culling] LodCoverLoadedArea: object LOD with no segment hidden
        // over the loaded-area rectangle. The full-detail objects there are
        // loaded, so the triangles whose centroid lies inside it are left
        // out. Nothing left: it goes in whole and Tick hides it
        // (lodCutEmpty).
        if (objectCut) {
            float rect[4] = {};
            const uint64_t sig = SemanticCapture::ObjectLodCut(state, tri, rect);
            if (sig != 0) {
                state.lodCutEmpty =
                    !SemanticCapture::CutTrianglesInRect(tri->m_worldTransform, mesh, rect);
            }
            state.segMaskSubmitted = sig;
        }
        if (state.segMaskSubmitted != prevSegMaskSubmitted) mesh.geometryChanged = true;
        state.segRefreshPending = false;
        // ---- Dismemberment segments ([Skinning] DismemberSegments,
        // 2026-09-23 gore-cap fix) ----
        // Actor meshes are BSSubIndexTriShape: the engine draws only the
        // shown segments' index ranges (BSSubIndexTriShape_Draw /
        // GetDrawRanges), and the neck stumps / limb caps are segments the
        // dismemberment code keeps hidden on an intact actor. Submitting the
        // whole index buffer drew every cap on every NPC. Same index-range
        // mapping as the LOD path above (triangle order is the IB's). The
        // signature is recorded so Tick rebuilds the part when the shown set
        // changes (a limb severed). Any misfit: sent whole.
        const uint64_t prevActorSegSig = state.actorSegSig;
        state.actorSegSig = 0;
        state.actorSegAllHidden = false;
        const char* goreVerdict = state.actorSegmented ? "segmented, not evaluated"
                                                       : "no segment data for its class (whole)";
        if (g_config.skinnedDismemberSegments && mesh.hasSkinning && state.actorSegmented) {
            static std::vector<std::pair<uint32_t, uint32_t>> s_actorVis;
            SemanticCapture::ActorSegInfo si;
            uint64_t sig = 0;
            const size_t nIdx = mesh.indices.size();
            const bool ok = SemanticCapture::ActorSegmentState(
                tri, tri->numTriangles, &s_actorVis, &sig, &si);
            size_t keptIdx = nIdx;
            const char* verdict = ok ? "all shown" : "unreadable/unsegmented (whole)";
            if (ok && sig != 0) {
                if (s_actorVis.empty()) {
                    // The engine draws nothing of this part (e.g. body
                    // segments under an outfit): submitted whole, skipped by
                    // OnFrame until the shown set changes.
                    state.actorSegAllHidden = true;
                    verdict = "everything hidden (skipped)";
                } else if (nIdx != (size_t)tri->numTriangles * 3u) {
                    verdict = "index count mismatch (whole)";
                } else {
                    std::vector<uint32_t> kept;
                    kept.reserve(nIdx);
                    for (const auto& r : s_actorVis) {
                        kept.insert(kept.end(), mesh.indices.begin() + r.first,
                                    mesh.indices.begin() + r.first + (size_t)r.second * 3u);
                    }
                    keptIdx = kept.size();
                    mesh.indices.swap(kept);
                    verdict = si.usedEngine ? "engine draw ranges" : "shown records";
                }
            }
            state.actorSegSig = ok ? sig : 0;
            if (state.actorSegSig != prevActorSegSig) mesh.geometryChanged = true;
            goreVerdict = verdict;
            static std::atomic<int> sSegLogs{0};
            if ((sig != 0 || !ok || si.engineMismatch) &&
                sSegLogs.fetch_add(1, std::memory_order_relaxed) < 64) {
                _MESSAGE("FO4RemixPlugin: [Dismember] shape=\"%s\" hash=0x%llX records=%u "
                         "hiddenRecords=%u hiddenTris=%u engineRanges=%u dirty=%d "
                         "engineMismatch=%d tris %u -> %zu: %s",
                         tri->m_name.c_str() ? tri->m_name.c_str() : "",
                         (unsigned long long)hash, si.records, si.hiddenRecords,
                         si.hiddenTris, si.engineRanges, si.dirty ? 1 : 0,
                         si.engineMismatch ? 1 : 0, (unsigned)tri->numTriangles,
                         keptIdx / 3u, verdict);
            }
        }
        // ---- [GoreDiag] (2026-09-23 neck-gore follow-up) ----
        // Every skinned part of an NPC within ~15 m of the player, once per
        // hash: name, material, class, the segment records (first/tris/
        // parent/hideCount) and engine draw ranges, the app-culled chain,
        // and what was submitted. This names the shape that draws the neck
        // blood on an intact human and shows why the segment rule missed it.
        if (mesh.hasSkinning) {
            const uintptr_t owner =
                (state.animOwner != 0 && state.animOwner != SkinnedMeshes::kViewModelOwner)
                    ? state.animOwner : SemanticCapture::FindActorOwner(tri);
            float dist = -1.0f;
            if (SemanticCapture::IsNpcNearPlayer(owner, 1024.0f, &dist)) {
                static std::mutex s_goreMx;
                static std::unordered_set<uint64_t> s_goreSeen;
                static std::atomic<int> sGoreLogs{0};
                bool first = false;
                {
                    std::lock_guard<std::mutex> lk(s_goreMx);
                    first = s_goreSeen.insert(hash).second;
                }
                if (first && sGoreLogs.fetch_add(1, std::memory_order_relaxed) < 160) {
                    char desc[1024];
                    SemanticCapture::DescribeActorPart(tri, desc, sizeof(desc));
                    const char* propName = "";
                    if (state.property) {
                        const char* pn = static_cast<NiObjectNET*>(
                            static_cast<NiProperty*>(state.property))->m_name.c_str();
                        if (pn) propName = pn;
                    }
                    const NiTexture* dt = diffuseSrc;
                    _MESSAGE("FO4RemixPlugin: [GoreDiag] actor=%llX dist=%.0f shape=\"%s\" "
                             "faceGen=%d mat=\"%s\" diffuse=\"%s\" propFlags=%016llX "
                             "tris %u -> %zu (%s) hideAppCulled=%d %s",
                             (unsigned long long)owner, dist,
                             tri->m_name.c_str() ? tri->m_name.c_str() : "",
                             isFaceGenPart ? 1 : 0, propName,
                             (dt && dt->name.c_str()) ? dt->name.c_str() : "",
                             (unsigned long long)propFlagsEarly,
                             (unsigned)tri->numTriangles, mesh.indices.size() / 3u,
                             goreVerdict, state.engineCulled ? 1 : 0, desc);
                }
            }
        }
        // ---- [Terrain] LayerMode=1: one draw per (layer, base/overlay) ----
        // The first draw takes the quadrant's own hash; the others derived
        // hashes kept in state.extraMeshHashes (released with it, like the
        // merge-instance extras).
        if (terrainLayered) {
            std::vector<float> w = terrainWeights;
            // A layer whose diffuse did not resolve is left out of the blend.
            for (uint32_t k = 0; k < TerrainBake::kMaxLayers; ++k) {
                if (k < terrainLayerCount && terrainLayerHash[k][0] != 0) continue;
                for (size_t i = 0; i * 4 + k < w.size(); ++i) w[i * 4 + k] = 0.0f;
            }
            float uvOff[2], uvScl[2];
            MaterialUvTransform(mat, uvOff, uvScl);
            std::vector<TerrainLayerDraw> draws;
            TerrainLayerStats ls;
            const uint64_t (&layerHashes)[TerrainBake::kMaxLayers][3] = terrainLayerHash;
            BuildTerrainLayerDraws(mesh, w, terrainLayerCount, layerHashes, uvOff, uvScl,
                                   terrainRoughConstant, g_config.terrainLayerMinAlpha, draws, ls);
            if (!draws.empty() && g_config.alphaCensus && !shadowResolve) {
                // [Diagnostics] material census: one row per layer draw kind.
                static const char* const kLayerVariant[] = { "terrain layer draw 0",
                    "terrain layer draw 1", "terrain layer draw 2", "terrain layer draw 3",
                    "terrain layer draw 4", "terrain layer draw 5", "terrain layer draw 6",
                    "terrain layer draw 7" };
                for (size_t d = 0; d < draws.size(); ++d) {
                    const uint64_t dh = d == 0 ? hash
                        : hash ^ (0xD1B54A32D192ED03ULL * (uint64_t)(d + 0x100));
                    AlphaCensus::MaterialInfo li = censusInfo;
                    li.variant = kLayerVariant[(std::min)(d, (size_t)7)];
                    const AlphaCensus::Range lr{ 0, (uint32_t)(draws[d].mesh.indices.size() / 3), 1 };
                    AlphaCensus::NoteMaterial(dh, li, draws[d].mesh, &lr, 1);
                }
            }
            if (!draws.empty()) {
                std::vector<uint64_t> extraHashes;
                size_t extrasFailed = 0;
                for (size_t d = 1; d < draws.size(); ++d) {
                    const uint64_t dh = hash ^ (0xD1B54A32D192ED03ULL * (uint64_t)(d + 0x100));
                    RemixRenderer::SubmitStatus ds;
                    {
                        RESOLVE_STEP(ResolveTiming::kQueue, "QueueDrawable");
                        ds = RemixRenderer::QueueDrawable(dh, std::move(draws[d].mesh), newTextures);
                    }
                    if (ds == RemixRenderer::SubmitStatus::kQueued) {
                        extraHashes.push_back(dh);
                    } else {
                        ++extrasFailed;
                    }
                }
                state.extraMeshHashes = std::move(extraHashes);
                static std::atomic<int> sLayerLogs{0};
                if (sLayerLogs.fetch_add(1, std::memory_order_relaxed) < 64) {
                    const NiTexture* d0 = terrainLayerTex[0][0];
                    _MESSAGE("FO4RemixPlugin: [Terrain] layers shape=\"%s\" hash=0x%llX layers=%u "
                             "draws=%zu (failed %zu) baseTris=[%u %u %u %u] overlayTris=[%u %u %u %u] "
                             "faint=%u thirdLayerDropped=%u engineUV u=%.2f..%.2f v=%.2f..%.2f "
                             "(scale %.3f,%.3f offset %.3f,%.3f) layer0=\"%s\"",
                             tri->m_name.c_str() ? tri->m_name.c_str() : "",
                             (unsigned long long)hash, terrainLayerCount, draws.size(), extrasFailed,
                             ls.baseTris[0], ls.baseTris[1], ls.baseTris[2], ls.baseTris[3],
                             ls.overlayTris[0], ls.overlayTris[1], ls.overlayTris[2],
                             ls.overlayTris[3], ls.faintOverlays, ls.droppedThird,
                             ls.uvMin[0], ls.uvMax[0], ls.uvMin[1], ls.uvMax[1],
                             uvScl[0], uvScl[1], uvOff[0], uvOff[1],
                             (d0 && d0->name.c_str()) ? d0->name.c_str() : "");
                }
                mesh = std::move(draws[0].mesh);
            }
        }
        // Hair cards ([Materials] HairCards). Runs after the last retry
        // stash, so a retry still sees the game's blend (HairBlendShade reads
        // it). A decal-flagged hair shape stays a decal.
        if (g_config.hairCards) ApplyHairCard(mesh, tri);
        if (solidShape) mesh.alphaTestEnabled = false;  // [Materials] SolidShapes, OpaqueWithoutHoles
        // [Materials] PaletteRowsPerPart: after every cut above. The most common
        // row stays the mesh's own material, so its key does not change.
        if (!rowMaps.empty() && !mesh.windTree && partRows.size() == mesh.vertices.size()) {
            takeRows(PaletteRowGroups::PieceOf(mesh.indices.data(), mesh.indices.size(), partRows.data(),
                                               partRows.size(), rowGroups, /*keepBase=*/true), newTextures);
        }
        // Moved, not copied: this is the last use of the geometry. The
        // post-submit diagnostics below read only the scalars in postLog.
        postLog.Capture(mesh);
        const uint64_t skinSig = mesh.skinGeometrySig;
        RemixRenderer::SubmitStatus status;
        {
            RESOLVE_STEP(ResolveTiming::kQueue, "QueueDrawable");
            status = RemixRenderer::QueueDrawable(hash, std::move(mesh), newTextures);
        }
        if (status != RemixRenderer::SubmitStatus::kQueued) {
            ResolverTrace::g_lastStep.store(Trace::kSubmitFailed, std::memory_order_relaxed);
            return false;
        }
        state.skinGeometrySig = skinSig;
        state.skinGeometryDue = false;
    }
    ResolverTrace::g_lastStep.store(Trace::kSubmitOK, std::memory_order_relaxed);

    // Update DrawableState to mark submission and track refcount targets.
    state.submittedToRemix = true;
    ++state.submitSerial;
    state.fxDaylightBand = fxBandBuilt;
    state.mergeFallbackSubmitted = mergeOneRecordFallback;
    // A completed submit finishes any live-texture shadow refresh cycle
    // (in-place handle swap already happened inside SubmitDrawable).
    state.liveTexRefreshInFlight = false;
    state.liveTexRefreshAttempts = 0;
    // Pip-Boy screen feed: this submit carries the fed UI frame; stop the
    // refresh polls until a newer feed arrives.
    if (pipboyFeedSeqUsed != 0) {
        state.pipboyFeedSeqSubmitted = pipboyFeedSeqUsed;
    }
    state.meshHash = hash;
    // Note: state.materialHash is left at 0 here. SubmitDrawable's hash
    // computation is internal to remix_renderer; if you want symmetric
    // tracking, expose a helper or have SubmitDrawable take an out-param.
    // For 1B, ReleaseDrawable looks up by `hash` and finds the materialHash
    // via g_drawables, so leaving state.materialHash at 0 is fine -- the
    // refcount cleanup goes through g_drawables anyway.
    // Per-submission diagnostic, gated on [Logging] LogShapeInfo (2026-07-10;
    // it was unconditional -- the one hot-path log with no throttle. A cell
    // attach resolves hundreds of statics in one burst on the game thread,
    // each paying an RTTI walk + raw engine reads + a ~30-arg _MESSAGE, all
    // competing with the resolve time budget).
    if (g_config.logShapeInfo) {
        // LOD-overlap diagnostic (2026-04-28): include geometry name, the
        // static IsMeshLOD bit (from initialFlags captured on first-seen),
        // the live flag word at submit time, technique flag from the hook
        // arg, world position, and the parent NiNode chain (2 levels up,
        // captured in the detour). Parent reads are guarded by null checks;
        // the resolver is wrapped in SEH at the caller, so a stale parent
        // pointer that survived freshness gating gets caught upstream.
        const char* meshName = obj->m_name.c_str();
        const bool  isLOD = ((state.initialFlags >> 12) & 1ULL) != 0;

        const char* p1Name = "";
        uint64_t    p1Flags = 0;
        const char* p2Name = "";
        uint64_t    p2Flags = 0;
        if (state.parent1) {
            auto* pn = static_cast<NiAVObject*>(state.parent1);
            const char* n = pn->m_name.c_str();
            p1Name = n ? n : "";
            p1Flags = pn->flags;
        }
        if (state.parent2) {
            auto* pn = static_cast<NiAVObject*>(state.parent2);
            const char* n = pn->m_name.c_str();
            p2Name = n ? n : "";
            p2Flags = pn->flags;
        }

        // Alpha-test diagnostic (2026-04-29): emit material type,
        // BSShaderProperty shader-flags, and the contents of geo->effectState
        // (the NiAlphaProperty slot at offset 0x130 on BSGeometry per f4se
        // BSGeometry.h). For foliage drawables that render as solid alpha
        // cards, we want to know which alpha-test signal source the engine is
        // using -- NiAlphaProperty (geo level), BSLightingShaderProperty::
        // flags (shader level), or BSLightingShaderMaterialBase fields
        // (material level, requires GetType discriminator).
        const uint32_t matType = mat ? mat->GetType() : 0xFFFFFFFFu;
        uint64_t       propFlags = 0;
        if (state.property) {
            propFlags = *reinterpret_cast<uint64_t*>(
                reinterpret_cast<uintptr_t>(state.property) + 0x30);
        }
        void*    effectState     = *reinterpret_cast<void**>(
            reinterpret_cast<uintptr_t>(tri) + 0x130);
        uint16_t alphaFlags      = 0;
        uint8_t  alphaThreshold  = 0;
        if (effectState) {
            alphaFlags     = *reinterpret_cast<uint16_t*>(
                reinterpret_cast<uintptr_t>(effectState) + 0x28);
            alphaThreshold = *reinterpret_cast<uint8_t*>(
                reinterpret_cast<uintptr_t>(effectState) + 0x2A);
        }

        // Rotation+scale dump (PROBE 2026-05-03): roads/statics rendering
        // flat when bUsePreCombines=0; need to see whether
        // m_worldTransform.rot arrives as identity (rotation lost upstream)
        // or with the slope intact (then BuildRemixTransform / Remix
        // submission is the leak).
        const auto& rot = tri->m_worldTransform.rot;
        const float scale = tri->m_worldTransform.scale;
        // Leaf RTTI class name (PROBE 2026-05-03): identify whether
        // road/static sub-meshes are plain BSTriShape vs
        // BSMergeInstancedTriShape vs another subclass with per-instance
        // transform attributes we don't handle.
        char leafClass[64] = "";
        SemanticCapture::GetLeafClassName(reinterpret_cast<void*>(tri),
                                          leafClass, sizeof(leafClass));
        _MESSAGE("FO4RemixPlugin: [Resolver] submitted hash=0x%llX name=\"%s\" "
                 "leafClass=\"%s\" "
                 "isLOD=%d isDecal=%d flags=0x%016llX tech=0x%08X pos=(%.1f,%.1f,%.1f) "
                 "p1=\"%s\"(0x%016llX) p2=\"%s\"(0x%016llX) "
                 "matType=%u propFlags=0x%016llX effectState=%p "
                 "alphaFlags=0x%04X alphaThreshold=%u alphaTestEnabled=%d "
                 "alphaBlendEnabled=%d srcFactor=%u dstFactor=%u "
                 "rot=[%.3f,%.3f,%.3f|%.3f,%.3f,%.3f|%.3f,%.3f,%.3f] scale=%.3f",
                 (unsigned long long)hash,
                 meshName ? meshName : "(null)",
                 leafClass[0] ? leafClass : "(unknown)",
                 isLOD ? 1 : 0,
                 postLog.isDecal ? 1 : 0,
                 (unsigned long long)state.lastFlags,
                 state.lastTechniqueFlags,
                 tri->m_worldTransform.pos.x,
                 tri->m_worldTransform.pos.y,
                 tri->m_worldTransform.pos.z,
                 p1Name, (unsigned long long)p1Flags,
                 p2Name, (unsigned long long)p2Flags,
                 matType, (unsigned long long)propFlags, effectState,
                 alphaFlags, alphaThreshold, postLog.alphaTestEnabled ? 1 : 0,
                 postLog.alphaBlendEnabled ? 1 : 0,
                 postLog.srcColorBlendFactor, postLog.dstColorBlendFactor,
                 rot.data[0][0], rot.data[0][1], rot.data[0][2],
                 rot.data[1][0], rot.data[1][1], rot.data[1][2],
                 rot.data[2][0], rot.data[2][1], rot.data[2][2],
                 scale);
    }
    for (const auto& t : newTextures) {
        state.textureHashes.insert(t->hash);
    }

    // Reset trace so we can tell when we're between resolver calls.
    ResolverTrace::g_lastStep.store(Trace::kIdle, std::memory_order_relaxed);
    return true;
}

}  // namespace Lighting

// ---- Trace accessors (for SEH handler in semantic_capture.cpp) ----
namespace Trace {
    int LastStep() {
        return ResolverTrace::g_lastStep.load(std::memory_order_relaxed);
    }
    uint64_t LastHash() {
        return ResolverTrace::g_lastHash.load(std::memory_order_relaxed);
    }
    const char* StepName(int s) {
        return ResolverTrace::StepName(s);
    }
    void SetStep(int s) {
        ResolverTrace::g_lastStep.store(s, std::memory_order_relaxed);
    }
}

}  // namespace Resolvers
