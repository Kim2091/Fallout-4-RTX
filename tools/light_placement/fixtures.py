"""Which part of each vanilla fixture glows, and which emitter stands for it.

Each rule names a model by a pattern over its path's end, and an addon node by
a pattern over its name. The first rule that matches decides. Positions and
sizes are never written here: the generator fits them to the model's
triangles. The exceptions are the street lamp disks, whose numbers are fixed.

A part is (kind, selection, options):
  bulb   a sphere per glowing piece
  tube   a cylinder per piece, between whatever crosses it
  lamp   whichever of a cylinder and a sphere sees out better (lanterns, cages)
  rect   a rectangle per piece, just in front of it
  disk   a disk per piece, just in front of it
  flame  a small sphere above a candle's wick
  lens   a spot's sphere in front of the lens, along the engine's axis
  keep   the game's position, sized to clear the fixture
  exact  a given disk
A selection is 'glow', 'g:<names>' for the glowing triangles of those shapes,
or '<names>' for all of their triangles.
"""

import re

FIX, SAME, LEAVE, OPEN = 'fix', 'same', 'leave', 'unresolved'

DOWN, UP = (0, 0, -1), (0, 0, 1)
RIGHT, LEFT, FRONT, BACK = (1, 0, 0), (-1, 0, 0), (0, -1, 0), (0, 1, 0)
Z = (0, 0, 1)


def part(kind, select='glow', **opts):
    return (kind, select, opts)


# The street lamp's disk. These numbers are the confirmed result.
STREET_LAMP = part('exact', 'LightOn002:1', center=(0.0, 0.0, 300.0), radius=25.0, dir=DOWN,
                   x=(1, 0, 0), light_height=212.71)


class Rule:
    def __init__(self, action, model, parts=(), node='', why='', **opts):
        self.action = action
        self.model = re.compile('(?:^|/)(?:%s)\\.nif$' % model, re.I)
        self.node = re.compile(node, re.I) if node else None
        self.parts, self.why, self.opts = list(parts), why, opts

    def matches(self, path, node=''):
        return bool(self.model.search(path) and (not self.node or self.node.match(node)))


def fix(model, *parts, **opts):
    return Rule(FIX, model, parts, **opts)


def same(model, why, **opts):
    return Rule(SAME, model, why=why, **opts)


def leave(model, why, **opts):
    return Rule(LEAVE, model, why=why, **opts)


def unresolved(model, why, **opts):
    return Rule(OPEN, model, why=why, **opts)


# ---- lights that a model makes ----

ATTACHED = [
    # Workshop, DLC and Creation Club LIGH models.
    fix('workshopstreetlamp03', STREET_LAMP),
    same('workshoplightbulbhanging01', 'the attach point is in the bulb (the reference fixture)',
         reference=True),
    fix('workshopstringoflightbulbs01', part('bulb', r'g:WorkshopStringofLightbulbs01:3', count=4)),
    fix('workshopcagebulbwalllight', part('bulb', r'g:Bulb001:3')),
    fix('workshopfancywalllighton0[12]', part('bulb', r'g:.*:21')),
    fix('workshopflourescentlightthin01', part('rect', r'g:FlourescentLightThin01:(1|24)', dir=DOWN,
                                               split=False)),
    fix('workshophightechceilinglight01', part('disk', dir=DOWN, split=False)),
    fix('workshophightechwalllight01', part('disk', dir=(0, -0.6, 0.8), split=False, push=16)),
    fix('workshophightechwalllight02', part('rect', dir=FRONT, split=False, push=10)),
    same('workshopmetalbarrel01staticfiregrating', 'fire: the light is in the flames over the coals'),
    fix('workshopoillamppost', part('bulb', r'g:flame002:[01]', split=False, radius=3.0)),
    fix('workshopstreetlamp01', part('disk', r'LightOn:0', dir=DOWN, split=False), floor=True),
    fix('workshopstreetlamp02', part('bulb', r'g:Bulb:3'), floor=True),
    fix('workshopsublight01', part('rect', dir=FRONT, split=False, push=16)),
    fix('workshoptablelight01', part('bulb', r'g:Bulb:3')),
    fix('workshoptablelight02', part('bulb', r'g:Bulb002:3'), shaded=True),
    fix('workshoptracklighting01', part('disk', r'g:.*:8', dir='normal', count=5)),
    fix('workshoptracklighting02', part('lens', r'g:.*:8', radius=4.0)),
    fix('workshoptracklightingground', part('disk', r'g:.*:8', dir='normal')),
    fix('dlc03lightoillampon_hanging', part('lamp', r'g:LampBody:1', axis=Z, split=False)),
    fix('dlc06_vltlight01fluorbox', part('rect', dir=DOWN, split=False, push=10)),
    fix('dlc06_vltlight02fluorres.*', part('rect', dir=DOWN, split=False)),
    fix('dlc06_vltlight04spotlit', part('disk', dir=DOWN, split=False, push=14)),
    fix('dlc06_vltlight05utilcage01mounted.*', part('lamp', axis=Z, split=False)),
    fix('dlc06_vltlight07utilfluor', part('rect', dir=DOWN, split=False)),
    fix('workshopindcatlight', part('lamp', r'g:GlassGlow:2', axis=Z, split=False)),
    fix('flourescentlightbulbsingle01brokenomni', part('tube', r'.*', split=False)),
    fix('wallemergencylight01flashomni', part('rect', r'WallEmergency:12', dir=LEFT, split=False)),
    fix('midcenturymodern01/lamp01', part('bulb', r'BulbON:0'), shaded=True),
    fix('midcenturymodern01/lamp02', part('bulb', r'BulbsON:0', gap=0.05)),
    fix('midcenturymodern01/lamp03', part('lens', r'bulb_ON:0', radius=3.5)),
    fix('candlebottlelit0[12]|skullcandle01', part('bulb', r'g:Flame.*', split=False, radius=1.6)),
    fix('plasticjackolantern0[12]', part('bulb', r'g:Flame.*', split=False, radius=1.6), shaded=True),
    fix('litspiderweb0[12]', part('bulb', r'g:LightsON:0', gap=0.05)),
    fix('pumpkinstringlights01', part('bulb', r'g:PumpkinLightsON:0', count=8)),
    fix('fsvfo4007/setdressing/stringlights0[123]', part('bulb', r'g:LightsON:0')),
    unresolved('scarytreebig01', 'the whole tree glows, and no sphere, cylinder, disk or rect covers '
               'it without holding its branches'),
    fix('eej_nukalampquantum', part('bulb', r'm_BulbOn:0'), shaded=True),
    fix('eej_nukalamp|eej_nukalampcherry', part('bulb', r'(m_)?Bulb_?On:0'), shaded=True),
    fix('spotlightcombatzone0[123]', part('lens', None, radius=9.0, push=14)),
    same('mq203animatedlight0[12]', 'the light is at the middle of its glowing disc'),
    same('dlc03driveinscreenfx0[12]', 'the light is in front of the projected picture'),

    # Workshop and placed fixtures with an addon light.
    fix('workshopceilingfanlight01', part('bulb', r'g:CeilingFanLightBulb:0')),
    fix('workshopcyclinglightbulb01', part('bulb', r'Lightbulb01:2')),
    fix('workshopconstructionlight01', part('lens', r'Lights:0', radius=5.0, count=2)),
    fix('workshop_hightechlightfloor07_on', part('lens', r'g:.*:1', radius=4.0)),
    fix('workshop_hightech(light)?ceiling(light)?.*',
        part('disk', dir=DOWN, split=False, fill=0.55)),
    fix('workshop_hightechlightfloor0[12].*', part('tube', r'g:GlassGlow:1', axis=Z, gap=0.05)),
    unresolved('workshop_hightechlightfloor03.*',
               'the stem runs up into the dome, through every shape that would cover it'),
    fix('workshop_hightechlightfloor05_on', part('tube', r'g:GlassGlow:1', axis=Z, split=False)),
    fix('workshopoillamp', part('lamp', axis=Z, split=False)),
    fix('workshopwaxcandle01', part('bulb', r'g:flame:0', gap=0.8, radius=1.6)),
    fix('workshopwaxcandleswallsconce', part('bulb', r'g:flame:0', gap=2.5, radius=1.6)),
    fix('dlc04waxcandleanim01light', part('flame', r'.*', split=False)),
    fix('dlc03workshoplanternbottle0[1-4]|dlc03workshoplanternbottlehanging03',
        part('lamp', r'WES_.*', axis=Z, split=False)),
    fix('dlc03workshoplanternbottlehanging06', part('bulb', r'g:Liquid.*', gap=0.01)),
    fix('dlc03workshoplanternbulbhanging02', part('bulb', r'g:Object596.*')),
    fix('dlc05conduit(ceiling|floor)light01a', part('lamp', r'g:(GlowingGlass|GlassGlow):2', axis=Z, split=False)),
    fix('dlc02nixietubelight01', part('lamp', r'WES_Glass:0', axis=Z, split=False)),
    fix('workshopstrobelight01', part('bulb', r'Housing:1')),
    fix('workshoptrafficlight01', part('disk', r'Red:5', dir=FRONT, fill=0.85), node='AddOnNode274'),
    fix('workshoptrafficlight01', part('disk', r'Yellow:6', dir=FRONT, fill=0.85), node='AddOnNode272'),
    fix('workshoptrafficlight01', part('disk', r'Green:7', dir=FRONT, fill=0.85), node='AddOnNode273'),
    unresolved('workshoprelaxsiren', 'the lenses are skinned effects, posed only in the game'),
    fix('mirrorball', part('lens', None, radius=2.5, push=8), node='AddOnNode82'),
    fix('mirrorball', part('bulb', r'Ball:0', split=False)),
    fix('dlc04_signstarportart02|dlc04_?workshop_lightboxstarportart01',
        part('rect', dir='light', split=False)),
    fix('dlc05_posteraframe0[1-6]', part('rect', dir=FRONT, split=False)),
    fix('dlc05_posterbframe0[1-6]', part('rect', dir=DOWN, split=False)),
    fix('dlc05marqueearrow.*', part('disk', r'WES_m_Bulbs.*', dir=FRONT, gap=0.2, push=14)),
    fix('dlc05marqueesign01', part('rect', r'g:LightbulbSigns_01:1', dir=FRONT, split=False, push=14,
                                        fill=0.85),
        part('rect', r'g:LightbulbSigns_01:1', dir=BACK, split=False, push=14, fill=0.85)),
    unresolved('wksdisplaycasewall0[23]a', 'the strip is sealed under the lid, so no emitter on it '
               'lights the room'),
    fix('terminalarcadecabinet0[12]', part('rect', dir=FRONT, gap=2.0, push=16)),
    fix('(hightechtv_01workshop|television)workshop(workshop)?variant(0[12])?',
        part('lens', None, radius=3.0, push=10)),
    fix('hightechtv_01workshopworkshopvariant', part('lens', None, radius=3.0, push=10)),
    fix('generatorlarge01', part('bulb', r'Lamp:3', split=False)),
    fix('mechdoorcontrol01', part('bulb', r'g:Light0[12]:[02]', mine=True)),
    fix('dlc04ceilinglightflicker', part('lens', r'g:DLC04CeilingLightFlicker:2', radius=3.0)),
    fix('dlc04_ls_nukacolabottlevictoryquartzcombo', part('lens', None, radius=2.5, push=24),
        node='AddOnNode62[78]'),
    fix('dlc04firealarmlight01', part('lens', r'g:m_Glow:7', radius=3.0)),
    fix('dlc04_streetlamp.*workshop', part('lens', r'g:.*', radius=6.0, gap=30.0)),
    fix('powerarmordisplay01', part('lens', None, radius=2.5, push=16), node='AddOnNode802'),
    fix('workshopvaultexteriorgeardoor01', part('lens', None, radius=4.0, push=16)),
    fix('inssynthproduction', part('lens', None, radius=6.0, push=16)),
    fix('light_gobo(pipfall|redmenace|zetainvaders)', part('lens', None, radius=4.0, push=16)),
    fix('anglerplant0[12]', part('bulb', r'AnglerPlant0[12]:0', near=4.5, split=False)),
    fix('dlc03_vimbottle_(captainsblend|quartz|refresh)',
        part('lamp', r'Bottle\w*:\d+|Glass:0', axis=Z, split=False)),
    fix('dlc04_nukacolabottle\\w+|dlc04_ls_nukacolabottle(quantum|victory)|props/nukacolabottlequantum',
        part('lamp', r'NukaCola.*', axis=Z, split=False)),

    # Lights that move with their owner.
    fix('brahminpacklampao', part('bulb', r'g:Low_Lantern005:1', split=False)),
    fix('sentrybotfacelight', part('lens', r'g:FaceGlow:0', radius=2.5)),
    fix('(dlc03_)?headrobobrain|robobrainactivator01|robobrainhead|robobraininchair',
        part('lens', None, radius=1.4)),
    fix('robot/parts/headprotectronconstruction', part('lens', None, radius=4.0)),
    fix('headprotectron', part('lens', None, radius=1.0)),
    fix('(dlc01)?turretspotlighteye(long)?', part('lens', None, radius=6.0)),
    unresolved('turretworkshopspotlighteye', 'the lamp is in the skinned turret, not in this model'),
    fix('pa_(x1|x2|horse)_(headlamp|helmetlamp).*|hellfire_headlamp.*',
        part('lens', None, radius=2.2, ahead=True)),
    fix('pa_(raider|t45|t51|t60|dc)_(headlamp|helmetlamp).*|gun_headlamp(0[12])?',
        part('lens', None, radius=1.8)),
    unresolved('actors/(dlc04/)?.*turret.*eye', 'the eye is in the skinned turret, not in this model'),

    # Kept where the game has them.
    unresolved('workshopelectricalpylon(switch)?01|waterpump(large|medium)01',
               'an indicator on the surface with only a glow sprite, so nothing gives its shape'),
    unresolved('jukebox01', 'the glow is skinned and animated inside the cabinet'),
    unresolved('memorylounger01', 'an animated light inside the pod, with no one glowing part'),
    unresolved('cauldronliquid01', 'the liquid surface is animated inside the pot'),
    unresolved('dlc02workshopbetawaveemitter01', 'the glowing slots ring an opaque column that any '
               'single shape would hold'),
    unresolved('vltworkshopreactor02superreactor', 'three glowing rings around an opaque core'),
    unresolved('workshoppowergeneratorfusion', 'five effect lights share one glowing core'),
    unresolved('powerarmordisplay01', 'the strips are far from these omni lights, with no pairing'),
    unresolved('dlc04gz_(consolepanel)?starcore(activator)?',
               'an indicator with no glowing shape in the model'),
    same('workshopcampfire01', 'fire: the light is in the flames'),
    same('dlc03consoleheadgear01', 'the light is below the headgear, clear of it'),
    same('dlc05conduit(ceiling|floor)radiator01', 'the light is outside the radiator, clear of it'),
    unresolved('workstationwoodcookingfireworkshop|workstationarmorb01',
               'a fire shut in the hearth, under a pot or in the forge'),

    leave('workshopvendorcounter\\w+', 'a hidden underglow with no lamp in the model'),
    leave('dlc05elevatorframe\\dfloor01', 'the cabin fill light, no lamp in the model'),
    leave('causticlightmotion|underwatercausticlight|dlc03vrlightmotion|dlc04lightmotion01|'
          'dlc04funhousespirllightmotion|dlc04nukaquantumlightmotion',
          'a moving fill or gobo light, no fixture'),
    unresolved('klaxonlight01glow', 'the lamp is a separate animated reference'),
    unresolved('vaultunderlightanimatedflicker', 'the model holds only the animated light'),
    unresolved('mq203animatedlightempty|memorylounger01light|strobelight01flash',
               'the model holds only the animated light'),
    unresolved('libertyprimehshackinglight', 'the model holds only the animated light'),
    leave('animatedlightstages|workingexamples/.*|testfxanimlightcolor|testoilfirering',
          'a developer test model'),
    leave('teleport\\w*|coreglowmpslight|fireflickerlight01|sparksintermittentomni(02)?|'
          'overheatmpslight|gunlgoverheatmpslight|libertyprimeimpactlight',
          'an effect light, never moved'),
    leave('.*explosion.*|.*projectile.*|.*impact.*|.*nuke(01)?', 'explosion, projectile or impact, '
          'never moved'),
    leave('effects/.*', 'an effect light, never moved'),
    leave('vehicles/.*|vertibird.*|vbird.*|.*/vertibird/.*', 'fire or engine effect, never moved'),
    leave('(dlc\\w+/)?weapons/.*|creationclub/\\w+/weapons/.*|ammo/.*|dlc04/ammo/.*|'
          'creationclub/ccsbjfo4003/.*|animobjects/.*|dlc01/animobjects/.*|dlc04/animobjects/.*|'
          'props/cigar/.*|furniture/broom/.*',
          'a weapon, muzzle, tool or hand-held effect, never moved'),
    leave('actors/.*|dlc04/clothes/.*', 'a creature, robot or character effect glow, no fixture'),
    leave('.*(sparks|fire|smoke|torch|damaged|extdmg|hatchfx|fxfire|mistfx).*',
          'an effect light, never moved'),
    leave('traps/.*|terminalonimprovised(workshop)?|workshop_windmillgenerator01|'
          'workbenchrobot|.*geardoor.*', 'sparks, arcs or fire, never moved'),
    leave('arcjetengine01|barreltank.*|explosion.*|enginecar01|oilslicklarge01|prydwen.*|'
          'primegroundattack01|libertyprimegantryexit01|powerbox_activator_wires_broken|'
          'teleporter.*|workshopteleporteremitter01|fogcondensor01|dlc04lodlightfx_fireworksdisplay',
          'a scripted effect, never moved'),
]


# ---- placed lights that serve a separate fixture ----

CANDLES = 'waxcandle0[1-6]|dlc03candlefusioncore0[1-5]'

PLACED = [
    fix('residentialstreetlamp01', part('exact', r'.*', center=(0.0, 0.0, 300.0), radius=25.0,
                                        dir=DOWN, x=(1, 0, 0)), floor=True),
    fix(CANDLES, part('flame', gap=0.6)),
    fix('lightoillampon(_handleup)?|lantern01', part('lamp', axis=Z, split=False)),
    fix('hightechlightfixture01[ab]?', part('disk', dir=(0.6, 0, 0.8), split=False, push=16)),
    fix('hightechlightfixture02[ab]?', part('rect', dir=RIGHT, split=False, push=12)),
    fix('ceilinglamp(short)?on|hoodedlamp0[123]', part('bulb', split=False), shaded=True),
    fix('lightfixture0[12]on', part('disk', dir=DOWN, split=False)),
    fix('lightfixture03on', part('bulb', split=False)),
    fix('sublight03wall(free)?|indcatlight0[12]on|cagebulb01|'
        'vltlight05utilcage01mounted(white|red)lit', part('lamp', axis=Z, split=False)),
    fix('emergencylighton01', part('disk', dir='normal', gap=2.0)),
    fix('hightechlight0[12]', part('disk', dir=DOWN, split=False)),
    fix('fancylighton0[12]|fancylightsingle01', part('bulb', gap=1.0)),
    fix('flourescentlight0[123]|flourescentlightthin0[123]', part('rect', dir=DOWN, split=False)),
    fix('flourescentlightthinhanging01', part('rect', dir='normal', split=False)),
    fix('desklamp01on', part('disk', dir='normal', split=False, push=10)),
    fix('desklamp02on', part('rect', dir='normal', split=False)),
    fix('dlc04_streetlamp.*on', part('disk', dir=DOWN, gap=30.0, push=10), floor=True),
    fix('roundlamp01', part('disk', dir=DOWN, split=False)),
    fix('wallemergencylight01', part('rect', dir=LEFT, split=False)),
    fix('lightbulbon01|floorlampnoshadeon', part('bulb', split=False)),
    fix('floorlamp01on', part('bulb', split=False), shaded=True),
    fix('metalofficelamp01', part('disk', dir=DOWN, split=False, push=8)),
    fix('ceilingfanlight01|prewarceilingfanlight01', part('bulb', split=False)),
    fix('dlc03lanternbottle0[1-4]|dlc03lanternbottlehanging0[134]',
        part('lamp', r'WES_.*', axis=Z, split=False)),
    fix('dlc03lanternbottlehanging05|dlc03lanternbulbhanging0[123]', part('bulb', r'g:.*', gap=0.2)),
    fix('vltlight04spot(lit|nobacklit)', part('disk', dir=DOWN, split=False, push=14)),
    fix('sublight01', part('rect', dir=RIGHT, split=False, push=16)),
    fix('cagelight(01|short)on', part('bulb', split=False)),
    fix('constructionlight_(flooron|standingon)', part('rect', dir=FRONT, split=False, push=10)),
    fix('vltlight01fluorboxlit', part('rect', dir=UP, split=False, push=10)),
    fix('exitsign(wall)?on01', part('rect', dir=BACK, split=False, push=8)),
    fix('dlc04_parkmaplight01on', part('disk', dir=DOWN, split=False)),
    fix('sublight02(hanging|wall|wallfree)', part('disk', dir=DOWN, split=False, push=10, fill=0.6)),
    fix('cagebulbwire0[1-5]', part('bulb', gap=0.6), reach=True),
    fix('flourescentlightbulbsingle', part('tube', r'.*', split=False)),
    fix('hightechlightceiling04_on', part('disk', dir=DOWN, split=False, fill=0.55)),
    fix('hightechlightfloor0[12]_on', part('tube', axis=Z, gap=0.05)),
    fix('hightechlightfloor05_on', part('tube', axis=Z, split=False)),
    fix('vltlight07utilfluorlit|vltlight02fluorreshall(halflit|lit)?',
        part('rect', dir=DOWN, split=False)),
    fix('tracklighting0[123]', part('disk', dir='normal', gap=1.0)),
    fix('inslightfixture02', part('disk', dir=DOWN, split=False)),
    fix('plasticjackolantern01', part('bulb', r'g:Flame.*', split=False, radius=1.6), shaded=True),
    fix('candlebottlelit01', part('bulb', r'g:Flame.*', split=False, radius=1.6)),
    fix('vltxmaslightsline0\\d\\w*', part('bulb', gap=0.3), reach=True),
    fix('redr_ext_light', part('lamp', axis=Z, split=False)),
]

# Models left out of PLACED although their lights repeat beside them.
PLACED_OPEN = [
    unresolved('hightechlightfloor03_on', 'the stem runs up into the dome'),
    unresolved('spotlightdetect01', 'a scripted searchlight with a moving head'),
    unresolved('emergencylightanim01', 'an animated rotating beacon'),
    unresolved('vltlight04spotnobacklitdouble', 'the lamp heads are off the model origin, two per '
               'reference, with no pairing'),
    unresolved('vltlight03resroom01lit', 'an L-shaped panel that no one emitter covers'),
    unresolved('inslightfixture0[13]', 'the recessed glow faces away from the lights beside it'),
    unresolved('hospitallights03standdamagedlit', 'a damaged head with partial lenses'),
    unresolved('hotelpillaratalllight_on', 'a glowing band around a solid pillar'),
]


def rule_for(rules, path, node=''):
    for r in rules:
        if r.matches(path, node):
            return r
    return None
