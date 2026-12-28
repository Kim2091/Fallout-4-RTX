#pragma once

// ---------------------------------------------------------------------------
// Glass classification ([Materials] TranslucentGlass, section [Glass]).
//
// Fallout 4 draws transparent glass as a separate effect-shader shape: a .bgem
// or NIF-embedded effect material, alpha blended (SRC_ALPHA with
// INV_SRC_ALPHA, or with ONE for a reflection-only layer), with the
// environment-map flag set. The game's look is a dim base color blended at the
// pane's opacity plus a cube-map reflection; the path tracer shows that as a
// milky, sunlit card. Classified shapes go to the runtime as a thin-walled
// translucent material instead.
//
// The rules (tools/glass/rules.py is the reference) read the effect material,
// the property flags, the blend state and the names. The texture statistics
// (UV-footprint alpha, alpha-test cut-out share, mean color) are measured
// offline and embedded (glass_data.inc, tools/glass/generate.py). Shapes and
// materials without a row skip the two texture tests.
//
// Data\FO4Remix\GlassOverrides.txt is checked first, one rule per line, first
// match wins:
//   on|off  mat|mesh|tex|shape  <lowercase substring>  [T=r,g,b] [ior=n]
// "on" still needs an effect shape that is not on the view model and not a
// skinned actor part without a glass name (below). Built-in rules follow the
// file's.
//
// Skinned world objects (the Porta-Diner, Eat-o-tronic and jukebox animate, so
// their models are skinned) are judged like any other shape. A skinned shape on
// an actor, or from a model under actors/, armor/, clothes/, weapons/ or
// powerarmor/, is judged only when a name says glass, none is excluded and it
// is not an effect's (ActorGlassName): the Protectron's canopy, Mr. Handy's
// lenses, helmet visors, eyeglasses. Membrane overlays (stealth, power armor
// shimmer, hit shaders), eye gloss and insect wings stay out.
// Additive layers are lights by what they add (color x texture color x vertex
// color x scale x alpha), not by color x scale alone: a lit lantern's globe
// is white x 2.13 but adds about 0.1.
// ---------------------------------------------------------------------------

#include <cstddef>
#include <cstdint>

namespace Glass {

    // What the resolver knows about an effect-shader shape.
    struct Input {
        uint64_t    propFlags = 0;       // merged SLSF1 | SLSF2 << 32
        bool        blend = false;       // alpha blend enabled
        uint32_t    vkSrc = 0;           // Vulkan blend factors
        uint32_t    vkDst = 0;
        bool        skinned = false;
        bool        onActor = false;     // the geometry hangs under an actor (ACHR), the player included
        bool        viewModel = false;
        const char* materialPath = "";   // the property's name (material file), any prefix
        const char* texturePath = "";    // base texture name, any prefix
        const char* shapeName = "";
        const char* meshPath = "";       // "meshes/...nif", or "" when unknown
        float       color[3] = { 1, 1, 1 };  // base color (gamma)
        float       alpha = 1.0f;        // base color alpha x property alpha
        float       scale = 1.0f;        // base color scale
        bool        hasFalloff = false;
        float       falloff[4] = { 1, 1, 1, 1 };  // start, stop cosines, start, stop opacity
        float       vertexAlpha = 1.0f;  // mean vertex alpha (1 without a color stream)
        float       vertexColor[3] = { 1, 1, 1 };  // mean vertex color (1 without a color stream)
    };

    struct Result {
        bool        glass = false;
        const char* why = "";            // rule that decided
        bool        named = false;       // a name says glass
        bool        colored = false;
        bool        hasStats = false;    // a texture-statistics row was found
        int         overrideLine = 0;    // 1-based line of the deciding override, 0 = none
        float       opacity = 0.0f;      // facing opacity
        // The game's own factor on the texture alpha: material alpha x facing
        // falloff x vertex alpha (opacity without the texture's mean alpha).
        float       shapeOpacity = 1.0f;
        float       transmittance[3] = { 1, 1, 1 };
        float       ior = 1.5f;
    };

    // True when the shape is glass. `out` gets the decision either way.
    bool Classify(const Input& in, Result* out);

    // A skinned actor part with these names may be glass: a name (material,
    // texture, shape) says glass, none is excluded (water, glow, wing, eye
    // gloss, reflex sight...), and the material file, or without one the
    // texture, is not under materials/effects/ or textures/effects/. Any
    // prefix; null is "".
    bool ActorGlassName(const char* materialPath, const char* texturePath, const char* shapeName);

    // Lowercase, forward slashes, everything before the last "materials/"
    // cut; "" for a name that is not a .bgsm or .bgem file.
    void NormalizeMaterialPath(const char* name, char* out, size_t cap);

    // Classified shapes this session (resolver attempts that became glass).
    uint64_t ClassifiedCount();
}
