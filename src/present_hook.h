#pragma once

#include <cstdint>

struct ID3D11Texture2D;

namespace PresentHook {
    bool Install();
    // Shuts the renderer down; the hooks stay in place.
    void Uninstall();
    // Reset state when a new save game is loaded.
    // Clears tracked skinned meshes (bone pointers invalidated) and UI RT detection.
    void ResetExtractionState();

    // Latest process-local adapter memory reading (DXGI QueryVideoMemoryInfo),
    // refreshed every ~60 game frames by the present hook. Returns false until
    // the first successful query. Feeds the VRAM-pressure force-eviction in
    // SemanticCapture::Tick (2026-07-20).
    bool GetVramBudgetSnapshot(uint64_t* usedMiB, uint64_t* budgetMiB);

    // Host-settings action (2026-09-26): next frame runs every game draw
    // (no raster suppression for one frame) and writes the 8-bit RGBA render
    // targets it touched to Data\F4SE\Plugins\FO4RemixUiDump\*.bmp.
    void RequestUiTargetDump();

    // Interface3D capture (2026-09-28): the swapchain backbuffer last seen at
    // Present (identity, no reference), and a render-thread hook for adding a
    // plugin-owned UI layer (the redirected Power Armor HUD, the screen-space
    // menus) to this frame's multi-layer composite. Screen-sized layers cover
    // the whole output. onTop layers composite above the interface RT.
    ID3D11Texture2D* CurrentBackbuffer();
    void AddCapturedUiLayer(ID3D11Texture2D* tex, bool onTop = false);

    // The main menu draws its interface straight into the swapchain
    // backbuffer, so the backbuffer may be the UI RT only while the main menu
    // is open and no load is running. Readable from any thread.
    bool BackbufferMayBeUiRT();
    // Drops the UI RT lock and re-detects on the next Present, like the save
    // load reset. Used when the locked target is the backbuffer outside the
    // main menu. Callable from any thread.
    void RequestUiRedetectBackbuffer();
}
