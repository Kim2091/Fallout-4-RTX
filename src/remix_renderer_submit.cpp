// RemixRenderer, part 5 of 5: drawable submission (texture import, material
// and mesh creation on the Remix thread) and its game-thread queue. Moved
// verbatim from remix_renderer.cpp.
#include "remix_renderer_internal.h"

#include "game_files.h"
#include "heightmaps.h"
#include "material_layers.h"  // [Materials] MaterialTable
#include "plate_order.h"      // [Materials] SeparatePlates
#include "projected_decals.h"
#include "resolvers/wave_field.h"  // [Water] CalmWaves

namespace RemixRenderer {
namespace detail {

// Remix thread only, from DrainSceneOps. Walks g_textureHandles +
// g_materialCache (creating cache entries as needed) and stores the resulting
// mesh handle + material refcount in g_drawables. Idempotent on `hash`.
//
// This was RemixRenderer::SubmitDrawable, called on the GAME thread. Every
// api->Create* below now runs on the thread that owns the Remix API.
//
// InPlaceTextureUpgrade: re-point a live imported handle at a new D3D11
// texture (same hash, same runtime table slot; materials unchanged). Caller
// holds g_renderStateMutex, so a parked destroy of the handle is ordered
// against it. Remix thread only.
void ReplaceImportedTextureLocked(uint64_t hash, TextureRef& ref,
                                         const ExtractedTexture& tex) {
    if (!tex.gpuTexture || tex.sourceIdentity == 0 || ref.sourceIdentity == tex.sourceIdentity) {
        return;
    }
    remixapi_ErrorCode result = REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
    const int guard = RemixCallGuarded("ReplaceD3D11Texture", [&] {
        result = RemixAPI::ReplaceD3D11Texture(tex.gpuTexture.get(), ref.handle, tex.importEncoding);
    });
    const bool ok = guard == 0 && result == REMIXAPI_ERROR_CODE_SUCCESS;
    if (ok) {
        ref.sourceIdentity = tex.sourceIdentity;
    } else {
        _MESSAGE("FO4RemixPlugin: [TexUpgrade] in-place replace failed hash=0x%llX guard=%d result=%d",
                 (unsigned long long)hash, guard, (int)result);
    }
    BsExtraction::NoteInPlaceTextureResult(ok, false, !ok);
}

}  // namespace detail
}  // namespace RemixRenderer

void RemixRenderer::QueueTextureReplace(std::shared_ptr<const ExtractedTexture> tex) {
    if (!tex) return;
    SceneOp op;
    op.kind = SceneOp::Kind::ReplaceTexture;
    op.hash = tex->hash;
    op.textures.push_back(std::move(tex));
    std::lock_guard<std::mutex> lock(g_sceneOpMutex);
    g_sceneOps.push_back(std::move(op));
}

RemixRenderer::LiveReplaceResult RemixRenderer::ReplaceLiveTexture(uint64_t hash, void* token,
                                                                   uint32_t encoding) {
    if (!token) return LiveReplaceResult::kRefused;
    std::lock_guard<PerfLog::TimedMutex> lock(g_renderStateMutex);
    auto live = g_textureHandles.find(hash);
    if (live == g_textureHandles.end()) return LiveReplaceResult::kNoHandle;
    remixapi_ErrorCode result = REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
    const int guard = RemixCallGuarded("ReplaceD3D11Texture", [&] {
        result = RemixAPI::ReplaceD3D11Texture(token, live->second.handle, encoding);
    });
    return guard == 0 && result == REMIXAPI_ERROR_CODE_SUCCESS ? LiveReplaceResult::kReplaced
                                                               : LiveReplaceResult::kRefused;
}

namespace RemixRenderer {
namespace detail {

// v-next mesh path ([Performance] VNextMeshes,
// the research notes). Creates the mesh from the engine's
// own vertex records and 16-bit indices: CreateBufferFromData for the vertex
// range the indices use and for the indices, CreateMeshFromBuffers with the
// engine layout, then both buffers are released (the mesh keeps its own
// copies). The runtime decodes on the GPU what ParseSnapshotGeometry decodes
// on the CPU, so the mesh renders as the CreateMesh one does, under the same
// hash. The indices are mesh.indices as they are now (winding already flipped
// by the parse, culls and segment cuts applied), mapped to engine vertices
// through engineRemap, so the default clockwise front face matches CreateMesh.
//
// pNext is chained on the mesh description (remixapi_AssetKeyEXT or null).
// Returns false when the mesh does not qualify or a call fails; the caller
// then takes the CreateMesh path. Remix thread only.
static bool TryCreateMeshFromEngineBuffers(remixapi_Interface* api, const ExtractedMesh& mesh,
                                           uint64_t vertexHash, uint64_t meshHash,
                                           remixapi_MaterialHandle material,
                                           const float boundMin[3], const float boundMax[3],
                                           void* pNext,
                                           remixapi_MeshHandle* outHandle, uint64_t* outBytes) {
    const EngineVertexSource* src = mesh.engineSource.get();
    if (!src || !RemixAPI::UseVNextMeshes()) return false;
    if (mesh.hasSkinning || mesh.isParticleSystem || mesh.gameMovesVertices) return false;
    // Changed after the parse (colors, UVs, merge bake, overrides, ...).
    if (vertexHash != mesh.engineVertexHash) return false;
    const std::vector<uint32_t>& remap = mesh.engineRemap;
    if (remap.empty() ? mesh.vertices.size() != src->vertexCount
                      : remap.size() != mesh.vertices.size()) {
        return false;
    }
    const std::vector<uint32_t>& meshIndices = mesh.indices;
    if (meshIndices.empty() || meshIndices.size() % 3 != 0) return false;

    // The engine vertex range the indices use.
    uint32_t lo = UINT32_MAX, hi = 0;
    for (const uint32_t ix : meshIndices) {
        if (ix >= mesh.vertices.size()) return false;
        const uint32_t v = remap.empty() ? ix : remap[ix];
        if (v >= src->vertexCount) return false;
        lo = (std::min)(lo, v);
        hi = (std::max)(hi, v);
    }
    const uint32_t vertexCount = hi - lo + 1;
    const bool narrow = vertexCount <= 65536u;

    static std::vector<uint16_t> s_indices16;  // Remix thread only
    static std::vector<uint32_t> s_indices32;
    const void* indexData = nullptr;
    uint64_t indexBytes = 0;
    if (narrow) {
        s_indices16.resize(meshIndices.size());
        for (size_t i = 0; i < meshIndices.size(); ++i) {
            const uint32_t ix = meshIndices[i];
            s_indices16[i] = (uint16_t)((remap.empty() ? ix : remap[ix]) - lo);
        }
        indexData = s_indices16.data();
        indexBytes = s_indices16.size() * sizeof(uint16_t);
    } else {
        s_indices32.resize(meshIndices.size());
        for (size_t i = 0; i < meshIndices.size(); ++i) {
            const uint32_t ix = meshIndices[i];
            s_indices32[i] = (remap.empty() ? ix : remap[ix]) - lo;
        }
        indexData = s_indices32.data();
        indexBytes = s_indices32.size() * sizeof(uint32_t);
    }
    const uint8_t* vertexData = src->bytes.data() + (size_t)lo * src->stride;
    const uint64_t vertexBytes = (uint64_t)vertexCount * src->stride;

    // Ids only need to be unique among live buffers; both are released below.
    static uint64_t s_nextBufferId = 0;  // Remix thread only
    const remixapi_BufferId vbId = 0xF04B000000000000ULL | ((++s_nextBufferId) & 0x0000FFFFFFFFFFFFULL);
    const remixapi_BufferId ibId = 0xF04B000000000000ULL | ((++s_nextBufferId) & 0x0000FFFFFFFFFFFFULL);

    remixapi_VertexStream stream = {};
    stream.range.buffer = vbId;
    stream.stride = src->stride;

    remixapi_VertexAttribute attributes[4] = {};
    uint32_t attributeCount = 0;
    {
        remixapi_VertexAttribute& a = attributes[attributeCount++];
        a.semantic = REMIXAPI_VERTEX_SEMANTIC_POSITION;
        a.offset = 0;
        a.format = src->positionFormat;
    }
    {
        // UnpackByte: b / 255 * 2 - 1.
        remixapi_VertexAttribute& a = attributes[attributeCount++];
        a.semantic = REMIXAPI_VERTEX_SEMANTIC_NORMAL;
        a.offset = src->normalOffset;
        a.format = RemixAPI::VkValue::kR8G8B8A8Unorm;
        for (int c = 0; c < 4; ++c) { a.scale[c] = 2.0f; a.bias[c] = -1.0f; }
    }
    {
        remixapi_VertexAttribute& a = attributes[attributeCount++];
        a.semantic = REMIXAPI_VERTEX_SEMANTIC_TEXCOORD0;
        a.offset = src->uvOffset;
        a.format = RemixAPI::VkValue::kR16G16Sfloat;
    }
    if (src->colorOffset >= 0) {
        // The engine stores R, G, B, A bytes, which R8G8B8A8_UNORM reads as
        // they are. Without a color stream the runtime uses white, as the
        // parser does.
        remixapi_VertexAttribute& a = attributes[attributeCount++];
        a.semantic = REMIXAPI_VERTEX_SEMANTIC_COLOR0;
        a.offset = (uint32_t)src->colorOffset;
        a.format = RemixAPI::VkValue::kR8G8B8A8Unorm;
    }

    remixapi_SubmeshDesc submesh = {};
    submesh.firstIndex = 0;
    submesh.indexCount = (uint32_t)meshIndices.size();
    submesh.baseVertex = 0;
    submesh.firstVertex = 0;
    submesh.vertexCount = vertexCount;
    submesh.material = reinterpret_cast<uint64_t>(material);
    submesh.boundsMin = { boundMin[0], boundMin[1], boundMin[2] };
    submesh.boundsMax = { boundMax[0], boundMax[1], boundMax[2] };

    remixapi_MeshDescInfo desc = {};
    desc.sType = REMIXAPI_STRUCT_TYPE_MESH_DESC_INFO;
    desc.pNext = pNext;
    desc.hash = meshHash;
    desc.streams_values = &stream;
    desc.streams_count = 1;
    desc.attributes_values = attributes;
    desc.attributes_count = attributeCount;
    desc.indices.range.buffer = ibId;
    desc.indices.indexType = narrow ? RemixAPI::VkValue::kIndexUint16 : RemixAPI::VkValue::kIndexUint32;
    desc.indices.topology = RemixAPI::VkValue::kTriangleList;
    desc.submeshes_values = &submesh;
    desc.submeshes_count = 1;

    remixapi_ErrorCode vbStatus = REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
    remixapi_ErrorCode ibStatus = REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
    remixapi_ErrorCode meshStatus = REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
    remixapi_MeshHandle handle = nullptr;
    const int guard = RemixCallGuarded("CreateMeshFromBuffers(submit)", [&] {
        vbStatus = api->CreateBufferFromData(vertexData, vertexBytes, vbId, REMIXAPI_BUFFER_FLAG_IMMUTABLE);
        if (vbStatus != REMIXAPI_ERROR_CODE_SUCCESS) return;
        ibStatus = api->CreateBufferFromData(indexData, indexBytes, ibId, REMIXAPI_BUFFER_FLAG_IMMUTABLE);
        if (ibStatus == REMIXAPI_ERROR_CODE_SUCCESS) {
            meshStatus = api->CreateMeshFromBuffers(&desc, &handle);
            api->ReleaseBuffer(ibId);
        }
        api->ReleaseBuffer(vbId);
    });

    // A live hash is the same content and material: the runtime still holds
    // the mesh (e.g. parked for a destroy the caller cancels next), which is
    // what CreateMesh's ignored repeat gave.
    if (guard == 0 && meshStatus == REMIXAPI_ERROR_CODE_LIVE_OBJECT) {
        handle = reinterpret_cast<remixapi_MeshHandle>(meshHash);
        meshStatus = REMIXAPI_ERROR_CODE_SUCCESS;
    }
    if (guard != 0 || meshStatus != REMIXAPI_ERROR_CODE_SUCCESS || !handle) {
        static std::atomic<int> s_failLogs{0};
        if (s_failLogs.fetch_add(1, std::memory_order_relaxed) < 16) {
            _MESSAGE("FO4RemixPlugin: [VNext] CreateMeshFromBuffers failed hash=0x%llX (guard %d, vb %d, "
                     "ib %d, mesh %d; %u vertices, stride %u, %zu indices) -- CreateMesh path",
                     (unsigned long long)meshHash, guard, (int)vbStatus, (int)ibStatus, (int)meshStatus,
                     vertexCount, src->stride, meshIndices.size());
        }
        return false;
    }
    *outHandle = handle;
    *outBytes = vertexBytes + indexBytes;
    return true;
}

// [Performance] VNextTextures: the palette LUT a mapped albedo's lookup reads,
// created once under its hash before the first material that names it. The
// LUT keeps its gamma (an sRGB LUT is filtered in linear space, as the
// engine's sampler does). Remix thread, under g_renderStateMutex.
static bool EnsurePaletteTexture(remixapi_Interface* api, const AlbedoMapping& map)
{
    if (g_paletteTextures.count(map.paletteHash)) return true;
    const ExtractedTexture* lut = map.paletteTexture.get();
    const remixapi_Format format = lut ? DxgiToRemixFormat(lut->dxgiFormat) : (remixapi_Format)0;
    if (!lut || lut->pixels.empty() || format == (remixapi_Format)0) return false;
    remixapi_TextureInfo info = {};
    info.sType     = REMIXAPI_STRUCT_TYPE_TEXTURE_INFO;
    info.hash      = map.paletteHash;
    info.width     = lut->width;
    info.height    = lut->height;
    info.depth     = 1;
    info.mipLevels = 1;
    info.format    = format;
    info.data      = lut->pixels.data();
    info.dataSize  = lut->pixels.size();
    remixapi_TextureHandle handle = nullptr;
    remixapi_ErrorCode status = REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
    const int guard = RemixCallGuarded("CreateTexture(palette)", [&] {
        status = api->CreateTexture(&info, &handle);
    });
    if (guard != 0 || status != REMIXAPI_ERROR_CODE_SUCCESS || !handle) {
        _MESSAGE("FO4RemixPlugin: [VNext] palette LUT 0x%llX upload failed (guard %d, error %d)",
                 (unsigned long long)map.paletteHash, guard, (int)status);
        return false;
    }
    CancelParkedHandle(g_pendingDestroys.textures, handle);
    g_paletteTextures[map.paletteHash] = handle;
    return true;
}

bool EnsureGoboTexture(remixapi_Interface* api, uint64_t hash, const std::string& path)
{
    const auto found = g_goboTextures.find(hash);
    if (found != g_goboTextures.end()) return found->second != nullptr;
    g_goboTextures[hash] = nullptr;

    static std::atomic<int> s_logs{0};
    const bool log = s_logs.fetch_add(1, std::memory_order_relaxed) < 64;
    const std::string rel = GameFiles::NormalizePath(path.c_str(), "textures\\");
    GameFiles::Texture tex;
    std::string from, why;
    if (rel.empty() || !GameFiles::ReadTexture(rel, tex, &from, &why) || tex.pixels.empty()) {
        if (log) _MESSAGE("FO4RemixPlugin: [Gobo] \"%s\" not read (%s)", path.c_str(), why.empty() ? "not found" : why.c_str());
        return false;
    }

    // Formats the runtime takes as they are go up as stored. A one-channel image goes up as gray RGBA8.
    remixapi_Format format = DxgiToRemixFormat(tex.format);
    std::vector<uint8_t> expanded;
    const std::vector<uint8_t>* pixels = &tex.pixels;
    if (format == (remixapi_Format)0 && HeightMaps::ExpandOneChannelToRgba8(tex, expanded)) {
        format = REMIXAPI_FORMAT_R8G8B8A8_UNORM;
        pixels = &expanded;
    }
    if (format == (remixapi_Format)0) {
        if (log) _MESSAGE("FO4RemixPlugin: [Gobo] \"%s\" skipped: DXGI format %u is not sent", path.c_str(), (unsigned)tex.format);
        return false;
    }

    remixapi_TextureInfo info = {};
    info.sType     = REMIXAPI_STRUCT_TYPE_TEXTURE_INFO;
    info.hash      = hash;
    info.width     = tex.width;
    info.height    = tex.height;
    info.depth     = 1;
    info.mipLevels = tex.mipLevels > 0 ? tex.mipLevels : 1;
    info.format    = format;
    info.data      = pixels->data();
    info.dataSize  = pixels->size();
    remixapi_TextureHandle handle = nullptr;
    remixapi_ErrorCode status = REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
    const int guard = RemixCallGuarded("CreateTexture(gobo)", [&] {
        status = api->CreateTexture(&info, &handle);
    });
    if (guard != 0 || status != REMIXAPI_ERROR_CODE_SUCCESS || !handle) {
        if (log) _MESSAGE("FO4RemixPlugin: [Gobo] \"%s\" upload failed (guard %d, error %d)", path.c_str(), guard, (int)status);
        return false;
    }
    CancelParkedHandle(g_pendingDestroys.textures, handle);
    g_goboTextures[hash] = handle;
    if (log) {
        _MESSAGE("FO4RemixPlugin: [Gobo] \"%s\" from %s: %ux%u, %u mips, DXGI format %u, hash 0x%llX", path.c_str(),
                 from.c_str(), tex.width, tex.height, info.mipLevels, (unsigned)tex.format, (unsigned long long)hash);
    }
    return true;
}

// [PluginTexture]: bytes of a mip chain in a DXGI format (4 bytes per texel
// for the uncompressed ones the plugin hands over), and as RGBA8.
static uint64_t TextureChainBytes(DXGI_FORMAT format, uint32_t width, uint32_t height, uint32_t mips,
                                  bool asRgba8) {
    uint32_t blockBytes = 0;
    if (!asRgba8) {
        switch (format) {
        case DXGI_FORMAT_BC1_TYPELESS: case DXGI_FORMAT_BC1_UNORM: case DXGI_FORMAT_BC1_UNORM_SRGB:
        case DXGI_FORMAT_BC4_TYPELESS: case DXGI_FORMAT_BC4_UNORM: case DXGI_FORMAT_BC4_SNORM:
            blockBytes = 8; break;
        case DXGI_FORMAT_BC2_TYPELESS: case DXGI_FORMAT_BC2_UNORM: case DXGI_FORMAT_BC2_UNORM_SRGB:
        case DXGI_FORMAT_BC3_TYPELESS: case DXGI_FORMAT_BC3_UNORM: case DXGI_FORMAT_BC3_UNORM_SRGB:
        case DXGI_FORMAT_BC5_TYPELESS: case DXGI_FORMAT_BC5_UNORM: case DXGI_FORMAT_BC5_SNORM:
        case DXGI_FORMAT_BC6H_TYPELESS: case DXGI_FORMAT_BC6H_UF16: case DXGI_FORMAT_BC6H_SF16:
        case DXGI_FORMAT_BC7_TYPELESS: case DXGI_FORMAT_BC7_UNORM: case DXGI_FORMAT_BC7_UNORM_SRGB:
            blockBytes = 16; break;
        default:
            break;
        }
    }
    uint64_t total = 0;
    for (uint32_t i = 0; i < (mips ? mips : 1u); ++i) {
        const uint64_t w = (std::max)(1u, width >> i), h = (std::max)(1u, height >> i);
        total += blockBytes ? ((w + 3) / 4) * ((h + 3) / 4) * blockBytes : w * h * 4;
    }
    return total;
}

RemixRenderer::SubmitStatus SubmitDrawableOnRemixThread(
        uint64_t hash,
        const ExtractedMesh& mesh,
        const TextureSupply& newTextures) {
    using SubmitStatus = RemixRenderer::SubmitStatus;

    std::lock_guard<PerfLog::TimedMutex> lock(g_renderStateMutex);

    // C++ exception fence: dxvk-remix API calls (CreateTexture/CreateMaterial/
    // CreateMesh) can throw under VRAM pressure or other failure modes. Letting
    // those bubble up corrupts dxvk-remix's internal Vulkan command queue and
    // freezes the render thread (observed: 3277 caught C++ exceptions /
    // 0xE06D7363 in last session). Catch here, log e.what() for the first
    // kCxxLogCap occurrences, and return kFailed cleanly. Any partial state
    // (texture refs bumped before the throw) leaks until LRU sweep collects;
    // accepted cost.
    try {
    // Idempotent on an identical re-submit. A re-submit that brings a texture
    // the live instance does not reference -- the live-RT / Pip-Boy feed
    // shadow re-resolve, whose texture hash carries a fresh generation -- is
    // an in-place replacement and falls through to the swap at the bottom.
    // (This used to return for ANY known hash, so the shadow refresh the
    // replacement code below exists for could never land.)
    // A material re-resolve (forceReplace) always replaces: its textures are
    // usually the ones the live instance holds, and the point of the
    // re-submit is the material built from the current settings.
    {
        auto existingIt = g_drawables.find(hash);
        if (existingIt != g_drawables.end() && !mesh.geometryChanged && !mesh.forceReplace) {
            const auto& live = existingIt->second.textureHashes;
            const auto known = [&](uint64_t h) { return h == 0 || live.count(h) != 0; };
            if (known(mesh.diffuseTextureHash) && known(mesh.normalTextureHash) &&
                known(mesh.roughnessTextureHash) && known(mesh.emissiveTextureHash) &&
                known(mesh.heightTextureHash) &&
                std::all_of(mesh.rowParts.begin(), mesh.rowParts.end(), [&](const ExtractedMesh::RowPart& part) {
                    return known(part.diffuseTextureHash) && known(part.roughnessTextureHash);
                })) {
                return SubmitStatus::kQueued;
            }
        }
    }

    // No diffuse means no lit material — caller (resolver) is supposed to gate
    // on this and retry next frame. Defensive guard.
    if (mesh.diffuseTextureHash == 0) {
        return SubmitStatus::kFailed;
    }

    // Defensive: dxvk-remix CreateMesh / CreateTexture can throw on degenerate
    // inputs (empty vertex buffer, empty pixel data). Bail early -- saves an
    // api->CreateX call that would just throw and corrupt dxvk-remix internal
    // state. The trace step here lets the SEH catch (if a later call still
    // throws on this drawable for an unrelated reason) report which gate fired.
    if (mesh.vertices.empty()) {
        Resolvers::Trace::SetStep(Resolvers::Trace::kSubmit_GateInputEmpty);
        return SubmitStatus::kFailed;
    }

    remixapi_Interface* api = RemixAPI::GetInterface();
    if (!api) return SubmitStatus::kFailed;

    DrawableInstance inst;
    inst.selfHash = hash;

    // ---- Texture upload + cache ----
    // Per-texture upload + cache loop: refCount++ on hit, insert at refCount=1 on miss.
    // Entries are shared_ptr views of the extraction cache's chains (see
    // TextureSupply); the only remaining pixel copy is CreateTexture's own.
    for (const auto& texPtr : newTextures) {
        const ExtractedTexture& tex = *texPtr;
        // Dupe guard: the extraction cache re-supplies pixels whenever the
        // Remix-side handle is missing, so a drawable that references the
        // same texture in two slots (diffuse reused as glow map) can list
        // the hash twice in one submit. Processing it twice would bump the
        // refcount twice against a single textureHashes entry -- a refcount
        // the drawable's release could never return.
        if (inst.textureHashes.count(tex.hash)) {
            continue;
        }
        auto existing = g_textureHandles.find(tex.hash);
        if (existing != g_textureHandles.end()) {
            // Already cached by another cell or drawable; bump refcount.
            // An engine-keyed import supplied from a different resource than
            // the handle holds (two supplies raced before the first landed):
            // the newer one wins, in place.
            ReplaceImportedTextureLocked(tex.hash, existing->second, tex);
            existing->second.refCount++;
            inst.textureHashes.insert(tex.hash);
            continue;
        }

        // Defensive: skip degenerate textures (empty pixel data / 0 dims). dxvk-remix
        // CreateTexture has been observed to throw on these. Skipping here is safer
        // than the throw-and-corrupt-internal-state path. Refcounts NOT bumped and
        // g_textureHandles NOT inserted -- material lookup will just hit the
        // hash-path-as-string fallback for this slot.
        if ((!tex.gpuTexture && tex.pixels.empty()) || tex.width == 0 || tex.height == 0) {
            continue;
        }

        if (tex.gpuTexture) {
            remixapi_TextureHandle handle = nullptr;
            remixapi_ErrorCode result = REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
            const int guard = RemixCallGuarded("ImportD3D11Texture", [&] {
                result = RemixAPI::ImportD3D11Texture(tex.gpuTexture.get(), tex.hash,
                                                      tex.importEncoding, &handle);
            });
            if (guard != 0 || result != REMIXAPI_ERROR_CODE_SUCCESS || !handle) {
                _MESSAGE("FO4RemixPlugin: [GpuImport] failed hash=0x%llX guard=%d result=%d",
                         (unsigned long long)tex.hash, guard, (int)result);
                continue;
            }
            CancelParkedHandle(g_pendingDestroys.textures, handle);
            g_textureHandles[tex.hash] = {handle, 1, Diagnostics::CurrentFrameIndex(),
                                          tex.sourceIdentity};
            TextureKeyAdd(tex.hash);
            inst.textureHashes.insert(tex.hash);
            PerfLog::AddTextureCreate(
                PerfLog::TexPath::Import,
                TextureChainBytes(tex.dxgiFormat, tex.width, tex.height, tex.mipLevels, false),
                TextureChainBytes(tex.dxgiFormat, tex.width, tex.height, tex.mipLevels, true), false);
            static uint64_t importedCount = 0;
            if (++importedCount <= 16 || importedCount % 100 == 0) {
                _MESSAGE("FO4RemixPlugin: [GpuImport] retained image #%llu hash=0x%llX %ux%u mips=%u (no pixel upload)",
                         (unsigned long long)importedCount, (unsigned long long)tex.hash,
                         tex.width, tex.height, tex.mipLevels);
            }
            continue;
        }

        // [Performance] VNextTextures: an albedo the runtime makes from the
        // blocks (AlbedoMapping). Its palette goes up first, and the blocks go
        // up under their own hash. The material's mapping makes the albedo
        // under tex.hash, which the handle is kept under.
        const AlbedoMapping* albedoMap = tex.albedoMapping.get();
        if (albedoMap && albedoMap->paletteHash && !EnsurePaletteTexture(api, *albedoMap)) {
            // The next extraction bakes it on the CPU instead.
            BsExtraction::NoteVNextTextureFailed(tex.hash);
            continue;
        }

        // [Performance] VNextTextures: blocks kept as the engine stores them
        // go through remixapi_TextureInfoHostImportEXT, with a VkFormat that
        // remixapi_Format has no value for and/or the encoding the runtime
        // decodes (smoothness, tangent-space normal). The runtime reads the
        // format from vkFormat, so `format` only has to be a valid value.
        const bool hostImportChain = tex.vkFormat != 0 || tex.importEncoding != 0;
        remixapi_Format remixFmt = DxgiToRemixFormat(tex.dxgiFormat);
        if (remixFmt == (remixapi_Format)0 && tex.vkFormat != 0) {
            remixFmt = REMIXAPI_FORMAT_BC1_RGB_UNORM;
        }
        if (remixFmt == (remixapi_Format)0) {
            // Unsupported format; skip — material will reference hash path anyway.
            continue;
        }

        // Force ONLY the albedo/diffuse map to UNORM. Albedo is the single texture the path tracer runs its
        // software gamma correction (gammaToLinear / pow 2.2) over, so if it is ALSO sRGB-decoded by the
        // sampler it double-linearizes -> the washed-out-albedo bug. Submitting it UNORM leaves the shader's
        // pow(2.2) as the only linearization.
        //
        // Everything else stays NATIVE and must NOT be touched:
        //  - Normal maps are already linear (the game only promotes COLOR textures to sRGB, so normals keep
        //    UNORM; octahedral-encoded normals are emitted R8G8B8A8_UNORM) and encode direction data.
        //  - Roughness/smoothness reads correctly through its native format; forcing it linear roughly doubles
        //    mid roughness (byte 128: sRGB 0.22 -> UNORM 0.50) and over-roughens everything (matte/flat/noisy,
        //    rust reduced to plain brown).
        //  - Emissive stays sRGB and is handled by the runtime's per-material sRGB gamma-skip
        //    (rtx.linearizeSrgbTextures), so it is single-linearized without being converted here.
        const bool albedoUse = tex.hash == mesh.diffuseTextureHash ||
            std::any_of(mesh.rowParts.begin(), mesh.rowParts.end(), [&](const ExtractedMesh::RowPart& part) {
                return tex.hash == part.diffuseTextureHash;
            });
        if (albedoUse) {
            remixFmt = ToUnormRemixFormat(remixFmt);
        }

        remixapi_TextureInfoHostImportEXT hostImport = {};
        hostImport.sType    = REMIXAPI_STRUCT_TYPE_TEXTURE_INFO_HOST_IMPORT_EXT;
        hostImport.encoding = tex.importEncoding;
        hostImport.vkFormat = albedoUse ? BsExtraction::UnormTextureVkFormat(tex.vkFormat) : tex.vkFormat;

        remixapi_TextureInfo texInfo = {};
        texInfo.sType     = REMIXAPI_STRUCT_TYPE_TEXTURE_INFO;
        texInfo.pNext     = hostImportChain ? &hostImport : nullptr;
        texInfo.hash      = albedoMap ? albedoMap->sourceHash : tex.hash;
        texInfo.width     = tex.width;
        texInfo.height    = tex.height;
        texInfo.depth     = 1;
        texInfo.mipLevels = tex.mipLevels > 0 ? tex.mipLevels : 1;
        texInfo.format    = remixFmt;
        texInfo.data      = tex.pixels.data();
        texInfo.dataSize  = tex.pixels.size();

        // RemixCallGuarded is LOAD-BEARING on every create in this function,
        // not just log hygiene: SubmitDrawable holds g_renderStateMutex, and
        // an AV inside the runtime that escapes to the resolver's outer SEH
        // frame skips this scope's lock_guard destructor (/EHsc runs no
        // destructors on hardware-exception unwinds) -- the mutex is then
        // stranded owned-by-game-thread, every later lock throws
        // system_error("resource deadlock would occur"), and the Remix
        // thread blocks forever (the 2026-07-11 wedge; same signature as
        // 07-10's "9000 exception storm"). Catching AT the call means no
        // unwind ever crosses the lock scope; the create becomes a normal
        // failure. dxvk-remix logged nothing at the observed CreateMesh AV,
        // so [RemixGuard] site lines are also the only breadcrumb for
        // root-causing the underlying runtime fault.
        remixapi_TextureHandle texHandle = nullptr;
        Resolvers::Trace::SetStep(Resolvers::Trace::kSubmit_BeforeTextureCreate);
        remixapi_ErrorCode status = REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
        const int texGuard = RemixCallGuarded("CreateTexture(submit)", [&] {
            status = api->CreateTexture(&texInfo, &texHandle);
        });
        Resolvers::Trace::SetStep(Resolvers::Trace::kSubmit_AfterTextureCreate);
        if (texGuard != 0 || status != REMIXAPI_ERROR_CODE_SUCCESS || !texHandle) {
            _MESSAGE("FO4RemixPlugin: [SubmitDrawable] Failed to upload texture 0x%llX "
                     "(guard %d, error %d%s)",
                     (unsigned long long)tex.hash, texGuard, (int)status,
                     tex.vnextAsIs ? ", kept as stored" : "");
            // The next extraction decodes it on the CPU instead.
            if (tex.vnextAsIs) BsExtraction::NoteVNextTextureFailed(tex.hash);
            continue;
        }

        // Hash-valued handle: if this same texture was released but its
        // deferred destroy hasn't drained yet, that parked destroy would
        // unregister the handle we just (re-)created -- pull it back out.
        CancelParkedHandle(g_pendingDestroys.textures, texHandle);
        g_textureHandles[tex.hash] = { texHandle, 1, Diagnostics::CurrentFrameIndex(), 0, tex.albedoMapping };
        TextureKeyAdd(tex.hash);
        inst.textureHashes.insert(tex.hash);
        g_uploadBytesTick.fetch_add(tex.pixels.size(), std::memory_order_relaxed);
        const uint64_t rgba8Bytes = TextureChainBytes(tex.dxgiFormat, tex.width, tex.height, tex.mipLevels, true);
        if (albedoMap) {
            // The blocks, and the RGBA8 albedo the runtime makes from them
            // (made once per hash, when the first material names it). No VRAM
            // is saved: the copy is the CPU bake's size, and the blocks stay.
            PerfLog::AddTextureCreate(PerfLog::TexPath::AsIs, tex.pixels.size(), rgba8Bytes, false);
            PerfLog::AddTextureCreate(PerfLog::TexPath::Mapped, rgba8Bytes, rgba8Bytes, false);
        } else {
            PerfLog::AddTextureCreate(tex.cpuDecoded ? PerfLog::TexPath::Cpu : PerfLog::TexPath::AsIs,
                                      tex.pixels.size(), rgba8Bytes, tex.vnextAsIs);
        }
    }

    // ---- Validate texture upload completeness ----
    // The resolver computed mesh.{diffuse,normal,roughness,emissive}TextureHash
    // from raw texture data, but the per-texture upload loop above can skip
    // textures (empty pixels, zero dims, unsupported format, CreateTexture
    // failure). If we still build a material referencing those skipped hashes,
    // dxvk-remix carries a dangling reference that hangs its overlay refresh
    // (alt-tab to the Remix window walks all materials and validates refs --
    // hundreds of dangling refs freeze the runtime). Bail if diffuse failed,
    // and zero out optional refs so the material is built without them.
    auto loaded = [&](uint64_t h) {
        return h == 0 || g_textureHandles.find(h) != g_textureHandles.end();
    };

    if (!loaded(mesh.diffuseTextureHash)) {
        // Diffuse missing: this drawable can't render lit. Drop refcounts on
        // any textures we bumped during the upload loop, but DON'T destroy
        // them here -- see DecrementTextureRefs comment for why.
        //
        // Capped log: this was the ONLY silent kFailed path, and it hid the
        // 2026-07-02 post-load poisoning (extraction cache hit returned a
        // hash with no pixels after the PreLoadGame release wave destroyed
        // the Remix-side handle -- thousands of drawables failing here with
        // zero log evidence).
        static std::atomic<int> s_diffuseMissLogs{0};
        const int n = s_diffuseMissLogs.fetch_add(1, std::memory_order_relaxed);
        if (n < 20 || (n % 500) == 0) {
            _MESSAGE("FO4RemixPlugin: [SubmitDrawable] #%d diffuse 0x%llX has no "
                     "Remix handle and no pixel data was supplied -- kFailed "
                     "(drawable hash=0x%llX)",
                     n, (unsigned long long)mesh.diffuseTextureHash,
                     (unsigned long long)hash);
        }
        DecrementTextureRefs(inst.textureHashes);
        return SubmitStatus::kFailed;
    }

    const uint64_t normalH    = loaded(mesh.normalTextureHash)    ? mesh.normalTextureHash    : 0;
    const uint64_t roughnessH = loaded(mesh.roughnessTextureHash) ? mesh.roughnessTextureHash : 0;
    const uint64_t emissiveH  = loaded(mesh.emissiveTextureHash)  ? mesh.emissiveTextureHash  : 0;
    // [Displacement] height map: opaque materials only.
    const uint64_t heightH    = (loaded(mesh.heightTextureHash) && !mesh.isWater) ? mesh.heightTextureHash : 0;
    // [Materials] PaletteRowsPerPart: the maps of the mesh's other parts.
    const bool hasParts = !mesh.rowParts.empty() && !mesh.isParticleSystem && !mesh.windTree &&
                          !mesh.falloffPerVertex && !mesh.fxLive && !mesh.gameMovesVertices &&
                          mesh.trianglePart.size() * 3 == mesh.indices.size();

    // ---- True texture refcounts (2026-07-02) ----
    // The upload loop above only tracks textures that arrived in newTextures
    // (fresh extraction or handle-recreate). Textures referenced via an
    // extraction-cache hit whose Remix handle already existed were invisible
    // to this drawable's refcount set -- only the FIRST submitter of a shared
    // texture held a reference and stamped lastDrawnFrame in OnFrame. Any
    // path that zeroed that lone refcount while later submitters still used
    // the texture (failed-submit backout followed by a successful hash-only
    // retry; sole holder released at TTL / reload) let ReleaseDrawable or the
    // LRU sweep destroy a texture still bound to visible materials: objects
    // rendered correctly and then turned black ~TextureLRUGraceFrames (~10s)
    // later. Reference every texture this drawable's material will actually
    // use, so refcounts mean what they say.
    const auto holdTexture = [&](uint64_t refH) {
        if (refH == 0 || inst.textureHashes.count(refH)) {
            return;
        }
        auto refIt = g_textureHandles.find(refH);
        if (refIt != g_textureHandles.end()) {
            refIt->second.refCount++;
            inst.textureHashes.insert(refH);
        }
    };
    for (uint64_t refH : { mesh.diffuseTextureHash, normalH, roughnessH, emissiveH, heightH }) holdTexture(refH);
    if (hasParts) {
        for (const ExtractedMesh::RowPart& part : mesh.rowParts) {
            holdTexture(part.diffuseTextureHash);
            holdTexture(part.roughnessTextureHash);
        }
    }

    // ---- Material cache ----
    // Hash the texture combination to get a stable per-material cache key.
    // On hit, bump refCount + lastDrawnFrame. On miss, create a new Remix
    // material handle and insert at refCount=1.

    // ---- [Skin] character subsurface scattering (2026-09-26) ----
    // the research notes. Remix's diffusion-profile SSS replaces the
    // diffuse lobe, so the albedo is bound as the transmittance texture (white
    // transmittance colour) -- the runtime's rtx.subsurface.transmittance-
    // FollowsAlbedo then decodes it like the albedo and applies the GPU skin
    // tint to it. Activation needs diffusionProfile = 1 AND maxSampleRadius
    // > 0. Radius scales are Remix SSS units (1 world unit = 1 cm, sceneScale
    // ignored); the [Skin] defaults are the calibrated cm values x 0.7 for
    // FO4's 1.4286 cm unit. Nothing here runs while [Skin] Enabled is off, so
    // material keys (and capture hashes) are unchanged then.
    const bool skinOn = g_config.skinEnabled && mesh.skinTier != kSkinTier_None && !mesh.isWater;
    float skinRadiusScale = 0.0f;
    if (skinOn) {
        switch (mesh.skinTier) {
            case kSkinTier_Skin:  skinRadiusScale = g_config.skinRadiusScale;      break;
            case kSkinTier_Flesh: skinRadiusScale = g_config.skinFleshRadiusScale; break;
            case kSkinTier_Eye:   skinRadiusScale = g_config.skinEyeRadiusScale;   break;
            default: break;
        }
        skinRadiusScale *= g_config.skinRadiusMultiplier;
        // [Output] UnitScale: the SSS radius is a world-space distance.
        skinRadiusScale *= OutputUnitScale();
    }
    const bool skinSss = skinOn && skinRadiusScale > 0.0f && g_config.skinMaxSampleRadius > 0.0f &&
                         mesh.skinTier != kSkinTier_Cornea;
    const bool skinCornea = skinOn && mesh.skinTier == kSkinTier_Cornea && g_config.skinCornea;
    // The wet highlight belongs to the cornea shell; a specular eyeball under
    // it reads as a doll eye, so the eyeball goes fully matte.
    const bool skinEyeMatte = skinOn && mesh.skinTier == kSkinTier_Eye && g_config.skinCornea;
    // [Foliage] LeafLight needs OpenPBR's thin-walled transmission (revision 6)
    // and the material's own albedo tint.
    const float leafLight = !skinSss && !mesh.isWater && RemixAPI::OpenPbrRevision() >= 6 &&
                            RemixAPI::SupportsMaterialAlbedoTint() ? mesh.leafTransmission : 0.0f;

    // Finds or makes the material for one diffuse and one roughness map; all else
    // comes from the mesh. Takes a reference on it. False when the create failed.
    // The body keeps its old indentation, to preserve diff and blame history.
    const auto acquireMaterial = [&](uint64_t diffuseH, uint64_t roughnessH, uint64_t& matHash,
                                     remixapi_MaterialHandle& matHandle) {
    // A GPU-imported roughness map still holds smoothness; the runtime
    // inverts it and floors it at the material's roughnessConstant.
    uint8_t smoothnessFloor = 0;
    // A raw spec/gloss _s map (SpecGlossNative): the material declares the
    // layout and carries the floor; see remixapi_MaterialInfoOpaqueSpecGlossEXT.
    const bool specGloss = roughnessH && mesh.roughnessIsSpecGloss;
    const bool smoothnessEncoded = specGloss ||
        (roughnessH && BsExtraction::GetImportedSmoothnessFloor(roughnessH, &smoothnessFloor));
    if (specGloss) {
        smoothnessFloor = mesh.roughnessMapFloor;
    }
    if (diffuseH != 0) {
        // Hash diffuse + normal + roughness + emissive hashes plus emissive
        // colour components and alpha flags into a single 64-bit cache key.
        uint64_t h = diffuseH;
        h ^= normalH    * 0x517CC1B727220A95ULL;
        h ^= roughnessH * 0x6C62272E07BB0142ULL;
        h ^= emissiveH  * 0x9E3779B97F4A7C15ULL;
        // [Displacement]: the height map and the depths live on the handle.
        // Folded only with a height map, so other keys are unchanged.
        if (heightH) {
            uint32_t din, dout;
            memcpy(&din, &g_config.displaceIn, 4);
            memcpy(&dout, &g_config.displaceOut, 4);
            h ^= heightH * 0xD6E8FEB86659FD95ULL;
            h ^= ((uint64_t)din << 32 | dout) * 0x8CB92BA72F3D8DD7ULL;
        }
        uint32_t ri, gi, bi, ii;
        memcpy(&ri, &mesh.emissiveColorR, 4);
        memcpy(&gi, &mesh.emissiveColorG, 4);
        memcpy(&bi, &mesh.emissiveColorB, 4);
        memcpy(&ii, &mesh.emissiveIntensity, 4);
        h ^= (uint64_t)ri * 0x85EBCA6BC2B2AE35ULL;
        h ^= (uint64_t)gi * 0xC2B2AE3D27D4EB4FULL;
        h ^= (uint64_t)bi * 0x165667B19E3779F9ULL;
        h ^= (uint64_t)ii * 0x27D4EB2F165667C5ULL;
        // [Emissive] Intensity is applied on the handle below; fold it (only
        // when non-default, so default-config keys are unchanged) so a
        // re-resolve after a live change gets a new material, not a cache hit.
        if (g_config.emissiveIntensity != 1.0f) {
            uint32_t gei;
            memcpy(&gei, &g_config.emissiveIntensity, 4);
            h ^= (uint64_t)(gei | 0x100000000ULL) * 0x2545F4914F6CDD1DULL;
        }
        bool useDrawCall = mesh.alphaTestEnabled || mesh.alphaBlendEnabled;
        h ^= (uint64_t)(useDrawCall ? 1 : 0) * 0x9FB21C651E98DF25ULL;
        // Animated alpha: the instance owns the alpha state (see below).
        if (mesh.animatedAlpha) h ^= 0xA17A0A1FA0000001ULL;
        // Fold the metal-conversion constants so metal and non-metal
        // variants sharing the same texture set never share a material
        // handle (metallic/roughnessConstant live on the handle).
        uint32_t mci, rci;
        memcpy(&mci, &mesh.metallicConstant, 4);
        memcpy(&rci, &mesh.roughnessConstantOverride, 4);
        h ^= (uint64_t)mci * 0xA24BAED4963EE407ULL;
        h ^= (uint64_t)rci * 0xE7037ED1A0B428DBULL;
        if (smoothnessEncoded) {
            h ^= (uint64_t)(0x100u | smoothnessFloor) * 0x94D049BB133111EBULL;
        }
        if (specGloss) {
            // Spec/gloss material + its metal parameters live on the handle.
            uint64_t sg = 0x5347u;  // 'SG'
            const float sgVals[] = { mesh.specMetalStrength, mesh.specMetalLow, mesh.specMetalHigh,
                                     mesh.specMetalAlbedoLumMax, mesh.specMetalTint[0],
                                     mesh.specMetalTint[1], mesh.specMetalTint[2] };
            for (float v : sgVals) {
                uint32_t bits;
                memcpy(&bits, &v, 4);
                sg = (sg ^ bits) * 0x100000001B3ULL;
            }
            h ^= sg * 0xD1B54A32D192ED03ULL;
            // Spec/gloss revision 2: folded only when active.
            if (mesh.specRoughActive) {
                uint64_t sr = 0x5352u;  // 'SR'
                const float srVals[] = { mesh.specRoughGloss, mesh.specRoughMax, mesh.specRoughSlope,
                                         mesh.specRoughExponent };
                for (float v : srVals) {
                    uint32_t bits;
                    memcpy(&bits, &v, 4);
                    sr = (sr ^ bits) * 0x100000001B3ULL;
                }
                h ^= sr * 0xA0761D6478BD642FULL;
            }
        }
        // Material-carried skin/hair tint ([Materials] GpuTint): the diffuse
        // hash is the shared UNTINTED texture, so the tint must split the
        // material. Folded only when set, so untinted keys are unchanged.
        if (mesh.dielectricF0[0] > 0.0f || mesh.dielectricF0[1] > 0.0f || mesh.dielectricF0[2] > 0.0f) {
            uint64_t f0h = 0x6466306D6174ULL;
            for (int c = 0; c < 3; ++c) {
                uint32_t bits;
                memcpy(&bits, &mesh.dielectricF0[c], 4);
                f0h = (f0h ^ bits) * 0x100000001B3ULL;
            }
            if (mesh.dielectricDirectOnly && g_config.dielectricSpecularDirectOnly) f0h ^= 0x444F4E4C59ULL;
            h ^= f0h * 0xC2B2AE3D27D4EB4FULL;
        }
        // [Materials] SpecularOcclusion: folded only when set, so other keys stay.
        if (mesh.specularOcclusion < 1.0f) {
            uint32_t bits;
            memcpy(&bits, &mesh.specularOcclusion, 4);
            h ^= ((uint64_t)bits | 0x534F00000000ULL) * 0x87C37B91114253D5ULL;
        }
        // [Foliage] LeafLight: folded only when set, so other keys stay.
        if (leafLight > 0.0f) {
            uint32_t bits;
            memcpy(&bits, &leafLight, 4);
            h ^= ((uint64_t)bits | 0x4C45414600000000ULL) * 0x9FB21C651E98DF25ULL;  // 'LEAF'
        }
        if ((mesh.albedoTintRGB != 0xFFFFFFu || mesh.albedoTintGain != 1.0f) && !mesh.isWater) {
            h ^= ((uint64_t)mesh.albedoTintRGB | 0x7400000000ULL) * 0x9E6C63D0676A9A99ULL;
            if (mesh.albedoTintGain != 1.0f) {
                uint32_t gainBits;
                memcpy(&gainBits, &mesh.albedoTintGain, 4);
                h ^= ((uint64_t)gainBits | 0x7500000000ULL) * 0x9E6C63D0676A9A99ULL;
            }
        }
        // Fold blend factors so different blend modes get different material
        // handles. (Different opaqueExt.useDrawCallAlphaState values are
        // already covered by the useDrawCall fold above; this fold splits
        // distinct blend modes within the alpha-blend-enabled population
        // so all drawables in a bucket share the same blend state -- which
        // OnFrame relies on when populating InstanceInfoBlendEXT from
        // bucket.members[0].)
        h ^= (uint64_t)mesh.srcColorBlendFactor * 0xCC9E2D51ULL;
        h ^= (uint64_t)mesh.dstColorBlendFactor * 0x1B873593ULL;
        // alphaTest fields are a material-level concern (they go on the
        // opaqueExt itself when useDrawCallAlphaState=0, or on the per-
        // instance blend ext when =1); fold them so test-on vs test-off
        // and distinct test thresholds never share materials.
        h ^= (uint64_t)(mesh.alphaTestEnabled ? 1 : 0) * 0xE6546B64ULL;
        h ^= (uint64_t)mesh.alphaTestType * 0x85EBCA77ULL;
        h ^= (uint64_t)mesh.alphaTestRef  * 0xC2B2AE3DULL;
        // Fold water tag + transmittance into the cache key so opaque and
        // translucent variants of the same texture set never share a Remix
        // material handle (the underlying pNext extension struct differs).
        h ^= (uint64_t)(mesh.isWater ? 1 : 0) * 0xD6E8FEB86659FD93ULL;
        // Glass: a translucent material with its own transmittance and IOR,
        // never the blended material of the same texture set. Folded only
        // when set, so other keys are unchanged.
        if (mesh.isGlass) {
            uint64_t gl = 0x474C415353000000ULL;  // 'GLASS'
            const float glVals[] = { mesh.glassTransmittance[0], mesh.glassTransmittance[1],
                                     mesh.glassTransmittance[2], mesh.glassIor };
            for (float v : glVals) {
                uint32_t bits;
                memcpy(&bits, &v, 4);
                gl = (gl ^ bits) * 0x100000001B3ULL;
            }
            if (mesh.glassDirt) gl = (gl ^ 0x4449525459ULL) * 0x100000001B3ULL;  // 'DIRTY'
            if (mesh.glassDirt && g_config.glassDirtLayer) gl = (gl ^ 0x4C41594552ULL) * 0x100000001B3ULL;  // 'LAYER'
            h ^= gl * 0xC6A4A7935BD1E995ULL;
        }
        // Fold the two-sided tag so single- and double-sided variants of the
        // same texture set never share a material handle -- OnFrame reads
        // doubleSided from bucket.members[0] and relies on bucket homogeneity
        // (buckets share mesh handles, which bake in the material).
        h ^= (uint64_t)(mesh.isTwoSided ? 1 : 0) * 0x9E3779B97F4A7C15ULL;
        // Decal vertex alpha rides on the per-instance blend ext, read from
        // bucket.members[0]: split the material so buckets stay homogeneous.
        // Folded only when set, so other keys are unchanged.
        if (mesh.vertexAlphaModulate) {
            h ^= 0xDEC0A1FA0000001ULL * 0xC2B2AE3D27D4EB4FULL;
        }
        // Decal tag (2026-09-28): OnFrame reads DECAL_STATIC from
        // bucket.members[0], and buckets are keyed by mesh handle = content +
        // this material key. isDecal was never folded; decal and non-decal
        // copies of the same geometry and texture set stayed apart only
        // because decals carried a higher roughness floor (0.3 vs 0.15).
        // SpecAwareRoughness raises both to the same material floor, the two
        // merged into one bucket, and the base surface was submitted as a
        // decal too -- nothing opaque left under the decal (see-through
        // holes). Folded only when set, so other keys are unchanged.
        if (g_config.decalMaterialKey && mesh.isDecal) {
            h ^= 0xDECA1DECA1000005ULL * 0xFF51AFD7ED558CCDULL;
        }
        if (mesh.vertexAlphaOnly) {
            h ^= 0x7E88A1FA0000002ULL * 0x9E3779B97F4A7C15ULL;
        }
        // OnFrame reads HAIR_CARDS from bucket.members[0]. Folded only when
        // set, so other keys are unchanged.
        if (mesh.isHairCard) {
            h ^= 0x4A1C4AD50000006ULL * 0xD6E8FEB86659FD93ULL;
        }
        if (mesh.ignoreOpacityMicromap) {
            h ^= 0x0A11E0FF0000003ULL * 0x94D049BB133111EBULL;
        }
        // Texture clamp (eTextureClampMode): folded only when an axis clamps,
        // so wrap-both keys are unchanged.
        if (!mesh.wrapU || !mesh.wrapV) {
            h ^= (0xC1A70000000004ULL | (mesh.wrapU ? 1u : 0u) | (mesh.wrapV ? 2u : 0u)) *
                 0xBF58476D1CE4E5B9ULL;
        }
        // [Skin]: folded only when active, so every other key is unchanged.
        if (skinSss || skinCornea || skinEyeMatte) {
            uint64_t sk = 0x534B494E00000000ULL | mesh.skinTier;  // 'SKIN'
            const float skVals[] = {
                skinSss ? skinRadiusScale : 0.0f,
                skinSss ? g_config.skinRadiusColor[0] : 0.0f,
                skinSss ? g_config.skinRadiusColor[1] : 0.0f,
                skinSss ? g_config.skinRadiusColor[2] : 0.0f,
                skinSss ? g_config.skinMaxSampleRadius : 0.0f,
                skinCornea ? g_config.skinCorneaThickness : 0.0f,
                skinCornea ? g_config.skinCorneaIor : 0.0f,
                skinEyeMatte ? 1.0f : 0.0f };
            for (float v : skVals) {
                uint32_t bits;
                memcpy(&bits, &v, 4);
                sk = (sk ^ bits) * 0x100000001B3ULL;
            }
            h ^= sk * 0x9E3779B185EBCA87ULL;
        }
        if (mesh.isWater) {
            uint32_t wri, wgi, wbi;
            memcpy(&wri, &mesh.waterTransmittanceR, 4);
            memcpy(&wgi, &mesh.waterTransmittanceG, 4);
            memcpy(&wbi, &mesh.waterTransmittanceB, 4);
            h ^= (uint64_t)wri * 0xBF58476D1CE4E5B9ULL;
            h ^= (uint64_t)wgi * 0x94D049BB133111EBULL;
            h ^= (uint64_t)wbi * 0xCBF29CE484222325ULL;
            uint32_t wdi;
            memcpy(&wdi, &mesh.waterMeasurementDistance, 4);
            h ^= (uint64_t)wdi * 0x2545F4914F6CDD1DULL;
            if (mesh.waterCalm) {
                uint32_t strength, speed;
                memcpy(&strength, &g_config.waterWaveStrength, 4);
                memcpy(&speed, &g_config.waterAnimationSpeed, 4);
                h ^= (((uint64_t)speed << 32 | strength) ^ 0x43414C4DULL) * 0x9E3779B97F4A7C15ULL;  // 'CALM'
            }
        }
        // [Effects] PaletteRowBands: a banded palette albedo is another material.
        if (mesh.paletteBands > 1) {
            h ^= (uint64_t)mesh.paletteBands * 0xD6E8FEB86659FD93ULL;
            uint32_t rsi, rei;
            memcpy(&rsi, &mesh.paletteRowStart, 4);
            memcpy(&rei, &mesh.paletteRowEnd, 4);
            h ^= (uint64_t)rsi * 0x9FB21C651E98DF25ULL;
            h ^= (uint64_t)rei * 0xC2B2AE3D27D4EB4FULL;
        }
        // An effect shader reads a palette differently from a lighting shader
        // (no gamma or shade), so the same textures make another material.
        if (mesh.isEffect) {
            h ^= 0xE7037ED1A0B428DBULL;
        }
        // [Effects] SkyLitParticles: a sky-lit particle material is another material.
        if (mesh.skyLitParticle) {
            h ^= 0x5C1E1A7E0D0F0A11ULL;
        }
        // [Materials] MaterialTable: the OpenPBR opt-in and the class values.
        // Folded only when active, so MaterialTable=0 keys are unchanged.
        if (mesh.layers.active) {
            h ^= MaterialLayers::Hash(mesh.layers) * 0xF1357AEA2E62A9C5ULL;
        }
        matHash = h;

        auto cacheIt = g_materialCache.find(matHash);
        if (cacheIt != g_materialCache.end()) {
            // Already in cache; bump refcount.
            cacheIt->second.refCount++;
            cacheIt->second.lastDrawnFrame = Diagnostics::CurrentFrameIndex();
            matHandle = cacheIt->second.handle;
        } else {
            // Cache miss — create a new Remix material handle and insert at refCount=1.
            // A mapped albedo (AlbedoMapping) is made by the opaque material's
            // mapping under the diffuse hash. A translucent material takes no
            // mapping, so it reads the blocks.
            const auto diffuseRef = g_textureHandles.find(diffuseH);
            const AlbedoMapping* albedoMap =
                diffuseRef != g_textureHandles.end() ? diffuseRef->second.albedoMapping.get() : nullptr;
            const bool opaqueMaterial = !mesh.isWater && !skinCornea && !mesh.isGlass;
            std::wstring diffPath     = HashToPath(albedoMap && !opaqueMaterial ? albedoMap->sourceHash
                                                                                : diffuseH);
            std::wstring normalPath   = normalH    ? HashToPath(normalH)    : L"";
            std::wstring roughPath    = roughnessH ? HashToPath(roughnessH) : L"";
            std::wstring emissivePath = emissiveH  ? HashToPath(emissiveH)  : L"";
            std::wstring heightPath   = heightH    ? HashToPath(heightH)    : L"";

            // Build the appropriate pNext extension chain: translucent for
            // water surfaces (Fresnel-reflective refractive medium), opaque
            // for everything else. Both feed the same MaterialInfo parent.
            remixapi_MaterialInfoOpaqueEXT      opaqueExt      = {};
            remixapi_MaterialInfoOpaqueSpecGlossEXT specGlossExt = {};
            remixapi_MaterialInfoOpaqueAlbedoTintEXT albedoTintExt = {};
            MaterialInfoDielectricSpecularEXT dielectricSpecularExt = {};
            MaterialInfoSpecularOcclusionEXT specularOcclusionExt = {};
            // TEST ONLY (BSDF opt-in/coat/fuzz gates): declared here so it outlives CreateMaterial, like the other extensions.
            static_assert(offsetof(remixapi_MaterialInfoOpenPbrEXT, thinFilmIor) - offsetof(remixapi_MaterialInfoOpenPbrEXT, bodySize) == 112,
                          "OpenPBR revision 4 body");
            remixapi_MaterialInfoOpenPbrEXT openPbrExt = {};
            // [Materials] MaterialTable: declared here so it outlives CreateMaterial, like the other extensions.
            MaterialInfoOpenPbrEXT tableOpenPbrExt = {};
            remixapi_MaterialInfoTranslucentEXT translucentExt = {};
            remixapi_MaterialInfoTranslucentAnimatedNormalEXT waterWavesExt = {};
            constexpr uint32_t kWaterWavesBody = offsetof(remixapi_MaterialInfoTranslucentAnimatedNormalEXT, inScatterColor) -
                                                 offsetof(remixapi_MaterialInfoTranslucentAnimatedNormalEXT, bodySize);
            static_assert(kWaterWavesBody == 40,
                          "revision 1 body of remixapi_MaterialInfoTranslucentAnimatedNormalEXT is 40 bytes");
            remixapi_MaterialInfoOpaqueSubsurfaceEXT subsurfaceExt = {};
            remixapi_MaterialInfoMappingEXT mappingExt = {};
            // remixapi_MaterialInfoMappingAlbedoEXT: extern/remix has revision 2
            // (palette bands, API 1.9). It is chained as revision 2 only when
            // the runtime reports it; revision 1 sends the shorter body.
            remixapi_MaterialInfoMappingAlbedoEXT mappedAlbedoExt = {};
            static_assert(offsetof(remixapi_MaterialInfoMappingAlbedoEXT, paletteBands) -
                              offsetof(remixapi_MaterialInfoMappingAlbedoEXT, bodySize) == 32,
                          "revision 1 body of remixapi_MaterialInfoMappingAlbedoEXT must stay 32 bytes");
            // Spec/gloss revision 2 (remixapi_MaterialInfoOpaqueSpecRoughnessEXT,
            // sType 33). Mirrored here so the plugin builds against headers that
            // predate it; chained only when the runtime reports version >= 2.
            struct SpecRoughnessExt {
                remixapi_StructType sType;
                void*               pNext;
                float               glossScale;
                float               specularRoughnessMax;
                float               specularRoughnessSlope;
                float               glossExponent;
            } specRoughExt = {};
            // remixapi_MaterialInfoOpaqueSkyLitParticleEXT (API 1.14), mirrored
            // here because extern/remix predates it. Chained only when the
            // runtime reports it (RemixAPI::SupportsSkyLitParticles).
            struct SkyLitParticleExt {
                remixapi_StructType sType;
                void*               pNext;
                remixapi_Bool       skyLitParticle;
            } skyLitExt = {};
            void* pNext = nullptr;

            if (mesh.isWater) {
                // Translucent BRDF parameters. transmittanceColor and
                // transmittanceMeasurementDistance come from the water type
                // (shallow/deep colour as a tint, the game's fog depth as the
                // distance; Resolvers::Water::ComputeWaterMedium), so each
                // water type keeps its own tint and clarity.
                //
                // refractiveIndex 1.33: water IOR (physical constant). The
                // path tracer uses it for Fresnel + refraction angle.
                //
                // thinWallThickness_hasvalue 0: water is a volume, not a
                // pane. Setting hasvalue=1 would model a glass-like sheet.
                //
                // useDiffuseLayer 0: don't sample the synthetic blue albedo.
                // The synth diffuse exists only to satisfy SubmitDrawable's
                // diffuse-loaded gate; it would muddy the refractive look
                // if the BRDF mixed it in.
                translucentExt.sType                            = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_TRANSLUCENT_EXT;
                translucentExt.pNext                            = nullptr;
                translucentExt.transmittanceTexture             = nullptr;
                translucentExt.refractiveIndex                  = 1.33f;
                translucentExt.transmittanceColor               = { mesh.waterTransmittanceR,
                                                                    mesh.waterTransmittanceG,
                                                                    mesh.waterTransmittanceB };
                translucentExt.transmittanceMeasurementDistance = mesh.waterMeasurementDistance * OutputUnitScale();
                translucentExt.thinWallThickness_hasvalue       = 0;
                translucentExt.thinWallThickness_value          = 0.0f;
                translucentExt.useDiffuseLayer                  = 0;
                if (mesh.waterCalm) {
                    // A slow drift with the wind, and a wide swell across it. Water with the game's wave
                    // pictures follows the global settings that Resolvers::Water::Tick keeps.
                    using namespace Resolvers::Water;
                    const float first  = g_config.waterAnimationSpeed * kWaveFieldDrift / kWaveFieldTile;
                    const float second = g_config.waterAnimationSpeed * kWaveFieldSecondDrift * kWaveFieldSecondScale / kWaveFieldTile;
                    waterWavesExt.sType    = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_TRANSLUCENT_ANIMATED_NORMAL_EXT;
                    waterWavesExt.bodySize = kWaterWavesBody;
                    waterWavesExt.revision = 1;
                    waterWavesExt.flags    = REMIXAPI_TRANSLUCENT_ANIMATED_NORMAL_FLAG_NORMAL_INTENSITY |
                                             REMIXAPI_TRANSLUCENT_ANIMATED_NORMAL_FLAG_MOTION |
                                             REMIXAPI_TRANSLUCENT_ANIMATED_NORMAL_FLAG_SECONDARY_SCALE;
                    waterWavesExt.normalIntensity          = kWaveFieldStrength * g_config.waterWaveStrength;
                    waterWavesExt.primaryNormalMotion[0]   = 0.8f * first;
                    waterWavesExt.primaryNormalMotion[1]   = 0.6f * first;
                    waterWavesExt.secondaryNormalMotion[0] = -0.515f * second;
                    waterWavesExt.secondaryNormalMotion[1] = 0.857f * second;
                    waterWavesExt.secondaryNormalScale     = kWaveFieldSecondScale;
                    translucentExt.pNext = &waterWavesExt;
                }
                pNext = &translucentExt;
            } else if (skinCornea) {
                // [Skin] cornea: the EyesHumanWet shell as a thin-walled lens
                // (a moisture film, not a volume). White transmittance; the
                // shell's flat-gray diffuse is not used (useDiffuseLayer 0).
                translucentExt.sType                            = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_TRANSLUCENT_EXT;
                translucentExt.pNext                            = nullptr;
                translucentExt.transmittanceTexture             = nullptr;
                translucentExt.refractiveIndex                  = g_config.skinCorneaIor;
                translucentExt.transmittanceColor               = { 1.0f, 1.0f, 1.0f };
                translucentExt.transmittanceMeasurementDistance = 0.7f * OutputUnitScale();  // 1 cm
                translucentExt.thinWallThickness_hasvalue       = 1;
                translucentExt.thinWallThickness_value          = g_config.skinCorneaThickness * OutputUnitScale();
                translucentExt.useDiffuseLayer                  = 0;
                pNext = &translucentExt;
            } else if (mesh.isGlass) {
                // Glass ([Materials] TranslucentGlass): a thin wall of
                // thickness 1 with no unit scale. The runtime attenuates thin
                // walls over a fixed distance of 1, so a ray at normal
                // incidence is multiplied by the transmittance once. Thin
                // walls do not bend rays; the IOR sets the reflection
                // strength. Dirty window glass ([Lights] WindowGlassDirt)
                // takes its diffuse as the transmittance texture: the runtime
                // blends the transmittance toward the texture's color by its
                // alpha. Otherwise the diffuse is not used.
                translucentExt.sType                            = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_TRANSLUCENT_EXT;
                translucentExt.pNext                            = nullptr;
                translucentExt.transmittanceTexture             = mesh.glassDirt ? diffPath.c_str() : nullptr;
                translucentExt.refractiveIndex                  = mesh.glassIor;
                translucentExt.transmittanceColor               = { mesh.glassTransmittance[0],
                                                                    mesh.glassTransmittance[1],
                                                                    mesh.glassTransmittance[2] };
                translucentExt.transmittanceMeasurementDistance = 1.0f;
                translucentExt.thinWallThickness_hasvalue       = 1;
                translucentExt.thinWallThickness_value          = 1.0f;
                // [Glass] DirtLayer: the dirt texture is a diffuse layer
                // over the glass (colour = texture, opacity = its alpha), lit
                // like any surface, instead of a tint on what passes through.
                translucentExt.useDiffuseLayer                  = (mesh.glassDirt && g_config.glassDirtLayer) ? 1 : 0;
                pNext = &translucentExt;
            } else {
                opaqueExt.sType             = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
                opaqueExt.pNext             = nullptr;
                opaqueExt.roughnessTexture  = roughnessH ? roughPath.c_str() : nullptr;
                opaqueExt.metallicTexture   = nullptr;
                // [Displacement]: the runtime displaces when a depth is above 0
                // and the height map is bound.
                opaqueExt.heightTexture     = heightH ? heightPath.c_str() : nullptr;
                opaqueExt.displaceIn        = heightH ? g_config.displaceIn  : 0.0f;
                opaqueExt.displaceOut       = heightH ? g_config.displaceOut : 0.0f;
                if (heightH) {
                    static std::atomic<uint64_t> sHeightMats{0};
                    const uint64_t n = sHeightMats.fetch_add(1, std::memory_order_relaxed) + 1;
                    if (n <= 16 || (n & (n - 1)) == 0) {
                        _MESSAGE("FO4RemixPlugin: [Height] material #%llu diffuse=0x%llX height=0x%llX "
                                 "displaceIn=%.3f displaceOut=%.3f",
                                 (unsigned long long)n, (unsigned long long)diffuseH,
                                 (unsigned long long)heightH, g_config.displaceIn, g_config.displaceOut);
                    }
                }
                opaqueExt.albedoConstant    = { 1.0f, 1.0f, 1.0f };
                opaqueExt.opacityConstant   = 1.0f;
                // Metal conversion: the resolver derives roughness from the
                // material's scalar fSmoothness and metallic from the same
                // scalar (see lighting_static.cpp). Non-metals keep the
                // legacy defaults (metallic 0; 0.8 rough, 0.5 if a roughness
                // texture is ever supplied again).
                opaqueExt.roughnessConstant = mesh.roughnessConstantOverride >= 0.0f
                    ? mesh.roughnessConstantOverride
                    : (roughnessH ? 0.5f : 0.8f);
                if (smoothnessEncoded) {
                    opaqueExt.roughnessConstant = smoothnessFloor / 255.0f;
                }
                opaqueExt.metallicConstant  = mesh.metallicConstant;
                // [Skin] eyeball under a cornea shell: fully matte. With a
                // smoothness-encoded map the constant is the roughness floor,
                // so 1 still wins.
                if (skinEyeMatte) {
                    opaqueExt.roughnessConstant = 1.0f;
                }
                if (specGloss) {
                    // R = specular level, G = gloss: roughness = max(1 - G,
                    // roughnessConstant); metalness from R when enabled.
                    specGlossExt.sType                   = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_SPEC_GLOSS_EXT;
                    specGlossExt.pNext                   = nullptr;
                    specGlossExt.roughnessEncoding       = REMIXAPI_TEXTURE_ENCODING_SMOOTHNESS_IN_GREEN;
                    specGlossExt.metalStrength           = mesh.specMetalStrength;
                    specGlossExt.specularMetalLow        = mesh.specMetalLow;
                    specGlossExt.specularMetalHigh       = mesh.specMetalHigh;
                    specGlossExt.metalAlbedoLuminanceMax = mesh.specMetalAlbedoLumMax;
                    specGlossExt.specularTint            = { mesh.specMetalTint[0],
                                                             mesh.specMetalTint[1],
                                                             mesh.specMetalTint[2] };
                    opaqueExt.pNext = &specGlossExt;
                    if (mesh.specRoughActive && RemixAPI::SupportsSpecRoughness()) {
                        specRoughExt.sType = static_cast<remixapi_StructType>(33);
                        specRoughExt.pNext = nullptr;
                        specRoughExt.glossScale             = mesh.specRoughGloss;
                        specRoughExt.specularRoughnessMax   = mesh.specRoughMax;
                        specRoughExt.specularRoughnessSlope = mesh.specRoughSlope;
                        specRoughExt.glossExponent          = mesh.specRoughExponent;
                        specGlossExt.pNext = &specRoughExt;
                    }
                }
                // Skin/hair tint on the material (GpuTint): the runtime
                // multiplies the sampled (gamma) albedo by it, the same
                // multiply TintMultiply_Apply bakes on the CPU path.
                // [Effects] SkyLitParticles: outdoor smoke and dust take the sky's light.
                if (mesh.skyLitParticle && RemixAPI::SupportsSkyLitParticles()) {
                    skyLitExt.sType          = (remixapi_StructType)0x4E56000D;
                    skyLitExt.pNext          = opaqueExt.pNext;
                    skyLitExt.skyLitParticle = 1;
                    opaqueExt.pNext = &skyLitExt;
                }
                if (mesh.albedoTintRGB != 0xFFFFFFu || mesh.albedoTintGain != 1.0f || leafLight > 0.0f) {
                    albedoTintExt.sType      = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_ALBEDO_TINT_EXT;
                    albedoTintExt.pNext      = opaqueExt.pNext;
                    // A leaf shares its colour between the two sides (see leafLight below): raised, so
                    // that the side facing the light stays as bright as without it. Gamma space.
                    const float gain = mesh.albedoTintGain * std::pow(1.0f + leafLight, 1.0f / 2.2f);
                    albedoTintExt.albedoTint = { ((mesh.albedoTintRGB >> 16) & 0xFF) / 255.0f * gain,
                                                 ((mesh.albedoTintRGB >> 8)  & 0xFF) / 255.0f * gain,
                                                 ( mesh.albedoTintRGB        & 0xFF) / 255.0f * gain };
                    opaqueExt.pNext = &albedoTintExt;
                    // (With [Skin] SSS the runtime applies this tint to the
                    // transmittance texture too; see skinSss below.)
                    // Counterpart of [CpuTexture] tint=: materials whose tint
                    // moved to the runtime (their diffuse is shared/untinted).
                    static std::atomic<uint64_t> sGpuTintMats{0};
                    const uint64_t n = sGpuTintMats.fetch_add(1, std::memory_order_relaxed) + 1;
                    if ((n & (n - 1)) == 0) {
                        _MESSAGE("FO4RemixPlugin: [GpuTint] %llu tinted materials created "
                                 "(last tint=%06X diffuse=0x%llX)",
                                 (unsigned long long)n, mesh.albedoTintRGB,
                                 (unsigned long long)diffuseH);
                    }
                }
                // [Materials] DielectricSpecular: the material's own F0 for its
                // non-metal texels (scaled per texel by the _s red channel).
                if ((mesh.dielectricF0[0] > 0.0f || mesh.dielectricF0[1] > 0.0f || mesh.dielectricF0[2] > 0.0f) &&
                    RemixAPI::SupportsDielectricSpecular()) {
                    static std::atomic<bool> sOptionSet{false};
                    if (!sOptionSet.exchange(true)) {
                        RemixRenderer::QueueConfigVariable("rtx.hostImport.enableMaterialDielectricSpecular", "True");
                    }
                    // [Materials] SpecularFollowsMaterial: OnFrame keeps
                    // rtx.opaqueMaterial.grazingFollowsBaseReflectivity in step with the config.
                    dielectricSpecularExt.sType = static_cast<remixapi_StructType>(kStructTypeMaterialInfoDielectricSpecularEXT);
                    dielectricSpecularExt.pNext = opaqueExt.pNext;
                    dielectricSpecularExt.bodySize = 24;
                    const bool directOnly = mesh.dielectricDirectOnly && g_config.dielectricSpecularDirectOnly &&
                                            RemixAPI::SupportsDielectricSpecularDirectOnly();
                    dielectricSpecularExt.revision = directOnly ? 2 : 1;
                    dielectricSpecularExt.flags = directOnly ? kDielectricSpecularFlagDirectOnly : 0u;
                    static std::atomic<bool> sDirectOptionSet{false};
                    if (directOnly && !sDirectOptionSet.exchange(true)) {
                        RemixRenderer::QueueConfigVariable("rtx.hostImport.enableDielectricSpecularDirectOnly", "True");
                    }
                    dielectricSpecularExt.dielectricSpecular = { mesh.dielectricF0[0], mesh.dielectricF0[1], mesh.dielectricF0[2] };
                    opaqueExt.pNext = &dielectricSpecularExt;
                }
                // [Materials] SpecularOcclusion: the per-class occlusion constant.
                // OnFrame keeps rtx.specularOcclusion.enable in step with the config.
                if (mesh.specularOcclusion < 1.0f && RemixAPI::SupportsSpecularOcclusion()) {
                    specularOcclusionExt.sType = static_cast<remixapi_StructType>(kStructTypeMaterialInfoSpecularOcclusionEXT);
                    specularOcclusionExt.pNext = opaqueExt.pNext;
                    specularOcclusionExt.bodySize = 24;
                    specularOcclusionExt.revision = 1;
                    // 0 means 1 to the runtime: a full occlusion is sent as the smallest step.
                    specularOcclusionExt.occlusionConstant = (std::max)(mesh.specularOcclusion, 1.0f / 255.0f);
                    specularOcclusionExt.strength = 1.0f;
                    opaqueExt.pNext = &specularOcclusionExt;
                }
                // TEST ONLY (BSDF Stage 2 opt-in gate, never committed): terrain-class materials (occlusion 0.6)
                // carry remixapi_MaterialInfoOpenPbrEXT with the opt-in flag when FO4TEST_OPENPBR_TERRAIN is set.
                static const bool sOpenPbrTerrain = getenv("FO4TEST_OPENPBR_TERRAIN") != nullptr;
                // TEST ONLY (BSDF Stage 3): FO4TEST_OPENPBR_ALL=1 puts the struct on every opaque material;
                // FO4TEST_OPENPBR_COAT="weight,roughness" adds a white coat (IOR 1.6, darkening 1).
                static const bool sOpenPbrAll = getenv("FO4TEST_OPENPBR_ALL") != nullptr ||
                                                getenv("FO4TEST_OPENPBR_REALISTIC") != nullptr;
                static const char* sOpenPbrCoat = getenv("FO4TEST_OPENPBR_COAT");
                if ((sOpenPbrAll || sOpenPbrTerrain) &&
                    (sOpenPbrAll || (mesh.specularOcclusion > 0.55f && mesh.specularOcclusion < 0.65f))) {
                    openPbrExt.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPEN_PBR_EXT;
                    openPbrExt.pNext = opaqueExt.pNext;
                    openPbrExt.bodySize = 88;
                    openPbrExt.revision = 1;
                    openPbrExt.flags = 1u;
                    const char* dr = getenv("FO4TEST_OPENPBR_DIFFUSE_ROUGHNESS");
                    openPbrExt.diffuseRoughness = dr ? (float)atof(dr) : 0.0f;
                    openPbrExt.coatColor = { 1.0f, 1.0f, 1.0f };
                    openPbrExt.coatIor = 1.6f;
                    // FO4's diffuse maps already show the coated look (varnish, lacquer, paint), so the coat must not
                    // darken them again. FO4TEST_OPENPBR_COAT_DARKENING=x (0-1) overrides for A/B.
                    static const float sCoatDarkening = [] {
                        const char* d = getenv("FO4TEST_OPENPBR_COAT_DARKENING");
                        return d ? (std::min)((std::max)((float)atof(d), 0.0f), 1.0f) : 0.0f;
                    }();
                    openPbrExt.coatDarkening = sCoatDarkening;
                    if (sOpenPbrCoat) {
                        float w = 0.0f, r = 0.0f;
                        sscanf(sOpenPbrCoat, "%f,%f", &w, &r);
                        openPbrExt.flags |= 4u;
                        openPbrExt.coatWeight = w;
                        openPbrExt.coatRoughness = r;
                    }
                    // TEST ONLY (BSDF Stage 4): FO4TEST_OPENPBR_FUZZ="weight,roughness[,skin]" adds a white fuzz, on
                    // every material that carries the struct, or with ",skin" on skin (diffusion-profile) materials only.
                    static const char* sOpenPbrFuzz = getenv("FO4TEST_OPENPBR_FUZZ");
                    if (sOpenPbrFuzz) {
                        float w = 0.0f, r = 0.5f;
                        sscanf(sOpenPbrFuzz, "%f,%f", &w, &r);
                        const bool skinOnly = strstr(sOpenPbrFuzz, "skin") != nullptr;
                        if (!skinOnly || skinSss) {
                            openPbrExt.flags |= 8u;
                            openPbrExt.fuzzWeight = w;
                            openPbrExt.fuzzColor = { 1.0f, 1.0f, 1.0f };
                            openPbrExt.fuzzRoughness = r;
                        }
                    }
                    // TEST ONLY (beauty shots): FO4TEST_OPENPBR_REALISTIC=<table file> picks coat/fuzz per
                    // material from a rule table matched against "<diffuse texture>|<shape name>" (lower case);
                    // it overrides FO4TEST_OPENPBR_COAT/FUZZ. Table lines: name coatW coatR fuzzW fuzzR pat|pat [!pat|pat]
                    // (first match wins; weights 0 = nothing). Every new material is logged with its class.
                    // TEST ONLY (coat roughness ramp): remixapi_MaterialInfoOpenPbrEXT revision 4 (API 1.13) carries a
                    // per-material ramp: the coat is full where the texel's base perceptual roughness is at or below
                    // coatRoughnessRampMin, none at or above coatRoughnessRampMax, smooth in between. Used only when the
                    // runtime reports revision 4 or later (QueryStructSupport); otherwise today's behaviour (88-byte
                    // body, "#@ " lines are comments, ramp= tokens ignored). FO4TEST_OPENPBR_NO_RAMP=1 forces today's
                    // behaviour on a revision 4 runtime (A/B).
                    static const bool sOpenPbrRamp = [] {
                        uint32_t rev = 0;
                        remixapi_Interface* api = RemixAPI::GetInterface();
                        if (!api || !api->QueryStructSupport ||
                            api->QueryStructSupport(REMIXAPI_FUNCTION_CREATE_MATERIAL,
                                                    REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPEN_PBR_EXT, &rev) !=
                                REMIXAPI_ERROR_CODE_SUCCESS) {
                            rev = 0;
                        }
                        const bool off = getenv("FO4TEST_OPENPBR_NO_RAMP") != nullptr;
                        const bool on = rev >= 4 && !off;
                        _MESSAGE("FO4RemixPlugin: [OpenPbrTest] runtime OpenPBR revision=%u coat ramp %s%s", rev,
                                 on ? "on (112-byte revision 4 body)" : "off (88-byte body)",
                                 off ? " (FO4TEST_OPENPBR_NO_RAMP)" : "");
                        return on;
                    }();
                    static const char* sRealPath = getenv("FO4TEST_OPENPBR_REALISTIC");
                    if (sRealPath) {
                        struct Rule { std::string name; float cw, cr, fw, fr; std::vector<std::string> inc, exc;
                                      float rampLo, rampHi; };
                        // Table parser (deploy/bsdf-plan/material-table/README.md, mirrored by tools/match.py). With the
                        // ramp: "#@ " lines are rules too (in table order), "ramp=lo,hi" is read, and a normal line right
                        // after a "#@ " line with the same include (its today-fallback) is skipped.
                        static std::vector<Rule> sRules = [] {
                            std::vector<Rule> rules;
                            FILE* f = fopen(sRealPath, "r");
                            if (!f) { _MESSAGE("FO4RemixPlugin: [OpenPbrTest] table %s not found", sRealPath); return rules; }
                            char line[1024];
                            auto split = [](const std::string& t) { std::vector<std::string> v; size_t a = 0;
                                while (a <= t.size()) { size_t b = t.find('|', a); if (b == std::string::npos) b = t.size();
                                    if (b > a) v.push_back(t.substr(a, b - a)); a = b + 1; } return v; };
                            std::string prevFutureInc;   // include of the last rule line if it was a "#@ " rule
                            size_t futureRules = 0, rampRules = 0, skippedFallbacks = 0;
                            while (fgets(line, sizeof(line), f)) {
                                const bool future = strncmp(line, "#@ ", 3) == 0;
                                if (future ? !sOpenPbrRamp : (line[0] == '#' || line[0] == '\n' || line[0] == '\r')) continue;
                                const char* text = future ? line + 3 : line;
                                char nm[64] = "", inc[700] = "", exc[300] = "";
                                Rule r{};
                                if (sscanf(text, "%63s %f %f %f %f %699s %299s", nm, &r.cw, &r.cr, &r.fw, &r.fr, inc, exc) < 6) continue;
                                if (sOpenPbrRamp) {
                                    if (const char* rp = strstr(text, " ramp=")) sscanf(rp + 6, "%f,%f", &r.rampLo, &r.rampHi);
                                    if (future && !(r.rampLo < r.rampHi)) {
                                        _MESSAGE("FO4RemixPlugin: [OpenPbrTest] \"#@ %s\" has no valid ramp=, skipped", nm);
                                        continue;
                                    }
                                    if (!future && !prevFutureInc.empty() && prevFutureInc == inc) {
                                        ++skippedFallbacks;
                                        prevFutureInc.clear();
                                        _MESSAGE("FO4RemixPlugin: [OpenPbrTest] today-fallback %s skipped (ramp rule above)", nm);
                                        continue;
                                    }
                                    prevFutureInc = future ? inc : "";
                                }
                                r.name = future ? std::string("@") + nm : std::string(nm);
                                r.inc = split(inc);
                                if (exc[0] == '!') r.exc = split(exc + 1);
                                futureRules += future ? 1 : 0;
                                rampRules += r.rampLo < r.rampHi ? 1 : 0;
                                rules.push_back(r);
                            }
                            fclose(f);
                            _MESSAGE("FO4RemixPlugin: [OpenPbrTest] %zu rules from %s (ramp %s: %zu \"#@ \" rules, %zu with a "
                                     "ramp, %zu today-fallbacks skipped)", rules.size(), sRealPath, sOpenPbrRamp ? "on" : "off",
                                     futureRules, rampRules, skippedFallbacks);
                            return rules;
                        }();
                        std::string key = std::string(mesh.debugTexture) + "|" + mesh.debugName;
                        for (auto& c : key) c = (char)tolower((unsigned char)c);
                        for (auto& c : key) if (c == '/') c = '\\';
                        const Rule* hit = nullptr;
                        for (const Rule& r : sRules) {
                            bool in = false, ex = false;
                            for (auto& t : r.inc) if (key.find(t) != std::string::npos) { in = true; break; }
                            if (!in) continue;
                            for (auto& t : r.exc) if (key.find(t) != std::string::npos) { ex = true; break; }
                            if (!ex) { hit = &r; break; }
                        }
                        openPbrExt.flags &= ~(4u | 8u);
                        openPbrExt.coatWeight = 0.0f; openPbrExt.fuzzWeight = 0.0f;
                        if (hit && hit->cw > 0.0f && !skinSss) {
                            openPbrExt.flags |= 4u;
                            openPbrExt.coatWeight = hit->cw;
                            openPbrExt.coatRoughness = hit->cr;
                            openPbrExt.coatIor = 1.5f;
                            if (sOpenPbrRamp && hit->rampLo < hit->rampHi) {
                                openPbrExt.coatRoughnessRampMin = hit->rampLo;
                                openPbrExt.coatRoughnessRampMax = hit->rampHi;
                            }
                        }
                        if (hit && hit->fw > 0.0f) {
                            openPbrExt.flags |= 8u;
                            openPbrExt.fuzzWeight = hit->fw;
                            openPbrExt.fuzzColor = { 1.0f, 1.0f, 1.0f };
                            openPbrExt.fuzzRoughness = hit->fr;
                        }
                        // TEST ONLY: FO4TEST_OPENPBR_SMOOTH_FALLBACK=1 classifies a material that matches no table
                        // rule from its own engine data (deploy/bsdf-plan/material-table/FALLBACK.md). Never fuzz.
                        // The coat needs real data: an _s map (not a default roughness), the Specular flag, a
                        // specular level >= 0.3, no metal class, no decal/blend/effect. Smoothness (the gloss
                        // multiplier, an upper bound of the texel gloss) picks the class:
                        //   < 0.70        fb-rough  none
                        //   0.70 .. 0.95  fb-gloss  =1: none today (the _s map decides; offline, 244 of 355 such
                        //                           maps have rough parts); =2: weak uniform coat 0.05..0.20,
                        //                           roughness 1 - s in [0.12, 0.30], for an A/B look only
                        //   >= 0.95       fb-ramp   gloss lives in the map (may mix paint and rust): none today
                        //   fb-gloss and fb-ramp: coat 0.25/0.20 with ramp (0.25, 0.45) on a revision 4 runtime.
                        static const int sSmoothFallback = [] {
                            const char* v = getenv("FO4TEST_OPENPBR_SMOOTH_FALLBACK");
                            return v ? (atoi(v) > 0 ? atoi(v) : 1) : 0;
                        }();
                        const char* fbClass = nullptr;
                        float fbRampLo = 0.0f, fbRampHi = 0.0f;  // ramp pair to send once the API has it
                        if (!hit && sSmoothFallback) {
                            const float sm = mesh.testSmoothness;
                            const bool metalClass = mesh.testEnvmap || mesh.specMetalStrength > 0.0f ||
                                                    mesh.metallicConstant > 0.0f;
                            if (sm < 0.0f || skinSss || mesh.isDecal || mesh.alphaBlendEnabled || mesh.isEffect ||
                                mesh.isHair || mesh.isHairCard) {
                                fbClass = "fb-none-fx";
                            } else if (!roughnessH) {
                                fbClass = "fb-none-nomap";   // roughness is a default constant, not data
                            } else if (!mesh.testSpecFlag || mesh.testSpecLevel < 0.3f) {
                                fbClass = "fb-none-dull";
                            } else if (metalClass) {
                                fbClass = "fb-none-metal";   // bare metal takes no coat; painted metal is a table rule
                            } else if (sm < 0.70f) {
                                fbClass = "fb-rough";
                            } else if (sm >= 0.95f) {
                                fbClass = "fb-ramp";
                                fbRampLo = 0.25f;
                                fbRampHi = 0.45f;
                            } else {
                                fbClass = "fb-gloss";
                                fbRampLo = 0.25f;
                                fbRampHi = 0.45f;
                            }
                            const bool fbCoat = fbClass && (std::strcmp(fbClass, "fb-gloss") == 0 ||
                                                            std::strcmp(fbClass, "fb-ramp") == 0);
                            if (fbCoat && sOpenPbrRamp) {
                                // With the ramp (FALLBACK.md, last column; =1 and =2 alike): coat 0.25, roughness 0.20,
                                // IOR 1.5, ramp (0.25, 0.45): only the glossy texels of the _s map get the coat.
                                openPbrExt.flags |= 4u;
                                openPbrExt.coatWeight = 0.25f;
                                openPbrExt.coatRoughness = 0.20f;
                                openPbrExt.coatIor = 1.5f;
                                openPbrExt.coatRoughnessRampMin = fbRampLo;
                                openPbrExt.coatRoughnessRampMax = fbRampHi;
                            } else if (fbClass && sSmoothFallback >= 2 && std::strcmp(fbClass, "fb-gloss") == 0) {
                                float t = (std::min)((std::max)((sm - 0.70f) / 0.20f, 0.0f), 1.0f);
                                t = t * t * (3.0f - 2.0f * t);
                                openPbrExt.flags |= 4u;
                                openPbrExt.coatWeight = 0.05f + 0.15f * t;
                                openPbrExt.coatRoughness = (std::min)((std::max)(1.0f - sm, 0.12f), 0.30f);
                                openPbrExt.coatIor = 1.5f;
                            }
                        }
                        if (fbClass) {
                            _MESSAGE("FO4RemixPlugin: [OpenPbrMat] class=%s coat=%.2f/%.2f fuzz=%.2f/%.2f skin=%d "
                                     "smooth=%.2f specLevel=%.2f specFlag=%d envmap=%d specMetal=%.2f map=%d "
                                     "ramp=%.2f,%.2f key=%s",
                                     fbClass, openPbrExt.coatWeight, openPbrExt.coatRoughness, openPbrExt.fuzzWeight,
                                     openPbrExt.fuzzRoughness, skinSss ? 1 : 0, mesh.testSmoothness, mesh.testSpecLevel,
                                     mesh.testSpecFlag ? 1 : 0, mesh.testEnvmap ? 1 : 0, mesh.specMetalStrength,
                                     roughnessH ? 1 : 0, fbRampLo, fbRampHi, key.c_str());
                        } else
                        _MESSAGE("FO4RemixPlugin: [OpenPbrMat] class=%s coat=%.2f/%.2f fuzz=%.2f/%.2f skin=%d "
                                 "ramp=%.2f,%.2f key=%s",
                                 hit ? hit->name.c_str() : "-", openPbrExt.coatWeight, openPbrExt.coatRoughness,
                                 openPbrExt.fuzzWeight, openPbrExt.fuzzRoughness, skinSss ? 1 : 0,
                                 openPbrExt.coatRoughnessRampMin, openPbrExt.coatRoughnessRampMax, key.c_str());
                    }
                    if (sOpenPbrRamp) {
                        // Revision 4 body: coatWeightTexture 0 (none), ramp 0/0 (none) unless a rule set it above.
                        openPbrExt.bodySize = 112;
                        openPbrExt.revision = 4;
                    }
                    opaqueExt.pNext = &openPbrExt;
                }
                // [Materials] MaterialTable: the energy-conserving BSDF opt-in and the
                // class's coat, fuzz, ... for the runtime's OpenPBR revision. Inactive
                // (no struct) while the TEST ONLY FO4TEST_OPENPBR_* hack above is on
                // (MaterialLayers::Resolve leaves the layers inactive then).
                {
                    float filmThickness = 0.0f;
                    bool metalTint = false;
                    if (MaterialLayers::FillOpenPbr(mesh.layers, tableOpenPbrExt, filmThickness, metalTint)) {
                        MaterialLayers::EnsureRuntimeOptions(tableOpenPbrExt, metalTint);
                        // The runtime multiplies the metal tint into the non-metal reflection too: keep that as it was.
                        if (metalTint && dielectricSpecularExt.sType != 0) {
                            const float* const t = mesh.layers.values.metalTint;
                            remixapi_Float3D& f0 = dielectricSpecularExt.dielectricSpecular;
                            f0.x = (std::min)(f0.x / (std::max)(t[0], 0.01f), 1.0f);
                            f0.y = (std::min)(f0.y / (std::max)(t[1], 0.01f), 1.0f);
                            f0.z = (std::min)(f0.z / (std::max)(t[2], 0.01f), 1.0f);
                        }
                        tableOpenPbrExt.pNext = opaqueExt.pNext;
                        opaqueExt.pNext = &tableOpenPbrExt;
                        if (filmThickness > 0.0f) {
                            opaqueExt.thinFilmThickness_hasvalue = 1;
                            opaqueExt.thinFilmThickness_value = filmThickness;
                        }
                    }
                }
                // [Foliage] LeafLight: a thin wall that passes the share s of the light on
                // and reflects 1 - s, both in the leaf's own colour. The runtime takes the
                // albedo for it when the texture is the albedo texture.
                if (leafLight > 0.0f) {
                    const float share = leafLight / (1.0f + leafLight);
                    subsurfaceExt.sType                                   = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_SUBSURFACE_EXT;
                    subsurfaceExt.pNext                                   = opaqueExt.pNext;
                    subsurfaceExt.subsurfaceSingleScatteringAlbedoTexture = diffPath.c_str();
                    subsurfaceExt.subsurfaceTransmittanceColor            = { 1.0f, 1.0f, 1.0f };
                    subsurfaceExt.subsurfaceMeasurementDistance           = 0.01f;  // at most 0.05: a thin wall
                    subsurfaceExt.subsurfaceSingleScatteringAlbedo        = { share, share, share };
                    opaqueExt.pNext = &subsurfaceExt;
                    static std::atomic<uint64_t> sLeafMats{0};
                    const uint64_t n = sLeafMats.fetch_add(1, std::memory_order_relaxed) + 1;
                    if (n <= 8 || (n & (n - 1)) == 0) {
                        _MESSAGE("FO4RemixPlugin: [LeafLight] material #%llu passes %.0f %% of the light on, "
                                 "diffuse=0x%llX", (unsigned long long)n, share * 100.0f,
                                 (unsigned long long)diffuseH);
                    }
                }
                // [Skin] diffusion-profile SSS (calibrated tiers; see above).
                if (skinSss) {
                    subsurfaceExt.sType                                   = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_SUBSURFACE_EXT;
                    subsurfaceExt.pNext                                   = opaqueExt.pNext;
                    subsurfaceExt.subsurfaceTransmittanceTexture          = diffPath.c_str();
                    subsurfaceExt.subsurfaceThicknessTexture              = nullptr;
                    subsurfaceExt.subsurfaceSingleScatteringAlbedoTexture = nullptr;
                    subsurfaceExt.subsurfaceTransmittanceColor            = { 1.0f, 1.0f, 1.0f };
                    subsurfaceExt.subsurfaceMeasurementDistance           = 0.0f;  // thin-opaque slot, unused
                    subsurfaceExt.subsurfaceSingleScatteringAlbedo        = { 0.5f, 0.5f, 0.5f };
                    subsurfaceExt.subsurfaceVolumetricAnisotropy          = 0.0f;
                    subsurfaceExt.subsurfaceDiffusionProfile              = 1;
                    subsurfaceExt.subsurfaceRadius                        = { g_config.skinRadiusColor[0],
                                                                              g_config.skinRadiusColor[1],
                                                                              g_config.skinRadiusColor[2] };
                    subsurfaceExt.subsurfaceRadiusScale                   = skinRadiusScale;
                    subsurfaceExt.subsurfaceMaxSampleRadius               = g_config.skinMaxSampleRadius;
                    subsurfaceExt.subsurfaceRadiusTexture                 = nullptr;
                    opaqueExt.pNext = &subsurfaceExt;
                    static std::atomic<uint64_t> sSkinMats{0};
                    const uint64_t n = sSkinMats.fetch_add(1, std::memory_order_relaxed) + 1;
                    if (n <= 16 || (n & (n - 1)) == 0) {
                        _MESSAGE("FO4RemixPlugin: [Skin] SSS material #%llu tier=%u radiusScale=%.3f "
                                 "radius=(%.2f,%.2f,%.2f) maxSample=%.2f tint=%06X diffuse=0x%llX",
                                 (unsigned long long)n, (unsigned)mesh.skinTier, skinRadiusScale,
                                 g_config.skinRadiusColor[0], g_config.skinRadiusColor[1],
                                 g_config.skinRadiusColor[2], g_config.skinMaxSampleRadius,
                                 mesh.albedoTintRGB, (unsigned long long)diffuseH);
                    }
                }
                // Per remix_c.h: useDrawCallAlphaState=1 means "use Instance-
                // InfoBlendEXT as alpha state source" -- Remix consumes the
                // per-instance blend ext (chained at DrawInstance time in
                // OnFrame) for BOTH alpha test and alpha blend; the material-
                // level alphaTestType/alphaReferenceValue fields are ignored.
                //
                // alphaBlendEnabled=true: switch to per-instance state. OnFrame
                //   builds the InstanceInfoBlendEXT from DrawableInstance's
                //   srcColorBlendFactor/dstColorBlendFactor/alphaTest* fields.
                //   The material-level alpha fields are zeroed because they're
                //   ignored in this mode.
                //
                // alphaBlendEnabled=false: keep the material-level alpha-test
                //   path. Remix uses opaqueExt.alphaTestType +
                //   alphaReferenceValue, no blend ext needed. This preserves
                //   the existing alpha-test cutout behavior on foliage and
                //   chain-link without churning the bucket layout.
                //
                // Vertex-alpha modulated cutouts ([Materials] PaletteVertex-
                // Alpha: palette hair/beard cards) also take the per-instance
                // state: the alpha test must see texture alpha x vertex alpha,
                // which only the blend ext's texture-stage alpha op carries.
                // (vertexAlphaModulate is folded into the material key.)
                // Animated alpha ([Effects] AnimatedAlpha): the threshold and
                // property alpha change every frame, so they ride on the
                // instance's blend ext as well.
                if (mesh.alphaBlendEnabled || mesh.animatedAlpha ||
                    (mesh.vertexAlphaModulate && mesh.alphaTestEnabled)) {
                    opaqueExt.useDrawCallAlphaState = 1;
                    opaqueExt.alphaTestType         = 7;
                    opaqueExt.alphaReferenceValue   = 0;
                } else {
                    opaqueExt.useDrawCallAlphaState = 0;
                    opaqueExt.alphaTestType         = mesh.alphaTestEnabled ? mesh.alphaTestType : 7;
                    opaqueExt.alphaReferenceValue   = mesh.alphaTestEnabled ? mesh.alphaTestRef  : 0;
                }
                // [Performance] VNextTextures: the runtime makes the albedo
                // from the blocks, with the CPU bake's steps, under the diffuse
                // hash (the research notes, section 3).
                if (albedoMap) {
                    mappingExt.sType    = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_MAPPING_EXT;
                    mappingExt.bodySize = (uint32_t)(sizeof(mappingExt) -
                                                     offsetof(remixapi_MaterialInfoMappingEXT, bodySize));
                    mappingExt.revision = albedoMap->maxRgbAlpha ? 2 : 1;
                    mappingExt.albedo.texture = albedoMap->sourceHash;
                    mappingExt.alphaSource = albedoMap->maxRgbAlpha ? REMIXAPI_ALPHA_SOURCE_ALBEDO_MAX_RGB
                                                                    : REMIXAPI_ALPHA_SOURCE_ALBEDO_ALPHA;
                    mappingExt.vertexColor = REMIXAPI_VERTEX_COLOR_IGNORE;
                    if (albedoMap->tintRGB != 0xFFFFFFu) {
                        mappingExt.albedoTint[0] = ((albedoMap->tintRGB >> 16) & 0xFF) / 255.0f;
                        mappingExt.albedoTint[1] = ((albedoMap->tintRGB >> 8)  & 0xFF) / 255.0f;
                        mappingExt.albedoTint[2] = ( albedoMap->tintRGB        & 0xFF) / 255.0f;
                    }
                    mappingExt.albedoFloor    = albedoMap->floorValue;
                    // [Effects] PaletteAlpha: the texture alpha's ramp.
                    if (albedoMap->alphaScale != 0.0f) {
                        mappingExt.alpha.scale = albedoMap->alphaScale;
                        mappingExt.alpha.bias  = albedoMap->alphaBias;
                    }
                    mappingExt.paletteTexture = albedoMap->paletteHash;
                    mappingExt.paletteRow     = albedoMap->paletteRow;
                    mappedAlbedoExt.sType    = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_MAPPING_ALBEDO_EXT;
                    mappedAlbedoExt.bodySize = (uint32_t)(offsetof(remixapi_MaterialInfoMappingAlbedoEXT, paletteBands) -
                                                          offsetof(remixapi_MaterialInfoMappingAlbedoEXT, bodySize));
                    mappedAlbedoExt.revision = 1;
                    mappedAlbedoExt.madeHash = diffuseH;
                    if (albedoMap->paletteHash) {
                        // PaletteRemap_Apply: u = pow(sampled G, 1/2.2), the
                        // LUT in linear space, times 1.8 x g for the hair shade.
                        mappedAlbedoExt.paletteInput = albedoMap->paletteInput;
                        mappedAlbedoExt.paletteFlags = REMIXAPI_PALETTE_FLAG_LINEAR |
                            (albedoMap->paletteInputSrgb ? REMIXAPI_PALETTE_FLAG_INPUT_SRGB : 0u);
                        mappedAlbedoExt.paletteGamma = 1.0f / 2.2f;
                        mappedAlbedoExt.paletteShade = albedoMap->paletteShade;
                        // The effect shader's palette (Shaders011.fxp, the
                        // effect palette pixel shaders: u = the base texture's
                        // stored green, v = the vertex colour's red) has no
                        // gamma or shade on u and reads the LUT as stored,
                        // unlike the lighting shader's formula above.
                        if (mesh.isEffect) {
                            mappedAlbedoExt.paletteFlags = 0;
                            mappedAlbedoExt.paletteGamma = 1.0f;
                            mappedAlbedoExt.paletteShade = 0.0f;
                            // The runtime keeps one made albedo per madeHash, so the
                            // effect version needs its own hash.
                            mappedAlbedoExt.madeHash = diffuseH ^ ParticleRoute::kEffectPaletteMadeSalt;
                        }
                        // [Effects] PaletteRowBands: bands of rows, picked per
                        // particle by its UVs (Effects::SetPaletteBands).
                        if (mesh.paletteBands > 1 && RemixAPI::SupportsMappedPaletteBands()) {
                            mappedAlbedoExt.bodySize = (uint32_t)(sizeof(mappedAlbedoExt) -
                                offsetof(remixapi_MaterialInfoMappingAlbedoEXT, bodySize));
                            mappedAlbedoExt.revision = 2;
                            mappedAlbedoExt.madeHash =
                                ::Effects::PaletteBandsHash(diffuseH, mesh.paletteBands);
                            mappedAlbedoExt.paletteBands  = mesh.paletteBands;
                            mappedAlbedoExt.paletteRowEnd = mesh.paletteRowEnd;
                            mappingExt.paletteRow = mesh.paletteRowStart;
                            ::Effects::MarkPaletteBandsMade(mappedAlbedoExt.madeHash);
                        }
                        // A glow that uses the albedo has to name the made one. The
                        // runtime has no texture under the diffuse hash here, and
                        // without a texture the glow turns white.
                        if (emissiveH == diffuseH) {
                            emissivePath = HashToPath(mappedAlbedoExt.madeHash);
                        }
                    }
                    mappedAlbedoExt.pNext = opaqueExt.pNext;
                    mappingExt.pNext      = &mappedAlbedoExt;
                    opaqueExt.pNext       = &mappingExt;
                    static std::atomic<uint64_t> sMappedMats{0};
                    const uint64_t n = sMappedMats.fetch_add(1, std::memory_order_relaxed) + 1;
                    if ((n & (n - 1)) == 0) {
                        _MESSAGE("FO4RemixPlugin: [VNext] %llu materials make their albedo on the GPU "
                                 "(last: diffuse=0x%llX blocks=0x%llX maxRgbAlpha=%d palette=0x%llX floor=%.3f)",
                                 (unsigned long long)n, (unsigned long long)diffuseH,
                                 (unsigned long long)albedoMap->sourceHash, albedoMap->maxRgbAlpha ? 1 : 0,
                                 (unsigned long long)albedoMap->paletteHash, albedoMap->floorValue);
                    }
                }
                pNext = &opaqueExt;
            }

            remixapi_MaterialInfo matInfo = {};
            matInfo.sType              = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
            matInfo.pNext              = pNext;
            matInfo.hash               = matHash;
            matInfo.albedoTexture      = diffPath.c_str();
            matInfo.normalTexture      = normalH   ? normalPath.c_str()   : nullptr;
            matInfo.tangentTexture     = nullptr;
            matInfo.emissiveTexture       = emissiveH ? emissivePath.c_str() : nullptr;
            matInfo.emissiveIntensity     = mesh.emissiveIntensity * g_config.emissiveIntensity;
            matInfo.emissiveColorConstant = { mesh.emissiveColorR, mesh.emissiveColorG, mesh.emissiveColorB };
            // Dirty window glass emits its own diffuse, read as stored like its
            // transmittance.
            if (mesh.isGlass && mesh.glassDirt && emissiveH == diffuseH) {
                matInfo.emissiveTexture = emissiveH ? diffPath.c_str() : nullptr;
            }
            matInfo.spriteSheetRow     = 1;
            matInfo.spriteSheetCol     = 1;
            matInfo.spriteSheetFps     = 0;
            matInfo.filterMode         = 1;
            // MDL wrap modes: 0 = clamp, 1 = repeat (lss::Mdl::WrapMode).
            matInfo.wrapModeU          = mesh.wrapU ? 1 : 0;
            matInfo.wrapModeV          = mesh.wrapV ? 1 : 0;

            // [Replacements] StableMaterialKeys: replacements (mat_<KEY>) and
            // captures use the key built from the texture names instead of
            // the runtime's content hash.
            remixapi_AssetKeyEXT matKeyExt = {};
            uint64_t matAssetKey = 0;
            if (g_config.stableMaterialKeys && !mesh.materialAssetName.empty()) {
                matAssetKey = AssetKeys::KeyOf(mesh.materialAssetName);
                matKeyExt.sType = REMIXAPI_STRUCT_TYPE_ASSET_KEY_EXT;
                matKeyExt.pNext = matInfo.pNext;
                matKeyExt.key = matAssetKey;
                matKeyExt.assetName = mesh.materialAssetName.c_str();
                matInfo.pNext = &matKeyExt;
            }

            remixapi_MaterialHandle newHandle = nullptr;
            Resolvers::Trace::SetStep(Resolvers::Trace::kSubmit_BeforeMaterialCreate);
            remixapi_ErrorCode matStatus = REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
            const int matGuard = RemixCallGuarded("CreateMaterial(submit)", [&] {
                matStatus = api->CreateMaterial(&matInfo, &newHandle);
            });
            Resolvers::Trace::SetStep(Resolvers::Trace::kSubmit_AfterMaterialCreate);
            if (matGuard != 0 || matStatus != REMIXAPI_ERROR_CODE_SUCCESS || !newHandle) {
                _MESSAGE("FO4RemixPlugin: [SubmitDrawable] Failed to create material 0x%llX "
                         "(guard %d, error %d)",
                         (unsigned long long)matHash, matGuard, (int)matStatus);
                return false;
            }

            // Hash-valued handle: cancel any not-yet-drained deferred
            // destroy of this same material (see CancelParkedHandle).
            CancelParkedHandle(g_pendingDestroys.materials, newHandle);
            g_materialCache[matHash] = { newHandle, 1, Diagnostics::CurrentFrameIndex(), matAssetKey };
            if (matAssetKey != 0) AssetKeys::NoteMaterial(matAssetKey, mesh.materialAssetName, matHash);
            matHandle = newHandle;
        }
    }
    return true;
    };
    uint64_t matHash = 0;
    remixapi_MaterialHandle matHandle = nullptr;
    if (!acquireMaterial(mesh.diffuseTextureHash, roughnessH, matHash, matHandle)) {
        DecrementTextureRefs(inst.textureHashes);
        return SubmitStatus::kFailed;
    }
    // The materials of the other parts. A part whose maps or material fail is
    // drawn with the mesh's own, never left out.
    std::vector<remixapi_MaterialHandle> partMaterials;
    if (hasParts) {
        for (const ExtractedMesh::RowPart& part : mesh.rowParts) {
            uint64_t partHash = 0;
            remixapi_MaterialHandle partHandle = nullptr;
            const uint64_t partRough = loaded(part.roughnessTextureHash) ? part.roughnessTextureHash : 0;
            if (part.diffuseTextureHash != 0 && loaded(part.diffuseTextureHash) &&
                acquireMaterial(part.diffuseTextureHash, partRough, partHash, partHandle) && partHandle) {
                inst.partMaterialHashes.push_back(partHash);
                partMaterials.push_back(partHandle);
            } else {
                partMaterials.push_back(matHandle);
            }
        }
    }
    const auto dropMaterialRefs = [&]() {
        DecrementMaterialRef(matHash);
        for (uint64_t h : inst.partMaterialHashes) DecrementMaterialRef(h);
    };
    inst.materialHash = matHash;

    // ---- Mesh handle (shared via g_meshCache) ----
    // Build cache key. When GpuInstancing is disabled, slot the drawable hash
    // into contentHash so each drawable gets its own cache entry (no sharing,
    // preserving pre-instancing behavior). When enabled, contentHash is a
    // byte-stable hash over (vertices, indices), so identical NIF instances
    // with identical materials share a single cached handle.
    MeshCacheKey meshKey{};
    // The vertex part of the content hash, computed at most once: the content
    // key below and the v-next path's check both use it.
    uint64_t vertexHash = 0;
    bool haveVertexHash = false;
    auto vertexHashOnce = [&]() {
        if (!haveVertexHash) {
            vertexHash = RemixRenderer::VertexContentHash(mesh.vertices);
            haveVertexHash = true;
        }
        return vertexHash;
    };
    auto contentHashOf = [&]() { return ContentHashFromVertexHash(mesh, vertexHashOnce()); };
    // Skinned meshes never share a handle across drawables: the runtime
    // re-skins a mesh's geometry against its instance's bone set (boneHash-
    // keyed, rtx_scene_manager.cpp:351), so two actors on one handle would
    // fight over the same skinned BLAS. Key by drawable hash instead.
    // Particle systems likewise: each refreshes its own geometry every frame.
    // Animated-alpha meshes too: each carries its own live alpha state, and
    // a shared mesh would put two dissolve stages in one bucket.
    // [Foliage] WindAnimation trees too: each sways with its own phase.
    const bool privateMesh = mesh.hasSkinning || mesh.isParticleSystem || mesh.animatedAlpha ||
                             mesh.falloffPerVertex || mesh.fxLive || mesh.windTree;
    meshKey.contentHash  = privateMesh
        ? hash
        : (g_config.gpuInstancingEnabled ? contentHashOf() : hash);
    // Sharing scope (merge sub-meshes with MergeShareSubMeshes off): identical
    // content from another scope gets its own mesh and bucket.
    if (!privateMesh && g_config.gpuInstancingEnabled && mesh.shareScope != 0) {
        meshKey.contentHash = HashBytes(&mesh.shareScope, sizeof(mesh.shareScope),
                                        meshKey.contentHash);
    }
    // A rebuild with new triangles (geometryChanged) under a drawable-keyed
    // mesh would hit the old cache entry: key it by content too, still
    // private to this drawable.
    if (mesh.geometryChanged && meshKey.contentHash == hash) {
        meshKey.contentHash = contentHashOf() ^ hash;
    }
    meshKey.materialHash = matHash;

    // [Materials] PerInstanceMaterial (pipeline redesign phase 5): plain
    // static drawables key the mesh by geometry only and carry the material
    // on the instance, so one mesh / runtime geometry copy / BLAS serves every
    // material variant of the same shape. Kept on the old key: skinned
    // (per-drawable meshes), merged / precombined shapes (kit-piece sharing
    // is the scattered-buildings suspect), scoped sharing, water and glass
    // (translucent, their own bucket rules), material-less meshes, and a
    // disabled or missing runtime export.
    const bool perInstanceMaterial =
        g_config.perInstanceMaterial && g_config.gpuInstancingEnabled &&
        RemixAPI::SupportsInstanceMaterialOverride() &&
        matHandle != nullptr && !mesh.hasSkinning && !mesh.isMergedShape &&
        !mesh.composedTransform && mesh.shareScope == 0 && !mesh.isWater && !mesh.isGlass &&
        !mesh.isParticleSystem && !mesh.animatedAlpha && !mesh.windTree && !hasParts;
    if (perInstanceMaterial) {
        meshKey.materialHash = kGeometryOnlyMaterialKey;
    }

    // [Replacements] StableMeshKeys: the key replacements (mesh_<KEY>) and
    // captures use. The handle the key replaces is its alias, so
    // replacements made against it keep matching. The key is folded into the
    // cache key: one handle carries one key, so which drawable created a
    // shared mesh never decides its key.
    uint64_t meshAssetKey = 0, meshAssetAlias = 0;
    std::string meshAssetName;
    if (g_config.stableMeshKeys && !privateMesh && !mesh.isWater) {
        meshAssetName = !mesh.meshAssetName.empty() ? mesh.meshAssetName
                                                    : AssetKeys::GeometryName(contentHashOf());
        meshAssetKey = AssetKeys::KeyOf(meshAssetName);
        meshAssetAlias = RuntimeMeshHashOf(meshKey);
        meshKey.contentHash = HashBytes(&meshAssetKey, sizeof(meshAssetKey), meshKey.contentHash);
    }
    // The same geometry with other parts, or with parts of another colour, is
    // another mesh. The key and its alias above stay those of the whole shape.
    if (hasParts) {
        meshKey.contentHash = HashBytes(mesh.trianglePart.data(), mesh.trianglePart.size(), meshKey.contentHash);
        meshKey.contentHash = HashBytes(partMaterials.data(), partMaterials.size() * sizeof(partMaterials[0]),
                                        meshKey.contentHash);
    }
    // [Materials] SeparatePlates: only the switched-off mesh gets a key of its own, so the usual keys stay.
    const bool separatePlates = !mesh.hasSkinning && !mesh.isParticleSystem && !mesh.isEffect && !mesh.isDecal &&
        !mesh.isWater && !mesh.isGlass && !mesh.windTree && !mesh.gameMovesVertices;
    if (separatePlates && !g_config.separatePlates) meshKey.contentHash ^= 0x504C415445530000ULL;  // 'PLATES'
    remixapi_AssetKeyEXT meshKeyExt = {};
    if (meshAssetKey != 0) {
        meshKeyExt.sType = REMIXAPI_STRUCT_TYPE_ASSET_KEY_EXT;
        meshKeyExt.key = meshAssetKey;
        meshKeyExt.aliases_values = &meshAssetAlias;
        meshKeyExt.aliases_count = 1;
        meshKeyExt.assetName = meshAssetName.c_str();
    }
    void* const meshKeyChain = meshAssetKey != 0 ? &meshKeyExt : nullptr;

    remixapi_MeshHandle meshHandle = nullptr;
    auto cacheIt = g_meshCache.find(meshKey);
    if (cacheIt != g_meshCache.end()) {
        cacheIt->second.refCount++;
        if (perInstanceMaterial) MatOverrideAddRef(cacheIt->second, matHash);
        meshHandle = cacheIt->second.handle;
        if (cacheIt->second.hasBounds) {
            memcpy(inst.boundMin, cacheIt->second.boundMin, sizeof(inst.boundMin));
            memcpy(inst.boundMax, cacheIt->second.boundMax, sizeof(inst.boundMax));
            inst.hasBounds = true;
        }
    } else {
        // Cache miss -- create a new Remix mesh handle. The runtime stores the
        // surface material on this immutable, hash-valued handle, so hash the
        // complete (geometry, material) key rather than geometry alone. The
        // derived value is deterministic, so each full key keeps a stable
        // runtime identity instead of aliasing whichever variant arrived first.
        // [PluginMesh]: this mesh's CPU time from here to the cached handle.
        const uint64_t meshT0 = PerfLog::Enabled() ? PerfLog::NowNs() : 0;
        // Thin plates whose back lies a hair in front of their front (plate_order.h).
        std::vector<remixapi_HardcodedVertex> plateVertices;
        if (separatePlates && g_config.separatePlates) {
            static std::atomic<uint64_t> s_meshes{ 0 }, s_changed{ 0 }, s_ns{ 0 };
            const uint64_t t0 = PerfLog::NowNs();
            plateVertices = mesh.vertices;
            const size_t moved = PlateOrder::Separate(plateVertices, mesh.indices);
            if (moved == 0) plateVertices.clear();
            const uint64_t changed = moved ? ++s_changed : s_changed.load();
            const uint64_t ns = s_ns += PerfLog::NowNs() - t0;
            const uint64_t meshes = ++s_meshes;
            if ((moved && changed <= 16) || meshes % 5000 == 0) {
                _MESSAGE("FO4RemixPlugin: [Plates] %s: %zu of %zu vertices moved; %llu of %llu meshes so far, %.1f ms",
                         mesh.debugName, moved, mesh.vertices.size(), (unsigned long long)changed,
                         (unsigned long long)meshes, (double)ns / 1e6);
            }
        }
        const std::vector<remixapi_HardcodedVertex>& meshVertices = plateVertices.empty() ? mesh.vertices : plateVertices;
        const std::vector<uint32_t>& meshIndices = mesh.indices;
        const uint64_t runtimeMeshHash = RuntimeMeshHashOf(meshKey);
        // Garbage positions draw as sheets across the view: not sent, and
        // the drawable is retried like any failed create.
        if (!CheckMeshPositions(mesh.isParticleSystem ? "submit(particlePlaceholder)"
                                    : mesh.isEffect ? "submit(effect)"
                                    : mesh.hasSkinning ? "submit(skinned)" : "submit",
                                hash, mesh.debugName, mesh.debugTexture, mesh.diffuseTextureHash,
                                meshVertices.data(), (uint32_t)meshVertices.size())) {
            DecrementTextureRefs(inst.textureHashes);
            dropMaterialRefs();
            return SubmitStatus::kFailed;
        }
        // A geometry-only mesh carries no material of its own: every
        // instance names one through the override, and a baked handle would
        // dangle once its creator's material is destroyed.
        const remixapi_MaterialHandle surfaceMaterial = perInstanceMaterial ? nullptr : matHandle;

        // No bounds for particle systems: the placeholder geometry says
        // nothing about where the refreshed quads will be. O(verts) min/max,
        // once per unique mesh. Computed before the create because the v-next
        // path hands them to the runtime.
        const bool wantBounds = !mesh.hasSkinning && !mesh.isParticleSystem;
        float mn[3] = {  3.4e38f,  3.4e38f,  3.4e38f };
        float mx[3] = { -3.4e38f, -3.4e38f, -3.4e38f };
        if (wantBounds) {
            for (const remixapi_HardcodedVertex& v : meshVertices) {
                for (int i = 0; i < 3; ++i) {
                    mn[i] = (std::min)(mn[i], v.position[i]);
                    mx[i] = (std::max)(mx[i], v.position[i]);
                }
            }
        }

        Resolvers::Trace::SetStep(Resolvers::Trace::kSubmit_BeforeMeshCreate);
        remixapi_ErrorCode meshStatus = REMIXAPI_ERROR_CODE_GENERAL_FAILURE;
        int meshGuard = 0;
        uint64_t vnextBytes = 0;
        // v-next mesh path first: the engine's own records, decoded on the
        // GPU, under the same hash. Any miss falls through to CreateMesh.
        // [Foliage] WindAnimation trees keep the CreateMesh path: the runtime
        // deforms the rest pose from the vertices (alpha = wind weight).
        const bool vnextMesh = wantBounds && mesh.engineSource && RemixAPI::UseVNextMeshes() &&
            !mesh.windTree && !hasParts && plateVertices.empty() && !meshVertices.empty() &&
            TryCreateMeshFromEngineBuffers(api, mesh, vertexHashOnce(), runtimeMeshHash, surfaceMaterial,
                                           mn, mx, meshKeyChain, &meshHandle, &vnextBytes);
        if (vnextMesh) {
            meshStatus = REMIXAPI_ERROR_CODE_SUCCESS;
        } else {
            meshHandle = nullptr;
            remixapi_MeshInfoSurfaceTriangles surface = {};
            surface.vertices_values = meshVertices.data();
            surface.vertices_count  = (uint32_t)meshVertices.size();
            surface.indices_values  = meshIndices.empty() ? nullptr : meshIndices.data();
            surface.indices_count   = (uint32_t)meshIndices.size();
            surface.skinning_hasvalue = 0;
            if (mesh.hasSkinning &&
                mesh.blendWeights.size() == mesh.vertices.size() * 4 &&
                mesh.blendIndices.size() == mesh.vertices.size() * 4) {
                // 4-bone rigid layout (FO4 VB: 4x f16 weights + 4x u8 indices,
                // widened at parse). The runtime packs indices back to bytes and
                // GPU-skins in object space; per-frame bone sets arrive via the
                // InstanceInfoBoneTransformsEXT chain in OnFrame.
                surface.skinning_hasvalue = 1;
                surface.skinning_value.bonesPerVertex      = 4;
                surface.skinning_value.blendWeights_values = mesh.blendWeights.data();
                surface.skinning_value.blendWeights_count  = (uint32_t)mesh.blendWeights.size();
                surface.skinning_value.blendIndices_values = mesh.blendIndices.data();
                surface.skinning_value.blendIndices_count  = (uint32_t)mesh.blendIndices.size();
            }
            surface.material = surfaceMaterial;

            // [Materials] PaletteRowsPerPart: a surface per part, each with its
            // own vertices and material.
            struct PartGeometry {
                std::vector<remixapi_HardcodedVertex> vertices;
                std::vector<uint32_t> indices, blendIndices;
                std::vector<float> blendWeights;
            };
            std::vector<PartGeometry> partGeometry;
            std::vector<remixapi_MeshInfoSurfaceTriangles> partSurfaces;
            if (hasParts) {
                partGeometry.resize(mesh.rowParts.size() + 1);
                std::vector<uint32_t> from;
                for (size_t k = 0; k < partGeometry.size(); ++k) {
                    PartGeometry& g = partGeometry[k];
                    PaletteRowGroups::TakePart(meshIndices.data(), meshIndices.size(), mesh.trianglePart, (uint8_t)k,
                                               meshVertices.size(), from, g.indices);
                    if (g.indices.empty()) continue;
                    g.vertices.reserve(from.size());
                    for (uint32_t v : from) g.vertices.push_back(meshVertices[v]);
                    remixapi_MeshInfoSurfaceTriangles part = surface;
                    part.vertices_values = g.vertices.data();
                    part.vertices_count  = (uint32_t)g.vertices.size();
                    part.indices_values  = g.indices.data();
                    part.indices_count   = (uint32_t)g.indices.size();
                    part.material        = k == 0 ? surfaceMaterial : partMaterials[k - 1];
                    if (surface.skinning_hasvalue) {
                        g.blendWeights.reserve(from.size() * 4);
                        g.blendIndices.reserve(from.size() * 4);
                        for (uint32_t v : from) {
                            g.blendWeights.insert(g.blendWeights.end(), mesh.blendWeights.begin() + (size_t)v * 4,
                                                  mesh.blendWeights.begin() + (size_t)v * 4 + 4);
                            g.blendIndices.insert(g.blendIndices.end(), mesh.blendIndices.begin() + (size_t)v * 4,
                                                  mesh.blendIndices.begin() + (size_t)v * 4 + 4);
                        }
                        part.skinning_value.blendWeights_values = g.blendWeights.data();
                        part.skinning_value.blendWeights_count  = (uint32_t)g.blendWeights.size();
                        part.skinning_value.blendIndices_values = g.blendIndices.data();
                        part.skinning_value.blendIndices_count  = (uint32_t)g.blendIndices.size();
                    }
                    partSurfaces.push_back(part);
                }
            }

            remixapi_MeshInfo meshInfo = {};
            meshInfo.sType = REMIXAPI_STRUCT_TYPE_MESH_INFO;
            meshInfo.pNext = meshKeyChain;
            meshInfo.hash = runtimeMeshHash;
            meshInfo.surfaces_values = partSurfaces.empty() ? &surface : partSurfaces.data();
            meshInfo.surfaces_count  = partSurfaces.empty() ? 1u : (uint32_t)partSurfaces.size();

            // CreateMeshBatched, NOT CreateMesh (2026-07-12, the four-crash
            // night's root fix). The synchronous CreateMesh EmitCs's onto the
            // device's CS chunk from THIS (game) thread under only the API
            // bridge's s_mutex, while the Remix thread's Present flushes that
            // same chunk under only the device lock -- two different locks, no
            // exclusion, and the chunk pointer is momentarily null mid-swap
            // inside the flush (dump-proven: AV in DxvkCsChunk::push,
            // dxvk_cs.h:171, this=null, caller rtx_remix_api.cpp:1142).
            // CreateMeshBatched copies the surfaces into runtime-owned storage
            // and queues them under s_mutex; the render thread materializes
            // pending creates at its next DrawInstance/Present, so the game
            // thread never touches the CS chunk at all. Handle semantics are
            // identical (caller hash cast). Fallback kept for older runtimes.
            const bool haveBatched = api->CreateMeshBatched != nullptr;
            meshGuard = RemixCallGuarded(
                haveBatched ? "CreateMeshBatched(submit)" : "CreateMesh(submit)", [&] {
                meshStatus = haveBatched
                    ? api->CreateMeshBatched(&meshInfo, &meshHandle)
                    : api->CreateMesh(&meshInfo, &meshHandle);
            });
        }
        Resolvers::Trace::SetStep(Resolvers::Trace::kSubmit_AfterMeshCreate);
        if (meshGuard != 0 || meshStatus != REMIXAPI_ERROR_CODE_SUCCESS || !meshHandle) {
            _MESSAGE("FO4RemixPlugin: [SubmitDrawable] Failed to create mesh content=0x%llX "
                     "mat=0x%llX (guard %d, error %d)",
                     (unsigned long long)meshKey.contentHash,
                     (unsigned long long)meshKey.materialHash,
                     meshGuard, (int)meshStatus);
            DecrementTextureRefs(inst.textureHashes);
            dropMaterialRefs();
            return SubmitStatus::kFailed;
        }

        // Hash-valued handle: cancel any not-yet-drained deferred destroy
        // of this same content (see CancelParkedHandle).
        CancelParkedHandle(g_pendingDestroys.meshes, meshHandle);
        MeshRef ref{};
        ref.handle   = meshHandle;
        ref.refCount = 1;
        if (wantBounds) {
            memcpy(ref.boundMin, mn, sizeof(mn));
            memcpy(ref.boundMax, mx, sizeof(mx));
            ref.hasBounds = true;
            // Retain a mesh-local positions + index copy for the Hi-Z occlusion
            // rasterizer, but only for meshes large enough to be worthwhile
            // occluders (bounds the memory + per-frame raster cost). Whether a
            // given instance is actually USED as an occluder is decided per
            // frame in OnFrame (must also be proven static + opaque). Gated on
            // HzbCull so there is zero cost when the feature is off.
            if (g_config.cullingHzbEnabled && !mesh.isEffect && !meshIndices.empty() &&
                !meshVertices.empty()) {
                const float maxDim = (std::max)(mx[0] - mn[0],
                    (std::max)(mx[1] - mn[1], mx[2] - mn[2]));
                if (maxDim >= g_config.cullingHzbOccluderMinSize) {
                    auto geom = std::make_shared<OccluderGeom>();
                    geom->positions.resize(meshVertices.size() * 3);
                    for (size_t vi = 0; vi < meshVertices.size(); ++vi) {
                        geom->positions[vi * 3 + 0] = meshVertices[vi].position[0];
                        geom->positions[vi * 3 + 1] = meshVertices[vi].position[1];
                        geom->positions[vi * 3 + 2] = meshVertices[vi].position[2];
                    }
                    geom->indices = meshIndices;
                    ref.occluderGeom = std::move(geom);
                }
            }
        }
        if (ref.hasBounds) {
            memcpy(inst.boundMin, ref.boundMin, sizeof(inst.boundMin));
            memcpy(inst.boundMax, ref.boundMax, sizeof(inst.boundMax));
            inst.hasBounds = true;
        }
        ref.assetKey = meshAssetKey;
        if (meshAssetKey != 0) AssetKeys::NoteMesh(meshAssetKey, meshAssetName, runtimeMeshHash, meshAssetAlias);
        MeshRef& placedRef = (g_meshCache[meshKey] = std::move(ref));
        if (perInstanceMaterial) {
            ++g_matOverrideMeshes;
            MatOverrideAddRef(placedRef, matHash);
        }
        const uint64_t runtimeBytes = vnextMesh
            ? vnextBytes
            : meshVertices.size() * sizeof(remixapi_HardcodedVertex) +
              meshIndices.size() * sizeof(uint32_t) +
              mesh.blendWeights.size() * sizeof(float) +
              mesh.blendIndices.size() * sizeof(uint32_t);
        g_uploadBytesTick.fetch_add(runtimeBytes, std::memory_order_relaxed);
        if (meshT0) {
            PerfLog::AddMeshCreate(vnextMesh ? PerfLog::MeshPath::VNext : PerfLog::MeshPath::CreateMesh,
                                   PerfLog::NowNs() - meshT0, runtimeBytes);
        }
    }

    inst.meshHandle     = meshHandle;
    inst.meshCacheKey   = meshKey;
    inst.overrideMaterial = perInstanceMaterial ? matHandle : nullptr;
    inst.lastDrawnFrame = Diagnostics::CurrentFrameIndex();
    if (inst.firstFrame == 0) inst.firstFrame = inst.lastDrawnFrame; // occluder min-age gate

    // Save the world transform; the OnFrame draw loop reads it back per-frame.
    // Resolver-provided in row-major 3x4 layout matching remixapi_Transform.matrix.
    memcpy(inst.worldTransform, mesh.worldTransform, sizeof(inst.worldTransform));

    // Worldspace LOD chunk metadata for the OnFrame spatial filter.
    inst.isLODChunk   = mesh.isLODChunk;
    inst.chunkOriginX = mesh.chunkOriginX;
    inst.chunkOriginY = mesh.chunkOriginY;
    inst.chunkExtent  = mesh.chunkExtent;
    inst.isWater      = mesh.isWater;
    inst.isGlass      = mesh.isGlass;
    inst.isViewModel  = mesh.isViewModel;
    inst.isSightReticle = mesh.isSightReticle;
    inst.isSightGlass   = mesh.isSightGlass;
    inst.hasFalloff         = mesh.hasFalloff;
    inst.falloffNormalValid = false;
    memcpy(inst.falloff, mesh.falloff, sizeof(inst.falloff));
    if (mesh.hasFalloff) {
        double n[3] = { 0.0, 0.0, 0.0 };
        const size_t vc = mesh.vertices.size();
        for (size_t i = 0; i + 2 < mesh.indices.size(); i += 3) {
            const uint32_t a = mesh.indices[i], b = mesh.indices[i + 1], c = mesh.indices[i + 2];
            if (a >= vc || b >= vc || c >= vc) continue;
            const float* pa = mesh.vertices[a].position;
            const float* pb = mesh.vertices[b].position;
            const float* pc = mesh.vertices[c].position;
            const double e1[3] = { pb[0] - pa[0], pb[1] - pa[1], pb[2] - pa[2] };
            const double e2[3] = { pc[0] - pa[0], pc[1] - pa[1], pc[2] - pa[2] };
            n[0] += e1[1] * e2[2] - e1[2] * e2[1];
            n[1] += e1[2] * e2[0] - e1[0] * e2[2];
            n[2] += e1[0] * e2[1] - e1[1] * e2[0];
        }
        const double len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
        if (len > 1e-12) {
            for (int k = 0; k < 3; ++k) inst.falloffNormal[k] = (float)(n[k] / len);
            inst.falloffNormalValid = true;
        }
    }
    inst.isActorAttached = mesh.isActorAttached;
    inst.composedTransform = mesh.composedTransform;

    // Occlusion key (2026-07-21): fold the engine IB identity into the same
    // hash DrawCapture stamps on the draw side. 0 stays 0 (exempt).
    inst.engineIbKey  = DrawCapture::EngineIbKey(
        reinterpret_cast<const void*>(mesh.engineIbPtr), mesh.engineIbOffset);

    // Alpha-blend + alpha-test state for the OnFrame InstanceInfoBlendEXT
    // chain (only consumed when alphaBlendEnabled=true; the material was
    // built with useDrawCallAlphaState=1 in that case so the per-instance
    // state is the source of truth).
    inst.alphaBlendEnabled    = mesh.alphaBlendEnabled;
    inst.fxVertexRefresh      = mesh.falloffPerVertex || mesh.fxLive;
    inst.srcColorBlendFactor  = mesh.srcColorBlendFactor;
    inst.dstColorBlendFactor  = mesh.dstColorBlendFactor;
    inst.alphaTestEnabled     = mesh.alphaTestEnabled;
    inst.alphaTestType        = mesh.alphaTestType;
    inst.alphaTestRef         = mesh.alphaTestRef;

    // Decal tag for the OnFrame DECAL_STATIC categoryFlag.
    inst.isDecal              = mesh.isDecal;
    inst.isHairCard           = mesh.isHairCard;
    inst.vertexAlphaModulate     = mesh.vertexAlphaModulate;
    inst.vertexAlphaOnly         = mesh.vertexAlphaOnly;
    inst.ignoreOpacityMicromap   = mesh.ignoreOpacityMicromap;
    inst.isTwoSided           = mesh.isTwoSided;
    inst.extraInstances       = mesh.extraInstances;
    inst.isSkinned            = mesh.hasSkinning;
    inst.isEffect             = mesh.isEffect;
    inst.glowSheet            = mesh.glowSheet;
    inst.addedSoft            = mesh.addedSoft;
    inst.softDepth            = mesh.softDepth;
    inst.windAnimated         = mesh.windTree;
    std::memcpy(inst.windTreeParams, mesh.windTreeParams, sizeof(inst.windTreeParams));
    inst.grassWind            = mesh.grassWind;
    std::memcpy(inst.grassWindWeight, mesh.grassWindWeight, sizeof(inst.grassWindWeight));
    inst.grassBlockSum        = mesh.grassBlockSum;
    inst.isParticleSystem     = mesh.isParticleSystem;
    inst.animatedAlpha        = mesh.animatedAlpha;

    // In-place replacement (2026-07-18 live-texture refresh): a shadow
    // re-resolve re-submits an ALREADY-SUBMITTED hash with fresh handles.
    // Release the outgoing instance's cache refcounts NOW -- after the new
    // handles were created above, so shared textures (unchanged normal/
    // roughness maps) keep refcount >= 1 straight through the swap and are
    // never destroyed+re-uploaded. The freed per-generation handles (old
    // screen texture, its material, its mesh) go to the eager park list:
    // they turn over every refresh period and would blow past the deferred-
    // drain valve (2.4MB VRAM each) if parked with the rest. Bone tracking
    // is NOT dropped -- the resolver re-registered it during the shadow
    // resolve.
    if (auto oldIt = g_drawables.find(hash); oldIt != g_drawables.end()) {
        // Carry the per-instance runtime state the submit cannot rebuild:
        // a skinned instance with no bone set is held off-screen until the
        // next bone queue lands, and the animation/age flags gate Hi-Z
        // occluder eligibility.
        const DrawableInstance& old = oldIt->second;
        if (inst.isSkinned && old.isSkinned) {
            inst.boneTransforms = old.boneTransforms;
            memcpy(inst.boneAnchor, old.boneAnchor, sizeof(inst.boneAnchor));
            inst.boneRevision = ++g_lastBoneRevision;  // for another mesh now: send it again
        }
        inst.everAnimated = old.everAnimated;
        if (old.firstFrame != 0) inst.firstFrame = old.firstFrame;
        // LOD chunk verdicts carry over (an object-LOD segment rebuild swaps
        // the mesh of a chunk whose visibility did not change).
        inst.lodHidden    = old.lodHidden;
        inst.lodNotDrawnHeld = old.lodNotDrawnHeld;
        inst.lodDrawnInit    = old.lodDrawnInit;
        inst.chunkVisible = old.chunkVisible;
        ReleaseDrawableRefsLocked(hash);
    }

    // A face: new positions go out with the rest of the mesh as it is here.
    if (g_config.liveFaces && mesh.gameMovesVertices && mesh.hasSkinning) {
        g_sentShapes.insert_or_assign(hash, SentShape(mesh));
    }
    if (mesh.falloffPerVertex || mesh.fxLive) {
        FalloffMeshData fm;
        fm.indices  = mesh.indices;
        fm.base     = mesh.vertices;
        fm.vertices = mesh.vertices;
        fm.hasFalloff = mesh.falloffPerVertex;
        memcpy(fm.falloff, mesh.falloff, sizeof(fm.falloff));
        fm.live      = mesh.fxLive;
        fm.liveColor = mesh.fxLiveColor;
        memcpy(fm.color, mesh.fxColor, sizeof(fm.color));
        fm.scale = mesh.fxScale;
        strncpy_s(fm.name, mesh.debugName, _TRUNCATE);
        if (mesh.fxLive) {
            fm.rawUv.resize(mesh.vertices.size() * 2);
            const float su = mesh.fxUvScale[0] != 0.0f ? mesh.fxUvScale[0] : 1.0f;
            const float sv = mesh.fxUvScale[1] != 0.0f ? mesh.fxUvScale[1] : 1.0f;
            for (size_t i = 0; i < mesh.vertices.size(); ++i) {
                fm.rawUv[i * 2]     = (mesh.vertices[i].texcoord[0] - mesh.fxUvOffset[0]) / su;
                fm.rawUv[i * 2 + 1] = (mesh.vertices[i].texcoord[1] - mesh.fxUvOffset[1]) / sv;
            }
        }
        g_falloffMeshData[hash] = std::move(fm);
    }
    if (mesh.windTree) {
        WindMeshData wm;
        wm.vertexCount = (uint32_t)mesh.vertices.size();
        g_windMeshData[hash] = wm;
    }
    if (mesh.isParticleSystem) {
        ParticleMeshData pm;
        pm.indices  = mesh.indices;
        pm.vertices = mesh.vertices;
        pm.capacity = mesh.particleCapacity;
        ParticleRoute::System route;
        route.alphaBlend = mesh.alphaBlendEnabled;
        route.srcBlend = mesh.srcColorBlendFactor;
        route.dstBlend = mesh.dstColorBlendFactor;
        route.emissiveIntensity = mesh.emissiveIntensity;
        route.viewModel = mesh.isViewModel;
        route.textureHash = mesh.diffuseTextureHash;
        pm.routeClass = ParticleRoute::Classify(route);
        pm.textureHash = mesh.diffuseTextureHash;
        // The albedo the material reads: a plain upload, or the one the
        // runtime made (the same made hash as the material's mapping above).
        {
            auto tIt = g_textureHandles.find(mesh.diffuseTextureHash);
            const AlbedoMapping* map = tIt != g_textureHandles.end() ? tIt->second.albedoMapping.get() : nullptr;
            ParticleRoute::AlbedoSource src;
            src.diffuseHash = mesh.diffuseTextureHash;
            src.mapped = map != nullptr;
            src.palette = map && map->paletteHash != 0;
            src.bandsHash = (src.palette && mesh.paletteBands > 1 && RemixAPI::SupportsMappedPaletteBands())
                ? ::Effects::PaletteBandsHash(mesh.diffuseTextureHash, mesh.paletteBands) : 0;
            pm.rasterTexture = ParticleRoute::RasterTexture(src);
            pm.rasterMapped = src.mapped;
        }
        pm.skyLit = mesh.skyLitParticle;
        pm.playerOwned = mesh.playerOwned;
        pm.wrapU = mesh.wrapU;
        pm.wrapV = mesh.wrapV;
        g_particleMeshData[hash] = std::move(pm);
    }
    DrawableInstance& placed = g_drawables[hash];
    placed = std::move(inst);
    SceneAdd(placed);
    return SubmitStatus::kQueued;
    } catch (const std::exception& e) {
        int n = g_cxxLogCount_SubmitDrawable.fetch_add(1, std::memory_order_relaxed);
        if (n < kCxxLogCap) {
            _MESSAGE("FO4RemixPlugin: [SubmitDrawable] C++ exception #%d hash=0x%llX what=%s",
                     n, (unsigned long long)hash, e.what());
        }
        return SubmitStatus::kFailed;
    } catch (...) {
        int n = g_cxxLogCount_SubmitDrawable.fetch_add(1, std::memory_order_relaxed);
        if (n < kCxxLogCap) {
            _MESSAGE("FO4RemixPlugin: [SubmitDrawable] unknown C++ exception #%d hash=0x%llX",
                     n, (unsigned long long)hash);
        }
        return SubmitStatus::kFailed;
    }
}

}  // namespace detail
}  // namespace RemixRenderer

// ForceReplaceScope: per thread, so a scope on the game thread never marks a
// submit queued elsewhere. Nests (restores the outer value).
static thread_local bool t_forceReplace = false;

RemixRenderer::ForceReplaceScope::ForceReplaceScope() : m_prev(t_forceReplace) {
    t_forceReplace = true;
}

RemixRenderer::ForceReplaceScope::~ForceReplaceScope() {
    t_forceReplace = m_prev;
}

RemixRenderer::SubmitStatus RemixRenderer::QueueDrawable(
        uint64_t hash,
        ExtractedMesh mesh,
        TextureSupply newTextures) {
    if (t_forceReplace) mesh.forceReplace = true;
    ProjectedDecals::NoteSurface(hash, mesh);
    SceneOp op;
    op.kind = SceneOp::Kind::Submit;
    op.hash = hash;
    op.bytes = mesh.vertices.size() * sizeof(remixapi_HardcodedVertex)
             + mesh.indices.size() * sizeof(uint32_t)
             + mesh.blendWeights.size() * sizeof(float)
             + mesh.blendIndices.size() * sizeof(uint32_t);
    for (const auto& tex : newTextures) {
        if (tex) op.bytes += tex->pixels.size();
    }
    op.mesh     = std::move(mesh);
    op.textures = std::move(newTextures);

    g_uploadBytesTick.fetch_add(op.bytes, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(g_sceneOpMutex);
        g_sceneOps.push_back(std::move(op));
    }
    return SubmitStatus::kQueued;
}
