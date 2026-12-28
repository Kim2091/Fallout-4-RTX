#pragma once

// ---------------------------------------------------------------------------
// Projected decals ([Decals]; docs/projected-decals.md): blood, bullet holes and scorch marks from play, and the placed
// puddles, moss, rust, stains and leaves. The game projects them in a pass of its own raster picture, so none of them is a
// shape that the plugin sees.
//
// The plugin reads the game's list of living decals (it does not need the pass, and it does not depend on the view), cuts the
// surfaces it sent to Remix with each decal's box (decal_cut.h, on a mesh worker) and sends the piece as a thin decal.
//
// Everything here is read from the running game. The surfaces are the plugin's own copies, so a cut never touches game memory.
// ---------------------------------------------------------------------------

#include <cstdint>
#include <vector>

struct ExtractedMesh;
struct ID3D11Device;

namespace ProjectedDecals {

    // Game thread, once per frame after SemanticCapture::Tick. loading: a load screen is up, so nothing of the game is read.
    void Tick(ID3D11Device* device, bool loading);

    // RemixRenderer::QueueDrawable and ReleaseDrawable: what is there to be cut. Any thread.
    void NoteSurface(uint64_t hash, const ExtractedMesh& mesh);
    void NoteReleased(uint64_t hash);

    // Remix thread: a surface left its place (a door, a thing that was pushed). It carries no decals from then on.
    void NoteMoved(uint64_t hash);

    // Submits that the Remix thread could not do; the hashes of others are ignored. Game thread.
    void NoteFailedSubmits(const std::vector<uint64_t>& hashes);

    // The world is replaced (load, new game). Any thread; the game thread lets go of the decals on its next Tick.
    void Reset();

}  // namespace ProjectedDecals
