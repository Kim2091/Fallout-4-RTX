#pragma once

#include <d3d11.h>

// ---------------------------------------------------------------------------
// Workshop highlight ([Overlay] WorkshopHighlight, 2026-12-13).
//
// In workshop mode the game marks the object you aim at or carry in two steps
// (static analysis, Fallout4.exe 1.11.240):
//   1. 0x37A0E0 draws the object alone into engine render target 0x0F, which
//      it clears to transparent black first: colour = the surface normal
//      (0.5 + 0.5 n), alpha = coverage. It is a helper, never shown.
//   2. ImageSpaceEffectVatsTarget (effect 0x0C, pixel shader ISVatsTarget)
//      reads it as texture 1 and the game's picture as texture 0, and adds the
//      outline / glow in the state's colour (green, yellow, red when the object
//      cannot be placed; set by 0x21DB8E0).
// The clear made the overlay take target 0x0F for a menu target (a full-window
// R8G8B8A8 target cleared to transparent black is what every Scaleform target
// looks like), so the helper itself was shown: the object in solid rainbow
// colours. Step 2 only reached the game's own picture, which Remix replaces.
//
// Fix, while the WorkshopMenu is open: target 0x0F is not a UI layer, its draws
// are still forwarded, and when the game issues step 2 the same draw runs once
// more with a black picture as texture 0 into a plugin target. What comes out
// is the game's own highlight alone, with its colour and animation. It joins
// the frame's UI layers below the HUD.
//
// No game code address is used. The target is found through the render-target
// table (GameAddr feature FaceGen) and the pass by the texture it reads. If
// that pass does not show up for kMaxMisses frames with the helper drawn, the
// feature turns itself off until the workshop is opened again and the picture
// is as without it. Outside the workshop (V.A.T.S. uses the same two steps)
// nothing changes.
//
// All calls: render thread.
// ---------------------------------------------------------------------------
namespace WorkshopHighlight {

// Once per Present: opens or closes the feature for the next frame.
void OnPresent();

// `tex` is the game's highlight helper target and the feature is on: present_hook
// keeps it out of the UI layers and of the UI target detection.
bool IsMask(ID3D11Texture2D* tex);

// Every engine render-target bind.
void NotifyRenderTargets(UINT numViews, ID3D11RenderTargetView* const* rtvs);

// The helper target is bound: its draws must reach the GPU.
bool MaskBound();

// The draw hooks, before the game's draw is forwarded or suppressed. When it is
// the highlight pass, draws the highlight into the plugin's layer.
void OnDraw(ID3D11DeviceContext* ctx, bool indexed, UINT count, UINT start, INT baseVertex);

}  // namespace WorkshopHighlight
