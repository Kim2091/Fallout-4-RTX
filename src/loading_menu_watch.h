#pragma once

// Runs the world-swap reset when the game's LoadingMenu opens -- load doors
// and fast travel, which never raise F4SE's PreLoadGame -- and lifts the
// resolve gate when it closes. Gated by [Performance] ResetOnLoadingMenu.
namespace LoadingMenuWatch {
    // Register the menu open/close sink with the game's UI singleton.
    // Idempotent; returns true once registered. Safe to call before the UI
    // exists (returns false and can be retried from a later F4SE message).
    bool TryInstall();

    // Menus the UI capture cares about, tracked from the same open/close
    // sink (2026-09-26). Written on whatever thread the UI dispatches menu
    // events on; read anywhere (relaxed atomics).
    bool PipboyOpen();
    // True while the LooksMenu (character creation / face editing) is open.
    bool LooksMenuOpen();
    // Whether the menu with this name is open (from the menu open/close events).
    bool IsMenuOpen(const char* name);
    // True while a PlayBinkMenu video plays (the New Game intro).
    bool VideoOpen();
    // A menu that replaces the 3D scene with something the Remix output does
    // not carry (a video): the raster gate shows the game's frame while one
    // is open. Character creation is a 3D scene and stays path traced.
    bool GameFrameMenuOpen();
    bool CursorOpen();
    bool ConsoleOpen();
    // True from the end of a load (LoadingMenu closed), or from the MainMenu
    // closing after New Game, until the next load or a return to the main
    // menu. False at boot. The main menu and loading
    // screens draw their backgrounds with effect-shader meshes that must not
    // reach Remix ([Effects]).
    bool WorldActive();
    // True while a LoadingMenu is open (a load, door or fast travel).
    bool LoadingOpen();
    // True while the MainMenu is open. True at boot, before the first menu
    // event, because the boot MainMenu opens before the sink registers.
    bool MainMenuOpen();
    // True while the PauseMenu (which holds the settings pages) is open.
    bool PauseMenuOpen();
    // True while a menu pauses the game (F4SE UI::numPauseGame, UI +0x1E0).
    // False when the UI is not readable.
    bool GamePaused();
    // True once the menu sink is registered. Until then WorldActive() has no
    // evidence behind it (the raster gate treats the world as active).
    bool Installed();
    // F4SE kMessage_NewGame: New Game opens no LoadingMenu, so the world
    // becomes active when the MainMenu closes after this.
    void NotifyNewGame();
    // True while the FaderMenu is open: the game's fade to and from black
    // (doors, fast travel, after a load, scripted fades, a scope's quick
    // fade). FaderCloses counts its closes: the first load from the main
    // menu closes a FaderMenu whose open event never comes, so a reader that
    // must know when a fade ended watches this count too.
    bool FaderOpen();
    unsigned FaderCloses();
    // True while the ScopeMenu (a weapon scope's view) is open.
    bool ScopeOpen();
    // Bumped on every PipboyMenu/CursorMenu open: consumers compare it with
    // the value they last saw to react once per menu episode.
    unsigned CursorMenuEpisode();
}
