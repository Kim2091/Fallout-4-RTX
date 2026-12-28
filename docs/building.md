# Building the plugin

You need Visual Studio 2022 with the desktop C++ workload, and the F4SE source for 1.11.191 (F4SE 0.7.7), unpacked as `f4se-0.7.7` beside this folder:

```
some folder/
  Fallout-4-RTX/
  f4se-0.7.7/
```

Then run `build.bat`. The result is `build\Release\FO4RemixPlugin.dll` and `FO4RTX-Reporter.exe`. MinHook is downloaded by CMake. One DLL runs on every game
version in [game-versions.md](game-versions.md): the plugin finds the right addresses at the start.

Copy the DLL over the one of an installed release, in `Data\F4SE\Plugins`. The Remix runtime (`d3d9.dll` and its folders) comes with the release. It is made from
[Remix Plus](https://github.com/RemixPlus/remix-plus).

Tests: `cmake -B build -DFO4REMIX_BUILD_TESTS=ON`, build, then `ctest --test-dir build`.

`FO4RTX-Setup.exe` is separate: [setup-program.md](setup-program.md).
