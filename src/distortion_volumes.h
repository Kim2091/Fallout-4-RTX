#pragma once

#include <cstdint>

struct remixapi_Interface;

// [Effects] Distortion: the game's refraction shells (lighting-shader shapes
// with the Refraction flag: every explosion's heat-haze sphere, some weapons
// and creatures) as Remix distortion volumes (remixapi_SetDistortionVolumes,
// Remix API 1.9), which RemixFx effects bend the view with. The shapes
// themselves stay out of the path-traced scene ([Effects] SkipRefraction).
namespace DistortionVolumes {
    // Render hook, every pass the engine draws a lighting shape: records a
    // refraction shell's world bound and refraction power for this frame.
    void Note(void* shaderProperty, void* geometry, uint64_t frame);

    // Remix thread, after SetupCamera: hands the shells drawn in the last
    // frames to the runtime, relative to the camera (Remix space, FO4 units,
    // times the output scale).
    void Push(remixapi_Interface* api, const float camPosition[3], float outputScale, uint64_t frame);
}
