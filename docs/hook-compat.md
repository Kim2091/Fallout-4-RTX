# Hook compatibility

Other mods hook the same code the plugin does: F4SE plugins (Buffout 4,
CrashLoggerAE, Community Shaders forks, address-library mods), overlays that
hook Present (Steam, RTSS, Discord, ReShade) and DLL or ASI mods. They may
load before or after the plugin. The rule:

**Every hook the plugin puts on code it does not own goes through
`src/hook_chain`.** No feature calls MinHook, writes a jump or compares
prologue bytes on its own. HookChain decides from the bytes found at the site,
never from a module's name.

## What a site can hold

HookChain reads a function entry first and puts it in one of three states.

| State | Engine entry (address table) | Function outside the table (D3D11, DXGI, the OS) |
|---|---|---|
| **Vanilla** | the bytes the startup check expects for the running version (`GameAddr::ExpectedBytes`, game_addresses.h) | anything that is not a detour |
| **Chained** | another module's detour into executable code (below) | the same |
| **Foreign** | anything else: a partial overwrite, a patch inside the prologue, a jump into memory that is not code | never: the function's own bytes are not known |

The detour forms (`src/hook_forms.h`, x64):

- `E9 rel32`
- `FF 25 disp32`: `jmp [rip+disp32]`
- `48 B8 imm64 ; FF E0`: `mov rax, imm64 ; jmp rax`
- `49 BB imm64 ; 41 FF E3`: `mov r11, imm64 ; jmp r11`
- `68 imm32 ; C3`: `push imm32 ; ret` (sign-extended, so only targets below 2 GB)
- `68 imm32 ; C7 44 24 04 imm32 ; C3`: `push lo ; mov [rsp+4], hi ; ret`
- `E8 rel32` into another module (a call into the function's own module is
  its own code)
- `EB rel8` to one of the long forms above (a hot-patch jump)

What happens in each state:

- **Vanilla:** the plugin hooks it. No log line beyond the feature's own.
- **Chained:** the plugin hooks in front of the other module. Its detour runs
  first, then the other module's, then the function. MinHook builds the
  trampoline from what is there: a leading `E9` or `E8` becomes an absolute
  jump or call to the same target, a `jmp [rip]` keeps reading the same
  pointer (its displacement is recomputed; HookChain checks the trampoline
  still reads the other module's pointer and refuses the site if it does
  not), and the `mov`/`push` forms are copied whole, so their jump stays
  intact after the plugin's 5 bytes. One INFO line names the other module.
- **Foreign:** nothing is written. One WARN line shows the bytes, and the
  feature that needed the hook stays off. The feature is named in a
  `[Problem] ... feature-off` line (`Report::FaultReport`, the runtime's
  problem notice).

A recognised detour MinHook still cannot chain (a hot-patch `EB` leaves it
too few bytes) is logged as "not hooked" with MinHook's status, and the
feature stays off the same way.

### x64 notes

- MinHook allocates its trampoline and relay within 1 GB of the target, so
  its `E9 rel32` and the RIP-relative operands it moves out of the prologue
  stay in range. The plugin's own write is MinHook's `E9 rel32` to that
  relay, which jumps to the plugin's detour.
- A chained `jmp [rip]` whose pointer slot is more than 2 GB from MinHook's
  trampoline would get a truncated displacement; the trampoline check above
  catches it.
- RIP-relative instructions in a vanilla prologue (for example `mov rax, [rip+x]`)
  are moved by MinHook.

### The startup check

`GameAddr::Init` (game_addresses.cpp) compares every Function entry's bytes at
load. A Function entry that starts with one of the detour forms into
executable code passes with an `[AddrCheck] ... starts with another module's
...; accepted` line, whichever feature it belongs to. Anything else fails the
feature, as before. HookChain reads the site again when it hooks it, since a
mod may patch it between the check and the hook.

## Hooks added after the plugin

The plugin's writes stay in MinHook's standard form, a plain `E9 rel32` at the
entry, so a module that hooks later finds a jump it can chain from.

Every hooked site is tracked. At the first Present and every 600 frames,
`HookChain::OnPresent` checks each one. When another module replaced the
plugin's jump, one line names the module: INFO when the site now leads into
executable code (the module chained in front of the plugin, or replaced its
hook), WARN when it holds anything else. Nothing is ever written back, and no
hook is ever removed: a module that chained after the plugin keeps a pointer
into the plugin's trampoline. `PresentHook::Uninstall` leaves the hooks in
place.

## Vtable slots

The plugin writes no vtable slot. D3D11 and DXGI hooks read the function
pointer from the object's vtable and hook that function's entry, so a module
that replaced the slot (an overlay's wrapper) is hooked in its own code and
calls on as before, and a module that detoured the entry is chained. Every
call to the original goes through the trampoline, never to a fixed address.

## Byte patches

The plugin has none. Engine data it changes is read before it is written.

## Integrity report

The first Present, and every check that finds a change, logs one line per
site (an example):

```
[HookChain] integrity: 31 sites: 29 ours, 2 chained after another module, 0 changed after us, 0 not hooked
[HookChain]   GameSide   Godrays_ApplyLighting (Fallout4.exe+0x2212AB0): ours
[HookChain]   Present    IDXGISwapChain::Present (dxgi.dll+0x1830): ours, chained after GameOverlayRenderer64.dll
```

Labels:

| Label | Meaning |
|---|---|
| `ours` | the plugin's hook, in front of the function |
| `ours, chained after X` | the plugin's hook, in front of module X's detour |
| `patched after us by X` | module X replaced the plugin's jump with its own; the plugin's detour runs only if X calls what it replaced |
| `overwritten after us [bytes]` | the plugin's jump was replaced by something that is not a jump (for example a mod writing the original bytes back) |
| `foreign [bytes], left alone` | another module's code the plugin does not recognise; its feature is off |
| `not hooked: ...` | MinHook could not hook it; its feature is off |

A module's name is what holds the jump's target; memory outside any module is
followed through up to four jumps (a relay, a stub) to the module they lead
to, and reads `allocated memory` when they lead to none.

## Sites

| File | Site | Off when it cannot be hooked |
|---|---|---|
| semantic_capture.cpp | BSLightingShaderProperty_GetRenderPasses | lit-geometry capture (the world scene) |
| semantic_capture.cpp | BSWaterShaderProperty_GetRenderPasses | [Water] water capture |
| semantic_capture.cpp | BSEffectShaderProperty_GetRenderPasses | [Effects] effect capture |
| semantic_capture.cpp | BSGeometry_Dtor | [SemanticCapture] EngineLifetime (TTL lifetime stays) |
| bs_extraction.cpp | FaceCustomization_Finish | [Materials] FaceGenRuntimeTextures completion signal |
| game_side_patches.cpp | BSShadowDirectionalLight_Setup | [GameSide] SkipSunShadows |
| game_side_patches.cpp | BSShadowParabolicLight_Setup, BSShadowFrustumLight_Setup | [GameSide] SkipLocalShadows (point / spot lights) |
| game_side_patches.cpp | Godrays_ApplyLighting | [GameSide] SkipGodraysApply |
| game_side_patches.cpp | SetRainQueryThisFrame, Precipitation_RenderOcclusionMap | [GameSide] SkipRainRoofMap |
| game_side_patches.cpp | Renderer_DeferredDecals | [GameSide] SkipDecalPass |
| game_side_patches.cpp | Imagespace_SAO, Imagespace_HBAO | [GameSide] SkipAmbientOcclusion |
| game_side_patches.cpp | PreCulledObjects_Register, PreCulledObjects_Get3DForID | [GameSide] FastVisibleLookup |
| game_side_patches.cpp | TextureArray_UploadSlice | [GameSide] GuardTextureArrayUploads |
| interface3d_capture.cpp | Interface3D_MainScreenRender | [Overlay] Interface3DCapture (Power Armor HUD) |
| raster_suppress.cpp | ScaleformHalA/B_BeginScene + EndScene (each pair checked first) | [Performance] RasterSuppressFailSafe UI scope, per HAL |
| raster_suppress.cpp | context OMSetRenderTargetsAndUnorderedAccessViews, Dispatch, DispatchIndirect, ExecuteCommandList | render-target tracking for UAV binds, SuppressGameCompute, the command-list count |
| draw_capture.cpp | context DrawIndexedInstanced + DrawIndexed | merge-instanced draw capture and indexed-draw raster suppression |
| draw_capture.cpp | context IASetIndexBuffer, DrawInstanced, DrawIndexedInstancedIndirect, Draw, DrawAuto, DrawInstancedIndirect, Begin, End, VS/PS/CSSetShaderResources | each one's suppression, count or tracking |
| present_hook.cpp | IDXGISwapChain::Present | the whole plugin (no frame hook) |
| present_hook.cpp | context OMSetRenderTargets, ClearRenderTargetView | UI render-target detection, clear tracking |
| crash_diag.cpp | ExitProcess, TerminateProcess, RtlExitUserProcess, NtTerminateProcess | [CrashDiag] exit-call breadcrumbs |
| report/crash_log.cpp | UnhandledExceptionFilter | [SessionReport] CrashLog |

Engine entries come from the address table (game_addresses.h and the
per-version tables), so their vanilla bytes follow the running game version.

## Testing

`tests/hook_chain/build_test.bat` builds a standalone x64 test of HookChain
against stand-in functions that already carry each detour form, and runs it
(`--no-run` only builds). It is not part of the plugin.

In game, `[Diagnostics] HookChainTest` makes one address-table site
(`HookChainTestSite`, default `Godrays_ApplyLighting`) look as if another mod
hooked it (src/hook_chain_probe.h):

| Mode | What it writes | What to see in FO4RemixPlugin.log |
|---|---|---|
| 1 | an `E9` detour, before the plugin hooks | an INFO "starts with a jmp rel32 ... goes in front" line; the report says `ours, chained after allocated memory`; `[HookChainTest] ... ran N times` grows |
| 2 | a `jmp [rip]` detour, before | the same with `jmp [rip]` |
| 3 | `push rax ; mov rax ; xchg [rsp], rax ; ret`, before | a WARN "leaves it alone" line, `[Problem] ... feature-off [GameSide] SkipGodraysApply ...`, the report says `foreign`; the game keeps running through the test detour |
| 4 | an `E9` detour in front of the plugin's hook at the 300th frame | at frame 600 an INFO "now leads to ... patched it after the plugin" line; the report, logged again, reads `patched after us by allocated memory` |

The test detour counts its calls and continues into the code it replaced. Mode
4 writes on the render thread; use a site the render thread calls.
