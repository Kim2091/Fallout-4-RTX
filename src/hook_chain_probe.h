#pragma once

// [Diagnostics] HookChainTest: makes one address-table site look as if
// another mod hooked it, so HookChain's chained, foreign and patched-after
// paths can be seen in game (docs/hook-compat.md). Off by default.
//   1  before the plugin hooks the site: an E9 rel32 detour (chained)
//   2  before: a jmp [rip] detour (chained)
//   3  before: push rax / mov rax / xchg [rsp], rax / ret, a jump HookChain
//      does not recognise (foreign: the site's feature turns off)
//   4  at the 300th Present, after the plugin's hook: an E9 detour in front
//      of it (patched after us)
// HookChainTestSite names the entry (default Godrays_ApplyLighting). The test
// detour counts its calls and continues into the code it replaced; the count
// is logged every 600 frames.
namespace HookChainProbe {

// F4SEPlugin_Load, after GameAddr::Init and before anything is hooked.
void BeforeHooks();

// hkPresent, on the render thread.
void OnPresent();

}  // namespace HookChainProbe
