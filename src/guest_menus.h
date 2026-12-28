#pragma once

// Menus and displays that other mods draw themselves ([Overlay] OtherMenus). They do not go through the game's menu
// renderer: the mod draws straight onto the finished picture, shortly before it is shown. Remix replaces that picture, so
// such a draw is put into the plugin's picture of the HUD and menus instead (screen_menu_capture.h).
//
// Who draws is read from the return address of the draw call. The game's own draws come from the game's program file. A
// draw from another DLL is a guest's when it blends onto the back buffer. A DLL that
// stands between the game and the draw functions (it has its own hook there) passes on the game's draws too; it shows
// itself by calls while the game draws a movie, where nobody else draws, and counts as the game from then on.
//
// Libraries that the game's program file asks for itself (NVIDIA's ambient occlusion and god rays) are the game too.
//
// What a guest draws or computes elsewhere (a picture it puts together, its own device) runs as it is, and is not skipped
// with the game's own drawing ([Performance] SuppressGameRaster). Only a draw that replaces the finished picture as a
// whole is still left out.
//
// Without such mods every draw comes from the game's file and nothing here acts.

#include <cstddef>
#include <cstdint>

struct ID3D11DeviceContext;
struct ID3D11BlendState;

namespace GuestMenus {

// Address ranges of the modules that have drawn so far.
class Callers {
public:
    enum class Kind : uint8_t { Unknown, Game, Relay, Guest };
    static constexpr size_t kMax = 64;

    struct Entry {
        uintptr_t begin = 0, end = 0;
        Kind kind = Kind::Unknown;
        bool named = false;  // its log line was written
    };

    Entry* Find(uintptr_t address) {
        for (size_t i = 0; i < m_count; ++i) {
            if (address >= m_entries[i].begin && address < m_entries[i].end) return &m_entries[i];
        }
        return nullptr;
    }

    // Null when the table is full: such a module counts as the game.
    Entry* Add(uintptr_t begin, uintptr_t end, Kind kind) {
        if (begin >= end || m_count >= kMax) return nullptr;
        m_entries[m_count] = { begin, end, kind, false };
        return &m_entries[m_count++];
    }

    // A call from `e` while the game draws a movie or a menu's 3D scene.
    static void NoteDuringMovie(Entry& e) {
        if (e.kind == Kind::Guest) e.kind = Kind::Relay;
    }

private:
    Entry m_entries[kMax];
    size_t m_count = 0;
};

// Blend factors, as D3D11 numbers them.
enum Blend : uint32_t {
    kZero = 1,
    kOne = 2,
    kSrcAlpha = 5,
    kInvSrcAlpha = 6,
};

// How a draw must write alpha so that the picture it goes into can be laid over the scene later as
// "picture + (1 - alpha) * scene" with the result it would have had on the scene itself. Many menu libraries do not care
// what ends up in the back buffer's alpha. False when the factors are fine, or not of a kind that can be put right.
inline bool AlphaFor(uint32_t destColor, uint32_t srcAlpha, uint32_t destAlpha, uint32_t& wantSrc, uint32_t& wantDest) {
    if (destColor == kInvSrcAlpha) {
        wantSrc = kOne;
        wantDest = kInvSrcAlpha;
    } else if (destColor == kOne) {  // adds light, hides nothing
        wantSrc = kZero;
        wantDest = kOne;
    } else {
        return false;
    }
    return srcAlpha != wantSrc || destAlpha != wantDest;
}

// Around one draw call, before anything decides about it. `caller` is the return address of the hooked function.
class DrawScope {
public:
    DrawScope(ID3D11DeviceContext* ctx, void* caller) {
        const uintptr_t at = reinterpret_cast<uintptr_t>(caller);
        if (at - s_gameBegin >= s_gameSize) Enter(ctx, at);
    }
    ~DrawScope() {
        if (m_ctx || m_runs) Leave();
    }
    DrawScope(const DrawScope&) = delete;
    DrawScope& operator=(const DrawScope&) = delete;

private:
    void Enter(ID3D11DeviceContext* ctx, uintptr_t caller);
    void Leave();

    static uintptr_t s_gameBegin;
    static size_t s_gameSize;
    friend bool FromGuest(ID3D11DeviceContext* ctx, void* caller);

    ID3D11DeviceContext* m_ctx = nullptr;  // set while the draw goes into the plugin's picture
    bool m_runs = false;
    ID3D11BlendState* m_blend = nullptr;   // the guest's, when another one stands in for it
    float m_factor[4] = {};
    uint32_t m_mask = 0;
};

// Inside a DrawScope whose draw must run whatever the game's own draws do.
bool GuestDrawRuns();

// A call of another mod for itself, not one it passes on for the game.
bool FromGuest(ID3D11DeviceContext* ctx, void* caller);

// Around the call of the next Present in the chain. Overlays (Steam, frame rate displays) draw in there: nothing is suppressed or put elsewhere.
class PresentScope {
public:
    PresentScope();
    ~PresentScope();
    PresentScope(const PresentScope&) = delete;
    PresentScope& operator=(const PresentScope&) = delete;
};
bool InPresent();

}  // namespace GuestMenus
