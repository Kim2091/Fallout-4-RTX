#pragma once

// ---------------------------------------------------------------------------
// Material table in the plugin ([Materials] MaterialTable, WP-T3 of
// deploy/bsdf-plan/MATERIAL-TABLE-PLAN.md): the glue between the standalone
// table (material_table.h), the lighting resolver and the submit.
//
//  - The table is read from Data\FO4Remix\Materials\*.txt on first use (game
//    thread, never the Remix thread) and kept as a shared_ptr<const Table>.
//    Diagnostics and the files read go to the log ([MatTable]).
//  - The lighting resolver builds a MaterialTable::Query from the engine data,
//    applies the hard exclusions (plan 2.5 step 1) and calls Classify; the
//    result travels in ExtractedMesh::layers.
//  - The submit copies the layers into remixapi_MaterialInfoOpenPbrEXT for
//    the runtime's revision (FillOpenPbr) and folds them into the material
//    hash (Hash).
// With MaterialTable=0 the resolver leaves layers inactive: no struct, no
// hash fold, no runtime option, so materials are the same as without this
// file.
// ---------------------------------------------------------------------------

#include "material_class.h"
#include "material_signals.h"
#include "material_table.h"

#include <cstdint>
#include <memory>
#include <string>

struct MaterialInfoOpenPbrEXT;   // remix_api.h

namespace MaterialLayers {

    // The current table, loaded on the first call (any thread but the Remix
    // thread). Never null: an empty table if nothing could be read.
    std::shared_ptr<const MaterialTable::Table> Current();

    // The folder the table files are read from (<game>\Data\FO4Remix\Materials).
    std::string Folder();

    // Game thread (lighting resolver). Classifies one material and returns
    // what the mesh carries. excluded: the hard-exclusion reason ("skin",
    // "terrain-bake", ...) or null; an excluded material keeps the plain
    // opt-in with no layer values. Logs the [MatTable] line (MaterialTableLog)
    // and counts the result. signals: what the resolver read of the material's
    // pictures and numbers (material_signals.h), which fills in the rest. Inactive while [Materials] MaterialTable is off.
    MaterialTable::Layers Resolve(const MaterialTable::Query& q, const char* excluded,
                                  const MaterialSignals::Signals& signals);

    // Remix thread (submit). Fills the OpenPBR struct for the runtime's
    // revision (RemixAPI::OpenPbrRevision). Returns false when nothing is to
    // be sent (inactive layers or a runtime without the struct); the struct is
    // then left zeroed. filmThickness: > 0 when the class has a thin film, for
    // remixapi_MaterialInfoOpaqueEXT::thinFilmThickness_value (nm). metalTint:
    // the struct carries a metal tint (revision 5).
    bool FillOpenPbr(const MaterialTable::Layers& layers, MaterialInfoOpenPbrEXT& out, float& filmThickness,
                     bool& metalTint);

    // Remix thread. Turns on the runtime options the sent structs need, once
    // each: the opt-in BSDF mode, the coat and the fuzz (from sent.flags),
    // and the metal tint.
    void EnsureRuntimeOptions(const MaterialInfoOpenPbrEXT& sent, bool metalTint);

    // Material-hash term of the layers; 0 when inactive (the caller folds
    // nothing then, so keys stay as they were).
    uint64_t Hash(const MaterialTable::Layers& layers);

    // Statistics panel row: the table and the per-class counts.
    std::string StatsText();

}  // namespace MaterialLayers
