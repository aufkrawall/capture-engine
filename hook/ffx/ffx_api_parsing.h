#pragma once

#include <cstdint>
#include <cstring>

namespace ce::ffx_api {

using StructType = uint64_t;

struct ApiHeader {
    StructType type;
    ApiHeader* pNext;
};

struct ResourceDescription {
    uint32_t type;
    uint32_t format;
    union {
        uint32_t width;
        uint32_t size;
    };
    union {
        uint32_t height;
        uint32_t stride;
    };
    union {
        uint32_t depth;
        uint32_t alignment;
    };
    uint32_t mipCount;
    uint32_t flags;
    uint32_t usage;
};

struct Resource {
    void* resource;
    ResourceDescription description;
    uint32_t state;
};

enum ResourceState : uint32_t {
    kResourceStateCommon = (1u << 0),
    kResourceStateUnorderedAccess = (1u << 1),
    kResourceStateComputeRead = (1u << 2),
    kResourceStatePixelRead = (1u << 3),
    kResourceStateCopySrc = (1u << 4),
    kResourceStateCopyDest = (1u << 5),
    kResourceStateIndirectArgument = (1u << 6),
    kResourceStatePresent = (1u << 7),
    kResourceStateRenderTarget = (1u << 8),
    kResourceStateDepthAttachment = (1u << 9),
};

struct Rect2D {
    int32_t left;
    int32_t top;
    int32_t width;
    int32_t height;
};

using OpaqueCallback = uint32_t (*)(void*, void*);

struct CallbackDescFrameGenerationPresent;
using PresentCallback = uint32_t (*)(CallbackDescFrameGenerationPresent*, void*);

constexpr uint32_t kEffectMask = 0x00ff0000u;
constexpr uint32_t kEffectIdFrameGeneration = 0x00020000u;
constexpr uint32_t kEffectIdFrameGenerationSwapchain = 0x00030000u;
constexpr uint32_t kEffectIdFrameGenerationSwapchainVulkan = 0x00040000u;
constexpr StructType kCreateContextDescTypeBackendDX12 = 0x00000002ull;
constexpr StructType kCreateContextDescTypeBackendVulkan = 0x00000003ull;
constexpr StructType kCreateContextDescTypeBackendVulkanModern = 0x02000002ull;

enum class BackendApi : uint8_t {
    kUnknown,
    kDX12,
    kVulkan,
};

constexpr StructType MakeEffectSubId(uint32_t effectId, uint64_t subversion) {
    return (effectId & kEffectMask) | (subversion & ~static_cast<uint64_t>(kEffectMask));
}

constexpr StructType kConfigureDescTypeFrameGeneration = MakeEffectSubId(kEffectIdFrameGeneration, 0x02u);
constexpr StructType kCallbackDescTypeFrameGenerationPresent = MakeEffectSubId(kEffectIdFrameGeneration, 0x05u);
constexpr StructType kCallbackDescTypeFrameGenerationPresentPremulAlpha =
    MakeEffectSubId(kEffectIdFrameGeneration, 0x0du);

// FrameGenerationSwapChain DX12 creation descriptors. These are the three SDK entry points which expose
// the exact game/presentation queue supplied to AMD. That queue is the only queue authorized to touch the
// proxy swapchain backbuffers; a CE-created queue is valid for offscreen UI textures but not swapchain images.
constexpr StructType kCreateContextDescTypeFrameGenerationSwapChainWrapDX12 =
    MakeEffectSubId(kEffectIdFrameGenerationSwapchain, 0x01u);
constexpr StructType kCreateContextDescTypeFrameGenerationSwapChainNewDX12 =
    MakeEffectSubId(kEffectIdFrameGenerationSwapchain, 0x05u);
constexpr StructType kCreateContextDescTypeFrameGenerationSwapChainForHwndDX12 =
    MakeEffectSubId(kEffectIdFrameGenerationSwapchain, 0x06u);

struct CreateContextDescFrameGenerationSwapChainWrapDX12 {
    ApiHeader header;
    void** swapChain;
    void* gameQueue;
};

struct CreateContextDescFrameGenerationSwapChainNewDX12 {
    ApiHeader header;
    void** swapChain;
    void* desc;
    void* dxgiFactory;
    void* gameQueue;
};

struct CreateContextDescFrameGenerationSwapChainForHwndDX12 {
    ApiHeader header;
    void** swapChain;
    void* hwnd;
    void* desc;
    void* fullscreenDesc;
    void* dxgiFactory;
    void* gameQueue;
};

struct ParsedFrameGenerationSwapChainCreateState {
    bool recognized = false;
    void** swapChainOutput = nullptr;
    void* gameQueue = nullptr;
};

struct CallbackDescFrameGenerationPresent {
    ApiHeader header;
    void* device;
    void* commandList;
    Resource currentBackBuffer;
    Resource currentUI;
    Resource outputSwapChainBuffer;
    bool isGeneratedFrame;
    uint64_t frameID;
};

struct CallbackDescFrameGenerationPresentPremulAlpha {
    ApiHeader header;
    bool usePremulAlpha;
};

struct ConfigureDescFrameGeneration {
    ApiHeader header;
    void* swapChain;
    PresentCallback presentCallback;
    void* presentCallbackUserContext;
    OpaqueCallback frameGenerationCallback;
    void* frameGenerationCallbackUserContext;
    bool frameGenerationEnabled;
    bool allowAsyncWorkloads;
    Resource hudlessColor;
    uint32_t flags;
    bool onlyPresentGenerated;
    Rect2D generationRect;
    uint64_t frameID;
};

// FrameGenerationSwapChain effect (0x00030000), DX12 backend id (0x0), sub-id 0x02.
// FFX_API_MAKE_BACKEND_EFFECT_SUB_ID(DX12=0, FRAMEGENERATIONSWAPCHAIN=0x00030000, 0x02) == 0x00030002.
// AMD's FfxFrameInterpolationSwapchain composites this UI resource onto BOTH real and generated frames
// POST-interpolation, on AMD's own queue. Games like GTA Enhanced register their HUD here every frame,
// which is exactly why their HUD has no FG ghosting and never wedges AMD's presenter. CE rides this same
// path: it draws the inject overlay onto the registered UI texture (on the GAME queue, not AMD's runtime
// present queue), so the overlay reaches FG frames with zero AMD-pacing perturbation and no ghosting.
constexpr StructType kConfigureDescTypeFrameGenerationSwapChainRegisterUiResourceDX12 = 0x00030002ull;

// Matches ffxConfigureDescFrameGenerationSwapChainRegisterUiResourceDX12 (ABI: header + FfxApiResource + flags).
struct ConfigureDescFrameGenerationSwapChainRegisterUiResource {
    ApiHeader header;
    Resource uiResource;
    uint32_t flags;
};

// Matches FfxApiUiCompositionFlags (ffx_framegeneration.h).
enum UiCompositionFlags : uint32_t {
    kUiCompositionUsePremulAlpha = (1u << 0),
    kUiCompositionEnableInternalDoubleBuffering = (1u << 1),
};

struct ParsedFrameGenerationConfigureState {
    bool recognized = false;
    bool enabled = false;
    uint64_t frameId = 0;
};

inline uint32_t GetEffectId(StructType type) {
    return static_cast<uint32_t>(type) & kEffectMask;
}

inline bool IsFrameGenerationEffectType(StructType type) {
    const uint32_t effectId = GetEffectId(type);
    return effectId == kEffectIdFrameGeneration || effectId == kEffectIdFrameGenerationSwapchain ||
           effectId == kEffectIdFrameGenerationSwapchainVulkan;
}

inline BackendApi ParseCreateContextBackend(const ApiHeader* desc) {
    if (!desc) {
        return BackendApi::kUnknown;
    }

    const uint32_t effectId = GetEffectId(desc->type);
    if (effectId == kEffectIdFrameGenerationSwapchain) {
        return BackendApi::kDX12;
    }
    if (effectId == kEffectIdFrameGenerationSwapchainVulkan) {
        return BackendApi::kVulkan;
    }

    // Generic effects (including FrameGeneration itself) identify their graphics backend through pNext.
    // Bound traversal so a malformed/cyclic extension chain cannot hang the process inside the hook.
    const ApiHeader* extension = desc->pNext;
    for (uint32_t inspected = 0; extension && inspected < 32; ++inspected, extension = extension->pNext) {
        if (extension->type == kCreateContextDescTypeBackendDX12) {
            return BackendApi::kDX12;
        }
        if (extension->type == kCreateContextDescTypeBackendVulkan ||
            extension->type == kCreateContextDescTypeBackendVulkanModern) {
            return BackendApi::kVulkan;
        }
    }
    return BackendApi::kUnknown;
}

inline bool ShouldUseDX12FrameGenerationInterop(BackendApi backend) {
    // Unknown preserves the established DX12/legacy behavior. Only positively identified Vulkan contexts bypass
    // COM swapchain probing and the DX12 callback/queue bridge.
    return backend != BackendApi::kVulkan;
}

inline ParsedFrameGenerationConfigureState ParseFrameGenerationConfigureState(const ApiHeader* desc) {
    if (!desc || desc->type != kConfigureDescTypeFrameGeneration) {
        return {};
    }

    const auto* frameGenerationDesc = reinterpret_cast<const ConfigureDescFrameGeneration*>(desc);
    return {
        true,
        frameGenerationDesc->frameGenerationEnabled,
        frameGenerationDesc->frameID,
    };
}

inline ParsedFrameGenerationSwapChainCreateState ParseFrameGenerationSwapChainCreateState(const ApiHeader* desc) {
    if (!desc) {
        return {};
    }

    switch (desc->type) {
        case kCreateContextDescTypeFrameGenerationSwapChainWrapDX12: {
            const auto* create = reinterpret_cast<const CreateContextDescFrameGenerationSwapChainWrapDX12*>(desc);
            return {true, create->swapChain, create->gameQueue};
        }
        case kCreateContextDescTypeFrameGenerationSwapChainNewDX12: {
            const auto* create = reinterpret_cast<const CreateContextDescFrameGenerationSwapChainNewDX12*>(desc);
            return {true, create->swapChain, create->gameQueue};
        }
        case kCreateContextDescTypeFrameGenerationSwapChainForHwndDX12: {
            const auto* create = reinterpret_cast<const CreateContextDescFrameGenerationSwapChainForHwndDX12*>(desc);
            return {true, create->swapChain, create->gameQueue};
        }
        default:
            return {};
    }
}

inline bool ResolvePresentCallbackUsePremulAlpha(const CallbackDescFrameGenerationPresent* desc) {
    if (!desc) {
        return false;
    }

    for (const ApiHeader* extra = desc->header.pNext; extra; extra = extra->pNext) {
        if (extra->type == kCallbackDescTypeFrameGenerationPresentPremulAlpha) {
            return reinterpret_cast<const CallbackDescFrameGenerationPresentPremulAlpha*>(extra)->usePremulAlpha;
        }
    }

    return false;
}

inline char ToLowerAscii(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

inline const char* PathFileName(const char* path) {
    if (!path) {
        return "";
    }

    const char* fileName = path;
    for (const char* cursor = path; *cursor; ++cursor) {
        if (*cursor == '\\' || *cursor == '/') {
            fileName = cursor + 1;
        }
    }
    return fileName;
}

inline bool ContainsAsciiInsensitive(const char* value, const char* needle) {
    if (!value || !needle || !*needle) {
        return false;
    }

    const size_t needleLen = std::strlen(needle);
    for (const char* cursor = value; *cursor; ++cursor) {
        size_t matched = 0;
        while (matched < needleLen && cursor[matched] &&
               ToLowerAscii(cursor[matched]) == ToLowerAscii(needle[matched])) {
            ++matched;
        }
        if (matched == needleLen) {
            return true;
        }
    }
    return false;
}

inline bool IsOfficialAMDFFXRuntimeModuleName(const char* moduleNameOrPath) {
    const char* fileName = PathFileName(moduleNameOrPath);
    if (!fileName || !*fileName) {
        return false;
    }

    return ContainsAsciiInsensitive(fileName, "amd_fidelityfx_framegeneration") ||
           ContainsAsciiInsensitive(fileName, "amd_fidelityfx_dx12") ||
           ContainsAsciiInsensitive(fileName, "amd_fidelityfx_vk") ||
           ContainsAsciiInsensitive(fileName, "amd_fidelityfx_fg") ||
           ContainsAsciiInsensitive(fileName, "amdxcffx");
}

inline bool ShouldInlineHookFFXExportsForModule(const char* moduleNameOrPath) {
    if (!moduleNameOrPath || !*moduleNameOrPath) {
        return false;
    }
    return !IsOfficialAMDFFXRuntimeModuleName(moduleNameOrPath);
}

inline bool ShouldPatchFFXImportsForModule(const char* moduleNameOrPath) {
    if (!moduleNameOrPath || !*moduleNameOrPath) {
        return false;
    }
    // Import-table routing changes caller thunks, not the official AMD runtime
    // code page. Keep this enabled so games that statically import ffxConfigure
    // can still expose the safe present-callback bridge without triggering the
    // fail-fast family caused by inline/VEH export patching.
    return true;
}

// amd_fidelityfx_vk.dll / amd_fidelityfx_framegeneration_vk.dll. Only a positively identified Vulkan runtime
// changes the backend; everything else keeps the established DX12/legacy handling.
inline bool IsVulkanFFXRuntimeModuleName(const char* moduleNameOrPath) {
    const char* fileName = PathFileName(moduleNameOrPath);
    return fileName && *fileName && ContainsAsciiInsensitive(fileName, "_vk.");
}

inline bool IsDX12FFXRuntimeModuleName(const char* moduleNameOrPath) {
    const char* fileName = PathFileName(moduleNameOrPath);
    return fileName && *fileName && ContainsAsciiInsensitive(fileName, "_dx12.");
}

// When both DX12 and Vulkan FFX DLLs are loaded in the same process (for example when a tool
// preloads both amd_fidelityfx_framegeneration_dx12.dll and amd_fidelityfx_framegeneration_vk.dll),
// prevent the mismatched backend from overwriting CE's single global FFX original pointers and
// thrashing periodic rescans.
inline bool ShouldSkipFFXModuleForActiveGraphicsApi(const char* moduleNameOrPath, bool vulkanActive,
                                                    bool alreadyHookedNonVulkan) {
    if (vulkanActive && IsDX12FFXRuntimeModuleName(moduleNameOrPath)) {
        return true;
    }
    if (!vulkanActive && alreadyHookedNonVulkan && IsVulkanFFXRuntimeModuleName(moduleNameOrPath)) {
        return true;
    }
    return false;
}

inline bool ShouldArmProtectedOfficialFFXConfigureBreakpoint(const char* moduleNameOrPath) {
    const char* fileName = PathFileName(moduleNameOrPath);
    if (!fileName || !*fileName || IsVulkanFFXRuntimeModuleName(fileName)) {
        return false;
    }

    // Some integrations cache ffxConfigure inside SDK dispatch tables or call
    // it intra-module, bypassing both GetProcAddress and caller IAT routing.
    // Use the guarded re-arming int3 fallback only for the DX12 official FSR FG
    // configure export. Standard inline JMP hooks remain disabled above.
    return ContainsAsciiInsensitive(fileName, "amd_fidelityfx_framegeneration") ||
           ContainsAsciiInsensitive(fileName, "amd_fidelityfx_dx12") ||
           ContainsAsciiInsensitive(fileName, "amd_fidelityfx_fg");
}

struct UnobservedContextAdoption {
    bool adopt = false;
    uint32_t effectId = 0;
    bool vulkan = false;
};

// A client that resolves the FFX exports through a path CE cannot route (GTA V Enhanced resolves them without its
// import table, then calls ffxCreateContext before any cached slot can be rerouted) creates contexts CE never saw.
// Their destroy used to be classified "non-FG", so the all-FG-contexts-destroyed teardown never ran. The configure
// packet type carries the effect the context belongs to, so the first successful configure on an unknown context
// is enough to track it. Swapchain effects name their backend; the generic frame-generation effect takes it from
// the runtime module that served the call.
inline UnobservedContextAdoption ClassifyUnobservedContextFromConfigure(StructType configureType,
                                                                       bool vulkanRuntimeModule) {
    const uint32_t effectId = GetEffectId(configureType);
    if (effectId == kEffectIdFrameGenerationSwapchainVulkan) {
        return {true, effectId, true};
    }
    if (effectId == kEffectIdFrameGenerationSwapchain) {
        return {true, effectId, false};
    }
    if (effectId == kEffectIdFrameGeneration) {
        return {true, effectId, vulkanRuntimeModule};
    }
    return {};
}

// Co-resident DLSS-G/FFX enabler stacks (for example OptiScaler's `FG Input=DLSSG via Streamline` with
// `FG Output=DLSSG (FFX + Enabler)` in 2x/4x modes) keep Streamline's `sl.dlss_g.dll` as the sole DXGI
// swapchain presenter while calling `amd_fidelityfx_framegeneration_dx12.dll` inside `sl.dlss_g.dll`'s worker
// thread purely as an offscreen compute interpolator: only an effect context (0x20000) is created, never an
// FFX swapchain context (0x30000), and `ffxConfigure` passes `swapChain == nullptr` and `presentCallback == nullptr`.
// Treating that compute-only configure as native FSR FG steals ownership from active Streamline DLSS-G, suspends
// PostSL, and forces `syncInit=false`, leaving the overlay invisible until DLSS-G turns off.
inline bool ShouldTreatFFXConfigureAsStreamlineHostedAuxiliaryCompute(
    bool recognizedFGConfigure, bool hasConfigSwapChain, bool hasAppPresentCallback, bool hasCallbackBridge,
    bool hasLiveFFXSwapchainContext, bool runtimeOwnedSwapchainActive, bool streamlineFGRunning) {
    return recognizedFGConfigure && !hasConfigSwapChain && !hasAppPresentCallback && !hasCallbackBridge &&
           !hasLiveFFXSwapchainContext && !runtimeOwnedSwapchainActive && streamlineFGRunning;
}

// A configure that repeats "enabled" changes nothing, unless CE lost the FSR FG state although the context stayed
// enabled: then it has to be taken as a new activation. Turning DLSS FG on clears that state on purpose, so while DLSS
// FG is active a repeated configure is a leftover of the departing FSR route. Taking it as an activation turned DLSS FG
// off again. Once DLSS FG is off, the next one restores FSR FG.
inline bool ShouldRestoreFSRFGFromRepeatedEnable(bool fsrFGActive, bool directApiConfirmed, bool dlssFGActive) {
    return !dlssFGActive && (!fsrFGActive || !directApiConfirmed);
}

// When a compute-only FFX effect context hosted under Streamline DLSS-G is later destroyed (either on the next
// Streamline activation or seconds after pausing into the menu), skip native FSR swapchain/runtime teardown so it
// never clears Streamline's presentation monitor or arms post-FSR swapchain recovery flags.
inline bool ShouldBypassNativeFSRTeardownForDestroyedContext(
    bool isFGSwapchainContext, bool isStreamlineAuxiliaryContext, bool wasConfiguredForNativeFSR,
    bool hasLiveFFXSwapchainContext, bool runtimeOwnedSwapchainActive, bool streamlineFGRunning) {
    if (isFGSwapchainContext) {
        return false;
    }
    if (isStreamlineAuxiliaryContext) {
        return true;
    }
    return !wasConfiguredForNativeFSR && !hasLiveFFXSwapchainContext && !runtimeOwnedSwapchainActive &&
           streamlineFGRunning;
}

}  // namespace ce::ffx_api
