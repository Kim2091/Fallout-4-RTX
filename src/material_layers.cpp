#include "material_layers.h"

#include "config.h"
#include "remix_api.h"       // MaterialInfoOpenPbrEXT, OpenPbrRevision
#include "remix_renderer.h"  // QueueConfigVariable
#include "f4se/PluginAPI.h"  // _MESSAGE
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace MaterialLayers {
namespace {

std::mutex g_tableMutex;
std::shared_ptr<const MaterialTable::Table> g_table;
bool g_embeddedBase = false;

// Distinct classified materials (a hash of the inputs and the result), so the
// log and the counters see each material once, not each drawable or retry.
constexpr size_t kMaxSeen = 1u << 20;
std::mutex g_seenMutex;
std::unordered_set<uint64_t> g_seen;
std::map<std::string, uint64_t> g_classCounts;   // "class" / "fallback:fb-..." / "excluded:..." / "-"
uint64_t g_bySource[4] = {};                     // Nothing, Material, Rule, Fallback
uint64_t g_excludedCount = 0;
uint64_t g_coatCount = 0;
uint64_t g_fuzzCount = 0;
uint64_t g_tintCount = 0;
uint64_t g_diffuseCount = 0;

uint64_t Fnv(uint64_t h, const void* p, size_t n) {
    const unsigned char* b = static_cast<const unsigned char*>(p);
    for (size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 0x100000001B3ULL;
    return h;
}

uint64_t FnvStr(uint64_t h, const std::string& s) {
    h = Fnv(h, s.data(), s.size());
    return (h ^ 0xFFu) * 0x100000001B3ULL;   // field separator
}

uint64_t FnvF(uint64_t h, float f) {
    uint32_t bits;
    std::memcpy(&bits, &f, 4);
    return Fnv(h, &bits, 4);
}

uint64_t FnvU(uint64_t h, uint32_t u) { return Fnv(h, &u, 4); }

// The values in a fixed order (ClassValues has padding, so never its raw bytes).
uint64_t HashValues(uint64_t h, const MaterialTable::ClassValues& v) {
    const uint32_t bits =
        (v.hasCoat ? 1u : 0u) | (v.hasRamp ? 2u : 0u) | ((uint32_t)v.noRamp << 2) | (v.hasCoatIor ? 0x10u : 0u) |
        (v.hasCoatColor ? 0x20u : 0u) | (v.hasCoatDarkening ? 0x40u : 0u) | (v.hasFuzz ? 0x80u : 0u) |
        ((uint32_t)v.fuzzColorMode << 8) | (v.hasDiffuseRoughness ? 0x400u : 0u) | (v.hasSpecular ? 0x800u : 0u) |
        (v.hasSpecularIor ? 0x1000u : 0u) | (v.hasSpecularColor ? 0x2000u : 0u) | (v.hasMetalTint ? 0x4000u : 0u) |
        (v.hasFilm ? 0x8000u : 0u) | (v.hasFilmIor ? 0x10000u : 0u);
    h = FnvU(h, bits);
    const float f[] = {
        v.coatWeight, v.coatRoughness, v.rampMin, v.rampMax, v.noRampWeight, v.noRampRoughness, v.coatIor,
        v.coatColor[0], v.coatColor[1], v.coatColor[2], v.coatDarkening, v.fuzzWeight, v.fuzzRoughness,
        v.fuzzColor[0], v.fuzzColor[1], v.fuzzColor[2], v.fuzzAlbedoMix, v.diffuseRoughness, v.specularWeight,
        v.specularIor, v.specularColor[0], v.specularColor[1], v.specularColor[2], v.metalTint[0],
        v.metalTint[1], v.metalTint[2], v.filmThickness, v.filmIor };
    for (float x : f) h = FnvF(h, x);
    return h;
}

std::shared_ptr<const MaterialTable::Table> LoadLocked() {
    const std::string folder = Folder();
    MaterialTable::LoadResult r = MaterialTable::LoadFolder(folder);
    for (const MaterialTable::Diagnostic& d : r.diagnostics) {
        if (d.line > 0) {
            _MESSAGE("FO4RemixPlugin: [MatTable] %s %s:%d: %s", d.error ? "error" : "note", d.file.c_str(),
                     d.line, d.message.c_str());
        } else {
            _MESSAGE("FO4RemixPlugin: [MatTable] %s %s: %s", d.error ? "error" : "note", d.file.c_str(),
                     d.message.c_str());
        }
    }
    for (const MaterialTable::FileInfo& f : r.table->Files()) {
        _MESSAGE("FO4RemixPlugin: [MatTable] file %s (%s): %d rules, %d classes, %d material overrides",
                 f.name.c_str(), f.origin.c_str(), f.rules, f.classes, f.materials);
    }
    _MESSAGE("FO4RemixPlugin: [MatTable] table from %s: %zu rules, %zu classes, %zu material overrides "
             "(embedded base=%d, errors=%d, MaterialTableFallback=%d)",
             folder.c_str(), r.table->RuleCount(), r.table->ClassCount(), r.table->MaterialCount(),
             r.embeddedBase ? 1 : 0, r.HasErrors() ? 1 : 0, g_config.materialTableFallback ? 1 : 0);
    g_embeddedBase = r.embeddedBase;
    return r.table;
}

const char* SourceTag(MaterialTable::Source s) {
    switch (s) {
        case MaterialTable::Source::Material: return "material";
        case MaterialTable::Source::Rule:     return "rule";
        case MaterialTable::Source::Fallback: return "fallback";
        default:                              return "-";
    }
}

std::string FlagNames(uint32_t flags) {
    std::string s;
    for (int i = 0; i < MaterialTable::kFlagCount; ++i) {
        if (!(flags & (1u << i))) continue;
        if (!s.empty()) s += ',';
        s += MaterialTable::kFlagNames[i];
    }
    return s.empty() ? "-" : s;
}

}  // namespace

std::string Folder() {
    char exe[MAX_PATH] = {};
    if (!GetModuleFileNameA(nullptr, exe, MAX_PATH)) return "Data\\FO4Remix\\Materials";
    char* slash = std::strrchr(exe, '\\');
    if (!slash) return "Data\\FO4Remix\\Materials";
    *slash = 0;
    return std::string(exe) + "\\Data\\FO4Remix\\Materials";
}

std::shared_ptr<const MaterialTable::Table> Current() {
    std::lock_guard<std::mutex> lk(g_tableMutex);
    if (!g_table) g_table = LoadLocked();
    return g_table;
}

// TEST ONLY (integration with the OpenPBR test hack, tmp/20261207-plugin-integration): while any of the
// hack's struct switches is set (FO4TEST_OPENPBR_REALISTIC, _ALL, _TERRAIN), the hack in the submit decides
// coat and fuzz and the table stays inactive (no struct, no hash fold, no runtime option), so those launch
// options give the same materials as the deployed test plugin. Without them the table decides.
static bool TestHackActive() {
    static const bool sActive = [] {
        const bool on = getenv("FO4TEST_OPENPBR_REALISTIC") != nullptr || getenv("FO4TEST_OPENPBR_ALL") != nullptr ||
                        getenv("FO4TEST_OPENPBR_TERRAIN") != nullptr;
        _MESSAGE("FO4RemixPlugin: [MatTable] %s", on
                     ? "FO4TEST_OPENPBR_* test hack is on: it decides coat and fuzz, the material table is inactive"
                     : "no FO4TEST_OPENPBR_* test hack: the material table decides");
        return on;
    }();
    return sActive;
}

MaterialTable::Layers Resolve(const MaterialTable::Query& q, const char* excluded,
                              const MaterialSignals::Signals& signals) {
    MaterialTable::Layers out;
    if (!g_config.materialTable || TestHackActive()) return out;
    out.active = true;

    MaterialTable::Result r;
    if (excluded) {
        r.className = "none";
    } else {
        const std::shared_ptr<const MaterialTable::Table> table = Current();
        r = table->Classify(q, g_config.materialTableFallback);
        out.values = r.values;
    }
    // A section in a file other than the base one is the player's or a mod's.
    const bool own = (r.source == MaterialTable::Source::Material || r.source == MaterialTable::Source::Rule) &&
                     r.file.compare(0, 11, "00-base.txt") != 0;
    MaterialSignals::Apply(signals, { g_config.surfaceLayers, g_config.diffuseRoughness }, own, r.className, out);

    // Each distinct material once: count it, and log it with MaterialTableLog.
    uint64_t key = 0xCBF29CE484222325ULL;
    key = FnvStr(key, q.tex);
    key = FnvStr(key, q.mat);
    key = FnvStr(key, q.mesh);
    key = FnvStr(key, q.shape);
    key = FnvStr(key, q.stableKey);
    key = FnvStr(key, q.root);
    key = FnvStr(key, q.env);
    key = FnvU(key, q.flags);
    key = FnvF(key, q.smoothness);
    key = FnvF(key, q.specLevel);
    key = FnvStr(key, excluded ? excluded : "");
    key = FnvStr(key, r.name);
    key = HashValues(key, out.values);
    {
        std::lock_guard<std::mutex> lk(g_seenMutex);
        if (g_seen.size() >= kMaxSeen || !g_seen.insert(key).second) return out;
        std::string counted;
        if (excluded) {
            ++g_excludedCount;
            counted = std::string("excluded:") + excluded;
        } else {
            ++g_bySource[(int)r.source & 3];
            counted = r.source == MaterialTable::Source::Fallback ? "fallback:" + r.name : r.className;
        }
        ++g_classCounts[counted];
        float w = 0.0f, rough = 0.0f;
        if (out.values.CoatFor(RemixAPI::OpenPbrRevision() >= 4, w, rough) && w > 0.0f) ++g_coatCount;
        if (out.values.hasFuzz && out.values.fuzzWeight > 0.0f) ++g_fuzzCount;
        if (out.values.hasMetalTint) ++g_tintCount;
        if (out.values.hasDiffuseRoughness) ++g_diffuseCount;
    }
    if (!g_config.materialTableLog) return out;

    // The values as the submit sends them to this runtime.
    MaterialInfoOpenPbrEXT sent = {};
    float film = 0.0f;
    bool metalTint = false;
    FillOpenPbr(out, sent, film, metalTint);
    char src[400];
    if (excluded) {
        snprintf(src, sizeof(src), "excluded:%s", excluded);
    } else if (r.source == MaterialTable::Source::Fallback || r.source == MaterialTable::Source::Nothing) {
        snprintf(src, sizeof(src), "%s:%s", SourceTag(r.source), r.name.empty() ? "-" : r.name.c_str());
    } else {
        snprintf(src, sizeof(src), "%s:%s@%s:%d", SourceTag(r.source), r.name.c_str(), r.file.c_str(), r.line);
    }
    const bool coat = (sent.flags & kOpenPbrFlagCoat) != 0;
    const bool fuzz = (sent.flags & kOpenPbrFlagFuzz) != 0;
    // Same leading fields as the test hack's [OpenPbrMat] line (class, coat, fuzz, ramp, key = tex|shape last).
    _MESSAGE("FO4RemixPlugin: [MatTable] class=%s src=%s coat=%.2f/%.2f fuzz=%.2f/%.2f ramp=%.2f,%.2f "
             "coatIor=%.2f darkening=%.2f diffRough=%.2f spec=%d tint=%d film=%.0f rev=%u flags=%X "
             "fuzzColor=%.2f,%.2f,%.2f metalTint=%.2f,%.2f,%.2f metalFace=%.2f,%.2f,%.2f metalShare=%.2f gloss=%.2f | "
             "root=%s env=%s mat=%s mesh=%s stable=%s smooth=%.2f specLevel=%.2f when=%s key=%s|%s",
             r.className.c_str(), src, coat ? sent.coatWeight : 0.0f, coat ? sent.coatRoughness : 0.0f,
             fuzz ? sent.fuzzWeight : 0.0f, fuzz ? sent.fuzzRoughness : 0.0f, sent.coatRoughnessRampMin,
             sent.coatRoughnessRampMax, coat ? sent.coatIor : 0.0f, coat ? sent.coatDarkening : 0.0f,
             sent.diffuseRoughness, (sent.flags & kOpenPbrFlagSpecular) ? 1 : 0, metalTint ? 1 : 0, film,
             sent.revision, sent.flags, sent.fuzzColor.x, sent.fuzzColor.y, sent.fuzzColor.z,
             out.values.metalTint[0], out.values.metalTint[1], out.values.metalTint[2], out.metalFace[0], out.metalFace[1],
             out.metalFace[2], signals.picturesKnown ? signals.metalShare : -1.0f, signals.glossKnown ? signals.gloss : -1.0f,
             q.root.empty() ? "-" : q.root.c_str(), q.env.empty() ? "-" : q.env.c_str(), q.mat.empty() ? "-" : q.mat.c_str(), q.mesh.empty() ? "-" : q.mesh.c_str(),
             q.stableKey.empty() ? "-" : q.stableKey.c_str(), q.smoothness, q.specLevel, FlagNames(q.flags).c_str(),
             MaterialTable::Normalize(q.tex).c_str(), MaterialTable::Normalize(q.shape).c_str());
    return out;
}

bool FillOpenPbr(const MaterialTable::Layers& layers, MaterialInfoOpenPbrEXT& e, float& filmThickness,
                 bool& metalTint) {
    e = {};
    filmThickness = 0.0f;
    metalTint = false;
    const uint32_t runtimeRev = RemixAPI::OpenPbrRevision();
    if (!layers.active || runtimeRev == 0) return false;

    // The newest revision both sides know; its body size (88 bytes for 1-3, which share a layout).
    const uint32_t rev = (std::min)(runtimeRev, 5u);
    e.sType = static_cast<remixapi_StructType>(kStructTypeMaterialInfoOpenPbrEXT);
    e.pNext = nullptr;
    e.revision = rev;
    e.bodySize = rev >= 5 ? 120u : (rev == 4 ? 112u : 88u);
    e.flags = kOpenPbrFlagUseNewBsdf;

    const MaterialTable::ClassValues& v = layers.values;
    if (v.hasDiffuseRoughness) e.diffuseRoughness = v.diffuseRoughness;

    // Specular. The metal tint rides on specularColor (F82, revision 5). It also scales the
    // dielectric F0 of the same material: the submit divides it out there.
    e.specularWeight = 1.0f;
    e.specularColor = { 1.0f, 1.0f, 1.0f };
    e.specularIor = 1.5f;
    bool specular = false;
    if (v.hasSpecular) {
        specular = true;
        e.specularWeight = v.specularWeight;
        if (v.hasSpecularIor) e.specularIor = v.specularIor;
        if (v.hasSpecularColor) e.specularColor = { v.specularColor[0], v.specularColor[1], v.specularColor[2] };
    }
    if (v.hasMetalTint && rev >= 5) {
        specular = true;
        metalTint = true;
        e.specularColor = { e.specularColor.x * v.metalTint[0], e.specularColor.y * v.metalTint[1],
                            e.specularColor.z * v.metalTint[2] };
    }
    if (specular) e.flags |= kOpenPbrFlagSpecular;

    // Coat (revision 2). The ramp needs revision 4; without it the class's coat.noramp applies.
    const bool ramp = rev >= 4;
    float cw = 0.0f, cr = 0.0f;
    if (rev >= 2 && v.CoatFor(ramp, cw, cr) && cw > 0.0f) {
        e.flags |= kOpenPbrFlagCoat;
        e.coatWeight = cw;
        e.coatRoughness = cr;
        e.coatColor = { v.coatColor[0], v.coatColor[1], v.coatColor[2] };
        e.coatIor = v.coatIor;               // 1.5 unless the class sets coat.ior
        e.coatDarkening = v.coatDarkening;   // 0 unless the class sets coat.darkening
        if (ramp && v.hasRamp && v.rampMin < v.rampMax) {
            e.coatRoughnessRampMin = v.rampMin;
            e.coatRoughnessRampMax = v.rampMax;
        }
    }

    // Fuzz (revision 3). fuzz.color = albedo has become a colour by now (MaterialSignals::Apply).
    if (rev >= 3 && v.hasFuzz && v.fuzzWeight > 0.0f) {
        e.flags |= kOpenPbrFlagFuzz;
        e.fuzzWeight = v.fuzzWeight;
        e.fuzzRoughness = v.fuzzRoughness;
        e.fuzzColor = { 1.0f, 1.0f, 1.0f };
        if (v.fuzzColorMode == MaterialTable::ClassValues::FuzzColor::Rgb) {
            e.fuzzColor = { v.fuzzColor[0], v.fuzzColor[1], v.fuzzColor[2] };
        }
    }

    // Thin film: the thickness goes on the opaque material; its IOR needs revision 5.
    if (v.hasFilm && v.filmThickness > 0.0f) {
        filmThickness = v.filmThickness;
        if (rev >= 5 && v.hasFilmIor) e.thinFilmIor = v.filmIor;
    }
    return true;
}

void EnsureRuntimeOptions(const MaterialInfoOpenPbrEXT& sent, bool metalTint) {
    static std::atomic<bool> sModeSet{false};
    if (!sModeSet.exchange(true)) {
        // The release rtx.conf turns the BSDF on (mode 2, coat, fuzz). Not set from here: a value sent through the API
        // lands in the user settings, which outrank what the developer menu writes, so its switch did nothing.
        _MESSAGE("FO4RemixPlugin: [MatTable] first OpenPBR material (revision %u, %u-byte body); the BSDF mode, coat "
                 "and fuzz come from rtx.conf", sent.revision, sent.bodySize);
    }
    static std::atomic<bool> sTintSet{false};
    if (metalTint && !sTintSet.exchange(true)) {
        RemixRenderer::QueueConfigVariable("rtx.opaqueMaterial.energyConservingBsdf.enableMetalTint", "True");
    }
}

uint64_t Hash(const MaterialTable::Layers& layers) {
    if (!layers.active) return 0;
    uint64_t h = 0x4D41545441424C45ULL;   // 'MATTABLE'
    h = HashValues(h, layers.values);
    return h ? h : 1;
}

std::string StatsText() {
    if (!g_config.materialTable) return "off ([Materials] MaterialTable)";
    if (TestHackActive()) return "inactive (TEST ONLY FO4TEST_OPENPBR_* hack on)";
    std::shared_ptr<const MaterialTable::Table> table;
    {
        std::lock_guard<std::mutex> lk(g_tableMutex);
        table = g_table;
    }
    bool embeddedBase = false;
    {
        std::lock_guard<std::mutex> lk(g_tableMutex);
        embeddedBase = g_embeddedBase;
    }
    char buf[640];
    if (!table) return "not loaded yet (no lit material resolved)";
    std::vector<std::pair<uint64_t, std::string>> top;
    uint64_t bySource[4], excluded, coat, fuzz, tint, diffuse;
    {
        std::lock_guard<std::mutex> lk(g_seenMutex);
        for (const auto& c : g_classCounts) top.emplace_back(c.second, c.first);
        std::memcpy(bySource, g_bySource, sizeof(bySource));
        excluded = g_excludedCount;
        coat = g_coatCount;
        fuzz = g_fuzzCount;
        tint = g_tintCount;
        diffuse = g_diffuseCount;
    }
    std::sort(top.begin(), top.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    std::string topText;
    for (size_t i = 0; i < top.size() && i < 4; ++i) {
        char t[96];
        snprintf(t, sizeof(t), "%s%s %llu", i ? ", " : "", top[i].second.c_str(), (unsigned long long)top[i].first);
        topText += t;
    }
    snprintf(buf, sizeof(buf),
             "%zu rules, %zu files%s, rev %u | materials: rule %llu, override %llu, fallback %llu, none %llu, "
             "excluded %llu | coat %llu, fuzz %llu, metal tint %llu, rough diffuse %llu | %s",
             table->RuleCount(), table->Files().size(), embeddedBase ? " (embedded base)" : "",
             RemixAPI::OpenPbrRevision(), (unsigned long long)bySource[(int)MaterialTable::Source::Rule],
             (unsigned long long)bySource[(int)MaterialTable::Source::Material],
             (unsigned long long)bySource[(int)MaterialTable::Source::Fallback],
             (unsigned long long)bySource[(int)MaterialTable::Source::Nothing], (unsigned long long)excluded,
             (unsigned long long)coat, (unsigned long long)fuzz, (unsigned long long)tint, (unsigned long long)diffuse, topText.c_str());
    return buf;
}

}  // namespace MaterialLayers
