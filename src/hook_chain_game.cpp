#include "hook_chain_game.h"

namespace HookChain {
namespace {

struct TableExpect {
    uint8_t bytes[64] = {};
    bool    skip[64]  = {};
    Expect  expect;
    explicit TableExpect(GameAddr::Id id) {
        expect.len = GameAddr::ExpectedBytes(id, bytes, skip, sizeof(bytes));
        expect.bytes = bytes;
        expect.skip = skip;
    }
};

}  // namespace

bool HookEntry(GameAddr::Id id, void* detour, void** original, const Hook& h) {
    const uintptr_t addr = GameAddr::Addr(id);
    if (!addr) return false;
    const TableExpect e(id);
    return HookEntry(addr, e.expect, detour, original, h);
}

bool Hookable(GameAddr::Id id, const Hook& h) {
    const uintptr_t addr = GameAddr::Addr(id);
    if (!addr) return false;
    const TableExpect e(id);
    return Hookable(addr, e.expect, h);
}

}  // namespace HookChain
