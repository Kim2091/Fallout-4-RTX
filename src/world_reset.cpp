#include "world_reset.h"

#include "draw_capture.h"
#include "present_hook.h"
#include "semantic_capture.h"

void WorldReset::Run(bool gateResolves) {
    // Gate resolves BEFORE the wipe so no resolve loop races the engine's
    // teardown/rebuild of the destination world (mid-load parse AVs).
    if (gateResolves) SemanticCapture::SetLoadingScreenActive(true);
    PresentHook::ResetExtractionState();
    // Drop every tracked drawable + release Remix handles. DrawableState
    // holds raw engine pointers only (no refs) -- the wipe exists so no
    // resolve or capture trusts pointers across the world swap. Submission
    // resumes naturally as hooks fire for the new world.
    SemanticCapture::ClearDrawableMap();
    // Captured merge-shape draws index into the engine's shared geometry
    // pools, which the destination world repacks: a capture served across a
    // reload slices the wrong pool region (run-3's progressive corruption
    // per save reload). Drop every watch.
    DrawCapture::ResetAll();
    // The release wave above parked a pile of Remix handles; OnFrame's
    // 30-frame drain cadence reclaims them within half a second.
}

void WorldReset::EndLoad() {
    SemanticCapture::SetLoadingScreenActive(false);
}
