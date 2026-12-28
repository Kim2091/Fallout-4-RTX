#pragma once

// [Lights] FixtureLights: finds the table's fixture for a live light
// (docs/LIGHTS.md, "Fixture lights"). Game thread only, unless noted. Every
// read of game memory is guarded.

#include "fixture_lights.h"

#include <cstddef>
#include <cstdint>

namespace FixtureLights {

// Called once at the start of each light poll. A result is kept only while the
// light stays in consecutive polls.
void BeginPoll();

// A submitted light's fixture from the node it hangs on: an attach point, an
// addon node, or a light stored in a model. id is the light's hash, spot says
// the engine draws a cone, lightPos is the live light in game space. The
// lookup runs once per light.
void ResolveAttached(uintptr_t light, uint64_t id, bool spot, const float lightPos[3], Placement* out);

// A placed LIGH reference's separate fixture references. The table lookup runs
// once per reference. Each poll checks that the fixtures still stand there.
void ResolvePlaced(uintptr_t refr, uint32_t refrFormID, bool spot, const float lightPos[3],
                   Placement* out);

// The follow pass: the attached part's origin and frame from the fixture's
// node. True when it moved more than minMove units, turned or changed scale.
bool Follow(uintptr_t light, Placement* placement, float minMove);

// Any thread. A Data-relative path (lowercase, backslashes) of a fixture model
// whose file ResolvePlaced checks.
bool IsCheckedModelPath(const char* path, size_t length);

}  // namespace FixtureLights
