// Cell viewer host: renders one exported FO4 cell through the Remix API with
// no game process, from cameras a run file names, and saves PNGs.
//
//   cellview_host.exe <run.txt> [--lights-only]
//
// --lights-only writes lights_host.json and exits before the runtime loads:
// the light decisions need no GPU.
// tools/cell_viewer/cellview.py writes the run file and reads the outputs
// (tools/cell_viewer/README.md). The placed lights go through the plugin's own
// code: config.cpp reads the ini, fixture_lights.h and fill_lights.h with the
// generated tables place and classify them, light_record.h derives the Remix
// lights. The window is a popup that is never shown, so nothing takes focus.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <wincodec.h>

#include "config.h"
#include "fill_lights.h"
#include "fixture_lights.h"
#include "light_record.h"
#include "window_lights.h"
#include "remix/remix_c.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <initializer_list>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace FixtureLights {
namespace Data {
#include "fixture_lights_data.inc"
}  // namespace Data
}  // namespace FixtureLights

namespace FillLights {
namespace Data {
#include "fill_lights_data.inc"
}  // namespace Data
}  // namespace FillLights

namespace WindowLights {
namespace Data {
#include "window_lights_data.inc"
}  // namespace Data
}  // namespace WindowLights

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

namespace {

// ---- small helpers ----

[[noreturn]] void Fail(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    std::fprintf(stderr, "error: ");
    std::vfprintf(stderr, fmt, args);
    std::fprintf(stderr, "\n");
    va_end(args);
    std::exit(1);
}

double Seconds(Clock::time_point since) {
    return std::chrono::duration<double>(Clock::now() - since).count();
}

// A host_scene.txt token: '%XX' is a byte, '-' is the empty string.
std::string Decode(const std::string& token) {
    if (token == "-") return {};
    std::string out;
    for (size_t i = 0; i < token.size(); ++i) {
        if (token[i] == '%' && i + 2 < token.size()) {
            out.push_back(static_cast<char>(std::strtoul(token.substr(i + 1, 2).c_str(), nullptr, 16)));
            i += 2;
        } else {
            out.push_back(token[i]);
        }
    }
    return out;
}

std::wstring Wide(const std::string& s) {
    return fs::path(s).wstring();
}

std::string JsonString(const std::string& s) {
    std::string out = "\"";
    for (const char ch : s) {
        if (ch == '"' || ch == '\\') {
            out.push_back('\\');
            out.push_back(ch);
        } else if (static_cast<unsigned char>(ch) < 0x20) {
            char buf[8];
            std::snprintf(buf, sizeof(buf), "\\u%04x", ch);
            out += buf;
        } else {
            out.push_back(ch);
        }
    }
    return out + "\"";
}

// AssetKeys::KeyOf: FNV-1a 64 of the name, lowercase with forward slashes; never 0.
uint64_t KeyOf(const std::string& name) {
    uint64_t h = 0xCBF29CE484222325ull;
    for (char ch : name) {
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
        if (ch == '\\') ch = '/';
        h = (h ^ static_cast<uint8_t>(ch)) * 0x100000001B3ull;
    }
    return h ? h : 1;
}

struct Tokens {
    std::vector<std::string> t;
    size_t at = 1;
    const std::string& Next() {
        if (at >= t.size()) Fail("line too short: %s", t.empty() ? "" : t[0].c_str());
        return t[at++];
    }
    double D() { return std::strtod(Next().c_str(), nullptr); }
    float F() { return static_cast<float>(D()); }
    int64_t I() { return std::strtoll(Next().c_str(), nullptr, 10); }
    uint64_t Hex() { return std::strtoull(Next().c_str(), nullptr, 16); }
    std::string S() { return Decode(Next()); }
    bool More() const { return at < t.size(); }
    bool Opt(float* out) {
        const std::string& s = Next();
        if (s == "-") return false;
        *out = static_cast<float>(std::strtod(s.c_str(), nullptr));
        return true;
    }
};

std::vector<Tokens> ReadLines(const fs::path& path) {
    std::ifstream in(path);
    if (!in) Fail("cannot read %s", path.string().c_str());
    std::vector<Tokens> out;
    std::string line;
    while (std::getline(in, line)) {
        std::istringstream ss(line);
        Tokens tk;
        std::string w;
        while (ss >> w) tk.t.push_back(w);
        if (!tk.t.empty() && tk.t[0][0] != '#') out.push_back(std::move(tk));
    }
    return out;
}

// ---- the run file ----

struct Camera {
    std::string name;
    float pos[3], forward[3], up[3], right[3];
    float fovY, nearPlane, farPlane;
    std::vector<uint32_t> shots;  // frame counts to save a PNG after, ascending
};

struct Run {
    fs::path scene, runtime, ini, rtxConf, mods, logs, out, cache;
    uint32_t width = 1280, height = 720;
    double frameTimeMs = 1000.0 / 60.0;
    std::vector<std::pair<std::string, std::string>> sets;
    std::vector<Camera> cameras;
    uint32_t screenshotTimeoutFrames = 1200;
    // Warm-up before any image: frames per camera in turn, until the shader
    // log has been quiet this long, or the timeout.
    uint32_t warmupFramesPerCamera = 30;
    double shaderQuietSeconds = 3.0, warmupTimeoutSeconds = 300.0;
    // Exposure calibration: start in stops, median target (sRGB 0..255), steps, frames per view and step.
    bool calibrate = false;
    float calibrateStart = 8.0f, calibrateTarget = 100.0f;
    uint32_t calibrateSteps = 6, calibrateFrames = 60;
    // The game hour: the window lights' and region lights' colors.
    float hour = 12.0f;
};

Run ReadRun(const fs::path& path) {
    Run run;
    for (Tokens& tk : ReadLines(path)) {
        const std::string& k = tk.t[0];
        if (k == "scene") run.scene = tk.S();
        else if (k == "runtime") run.runtime = tk.S();
        else if (k == "ini") run.ini = tk.S();
        else if (k == "rtxconf") run.rtxConf = tk.S();
        else if (k == "mods") run.mods = tk.S();
        else if (k == "logs") run.logs = tk.S();
        else if (k == "out") run.out = tk.S();
        else if (k == "cache") run.cache = tk.S();
        else if (k == "size") { run.width = static_cast<uint32_t>(tk.I()); run.height = static_cast<uint32_t>(tk.I()); }
        else if (k == "frametime") run.frameTimeMs = tk.D();
        else if (k == "hour") run.hour = tk.F();
        else if (k == "screenshot_timeout_frames") run.screenshotTimeoutFrames = static_cast<uint32_t>(tk.I());
        else if (k == "warmup") {
            run.warmupFramesPerCamera = static_cast<uint32_t>(tk.I());
            run.shaderQuietSeconds = tk.D();
            run.warmupTimeoutSeconds = tk.D();
        } else if (k == "calibrate") {
            run.calibrate = true;
            run.calibrateStart = tk.F();
            run.calibrateTarget = tk.F();
            run.calibrateSteps = static_cast<uint32_t>(tk.I());
            run.calibrateFrames = static_cast<uint32_t>(tk.I());
        }
        else if (k == "set") { std::string key = tk.S(); run.sets.emplace_back(key, tk.S()); }
        else if (k == "camera") {
            Camera c;
            c.name = tk.S();
            for (float* v : { c.pos, c.forward, c.up, c.right }) {
                for (int i = 0; i < 3; ++i) v[i] = tk.F();
            }
            c.fovY = tk.F();
            c.nearPlane = tk.F();
            c.farPlane = tk.F();
            std::stringstream shots(tk.S());
            std::string n;
            while (std::getline(shots, n, ',')) c.shots.push_back(static_cast<uint32_t>(std::strtoul(n.c_str(), nullptr, 10)));
            std::sort(c.shots.begin(), c.shots.end());
            if (c.shots.empty() || c.shots[0] == 0) Fail("camera %s needs frame counts above 0", c.name.c_str());
            run.cameras.push_back(std::move(c));
        } else {
            Fail("unknown run line '%s'", k.c_str());
        }
    }
    if (run.scene.empty() || run.runtime.empty() || run.out.empty() || run.logs.empty()) {
        Fail("the run file needs scene, runtime, logs and out");
    }
    return run;
}

// ---- the scene file ----

struct TextureRow {
    uint64_t hash;
    uint32_t width, height, mips, format, vkFormat, encoding;
    uint64_t offset, size;
};

struct MaterialRow {
    uint64_t hash;
    int albedo, normal, rough, emissive;
    float emissiveColor[3], emissiveIntensity;
    int emissiveKind;  // 0 none, 1 a lit shape's emit color or glow map, 2 an effect emitter
    int alphaTest, alphaOp, alphaRef, blend, src, dst, vertexColors;
    float albedoConstant[3], roughnessConstant;
};

struct MeshRow {
    uint64_t hash;
    int material;
    uint64_t vertexOffset, vertexCount, indexOffset, indexCount;
    // For the window rule: the material path, the shape name, and whether the
    // shape is an effect, emits on its own, and blends additively.
    std::string source, shape;
    bool effect = false, emits = false, additive = false;
};

struct InstanceRow {
    int mesh;
    int doubleSided;
    float transform[12];
    int ref = -1;  // index into Scene::refs
};

struct RefRow {
    std::string form, base, model;
    uint64_t modelHash;
    uint32_t flags;
    float pos[3], rot[3], scale;
};

struct AttachedRow {
    int row = -1;
    float gain = 1.0f, origin[3] = {}, rowX[3] = {}, rowZ[3] = {}, scale = 1.0f;
};

struct LightRow {
    std::string form, base, assetName, gobo;
    bool hasModel;
    uint64_t assetKey;
    uint32_t runtimeFormID, refFlags, flags, radius, color;
    float fade, fov;
    bool hasXrds, hasXlig;
    float xrds = 0.0f, xligFade = 0.0f, xligFov = 0.0f;
    float pos[3], refPos[3], dir[3];
    AttachedRow attached;
};

struct Scene {
    std::string cellName, cellKey;
    std::vector<TextureRow> textures;
    std::vector<MaterialRow> materials;
    std::vector<MeshRow> meshes;
    std::vector<InstanceRow> instances;
    std::vector<RefRow> refs;
    std::vector<LightRow> lights;
};

Scene ReadScene(const fs::path& path) {
    Scene s;
    for (Tokens& tk : ReadLines(path)) {
        const std::string& k = tk.t[0];
        if (k == "cellviewer") {
            if (tk.I() != 1) Fail("host_scene.txt is a newer format; export the cell again");
        } else if (k == "cell") {
            s.cellName = tk.S();
            s.cellKey = tk.S();
        } else if (k == "texture") {
            TextureRow t;
            tk.I();
            t.hash = tk.Hex();
            t.width = static_cast<uint32_t>(tk.I());
            t.height = static_cast<uint32_t>(tk.I());
            t.mips = static_cast<uint32_t>(tk.I());
            t.format = static_cast<uint32_t>(tk.I());
            t.vkFormat = static_cast<uint32_t>(tk.I());
            t.encoding = static_cast<uint32_t>(tk.I());
            t.offset = static_cast<uint64_t>(tk.I());
            t.size = static_cast<uint64_t>(tk.I());
            s.textures.push_back(t);
        } else if (k == "material") {
            MaterialRow m;
            tk.I();
            m.hash = tk.Hex();
            m.albedo = static_cast<int>(tk.I());
            m.normal = static_cast<int>(tk.I());
            m.rough = static_cast<int>(tk.I());
            m.emissive = static_cast<int>(tk.I());
            for (float& c : m.emissiveColor) c = tk.F();
            m.emissiveIntensity = tk.F();
            m.emissiveKind = static_cast<int>(tk.I());
            m.alphaTest = static_cast<int>(tk.I());
            m.alphaOp = static_cast<int>(tk.I());
            m.alphaRef = static_cast<int>(tk.I());
            m.blend = static_cast<int>(tk.I());
            m.src = static_cast<int>(tk.I());
            m.dst = static_cast<int>(tk.I());
            m.vertexColors = static_cast<int>(tk.I());
            for (float& c : m.albedoConstant) c = tk.F();
            m.roughnessConstant = tk.F();
            s.materials.push_back(m);
        } else if (k == "mesh") {
            MeshRow m;
            tk.I();
            m.hash = tk.Hex();
            m.material = static_cast<int>(tk.I());
            m.vertexOffset = static_cast<uint64_t>(tk.I());
            m.vertexCount = static_cast<uint64_t>(tk.I());
            m.indexOffset = static_cast<uint64_t>(tk.I());
            m.indexCount = static_cast<uint64_t>(tk.I());
            if (tk.More()) {
                m.source = tk.S();
                m.shape = tk.S();
                m.effect = tk.I() != 0;
                m.emits = tk.I() != 0;
                m.additive = tk.I() != 0;
            }
            s.meshes.push_back(std::move(m));
        } else if (k == "instance") {
            InstanceRow i;
            i.mesh = static_cast<int>(tk.I());
            i.doubleSided = static_cast<int>(tk.I());
            for (float& v : i.transform) v = tk.F();
            if (tk.More()) i.ref = static_cast<int>(tk.I());
            s.instances.push_back(i);
        } else if (k == "ref") {
            RefRow r;
            r.form = tk.S();
            r.base = tk.S();
            r.model = tk.S();
            r.modelHash = tk.Hex();
            r.flags = static_cast<uint32_t>(tk.I());
            for (float& v : r.pos) v = tk.F();
            for (float& v : r.rot) v = tk.F();
            r.scale = tk.F();
            s.refs.push_back(std::move(r));
        } else if (k == "light") {
            LightRow l;
            l.form = tk.S();
            l.base = tk.S();
            l.hasModel = tk.I() != 0;
            l.assetName = tk.S();
            l.assetKey = tk.Hex();
            l.runtimeFormID = static_cast<uint32_t>(tk.Hex());
            l.refFlags = static_cast<uint32_t>(tk.I());
            l.flags = static_cast<uint32_t>(tk.I());
            l.radius = static_cast<uint32_t>(tk.I());
            l.color = static_cast<uint32_t>(tk.I());
            l.fade = tk.F();
            l.fov = tk.F();
            l.hasXrds = tk.Opt(&l.xrds);
            l.hasXlig = tk.Opt(&l.xligFade);
            tk.Opt(&l.xligFov);
            l.gobo = tk.S();
            for (float& v : l.pos) v = tk.F();
            for (float& v : l.refPos) v = tk.F();
            for (float& v : l.dir) v = tk.F();
            s.lights.push_back(std::move(l));
        } else if (k == "attached") {
            if (s.lights.empty()) Fail("an attached line before any light");
            AttachedRow& a = s.lights.back().attached;
            a.row = static_cast<int>(tk.I());
            a.gain = tk.F();
            for (float& v : a.origin) v = tk.F();
            for (float& v : a.rowX) v = tk.F();
            for (float& v : a.rowZ) v = tk.F();
            a.scale = tk.F();
        } else {
            Fail("unknown scene line '%s'", k.c_str());
        }
    }
    return s;
}

// ---- the plugin's light path ----

// A form key '<plugin>|<local hex>' against a generated table's plugin list.
template <size_t N, typename FormT>
bool ParseForm(const char* const (&plugins)[N], const std::string& key, FormT* out) {
    const size_t bar = key.find('|');
    if (bar == std::string::npos) return false;
    for (uint16_t i = 0; i < N; ++i) {
        if (key.compare(0, bar, plugins[i]) == 0) {
            out->plugin = i;
            out->local = static_cast<uint32_t>(std::strtoul(key.c_str() + bar + 1, nullptr, 16));
            return true;
        }
    }
    return false;
}

std::string PluginOf(const std::string& form) {
    return form.substr(0, form.find('|'));
}

bool SamePath(std::string a, std::string b) {
    for (std::string* s : { &a, &b }) {
        for (char& ch : *s) {
            if (ch == '/') ch = '\\';
            if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
        }
    }
    return a == b;
}

// SpotFullAngleFromFov (bs_extraction.cpp): the half-angle clamped to 1..160 degrees.
float SpotFullAngleFromFov(float fov) {
    if (!std::isfinite(fov) || !(fov > 0.0f)) return 0.0f;
    return std::clamp(fov, 2.0f, 320.0f);
}

struct LightOut {
    const LightRow* row = nullptr;
    std::string gate = "submitted";
    std::string windowClass;  // "window" for a window's light or a light a window covers
    std::string fixture = "none";
    std::string fixtureWhy;
    float radius = 0.0f, fade = 0.0f, coneFull = 0.0f;
    bool engineSpot = false;
    ExtractedLight light = {};
    bool dropped = false;
};

// FixtureLights::ResolvePlaced and ReadPlacedPart for an exported reference
// set: the fixture references must stand in the cell with their vanilla base,
// model and model file, where the table has them relative to the light.
bool ResolvePlaced(const std::unordered_map<std::string, const RefRow*>& refs,
                   const LightRow& l, bool spot, FixtureLights::Placement* out, std::string* why) {
    namespace D = FixtureLights::Data;
    FixtureLights::Form form;
    if (!ParseForm(D::kPlugins, l.form, &form)) return false;
    const FixtureLights::Placed* row = std::lower_bound(
        std::begin(D::kPlaced), std::end(D::kPlaced), form,
        [](const FixtureLights::Placed& a, const FixtureLights::Form& key) { return a.light < key; });
    if (row == std::end(D::kPlaced) || !(row->light == form)) return false;
    if (row->spot != spot) {
        *why = "placed row: spot differs";
        return false;
    }
    std::vector<FixtureLights::Part> parts(row->linkCount);
    for (uint32_t i = 0; i < row->linkCount; ++i) {
        const FixtureLights::Link& link = D::kLinks[row->firstLink + i];
        char key[64];
        std::snprintf(key, sizeof(key), "%s|%06x", PluginOf(l.form).c_str(), link.fixture.local);
        const auto it = refs.find(key);
        if (it == refs.end()) {
            *why = std::string("placed row: fixture ") + key + " is not in the cell";
            return false;
        }
        const RefRow& fx = *it->second;
        FixtureLights::Form fixtureForm, baseForm;
        if ((fx.flags & 0x820) || !ParseForm(D::kPlugins, fx.form, &fixtureForm) ||
            !(fixtureForm == link.fixture) || !ParseForm(D::kPlugins, fx.base, &baseForm) ||
            !(baseForm == link.base)) {
            *why = std::string("placed row: fixture ") + key + " is gone or has another base";
            return false;
        }
        const FixtureLights::FixtureModel& model = D::kFixtureModels[link.model];
        if (!SamePath(fx.model, model.path) || fx.modelHash != model.hash) {
            *why = std::string("placed row: fixture model ") + model.path + " is not the vanilla file";
            return false;
        }
        FixtureLights::Part& part = parts[i];
        const float scale = static_cast<float>(static_cast<uint16_t>(std::lround(fx.scale * 100.0f))) * 0.01f;
        float local[3];
        if (!FixtureLights::FrameFromAngles(fx.rot, scale, &part.frame)) return false;
        FixtureLights::ToLocal(part.frame, fx.pos, l.refPos, local);
        if (!FixtureLights::Within(local, link.light, FixtureLights::kPlacedSlack)) {
            *why = std::string("placed row: fixture ") + key + " moved";
            return false;
        }
        part.emitters = D::kEmitters + link.firstEmitter;
        part.count = link.emitterCount;
        part.gain = link.gain;
        part.origin[0] = fx.pos[1];
        part.origin[1] = fx.pos[0];
        part.origin[2] = fx.pos[2];
    }
    out->placed = std::make_shared<const std::vector<FixtureLights::Part>>(std::move(parts));
    return true;
}

// FixtureLights::ResolveAttached with the exporter's match (tools/light_placement/table.py).
bool ResolveAttached(const LightRow& l, bool spot, FixtureLights::Placement* out, std::string* why) {
    namespace D = FixtureLights::Data;
    const AttachedRow& a = l.attached;
    if (a.row < 0) return false;
    if (a.row >= static_cast<int>(std::size(D::kAttached))) {
        *why = "attached row past the table; export the cell again";
        return false;
    }
    const FixtureLights::Attached& row = D::kAttached[a.row];
    if (row.spot != spot) return false;
    FixtureLights::Part& part = out->attached;
    if (!FixtureLights::FrameFromWorld(a.rowX, a.rowZ, a.scale, &part.frame)) {
        *why = "attached row: the fixture node has no usable frame";
        return false;
    }
    part.emitters = D::kEmitters + row.firstEmitter;
    part.count = row.emitterCount;
    part.gain = a.gain;
    part.levels = row.levels;
    part.origin[0] = a.origin[1];
    part.origin[1] = a.origin[0];
    part.origin[2] = a.origin[2];
    return true;
}

// The table window of an exported reference: its row index, or kNone when it
// has none, is disabled or has another base (WindowLights::FindWindowLocked
// and SameBase).
uint32_t FindWindow(const RefRow& r) {
    namespace D = WindowLights::Data;
    WindowLights::Form form, base;
    if ((r.flags & 0x820) || !ParseForm(D::kPlugins, r.form, &form)) return ExtractedLight::kNone;
    const WindowLights::Window* row = std::lower_bound(
        std::begin(D::kWindows), std::end(D::kWindows), form,
        [](const WindowLights::Window& a, const WindowLights::Form& key) { return a.ref < key; });
    if (row == std::end(D::kWindows) || !(row->ref == form)) return ExtractedLight::kNone;
    if (!ParseForm(D::kPlugins, r.base, &base) || !(base == row->base)) return ExtractedLight::kNone;
    return static_cast<uint32_t>(row - std::begin(D::kWindows));
}

const FixtureLights::Emitter* WindowEmitters() {
    namespace D = WindowLights::Data;
    static const std::vector<FixtureLights::Emitter> s_emitters = [] {
        std::vector<FixtureLights::Emitter> e;
        for (const WindowLights::Window& w : D::kWindows) e.push_back(WindowLights::EmitterOf(w));
        return e;
    }();
    return s_emitters.data();
}

// The rows of the window lights, for lights_host.json.
std::vector<std::unique_ptr<LightRow>> g_windowRows;

// BsExtraction::ExtractCellLights for the exported placed lights, then
// WindowLights::Apply and FillLights::Apply. Engine-list lights are not part
// of the export.
std::vector<LightOut> BuildLights(const Scene& scene, const PluginConfig& cfg, float hour) {
    std::unordered_map<std::string, const RefRow*> refs;
    for (const RefRow& r : scene.refs) refs[r.form] = &r;
    std::vector<LightOut> out;
    for (const LightRow& l : scene.lights) {
        LightOut o;
        o.row = &l;
        if (l.radius == 0 || l.radius > 100000) {
            o.gate = "no radius";
            out.push_back(std::move(o));
            continue;
        }
        float radius = static_cast<float>(l.radius);
        float fade = std::isfinite(l.fade) ? l.fade : 1.0f;
        float fov = std::isfinite(l.fov) ? l.fov : 90.0f;
        if (cfg.lightsUseRefOverrides) {
            if (l.hasXrds && std::isfinite(l.xrds)) radius += l.xrds;
            if (l.hasXlig) {
                if (std::isfinite(l.xligFade)) fade += l.xligFade;
                if (std::isfinite(l.xligFov)) fov += l.xligFov;
            }
        }
        if (cfg.lightsHonourEngineState) {
            // Offline, no live light exists, so an off-by-default light stays off.
            if (l.refFlags & 0x820) o.gate = "disabled reference";
            else if (!(fade > 0.0f)) o.gate = "no fade";
            else if (!(radius > 0.0f)) o.gate = "no radius";
            else if (l.flags & 0x20) o.gate = "off by default";
        } else {
            if (!(fade > 0.0f) || fade > 100.0f) fade = 1.0f;
            if (!(radius > 0.0f)) radius = static_cast<float>(l.radius);
        }
        fade = std::min(fade, 100.0f);
        bool engineSpot = false;
        if (l.flags & 0x4000) engineSpot = true;
        else if (l.flags & 0x400) engineSpot = fov < 180.0f;
        const float coneFull = engineSpot ? SpotFullAngleFromFov(fov) : 0.0f;
        const bool isSpot = cfg.lightsSpotShaping && engineSpot && coneFull > 0.0f;
        o.radius = radius;
        o.fade = fade;
        o.engineSpot = engineSpot;
        o.coneFull = coneFull;

        ExtractedLight& light = o.light;
        light.hash = FnvHashCombine(0xCBF29CE484222325ULL, static_cast<uint64_t>(l.runtimeFormID));
        if (cfg.stableLightKeys) {
            light.assetName = l.assetName;
            light.assetKey = KeyOf(l.assetName);
        }
        light.refrFormID = l.runtimeFormID;
        light.lighFlags = l.flags;
        light.position[0] = l.pos[1];
        light.position[1] = l.pos[0];
        light.position[2] = l.pos[2];
        light.posSource = 1;
        if (o.gate == "submitted") {
            if (ResolvePlaced(refs, l, engineSpot, &light.fixture, &o.fixtureWhy)) {
                o.fixture = "placed";
            } else if (ResolveAttached(l, engineSpot, &light.fixture, &o.fixtureWhy)) {
                o.fixture = "attached";
            }
        }
        light.color[0] = (l.color & 0xFF) / 255.0f;
        light.color[1] = ((l.color >> 8) & 0xFF) / 255.0f;
        light.color[2] = ((l.color >> 16) & 0xFF) / 255.0f;
        light.fade = fade;
        light.radius = radius;
        light.isSpotLight = isSpot;
        light.castsShadow = (l.flags & (0x400 | 0x800 | 0x1000)) != 0;
        light.goboTexture = l.gobo;
        if (o.gate == "submitted" && !light.fixture.Count()) {
            namespace D = FillLights::Data;
            FillLights::Form form;
            const FillLights::Kind* kind = nullptr;
            if (ParseForm(D::kPlugins, l.form, &form)) {
                const FillLights::Row* r = std::lower_bound(
                    std::begin(D::kRows), std::end(D::kRows), form,
                    [](const FillLights::Row& a, const FillLights::Form& key) { return a.light < key; });
                if (r != std::end(D::kRows) && r->light == form) kind = &r->kind;
            }
            const FillLights::Class c =
                FillLights::Classify(kind, l.flags, l.gobo.c_str(), fade, cfg.lightsFillLightMaxFade);
            light.fillClass = (c == FillLights::Class::None || l.hasModel) ? FillLights::Class::None : c;
        }
        if (isSpot) {
            light.dirSource = 1;
            light.spotDirection[0] = l.dir[1];
            light.spotDirection[1] = l.dir[0];
            light.spotDirection[2] = l.dir[2];
            light.spotFOV = coneFull;
            light.spotSoftness = LightRules::SpotSoftness(coneFull);
        }
        out.push_back(std::move(o));
    }

    // WindowLights::ClassifyLight and Apply over the exported references.
    {
        namespace W = WindowLights;
        namespace D = WindowLights::Data;
        constexpr uint32_t kRegions = static_cast<uint32_t>(std::size(D::kRegions));
        uint32_t regionLights = 0, covered = 0, open = 0, windowLights = 0, present = 0;
        for (LightOut& o : out) {
            if (o.gate != "submitted" || o.light.fixture.Count()) continue;
            W::Form form;
            if (!ParseForm(D::kPlugins, o.row->form, &form)) continue;
            const W::LightRow* r = std::lower_bound(
                std::begin(D::kLights), std::end(D::kLights), form,
                [](const W::LightRow& a, const W::Form& key) { return a.light < key; });
            if (r == std::end(D::kLights) || !(r->light == form)) continue;
            o.light.windowRegion = r->region;
            o.light.windowIndex = r->window;
            if (cfg.lightsEmittanceRegions && r->region < kRegions) {
                W::RegionColor(D::kRegions[r->region], D::kClimate, hour, o.light.color);
                ++regionLights;
            }
        }
        if (cfg.lightsWindowLights != W::kWindowsOff) {
            std::vector<uint8_t> seen(std::size(D::kWindows), 0);
            for (const RefRow& r : scene.refs) {
                const uint32_t index = FindWindow(r);
                if (index == ExtractedLight::kNone || seen[index]) continue;
                seen[index] = 1;
                ++present;
                const W::Window& row = D::kWindows[index];
                float weight = 1.0f;
                if (W::EffectiveMode(row, cfg.lightsWindowOpenPanes) == W::Mode::Open) {
                    ++open;
                    weight = W::OpenNightWeight(hour);
                    if (!(weight > 0.0f)) continue;
                }
                float color[3] = { 1.0f, 1.0f, 1.0f };
                if (row.region < kRegions) {
                    W::RegionColor(D::kRegions[row.region], D::kClimate, cfg.lightsEmittanceRegions ? hour : 12.0f,
                                   color);
                }
                // The game stores the scale in hundredths.
                const float scale = static_cast<float>(static_cast<uint16_t>(std::lround(r.scale * 100.0f))) * 0.01f;
                LightOut o;
                if (!W::BuildWindowLight(index, row, WindowEmitters() + index, r.rot, r.pos, scale,
                                         static_cast<uint32_t>(KeyOf(r.form)), color,
                                         cfg.lightsWindowLightIntensity * weight, &o.light)) {
                    continue;
                }
                auto lr = std::make_unique<LightRow>();
                lr->form = "window|" + r.form;
                lr->assetName = lr->form;
                o.row = lr.get();
                g_windowRows.push_back(std::move(lr));
                if (cfg.stableLightKeys) {
                    o.light.assetName = o.row->assetName;
                    o.light.assetKey = KeyOf(o.light.assetName);
                }
                o.fixture = "window";
                o.windowClass = "window";
                o.radius = o.light.radius;
                o.fade = o.light.fade;
                out.push_back(std::move(o));
                ++windowLights;
            }
            for (LightOut& o : out) {
                const uint32_t w = o.light.windowIndex;
                if (o.gate == "submitted" && !o.light.windowLight && w < seen.size() && seen[w]) {
                    o.dropped = true;
                    o.windowClass = "window";
                    ++covered;
                }
            }
        }
        std::printf("windows: %u in the cell, %u open, %u window lights, %u stand-ins left out, %u region lights "
                    "at hour %.2f\n", present, open, windowLights, covered, regionLights, hour);
    }

    // FillLights::Apply over the submitted lights.
    std::vector<FillLights::Light> in;
    std::vector<size_t> index;
    for (size_t i = 0; i < out.size(); ++i) {
        if (out[i].gate != "submitted" || out[i].dropped) continue;
        const ExtractedLight& l = out[i].light;
        in.push_back({ { l.position[0], l.position[1], l.position[2] }, l.radius, l.fillClass });
        index.push_back(i);
    }
    std::vector<uint8_t> drop;
    const FillLights::Counts c = FillLights::Decide(in, cfg.lightsFillLights, cfg.lightsFillLightCoverUnits, &drop);
    for (size_t k = 0; k < index.size(); ++k) out[index[k]].dropped = drop[k] != 0;
    std::printf("lights: %zu placed, %zu submitted, %u fills (%u ambient only), %u left out, %u anchors\n",
                out.size(), in.size(), c.fills, c.ambient, c.dropped, c.anchors);
    return out;
}

// ---- Remix ----

struct Remix {
    remixapi_Interface api = {};
    HMODULE dll = nullptr;
};

void Check(remixapi_ErrorCode e, const char* what) {
    if (e != REMIXAPI_ERROR_CODE_SUCCESS) Fail("%s failed (%d)", what, static_cast<int>(e));
}

LRESULT CALLBACK WindowProc(HWND hwnd, UINT msg, WPARAM w, LPARAM l) {
    return DefWindowProcW(hwnd, msg, w, l);
}

void PumpMessages() {
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

std::wstring HashPath(uint64_t hash) {
    wchar_t buf[32];
    swprintf(buf, 32, L"0x%llX", static_cast<unsigned long long>(hash));
    return buf;
}

void WriteLightsJson(const fs::path& path, const Scene& scene, const std::vector<LightOut>& lights,
                     const std::vector<std::pair<const LightOut*, std::pair<uint32_t, LightRecord>>>& sent,
                     const PluginConfig& cfg) {
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.wstring().c_str(), L"w") || !f) Fail("cannot write %s", path.string().c_str());
    auto vec = [](const float v[3]) {
        char buf[128];
        std::snprintf(buf, sizeof(buf), "[%.6g,%.6g,%.6g]", v[0], v[1], v[2]);
        return std::string(buf);
    };
    // Remix space to game space (X and Y swapped back).
    auto game = [&](const float v[3]) {
        const float g[3] = { v[1], v[0], v[2] };
        return vec(g);
    };
    std::fprintf(f, "{\n \"cell\": %s,\n", JsonString(scene.cellName).c_str());
    std::fprintf(f, " \"settings\": {\"FillLights\": %u, \"FillLightMaxFade\": %.6g, \"FillLightCoverUnits\": %.6g, "
                    "\"FixtureLights\": %d, \"IntensityMode\": %u, \"Intensity\": %.6g, \"RadiusMul\": %.6g, "
                    "\"StableLightKeys\": %d, \"Enabled\": %d},\n",
                 cfg.lightsFillLights, cfg.lightsFillLightMaxFade, cfg.lightsFillLightCoverUnits,
                 cfg.lightsFixtureLights ? 1 : 0, cfg.lightsIntensityMode, cfg.lightIntensity, cfg.lightRadius,
                 cfg.stableLightKeys ? 1 : 0, cfg.lightsEnabled ? 1 : 0);
    std::fprintf(f, " \"lights\": [\n");
    for (size_t i = 0; i < lights.size(); ++i) {
        const LightOut& o = lights[i];
        const ExtractedLight& l = o.light;
        std::fprintf(f, "  {\"form\": %s, \"gate\": %s, \"sent\": %s, \"dropped\": %s, \"class\": %s, "
                        "\"fixture\": %s, \"fixtureWhy\": %s, \"emitters\": %u, \"radius\": %.6g, \"fade\": %.6g, "
                        "\"spot\": %s, \"coneFull\": %.6g, \"position\": %s, \"hash\": \"%016llX\"}%s\n",
                     JsonString(o.row->form).c_str(), JsonString(o.gate).c_str(),
                     (o.gate == "submitted" && !o.dropped && cfg.lightsEnabled) ? "true" : "false",
                     o.dropped ? "true" : "false",
                     JsonString(o.windowClass.empty() ? FillLights::ClassName(l.fillClass) : o.windowClass).c_str(),
                     JsonString(o.fixture).c_str(), JsonString(o.fixtureWhy).c_str(),
                     (cfg.lightsFixtureLights || l.windowLight) ? l.fixture.Count() : 0u, o.radius, o.fade,
                     l.isSpotLight ? "true" : "false", o.coneFull, game(l.position).c_str(),
                     static_cast<unsigned long long>(l.hash), i + 1 < lights.size() ? "," : "");
    }
    std::fprintf(f, " ],\n \"remixLights\": [\n");
    static const char* const kShapes[] = { "sphere", "disk", "rect", "cylinder" };
    for (size_t i = 0; i < sent.size(); ++i) {
        const LightOut& o = *sent[i].first;
        const uint32_t emitter = sent[i].second.first;
        const LightRecord& r = sent[i].second.second;
        std::fprintf(f, "  {\"form\": %s, \"emitter\": %u, \"shape\": \"%s\", \"position\": %s, \"radius\": %.6g, "
                        "\"size\": [%.6g,%.6g], \"axis\": %s, \"radiance\": %s, \"spot\": %s, \"spotDirection\": %s, "
                        "\"coneHalfAngle\": %.6g, \"coneSoftness\": %.6g, \"atFixture\": %s, \"assetName\": %s, "
                        "\"assetKey\": \"%016llX\"}%s\n",
                     JsonString(o.row->form).c_str(), emitter, kShapes[static_cast<int>(r.shape)],
                     game(r.position).c_str(), r.radius, r.size[0], r.size[1], game(r.axis).c_str(),
                     vec(r.radiance).c_str(), r.isSpot ? "true" : "false", game(r.spotDirection).c_str(),
                     r.spotConeAngle, r.spotSoftness, r.atFixture ? "true" : "false",
                     JsonString(r.assetName).c_str(), static_cast<unsigned long long>(r.assetKey),
                     i + 1 < sent.size() ? "," : "");
    }
    std::fprintf(f, " ]\n}\n");
    std::fclose(f);
}

// ---- readiness and images ----

// Follows the runtime's log for shader work: [ShaderCompile] lines, the
// prewarm's queued and finished lines, and its wait screen.
class ShaderLog {
public:
    explicit ShaderLog(fs::path path) : m_path(std::move(path)), m_lastEvent(Clock::now()) {}

    uint32_t Compiles() {
        Poll();
        return m_compiles;
    }

    double SecondsSinceEvent() {
        Poll();
        return Seconds(m_lastEvent);
    }

    // The prewarm has finished, its wait screen is closed and no shader work
    // was logged for quietSeconds.
    bool Ready(double quietSeconds) {
        Poll();
        return (m_prewarmDone || !m_prewarmSeen) && !m_waitScreen && Seconds(m_lastEvent) >= quietSeconds;
    }

private:
    void Poll() {
        // The log is read at most four times a second.
        if (m_polled && Seconds(m_lastPoll) < 0.25) return;
        m_polled = true;
        m_lastPoll = Clock::now();
        std::ifstream in(m_path, std::ios::binary);
        if (!in) return;
        in.seekg(0, std::ios::end);
        const std::streamoff end = in.tellg();
        if (end < m_offset) m_offset = 0;  // a new log
        if (end == m_offset) return;
        in.seekg(m_offset);
        std::string chunk(static_cast<size_t>(end - m_offset), '\0');
        in.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
        m_offset = end;
        m_partial += chunk;
        size_t start = 0;
        for (size_t nl; (nl = m_partial.find('\n', start)) != std::string::npos; start = nl + 1) {
            Line(m_partial.substr(start, nl - start));
        }
        m_partial.erase(0, start);
    }

    void Line(const std::string& line) {
        if (line.find("[ShaderCompile]") != std::string::npos) {
            ++m_compiles;
            m_lastEvent = Clock::now();
        } else if (line.find("[ShaderPrewarm]") != std::string::npos) {
            if (line.find("queued") != std::string::npos) {
                m_prewarmSeen = true;
                m_prewarmDone = false;
                m_lastEvent = Clock::now();
            } else if (line.find(" finished: ") != std::string::npos) {
                m_prewarmDone = true;
                m_lastEvent = Clock::now();
            } else if (line.find("wait screen shown") != std::string::npos) {
                m_waitScreen = true;
            } else if (line.find("wait screen closed") != std::string::npos) {
                m_waitScreen = false;
                m_lastEvent = Clock::now();
            }
        }
    }

    fs::path m_path;
    std::streamoff m_offset = 0;
    std::string m_partial;
    uint32_t m_compiles = 0;
    bool m_prewarmSeen = false, m_prewarmDone = false, m_waitScreen = false;
    Clock::time_point m_lastEvent, m_lastPoll;
    bool m_polled = false;
};

double SrgbToLinear(double v) {
    return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4);
}

// Appends the luma (0..255, Rec. 709 weights on the sRGB bytes) of every
// pixel of a PNG, decoded with the Windows Imaging Component.
bool AppendLuma(const fs::path& png, std::vector<uint8_t>* out) {
    static const bool comReady = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) || true;
    (void)comReady;
    IWICImagingFactory* factory = nullptr;
    IWICBitmapDecoder* decoder = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICFormatConverter* converter = nullptr;
    bool ok = false;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) &&
        SUCCEEDED(factory->CreateDecoderFromFilename(png.wstring().c_str(), nullptr, GENERIC_READ,
                                                     WICDecodeMetadataCacheOnDemand, &decoder)) &&
        SUCCEEDED(decoder->GetFrame(0, &frame)) && SUCCEEDED(factory->CreateFormatConverter(&converter)) &&
        SUCCEEDED(converter->Initialize(frame, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                        WICBitmapPaletteTypeCustom))) {
        UINT w = 0, h = 0;
        converter->GetSize(&w, &h);
        std::vector<uint8_t> px(static_cast<size_t>(w) * h * 4);
        if (SUCCEEDED(converter->CopyPixels(nullptr, w * 4, static_cast<UINT>(px.size()), px.data()))) {
            out->reserve(out->size() + static_cast<size_t>(w) * h);
            for (size_t i = 0; i < px.size(); i += 4) {
                const double y = 0.0722 * px[i] + 0.7152 * px[i + 1] + 0.2126 * px[i + 2];
                out->push_back(static_cast<uint8_t>(std::min(255.0, y + 0.5)));
            }
            ok = true;
        }
    }
    for (IUnknown* p : std::initializer_list<IUnknown*>{ converter, frame, decoder, factory }) {
        if (p) p->Release();
    }
    return ok;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    const bool lightsOnly = argc == 3 && std::wcscmp(argv[2], L"--lights-only") == 0;
    if (argc != 2 && !lightsOnly) {
        std::printf("usage: cellview_host.exe <run.txt> [--lights-only]\n");
        return 2;
    }
    const auto t0 = Clock::now();
    const Run run = ReadRun(argv[1]);
    const Scene scene = ReadScene(run.scene / "host_scene.txt");
    fs::create_directories(run.out);

    // The plugin's own ini reader and defaults.
    LoadConfigFrom(run.ini.string().c_str());
    const PluginConfig& cfg = g_config;
    const float outScale = OutputUnitScale();
    const double origin[3] = { 0.0, 0.0, 0.0 };

    // Lights first: they need no GPU, and lights_host.json is written even when the runtime fails.
    std::vector<LightOut> lights = BuildLights(scene, cfg, run.hour);
    std::vector<std::pair<const LightOut*, std::pair<uint32_t, LightRecord>>> sent;
    if (cfg.lightsEnabled) {
        for (const LightOut& o : lights) {
            if (o.gate != "submitted" || o.dropped) continue;
            const ExtractedLight& light = o.light;
            const uint32_t emitters = EmitterCount(light, cfg);
            for (uint32_t e = 0; e < emitters; ++e) {
                LightRecord rec = {};
                DeriveLightRecord(light, e, cfg, nullptr, rec);
                const uint64_t lhash = e ? FixtureLights::EmitterHash(light.hash, e) : light.hash;
                if (light.assetKey != 0) {
                    rec.assetKey = light.assetKey;
                    rec.assetAlias = lhash;
                    rec.assetName = light.assetName;
                    if (e) {
                        rec.assetName += "|emitter|" + std::to_string(e);
                        rec.assetKey = KeyOf(rec.assetName);
                    }
                }
                sent.push_back({ &o, { e, rec } });
            }
        }
    }
    WriteLightsJson(run.out / "lights_host.json", scene, lights, sent, cfg);
    std::printf("remix lights: %zu\n", sent.size());
    if (lightsOnly) return 0;

    // Environment the runtime reads at device creation.
    fs::create_directories(run.logs);
    {
        wchar_t dt[32];
        swprintf(dt, 32, L"%g", run.frameTimeMs);
        SetEnvironmentVariableW(L"RTX_FRAME_TIME_DELTA_MS", dt);
        SetEnvironmentVariableW(L"DXVK_WAIT_ASYNC_TEXTURES", L"1");
        SetEnvironmentVariableW(L"DXVK_ASYNC_ASSET_LOADING", L"0");
        SetEnvironmentVariableW(L"RTX_ENABLE_ASYNC_COMPILATION", L"0");
        SetEnvironmentVariableW(L"RTX_OPACITY_MICROMAP_BUILDING_UNLIMITED_BAKING_AND_BUILDING_BUDGETS", L"1");
        SetEnvironmentVariableW(L"RTX_API_RECORD", L"0");
        SetEnvironmentVariableW(L"DXVK_LOG_PATH", (run.logs.wstring() + L"\\").c_str());
        if (!run.cache.empty()) {
            fs::create_directories(run.cache);
            SetEnvironmentVariableW(L"DXVK_STATE_CACHE_PATH", run.cache.wstring().c_str());
            SetEnvironmentVariableW(L"DXVK_CAPTURE_PATH", (run.cache / "captures").wstring().c_str());
        }
        if (!run.mods.empty()) SetEnvironmentVariableW(L"DEFAULT_MODS_DIR", (run.mods.wstring() + L"\\").c_str());
        if (!run.rtxConf.empty()) SetEnvironmentVariableW(L"DXVK_RTX_CONFIG_FILE", run.rtxConf.wstring().c_str());
    }
    // user.conf and dxvk.conf are read from the working folder: the run folder has neither.
    SetCurrentDirectoryW(run.out.wstring().c_str());
    SetDllDirectoryW(run.runtime.wstring().c_str());
    Remix remix;
    const auto tLoad = Clock::now();
    remix.dll = LoadLibraryExW((run.runtime / "d3d9.dll").wstring().c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!remix.dll) Fail("cannot load %s (error %lu)", (run.runtime / "d3d9.dll").string().c_str(), GetLastError());
    auto initialize = reinterpret_cast<PFN_remixapi_InitializeLibrary>(GetProcAddress(remix.dll, "remixapi_InitializeLibrary"));
    if (!initialize) Fail("the runtime has no remixapi_InitializeLibrary");
    remixapi_InitializeLibraryInfo initInfo = {};
    initInfo.sType = REMIXAPI_STRUCT_TYPE_INITIALIZE_LIBRARY_INFO;
    initInfo.version = REMIXAPI_VERSION_MAKE(REMIXAPI_VERSION_MAJOR, REMIXAPI_VERSION_MINOR, REMIXAPI_VERSION_PATCH);
    Check(initialize(&initInfo, &remix.api), "InitializeLibrary");
    remixapi_Interface& api = remix.api;

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WindowProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"FO4CellViewer";
    RegisterClassExW(&wc);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    HWND hwnd = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, wc.lpszClassName, L"FO4 Cell Viewer", WS_POPUP,
                                0, 0, static_cast<int>(run.width), static_cast<int>(run.height), nullptr, nullptr,
                                wc.hInstance, nullptr);
    if (!hwnd) Fail("CreateWindowEx failed (%lu)", GetLastError());
    remixapi_StartupInfo startup = {};
    startup.sType = REMIXAPI_STRUCT_TYPE_STARTUP_INFO;
    startup.hwnd = hwnd;
    Check(api.Startup(&startup), "Startup");
    const double startupSeconds = Seconds(tLoad);
    std::printf("runtime started in %.1f s\n", startupSeconds);

    if (cfg.outputScaleEnabled && cfg.outputSetSceneScale) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%.6g", 0.7 * outScale);
        api.SetConfigVariable("rtx.sceneScale", buf);
    }
    for (const auto& [k, v] : run.sets) {
        if (api.SetConfigVariable(k.c_str(), v.c_str()) != REMIXAPI_ERROR_CODE_SUCCESS) {
            std::printf("warning: SetConfigVariable %s = %s failed\n", k.c_str(), v.c_str());
        }
    }

    // ---- upload ----
    std::vector<remixapi_TextureHandle> textureHandles;
    const auto tUpload = Clock::now();
    {
        FILE* tf = nullptr;
        if (_wfopen_s(&tf, (run.scene / "textures.bin").wstring().c_str(), L"rb") || !tf) Fail("cannot read textures.bin");
        std::vector<uint8_t> data;
        uint32_t failed = 0;
        for (const TextureRow& t : scene.textures) {
            data.resize(t.size);
            _fseeki64(tf, static_cast<int64_t>(t.offset), SEEK_SET);
            if (std::fread(data.data(), 1, t.size, tf) != t.size) Fail("textures.bin is short");
            remixapi_TextureInfoHostImportEXT import = {};
            import.sType = REMIXAPI_STRUCT_TYPE_TEXTURE_INFO_HOST_IMPORT_EXT;
            import.encoding = t.encoding;
            import.vkFormat = t.vkFormat;
            remixapi_TextureInfo info = {};
            info.sType = REMIXAPI_STRUCT_TYPE_TEXTURE_INFO;
            info.pNext = (t.vkFormat || t.encoding) ? &import : nullptr;
            info.hash = t.hash;
            info.width = t.width;
            info.height = t.height;
            info.depth = 1;
            info.mipLevels = t.mips;
            // With a vkFormat the runtime reads the format from it; format only has to be valid.
            info.format = t.format ? static_cast<remixapi_Format>(t.format) : REMIXAPI_FORMAT_BC1_RGB_UNORM;
            info.data = data.data();
            info.dataSize = t.size;
            remixapi_TextureHandle handle = nullptr;
            if (api.CreateTexture(&info, &handle) != REMIXAPI_ERROR_CODE_SUCCESS) ++failed;
            else textureHandles.push_back(handle);
        }
        std::fclose(tf);
        if (failed) std::printf("warning: %u textures were refused\n", failed);
    }
    // A material: as exported (variant 0), an open window's glass pane (1), or a
    // shut window's glow card at [Lights] WindowPaneGlow (2).
    enum Variant { kNormal = 0, kGlass = 1, kPaneGlow = 2, kSkip = 3 };
    auto createMaterial = [&](const MaterialRow& m, uint64_t hash, int variant, float glowScale) {
        auto path = [&](int t) { return t >= 0 ? HashPath(scene.textures[t].hash) : std::wstring(); };
        const std::wstring albedo = path(m.albedo), normal = path(m.normal), rough = path(m.rough),
                           emissive = path(m.emissive);
        remixapi_MaterialInfoOpaqueEXT opaque = {};
        opaque.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_OPAQUE_EXT;
        opaque.roughnessTexture = m.rough >= 0 ? rough.c_str() : nullptr;
        opaque.albedoConstant = { m.albedoConstant[0], m.albedoConstant[1], m.albedoConstant[2] };
        opaque.opacityConstant = 1.0f;
        opaque.roughnessConstant = m.roughnessConstant;
        opaque.metallicConstant = 0.0f;
        if (m.blend) {
            opaque.useDrawCallAlphaState = 1;
            opaque.alphaTestType = 7;
            opaque.alphaReferenceValue = 0;
        } else {
            opaque.useDrawCallAlphaState = 0;
            opaque.alphaTestType = m.alphaTest ? m.alphaOp : 7;
            opaque.alphaReferenceValue = static_cast<uint8_t>(m.alphaTest ? m.alphaRef : 0);
        }
        // The plugin's glass (remix_renderer_submit.cpp, mesh.isGlass).
        remixapi_MaterialInfoTranslucentEXT glass = {};
        glass.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO_TRANSLUCENT_EXT;
        // Dirty glass ([Lights] WindowGlassDirt) takes its texture as the
        // transmittance texture and emits it as haze at glowScale.
        const bool dirty = variant == kGlass && cfg.lightsWindowGlassDirt && m.albedo >= 0;
        const float* tint = dirty ? WindowLights::kDirtyGlassTransmittance : WindowLights::kGlassTransmittance;
        glass.refractiveIndex = WindowLights::kGlassIor;
        glass.transmittanceTexture = dirty ? albedo.c_str() : nullptr;
        glass.transmittanceColor = { tint[0], tint[1], tint[2] };
        glass.transmittanceMeasurementDistance = 1.0f;
        glass.thinWallThickness_hasvalue = 1;
        glass.thinWallThickness_value = 1.0f;
        glass.useDiffuseLayer = 0;
        float intensity = m.emissiveIntensity * cfg.emissiveIntensity;
        if (m.emissiveKind == 2) intensity *= cfg.effectEmitterIntensity;
        if (m.emissiveKind == 3) intensity = m.emissiveIntensity * cfg.effectsEmissiveIntensity;
        if (variant == kPaneGlow) intensity *= glowScale;
        remixapi_MaterialInfo info = {};
        info.sType = REMIXAPI_STRUCT_TYPE_MATERIAL_INFO;
        info.pNext = variant == kGlass ? static_cast<void*>(&glass) : static_cast<void*>(&opaque);
        info.hash = hash;
        info.albedoTexture = (m.albedo >= 0 && variant != kGlass) ? albedo.c_str() : nullptr;
        info.normalTexture = m.normal >= 0 ? normal.c_str() : nullptr;
        info.emissiveTexture = (m.emissive >= 0 && variant != kGlass) ? emissive.c_str() : nullptr;
        info.emissiveIntensity = (m.emissiveKind && variant != kGlass) ? intensity : 0.0f;
        if (dirty && glowScale > 0.0f) {
            info.emissiveTexture = albedo.c_str();
            info.emissiveIntensity = glowScale * cfg.emissiveIntensity;
        }
        info.emissiveColorConstant = { m.emissiveColor[0], m.emissiveColor[1], m.emissiveColor[2] };
        info.spriteSheetRow = 1;
        info.spriteSheetCol = 1;
        info.filterMode = 1;
        info.wrapModeU = 1;
        info.wrapModeV = 1;
        remixapi_MaterialHandle handle = nullptr;
        Check(api.CreateMaterial(&info, &handle), "CreateMaterial");
        return handle;
    };
    std::vector<remixapi_MaterialHandle> materials(scene.materials.size());
    for (size_t i = 0; i < scene.materials.size(); ++i) {
        materials[i] = createMaterial(scene.materials[i], scene.materials[i].hash, kNormal, 1.0f);
    }
    std::ifstream mf(run.scene / "meshes.bin", std::ios::binary);
    if (!mf) Fail("cannot read meshes.bin");
    auto createMesh = [&](const MeshRow& m, remixapi_MaterialHandle material, uint64_t hash) {
        std::vector<remixapi_HardcodedVertex> vertices(m.vertexCount);
        std::vector<uint32_t> indices(m.indexCount);
        mf.seekg(static_cast<std::streamoff>(m.vertexOffset));
        mf.read(reinterpret_cast<char*>(vertices.data()), m.vertexCount * sizeof(remixapi_HardcodedVertex));
        mf.seekg(static_cast<std::streamoff>(m.indexOffset));
        mf.read(reinterpret_cast<char*>(indices.data()), m.indexCount * sizeof(uint32_t));
        if (!mf) Fail("meshes.bin is short");
        remixapi_MeshInfoSurfaceTriangles surface = {};
        surface.vertices_values = vertices.data();
        surface.vertices_count = vertices.size();
        surface.indices_values = indices.data();
        surface.indices_count = indices.size();
        surface.material = material;
        remixapi_MeshInfo info = {};
        info.sType = REMIXAPI_STRUCT_TYPE_MESH_INFO;
        info.hash = hash;
        info.surfaces_values = &surface;
        info.surfaces_count = 1;
        remixapi_MeshHandle handle = nullptr;
        Check(api.CreateMesh(&info, &handle), "CreateMesh");
        return handle;
    };
    std::vector<remixapi_MeshHandle> meshes(scene.meshes.size());
    for (size_t i = 0; i < scene.meshes.size(); ++i) {
        meshes[i] = createMesh(scene.meshes[i], materials[scene.meshes[i].material], scene.meshes[i].hash);
    }
    // [Lights] WindowLights for each instance (lighting_static.cpp): an open
    // window's backing and lit sheet are left out and its glow card is glass; a
    // shut window's glow card glows at WindowPaneGlow.
    std::vector<int> instanceVariant(scene.instances.size(), kNormal);
    std::vector<uint32_t> instanceRegion(scene.instances.size(), 0);
    uint32_t windowShapes[4] = {};
    {
        std::vector<uint32_t> windowOfRef(scene.refs.size(), ExtractedLight::kNone - 1);
        for (size_t i = 0; i < scene.instances.size(); ++i) {
            const InstanceRow& r = scene.instances[i];
            const MeshRow& mesh = scene.meshes[r.mesh];
            const WindowLights::ShapeRole role = WindowLights::RoleOf(mesh.source.c_str(), mesh.shape.c_str(),
                                                                      mesh.effect, mesh.emits);
            if (role == WindowLights::ShapeRole::Keep || r.ref < 0 || r.ref >= static_cast<int>(scene.refs.size())) {
                continue;
            }
            uint32_t& window = windowOfRef[r.ref];
            if (window == ExtractedLight::kNone - 1) window = FindWindow(scene.refs[r.ref]);
            if (window == ExtractedLight::kNone) continue;
            const bool open = cfg.lightsWindowLights != WindowLights::kWindowsOff &&
                              WindowLights::EffectiveMode(WindowLights::Data::kWindows[window],
                                                          cfg.lightsWindowOpenPanes) == WindowLights::Mode::Open;
            int variant = kNormal;
            if (open && (role == WindowLights::ShapeRole::Backing || role == WindowLights::ShapeRole::Sheet ||
                         (role == WindowLights::ShapeRole::Glow && !cfg.lightsWindowGlass))) {
                variant = kSkip;
            } else if (open && role == WindowLights::ShapeRole::Glow) {
                variant = kGlass;
                instanceRegion[i] = WindowLights::Data::kWindows[window].region;
            } else if (!open && (role == WindowLights::ShapeRole::Glow || role == WindowLights::ShapeRole::Sheet) &&
                       cfg.lightsWindowLights != WindowLights::kWindowsOff) {
                variant = kPaneGlow;
                instanceRegion[i] = WindowLights::Data::kWindows[window].region;
            }
            instanceVariant[i] = variant;
            ++windowShapes[variant];
        }
    }
    std::printf("window shapes: %u left out, %u glass, %u dimmed glow\n", windowShapes[kSkip], windowShapes[kGlass],
                windowShapes[kPaneGlow]);
    std::map<std::pair<int, int>, remixapi_MeshHandle> variantMeshes;
    std::vector<remixapi_MaterialHandle> variantMaterials;
    auto meshFor = [&](int mesh, int variant, uint32_t region) {
        if (variant == kNormal) return meshes[mesh];
        // A dimmed glow and the haze of dirty glass depend on the window's region.
        const int key = (variant == kPaneGlow || variant == kGlass) ? variant + 16 * static_cast<int>(region)
                                                                    : variant;
        auto it = variantMeshes.find({ mesh, key });
        if (it != variantMeshes.end()) return it->second;
        namespace D = WindowLights::Data;
        float glowScale = 1.0f;
        if (variant == kPaneGlow) {
            const WindowLights::Region* r =
                (cfg.lightsEmittanceRegions && region < std::size(D::kRegions)) ? &D::kRegions[region] : nullptr;
            glowScale = WindowLights::PaneGlowScale(r, D::kClimate, run.hour, cfg.lightsWindowPaneGlow);
        } else if (variant == kGlass) {
            const WindowLights::Region* r =
                (cfg.lightsEmittanceRegions && region < std::size(D::kRegions)) ? &D::kRegions[region] : nullptr;
            glowScale = WindowLights::GlassHazeScale(r, D::kClimate, run.hour, cfg.lightsWindowGlassHaze);
        }
        const MeshRow& m = scene.meshes[mesh];
        const uint64_t salt = 0x9E3779B97F4A7C15ull * static_cast<uint64_t>(key);
        remixapi_MaterialHandle material = createMaterial(scene.materials[m.material],
                                                          scene.materials[m.material].hash ^ salt, variant, glowScale);
        variantMaterials.push_back(material);
        remixapi_MeshHandle handle = createMesh(m, material, m.hash ^ salt);
        variantMeshes[{ mesh, key }] = handle;
        return handle;
    };
    std::vector<remixapi_LightHandle> lightHandles;
    for (const auto& s : sent) {
        const LightOut& o = *s.first;
        const uint32_t e = s.second.first;
        const LightRecord& rec = s.second.second;
        const uint64_t lhash = e ? FixtureLights::EmitterHash(o.light.hash, e) : o.light.hash;
        remixapi_LightInfo info;
        LightShapeInfo shape;
        remixapi_AssetKeyEXT assetKey;
        FillLightInfo(lhash, rec, outScale, origin, info, shape, assetKey);
        remixapi_LightHandle handle = nullptr;
        Check(api.CreateLight(&info, &handle), "CreateLight");
        lightHandles.push_back(handle);
    }
    const double uploadSeconds = Seconds(tUpload);
    std::printf("uploaded %zu textures, %zu materials, %zu meshes, %zu lights in %.1f s\n", scene.textures.size(),
                scene.materials.size(), scene.meshes.size(), lightHandles.size(), uploadSeconds);

    // The instances' transforms in output units, and the blend state of blended ones.
    std::vector<remixapi_InstanceInfo> instances;
    std::vector<remixapi_InstanceInfoBlendEXT> blends(scene.instances.size());
    instances.reserve(scene.instances.size());
    for (size_t i = 0; i < scene.instances.size(); ++i) {
        const InstanceRow& r = scene.instances[i];
        const int variant = instanceVariant[i];
        if (variant == kSkip) continue;
        const MaterialRow& m = scene.materials[scene.meshes[r.mesh].material];
        instances.emplace_back();
        remixapi_InstanceInfo& inst = instances.back();
        inst = {};
        inst.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO;
        inst.mesh = meshFor(r.mesh, variant, instanceRegion[i]);
        inst.doubleSided = variant == kGlass ? 1 : r.doubleSided;
        for (int row = 0; row < 3; ++row) {
            for (int c = 0; c < 4; ++c) inst.transform.matrix[row][c] = r.transform[row * 4 + c] * outScale;
        }
        if (m.blend && variant != kGlass) {
            remixapi_InstanceInfoBlendEXT& b = blends[i];
            b = {};
            b.sType = REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_BLEND_EXT;
            b.alphaTestEnabled = m.alphaTest;
            b.alphaTestReferenceValue = static_cast<uint8_t>(m.alphaRef);
            b.alphaTestCompareOp = m.alphaTest ? m.alphaOp : 7;
            b.alphaBlendEnabled = 1;
            b.srcColorBlendFactor = m.src;
            b.dstColorBlendFactor = m.dst;
            b.colorBlendOp = 0;
            b.textureColorArg1Source = 1;
            b.textureColorArg2Source = m.vertexColors ? 2u : 0u;
            b.textureColorOperation = 3;
            b.textureAlphaArg1Source = 1;
            b.textureAlphaArg2Source = 0;
            b.textureAlphaOperation = 1;
            b.tFactor = 0xFFFFFFFFu;
            b.srcAlphaBlendFactor = m.src;
            b.dstAlphaBlendFactor = m.dst;
            b.alphaBlendOp = 0;
            b.writeMask = 0xF;
            inst.pNext = &b;
        }
    }

    // ---- frames ----
    const fs::path shots = run.logs / "screenshots";
    ShaderLog shaderLog(run.logs / "remix-dxvk.log");
    std::string report = "{\n \"startupSeconds\": " + std::to_string(startupSeconds) +
                         ",\n \"uploadSeconds\": " + std::to_string(uploadSeconds);
    uint64_t presents = 0;
    auto frame = [&](const Camera& c, bool cut) {
        PumpMessages();
        remixapi_CameraInfoFrameEventsEXT events = {};
        events.sType = REMIXAPI_STRUCT_TYPE_CAMERA_INFO_FRAME_EVENTS_EXT;
        events.flags = REMIXAPI_CAMERA_FRAME_EVENT_CAMERA_CUT;
        remixapi_CameraInfoParameterizedEXT params = {};
        params.sType = REMIXAPI_STRUCT_TYPE_CAMERA_INFO_PARAMETERIZED_EXT;
        params.pNext = cut ? &events : nullptr;
        params.position = { c.pos[0] * outScale, c.pos[1] * outScale, c.pos[2] * outScale };
        params.forward = { c.forward[0], c.forward[1], c.forward[2] };
        params.up = { c.up[0], c.up[1], c.up[2] };
        params.right = { c.right[0], c.right[1], c.right[2] };
        params.fovYInDegrees = c.fovY;
        params.aspect = static_cast<float>(run.width) / static_cast<float>(run.height);
        params.nearPlane = c.nearPlane * outScale;
        params.farPlane = c.farPlane * outScale;
        remixapi_CameraInfo info = {};
        info.sType = REMIXAPI_STRUCT_TYPE_CAMERA_INFO;
        info.pNext = &params;
        info.type = REMIXAPI_CAMERA_TYPE_WORLD;
        Check(api.SetupCamera(&info), "SetupCamera");
        for (const remixapi_InstanceInfo& inst : instances) api.DrawInstance(&inst);
        for (remixapi_LightHandle h : lightHandles) api.DrawLightInstance(h);
        remixapi_PresentInfo present = {};
        present.sType = REMIXAPI_STRUCT_TYPE_PRESENT_INFO;
        Check(api.Present(&present), "Present");
        ++presents;
    };
    // Requests a PNG of the current camera and keeps presenting it until the
    // runtime has written the file. Returns the file in the screenshots folder,
    // or an empty path on a timeout.
    auto screenshot = [&](const Camera& c, const std::string& name, uint32_t* waited) {
        const fs::path png = shots / (name + ".png");
        std::error_code ec;
        fs::remove(png, ec);
        Check(api.SetConfigVariable("rtx.diagnostics.screenshotRequest", name.c_str()), "screenshot request");
        uintmax_t lastSize = 0;
        uint32_t stable = 0;
        *waited = 0;
        while (*waited < run.screenshotTimeoutFrames) {
            frame(c, false);
            ++*waited;
            const uintmax_t size = fs::exists(png, ec) ? fs::file_size(png, ec) : 0;
            stable = (size > 0 && size == lastSize) ? stable + 1 : 0;
            lastSize = size;
            if (stable >= 3) return png;
        }
        std::printf("warning: no screenshot for %s after %u frames\n", name.c_str(), *waited);
        return fs::path();
    };

    // Warm-up: every camera in turn until the runtime has compiled no pipeline
    // for a while, so no image is taken before its shaders exist.
    {
        const auto tWarm = Clock::now();
        uint32_t frames = 0;
        size_t v = 0;
        while (!run.cameras.empty()) {
            const Camera& c = run.cameras[v];
            for (uint32_t i = 0; i < run.warmupFramesPerCamera; ++i, ++frames) frame(c, i == 0);
            v = (v + 1) % run.cameras.size();
            const bool quiet = shaderLog.Ready(run.shaderQuietSeconds);
            if ((quiet && frames >= run.warmupFramesPerCamera * run.cameras.size()) ||
                Seconds(tWarm) > run.warmupTimeoutSeconds) {
                break;
            }
        }
        std::printf("warm-up: %u frames, %.1f s, %u pipelines compiled%s\n", frames, Seconds(tWarm),
                    shaderLog.Compiles(),
                    Seconds(tWarm) > run.warmupTimeoutSeconds ? " (timed out while shaders were compiling)" : "");
        char buf[160];
        std::snprintf(buf, sizeof(buf), ",\n \"warmupSeconds\": %.3f,\n \"warmupFrames\": %u,\n \"warmupPipelines\": %u",
                      Seconds(tWarm), frames, shaderLog.Compiles());
        report += buf;
    }

    // Exposure from the scene: the locked exposure that puts the median pixel
    // of all views at run.calibrateTarget (sRGB 0..255).
    if (run.calibrate && !run.cameras.empty()) {
        const auto tCal = Clock::now();
        float ev = run.calibrateStart;
        double median = 0.0;
        uint32_t steps = 0;
        for (; steps < run.calibrateSteps; ++steps) {
            char evText[32];
            std::snprintf(evText, sizeof(evText), "%g", ev);
            Check(api.SetConfigVariable("rtx.tonemap.exposureBias", evText), "exposureBias");
            std::vector<uint8_t> luma;
            for (const Camera& c : run.cameras) {
                for (uint32_t i = 0; i < run.calibrateFrames; ++i) frame(c, i == 0);
                uint32_t waited = 0;
                const fs::path png = screenshot(c, "cv_calibrate_" + c.name, &waited);
                if (png.empty() || !AppendLuma(png, &luma)) continue;
                std::error_code ec;
                fs::remove(png, ec);
            }
            if (luma.empty()) break;
            std::nth_element(luma.begin(), luma.begin() + luma.size() / 2, luma.end());
            median = luma[luma.size() / 2];
            // The step in stops between the median and the target, in linear light.
            const double have = SrgbToLinear(std::max(median, 1.0) / 255.0);
            const double want = SrgbToLinear(run.calibrateTarget / 255.0);
            const double step = std::clamp(std::log2(want / have), -6.0, 6.0);
            std::printf("exposure %+.2f: median %.0f, step %+.2f\n", ev, median, step);
            if (std::fabs(step) < 0.15) break;
            ev = static_cast<float>(std::clamp(ev + step, -16.0, 24.0));
        }
        char evText[32];
        std::snprintf(evText, sizeof(evText), "%g", ev);
        Check(api.SetConfigVariable("rtx.tonemap.exposureBias", evText), "exposureBias");
        std::printf("exposure calibrated: %+.2f stops (median %.0f, %u steps, %.1f s)\n", ev, median, steps + 1,
                    Seconds(tCal));
        char buf[200];
        std::snprintf(buf, sizeof(buf), ",\n \"calibratedExposure\": %.3f,\n \"calibrationMedian\": %.1f,\n"
                      " \"calibrationSeconds\": %.3f", ev, median, Seconds(tCal));
        report += buf;
    }

    report += ",\n \"views\": [\n";
    for (size_t v = 0; v < run.cameras.size(); ++v) {
        const Camera& c = run.cameras[v];
        const auto tView = Clock::now();
        uint32_t done = 0, extra = 0, restarts = 0;
        std::string shotsJson;
        for (const uint32_t target : c.shots) {
            auto tShot = Clock::now();
            uint32_t compiles = shaderLog.Compiles();
            while (done < target) {
                frame(c, done == 0);
                ++done;
                // A pipeline compiled during the view: count the frames again once it is done.
                if (done == target && shaderLog.Compiles() != compiles && restarts < 3) {
                    ++restarts;
                    std::printf("view %s: pipelines compiled while rendering; starting the view again\n",
                                c.name.c_str());
                    const auto tQuiet = Clock::now();
                    while (!shaderLog.Ready(run.shaderQuietSeconds) && Seconds(tQuiet) < run.warmupTimeoutSeconds) {
                        frame(c, false);
                    }
                    compiles = shaderLog.Compiles();
                    done = 0;
                    tShot = Clock::now();
                }
            }
            const double framesSeconds = Seconds(tShot);
            char name[160];
            std::snprintf(name, sizeof(name), "cv_%s_f%u", c.name.c_str(), target);
            uint32_t waited = 0;
            const auto tWait = Clock::now();
            const fs::path png = screenshot(c, name, &waited);
            extra += waited;
            if (png.empty()) continue;
            const fs::path dest = run.out / (c.shots.size() == 1 ? c.name + ".png"
                                                                  : c.name + "_f" + std::to_string(target) + ".png");
            std::error_code ec;
            fs::copy_file(png, dest, fs::copy_options::overwrite_existing, ec);
            if (ec) std::printf("warning: cannot copy %s: %s\n", png.string().c_str(), ec.message().c_str());
            else fs::remove(png, ec);
            std::printf("view %s: %u frames, %.2f s (%.2f ms per frame), screenshot after %u more frames (%.2f s)\n",
                        c.name.c_str(), target, framesSeconds, 1000.0 * framesSeconds / std::max(1u, target),
                        waited, Seconds(tWait));
            char buf[512];
            std::snprintf(buf, sizeof(buf), "%s{\"frames\": %u, \"file\": %s, \"seconds\": %.3f, \"waitFrames\": %u}",
                          shotsJson.empty() ? "" : ", ", target, JsonString(dest.filename().string()).c_str(),
                          framesSeconds, waited);
            shotsJson += buf;
        }
        char buf[256];
        std::snprintf(buf, sizeof(buf), "  {\"name\": %s, \"seconds\": %.3f, \"presents\": %u, \"restarts\": %u, \"shots\": [",
                      JsonString(c.name).c_str(), Seconds(tView), done + extra, restarts);
        report += std::string(v ? ",\n" : "") + buf + shotsJson + "]}";
    }
    report += "\n ],\n \"pipelinesCompiled\": " + std::to_string(shaderLog.Compiles()) + ",\n \"presents\": " +
              std::to_string(presents) + ",\n \"totalSeconds\": " + std::to_string(Seconds(t0)) + "\n}\n";
    {
        std::ofstream rf(run.out / "host_report.json");
        rf << report;
    }
    for (remixapi_LightHandle h : lightHandles) api.DestroyLight(h);
    for (remixapi_MeshHandle h : meshes) api.DestroyMesh(h);
    for (const auto& kv : variantMeshes) api.DestroyMesh(kv.second);
    for (remixapi_MaterialHandle h : materials) api.DestroyMaterial(h);
    for (remixapi_MaterialHandle h : variantMaterials) api.DestroyMaterial(h);
    for (remixapi_TextureHandle h : textureHandles) api.DestroyTexture(h);
    // The destroys are applied at a present, with nothing drawn: the handles are gone.
    instances.clear();
    lightHandles.clear();
    if (!run.cameras.empty()) frame(run.cameras[0], false);
    api.Shutdown();
    DestroyWindow(hwnd);
    std::printf("done in %.1f s\n", Seconds(t0));
    return 0;
}
