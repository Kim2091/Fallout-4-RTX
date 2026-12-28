#include "glass.h"

#include "config.h"
#include "f4se/PluginAPI.h"  // _MESSAGE

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Glass {
namespace {

struct GlassTexStats {
    const char* key;
    float       texAlpha;   // UV-footprint mean alpha, -1 = unknown
    float       cut;        // share of the footprint the alpha test removes
    float       rgb[3];     // UV-footprint mean color
};

#include "glass_data.inc"

// Property flags (merged SLSF1 | SLSF2 << 32).
constexpr uint64_t kFlagSkinned    = 1ull << 1;
constexpr uint64_t kFlagEnvMap     = 1ull << 7;
constexpr uint64_t kFlagRefraction = 1ull << 15;
constexpr uint64_t kFlagDecal      = 1ull << 26;
constexpr uint64_t kFlagSoftEffect = 1ull << 30;

// Vulkan blend factors.
constexpr uint32_t kVkOne              = 1;
constexpr uint32_t kVkSrcAlpha         = 6;
constexpr uint32_t kVkOneMinusSrcAlpha = 7;

constexpr float kAlphaMin     = 0.02f;  // shapes at or below this alpha are invisible helpers
constexpr float kTintOpacity  = 0.7f;   // cap on the opacity used for the tint
constexpr float kNeutralShare = 0.5f;   // share of the opacity a neutral pane absorbs
constexpr float kColoredMin   = 0.35f;  // minimum opacity used for colored glass
constexpr float kSaturation   = 0.25f;  // tint saturation above this is colored glass

std::atomic<uint64_t> g_classified{0};

std::string Lower(const char* s) {
    std::string out = s ? s : "";
    for (auto& c : out) {
        if (c == '\\') c = '/';
        else c = (char)std::tolower((unsigned char)c);
    }
    return out;
}

// Lowercase, forward slashes, cut before the last `root` ("textures/"), with
// `root` put back in front.
std::string NormalizeUnder(const char* name, const char* root) {
    std::string s = Lower(name);
    if (s.empty()) return s;
    const size_t i = s.rfind(root);
    if (i != std::string::npos) return s.substr(i);
    while (!s.empty() && s[0] == '/') s.erase(0, 1);
    return root + s;
}

bool EndsWith(const std::string& s, const char* suffix) {
    const size_t n = std::strlen(suffix);
    return s.size() >= n && s.compare(s.size() - n, n, suffix) == 0;
}

// ---- Texture statistics -----------------------------------------------------

const std::unordered_map<std::string_view, const GlassTexStats*>& StatsMap() {
    static const auto* map = [] {
        auto* m = new std::unordered_map<std::string_view, const GlassTexStats*>();
        m->reserve(std::size(kGlassShapeStats) + std::size(kGlassMaterialStats));
        for (const auto& r : kGlassShapeStats) m->emplace(r.key, &r);
        for (const auto& r : kGlassMaterialStats) m->emplace(r.key, &r);
        return m;
    }();
    return *map;
}

const GlassTexStats* FindStats(const std::string& meshPath, const std::string& shape,
                               const std::string& mat, const std::string& tex) {
    const auto& map = StatsMap();
    if (!meshPath.empty()) {
        const std::string k = meshPath + "|" + shape;
        auto it = map.find(k);
        if (it != map.end()) return it->second;
    }
    std::string k = !mat.empty() ? mat : (tex.empty() ? std::string() : "tex:" + tex);
    if (k.empty()) return nullptr;
    auto it = map.find(k);
    return it != map.end() ? it->second : nullptr;
}

// ---- Overrides ----------------------------------------------------------------

enum class Field : uint8_t { Mat, Mesh, Tex, Shape };

struct Override {
    bool        on = false;
    Field       field = Field::Mat;
    std::string pattern;
    bool        hasT = false;
    float       t[3] = { 1, 1, 1 };
    float       ior = 0.0f;           // 0 = [Glass] Ior
    int         line = 0;             // 1-based; negative for built-in rules
};

// Hand-labeled cases the rules get wrong (tools/glass/final.py FP_KEYS and
// FN_KEYS). They follow the file's rules.
constexpr const char* kBuiltInRules[] = {
    "off mat materials/interiors/vault/vltglass02mural.bgem",
    "off mat materials/props/synthchip/synthchip.bgem",
    "off mesh meshes/ammo/fatman/mirvprojectile.nif",
    "on mat materials/setdressing/newsstand/newsstandglass.bgem",
    "on mat materials/setdressing/cryopods/cryopodfrost.bgem",
};

bool ParseRule(const std::string& raw, int line, Override& o) {
    std::string s = raw;
    const size_t comment = s.find_first_of("#;");
    if (comment != std::string::npos) s.erase(comment);
    std::istringstream ss(s);
    std::string verdict, field, pattern;
    if (!(ss >> verdict >> field >> pattern)) return false;
    verdict = Lower(verdict.c_str());
    field = Lower(field.c_str());
    if (verdict == "on") o.on = true;
    else if (verdict == "off") o.on = false;
    else return false;
    if (field == "mat") o.field = Field::Mat;
    else if (field == "mesh") o.field = Field::Mesh;
    else if (field == "tex") o.field = Field::Tex;
    else if (field == "shape") o.field = Field::Shape;
    else return false;
    o.pattern = Lower(pattern.c_str());
    o.line = line;
    std::string opt;
    while (ss >> opt) {
        const std::string lo = Lower(opt.c_str());
        float r, g, b, v;
        if (lo.compare(0, 2, "t=") == 0 && sscanf_s(lo.c_str() + 2, "%f,%f,%f", &r, &g, &b) == 3) {
            o.hasT = true;
            o.t[0] = std::clamp(r, 0.0f, 1.0f);
            o.t[1] = std::clamp(g, 0.0f, 1.0f);
            o.t[2] = std::clamp(b, 0.0f, 1.0f);
        } else if (lo.compare(0, 4, "ior=") == 0 && sscanf_s(lo.c_str() + 4, "%f", &v) == 1) {
            o.ior = std::clamp(v, 1.0f, 3.0f);
        }
    }
    return true;
}

std::string OverridePath() {
    char exe[MAX_PATH] = {};
    if (!GetModuleFileNameA(nullptr, exe, MAX_PATH)) return {};
    char* slash = strrchr(exe, '\\');
    if (!slash) return {};
    *slash = 0;
    return std::string(exe) + "\\Data\\FO4Remix\\GlassOverrides.txt";
}

const std::vector<Override>& Overrides() {
    static const auto* list = [] {
        auto* v = new std::vector<Override>();
        const std::string path = OverridePath();
        int fileRules = 0;
        if (!path.empty()) {
            std::ifstream f(path);
            std::string line;
            int n = 0;
            while (std::getline(f, line)) {
                ++n;
                Override o;
                if (ParseRule(line, n, o)) {
                    v->push_back(std::move(o));
                    ++fileRules;
                }
            }
        }
        int b = 0;
        for (const char* r : kBuiltInRules) {
            Override o;
            if (ParseRule(r, -(++b), o)) v->push_back(std::move(o));
        }
        _MESSAGE("FO4RemixPlugin: [Glass] overrides: %d from %s, %d built in",
                 fileRules, path.empty() ? "(no path)" : path.c_str(), b);
        return v;
    }();
    return *list;
}

const Override* MatchOverride(const std::string& mat, const std::string& mesh,
                              const std::string& tex, const std::string& shape) {
    for (const auto& o : Overrides()) {
        const std::string* s = nullptr;
        switch (o.field) {
            case Field::Mat:   s = &mat;   break;
            case Field::Mesh:  s = &mesh;  break;
            case Field::Tex:   s = &tex;   break;
            case Field::Shape: s = &shape; break;
        }
        if (s && !s->empty() && s->find(o.pattern) != std::string::npos) return &o;
    }
    return nullptr;
}

// ---- Names --------------------------------------------------------------------

bool IsLetterOrUnderscore(char c) { return (c >= 'a' && c <= 'z') || c == '_'; }

// The first excluded word in `s` (lowercase), or null.
const char* ExcludedName(const std::string& s) {
    static constexpr const char* kPlain[] = {
        "foam", "fluid", "mud", "muck", "drip", "drops", "splash", "stream", "frost", "fogged",
        "blood", "spit", "smoke", "misttile", "mistjet", "fire", "flame", "glow", "beam", "bubble",
        "holo", "membrane", "noise", "scan", "swirl", "puddle", "egg", "eyewet", "eyegloss", "eyes",
        "reflex", "reticle", "scope", "nixie", "wingbit", "marker", "decal", "shadow", "neon",
        "liquid", "marquee", "bulb" };
    for (const char* w : kPlain) {
        if (s.find(w) != std::string::npos) return w;
    }
    // water, but not watercooler or water_cooler.
    for (size_t i = s.find("water"); i != std::string::npos; i = s.find("water", i + 1)) {
        const size_t e = i + 5;
        if (s.compare(e, 6, "cooler") == 0 || s.compare(e, 7, "_cooler") == 0) continue;
        return "water";
    }
    // wing at the end of a word.
    for (size_t i = s.find("wing"); i != std::string::npos; i = s.find("wing", i + 1)) {
        const size_t e = i + 4;
        if (e >= s.size() || !IsLetterOrUnderscore(s[e])) return "wing";
    }
    // screen, but not windscreen.
    for (size_t i = s.find("screen"); i != std::string::npos; i = s.find("screen", i + 1)) {
        if (i >= 4 && s.compare(i - 4, 4, "wind") == 0) continue;
        return "screen";
    }
    // stain, but not stained.
    for (size_t i = s.find("stain"); i != std::string::npos; i = s.find("stain", i + 1)) {
        if (s.compare(i + 5, 2, "ed") == 0) continue;
        return "stain";
    }
    return nullptr;
}

bool GlassName(const std::string& s) {
    static constexpr const char* kWords[] = {
        "glass", "window", "windshield", "windscreen", "bottle", "jar", "beaker", "vial", "flask",
        "testtube", "ttube", "lens", "visor", "canopy", "dome", "cooler", "aquarium", "displaycase" };
    for (const char* w : kWords) {
        if (s.find(w) != std::string::npos) return true;
    }
    return false;
}

// Models worn or carried by actors, and creatures (any folder level).
bool WornMeshPath(const std::string& mesh) {
    static constexpr const char* kDirs[] = { "actors/", "armor/", "clothes/", "weapons/", "powerarmor/" };
    for (const char* d : kDirs) {
        for (size_t i = mesh.find(d); i != std::string::npos; i = mesh.find(d, i + 1)) {
            if (i == 0 || mesh[i - 1] == '/') return true;
        }
    }
    return false;
}

// What an additive layer adds at most (SRC_ALPHA, ONE): color x texture color
// x vertex color x scale, times texture alpha x alpha x vertex alpha.
float AddedLight(const Input& in, const GlassTexStats* st, float texAlpha) {
    float c = 0.0f;
    for (int k = 0; k < 3; ++k) {
        const float tex = st ? st->rgb[k] : 1.0f;
        c = (std::max)(c, in.color[k] * tex * in.vertexColor[k]);
    }
    return c * in.scale * texAlpha * std::clamp(in.alpha, 0.0f, 1.0f) * in.vertexAlpha;
}

// The material (or, without a material file, the texture) is an effect's:
// materials/effects/ or textures/effects/. Membrane overlays (stealth, power
// armor shimmer, hit shaders) have no material file and draw with a
// textures/effects/ texture; a glass material file may still use a plain
// colour texture from there (the space bots' spaceglass).
bool EffectSource(const std::string& mat, const std::string& tex) {
    const std::string& s = mat.empty() ? tex : mat;
    return s.compare(0, 18, "materials/effects/") == 0 || s.compare(0, 17, "textures/effects/") == 0;
}

// `mat`, `tex`, `shape` normalized. A skinned actor part may be glass when a
// name says glass, none is excluded and it is not an effect's.
bool ActorGlassNormalized(const std::string& mat, const std::string& tex, const std::string& shape) {
    const std::string names = mat + " " + tex + " " + shape;
    return GlassName(names) && !ExcludedName(names) && !EffectSource(mat, tex);
}

bool ExcludedMeshPath(const std::string& mesh) {
    static constexpr const char* kRoots[] = {
        "interface/", "effects/", "loadscreenart/", "interiors/brain/", "sky/", "markers/" };
    const size_t base = mesh.compare(0, 7, "meshes/") == 0 ? 7 : 0;
    for (const char* r : kRoots) {
        if (mesh.compare(base, std::strlen(r), r) == 0) return true;
    }
    return false;
}

// ---- Material -------------------------------------------------------------------

float FacingFalloff(const Input& in) {
    if (!in.hasFalloff) return 1.0f;
    const float a0 = in.falloff[0], a1 = in.falloff[1], o0 = in.falloff[2], o1 = in.falloff[3];
    if (std::fabs(a0 - a1) < 1e-6f) return o0;
    const float t = std::clamp((1.0f - a1) / (a0 - a1), 0.0f, 1.0f);
    return o1 + (o0 - o1) * t;
}

void Transmittance(const Input& in, const GlassTexStats* st, Result& r) {
    float tint[3];
    const float* rgb = st ? st->rgb : nullptr;
    const float cmax = (std::max)({ in.color[0], in.color[1], in.color[2] });
    for (int k = 0; k < 3; ++k) {
        const float tex = rgb ? rgb[k] : 1.0f;
        tint[k] = cmax > 0.0f ? tex * in.color[k] : tex;
    }
    const float tmax = (std::max)({ tint[0], tint[1], tint[2] });
    float hue[3] = { 1, 1, 1 };
    if (tmax > 1e-4f) {
        for (int k = 0; k < 3; ++k) hue[k] = tint[k] / tmax;
    }
    const float sat = (std::max)({ hue[0], hue[1], hue[2] }) - (std::min)({ hue[0], hue[1], hue[2] });
    float k = (std::min)(r.opacity, kTintOpacity);
    r.colored = sat > kSaturation;
    if (r.colored) {
        k = (std::max)(k, kColoredMin);
        for (int c = 0; c < 3; ++c) r.transmittance[c] = 1.0f - k * (1.0f - hue[c]);
    } else {
        for (int c = 0; c < 3; ++c) r.transmittance[c] = 1.0f - kNeutralShare * k;
    }
}

void Log(const Input& in, const Result& r, const std::string& mat, const std::string& tex,
         const std::string& shape, const std::string& mesh) {
    if (!r.glass && !g_config.glassLog) return;
    static std::mutex s_mx;
    static std::unordered_set<std::string> s_seen;
    static int s_glassLogs = 0, s_otherLogs = 0;
    const std::string key = (r.glass ? "1|" : "0|") +
        (!mat.empty() ? mat : (!tex.empty() ? tex : mesh + "|" + shape));
    {
        std::lock_guard<std::mutex> lk(s_mx);
        int& n = r.glass ? s_glassLogs : s_otherLogs;
        if (n >= 64 || s_seen.size() >= 4096 || !s_seen.insert(key).second) return;
        ++n;
    }
    _MESSAGE("FO4RemixPlugin: [Glass] %s mat=\"%s\" tex=\"%s\" shape=\"%s\" mesh=\"%s\" blend=%d %u/%u "
             "flags=%016llX color=(%.2f,%.2f,%.2f,%.2f)x%.2f opacity=%.2f stats=%d T=(%.2f,%.2f,%.2f) "
             "ior=%.2f colored=%d override=%d -- %s",
             r.glass ? "glass" : "not glass", mat.c_str(), tex.c_str(), shape.c_str(), mesh.c_str(),
             in.blend ? 1 : 0, in.vkSrc, in.vkDst, (unsigned long long)in.propFlags,
             in.color[0], in.color[1], in.color[2], in.alpha, in.scale, r.opacity, r.hasStats ? 1 : 0,
             r.transmittance[0], r.transmittance[1], r.transmittance[2], r.ior, r.colored ? 1 : 0,
             r.overrideLine, r.why);
}

}  // namespace

void NormalizeMaterialPath(const char* name, char* out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = 0;
    std::string s = Lower(name);
    if (!(EndsWith(s, ".bgsm") || EndsWith(s, ".bgem"))) return;
    s = NormalizeUnder(s.c_str(), "materials/");
    strncpy_s(out, cap, s.c_str(), _TRUNCATE);
}

bool ActorGlassName(const char* materialPath, const char* texturePath, const char* shapeName) {
    char matBuf[260];
    NormalizeMaterialPath(materialPath, matBuf, sizeof(matBuf));
    const std::string tex = (texturePath && texturePath[0])
        ? NormalizeUnder(texturePath, "textures/") : std::string();
    return ActorGlassNormalized(matBuf, tex, Lower(shapeName));
}

uint64_t ClassifiedCount() {
    return g_classified.load(std::memory_order_relaxed);
}

bool Classify(const Input& in, Result* out) {
    Result r;
    r.ior = g_config.glassIor;
    char matBuf[260];
    NormalizeMaterialPath(in.materialPath, matBuf, sizeof(matBuf));
    const std::string mat = matBuf;
    const std::string tex = (in.texturePath && in.texturePath[0])
        ? NormalizeUnder(in.texturePath, "textures/") : std::string();
    const std::string shape = Lower(in.shapeName);
    const std::string mesh = Lower(in.meshPath);
    const bool additive = in.vkDst == kVkOne;
    const bool skinned = in.skinned || (in.propFlags & kFlagSkinned) != 0;
    // A skinned part of an actor or creature (worn, carried, or a body part).
    // A skinned shape whose model is unknown counts as one: actor parts have
    // no model path (AssetKeys::MeshPathName). Such a part is judged like any
    // other shape only when its names say glass (ActorGlassName): the
    // Protectron's canopy, Mr. Handy's lenses, helmet visors, eyeglasses.
    const bool actorPart = skinned && (in.onActor || mesh.empty() || WornMeshPath(mesh)) &&
                           !ActorGlassNormalized(mat, tex, shape);

    // `log`: the shape was a candidate (or matched an override), so the
    // decision is worth a [Glass] line.
    auto finish = [&](bool glass, const char* why, bool log) {
        r.glass = glass;
        r.why = why;
        if (log) Log(in, r, mat, tex, shape, mesh);
        if (glass) g_classified.fetch_add(1, std::memory_order_relaxed);
        if (out) *out = r;
        return glass;
    };

    const GlassTexStats* st = FindStats(mesh, shape, mat, tex);
    r.hasStats = st != nullptr;
    const float texAlpha = (st && st->texAlpha >= 0.0f) ? st->texAlpha : 1.0f;
    const float opacity = std::clamp(texAlpha * (std::min)(in.alpha, 1.0f) * FacingFalloff(in) *
                                     in.vertexAlpha, 0.0f, 1.0f);
    r.shapeOpacity = std::clamp((std::min)(in.alpha, 1.0f) * FacingFalloff(in) * in.vertexAlpha, 0.0f, 1.0f);

    if (const Override* o = MatchOverride(mat, mesh, tex, shape)) {
        r.overrideLine = o->line;
        if (!o->on) return finish(false, "override off", true);
        if (actorPart || in.viewModel) return finish(false, "override on, but an actor part or view model", true);
        r.opacity = additive ? 0.0f : opacity;
        Transmittance(in, st, r);
        if (o->hasT) {
            for (int k = 0; k < 3; ++k) r.transmittance[k] = o->t[k];
        }
        if (o->ior > 0.0f) r.ior = o->ior;
        return finish(true, "override on", true);
    }

    // Core: a blended, env-mapped effect shape.
    if (!in.blend || !(in.propFlags & kFlagEnvMap)) {
        return finish(false, "core: not a blended env-mapped shape", false);
    }
    auto reject = [&](const char* why) { return finish(false, why, true); };
    if (in.vkSrc != kVkSrcAlpha || (in.vkDst != kVkOneMinusSrcAlpha && in.vkDst != kVkOne))
        return reject("blend mode");
    if (in.propFlags & (kFlagSoftEffect | kFlagDecal | kFlagRefraction)) return reject("soft/decal/refraction flag");
    if (actorPart) return reject("skinned on an actor");
    if (in.viewModel) return reject("view model");
    if (!mesh.empty() && ExcludedMeshPath(mesh)) return reject("mesh path");
    const std::string names = mat + " " + tex + " " + shape;
    if (const char* w = ExcludedName(names)) {
        static thread_local char why[48];
        snprintf(why, sizeof(why), "name: %s", w);
        return reject(why);
    }
    r.named = GlassName(names);
    const float emit = additive ? AddedLight(in, st, texAlpha)
                                : (std::max)({ in.color[0], in.color[1], in.color[2] }) * in.scale;
    if (emit > (additive ? g_config.glassEmitMaxAdditive : g_config.glassEmitMaxBlend)) return reject("emitter");
    // Additive layers too: the blend scales the whole layer, reflection
    // included, by alpha (water streams the game fades in while a tap runs).
    if (in.alpha <= kAlphaMin) return reject("invisible");
    r.opacity = additive ? 0.0f : opacity;
    if (st) {
        if (r.opacity > (r.named ? g_config.glassOpacityMaxNamed : g_config.glassOpacityMax))
            return reject("near-opaque");
        if (st->cut > g_config.glassCutoutMax) return reject("cut-outs");
    }
    Transmittance(in, st, r);
    return finish(true, r.named ? "glass (named)" : "glass", true);
}

}  // namespace Glass
