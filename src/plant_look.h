#pragma once

// ---------------------------------------------------------------------------
// [Foliage] PlantLook: the look of the plants in the release's plant mod
// (rtx-remix\mods\FO4RTX-Plants): dead, autumn, summer or winter.
//
// The mod holds one layer per look (dead.usda, autumn.usda, ...). They replace
// the same plants and share their meshes and textures, so only one of them may
// be loaded. mod.usda names it as its sublayer, and the plugin changes that
// name. Remix loads the mod again when mod.usda changes.
// Without the mod, or with a mod.usda that names no look, nothing is written.
// ---------------------------------------------------------------------------
namespace PlantLook {

// Writes the chosen look into mod.usda if it names another one. Called once
// before the Remix device exists, because Remix loads its mods with it.
void Apply();

// Once per Present: applies a look changed in the menu.
void OnPresent();

}  // namespace PlantLook
