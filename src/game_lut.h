#pragma once

// [Effects] ColourTables: the game's own colour look-up tables (the ImageSpace records' 16x16x16 LUTs), which the
// game applies to its finished picture after the tone mapping. The tables come from the user's game files at every
// start; none are shipped. docs/game-colour-tables.md has the layout and the evidence.
namespace GameLut {
    // Collects every table the installed plugins name and writes them as one atlas,
    // <game>\remix-shaders\fo4_imagespace\colour_tables.dds. Call before the renderer loads its effects: the
    // fo4_imagespace effect does not load without the file, so it is written even with the option off.
    void WriteTextures();

    // Once per frame, from the Present path: the tables the game blends now and their weights, as __fo4.lut.*.
    // Anything that does not look like the game's table block means no table.
    void PushOncePerFrame();
}
