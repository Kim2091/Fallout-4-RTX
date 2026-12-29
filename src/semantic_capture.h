#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

struct ID3D11Device;
class NiTransform;
struct ExtractedMesh;      // bs_extraction.h
struct ExtractedTexture;   // bs_extraction.h (Pip-Boy screen feed texture)

namespace SemanticCapture {

    // Tag for which resolver should process this DrawableState. Set on
    // first-seen by whichever hook detour fired; never changes for the
    // life of the entry. Tick's resolve loop dispatches by this enum.
    enum class ResolverKind : uint8_t {
        Lighting = 0,   // BSLightingShaderProperty hook (RVA 0x02172540)
        Water    = 1,   // BSWaterShaderProperty hook (RVA 0x021D15A0)
        // BSEffectShaderProperty hook (RVA 0x0216FC90, vtable slot 43 like the
        // other two): effect-shader BSTriShapes -- light sources ([Emissive]
        // EffectEmitters) and visual effects ([Effects] Meshes). Resolved by
        // the lighting resolver's effect branch.
        Effect   = 2,
        // Same hook, NiParticles geometry ([Effects] Particles). Resolved by
        // Resolvers::Effects::TryResolveParticles.
        Particles = 3,
    };

    // Per-drawable state tracked in g_drawableMap. Exposed in the header so
    // future phases (1B onward) can extend it without a forward-declaration
    // dance.
    struct DrawableState {
        // ---- Telemetry (Phase 1A; unchanged behavior) ----
        uint64_t firstSeenFrame      = 0;
        uint64_t lastSeenFrame       = 0;
        uint32_t fireCount           = 0;
        uint32_t lastTechniqueFlags  = 0;
        ResolverKind resolverKind = ResolverKind::Lighting;

        // Slot in the lock-free sighting table (redesign phase 2), or
        // 0xFFFFFFFF when the table had no room. While a slot exists, the
        // freshest lastSeenFrame / lastFlags live in the slot: a fast fire
        // updates only the slot, so read them through semantic_capture's
        // SeenFrame()/SeenFlags(), not the two fields below the pointers.
        // fireCount and lastTechniqueFlags count locked fires only.
        uint32_t sightSlot           = 0xFFFFFFFFu;

        // ---- 1B: pointers captured by the hot-path detour on first-seen ----
        void*    geometry            = nullptr;  // BSGeometry*  (rdx)
        void*    property            = nullptr;  // BSLightingShaderProperty* (rcx)
        void*    material            = nullptr;  // [property+0x58] (BSShaderProperty::shaderMaterial)

        // ---- LOD-overlap diagnostic (2026-04-28) ----
        // NiAVObject::flags snapshot taken on the game thread inside the hook
        // detour. Read directly via geometry+0x108 -- safe at hook fire time
        // because the engine is in the middle of a GetRenderPasses call on
        // this geometry. initialFlags is the value at first-seen (captures
        // the static kFlagIsMeshLOD bit; never changes per-geometry).
        // lastFlags is refreshed every fire (captures the dynamic
        // kFlagFadedIn / kFlagLODFadingOut / kFlagNotVisible bits).
        uint64_t initialFlags        = 0;
        uint64_t lastFlags           = 0;

        // Parent NiNode chain captured on first-seen. NiAVObject::m_parent
        // lives at offset 0x28 of the geometry. Two levels up because the
        // distinguishing flag (LOD / TopFadeNode / etc.) is often set on a
        // grouping parent rather than the leaf BSTriShape we capture. The
        // resolver reads names + flags off these at submit time; both reads
        // run inside the same SEH frame as the rest of resolver work.
        void*    parent1             = nullptr;  // NiAVObject* — geometry->m_parent
        void*    parent2             = nullptr;  // NiAVObject* — parent1->m_parent

        // ---- 1B: submission state (mutated on Remix thread only) ----
        // Field order: 8-byte aligned types first to avoid padding around the bool.
        uint64_t meshHash            = 0;        // == PassKey, used as Remix submission key
        uint64_t materialHash        = 0;        // index into g_materialCache
        bool     submittedToRemix    = false;
        // VRAM-pressure parked (2026-07-20): the sweep released this entry's
        // Remix resources while it sat behind the camera beyond the eviction
        // distance under VRAM pressure. Still firing, so the entry stays in
        // the map (a full erase would re-create + re-resolve + re-park every
        // sweep = texture-upload churn); the resolver skips parked entries.
        // The sweep un-parks when the entry re-enters the front hemisphere /
        // close range, or when pressure clears (hysteresis).
        bool     pressureParked      = false;
        // Merge-instanced expansion (2026-07-03): derived hashes of the extra
        // per-hardware-instance drawables submitted beyond meshHash (instance
        // 0 keeps meshHash). Same lifecycle: released wherever meshHash is
        // released (sweep eviction, ClearDrawableMap). Empty for plain shapes.
        std::vector<uint64_t> extraMeshHashes;
        // Set of texture hashes this drawable references. NOT the refcount owner —
        // the canonical refcount tracking lives in g_drawables[meshHash].textureHashes
        // inside remix_renderer.cpp. This field is populated by the resolver as a
        // secondary record; ReleaseDrawable does not consult it.
        std::unordered_set<uint64_t> textureHashes;

        // ---- Texture re-capture-on-approach (2026-07-08) ----
        // Resident WIDTH (px) of this drawable's diffuse texture at the moment
        // it submitted. FO4 streams textures progressively, so a drawable first
        // resolved at distance captures a reduced mip and (because the texture
        // cache is name-keyed) would lock that blurry version for the session.
        // The Tick polls the LIVE diffuse resolution ~every 128 frames for
        // submitted lighting drawables; when the engine has streamed a strictly
        // larger mip in (player approached), it releases + re-resolves so the
        // resolution-folded texture hash yields a fresh full-res texture. 0 for
        // non-lighting drawables (never set) -> poll skips them.
        uint16_t submittedDiffuseWidth = 0;

        // Last resolver gate that returned false. Snapshotted from
        // Resolvers::Trace::LastStep() after each resolver call when
        // submittedToRemix is still false. 0 (kIdle) means "never been resolved"
        // (resolver loop's freshness gate skipped this entry, or it's brand-new).
        // Used by the sweep stats to break down `pending` by gate.
        int lastFailedResolverStep   = 0;

        // ---- Resolve retry backoff (2026-07-02) ----
        // Every failed resolve used to be retried on EVERY tick for as long
        // as the entry stayed inside the retry window -- with a persistent
        // failure class (post-load submitFailed storm) that meant thousands
        // of full parse+extract attempts per frame on the game thread
        // (measured 30-62ms/frame Tick, game fps collapse, user-visible
        // freezes). Failures now schedule their next attempt: the first 4
        // retries stay at 1-frame spacing (async texture readback completes
        // within a few ticks), then the delay doubles per attempt up to a
        // 512-frame cap, so a broken entry costs ~one resolve per 8.5s
        // instead of 60/s. Crash-caught resolves get a flat 120-frame delay.
        uint32_t resolveAttempts     = 0;
        uint16_t holeWaits           = 0;  // [Materials] OpaqueWithoutHoles: tries that waited for the picture
        uint64_t nextRetryFrame      = 0;

        // Drawn in plain grey, because the game had no picture for it on the graphics card. Tick looks whether it has one
        // later; Due = it has, the material is made again in place.
        bool     standInPicture      = false;
        bool     standInDue          = false;

        // ---- Resolver crash blacklist (2026-07-21) ----
        // SEH-caught resolver crashes for this key. At
        // kResolverCrashBlacklistCount the key is blacklisted: the resolve
        // loop skips it entirely instead of re-faulting through the guard
        // every kCrashRetryDelayFrames forever (field log: CRASH CAUGHT #200
        // with the same key as #100). Pardoned wholesale when a load screen
        // ends -- the moment the engine rebuilds the world and a reused
        // pointer value can legitimately become valid again.
        uint8_t  resolveCrashCount   = 0;
        bool     crashBlacklisted    = false;

        // ---- Live transform (animated statics) ----
        // Refreshed on every hook fire from BSGeometry::m_worldTransform
        // (offset 0x70 on NiAVObject). The engine evaluates scene-graph
        // controllers (NiTransformController etc.) before GetRenderPasses
        // fires, so this reflects the current animated pose. OnFrame
        // applies it to DrawInstance so animated statics (doors, gates,
        // machinery) render at their live pose instead of the captured-
        // at-resolver-time baked transform. Layout matches Remix's row-
        // major 3x4 (Beth->Remix coord swap already applied).
        float liveWorldTransform[3][4] = {};
        bool  liveTransformValid       = false;

        // Set by the fire hook when liveWorldTransform actually CHANGED
        // (bitwise) since the last DrainDirtyPoses; the key is queued once
        // on the dirty list. Cleared when drained. Static geometry never
        // sets this, so per-frame pose propagation is O(animating objects)
        // instead of O(entire map).
        bool  poseDirty                = false;

        // Set by the lighting resolver when this drawable was identified as
        // a worldspace LOD chunk (parent chain "chunk"/level or "obj").
        // Tick maintains g_lodChunkKeys from it so the LOD walks visit the
        // chunk entries only, not the whole map.
        bool  isLODChunk               = false;

        // ---- Live-RT texture refresh (2026-07-18 Pip-Boy screen) ----
        // hasLiveTexture: set by the lighting resolver when extraction
        // detected an RT-backed source texture (engine composites UI into
        // it at runtime). Tick's poll then runs a SHADOW re-resolve every
        // [ViewModel] ScreenRefreshFrames while the engine draws the
        // drawable: the entry STAYS submitted (and rendering) while the new
        // texture generation extracts asynchronously; when the resolver
        // finally submits, SubmitDrawable swaps the instance's handles in
        // place -- no release-first gap, no screen flicker.
        bool    hasLiveTexture         = false;
        bool    liveTexRefreshInFlight = false;
        uint8_t liveTexRefreshAttempts = 0;

        // Shadow-resolve door (2026-07-18 v2). TryResolveStatic early-
        // returns on submitted entries; the shadow-refresh polls set this
        // for exactly one resolver call so the re-resolve actually RUNS
        // (without it every shadow attempt was a silent no-op -- the
        // original 0c0c9e7 live-refresh never executed). Cleared by the
        // resolver on entry.
        bool    shadowResolveRequested = false;

        // ---- Pip-Boy screen feed (2026-07-18 v2) ----
        // isPipboyScreen: lighting resolver tags the 1P "Screen:0" leaf.
        // pipboyFeedSeqSubmitted: sequence number of the published feed
        // texture the submitted material names; Tick schedules a shadow
        // re-resolve whenever a newer one is published.
        bool     isPipboyScreen          = false;
        uint64_t pipboyFeedSeqSubmitted  = 0;

        // ---- 1st-person viewmodel (2026-07-18) ----
        // Set by the lighting resolver when this geometry descends from
        // PlayerCharacter::firstPersonSkeleton (guarded parent-chain walk).
        // Mirrored into ExtractedMesh::isViewModel at submit so OnFrame can
        // apply the synthetic-space -> render-world translation and the
        // hidden-in-3rd-person skip. See ExtractedMesh::isViewModel.
        bool  isViewModel              = false;

        // ---- Visual effect ([Effects], 2026-09-26) ----
        // Set by the resolver for effect-shader meshes and particle systems
        // that are drawn as effects (not [Emissive] EffectEmitters light
        // sources). OnFrame draws them only while the engine draws them
        // (SnapshotEffectStale).
        bool  isEffectFx               = false;
        // [Effects] AnimatedAlpha: the alpha threshold is animated by a
        // controller; the fire hook records the live value each frame
        // (SnapshotEffectAlpha).
        bool  animatedAlpha            = false;

        // ---- Rigid actor attachment (2026-09-23 animation sync) ----
        // Set by the lighting resolver for a NON-skinned drawable whose parent
        // chain reaches an actor's 3D root (TopFadeNode owned by an ACHR:
        // equipped weapons and mods, rigid hair pieces, helmets) or the 1st-
        // person root. Tick re-reads these poses right after the bone read
        // ([Skinning] SyncRigidAttachments); while that is on, the fire hook
        // leaves liveWorldTransform to Tick.
        bool  actorAttached            = false;
        // Animation owner key shared by an actor's skinned parts and its rigid
        // attachments (the owning ACHR, or SkinnedMeshes::kViewModelOwner for
        // 1st-person parts; 0 = unknown). Set by the lighting resolver. Bone
        // throttles decide per owner, and the rigid sync holds an owner's
        // attachments on ticks its bones were not sent.
        uintptr_t animOwner            = 0;

        // ---- Skinned-actor visibility (2026-07-08 hair-through-hats) ----
        // isSkinnedActor: set by the lighting resolver when this drawable
        // submitted as a skinned mesh; Tick maintains g_skinnedKeys from it.
        // engineCulled: refreshed once per Tick from the LIVE NiAVObject
        // flags qword (+0x108, bit 0 = app-culled/hidden): the engine hides
        // equipment-suppressed geometry (hair under hats, gore parts) by
        // setting that bit and simply stops firing GetRenderPasses -- a
        // submitted skinned drawable would otherwise keep rendering through
        // the hat forever. Read SEH-guarded; on read failure the last state
        // is kept.
        bool  isSkinnedActor           = false;
        bool  engineCulled             = false;
        // [Skinning] DismemberSegments (2026-09-23): the skinned part is a
        // BSSubIndexTriShape (set by the resolver); actorSegSig = the shown-
        // segment signature baked into the submitted mesh (0 = all shown);
        // actorSegTris = its triangle count, for the Tick re-read.
        bool     actorSegmented        = false;
        uint64_t actorSegSig           = 0;
        uint32_t actorSegTris          = 0;
        // Every segment hidden (the engine draws nothing of this part): the
        // mesh went in whole and OnFrame skips it like an app-culled part.
        bool     actorSegAllHidden     = false;

        // [Skinning] FollowBodyChanges: BsExtraction::SkinGeometrySignature of the vertices the submitted mesh was made
        // from. Tick compares it with the living shape; Due = they differ, the mesh is made again in place.
        uint64_t skinGeometrySig       = 0;
        bool     skinGeometryDue       = false;

        // [Grass] ExpandInstances (2026-09-23): the leaf is engine grass
        // (BSMultiStreamInstanceTriShape). grassSig = identity of the
        // placement streams the submitted drawable was built from (entry
        // pointers and counts); grassRef = player position at that submit;
        // grassTrimmed = the distance / count limits left placements out, so
        // the set is updated when the player moves away from grassRef.
        bool     isGrass               = false;
        bool     grassTrimmed          = false;
        uint64_t grassSig              = 0;
        float    grassRef[3]           = { 0.0f, 0.0f, 0.0f };
        // grassKeptRadius: distance from grassRef to the farthest placement
        // kept (the trimmed list covers only that disc, so the update
        // triggers at a quarter of it rather than of MaxDistance).
        // grassRebuildPending: an update is due but the new placements are
        // still being read back; the submitted list stays until they are in
        // (no gap in the grass), checked every tick meanwhile.
        float    grassKeptRadius       = 0.0f;
        bool     grassRebuildPending   = false;
        // [Grass] TrimCellSize: a list the cap trimmed is chosen in whole
        // world-space cells of grassCellSize. grassCellHist = placement count
        // per cell (packed cell key, count; sorted by key) of every placement
        // the list was built from; grassCells = the kept cells (sorted). Tick
        // picks the cells again from the histogram and updates the list only
        // when the pick differs. Both are empty when the list is not in cells.
        float    grassCellSize         = 0.0f;
        std::vector<std::pair<uint64_t, uint32_t>> grassCellHist;
        std::vector<uint64_t> grassCells;
        // [Terrain] BlendLayers: the quadrant was submitted with a layer
        // bake, and the sum of its layer textures' resident widths then.
        // Tick re-bakes when the engine has streamed sharper layers in, or
        // drops to layer 0 when the bake self-test failed.
        bool     terrainBaked          = false;
        uint32_t terrainLayerRes       = 0;

        // ---- Engine residency (redesign phase 7) ----
        // Skinned ([Skinning] ResidencyFromEngine), refreshed each Tick:
        //   engineResidency 0 = unknown (no owner read: stale logic),
        //   1 = owner loaded + enabled + cell attached, 2 = owner gone
        //   (unloaded, disabled/deleted, root app-culled, cell detached).
        //   residencyHeldHidden: this part's undrawn verdict, updated only
        //   while some part of the same owner is drawn, held otherwise.
        // LOD chunks ([Culling] LodChunkResidencyFromEngine), refreshed each
        // Tick: chunkEngineHidden is the debounced verdict; chunkRawHidden /
        // chunkRawSince the undebounced one and the frame it last changed.
        uint8_t  engineResidency       = 0;
        bool     residencyHeldHidden   = false;
        bool     chunkEngineHidden     = false;
        bool     chunkRawHidden        = false;
        uint64_t chunkRawSince         = 0;
        uintptr_t residencyOwner       = 0;
        // Chunk kind and footprint, mirrored by the lighting resolver with
        // isLODChunk: 1 = terrain ("chunk" under a "4"/"8"/"16"/"32" level
        // node), 2 = object LOD (block root "obj"). Beth units.
        uint8_t  chunkKind             = 0;
        float    chunkOriginX          = 0.0f;
        float    chunkOriginY          = 0.0f;
        float    chunkExtent           = 0.0f;
        // World position of the LOD leaf when the resolver built its mesh
        // (m_worldTransform.pos, Beth units). The footprint, the loaded-area
        // cut and the Remix mesh are all taken from that transform; a leaf
        // whose live position differs (the engine moved the LOD tree, as for
        // an interior's exterior-LOD backdrop) is re-resolved
        // ([Culling] LodFollowsMoves).
        float    lodResolvedPos[3]     = {};
        bool     lodResolvedPosValid   = false;
        // [Culling] LodEngineResidency (the research notes):
        // chunkHideFrame = the frame Tick first read the engine hiding this
        // chunk (OnFrame logs the latency to its own hide from it);
        // chunkHideReason = why (LodHideReason); chunkHeldForReplacement =
        // the hide is held while the chunk's replacement is still resolving.
        // lodSeeded: the entry was created by the LOD tree walk, not a fire.
        uint64_t chunkHideFrame        = 0;
        uint8_t  chunkHideReason       = 0;
        bool     chunkSegmented        = false;  // leaf is a BSSubIndexTriShape
        // Object LOD per-cell segments (LodEngineResidency): signature of the
        // hidden top-level segments now (segMaskLive, Tick) and in the mesh
        // Remix has (segMaskSubmitted, resolver); 0 = none hidden. When they
        // differ Tick requests a shadow re-resolve that drops the hidden
        // cells' triangles (segRefreshPending); segMaskSince = the frame the
        // live signature last changed.
        uint64_t segMaskLive           = 0;
        uint64_t segMaskSubmitted      = 0;
        uint64_t segMaskSince          = 0;
        bool     segRefreshPending     = false;
        // The loaded-area cut in the submitted mesh (segMaskSubmitted) left
        // no triangle, so the mesh went in whole (resolver; Tick hides it).
        bool     lodCutEmpty           = false;
        bool     chunkHeldForReplacement = false;
        bool     lodSeeded             = false;
        // Created by the walk over nearby objects ([Culling] SeedNearbyRadius), not a fire.
        bool     nearSeeded            = false;
        // Keeps an entry inside the resolve retry window without counting as
        // an engine draw (seeded LOD, segment rebuilds). SeenFrame stays the
        // engine's draws only.
        uint64_t resolveWindowFrame    = 0;
        // Full-detail objects follow their cell (LodEngineResidency):
        // cellResidency 0 = unknown (always shown), 1 = the scene chain
        // reaches the world (cell attached), 2 = the chain ends below it or
        // is app-culled (cell detached / buffered, or hidden by the engine).
        // cellHideFrame as chunkHideFrame. cellAnchor = the node whose
        // parent link is re-checked each Tick (the cell's own 3D root).
        uint8_t   cellResidency        = 0;
        uint64_t  cellHideFrame        = 0;
        uintptr_t cellAnchor           = 0;
        uint8_t   cellAnchorTries      = 0;
        // Removed objects (EngineLifetime; RefreshSceneAttachLocked, rule in
        // src/removed_rules.h): the model root (nearest top fade node) and its
        // owner reference while the engine drew the object, and whether it is
        // hidden because that reference was removed (disabled, deleted, 3D
        // unloaded) while its geometry lives on. Hidden through the cell flip
        // set. sceneOldRuleCounted: counted once in "oldRuleKept" (the old
        // chain-shape rule would have hidden it).
        uintptr_t sceneModel           = 0;
        uintptr_t sceneRef             = 0;
        bool      sceneGone            = false;
        bool      sceneOldRuleCounted  = false;

        // [Experimental] ElideRetainedStatics: the entry was eligible at the
        // last sweep. Eligible on two sweeps in a row = its engine passes are
        // elided (semantic_capture.cpp, RefreshElideLocked).
        bool      elideCandidate       = false;

        // A face: Tick looks whether the game has moved its vertices since they
        // were last sent. sentVertices stands for the positions sent
        // last (0 = not looked at yet).
        bool     watchVertices        = false;
        uint64_t sentVertices  = 0;
        uint8_t  faceNeutralReads      = 0;  // neutral poses read in a row, not shown yet
        // [Materials] FaceGenRuntimeTextures: the engine finished (or
        // rewrote) this head's runtime-generated face textures after it was
        // submitted; Tick releases and re-resolves it with the finished ones.
        bool     faceGenRefreshPending = false;

        // ---- Merge-instanced capture upgrade (2026-07-04) ----
        // Set by the lighting resolver when a multi-segment merge shape had
        // to submit with a fallback partition because DrawCapture starved:
        // run-4 ground truth is that the engine only issues the chunk draws
        // for clusters it is actually rendering (visible), while the record
        // SRV is bound every frame regardless -- so a cluster off-screen at
        // resolve time can never capture then, but will capture the moment
        // the player looks at it. Tick keeps a background watch alive from
        // these fields (pointer IDENTITIES only, never dereferenced) and,
        // when the capture completes, releases the fallback submission and
        // re-resolves so the engine-exact baked geometry replaces it.
        bool     mergeCaptureUpgradePending = false;
        void*    mergeWatchBuf              = nullptr;
        void*    mergeWatchSrv              = nullptr;
        uint32_t mergeWatchRecordCount      = 0;
        uint32_t mergeWatchSegTris[4]       = {};
        // Release->re-resolve cycles spent on capture upgrades (successful
        // bakes AND failed ones). Durable superset of DrawCapture's
        // per-watch budgets, which are lost whenever the watch slot is
        // recycled under pressure: without this cap a shape whose bakes
        // never validate churns handle destroy/create + flicker forever.
        uint32_t mergeUpgradeReleases       = 0;

        // Material re-resolve generation this entry was last resolved
        // under (see RequestMaterialReresolve). A submitted entry behind the
        // global generation is rebuilt in place by the poll loop.
        uint32_t materialReresolveGen       = 0;

        // Submits a resolver queued for this entry (bumped where it marks the
        // entry submitted). Tick compares it across the resolver call of an
        // in-place material re-resolve: changed = the rebuild was queued.
        uint32_t submitSerial               = 0;
        // In-place material re-resolve in flight (pending texture decodes,
        // mesh parses, captures): polled every tick outside the per-tick
        // start cap until it lands, is rejected or runs out of time.
        bool     materialRefreshActive      = false;
        // Last resolver step of this entry's refresh (its give-up log).
        uint8_t  materialRefreshStep        = 0;
        // Generation the refresh in flight started under, and when
        // (GetTickCount64 ms). A newer press restarts it.
        uint32_t materialRefreshGen         = 0;
        uint64_t materialRefreshStartMs     = 0;
        // Forced replacements of this generation that failed on the Remix
        // thread (TakeFailedReplaces): the rebuild is re-armed a few times.
        uint8_t  materialRefreshFailures    = 0;
        // The submitted merge cluster is the one-record fallback (no capture
        // or partition): a material re-resolve may rebuild it the same way,
        // but never trades a captured cluster for it.
        bool     mergeFallbackSubmitted     = false;

        // Effects whose emission follows the daylight (Effects::FxEmission::
        // daylightDependent): the WeatherBridge::DaylightBand the submitted
        // material was built under, -1 when it does not depend on it. Tick
        // re-resolves the entry when the band changes.
        int8_t   fxDaylightBand             = -1;

        // [Emissive] LiveEmission. emissiveAnimated: a lighting shape whose
        // shader property has a controller or takes the region's emittance,
        // so its emissive can change (set by the capture hook, sticky). emissiveDue: the live emissive left
        // the one the submitted material was built with; Tick re-resolves the
        // entry in place. The values live in g_emissiveWatch.
        bool     emissiveAnimated           = false;
        bool     emissiveDue                = false;

        // Cached merge-instanced classification (-1 unknown, 0 plain,
        // 1 BSMergeInstancedTriShape). The RTTI leaf-class walk + strstr
        // the lighting resolver used to run on EVERY attempt of EVERY
        // non-skinned drawable is paid once per drawable now -- a live
        // shape's leaf class can't change.
        int8_t   mergeLeafKind              = -1;

        // Resolve deferrals spent waiting on the t7 table wrapper's
        // pending-upload counter (lighting resolver, take 13.1). Bounded:
        // the +0x44 counter was verified only for the bake-path
        // wrapper creator, so a BA2-variant wrapper reading junk there must
        // not park the shape in defer-forever (invisible geometry). Past
        // the cap the resolver treats it as a plain reject and the
        // capture/fallback chain still renders something.
        uint16_t mergeT7Deferrals           = 0;
        // [Materials] PaletteRowsPerPart: the palette rows of a merged piece with the factors of its parts applied
        // (PaletteRowGroups::ScaleRows). mergeRowsKnown: worked out; mergeRow = the most common row, mergeRows = one
        // per vertex, empty when all are the same.
        bool     mergeRowsKnown             = false;
        uint8_t  mergeRow                   = 255;
        std::vector<uint8_t> mergeRows;

        // ---- Phase-1 resolve cache (2026-07-09 pop-in speed) ----
        // The lighting resolver's parse + mesh build + tint derivation runs
        // dozens-to-hundreds of times per streaming burst, and until the
        // drawable's textures finish their async readback + decode (a few
        // ticks) every retry re-did that per-vertex work just to throw it
        // away at the diffuse gate. The resolver stashes its phase-1 output
        // here between texture-pending retries (opaque: the concrete type
        // lives in lighting_static.cpp; the type-erased shared_ptr deleter
        // frees it correctly on eviction / ClearDrawableMap). Cleared on
        // successful submit and once the retry backoff goes exponential so
        // a permanently-failing drawable doesn't pin its vertex copy.
        std::shared_ptr<void> resolveCache;
    };

    // Convert a Bethesda NiTransform (engine row-vector convention: world =
    // v * M + t) into a Remix-friendly column-vector row-major 3x4:
    // linear = P * M^T where P is the Beth->Remix X/Y mirror, translation
    // x/y swapped, scale applied. See the definition's comment block for
    // the derivation (anchored by the camera path). Output is
    // mesh.worldTransform[3][4].
    void BuildRemixTransform(const NiTransform& niXf, float out[3][4]);

    // Recover the MSVC-mangled class name of a NiAVObject (or any C++ object
    // with a vtable in the loaded Fallout4.exe module). Walks
    // vtable[-1] -> COL -> TypeDescriptor RVA -> module_base + RVA + 0x10 =
    // mangled string, strips ".?AV"/".?AU" prefix, trims at "@@". SEH-guarded
    // so a stale vtable pointer doesn't crash the caller. Writes "?" on fault
    // or empty/null input. Requires Install() to have run (sets module base).
    void GetLeafClassName(void* obj, char* out, size_t outSize);

    // ---- [ViewModel] 1st-person rendering (2026-07-18) ----
    // The engine keeps the 1P graph in a synthetic origin-local space that is
    // ROTATION-LOCKED to the camera (diag-proven: the body root stays fixed
    // while the player looks around, and wanders with animation while the
    // "Camera" bone sits frozen at (0,0,120.5) -- static BY CONSTRUCTION
    // because the frame follows the camera). The camera bone is the
    // synthetic-space pose the real cameraNode is derived from, so the
    // synthetic->world map solves exactly:
    //   cameraNode = camBone * S  =>  S = camBone^-1 * cameraNode
    // OnFrame composes S onto every viewmodel instance/bone transform.
    //
    // Returns true while the viewmodel should render (1P root present, not
    // app-culled, camera bone resolved + plausible) and fills the bone's
    // full synthetic-space world transform (Beth row-vector rotation rows +
    // translation + scale). Thread-safe snapshot (written on the game
    // thread in Tick, read on the Remix thread in OnFrame).
    struct ViewModelAnchor {
        float rot[3][3];  // camera bone rotation rows (Beth, row-vector)
        // Game camera position in the 1P space (Beth): the first-person
        // NiCamera ([ViewModel] AnchorNiCamera) or the camera bone, plus the
        // sight offset while aiming.
        float pos[3];
        float scale;
        float adsBlend;   // FirstPersonState ADS blend, 0..1
    };
    bool GetViewModelAnchor(ViewModelAnchor& out);

    // Live view frustum of the NiCamera under the 1P "Camera" bone
    // (2026-09-26; skeleton.nif: Camera -> NiNode -> NiCamera with a
    // BSFrustumFOVController). Unit-distance slopes: tanHalfX = (R-L)/2,
    // tanHalfY = (T-B)/2. Refreshed in Tick with the anchor; false while the
    // camera or a plausible frustum is not available.
    bool GetFirstPersonCameraFrustum(float& tanHalfX, float& tanHalfY);

    // Resolver query (game thread): does this geometry descend from
    // PlayerCharacter::firstPersonSkeleton? Guarded parent-chain walk,
    // <=64 hops; false when the player/skeleton is unavailable.
    bool IsViewModelGeometry(void* geometry);

    // Resolver query (game thread): does this geometry hang off an actor --
    // is its parent chain rooted at a TopFadeNode whose owning reference is
    // an Actor (ACHR, the player included)? Guarded walk, <=48 hops. Used to
    // tag rigid actor attachments for the per-Tick pose re-read.
    bool IsActorAttachedGeometry(void* geometry);
    // Same walk, returning the owning ACHR reference (0 when the geometry is
    // not under an actor's 3D root). Used as the animation owner key.
    uintptr_t FindActorOwner(void* geometry);

    // Resolver query (game thread, [Culling] LodEngineResidency): which LOD
    // tree the geometry hangs under -- 1 = terrain LOD root or one of its
    // level roots, 2 = object LOD root or one of its level roots, 0 = none.
    // Tags LOD leaves the parent-name pattern ("chunk"/level, "obj" two up)
    // misses, so the engine's LOD state governs them too. Guarded walk.
    uint8_t ClassifyLodTree(void* geometry);
    // Resolver query (game thread): the geometry's parent chain passes the
    // node every attached exterior cell's 3D root hangs under (TES+0x20):
    // it is full-detail cell content (references, precombined meshes), never
    // LOD, whatever its parents are named. Guarded walk, <=48 hops; false
    // when unreadable or not under it.
    bool IsUnderCellContainer(void* geometry);
    // True when the object's class is BSSubIndexTriShape (the only LOD leaf
    // class whose per-cell segment state may be read).
    bool IsSubIndexTriShape(void* obj);
    // Offset of an actor part's segment data by class: +0x170 on
    // BSSubIndexTriShape, +0x188 on BSDynamicTriShape (FaceGen head parts
    // keep their NIF segments through the conversion; [Skinning]
    // FaceGenSegments), 0 = no segment data for this class.
    uintptr_t ActorSegDataOffset(void* obj);
    // Resolver query (game thread): the per-cell segment state of an object
    // LOD BSSubIndexTriShape. Returns the hidden-segment signature (0 = none
    // hidden, or unreadable/unsegmented: draw it whole) and, when some are
    // hidden, fills `visible` with the (firstIndex, triangleCount) index
    // ranges of the shown non-empty top-level segments.
    uint64_t LodSegmentVisibleRanges(void* leaf,
                                     std::vector<std::pair<uint32_t, uint32_t>>& visible);

    // [Skinning] DismemberSegments: which triangles of an actor
    // BSSubIndexTriShape the engine draws. Actor segments carry the body
    // parts and, as sub-segments, the gore caps / stumps the dismemberment
    // code keeps hidden until the part is severed. Source, in order:
    //   - the engine's own draw ranges (segment data +0x20/+0x28), when they
    //     are built (not dirty);
    //   - otherwise the engine's rule replayed on the records: a shown
    //     record with triangles draws its whole range, a hidden one hands
    //     over to its shown children (BSSegData_RebuildDrawRanges).
    // Returns false when the shape is not segmented or unreadable (draw it
    // whole). *sig = identity of the shown set, 0 = everything shown (visible
    // left empty). `visible` (optional) = merged (firstIndex, triangleCount)
    // ranges in index-buffer units. info (optional) for logging.
    struct ActorSegInfo {
        uint32_t records       = 0;   // segment records (top + sub)
        uint32_t hiddenRecords = 0;   // non-empty records hidden (own or parent)
        uint32_t hiddenTris    = 0;   // triangles in hidden records
        uint32_t engineRanges  = 0;   // engine draw-range count (0 = none read)
        uint32_t shownTris     = 0;   // triangles in `visible`
        bool     dirty         = false;  // engine ranges pending rebuild
        bool     usedEngine    = false;  // `visible` came from the engine ranges
        bool     engineMismatch = false; // engine ranges differ from the record walk
    };
    bool ActorSegmentState(void* shape, uint32_t numTriangles,
                           std::vector<std::pair<uint32_t, uint32_t>>* visible,
                           uint64_t* sig, ActorSegInfo* info);

    // [GoreDiag]: one-line description of an actor part's visibility state
    // for the log -- its class, segment data (unsegmented/dirty, every
    // record as first/tris/parent/hideCount, the engine draw ranges) and the
    // app-culled bit of the part and each node up to its fade node, with
    // their names. Guarded reads; writes "" on failure.
    void DescribeActorPart(void* shape, char* out, size_t outSize);
    // [GoreDiag] filter: `actor` is a reference whose base form is an NPC
    // (not the player) within maxDist Beth units of the player. *outDist
    // gets the distance. Guarded reads.
    bool IsNpcNearPlayer(uintptr_t actor, float maxDist, float* outDist);

    // [Tint] hair log: the hair colour of an actor's base NPC (TESNPC +0x248
    // head data -> BGSColorForm), to compare with the fLookupScale the
    // engine wrote from it. Returns 0 = unavailable,
    // 1 = remappable: LUT row index in *rowIndex (flags +0x40 bit 1),
    // 2 = plain RGB in *rgb (0xRRGGBB). *formId = the colour form's id.
    // Guarded reads. (A head part's own colour form overrides the NPC's in
    // the engine; not read here.)
    int ReadNpcHairColor(uintptr_t actor, float* rowIndex, uint32_t* rgb,
                         uint32_t* formId);
    // Resolver query (game thread): a terrain LOD chunk partly inside the
    // attached loaded grid. The engine drops the LOD land under attached
    // cells (their full-detail terrain replaces it); the Remix mesh leaves
    // out the triangles whose centroid lies inside `rect` (Beth x0, y0, x1,
    // y1). Returns the cut signature (0 = no cut: fully outside, grid not
    // fully attached, or not a terrain chunk).
    uint64_t TerrainLodCut(const DrawableState& st, float rect[4]);
    // Resolver query (game thread): an object-LOD block (chunkKind 2,
    // unsegmented or with no segment hidden) against the loaded-area
    // rectangle ([Culling] LodCoverLoadedArea). Returns the cut signature
    // and `rect` (Beth x0, y0, x1, y1); 0 = no cut (outside, no rectangle,
    // switched off or not object LOD).
    uint64_t ObjectLodCut(const DrawableState& st, void* leaf, float rect[4]);
    // Leave out of mesh.indices the triangles whose world-XY centroid
    // (vertices placed by `xf`, Beth units) lies inside `rect`. False = no
    // triangle is left: the indices stay whole.
    bool CutTrianglesInRect(const NiTransform& xf, ExtractedMesh& mesh, const float rect[4]);

    // Fill `out` with submitted viewmodel drawables whose capture entry has
    // gone STALE (no GetRenderPasses fire for > maxAge frames). 1P shapes
    // fire every frame while the engine shows them (log-proven age=1), so a
    // stale entry is a 1P object the engine hid -- the lowered weapon while
    // the Pip-Boy is up, holstered gear, swapped scope overlays. OnFrame
    // skips these draws; they return within a frame of firing again.
    void SnapshotViewModelStale(uint64_t currentFrame, uint64_t maxAge,
                                std::unordered_set<uint64_t>& out);

    // Same stale-fire snapshot over the submitted visual effects
    // (DrawableState::isEffectFx). Effects are drawn only while the engine
    // draws them: a muzzle flash is shown for a couple of frames, a spent
    // explosion's systems stop drawing, an effect the engine culled drops
    // out. With `all` ([Effects] off) every effect key is returned except
    // first-person ones, which are only sight reticles then and follow the
    // age rule.
    void SnapshotEffectStale(uint64_t currentFrame, uint64_t maxAge, bool all,
                             std::unordered_set<uint64_t>& out);

    // [Effects] AnimatedAlpha: the live alpha state of every submitted
    // animated-alpha drawable, as recorded by its last engine draw. Packed:
    // bit 31 valid, bits 0-7 NiAlphaProperty threshold, bits 8-15 shader
    // property alpha x 255. Drawables not drawn yet are absent.
    void SnapshotEffectAlpha(std::unordered_map<uint64_t, uint32_t>& out);

    // [Effects] LiveMeshes: the live effect material values of every
    // submitted animated effect mesh, as recorded by its last engine draw.
    struct EffectLive {
        float color[3];       // base colour, 0..1
        float scale;          // base colour scale (emissive multiple)
        float uvOffset[2];
        float uvScale[2];
        float falloff[4];     // start, stop cosines, start, stop opacity
    };
    void SnapshotEffectLive(std::unordered_map<uint64_t, EffectLive>& out);

    // Same stale-fire snapshot over ALL submitted skinned drawables
    // (g_skinnedKeys). Actors are animated geometry -- the engine rebuilds
    // their render passes every frame they are shown -- so a skinned entry
    // that stopped firing is one the engine hid: the player's 3rd-person
    // body after a 3P->1P camera transition (which used to persist into
    // first person forever), despawned/unloaded NPCs, equipment-suppressed
    // parts. OnFrame skips these draws; they return within a frame of
    // firing again.
    // `heldOut` (optional) gets the stale parts kept only by engine
    // residency ([Skinning] ResidencyFromEngine), for the bone throttle.
    // `playerHideAge` (0 = off) is passed while the engine shows the
    // 1st-person graph: the player's own 3rd-person parts are then hidden
    // once they miss more than that many frames, or at once when the
    // player's 3rd-person root is app-culled, without the off-screen and
    // residency holds.
    void SnapshotSkinnedStale(uint64_t currentFrame, uint64_t maxAge,
                              std::unordered_set<uint64_t>& out,
                              std::unordered_set<uint64_t>* heldOut = nullptr,
                              uint64_t playerHideAge = 0);

    // Stale-fire snapshot over the submitted rigid actor attachments
    // (g_actorRigidKeys, 1st-person parts excluded): holstered weapons, a
    // worn Pip-Boy, helmets. A part stale for > maxAge frames is hidden when
    // its owner still draws other parts (the engine hid this one) or when
    // every stale skinned part of the owner is in `skinnedHidden` (the actor
    // itself is hidden). An owner whose stale parts are kept is off screen,
    // so its attachments keep drawing like its body.
    // `playerHideAge` as in SnapshotSkinnedStale.
    void SnapshotActorRigidStale(uint64_t currentFrame, uint64_t maxAge,
                                 uint64_t playerHideAge,
                                 const std::unordered_set<uint64_t>& skinnedHidden,
                                 std::unordered_set<uint64_t>& out);

    // ---- Pip-Boy screen feed (2026-07-18 v2) ----
    // The Pip-Boy screen material's texture is NOT the Scaleform RT
    // ([LiveTex] log-proven silent while "Screen:0" submits fine): the
    // engine paints the UI onto the mesh via a draw the capture pipeline
    // never sees. Route instead: PipboyScreenFeed (hkPresent) renders the
    // Pip-Boy UI layer into a GPU texture under a fixed hash and publishes
    // it here; the lighting resolver overrides the tagged Screen:0
    // drawable's diffuse+emissive with it once, and PipboyScreenFeed then
    // re-points that texture at each new frame in place. All calls are
    // game-render-thread only (hkPresent / Tick / resolvers share that
    // thread).
    //
    // Publish the screen texture (a prepared D3D11 import, display-ready:
    // tinted, opaque). Bumps the sequence so the drawable re-resolves once.
    void SetPipboyScreenFeedTexture(std::shared_ptr<const ExtractedTexture> tex);
    // Monotonic sequence of published textures (0 = never published).
    uint64_t PipboyScreenFeedSeq();
    // Latest display-ready feed texture (null before the first supply).
    std::shared_ptr<const ExtractedTexture> GetPipboyScreenFeedTexture();
    // Resolver callback: the lighting resolver tags the 1P Screen:0 leaf
    // and registers its PassKey here so feed gating can find it.
    void RegisterPipboyScreenDrawable(uint64_t key);
    // present_hook gate: true while the fed pixels actually PRESENT on the
    // mesh -- screen drawable registered + submitted + firing fresh AND the
    // viewmodel is active. False in Power Armor (no 1P Screen:0), at
    // terminals (viewmodel culled), and whenever the drawable is gone, so
    // the full-screen composite fallback keeps the UI visible somewhere.
    bool PipboyScreenFeedWanted();

    // Install the BSLightingShaderProperty render-pass-equivalent hook
    // (slot 0x2B at Fallout4.exe RVA 0x02172540) and start tracking
    // captured drawables in the DrawableMap.
    //
    // No-op if [SemanticCapture] Enabled=0. Idempotent.
    // Returns true on success.
    bool Install();

    // Run the resolve loop + (rate-limited) sweep + stats line. Call every
    // frame from hkPresent (game thread); a D3D11 device is required for
    // texture readbacks performed by resolvers. The resolve loop runs every
    // call (cheap when every drawable is already submitted); the sweep is
    // internally rate-limited to every kSweepPeriodFrames frames.
    //
    // device is the D3D11 device used by texture readback inside resolvers.
    void Tick(ID3D11Device* device);

    // Drop every tracked drawable: release Remix-side handles and clear
    // g_drawableMap. Called from the F4SE PreLoadGame handler.
    void ClearDrawableMap();

    // Rebuild every submitted drawable so material/texture settings changed
    // at runtime reach geometry that already resolved. Tick re-runs each
    // resolver as a shadow resolve and the new handles replace the drawn
    // ones in place (no gap; particles still release and re-resolve).
    // Rate-limited in Tick (a few per tick inside ResolveBudgetMs, nearest
    // in view first), so it drains over a few seconds. Thread-safe.
    void RequestMaterialReresolve();
    // How often that was asked for.
    uint32_t MaterialReresolveCount();

    // Suspend (true) / resume (false) the resolve loop across a save-game
    // load. Set from the F4SE PreLoadGame / PostLoadGame handlers. The
    // destination cell fires GetRenderPasses DURING the load screen while
    // the engine is still building/freeing that world on its loader thread;
    // resolving against that half-built state caused parse_start access
    // violations that permanently blacklisted the player's own cell
    // (2026-07-02: 37 "CRASH CAUGHT ... skipping permanently" during one
    // load = the "area I'm standing in never loads" report). While active,
    // Tick still runs its sweep + stats; only resolves are skipped. A
    // 3600-frame failsafe clears a stuck flag (PostLoadGame never firing,
    // e.g. load aborted to main menu) so the world can't stay empty.
    void SetLoadingScreenActive(bool active);
    bool LoadingScreenActive();

    // Aggregate flag-bit counters over the set of drawables that pass the
    // active filter in SnapshotActiveDrawables. Diagnostic-only -- helps
    // tell whether the engine signals LOD-vs-full-detail visibility via
    // NiAVObject::flags before we commit to a flag-based draw filter.
    struct ActiveFlagStats {
        uint32_t total          = 0;
        uint32_t isLod          = 0;  // kFlagIsMeshLOD     (1 << 12)
        uint32_t fadedIn        = 0;  // kFlagFadedIn       (1LL << 37)
        uint32_t notVisible     = 0;  // kFlagNotVisible    (1LL << 39)
        uint32_t lodFadingOut   = 0;  // kFlagLODFadingOut  (1LL << 36)
        uint32_t forcedFadeOut  = 0;  // kFlagForcedFadeOut (1LL << 38)
    };

    // Build the set of submitted drawable hashes whose state.lastSeenFrame
    // is within `maxAge` of `currentFrame`. Caller passes an empty set;
    // function locks g_drawableMutex briefly and fills it. Used by OnFrame
    // to skip drawing drawables the engine stopped firing for (LOD swaps,
    // off-frustum culling) without evicting their cached mesh handles.
    //
    // If `stats` is non-null, populates per-flag counters over the same set
    // (only counts drawables that pass the active-age filter).
    void SnapshotActiveDrawables(uint64_t currentFrame,
                                 uint64_t maxAge,
                                 std::unordered_set<uint64_t>& out,
                                 ActiveFlagStats* stats = nullptr,
                                 std::unordered_map<uint64_t, std::array<float, 12>>* livePoses = nullptr);

    // Drain poses that changed since the last call into `out` (appends;
    // caller clears). O(changed-this-frame) instead of O(map): the fire hook
    // queues a key only when the captured world transform differs bitwise
    // from the stored one, i.e. animated statics mid-motion. Replaces the
    // per-frame full-map SnapshotActiveDrawables walk in OnFrame (measured
    // 4-5ms/frame in dense scenes); SnapshotActiveDrawables remains for
    // periodic diagnostics.
    void DrainDirtyPoses(std::unordered_map<uint64_t, std::array<float, 12>>& out);

    // Fill `out` with key -> (currentFrame - lastSeenFrame) for every tracked
    // worldspace LOD chunk drawable. O(chunks), called once per Remix frame
    // by OnFrame's stale-chunk filter: the engine fires GetRenderPasses every
    // frame for geometry that survives its culling, so a chunk whose age
    // grows is one the engine hid (its cells attached at full detail) and
    // must not be drawn over the streamed-in buildings. Also returns the
    // cumulative fire count so the caller can detect "scene not rendering"
    // states (pause menu / main menu) where every drawable stops firing and
    // staleness is meaningless.
    // [Culling] LodChunkResidencyFromEngine: fill `out` with the LOD chunks
    // the engine's own LOD state hides (debounced; refreshed each Tick).
    // `counters` (optional) gets the last refresh's reasons (raw, before the
    // hysteresis) and the flips and suppressed flickers since the previous
    // call with counters (reset on read).
    // [Culling] LodEngineResidency adds: appCulled (app-cull on the chunk's
    // own chain), heldForReplacement (hides held while the replacement
    // resolves), seeded (entries the LOD tree walk created since the last
    // read), destroyed (LOD entries the engine destroyed since the last
    // read), tracked (LOD entries in the map).
    struct LodChunkResidencyCounters {
        uint64_t hidden = 0, detached = 0, toggled = 0, segHidden = 0,
                 gridCovered = 0, lodRootHidden = 0, unknownSeg = 0,
                 flips = 0, suppressed = 0;
        uint64_t appCulled = 0, heldForReplacement = 0, seeded = 0,
                 destroyed = 0, tracked = 0, segRefresh = 0, partialSeg = 0;
        uint32_t worldspace = 0;  // current worldspace FormID (TES+0xD8)
        uint64_t loadedArea = 0;  // object LOD hidden whole inside the loaded area
        uint64_t loadedAreaCut = 0;  // object LOD shown with the loaded area cut out
        bool     coverMode  = false;  // loaded-area cover active
        bool     gridValid = false;
    };
    // Key -> value map with open addressing: clear() is a generation bump and
    // nothing is allocated per entry. OnFrame indexes the LOD chunk snapshot
    // with it.
    class FrameKeyMap {
    public:
        void clear() {
            m_size = 0;
            if (++m_gen == 0) {  // wrapped: really empty the stamps
                std::fill(m_stamp.begin(), m_stamp.end(), 0u);
                m_gen = 1;
            }
        }
        void reserve(size_t n) {
            size_t cap = 64;
            while (cap < n * 2) cap <<= 1;
            if (cap > m_keys.size()) Rehash(cap);
        }
        void set(uint64_t key, uint64_t value) {
            if ((m_size + 1) * 2 > m_keys.size()) Rehash((std::max)(size_t(64), m_keys.size() * 2));
            const size_t mask = m_keys.size() - 1;
            for (size_t i = Home(key) & mask;; i = (i + 1) & mask) {
                if (m_stamp[i] != m_gen) {
                    m_stamp[i] = m_gen;
                    m_keys[i] = key;
                    m_vals[i] = value;
                    ++m_size;
                    return;
                }
                if (m_keys[i] == key) { m_vals[i] = value; return; }
            }
        }
        // Pointer to the value, or null.
        const uint64_t* find(uint64_t key) const {
            if (m_size == 0) return nullptr;
            const size_t mask = m_keys.size() - 1;
            for (size_t i = Home(key) & mask;; i = (i + 1) & mask) {
                if (m_stamp[i] != m_gen) return nullptr;
                if (m_keys[i] == key) return &m_vals[i];
            }
        }
        bool   contains(uint64_t key) const { return find(key) != nullptr; }
        size_t size() const { return m_size; }
    private:
        static size_t Home(uint64_t k) { return static_cast<size_t>((k * 0x9E3779B97F4A7C15ull) >> 32); }
        void Rehash(size_t cap) {
            std::vector<uint64_t> ok = std::move(m_keys), ov = std::move(m_vals);
            std::vector<uint32_t> os = std::move(m_stamp);
            const uint32_t og = m_gen;
            m_keys.assign(cap, 0);
            m_vals.assign(cap, 0);
            m_stamp.assign(cap, 0);
            m_gen = 1;
            m_size = 0;
            for (size_t i = 0; i < os.size(); ++i) {
                if (os[i] == og && og != 0) set(ok[i], ov[i]);
            }
        }
        std::vector<uint64_t> m_keys, m_vals;
        std::vector<uint32_t> m_stamp;
        uint32_t m_gen = 1;
        size_t   m_size = 0;
    };

    // One tracked LOD chunk in OnFrame's per-frame snapshot.
    struct LodChunkSnap {
        uint64_t key       = 0;
        uint64_t age       = 0;      // frames since the engine last drew it; UINT64_MAX = never drawn
        uint64_t hideFrame = 0;      // frame Tick first read the engine hiding it (0 = unknown)
        bool     hidden    = false;  // the engine's LOD state hides it (withHidden only)
    };

    // OnFrame's per-frame LOD chunk snapshot under one lock: one entry per
    // tracked chunk. `*order` names the entry order; while it stays the same
    // from one call to the next, every chunk keeps its index, so OnFrame can
    // reuse its key -> index map and each instance's cached index.
    // `withHidden` fills `hidden`; `counters` (optional) as above. `fast`
    // ([Performance] FastLodSnapshots) walks the cached chunk list, whose
    // order only changes when a chunk is added or erased; off, every key is
    // looked up and the order token changes on every call. Returns the
    // cumulative fire count.
    uint64_t SnapshotLodChunks(uint64_t currentFrame, std::vector<LodChunkSnap>& out,
                               uint64_t* order, bool withHidden,
                               LodChunkResidencyCounters* counters, bool fast);

    // [Culling] LodEngineResidency / FullDetailFollowsCell: full-detail
    // (non-LOD, non-skinned) drawables whose cell left the world (detached
    // into the cell buffer) or was app-culled, as flips since the last call:
    // hidden = true with the frame Tick read it, hidden = false when shown
    // again or erased. `reset`: drop every hidden key first (map cleared,
    // setting switched off). `counters` (optional): anchored drawables in
    // attached / detached cells, and anchor flips since the last call.
    struct CellFlipOut { uint64_t key; bool hidden; uint64_t frame; };
    struct CellResidencyCounters {
        uint64_t attached = 0, detached = 0, unknown = 0, flips = 0;
        bool     worldRootKnown = false;
    };
    void TakeCellFlips(std::vector<CellFlipOut>& out, bool* reset,
                       CellResidencyCounters* counters);

    // Fill `out` with the hashes of skinned drawables whose live NiAVObject
    // currently carries the app-culled/hidden flag (engine hid them, e.g.
    // hair suppressed by an equipped hat). O(#skinned drawables). Called
    // once per Remix frame by OnFrame; the flag itself is refreshed on the
    // game thread each Tick.
    void SnapshotSkinnedCulled(std::unordered_set<uint64_t>& out);

    // Cumulative game-thread perf counters; consumers diff across reporting
    // windows. fires/fireNs cover the GetRenderPasses detour body (our
    // overhead only, not the engine's original). ticks/tickNs cover
    // Tick() -- one tick per hkPresent, so `ticks` doubles as a game-frame
    // counter for normalization.
    struct PerfCounters {
        uint64_t fires  = 0;
        uint64_t fireNs = 0;
        uint64_t ticks  = 0;
        uint64_t tickNs = 0;
    };
    PerfCounters GetPerfCounters();
}
