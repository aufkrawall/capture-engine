#pragma once

#include <cstddef>
#include <cstdint>

// Ownership rules for the raw IDXGIFactory2::CreateSwapChainForHwnd slot call
// the temp-swapchain installer performs.
//
// `dx12_hook_oCreateSwapChainForHwnd` is the pre-patch value of one specific
// factory vtable slot, saved together with the vtable it was taken from. That
// slot function interprets its first argument as an object of that vtable's
// class, so passing any other object — e.g. a ReShade-style factory proxy
// returned by a hooked CreateDXGIFactory1 — reads garbage C++ fields and
// crashes inside dxgi (sessions 20260813_004853 / 20260813_004923: the proxy's
// +0xE8 is not the CDXGIFactory adapter table). The call is legal exactly when
// the factory object's vtable pointer equals the vtable the saved slot was
// captured from.
namespace ce::dx12_factory_slot {

inline bool ShouldInvokeSavedCreateSwapChainForHwndSlot(const void* savedSlotVtable,
                                                        const void* factoryObject) {
    if (savedSlotVtable == nullptr || factoryObject == nullptr) {
        return false;
    }
    const void* const* objectVtable = static_cast<const void* const*>(factoryObject);
    return *objectVtable == savedSlotVtable;
}

// True when `entry` begins with the two foreign hook shapes CE's bypass
// trampolines understand: a relative E9 jump or the x64 indirect FF 25 entry
// used by Microsoft Detours and common custom hooks.
inline bool HasForeignEntryJump(const void* entry) {
    if (entry == nullptr) {
        return false;
    }
    const uint8_t* bytes = static_cast<const uint8_t*>(entry);
    return bytes[0] == 0xE9 || (bytes[0] == 0xFF && bytes[1] == 0x25);
}

// Who owns the CreateSwapChainForHwnd ENTRY when another overlay patched it first.
//
// CE used to prepend itself over a foreign entry patch and keep the foreign jump as its
// "original". Session 20261001_042335 (Witcher 3, Steam overlay loaded before CE, CE installing
// 0.5 s after process start): CE overwrote Steam's patch while Steam was still installing its
// hooks. Steam abandoned that one hook - its saved original for exactly that relay stub is null
// while its neighbours are set - and the first real swapchain create ran CE -> Steam's handler ->
// 0x0. Overwriting a foreign patch races the foreign hooker's own transaction, so CE leaves the
// entry alone and intercepts below the chain with the deep body hook. The prepend remains only
// the fallback when no below-chain hook could be placed.
inline bool ShouldPrependCreateSwapChainForHwndEntry(bool foreignEntryJumpAtInstall, bool belowChainHookInstalled) {
    return !foreignEntryJumpAtInstall || !belowChainHookInstalled;
}

// A loaded overlay owns the CreateSwapChainForHwnd entry even before it has patched it - the same
// rule as for Present (ShouldLeavePresentEntryToForeignOverlayChain). Steam patches this entry from
// inside its CreateDXGIFactory1 handler and skips any entry that already jumps into another module.
// Session 20261001_044939 (Witcher 3, Steam loaded before CE): CE's factory discovery no longer
// runs Steam's handler, so CE sampled a pristine entry, prepended, and Steam - hooking it a second
// later from the game's own factory creation - found CE's jump, skipped the function, never saw
// the game's swapchain and drew nothing all session. The next launch (20261001_045157) Steam won
// the race and its overlay worked. Sampling decided only who came first.
inline bool IsCreateSwapChainForHwndEntryForeignOwned(bool foreignEntryJumpVisible, size_t loadedOverlayModuleCount) {
    return foreignEntryJumpVisible || loadedOverlayModuleCount >= 1;
}

// Entry span the below-chain body hook must clear. A visible patch measures itself (0 = let the
// deep hook read it); an owner that has not patched yet gets the widest form CE recognizes, since
// a body hook deeper than the eventual foreign patch is always safe and one inside it never is.
// The same rule serves the CreateSwapChain body hook. x86 forms are narrower: FF 25 abs32 or
// push imm32; ret (6).
#ifdef _WIN64
inline constexpr int kWidestForeignEntryPatchSize = 14;
#else
inline constexpr int kWidestForeignEntryPatchSize = 6;
#endif
inline int CreateSwapChainForHwndBelowChainPatchSpan(bool foreignEntryJumpVisible, size_t loadedOverlayModuleCount) {
    return (!foreignEntryJumpVisible && loadedOverlayModuleCount >= 1) ? kWidestForeignEntryPatchSize : 0;
}

// With no CE entry patch, a create CE forwarded from its factory vtable detour reaches CE again
// only at the below-chain hook. That call must get the entry detour's full handling (post-FSR
// Streamline handoff, descriptor overrides, side-effect ownership), exactly as it did when CE
// owned the entry. When CE left the factory slot to the overlay there is no vtable detour, so
// every top-level create reaching the below-chain hook gets that handling. A nested access-denied
// retry stays a plain pass-through, and otherwise a call that did not come through CE's vtable
// keeps the below-chain hook's own handling.
inline bool ShouldBelowChainHookRunEntrySemantics(bool forwardedFromVtableDetour, bool accessDeniedRetryInFlight,
                                                  bool entryPrependInstalled, bool factorySlotLeftToOverlay = false) {
    return (forwardedFromVtableDetour || factorySlotLeftToOverlay) && !accessDeniedRetryInFlight &&
           !entryPrependInstalled;
}

// Whether CE may redirect a factory vtable slot (CreateSwapChain [10], CreateSwapChainForHwnd [15]).
//
// Steam does not decide what to hook from the function entry: on every CreateDXGIFactory* call it
// reads the new factory's vtable and hooks the function each slot points to, but logs
// `DXGIFactory2_CreateSwapChain points to another module, skipping hooks` when a slot leads out of
// dxgi. Session 20261001_045954 (Witcher 3, 0.1.6877, two launches): with CE's slot detours already
// in place, all ~25 of Steam's factory hooks were skipped and its overlay never drew; on the
// second launch Steam's first factory hook ran before CE's install and the overlay worked. So with
// an overlay loaded the slot belongs to it, like the entry, and CE intercepts with a body hook.
// Only a slot whose body hook could not be placed falls back to the vtable detour, because CE then
// has no other create view.
inline bool ShouldHookFactoryCreateSwapchainSlot(size_t loadedOverlayModuleCount, bool belowChainHookInstalled) {
    return loadedOverlayModuleCount == 0 || !belowChainHookInstalled;
}

// True when `modulePath` names an image in the system directory (GetSystemDirectory, without a trailing
// separator). Thread-start, CRT and window-dispatch frames sit above an overlay that creates a swapchain on
// its own thread; they are not the requester of that create.
inline bool IsSystemDirectoryModulePath(const char* modulePath, const char* systemDirectory) {
    if (!modulePath || !modulePath[0] || !systemDirectory || !systemDirectory[0]) {
        return false;
    }
    size_t systemLength = 0;
    while (systemDirectory[systemLength]) {
        ++systemLength;
    }
    while (systemLength > 0 &&
           (systemDirectory[systemLength - 1] == '\\' || systemDirectory[systemLength - 1] == '/')) {
        --systemLength;
    }
    if (systemLength == 0) {
        return false;
    }
    for (size_t i = 0; i < systemLength; ++i) {
        if (!modulePath[i]) {
            return false;
        }
        char a = modulePath[i] == '/' ? '\\' : modulePath[i];
        char b = systemDirectory[i] == '/' ? '\\' : systemDirectory[i];
        if (a >= 'A' && a <= 'Z') {
            a = static_cast<char>(a - 'A' + 'a');
        }
        if (b >= 'A' && b <= 'Z') {
            b = static_cast<char>(b - 'A' + 'a');
        }
        if (a != b) {
            return false;
        }
    }
    return modulePath[systemLength] == '\\' || modulePath[systemLength] == '/';
}

// Who originated a create that reached a below-chain hook. Below a foreign chain the immediate
// caller is always the last overlay in it (the same invariant as for Present), so the originator
// is the first stack frame that is neither CE, a third-party overlay, the system dxgi image, nor
// code outside any image (an overlay's relay page). System-directory images are scaffolding (thread start,
// CRT, window dispatch) above an overlay's own thread and never the requester of a swapchain create.
enum class CreateSwapchainStackFrameKind {
    kCaptureEngine,
    kThirdPartyOverlay,
    kSystemDxgi,
    kSystemModule,
    kNoImage,
    kOther
};

// Returns the index of the originating frame, or -1 when every frame is foreign or CE's own.
inline int SelectCreateSwapchainOriginatorFrame(const CreateSwapchainStackFrameKind* kinds, int count) {
    if (!kinds) {
        return -1;
    }
    for (int i = 0; i < count; ++i) {
        if (kinds[i] == CreateSwapchainStackFrameKind::kOther) {
            return i;
        }
    }
    return -1;
}

// Whether a create without an originator is the overlay's own helper swapchain. Every thread starts in ntdll, so only
// a walk that ended in a system module has seen all callers. One that stopped inside the overlay (a relay page without
// unwind data, a frame-pointer chain the overlay's code broke) or ran out of room proves nothing, and the swapchain
// may be the game's: calling it the overlay's would hide CE's overlay for the session.
inline bool IsOverlaysOwnSwapchainCreate(const CreateSwapchainStackFrameKind* kinds, int count, int capacity) {
    if (!kinds || count <= 0 || count >= capacity ||
        kinds[count - 1] != CreateSwapchainStackFrameKind::kSystemModule ||
        SelectCreateSwapchainOriginatorFrame(kinds, count) >= 0) {
        return false;
    }
    for (int i = 0; i < count; ++i) {
        if (kinds[i] == CreateSwapchainStackFrameKind::kThirdPartyOverlay) {
            return true;
        }
    }
    return false;
}

}  // namespace ce::dx12_factory_slot
