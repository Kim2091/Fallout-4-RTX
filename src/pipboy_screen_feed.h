#pragma once

#include <d3d11.h>

// ---------------------------------------------------------------------------
// Pip-Boy wrist screen feed on the GPU ([ViewModel] PipboyScreenFeed).
//
// Each frame the Pip-Boy Scaleform layer is copied, tinted with [ViewModel]
// PipboyScreenTintR/G/B and made opaque by a fullscreen pass on the game's
// D3D11 device, and the result is copied into the next texture of a small
// ring of plugin-owned shader-only DEFAULT textures. The Screen:0 material
// names one Remix texture under a fixed hash; after each pass that texture is
// re-pointed at the ring texture just written with
// remixapi_ReplaceD3D11TextureEx. The runtime keeps the hash and its texture
// table slot, so the material, mesh and BLAS stay as they are, and nothing is
// read back to the CPU.
//
// A ring is needed because the runtime shares an imported DEFAULT texture
// copy-on-write: writing the texture the hash currently names would make the
// runtime copy it first and keep showing the old pixels. Writing a texture
// the hash has already moved off costs nothing.
// ---------------------------------------------------------------------------
namespace PipboyScreenFeed {

// The loaded runtime can take the updates (native D3D11 host with
// remixapi_ReplaceD3D11TextureEx), the pass pipeline built, and no replace
// was refused this session.
bool Available();

// Render thread, before RemixRenderer::OnFrame (the Remix API thread on the
// native D3D11 host). Runs the pass from `source` (the Pip-Boy layer or its
// final target, R8G8B8A8) into the next ring texture and re-points the
// screen texture at it. Publishes the screen texture to SemanticCapture
// when it is not published yet or the ring was rebuilt. Returns false when
// nothing was written this frame.
bool Update(ID3D11Device* device, ID3D11DeviceContext* ctx, ID3D11Texture2D* source);

// Once per Present: the periodic [PipFeed] counters line.
void OnPresent();

// Once per frame (Remix ready): sends [ViewModel] GlowFollowsExposure and
// GlowReferenceExposure to the runtime
// (rtx.hostCalibration.exposureRelativeViewModelEmissive and
// viewModelEmissiveReferenceExposure) when they changed. Off from the start
// sends nothing, so rtx.conf stays in charge.
void PushGlowExposureOncePerFrame();

}  // namespace PipboyScreenFeed
