#include "distortion_volumes.h"

#include "config.h"
#include "remix/remix_c.h"
#include "f4se/PluginAPI.h"  // _MESSAGE

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <cmath>
#include <cstring>
#include <mutex>
#include <vector>

namespace {

// BSShaderProperty +0x30 flags (SLSF1 bit 15 Refraction), +0x58 material;
// BSLightingShaderMaterialBase +0x84 fRefractionPower (F4SE NiMaterials.h,
// animated by BSLightingShaderPropertyFloatController 0); NiAVObject +0xB0
// world bound (center, radius).
constexpr uintptr_t kPropFlags        = 0x30;
constexpr uintptr_t kPropMaterial     = 0x58;
constexpr uintptr_t kRefractionPower  = 0x84;
constexpr uintptr_t kWorldBound       = 0xB0;
constexpr uint64_t  kRefractionFlag   = 1ull << 15;

struct RefractionShell {
    const void* geometry;
    float       center[3];  // game world
    float       radius;
    float       power;
    uint64_t    frame;
};

std::mutex          g_mutex;
std::vector<RefractionShell>  g_shells;
bool                g_logged = false;

bool Read(void* prop, void* geometry, RefractionShell& s) {
    __try {
        const uintptr_t p = reinterpret_cast<uintptr_t>(prop);
        if (!(*reinterpret_cast<const uint64_t*>(p + kPropFlags) & kRefractionFlag)) return false;
        const uintptr_t mat = *reinterpret_cast<const uintptr_t*>(p + kPropMaterial);
        if (mat < 0x10000) return false;
        s.power = *reinterpret_cast<const float*>(mat + kRefractionPower);
        const float* b = reinterpret_cast<const float*>(reinterpret_cast<uintptr_t>(geometry) + kWorldBound);
        s.center[0] = b[0];
        s.center[1] = b[1];
        s.center[2] = b[2];
        s.radius = b[3];
        return std::isfinite(s.power) && std::isfinite(s.radius) && s.radius > 0.0f &&
               std::isfinite(s.center[0]) && std::isfinite(s.center[1]) && std::isfinite(s.center[2]);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

}  // namespace

void DistortionVolumes::Note(void* shaderProperty, void* geometry, uint64_t frame) {
    if (!g_config.effectsDistortion || !shaderProperty || !geometry) return;
    RefractionShell s = {};
    if (!Read(shaderProperty, geometry, s)) return;
    s.geometry = geometry;
    s.frame = frame;
    std::lock_guard<std::mutex> lk(g_mutex);
    for (RefractionShell& e : g_shells) {
        if (e.geometry == geometry) {
            e = s;
            return;
        }
    }
    if (g_shells.size() < 256) {
        g_shells.push_back(s);
        static int s_logs = 0;
        if (s_logs < 16) {
            ++s_logs;
            _MESSAGE("FO4RemixPlugin: [Distortion] shell at (%.0f, %.0f, %.0f) radius %.0f power %.2f",
                     s.center[0], s.center[1], s.center[2], s.radius, s.power);
        }
    }
}

void DistortionVolumes::Push(remixapi_Interface* api, const float camPosition[3], float outputScale,
                             uint64_t frame) {
    if (!api || !api->SetDistortionVolumes) return;
    std::vector<remixapi_DistortionVolume> volumes;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        // A shell the engine stopped drawing is gone (its explosion ended).
        for (size_t i = 0; i < g_shells.size();) {
            if (g_shells[i].frame + 2 < frame) {
                g_shells[i] = g_shells.back();
                g_shells.pop_back();
            } else {
                ++i;
            }
        }
        for (const RefractionShell& s : g_shells) {
            if (!(s.power > 0.0f) || volumes.size() >= REMIXAPI_MAX_DISTORTION_VOLUMES) continue;
            remixapi_DistortionVolume v = {};
            // Remix space swaps the game's X and Y (camera.cpp).
            v.position = { (s.center[1] - camPosition[0]) * outputScale,
                           (s.center[0] - camPosition[1]) * outputScale,
                           (s.center[2] - camPosition[2]) * outputScale };
            v.radius = s.radius * outputScale;
            v.strength = s.power * g_config.effectsDistortionStrength;
            volumes.push_back(v);
        }
    }
    static size_t s_lastCount = 0;
    if (volumes.empty() && s_lastCount == 0) return;
    s_lastCount = volumes.size();
    if (!g_logged && !volumes.empty()) {
        g_logged = true;
        _MESSAGE("FO4RemixPlugin: [Distortion] first volumes: %zu (first radius %.0f strength %.2f)",
                 volumes.size(), volumes[0].radius, volumes[0].strength);
    }
    api->SetDistortionVolumes(volumes.empty() ? nullptr : volumes.data(), (uint32_t)volumes.size());
}
