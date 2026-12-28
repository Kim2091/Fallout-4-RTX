#pragma once

// ---------------------------------------------------------------------------
// Game-side render-pass skips.
//
// Under SuppressGameRaster the engine still builds and issues every render
// pass each frame, and RasterSuppress swallows the resulting draws at the
// D3D11 layer. Passes whose output nothing on the Remix path reads can be
// skipped earlier, on the CPU, before the engine culls, accumulates and
// issues them. Each skip here is a detour on one engine function (address
// table, game_addresses.h, hooked through HookChain): while scene
// suppression is live (RasterSuppress::SceneSuppressionActive) and its
// [GameSide] key is on, the detour either returns without calling the
// original or, for the per-frame "shadows enabled" setter, passes it 0.
// GameSettingOverrides ([GameSideOverrides]) is installed and ticked from
// here as well.
//
// Never skipped: the main camera's accumulation and draw issue. The plugin
// depends on them (GetRenderPasses detours, DrawCapture's per-frame "drawn"
// set for OcclusionCull, precombine chunk capture). See
// the research notes for the candidate ranking.
//
// Every target's first bytes are compared with the table's bytes for the
// running version before hooking; a mismatch logs and leaves that target alone.
// ---------------------------------------------------------------------------
namespace GameSidePatches {

// Verify and hook every target (hooks are installed regardless of the
// config keys so the keys can be toggled live). Safe to call once at
// plugin load.
void Install();

// Once per Present: ticks GameSettingOverrides, and every 300 frames logs
// one [GameSide] line with each target's skipped/passed call counts since
// the last line and the overrides' state.
void OnPresent();

}  // namespace GameSidePatches
