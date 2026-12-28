#pragma once

// Internal declarations shared by the RemixRenderer translation units
// (remix_renderer*.cpp). Not for use outside them: RemixRenderer::detail
// is the old file-static surface of remix_renderer.cpp. State is defined
// once (remix_renderer_state.cpp / the part that owns it) and declared
// extern here.

#include "perf_log.h"
#include "plugin_stats.h"     // Statistics panel: per-frame submission, OnFrame time, Remix VRAM
#include "remix_renderer.h"
#include "effects.h"
#include "effect_step.h"       // [Effects] SkipBelowPixels
#include "loading_menu_watch.h"  // WorldActive ([Effects] outside the world)
#include "config.h"
#include "crash_diag.h"
#include "remix_api.h"
#include "window_manager.h"
#include "fo4_diagnostics.h"
#include "fo4_tracy.h"
#include "resolve_timing.h"   // [ResolveSlow] HasTextureHandle timing
#include "present_hook.h"     // GetVramBudgetSnapshot (pressure-tightened LRU grace)
#include "draw_capture.h"     // EngineIbKey + SnapshotVisible (occlusion cull)
#include "frame_snapshot.h"   // DrawRecord/FrameSnapshot (lock-free draw loop)
#include "hzb_occlusion.h"    // CPU Hi-Z per-item occlusion (HzbCull)
#include "semantic_capture.h"
#include "skinned_meshes.h"
#include "mesh_override.h"     // [Foliage] MeshOverrides summary
#include "asset_keys.h"        // [Replacements] stable asset keys
#include "particle_route.h"    // [Effects] RasterSmoke routes
#include "light_record.h"      // LightRecord, DeriveLightRecord, FillLightInfo
#include "resolvers/lighting_static.h"  // Trace::SetStep + Trace::Step constants
#include "remix/remix_c.h"
#include "f4se_common/f4se_version.h"
#include "f4se/PluginAPI.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>    // sinf/cosf/tanf/atanf (OnFrame frustum-cull plane build)
#include <cstring>
#include <memory>   // shared_ptr (occluder geometry lifetime tied to MeshRef)
#include <mutex>
#include <vector>
#include <algorithm>
#include <unordered_map>
#include <unordered_set>
#include <xmmintrin.h>   // _mm_prefetch (LOD-chunk verdict pass)
#include <string>
#include <d3d11.h>
#include <excpt.h>  // EXCEPTION_EXECUTE_HANDLER for SEH wrappers below
#include <DbgHelp.h>  // MiniDumpWriteDump (guard-filter faulting-context dumps)

namespace RemixRenderer {
namespace detail {

// ---------------------------------------------------------------------------
// Mesh-handle cache key + content hashing
//
// Two drawables can share a Remix mesh handle iff their geometry bytes AND
// their resolved material match. Material participates because dxvk-remix
// bakes the material reference into the mesh at CreateMesh time -- two
// drawables with same content but different materials need separate handles.
// ---------------------------------------------------------------------------
struct MeshCacheKey {
    uint64_t contentHash;
    uint64_t materialHash;
    bool operator==(const MeshCacheKey& o) const noexcept {
        return contentHash == o.contentHash && materialHash == o.materialHash;
    }
};

struct MeshCacheKeyHash {
    size_t operator()(const MeshCacheKey& k) const noexcept {
        return (size_t)(k.contentHash ^ (k.materialHash * 0x9E3779B97F4A7C15ULL));
    }
};

static constexpr int kCxxLogCap = 16;

static constexpr int kRemixGuardLogCap = 32;

// ---------------------------------------------------------------------------
// Scene tracking state
// ---------------------------------------------------------------------------
// Textures are shared across cells (same texture may appear in multiple cells)
// so keep them global with a reference count
struct TextureRef {
    remixapi_TextureHandle handle;
    uint32_t refCount;
    uint64_t lastDrawnFrame = 0;  // Stamped in OnFrame DrawInstance loop;
                                  // read by SweepStaleTextures.
    uint64_t sourceIdentity = 0;  // InPlaceTextureUpgrade: D3D11 resource the
                                  // handle samples (0 = not engine-keyed)
    // [Performance] VNextTextures: the handle holds the blocks the runtime
    // makes this albedo from; a material that names the hash chains the
    // mapping (AlbedoMapping).
    std::shared_ptr<const AlbedoMapping> albedoMapping;
};

// Materials are shared across cells (same texture combo may appear in
// multiple cells) so keep them global with a reference count, similar to
// textures. lastDrawnFrame is stamped in OnFrame when any owner mesh's
// DrawInstance fires; it drives SweepStaleMaterials -- the LEVER that
// actually frees VRAM for shared texture sets, because materials hold
// Rc<DxvkImageView> refs and only their destruction drops those refs.
struct MaterialRef {
    remixapi_MaterialHandle handle;
    uint32_t refCount;
    uint64_t lastDrawnFrame = 0;
    uint64_t assetKey = 0;  // [Replacements] StableMaterialKeys; 0 = none
};

// ---------------------------------------------------------------------------
// [Output] world units and render origin. The one place world-space values
// leave the plugin in FO4 units / absolute coordinates is here: every
// Remix-space point p goes out as s * p - oOut, every Remix-form affine
// [R | t] as [s R | s t - oOut]. s = OutputUnitScale() (session constant),
// oOut = the camera-following render origin in output units, a multiple of
// kOriginGridOut, so it is an exact float. Retained registrations take the
// scale only; the runtime subtracts the origin (DrawRetainedInstances(oOut)).
// Remix-thread only (OnFrame).
// ---------------------------------------------------------------------------
    struct OutputSpace {
        float  s = 1.0f;
        // The render origin in output units, and the same point in Remix space (FO4 units, oOut / s).
        double oOut[3] = { 0.0, 0.0, 0.0 };
        double o[3] = { 0.0, 0.0, 0.0 };
        bool   originValid = false;
        bool   originChanged = false;  // this frame
        // The world camera position exactly as sent to SetupCamera (output
        // units), for anchoring the skinned view model on it.
        bool   camValid = false;
        float  camOut[3] = { 0.0f, 0.0f, 0.0f };

        void Point(const float in[3], float out[3]) const {
            for (int k = 0; k < 3; ++k) out[k] = (float)((double)in[k] * s - oOut[k]);
        }
        // withOrigin false: the absolute (scaled) transform of a retained registration.
        void Affine(const remixapi_Transform& in, remixapi_Transform& out, bool withOrigin) const {
            for (int r = 0; r < 3; ++r) {
                for (int c = 0; c < 3; ++c) out.matrix[r][c] = in.matrix[r][c] * s;
                out.matrix[r][3] = (float)((double)in.matrix[r][3] * s - (withOrigin ? oOut[r] : 0.0));
            }
        }
        // The origin in output units (what the runtime is told). Exact in float.
        void OriginOut(float out[3]) const {
            for (int k = 0; k < 3; ++k) out[k] = (float)oOut[k];
        }
    };

// ---------------------------------------------------------------------------
// Phase 1B: flat per-drawable map, keyed by PassKey/drawable hash.
//
// Flat map keyed by drawable hash (== PassKey from semantic_capture).
// Mutated by SubmitDrawable/ReleaseDrawable on the game thread (via
// SemanticCapture::Tick from hkPresent). Read by OnFrame draw loop on
// the Remix thread. ALL access requires holding g_renderStateMutex.
// ---------------------------------------------------------------------------
    // Bucket key folds the viewmodel flag next to the mesh handle so a
    // mesh shared between a 1P part and a world placement (same weapon
    // lying on a table) can't land in one bucket and mistag the world
    // copy with the VIEW_MODEL category. With CategoryTag off the flag
    // is constant false and bucketing degenerates to the old
    // handle-only behavior.
    // [Materials] PerInstanceMaterial: `material` is the per-instance
    // override (null on the old (geometry, material) meshes), so a bucket
    // stays homogeneous in material exactly as when the material was baked
    // into the mesh handle -- OnFrame reads blend/doubleSided from
    // members[0].
    struct BucketKey {
        remixapi_MeshHandle mesh = nullptr;
        bool vm = false;
        remixapi_MaterialHandle material = nullptr;
        bool operator==(const BucketKey& o) const noexcept {
            return mesh == o.mesh && vm == o.vm && material == o.material;
        }
    };

    struct BucketKeyHash {
        size_t operator()(const BucketKey& k) const noexcept {
            return std::hash<uintptr_t>{}(reinterpret_cast<uintptr_t>(k.mesh))
                 ^ (k.vm ? 0x9E3779B97F4A7C15ull : 0ull)
                 ^ (std::hash<uintptr_t>{}(reinterpret_cast<uintptr_t>(k.material)) * 0xC2B2AE3D27D4EB4Full);
        }
    };

    struct DrawableInstance {
        // Own key in g_drawables. Set once at submit. The frame snapshot
        // records member hashes rather than pointers so the post-present
        // write-back can re-find entries after the lock was dropped and
        // retaken (an entry may legitimately have been erased meanwhile).
        uint64_t                     selfHash      = 0;
        remixapi_MeshHandle          meshHandle    = nullptr;  // alias into g_meshCache, owned there
        MeshCacheKey                 meshCacheKey  = {};       // identity for ReleaseDrawable refcount drop
        uint64_t                     materialHash  = 0;        // index into g_materialCache
        // [Materials] PaletteRowsPerPart: the materials of the mesh's other
        // parts. One reference each, dropped with materialHash's. An entry in
        // use needs no stamp: the sweeps only look at entries without references.
        std::vector<uint64_t>        partMaterialHashes;
        // [Materials] PerInstanceMaterial: non-null when meshHandle is a
        // geometry-only mesh and this material rides on the instance
        // (remixapi_InstanceInfoMaterialOverrideEXT). Alias into
        // g_materialCache (held by materialHash's refcount).
        remixapi_MaterialHandle      overrideMaterial = nullptr;
        std::unordered_set<uint64_t> textureHashes;            // for refcount cascade
        uint64_t                     lastDrawnFrame = 0;       // stamped by OnFrame
        // [Performance] LruStampFrames: the frame this member last stamped its
        // material and textures for the LRU sweeps.
        uint64_t                     lruStampFrame = 0;
        float                        worldTransform[3][4] = {};  // row-major 3x4 matrix; populated from mesh.worldTransform at submit time

        // Worldspace LOD chunk metadata (2026-04-28). Copied from
        // ExtractedMesh at submit time. OnFrame applies a spatial filter:
        // when isLODChunk is true and the player's world position is inside
        // [chunkOriginXY, chunkOriginXY + chunkExtent] in raw Beth coords,
        // skip drawing this instance (the in-cell static refs are already
        // rendering that region with full detail). Avoids the close-up
        // multi-LOD-level overlap symptom while keeping distant LOD chunks
        // (player outside coverage) rendering normally.
        bool                         isLODChunk    = false;
        float                        chunkOriginX  = 0.0f;
        float                        chunkOriginY  = 0.0f;
        float                        chunkExtent   = 0.0f;

        // Water tag (2026-04-29). Copied from ExtractedMesh::isWater at
        // submit time. OnFrame reads this to OR the
        // REMIXAPI_INSTANCE_CATEGORY_BIT_ANIMATED_WATER bit into the
        // remixapi_InstanceInfo::categoryFlags, which makes dxvk-remix's
        // translucent shader run its built-in dual-layer scrolling-normal
        // animation path (cf. translucent_surface_material_interaction.slangh
        // line 56 onward). Scroll velocities live on the dxvk-remix side as
        // RtxOptions::translucentMaterial::animatedWaterPrimary/Secondary-
        // NormalMotion -- we don't pass Bethesda's kNormalsScrollN through;
        // dxvk-remix's defaults are reasonable for any water surface.
        bool                         isWater       = false;

        // Glass tag. Copied from ExtractedMesh::isGlass at submit time: a
        // translucent material whose blend is cleared, so it is never an
        // HZB occluder, and it is traced from both faces.
        bool                         isGlass       = false;

        // 1st-person viewmodel tag (2026-07-18). Copied from ExtractedMesh
        // at submit time. The 1P graph is authored in a synthetic origin-
        // local space; OnFrame adds the per-frame camera delta (real camera
        // minus the 1P skeleton's Camera bone, SemanticCapture::
        // GetViewModelAnchor) to this instance's transform (rigid parts) or
        // bone translations (skinned parts), and skips the draw entirely
        // while the engine has the 1P root app-culled (3rd person, menus).
        bool                         isViewModel   = false;
        // First-person sight parts (ExtractedMesh::isSightReticle /
        // isSightGlass) for [ViewModel] ReticleOnSight.
        bool                         isSightReticle = false;
        bool                         isSightGlass   = false;
        // View-angle falloff (ExtractedMesh::falloff) and the mesh-local unit
        // normal it is measured against (the normalized sum of the triangle
        // normals; the shape is a flat card). falloffNormalValid false = no
        // falloff test.
        bool                         hasFalloff = false;
        bool                         falloffNormalValid = false;
        float                        falloff[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
        float                        falloffNormal[3] = { 0.0f, 0.0f, 1.0f };
        int8_t                       falloffLastVisible = -1;  // log state, -1 = not tested yet

        // Rigid part attached to an actor skeleton / the 1P root (copied from
        // ExtractedMesh). With [Skinning] SyncRigidAttachments its pose comes
        // from Tick's bone-time re-read and is applied without the deadband,
        // so it can never trail the skinned body by a held sub-deadband step.
        bool                         isActorAttached = false;

        // worldTransform is a merge-instance composition; the leaf's live
        // pose (keyed by the same hash for instance 0) must not replace it.
        bool                         composedTransform = false;

        // Alpha-blend state (2026-05-01). Copied from ExtractedMesh at submit
        // time. OnFrame chains a remixapi_InstanceInfoBlendEXT onto pNext when
        // alphaBlendEnabled is true; the material was built with
        // useDrawCallAlphaState=1 in that case so the per-instance blend state
        // is the source of truth. All bucket members share the same blend
        // state because the material cache key folds blend factors in
        // (different factors produce different materials -> different mesh
        // handles -> different buckets).
        bool                         alphaBlendEnabled    = false;
        uint32_t                     srcColorBlendFactor  = 1;  // VK_BLEND_FACTOR_ONE
        uint32_t                     dstColorBlendFactor  = 0;  // VK_BLEND_FACTOR_ZERO
        bool                         alphaTestEnabled     = false;
        uint32_t                     alphaTestType        = 7;  // VK_COMPARE_OP_ALWAYS
        uint8_t                      alphaTestRef         = 128;

        // Decal tag (2026-05-01). Copied from ExtractedMesh at submit time.
        // OnFrame ORs REMIXAPI_INSTANCE_CATEGORY_BIT_DECAL_STATIC into the
        // categoryFlags so dxvk-remix applies decal depth-offset Z-fight
        // prevention against the underlying surface.
        bool                         isDecal              = false;
        // Hair card ([Materials] HairCards). OnFrame ORs
        // REMIXAPI_INSTANCE_CATEGORY_BIT_HAIR_CARDS into the categoryFlags.
        bool                         isHairCard           = false;
        // Decal with shader vertex alpha ([Materials] DecalFix): the blend
        // ext modulates texture alpha by vertex colour 0 alpha.
        bool                         vertexAlphaModulate     = false;
        // ExtractedMesh::vertexAlphaOnly / ignoreOpacityMicromap ([Terrain]
        // LayerMode=1 overlays). Folded into the material key.
        bool                         vertexAlphaOnly         = false;
        bool                         ignoreOpacityMicromap   = false;

        // Two-sided tag (2026-07-02). Copied from ExtractedMesh (shader-flag
        // bit 36) at submit time. OnFrame sets instance.doubleSided from this
        // (OR water/decal) instead of the old hardcoded doubleSided=1, so ray
        // traversal backface-culls ordinary opaque geometry. Folded into the
        // material cache key so bucket members agree.
        bool                         isTwoSided           = false;

        // Extra placements drawn with worldTransform as one GPU-instanced
        // draw ([Grass] ExpandInstances; ExtractedMesh::extraInstances).
        // Never frustum/occlusion culled (the bounds cover one placement).
        std::shared_ptr<const std::vector<std::array<float, 12>>> extraInstances;

        // Skinned drawable (2026-07-08). worldTransform holds the bare
        // Beth->Remix mirror P (bones produce Beth WORLD coordinates); the
        // livePoses per-frame pose update is SKIPPED for skinned instances
        // (bone updates carry all motion -- the shape's own transform must
        // not stomp P). boneTransforms is refreshed each frame from the
        // bone queue (SkinnedMeshes::UpdateAndQueue on the game thread);
        // OnFrame chains remixapi_InstanceInfoBoneTransformsEXT and SKIPS
        // drawing until the first bone set arrives (bind-pose verts are
        // model-space -- drawn boneless they'd T-pose at the world origin).
        bool                            isSkinned = false;
        std::vector<remixapi_Transform> boneTransforms;
        // The precision anchor of the current boneTransforms (bone space;
        // zero = absolute bones). Always replaced together with them.
        float                           boneAnchor[3] = { 0.0f, 0.0f, 0.0f };
        // Which bone set this is: a new number for every set applied, never
        // used twice ([Performance] RetainSkinned). 0 = none yet.
        uint64_t                        boneRevision = 0;

        // Visual effect ([Effects]; ExtractedMesh::isEffect). Drawn per frame,
        // only while the engine draws it (OnFrame's effect stale set).
        // Particle systems own a private mesh refreshed from the captured
        // quads (g_particleMeshData).
        bool                            isEffect = false;
        bool                            glowSheet = false;  // ExtractedMesh::glowSheet
        bool                            addedSoft = false;  // ExtractedMesh::addedSoft
        float                           softDepth = 0.0f;   // ExtractedMesh::softDepth
        // [Foliage] WindAnimation: a loose tree that may sway. Drawn per frame
        // (never a retained registration), so its wind can change each frame.
        // windTreeParams: ExtractedMesh::windTreeParams.
        bool                            windAnimated = false;
        float                           windTreeParams[3] = { 0.0f, 0.0f, 0.0f };
        // [Foliage] WindGrass: ExtractedMesh::grassWind / grassWindWeight /
        // grassBlockSum (an engine grass model the game's wind moves).
        bool                            grassWind = false;
        float                           grassWindWeight[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        double                          grassBlockSum = 0.0;
        bool                            isParticleSystem = false;
        // [Effects] AnimatedAlpha: live alpha state applied per frame
        // (threshold, property alpha x 255), refreshed from the fire hook.
        bool                            animatedAlpha = false;
        bool                            liveAlphaValid = false;
        uint8_t                         liveAlphaRef = 0;
        uint8_t                         liveAlphaScale = 255;
        // OnFrame folds the live alpha into this mesh's vertex alpha
        // (g_falloffMeshData), so the blend keeps the vertex alpha.
        bool                            fxVertexRefresh = false;

        // Frustum cull (2026-07-21). Mesh-local AABB copied from the mesh
        // cache at submit; hasBounds false for skinned meshes (bind-pose
        // bounds test the wrong spot -- bones carry the placement).
        float boundMin[3] = {};
        float boundMax[3] = {};
        bool  hasBounds   = false;
        // Per-drawable cull state for angular hysteresis: a culled entry
        // re-enters through a TIGHTER (but still wider-than-view) frustum
        // than the one that culled it, so camera jitter at the edge can't
        // flap the decision frame-to-frame. Consumed at BUCKET granularity
        // in the draw loop (see the all-or-nothing comment there).
        bool  frustumCulled = false;

        // Occlusion cull (2026-07-21). engineIbKey is the (IB pointer, byte
        // offset) identity of the engine draw this geometry comes from; 0 =
        // no key (exempt). OnFrame matches it against DrawCapture's per-frame
        // "was drawn" map: a key drawn recently then stopped is occluded (or
        // engine-frustum-culled). occlusionCulled carries the last verdict.
        uint64_t engineIbKey    = 0;
        bool     occlusionCulled = false;

        // Hi-Z per-item occlusion (HzbCull, 2026-07-21). hzbCulled is the last
        // committed verdict; hzbOccludedStreak counts consecutive frames the
        // world AABB read fully behind the Hi-Z buffer and only commits the
        // cull once it reaches HzbCullDelayFrames (reset to 0 the instant it
        // reads visible -> instant un-cull). everAnimated is a sticky flag set
        // the first frame this drawable appears in the dirty-pose set: an
        // animated thing can NEVER be an occluder (the 1-frame-stale buffer is
        // only false-cull-safe for geometry that provably does not move).
        // firstFrame is the submit frame, for the occluder min-age gate.
        bool     hzbCulled         = false;
        uint32_t hzbOccludedStreak = 0;
        bool     everAnimated      = false;
        bool     movedNoted        = false;   // ProjectedDecals knows that it left its place
        uint32_t firstFrame        = 0;

        // Dirty-driven scene membership (see SceneBucket): the bucket this
        // drawable is filed under and its slot in that bucket's member list.
        // inScene is false for a drawable with no mesh handle.
        bool      inScene    = false;
        BucketKey sceneKey   = {};
        uint32_t  sceneIndex = 0;
        // LOD chunk in a chunk-filtered bucket: last frame's visibility
        // verdict (a flip re-emits the bucket).
        bool      chunkVisible = false;
        // LOD chunk: last stale-fire verdict taken while the chunk was on
        // screen ([Culling] LodChunkStaleOnScreenOnly). Off screen the engine
        // stops drawing a chunk because of its own view culling, so the
        // verdict is held instead of re-read.
        bool      chunkStaleHeld = false;
        // [Culling] LodEngineResidency: last frame's engine verdict for this
        // LOD chunk (edge detection for the [LodResidency] counters).
        bool      lodHidden  = false;
        // [Culling] LodNotDrawnFrames: the held "engine is not drawing it"
        // verdict (taken in view only) and whether it was ever taken.
        bool      lodNotDrawnHeld = false;
        bool      lodDrawnInit    = false;
        // LOD chunk: its index in the last LOD chunk snapshot (checked by key
        // before use; UINT32_MAX = none yet).
        uint32_t  lodSnapIndex    = UINT32_MAX;
    };

    // Retained-instance registrations (render thread only). One per bucket
    // key; the runtime replays them every frame and only changes cross the
    // API. descHash covers everything that needs a full re-registration
    // (flags, blend, and for batched buckets the whole per-instance transform
    // array, which lives inside the draw description); single-placement
    // buckets keep their transform apart so a moving object costs one entry
    // in the frame's batched update rather than a re-conversion.
    struct RetainedKey {
        remixapi_MeshHandle mesh;
        uint32_t            categoryFlags;
        remixapi_MaterialHandle material = nullptr;  // per-instance override (see BucketKey)
        bool operator==(const RetainedKey& o) const noexcept {
            return mesh == o.mesh && categoryFlags == o.categoryFlags && material == o.material;
        }
    };

    struct RetainedKeyHash {
        size_t operator()(const RetainedKey& k) const noexcept {
            return std::hash<uintptr_t>{}(reinterpret_cast<uintptr_t>(k.mesh)) ^
                   (size_t(k.categoryFlags) * 0x9E3779B97F4A7C15ull) ^
                   (std::hash<uintptr_t>{}(reinterpret_cast<uintptr_t>(k.material)) * 0xC2B2AE3D27D4EB4Full);
        }
    };

    struct RetainedEntry {
        uint64_t           handle        = 0;
        uint64_t           descHash      = 0;
        remixapi_Transform transform     = {};
        bool               visible       = true;
        uint64_t           lastUsedFrame = 0;   // last frame the bucket was emitted
        uint64_t           lastLiveFrame = 0;   // last frame it was emitted OR culled
        // Owned by a clean static SceneBucket (dirty-driven scene): counts
        // as emitted every frame without being re-emitted.
        bool               heldByStatic  = false;
        // Its bucket lost its last member (RetainedDestroyBatchFrames): it
        // is hidden and stays registered until the next batched destroy, and
        // is shown again if the bucket is emitted before that.
        bool               doomed        = false;
        // [Performance] RetainedIncrementalBookkeeping: listed in
        // g_retainedCandidates, and the frame the bookkeeping last visited it.
        bool               inCandidates  = false;
        uint64_t           candFrame     = UINT64_MAX;
        // [Performance] RetainSkinned: the bone set the runtime has
        // (DrawableInstance::boneRevision). 0 = rigid, or to be sent again.
        uint64_t           poseRevision  = 0;
    };

    // Entries whose bucket has been gone from the scene this long are
    // unregistered. A bucket that still exists but is culled this frame only
    // hides (lastLiveFrame stays fresh), so turning the camera never
    // re-registers anything. Keying the idle timer on emission alone used to
    // unregister everything behind the camera after 300 frames, and turning
    // back re-created every one of those registrations in a single frame.
    constexpr uint64_t kRetainedIdleDestroyFrames = 300;

    // ---- Dirty-driven scene (2026-09-22, [Performance] DirtyDrivenScene) --
    // Review finding F5: retained instances saved only the API marshalling;
    // OnFrame still walked every drawable, rebuilt every bucket and snapshot
    // record and hashed every descriptor, every frame. Now every drawable
    // with a mesh handle is filed in a persistent bucket as it is created
    // and released (SceneAdd / SceneRemove, under g_renderStateMutex, on
    // the Remix thread like every other g_drawables mutation), and OnFrame
    // does per-frame work only for:
    //   - DYNAMIC buckets (any skinned or first-person member): their
    //     members change pose or visibility every frame, so they run the
    //     full per-drawable pass exactly as before;
    //   - LOD-chunk buckets (dynamic members are all chunks): the chunk
    //     filters (stale fire, player inside, far cull) are evaluated per
    //     member every frame, and the bucket is re-emitted, from its
    //     visible members, only when a verdict flips;
    //   - DIRTY static buckets: membership changed, a member's pose changed
    //     (DrainDirtyPoses), a config input to the record changed, or the
    //     last submission failed. Those rebuild their record and go through
    //     the retained create/update path as before.
    // A clean static bucket costs nothing: its retained registration is
    // marked heldByStatic, which the per-frame retained bookkeeping treats
    // as "emitted this frame". The mode needs the retained path and
    // KeepRetainedWhenCulled -- with both on, static buckets are never
    // culled, so their records depend only on the inputs above. Anything
    // else falls back to the full per-frame pass.
    // Culling is skipped outright in this mode (frustum, occlusion, Hi-Z,
    // and the game-thread occlusion stamping): with those two settings on,
    // no bucket's draw ever read a verdict -- static and LOD-chunk buckets
    // ride through culling as retained draws, and skinned / first-person
    // members are never cull-eligible. The full pass computed it anyway.
    struct SceneBucket {
        BucketKey   key          = {};
        std::vector<DrawableInstance*> members;  // every live member, unfiltered
        uint32_t    dynamicCount = 0;  // skinned / first-person / LOD-chunk members
        uint32_t    chunkCount   = 0;  // ... of which plain LOD chunks
        bool        dirty        = false;
        bool        inDirtyList  = false;
        bool        verifyProbe  = false;  // clean bucket re-emitted by the verify pass
        bool        hasRetained  = false;  // owns a retained registration ...
        RetainedKey retainedKey  = {};     // ... under this key
    };

    // Mesh-handle cache keyed by (contentHash, materialHash). Refcounted; a
    // SubmitDrawable that finds a matching key reuses the existing handle and
    // bumps refCount, ReleaseDrawable drops it, on zero we erase + park the
    // handle in g_pendingDestroys for the Remix thread to destroy.
    // When g_config.gpuInstancingEnabled is false the cache key has the
    // drawable hash in `contentHash`, so each drawable lands in its own bucket
    // and no sharing happens -- preserves pre-instancing behavior for rollback.
    // Immutable mesh-local geometry copy for the Hi-Z occlusion rasterizer:
    // interleaved xyz positions + triangle indices. Held by shared_ptr from
    // MeshRef so it outlives a mesh release if a build still references it.
    struct OccluderGeom {
        std::vector<float>    positions; // xyz triplets, mesh-local
        std::vector<uint32_t> indices;
    };

    struct MeshRef {
        remixapi_MeshHandle handle;
        uint32_t            refCount;
        // Mesh-local AABB over the uploaded vertex array (frustum cull,
        // 2026-07-21). Computed once on the cache-miss path and copied to
        // every DrawableInstance that shares the handle. hasBounds stays
        // false for skinned meshes: their verts are bind-pose model space
        // and the bones carry the world placement, so a transformed bind
        // AABB would test the wrong location.
        float boundMin[3] = {};
        float boundMax[3] = {};
        bool  hasBounds   = false;
        // Positions-only + index copy retained for the CPU Hi-Z occlusion
        // rasterizer (HzbCull), populated at the cache-miss below only when the
        // mesh is large enough to be a useful occluder. shared_ptr so an
        // in-flight build keeps the geometry alive across a mesh release, and
        // so the lifetime is auto-tied to this MeshRef (no separate store to
        // keep in sync). Null when HzbCull is off or the mesh is too small.
        std::shared_ptr<const OccluderGeom> occluderGeom;
        // [Materials] PerInstanceMaterial, geometry-only meshes only: live
        // drawables per material hash. More than one entry = one mesh / BLAS
        // where the (geometry, material) key would have made several.
        std::unordered_map<uint64_t, uint32_t> materialRefs;
        // [Replacements] StableMeshKeys: the key chained on the create; 0 = none.
        uint64_t assetKey = 0;
    };

    // MeshCacheKey::materialHash of a geometry-only mesh (PerInstanceMaterial).
    // Material hashes are sums of large odd products; this constant only has
    // to differ from them and from 0 (material-less meshes).
    constexpr uint64_t kGeometryOnlyMaterialKey = 0x47454F4D4F4E4C59ULL;  // "GEOMONLY"

    // ---- Game -> Remix thread scene op queue (2026-09-22) ----
    // The game thread used to call api->CreateTexture / CreateMaterial /
    // CreateMeshBatched straight out of SubmitDrawable, concurrently with the
    // Remix thread's own frame. Nothing serialized the two: OnFrame held
    // g_remixApiMutex but SubmitDrawable never took it. Now the game thread
    // only appends an op here and the Remix thread drains it at the
    // top-of-frame safe point, where it is the only Remix API caller.
    //
    // ONE queue carries both submits and releases because their relative
    // order is load-bearing: a release issued after a submit for the same
    // hash must still land after it. Two queues could not guarantee that.
    struct SceneOp {
        enum class Kind : uint8_t { Submit, Release, ReplaceTexture, UpdatePlacements };
        Kind          kind = Kind::Submit;
        uint64_t      hash = 0;
        size_t        bytes = 0;   // drain budget weight; 0 for Release
        ExtractedMesh mesh;        // Submit; UpdatePlacements: worldTransform + extraInstances
        TextureSupply textures;    // Submit; ReplaceTexture: the one replacement
    };

    // [Water] UnderwaterMedium request (QueueCameraMedium), guarded by
    // g_configQueueMutex; drained with the config writes.
    struct CameraMediumRequest {
        bool  pending  = false;
        bool  on       = false;
        float color[3] = {};
        float distance = 0.0f;
    };

    // Deferred handle destruction (2026-07-10). Game-thread release paths
    // (ReleaseDrawable / DecrementMeshCacheRef, driven by the Tick TTL sweep,
    // the PreLoadGame release wave, and merge upgrades) must never call
    // DestroyMesh/DestroyMaterial/DestroyTexture inline: the runtime
    // serializes each API call internally, but a destroy that lands between
    // OnFrame's DrawInstance records and the Present that consumes them
    // erases a handle the in-flight frame still references -- the runtime's
    // Present-side .at() then throws std::out_of_range on the Remix thread
    // (the 0xc0000409 CTD that 3e763bd's RemixCallGuarded only papers over).
    // Instead the handle is parked here (its cache entry is erased
    // immediately, so plugin bookkeeping is unchanged) and OnFrame destroys
    // it at the top of the NEXT frame -- on the Remix thread, after the
    // previous Present returned and before any new draw is recorded -- so a
    // destroy can never overlap a frame in flight.
    // Guarded by g_renderStateMutex (every producer already holds it).
    // g_hasPendingDestroys lets OnFrame skip the mutex in the common empty
    // steady state -- the lock is exactly the one a game-thread release
    // wave holds throughout a cell unload, so an unconditional per-frame
    // acquisition would block the Remix thread during teardown storms for
    // zero pending work.
    struct PendingDestroys {
        std::vector<remixapi_MeshHandle>     meshes;
        std::vector<remixapi_MaterialHandle> materials;
        std::vector<remixapi_TextureHandle>  textures;
    };

    // What was sent for a face, with the positions it has now: Remix takes a mesh only whole.
    // Drawable hash -> copy, about 100 KB a head, gone with the drawable. Under g_renderStateMutex.
    class SentShape {
    public:
        SentShape() = default;
        explicit SentShape(const ExtractedMesh& mesh)
            : m_points(mesh.vertices), m_corners(mesh.indices), m_bones(mesh.blendIndices), m_shares(mesh.blendWeights) {}

        size_t PointCount() const { return m_points.size(); }
        const std::vector<remixapi_HardcodedVertex>& Points() const { return m_points; }
        // Three numbers a point, for all points.
        void MoveTo(const std::vector<float>& xyz);
        // The whole shape for Remix. It points into this object.
        remixapi_MeshInfoSurfaceTriangles Surface(remixapi_MaterialHandle material) const;

    private:
        std::vector<remixapi_HardcodedVertex> m_points;
        std::vector<uint32_t>                 m_corners;
        std::vector<uint32_t>                 m_bones;   // kBonesPerPoint a point, or none
        std::vector<float>                    m_shares;  // how much each of them moves it
        static constexpr uint32_t kBonesPerPoint = 4;
    };

    // [Effects] particle systems: the private mesh's topology and the last
    // captured frame applied to it. Remix thread, under g_renderStateMutex.
    // [Foliage] WindAnimation: the loose trees that may sway (drawable hash
    // -> vertex count), so OnFrame looks only at these. Remix thread, under
    // g_renderStateMutex.
    struct WindMeshData {
        uint32_t vertexCount = 0;
    };

    struct ParticleMeshData {
        std::vector<uint32_t>                 indices;
        std::vector<remixapi_HardcodedVertex> vertices;  // capacity * 4
        uint32_t capacity  = 0;
        uint64_t lastFrame = 0;   // capture frame last refreshed from
        uint64_t appliedAt = 0;   // OnFrame frame of that refresh
        uint32_t liveQuads = 0;   // particles in the current geometry
        uint32_t sentQuads = 0;   // quads in the last refresh ([Effects] CheapParticleUpdates)
        // [Effects] RasterSmoke: the system's route class (ParticleRoute::Classify),
        // what its batch needs, and the live quads of its last capture while it
        // is drawn by the raster pass (resubmitted every frame, refilled on a
        // new capture). `raster` is this frame's route.
        ParticleRoute::Reason routeClass = ParticleRoute::Reason::NotBlended;
        uint64_t textureHash = 0;
        // The texture hash the batch samples (ParticleRoute::RasterTexture):
        // with `rasterMapped`, the albedo the runtime made for the material
        // (palette lookup, bands), sampled once that material exists.
        uint64_t rasterTexture = 0;
        bool     rasterMapped = false;
        bool     skyLit = false;
        bool     wrapU = true;
        bool     wrapV = true;
        bool     raster = false;
        std::vector<remixapi_ParticleVertex> rasterVertices;
        // [Effects] SmokeInReflections: the system hangs under the player's
        // 3D (no traced copy), and this frame's route also sends a traced
        // copy only secondary rays see (live quads only, refreshed with the
        // raster vertices; its batch hides behind PSR surfaces).
        bool     playerOwned = false;
        bool     secondary = false;
    };

// ---- State (defined once; see the owning part) ----
extern std::atomic<int> g_cxxLogCount_SubmitDrawable;
extern std::atomic<int> g_remixGuardLogCount;
extern std::unordered_map<uint64_t, TextureRef> g_textureHandles;
// Palette LUTs the runtime's palette lookup reads (AlbedoMapping::paletteHash),
// created once and kept until the release-all.
extern std::unordered_map<uint64_t, remixapi_TextureHandle> g_paletteTextures;
// [Lights] Gobos: light gobo textures by GoboTextureHash, created once and kept until the
// release-all. A null handle marks a texture that could not be read or uploaded.
extern std::unordered_map<uint64_t, remixapi_TextureHandle> g_goboTextures;
extern std::mutex                   g_textureKeysMutex;
extern std::unordered_set<uint64_t> g_textureKeys;
extern std::unordered_map<uint64_t, MaterialRef> g_materialCache;
extern OutputSpace g_out;
extern std::unordered_map<uint64_t, DrawableInstance> g_drawables;
extern FrameSnapshot g_frameSnapshot;
extern std::unordered_map<RetainedKey, RetainedEntry, RetainedKeyHash> g_retained;
extern uint64_t g_lastBoneRevision;  // under g_renderStateMutex
extern std::vector<RetainedKey> g_retainedCandidates;
extern size_t   g_retainedDoomedCount;
extern uint64_t g_retainedDoomSince;
extern uint64_t g_retainedDoomDestroyedTotal;
extern std::unordered_set<BucketKey, BucketKeyHash> g_culledBucketMeshes;
extern std::unordered_map<BucketKey, SceneBucket, BucketKeyHash> g_sceneBuckets;
extern std::unordered_set<SceneBucket*> g_sceneDynamic;
extern std::vector<SceneBucket*> g_sceneDirty;
extern bool g_sceneVmTag;
extern size_t g_sceneHeldCount;
extern bool g_sceneModeActive;
extern uint64_t g_poseDeadbandHeld;
extern uint64_t g_lodHidesWindow, g_lodShowsWindow;
extern uint64_t g_lodLatencySum, g_lodLatencyMax, g_lodLatencyCount;
extern uint64_t g_cellHidesWindow, g_cellShowsWindow;
extern uint64_t g_cellLatencySum, g_cellLatencyMax, g_cellLatencyCount;
extern uint64_t g_retainedDoomHiddenWindow;
extern std::unordered_set<uint64_t> g_cellHiddenKeys;
extern uint64_t g_releasesHoistedWindow;
extern uint64_t g_lodNotDrawnHidesWindow, g_lodNotDrawnShowsWindow;
extern std::unordered_map<MeshCacheKey, MeshRef, MeshCacheKeyHash> g_meshCache;
extern uint64_t g_matOverrideMeshes;
extern uint64_t g_matOverrideShared;
extern uint64_t g_matOverrideSaved;
extern uint64_t g_matOverrideDraws;
extern PerfLog::TimedMutex g_renderStateMutex;
extern std::atomic<size_t> g_uploadBytesTick;
extern std::mutex           g_sceneOpMutex;
extern std::vector<SceneOp> g_sceneOps;
extern std::mutex            g_failedSubmitMutex;
extern std::vector<uint64_t> g_failedSubmits;
extern std::vector<uint64_t> g_failedReplaces;
extern std::mutex g_configQueueMutex;
extern std::unordered_map<std::string, std::string> g_pendingConfigVars;
extern std::unordered_map<std::string, std::string> g_pendingGameValues;
extern std::unordered_set<std::string> g_configFailedKeys;
extern CameraMediumRequest g_cameraMediumReq;
extern std::mutex g_lightQueueMutex;
extern bool g_lightSnapshotPending;
extern bool g_lightSnapshotPartial;
extern std::vector<ExtractedLight> g_lightSnapshot;
extern std::unordered_map<uint64_t, LightRecord> g_lights;
extern PerfLog::TimedMutex g_boneQueueMutex;
extern BoneSetBatch g_boneQueue;
extern PendingDestroys g_pendingDestroys;
extern std::atomic<bool> g_hasPendingDestroys;
extern std::atomic<size_t> g_pendingDestroyCount;
extern std::unordered_map<uint64_t, SentShape> g_sentShapes;
extern std::unordered_map<uint64_t, ParticleMeshData> g_particleMeshData;
extern std::unordered_map<uint64_t, WindMeshData> g_windMeshData;
// [Effects] FalloffShells: each shell's own vertices (alpha as resolved) and
// the falloff OnFrame applies to them per frame. Remix thread, under
// g_renderStateMutex.
// A world effect mesh OnFrame rewrites every frame: the view-angle falloff
// ([Effects] FalloffShells) and the live material values ([Effects]
// LiveMeshes) go into its vertex colour, alpha and UVs. `base` holds the
// submitted vertices; `rawUv` their UVs before the material's offset and
// scale.
struct FalloffMeshData {
    std::vector<uint32_t>                 indices;
    std::vector<remixapi_HardcodedVertex> base;
    std::vector<remixapi_HardcodedVertex> vertices;
    std::vector<float>                    rawUv;
    bool  hasFalloff = false;
    float falloff[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    bool  live = false;
    bool  liveColor = false;
    float color[3] = { 1.0f, 1.0f, 1.0f };
    float scale = 1.0f;
    // The material `vertices` were last sent with; null = the runtime still
    // has the submitted vertices.
    remixapi_MaterialHandle sentMaterial = nullptr;
    // [Effects] SkipBelowPixels (effect_step.h), measured on first use.
    EffectStep::Extent extent;
    bool     measured = false;
    uint32_t sentInWindow = 0;
    char     name[48] = "";
};
extern std::unordered_map<uint64_t, FalloffMeshData> g_falloffMeshData;
// Drawable -> the positions QueueShapePositions left for the next frame. Its mutex is the last one taken.
extern PerfLog::TimedMutex g_movedShapesMutex;
extern std::unordered_map<uint64_t, std::vector<float>> g_movedShapes;
extern remixapi_MeshHandle g_fallbackMesh;

// ---- Shared helpers ----
remixapi_Format DxgiToRemixFormat(DXGI_FORMAT fmt);
remixapi_Format ToUnormRemixFormat(remixapi_Format fmt);
std::wstring HashToPath(uint64_t hash);
uint64_t HashWords(const void* data, size_t size, uint64_t seed);
uint64_t ContentHashOf(const ExtractedMesh& m);
// ContentHashOf with the vertex part (RemixRenderer::VertexContentHash) given.
uint64_t ContentHashFromVertexHash(const ExtractedMesh& m, uint64_t vertexHash);
uint64_t RuntimeMeshHashOf(const MeshCacheKey& key);
int CallDrawInstanceGuarded(remixapi_Interface* api,
                                   const remixapi_InstanceInfo* instance,
                                   remixapi_ErrorCode* outErr,
                                   unsigned long* outExceptionCode);
LONG WriteGuardDumpFilter(EXCEPTION_POINTERS* xp);
void TextureKeyAdd(uint64_t h);
void TextureKeyRemove(uint64_t h);
void UpdateOutputSpace(const CameraState& cam);
void RetainedCandidate(const RetainedKey& k, RetainedEntry& e);
void RetainedDoom(RetainedEntry& e, uint64_t currentFrame);
void RetainedUndoom(RetainedEntry& e);
void LodLatencyNote(uint64_t engineFrame, uint64_t currentFrame);
void CellLatencyNote(uint64_t engineFrame, uint64_t currentFrame);
bool PoseMoved(const float next[3][4], const float cur[3][4]);
bool SceneIsChunk(const DrawableInstance& d);
bool SceneFullDynamic(const SceneBucket& b);
void SceneMarkDirty(SceneBucket& b);
void SceneAdd(DrawableInstance& d);
void SceneRemove(DrawableInstance& d);
void SceneReleaseRetained(SceneBucket& b, uint64_t currentFrame);
void SceneRebuildAll(bool vmTag, uint64_t currentFrame);
size_t SceneCountMisfiled();
void MatOverrideAddRef(MeshRef& ref, uint64_t matHash);
void MatOverrideRelease(MeshRef& ref, uint64_t matHash);
// [Lights] Gobos: creates the gobo texture at path (a Data-relative texture path, as a LIGH names it)
// under hash once, with its whole mip chain. Returns false when it cannot be read or uploaded, which is
// remembered, so a file is read once. Remix thread, under g_renderStateMutex.
bool EnsureGoboTexture(remixapi_Interface* api, uint64_t hash, const std::string& path);
// FillLightInfo (light_record.h) with this frame's [Output] scale and origin.
void FillLightInfo(uint64_t lhash, const LightRecord& rec, remixapi_LightInfo& info,
                       LightShapeInfo& shape, remixapi_AssetKeyEXT& assetKey);
void DestroyParkedHandles(remixapi_Interface* api, PendingDestroys& doomed);
void DecrementTextureRefs(const std::unordered_set<uint64_t>& hashes);
void DecrementMaterialRef(uint64_t matHash);
void ReplaceImportedTextureLocked(uint64_t hash, TextureRef& ref,
                                         const ExtractedTexture& tex);
RemixRenderer::SubmitStatus SubmitDrawableOnRemixThread(
        uint64_t hash,
        const ExtractedMesh& mesh,
        const TextureSupply& newTextures);
void ReleaseDrawableRefsLocked(uint64_t hash);

// Positions further than this from the mesh origin, in game units, are
// treated as garbage. Local meshes stay far inside it, and particle quads,
// which are placed in world space, stay inside the FO4 world.
constexpr float kMaxSanePosition = 1.0e6f;

// The index of the first vertex whose position is non-finite or beyond
// kMaxSanePosition, or UINT32_MAX when all are sane.
uint32_t FindBadPosition(const remixapi_HardcodedVertex* vertices, uint32_t count);

// Checks a mesh's positions before it goes to the runtime. On a bad one it
// logs the source path, the object, the texture and the first bad vertex,
// at most once a minute per key, and returns false: the caller skips the
// mesh this frame. Remix thread only.
bool CheckMeshPositions(const char* path, uint64_t key, const char* name,
                        const char* texture, uint64_t textureHash,
                        const remixapi_HardcodedVertex* vertices, uint32_t count);

// FNV-1a over a byte range. Stable across drawables that share the same NIF,
// since vertex/index data is byte-identical for shared geometry.
inline uint64_t HashBytes(const void* data, size_t size, uint64_t seed = 0xCBF29CE484222325ULL) {
    const uint8_t* p = reinterpret_cast<const uint8_t*>(data);
    for (size_t i = 0; i < size; i++) {
        seed ^= p[i];
        seed *= 0x100000001B3ULL;
    }
    return seed;
}

template <typename F>
static int RemixCallCxxGuarded(const char* site, F& fn) {
    // Tracy zone lives here, not in the SEH wrapper (RAII + __try = C2712).
    // Dynamic name: one zone per guarded remixapi call site, giving the
    // per-API-call cost table on the flame graph for free.
    FO4_TRACY_SCOPE_DYN(site);
    try {
        fn();
        return 0;
    } catch (const std::exception& e) {
        int n = g_remixGuardLogCount.fetch_add(1, std::memory_order_relaxed);
        if (n < kRemixGuardLogCap) {
            _MESSAGE("FO4RemixPlugin: [RemixGuard] %s C++ exception #%d what=%s",
                     site, n, e.what());
        }
        CrashDiag::LogLastCxxThrow(site);
        return 2;
    } catch (...) {
        int n = g_remixGuardLogCount.fetch_add(1, std::memory_order_relaxed);
        if (n < kRemixGuardLogCap) {
            _MESSAGE("FO4RemixPlugin: [RemixGuard] %s unknown C++ exception #%d", site, n);
        }
        CrashDiag::LogLastCxxThrow(site);
        return 2;
    }
}

template <typename F>
static int RemixCallGuarded(const char* site, F&& fn) {
    __try {
        return RemixCallCxxGuarded(site, fn);
    } __except (WriteGuardDumpFilter(GetExceptionInformation())) {
        int n = g_remixGuardLogCount.fetch_add(1, std::memory_order_relaxed);
        if (n < kRemixGuardLogCap) {
            _MESSAGE("FO4RemixPlugin: [RemixGuard] %s SEH exception #%d code=0x%08lX",
                     site, n, GetExceptionCode());
        }
        return 1;
    }
}

    // Unregister every doomed entry in one call. Runs before mesh handles
    // are destroyed (the top-of-frame drain), so a registration never
    // outlives its mesh, and at the end of the batch window.
    template <typename RetainedApiT>
    size_t FlushDoomedRetained(const RetainedApiT* r, const char* site) {
        if (g_retainedDoomedCount == 0) return 0;
        std::vector<uint64_t> handles;
        handles.reserve(g_retainedDoomedCount);
        for (auto it = g_retained.begin(); it != g_retained.end();) {
            if (it->second.doomed) {
                handles.push_back(it->second.handle);
                it = g_retained.erase(it);
            } else {
                ++it;
            }
        }
        g_retainedDoomedCount = 0;
        if (r && !handles.empty()) {
            RemixCallGuarded(site, [&] {
                r->destroyMany(handles.data(), (uint32_t)handles.size());
            });
        }
        g_retainedDoomDestroyedTotal += handles.size();
        return handles.size();
    }

// Pull a handle back out of the park list. Handles are HASH-VALUED in this
// fork (rtx_remix_api.cpp reinterpret_casts info->hash into the handle, and
// the runtime IGNORES repeated registrations of a live handle), so re-
// creating content identical to something released-but-not-yet-drained
// yields the SAME handle value -- if the parked destroy then ran, it would
// unregister the live re-created resource (flicker/vanish on exactly the
// churn paths the deferral serves: TTL eviction, merge/texture upgrades).
// Called from SubmitDrawable's create sites under g_renderStateMutex.
template <typename H>
static size_t EraseParkedHandle(std::vector<H>& parked, H h) {
    const size_t before = parked.size();
    parked.erase(std::remove(parked.begin(), parked.end(), h), parked.end());
    return before - parked.size();
}

template <typename H>
static void CancelParkedHandle(std::vector<H>& parked, H h) {
    const size_t removed = EraseParkedHandle(parked, h);
    if (removed) {
        g_pendingDestroyCount.fetch_sub(removed, std::memory_order_relaxed);
    }
}

}  // namespace detail
}  // namespace RemixRenderer

using namespace RemixRenderer::detail;
