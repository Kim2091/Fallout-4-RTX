#pragma once

#include <cstdint>

struct ID3D11Device;
namespace SemanticCapture { struct DrawableState; }

namespace Resolvers {

    // In-flight resolver trace. Updated at each gate inside TryResolveStatic
    // (and inside RemixRenderer::SubmitDrawable via Trace::SetStep) so an
    // SEH handler in the caller can identify the failing drawable + step
    // when an access violation is caught. Safe to read from any thread
    // (atomic loads under the hood); the values are only meaningful while
    // a resolver call is in flight or just after it crashed.
    namespace Trace {
        // Resolver-level + inside-SubmitDrawable steps. Defined here (not in
        // the .cpp) so remix_renderer.cpp and semantic_capture.cpp can name
        // the inside-SubmitDrawable / gate constants when calling SetStep.
        enum Step : int {
            kIdle              = 0,
            kEntered           = 1,
            kCastOK            = 2,
            kSkinSkipped       = 3,
            kParseStart        = 4,
            kParseOK           = 5,
            kExtentRejected    = 6,
            kBuildMeshOK       = 7,
            kMaterialFetched   = 8,
            kLandscapeSkipped  = 9,
            kTexturesExtracted = 10,
            kSubmitStart       = 11,
            kSubmitOK          = 12,
            kSubmitFailed      = 13,

            // Inside-SubmitDrawable sub-steps. SubmitDrawable writes these
            // via SetStep so the resolver-level SEH catch can pinpoint
            // WHICH api->CreateX call threw.
            kSubmit_BeforeTextureCreate  = 14,
            kSubmit_AfterTextureCreate   = 15,
            kSubmit_BeforeMaterialCreate = 16,
            kSubmit_AfterMaterialCreate  = 17,
            kSubmit_BeforeMeshCreate     = 18,
            kSubmit_AfterMeshCreate      = 19,
            kSubmit_GateInputEmpty       = 20,  // skipped due to empty pixels/vertices
            kSubmit_GateVram             = 21,  // skipped due to VRAM gate (set in semantic_capture)
            kSubmit_GateBudget           = 22,  // skipped due to per-Tick budget

            kLODSkipped                  = 23,  // dropped: NiAVObject::kFlagIsMeshLOD set
            kTopFadeNodeSkipped          = 24,  // dropped: parent1 is kFlagTopFadeNode (LOD-fade group)
            kWorldLODChunkSkipped        = 25,  // dropped: parent chain identifies WRLD LOD chunk

            // Deferred on ASYNC work in flight (texture decode, slice
            // readback, draw capture): completion is expected, so Tick's
            // retry bookkeeping polls fast (2 frames) instead of climbing
            // the exponential backoff. Every pending source has its own
            // bound (readback/decode TTLs, t7 deferral cap, capture
            // deadline, rearm budget) that re-classes a stuck wait into a
            // normal gate, resuming the backoff.
            kPendingDefer                = 26,

            // Dropped: the shape hangs in an Interface3D renderer's own scene
            // graph (HUD glass/shadow quad, menu background), not the world.
            // [Overlay] KeepInterface3DOutOfWorld.
            kInterfaceSkipped            = 27,
        };

        int LastStep();
        uint64_t LastHash();
        const char* StepName(int s);

        // Setter so SubmitDrawable (and Tick gates) can update the trace
        // without needing a back-channel into the resolver TU.
        void SetStep(int s);
    }

    // Drop the async buffer-slice readback cache (staging copies + cached
    // bytes keyed by buffer identity). MUST run on world swap
    // (PreLoadGame/NewGame, via SemanticCapture::ClearDrawableMap): the
    // destination world recycles buffer addresses, and a recycled identity
    // with matching offset+size would serve stale-world bytes.
    void ResetSliceCache();

    // Async merge-chunk bakes (2026-07-21, mesh worker pool). Sweep drops
    // finished-but-unconsumed builds (drawable evicted mid-build); called
    // from the Tick sweep cadence. Reset bumps the bake generation and MUST
    // run on world swap alongside ResetSliceCache -- PassKeys are pointer-
    // derived, so a stale-world build could rendezvous with a new-world key.
    void SweepAsyncBakes(uint64_t currentFrame);
    void ResetAsyncBakes();

    // [Grass] ExpandInstances: identity of an engine-grass shape's placement
    // streams (entry pointers + instance counts; 1 = no streams, 0 =
    // unreadable). Tick compares it with DrawableState::grassSig to update
    // a grass drawable when cells add or drop their grass. Game thread.
    uint64_t GrassSignatureOf(const void* tri);

    // [Grass] ExpandInstances: issues (or polls) the readbacks of every
    // placement stream of an engine-grass shape; true once all are in, so a
    // rebuild's re-resolve right after the release completes in the same
    // tick (no frames without that grass). Game thread.
    bool GrassPlacementsReady(void* tri);

    // [Grass] TrimCellSize: true when a grass list kept in cells would keep
    // other cells from the player's current position (or the cell size
    // setting changed). False for a list not kept in cells. Game thread.
    bool GrassCellsChanged(const SemanticCapture::DrawableState& state);

    // [Grass] ExpandInstances: reads the shape's placements again, picks the
    // list from the player's current position and hands it to the submitted
    // drawable in place (RemixRenderer::QueueDrawablePlacements), so the
    // mesh and its runtime instance stay. kPending: readbacks in flight, the
    // old list stays. kRebuild: nothing to keep or unreadable; the caller
    // releases and re-resolves instead. Game thread.
    enum class GrassUpdate { kUpdated, kPending, kRebuild };
    struct GrassUpdateInfo {
        uint32_t kept = 0, outOfRange = 0, capped = 0;
        uint32_t cells = 0, cellsAdded = 0, cellsDropped = 0;
    };
    GrassUpdate UpdateGrassPlacements(SemanticCapture::DrawableState& state,
                                      GrassUpdateInfo* info);

    // [Terrain] BlendLayers: sum of the resident widths of a landscape
    // material's layer textures (diffuse, normal, _s of every layer). Grows
    // when the engine streams a sharper mip set in; 0 when unreadable.
    // SEH-guarded (the material may be freed). Game thread.
    uint32_t TerrainLayerResidency(void* material);

    namespace Lighting {

    // Try to resolve a captured-but-not-yet-submitted DrawableState into a
    // Remix mesh submission for static lit (non-skinned) drawables.
    //
    // - state: the DrawableState produced by the hot-path detour. The
    //          resolver mutates state.submittedToRemix / meshHash /
    //          materialHash / textureHashes on success.
    // - hash:  the PassKey for this drawable (== state.meshHash on submit)
    // - device: D3D11 device used for texture readback
    //
    // Returns true on submission success. False on cast failure, parse
    // failure, missing diffuse, or any other condition that should retry
    // next frame (or never; the caller's TTL handles permanent failures).
    bool TryResolveStatic(SemanticCapture::DrawableState& state,
                          uint64_t hash,
                          ID3D11Device* device);

    }  // namespace Lighting
}  // namespace Resolvers
