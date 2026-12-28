#pragma once

// When a followed light's direction counts as turned. Pure math (tests/fixture_lights).

namespace LightFollow {

// One unit at 2048 units from the light, 0.028 degrees. Float noise in a still
// node's rotation is thousands of times smaller, so still lights send no updates.
constexpr float kMinTurn = 1.0f / 2048.0f;

// a and b are unit directions. A turn adds up, as a is the last one sent. The
// chord keeps its precision where a dot product of floats rounds to 1.
inline bool Turned(const float a[3], const float b[3]) {
    const float x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2];
    return x * x + y * y + z * z > kMinTurn * kMinTurn;
}

}  // namespace LightFollow
