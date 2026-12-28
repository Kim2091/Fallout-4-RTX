#pragma once

#include <d3d11.h>

#include <cstdint>

// ---------------------------------------------------------------------------
// Menu screen projector ([Overlay] MenuScreenProjector).
//
// An Interface3D renderer in mode 1 draws its menu into the pooled 876x700
// menu target, and the game puts that target on screen through a screen
// mesh: each frame the renderer tags the shapes of its screen geometry
// (Interface3D_Renderer_TagScreenShape, Fallout4.exe 1.11.191 RVA 0x0A3B9C0),
// and those shapes sample the target through their UVs. The same shapes and
// the same camera are what the game ray-casts the mouse cursor onto
// (Pick_ScreenUV), so drawing them is where the menu belongs.
//
// The tag hook records every tagged shape with its renderer, its world
// transform, its geometry (cached per shape, parsed again when the shape's
// renderer data changes) and the camera the game views it with:
//   - under the renderer's main geometry (+0x80): the renderer's own camera
//     (+0x1B8 when +0x58 is set, else +0x1B0), the Power Armor Pip-Boy;
//   - in the first-person scene graph: the first-person render camera;
//   - anywhere else (a terminal in the world): the main render camera.
//
// At Present, Draw projects the shapes of mode-1 renderers with their
// camera's frustum and viewport exactly as NiCamera::WindowPointToRay
// inverts it, at the output resolution, textured with the menu target, into
// a window-sized UI layer. Coverage is opaque where a triangle is drawn,
// except for a shape whose alpha property blends: there alpha = max(rgb).
// Skinned shapes are not drawn (their world transform does not place their
// vertices).
//
// Self-check: while the cursor menu is open, every 60 frames the cursor is
// cast through the same shapes and cameras the way Pick_ScreenUV does, and
// the UV is compared with the one the game's own pick left
// ("[MenuProj] pick game=(u,v) ours=(u,v) d=<menu-target pixels>").
// ---------------------------------------------------------------------------
namespace MenuScreenProjector {

// Hook the tag function. Installed always; game 1.10.163, 1.10.984, 1.11.191 and 1.11.240 only
// (the renderer fields are known for those, Layout::Interface3DRenderer::ScreenFieldsKnown).
// Safe to call once at load.
void Install();

// Once per Present, before Draw: the tags of the frame being presented
// become the ones Draw uses.
void OnPresent();

// Present, render thread: draws the presented frame's screen shapes, textured
// with `source` (the menu target), into a window-sized layer of outW x outH
// and adds it to the frame's UI layers. True when at least one triangle
// landed on screen; only then does the menu target's own layer leave the
// panel composite. False when [Overlay] MenuScreenProjector is off, the
// projector is not installed, or nothing was on screen.
bool Draw(ID3D11Device* device, ID3D11DeviceContext* ctx, ID3D11Texture2D* source,
          uint32_t outW, uint32_t outH);

}  // namespace MenuScreenProjector
