#pragma once

// A picture of the game as 16 x 16 spread texels (level_colour.h), for what a material needs one value of: the colour of its fibres
// or its metal, its mean smoothness (material_signals.h). One small level is copied and read a few frames later, once per picture;
// nothing waits for the graphics card. Game thread only.

#include "level_colour.h"

struct ID3D11Device;
class NiTexture;

namespace PictureColour {

enum class State { Waiting, Ready, Unreadable };  // Waiting: ask again in the next frame

// The texels as the picture stores them; grid stays valid. A picture without a file name is Unreadable: it is made while the
// game runs, and nothing tells two of them apart.
State Of(NiTexture* picture, ID3D11Device* device, const LevelColour::Grid** grid);

}  // namespace PictureColour
