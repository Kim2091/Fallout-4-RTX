#pragma once

// The pure parts of the loading-screen fade (src/loading_fade.cpp), kept free
// of game and Windows headers so tests/loading_fade can run them.

#include <algorithm>
#include <cmath>

namespace LoadingFadeMath {

// Two fades in a row as one. The fo4_imagespace effect has one fade,
// color = lerp(color, gamma(fade.rgb), fade.a) on the gamma-encoded picture
// (gamma = x^(1/2.2)). `first` is the ImageSpace modifier's fade, `second` the
// screen fade on top of it; both and `out` are r, g, b, amount. Applying `out`
// once gives exactly the picture of `first` and then `second`.
inline void Combine(const float first[4], const float second[4], float out[4]) {
    const float a1 = std::clamp(first[3], 0.0f, 1.0f);
    const float a2 = std::clamp(second[3], 0.0f, 1.0f);
    const float a = 1.0f - (1.0f - a1) * (1.0f - a2);
    if (a2 <= 0.0f || a <= 1e-6f) {
        for (int k = 0; k < 4; ++k) out[k] = first[k];
        return;
    }
    if (a1 <= 0.0f) {
        for (int k = 0; k < 3; ++k) out[k] = second[k];
        out[3] = a2;
        return;
    }
    for (int k = 0; k < 3; ++k) {
        const float g1 = std::pow((std::max)(first[k], 0.0f), 1.0f / 2.2f);
        const float g2 = std::pow((std::max)(second[k], 0.0f), 1.0f / 2.2f);
        const float g = (g1 * a1 * (1.0f - a2) + g2 * a2) / a;
        out[k] = std::pow(g, 2.2f);
    }
    out[3] = a;
}

// What the plugin's own fade sees each frame.
struct OwnFadeInput {
    bool     faderOpen = false;    // the game's FaderMenu is open
    bool     scopeOpen = false;    // a weapon scope's view (its quick fade is not a loading fade)
    bool     loadingOpen = false;  // a loading screen is up
};

// The plugin's own fade ([Effects] LoadingFade=2, or 1 where the game's fade
// cannot be read): out to black over `seconds` while the game's FaderMenu is
// open before a loading screen (it opens a moment before the LoadingMenu), black
// during the loading screen, then held black for kHoldSeconds after it closes
// (the first frames of the new place) and back in over `seconds`. A FaderMenu
// that closes without a load (a scripted fade) fades back in. A scope's fade is
// left alone.
class OwnFade {
public:
    static constexpr float kHoldSeconds = 0.15f;
    static constexpr float kAfterLoadSeconds = 1.0f;
    // Longest step: a load or a hitch must not skip the fade in.
    static constexpr float kMaxStep = 0.05f;

    float Step(const OwnFadeInput& in, float dt, float seconds) {
        dt = std::clamp(dt, 0.0f, kMaxStep);
        seconds = (std::max)(seconds, 0.01f);
        if (in.loadingOpen) {
            m_wasLoading = true;
            m_alpha = 1.0f;
            return m_alpha;
        }
        if (m_wasLoading) {
            m_wasLoading = false;
            m_afterLoad = true;
            m_alpha = 1.0f;
            m_hold = kHoldSeconds;
            m_sinceLoad = 0.0f;
        }
        // The fade in after a load lasts until the FaderMenu closes; the next one fades out again. A menu that
        // opens within kAfterLoadSeconds of the load still belongs to it (it may open only after the loading
        // screen closed).
        m_sinceLoad += dt;
        if (!in.faderOpen && m_sinceLoad >= kAfterLoadSeconds) m_afterLoad = false;
        if (m_hold > 0.0f) {
            m_hold -= dt;
            return m_alpha;
        }
        const bool out = in.faderOpen && !in.scopeOpen && !m_afterLoad;
        const float target = out ? 1.0f : 0.0f;
        const float step = dt / seconds;
        if (m_alpha < target) m_alpha = (std::min)(m_alpha + step, target);
        else if (m_alpha > target) m_alpha = (std::max)(m_alpha - step, target);
        return m_alpha;
    }
    float Alpha() const { return m_alpha; }
    // During a loading screen and the fade in after it.
    bool AroundLoad() const { return m_wasLoading || m_afterLoad; }

private:
    float    m_alpha = 0.0f;
    float    m_hold = 0.0f;
    float    m_sinceLoad = 0.0f;
    bool     m_wasLoading = false;
    bool     m_afterLoad = false;
};

}  // namespace LoadingFadeMath
