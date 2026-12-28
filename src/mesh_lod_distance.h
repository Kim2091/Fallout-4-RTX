#pragma once

// ---------------------------------------------------------------------------
// [GameSideOverrides] MeshLodDistanceScale: pushes the game's mesh-LOD switch
// distances out while the game's raster is suppressed, so objects in the
// loaded cells change their level of detail less often. Every change swaps
// the index range a BSMeshLODTriShape draws, which Remix sees as different
// geometry: merged BLAS buckets go dirty and rebuild (runtime [AccelDirty],
// "merged dirty: geometry", [PerfCpu] mergeInstancesIntoBlas).
//
// How: the game multiplies its fMeshLOD* settings by fMeshLODFadeScalar into
// a 48-float table (GameAddr::MeshLodFadeTable) at renderer setup and when
// display settings are applied; its fade nodes read that table every frame.
// Once per Present the plugin compares the table with what it last wrote:
// entries the game wrote again become the new game values, and the table is
// set to game value x scale. Settings are not touched, so nothing reaches
// Fallout4.ini / Fallout4Prefs.ini. Restored to the game's values 30 frames
// after suppression ends (raster view, menus that show the game's frame).
// Layout and the entry map: mesh_lod_distance_math.h.
//
// Also counts fade-node LOD level changes (BSFadeNode_UpdateLodLevel hook),
// logged every 300 frames as [MeshLod] lines whatever the scale, so a log
// with the scale at 1 and one with it raised can be compared.
// ---------------------------------------------------------------------------
namespace MeshLodDistance {

// Checks the address-table feature and hooks the level counter. Called once
// from GameSidePatches::Install.
void Install();

// Once per Present: finds and checks the table, applies or restores the
// scale, writes the 300-frame counter line.
void OnPresent();

}  // namespace MeshLodDistance
