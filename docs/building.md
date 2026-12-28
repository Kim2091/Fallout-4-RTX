# Building the mod

The mod has two parts, the plugin (this repository) and the Remix runtime (the `runtime/` submodule). You can build either one alone.

## The plugin

You need Visual Studio 2022 with the desktop C++ workload, and the F4SE source for 1.11.191 (F4SE 0.7.7), unpacked as `f4se-0.7.7` beside this folder:

```
some folder/
  Fallout-4-RTX/
  f4se-0.7.7/
```

Then run `build.bat`. The result is `build\Release\FO4RemixPlugin.dll` and `FO4RTX-Reporter.exe`. MinHook is downloaded by CMake. One DLL runs on every game
version in [game-versions.md](game-versions.md): the plugin finds the right addresses at the start.

Copy the DLL over the one of an installed release, in `Data\F4SE\Plugins`. You do not need the submodule for this.

Tests: `cmake -B build -DFO4REMIX_BUILD_TESTS=ON`, build, then `ctest --test-dir build`.

## The Remix runtime

`runtime/` points to the exact source of the `d3d9.dll` in the release that belongs to this commit: branch `fo4/dev` of
[Kim2091/dxvk-remix](https://github.com/Kim2091/dxvk-remix/tree/fo4/dev), a version of [Remix Plus](https://github.com/RemixPlus/remix-plus) with the changes
Fallout 4 needs. Remix Plus itself does not have all of them yet, so the plugin may miss things with a runtime built from there. Get it with

```
git submodule update --init --recursive
```

It is a large download. `runtime/README.md` says how to build it. The runtime has to be built with `-Denable_d3d11=true -Denable_dxgi=true`. The releases are built on Linux with
`runtime/scripts/build-linux.sh`. Copy the new `d3d9.dll` over the one of an installed release, and `d3d11.dll` and `dxgi.dll` with it (from `src/d3d11` and
`src/dxgi` in the build folder). The runtime has its own licences: `runtime/LICENSE`,
`runtime/LICENSE-MIT` and `runtime/ThirdPartyLicenses.txt`.

## The setup program

`FO4RTX-Setup.exe` is separate: [setup-program.md](setup-program.md).
