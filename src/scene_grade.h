#pragma once

// The colours of the game's scenes that the Remix image does not get on its own (the research notes).
//
// Fallout 4 colours a night by its light, not by a grade: the weather's night sunlight (the moonlight the game
// lights the world with), its directional ambient and its fog colours are blue, while its night ImageSpaces
// carry no tint. The Remix sky lights the night with a physical, almost white moon, so the same scene comes out
// grey. This hands the game's night light colour to the sky's moon (rtx.atmosphere.moon0.color): the moon's light
// on the scene, the moonlit sky and clouds, and the fog it lights take the game's colour, at the moon's own
// brightness.
namespace SceneGrade {
    // Once per frame, from the Present path after WeatherBridge::PushOncePerFrame (it reads the sun elevation the
    // bridge pushed). Queues config variables only (RemixRenderer's queues).
    void PushOncePerFrame();
}
