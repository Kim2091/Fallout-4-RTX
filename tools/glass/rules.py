"""The classifier, written against fields the plugin has at runtime (effect material, property flags,
alpha state, names, and one alpha statistic of the base texture)."""
import re
POS = re.compile(r'glass|window|windshield|windscreen|bottle|jar|beaker|vial|flask|testtube|ttube|lens|visor|canopy|dome|cooler|aquarium|displaycase')
NEG = re.compile(r'water(?!_?cooler)|foam|fluid|mud|muck|drip|drops|splash|stream|frost|fogged|blood|spit|smoke|misttile|mistjet|'
                 r'fire|flame|glow|beam|bubble|holo|membrane|noise|scan|swirl|puddle|egg|eyewet|eyegloss|eyes|reflex|reticle|'
                 r'scope|nixie|wing(?![a-z_])|wingbit|(?<!wind)screen|marker|decal|stain(?!ed)|shadow|neon|liquid|marquee|bulb')
PATH_NEG = re.compile(r'^(meshes/)?(interface|effects|loadscreenart|interiors/brain|sky|markers)/')
# Models worn or carried by actors, and creatures. A skinned shape from one of them (or on an actor at runtime) is
# glass only when its names say glass (actor_glass_name): the Protectron's canopy, helmet visors, eyeglasses. The
# other skinned effect shapes on actors are membrane overlays (stealth, power armor shimmer, hit shaders), insect
# wings and eye gloss. Skinned world objects (the Porta-Diner, Eat-o-tronic and jukebox, which animate) are judged
# like any other shape.
# Not modelled here: which geometry the plugin's effect capture takes at all (src/effect_geometry_type.h). Actor
# and armor parts are BSSubIndexTriShape (shapes.pkl 'type'), taken only as actor glass since 2026-12-15; before
# that the capture dropped them, so this check said the Protectron canopy passed while the game never judged it.
WORN_PATH = re.compile(r'(^|/)(actors|armor|clothes|weapons|powerarmor)/')
O_MAX = 0.85            # facing opacity above this is frosted or near-opaque
O_MAX_NAMED = 0.95      # the same limit when a name says glass
CUT_MAX = 0.10          # share of the UV footprint the alpha test removes; above this the shape has holes
EMIT_MAX_ADD = 1.2      # additive: the light the layer adds (added_light) above this is a light
EMIT_MAX_BLEND = 1.5    # alpha blend: same test
ALPHA_MIN = 0.02        # shapes at or below this alpha are invisible helpers

def facing_opacity(s):
    ta = s['tex_alpha'] if s['tex_alpha'] is not None else 1.0
    vc = s['vc_alpha'] if s['vc_alpha'] is not None else 1.0
    return min(1.0, max(0.0, ta * min(s['alpha'], 1.0) * s['facing'] * vc))

EFFECTS_PATH = re.compile(r'^(materials|textures)/effects/')

def actor_glass_name(s):
    """A skinned actor part may be glass: its material, texture or shape name says glass, none says water, glow,
    wing and the like, and it is not an effect's. A membrane overlay (stealth, power armor shimmer, hit shaders)
    has no material file and draws with a textures/effects/ texture; a glass material file may use a plain colour
    texture from there (the space bots' spaceglass, the X-02 tesla glass), so with a material file only its own
    path counts."""
    names = ' '.join((s['mat'], s['tex'], s['shape'])).lower()
    source = (s['mat'] or s['tex'] or '').lower()
    return bool(POS.search(names)) and not NEG.search(names) and not EFFECTS_PATH.search(source)

def added_light(s):
    """What an additive layer adds at most, per channel: colour x texture colour x vertex colour x colour scale,
    times texture alpha x alpha x vertex alpha (the blend is SRC_ALPHA, ONE). The glow layer on a lit oil lantern's
    globe is white x 2.13, but its texture (0.23) and vertex colour (0.38) keep what it adds near 0.1."""
    rgb = s.get('tex_rgb') or (1.0, 1.0, 1.0)
    vc = s.get('vc_apply')
    vrgb = (s.get('vc_rgb') or (1.0, 1.0, 1.0)) if vc else (1.0, 1.0, 1.0)
    va = s['vc_alpha'] if vc and s['vc_alpha'] is not None else 1.0
    ta = s['tex_alpha'] if s['tex_alpha'] is not None else 1.0
    c = max(s['color'][k] * rgb[k] * vrgb[k] for k in range(3))
    return c * (s['scale'] or 0) * ta * min(max(s['alpha'], 0.0), 1.0) * va

def classify(s):
    if not (s['effect'] and s['blend'] and s['envmap']): return False, 'core: not a blended env-mapped effect shape'
    additive = (s['src'], s['dst']) == (6, 0)
    if not additive and (s['src'], s['dst']) != (6, 7): return False, 'blend mode'
    if s['soft'] or s['decal'] or s['refraction']: return False, 'soft/decal/refraction flag'
    if s['skinned'] and (s.get('actor') or WORN_PATH.search(s['nif'])) and not actor_glass_name(s):
        return False, 'skinned on an actor'
    if s.get('viewmodel'): return False, 'view model'
    if PATH_NEG.search(s['nif']): return False, 'mesh path'
    names = ' '.join((s['mat'], s['tex'], s['shape'])).lower()
    m = NEG.search(names)
    if m: return False, 'name: ' + m.group(0)
    pos = bool(POS.search(names))
    emit = added_light(s) if additive else max(s['color']) * (s['scale'] or 0)
    if emit > (EMIT_MAX_ADD if additive else EMIT_MAX_BLEND): return False, 'emitter'
    # Additive layers too: the blend scales the whole layer, reflection included, by alpha. The additive ones at 0
    # are water streams the game fades in while a tap runs (a sink's Cylinder001 has no name that says so).
    if s['alpha'] <= ALPHA_MIN: return False, 'invisible'
    o = 0.0 if additive else facing_opacity(s)
    s['opacity'] = o
    if o > (O_MAX_NAMED if pos else O_MAX): return False, 'near-opaque (%.2f)' % o
    if s.get('cut', 0.0) > CUT_MAX: return False, 'cut-outs'
    return True, 'glass' + (' (named)' if pos else '')
