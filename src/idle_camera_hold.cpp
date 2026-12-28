#include "idle_camera_hold.h"

#include "game_addresses.h"
#include "layout/player_camera.h"
#include "remix_api.h"
#include "f4se/PluginAPI.h"  // _MESSAGE

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <cstdint>

namespace IdleCameraHold {
namespace {

constexpr const char* kTag        = "FO4RemixPlugin: [IdleCamera]";
constexpr const char* kRunningKey = "__remix.timing_test.running";

struct View {
    uintptr_t camera  = 0;  // PlayerCamera*
    uintptr_t state   = 0;  // the current TESCameraState*
    uint8_t   allowed = 0;  // kAutoVanityAllowed
    bool      idle    = false;  // the idle camera is the current state
};

bool    g_holding = false;
bool    g_failed  = false;  // logged once per test
View    g_held;             // the camera held, its state when last seen
uint8_t g_saved   = 0;      // the game's value, written back at the end

// The versions the byte was checked on, packed like F4SE's RUNTIME_VERSION_*.
bool VersionSupported() {
    const uint32_t version = GameAddr::GameVersion();
    return version == 0x010A0A30 /* 1.10.163 */ || version == 0x010B0F00 /* 1.11.240 */;
}

// Not running for every failure: an older runtime has no such value, and one
// without GetGameValue leaves the slot null.
bool TestRunning() {
    remixapi_Interface* api = RemixAPI::IsInitialized() ? RemixAPI::GetInterface() : nullptr;
    if (!api || !api->GetGameValue) return false;
    char value[8] = {};
    uint32_t length = 0;
    __try {
        if (api->GetGameValue(kRunningKey, value, sizeof(value), &length) != REMIXAPI_ERROR_CODE_SUCCESS)
            return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return length != 0 && value[0] == '1';
}

bool Read(View* out) {
    static const GameAddr::Global<uintptr_t> s_camera(GameAddr::PlayerCameraSingleton);
    const uintptr_t* slot = s_camera.GetPtr();
    if (!slot) return false;
    __try {
        View v;
        v.camera = *slot;
        if (!v.camera) return false;
        v.state   = *reinterpret_cast<uintptr_t*>(v.camera + Layout::PlayerCamera::kCurrentState);
        v.allowed = *reinterpret_cast<uint8_t*>(v.camera + Layout::PlayerCamera::kAutoVanityAllowed);
        v.idle    = v.state != 0 &&
                    v.state == *reinterpret_cast<uintptr_t*>(v.camera + Layout::PlayerCamera::kAutoVanityState);
        // The game only ever stores 0 or 1 here. Anything else is not this field.
        if (v.allowed > 1) return false;
        *out = v;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool Write(uintptr_t camera, uint8_t value) {
    __try {
        *reinterpret_cast<uint8_t*>(camera + Layout::PlayerCamera::kAutoVanityAllowed) = value;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void Hold() {
    View now;
    if (!VersionSupported() || !Read(&now)) {
        if (!g_failed) {
            g_failed = true;
            _MESSAGE("%s a timing test runs, but the idle camera cannot be held on this game version or its "
                     "camera is not readable; it may start after about two minutes", kTag);
        }
        return;
    }
    if (g_holding && now.camera == g_held.camera && now.allowed == 0) {
        g_held.state = now.state;
        return;
    }
    // The first frame of the test, a new camera object, or the game wrote its
    // value again (it does on a camera state change).
    const bool first = !g_holding;
    if (!Write(now.camera, 0)) return;
    g_saved   = now.allowed;
    g_held    = now;
    g_holding = true;
    if (first) {
        _MESSAGE("%s held while a timing test runs (the game allowed it: %d%s)", kTag, g_saved,
                 now.idle ? "; it is already running and ends with the next input" : "");
    }
}

void Release() {
    g_holding = false;
    View now;
    // A non-zero byte, another camera or another state means that the game has
    // written its own value since, which is then the right one.
    if (!Read(&now) || now.camera != g_held.camera || now.allowed != 0 || now.state != g_held.state) {
        _MESSAGE("%s the timing test ended; the game has already set its own value", kTag);
        return;
    }
    Write(now.camera, g_saved);
    _MESSAGE("%s the timing test ended, allowed again: %d", kTag, g_saved);
}

}  // namespace

void OnPresent() {
    if (TestRunning()) {
        Hold();
        return;
    }
    if (g_holding) Release();
    g_failed = false;
}

}  // namespace IdleCameraHold
