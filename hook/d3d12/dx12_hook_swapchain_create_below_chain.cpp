#include "dx12_hook_internal.h"

#include "dx12_factory_slot_policy.h"
#include "hook/fg/fg_presenter.h"
#include "hook/streamline/streamline_hook_lifecycle.h"

#include <mutex>

// Swapchain creates that reach CE only BELOW a loaded overlay's factory hooks.
//
// With an overlay such as Steam loaded, CE leaves the factory vtable slots and the CreateSwapChainForHwnd
// entry to it (ShouldHookFactoryCreateSwapchainSlot, IsCreateSwapChainForHwndEntryForeignOwned): Steam hooks
// the functions the slots point to and skips any slot that leads out of dxgi (Witcher 3 20261001_045954).
// CE then sees creates at body hooks, after the overlay's handler, where the immediate caller is that
// handler for every swapchain - the game's own included. The originator is recovered from the stack.

namespace {

thread_local int t_belowForeignChainCreateDepth = 0;

void PublishDeepCreateSwapChainTrampoline(void* trampoline, void*) {
    dx12_hook_s_deepCreateSCTrampoline = reinterpret_cast<PFN_CreateSwapChain>(trampoline);
}

HMODULE CaptureEngineModule() {
    static HMODULE s_module = [] {
        HMODULE module = nullptr;
        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(&CaptureEngineModule), &module);
        return module;
    }();
    return s_module;
}

const char* SystemDirectoryPath() {
    static char s_directory[MAX_PATH] = {};
    static std::once_flag s_once;
    std::call_once(s_once, [] {
        const UINT length = GetSystemDirectoryA(s_directory, MAX_PATH);
        if (length == 0 || length >= MAX_PATH) {
            s_directory[0] = '\0';
        }
    });
    return s_directory;
}

ce::dx12_factory_slot::CreateSwapchainStackFrameKind ClassifyCreateSwapchainStackFrame(const void* frame,
                                                                                       char* pathOut,
                                                                                       size_t pathOutCount) {
    using Kind = ce::dx12_factory_slot::CreateSwapchainStackFrameKind;
    HMODULE module = nullptr;
    if (!TryGetModulePathFromCodeAddress(frame, pathOut, pathOutCount, &module) || !module) {
        return Kind::kNoImage;
    }
    if (module == CaptureEngineModule()) {
        return Kind::kCaptureEngine;
    }
    if (DXGIShared::IsAddressInsideSystemDXGI(frame)) {
        return Kind::kSystemDxgi;
    }
    if (ce::overlay_compat::IsThirdPartyOverlayModulePath(pathOut)) {
        return Kind::kThirdPartyOverlay;
    }
    if (ce::dx12_factory_slot::IsSystemDirectoryModulePath(pathOut, SystemDirectoryPath())) {
        return Kind::kSystemModule;
    }
    return Kind::kOther;
}

struct CreateSwapchainStackOriginator {
    bool found = false;
    bool overlaysOwnCreate = false;  // proved, not merely "no originator found"
    const void* address = nullptr;
    char modulePath[MAX_PATH] = {};
    char overlayPath[MAX_PATH] = {};
    USHORT frameCount = 0;
    int originatorFrame = -1;
};

CreateSwapchainStackOriginator ResolveCreateSwapchainStackOriginator() {
    using Kind = ce::dx12_factory_slot::CreateSwapchainStackFrameKind;
    constexpr USHORT kMaxFrames = 32;
    void* frames[kMaxFrames] = {};
    Kind kinds[kMaxFrames] = {};
    CreateSwapchainStackOriginator result;
    result.frameCount = CaptureStackBackTrace(0, kMaxFrames, frames, nullptr);
    for (USHORT i = 0; i < result.frameCount; ++i) {
        char path[MAX_PATH] = {};
        kinds[i] = ClassifyCreateSwapchainStackFrame(frames[i], path, sizeof(path));
        if (kinds[i] == Kind::kThirdPartyOverlay && !result.overlayPath[0]) {
            strncpy_s(result.overlayPath, sizeof(result.overlayPath), path, _TRUNCATE);
        }
    }
    result.overlaysOwnCreate =
        ce::dx12_factory_slot::IsOverlaysOwnSwapchainCreate(kinds, result.frameCount, kMaxFrames);
    const int originator = ce::dx12_factory_slot::SelectCreateSwapchainOriginatorFrame(kinds, result.frameCount);
    if (originator >= 0) {
        result.found = true;
        result.originatorFrame = originator;
        result.address = frames[originator];
        TryGetModulePathFromCodeAddress(result.address, result.modulePath, sizeof(result.modulePath));
    }
    return result;
}

}  // namespace

ScopedBelowForeignChainSwapchainCreate::ScopedBelowForeignChainSwapchainCreate() {
    ++t_belowForeignChainCreateDepth;
}

ScopedBelowForeignChainSwapchainCreate::~ScopedBelowForeignChainSwapchainCreate() {
    --t_belowForeignChainCreateDepth;
}

bool DX12_IsSwapchainCreateBelowForeignChain() {
    return t_belowForeignChainCreateDepth > 0;
}

CreateSwapchainForHwndCallerContext ResolveCreateSwapchainCallerBelowForeignChain() {
    const CreateSwapchainStackOriginator originator = ResolveCreateSwapchainStackOriginator();
    CreateSwapchainForHwndCallerContext context = {};
    if (originator.found) {
        // The overlay frames on the stack are the chain CE sits below; the originator is the requester.
        context.callerAddress = originator.address;
        strncpy_s(context.callerModulePath, sizeof(context.callerModulePath), originator.modulePath, _TRUNCATE);
        context.callerFromFFXFGModule = ce::overlay_compat::IsFFXFrameGenerationModulePath(context.callerModulePath);
    } else if (originator.overlaysOwnCreate) {
        // Every frame belongs to CE, the overlay chain or system scaffolding: the overlay itself created this chain.
        // Keep the creation-identity helper tag so its Presents never drive the game's overlay routing.
        context.callerFromThirdPartyOverlay = true;
        strncpy_s(context.callerModulePath, sizeof(context.callerModulePath), originator.overlayPath, _TRUNCATE);
    }

    static std::atomic<int> s_logCount{0};
    const int logCount = s_logCount.fetch_add(1, std::memory_order_relaxed);
    const bool shouldLog = logCount < 12 || (logCount % 256) == 0;
    if (originator.found && shouldLog) {
        HookLogImportant("DX12: below-chain swapchain create originated in %s (frame %d of %u; overlay in chain=%s)",
                         context.callerModulePath[0] ? context.callerModulePath : "an unresolved frame",
                         originator.originatorFrame, static_cast<unsigned>(originator.frameCount),
                         originator.overlayPath[0] ? originator.overlayPath : "none");
    } else if (originator.overlaysOwnCreate && shouldLog) {
        HookLogImportant(
            "DX12: below-chain swapchain create has no originator outside the overlay chain (overlay=%s, frames=%u) "
            "— treating the created swapchain as the overlay's own",
            originator.overlayPath, static_cast<unsigned>(originator.frameCount));
    } else if (shouldLog) {
        HookLogImportant(
            "DX12: below-chain swapchain create: the stack walk ended before the thread start (overlay=%s, frames=%u) "
            "— originator unknown, treating the created swapchain as the game's",
            originator.overlayPath[0] ? originator.overlayPath : "none", static_cast<unsigned>(originator.frameCount));
    }
    return context;
}

CreateSwapchainQueueCaptureEvidence BuildCreateSwapchainQueueCaptureEvidence(
    const void* callerAddress, bool callerFromThirdPartyOverlay, bool callerFromFFXFGModule,
    bool ffxFrameGenerationInStack, bool callerFromStreamlineFGModule, bool streamlineFrameGenerationInStack,
    const char* callerModulePath, const char* ffxModulePath) {
CreateSwapchainQueueCaptureEvidence evidence = {};
evidence.callerAddress = callerAddress;
evidence.callerFromThirdPartyOverlay = callerFromThirdPartyOverlay;
evidence.authoritativeFFXRuntimeCreator =
    ce::dx12_overlay_policy::ShouldTreatCreateSwapchainCallerAsAuthoritativeFFX(callerFromFFXFGModule,
                                                                                ffxFrameGenerationInStack);
evidence.authoritativeStreamlineRuntimeCreator = callerFromStreamlineFGModule || streamlineFrameGenerationInStack;
evidence.dlssgPluginCreatedChain = evidence.authoritativeStreamlineRuntimeCreator &&
                                 ce::streamline_lifecycle::IsDlssgCreatingSwapchain();
evidence.callerFromStreamlineFGModule = callerFromStreamlineFGModule;
evidence.streamlineFrameGenerationInStack = streamlineFrameGenerationInStack;
if (ce::dx12_overlay_policy::IsGameSwapchainCreatePassedOnByStreamline(
        evidence.authoritativeStreamlineRuntimeCreator, evidence.dlssgPluginCreatedChain,
        ce::fg_presenter::IsDLSSGUnloaded(), evidence.authoritativeFFXRuntimeCreator)) {
    // Horizon Zero Dawn Remastered drops its chain after DLSS FG off, unloads DLSS-G and creates the next one on a new
    // queue. Taken for a Streamline handoff, that chain had no lasting proof of its queue and lost the overlay after
    // its first output (session dlssfgdisappear).
    HookLogImportant("DX12: swapchain create through %s with DLSS-G unloaded is the game's own",
                     callerModulePath && *callerModulePath ? callerModulePath : "Streamline");
    evidence.authoritativeStreamlineRuntimeCreator = false;
    evidence.callerFromStreamlineFGModule = false;
    evidence.streamlineFrameGenerationInStack = false;
}
if (callerModulePath && *callerModulePath) {
    strncpy_s(evidence.callerModulePath, sizeof(evidence.callerModulePath), callerModulePath, _TRUNCATE);
}
const char* authoritativeFFXPath = (ffxModulePath && *ffxModulePath)
                                       ? ffxModulePath
                                       : (callerFromFFXFGModule && callerModulePath ? callerModulePath : nullptr);
if (authoritativeFFXPath && *authoritativeFFXPath) {
    strncpy_s(evidence.ffxModulePath, sizeof(evidence.ffxModulePath), authoritativeFFXPath, _TRUNCATE);
    evidence.officialAMDFFXRuntimeCreator = ce::ffx_api::IsOfficialAMDFFXRuntimeModuleName(authoritativeFFXPath);
}
evidence.xefgModuleOnCreateStack = ce::overlay_compat::IsXeFGFrameGenerationModulePath(evidence.callerModulePath) ||
                                   ce::overlay_compat::HasXeFGFrameGenerationModuleInStack();
evidence.authoritativeXeFGRuntimeCreator =
    evidence.xefgModuleOnCreateStack ||
    ce::fg_presenter::OpenRuntimeCreateScopeFor(nullptr) == ce::fg_presenter::Presenter::kXeFGSwapchain;
if (evidence.authoritativeXeFGRuntimeCreator) {
    // XeFG's own create, whatever called XeFG: OptiScaler reaches it from inside Streamline's factory proxy, so the
    // Streamline frames above it say nothing about who presents this swapchain.
    evidence.authoritativeFFXRuntimeCreator = false;
    evidence.officialAMDFFXRuntimeCreator = false;
    evidence.authoritativeStreamlineRuntimeCreator = false;
    evidence.dlssgPluginCreatedChain = false;
    evidence.callerFromStreamlineFGModule = false;
    evidence.streamlineFrameGenerationInStack = false;
}
return evidence;
}


CreateSwapchainForHwndCallerContext ResolveCreateSwapchainForHwndCallerContext() {
// A create that reached CE below a loaded overlay's factory hooks has no slot-detour context, and its
// immediate caller is that overlay for every swapchain: the originator comes from the stack.
if (!dx12_hook_s_forwardedCreateSwapchainForHwndCallerContext.callerModulePath[0] &&
    DX12_IsSwapchainCreateBelowForeignChain()) {
    return ResolveCreateSwapchainCallerBelowForeignChain();
}

CreateSwapchainForHwndCallerContext context = {};

char immediateCallerModulePath[MAX_PATH] = {};
const void* immediateCallerAddress = CE_RETURN_ADDRESS();
TryGetModulePathFromCodeAddress(immediateCallerAddress, immediateCallerModulePath,
                                sizeof(immediateCallerModulePath));

const char* effectiveCallerModulePath = ce::overlay_compat::GetEffectiveCreateSwapchainCallerModulePath(
    dx12_hook_s_forwardedCreateSwapchainForHwndCallerContext.callerModulePath, immediateCallerModulePath);
if (effectiveCallerModulePath && *effectiveCallerModulePath) {
    strncpy_s(context.callerModulePath, sizeof(context.callerModulePath), effectiveCallerModulePath, _TRUNCATE);
}

context.callerAddress = dx12_hook_s_forwardedCreateSwapchainForHwndCallerContext.callerModulePath[0]
                            ? dx12_hook_s_forwardedCreateSwapchainForHwndCallerContext.callerAddress
                            : immediateCallerAddress;
context.callerFromFFXFGModule = ce::overlay_compat::IsFFXFrameGenerationModulePath(context.callerModulePath);
context.callerFromThirdPartyOverlay = ce::overlay_compat::IsEffectiveCreateSwapchainCallerFromThirdPartyOverlay(
    dx12_hook_s_forwardedCreateSwapchainForHwndCallerContext.callerModulePath, immediateCallerModulePath);
PromoteOverlayForwardedCreateSwapchainCaller("CreateSwapChainForHwnd", context);
return context;
}

bool PromoteOverlayForwardedCreateSwapchainCaller(const char* context, CreateSwapchainForHwndCallerContext& caller) {
    if (!caller.callerFromThirdPartyOverlay) {
        return false;
    }
    const CreateSwapchainStackOriginator originator = ResolveCreateSwapchainStackOriginator();
    if (!originator.found || !originator.modulePath[0]) {
        return false;  // No originator outside CE, the overlay chain and system scaffolding: an overlay helper.
    }

    char overlayPath[MAX_PATH] = {};
    strncpy_s(overlayPath, sizeof(overlayPath),
              caller.callerModulePath[0] ? caller.callerModulePath
                                         : (originator.overlayPath[0] ? originator.overlayPath : "third-party overlay"),
              _TRUNCATE);
    static std::atomic<int> s_logCount{0};
    const int logCount = s_logCount.fetch_add(1, std::memory_order_relaxed);
    if (logCount < 20 || (logCount % 256) == 0) {
        HookLogImportant(
            "%s: third-party overlay caller %s forwarded a create that originated in %s — treating the overlay as "
            "a proxy and the created swapchain as the originator's output",
            context && context[0] ? context : "CreateSwapChain", overlayPath, originator.modulePath);
    }
    caller.callerAddress = originator.address;
    strncpy_s(caller.callerModulePath, sizeof(caller.callerModulePath), originator.modulePath, _TRUNCATE);
    caller.callerFromFFXFGModule = ce::overlay_compat::IsFFXFrameGenerationModulePath(caller.callerModulePath);
    caller.callerFromThirdPartyOverlay = false;
    return true;
}


bool InstallCreateSwapChainBelowChainHook(void* createSwapChainFn, size_t loadedOverlayCount) {
    if (!createSwapChainFn || !DXGIShared::IsAddressInsideSystemDXGI(createSwapChainFn)) {
        HookLogImportant("DX12: CreateSwapChain slot %p is not inside the system dxgi image - no body hook",
                         createSwapChainFn);
        return false;
    }
    const bool foreignEntry = ce::dx12_factory_slot::HasForeignEntryJump(createSwapChainFn);
    // A refusal here hands the factory slot to CE's detour and the overlay skips the create for the
    // whole session, so a transient thread-creation race must not decide it (deep_hook_retry.h).
    void* trampoline = InlineHook::InstallDeepHookPublishedWithRetry(
        "DX12", "CreateSwapChain", createSwapChainFn, reinterpret_cast<void*>(DeepHookCreateSwapChain),
        PublishDeepCreateSwapChainTrampoline, nullptr,
        ce::dx12_factory_slot::CreateSwapChainForHwndBelowChainPatchSpan(foreignEntry, loadedOverlayCount));
    if (!trampoline) {
        HookLogImportant("DX12: CreateSwapChain body hook at %p refused (foreignEntry=%d) - its factory slot stays "
                         "CE's detour, so an overlay that has not hooked CreateSwapChain yet will skip it",
                         createSwapChainFn, foreignEntry ? 1 : 0);
        return false;
    }
    dx12_hook_s_realCreateSCAddr = createSwapChainFn;
    HookLog("DX12: Installed DEEP hook on CreateSwapChain at %p (trampoline=%p foreignEntry=%d)", createSwapChainFn,
            trampoline, foreignEntry ? 1 : 0);
    return true;
}

bool RemoveCreateSwapChainBelowChainHook() {
    if (!dx12_hook_s_realCreateSCAddr) {
        return true;
    }
    if (!InlineHook::RemoveDeepHook(dx12_hook_s_realCreateSCAddr)) {
        HookLogImportant("DX12: Retaining the CreateSwapChain body hook because CE could not prove sole ownership");
        return false;
    }
    dx12_hook_s_realCreateSCAddr = nullptr;
    dx12_hook_s_deepCreateSCTrampoline = nullptr;
    return true;
}

HRESULT STDMETHODCALLTYPE DeepHookCreateSwapChain(IDXGIFactory* pThis, IUnknown* pDevice, DXGI_SWAP_CHAIN_DESC* pDesc,
                                                  IDXGISwapChain** ppSwapChain) {
    const PFN_CreateSwapChain original = dx12_hook_s_deepCreateSCTrampoline;
    if (!original) {
        return E_FAIL;
    }
    if (HookIsShuttingDown() || DXGIShared::ShouldBypassSwapchainCreateForVulkan("DeepHookCreateSwapChain")) {
        return original(pThis, pDevice, pDesc, ppSwapChain);
    }
    if (DX12_IsInternalDXGISwapchainProbe()) {
        HookLog("DeepHookCreateSwapChain: Internal probe - passthrough without DX12 side-effects");
        return original(pThis, pDevice, pDesc, ppSwapChain);
    }
    HookLog("DeepHookCreateSwapChain: CALLED below the foreign chain (factory=%p, device=%p, swapEffect=%d)", pThis,
            pDevice, pDesc ? (int)pDesc->SwapEffect : -1);
    const CreateSwapchainForHwndCallerContext caller = ResolveCreateSwapchainCallerBelowForeignChain();
    return RunCreateSwapChainGlobalSemantics(original, caller, pThis, pDevice, pDesc, ppSwapChain);
}
