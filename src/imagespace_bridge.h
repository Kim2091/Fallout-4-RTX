#pragma once

#include <cstdint>

// [Effects] ImageSpaceValues: the game's blended ImageSpace state handed to
// the Remix runtime as game values. The slow base (the weather's and
// location's saturation, brightness, contrast and tint) goes to the runtime's
// color grade as __grade.*; what ImageSpace modifiers add on top (an
// explosion's flash, blur and radial blur, a hit's tint) goes to the
// fo4_imagespace RemixFx effect as __fo4.imod.*
// (rtx-remix/remix-shaders/fo4_imagespace.remixfx.slang).
namespace ImageSpaceBridge {
    // Once per frame, from the Present path. Reads the state and queues the
    // values that changed (RemixRenderer::QueueGameValue).
    void PushOncePerFrame();

    // The sunlight scale of the weather's or location's ImageSpace, without what modifiers add; 0 while not known.
    float SunlightScale();

    // Address of the game's ImageSpaceManager (GameAddr feature ImageSpace), 0 while that is off.
    uintptr_t Manager();
}
