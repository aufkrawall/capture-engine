#pragma once

// Who issued a Present, from the frames above CE's hook. Header-only so the unit tests drive it directly.
//
// Below a foreign Present chain (Steam, RTSS) the immediate caller is always the last foreign overlay, so the
// originator is the first frame above CE's own frames, the overlays and the graphics dispatch modules. That
// frame decides which frame-generation runtime, if any, presented: the overlay routing and the FG status read it.

#include <atomic>
#include <cstddef>
#include <cstdint>

#include "hook/overlay/overlay_compat_detail/module_table.h"

namespace ce::present_originator {

enum class FrameKind : uint8_t {
    kNoImage,            // a trampoline or thunk outside every module: keep walking
    kCaptureEngine,      // CE's own detours and wrappers
    kThirdPartyOverlay,  // the chain CE sits below
    kGraphicsDispatch,   // the system's DXGI/D3D dispatch modules between the overlays
    kOther,              // an originator candidate
};

enum class Originator : uint8_t {
    kUnresolved,          // no candidate frame (all frames CE, overlays or dispatch)
    kApplication,         // anything that is not a frame-generation runtime
    kStreamline,          // sl.interposer / sl.common / sl.dlss_g / nvngx_dlssg
    kFFXFrameGeneration,  // AMD FidelityFX frame generation
    kXeFG,                // Intel XeSS frame generation (libxess_fg.dll)
    kPresentInterposer,   // NVIDIA Smooth Motion (NvPresent64/32)
};

inline const char* OriginatorName(Originator originator) {
    switch (originator) {
        case Originator::kApplication:
            return "application";
        case Originator::kStreamline:
            return "streamline";
        case Originator::kFFXFrameGeneration:
            return "ffx";
        case Originator::kXeFG:
            return "xefg";
        case Originator::kPresentInterposer:
            return "interposer";
        case Originator::kUnresolved:
        default:
            return "unresolved";
    }
}

// The DXGI/D3D dispatch modules that can sit between two overlays in a Present chain, and only the system's own
// copies: a same-named module elsewhere is a proxy (OptiScaler's game-folder dxgi.dll, a translation layer), and
// a proxy is code of its own - it is classified as itself, never stepped over by its base name
// (multi-overlay-present-entry-rule). The Agility SDK ships D3D12Core.dll and D3D12SDKLayers.dll beside the game
// under their system names; they are Microsoft's runtime wherever they load from.
// `systemDirectory` is GetSystemDirectory() (SysWOW64 in a 32-bit process), without a trailing separator.
inline bool IsGraphicsDispatchModulePath(const char* modulePath, const char* systemDirectory) {
    if (!modulePath || !modulePath[0]) {
        return false;
    }
    const char* baseName = ce::overlay_compat::ExtractModuleBaseName(modulePath);
    static const char* const kAgilityModules[] = {"d3d12core.dll", "d3d12sdklayers.dll"};
    for (const char* candidate : kAgilityModules) {
        if (ce::overlay_compat::detail::EqualsInsensitive(baseName, candidate)) {
            return true;
        }
    }
    static const char* const kSystemDispatchModules[] = {"dxgi.dll",      "d3d12.dll",    "d3d11.dll",
                                                         "d3d11on12.dll", "d3d9on12.dll", "d3d10.dll",
                                                         "d3d10_1.dll",   "d3d9.dll",     "dcomp.dll",
                                                         "dwmapi.dll"};
    bool dispatchName = false;
    for (const char* candidate : kSystemDispatchModules) {
        if (ce::overlay_compat::detail::EqualsInsensitive(baseName, candidate)) {
            dispatchName = true;
            break;
        }
    }
    if (!dispatchName || !systemDirectory || !systemDirectory[0] || baseName == modulePath) {
        return false;
    }
    // The module's directory, compared without its trailing separator.
    const size_t directoryLength = static_cast<size_t>(baseName - modulePath) - 1;
    size_t systemLength = 0;
    while (systemDirectory[systemLength]) {
        ++systemLength;
    }
    while (systemLength > 0 && (systemDirectory[systemLength - 1] == '\\' || systemDirectory[systemLength - 1] == '/')) {
        --systemLength;
    }
    if (directoryLength != systemLength) {
        return false;
    }
    for (size_t i = 0; i < systemLength; ++i) {
        const char a = modulePath[i] == '/' ? '\\' : modulePath[i];
        const char b = systemDirectory[i] == '/' ? '\\' : systemDirectory[i];
        if (ce::overlay_compat::detail::ToLowerAscii(a) != ce::overlay_compat::detail::ToLowerAscii(b)) {
            return false;
        }
    }
    return true;
}

// One stack frame's module, in the walk's order of precedence. An FG runtime's own module is never an overlay
// (IsThirdPartyOverlayModulePath), so libxess_fg.dll in OptiScaler's folder is a candidate, not skipped.
inline FrameKind ClassifyFrame(const char* modulePath, bool captureEngineModule, const char* systemDirectory) {
    if (!modulePath || !modulePath[0]) {
        return FrameKind::kNoImage;
    }
    if (captureEngineModule) {
        return FrameKind::kCaptureEngine;
    }
    if (ce::overlay_compat::IsThirdPartyOverlayModulePath(modulePath)) {
        return FrameKind::kThirdPartyOverlay;
    }
    if (IsGraphicsDispatchModulePath(modulePath, systemDirectory)) {
        return FrameKind::kGraphicsDispatch;
    }
    return FrameKind::kOther;
}

// The first candidate frame decides; frames above it are its own callers. -1 when there is none.
inline int SelectOriginatorFrame(const FrameKind* kinds, int count) {
    if (!kinds) {
        return -1;
    }
    for (int i = 0; i < count; ++i) {
        if (kinds[i] == FrameKind::kOther) {
            return i;
        }
    }
    return -1;
}

// The system's graphics translation layers: they record another API's work (D3D11, D3D9) as D3D12 command lists, so
// a list one of them creates is work for whoever called that API. Only the system's copies (IsGraphicsDispatchModulePath
// decides the folder). DXGI and the D3D12 runtime are not among them: the lists they create are their own - a swap
// chain's present lists - whoever called into them.
inline bool IsTranslationLayerModulePath(const char* modulePath, const char* systemDirectory) {
    if (!IsGraphicsDispatchModulePath(modulePath, systemDirectory)) {
        return false;
    }
    const char* baseName = ce::overlay_compat::ExtractModuleBaseName(modulePath);
    static const char* const kTranslationLayers[] = {"d3d11on12.dll", "d3d9on12.dll"};
    for (const char* candidate : kTranslationLayers) {
        if (ce::overlay_compat::detail::EqualsInsensitive(baseName, candidate)) {
            return true;
        }
    }
    return false;
}

// The module a system translation layer created a D3D12 command list for, from the creation's frames (innermost
// first; `translationLayer[i]` marks the dispatch frames IsTranslationLayerModulePath accepts). RTSS draws its D3D12
// OSD through D3D11On12: d3d11on12.dll creates and submits the lists under the D3D11 runtime, so the immediate caller
// names no overlay. The requester is the first frame past CE's frames, thunks and a leading run of system dispatch
// frames that contains a translation layer. Without one the creation was the system's own work: DXGI creates a swap
// chain's present lists inside whatever overlay hooked the chain's creation (Steam, RTSS), and submits them inside
// every Present - they never were the overlay's draw (Strange Brigade DX12, 20261202_084223). A creation whose first
// module of its own is the caller went through no translation layer either, and a module further up (an overlay that
// called into the game) is that caller's caller, never the requester. -1 when there is none.
inline int SelectTranslatedRequesterFrame(const FrameKind* kinds, const bool* translationLayer, int count) {
    if (!kinds || !translationLayer) {
        return -1;
    }
    bool throughTranslation = false;
    for (int i = 0; i < count; ++i) {
        switch (kinds[i]) {
            case FrameKind::kNoImage:
            case FrameKind::kCaptureEngine:
                continue;
            case FrameKind::kGraphicsDispatch:
                throughTranslation = throughTranslation || translationLayer[i];
                continue;
            case FrameKind::kThirdPartyOverlay:
            case FrameKind::kOther:
                return throughTranslation ? i : -1;
        }
    }
    return -1;
}

// Whom a D3D12 object a system dispatch module created belongs to.
enum class DispatchedCreationOwner : uint8_t {
    kNone,     // no system dispatch frame before the first module of a caller's own, or no such module at all
    kOverlay,  // a translation layer (D3D11On12, D3D9On12) created it for an identified overlay
    // The system's own object - DXGI's or the D3D12 runtime's, a swap chain's present command lists - created inside an
    // identified overlay's hook (Steam's and RTSS's CreateSwapChain hooks): never that overlay's.
    kSystemInsideOverlay,
    kOther,  // for the game or another module that is not an overlay
};

// SelectTranslatedRequesterFrame's verdict, with the system's own creations inside an overlay's hook told apart for the
// log. `ownerFrame` (optional) receives the deciding frame's index, -1 for kNone.
inline DispatchedCreationOwner ClassifyDispatchedCreation(const FrameKind* kinds, const bool* translationLayer,
                                                          int count, int* ownerFrame) {
    if (ownerFrame) {
        *ownerFrame = -1;
    }
    const int requester = SelectTranslatedRequesterFrame(kinds, translationLayer, count);
    if (requester >= 0) {
        if (ownerFrame) {
            *ownerFrame = requester;
        }
        return kinds[requester] == FrameKind::kThirdPartyOverlay ? DispatchedCreationOwner::kOverlay
                                                                 : DispatchedCreationOwner::kOther;
    }
    if (!kinds || !translationLayer) {
        return DispatchedCreationOwner::kNone;
    }
    bool throughDispatch = false;
    for (int i = 0; i < count; ++i) {
        switch (kinds[i]) {
            case FrameKind::kNoImage:
            case FrameKind::kCaptureEngine:
                continue;
            case FrameKind::kGraphicsDispatch:
                throughDispatch = true;
                continue;
            case FrameKind::kThirdPartyOverlay:
            case FrameKind::kOther:
                if (!throughDispatch) {
                    return DispatchedCreationOwner::kNone;
                }
                if (ownerFrame) {
                    *ownerFrame = i;
                }
                return kinds[i] == FrameKind::kThirdPartyOverlay ? DispatchedCreationOwner::kSystemInsideOverlay
                                                                 : DispatchedCreationOwner::kOther;
        }
    }
    return DispatchedCreationOwner::kNone;
}

// What the originating module is. XeFG first: its module identity is exact (base name) and must win over any
// other classification of the folder it lives in.
inline Originator ClassifyOriginatorModule(const char* modulePath, bool streamlineModule) {
    if (!modulePath || !modulePath[0]) {
        return Originator::kUnresolved;
    }
    if (ce::overlay_compat::IsXeFGFrameGenerationModulePath(modulePath)) {
        return Originator::kXeFG;
    }
    if (streamlineModule || ce::overlay_compat::IsStreamlineFrameGenerationModulePath(modulePath)) {
        return Originator::kStreamline;
    }
    if (ce::overlay_compat::IsFFXFrameGenerationModulePath(modulePath)) {
        return Originator::kFFXFrameGeneration;
    }
    if (ce::overlay_compat::IsPresentInterposerModulePath(modulePath)) {
        return Originator::kPresentInterposer;
    }
    return Originator::kApplication;
}

// Whether a module in this process could make the originator anything but the application. The stack walk behind
// the originator is the most expensive part of the Present preamble (below a foreign chain it ran on every Present:
// `context` 13-22 us, 20261104_131318 to 133441), and it can only ever name a runtime that is mapped, so a process
// without one has nothing to find. Sticky: an unloaded runtime can come back, and walking is always correct.
// Fed from every load the loader reports plus one scan of what was already mapped; until that scan completes nothing
// is known. Atomics only: the loader notification runs under the loader lock.
class RuntimeModuleWatch {
public:
    // A module whose identity could not be read counts as a runtime.
    void NoteModule(const char* modulePath, bool exportsStreamlineApi) {
        if (!modulePath || !modulePath[0] ||
            ClassifyOriginatorModule(modulePath, exportsStreamlineApi) != Originator::kApplication) {
            sawRuntime_.store(true, std::memory_order_release);
        }
    }
    void CompleteSeed() { seeded_.store(true, std::memory_order_release); }
    bool OnlyApplicationCanOriginate() const {
        return seeded_.load(std::memory_order_acquire) && !sawRuntime_.load(std::memory_order_acquire);
    }
    bool SawRuntime() const { return sawRuntime_.load(std::memory_order_acquire); }

private:
    std::atomic<bool> seeded_{false};
    std::atomic<bool> sawRuntime_{false};
};

inline RuntimeModuleWatch& PresentRuntimeModules() {
    static RuntimeModuleWatch watch;
    return watch;
}

// A Present re-entering the detour from inside a CE wrapper was already processed by that wrapper. All the routing
// between here and its pass-through decides between frame-generation runtimes and foreign overlay chains, so a process
// with neither has nothing to decide, and the wrapper route is what such a game runs on: 42 us per Present, mostly for
// answers that cannot be anything else (32-bit dx12_test, 20261104_133008).
inline bool WrapperOwnedPresentNeedsNoRouting(bool wrapperOwnsPresent, bool onlyApplicationCanOriginate,
                                              bool thirdPartyOverlayLoaded) {
    return wrapperOwnsPresent && onlyApplicationCanOriginate && !thirdPartyOverlayLoaded;
}

// When a thread may keep its last walk instead of walking again: nothing but the application can originate, and the
// module set is the one that walk saw. The periodic walk only keeps the module names in [PRESENT ORIGIN] current.
class OriginatorWalkMemo {
public:
    static constexpr uint32_t kPresentsBetweenWalks = 256;

    bool ShouldWalk(bool onlyApplicationCanOriginate, uint64_t moduleSetGeneration, uint64_t overlayIdentityGeneration = 0) {
        if (!onlyApplicationCanOriginate || !walked_ || moduleSetGeneration != moduleSetGeneration_ ||
            overlayIdentityGeneration != overlayIdentityGeneration_ || ++presentsSinceWalk_ >= kPresentsBetweenWalks) {
            return true;
        }
        return false;
    }
    void NoteWalked(uint64_t moduleSetGeneration, uint64_t overlayIdentityGeneration = 0) {
        walked_ = true;
        moduleSetGeneration_ = moduleSetGeneration;
        overlayIdentityGeneration_ = overlayIdentityGeneration;
        presentsSinceWalk_ = 0;
    }

private:
    bool walked_ = false;
    uint64_t moduleSetGeneration_ = 0;
    uint64_t overlayIdentityGeneration_ = 0;
    uint32_t presentsSinceWalk_ = 0;
};

}  // namespace ce::present_originator
