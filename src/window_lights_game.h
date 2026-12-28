#pragma once

// [Lights] WindowLights and EmittanceRegions: finds the table's windows and
// region lights in the loaded cells (docs/LIGHTS.md, "Window lights"). Game
// thread only. Every read of game memory is guarded.

#include "window_lights.h"

#include <cstdint>
#include <utility>
#include <vector>

struct ExtractedLight;

namespace WindowLights {

// A placed LIGH reference's region and covering window from the table, into
// light->windowRegion and light->windowIndex. The lookup runs once per
// reference.
void ClassifyLight(uintptr_t refr, uint32_t refrFormID, ExtractedLight* light);

// After the engine-list lights and before FillLights::Apply. Colors the region
// lights for the hour ([Lights] EmittanceRegions), finds the windows of the
// loaded cells, adds a rect light for each window that has one, and leaves out
// the lights a present window covers ([Lights] WindowLights). Logs a summary
// line when it changes.
void Apply(std::vector<ExtractedLight>& lights, const std::vector<uintptr_t>& cells);

// The open windows (Mode::Open in use) of a cell at the last poll; -1 when the poll has not covered it yet.
int OpenWindowsIn(uintptr_t cell);

// What a shape is to its window, for the resolver. Keep unless the shape's
// reference is a table window: then its role (window_lights.h, RoleOf).
// *open says whether the window opens with the current settings, *glowScale
// is the factor on the emission of a shut window's glow card or lit sheet
// (PaneGlowScale at the current hour), or of an open window's glow card as
// dirty glass (GlassHazeScale), else 1. The lookup runs once per reference.
ShapeRole ShapeRoleFor(const void* geometry, const char* materialPath, const char* shapeName, bool effect,
                       bool emits, bool* open, float* glowScale);

}  // namespace WindowLights
