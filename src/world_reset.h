#pragma once

// The reset wave for a world swap (save load, new game, load door, fast
// travel): drop every tracked drawable and captured merge draw and release
// their Remix handles, so nothing trusts engine pointers across the swap.
namespace WorldReset {
    // gateResolves: also raise the load-screen resolve gate, so no resolve
    // races the engine's teardown/rebuild. Only when something will lift it
    // again (PostLoadGame, LoadingMenu close); the gate's failsafe covers
    // the rest.
    void Run(bool gateResolves);

    // Lift the resolve gate.
    void EndLoad();
}
