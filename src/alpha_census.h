#pragma once

// [Diagnostics] AlphaCensus: measures how much alpha-tested geometry could be
// submitted opaque. Two candidate fixes are sized:
//   1. Alpha tests that can never fail: no texel of the diffuse (as the
//      runtime receives it) fails the material's test, so the material could
//      be opaque with no visual change.
//   2. Per-triangle split: alpha-tested triangles whose UV footprint covers
//      only passing texels could become opaque geometry, leaving the test on
//      the edge/hole triangles.
//
// Flow: the static-lit resolver snapshots each alpha-tested mesh (UVs,
// indices, vertex alpha) and registers its diffuse texture (Capture, then
// Commit once the instance count is known). Tick (hkPresent, the resolver's
// thread) issues one-mip staging readbacks a few at a time and maps them
// without waiting. Decode, the min/max-alpha reduction and the per-triangle
// tests run on a dedicated low-priority worker, which also writes the
// [AlphaCensus] log blocks. Off = one config check per resolve and per Tick.

#include <array>
#include <cstdint>
#include <string>
#include <vector>

struct ID3D11Device;
struct ExtractedMesh;

namespace AlphaCensus {

// One draw of a triangle range: weight = instances that draw it.
struct Range {
    uint32_t triStart = 0;
    uint32_t triCount = 0;
    uint32_t weight   = 1;
};

// Snapshot of one alpha-tested mesh, taken before any geometry override.
struct Sample {
    bool        valid    = false;
    uint64_t    drawHash = 0;
    uint64_t    texKey   = 0;
    uint8_t     ref      = 0;
    uint8_t     type     = 7;     // VkCompareOp
    bool        wrapU    = true;
    bool        wrapV    = true;
    std::vector<float>    uv;        // 2 per vertex
    std::vector<uint8_t>  vtxAlpha;  // per vertex; empty unless vertex alpha modulates
    std::vector<uint32_t> indices;
    std::string shape;
    std::string texName;
    uint64_t    matKey   = 0;     // material-catalogue row (NoteMaterial), 0 = none
};

// FO4-side description of one resolved drawable's material, for the
// material catalogue. Pointers are engine objects read under SEH inside
// NoteMaterial; any may be null.
struct MaterialInfo {
    const char* shaderClass   = "";       // "BSLightingShaderProperty", ...
    int         matType       = -1;       // BSLightingShaderMaterialBase::GetType(), -1 = none
    bool        landscape     = false;    // landscape material (this build reports type 0x13)
    void*       property      = nullptr;  // BSShaderProperty*: flags (+0x30), name = BGSM/BGEM path
    void*       geometry      = nullptr;  // BSGeometry*: the engine's NiAlphaProperty state
    void*       diffuse       = nullptr;  // NiTexture*
    void*       normal        = nullptr;  // NiTexture*
    const char* diffuseName   = nullptr;  // used when `diffuse` is null
    const char* shape         = nullptr;
    bool        faceGen       = false;
    bool        effectShader  = false;
    bool        particle      = false;
    bool        animatedAlpha = false;
    bool        water         = false;
    const char* variant       = nullptr;  // e.g. "terrain layer N", "effect emitter"
};

// Resolver: record one submitted drawable in the material catalogue: FO4
// flags from `info`, what goes to Remix from `sent` (the final mesh, read
// with the same rules RemixRenderer's material build uses). Returns the
// catalogue key (0 when the census is off or the drawable was counted).
uint64_t NoteMaterial(uint64_t drawHash, const MaterialInfo& info, const ExtractedMesh& sent,
                      const Range* ranges, size_t rangeCount);

// Resolver (game/hkPresent thread). Fills `out` when the census is on, the
// mesh is alpha-tested, and this drawable has not been counted yet. Registers
// the diffuse texture (`diffuse` is an NiTexture*) for readback. `lumAlpha`
// says the diffuse takes DiffuseAlphaFromLuminance.
void Capture(Sample& out, uint64_t drawHash, void* diffuse, const char* shapeName,
             const ExtractedMesh& mesh, bool lumAlpha);

// Resolver: hand the sample to the worker with its per-range instance counts.
// Ranges index triangles of the captured mesh; triangles outside every range
// are not counted. Marks the drawable counted.
void Commit(Sample&& s, const Range* ranges, size_t rangeCount);

// Once per hkPresent (SemanticCapture::Tick). Readback issue/poll, periodic
// and on-demand log requests, on/off transitions.
void Tick(ID3D11Device* device, uint64_t frame);

// Foliage wind census (the research notes): one TreeAnim
// (lighting material type 12) drawable. instancePos holds the game-world
// position of each placement (one for a plain shape, one per record of a
// precombined BSMergeInstancedTriShape). Logged as [TreeCensus] with the
// alpha block. Resolver thread; a no-op when the census is off.
struct TreeInfo {
    uint64_t    meshHash      = 0;
    uint32_t    vertices      = 0;
    uint32_t    triangles     = 0;
    bool        precombined   = false;  // BSMergeInstancedTriShape (mergeLeafKind 1)
    bool        skinned       = false;  // vertex desc has the skinned flag
    bool        treeNode      = false;  // a BSTreeNode among the first 8 ancestors
    bool        vertexColors  = false;  // property flag bit 37
    uint32_t    alphaBelow1   = 0;      // vertices whose colour alpha (wind weight) < 255
    float       alphaMean     = 1.0f;
    const char* shape         = nullptr;
    const char* chain         = nullptr;  // ancestor RTTI names, '|'-joined
    std::vector<std::array<float, 3>> instancePos;
};
void NoteTree(uint64_t drawHash, const TreeInfo& info);
// Every lighting drawable: histogram of material type with a sample shape,
// diffuse and property flags per type ([TreeCensus] types line).
void NoteLightingType(int type, uint64_t propFlags, const char* shape, const char* diffuse);

// Dev-menu "Log material census now" (any thread): the alpha block, the
// material summary block and the CSV
// (Documents\My Games\Fallout4\F4SE\FO4Remix_material_census.csv).
void RequestLog();

// World swap: drawable keys are pointer-derived, so the counted set restarts
// (the totals stay cumulative). Any thread; applied on the next Tick.
void OnWorldReset();

// Plugin unload: stop the worker.
void Shutdown();

// The decoder of the census, for others (picture_holes.cpp). `format` is a DXGI_FORMAT.
bool     KnownFormat(uint32_t format);
// Bytes of one row of texels, or of one row of 4 x 4 blocks.
uint32_t RowBytes(uint32_t format, uint32_t width);
// One byte of opacity for each texel, from rows without padding.
bool     AlphaPlane(uint32_t format, uint32_t w, uint32_t h, const std::vector<uint8_t>& bytes, std::vector<uint8_t>& out);

}  // namespace AlphaCensus
