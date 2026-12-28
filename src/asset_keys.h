#pragma once

// [Replacements] Stable asset keys (docs/modding-replacements.md).
//
// Every mesh, material and light the plugin creates can carry a
// remixapi_AssetKeyEXT: a 64-bit key built from game data only, so it is the
// same in every session, load order and game version. Remix looks
// replacements up by that key first, then by the aliases. A Remix mod names
// them mesh_<KEY>, mat_<KEY> and light_<KEY> (16 hex digits).
//
// Names, before normalization:
//   mesh, from a reference:  <model path>|<shape name>|<shape index>
//                            meshes/landscape/plants/fern01.nif|fern01:0|0
//   mesh, anything else:     geom|<16 hex content hash>
//   material:                material|<diffuse>|<normal>|<smoothness/spec>
//                            material|textures/foo/bar_d.dds|textures/foo/bar_n.dds|-
//   light:                   see ReferenceLightName and AttachedLightName
// Normalized: ASCII lowercase, backslashes as slashes. The key is FNV-1a 64
// over the normalized name's bytes (offset basis 0xCBF29CE484222325, prime
// 0x100000001B3); a result of 0 becomes 1.

#include <cstdint>
#include <string>

namespace AssetKeys {
    // ASCII lowercase, backslashes as slashes, runs of slashes as one.
    std::string Normalize(const std::string& name);

    // FNV-1a 64 of Normalize(name); never 0.
    uint64_t KeyOf(const std::string& name);

    // Game thread, SEH-guarded reads. The first ".nif" path the owning
    // reference's base form holds (its model), for a geometry under a
    // reference's loaded 3D (top fade node +0x110 -> TESObjectREFR -> base
    // form). False when the geometry has no owning reference. *outOwner is
    // the reference (may be null).
    bool ModelPathOf(const void* geometry, char* out, size_t cap, uintptr_t* outOwner = nullptr);

    // Game thread. "<model path>|<shape name>|<shape index>" for a shape of a
    // reference that is not an actor. The model path is relative to Data
    // ("meshes/..."). The shape index is the count of shapes with the same
    // name before this one in a depth-first walk of the reference's 3D
    // (0 for a unique name). False when there is no such reference or model.
    bool MeshPathName(const void* geometry, const char* shapeName, std::string& out);

    // "geom|<16 hex>" for a mesh keyed by its content.
    std::string GeometryName(uint64_t contentHash);

    // "material|<diffuse>|<normal>|<smoothness>" from the material's texture
    // file names ("-" for an empty slot). False when the diffuse is not a
    // .dds file name (nameless or engine-made textures).
    bool MaterialName(const char* diffuse, const char* normal, const char* smoothness, std::string& out);

    // Game thread. "<plugin file>|<local form ID>" of a form defined in a
    // plugin: the first file in the form's file list, lowercase, and the form
    // ID without its load-order byte (6 hex digits; an ESL form keeps its low
    // 12 bits). False for forms made at runtime (0xFF......) or without files.
    bool FormName(uintptr_t form, std::string& out);

    // Game thread. A base form's model path ("meshes/..."), as in the asset
    // names. False when the form holds no model.
    bool BaseModelPath(uintptr_t base, std::string& out);

    // Game thread. A light placed as a LIGH reference:
    //   light|<plugin file>|<local form ID>        light|fallout4.esm|01a2b3
    bool ReferenceLightName(uintptr_t refr, std::string& out);

    // Game thread. Any other light (NIF and addon-node lights, lights on
    // actors and workshop objects), from the NiLight's place in its owner's
    // 3D. The index counts objects of the same name before it, as for shapes:
    //   owner with a model:  light|<model path>|<light node name>|<index>
    //   owner without one:   light|<owner plugin>|<owner local ID>|<node name>|<index>
    //   no owner, named:     light|node|<light node name>
    // False for an unnamed light without an owner.
    bool AttachedLightName(uintptr_t niLight, std::string& out);

    // Remix thread. Records the name of a key for the crosshair pick and,
    // with [Replacements] LogAssetKeys, logs each key once. `alias` is the
    // mesh's content handle (0 for materials). A mesh content handle seen
    // under two keys counts as a split ([AssetKey] summary).
    void NoteMesh(uint64_t key, const std::string& name, uint64_t handle, uint64_t alias);
    void NoteMaterial(uint64_t key, const std::string& name, uint64_t pluginMaterialHash);
    void NoteLight(uint64_t key, const std::string& name, uint64_t lightHash);

    // The name recorded for a key, or empty.
    std::string NameOf(uint64_t key);

    // Dev menu action: the next frame logs the keys of the object at the
    // screen center and copies its prim names to the clipboard.
    void RequestPick();
    bool TakePickRequest();

    // Copies text to the Windows clipboard. False on failure.
    bool CopyToClipboard(const std::string& text);

    // Remix thread, every 600 frames: the [AssetKey] summary line.
    void OnFrame();
}
