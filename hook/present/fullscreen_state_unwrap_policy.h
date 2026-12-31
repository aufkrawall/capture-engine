#pragma once

// Where CE hooks DXGI's SetFullscreenState for the native output unwrap
// (DXGIShared::InstallFullscreenStateUnwrapHook).
//
// A game can hold a RAW swapchain (D3D10 compatibility mode in
// wrapper_hooks_devices.cpp, preserved identity below a foreign chain or an FG
// bypass in dxgi_factory_wrap.cpp) together with a CE-wrapped IDXGIOutput from
// CWrapDXGIAdapter::EnumOutputs, and call SetFullscreenState directly on the raw
// chain. No CE wrapper hop exists on that path, and real DXGI calls vtable slots
// beyond the wrapper's implemented interface set - the BioShock 2007 x86
// Alt+Enter crash with the Steam overlay loaded. The unwrap therefore sits at
// the native DXGI body boundary, below any foreign entry patch, exactly like the
// resize reconciliation hook (resize_reconcile_hook_policy.h):
//
//  - the body hook below the entry is the only site CE takes first; a
//    slot-hooking overlay that arrives later patches the untouched entry, and
//    its trampoline resumes in the body and still reaches CE, so the foreign
//    chain order is preserved;
//  - when the body hook is refused and a third-party overlay is loaded, CE takes
//    no site at all rather than fight the overlay for its entry. The unwrap is
//    then unavailable at this boundary; the wrapper/factory/detour hop sites
//    still unwrap, and CE never breaks a foreign chain to gain coverage;
//  - with no third-party overlay loaded, the entry prepend stays the fallback.
//
// The detour never touches the chain pointer: raw chain identity is preserved
// and only pTarget is unwrapped.

#include "resize_reconcile_hook_policy.h"

namespace ce::fullscreen_state_unwrap {

enum class Site {
    kBodyBelowEntry,
    kEntry,
    kNone,
};

inline Site ChooseSiteAfterBodyHookRefused(bool thirdPartyOverlayLoaded) {
    return thirdPartyOverlayLoaded ? Site::kNone : Site::kEntry;
}

inline const char* SiteName(Site site) {
    switch (site) {
        case Site::kBodyBelowEntry:
            return "body-below-entry";
        case Site::kEntry:
            return "entry";
        case Site::kNone:
            return "none";
    }
    return "?";
}

}  // namespace ce::fullscreen_state_unwrap
