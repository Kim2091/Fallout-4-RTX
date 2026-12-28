#pragma once

#include <cstdint>

// ---------------------------------------------------------------------------
// In-memory game setting overrides ([GameSideOverrides]).
//
// Some engine work that nothing on the Remix path uses is switched by a game
// setting the engine reads every frame, or by a renderer copy of one taken
// at renderer init. Each override writes such a value while scene
// suppression is live (RasterSuppress::SceneSuppressionActive) and its key
// is on, and writes the saved value back when either ends. Nothing is
// written to disk.
//
// Two kinds:
//   - Setting: a Setting object in the game's INI collections (Fallout4.ini,
//     Fallout4Prefs.ini), found by its full name ("bDoDepthOfField:
//     Imagespace") once the game has built them. F4SE loads plugins before
//     the Settings exist, so nothing is resolved before the first frame
//     suppression is live.
//   - Cached global: the renderer's copy of a value it reads only at init
//     (address table, Feature::FocusLimit).
//
// The game writes Fallout4Prefs.ini from the in-memory Settings. Setting
// overrides are therefore restored while the PauseMenu (which holds the
// settings pages) or the MainMenu is open, and every per-setting write
// (SettingCollection::WriteSetting, hooked through HookChain) writes the
// saved value, not the override, whatever triggers it (the settings menu,
// quitting the game, another mod). Without that hook, or without the menu
// sink (LoadingMenuWatch), Setting overrides stay off.
//
// A value that changes under an applied override (the console, another mod)
// becomes the value restored later; the override is written again and the
// change is logged once.
// ---------------------------------------------------------------------------
namespace GameSettingOverrides {

// Hooks the per-setting write and logs which overrides can run. Called once
// from GameSidePatches::Install.
void Install();

// Once per Present: applies or restores each override.
void OnPresent();

// From the menu sink: a menu that can show or save settings opened or
// closed. Restores the Setting overrides at once when it opens.
void OnSettingsMenu(bool open);

struct Status {
    uint32_t enabled;        // overrides whose key is on
    uint32_t live;           // overrides currently written
    uint64_t guardedWrites;  // setting writes that saw the saved value (since last call)
};
Status GetStatus();

// Reads a float Setting ("fFoo:Section") from the game's INI collections.
// False when the collections are unavailable or the setting is not there.
// No write hook needed (mesh_lod_distance.cpp checks its table with it).
bool ReadSettingFloat(const char* name, float* out);

}  // namespace GameSettingOverrides
