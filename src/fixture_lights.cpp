#include "fixture_lights_game.h"

#include "asset_keys.h"
#include "config.h"
#include "game_addresses.h"
#include "game_files.h"
#include "layout/bs_fixed_string.h"
#include "layout/bs_geometry.h"
#include "layout/ni_av_object.h"
#include "layout/ni_node.h"
#include "layout/tes_form.h"
#include "layout/tes_object_refr.h"
#include "semantic_capture.h"  // GetLeafClassName
#include "f4se/PluginAPI.h"    // _MESSAGE

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <iterator>
#include <string>
#include <thread>
#include <unordered_map>

namespace FixtureLights {
namespace {

#include "fixture_lights_data.inc"

namespace Av = Layout::NiAVObject;

constexpr uint8_t  kFormTypeRefr = 0x40;
constexpr uint32_t kRefGone = 0x820;  // deleted, disabled
constexpr int      kMaxObjects = 1024;
constexpr int      kMaxChildren = 512;
constexpr uint32_t kMaxChecks = 8;
// A light whose model is not posed yet at its first poll is looked up again.
constexpr uint8_t  kLookupTries = 3;
// A live light this far from its reference is attached to something that moves.
constexpr float    kLiveSlack = 8.0f;

// ---- guarded reads ----

template <typename T>
bool Peek(uintptr_t at, T* out) {
    __try {
        memcpy(out, reinterpret_cast<const void*>(at), sizeof(T));
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool ReadName(uintptr_t object, char* out, size_t cap) {
    namespace Fs = Layout::BSFixedString;
    out[0] = '\0';
    __try {
        uintptr_t entry = *reinterpret_cast<const uintptr_t*>(object + Av::kName);
        for (int hop = 0; hop < 4 && entry >= 0x10000; ++hop) {
            const uint32_t state = *reinterpret_cast<const uint32_t*>(entry + Fs::kEntryState);
            if (!(state & Fs::kStateExternal)) break;
            entry = *reinterpret_cast<const uintptr_t*>(entry + Fs::kEntryExternal);
        }
        if (entry < 0x10000) return false;
        const uint32_t state = *reinterpret_cast<const uint32_t*>(entry + Fs::kEntryState);
        if (state & (Fs::kStateExternal | Fs::kStateWide)) return false;
        const char* text = reinterpret_cast<const char*>(entry + Fs::kEntryChars);
        size_t i = 0;
        for (; i + 1 < cap && text[i]; ++i) out[i] = text[i];
        out[i] = '\0';
        return i > 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out[0] = '\0';
        return false;
    }
}

struct Pose {
    float row[3][4];
    float pos[3];
    float scale;
};

bool ReadPose(uintptr_t object, Pose* out) {
    return Peek(object + Av::kWorldRotate, &out->row) &&
           Peek(object + Av::kWorldTranslate, &out->pos) &&
           Peek(object + Av::kWorldScale, &out->scale) &&
           std::isfinite(out->pos[0]) && std::isfinite(out->pos[1]) && std::isfinite(out->pos[2]);
}

// The node `levels` up from the light's parent, posed.
bool ReadFixtureNode(uintptr_t light, uint8_t levels, uintptr_t* node, Pose* pose, Frame* frame) {
    uintptr_t at = 0;
    if (!Peek(light + Av::kParent, &at) || !at) return false;
    for (uint8_t i = 0; i < levels; ++i) {
        if (!Peek(at + Av::kParent, &at) || !at) return false;
    }
    *node = at;
    return ReadPose(at, pose) && FrameFromWorld(pose->row[0], pose->row[2], pose->scale, frame);
}

// ---- attached lights ----

// True when every check shape of the row is below `top`, in place. error is
// how far off their bounds are.
bool ShapesFit(const Attached& row, uintptr_t top, const Pose& topPose, const Frame& frame, float* error) {
    *error = 0.0f;
    const CheckShape* const want = kCheckShapes + row.firstShape;
    const uint32_t count = (std::min)(row.shapeCount, kMaxChecks);
    if (!count) return false;
    uint32_t found = 0;
    const uint32_t all = (1u << count) - 1u;

    uintptr_t stack[kMaxObjects];
    int depth = 0, visited = 0;
    stack[depth++] = top;
    while (depth && visited++ < kMaxObjects) {
        const uintptr_t object = stack[--depth];
        char cls[64] = "";
        SemanticCapture::GetLeafClassName(reinterpret_cast<void*>(object), cls, sizeof(cls));
        if (std::strstr(cls, "TriShape")) {
            uint32_t triangles = 0;
            uint16_t vertices = 0;
            if (!Peek(object + Layout::BSTriShape::kNumTriangles, &triangles) ||
                !Peek(object + Layout::BSTriShape::kNumVertices, &vertices)) {
                continue;
            }
            for (uint32_t i = 0; i < count; ++i) {
                if ((found & (1u << i)) || triangles != want[i].triangles || vertices != want[i].vertices) {
                    continue;
                }
                char name[128];
                if (!ReadName(object, name, sizeof(name)) || _stricmp(name, want[i].name) != 0) continue;
                Pose pose;
                float bound[4];
                if (!Peek(object + Layout::BSGeometry::kModelBound, &bound) || !ReadPose(object, &pose)) {
                    continue;
                }
                float world[3], local[3];
                for (int k = 0; k < 3; ++k) {
                    world[k] = pose.pos[k] + pose.scale * (bound[0] * pose.row[0][k] +
                                                           bound[1] * pose.row[1][k] +
                                                           bound[2] * pose.row[2][k]);
                }
                ToLocal(frame, topPose.pos, world, local);
                const float radius = bound[3] * pose.scale / frame.scale;
                if (!ShapeFits(want[i], triangles, vertices, local, radius)) continue;
                *error += Distance(local, want[i].center) + std::fabs(radius - want[i].radius);
                found |= 1u << i;
                if (found == all) return true;
                break;
            }
        } else if (std::strstr(cls, "Node") || std::strstr(cls, "Tree")) {
            uintptr_t children = 0;
            uint16_t childCount = 0;
            if (!Peek(object + Layout::NiNode::kChildData, &children) || !children ||
                !Peek(object + Layout::NiNode::kChildCount, &childCount) || childCount > kMaxChildren) {
                continue;
            }
            for (uint16_t i = 0; i < childCount && depth < kMaxObjects; ++i) {
                uintptr_t child = 0;
                if (Peek(children + (uintptr_t)i * sizeof(uintptr_t), &child) && child) stack[depth++] = child;
            }
        }
    }
    return false;
}

const Attached* FindAttached(uintptr_t light, uintptr_t parent, bool spot, const float lightPos[3],
                             float* gain) {
    char name[128];
    if (!ReadName(parent, name, sizeof(name))) return nullptr;
    const Attached* const end = std::end(kAttached);
    const Attached* row = std::lower_bound(
        std::begin(kAttached), end, static_cast<const char*>(name),
        [](const Attached& a, const char* key) { return _stricmp(a.anchor, key) < 0; });

    // The vanilla light wins, by the most shapes and then the closest mesh, as
    // an addon's model is part of each model that holds it. A light that a file puts
    // elsewhere on the vanilla mesh needs one fixture to fit, with no second.
    const Attached* exact = nullptr;
    const Attached* moved = nullptr;
    float exactError = 0.0f, movedGain = 1.0f;
    bool movedTwice = false, nearMiss = false;
    for (; row != end && _stricmp(row->anchor, name) == 0; ++row) {
        if (row->spot != spot) continue;
        uintptr_t top = 0;
        Pose pose;
        Frame frame;
        if (!ReadFixtureNode(light, row->levels, &top, &pose, &frame)) continue;
        float local[3], rowGain = 1.0f, error = 0.0f;
        ToLocal(frame, pose.pos, lightPos, local);
        const bool inPlace = Within(local, row->light, kLightSlack);
        if (!inPlace && (exact || !MovedGain(*row, local, &rowGain))) continue;
        nearMiss |= inPlace;
        if (!ShapesFit(*row, top, pose, frame, &error)) continue;
        if (inPlace) {
            error += Distance(local, row->light);
            if (!exact || row->shapeCount > exact->shapeCount ||
                (row->shapeCount == exact->shapeCount && error < exactError)) {
                exact = row;
                exactError = error;
            }
        } else if (!moved) {
            moved = row;
            movedGain = rowGain;
        } else {
            movedTwice |= moved->firstEmitter != row->firstEmitter;
        }
    }
    if (exact) {
        *gain = 1.0f;
        return exact;
    }
    if (moved && !movedTwice) {
        *gain = movedGain;
        return moved;
    }
    if (nearMiss && g_config.logLights) {
        static int s_logged = 0;
        if (s_logged < 64) {
            ++s_logged;
            _MESSAGE("FO4RemixPlugin: [Lights] fixture \"%s\" at (%.0f,%.0f,%.0f) does not have the vanilla "
                     "shapes; the light stays where the game has it",
                     name, lightPos[0], lightPos[1], lightPos[2]);
        }
    }
    return nullptr;
}

struct Lookup {
    uintptr_t       light;
    uintptr_t       parent;
    bool            spot;
    uint8_t         tries;
    float           gain;
    const Attached* row;
};
std::unordered_map<uint64_t, Lookup> g_lookups, g_lookupsLast;

// ---- placed lights ----

bool ParseForm(const std::string& name, Form* out) {
    const size_t bar = name.find('|');
    if (bar == std::string::npos) return false;
    for (uint16_t i = 0; i < std::size(kPlugins); ++i) {
        if (name.compare(0, bar, kPlugins[i]) == 0) {
            out->plugin = i;
            out->local = static_cast<uint32_t>(std::strtoul(name.c_str() + bar + 1, nullptr, 16));
            return true;
        }
    }
    return false;
}

bool ReadForm(uintptr_t form, Form* out) {
    std::string name;
    return AssetKeys::FormName(form, name) && ParseForm(name, out);
}

// The fixture model files, hashed once on a worker.
enum FileState : uint8_t { kFileUnread = 0, kFileVanilla, kFileOther };
std::atomic<uint8_t> g_files[std::size(kFixtureModels)];
bool g_filesStarted = false;  // game thread

void ReadModelFiles() {
    std::vector<uint8_t> bytes;
    for (size_t i = 0; i < std::size(kFixtureModels); ++i) {
        const FixtureModel& m = kFixtureModels[i];
        bytes.clear();
        std::string from;
        const bool read = GameFiles::ReadFile(m.path, bytes, &from);
        const bool vanilla = read && HashBytes(bytes.data(), bytes.size()) == m.hash;
        if (!vanilla) {
            _MESSAGE("FO4RemixPlugin: [Lights] fixture model %s (%s) is not the vanilla file; lights beside it "
                     "stay where the game has them",
                     m.path, read ? from.c_str() : "not found");
        }
        g_files[i].store(vanilla ? kFileVanilla : kFileOther, std::memory_order_release);
    }
}

bool ModelIsVanilla(uint16_t model) {
    if (!g_filesStarted) {
        g_filesStarted = true;
        std::thread(ReadModelFiles).detach();
    }
    return g_files[model].load(std::memory_order_acquire) == kFileVanilla;
}

struct FixtureRef {
    uintptr_t refr = 0;
    uintptr_t base = 0;
    bool      fits = false;
};
std::unordered_map<uint32_t, const Placed*> g_placedByRef;  // by runtime form ID
std::unordered_map<uint32_t, FixtureRef>    g_fixtureRefs;  // by link index

const Placed* FindPlaced(uintptr_t refr, uint32_t refrFormID) {
    const auto [it, first] = g_placedByRef.try_emplace(refrFormID, nullptr);
    if (first) {
        Form form;
        if (ReadForm(refr, &form)) {
            const Placed* row = std::lower_bound(
                std::begin(kPlaced), std::end(kPlaced), form,
                [](const Placed& a, const Form& key) { return a.light < key; });
            if (row != std::end(kPlaced) && row->light == form) it->second = row;
        }
    }
    return it->second;
}

// Whether the form is the link's fixture reference with its vanilla base and model path.
bool IdentifyFixture(const Link& link, uintptr_t fixture, uintptr_t base) {
    uint8_t type = 0;
    if (!Peek(fixture + Layout::TESForm::kFormType, &type) || type != kFormTypeRefr) return false;
    Form form;
    if (!ReadForm(fixture, &form) || !(form == link.fixture)) return false;
    if (!ReadForm(base, &form) || !(form == link.base)) return false;
    std::string path;
    if (!AssetKeys::BaseModelPath(base, path)) return false;
    std::replace(path.begin(), path.end(), '/', '\\');
    return _stricmp(path.c_str(), kFixtureModels[link.model].path) == 0;
}

// The link's part, or false when the fixture is not standing where the table has it.
bool ReadPlacedPart(uint32_t linkIndex, uintptr_t refr, uint32_t refrFormID, Part* out) {
    namespace Ref = Layout::TESObjectREFR;
    const Link& link = kLinks[linkIndex];
    if (!ModelIsVanilla(link.model)) return false;

    using LookupForm = void* (__fastcall*)(uint32_t);
    static const GameAddr::Function<LookupForm> lookupFormByID(GameAddr::LookupFormByID);
    const LookupForm lookup = lookupFormByID;
    if (!lookup) return false;
    // The generator pairs references of one plugin only.
    const uint32_t pluginBits = refrFormID >> 24 == 0xFE ? 0xFFFFF000u : 0xFF000000u;
    const uintptr_t fixture =
        reinterpret_cast<uintptr_t>(lookup((refrFormID & pluginBits) | link.fixture.local));
    if (!fixture) return false;

    uintptr_t base = 0;
    uint32_t flags = 0;
    if (!Peek(fixture + Ref::kBaseForm, &base) || !base ||
        !Peek(fixture + Layout::TESForm::kFormFlags, &flags) || (flags & kRefGone)) {
        return false;
    }
    FixtureRef& known = g_fixtureRefs[linkIndex];
    if (known.refr != fixture || known.base != base) {
        known.refr = fixture;
        known.base = base;
        known.fits = IdentifyFixture(link, fixture, base);
    }
    if (!known.fits) return false;

    float rot[3], pos[3], lightAt[3], local[3];
    uint16_t scale = 0;
    if (!Peek(fixture + Ref::kRotation, &rot) || !Peek(fixture + Ref::kPosition, &pos) ||
        !Peek(fixture + Ref::kScale, &scale) || !Peek(refr + Ref::kPosition, &lightAt) ||
        !FrameFromAngles(rot, scale * 0.01f, &out->frame)) {
        return false;
    }
    // The light and the fixture may move, turn or scale together, not apart.
    ToLocal(out->frame, pos, lightAt, local);
    if (!Within(local, link.light, kPlacedSlack)) return false;

    out->emitters = kEmitters + link.firstEmitter;
    out->count = link.emitterCount;
    out->gain = link.gain;
    out->origin[0] = pos[1];
    out->origin[1] = pos[0];
    out->origin[2] = pos[2];
    return true;
}

}  // namespace

void BeginPoll() {
    g_lookupsLast.swap(g_lookups);
    g_lookups.clear();
}

void ResolveAttached(uintptr_t light, uint64_t id, bool spot, const float lightPos[3], Placement* out) {
    uintptr_t parent = 0;
    if (!light || !Peek(light + Av::kParent, &parent) || !parent) return;

    Lookup found = { light, parent, spot, 0, 1.0f, nullptr };
    const auto last = g_lookupsLast.find(id);
    if (last != g_lookupsLast.end() && last->second.light == light && last->second.parent == parent &&
        last->second.spot == spot) {
        found = last->second;
    }
    if (!found.row && found.tries < kLookupTries) {
        ++found.tries;
        found.row = FindAttached(light, parent, spot, lightPos, &found.gain);
    }
    g_lookups[id] = found;
    if (!found.row) return;

    uintptr_t node = 0;
    Pose pose;
    Frame frame;
    if (!ReadFixtureNode(light, found.row->levels, &node, &pose, &frame)) return;
    Part& part = out->attached;
    part.emitters = kEmitters + found.row->firstEmitter;
    part.count = found.row->emitterCount;
    part.gain = found.gain;
    part.levels = found.row->levels;
    part.origin[0] = pose.pos[1];
    part.origin[1] = pose.pos[0];
    part.origin[2] = pose.pos[2];
    part.frame = frame;
}

void ResolvePlaced(uintptr_t refr, uint32_t refrFormID, bool spot, const float lightPos[3], Placement* out) {
    const Placed* const row = FindPlaced(refr, refrFormID);
    if (!row || row->spot != spot) return;
    float at[3];
    if (!Peek(refr + Layout::TESObjectREFR::kPosition, &at) || !Within(at, lightPos, kLiveSlack)) return;

    // All of the light's fixtures or none: the radiance is shared between them.
    std::vector<Part> parts(row->linkCount);
    for (uint32_t i = 0; i < row->linkCount; ++i) {
        if (!ReadPlacedPart(row->firstLink + i, refr, refrFormID, &parts[i])) return;
    }
    out->placed = std::make_shared<const std::vector<Part>>(std::move(parts));
}

bool Follow(uintptr_t light, Placement* placement, float minMove) {
    Part& part = placement->attached;
    if (!part.count) return false;
    uintptr_t node = 0;
    Pose pose;
    Frame frame;
    if (!ReadFixtureNode(light, part.levels, &node, &pose, &frame)) return false;
    const float origin[3] = { pose.pos[1], pose.pos[0], pose.pos[2] };
    const float moved = Distance(origin, part.origin);
    // A jump this far is a reset transform, as in the light's own follow.
    if (moved > 8192.0f) return false;
    if (!(moved > minMove) && !FrameChanged(frame, part.frame)) return false;
    std::memcpy(part.origin, origin, sizeof(part.origin));
    part.frame = frame;
    return true;
}

bool IsCheckedModelPath(const char* path, size_t length) {
    for (const FixtureModel& m : kFixtureModels) {
        if (std::strncmp(m.path, path, length) == 0 && m.path[length] == '\0') return true;
    }
    return false;
}

}  // namespace FixtureLights
