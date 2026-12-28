#pragma once

#include <d3d11.h>

// ---------------------------------------------------------------------------
// Interface3D main-screen capture (2026-09-28, missing Power Armor HUD).
//
// FO4's Interface3D renderers draw a Scaleform menu into the interface RT
// (target 0x3F, the RT the HUD overlay captures), run the HUDGlass effect on
// it, and then draw screen-attached geometry textured with it straight into
// the swapchain backbuffer (Interface3D::Renderer main-screen render,
// Fallout4.exe 1.11.191 RVA 0x0A3D100, called per enabled renderer from the
// render-all pass at RVA 0x0A3C890 with target 0 = backbuffer).
//
// The renderers run one after another and share target 0x3F: PowerArmorRenderer
// (PowerArmorHUDMenu, the helmet HUD) draws first, then HUDScreenModel draws
// the normal HUD over the same target. So by Present 0x3F holds only the normal
// HUD, and the Power Armor HUD exists only in the backbuffer, which the Remix
// output replaces. That is why the PA HUD was missing (live-verified in PA:
// both renderers hit HUDGlass 0x3E -> 0x3F each frame, the dumped 0x3F held
// only the crosshair).
//
// Fix: while a captured renderer's main-screen render runs, its backbuffer
// binds are redirected to a plugin-owned RGBA8 target of the same size,
// cleared to transparent when the pass first binds it. After it returns, the
// engine's real binding is restored and a small full-screen pass blends the
// result, premultiplied, over the frame's capture layer, which joins the UI
// layers, so the HUD overlay composites it under the normal HUD. The
// engine never writes meaningful alpha into the backbuffer, so coverage of a
// backbuffer pass is rebuilt from color. The capture keeps the renderer's
// own geometry, curvature and sway.
//
// Renderers of the world frame's pre pass draw into an engine render target
// instead (target id 1, the main scene target, which the Remix output also
// replaces): the lockpicking lock and pick (mode 0). Their binds of that
// target are redirected the same way. Such a pass draws solid 3D objects
// against a depth buffer it clears first, so its coverage
// comes from that depth buffer: a pixel the pass drew is opaque, every other
// pixel is left alone. Without a readable depth buffer the pass falls back to
// coverage from color. Screen models drawn into an engine target are menu
// backgrounds (the loading-screen model) and are not captured, and neither
// are mode-1 renderers (a pooled menu target on its screen geometry, such as
// the Power Armor Pip-Boy): MenuScreenProjector draws their screens.
//
// Screen models (the HUD glass quads, renderer mode 2/3) show the interface
// target, which the overlay already composites, and draw into it one after
// another. Only a screen-model pass that a later one overwrote is composited;
// the frame's last one is the interface target's own content.
// ---------------------------------------------------------------------------
namespace Interface3DCapture {

// Hook the main-screen render (installed regardless of the config keys so
// they can be toggled live). Safe to call once at plugin load.
void Install();

// Render thread: true while a captured renderer's main-screen pass runs.
bool RedirectActive();

// Called by the OMSetRenderTargets hook while RedirectActive(): returns the
// view array to bind, with every view of the running scope's target
// (`backbuffer`, or the engine render target the pass was given) replaced by
// the capture target. `scratch` must hold at least numViews entries.
ID3D11RenderTargetView* const* Substitute(ID3D11DeviceContext* ctx, UINT numViews,
                                          ID3D11RenderTargetView* const* rtvs,
                                          ID3D11DepthStencilView* dsv,
                                          ID3D11Texture2D* backbuffer,
                                          ID3D11RenderTargetView** scratch);

// Once per Present (frame counter for the per-frame clear, periodic log).
void OnPresent();

// ---------------------------------------------------------------------------
// Interface 3D kept out of the world ([Overlay] KeepInterface3DOutOfWorld,
// 2026-12-10). The geometry an Interface3D renderer draws with its own camera
// (the HUD glass and shadow quads HUDGlassFlat / HUDShadowFlat of the
// FlatScreenModel, menu backgrounds such as MenuBGBack / OverlayFlat, the
// loading-screen model, the lockpicking lock, the Power Armor Pip-Boy
// dashboard) goes through the same shader-property GetRenderPasses calls as
// the world, so the capture used to turn it into world meshes. They sit in
// their own scene graph (a parentless root, not under the SceneGraph /
// ShadowSceneNode), at UI coordinates near the world origin (the HUD quad at
// (0, 350, 0)), so they floated, reflected and cast shadows wherever a cell
// sits near the origin (the kimscene test cell).
//
// Two checks, no names matched:
// - InterfacePassActive(): true on the thread running an Interface3D
//   renderer's main-screen render (every renderer with main geometry, any
//   mode). Draws registered inside it are the renderer's own.
// - IsInterfaceGeometry(): the shape's scene-graph root is the main geometry
//   of a renderer whose main-screen render ran within the last kRootFreshFrames
//   frames (recorded only when that node has no parent). Catches registrations
//   made on another thread or outside the call.
// The world Pip-Boy on the wrist and terminal screens are world geometry
// (their chain ends at the SceneGraph), so neither check matches them; their
// menus reach them through the screen feeds and MenuScreenProjector.
// ---------------------------------------------------------------------------

// Thread: inside an Interface3D main-screen render and the setting is on.
bool InterfacePassActive();

// `geometry` (NiAVObject*) hangs under a live Interface3D renderer's own root
// and the setting is on. Walks the parent chain under SEH; cheap when no
// renderer ran recently.
bool IsInterfaceGeometry(const void* geometry);

// Counts a draw / shape kept out of the world (periodic log).
void NoteKeptOut(bool byRoot);

}  // namespace Interface3DCapture
