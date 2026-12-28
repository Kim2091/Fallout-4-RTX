# Supporting a new Fallout 4 patch

The plugin finds every Fallout4.exe address through one table
(`src/game_addresses.h`, 1.11.191) plus a generated file with one block per
other game version (`src/game_addresses_versions.h`). At startup
`GameAddr::Init()` reads the exe's file version and takes the addresses from,
in this order:

1. the built-in table for that version;
2. an address file `Data\F4SE\Plugins\FO4Remix\addresses-<a>-<b>-<c>.txt`
   (for a patch this DLL was not built with; no rebuild needed);
3. byte signatures, one per entry, searched in `.text`.

Whatever the source, every entry is still checked (prologue bytes, RTTI name,
or a writable section) before anything is hooked. A failing entry turns off
its feature. A failing Core entry stops the plugin loading. The result is in
the log (`[AddrCheck]`) and in the Remix menu under Host Settings > Address
check, which also shows the detected version and the source.

The DLL declares signature-based address independence to F4SE 0.7.x
(`F4SEPlugin_Version`), so any 0.7 build loads it, and exports
`F4SEPlugin_Query` for F4SE 0.6.x (the pre-Next-Gen runtimes, which ignore
`F4SEPlugin_Version`). Either way the address check above decides what runs.

Built-in tables: 1.11.191 (anchor), 1.11.240, 1.10.984 (mapped from 1.11.240; see "1.10.984" below),
1.10.163 (pre-Next-Gen, mapped
from 1.11.240 plus hand pins; see "GOG GOTY = 1.10.163" below). Supported for players: 1.11.240 and 1.10.163; 1.10.984 ships in alpha-1.3.4
for its first tests.
1.11.191 stays as the anchor and still loads, but is no longer tested. 1.10.984 is mapped but has not been run in the
game yet.

No address is outside the table. Until 2026-12-22 four were kept by version in
`src/imagespace_bridge.cpp` and `src/report/crash_log.cpp`; they are three features
now, so one failing leaves the other two on:

- **ImageSpace**: `ImageSpaceManager` (F4SE's `g_imageSpaceManager`). Without it the
  game's screen effects, colour grading and colour tables stay off. The fields the
  plugin reads behind it (+0x80 to +0x10C, the colour-table block at +0x130 to +0x15F)
  are used at the same offsets and equally often by the game's code in 1.10.163,
  1.10.984 and 1.11.240.
- **RadialBlur**: `RadialBlur_ShouldDraw`, the game's own test before it draws its
  radial blur. The plugin only reads the two flags it tests, after checking all its
  43 bytes and that it reads the same manager. Without it the strength alone decides.
- **QuitFault**: `QuitFault_Read` and `QuitFault_Global`, the game's own fault on quit,
  which the crash log treats as a normal exit. The fault itself was only seen on
  1.11.240; the other versions have the same code.

On 1.11.191 the three are not available, as before (F4SE 0.7.7 has the manager at
0x3E47AF0, but its fields were never checked there). On a version without a table they
can be found by signature like every other entry.

The loading-screen fade (`src/loading_fade.cpp`, `[Effects] LoadingFade`) uses no
fixed address: it finds the game's `BSTGlobalEvent::EventSource<FaderMenuDisplayState>`
at run time through its MSVC RTTI type name (type name, then its object locator,
vtable, and the one object in `.data` with that vtable) and listens to it. Checked
offline against 1.11.240 (`[LoadFade] following the game's fade ...` in the log). On a
version without that class, or if the scan finds more than one candidate, the log says
so and the plugin's own timed fade stands in.

The workshop highlight (`src/workshop_highlight.cpp`) relies on one render-target id, 0x0F, read through the FaceGen
feature's two render-target tables. Found in the code of 1.11.240 and 1.10.984; on 1.10.163 it rests on the neighbouring ids (0x10-0x12)
and the highlight shader (byte-identical) being the same (written when only Steam's encrypted 1.10.163 exe was here;
the GOG exe in `reference/fo4-exe-1.10.163` has readable code). It checks
itself while running: no highlight pass reading that target means it turns off (`[WorkshopHighlight]` in the log).

## Adding a version

You need Python with `pefile` and `capstone`, the new Fallout4.exe, and the
exe of a version the table already knows. The newest known version is the
best base: the fewer changes between the two, the more entries come out
`exact` or `moved`.

```
python tools/add_game_version.py "<new>\Fallout4.exe" --base-exe "<known>\Fallout4.exe" --report report.md
```

It indexes and matches both exes (about 30 s, cached in
`tools/game_versions/.cache`), maps every entry, checks it, writes
`src/game_addresses_versions.h` and prints the report. Then:

1. Read the report's **NEEDS A HUMAN** section (see below). If it says
   "Nothing flagged", go on.
2. `python tools/add_game_version.py --verify <every known Fallout4.exe>`:
   offline replay of the startup check for each exe, and every signature must
   resolve. It should end with `0 problems`.
3. Rebuild (`build.bat`) and commit the generated file with the report's
   summary in the message.
4. In game: install the F4SE build for that patch, deploy the plugin, start a
   save. In `FO4RemixPlugin.log` the `[AddrCheck]` lines should say
   `Fallout4.exe <version>, built-in table (mapped from <base>)` and
   `27/27 features pass`. Then check
   one thing per feature you care about:
   lit geometry and water render (Capture, Water), particles (Effects), face
   generation on an NPC (FaceGen), shadows and godrays skips (GameSide keys,
   ShadowFlag), the in-memory overrides ([GameSideOverrides] keys: IniOverrides,
   FocusLimit),
   the Power Armor HUD (Interface3D), the mouse cursor in the Pip-Boy
   (ScreenMenu), weather and moon (Weather), a loading
   screen reset (Menus), a terminal and the Power Armor Pip-Boy on their screen
   meshes (MenuProj), the `[Elide]` counters with `[Experimental]
   ElideRetainedStatics=1` (StaticElision), the `[MeshLod]` lines (MeshLod: "table matches the
   game's settings", then "applied"), an explosion's or a hit's screen effect and the
   scene's colours (ImageSpace: `[ImageSpace] publishing ...`, no `[ColourTables] SKIP`), a
   scope or V.A.T.S. (RadialBlur: `[ImageSpace] radial blur follows the game's predicate`), and
   a normal quit that the next start does not report as a crash (QuitFault).
5. MenuProj also reads Interface3D::Renderer fields
   (`src/layout/interface3d_renderer.h`) that only `ScreenFieldsKnown()`
   vouches for, by game version. For a new version, check them as in
   "1.11.240: menu screen projector offsets" below and add the version there;
   until then the projector logs `[MenuProj] SKIP` and menus on screen meshes
   show as a centered panel.

A feature whose entries are 0 for the running version (not mapped for it yet)
is not a problem the player can fix, so it raises no problem notice. The log
says `[AddrCheck] <entry> (feature <F>) has no address for game <version>` and
`<F> off: not available on Fallout 4 <version> yet (...); <what the player gets
instead>`, the Address check row says `not available on <version> yet: ...`,
and `session.json` lists it under `features_unavailable`. A feature whose bytes
or RTTI name do not match is a `MISMATCH`, raises the `feature-off` notice
("most likely because another mod patched it") and is listed under
`features_off`. RadialBlur and QuitFault only read the game and are hardly
missed, so a mismatch there is logged and listed but raises no notice.

Options:

- `--base 1.11.240`: map from another known version than the newest.
- `--address-file <dir>`: also write `addresses-<a>-<b>-<c>.txt`. Copy it to
  `Data\F4SE\Plugins\FO4Remix\` to run a released DLL on the new patch without
  a rebuild. The file is ignored when the DLL has a built-in table for that
  version.
- `--no-table`: only the report and the address file; the generated header is
  not touched.
- `--accept-changed`: also write Data entries graded `changed` (see below).
- `--addrlib-bin <version-1-11-191-0.bin>`: refresh the informational 1.11.191
  Address Library IDs.
- `--fill-signatures <Next-Gen exe> [...]` (on its own, no mapping): looks for
  a signature for every entry that has none; each must match once in every exe
  given and land on that exe's table RVA. For entries added or pinned without
  one, or when the exe a signature was first made against is gone.
- `--add-pinned <exe> [...]` (on its own, no mapping): writes the pinned entries a
  version has no RVA for yet into its existing block and leaves everything else as it
  is. For an entry added later when a full rerun is not possible: 1.11.240 was mapped
  from the 1.11.191 exe, which is gone.

A table entry added later (new hook) needs its 1.11.191 RVA in
`game_addresses.h`. Then rerun the script for each newer version in order, so
each block gets the new row, e.g. 1.11.240 from 1.11.191 first.

Entries added after the 1.11.191 exe was dropped (the MeshLod rows, 2026-12-19, and
ImageSpace, RadialBlur and QuitFault, 2026-12-22)
have RVA 0 in `game_addresses.h`, so their feature is unavailable on 1.11.191,
and that column's expected bytes are 1.11.240's. Their 1.11.240 and 1.10.163
rows are pinned (`pins-1-11-240.txt`, `pins-1-10-163.txt`) with the evidence,
so a rerun of the script keeps them; `--fill-signatures` against the 1.11.240
exe made their signatures, and `--verify` checks them on both exes.

## Report grades

Per entry, from the base version to the new one:

- **exact**: the containing function is byte-identical. For data, the same
  RVA. The RVA itself can still have moved.
- **moved**: identical code once rip-relative displacements and call/jump
  targets are masked, so only addresses changed. For a global, every
  identical referencing instruction pair agrees on one new address.
- **changed**: a counterpart was found but its code differs, the data votes
  disagree, or the address was only inferred from its neighbours. A human
  should look. Functions and vtables are still written, because the startup
  check guards them. Data entries are written as RVA 0 (feature off) unless
  `--accept-changed`, since only a section check guards a global.
- **not found**: no counterpart. Written as RVA 0, so the feature is off.
- **pinned**: mapped by hand in `tools/game_versions/pins-<a>-<b>-<c>.txt`
  (name, RVA, evidence per line), which the script reads whenever it maps that
  version. Written as given, Data included; where the checked bytes differ in
  code (a recompiled prologue) the pinned site's own bytes become that
  version's override. Still checked like every other entry, and a failing
  check is flagged. Use it when the matcher cannot pair a build, and write the
  evidence down (vtable slot, F4SE's address, the only user of a string...).

Signatures cover the Next-Gen lineage (1.10.980 and later), since an unknown
version is a future patch. Since 2026-12-22 every one is checked on 1.10.984 and
1.11.240 (before that `DataHandlerSingleton` and `MainHeap`, both Core, did not
match on 1.10.984; their patterns were replaced). Mapping a pre-Next-Gen version leaves the
signatures untouched, and `--verify` lists a signature that does not resolve
on a pre-Next-Gen exe as `n/a`, not as a problem.

The other flags in **NEEDS A HUMAN**:

- *expected bytes differ in code*: the checked prologue changed beyond
  displacements. That feature stays off until someone checks the function
  and updates its row in `game_addresses.h`. When only displacements differ,
  the script stores the new bytes as that version's override itself, and that
  is not flagged.
- *no signature*: the entry has no byte pattern that is unique in both exes.
  This only matters for the unknown-version fallback. A function split into
  .pdata chunks (shrink-wrapped prologue) is searched across the chunks that
  follow it directly. Two entries have none on purpose (2026-12-19):
  `SetShadowsEnabledThisFrame` is 7 bytes, `mov [global], cl; ret`, of which 3
  are fixed and the same in 5 places; `IniPrefSettingCollection` is only
  referenced inside its getter, which is identical (addresses masked) to two
  other collection getters. An unknown version runs without those two features.
  `RenderPassList_Clear` got one on 2026-12-19 (`--fill-signatures`, checked on
  1.11.240 only, since the 1.11.191 exe is not at hand; 191's copy is byte
  for byte the same function).
- *struct* rows (struct risk): for each engine class the plugin reads, the
  vtable count, slot count and slot targets, the code of its constructors and
  destructors, and the allocation sizes before construction. **LOW** means
  all of these are unchanged. **CHECK** means the layout may have moved: the
  offsets in `src/layout/` need a look before trusting that class's reads.
  The hook for per-version offsets is described at the top of
  `game_addresses.h`.
- *vtable slot* rows: the vtable slots the plugin assumes, for example
  GetRenderPasses at 43 and shadow Setup at +0x70. The new slot must hold the
  matched function.

## 1.10.984 (Steam, May 2024)

The Next-Gen hotfix between 1.10.980 and the 1.11 series, mapped offline on
2026-12-22. **Not run in the game yet.** Steam's exe is encrypted on disk
(`.text` is unreadable, unlike 1.11.240's), so the tool was given an unpacked
copy. That copy has the same build stamp (0x6632E5C3), section addresses and
sizes as Steam's exe, and every section but `.text` is byte for byte the same,
so its RVAs are the running game's. Neither the tool nor the plugin looks at the
exe's size or a hash of it. An unpacked exe can have leftovers after its section
names (`.rdatapr`); the tool accepts those.

**Table.** From 1.11.240: 5 entries exact, 63 moved, 1 pinned
(`pins-1-10-984.txt`), 69/69 checks pass, 27/27 features. A run from 1.10.163
(when the table had 65 entries) found 37 by itself (another compiler) and all 37 land
on the same address. F4SE 0.7.2's source (made for 1.10.984) hardcodes 13 of the entries, all
at the same address.

**Struct layouts: every one the plugin reads is the same as 1.11.240's.** Struct
risk is LOW for every class it checks and all vtable slots hold. F4SE has separate
flags for the 1.10.980 and the 1.11.137 layout, so the whole program was searched
for moved fields as well: 189,738 of 1.11.240's 218,102 functions have identical
code in 1.10.984, struct offsets included. Fields did move elsewhere:

| moved | 1.10.984 | 1.11.240 | read by the plugin |
|---|---|---|---|
| file stream (BSResource) reference count | +0x0C | +0x10 | no |
| texture header record behind `BSRenderData` +0x18: mip count / first record | +0x05 / +0x08 | +0x06 / +0x0C | no (only +0x00 and +0x08 of `BSRenderData`, and its count at +0x34, which are the same) |
| `UI`, past +0x208 | e.g. +0x248 | +0x258 | no (the plugin reads the menu event source and the pause count +0x1E0: used at the same 58 places in both) |

`RenderTargetManager::SlotTable()` is 0xDF4 (the same 6 indexed uses in both exes,
none of 0xDC4). `ScreenFieldsKnown()` accepts 1.10.984: of the 229 .pdata entries of
the Interface3D code 228 are identical, among them the main-screen render, the
screen-shape tag and both screen passes; the last one (0x9E8430, sets the UI cameras
up) lacks 1.11.240's extra branch for wide screens and writes the same fields.
Pick_ScreenUV, WindowPointToRay and the face-customization finish are identical too.

**ImageSpace, RadialBlur, QuitFault.** The matcher found all four addresses by itself:

| entry | 1.10.984 | evidence |
|---|---|---|
| ImageSpaceManager | 0x03CA2BA0 | F4SE 0.7.2's `g_imageSpaceManager`; all 249 references in identical code agree |
| RadialBlur_ShouldDraw | 0x020DA8C0 | the same 43 bytes, reads that manager's +0xF0 and the value of the setting 0x02D277E0, named bDoRadialBlur:Imagespace |
| QuitFault_Read / QuitFault_Global | 0x004770D3 / 0x02E68DE0 | function 0x477020 identical to 1.11.240's 0x4CB1C0; the global is loaded by the instruction before the read, and all 27 references to it agree |

The colour-table block is proven as well: the game's own pass (0x204D200, vtable slot 7 of
`BSImagespaceShaderGammaCorrectLUT`, 313 instructions identical to 1.11.240's 0x21AA3A0) reads
the four weights at +0x150 to +0x15C and the four textures at +0x180 to +0x198.

**Workshop highlight.** Same target 0x0F: the function that draws the aimed-at object alone
(0x3259B0, 1.11.240 0x37A0E0) is identical in all its five parts and binds target 0x0F twice,
and so is the one that sets the outline's colour (0x207E740, 1.11.240 0x21DB8E0).

**Found at run time.** The loading-screen fade's event source (vtable 0x0233DCD0) and
the tree wind code (`BSDFPrePassShader` slot 7, 0x020A83A0, identical) are where the
plugin's own searches look for them.

**F4SE.** 1.10.984 needs F4SE **0.7.2**. It accepts a plugin that declares the
1.10.980 struct layout or lists the version in `compatibleVersions`; the table's
versions are that list (`src/main.cpp`), so the new block is all it takes. F4SE
0.7.7 (1.11.191; read from its source) ignores the list for this plugin, and 0.6.23
only calls `F4SEPlugin_Query`, so nothing changes for them. A DLL without the 1.10.984 block is refused by 0.7.2
("disabled, incompatible with current version of the game").

**1.10.980** is not mapped (no exe at hand). It runs F4SE 0.7.0 or 0.7.1, which
refuse the plugin until 1.10.980 has its own block.

## 1.11.240: menu screen projector offsets

The MenuProj entries for 1.11.240 come from `add_game_version.py` (base
1.11.191, 2026-11-13): all 8 `moved`, checks pass, signatures generated, and
they agree with the `FOr4/addrlib` 191 -> 240 ID map. `--verify` on both exes:
54 entries, 54 signatures resolve, 0 problems.

The struct offsets the projector and the Interface3D capture read were checked
on the code that uses them. Every function below, and each of its .pdata chunks,
is paired by the matcher with a 1.11.240 function whose normalized code (only
rip-relative and call/jump targets masked; struct displacements kept) is
identical, so each offset is the same in 1.11.240. Addresses are RVAs,
1.11.191 -> 1.11.240.

| field | offset | evidence (1.11.191 instruction) | function, 191 -> 240 |
|---|---|---|---|
| Renderer kUseFarCamera / kCameraNative / kCameraNativeFar | 0x58 / 0x1B0 / 0x1B8 | `cmp byte [rdi+58h],0; mov eax,1B8h; mov ecx,1B0h; cmove eax,ecx; mov r9,[rax+rdi]` (a3d3d8) | main-screen render a3d100 -> a3d450 (7 chunks) |
| Renderer kMode | 0x60 | `mov eax,[rdi+60h]; add eax,-2; cmp eax,1` (a3d2ed, a3d373) | main-screen render |
| Renderer kMainGeometry | 0x80 | `cmp qword [rcx+80h],0` (a3d10a), `mov rdx,[rdi+80h]` (a3d400) | main-screen render |
| Renderer kName | 0x208 | `lea rdx,[rdi+208h]` into a call on the UI singleton (a3d3bc) | main-screen render |
| Renderer kSizeClass | 0x68 | `mov ebx,[rbp+68h]` (a3bc62) | TagScreenShape a3b9c0 -> a3bd10 (3 chunks) |
| Renderer kScreenShapes / kScreenShapeCount | 0x90 / 0xA0 | `lea rbx,[rbp+90h]`, `mov r10d,[rbx+10h]`, append (a3bba4) | TagScreenShape |
| Renderer kScreenGeometryMode / kScreenGeometry | 0x6C / 0x78 | `cmp dword [rcx+6Ch],1; mov rcx,[rcx+78h]` (a3a35c), `mov eax,[r14+6Ch]; mov rbx,[r14+78h]` (a3ccaa) | a3a350 -> a3a6a0, a3cae0 -> a3ce30 |
| Interface3D code as a whole | | all 229 .pdata entries in a38000-a42000 identical | |
| MenuCursor kCursorX / kCursorY | 0x24 / 0x28 | `mov rax,[MenuCursor]; mov r8d,[rax+28h]; mov edx,[rax+24h]; call WindowPointToRay` (1087559) | Pick_ScreenUV 1087440 -> 1087930 (7 chunks) |
| UiBufferSize, PickScreenUV, PickHit, PickTargetGeometry | globals | the 240 function reads / writes 3D87220/24, 2F3B920/24 (miss 0x800000), 3313680, 3313688 | Pick_ScreenUV |
| NiCamera world rotate / translate | 0x70-0x98 / 0xA0-0xA8 | `movss xmm0,[rbx+70h]` ... `addss xmm5,[rbx+0A0h]` | WindowPointToRay 16d0ca0 -> 16d11c0 (4 chunks) |
| NiCamera kFrustum left..bottom, kFrustumOrtho, kPort | 0x160-0x16C, 0x178, 0x184-0x190 | `movss xmm1,[rcx+160h]`, `cmp byte [rbx+178h],0`, `movss xmm2,[rcx+184h]` | WindowPointToRay |
| NiCamera frustum near / far | 0x170 / 0x174 | ctor `mov dword [rdi+170h],3F800000h; mov dword [rdi+174h],40000000h` (16d0565) | 16d0510 -> 16d0a30; all 22 entries in 16d0000-16d2000 identical |
| NiAVObject kParent / kWorldScale | 0x28 / 0xAC | `mov rcx,[rbx+28h]`, `movss [rbx+0ACh],xmm0` (16c86af, 16c8776) | NiAVObject vtable slot 52 (the world-transform update) 16c85a0 -> 16c8ac0; all 30 vtable chunks identical |
| NiAVObject kName | 0x10 | `lea rcx,[rsi+10h]` into the BSFixedString compare 167c200 (byte-identical at 167c620) | TagScreenShape |
| BSGeometry kAlphaProperty / kSkinInstance / kGeometryType | 0x130 / 0x140 / 0x158 | ctor zeroes +130h, +140h, +148h, +150h, `mov word [rbx+158h],si` (16d4c2c..16d4c4f) | BSGeometry ctor 16d4bd0 -> 16d50f0; all 116 entries in 16d4000-16d9000 identical |
| BSGeometry kShaderProperty | 0x138 | `mov rax,[rdx+138h]` (a3b9d1) | TagScreenShape |
| BSTriShape kRendererData / kVertexDesc | 0x148 / 0x150 | BSGeometry ctor as above; `mov r9,[rbp+148h]` (16d7e9e) | 16d7e59 -> 16d8379 |
| BSTriShape kNumTriangles / kNumVertices | 0x160 / 0x164 | `mov ecx,[rsi+160h]`, `movzx ecx,word [rsi+164h]` (16d9af0) | BSTriShape copy 16d99e0 -> 16d9f00; all 318 entries in 16d9000-16e4000 identical |
| NiAlphaProperty kFlags | 0x28 | `movzx ecx,word [rdi+28h]; mov [rbx+28h],cx` (16cefd6) | NiAlphaProperty vtable slot 26 16cef70 -> 16cf490; all 7 chunks identical |
| BSSkin::Instance kAxisScales (body weight) | 0x50 | writer `cmp qword [rcx+50h],0` / `mov [rbx+50h],rax` (1416d8591); palette `mov rcx,[r14+50h]`, count `[r14+38h]` (14182e2e4) | read from the 240 exe directly. 1.10.163: the same writer at 0x1BB3790 (count check `[rcx+38h]`, allocates count x 16 bytes into +0x50; one caller with a call and a jmp to it and one loader, as in 240) |
| BSFixedString kEntryChars | 0x18 | not in the code above; the same pool entries the capture path reads names from, which runs on 1.11.240 | |

Struct risk for the same build: NiCamera, BSGeometry, BSTriShape, NiAVObject
LOW (same slots and allocation sizes). So `ScreenFieldsKnown()` accepts
1.11.191 and 1.11.240 (and 1.10.163 since 2026-12-19, see below; 1.10.984 since
2026-12-22, see above).

## GOG GOTY = 1.10.163

GOG's Game of the Year Fallout4.exe is **1.10.163.0**: the last pre-Next-Gen
build (2019, PE timestamp 0x5DDC40FA, 65,319,936 bytes). It is a different
version from the Steam builds the plugin was written on, not the same version
in a different exe. Its code layout is Steam 1.10.163's without the Steam
`.bind` section: F4SE 0.6.23's hardcoded 1.10.163 addresses (player, data
handler, camera, heap, UI, form lookup, render-target managers) all land on
it, and the Address Library's `version-1-10-163-0.bin` fits it.

**What runs.** Built-in table `1.10.163` (`src/game_addresses_versions.h`), all 69
entries pass their checks, 27/27 features. Since 2026-12-19 the block is generated
from 1.11.240 (`--base 1.11.240`; the 1.11.191 exe is not at hand), so the log says
`mapped from 1.11.240`; every entry that is not MenuProj came out the same as the
earlier mapping from 1.11.191. The entries the matcher maps as `moved` are written
automatically (19); the other 50 are pinned in `tools/game_versions/pins-1-10-163.txt`.
The compiler changed between 1.10.163 and Next-Gen, so the matcher pairs only
about 17% of functions and most prologues differ; every pinned function was
compared with its 1.11.191 or 1.11.240 counterpart (same callers, callees,
strings or vtable slot, same field offsets). No feature is switched off on 1.10.163.

**MenuProj (2026-12-19).** Terminals and the Power Armor Pip-Boy on their screen
meshes. Before this, 1.10.163 had no MenuProj entries and the menus showed as a
centered panel. All 8 entries were found in the GOG exe's readable code by
comparing it with 1.11.240, and are pinned:

| entry | 1.10.163 | 1.11.240 | evidence |
|---|---|---|---|
| Interface3D_TagScreenShape | 0x00AE7310 | 0x00A3BD10 | `void(renderer, geometry)`: geometry +0x138 (shader property) and +0x10 (name) compared with the renderer's +0x210/+0x218/+0x220/+0x228 names through the BSFixedString compare 0x1B42170; shader flag 0xB on a material match. On a screen match it calls 0xAE99B0 (its only caller), which appends the geometry to +0x90 (count +0xA0) and sets shader flags 0x3C/0x37 by +0x68: the part 1.11.240 has inline. So the hook still finds the geometry in the list after the original returns. Called from the node visitor 0xAEB440 (as 0xA3F7D0), which the screen pass 0xAE8110 starts with the renderer (as 0xA3CE30); one more caller, 0xAEA720, has no reference in the exe. |
| RendMainCamera | 0x06723238 | 0x03E62210 | the deferred shadows pass 0x28529B0 (already pinned, = 0x21F4FD0) loads it 12 times, at the same places as 240 (first use with edx = 1, the camera handed to each shadow light's Setup, before the render-target calls). FocusShadowMax + 0x70 in both. Matcher: moved. |
| Rend1stPersonCamera | 0x067232F8 | 0x03E622D0 | first-person camera setup 0x284FCB0 (= 0x21F2BD0, 7 loads each): copies the main camera's port and rotation into it and hands it to the ShadowSceneNode (+0x314). RendMainCamera + 0xC0 in both. Matcher: moved. |
| MenuCursorSingleton | 0x05A67210 | 0x0327A568 | Pick_ScreenUV 0x12C1830 (= 0x1087930): `cmp [cursor+50h],0`, then +0x24/+0x28 into WindowPointToRay 0x1BACBA0. Matcher: moved. |
| UiBufferSize | 0x06541F70 | 0x03D87220 | Pick_ScreenUV converts +0 / +4 to floats for WindowPointToRay. Matcher votes 8:2 for it (the 2 are the +4 reads). |
| PickScreenUV | 0x0380AC00 | 0x02F3B920 | Pick_ScreenUV: the only function in the exe that stores the miss value 0x800000 into two adjacent floats; the hit's UV goes there too. |
| PickHit | 0x05ADC648 | 0x03313680 | Pick_ScreenUV: byte set to 0 on entry, 1 on a hit, returned. |
| PickTargetGeometry | 0x05ADC650 | 0x03313688 | Pick_ScreenUV: the geometry loaded first and tested for null. PickHit + 8 in both. |

Both Pick_ScreenUV builds have the same two callers, the same order of stores
and the same calls. The tag function's 24 checked bytes are 1.10.163's own
prologue (`push rsi; push r13; push r14; push r15; sub rsp,28h; mov r14,[rdx+138h]`...,
no rip-relative operand), which the tool stores as that version's override.

The struct offsets the projector and the Interface3D capture read, checked on
1.10.163 code (1.10.163 RVA, then the 1.11.240 function it was compared with):

| field | offset | 1.10.163 evidence |
|---|---|---|
| Renderer kUseFarCamera / kCameraNative / kCameraNativeFar | 0x58 / 0x1B0 / 0x1B8 | `cmp byte [rdi+58h],0; lea rax,[rdi+1B8h]; jne; lea rax,[rdi+1B0h]` in the main-screen render 0xAE8780 (= 0xA3D450) and the screen pass 0xAE8110 |
| Renderer kMode | 0x60 | `mov eax,[rdi+60h]; add eax,-2; cmp eax,1` (0xAE899C, 0xAE8A22, 0xAE833C) |
| Renderer kMainGeometry | 0x80 | `cmp qword [rcx+80h],0` (checked prologue), `mov rdx,[rdi+80h]` (0xAE8AAE) |
| Renderer kName | 0x208 | `lea rdx,[rdi+208h]` into the call on the UI singleton 0x58D0898 (0xAE8A6B, 0xAE8305) |
| Renderer kSizeClass | 0x68 | `cmp dword [rsi+68h],0` in the append 0xAE99B0; the screen pass switches on +0x68 (0 / 1 / 2) to pick the target as 240 does |
| Renderer kScreenShapes / kScreenShapeCount | 0x90 / 0xA0 | `lea rdi,[rcx+90h]`, `mov r10d,[rdi+10h]`, append (0xAE99CE) |
| Renderer kScreenGeometryMode / kScreenGeometry | 0x6C / 0x78 | `mov eax,[r14+6Ch]; cmp eax,1; mov rbx,[r14+78h]` (0xAE82D8), `cmp dword [rcx+6Ch],1; mov rcx,[rcx+78h]` (0xAE5BC0 = 0xA3A6A0) |
| Main-screen render as a whole | | 0xAE8780 and 0xA3D450 read the same set of renderer fields (+0x18 ... +0x238) |
| MenuCursor kCursorX / kCursorY | 0x24 / 0x28 | `mov r8d,[rax+28h]; mov edx,[rax+24h]; call WindowPointToRay` (0x12C194B) |
| NiCamera world rotate / translate, frustum, ortho, port | 0x70-0x98 / 0xA0-0xA8, 0x160-0x16C, 0x178, 0x184-0x190 | WindowPointToRay 0x1BACBA0 plus its helper 0x1BACCA0 read exactly the offsets 240's 0x16D11C0 reads |
| NiCamera frustum near / far | 0x170 / 0x174 | ctor 0x1BAC3F0 (stores the NiCamera vtable): `mov dword [..+170h],3F800000h; mov dword [..+174h],40000000h` |
| NiAVObject kParent / kWorldScale, world transform | 0x28 / 0xAC, 0x70-0xA8 | NiAVObject vtable slot 52 0x1BA40F0 (= 0x16C8AC0): same set of offsets, `mov rcx,[rbx+28h]`, `mov [rbx+0ACh],eax` |
| NiAVObject kName | 0x10 | `lea rcx,[r15+10h]` into the BSFixedString compare in the tag function |
| BSGeometry kAlphaProperty / kSkinInstance / kGeometryType | 0x130 / 0x140 / 0x158 | BSGeometry ctor 0x1BB0BC0 zeroes +130h..+150h, `mov word [rbx+158h],si` |
| BSGeometry kShaderProperty | 0x138 | `mov r14,[rdx+138h]` (tag function) |
| BSTriShape kRendererData / kVertexDesc | 0x148 / 0x150 | BSGeometry ctor 0x1BB1640 stores its two arguments at +148h / +150h |
| BSTriShape kNumTriangles / kNumVertices, type 3 | 0x160 / 0x164 | BSTriShape ctor 0x1BB65F0: `mov word [rbx+164h],di; mov byte [rbx+158h],3; mov [rbx+160h],eax` |
| BSDynamicTriShape type 4 | 0x158 | its ctors 0x1BC3230 / 0x1BC3320: `mov byte [..+158h],4`, as 240 |
| NiAlphaProperty kFlags | 0x28 | NiAlphaProperty vtable slot 26 0x1BAAF90: `movzx ecx,word [rdi+28h]; mov [rbx+28h],cx` |
| BSFixedString kEntryChars | 0x18 | c_str 0x1B41FE0: `lea rax,[rdx+18h]` (the external flag bit 14 -> +0x10), byte for byte as 240's 0x167C490 |

So `ScreenFieldsKnown()` accepts 1.10.163 too. That also gives the Interface3D
capture the renderer mode on 1.10.163: engine-target passes of 3D drawn into the
frame are captured, and pooled-menu and screen-model passes are told apart there
as on 1.11.240.

**Audit of every 1.10.163 entry (2026-12-19).** With the GOG exe's readable
code next to 1.11.240, every pinned function was compared with its 1.11.240
counterpart: instruction and call counts and the set of struct offsets it
reads. 13 of 29 read exactly the same offsets; the rest differ where 1.10.163
inlines differently (the screen-space menu pass calls its menu loop instead of
inlining it, the tag function calls its append, the shadow Setups and the big
render passes read the camera's fields inline or through a helper), where only Scaleform's own
HAL fields moved (+0x3810, not read by the plugin), or where the evidence is a
vtable slot or an only user (water GetRenderPasses, godrays). The vtable slots
the plugin assumes (GetRenderPasses 43 x3, shadow Setup 14 x3, SetupGeometry 7,
BSLight 2, Moon 2, TESWeather 9, Landscape material 5) hold matching functions in
both. The one per-version struct gate, `RenderTargetManager::SlotTable()`
(0xDC4 on 1.10.163, 0xDF4 on Next-Gen), is the only slot-table index in either
exe: 16 uses of +0xDC4 in 1.10.163, 16 of +0xDF4 in 1.11.240. The tool's report
still lists these classes and slots as CHECK / MISMATCH because it only trusts
matched functions; nothing in them is wrong.

**F4SE.** 1.10.163 needs F4SE **0.6.23** (`f4se_loader.exe` from 0.6.23, which
treats the GOG exe as a "normal" exe and injects `f4se_1_10_163.dll`). 0.6.x
reads `F4SEPlugin_Query`, not `F4SEPlugin_Version`; the plugin exports both.
The interfaces it uses (messaging, plugin handle, runtime version) and the
messages it listens to are the same in 0.6.23; the only 0.7 addition,
`GetSaveFolderName`, is not used.

**Address Library cross-map.** The 1.11.191 bin uses a new ID range for most
entries: only IDs up to ~1,583,000 are shared with the 1.10.163 bin (where they
are, they agree with the matcher, 439 of 441 functions), and only 3 table
entries have such an ID (NiPSysData vtable, uGridsToLoad,
BSMultiStreamInstanceTriShape vtable). So the bins do not map this table; F4SE
0.6.23's source and vtable slots did.

**Struct layouts** (checked against 1.10.163 accessor code, F4SE 0.6.23
headers, RTTI and allocation sizes). Same as 1.11.191, with one exception:

| type | result | how |
|---|---|---|
| RenderTargetManager owner slot table | **shifted: 0xDC4** (1.11.x 0xDF4) | LockTextureType / GetRenderData index +0xDC4; `Layout::RenderTargetManager::SlotTable()` picks it |
| RenderTargetManager texture array (0xA68, stride 0x30) | same | GetRenderData's target 0x141D15A00 |
| NiAVObject, BSGeometry, BSShaderProperty, NiAlphaProperty, BSSkin, NiTexture, materials, ExtraDataList / BSExtraData, TESForm, TESObjectREFR, TESObjectCELL, PlayerCharacter, UI, PlayerCamera | same | F4SE 0.6.23 headers identical to 0.7.7 for every member the plugin reads |
| BSGeometry renderer data (vertex / index buffer, +0x48 index offset) | same | the engine's IASetIndexBuffer call reads +0x48 in both |
| BSShadowDirectionalLight (0x190 / 0x198 / 0xF0 / 0x40) | same | the cascade reader 0x1428CA7D0 |
| NiParticlesData / NiPSysData | same | LoadBinary byte-identical; +0x90 in the vtable users |
| BSLight, NiLight, NiSpotLight, ShadowSceneNode, Sky, Moon, NiCamera, BSSubIndexTriShape / BSDynamicTriShape, TESObjectLIGH, TESObjectLAND, TESWeather | same | the plugin's offsets in the ctor / vtable users in both; alloc sizes equal |
| TES, ShadowSceneNode singleton, PlayerCharacter | same | field-use profile of every function loading the singleton |
| TESWaterSystem (0xA8 / 0xB1 / 0xB8) | same | its update 0x1407DD210 |
| Interface3D::Renderer (every field the plugin reads) | same | see "MenuProj (2026-12-19)" above |
| BSLightingShader (the shader object) | differs | not read by the plugin |

All 34 struct-risk classes have the same vtable slot count and allocation size
in both builds; the tool's report still says CHECK for them because it relies
on matched functions. Vtable slots: GetRenderPasses 43 (lighting, water,
effect), shadow Setup +0x70, BSLightingShader SetupGeometry 7, BSLight SetLight
2, Moon::Update 2, TESWeather::Load 9 all hold the same function.

**Behaviour checked for the hooks that depend on it.** The lights loop skips a
shadow light whose Setup returns false; the sun's cascade cameras are read at
the same offsets; Godrays_ApplyLighting is the only user of the GodraysLib
import; the face-customization finish targets ids 0x10..0x12 and reads ctx
+8/+9; SetupGeometry passes `geometry + 0x70` to the transform writer. The
deferred shadow pass skips a shadow light whose Setup returns false, and its
sun block runs only while the "shadows enabled" byte is set; that byte has one
setter (`mov [byte], cl; ret`, one caller) and the sun's vslot +0x78 only sets
the cascade fade; the INI collections keep their settings in the same inline
list at +0x118 and write them through vtable slot 3; renderer init copies
iMaxFocusShadows(Dialogue) to two globals the focus-shadow add compares with.

**To run it:** F4SE 0.6.23 in the GOG install, this DLL and its ini, the same
Remix runtime file set as a Steam install (whole runtime folder, confs, `usd\`,
`numos\`, `Data\FO4Remix\`, `rtx-remix\`), and the HIGHDPIAWARE compatibility
flag on that `Fallout4.exe` and `f4se_loader.exe`. The log should say
`Fallout4.exe 1.10.163, built-in table (mapped from 1.11.240)` and
`27/27 features pass`, then `[MenuProj] hooked the Interface3D screen-shape tag (RVA 0x00AE7310)`.
