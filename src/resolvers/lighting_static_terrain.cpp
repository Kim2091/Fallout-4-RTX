// Static-lit resolver, part 4 of 5: landscape texturing. Layer residency
// probe, the [Terrain] BlendLayers quadrant bake + import cache, and the
// LayerMode=1 split of a quadrant into per-layer base/overlay draws. Moved
// verbatim from lighting_static.cpp.
#include "lighting_static.h"
#include "lighting_static_internal.h"

#include "../bs_extraction.h"
#include "../remix_renderer.h"
#include "../config.h"
#include "../fo4_diagnostics.h"
#include "../remix_api.h"
#include "../terrain_bake.h"
#include "f4se/NiObjects.h"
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

namespace Resolvers {

// Resident width of an engine texture (0 = none / unreadable). No objects
// with destructors: called inside TerrainLayerResidency's __try.
static uint32_t TexResidentWidth(NiTexture* t) {
    if (!t) return 0;
    BSRenderData* rd = t->rendererData;
    if (!rd || !rd->resource) return 0;
    ID3D11Texture2D* t2d = nullptr;
    if (FAILED(rd->resource->QueryInterface(__uuidof(ID3D11Texture2D),
                                            reinterpret_cast<void**>(&t2d))) || !t2d) {
        return 0;
    }
    D3D11_TEXTURE2D_DESC d;
    t2d->GetDesc(&d);
    t2d->Release();
    return d.Width;
}

uint32_t TerrainLayerResidency(void* material) {
    if (!material) return 0;
    uint32_t sum = 0;
    __try {
        BSLightingShaderMaterialBase* mat =
            reinterpret_cast<BSLightingShaderMaterialBase*>(material);
        const uintptr_t m = reinterpret_cast<uintptr_t>(material);
        uint32_t extra = *reinterpret_cast<const uint32_t*>(m + 0x10C);
        if (extra > 3) extra = 0;
        NiTexture* d0 = mat->spDiffuseTexture;
        NiTexture* n0 = mat->spNormalTexture;
        NiTexture* s0 = mat->spSmoothnessSpecMaskTexture;
        sum += TexResidentWidth(d0) + TexResidentWidth(n0) + TexResidentWidth(s0);
        for (uint32_t k = 1; k <= extra; ++k) {
            for (uint32_t s = 0; s < 3; ++s) {
                NiTexture* t = *reinterpret_cast<NiTexture* const*>(m + 0x110 + 0x18 * s + 8 * (k - 1));
                sum += TexResidentWidth(t);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
    return sum;
}

namespace detail {

// ---- Terrain layer bake ([Terrain] BlendLayers, 2026-09-23) ----
// See terrain_bake.h for the engine facts. Per quadrant: read the layers'
// engine views, bake once, import the three images, submit the quadrant with
// a planar UV over them. Entries are keyed by content (shape, material,
// layer textures and their current views, vertex count, size); a re-resolve
// whose Remix handles are still alive reuses them without baking.
namespace {
struct TerrainBakeEntry {
    Microsoft::WRL::ComPtr<ID3D11Texture2D> tex[3];
    uint64_t hash[3]   = { 0, 0, 0 };                // albedo, normal, _s import hashes
    uint64_t bytes     = 0;
    uint64_t lastFrame = 0;
    uint32_t size      = 0;
};
std::unordered_map<uint64_t, TerrainBakeEntry> g_terrainBakes;
uint64_t g_terrainBakeCount = 0;     // bakes run this session
uint64_t g_terrainHeldBytes = 0;     // bytes the plugin still references
uint64_t g_terrainImportedBytes = 0; // bytes handed to the runtime (lifetime)

void SweepTerrainBakes(uint64_t frame) {
    static uint64_t s_last = 0;
    if (frame - s_last < 300) return;
    s_last = frame;
    for (auto it = g_terrainBakes.begin(); it != g_terrainBakes.end();) {
        TerrainBakeEntry& e = it->second;
        // Held for as long as they are shown: once the plugin lets go of them, the runtime takes them
        // for textures the game has unloaded and keeps small copies only (rtx.vramBudget.releasedImportMaxSize).
        if ((e.hash[0] && RemixRenderer::HasTextureHandle(e.hash[0])) || frame - e.lastFrame <= 600) {
            ++it;
            continue;
        }
        if (e.tex[0]) g_terrainHeldBytes -= (std::min)(g_terrainHeldBytes, e.bytes);
        it = g_terrainBakes.erase(it);
    }
}

ID3D11ShaderResourceView* TerrainView(NiTexture* t, bool* missing) {
    if (!t) return nullptr;
    BSRenderData* rd = t->rendererData;
    if (!rd || !rd->resourceView) { *missing = true; return nullptr; }
    return rd->resourceView;
}

}  // namespace

// Builds and imports the quadrant's blended textures. weights: 4 per vertex
// (the engine's landscape data, 0..1).
TerrainStatus ResolveTerrainQuadrant(BSTriShape* tri, BSLightingShaderMaterialBase* mat,
                                     const ExtractedMesh& mesh,
                                     const std::vector<float>& weights,
                                     ID3D11Device* device, TextureSupply& newTextures,
                                     TerrainOut& out) {
    if (!RemixAPI::SupportsD3D11Import()) return TerrainStatus::kFallback;
    // The session's first bake reads its result back to prove the draw ran;
    // if it did not, every later quadrant keeps layer 0.
    TerrainBake::PollSelfTest(device);
    if (TerrainBake::SelfTestState() < 0) return TerrainStatus::kFallback;
    const size_t nV = mesh.vertices.size();
    if (nV < 3 || weights.size() != nV * TerrainBake::kMaxLayers || mesh.indices.size() < 3) {
        return TerrainStatus::kFallback;
    }
    const uintptr_t m = reinterpret_cast<uintptr_t>(mat);
    uint32_t extra = 0;
    std::memcpy(&extra, reinterpret_cast<const void*>(m + 0x10C), 4);
    if (extra > 3) return TerrainStatus::kFallback;
    // Layer textures: 0 = the material's own slots; 1..3 at +0x110/+0x128/+0x140.
    NiTexture* lt[TerrainBake::kMaxLayers][3] = {};
    lt[0][0] = mat->spDiffuseTexture;
    lt[0][1] = mat->spNormalTexture;
    lt[0][2] = mat->spSmoothnessSpecMaskTexture;
    for (uint32_t k = 1; k <= extra; ++k) {
        for (int s = 0; s < 3; ++s) {
            std::memcpy(&lt[k][s], reinterpret_cast<const void*>(m + 0x110 + 0x18 * s + 8 * (k - 1)),
                        sizeof(void*));
        }
    }
    const uint32_t layerCount = extra + 1;
    // A layer without an _s path carries DefaultTexture_White: no map.
    if (g_config.ignoreDefaultSpecMap) {
        for (uint32_t k = 0; k < layerCount; ++k) {
            if (IsEngineDefaultTexture(lt[k][2])) lt[k][2] = nullptr;
        }
    }
    bool missing = false;
    TerrainBake::Request req;
    req.layerCount = layerCount;
    // [Materials] SpecularFollowsMaterial: the game samples its white default
    // for a layer without _s (spec level 1), and the floor keeps some sky
    // reflection on the ground, which the game's landscape shader lacks.
    if (g_config.specularFollowsMaterial && g_config.dielectricSpecular && RemixAPI::SupportsDielectricSpecular()) {
        req.specMissingLevel = 1.0f;
        req.specFloor = g_config.specularFollowsMaterialTerrainFloor;
    }
    for (uint32_t k = 0; k < layerCount; ++k) {
        req.layers[k].diffuse    = TerrainView(lt[k][0], &missing);
        req.layers[k].normal     = TerrainView(lt[k][1], &missing);
        req.layers[k].smoothSpec = TerrainView(lt[k][2], &missing);
    }
    if (missing) return TerrainStatus::kPending;  // a layer still streaming in
    if (!req.layers[0].diffuse) return TerrainStatus::kFallback;

    // Planar bake UV over the quadrant's local XY, and the engine UV frame.
    float mn[2] = { 3.4e38f, 3.4e38f }, mx[2] = { -3.4e38f, -3.4e38f };
    for (const auto& v : mesh.vertices) {
        for (int a = 0; a < 2; ++a) {
            mn[a] = (std::min)(mn[a], v.position[a]);
            mx[a] = (std::max)(mx[a], v.position[a]);
        }
    }
    const float ext[2] = { mx[0] - mn[0], mx[1] - mn[1] };
    if (!(ext[0] > 1.0f && ext[1] > 1.0f)) return TerrainStatus::kFallback;
    // Engine UV = raw * texCoordScale + texCoordOffset (BSShaderMaterial
    // +0x0C offset[0], +0x1C scale[0]; landscape VS cb1[0]).
    float uvOff[2] = { 0.0f, 0.0f }, uvScl[2] = { 1.0f, 1.0f };
    std::memcpy(uvOff, reinterpret_cast<const void*>(m + 0x0C), sizeof(uvOff));
    std::memcpy(uvScl, reinterpret_cast<const void*>(m + 0x1C), sizeof(uvScl));
    for (int a = 0; a < 2; ++a) {
        if (!std::isfinite(uvOff[a]) || std::fabs(uvOff[a]) > 1.0e4f) uvOff[a] = 0.0f;
        if (!std::isfinite(uvScl[a]) || std::fabs(uvScl[a]) < 1.0e-6f || std::fabs(uvScl[a]) > 1.0e4f)
            uvScl[a] = 1.0f;
    }
    req.vertices.resize(nV);
    out.uvs.resize(nV);
    // Least squares u,v = J * (x,y) + c for the tangent-frame change.
    double S[3][3] = {}, U[3] = {}, V[3] = {};
    for (size_t i = 0; i < nV; ++i) {
        const auto& v = mesh.vertices[i];
        TerrainBake::Vertex& bv = req.vertices[i];
        bv.bake[0] = (v.position[0] - mn[0]) / ext[0];
        bv.bake[1] = (v.position[1] - mn[1]) / ext[1];
        bv.uv[0] = v.texcoord[0] * uvScl[0] + uvOff[0];
        bv.uv[1] = v.texcoord[1] * uvScl[1] + uvOff[1];
        for (uint32_t k = 0; k < TerrainBake::kMaxLayers; ++k) bv.w[k] = weights[i * 4 + k];
        out.uvs[i] = { bv.bake[0], bv.bake[1] };
        const double r[3] = { v.position[0] - mn[0], v.position[1] - mn[1], 1.0 };
        for (int a = 0; a < 3; ++a) {
            for (int b = 0; b < 3; ++b) S[a][b] += r[a] * r[b];
            U[a] += r[a] * bv.uv[0];
            V[a] += r[a] * bv.uv[1];
        }
    }
    auto det3 = [](const double A[3][3]) {
        return A[0][0] * (A[1][1] * A[2][2] - A[1][2] * A[2][1]) -
               A[0][1] * (A[1][0] * A[2][2] - A[1][2] * A[2][0]) +
               A[0][2] * (A[1][0] * A[2][1] - A[1][1] * A[2][0]);
    };
    auto solve = [&](const double rhs[3], double sol[3]) {
        const double d = det3(S);
        if (std::fabs(d) < 1e-12) return false;
        for (int c = 0; c < 3; ++c) {
            double A[3][3];
            std::memcpy(A, S, sizeof(A));
            for (int r2 = 0; r2 < 3; ++r2) A[r2][c] = rhs[r2];
            sol[c] = det3(A) / d;
        }
        return true;
    };
    double fu[3], fv[3];
    if (solve(U, fu) && solve(V, fv)) {
        // J = [du/dx du/dy; dv/dx dv/dy]; engine T = column 0 of J^-1,
        // B = column 1 (directions in the XY plane).
        const double a = fu[0], b = fu[1], c = fv[0], d = fv[1];
        const double dj = a * d - b * c;
        if (std::fabs(dj) > 1e-12) {
            double tx = d / dj, ty = -c / dj, bx = -b / dj, by = a / dj;
            const double tl = std::sqrt(tx * tx + ty * ty), bl = std::sqrt(bx * bx + by * by);
            if (tl > 0 && bl > 0) {
                tx /= tl; ty /= tl; bx /= bl; by /= bl;
                // Bake frame: T = +x, B = +y.
                req.normalMap[0] = (float)tx; req.normalMap[1] = (float)bx;
                req.normalMap[2] = (float)ty; req.normalMap[3] = (float)by;
            }
        }
    }

    // Size: near quadrants (centre within BakeNearRadius) get BakeSizeNear.
    uint32_t size = g_config.terrainBakeSize;
    if (g_config.terrainBakeSizeNear > 0 && g_config.terrainBakeNearRadius > 0.0f) {
        const NiTransform& W = tri->m_worldTransform;
        const float c[3] = { mn[0] + ext[0] * 0.5f, mn[1] + ext[1] * 0.5f, 0.0f };
        float wc[3];
        for (int j = 0; j < 3; ++j) {
            wc[j] = W.scale * (c[0] * W.rot.data[j][0] + c[1] * W.rot.data[j][1] +
                               c[2] * W.rot.data[j][2]) + (&W.pos.x)[j];
        }
        float p[3] = {};
        BsExtraction::GetPlayerPosition(p[0], p[1], p[2]);
        const float dx = wc[0] - p[0], dy = wc[1] - p[1];
        if (dx * dx + dy * dy <= g_config.terrainBakeNearRadius * g_config.terrainBakeNearRadius) {
            size = g_config.terrainBakeSizeNear;
        }
    }
    req.size = size;
    req.indices = mesh.indices;

    // Content key. Engine pointers alone (shape, material, layer views) are
    // recycled as cells unload and load -- every full quadrant has 289
    // vertices -- so the quadrant's own content goes in too: its world
    // origin, vertex positions and layer weights, the layer textures and how
    // much of each is resident (a streamed-in sharper mip set is a new bake).
    uint64_t key = 0xCBF29CE484222325ULL;
    auto mix = [&](uint64_t x) { key = (key ^ x) * 0x100000001B3ULL; };
    auto mixF = [&](float f) { uint32_t u; std::memcpy(&u, &f, 4); mix(u); };
    mix(reinterpret_cast<uintptr_t>(tri));
    mix(reinterpret_cast<uintptr_t>(mat));
    {
        const NiTransform& W = tri->m_worldTransform;
        mixF(W.pos.x); mixF(W.pos.y); mixF(W.pos.z);
    }
    for (size_t i = 0; i < nV; ++i) {
        mixF(mesh.vertices[i].position[0]);
        mixF(mesh.vertices[i].position[1]);
        mixF(mesh.vertices[i].position[2]);
        uint32_t wq = 0;
        for (uint32_t k = 0; k < TerrainBake::kMaxLayers; ++k) {
            wq |= (uint32_t)(weights[i * 4 + k] * 255.0f + 0.5f) << (8 * k);
        }
        mix(wq);
    }
    for (uint32_t k = 0; k < layerCount; ++k) {
        for (int s = 0; s < 3; ++s) mix(reinterpret_cast<uintptr_t>(lt[k][s]));
        mix(reinterpret_cast<uintptr_t>(req.layers[k].diffuse));
        mix(reinterpret_cast<uintptr_t>(req.layers[k].normal));
        mix(reinterpret_cast<uintptr_t>(req.layers[k].smoothSpec));
    }
    out.layerRes = TerrainLayerResidency(mat);
    mix(out.layerRes);
    mix(nV);
    mix(size);

    const uint64_t frame = Diagnostics::CurrentFrameIndex();
    SweepTerrainBakes(frame);
    TerrainBakeEntry& e = g_terrainBakes[key];
    e.lastFrame = frame;

    // _s slot: the resolver's own choice (native spec/gloss or converted).
    const bool specGlossNative = g_config.specGlossNative && RemixAPI::SupportsSpecGlossMaterials();
    const TexturePostProcess roughPP = specGlossNative ? TexturePostProcess::SpecGlossRaw
                                                       : TexturePostProcess::InvertRGB;
    const uint8_t cfgFloor = (uint8_t)(std::clamp(g_config.roughnessMapFloor, 0.0f, 1.0f) * 255.0f + 0.5f);
    const uint8_t bakedFloor = specGlossNative ? 0 : cfgFloor;

    const bool handlesLive = e.hash[0] && RemixRenderer::HasTextureHandle(e.hash[0]) &&
        (!e.hash[1] || RemixRenderer::HasTextureHandle(e.hash[1])) &&
        (!e.hash[2] || RemixRenderer::HasTextureHandle(e.hash[2]));
    if (!handlesLive) {
        if (!e.tex[0]) {
            TerrainBake::Result res;
            if (!TerrainBake::Bake(device, req, res)) return TerrainStatus::kFallback;
            e.tex[0] = res.albedo; e.tex[1] = res.normal; e.tex[2] = res.smoothSpec;
            e.bytes = res.bytes;
            e.size = size;
            g_terrainHeldBytes += res.bytes;
            g_terrainImportedBytes += res.bytes;
            ++g_terrainBakeCount;
        }
        const uint64_t seed = key;
        e.hash[0] = BsExtraction::ImportPluginTexture(e.tex[0].Get(), "diffuse",
            TexturePostProcess::None, 0, seed ^ 0xA1BEDULL, true, newTextures);
        if (!e.hash[0]) return TerrainStatus::kFallback;
        e.hash[1] = BsExtraction::ImportPluginTexture(e.tex[1].Get(), "normal",
            TexturePostProcess::Octahedral, 0, seed ^ 0x40E3A1ULL, true, newTextures);
        e.hash[2] = g_config.roughnessMapsEnabled
            ? BsExtraction::ImportPluginTexture(e.tex[2].Get(), "roughness", roughPP, bakedFloor,
                                                seed ^ 0x5C0FFULL, true, newTextures)
            : 0;
        static std::atomic<int> sBakeLogs{0};
        if (sBakeLogs.fetch_add(1, std::memory_order_relaxed) < 64) {
            const NiTexture* d0 = lt[0][0];
            _MESSAGE("FO4RemixPlugin: [Terrain] baked shape=\"%s\" layers=%u size=%u verts=%zu "
                     "uvScale=(%.3f,%.3f) normalMap=[%.2f %.2f; %.2f %.2f] imported a=%d n=%d s=%d "
                     "layer0=\"%s\" | bakes=%llu held=%.1f MiB handedOver=%.1f MiB",
                     tri->m_name.c_str() ? tri->m_name.c_str() : "", layerCount, size, nV,
                     uvScl[0], uvScl[1], req.normalMap[0], req.normalMap[1], req.normalMap[2],
                     req.normalMap[3], e.hash[0] ? 1 : 0, e.hash[1] ? 1 : 0, e.hash[2] ? 1 : 0,
                     (d0 && d0->name.c_str()) ? d0->name.c_str() : "",
                     (unsigned long long)g_terrainBakeCount,
                     g_terrainHeldBytes / 1048576.0, g_terrainImportedBytes / 1048576.0);
        }
    }
    out.albedo = e.hash[0];
    out.normal = e.hash[1];
    out.rough  = e.hash[2];
    out.roughIsSpecGloss = specGlossNative && e.hash[2] != 0;
    out.roughFloor = cfgFloor;
    return TerrainStatus::kReady;
}

// ---- Terrain layers as separate draws ([Terrain] LayerMode=1, 2026-09-24) ----
// The bake (above) renders a quadrant's blend into one texture set per 2048-
// unit quadrant. The landscape VS (Shaders011.fxp 0x5531C8) hands the pixel
// shader ONE uv for every layer, raw * cb1[0].zw + cb1[0].xy, and the PS
// (0x737E74) samples t0..t3 / t4..t7 / t8..t11 there at the layers' own
// resolution; a 512 or 1024 bake of that is a fraction of the texels the
// engine shows, hence "one blurry texture stretched over the quadrant".
//
// Here every layer keeps its own textures (engine paths, so replacements
// keyed by their hashes still apply) at the engine's uv. Each triangle is
// drawn with its strongest layer p as an opaque surface and its second
// strongest q on top as a vertex-alpha decal, alpha = w_q / (w_p + w_q) per
// corner: exactly the engine's blend where at most two layers meet, and
// continuous across triangles that share the pair. Each triangle carries at
// most one overlay, so overlays never overlap one another and the order the
// runtime composites decals in does not matter. A third or fourth layer on
// the same triangle is left out (its weight renormalised away).
//
// Layers: 0 = the material's own slots, 1..count at +0x110 / +0x128 /
// +0x140 (+8 per layer; count at +0x10C), see terrain_bake.h.
uint32_t TerrainLayerTextures(BSLightingShaderMaterialBase* mat,
                              NiTexture* lt[TerrainBake::kMaxLayers][3]) {
    const uintptr_t m = reinterpret_cast<uintptr_t>(mat);
    uint32_t extra = 0;
    std::memcpy(&extra, reinterpret_cast<const void*>(m + 0x10C), 4);
    if (extra > 3) return 0;
    for (uint32_t k = 0; k < TerrainBake::kMaxLayers; ++k) {
        lt[k][0] = lt[k][1] = lt[k][2] = nullptr;
    }
    lt[0][0] = mat->spDiffuseTexture;
    lt[0][1] = mat->spNormalTexture;
    lt[0][2] = mat->spSmoothnessSpecMaskTexture;
    for (uint32_t k = 1; k <= extra; ++k) {
        for (int s = 0; s < 3; ++s) {
            std::memcpy(&lt[k][s], reinterpret_cast<const void*>(m + 0x110 + 0x18 * s + 8 * (k - 1)),
                        sizeof(void*));
        }
    }
    if (g_config.ignoreDefaultSpecMap) {
        for (uint32_t k = 0; k <= extra; ++k) {
            if (IsEngineDefaultTexture(lt[k][2])) lt[k][2] = nullptr;
        }
    }
    return extra + 1;
}

// The engine uv transform: raw * scale + offset (BSShaderMaterial +0x1C /
// +0x0C, what SetupMaterial loads into the lighting VS's cb1[0]; the BGSM's
// UScale/VScale, UOffset/VOffset). Every lighting material, not only terrain.
void MaterialUvTransform(BSLightingShaderMaterialBase* mat, float off[2], float scl[2]) {
    const uintptr_t m = reinterpret_cast<uintptr_t>(mat);
    off[0] = off[1] = 0.0f;
    scl[0] = scl[1] = 1.0f;
    std::memcpy(off, reinterpret_cast<const void*>(m + 0x0C), sizeof(float) * 2);
    std::memcpy(scl, reinterpret_cast<const void*>(m + 0x1C), sizeof(float) * 2);
    for (int a = 0; a < 2; ++a) {
        if (!std::isfinite(off[a]) || std::fabs(off[a]) > 1.0e4f) off[a] = 0.0f;
        if (!std::isfinite(scl[a]) || std::fabs(scl[a]) < 1.0e-6f || std::fabs(scl[a]) > 1.0e4f)
            scl[a] = 1.0f;
    }
}

// Splits `src` (the quadrant, layer-0 textures and material state already
// set) into the per-layer draws. texHash[k] = { diffuse, normal, roughness }.
// roughConstant = the material's constant roughness for a layer without _s.
void BuildTerrainLayerDraws(const ExtractedMesh& src, const std::vector<float>& weights,
                            uint32_t layerCount,
                            const uint64_t (&texHash)[TerrainBake::kMaxLayers][3],
                            const float uvOff[2], const float uvScl[2],
                            float roughConstant, float minAlpha,
                            std::vector<TerrainLayerDraw>& out, TerrainLayerStats& st) {
    out.clear();
    const size_t nV = src.vertices.size();
    if (layerCount == 0 || layerCount > TerrainBake::kMaxLayers ||
        weights.size() != nV * TerrainBake::kMaxLayers) {
        return;
    }
    // The template: everything but the geometry and the layer textures.
    ExtractedMesh proto;
    {
        ExtractedMesh tmp = src;
        tmp.vertices.clear();
        tmp.indices.clear();
        // New vertices: the layer draws take the CreateMesh path.
        tmp.engineSource.reset();
        tmp.engineRemap.clear();
        proto = std::move(tmp);
    }
    // Engine uv per vertex.
    std::vector<std::array<float, 2>> uv(nV);
    for (size_t i = 0; i < nV; ++i) {
        for (int a = 0; a < 2; ++a) {
            uv[i][a] = src.vertices[i].texcoord[a] * uvScl[a] + uvOff[a];
            st.uvMin[a] = (std::min)(st.uvMin[a], uv[i][a]);
            st.uvMax[a] = (std::max)(st.uvMax[a], uv[i][a]);
        }
    }
    int slot[TerrainBake::kMaxLayers][2];  // out index per (layer, base/overlay), -1 = none
    for (auto& s : slot) { s[0] = -1; s[1] = -1; }
    auto group = [&](uint32_t layer, bool overlay) -> ExtractedMesh& {
        int& idx = slot[layer][overlay ? 1 : 0];
        if (idx < 0) {
            idx = (int)out.size();
            out.emplace_back();
            TerrainLayerDraw& d = out.back();
            d.layer = layer;
            d.overlay = overlay;
            d.mesh = proto;
            ExtractedMesh& m = d.mesh;
            m.diffuseTextureHash   = texHash[layer][0];
            m.normalTextureHash    = texHash[layer][1];
            m.roughnessTextureHash = texHash[layer][2];
            if (m.roughnessTextureHash == 0) {
                m.roughnessConstantOverride = roughConstant;
                m.roughnessIsSpecGloss = false;
            }
            if (layer != 0) m.specMetalStrength = 0.0f;  // derived from layer 0's material
            if (overlay) {
                m.alphaBlendEnabled = true;
                m.srcColorBlendFactor = 6;   // VK_BLEND_FACTOR_SRC_ALPHA
                m.dstColorBlendFactor = 7;   // VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA
                m.alphaTestEnabled = false;
                m.alphaTestType = 7;
                m.isDecal = true;
                m.vertexAlphaModulate = false;
                m.vertexAlphaOnly = true;
                m.ignoreOpacityMicromap = true;
                m.emissiveTextureHash = 0;
                m.emissiveIntensity = 0.0f;
            }
        }
        return out[(size_t)idx].mesh;
    };
    auto emit = [&](ExtractedMesh& m, const uint32_t v[3], const uint8_t alpha[3]) {
        for (int c = 0; c < 3; ++c) {
            remixapi_HardcodedVertex hv = src.vertices[v[c]];
            hv.texcoord[0] = uv[v[c]][0];
            hv.texcoord[1] = uv[v[c]][1];
            hv.color = (hv.color & 0x00FFFFFFu) | ((uint32_t)alpha[c] << 24);
            m.indices.push_back((uint32_t)m.vertices.size());
            m.vertices.push_back(hv);
        }
    };
    const uint8_t opaque[3] = { 255, 255, 255 };
    for (size_t t = 0; t + 2 < src.indices.size(); t += 3) {
        const uint32_t v[3] = { src.indices[t], src.indices[t + 1], src.indices[t + 2] };
        if (v[0] >= nV || v[1] >= nV || v[2] >= nV) continue;
        float s[TerrainBake::kMaxLayers] = {};
        for (uint32_t k = 0; k < layerCount; ++k) {
            for (int c = 0; c < 3; ++c) s[k] += weights[(size_t)v[c] * 4 + k];
        }
        uint32_t p = 0;
        for (uint32_t k = 1; k < layerCount; ++k) if (s[k] > s[p]) p = k;
        int q = -1;
        for (uint32_t k = 0; k < layerCount; ++k) {
            if (k == p || s[k] <= 0.0f) continue;
            if (q < 0 || s[k] > s[q]) q = (int)k;
        }
        uint32_t nonZero = 0;
        for (uint32_t k = 0; k < layerCount; ++k) nonZero += s[k] > 0.0f ? 1u : 0u;
        if (nonZero > 2) ++st.droppedThird;
        emit(group(p, false), v, opaque);
        ++st.baseTris[p];
        if (q < 0) continue;
        uint8_t a[3];
        float amax = 0.0f;
        for (int c = 0; c < 3; ++c) {
            const float wp = weights[(size_t)v[c] * 4 + p];
            const float wq = weights[(size_t)v[c] * 4 + (uint32_t)q];
            const float f = (wp + wq) > 1.0e-6f ? wq / (wp + wq) : 0.0f;
            amax = (std::max)(amax, f);
            a[c] = (uint8_t)(std::clamp(f, 0.0f, 1.0f) * 255.0f + 0.5f);
        }
        if (amax < minAlpha) { ++st.faintOverlays; continue; }
        emit(group((uint32_t)q, true), v, a);
        ++st.overlayTris[q];
    }
}

}  // namespace detail
}  // namespace Resolvers
