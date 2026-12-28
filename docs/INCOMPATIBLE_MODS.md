# Mods that do not work with FO4 RTX

Remix replaces Fallout 4's renderer: the game's Direct3D 11 device is the one
the path tracer renders with, and the game's own raster passes are switched
off. Mods that replace, wrap or post-process that renderer have nothing left to
work on, or get in the way of the device Remix uses.

The plugin only warns about these. It writes a `[Problem]` line to
`FO4RemixPlugin.log`, shows it in the problem notice, and lists the mod under
`incompatible` in `session.json` and `[Known incompatible]` in
`loadorder.txt`. It never turns a mod off. The list lives in
`src/report/fault_report.cpp` (`kIncompatible`). It matches a DLL's file name
(and, where noted, only when the DLL is loaded from the game folder) or the
ProductName in its version resource.

| Mod | Why | Symptom |
|---|---|---|
| ENBSeries (`d3d11.dll` in the game folder, ProductName "ENBSeries") | Wraps the game's Direct3D 11 device and adds its own post-processing to the raster frame. Remix renders through the same device, and the raster frame it post-processes is switched off. | Crash at startup or on the first frame, a black or frozen image, or ENB effects drawn over the Remix image in the wrong place. |
| Any other Direct3D 11 proxy (`d3d11.dll` in the game folder) | Same as ENB: a DLL in front of the system `d3d11.dll` wraps the device Remix uses. | As above. |
| ReShade (`dxgi.dll` or `d3d11.dll`, ProductName "ReShade") | Hooks the swap chain and the device to post-process the raster frame, which Remix replaces. | ReShade effects run on a frame that no longer exists, stutter, or a crash when Remix presents. |
| Any other DXGI proxy (`dxgi.dll` in the game folder) | Wraps the swap chain Remix presents through. | Crash or black screen at the first Present, broken frame generation. |
| Community Shaders and its forks (`CommunityShaders.dll`, ProductName "Community Shaders") | Replaces the game's shaders and lighting passes, which Remix switches off and replaces with path tracing. | Its settings do nothing, or a crash when it patches shaders Remix does not run. |
