#pragma once

#include "game_addresses.h"
#include "hook_chain.h"

// HookChain for Fallout4.exe entries of the address table: a site is vanilla
// when it holds the bytes the startup check expects for the running version
// (GameAddr::ExpectedBytes).
namespace HookChain {

// Hooks the table entry `id`. False, with nothing written, when its feature
// failed the address check (Addr() is 0; the caller logs that), when the site
// is foreign or when MinHook fails.
bool HookEntry(GameAddr::Id id, void* detour, void** original, const Hook& h);

// True when HookEntry would hook `id`; see Hookable() in hook_chain.h.
bool Hookable(GameAddr::Id id, const Hook& h);

}  // namespace HookChain
