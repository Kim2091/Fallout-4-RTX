#pragma once

// Which particle systems the runtime draws in its raster particle pass
// ([Effects] RasterSmoke) and which stay path traced, kept free of game and
// Windows headers so tests/particle_route can run it.
//
// Smoke, dust, steam and mist are alpha-blended cards that light nothing.
// Traced, every primary ray walks up to 128 of them in the unordered any-hit
// loop, which made the G-buffer pass cost 10.85 ms in heavy smoke instead of
// 1.5 to 4 ms. The raster pass draws them over the finished frame, sorted and
// lit like the traced ones, at the price of not showing in reflections,
// refractions or water. Everything that glows (fire, sparks, muzzle flashes,
// explosions, plasma) stays traced, so its light and reflections stay.
// Smoke the runtime colours through a palette lookup goes raster too: the
// batch samples the albedo the runtime made for its material (palette, bands
// and alpha ramp applied), under the made texture's hash (RasterTexture).

#include <cstddef>
#include <cstdint>

namespace ParticleRoute {

// VK_BLEND_FACTOR_SRC_ALPHA / ONE_MINUS_SRC_ALPHA: plain alpha blending, which
// the particle resolve also gives multiplicative systems.
constexpr uint32_t kSrcAlpha = 6;
constexpr uint32_t kOneMinusSrcAlpha = 7;

// Soft fade against the scene, in FO4 units (about 45 cm). Smoke puffs are
// 100 to 500 units wide, so a fade this long hides the hard line where a
// card cuts into the ground without thinning small puffs.
constexpr float kSoftDistance = 32.0f;

// What decides a system's route, read from its resolved mesh.
struct System {
    bool     alphaBlend = false;
    uint32_t srcBlend = 0;
    uint32_t dstBlend = 0;
    float    emissiveIntensity = 0.0f;
    bool     viewModel = false;
    uint64_t textureHash = 0;      // diffuse texture, 0 = none
};

enum class Reason : uint8_t {
    Raster = 0,       // drawn by the raster particle pass
    NotBlended,       // alpha tested or opaque: it can cover what is behind
    NotAlphaBlend,    // additive or another blend mode: it adds light
    Emissive,         // it glows, so its light and reflections matter
    ViewModel,        // first-person effects stay with the view model
    NoTexture,
    Count
};

inline const char* ReasonName(Reason r) {
    switch (r) {
    case Reason::Raster:        return "raster";
    case Reason::NotBlended:    return "not blended";
    case Reason::NotAlphaBlend: return "additive";
    case Reason::Emissive:      return "emissive";
    case Reason::ViewModel:     return "view model";
    case Reason::NoTexture:     return "no texture";
    default:                    return "?";
    }
}

// The route a system would take with [Effects] RasterSmoke on and a runtime
// that draws particle batches. Fixed for the system's resolve.
inline Reason Classify(const System& s) {
    if (!s.alphaBlend) return Reason::NotBlended;
    if (s.srcBlend != kSrcAlpha || s.dstBlend != kOneMinusSrcAlpha) return Reason::NotAlphaBlend;
    if (!(s.emissiveIntensity <= 0.0f)) return Reason::Emissive;
    if (s.viewModel) return Reason::ViewModel;
    if (s.textureHash == 0) return Reason::NoTexture;
    return Reason::Raster;
}

// The made albedo of an effect material with a palette lookup is kept apart
// from the lighting shader's version of the same texture (the runtime keeps
// one made albedo per hash). Shared with the material code.
constexpr uint64_t kEffectPaletteMadeSalt = 0xE7037ED1A0B428DBULL;

// Where a system's albedo comes from, read at its resolve.
struct AlbedoSource {
    uint64_t diffuseHash = 0;  // the material's diffuse texture hash
    bool     mapped = false;   // the runtime makes it from blocks ([Performance] VNextTextures)
    bool     palette = false;  // the made albedo runs a palette lookup
    uint64_t bandsHash = 0;    // its made hash with palette row bands, 0 = no bands
};

// The texture hash a raster batch samples so it matches the traced material:
// the diffuse itself when it is a plain upload, else the albedo the runtime
// made for the material (palette, bands, alpha ramp and floor applied).
// Mirrors the made hash the material code sends.
inline uint64_t RasterTexture(const AlbedoSource& a) {
    if (!a.mapped || !a.palette) return a.diffuseHash;
    if (a.bandsHash != 0) return a.bandsHash;
    return a.diffuseHash ^ kEffectPaletteMadeSalt;
}

// This frame's route: raster only for a raster-class system while the setting
// is on, the runtime has the export, and its texture is ready to sample (a
// plain upload, or a made albedo whose material exists).
inline bool UseRaster(Reason cls, bool settingOn, bool runtimeSupports, bool textureReady) {
    return cls == Reason::Raster && settingOn && runtimeSupports && textureReady;
}

// [Effects] SmokeInReflections: a raster system is also sent as a traced copy
// that only secondary rays see (reflection, refraction, bounced light), so it
// shows in mirrors, glass and water. Not for the player's own effects, which
// would otherwise sit in every reflection of the player, and only on a
// runtime that reports remixapi_InstanceInfoRayVisibilityEXT (an older one
// would show the copy to camera rays as well, next to the raster one).
inline bool UseSecondaryCopy(bool raster, bool settingOn, bool runtimeSupports, bool playerOwned) {
    return raster && settingOn && runtimeSupports && !playerOwned;
}

// The runtime turns a traced copy into intersection billboards (no triangle
// BLAS) only while every index fits 16 bits: at most 65536 vertices.
constexpr size_t kSecondaryBillboardMaxQuads = 65536 / 4;

// The unordered steps a PSR ray walks while traced copies are sent
// (rtx.unorderedResolve.psrMaxSteps; the runtime's own default is 128). 32 is
// what indirect rays use; past about 32 overlapping smoke cards the smoke is
// nearly opaque anyway.
constexpr int kSecondaryPsrMaxSteps = 32;
constexpr int kDefaultPsrMaxSteps = 128;

// Moves the quads (four corners each) whose corners are not all fully
// transparent to the front, keeping whole vertices (normals included) and
// their order. Returns the quads kept. The traced copy sends these only: a
// dead quad the capture collapses to zero area would make the runtime reject
// the whole system as billboards.
template <typename V>
size_t CompactLiveQuads(V* v, size_t quadCount) {
    size_t written = 0;
    for (size_t q = 0; q < quadCount; ++q) {
        const V* c = v + q * 4;
        if (((c[0].color | c[1].color | c[2].color | c[3].color) & 0xFF000000u) == 0) continue;
        if (written != q) {
            for (int k = 0; k < 4; ++k) v[written * 4 + k] = c[k];
        }
        ++written;
    }
    return written;
}

// Copies the quads (four corners each) whose corners are not all fully
// transparent, which is how the capture writes a dead particle. Vertex types
// only need position[3], texcoord[2] and color (0xAARRGGBB). Returns the quads
// written to `out`, which must hold quadCount * 4 vertices.
template <typename In, typename Out>
size_t CopyLiveQuads(const In* in, size_t quadCount, Out* out) {
    size_t written = 0;
    for (size_t q = 0; q < quadCount; ++q) {
        const In* c = in + q * 4;
        if (((c[0].color | c[1].color | c[2].color | c[3].color) & 0xFF000000u) == 0) continue;
        Out* o = out + written * 4;
        for (int k = 0; k < 4; ++k) {
            o[k].position[0] = c[k].position[0];
            o[k].position[1] = c[k].position[1];
            o[k].position[2] = c[k].position[2];
            o[k].texcoord[0] = c[k].texcoord[0];
            o[k].texcoord[1] = c[k].texcoord[1];
            o[k].color = c[k].color;
        }
        ++written;
    }
    return written;
}

}  // namespace ParticleRoute
