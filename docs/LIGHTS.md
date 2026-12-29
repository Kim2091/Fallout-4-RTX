# Lights: FO4 light types to Remix lights

How the plugin turns each light the game draws into a Remix light. Code: `src/bs_extraction.cpp`
(`ExtractCellLights`, `AppendEngineListLights`, `RefreshLiveLightPositions`) and `src/remix_renderer.cpp`
(`deriveRecord`). Offsets: `src/layout/bs_light.h`, `ni_light.h`, `ni_spot_light.h`, `tes_object_ligh.h`,
`extra_data_list.h`. Evidence is static analysis of Fallout4.exe 1.11.191; addresses below are that build.

## How the game builds a light

Every light the game draws comes from a LIGH form through one generator, `0x140454550`:

- A placed LIGH reference calls it with the reference. Its ExtraLight (type 0x29) then holds the NiLight at +0x18
  and the BSLight at +0x20.
- A workshop object or any model with an addon node (`BSValueNode` "AddOnNode*", ADDN record with an LNAM light)
  calls it from `0x1404FCC10` with no reference. These lights are only in the ShadowSceneNode light lists.

The generator always makes a **NiPointLight** (`"%s PtLight"`), placed at the model's `p-AttachLightOverride` or
`p-AttachLight` node, or the model root. It never makes a NiSpotLight. `ShadowSceneNode::AddLight` (`0x1421B1650`)
accepts only NiPointLight and NiDirectionalLight, so a NiSpotLight inside a NIF is never lit by the engine either.

Where a light comes out, exactly:

- The attach node is the first `p-AttachLightOverride`, else `p-AttachLight`, connect point below the model's root
  (or below the addon node, with the addon's and the LIGH's models attached). A connect point becomes a node of that
  name under the node it names. Without one, the root or addon node is the attach node. A plain node named
  `AttachLight` does not count.
- The generator uses the first NiLight stored below the attach node (`0x140455CD0`) and makes a new one only when
  there is none.
- A reference's load also registers the NiPointLights stored in a model whose BSXFlags has bit 11 (`0x1404FFF30` to
  `0x140520220`). Those reach the plugin through the engine list.

What makes a light a spot, hemi or omni is the **BSLight** that AddLight builds from the LIGH DATA flags:

| LIGH DATA flags | BSLight class | Shape (`BSLight+0x180`) | Casts shadows |
|---|---|---|---|
| none | BSLight | 2 omni | no |
| 0x1000 shadow omni | BSShadowParabolicLight, 2 maps | 2 omni | yes |
| 0x800 shadow hemi | BSShadowParabolicLight, 1 map | 3 hemi | yes |
| 0x400 shadow spot | BSShadowFrustumLight (FOV >= 180: parabolic, omni) | 6 spot | yes |
| 0x4000 non-shadow spot | BSLight | 6 spot | no |
| reference extra data | per the shadow flag | 5 (most likely an area light) | per flag |

For a spot, AddLight stores `cos(FOV / 2)` at `BSLight+0xA4`. FOV is the DATA FOV in degrees (a full cone angle;
Load turns 0 into 90) plus the reference's XLIG FOV delta, and the half-angle is clamped to 1..160 degrees. The
deferred light shader (`0x142241AE0`) aims the cone along the NiLight's world rotation row 0
(`NiAVObject+0x70`), which is the light node's local +X axis.

## FO4 type to Remix light

Every Remix light is a sphere (`remixapi_LightInfoSphereEXT`), except the fixtures under "Fixture lights", which
are spheres, disks, rectangles or cylinders. Spots add light shaping and are always spheres.

| FO4 light | Remix light | Mapping |
|---|---|---|
| Omni, shadow omni (shape 2) | sphere | position, radius, color, fade |
| Shadow hemi (shape 3) | sphere | as omni. The engine emits a hemi light in every direction; only its shadow map covers a hemisphere (no renderer code tests shape 3, the light's cull volume is a sphere). Remix shadows every light, so nothing is lost. |
| Area (shape 5) | sphere | as omni; logged as `shape=area` |
| Spot, shadow spot (shape 6) | sphere + shaping cone | as omni, plus direction = world rotation row 0, cone half-angle = `acos(BSLight+0xA4)`, softness from the half-angle |
| NiDirectionalLight (sun, moon) | not sent here | the sky and weather path drives the Remix sun |
| NiAmbientLight | not sent | never registered with the ShadowSceneNode |
| NiSpotLight in a NIF | not sent | AddLight rejects it, so it is in no engine light list and the engine does not light it |
| Effect lights (explosions, muzzle flashes, plasma, flamer, creature glows) | sphere (or cone, by shape) | engine-list lights like workshop lights. With `TransientLights` the plugin compares the engine's list with its snapshot every frame: a new light is sent the frame it appears, a light the engine took off the list is dropped the same frame. The follow pass takes their live position and fade and drops them while the game turns them off. See "Transient lights" below. |

Fields, for every type:

| Remix field | From |
|---|---|
| position | NiLight world translate (`+0xA0`) when the 3D exists, else the reference position. X/Y swapped. |
| sphere radius | `RadiusMultiplier` x 0.025 x the FO4 radius, grown by `NearFieldBoostMax` |
| radiance | LIGH color to the power 2.2 (`LinearColor`, as the engine's light shaders take it) x fade (the NiLight dimmer for attached lights), mapped by `IntensityMode` |
| radiance in the character editor | with `EditorFaceMatch`, a light closer to the player's face than `MatchFraction` x its radius matches the game at the face instead |
| direction (spot) | NiLight world rotation row 0, followed past 1/2048 radian (`LightFollow::kMinTurn`); without a live node, the reference's Euler +X axis |
| flicker, pulse (`Flicker`) | the NiLight dimmer (+0x144) as a share of the fade, see "Flicker" below |
| cone angle (spot) | BSLight cos(half-angle); without a BSLight, the LIGH FOV (full angle, degrees) halved |
| cone softness (spot) | `1 - cos(half-angle)` (`LightRules::SpotSoftness`): the game's spot falls in a straight line over the cosine from full on the axis to nothing at the edge. The runtime's smooth step over the same range gives the same light in total and is at most 0.1 off. The exponent (DATA falloff exponent, 1 for all but 19 placed spots) is not mapped |
| falloff | Remix lights fall off physically and match the game at `MatchFraction` x the radius. The record's own falloff numbers (DATA +0x28 constant, +0x2C scale, +0x30 exponent; usually 0, 1, 2) set how bright the game is there: `(1 - clamp(constant + scale * x^exponent))^2.2`. About 637 placed "NoAtten" lights have scale 0 (no falloff inside the radius) and come out 1.88 times brighter (`LightRules::FalloffGain`). Near their radius they are still darker than in the game, close to the lamp brighter |
| shadow flag | recorded (`castsShadow`), not mapped: Remix shadows every light |
| gobo | recorded (`goboTexture`, the LIGH NAM0 path or the BSLight's texture name), not sent yet |
| volumetric radiance scale | `VolumetricScale`; x `PlayerLightHaze` (0) for the all-round light the player carries: an engine-list light without a parent node, not a spot, within 384 units of the player (Pip-Boy, power armour). At 0 it lights surfaces but not the fog. |

## Flicker

LIGH DATA flag 0x8 is flicker, 0x80 and 0x100 are pulse. The amplitude of the brightness A is at DATA +0x20, that of the
movement at +0x24, the inverse period at +0x1C. While a cell runs its animations, the game updates each such light closer
than `fFlickeringLightDistance` (1024) with `TESObjectLIGH::Update` (1.10.163 `0x1403216B0`, 1.10.984 `0x140401390`,
1.11.240 `0x1404554E0`): it writes `fade x ((1 - A/2) + (A/2) x I)` into the dimmer (`NiLight+0x144`) and the movement
into the light's own local position (+0x60). This is game logic and runs with the game's drawing left out. A pulse has
I = a cosine. For flicker I is a mix of three sines, at most 0.53 and 0.107 on average (the three phases start over at a
full turn, which lifts it a little), so the average is `fade x (1 - 0.447 x A)`.

`[Lights] Flicker=1` (default) re-reads the dimmer of these lights in the follow pass and updates a light once its
brightness differs by 2 % (`LightRules::ShareChanged`). Frames without a light that comes or goes send only the changed lights
(`RemixRenderer::QueueLightChanges`). `Flicker=0` sends the average and holds the light at its parent node.

## Transient lights

Weapon and explosion lights are in the same ShadowSceneNode list as every other light the engine draws
(`ShadowSceneNode` +0x158; on 1.11.240 the global at `Fallout4.exe+0x3E5DF60` is the first of an array of five
ShadowSceneNode pointers, and only the first was ever non-null in the test runs, first person included). A run that
logged every new entry of all five lists each frame found, at Sanctuary at night:

| Effect | Light (parent < grandparent < ...) | Radius | Fade | Colour (stored) | Lifetime |
|---|---|---|---|---|---|
| Flamer, while firing | `p-AttachLight` < `LagBone` < `MoverLight`, omni | 320 | 2.0 | 1.00, 0.46, 0.17 | while the trigger is held |
| Flamer, while firing | `AddOnNode196` < `FlameThrowerProjectileSprayLong01`, spot | 128 | 0.25 | 0.59, 0.28, 0.00 | while the trigger is held |
| Plasma rifle bolt | `PlasmaProjectile01` < `DynamicNode`, omni | 200 | 6.0 | 0.40, 1.00, 0.60 | about 0.7 s, moves with the bolt |
| Plasma muzzle flash | `MuzPlasmaRifle` < `skeleton.nif`, omni | 200 | 1.0 | 0.40, 1.00, 0.60 | one frame (then fade 0 and culled; it stays in the list) |
| Molotov fire | `Omni001` < `FireFlickerLight01` < `AddOnNode05`, omni (two) | 256 | 1 to 6, flickering every frame | 0.59, 0.38, 0.24 and 0.93, 0.74, 0.47 | while the fire burns |

The full poll runs about once a second, so a plasma bolt was never sent and the flamer's light came up to a second late.
`[Lights] TransientLights=1` (default) runs `BsExtraction::UpdateEngineListLights` every frame between polls:
lights new to the list that a poll would send (same tests: culled, fade, radius, sanity) join the held snapshot with a
reference held, and engine-list lights the engine removed leave it. The light then follows the game's position and fade
like any engine-list light (`FollowIntervalFrames`, `FollowFadeRatio`). Lights of the last poll's LIGH references
are left to the poll. Cost: about 0.01-0.03 ms a frame. Each new light is logged once as `[Lights] transient light`
(first 256 per session, with `LogLights`).

Light colour: the engine's light shader constants (1.11.240 `0x1421C01ED`, `0x142217A66`, `0x1422475D6`,
`0x1422499FF`) take each diffuse channel to the power 2.2 (`powf(c, 2.2)`), then multiply by the dimmer (+0x144) and,
at two of the four sites, by BSLight +0x10 (0 on the first frame of a placed light, then 1; effect lights start at 1).
`[Lights] LinearColor=1` (default) does the same for every light, placed or from the list; without it the flamer lit
the ground pale yellow where the game lights it deep orange. Coloured lights come out darker and more saturated than
before; white lights are unchanged.

Explosions at midnight: the Fat Man's light (`Omni001` < `p-AttachLight` < `MoveHelper`, radius 1536, fade 9.9) is
sent a few frames after the spawn and lights the street and houses as the game does. A frag grenade and a plasma grenade
spawned with `placeatme` add no light to the list (the plasma grenade's green glow on the ground in the raster frame
has no NiLight behind it in the list).

Still different from the game (2026-12-02 test runs, `deploy/lights-plan/`): the flamer's ground glow is about a third
of the game's over the ambient (test install at `Intensity=4`); whether placed lights are off by the same factor was not
measured. The Remix flame sprite is far larger and brighter than the game's, so auto exposure darkens the whole frame
while the flamer fires (with effects off the frame is about 1.7x brighter).

## Fixture lights

`[Lights] FixtureLights` (default 1, live, Host Settings > Lights > "Lights at the fixtures") lights the vanilla
fixtures from what glows in them. 0 is the game's placement: one sphere at the game's light. The table is
`src/fixture_lights_data.inc`, generated by `tools/light_placement/generate.py`. The setting replaces
`FixtureDiskLights`: the street lamp's disk is one row of the table, and an ini's old key is ignored.

### What replaces what

| What glows | Remix light |
|---|---|
| bulb, globe, flame | sphere at it. Several bulbs give one light each, with the sphere's flux shared |
| tube, caged glass, lantern | cylinder around it. Remix cylinders emit from the side only |
| panel, sign, recessed strip | rectangle just in front, one-sided |
| downward disc, lens | disk just in front, one-sided |
| spot | small sphere in front of the lens. Cone, softness and axis are the engine's |

Beam cards, halos, flares and glow sprites never define a position or a size (`Effects::FakeLightMeshReason`).
Explosions, projectiles, muzzle flashes, effect glows and fill lights have no rows. `WorkshopLightbulbHanging01` is
the reference fixture and has no row.

### Two kinds of row

Generated data and a runtime rule on the mesh work together. The data says where the emitters are, as which glow
shape to pick needs the model's triangles and the game's placements. The rule decides whether the data fits what is
loaded, so it needs no mod names.

- **Attached** (attach points, addon nodes, stored lights, on placed, workshop and moving owners). The row is found
  by the mesh: the name of the light's parent node, then up to four named shapes with the vanilla triangle count,
  vertex count and model bound at their vanilla places under the node that holds them. Form IDs and model paths play
  no part, so a mod's light that uses the vanilla model gets the fix and a changed mesh does not. An addon's model
  is part of each model that holds it, so the row with the most shapes wins. The emitters are in that node's space
  and follow its translation, rotation and scale every follow pass, also when the node itself swings (a hanging
  lantern's body). A file that only moves
  the attach point on the unchanged mesh still gets the fixture, with the radiance rescaled for the light's new
  place (`MovedGain`), when the light is no farther from the glow than vanilla plus 32 units and only one fixture
  fits. A spot needs its vanilla place.
- **Placed** (a model-less LIGH reference that serves a fixture reference beside it, like Diamond City's
  `ResidentialStreetLamp01`). The row names both references. All of this must hold at every poll: the fixture
  exists, is enabled, has the vanilla base and model path, the model file the game would load is byte for byte
  vanilla (hashed once on a worker, as a precombined fixture has no 3D to compare), and the light still stands at
  the same place in the fixture's space (1.5 units). Moving, turning or scaling both together keeps the fix, and
  a plugin that moves one of them keeps the game's light.

The generator pairs a placed light with a fixture only at an offset the model repeats across the game, or, for a
pole lamp, on the pole's axis from that height up to the head. Spots also learn offsets of their own: many fixtures
carry a round light at the bulb and a spot at the model's origin, and in one shared list the more common round light
hid the spot's offset. A spot that fits only through such an offset claims a fixture only where no light at a shared
offset does. A switchable fixture placed twice at one spot, lit and unlit (`CeilingLampOn` over `CeilingLamp`), no
longer counts its unlit twin as geometry inside the emitter.

The hanging enamel ceiling lamp (`CeilingLampOn`, `CeilingLampShortOn`) was the main case. Its spot sits at the top of
the shade, and the game's sphere there (radius 16) held the whole shade, which then glowed white inside and out; the
round light at the bulb was dropped where the unlit twin overlapped it. Of the 583 vanilla placements, the light next
to 450 is now on the fixture (235 before): the spot is a sphere of radius 3 just below the bulb with the game's cone,
the round light the bulb sphere. The same change added hooded lamps, high-tech lights, track lights and others: 372
new placed rows in all, no existing row changed.

When a check fails the light is the game's sphere. The plugin log names the first 24 placed lights it keeps as the
game's sphere (`[FixtureLights] game sphere kept`). `[Logging] LogLights=1` logs an attached near miss. A replaced
fixture file is always logged. The table lookup runs once per light or reference. Between polls the only work is
the read of the fixture node's transform that the follow pass does per attached fixture.

### Radiance

Color, fade, flicker, dimming, power state and the intensity settings act on the sphere's radiance `Ls`, which the
emitter scales:

`L = Ls * rs^2 * k * gain / s^2` (`rs` = the sphere's radius, `s` = the fixture's scale).

`Ls * rs^2` does not depend on `rs` in engine-matched mode, so `RadiusMultiplier` and the near-field growth change
no fixture. `[Lights] Intensity` is a factor of `Ls`, so a fixture keeps its share of the sphere's light at any
value. Small lenses have high radiance: at the shipped Intensity 1 the highest is about 20700 (a bright power armor
headlamp), and it scales with the setting. The generator sets `k` so the illumination stays as it was at a
representative receiver:

- several spheres: the same flux;
- an emitter within 12 units of the game's light: the same far-field intensity along its axis (across it for a
  cylinder). A single emitter that its own cage or socket shades gets up to twice that, for the same light out;
- one that moved farther: the same irradiance 128 units past the game's light on the line from the fixture, or on a
  spot's axis;
- floor lamps and street lamps: the same irradiance on the ground straight below. For `WorkshopStreetLamp03` this
  is the disk at 300 of radius 25 with 1.8459 times the radiance.

The workshop construction light (`WorkshopConstructionSpotlight01`, the two lamps on a stand) had 2.2087 times that from
13 to 27 December: its beam is only 50 degrees wide, and the fixed cone softness of 0.2 was wider than the whole beam, so
the middle reached only 0.4528 of full strength. With the softness taken from the cone the middle is at full strength by
itself, so the gain is gone and the middle of the beam is as bright as with it.

A one-sided shape puts out less flux for the same intensity, so the ceiling above a downlight and the wall behind a
panel get darker than with the sphere. An emitter that was sealed in a housing gives light where the sphere gave
none.

Each emitter after the first has the hash `EmitterHash(light hash, index)` and the asset name
`<light name>|emitter|<index>`. The first keeps the light's hash and key, so a light replacement replaces that one.

### Regenerate and check

Needs Python with numpy, scipy and Pillow. Both scripts read the game's archives in memory and write nothing there.

```
python -B tools/light_placement/generate.py --data "<game>/Data" --cache state.pkl.gz --audit audit.md [--jobs 4]
python -B tools/light_placement/validate.py --data "<game>/Data" --cache state.pkl.gz --installed
tests\fixture_lights\build_test.bat
```

`fixtures.py` names the glowing part and the shape for each model. `generate.py` fits them to the triangles and
writes the audit, where every source is corrected, already correct, no fixture or unresolved with its reason. An
entry that fails a check is written as unresolved and gets no row. `validate.py` measures the written table again.
Each worker holds every source model (several GB). A worker that runs out of memory stops the run before anything
is written.

### Limits

- A fixture baked into precombined geometry without a reference in memory keeps the game's light. So does an
  addon light on such a static, as it has no shapes to compare.
- Pack-in copies have runtime form IDs, so their placed lights keep the game's position.
- A copy of a vanilla fixture and light under new reference IDs (a mod's cell, rooms 29 to 35 of the test cells)
  keeps the game's light. Matching by bases and offset is not safe: over the game's own placed lights it moves
  lights that must stay and cannot tell how several fixtures share a light.
- Emitters see only their own fixture and, for placed rows, the vanilla cell. Geometry built through a fixture
  in a save can still stand in an emitter.
- Skinned models (robot heads, turret bodies) can't be compared at rest and keep the game's position.
- `UseLiveWorldPosition=0` turns off the fixtures of referenced lights.
- The offsets used for the checks (`BSGeometry+0x120`, `BSTriShape+0x160/+0x164`, `TESObjectREFR+0x108`) are from
  1.11.191. On a mismatch the checks fail and the game's light is used.

## Glowing surfaces

A lamp's glass is not a light but an emissive material, and the game switches the two separately. A controller on the
lighting shader property animates the emissive colour (`BSLightingShaderPropertyColorController`, variable 1) or its
multiple (`BSLightingShaderPropertyFloatController`, variable 11): `Lights:0` of the workshop construction light is
black in its `Off` and `Unpowered*` sequences, white in `On`, and flickers between for a third of a second while the
power comes up.

`[Emissive] LiveEmission` (on) follows that:

- The capture hook records the live colour (`property+0xB8`, a pointer) and multiple (`+0xC8`) of every lighting shape
  whose property has a controller (`+0x18`) or takes the emittance of the region (flag bit 29, External Emittance in the
  material). The region's colour follows its weather and the hour: the floodlights of Diamond City are dark by day and
  lit at night. A shape with neither costs two loads per draw.
- Once per tick these shapes, and only those, are compared with what their material was built from. A
  change of more than 5 % (0.02 near black) rebuilds the material in place, on the path of a settings change: at once
  after a quiet time, then at most every 250 ms while the value moves, again once it has been steady for 100 ms, and
  every second for a sign that never settles. At most eight objects per tick, nearest first.
- Nothing changed means no work beyond the comparison.

`[Emissive] GlowMapColor` (on): the game multiplies a glow map by `(emit colour x multiple)^2.2` per channel
(1.10.163 `0x14289FB40`, 1.11.240 `0x14223D400`). The runtime shows a glow texture as it is, so the plugin multiplies the
hue into the texture when it uploads it (`LightRules::GlowTint`) and sends the strength apart. 75 of the 224 vanilla
materials with a glow map have a coloured one. A colour that a controller or the hour changes has 16 steps per channel, so a
sunset makes only a few textures.

`[Emissive] SkipFaintGlow` (on): a glow map with a strength below 0.015 does not emit. The game shows nothing of it, but the exposure
of a dark night (about 9 stops) made it white. Of the 104 official materials with a lit glow map these are five: the road signs
(0.006), the vulture, the young radroach and two of gore; fifteen more have a strength of 0.

Not every self-lit material is a glow. The streaks and stains on building walls are effect-shader cards with a decal
flag, alpha blending and no Effect_Lighting flag: the game draws them at their own color, the plugin lights them like the
wall (`[Materials] DecalStripEmissive`, on). In the official models every blended, non-additive effect decal is a stain,
a dark overlay or a painted mark at a color scale of 1. An additive one, or one with a scale above 1, still glows.

Not covered by `LiveEmission`: skinned bodies and effect-shader glows (their own live values are `[Effects] LiveMeshes`).

## Fill lights

Most placed lights with no lamp model are fill and bounce lights: artists placed them to fake the light a lamp,
window or fire throws onto the room. The path tracer bounces the real lights' light itself, so these show as extra
light out of mid-air. `[Lights] FillLights` leaves them out:

| FillLights | Result |
|---|---|
| 0 | every light is sent |
| 1 (default) | a fill is left out while a real light covers it |
| 2 | every fill is left out |

Host Settings > Lights > "Fill lights" switches it live; lights change at the next light poll (about once a
second). A light left out is not sent to Remix, so its handle is destroyed. It comes back at the next poll after the
setting goes to 0, or when the real light near it goes out. The game keeps the reference, so scripts, enable parents
and saves are untouched.

### What is a fill

Only a placed LIGH reference whose base has no model and that no fixture row claims (`light.fixture.Count() == 0`).
Lights from the engine's light list are never fills: flag 0x8000 is also on effect lights with a model (fire,
overheat, teleport and vendor-stand lights).

- By rule, for every plugin: the LIGH flags have 0x8000 (non-specular, the artists' fill marker; `NonSpec` in the
  editor IDs) or 0x100000 (ambient only), or the gobo path contains `BounceLightGobo`.
- By table, `src/fill_lights_data.inc` (generated, see below), keyed by reference:
  - `Fill`: fills that only the name (`Bounce`, `Fill`, `Amb`, `Ambient`), the dimness (an omni under fade 0.5
    without a shadow, a sun or night emittance region or a glowing source within 128 units) or a sun-driven
    exterior light shows, and the interior daylight stand-ins: shadowless omnis with a sun or sky emittance
    region (`DefaultLightWhite01NS` and the like), which the game draws as ambient daylight.
  - `Anchor`: lights the rule catches that stay: a lit fixture's only light (a lamp, fire, screen, sign or glowing
    mesh within 128 units and no other kept light within 160), and lights on a moving node (XATR).
- A fill brighter than `FillLightMaxFade` (default 2.0, effective fade with the reference's XLIG delta) is sent as a
  real light. The Institute is lit by non-specular lights at fade 4 to 6.

Not by base: 206 LIGH bases have references on both sides.

### The cover test

With `FillLights=1`, a fill is left out while a light that is not a fill (placed, attached or from the engine's
list, including anchors and fills above the fade cap) is within `min(1024, max(FillLightCoverUnits, the fill's
radius, the other light's radius))` game units. `FillLightCoverUnits` defaults to 256. An ambient-only light (flag
0x100000) is left out without the test. The test runs over the lights the poll submits, after the engine-state gates,
on a 1024-unit grid, so a fill whose real light is switched off (an enable parent, a power switch) comes back.

### Numbers on vanilla

Over the base game, the six DLC and the installed Creation Club files, counting every reference and taking cover
only from lights that are on whenever the fill is: 59720 model-less placed references, 6010 of them fixture lights. The table has 9888 `Fill` and 840
`Anchor` rows. At the defaults 22154 lights are left out, 3716 fills stay as the only light near them, 1038 stay
as anchors. `FillLights=2` leaves out 25870. The window pass leaves out the stand-ins in front of windows first. The live count is lower: only the loaded cells count, and
the engine-list lights cover too.

### Regenerate

```
python -B tools/light_placement/fill_lights.py --data "<game>/Data" [--decisions decisions.tsv.gz] [--jobs 4]
testsill_lightsuild_test.bat
```

Run it after `generate.py`: it reads the corrected references from `src/fixture_lights_data.inc`. It reads the
records and the placed models (what glows in each, by the same emissive rules as the fixture work) in memory, about
a minute and a half. `--decisions` writes one row per reference with its category, table row and what the plugin
does at the defaults.

### Limits

- Sun-driven interior lights (an XEMI emittance region with `Sunlight` or `Sky`) that stand in front of a window
  are left out by the window pass ("Window lights"). The shadowless omnis among the rest (`DefaultLightWhite01NS`
  and the like) are `Fill` rows; shadow casters and spots are not fills.
- A fill that is a lit fixture's only light stays where it is; it is not moved onto the fixture yet.
- About 3600 strong lights with no mesh near them stay. Nothing in the records says what they stand for.
- Pack-in copies and lights added by mods get only the rule, not the table.

## Window lights

Fallout 4 fakes interior daylight. A window pane that daylight comes through carries an emittance region (XEMI) with
a sun or sky weather, and has an opaque black backing (`SolidGlass01`) behind an additive glow card
(`GlassGlowExt01`) or a lit window sheet (`diamondwindows01`). The room's daylight is a set of model-less placed
lights with the same kind of region: shadowless omnis in mid-air (`DefaultLightWhite01NS`), fills, window-shaped
gobo spots pointing at the floor, and shadow spots outside the wall that aim through the pane (`RandomSpot02`). Path
traced, the omnis light every surface from every side, so the room looks flat, and the outside spots reach nothing.

`[Lights] WindowLights` (default 1, live, Host Settings > Lights > "Window daylight") lets the sky do it instead:

| Window | What the plugin does |
|---|---|
| Open: a real opening to the outside, and a shell that keeps the sky out elsewhere | leaves out the backing, the glow card or sheet, and the stand-ins in front of the window. The Remix sun and sky light the room through the opening: sun patches with frame shadows by day. The glow card becomes clear glass (`WindowGlass`). Once the sun is below the horizon a rect light on the opening fades in (full at 10 degrees below) in the region's night color, for the moonlight the game gives the room |
| Emitter: sealed (a wall, boards or nothing behind it), or the cell leaks sky elsewhere | a one-sided rect light on the part of the pane the room sees, as bright as the stand-ins it replaces together, in the region's color for the hour. The stand-ins are left out. The glow card or lit sheet glows at `WindowPaneGlow` times the game's, times the region's brightness for the hour against noon, fading to none as the sun sets, so the window is dark at night |
| no row | as before |

Every other light with an emittance region takes the region's color for the hour (`[Lights] EmittanceRegions`,
default 1, "Day and night for daylight lights"): full by day, dim and blue at night, off for the regions the game
turns off at night. Before this they were at full strength at every hour. The region's color multiplies the
light's own color (since 2026-12-10): most of these lights are white, where it makes no difference, but colored
ones keep their hue. The Red Rocket cave (`RedRocket01`) is lit by green fungus lights (`BlueFungusNowGreen`,
169,214,141) with the region `FXConcordSky`; they used to take the region's sky white in place of their green.
The game dims them at night too (its cave floor is about 5x darker at 23:00 than at noon).

Outdoor lights have rows too (since 2026-12-15). Before, only interior lights did, so every outdoor light with a region
shone at full strength at every hour. Diamond City's red light under the tarps (`DiamondRedFiltered01NS`, region
`FXLightRegionSunlightOffAtNight`, color 234,115,94, fade 3.2 to 3.8 with the references' XLIG) stands for daylight
through the red cloth and is off at night in the game; in Remix it flooded the walls outside the Dugout Inn deep red all
night. The market's lamps with `FXLightRegionInvertDayNight` (on at night only) shone all day. A light whose region color
for the hour is black is left out of the poll, as the game draws nothing; sent at zero it still counted as a real light
in the fill pass and kept the fills around it out.

### The table

`src/window_lights_data.inc`, generated by `tools/light_placement/window_lights.py`:

- **Regions**: each emittance region used by an interior reference or an outdoor light, with its weather's effect-lighting color
  (WTHR NAM0 row 9, sRGB, taken to linear light and scaled so the day color keeps its stored brightest channel)
  for early sunrise, sunrise, late sunrise, day, early sunset, sunset, late sunset and night,
  and `DefaultClimate`'s sunrise and sunset windows. The plugin blends them by the game hour: four even steps over
  each window, day and night held in between (`WindowLights::RegionColor`).
- **Windows**: an interior reference with a sun or sky region whose model has a flat pane (thinner than 3 units,
  both sides at least 24): the largest glow card, else the backing, else a glass or window sheet. Each row has the
  pane's rect in the reference's space (the part of it the room sees, 3 units into the room), the normal into the
  room, the mode and the emitter's radiance factor `k`.
- **Lights**: every model-less placed light with an emittance region, with its region and the window that covers it.
  Outdoor lights (any worldspace, pack-in templates left out) have no window.

How a pane is decided, with rays against the cell's geometry as the plugin submits it (the window's own backing,
glow card and sheet left out):

- The room side: the face that does not see the sky while the other does; else the more enclosed side within 2048
  units; else the side the sun-region lights are on.
- The opening: the cells of a 16 x 16 grid on the pane with 48 units of free space in front of them on the room side
  (a pane often reaches into the wall around its hole).
- Open when the outside face sees at least 20% sky, the room sees at least 5% sky through the opening (boards,
  bars and deep recesses fail this), and the cell's shell does not leak: points inside the cell (in front of the
  panes and at its lamps) see on average no more than 1% sky with every window plugged.
- A light belongs to the nearest window of its cell: an omni or fill within `max(384, min(its radius, 768))` units
  and not more than 16 units behind the pane, a spot whose axis passes the pane within 160 units (up to 1024 units
  ahead), or a spot within 384 units.
- `k` keeps the flux of the lights a window covers: `4 pi sum(fade x radius^2 x cone share) / (256^2 x area)`, as the
  engine-matched sphere's flux does not depend on its emitter radius. A window that covers no light takes the
  median of its cell.

Numbers on vanilla: 1422 marked panes in 76 cells, 718 open, 675 emitters, 29 without a room side (no row). 10004
lights with a region, 4410 of them covered by a window (2715 by open ones). 1811 of them are outdoors: 1713 night-only
lamps (`FXLightRegionInvertDayNight`), 34 `FXLightRegionSunlightWhite`, 32 `FXLightRegionSunlightWhiteBounce`, 25
`FXlightRegioninvertWarm` and 7 `FXLightRegionSunlightOffAtNight` (the red tarp light in Diamond City). The interior
rows, regions and windows are unchanged.

The plugin, per light poll: the window rows of the loaded cells' references (by form, with the vanilla base, not
disabled) are present; each present Emitter window adds a light (hash from the reference, asset name
`window|<plugin>|<local id>`) whose emitter is the rect; the lights a present window covers are left out before the
fill pass, so they cover no fill, and the window lights cover fills like real lights. The resolver finds a shape's
reference through its fade node and leaves out an open window's backing and sheet, and sends its glow card as glass
(IOR 1.5, thin wall): clear (transmittance 0.92 to 0.95) or, with `WindowGlassDirt`, old glass (see "Dirty glass").

| Setting | Default | Menu | What |
|---|---|---|---|
| `WindowLights` | 1 | "Window daylight" (live) | 0 = the game's daylight stand-ins |
| `WindowOpenPanes` | 1 | "Open window panes" (on resolve) | 0 = every window gets a rect light instead |
| `WindowGlass` | 1 | "Glass in open windows" (on resolve) | 0 = an open window's pane is left out |
| `WindowLightIntensity` | 1.0 | "Window light brightness" (live) | brightness of the rect lights |
| `WindowPaneGlow` | 0.25 | "Sealed window glow" (on resolve) | a sealed window's glow card or lit sheet, times the game's glow and the region's brightness for the hour |
| `WindowGlassDirt` | 1 | "Dirty window glass" (on resolve) | 0 = clear glass in open windows |
| `WindowGlassHaze` | 0.001 | "Window glass haze" (on resolve) | emission of the dirty glass's dust by day, times the region's brightness for the hour, none at night |
| `EmittanceRegions` | 1 | "Day and night for daylight lights" (live) | 0 = full strength at every hour |

### Dirty glass

Nearly every daylight window draws its glow card with `GlassGlowExt01.bgem`, whose texture
`ScratchedGlassTile02_d` is light gray grime clouds in its color and scratches in its alpha. With `WindowGlassDirt`
the glow card of an open window is a thin-walled translucent material that takes this texture as its
transmittance texture. The runtime blends the material's tint (0.99, 1.0, 0.98) toward the texture's color by the
texture's alpha, then takes it to linear light: about 0.82 on average, 0.76 to 0.88 across the
texture. Its reflections are the path tracer's Fresnel reflections of the room (IOR 1.5).
`WindowGlassHaze` lets the same texture emit in the game's glow color by day, so the glass reads as dusty in front
of the darker part of the view.

Sunlight is not dimmed by the glass. The runtime's direct-light shadow rays include translucent surfaces only with
`rtx.enableDirectTranslucentShadows` (default off; `integrator_direct.slangh` adds `OBJECT_MASK_TRANSLUCENT` to the
ray mask only then). With it on, a thin-walled pane would attenuate the sun by its transmittance
(`visibility.slangh`, `handleVisibilityVertex`). Sky light reaches the room through the pane on path rays, which
the transmittance does attenuate: a few percent less than clear glass.

The translucent material has no roughness, and its diffuse layer (`useDiffuseLayer`, the texture's alpha as
opacity) is lit from the volumetric radiance cache and would block about a third of the sky light with this
texture, so neither carries the grime.

`[Lights] windows (...)` logs the windows loaded, open, the window lights, the stand-ins left out and the region
lights whenever those counts or the quarter hour change.

### Regenerate and check

```
python -B tools/light_placement/window_lights.py --data "<game>/Data" [--decisions decisions.tsv.gz] [--jobs 4]
tests\window_lights\build_test.bat
```

About nine minutes with four jobs. `--decisions` writes one row per window (mode, why, room side, sky shares, `k`,
lights covered) and per light (its window). `--cells A,B` measures only those cells, for a look (the table is then
partial).

### Limits

- Pack-in copies and windows added by mods have no row. A window baked into precombined geometry would keep its
  shapes; the marked panes of the vanilla interiors are not precombined (no XCRI entry).
- The opening test sees the cell as the plugin submits it: an alpha-tested shape blocks a ray wherever it has
  triangles.
- An open window shows the Remix sky: a flat horizon and the atmosphere's ground band, no city. The sun's direction
  is the worldspace's; an interior's orientation against its exterior is unknown.
- The sky is about eight stops brighter than the game's lamps. With the runtime's auto exposure a sunlit room
  adapts like a real one: lamps fade by day and take over at night.
- Emitter windows follow the hour and the FX weather (always clear), not the outside weather. Their glow card's
  or sheet's emission is set for the hour when the shape resolves and does not follow the clock after that.
- `WindowOpenPanes`, `WindowGlass`, `WindowPaneGlow`, `WindowGlassDirt` and `WindowGlassHaze` act when a window's
  shapes resolve: change them before the cell loads. The haze is set for the hour then and does not follow the
  clock after that, like a sealed window's glow.
- The open sky in a pane is far brighter than the room, so by day the grime shows only against the ground band
  below the horizon and at the pane's edges; the sky part of a pane clips at any exposure that shows the room.

## Real lights for fake ones

Fallout 4 fakes much of its light with geometry: glow sprites and soft cards around bulbs, beam and cone cards out
of lamps, halos and flares, window glows, mist cards. `tools/light_placement/real_lights.py` finds them and writes
a Remix mod that puts real lights where they implied light. `the research notes` is the survey of every
official model and how often each fake shape is placed.

### Hiding

The plugin leaves fake-light effect shapes out of the path tracer at its default settings (`[Effects]
SkipFakeLightMeshes=1`, `Effects::FakeLightMeshReason`). It covers every kind in the survey: all beams, halos,
mist cards and glow decals, and 267 of 280 glow cards in placed models. The rest (`glowwhite01` and `glowparttiny`
sprites on a few engines and LEDs, Nuka-Cola bottle glows) are placed twice or less. For those the mod hides the
shape by its mesh key, which works where the object is placed loose, not where it is inside a static collection or
a precombine. No plugin change is needed.

### What gets a light

`fake_lights.classify` names each shape's kind from its shape name, texture and effect flags. Lighting-shader
shapes are never cards. Fire, smoke, water, weapon and a lamp's own bulb surface (`ColorWhiteUtility` without
falloff) are not fake lights. Per placed reference, the fake shapes of one fixture (within 48 units) are one site:

| Site | Result |
|---|---|
| mist, fog, glow fill, plain falloff card | hidden only: no lamp |
| steam, drips, sparks, generators, workbenches | hidden only: an effect prop, not a lamp |
| window glow, or a free-standing beam whose name names no lamp, outdoors | hidden only: the sun lights it |
| a card on a LIGH reference, or a model that attaches its own engine light | hidden only |
| a placed light within 128 units, or within 256 units and half its radius, that is not a fill | hidden only: lit already |
| window glow or shaft indoors | manual |
| a lamp with no light near it | hidden, plus a new light |

A new light is a spot when the site has a beam that does not swing: at the cone's apex, along its main axis, with
its half-angle (10 to 70 degrees). Otherwise it is a sphere at the glow's center. Its color is the card's tint
times the texture's mean color. It is as bright as the plugin makes a vanilla LIGH with the radius the card implies
and fade `0.6` times the card's glow strength (at most 1), through the engine-matched mapping, on a smaller emitter
with the same flux. `--fade` and `--intensity` scale them all. New lights closer than 64 units to each other are
one fixture's: a spot wins over a sphere.

### How the mod places a light

A Remix mod can only add a light under a replacement prim the game sends. The new light is a child of the nearest
placed light that keeps still (`light_<key>` of `light|<plugin>|<local ID>`): omni, no flicker or pulse, not off by
default, not initially disabled and without an enable parent, without a model, not moved by the fixture table, and
not a fill the plugin may leave out at any `FillLightMaxFade` (`fill_lights.Classifier`).
The parent is an `over`, so the game light stays. The child's translate is its offset from that light in Remix axes
(X and Y swapped), and its orient turns -Z onto the spot's axis. Remix adds the parent's position, as the parent is
a sphere without shaping. An exterior parent is within 2048 units.

Limits:
- With `[Output] ScaleEnabled=1`, generate with `--unit-scale` set to `UnitScale`.
- The child goes away when its parent light does (the game disables it, or its cell unloads).
- A fixture inside a static collection gets its light, but a missed shape in it is not hidden.
- `--cell` with an exterior cell sees only that cell's references, not the worldspace's persistent ones. Use
  `--world <EDID>@x,y,radius` for an exterior area.

### Run

```
python -B tools/light_placement/real_lights.py --data "<game>/Data" --out <mod folder> \
    --cell Vault111Cryo --world DiamondCity@2300,1400,1600 [--all] [--survey the research notes]
python -B -m unittest discover -s tests/real_lights
```

The mod folder gets `mod.usda`, `report.md` (per area: each new light with its position and why, then what is only
hidden, grouped by model) and `report.json`. The run reads the game's files in memory and writes nothing next to
them. The same data and arguments give the same files.

## Gobo textures

A LIGH with a gobo has its NAM0 path in a TESTexture at `TESObjectLIGH+0x190` (the BSFixedString at +0x198). The
generator loads it into `BSLight+0x158` (a NiTexture), which the deferred shader binds when the technique asks for
it. `ExtractedLight::goboTexture` holds the path: from the LIGH form for placed lights, from the NiTexture's name for
attached lights. Nothing sends it to Remix yet.

## Verified and not verified

Proven by static analysis: the generator always makes a NiPointLight; the shape, class and shadow table above; the
cone at `BSLight+0xA4`; the spot axis is world rotation row 0 (local +X); the LIGH FOV is a full angle in degrees;
the ExtraLight layout; the gobo offsets.

Not proven, logged instead:

- Hemi lights emitting in every direction (likely, see above).
- Shape 5 being an area light.
- The NiTexture name of an attached light's gobo being its file path.
- The Euler fallback axis. It is used only when the light has no live node, which means the engine is not drawing it
  either.
- The NiSpotLight outer angle unit (`NiSpotLight+0x19C`): only NIF NiSpotLights have one, the engine does not light
  them, and the plugin no longer reads it except as `spotOuterRaw` in the audit.

## Diagnostics

`[Logging] LogLights=1` prints one summary per cell and one for the engine list, with spot counts. A `[Lights] fill
lights (<mode>): F of N lights are fills (A ambient only), D left out, K kept with no real light near, X anchors
kept` line is printed whenever those counts change, whatever LogLights says. `[Logging]
LightAuditMax=N` prints one `[LightAudit]` line per light (up to N), with `src=ligh-ref` or `src=attached`, the
LIGH flags, `fill` (`none`, `fill`, `ambient` or `anchor`, see "Fill lights"), `class` (the NiLight), `bsLight` (the BSLight class), `shape`, `shadow`, `cosHalf`, `type`
(`sphere`, `sphere+cone` or `fixture`), `cone` (full angle, degrees), `coneSrc` (`bslight` or `ligh-fov`), `dirSrc`
(`live-row0` or `ref-euler-x`), `dir` and `gobo`. Lights within 1024 units of the player are audited once on a separate budget of 128, placed and attached alike, so
the lights next to the player are always logged.
The matching `[LightAudit] remix` lines show what Remix got, one per emitter: shape, shadow, type, emitter index,
cone half-angle, direction source (`fixture` for a disk, rectangle or cylinder) and gobo next to the size
(`sphereRadius`, `diskRadius`, `rectSide` or `cylinderRadius`) and radiance.
Host Settings > Lights > "Dump lights to the log" lists the lights near the player with their shape and cone, and a
fixture's kind (`attached` or `placed`), emitter count, up axis and scale.

One run to settle the open points: set these in `FO4RemixPlugin.ini`, stand next to a placed spot light and a powered
workshop floodlight, wait two seconds, then use "Dump lights to the log".

```ini
[Logging]
LogLights=1
LightAuditMax=600
[Lights]
SpotShaping=1
EngineLightList=1
```
