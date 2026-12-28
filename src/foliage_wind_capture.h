#pragma once

#include <cstdint>

// ---------------------------------------------------------------------------
// Foliage wind: the inputs of the game's tree wind
// (the research notes, section 2).
//
// Opaque geometry is drawn by the deferred prepass, BSDFPrePassShader, not
// by BSLightingShader: the prepass's SetupGeometry (vtable slot 7) writes
// the wind slots of the vertex shader's per-geometry buffer (16 Wind, 17
// WindParams, 7 TreeParams). BSLightingShader's SetupGeometry only runs for
// forward-lit draws, which is why a detour there never saw a tree
// (2026-12-04, Fallout4.exe 1.11.240). The prepass also draws only a few
// trees per frame itself (most reach the screen another way), and its
// buffer is unmapped when it returns, so reading the slots after the call
// gives nothing usable.
//
// So nothing is hooked: the same values are computed from where that
// function reads them. Wind and WindParams come from engine globals (wind
// angle, the game timer, the amplitude and speed settings); TreeParams from
// the shader property's fade node and its BSLeafAnimNode (height scale,
// leaf amplitude faded by distance, leaf frequency). The addresses are
// decoded at run time from the instructions of the prepass's tree block,
// found through the class's RTTI name, so a game update that keeps the code
// shape needs no new addresses; one that changes it logs a warning and the
// wind stays off. No game address is hard-coded here (the 1.11.240 values in
// the .cpp are notes), so the address table (game_addresses.h) has no entry
// for it: on 1.10.163 the same decode either finds the tree block or logs
// "[WindAnim] wind off" once.
// ---------------------------------------------------------------------------
namespace FoliageWindCapture {

// Decodes the addresses once. Later calls return the first call's result.
// Logs one line with what it found.
bool Install();
bool Installed();

// The tree wind as the game would upload it now: Wind = (angle in radians,
// 0, previous time, current time), WindParams = (amplitude min, max, speed,
// 0). `seq` counts timer changes (frames the wind moved). False before
// Install() succeeded.
bool GetTreeWind(float wind[4], float windParams[4], uint64_t* seq);

// The per-model part of a tree's TreeParams, read once per shape on the game
// thread while the engine draws it (the resolver): out = (height scale as
// the game uploads it, i.e. 2 x the fade node's world bound radius or FLT_MAX
// without one; the leaf node's own amplitude (+0x1C4), before the gust and
// the distance fade; leaf frequency). hasLeaf is
// false without a BSLeafAnimNode (the game's defaults: no flutter, frequency
// 1). False when the geometry has no shader property or a read faults. The
// distance fade of the leaf amplitude is applied per frame from the camera
// distance (GetLeafFadeRange, FoliageWind::LeafAmplitudeAt), so nothing
// reads a game object from the Remix thread.
bool GetTreeStatic(const void* geometry, float out[3], bool* hasLeaf);

// The game's leaf gust global as it is now (it multiplies every tree's leaf
// amplitude; the leaf manager rewrites it each frame from the game timer)
// and the game timer (seconds). For the log: the plugin computes the gust
// from its own clock (FoliageWind::LeafGustScale), since the game's timer
// stalls under Remix.
bool GetLeafGustLive(float* gust, float* timer);

// The game's leaf-flutter fade range (camera distance, game units).
bool GetLeafFadeRange(float* start, float* end);

// How fast the wind time (Wind.w) runs, in radians per second: the shader's
// 1/period x 2 pi (the plugin's wind clock feeds it real seconds, held while
// paused). 0 when not installed; 2 pi / 600 when the constants are unreadable.
float GetTimeRate();

// Tree wind calls, TreeParams calls, TreeParams calls with a leaf anim node.
void GetCounters(uint64_t* windReads, uint64_t* treeReads, uint64_t* leafNodes);

}  // namespace FoliageWindCapture
