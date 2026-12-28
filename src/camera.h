#pragma once

struct CameraState {
    float position[3];        // Remix coords (Beth y/x swapped)
    float forward[3];
    float up[3];
    float right[3];
    float fovY;               // degrees
    float aspectRatio;
    float nearPlane;
    float farPlane;
    // Vertical 1st-person FOV, degrees: the engine's 1st-person FOV with its
    // iron sights and animated offsets, horizontal on a 16:9 basis. Feeds
    // the VIEW_MODEL camera. Falls back to fovY when the read is
    // unreadable or insane.
    float fov1stY;
    // Player world position in raw Bethesda coords (NOT swapped). Used by
    // the worldspace LOD chunk spatial filter so we can compare against
    // chunk world positions (which are in Beth coords) without re-swapping.
    float playerWorldPos[3];
    // Raw Beth-space cameraNode world transform (NO axis swap): the engine's
    // NiTransform rotation rows (row-vector basis) and translation as-is.
    // Consumed by the viewmodel synthetic->world mapping, which solves
    // S = camBone^-1 * cameraNode and needs the true NiTransform rather
    // than the P-swapped direction vectors above.
    float rawRot[3][3];
    float rawPos[3];
    bool valid;
};

namespace Camera {
    // The camera Remix renders with. While [Camera] LatchWithBones is on and
    // Latch() ran this frame, returns that latched sample (taken in Tick right
    // next to the bone and rigid-attachment reads) so the camera and the
    // animated geometry come from the same instant; otherwise reads live.
    CameraState Get();

    // Always a fresh read of the engine's cameraNode.
    CameraState GetLive();

    // Tick, immediately after the bone + rigid-attachment reads: sample the
    // camera now and serve it from Get() for the rest of this frame.
    void Latch();

    // [Skinning] BoneSource=1: sample the camera at the first render pass
    // the engine builds for a frame (GetRenderPasses detour, any thread).
    // `frame` is the frame index current at that moment; Get() serves this
    // sample at the Present that follows (index frame or frame + 1), ahead
    // of the Tick latch.
    void LatchRender(uint64_t frame);

    // Tick end ([AnimSync] probe): how far the live camera has moved since
    // Latch() this frame (translation, game units; rotation, max abs matrix
    // delta). False when no latch this frame.
    bool LatchDrift(float& outPosDelta, float& outRotDelta);
}
