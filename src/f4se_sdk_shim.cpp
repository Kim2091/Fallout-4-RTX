// F4SE 0.7.7 SDK functions the plugin links, defined here instead of from the
// SDK's GameAPI.cpp, whose RelocPtr/RelocAddr hardcode 1.11.191 addresses.
// Their game addresses come from the address table (game_addresses.h, kSdk
// entries), so they work on every version GameAddr::Init() resolved.
//
// The SDK's Relocation.cpp, GameAPI.cpp, GameCamera.cpp and GameForms.cpp
// are not built at all (CMakeLists.txt): any SDK code that still reached a
// hardcoded address would need RelocationManager::s_baseAddr and fail to
// link. The plugin's other two SDK addresses, g_playerCamera and
// LookupFormByID, are read through the table at their call sites
// (camera.cpp, weather_bridge.cpp).

#include "game_addresses.h"

#include "f4se/GameAPI.h"

namespace {

// MemoryManager::Allocate / Deallocate (the SDK's Heap member functions):
// this = the main heap, x64 member calls pass it as the first argument.
using HeapAllocateFn = void* (*)(void* heap, size_t size, size_t alignment, bool aligned);
using HeapFreeFn     = void (*)(void* heap, void* buf, bool aligned);

const GameAddr::Global<void>              s_mainHeap(GameAddr::MainHeap);
const GameAddr::Function<HeapAllocateFn>  s_heapAllocate(GameAddr::Heap_Allocate);
const GameAddr::Function<HeapFreeFn>      s_heapFree(GameAddr::Heap_Free);

}  // namespace

// Called by SDK templates (tArray::Insert via BSTEventDispatcher::AddEventSink,
// loading_menu_watch.cpp). Core entries: the plugin does not load without them.
void* Heap_Allocate(size_t size) {
    return s_heapAllocate(s_mainHeap.GetPtr(), size, 0, false);
}

void Heap_Free(void* ptr) {
    s_heapFree(s_mainHeap.GetPtr(), ptr, false);
}
