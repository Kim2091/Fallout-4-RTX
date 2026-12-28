#pragma once

#include <cstdint>
#include <string>

namespace WeatherBridge {
    // Once per frame, from the Present path after the form database is ready.
    // Game state only, all handed to the Remix thread through RemixRenderer's
    // queues (never a direct API call from here). The sky's scale and look are
    // Remix's own rtx.atmosphere.* config, never pushed from here.
    //   - time of day: GameHour (TESGlobal 0x38) -> rtx.atmosphere.sunElevation
    //     / sunRotation;
    //   - the player's world: a worldspace or interior change -> SignalWorldChange;
    //   - [Weather]: the Sky singleton's current and outgoing TESWeather, as
    //     "FormID, EditorID, class", and the game's transition between them ->
    //     rtx.weather.gameWeather / gameWeatherOutgoing / gameWeatherBlend. The
    //     runtime's weather preset bound to those ids sets the look.
    //     the research notes.
    void PushOncePerFrame();

    // The world under the camera may be a different one (a load, a new game, a door or fast travel, an
    // interior or another worldspace): bumps rtx.skyProvider.worldChangeCount, so the runtime's sky
    // provider (NUMOS) drops what it measured about the old world (its automatic ground level). Any thread.
    // PushOncePerFrame also calls it when the player's worldspace or interior changes without a loading
    // screen.
    void SignalWorldChange(const char* reason);

    // The game hour (0..24) the last PushOncePerFrame read, or NaN before the
    // first. Any thread.
    float GameHour();
    // How strongly the game's sun lights the world now, 0..1 in steps of 0.25:
    // the luminance of the weather's sunlight colour under the full exterior
    // sky, 0 in interiors and before the first PushOncePerFrame. Any thread.
    float DaylightLevel();
    // DaylightLevel in eighths (0..8): effects whose emission follows the
    // daylight are re-resolved when it changes (Effects::FxEmission).
    int DaylightBand();
    // Lightning strikes the game's sky flashed since the session started (each
    // one is handed to the runtime's sky, RemixRenderer::ReportLightningStrike).
    // Any thread.
    uint32_t LightningStrikes();

    // The current weather as last reported to the runtime ("FormID, EditorID, class"); empty while [Weather] is
    // off or before the first report. Game thread.
    std::string CurrentWeather();

    // The sun's elevation in degrees as last pushed to the runtime (the game's sun path, continued below the
    // horizon at night); NaN until GameHour resolves. Any thread.
    float SunElevationDegrees();
}
