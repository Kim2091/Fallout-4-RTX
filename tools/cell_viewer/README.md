# FO4 cell viewer

Renders one Fallout 4 cell path traced through Remix with the lights the plugin would send, with no game running. A
light-editing agent uses it in a loop: render, edit a light table row, an ini value or a `mod.usda`, render again,
compare.

- The geometry, materials and textures come from the game files (`export_cell.py`, read-only on the game).
- The lights go through the plugin's own code: `src/config.cpp` reads the ini, `src/fixture_lights.h`,
  `src/fill_lights.h` and `src/window_lights.h` with the generated tables place and classify them,
  `src/light_record.h` turns them into Remix lights. The window rule also decides which pane shapes an open window
  leaves out or turns into glass. The host (`host/cellview_host.cpp`) includes those files; it copies none of them.
- Every image says "viewer, not calibrated": it has not been checked against an in-game recording yet (see
  [Fidelity](#fidelity)).

## Rules for agents

- **CPU commands** (`export`, `cameras`, `lights`, `finish`, `compare`, `spike-report`, and `render --dry-run`) can be
  run by any agent.
- **GPU commands** (`render` without `--dry-run`, `spike`) create a Vulkan device. Only the main session runs them, with
  the user's OK, one heavy job at a time. An agent prepares the run with `render --dry-run` and hands back the printed
  host command and the `finish` command.
- Never launch, focus or touch the game. The viewer only reads the game's `Data` folder and `rtx.conf`.
- The work folder (`tools/cell_viewer/work/`) holds game data and screenshots. Git ignores it; never commit it, never
  upload it.

## Setup (once per machine)

```
python -B tools/cell_viewer/cellview.py setup --data "<game>/Data" --runtime <runtime folder> --rtx-conf "<game>/rtx.conf"
```

This writes `tools/cell_viewer/local.json` (git-ignored). The runtime folder holds `d3d9.dll` and its DLLs (NRD, DLSS,
USD and the rest), for example a runtime build's `_output` folder. The viewer only reads it. Python needs numpy, scipy
and Pillow; the host builds with the Visual Studio C++ x64 tools (`host/build_host.bat`, run automatically when a
source it compiles is newer than the exe).

## Commands

All commands run from the repo root. `<cell>` is an editor ID (`ConcordSpeakeasy`) or a cell folder.

| Command | What it does | Device |
|---|---|---|
| `cellview.py export <cell>` | Reads the cell from the game files into `work/<cell>/` (about 15 s, about 0.4 GiB) | CPU |
| `cellview.py cameras <cell> --auto 4 [--camera ...]` | Writes `work/<cell>/cameras.json` | CPU |
| `cellview.py lights <cell> --run <name> [--set ...]` | The plugin's light decisions for those settings: `runs/<name>/lights.json`, no images | CPU |
| `cellview.py render <cell> --run <name> [options] --dry-run` | Prepares `runs/<name>/` and prints the host command | CPU |
| host command, then `cellview.py finish <cell> --run <name>` | Renders the views, then writes the sheet, stats and `lights.json` | GPU, then CPU |
| `cellview.py render <cell> --run <name> [options]` | Both of the above in one go | GPU |
| `cellview.py compare <cell> <before> <after>` | Side-by-side images, difference heat maps and light changes | CPU |
| `cellview.py spike` / `spike-report` | Box-room check of the host: start time, frame time, convergence | GPU / CPU |

Run options (`render` and `lights`):

| Option | Meaning |
|---|---|
| `--run NAME` | the run's folder name, e.g. `before`, `after`, `fill0`. A run with images is not overwritten without `--force` |
| `--set Section.Key=value` | edit the plugin ini for this run (repeatable), e.g. `--set Lights.FillLights=0` |
| `--ini FILE` | start from another plugin ini (default: the repo's `FO4RemixPlugin.ini`) |
| `--rtx key=value` | a runtime option, set through the API before the first frame (repeatable) |
| `--mods DIR` | a folder of Remix mods (`DIR/<ModName>/mod.usda`) used for this run |
| `--views view_01,view_03` | render only these cameras |
| `--frames N` | frames per view before the PNG (default 300, plenty; 100 is enough for a quick look) |
| `--size WxH` | default 1280x720 |
| `--exposure EV` / `calibrate` / `auto` | locked exposure in stops, found from the scene, or the runtime's auto exposure (see below) |
| `--mode game` / `reference` | `reference` turns on the runtime's reference accumulation over `--frames` frames |
| `--hour H` | the game hour (default 12): the sun's elevation and rotation as the plugin pushes them, and the colors of window lights and lights with an emittance region |

Cameras: `--camera x,y,z:yaw,pitch[:fov]` or `--camera x,y,z@tx,ty,tz[:fov]`, in game units and axes (the console's
`getpos`). Yaw 0 looks along +Y, 90 along +X; pitch is degrees above the horizon; fov is horizontal (default 80).
`--auto N` picks N views around the brightest light groups, from standpoints inside the cell's shell (geometry above, below and nearly all around) that see the group's lights. Edit `cameras.json` by hand for anything else; every run
copies the cameras it used into its `run.json`.

Exposure: every run locks exposure (`rtx.autoExposure.enabled=False`, `rtx.tonemap.exposureBias=EV`) so the same light
gives the same pixel value in every run, and a brighter light makes a brighter image. The first render of a cell
calibrates it from the scene: the host renders all views at a few exposures and keeps the one that puts the median
pixel of all views near 100 of 255 (`host_report.json`: `calibratedExposure`). `finish` saves it to
`work/<cell>/viewer.json`, and every later run of the cell uses that value. So render and `finish` the "before" run
first, then prepare the "after" run. `--exposure EV` forces a value (the first one given is saved),
`--exposure calibrate` calibrates again for that run only, and `--exposure auto` uses the runtime's auto exposure:
only for a look at absolute brightness, never for a before/after pair.

Shaders: no image is taken before the runtime's shaders are ready. The run's `rtx.conf` copy adds
`rtx.initializer.asyncShaderFinalizing = False` (the runtime finishes its shader prewarm before the first frame), and
the host renders warm-up frames until the runtime's log shows the prewarm finished, its wait screen closed and no
pipeline compiled for 3 s (at most 300 s). A view during which a pipeline compiles is rendered again.

Timing and convergence (ConcordSpeakeasy and the box-room spike on the laptop RTX 5080, warm shader cache): about 20 s
for a run of 4 views at 300 frames, 6.5 ms per frame. The image converges by about 100 frames (PSNR against 1000 frames:
44.6 dB at 30, 50.5 at 100, 50.4 at 300), so 300 frames leave margin. A cold shader cache adds a minute or more to the
first run; the host waits for it (`warmupSeconds` in `host_report.json`).

In short for a light-editing agent: the exposure belongs to the cell and is locked after its first run (ConcordSpeakeasy:
+11.97 stops, in `viewer.json`); keep it for every before/after pair. Delete `viewer.json` only to recalibrate, and
then render the "before" run again too.

## The loop

```
python -B tools/cell_viewer/cellview.py export ConcordSpeakeasy
python -B tools/cell_viewer/cellview.py cameras ConcordSpeakeasy --auto 4
python -B tools/cell_viewer/cellview.py render ConcordSpeakeasy --run before --dry-run     # main session runs the GPU step and finish
# ... edit one input (below) ...
python -B tools/cell_viewer/cellview.py lights ConcordSpeakeasy --run after                # check the decision on the CPU first
python -B tools/cell_viewer/cellview.py render ConcordSpeakeasy --run after --dry-run      # main session runs the GPU step
python -B tools/cell_viewer/cellview.py compare ConcordSpeakeasy before after
```

## Inputs an agent may edit

| Input | Where | How the viewer picks it up |
|---|---|---|
| Plugin settings (`[Lights]` and the rest) | `--set Section.Key=value` on the run | the run's own copy of the ini, read by the plugin's `config.cpp` |
| Fixture rows | `src/fixture_lights_data.inc` (regenerate with `tools/light_placement/generate.py`, or edit a row) | the host rebuilds itself on the next `lights`/`render` |
| Fill-light rows | `src/fill_lights_data.inc` (regenerate with `tools/light_placement/fill_lights.py`, or edit a row) | the host rebuilds itself |
| Light replacements | a `mod.usda` in a mods folder (`DIR/<ModName>/mod.usda`), passed with `--mods DIR` | the runtime matches `light_<key>` prims by the same asset keys the plugin sends (`key` in `lights.json`) |
| Cameras | `work/<cell>/cameras.json` | read by every run |
| Exposure | `work/<cell>/viewer.json` | read by every run without `--exposure` |

Do not edit `host_scene.txt`, `meshes.bin`, `textures.bin` or `scene.json`: run `export` again instead. Table edits are
plugin source: keep them on a branch and say so in the hand-back.

## Outputs to read

In `work/<cell>/runs/<name>/`:

| File | Contents |
|---|---|
| `sheet.png` | the contact sheet: every view at 960x540 in one image, each labeled with its camera. Read this first |
| `view_01.png` ... | the full-size views |
| `lights.json` | every placed light: `status` (`sent none`, `sent fixture`, `sent anchor`, `dropped fill`, `off`), `gate` (why a light is off), `class` (fill pass), `fixture` (`placed`, `attached`, `none`) and `fixtureWhy`, effective `radius`/`fade`/`spot`/`coneFull`, `key` (the `light_<key>` prim name for `mod.usda`), and `emitters`: each Remix light sent with its shape, position (game axes), size, axis, radiance, cone and a relative `flux`. `totals` sums lights, emitters and flux per status |
| `stats.json` | per view: mean, median and 95th-percentile luma (0..255), the share of clipped and near-black pixels, and the sent lights inside the view's frustum |
| `run.json` | the command, ini edits and the effective `[Lights]` section, runtime options, exposure, cameras, table digests, runtime DLL size and date: enough to repeat the run |
| `host_report.json`, `host_log.txt` | runtime start and upload times, frames and seconds per view, the host's messages |
| `logs/remix-dxvk.log` | the runtime's log for the run. Its last line, `err: [55] common device objects were not disposed of.`, comes from the runtime's own shutdown (the host destroys every light, mesh, material and texture it made first) and can be ignored |

`compare` writes `runs/compare_<before>_<after>/`: `compare.png` (per view: before, after and a heat map of the luma
difference on a fixed scale printed on the panel: blurred over 9 pixels so path tracing noise averages out, black below
3 levels, white at 64) and `compare.json` (per view PSNR, mean luma before and after, mean difference, the
share of pixels that changed by more than 4 levels; lights added, removed and changed by position, shape or flux;
totals before and after).

## Light pass helpers

Two CPU tools for the per-cell light pass, so no light transform is ever written by hand.

- `brief.py <cell> --sources <key> [--radius 300]` (or `lightgen.py <cell> --sources <key>`): the source shapes
  within the radius of a light, best first, numbered. Windows first (glass and window models, with the **opening**:
  the part of the glass the room sees through, found with rays), then glowing shapes, signs and screens, glass, lamps
  and fires. Flat ones get a center, a size (width x height, width horizontal), a thickness and the **room normal**:
  the side enclosed by geometry (the room), else the light's side. Tubes get an axis, length and radius. The first
  line after the header gives the free space around the light along the six axes (3000 = open, i.e. outside).
- `brief.py <cell> --sources-all [--top 20] [--run <name>]`: the same for the brightest sent lights without a fixture.
  The supervisor runs it after each render and passes the text on; it is about 3 to 13 lines per light.
- `lightgen.py <cell> --key <key> --from-source <N> [--zero-parent] [--gain G]`: the USD block for source N of that
  light: a RectLight in the window opening (or on the glowing face) facing into the room, a CylinderLight along a
  tube, a small SphereLight in a lamp or fire. The intensity matches the replaced light's flux (times `--gain`), the
  color is the replaced light's.
- `lightgen.py <cell> --key <key> --shape rect|disk|sphere|cylinder --center x,y,z [--normal x,y,z]
  [--size w,h | --radius r [--length l]] [--width-axis x,y,z] [--intensity I|auto] [--gain G] [--color r,g,b]
  [--name N] [--zero-parent]`: the same from world values. All positions and directions are in game units and axes
  (z up, as in the briefs). `--normal` is the side the rect or disk lights; for a cylinder it is the axis.

The output is one `over "light_<key>" { def ... }` block, to paste inside `over "RootNode" { over "lights" { ... } }`.
Two lights under one key go in one `over` block (both `def`s inside it). Each block carries comments: what was asked,
the plugin light it is relative to, and "check:" where the runtime will put it.

What lightgen takes care of (and what went wrong when transforms were written by hand):
- The child's transform is relative to the plugin's light: its position, and for a spot, rect or disk light its
  rotation (the runtime turns local -Z onto the light's direction). lightgen reads the light's shape and direction
  from the newest run's `lights.json` (`--run` picks another), so the parent must be sent in that run.
- Remix space is the game's with X and Y swapped: a rect "facing +X" in the game is not `rotateXYZ` about Y in the
  mod. This was the PickmanGallery01 window bug: the rects faced along the wall, lighting a strip beside the window.
- USD rect, disk and shaped sphere lights emit along local -Z; a rect's width is local X; a cylinder's axis is local X.
- The transform is a full `matrix4d xformOp:transform`, not Euler angles.
- Relative positions keep working when the plugin moves its render origin in game; absolute ones would not.

Text for the light pass guide (copy into lightpass_guide.md in place of the "To place a light on a source" part):

```
Placing a light on a source: never write xformOp values yourself. The supervisor gives you, for each light,
`--sources` output: numbered source shapes near it (windows with their openings, glowing shapes, signs, lamps,
fires) with centers, sizes and the normal that faces into the room, in game units (z up).
- To put a light on source N of light <key>, ask the supervisor for:
  lightgen.py <cell> --key <key> --from-source N --zero-parent [--gain G]
  and paste the block it returns into the mod file unchanged. --zero-parent switches the floating light off.
- For anything --from-source does not fit, ask for:
  lightgen.py <cell> --key <key> --shape rect|disk|sphere|cylinder --center x,y,z --normal x,y,z
      (--size w,h | --radius r [--length l]) [--gain G] [--color r,g,b] --zero-parent
  with values taken from the --sources lines (center, size, room normal; a tube's axis as --normal).
- --gain scales the brightness against the light it replaces (1 = the same total light). Use 0.5 to 2 to taste.
- Two lights under one key: put both `def` blocks inside one `over "light_<key>"` block.
- Removing a light without a replacement stays: over "light_<key>" ( active = false ) { }
```

## Fidelity

What matches the plugin exactly: placed lights' effective values (radius, fade, cone with the reference's overrides,
the engine-state gates), fixture placement for placed fixtures (`kPlaced`) and the fill-light pass, all through the
plugin's code and tables and the run's ini; the Remix light values (`DeriveLightRecord`, `FillLightInfo`).

Known gaps, most important first:

- **Emissive surfaces** come from a Python mirror of the plugin's rules (`geometry.submit` and the material code in
  `export_cell.py`). With no interior ambient, placed lights and glowing meshes are all the light an interior has.
- **Materials are approximate**: diffuse, normal and spec maps as stored, emit color and glow maps, alpha test and
  blend. No metal conversion, spec-gloss extension, texture tints, palettes, glass classification or translucency.
- **Attached fixtures** (a light inside its lamp model) are matched by the Python mirror (`table.match`), not the
  plugin's scene-graph walk. **Engine-list lights** (addon nodes, lights stored in models without a LIGH reference)
  are not sent at all.
- Off-by-default lights stay off, and scripted lights, enable parents and quest state are as authored.
- The sun follows `--hour` as the plugin pushes it; the weather and the rest of the sky are the runtime's defaults
  and `rtx.conf`. Window lights and region colors follow `--hour` too.
- Left out: precombined geometry keys (references are instanced one by one), skinned and additive effect shapes
  (except glow cards, which window panes use: they glow as emissive surfaces),
  particles, decals, loose items whose bases are not loaded (MISC is loaded; ALCH, WEAP, AMMO, ARMO are not),
  actors, water, exteriors.
- A still camera converges better than play, and there is no motion, view model or first-person light.

## Files

| File | Role |
|---|---|
| `cellview.py` | the command line |
| `export_cell.py` | the cell export (uses `tools/light_placement`) |
| `cameras.py` | auto and hand cameras, and the camera vectors the host gets |
| `sheet.py` | contact sheet, stats, `lights.json`, compare |
| `brief.py` | compact text and half-size images of a run or compare for an agent; `--sources` |
| `lightgen.py` | source shapes near a light, and the USD for a light placed on one |
| `variant.py` | a copy of an exported cell with shapes left out and light families scaled or removed (`work/<cell>@<name>`) |
| `windowmod.py` | a mod that moves a family of lights (sun shaft spots) onto the windows they aim at |
| `contrast.py` | lighting contrast numbers for a run's views (range and local contrast in stops) |
| `host/cellview_host.cpp` | the Remix host: hidden window, upload, the plugin's light path, frames, PNGs |
| `host/build_host.bat` | builds the host into `host/out/` |
| `host/shim/f4se/PluginAPI.h` | `_MESSAGE` for `config.cpp`, printed to stdout |
