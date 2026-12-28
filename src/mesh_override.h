#pragma once

// [Foliage] MeshOverrides: replace alpha-tested grass/plant/shrub/tree cards
// with generated solid geometry (tools/foliage_mesher).
//
// Files live under Data\FO4Remix\MeshOverrides: index.txt (v3, one line per
// generated shape and per LOD band: model path|shape name|used verts|tris|
// fingerprint|source diffuse|override obj|override dds or -|band|mode), the .obj files
// (raw shape-local NIF units, Z up -- the same space as the card's own
// vertices, so the override goes through the card's transform path unchanged:
// instances, grass placements, [Output] scaling) and textures\*.dds
// (uncompressed RGBA8, full mip chain, alpha unused; shared between shapes).
//
// Matching -- anything unmatched or ambiguous keeps the card:
//   path: the owning reference's base form model path (TESObjectREFR at the
//         top fade node +0x110 -> base form +0xE0 -> its TESModel .nif
//         string) + the shape name inside that NIF + source counts.
//   fp:   order-independent geometry fingerprint of the live buffers (used
//         vertex count, index count, quantised AABB, UV bounds and sums;
//         extract.py fingerprint()) -- engine grass, shapes without a form.
//   seg:  precombine segments (BSMergeInstancedTriShape, compacted per
//         segment) by fingerprint against the per-LOD-band index rows.
// No shape-name fallback (names repeat across NIFs).
// Every kind also requires the card's diffuse to be the override's source
// diffuse.
// Hand-made rows (index.txt or any other *.txt in the folder), checked first:
//   loose-path: the stable mesh key (model path + shape name + shape index
//               or *; docs/modding-replacements.md), no counts / diffuse
//               check; any static shape of a listed model, opaque included.
//   loose-fp:   the census line's fingerprint alone (engine grass and
//               precombine segments, which have no model path).
// Each miss gets one census line naming the key that failed. The index is read once (first request); files are parsed on one
// background thread; nothing runs per frame except a counter for the
// periodic summary log. A matching drawable waits while its override loads.

#include "bs_extraction.h"
#include "remix/remix_c.h"
#include <cstdint>
#include <memory>
#include <vector>

namespace MeshOverride {
    struct Mesh {
        std::vector<remixapi_HardcodedVertex> vertices;
        std::vector<uint32_t> indices;
        std::shared_ptr<const ExtractedTexture> albedo;  // opaque mode: alpha-free albedo
        bool keepAlpha = false;  // alpha/keep mode: new geometry on the card's own material
        bool handMade = false;   // from a loose-path / loose-fp row
    };

    // The geometry fingerprint described above. usedOut receives the number of
    // vertices the triangles use.
    uint64_t Fingerprint(const std::vector<remixapi_HardcodedVertex>& vertices,
                         const std::vector<uint32_t>& indices, uint32_t* usedOut = nullptr);

    enum class Status { kReady, kPending, kNone };

    // Game thread. `geometry` is the BSTriShape (reference -> base form model
    // path walk; SEH-guarded; null for precombine segments). `diffuseName` is
    // the card's diffuse as the engine has it. `instances` feeds the census
    // counts. `segment`: a precombine (BSMergeInstancedTriShape) segment --
    // matched by fingerprint against the per-LOD-band rows; *dropSegment is
    // set when the match is a later band whose geometry the first band's
    // override already covers (skip submitting it). Every alpha-tested or
    // alpha-blended drawable without an override gets one census line.
    // Game thread. True when hand-made loose-path rows exist, so opaque
    // (not alpha-tested) static shapes must be offered to Request too. Reads
    // the index on first use.
    bool WantsNonAlphaShapes();

    Status Request(const void* geometry, const char* shapeName, const char* diffuseName,
                   const std::vector<remixapi_HardcodedVertex>& vertices,
                   const std::vector<uint32_t>& indices, bool alphaTest, bool alphaBlend,
                   uint32_t instances, bool segment, std::shared_ptr<const Mesh>& out,
                   bool* dropSegment = nullptr);

    // Swap the drawable's geometry (and, in opaque mode, its material state).
    void Apply(ExtractedMesh& mesh, const Mesh& ovr, TextureSupply& newTextures);

    // Once per rendered frame (cheap): summary every 600 frames, census top-20
    // by instance count every 1800.
    void OnFrame();

    // Statistics panel: the summary line's counters (since startup).
    struct Counters {
        uint64_t path = 0, fp = 0, seg = 0, segDropped = 0, miss = 0, pending = 0;
        uint32_t loaded = 0, failed = 0;
    };
    Counters GetCounters();
}
