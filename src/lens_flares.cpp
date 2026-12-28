#include "lens_flares.h"

#include "camera.h"
#include "config.h"
#include "game_addresses.h"
#include "game_files.h"
#include "layout/bs_fixed_string.h"
#include "layout/ni_av_object.h"
#include "layout/ni_light.h"
#include "light_record.h"
#include "remix_renderer.h"
#include "f4se/PluginAPI.h"  // _MESSAGE

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

// Layout (Fallout4.exe 1.11.240, found by probing WepNukeLensFlare 0x2154F5 against its ESM record):
//   TESDataHandler +0x398: BSTArray of every LIGH form (data, capacity +0x08, size +0x10).
//   TESObjectLIGH +0x14C: u32 radius, +0x150: u32 colour (R, G, B, unused bytes), +0x1B0: BGSLensFlare*.
//   BGSLensFlare (form type 0x9B) +0x20: fade distance radius scale (LENS DNAM), +0x24: colour influence (CNAM),
//     +0x28: sprite pointer array, +0x38: u32 sprite count.
//   Sprite +0x10: RGB, +0x1C width, +0x20 height, +0x24 position, +0x28 angular fade, +0x2C opacity,
//     +0x30 u32 flags (LFSD order), +0x58: the loaded NiTexture.

namespace {

constexpr uintptr_t kDataHandlerLighArray = 0x398;
constexpr uint8_t   kFormTypeLigh = 0x22;
constexpr uint8_t   kFormTypeLens = 0x9B;
constexpr uintptr_t kLighRadius = 0x14C;
constexpr uintptr_t kLighColour = 0x150;
constexpr uintptr_t kLighLens = 0x1B0;
constexpr uintptr_t kLensFadeScale = 0x20;
constexpr uintptr_t kLensColourInfluence = 0x24;
constexpr uintptr_t kLensSprites = 0x28;
constexpr uintptr_t kLensSpriteCount = 0x38;
constexpr uintptr_t kSpriteData = 0x10;
constexpr uint32_t  kMaxSources = 4;
constexpr uint32_t  kMaxSprites = 32;

// The effect's texture slots (tools/gen_lensflare_effect.py has the same list in the same order).
const char* const kSlotTextures[] = { "LensSoftReflectionRound01", "LensHexShape01", "LensHexShape02",
                                      "GeneralGlow01", "FireGlow", "GlowCircle01", "LensStreakSmudge",
                                      "LensGlow01", "LensFlareRays01", "LensFlareCenter", "SpikeFlare01" };
constexpr uint32_t kSlotCount = sizeof(kSlotTextures) / sizeof(kSlotTextures[0]);

struct Sprite {
    float rgb[3];
    float width, height, position, angularFade, opacity;
    uint32_t flags;
    uint32_t slot;
};

struct Lens {
    uint32_t formId = 0;
    float fadeScale = 0.0f;
    float colourInfluence = 0.0f;
    std::vector<Sprite> sprites;
};

struct LighEntry {
    uint32_t radius;
    uint8_t rgb[3];
    const Lens* lens;
};

std::unordered_map<uintptr_t, Lens> g_lenses;         // by BGSLensFlare address
std::unordered_map<uint32_t, LighEntry> g_lighs;      // by LIGH form ID, only lights with a flare
std::unordered_map<uint32_t, std::vector<uint32_t>> g_byRadius;  // radius -> LIGH form IDs with a flare
std::unordered_map<uintptr_t, float> g_peakDimmer;    // live light -> highest dimmer seen
bool g_indexed = false;
bool g_published = false;
std::unordered_map<std::string, std::string> g_lastValues;  // skips game values that did not change

void Set(const char* key, const char* value) {
    std::string& last = g_lastValues[key];
    if (last == value) return;
    last = value;
    RemixRenderer::QueueGameValue(key, value);
}

bool Read(uintptr_t at, void* out, size_t n) {
    __try {
        std::memcpy(out, reinterpret_cast<const void*>(at), n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

template <typename T>
bool Peek(uintptr_t at, T* out) {
    return at >= 0x10000 && Read(at, out, sizeof(T));
}

// The characters of a BSFixedString field (narrow pool entries only), or "".
std::string FixedString(uintptr_t field) {
    namespace Fs = Layout::BSFixedString;
    uintptr_t entry = 0;
    if (!Peek(field, &entry) || !entry) return {};
    uint32_t state = 0;
    if (!Peek(entry + Fs::kEntryState, &state)) return {};
    if (state & Fs::kStateExternal) {
        if (!Peek(entry + Fs::kEntryExternal, &entry) || !entry) return {};
        if (!Peek(entry + Fs::kEntryState, &state)) return {};
    }
    if (state & Fs::kStateWide) return {};
    char buf[260] = {};
    if (!Read(entry + Fs::kEntryChars, buf, sizeof(buf) - 1)) return {};
    return std::string(buf);
}


bool HasLensPath(const std::string& t) {
    std::string lower = t;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return (char)std::tolower(c); });
    return lower.find("lensflares") != std::string::npos;
}

// The sprite's texture path. Where the game keeps it is not mapped yet, so search the sprite and the objects it
// points to (two levels) for a string naming a lens flare texture, as a C string or a BSFixedString.
std::string FindTexturePath(uintptr_t sprite) {
    static bool s_logged = false;
    for (uintptr_t off = 0x30; off < 0x80; off += 8) {
        uintptr_t p = 0;
        if (!Peek(sprite + off, &p) || p < 0x10000) continue;
        std::string t = FixedString(sprite + off);
        if (HasLensPath(t)) {
            if (!s_logged) { s_logged = true; _MESSAGE("FO4RemixPlugin: [LensFlares] texture path: sprite+0x%llX (fixed string)", (unsigned long long)off); }
            return t;
        }
        for (uintptr_t off2 = 0; off2 < 0x40; off2 += 8) {
            t = FixedString(p + off2);
            if (HasLensPath(t)) {
                if (!s_logged) { s_logged = true; _MESSAGE("FO4RemixPlugin: [LensFlares] texture path: sprite+0x%llX -> +0x%llX (fixed string)", (unsigned long long)off, (unsigned long long)off2); }
                return t;
            }
            uintptr_t q = 0;
            if (!Peek(p + off2, &q) || q < 0x10000) continue;
            char buf[200] = {};
            if (Read(q, buf, sizeof(buf) - 1) && HasLensPath(buf)) {
                if (!s_logged) { s_logged = true; _MESSAGE("FO4RemixPlugin: [LensFlares] texture path: sprite+0x%llX -> +0x%llX (C string)", (unsigned long long)off, (unsigned long long)off2); }
                return std::string(buf);
            }
        }
    }
    return {};
}

uint32_t SlotOf(const std::string& path) {
    std::string lower = path;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return (char)std::tolower(c); });
    for (uint32_t i = 0; i < kSlotCount; ++i) {
        std::string name = kSlotTextures[i];
        std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return (char)std::tolower(c); });
        if (lower.find(name + "_d") != std::string::npos) return i;
    }
    return kSlotCount;
}

const Lens* IndexLens(uintptr_t lensForm) {
    auto it = g_lenses.find(lensForm);
    if (it != g_lenses.end()) return &it->second;
    Lens lens;
    uint8_t type = 0;
    if (!Peek(lensForm + 0x1A, &type) || type != kFormTypeLens) return nullptr;
    Peek(lensForm + 0x14, &lens.formId);
    Peek(lensForm + kLensFadeScale, &lens.fadeScale);
    Peek(lensForm + kLensColourInfluence, &lens.colourInfluence);
    uintptr_t array = 0;
    uint32_t count = 0;
    Peek(lensForm + kLensSprites, &array);
    Peek(lensForm + kLensSpriteCount, &count);
    for (uint32_t i = 0; array && i < count && i < 64; ++i) {
        uintptr_t sp = 0;
        if (!Peek(array + 8 * i, &sp) || !sp) continue;
        float f[8] = {};
        Sprite s = {};
        if (!Read(sp + kSpriteData, f, sizeof(f))) continue;
        s.rgb[0] = f[0]; s.rgb[1] = f[1]; s.rgb[2] = f[2];
        s.width = f[3]; s.height = f[4]; s.position = f[5]; s.angularFade = f[6]; s.opacity = f[7];
        Peek(sp + kSpriteData + 0x20, &s.flags);
        const std::string name = FindTexturePath(sp);
        s.slot = SlotOf(name);
        if (s.slot >= kSlotCount) {
            static int s_unknown = 0;
            if (s_unknown++ < 16) {
                _MESSAGE("FO4RemixPlugin: [LensFlares] LENS %08X sprite %u texture \"%s\" has no slot, skipped",
                         lens.formId, i, name.c_str());
            }
            continue;
        }
        lens.sprites.push_back(s);
    }
    return &g_lenses.emplace(lensForm, std::move(lens)).first->second;
}

void BuildIndex() {
    g_indexed = true;
    static const GameAddr::Global<uintptr_t> s_dh(GameAddr::DataHandlerSingleton);
    uintptr_t* ppDh = reinterpret_cast<uintptr_t*>(s_dh.GetPtr());
    const uintptr_t dh = ppDh ? *ppDh : 0;
    uintptr_t data = 0;
    uint32_t size = 0;
    if (!dh || !Peek(dh + kDataHandlerLighArray, &data) || !Peek(dh + kDataHandlerLighArray + 0x10, &size)) return;
    uintptr_t first = 0;
    uint8_t type = 0;
    if (!size || !Peek(data, &first) || !Peek(first + 0x1A, &type) || type != kFormTypeLigh) {
        _MESSAGE("FO4RemixPlugin: [LensFlares] the LIGH form array is not where expected; lens flares off");
        return;
    }
    for (uint32_t i = 0; i < size; ++i) {
        uintptr_t f = 0, lensForm = 0;
        if (!Peek(data + 8 * i, &f) || !f || !Peek(f + kLighLens, &lensForm) || !lensForm) continue;
        const Lens* lens = IndexLens(lensForm);
        if (!lens || lens->sprites.empty()) continue;
        LighEntry e = {};
        uint32_t id = 0, colour = 0;
        Peek(f + 0x14, &id);
        Peek(f + kLighRadius, &e.radius);
        Peek(f + kLighColour, &colour);
        e.rgb[0] = (uint8_t)(colour & 0xFF);
        e.rgb[1] = (uint8_t)((colour >> 8) & 0xFF);
        e.rgb[2] = (uint8_t)((colour >> 16) & 0xFF);
        e.lens = lens;
        g_lighs[id] = e;
        g_byRadius[e.radius].push_back(id);
    }
    size_t sprites = 0;
    for (auto& [addr, lens] : g_lenses) sprites += lens.sprites.size();
    _MESSAGE("FO4RemixPlugin: [LensFlares] %zu lights carry one of %zu lens flares (%zu sprites)", g_lighs.size(),
             g_lenses.size(), sprites);
}

// The LIGH of a light from the engine's list, which keeps no form: the flare-carrying LIGH with the same radius,
// and of those the closest colour (the live colour is the LIGH colour, possibly linearized).
const LighEntry* MatchTransient(const ExtractedLight& l) {
    auto it = g_byRadius.find((uint32_t)std::lround(l.radius));
    if (it == g_byRadius.end()) return nullptr;
    const LighEntry* best = nullptr;
    float bestErr = 1e30f;
    for (uint32_t id : it->second) {
        const LighEntry& e = g_lighs[id];
        float err = 0.0f;
        for (int k = 0; k < 3; ++k) {
            const float c = e.rgb[k] / 255.0f;
            const float d = (std::min)(std::fabs(c - l.color[k]), std::fabs(std::pow(c, 2.2f) - l.color[k]));
            err += d * d;
        }
        if (err < bestErr) {
            bestErr = err;
            best = &e;
        }
    }
    return best;
}

struct Source {
    const Lens* lens;
    float u, v, intensity, distance;
    float tint[3];
};

void Publish(const std::vector<Source>& sources) {
    char key[48], value[96];
    uint32_t spriteCount = 0;
    for (uint32_t s = 0; s < kMaxSources; ++s) {
        std::snprintf(key, sizeof(key), "__fo4.lens.light%u", s);
        if (s < sources.size()) {
            const Source& src = sources[s];
            std::snprintf(value, sizeof(value), "%.4f %.4f %.4f %.3f", src.u, src.v, src.intensity, src.distance);
        } else {
            std::snprintf(value, sizeof(value), "0 0 0 0");
        }
        Set(key, value);
    }
    for (uint32_t s = 0; s < sources.size() && spriteCount < kMaxSprites; ++s) {
        const Source& src = sources[s];
        for (const Sprite& sp : src.lens->sprites) {
            if (spriteCount >= kMaxSprites) break;
            // Angular fade: sprites with a nonzero value dim as the light leaves the screen centre.
            const float du = (src.u - 0.5f) * 2.0f, dv = (src.v - 0.5f) * 2.0f;
            const float offCentre = (std::min)(std::sqrt(du * du + dv * dv), 1.0f);
            const float angular = 1.0f - sp.angularFade * offCentre;
            // [Effects] LensFlareStrength dims every sprite alike.
            const float k = (std::max)(angular, 0.0f) * sp.opacity * g_config.effectsLensFlareStrength;
            std::snprintf(key, sizeof(key), "__fo4.lens.sa%u", spriteCount);
            std::snprintf(value, sizeof(value), "%.4f %.4f %.4f %u", sp.position, sp.width, sp.height,
                          sp.slot + 16u * s);
            Set(key, value);
            std::snprintf(key, sizeof(key), "__fo4.lens.sb%u", spriteCount);
            std::snprintf(value, sizeof(value), "%.4f %.4f %.4f %u", sp.rgb[0] * src.tint[0] * k,
                          sp.rgb[1] * src.tint[1] * k, sp.rgb[2] * src.tint[2] * k, sp.flags & 1u);
            Set(key, value);
            ++spriteCount;
        }
    }
    std::snprintf(value, sizeof(value), "%u", spriteCount);
    Set("__fo4.lens.count", value);
    g_published = spriteCount > 0;
}

}  // namespace

void LensFlares::WriteTextures() {
    if (!g_config.effectsLensFlares) return;
    char exe[MAX_PATH] = {};
    if (!GetModuleFileNameA(nullptr, exe, MAX_PATH)) return;
    std::string dir(exe);
    dir = dir.substr(0, dir.find_last_of("\\/") + 1) + "remix-shaders\\fo4_lensflare";
    CreateDirectoryA(dir.substr(0, dir.find_last_of("\\")).c_str(), nullptr);
    CreateDirectoryA(dir.c_str(), nullptr);
    uint32_t written = 0;
    for (uint32_t i = 0; i < kSlotCount; ++i) {
        const std::string out = dir + "\\" + kSlotTextures[i] + "_d.dds";
        if (GetFileAttributesA(out.c_str()) != INVALID_FILE_ATTRIBUTES) continue;
        GameFiles::Texture tex;
        std::string from, why;
        std::string rel = std::string("textures\\effects\\lensflares\\") + kSlotTextures[i] + "_d.dds";
        std::transform(rel.begin(), rel.end(), rel.begin(), [](unsigned char c) { return (char)std::tolower(c); });
        if (!GameFiles::ReadTexture(rel, tex, &from, &why) || tex.pixels.empty()) {
            _MESSAGE("FO4RemixPlugin: [LensFlares] %s not found (%s)", rel.c_str(), why.c_str());
            continue;
        }
        // DDS with a DX10 header, mip 0 only (the effect samples level 0).
        const uint64_t mip0 = GameFiles::ChainBytes(tex.format, tex.width, tex.height, 1);
        if (!mip0 || mip0 > tex.pixels.size()) continue;
        uint32_t hdr[32] = {};
        hdr[0] = 0x20534444;  // "DDS "
        hdr[1] = 124;
        hdr[2] = 0x1 | 0x2 | 0x4 | 0x1000;
        hdr[3] = tex.height;
        hdr[4] = tex.width;
        hdr[7] = 1;
        hdr[19] = 32;
        hdr[20] = 0x4;
        hdr[21] = 0x30315844;  // "DX10"
        hdr[27] = 0x1000;
        const uint32_t dx10[5] = { (uint32_t)tex.format, 3, 0, 1, 0 };
        FILE* f = std::fopen(out.c_str(), "wb");
        if (!f) continue;
        std::fwrite(hdr, sizeof(hdr), 1, f);
        std::fwrite(dx10, sizeof(dx10), 1, f);
        std::fwrite(tex.pixels.data(), 1, (size_t)mip0, f);
        std::fclose(f);
        ++written;
    }
    _MESSAGE("FO4RemixPlugin: [LensFlares] wrote %u flare textures to %s", written, dir.c_str());
}

void LensFlares::Update(const std::vector<ExtractedLight>& lights) {
    if (!g_config.effectsLensFlares) {
        if (g_published) Publish({});
        return;
    }
    if (!g_indexed) BuildIndex();
    if (g_lighs.empty()) return;
    const CameraState cam = Camera::Get();
    if (!cam.valid) return;
    const float tanY = std::tan(cam.fovY * 0.5f * 3.14159265f / 180.0f);
    const float tanX = tanY * (cam.aspectRatio > 0.0f ? cam.aspectRatio : 16.0f / 9.0f);

    if (g_peakDimmer.size() > 1024) g_peakDimmer.clear();
    std::vector<Source> sources;
    for (const ExtractedLight& l : lights) {
        const LighEntry* e = nullptr;
        if (l.baseFormID) {
            auto it = g_lighs.find(l.baseFormID);
            if (it != g_lighs.end()) e = &it->second;
        } else if (l.liveLight) {
            e = MatchTransient(l);
        }
        if (!e) continue;

        // World position and dimmer: the live light's when there is one.
        float pos[3] = { l.position[1], l.position[0], l.position[2] };
        float intensity = 1.0f;
        if (l.liveLight) {
            float wp[3], dimmer = 0.0f;
            if (Read(l.liveLight + Layout::NiAVObject::kWorldTranslate, wp, sizeof(wp)) &&
                Peek(l.liveLight + Layout::NiLight::kFade, &dimmer)) {
                std::memcpy(pos, wp, sizeof(pos));
                float& peak = g_peakDimmer[l.liveLight];
                peak = (std::max)(peak, dimmer);
                intensity = peak > 0.0f ? dimmer / peak : 0.0f;
            }
        }
        float d[3], x = 0.0f, y = 0.0f, z = 0.0f;
        for (int k = 0; k < 3; ++k) d[k] = pos[k] - cam.rawPos[k];
        for (int k = 0; k < 3; ++k) {
            x += d[k] * cam.rawRot[0][k];
            z += d[k] * cam.rawRot[1][k];
            y += d[k] * cam.rawRot[2][k];
        }
        if (z <= 1.0f) continue;
        const float u = 0.5f + 0.5f * x / (z * tanX);
        const float v = 0.5f - 0.5f * y / (z * tanY);
        if (u < -0.2f || u > 1.2f || v < -0.2f || v > 1.2f) continue;
        // Distance fade: gone at the LENS fade distance (its scale times the light radius).
        const float fadeDistance = e->lens->fadeScale * (float)e->radius;
        const float dist = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        if (fadeDistance > 0.0f) {
            const float t = dist / fadeDistance;
            intensity *= t >= 1.0f ? 0.0f : 1.0f - t * t;
        }
        if (!(intensity > 0.001f)) continue;
        {
            static std::unordered_map<uintptr_t, int> s_logged;
            int& n = s_logged[l.liveLight ? l.liveLight : (uintptr_t)l.baseFormID];
            if (n < 3 && s_logged.size() < 64) {
                ++n;
                _MESSAGE("FO4RemixPlugin: [LensFlares] source LENS %08X pos=(%.0f,%.0f,%.0f) cam=(%.0f,%.0f,%.0f) u=%.3f v=%.3f "
                         "intensity=%.2f dist=%.0f", e->lens->formId, pos[0], pos[1], pos[2], cam.rawPos[0], cam.rawPos[1],
                         cam.rawPos[2], u, v, intensity, dist);
            }
        }
        Source s = {};
        s.lens = e->lens;
        s.u = u;
        s.v = v;
        s.intensity = intensity;
        s.distance = z * OutputUnitScale();
        // Colour influence: how much the light's colour tints the sprites.
        float peak = 1e-4f;
        for (int k = 0; k < 3; ++k) peak = (std::max)(peak, e->rgb[k] / 255.0f);
        for (int k = 0; k < 3; ++k) {
            const float c = (e->rgb[k] / 255.0f) / peak;
            s.tint[k] = 1.0f + (c - 1.0f) * std::clamp(e->lens->colourInfluence, 0.0f, 1.0f);
        }
        sources.push_back(s);
    }
    std::sort(sources.begin(), sources.end(), [](const Source& a, const Source& b) { return a.intensity > b.intensity; });
    if (sources.size() > kMaxSources) sources.resize(kMaxSources);
    if (sources.empty() && !g_published) return;
    Publish(sources);
}
