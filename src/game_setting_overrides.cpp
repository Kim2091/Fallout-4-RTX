#include "game_setting_overrides.h"

#include "config.h"
#include "game_addresses.h"
#include "hook_chain_game.h"
#include "loading_menu_watch.h"
#include "raster_suppress.h"
#include "f4se/PluginAPI.h"  // _MESSAGE

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <atomic>
#include <cstring>
#include <mutex>

// Engine layouts (Fallout4.exe 1.11.191, 1.11.240 and 1.10.163 alike; read
// in SettingCollectionList's add, remove and write-all, 0x140222720,
// 0x140222830 and 0x140222920 in 1.11.191):
//   Setting                 +0x00 vtable, +0x08 value (bool = first byte),
//                           +0x10 char* full name ("iFoo:Section"); the
//                           name's first letter gives the type.
//   SettingCollectionList   +0x118 first list node, held inline:
//                           { Setting* item; Node* next; }, next nodes heap-
//                           allocated in the same shape.
// INISettingCollection is Fallout4.ini, INIPrefSettingCollection is
// Fallout4Prefs.ini; both use the same WriteSetting (vtable slot 3,
// bool(collection, Setting*)), which writes one Setting's in-memory value
// to the file.
//
// Where the overrides are read (1.11.191):
//   bDoDepthOfField:Imagespace     the DoF predicates 0x14224EBE0 / 0x14224FED0, every frame
//   bDoRadialBlur:Imagespace       the radial-blur predicate 0x14222FED0, every frame
//                                  (Fallout4.ini collection)
//   bUseWaterDisplacements:Water   the water update 0x1407ED8B0 (ripple simulation and its
//                                  render-target pass), every frame
//   bPrecipitationOcclusion:Display the precipitation update 0x1406BC2A0: on a change it
//                                  toggles the occlusion state (0x1406B71B0) itself
//   iMaxFocusShadows(Dialogue)     copied once at renderer init (0x1421E8720) to
//                                  FocusShadowMax / FocusShadowMaxDialogue; the focus-shadow
//                                  add (0x1421F2D60) refuses an actor once the per-frame count
//                                  reaches the copy, so 0 stops the selection. The array
//                                  behind it keeps the size it was created with.

namespace GameSettingOverrides {
namespace {

constexpr const char* kTag = "FO4RemixPlugin: [GameSideOverrides]";

enum class Kind : uint8_t { Setting, Global };

struct Slot {
    uint8_t* addr    = nullptr;
    uint8_t  width   = 0;   // bytes: 1 (bool) or 4
    uint32_t saved   = 0;   // the game's value, written back on restore
    uint32_t written = 0;   // the override
};

struct Override {
    const char*          key;          // [GameSideOverrides] key
    bool PluginConfig::* on;
    Kind                 kind;
    // Setting: the Setting's full name. Global: per slot, the Setting the
    // renderer copied (checked against the copy before it is written).
    const char*          setting[2];
    GameAddr::Id         global[2];
    uint32_t             value;        // written while live
    int                  resolved;     // 0 = not yet, 1 = ok, -1 = unavailable
    uint32_t             slots;
    Slot                 slot[2];
    bool                 live;
    bool                 driftLogged;
};

constexpr GameAddr::Id kNoGlobal = GameAddr::kCount;

Override g_overrides[] = {
    { "NoFocusShadows", &PluginConfig::gsoNoFocusShadows, Kind::Global,
      { "iMaxFocusShadows:Display", "iMaxFocusShadowsDialogue:Display" },
      { GameAddr::FocusShadowMax, GameAddr::FocusShadowMaxDialogue }, 0, 0, 0, {}, false, false },
    { "NoWaterDisplacements", &PluginConfig::gsoNoWaterDisplacements, Kind::Setting,
      { "bUseWaterDisplacements:Water", nullptr }, { kNoGlobal, kNoGlobal }, 0, 0, 0, {}, false, false },
    { "NoDepthOfField", &PluginConfig::gsoNoDepthOfField, Kind::Setting,
      { "bDoDepthOfField:Imagespace", nullptr }, { kNoGlobal, kNoGlobal }, 0, 0, 0, {}, false, false },
    { "NoRadialBlur", &PluginConfig::gsoNoRadialBlur, Kind::Setting,
      { "bDoRadialBlur:Imagespace", nullptr }, { kNoGlobal, kNoGlobal }, 0, 0, 0, {}, false, false },
    { "NoPrecipitationOcclusion", &PluginConfig::gsoNoPrecipitationOcclusion, Kind::Setting,
      { "bPrecipitationOcclusion:Display", nullptr }, { kNoGlobal, kNoGlobal }, 0, 0, 0, {}, false, false },
};

std::mutex            g_mutex;   // g_overrides' runtime fields
uintptr_t             g_base = 0;
bool                  g_writeHooked = false;
std::atomic<uint64_t> g_guardedWrites{0};
uint32_t              g_transitionLogs = 0;

using WriteSettingFn = uint64_t (__fastcall*)(uint64_t collection, uint64_t setting);
WriteSettingFn g_writeOriginal = nullptr;

// ---- Guarded memory access (plain functions: SEH only) ----

bool ReadValue(const uint8_t* p, uint8_t width, uint32_t* out) {
    __try {
        *out = width == 1 ? *p : *reinterpret_cast<const uint32_t*>(p);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool WriteValue(uint8_t* p, uint8_t width, uint32_t v) {
    __try {
        if (width == 1) *p = static_cast<uint8_t>(v);
        else *reinterpret_cast<uint32_t*>(p) = v;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

uintptr_t ReadPointer(uintptr_t at) {
    __try {
        return *reinterpret_cast<const uintptr_t*>(at);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

// The object's MSVC RTTI type name equals `expected`.
bool HasRttiName(uintptr_t object, const char* expected) {
    __try {
        const uintptr_t vtbl = *reinterpret_cast<const uintptr_t*>(object);
        const uintptr_t col  = *reinterpret_cast<const uintptr_t*>(vtbl - 8);
        const uint32_t  td   = *reinterpret_cast<const uint32_t*>(col + 0x0C);
        const char*     name = reinterpret_cast<const char*>(g_base + td + 0x10);
        return std::strncmp(name, expected, 64) == 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Walks a SettingCollectionList for `name`. Returns the Setting or null.
uint8_t* FindInCollection(uintptr_t collection, const char* name) {
    __try {
        const uintptr_t* node = reinterpret_cast<const uintptr_t*>(collection + 0x118);
        for (int guard = 0; node && guard < 65536; ++guard) {
            const uintptr_t setting = node[0];
            if (setting) {
                const char* n = *reinterpret_cast<const char* const*>(setting + 0x10);
                if (n && _stricmp(n, name) == 0) return reinterpret_cast<uint8_t*>(setting);
            }
            node = reinterpret_cast<const uintptr_t*>(node[1]);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return nullptr;
}

// Finds a Setting by full name in Fallout4Prefs.ini's collection, then
// Fallout4.ini's. Null when not found or the collections are unavailable.
uint8_t* FindSetting(const char* name) {
    struct Source { GameAddr::Id id; const char* rtti; };
    static const Source kSources[] = {
        { GameAddr::IniPrefSettingCollection, ".?AVINIPrefSettingCollection@@" },
        { GameAddr::IniSettingCollection,     ".?AVINISettingCollection@@" },
    };
    for (const Source& s : kSources) {
        const uintptr_t g = GameAddr::Addr(s.id);
        const uintptr_t collection = g ? ReadPointer(g) : 0;
        if (!collection || !HasRttiName(collection, s.rtti)) continue;
        if (uint8_t* setting = FindInCollection(collection, name)) return setting;
    }
    return nullptr;
}

// Value width from the Setting's type letter; 0 for a type not overridden.
uint8_t WidthOf(const char* name) {
    switch (name[0]) {
    case 'b': return 1;
    case 'i': case 'u': case 'f': return 4;
    default:  return 0;
    }
}

bool SettingsAvailable() {
    return g_writeHooked && GameAddr::FeatureOk(GameAddr::Feature::IniOverrides);
}

// Resolves o's slots once. False (and resolved = -1) when it cannot run on
// this game build.
bool Resolve(Override& o) {
    if (o.resolved) return o.resolved > 0;
    o.resolved = -1;
    o.slots = 0;
    if (o.kind == Kind::Setting) {
        if (!SettingsAvailable()) {
            _MESSAGE("%s %s off: the INI setting collections or their write hook are unavailable "
                     "(see [AddrCheck] IniOverrides)", kTag, o.key);
            return false;
        }
        uint8_t* s = FindSetting(o.setting[0]);
        const uint8_t width = WidthOf(o.setting[0]);
        if (!s || !width) {
            _MESSAGE("%s %s off: setting %s not found", kTag, o.key, o.setting[0]);
            return false;
        }
        o.slot[0].addr  = s + 0x08;
        o.slot[0].width = width;
        o.slots = 1;
    } else {
        if (!GameAddr::FeatureOk(GameAddr::Feature::FocusLimit)) {
            _MESSAGE("%s %s off: the renderer's copies are unavailable (see [AddrCheck] FocusLimit)",
                     kTag, o.key);
            return false;
        }
        for (uint32_t i = 0; i < 2 && o.global[i] != kNoGlobal; ++i) {
            uint8_t* p = reinterpret_cast<uint8_t*>(GameAddr::Addr(o.global[i]));
            uint32_t copy = 0;
            if (!p || !ReadValue(p, 4, &copy) || copy > 256) {
                _MESSAGE("%s %s off: %s holds %u, not a focus-shadow limit", kTag, o.key,
                         GameAddr::Info(o.global[i]).name, copy);
                return false;
            }
            // The copy must still equal the Setting it was taken from, when
            // the Setting can be found.
            if (SettingsAvailable() && o.setting[i]) {
                uint32_t source = 0;
                uint8_t* s = FindSetting(o.setting[i]);
                if (s && ReadValue(s + 0x08, 4, &source) && source != copy) {
                    _MESSAGE("%s %s off: %s holds %u but %s is %u", kTag, o.key,
                             GameAddr::Info(o.global[i]).name, copy, o.setting[i], source);
                    return false;
                }
            }
            o.slot[o.slots].addr  = p;
            o.slot[o.slots].width = 4;
            ++o.slots;
        }
    }
    o.resolved = 1;
    for (uint32_t i = 0; i < o.slots; ++i)
        _MESSAGE("%s %s: %s at %p", kTag, o.key,
                 o.kind == Kind::Setting ? o.setting[0] : GameAddr::Info(o.global[i]).name,
                 static_cast<void*>(o.slot[i].addr));
    return true;
}

bool LogTransition() {
    const uint32_t n = g_transitionLogs++;
    return n < 40 || n % 100 == 0;
}

void Apply(Override& o) {
    if (!Resolve(o)) return;
    for (uint32_t i = 0; i < o.slots; ++i) {
        Slot& s = o.slot[i];
        if (!ReadValue(s.addr, s.width, &s.saved)) return;
    }
    for (uint32_t i = 0; i < o.slots; ++i) {
        Slot& s = o.slot[i];
        s.written = o.value;
        WriteValue(s.addr, s.width, s.written);
    }
    o.live = true;
    if (LogTransition())
        _MESSAGE("%s applied %s (%u -> %u%s)", kTag, o.key, o.slot[0].saved, o.value,
                 o.slots > 1 ? ", and its dialogue copy" : "");
}

void Restore(Override& o) {
    for (uint32_t i = 0; i < o.slots; ++i) {
        Slot& s = o.slot[i];
        uint32_t cur = 0;
        if (!ReadValue(s.addr, s.width, &cur)) continue;
        if (cur == s.written) {
            WriteValue(s.addr, s.width, s.saved);
        } else {
            _MESSAGE("%s %s: value changed to %u since it was applied; leaving it", kTag, o.key, cur);
        }
    }
    o.live = false;
    if (LogTransition()) _MESSAGE("%s restored %s (%u)", kTag, o.key, o.slot[0].saved);
}

// While applied: a value someone else wrote becomes the saved value, and the
// override is written again.
void CheckDrift(Override& o) {
    for (uint32_t i = 0; i < o.slots; ++i) {
        Slot& s = o.slot[i];
        uint32_t cur = 0;
        if (!ReadValue(s.addr, s.width, &cur) || cur == s.written) continue;
        if (!o.driftLogged) {
            o.driftLogged = true;
            _MESSAGE("%s %s: the game or another mod wrote %u over the override; it is restored "
                     "later and the override written again (logged once)", kTag, o.key, cur);
        }
        s.saved = cur;
        WriteValue(s.addr, s.width, s.written);
    }
}

// A menu that shows or saves settings is open (or the sink that tells is
// missing), so Setting overrides must not be in memory.
bool SettingsMenuBlocks() {
    return !LoadingMenuWatch::Installed() || LoadingMenuWatch::PauseMenuOpen() ||
           LoadingMenuWatch::MainMenuOpen();
}

bool Wanted(const Override& o, bool suppression, bool menuBlocks) {
    if (!(g_config.*(o.on)) || !suppression || o.resolved < 0) return false;
    return o.kind == Kind::Global || !menuBlocks;
}

uint64_t __fastcall WriteSettingDetour(uint64_t collection, uint64_t setting) {
    std::unique_lock<std::mutex> lock(g_mutex);
    Slot* hit = nullptr;
    for (Override& o : g_overrides) {
        if (!o.live || o.kind != Kind::Setting) continue;
        if (reinterpret_cast<uint64_t>(o.slot[0].addr) == setting + 0x08) hit = &o.slot[0];
    }
    if (!hit) {
        lock.unlock();
        return g_writeOriginal(collection, setting);
    }
    WriteValue(hit->addr, hit->width, hit->saved);
    const uint64_t r = g_writeOriginal(collection, setting);
    WriteValue(hit->addr, hit->width, hit->written);
    g_guardedWrites.fetch_add(1, std::memory_order_relaxed);
    return r;
}

}  // namespace

void Install() {
    static bool s_done = false;
    if (s_done) return;
    s_done = true;
    g_base = reinterpret_cast<uintptr_t>(GetModuleHandleA("Fallout4.exe"));

    const GameAddr::Id id = GameAddr::SettingCollection_WriteSetting;
    if (!GameAddr::Addr(id)) {
        _MESSAGE("%s SKIP SettingCollection::WriteSetting (RVA 0x%08X): failed the address check; "
                 "setting overrides stay off", kTag, GameAddr::Rva(id));
    } else {
        void* original = nullptr;
        if (HookChain::HookEntry(id, reinterpret_cast<void*>(&WriteSettingDetour), &original,
                                 { "GameSideOverrides", "SettingCollection::WriteSetting",
                                   "[GameSideOverrides] setting overrides" })) {
            g_writeOriginal = reinterpret_cast<WriteSettingFn>(original);
            g_writeHooked = true;
            _MESSAGE("%s hooked SettingCollection::WriteSetting (RVA 0x%08X)", kTag, GameAddr::Rva(id));
        } else {
            _MESSAGE("%s hook FAILED for SettingCollection::WriteSetting (RVA 0x%08X); setting "
                     "overrides stay off", kTag, GameAddr::Rva(id));
        }
    }
    _MESSAGE("%s NoFocusShadows=%d NoWaterDisplacements=%d NoDepthOfField=%d NoRadialBlur=%d "
             "NoPrecipitationOcclusion=%d (applied only while scene suppression is live; setting "
             "overrides also not while the pause or main menu is open)",
             kTag, g_config.gsoNoFocusShadows, g_config.gsoNoWaterDisplacements,
             g_config.gsoNoDepthOfField, g_config.gsoNoRadialBlur,
             g_config.gsoNoPrecipitationOcclusion);
}

void OnPresent() {
    const bool suppression = RasterSuppress::SceneSuppressionActive();
    const bool menuBlocks  = SettingsMenuBlocks();
    std::lock_guard<std::mutex> lock(g_mutex);
    for (Override& o : g_overrides) {
        const bool want = Wanted(o, suppression, menuBlocks);
        if (want && !o.live) Apply(o);
        else if (want) CheckDrift(o);
        else if (o.live) Restore(o);
    }
}

void OnSettingsMenu(bool open) {
    if (!open) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    for (Override& o : g_overrides)
        if (o.live && o.kind == Kind::Setting) Restore(o);
}

bool ReadSettingFloat(const char* name, float* out) {
    if (!name || name[0] != 'f' || !GameAddr::FeatureOk(GameAddr::Feature::IniOverrides)) return false;
    if (!g_base) g_base = reinterpret_cast<uintptr_t>(GetModuleHandleA("Fallout4.exe"));
    uint8_t* s = FindSetting(name);
    uint32_t bits = 0;
    if (!s || !ReadValue(s + 0x08, 4, &bits)) return false;
    std::memcpy(out, &bits, sizeof(float));
    return true;
}

Status GetStatus() {
    Status s = {};
    std::lock_guard<std::mutex> lock(g_mutex);
    for (const Override& o : g_overrides) {
        s.enabled += (g_config.*(o.on)) ? 1u : 0u;
        s.live += o.live ? 1u : 0u;
    }
    s.guardedWrites = g_guardedWrites.exchange(0, std::memory_order_relaxed);
    return s;
}

}  // namespace GameSettingOverrides
