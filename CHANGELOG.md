# Changelog

## Alpha 1.4.1

- **The new plants are in settlements too.** Around Sanctuary and in many other places the game bakes several plants into
  one mesh. Those kept their old flat look, among them the hedges and vines of Sanctuary. They are replaced now.
- **More new plants:** four privet hedges, hedges of the Glowing Sea, hollies, plants on cliffs and seaweed on the shore.
- **The ground in Diamond City is back.** It looked smeared and had black gaps along the walls. The ground around other buildings
  had the same fault.
- **No more black patches on signs and sheet metal,** for example on a market stall in Diamond City, and the stop sign in
  Concord shows its front.
- **Painted window frames, porches and shop fronts have their colour.** They were white.
- **Lights and objects no longer vanish while you stay in one place.** Things out of sight were removed after 10 to 20
  minutes, together with their light and shadow.
- **Doors, lamps and other painted things no longer turn blurry** when the game loads their sharper texture.
- **The Glowing Sea and rad storms are yellow** from dawn to night, no longer red or too dark by day, and the Glowing Sea has
  its even haze instead of clouds. The two "dark skies" weathers have a grey sky instead of a sunny blue one.
- **Dark rooms flicker less** after loading and after the light changes.
- **DLSS frame generation should no longer drag the crosshair, bars and text along** when you turn. We couldn't test this
  one ourselves, so please tell us how it looks. "Interpolate HUD" in the Remix menu brings the old way back.
- **Road signs and mushrooms no longer glow white at night.**
- **Less bloom:** a bright sky no longer lays a white veil over the picture.
- **The look of the plants is in the simple Alt+X menu** under "Game Settings", and there is a slider for how dark dull weather gets.
- **No more error when you quit.** The game could end with a crash report although everything was saved.
- **The statistics in the corner stay hidden when the plugin did not load.** Nothing could remove them in that case.
- **Light is more accurate:** every lamp is counted in places with more than 255 lights, reflections past fences and leaves are
  sharper, very dark colours keep their light, and no pale squares of haze show in closed rooms.
- **Setup program 1.2.0:** it can make the larger zip of this version.

## Alpha 1.4.0

- **New trees, bushes, grass, fences and more.** Things that the game draws as flat pictures with holes are now real
  models with new textures: leaves, twigs, blades of grass, wires and grates. They come as two Remix mods,
  `FO4RTX-Plants` and `FO4RTX-ManMade`, in `rtx-remix\mods`. Delete one of these folders if you don't want it. Not every
  plant and object has a new model yet.
- **Choose how the plants look:** dead (as in the game), autumn, summer or winter. Alt+X > "Foliage: look of the new
  plants", or `PlantLook` in `FO4RemixPlugin.ini`.
- **Blood, bullet holes, puddles and stains are there.** The game projects these marks onto walls and floors, and none of
  them showed before. That also goes for about 24,700 puddles, moss patches, rust stains and leaves placed in the world.
  Marks on doors and other moving things don't show yet.
- **Raindrops show the scene behind them,** upside down and bent like in a real drop.
- **Painted things have their own colours.** Some painted walls, metal panels, crates and machines took the
  colour of another part of the same building. A few brick walls and shop fronts are still wrong.
- **Light comes through leaves and grass** when the sun is behind them.
- **Lamps glow in the colour the game gives them:** red bulbs in cages, warm subway lamps, the windows of Diamond City, the
  blue fungus of the blasted forest and the eyes of feral ghouls.
- **Flames, mist and burning logs** glow as in the game. Smoke, mist and glows fade out softly where they meet a wall or floor.
- **Menus and displays of other mods show again** on top of the picture. Before, they were invisible but still took your
  mouse and keys.
- **Mods that change bodies while you play** now change what you see, too.
- **Long mod lists:** the game asks for a settings file of every plugin at the start. That is quick now, and the limit
  on open files is higher.
- **High preset:** corners and doorways no longer glow red at dusk.
- **Water and glass mirror their surroundings again.** They had lost their mirror image in alpha 1.3.3.
- **Water no longer breaks the sun into white spots.** It has fine, calm waves now, as in New Vegas RTX 1.4.0. The Alt+X menu
  has a switch for the game's own waves and a setting for how strong the new ones are.
- **Faster pictures:** leaves, twigs and other things with holes in their texture cost less light tracing, and work that
  never reaches the picture is left out.
- **A crash when a place has nothing to draw yet is fixed,** for example right when ray tracing starts.
- **A hang while shaders compile is fixed.** The last shader could wait forever. That could freeze the first
  start after an update, quitting, or a scene capture. We have only seen it on Linux so far.
- **A rare crash during play is fixed.** Two parts of the program could use the same list at the same moment, for
  example when the sun moved on.
- **Short hitches with NVIDIA Reflex are fixed.** The game waited for an answer of the graphics driver that sometimes
  came 10 to 50 ms late, although the card was done.
- **People and creatures whose look changes, for example while they fade, cost less.** Their geometry is no longer
  built again each time.
- **People with cutout hair or clothes no longer ask for new video memory in every frame** while they move.
- **Loading the world around you costs less.** The lists of everything in the scene were made anew over and over while
  new parts arrived.
- **Light from glowing things no longer comes from the wrong object for a moment** when parts of the world load or
  disappear.
- **If DLSS cannot start, the picture stays.** That mostly happens when video memory is nearly full. The game now
  switches to FSR, XeSS or TAA-U by itself, and both menus say what happened.
- **DLSS also works where only Ray Reconstruction is missing,** for example with an older driver. Before, the picture
  was drawn small and stretched to the screen until you opened the upscaler menu.
- **No more endless wait after a graphics error.** When the card runs out of memory or a frame cannot be shown, the
  game goes on or closes with a message in the log.
- **More crash causes are fixed,** mostly with little video memory left, while a save loads or with unusual objects.
- **Texture and mesh replacements made with Remix are shown right.** Some textures were too dark, mirrored copies were
  inside out, and very large meshes with holes in their texture could show the holes in the wrong places. Replacement
  meshes also need less memory.
- **Surfaces no longer vanish for good** after the game has drawn them once as a see-through or glowing layer.
- **Particle effects from replacement mods no longer take each other's material,** and very small particles are drawn.
- **Drifting fog wisps no longer change all at once** while you walk through the open world.
- **No more flat band in the haze** along the horizon and around roofs and posts.
- **Coloured effects glow in their own colours again.** Some glowed plain white since alpha 1.3.3.
- **Particles, dust, lights and sun shafts in the haze stay in place in large worlds.** The game moves its centre point
  now and then while you travel, and for a moment these did not follow. In the rain, the wet ground also went dry for a
  moment.
- **Things that look solid are treated as solid.** The game marks about 3,300 shapes as if they had holes, such as tree
  trunks, metal floors and machines, although nothing is cut out of them. That cost time for nothing. If a texture mod
  does cut holes into such a shape and they are now filled, set `SolidShapes=0` in `FO4RemixPlugin.ini`.
- **For makers of replacement mods:** the names (`geom|...`) of pieces that the game merges change once with this
  version. Replacements that you made for merged pieces need the new name.
- **Things that stand still can change their colour or fade.** Before, they kept the look they first appeared with.
- **Tree sway:** a possible crash is fixed, and trees no longer stop moving when their textures load in higher quality.
  Tree sway is still off by default.
- **Replaced textures no longer lose their detail while they are in view.**
- **The three settings of moving faces have new names** in `[Skinning]`: `LiveFaces`, `FaceEveryTicks` and `FacesPerTick`.
  They work as before.
- **The settings file keeps what you typed.** Saving in the Alt+X menu no longer drops lines or notes that you wrote
  into it by hand.

## Alpha 1.3.4

- **The new haze costs much less.** Its lighting is worked out on a coarser grid, with lookup tables
  and a shadow map for the sun. In four test runs on an RTX 4070 Ti it went from 4.8-5.9 ms to
  1.2-1.4 ms per frame. Thin wisps of rolling fog have a slightly different shape than before.
- **First test build for Fallout 4 1.10.984 (Steam, F4SE 0.7.2).** Everything the mod needs was found in
  that version, but nobody has played on it yet. Please send the report zip of your first session.
- **Objects no longer vanish and pop back** when you turn the camera away and back. This was worst in
  interiors like the Museum of Freedom.
- **Big interiors are complete from the start.** In places like the Cambridge police station, the Big
  Dig and Red Rocket, rooms are there before you walk into them and right after loading a save.
- **Terminals and the Power Armor Pip-Boy show on their screens on 1.10.163** (Steam and GOG), not as a
  flat panel. Radial blur in scopes and VATS follows the game there too.
- **Foliage should run faster.** Big plants and trees now get the speed-up for see-through leaves that
  small ones already had, and it no longer gets lost while you play. We have no numbers yet.
- **There should be fewer stutters while moving.** Objects keep their full detail farther out, so the
  ray tracing scene is rebuilt less often. Small moving parts of characters cost less too. If you run out of video
  memory, set `MeshLodDistanceScale=1` in `FO4RemixPlugin.ini`.
- **Tree sway costs less** if you turned it on. It is still off by default.
- **Glass, water and mirrors in front of the sky** are no longer too bright.
- **One texture that fails to load no longer leaves all later ones blurry** until you restart.
- **Crash fixes** for lights that go away and come back, for the Remix menu while a save loads, and for
  lights with broken values from a mod.
- **Distant fog is no longer black** when you look down from very high up.
- **Two timing tests in the Alt+X menu** (General tab, "Timing Tests"). They measure what the sky, the
  haze and other effects cost on your PC and write it to the report. You don't need them to play.
- **Half-rate clouds**, off by default: Alt+X > Graphics > Cloud Settings > Cloud Resolution > Half.

## Alpha 1.3.3

- **No more black window at start on PCs with Intel graphics.** With an Intel integrated GPU turned on
  (or some overlays and Vulkan layers), the game could hang on a black window before the first
  picture. Fixed. If a start still hangs for two minutes, the report zip now holds a small dump that
  shows us where.
- **Trees can sway in the wind (off by default).** Loose trees and bushes up to 180 m away move with
  the game's wind. Turn it on in Host Settings with "Foliage: trees sway in the wind", then press
  Re-resolve. It costs about 10 fps, and trees that the game merges into bigger meshes (most trees
  in and near settlements) still stand still, so it is off for now. Grass doesn't sway yet.
- **Smoke is much faster.** Smoke, dust, steam and mist are drawn without ray tracing, so thick smoke
  (fire barrels, foggy Diamond City) no longer slows the game down. They still show in mirrors, glass
  and water. Fire, sparks and explosions stay ray traced. Particles also cost less in general.
- **Loading screens fade to black again**, as in the game.
- **Characters keep their build.** Thin, muscular and heavy characters were all drawn slimmer than in
  the game.
- **Pip-Boy screen readable in dark places.** It no longer turns into a flat bright green panel when
  the picture brightens a dark scene. Glowing gun sights no longer bloom into a green cloud at night.
- **Strong red lamp light no longer clips** (the Dugout Inn, Diamond City at night), and the game's
  colour grading is at half strength by default.
- **Outdoor lights follow the hour.** Lights the game turns off in daytime stay off, so Diamond
  City's walls are no longer flooded red.
- **Hanging ceiling lamps** light the room from the bulb instead of glowing white all over.
- **Glass:** dirty glass is no longer far too dark; the Porta-Diner, oil lanterns, ceiling lights,
  robots (Takahashi's head), helmets and vehicles get their glass back.
- **Water** takes its colour and clarity from the game's water types. The ground under water keeps
  its sky light instead of going dark.
- **Skin:** no more yellow patch on the back of the neck; skin tint follows the game.
- **Effects:** weaker lens flares on shots at night, softer particle edges, the laser rifle's muzzle
  ring fades out as in the game, fire and spark particles no longer draw as stretched strips, and the
  scope blur only shows when the game shows it.
- **Decals:** the "111" on the Vault suit is yellow again instead of a clear mirror.

## Alpha 1.3.1

- Diamond City and other lamp-lit places are no longer far too bright around sunset and sunrise. Dark
  outdoor areas can be dimmer than in the game at those hours for now.
- Lamps, fires and signs no longer make the haze around them glow. To turn it back on, use
  **Light Glow in Haze** in the Remix menu.
- Nothing else changed since alpha 1.3.

## Materials

- **New materials system.** Surfaces handle light in a more physically correct way:
  - rough metals no longer go dull;
  - painted cars, lacquer, ceramics and similar surfaces get a clear coat on top;
  - cloth gets a soft sheen at grazing angles.
- **No more grey veil** on dark ground, terrain and other matte surfaces. They had too much
  sky reflection at grazing angles and in crevices.
- Pre-war objects are no longer far too glossy.
- Dirt and wear on chrome look like grime again, not bright white blotches.
- Leaf piles keep their cut-out shape.
- Mr Handy, protectrons and some turrets no longer look like mirrors, and Mr Handy has its colours
  back.
- Codsworth is shiny again before the war, not dark and flat. Fridges, mixers and coffee pots no longer
  look gold.
- Stubble fades out softly on the neck instead of ending in a hard edge.
- Objects scrapped in workshop mode disappear from the ray-traced world too.
- Skin-tinted bodies match their faces, with no seam at the neck.
- Wet films and puddle decals look like water, not metal.
- **See-through glass.** Windows, bottles and display cases are clear, with real reflections.
- Floors and other matte surfaces no longer look wet or polished.
- **Underwater looks like water:** murky and tinted.

## Haze, fog and weather

- **New haze.**
  - Trees, cliffs and roofs cast shadows in the air.
  - A low sun behind hills and mountains no longer makes the air in front of them glow.
  - Sky light and sunlight only come into buildings, caves and narrow streets through windows,
    doors and openings, so rooms no longer fill with bright sky haze.
  - Fog no longer shows through thin walls, and the haze no longer smears across door frames and
    window edges. A faint fog edge can still show along some wall edges.
  - Reflections indoors no longer pick up bright outdoor haze.
  - Fog sits on water instead of the lake bed, and low fog drifts slowly past in small wisps.
  - The fog circle that followed you around in dark areas is gone.
- **Weather presets now ship with the mod.** Each game weather has its own Remix sky, and the sky
  follows the game's own fog and sunlight as the weather changes.
- Switching weather no longer leaves square blocks in the clouds.
- **Remix rain and snow**, drawn at their true size. Lamps light the rain near them.
- Rain wets and darkens surfaces that are open to the sky. They dry about two minutes after it stops.
- Rain stops under roofs, awnings and overpasses, and no longer turns dark along a line at the horizon.
- No more dark band at the horizon when it rains.
- Lightning flashes with the game.
- Rad storm lightning stays in the distance instead of flashing right in front of you.
- Rainy nights are lit by the moon.
- Storm skies are fully overcast.
- There is always a little haze in the distance, also on clear days.

## Sky and colours

- **The sun is where the game's sun is.** Before, it was rotated about 90 degrees.
- The sun sets properly instead of rising again after sunset.
- Nights take the game's blue moonlight instead of a grey one, with a full moon every night so they
  are equally bright, as in the game.
- **Clear noon no longer looks washed out:**
  - the game's fog stays off the sky;
  - the brightness curve follows the game's own;
  - the game's own colour tables are used, so colours are as strong as in the original.
- Stains on building walls no longer glow at night.
- Cave and fungus lights keep their green.
- **Lamps light their surroundings properly.** Game lights are brighter, so lamp-lit rooms, caves
  and streets at night are no longer near-black.
- **Interiors are much closer to the game's brightness.** Dim rooms were darkened as if it were night.
- **No more missing walls after a load.** Walls and objects behind you are there right away, so sun
  and sky light no longer leak in until you turn around.
- Closed interiors such as the Prydwen's decks no longer get daylight through gaps in the model.
- Each session starts with a different cloud layout.
- No stripes on cloud sides at a low sun.

## Effects

- **The game's screen effects:** explosion flashes, blur, radial blur and the damage tint.
- **The game's lens flares.**
- Heat haze and shockwave distortion.
- Explosions, fire and sparks glow the way the game draws them and light their surroundings.
  - Fire uses the game's colours per particle.
  - Animated effects fade as in the game.
- Weapon and explosion lights light the scene.
- Sharpening no longer draws a black ring around the sun.

## World and interface

- **Menus after starting a new game show up.** Character creation, dialogue choices and the HUD could stay
  invisible until you loaded a save.
- Faces in the character editor are no longer far too bright.
- **Faces move smoothly.** Talking and blinking faces kept jumping back to a blank expression for a moment.
- Interiors such as the Museum of Freedom no longer show the distant landscape cutting through the
  rooms, and it no longer stays stuck after you leave.
- Bits of the HUD no longer float in the world, show up in reflections or cast shadows.
- Interior windows show daylight.
- Everything now uses Fallout 4's true scale. Rain, snow, wet areas and some lighting effects are
  the right size.

## Performance and stability

- **Frame generation fixes:**
  - turning on frame generation no longer crashes the game;
  - DLSS frame generation no longer leaves a black screen.
- **First launch is much shorter.** The shader wait drops from up to ten minutes to about one.
- No more long freeze in the first seconds in the world after the first launch.
- The shader cache is no longer rewritten every 30 seconds. That was about 3 GB of disk writes per
  session.
- **Less graphics memory wasted with large mod lists.** Remix kept memory it no longer used when the
  game swapped textures in and out, which could fill the card. It now hands back much more of it. The
  card can still fill up for a few seconds after fast travel.
- Long sessions keep their speed. Before, after about an hour and a half, foliage and fences stopped
  getting their fast see-through shapes and frame times climbed.
- Fixes for textures from mod packages that could show or unload too early.
- Indoors, the brightness no longer pumps up and down.
- The report zip now records more about startup, to help with startup freezes.
- The renderer's log no longer fills up with the same warning after a few minutes, so the report
  zip keeps the whole session.
- The FPS counter in the corner is off by default. The README says how to turn it on.
- `FILES.txt` now also lists the folders the mod adds, so an uninstall can remove them.

## For modders

- **Material table.** Coat, sheen and metal tint per material, in `Data\FO4Remix\Materials`.
- **MeshOverrides** accepts hand-made meshes. The modding guide in the plugin docs has the steps.
- Re-resolving materials from the menu now updates objects already loaded.
