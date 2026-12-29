<p align="right"><b>Fallout 4 RTX is free. Please support it:</b> <a href="https://ko-fi.com/kim20913944">Ko-fi</a> · <a href="https://www.patreon.com/c/sparkles1/membership">Patreon</a></p>

# Fallout 4 RTX

**Fallout 4 RTX** is a free, open-source mod that renders *Fallout 4* with full path tracing, through [RTX Remix](https://github.com/RemixPlus/remix-plus). Sunlight, lamps, fire and the
sky light the Commonwealth the way light really travels: every shadow, reflection and bounce of light is traced.

> **This is an alpha.** It is heavy to run, it has visual bugs, and it can crash. Back up your game folder and saves first.

![Fallout 4 with path tracing](docs/pictures/gallery.jpg)

- **The whole game is path traced:** sun, moon, every lamp, neon signs and fire, indoors and outdoors, with reflections in water, glass and metal.
- **New plants and objects:** trees, vines, bushes, grass, fences and grates are flat pictures with holes in the game. More than 800 shapes of them are now real models with
  new textures, made from scratch. Nothing is upscaled.
- **Choose the season:** the new plants can look dead like in the game, or like autumn, summer or winter.
- **Real sky, haze and weather:** the game's own weathers and colours, with volumetric clouds, fog that catches the light, rain and snow.
- **Materials that behave:** metal, car paint, glass, cloth and skin react to light like the real thing, taken from the game's own data. So your mods' things get them too.
- **Works with other mods:** the plugin reads what is in the running game. Mesh, texture, quest and weather mods, body mods and other mods' menus are supported.
- **Yours to change:** anyone can replace meshes, materials and lights with [ordinary Remix mods](docs/modding-replacements.md).

## What you need

| | |
|---|---|
| **Game** | Fallout 4 **1.11.240** (Steam) or **1.10.163** (GOG, or Steam rolled back). 1.10.984 should start, but isn't tested. |
| **F4SE** | [The version for your game](https://www.nexusmods.com/fallout4/mods/42147?tab=files): 0.7.9 for 1.11.240, 0.6.23 for 1.10.163 |
| **Graphics card** | RTX 4070 or faster recommended. Slower RTX cards may start with a very low frame rate. AMD and Intel are untested. |
| **System** | Windows 10 or 11 with a current driver |

ENB, ReShade, Community Shaders and other mods that change the renderer don't work with it: [the list](docs/INCOMPATIBLE_MODS.md).

## Install

1. **[Download the setup program (FO4RTX-Setup.exe)](https://github.com/Kim2091/Fallout-4-RTX/releases/latest/download/FO4RTX-Setup.exe)** and put it into an empty folder with 11 GB of free space (not on a FAT32 drive).
2. Start it and pick **Vortex, or a manual install** or **Mod Organizer 2** (needs [Root Builder](https://www.nexusmods.com/skyrimspecialedition/mods/31720)). It downloads the
   five parts of the mod, checks them and makes one zip.
3. Install that zip with your mod manager like any other mod, or extract it into the folder with `Fallout4.exe`. In Vortex, the mod type has to be **Engine Injector**.
4. Start the game through **F4SE**. The first start compiles shaders for a minute or more. Let it finish.

Windows may warn you because the program isn't signed: choose **More info**, then **Run anyway**. You can also download the five parts yourself from the [newest release](https://github.com/Kim2091/Fallout-4-RTX/releases/latest) and extract them into the game
folder, one after the other. The `README.md` in the download has the details, tips for more speed, and the known issues.

**In the game:** **Alt+X** opens the menu with the graphics presets and the upscaler. The mod's own switches are in **Host Settings**, the season too.

## Something is wrong?

Press **F11** when you see it. Then send the newest zip from `rtx-remix\logs\archive\` in your game folder on [Discord](https://discord.gg/aPuP2QpTsX), and write what you saw, where
you were, and which graphics card and processor you have.

## Documentation

| | |
|---|---|
| [CHANGELOG.md](CHANGELOG.md) | What is new in each version |
| [docs/modding-replacements.md](docs/modding-replacements.md) | Replace meshes, materials and lights with Remix mods |
| [docs/mesh-overrides.md](docs/mesh-overrides.md) | The quick way: swap one shape for an `.obj` |
| [docs/materials.md](docs/materials.md) | How the game's materials become path traced ones, and how to change them |
| [docs/LIGHTS.md](docs/LIGHTS.md), [LENSFLARES.md](docs/LENSFLARES.md) | Lights and lens flares |
| [docs/projected-decals.md](docs/projected-decals.md) | Blood, bullet holes, puddles and stains |
| [docs/weather-numos-presets.md](docs/weather-numos-presets.md) | Weathers and sky |
| [docs/INCOMPATIBLE_MODS.md](docs/INCOMPATIBLE_MODS.md), [hook-compat.md](docs/hook-compat.md) | Working with other mods |
| [docs/building.md](docs/building.md) | Build the plugin and the Remix runtime yourself |

## Please support Fallout 4 RTX

Do you enjoy it? Help keep new versions coming:

- **[Ko-fi](https://ko-fi.com/kim20913944)** for a one-time gift
- **[Patreon](https://www.patreon.com/c/sparkles1/membership)** for monthly support

No money to spare? A star on GitHub, or showing somebody your pictures, helps too. Thank you!

## Taking part

Bug reports, fixes and new models are welcome: [CONTRIBUTING.md](CONTRIBUTING.md).

## Credits

- **[Kim2091](https://github.com/Kim2091)**: Fallout 4 RTX
- **[Kralich](https://github.com/Kralich)**: early work on faces, eyes, merged buildings and first-person models
- [Remix Plus](https://github.com/RemixPlus/remix-plus) and NVIDIA's [RTX Remix](https://github.com/NVIDIAGameWorks/rtx-remix): the path tracer
- [F4SE](https://f4se.silverlock.org/) by ianpatt, behippo and purple
- The trees were grown with [TreeSong](https://github.com/Kim2091/TreeSong), the textures made with [Patina](https://github.com/Kim2091/patina-toolset)
- Libraries: [THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md)

## Licence

The code is under the [GPL 3](LICENSE), with an [additional permission](LICENSE-EXCEPTION.md) to combine it with the game, F4SE and Remix. Whoever publishes a changed version has to
publish its source code too. The new models and textures in the release have [their own terms](ASSETS-LICENSE.md): free to use here, please don't re-upload them.

You need your own copy of Fallout 4. This project is not made or approved by Bethesda or NVIDIA. Fallout is a trademark of its owner.
