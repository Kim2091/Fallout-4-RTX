#pragma once

// ---------------------------------------------------------------------------
// Test driver (2026-12-02, deploy/plugin-review/REVIEW.md section 7.3).
//
// Lets an automated harness drive the game: it reads a step file, acts
// (console lines, keys, raster view, screenshots, Remix settings), waits on
// plugin state, and writes one JSON line per finished step.
//
// Two locks, both required:
//   - compile time: CMake option FO4RTX_TEST_DRIVER (default OFF); without
//     it this module is not built and Start() does not exist;
//   - run time: the environment variable FO4RTX_TEST_SCRIPT names the step
//     file. No ini key can switch it on.
//
// Step file: plain text, one step per line, '#' comments. The driver keeps
// reading the file as it grows, so steps can be appended while it runs;
// it stops at `quit` or `end`. Results go to <script>.results.jsonl.
//
//   wait_ms N                     sleep N ms
//   wait_shaders [timeout_s]      until the runtime has no shader left to compile (900);
//                                 present, shot, burst and stats wait for that by themselves
//   wait_world [timeout_s]        until in the world, no loading screen,
//                                 raster gate on the Remix output
//   wait_mainmenu [timeout_s]     until the main menu is up (+8 s for its logo; press a key
//                                 to dismiss "Press any button")
//   wait_menu <name> [open|closed] [timeout_s]  until that menu (e.g. LooksMenu) opens/closes
//   wait_active [timeout_s]       until in the world (no main menu/loading), any gate
//   wait_frames N                 until N more frames were presented
//   console <line>                type a console line (~, text, Enter, ~); coc/cow/load
//                                 fail unless a loading screen starts within 15 s
//   key <name|0xSC> [hold_ms]     press one key (scancode)
//   type <text>                   type text
//   raster                        toggle the raster view
//   rtx <option> <value>          queue a Remix runtime option
//   shot <name>                   Remix screenshot -> rtx-remix\logs\screenshots\test-<name>.png
//   present <name>                capture the frame on screen (harness, via gamescope)
//   stats <name> [seconds]        record state + frame rate measured over the next N s (5)
//   expect_world                  fail unless in the world with the Remix output up
//   expect_gate remix|game [t_s]  fail unless the raster gate shows that output (within t_s)
//   click [left|right] [hold_ms]  mouse button held hold_ms (default 80), released
//                    in the background: a following burst sees the weapon fire
//   burst <name> <n> <ms>  n Remix screenshots <name>-0..n-1, ms apart (a
//                    short-lived effect's first second, frame accurate enough)
//   wait_strike [t_s]  wait for the game's next lightning strike (default 120 s)
//   dump_sky <t_s> [bytes]  in the background, record the game's Sky object
//                    (default 0x600 bytes) every 5 ms for t_s seconds to
//                    <script>.sky.bin: records of [double ms][u32 frame][bytes].
//                    For finding fields offline (lightning flashes).
//   dump_mem <name> <rva> <t_s> [bytes]  the same for the static object at a
//                    Fallout4.exe RVA (of the running version) to
//                    <script>.<name>.bin (default 0x400 bytes); '*<rva>'
//                    dumps the object the pointer at that RVA points to
//   dump_chain <name> <bytes> <rva> <off>...  one record of the object at
//                    the end of a pointer chain (a = exe + rva; per offset
//                    a = *a + off) to <script>.<name>.bin
//   gamevalue <key> <value...>  set a Remix game value (remixapi_SetGameValue)
//   setting <section> <key> <value>  change a plugin setting as the menu would (also written to the ini);
//                    `setting action FO4.Action.ReresolveMaterials 1` presses that button
//   quit                          console qqq
//   end                           stop reading, leave the game running
// ---------------------------------------------------------------------------
namespace TestDriver {

// Starts the driver thread if FO4RTX_TEST_SCRIPT is set. Call once the game
// window exists (F4SE GameLoaded). Idempotent.
void Start();

}  // namespace TestDriver
