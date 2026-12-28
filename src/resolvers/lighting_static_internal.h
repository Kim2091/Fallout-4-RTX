#pragma once

// Internal declarations shared by the static-lit resolver's translation
// units (lighting_static*.cpp). Not for use outside src/resolvers: the
// detail namespace is the old file-static surface of lighting_static.cpp.

#include "../bs_extraction.h"
#include "../semantic_capture.h"
#include "../draw_capture.h"
#include "../terrain_bake.h"
#include "f4se/NiObjects.h"
#include "f4se/BSGeometry.h"
#include "f4se/NiMaterials.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace Resolvers {
namespace detail {

// ---- lighting_static_readback.cpp: guarded peeks, D3D11 checks, slices ----
enum class SliceStatus { kReady, kPending, kFailed };

bool PeekQwordsGuarded(const void* src, uint64_t* dst, int count);
bool PeekBytesGuarded(const void* src, void* dst, size_t bytes);
bool HeapLikePtr(uint64_t q);
bool PtrInD3D11(uint64_t p);
int QiGuarded(void* obj, const GUID* iid, void** out);
ID3D11Buffer* SafeBufferFromIdentity(void* p);
SliceStatus ReadbackBufferSliceAsync(ID3D11Buffer* buf, const void* identity,
                                     uint32_t srcOff, uint32_t bytes,
                                     std::vector<uint8_t>& out);

// ---- lighting_static_instancing.cpp: merge-instanced records, chunk bake, grass ----
enum class BakeStatus { kOk, kPending, kFailed };

struct GrassDecodeStats {
    uint32_t entries = 0, entriesRead = 0, records = 0, bad = 0, rzFallback = 0;
    uint32_t stride = 0;
    uint32_t streamEntries = 0;  // the block's stream entry count, read before any bound
};
// Upper bound on a grass block's stream entries. Dense custom grass models
// can exceed 4096 entries in one block.
constexpr uint32_t kMaxGrassStreamEntries = 1u << 20;
enum class GrassRead { kOk, kPending, kNone, kFailed };

BakeStatus BuildMeshFromChunks(BSTriShape* tri,
                               const DrawCapture::ChunkDraw* chunks, int nChunks,
                               uint64_t hash,
                               const std::vector<std::array<float, 20>>& recs,
                               const std::vector<remixapi_HardcodedVertex>& srcVerts,
                               std::vector<remixapi_HardcodedVertex>& outVerts,
                               std::vector<uint32_t>& outIndices,
                               int& keptChunks);
void DecodeInstanceRecord(const float* f, bool rowVector, bool conjugate,
                          float m[12]);
void ComposeLeafInstance(const NiTransform& W, const float m[12], float out[12]);
bool ReadMergeInstanceRecords(BSTriShape* tri,
                              std::vector<std::array<float, 20>>& out,
                              void** outBufPtr, void** outSrvPtr,
                              bool* outPending);
uint64_t GrassStreamSignature(const void* tri);
GrassRead ReadGrassInstances(BSTriShape* tri, std::vector<std::array<float, 12>>& out,
                             GrassDecodeStats& st);

// Which of a grass shape's world placements go into its GPU-instance list
// ([Grass] MaxDistance, MaxInstancesPerShape, TrimCellSize). Under the cap
// the nearest placements are kept one by one; over it, whole world-space
// cells (see DrawableState::grassCells).
struct GrassPick {
    std::vector<uint32_t> kept;   // indices into the placements, ascending
    uint32_t outOfRange = 0;      // beyond MaxDistance
    uint32_t capped     = 0;      // in range but left out by the cap
    float    keptRadius = 0.0f;   // farthest kept placement from the player
    float    cellSize   = 0.0f;   // > 0: kept in whole cells of this size
    std::vector<std::pair<uint64_t, uint32_t>> cellHist;  // (cell key, count), by key
    std::vector<uint64_t> cells;  // kept cell keys, ascending
};
// world: composed placements (row-major 3x4, translation in [3], [7], [11]).
// prevCells / prevCellSize: the cells kept last time, for the hysteresis.
void PickGrassPlacements(const std::vector<std::array<float, 12>>& world, const float player[3],
                         const std::vector<uint64_t>& prevCells, float prevCellSize,
                         GrassPick& out);
// The cells to keep from a placement histogram (ascending keys).
void PickGrassCells(const std::vector<std::pair<uint64_t, uint32_t>>& hist, float cellSize,
                    const float player[3], const std::vector<uint64_t>& prevCells,
                    std::vector<uint64_t>& out);
// Stores a pick's bookkeeping in the drawable state.
void StoreGrassPick(SemanticCapture::DrawableState& state, GrassPick& pick, uint64_t sig,
                    const float player[3]);
// One composed placement in Remix's row-major 3x4 form.
void GrassPlacementToRemix(const std::array<float, 12>& c, float out[3][4]);

// ---- lighting_static_material.cpp: spec/metal, skin tier, head/winding diag ----
bool NameContainsCI(const char* hay, const char* needle);
bool IsEngineDefaultTexture(NiTexture* t);
NiTexture* MaterialSpecMap(BSLightingShaderMaterialBase* mat, bool isLodLand);
uint8_t SpecAwareRoughnessFloor(const BSLightingShaderMaterialBase* mat, float* outSmooth,
                                float* outLevel);
void ApplySpecMetal(ExtractedMesh& mesh, BSLightingShaderMaterialBase* mat,
                    bool isFaceGenPart, const char* shapeName, const char* matPath);
// The template the property's material file names (Layout::BSLightingShaderProperty::kRootName), or an empty string.
void MaterialTemplateOf(const NiProperty* prop, char* out, size_t cap);
bool IsFaceGenPart(const SemanticCapture::DrawableState& state);
uint8_t ClassifySkinTier(BSTriShape* tri, BSLightingShaderMaterialBase* mat,
                         uint64_t propFlags, bool isFaceGenPart, bool isSkinned,
                         const char** why);

// ---- lighting_static_terrain.cpp: terrain layer bake and per-layer draws ----
enum class TerrainStatus { kReady, kPending, kFallback };

struct TerrainOut {
    uint64_t albedo = 0, normal = 0, rough = 0;
    bool     roughIsSpecGloss = false;
    uint8_t  roughFloor = 0;
    uint32_t layerRes = 0;  // TerrainLayerResidency at bake time
    std::vector<std::array<float, 2>> uvs;  // per vertex, planar
};

struct TerrainLayerDraw {
    uint32_t layer = 0;
    bool     overlay = false;
    ExtractedMesh mesh;
};

struct TerrainLayerStats {
    uint32_t baseTris[TerrainBake::kMaxLayers] = {};
    uint32_t overlayTris[TerrainBake::kMaxLayers] = {};
    uint32_t faintOverlays = 0;   // second layer below LayerMinAlpha on all corners
    uint32_t droppedThird = 0;    // triangles with a third layer left out
    float    uvMin[2] = { 3.4e38f, 3.4e38f };
    float    uvMax[2] = { -3.4e38f, -3.4e38f };
};

TerrainStatus ResolveTerrainQuadrant(BSTriShape* tri, BSLightingShaderMaterialBase* mat,
                                     const ExtractedMesh& mesh,
                                     const std::vector<float>& weights,
                                     ID3D11Device* device, TextureSupply& newTextures,
                                     TerrainOut& out);
uint32_t TerrainLayerTextures(BSLightingShaderMaterialBase* mat,
                              NiTexture* lt[TerrainBake::kMaxLayers][3]);
void MaterialUvTransform(BSLightingShaderMaterialBase* mat, float off[2], float scl[2]);
void BuildTerrainLayerDraws(const ExtractedMesh& src, const std::vector<float>& weights,
                            uint32_t layerCount,
                            const uint64_t (&texHash)[TerrainBake::kMaxLayers][3],
                            const float uvOff[2], const float uvScl[2],
                            float roughConstant, float minAlpha,
                            std::vector<TerrainLayerDraw>& out, TerrainLayerStats& st);

}  // namespace detail

using namespace detail;

}  // namespace Resolvers
