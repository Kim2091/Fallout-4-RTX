#pragma once

// [Effects] LoadingFade: the fade to and from black around loading screens
// (load doors, fast travel, loading a save) on the path-traced picture.
//
// How the game fades (Fallout4.exe 1.11.240, 2026-12-15): the FaderMenu opens
// a moment before the LoadingMenu and stays open after it until the picture
// is back. Every fade the menu starts from the game's request turns its
// "shader fade" on (FaderMenu +0x120); then, each frame, it reads the fade
// amount from its movie ("root1.Menu_mc.FadeValue") and publishes colour and
// amount as a FaderMenuDisplayState value event (BSTGlobalEvent::EventSource
// <FaderMenuDisplayState>: { float r, g, b, amount; bool valid }; black unless
// the request asked for white). The game applies it to its own raster picture,
// which raster suppression hides under the Remix output, so the fade was lost.
//
// This module listens to that event (no fixed address: the event source is
// found by its MSVC RTTI type name at run time, so it works on any game
// version that has it) and hands the value to ImageSpaceBridge, which lays it
// over the fo4_imagespace effect's fade. Where the event source cannot be
// found, or with LoadingFade=2, the plugin runs its own fade instead
// (src/loading_fade_math.h). Log: [LoadFade].
namespace LoadingFade {

// Registers the event sink. Idempotent; returns true once registered. Safe to
// call before the game created the event source (returns false; Step retries).
bool TryInstall();

// Render thread, once per frame (ImageSpaceBridge::PushOncePerFrame), also
// during loading screens. Fills `out` with the screen fade to lay over the
// picture now: r, g, b (linear, 0..1) and amount (0 = none).
void Step(float out[4]);

}  // namespace LoadingFade
