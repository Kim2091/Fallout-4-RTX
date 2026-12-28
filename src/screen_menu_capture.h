#pragma once

#include <d3d11.h>

// ---------------------------------------------------------------------------
// Screen-space menu capture ([Overlay] ScreenSpaceMenuCapture).
//
// The UI draws every menu that no Interface3D renderer owns (menu flag
// 0x8000 clear) in its screen-space menu pass (Fallout4.exe 1.11.191 RVA
// 0x1A81BB0), late in the frame, into whatever render target slot 0 holds;
// the pass binds a target itself only when slot 0 is empty. After the
// Interface3D renderers run, slot 0 holds the swapchain backbuffer. The
// mouse cursor (CursorMenu) is one of these menus whenever no gamepad is in
// use: only with a gamepad does the Pip-Boy assign the cursor to its own
// renderer. So with mouse and keyboard the cursor lands in the backbuffer,
// which raster suppression drops and the Remix output covers.
//
// While the pass runs with the backbuffer (or nothing) in slot 0, the
// backbuffer binds are redirected to a plugin-owned, backbuffer-sized RGBA8
// target, cleared to transparent on its first bind in a frame. Draws made
// while the redirect is in place are forwarded by raster suppression. After
// the pass the engine's binding is restored, and on frames where something
// was drawn the target joins the frame's UI layers as the topmost layer,
// full screen, over the HUD and every panel. When slot 0 holds another
// target (the UI render target, or the backbuffer when it IS the UI render
// target, as in the main menu) the pass runs untouched.
// ---------------------------------------------------------------------------
namespace ScreenMenuCapture {

// Hook the screen-space menu pass (installed regardless of the config key so
// it can be toggled live). Safe to call once at plugin load.
void Install();

// Render thread: true while the hooked pass runs with the redirect armed
// (the OMSetRenderTargets hook then calls Substitute).
bool ScopeActive();

// Render thread: true once a backbuffer bind was redirected in the running
// pass. Raster suppression forwards draws while this holds.
bool RedirectActive();

// Called by the OMSetRenderTargets hook while ScopeActive(): returns the
// view array to bind, with every view of `backbuffer` replaced by the
// capture target. `scratch` must hold at least numViews entries.
ID3D11RenderTargetView* const* Substitute(ID3D11DeviceContext* ctx, UINT numViews,
                                          ID3D11RenderTargetView* const* rtvs,
                                          ID3D11DepthStencilView* dsv,
                                          ID3D11Texture2D* backbuffer,
                                          ID3D11RenderTargetView** scratch);

// Whether the player sees the Remix picture with the interface over it, so that other mods' menus have to go in there.
bool WantedForGuests();

// Whether slot 0 holds the back buffer, and that is not where the game keeps its interface now (main menu).
bool OnFinishedPicture(ID3D11DeviceContext* ctx);

// Around one draw of another mod's own menu (guest_menus.h): it goes into the capture target. BeginGuest is false, and
// EndGuest not needed, when that is not possible.
bool BeginGuest(ID3D11DeviceContext* ctx);
void EndGuest(ID3D11DeviceContext* ctx);

// Called by raster suppression for each game draw while RedirectActive().
void NoteDraw();

// Once per Present: frame counter, start/stop lines and the periodic log.
void OnPresent();

}  // namespace ScreenMenuCapture
