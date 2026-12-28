#pragma once

// [Lights] FillLights: classifies placed lights from the table and the LIGH
// record, and leaves fill lights out of a light poll (docs/LIGHTS.md, "Fill
// lights"). Game thread only. Every read of game memory is guarded.

#include "fill_lights.h"

#include <cstdint>
#include <vector>

struct ExtractedLight;

namespace FillLights {

// The class of a placed LIGH reference's light. Call it only for a light the
// poll submits whose fixture table found no fixture. flags, gobo and fade are
// the LIGH's DATA flags, gobo path and effective fade. A base with a model is
// never a fill. The table and model lookups run once per reference and base.
Class ClassifyPlaced(uintptr_t refr, uint32_t refrFormID, uintptr_t base, uint32_t flags, const char* gobo,
                     float fade);

// Leaves the fill lights out of a poll's lights by [Lights] FillLights, after
// the engine-list lights were added. Logs a summary line when it changes.
void Apply(std::vector<ExtractedLight>& lights);

}  // namespace FillLights
