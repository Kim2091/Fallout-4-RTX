#pragma once

// ---------------------------------------------------------------------------
// Keeps the game's idle camera away while a Remix timing test runs.
//
// A timing test holds the game's input for minutes. After about two of them
// the game starts its idle camera ("auto vanity": the view jumps 300 units
// away and circles the player), and every later step of the test measures
// another view.
//
// The runtime sets the game value "__remix.timing_test.running" to "1" while
// a test runs. During that time the byte in PlayerCamera that allows the idle
// camera is held at 0, and it gets the game's value back when the test ends.
// Nothing is written to disk and no setting changes: the game's
// bDisableAutoVanityMode:Camera only reaches this byte when the camera
// changes its state or a save loads, so writing the setting would not help a
// player who is already standing still.
//
// Game versions 1.11.240 and 1.10.163, where the code that reads the byte was
// checked (src/layout/player_camera.h). On any other version nothing is
// written; the test itself still reports a camera that moved.
// ---------------------------------------------------------------------------
namespace IdleCameraHold {

// Once per Present.
void OnPresent();

}  // namespace IdleCameraHold
