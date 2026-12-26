#include "dx12_hook_internal.h"
#include "hook/runtime/hook_clock.h"
#include "hook/fg/fg_presenter.h"

#include "common/logging/log_meter.h"
#include "common/platform/ansi_path.h"


DX12Context GetDX12PrerenderContext(bool preferOriginalGameQueue, bool* usesOriginalGameQueue, ID3D12CommandQueue** currentQueueSnapshot) {
std::lock_guard<std::recursive_mutex> lock(g_CommandQueueMutex);
ID3D12CommandQueue* currentQueue = g_CommandQueue.load(std::memory_order_acquire);
const bool useOriginalGameQueue = preferOriginalGameQueue && dx12_hook_g_OriginalGameQueue != nullptr;
ID3D12CommandQueue* selectedQueue = useOriginalGameQueue ? dx12_hook_g_OriginalGameQueue : currentQueue;
if (usesOriginalGameQueue) {
    *usesOriginalGameQueue = useOriginalGameQueue;
}
if (currentQueueSnapshot) {
    *currentQueueSnapshot = currentQueue;
}
if (!selectedQueue) {
    return {};
}

// Streamline can use a second D3D12 device. Derive the fence device from
// the selected queue instead of pairing origGame with a volatile runtime
// device pointer.
ID3D12Device* queueDevice = nullptr;
const HRESULT deviceHr = selectedQueue->GetDevice(IID_PPV_ARGS(&queueDevice));
if (FAILED(deviceHr) || !queueDevice) {
    static std::atomic<int> s_prerenderQueueDeviceLogs{0};
    if (s_prerenderQueueDeviceLogs.fetch_add(1, std::memory_order_relaxed) < 20) {
        HookLog("DX12: Prerender queue GetDevice failed queue=%p hr=0x%08lX", selectedQueue, deviceHr);
    }
    return {};
}
DX12Context context(queueDevice, selectedQueue);
queueDevice->Release();
return context;
}


// Keep native driver limiters in sync with the DX12 device we already discover
// from queue/swapchain hooks. Ownership remains with the existing DX12 globals.


void DX12_PublishNativeLimiterDevice(ID3D12Device* device, ID3D12CommandQueue* queue, const char* source) {
if (!device)
    return;

// This is the earliest point at which CE is guaranteed to hold the game's real
// ID3D12Device: it is resolved from the command queue the game passed to
// CreateSwapChain, and it does not depend on CE having seen the device being
// created.  The D3D12CreateDevice export hook frequently does not: the injector
// waits for d3d12.dll to be present before injecting, so a game that resolved
// D3D12CreateDevice during its own startup has already done so by the time CE
// arrives, and the IAT patch finds no importer to rewrite (Strange Brigade DX12
// session `20260921_173511` logged `patchResult=0` and then never emitted a
// single `DX12 AF:` line, i.e. forced anisotropy and mip bias silently did
// nothing all session).
//
// Hooking the device here still catches every sampler and root signature: those
// live on the shared D3D12Core device vtable and are created during level load,
// long after the swapchain exists.
if (!HookIsShuttingDown() && !DX12_IsInternalDXGISwapchainProbe()) {
    MarkD3D12DeviceCreated(source);
    DX12_HookDeviceVTable(device);
}

g_ReflexLimiter.SetDevice(static_cast<IUnknown*>(device));

bool ctxUpdated = false;
bool ctxApiConflict = false;
if (auto* ctx = ce::GetHookContext()) {
    std::lock_guard<std::mutex> ctxLock(ctx->initMutex);
    if (!ctx->shuttingDown.load(std::memory_order_acquire)) {
        if (ctx->activeAPI == ce::ActiveGraphicsAPI::None) {
            ctx->activeAPI = ce::ActiveGraphicsAPI::DX12;
        }
        if (ctx->activeAPI == ce::ActiveGraphicsAPI::DX12) {
            ctx->graphicsData.dx12.device = device;
            ctx->graphicsData.dx12.commandQueue = queue;
            ctxUpdated = true;
        } else {
            ctxApiConflict = true;
        }
    }
}

static std::atomic<ID3D12Device*> s_lastPublishedDevice{nullptr};
static std::atomic<ID3D12CommandQueue*> s_lastPublishedQueue{nullptr};
static std::atomic<uint64_t> s_nativeLimiterPublishChangeCount{0};
ID3D12Device* previousDevice = s_lastPublishedDevice.exchange(device, std::memory_order_acq_rel);
ID3D12CommandQueue* previousQueue = s_lastPublishedQueue.exchange(queue, std::memory_order_acq_rel);
const bool deviceChanged = previousDevice != device;
const bool queueChanged = previousQueue != queue;
if (deviceChanged || queueChanged) {
    const uint64_t changeCount = s_nativeLimiterPublishChangeCount.fetch_add(1, std::memory_order_relaxed) + 1;
    if (deviceChanged || changeCount <= 32 || (changeCount % 512) == 0) {
        HookLogImportant(
            "DX12: Published native limiter device from %s (device=%p queue=%p ctxUpdated=%d ctxApiConflict=%d "
            "deviceChanged=%d queueChanged=%d changeCount=%llu)",
            source && source[0] ? source : "unknown", device, queue, ctxUpdated ? 1 : 0, ctxApiConflict ? 1 : 0,
            deviceChanged ? 1 : 0, queueChanged ? 1 : 0, static_cast<unsigned long long>(changeCount));
    }
}
}


void RememberOriginalQueueSwapchainIdentity(IDXGISwapChain* swapchain, const char* reason) {
if (!swapchain) {
    return;
}

IDXGISwapChain* previous = dx12_hook_g_LastProvenOriginalQueueSwapchain.load(std::memory_order_acquire);
if (previous != swapchain) {
    previous = dx12_hook_g_LastProvenOriginalQueueSwapchain.exchange(swapchain, std::memory_order_acq_rel);
    HookLogImportant("DX12: Remembered exact original-queue swapchain identity %p (previous=%p reason=%s)",
                     swapchain, previous, reason ? reason : "unspecified");
}

// The newest explicit association wins when one COM identity has served
// both runtime and native routes at different points in its lifetime.
IDXGISwapChain* expectedPostSLSwapchain = dx12_hook_g_LastSuccessfulPostSLSwapchain.load(std::memory_order_acquire);
if (expectedPostSLSwapchain == swapchain &&
    dx12_hook_g_LastSuccessfulPostSLSwapchain.compare_exchange_strong(expectedPostSLSwapchain, nullptr,
                                                            std::memory_order_acq_rel, std::memory_order_acquire)) {
    HookLogImportant("DX12: Original-queue association superseded remembered PostSL ownership for swapchain %p",
                     swapchain);
}
}


ce::presentation_color::KnownPresentation::State NotePresentation(IDXGISwapChain* swapchain, const DXGI_SWAP_CHAIN_DESC& desc) {
const DXGI_FORMAT format = desc.BufferDesc.Format;
DXGI_COLOR_SPACE_TYPE colorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
const bool tracked = DXGIShared::QuerySwapChainColorSpace(swapchain, colorSpace);
const auto contract = DXGIShared::ResolveSwapChainPresentationContract(swapchain, format);
ce::presentation_color::KnownPresentation::State before;
const auto now = dx12_hook_g_KnownPresentation.Observe(HandleToULong(desc.OutputWindow), contract,
                                                       tracked ? static_cast<int>(colorSpace) : -1, &before);
static std::atomic<uint32_t> s_changes{0};
if (now != before && ce::log_meter::ShouldLogCadence(s_changes.fetch_add(1, std::memory_order_relaxed) + 1, 32, 256)) {
    HookLogImportant("DX12: Presentation color state changed format=%d tracked=%d colorSpace=%d encoding=%s known=%d "
                     "hdr=%d (was known=%d hdr=%d) sc=%p window=%p",
                     static_cast<int>(format), tracked ? 1 : 0, now.colorSpace,
                     ce::presentation_color::Describe(contract.encoding), now.known ? 1 : 0, now.hdr ? 1 : 0,
                     before.known ? 1 : 0, before.hdr ? 1 : 0, static_cast<void*>(swapchain),
                     static_cast<void*>(desc.OutputWindow));
}
return now;
}


bool IsReadableSwapchainPointer(const void* ptr) {
if (!ptr) {
    return false;
}

MEMORY_BASIC_INFORMATION mbi = {};
if (VirtualQuery(ptr, &mbi, sizeof(mbi)) == 0) {
    return false;
}
if (mbi.State != MEM_COMMIT) {
    return false;
}
if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) {
    return false;
}

return true;
}


bool IsExecutableCodePointer(const void* ptr) {
if (!ptr) {
    return false;
}

MEMORY_BASIC_INFORMATION mbi = {};
if (VirtualQuery(ptr, &mbi, sizeof(mbi)) == 0) {
    return false;
}
if (mbi.State != MEM_COMMIT) {
    return false;
}
if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) {
    return false;
}

const DWORD executableProtection =
    PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
return (mbi.Protect & executableProtection) != 0;
}


void* ResolveLoadedOrLoadableExport(const char* moduleName, const char* functionName) {
HMODULE module = GetModuleHandleA(moduleName);
if (!module) {
    module = LoadLibraryExA(moduleName, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
}
return module ? reinterpret_cast<void*>(GetProcAddress(module, functionName)) : nullptr;
}


bool IsCrtPurecallFunctionPointer(const void* ptr) {
static void* s_ucrtPurecall = ResolveLoadedOrLoadableExport("ucrtbase.dll", "_purecall");
static void* s_msvcrtPurecall = ResolveLoadedOrLoadableExport("msvcrt.dll", "_purecall");
return ptr && (ptr == s_ucrtPurecall || ptr == s_msvcrtPurecall);
}


bool IsUsableStartupActivationSwapchainPointer(IDXGISwapChain* swapchain) {
if (!IsReadableSwapchainPointer(swapchain) || !IsReadableSwapchainPointer(reinterpret_cast<const void*>(*(void***)swapchain))) {
    return false;
}

void** vtable = *(void***)swapchain;
if (!vtable || !vtable[0] || !vtable[1] || !vtable[2] || !vtable[8]) {
    return false;
}

if (!IsExecutableCodePointer(vtable[0]) || !IsExecutableCodePointer(vtable[1]) ||
    !IsExecutableCodePointer(vtable[2]) || !IsExecutableCodePointer(vtable[8])) {
    return false;
}

if (IsCrtPurecallFunctionPointer(vtable[0]) || IsCrtPurecallFunctionPointer(vtable[1]) ||
    IsCrtPurecallFunctionPointer(vtable[2]) || IsCrtPurecallFunctionPointer(vtable[8])) {
    static std::atomic<int> s_purecallSwapchainRejectLogCount{0};
    const int logCount = s_purecallSwapchainRejectLogCount.fetch_add(1, std::memory_order_relaxed);
    if (logCount < 10 || (logCount % 100) == 0) {
        HookLogImportant(
            "DX12: Rejecting startup activation swapchain %p because its vtable resolves to CRT _purecall "
            "(qi=%p addRef=%p release=%p present=%p log=%d)",
            swapchain, vtable[0], vtable[1], vtable[2], vtable[8], logCount + 1);
    }
    return false;
}

return true;
}


void SetPostSLCallbackInstalled(bool installed, const char* reason) {
if (installed) {
    g_PostSLLifecycle.InstallCallback([&] {
    if (DXGIShared::g_PostSLOverlayRenderCallback.load(std::memory_order_relaxed) != &PostSLOverlayRenderGated) {
        DXGIShared::g_PostSLOverlayRenderCallback.store(&PostSLOverlayRenderGated, std::memory_order_release);
        HookLogImportant("%s — installed gated PostSL callback", reason);
        // The presents between this edge and the first confirmed PostSL draw are the ones a
        // user can see without the overlay; trace them.
        DX12_ArmOverlayHandoffTrace("PostSL callback install (FG on)", 24, nullptr);
        ce::fg_session::EmitFGEvent(ce::fg_session::FGEventKind::kPostSLCallbackInstalled,
                                    reason ? reason : "SetPostSLCallbackInstalled", nullptr, nullptr,
                                    g_FGCompat.GetRuntimeMode(), g_FGCompat.IsFGActive(), false);
    }
    });
    return;
}

// Any authoritative disable (protected FFX quiesce, FFX takeover, resize,
// shutdown, retirement itself) ends the make-before-break keep-alive: the
// keep-alive paths deliberately skip calling this, so a call here means a
// stronger teardown authority owns the transition now.
dx12_hook_g_PostSLExplicitOffKeepAlive.store(false, std::memory_order_release);
dx12_hook_g_PostSLWarmResumePreservationPending.store(false, std::memory_order_release);
g_PostSLLifecycle.RemoveCallback([&] {
if (DXGIShared::g_PostSLOverlayRenderCallback.load(std::memory_order_relaxed) != nullptr) {
    DXGIShared::g_PostSLOverlayRenderCallback.store(nullptr, std::memory_order_release);
    HookLogImportant("%s — disabled PostSL callback", reason);
    ce::fg_session::EmitFGEvent(ce::fg_session::FGEventKind::kPostSLCallbackRemoved,
                                reason ? reason : "SetPostSLCallbackInstalled", nullptr, nullptr,
                                g_FGCompat.GetRuntimeMode(), g_FGCompat.IsFGActive(), false);
}
});
}


bool TryGetModulePathFromCodeAddress(const void* codeAddress, char* modulePathOut, size_t modulePathOutCount, HMODULE* moduleHandleOut) {
if (moduleHandleOut) {
    *moduleHandleOut = nullptr;
}
if (modulePathOut && modulePathOutCount > 0) {
    modulePathOut[0] = '\0';
}
if (!codeAddress) {
    return false;
}

// Loader-free once the unload notification is live (module_address_cache.h): this runs on the
// ECL and swapchain paths, where a loader-lock wait stalls the game behind any concurrent DLL load.
HMODULE callerModule = nullptr;
if (!ce::overlay_compat::module_address_cache::Lookup(codeAddress, &callerModule, modulePathOut, modulePathOutCount,
                                                      nullptr) ||
    !callerModule) {
    return false;
}

if (moduleHandleOut) {
    *moduleHandleOut = callerModule;
}
return true;
}


// ===================== DX12 API call trace diagnostic =====================
// Gated by env CE_DX12_TRACE=1 or a flag file "ce_dx12_trace" next to the hook DLL. When enabled, logs
// caller-attributed D3D12 device/queue calls (CreateCommandQueue / CreateCommittedResource /
// CreateDescriptorHeap / CreateSwapChain[ForHwnd] / ExecuteCommandLists / Signal) so the overlay's --
// and any co-resident injected module's -- interaction with the app's D3D12 device can be inspected
// (queue usage, resource/descriptor footprint, per-frame submission/fence pattern). This is a
// diagnostic aid for focus/mode-switch and overlay-coexistence investigations. Zero impact when
// disabled: the extra vtable hooks are not installed and no logging runs.


bool Dx12TraceEnabled() {
static const bool s_enabled = []() -> bool {
    char buf[16] = {};
    DWORD n = GetEnvironmentVariableA("CE_DX12_TRACE", buf, sizeof(buf));
    if (n > 0 && n < sizeof(buf)) {
        if (buf[0] == '1' || _stricmp(buf, "on") == 0 || _stricmp(buf, "true") == 0 || _stricmp(buf, "yes") == 0) {
            return true;
        }
    }
    HMODULE self = nullptr;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(&Dx12TraceEnabled), &self) &&
        self) {
        // UTF-16: GetModuleFileNameA '?'-mangles an install folder outside the
        // code page, and the flag file was then never found.
        const std::wstring directory = ce::ansi_path::ParentDirectoryW(ce::ansi_path::ModulePathW(self));
        if (!directory.empty()) {
            const std::wstring flagPath = directory + L"\\ce_dx12_trace";
            HANDLE h = CreateFileW(flagPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                   OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h != INVALID_HANDLE_VALUE) {
                CloseHandle(h);
                return true;
            }
        }
    }
    return false;
}();
return s_enabled;
}


bool Dx12TraceIsInfraModule(const char* base) {
return _stricmp(base, "capture_hook_x86.dll") == 0 || _stricmp(base, "capture_hook_x64.dll") == 0 ||
       _stricmp(base, "d3d12.dll") == 0 || _stricmp(base, "d3d12core.dll") == 0 ||
       _stricmp(base, "dxgi.dll") == 0 || _strnicmp(base, "nvwgf2um", 8) == 0 ||
       _stricmp(base, "kernelbase.dll") == 0 || _stricmp(base, "kernel32.dll") == 0 ||
       _stricmp(base, "ntdll.dll") == 0 || _stricmp(base, "win32u.dll") == 0;
}


// Capture the call stack, identify the originating module (first non-infra frame), and log a compact
// module trail. The trail + the queue/resource pointers in `details` are the ground truth for analysis
// (e.g. correlate ExecuteCommandLists/Signal queue pointers with the queue a given module created).


void Dx12TraceLog(const char* api, const char* details) {
constexpr USHORT kMaxFrames = 24;
void* frames[kMaxFrames] = {};
const USHORT frameCount = CaptureStackBackTrace(1, kMaxFrames, frames, nullptr);
char originator[64] = "?";
bool foundOriginator = false;
char trail[256] = {};
size_t trailLen = 0;
char lastBase[64] = {};
for (USHORT i = 0; i < frameCount; ++i) {
    char modPath[MAX_PATH] = {};
    if (!TryGetModulePathFromCodeAddress(frames[i], modPath, sizeof(modPath))) {
        continue;  // trampoline / non-module code region
    }
    const char* slash = strrchr(modPath, '\\');
    const char* base = slash ? slash + 1 : modPath;
    if (!foundOriginator && !Dx12TraceIsInfraModule(base)) {
        _snprintf_s(originator, sizeof(originator), _TRUNCATE, "%s", base);
        foundOriginator = true;
    }
    if (_stricmp(base, lastBase) != 0) {  // collapse consecutive duplicate frames
        int w =
            _snprintf_s(trail + trailLen, sizeof(trail) - trailLen, _TRUNCATE, "%s%s", trailLen ? ">" : "", base);
        if (w > 0) {
            trailLen += static_cast<size_t>(w);
        }
        _snprintf_s(lastBase, sizeof(lastBase), _TRUNCATE, "%s", base);
    }
    if (trailLen + 16 >= sizeof(trail)) {
        break;
    }
}
HookLogImportant("DX12 TRACE: %s orig=%s | %s | trail=%s", api, originator, details ? details : "", trail);
}


ExecuteCommandListsPtr GetOriginalExecuteCommandLists(ID3D12CommandQueue* queue) {
    return ce::dx12_queue_dispatch::Resolve(queue);
}

bool HasTrackedExecuteCommandListsOriginal(ID3D12CommandQueue* queue) {
    return ce::dx12_queue_dispatch::HasBinding(queue);
}

bool HookHasSafePostFSRBootstrapPathImpl() {
if (!dx12_hook_g_HadFSRFGPhase) {
    return false;
}

const bool hasRealQueueBehindWrapper = dx12_hook_g_RealQueueBehindSLWrapper.load(std::memory_order_acquire) != nullptr;
const bool hasRealD3D12ECL = dx12_hook_g_RealD3D12ECL.load(std::memory_order_acquire) != nullptr;
const bool hasSLWrapperQueue = dx12_hook_g_SLWrapperQueue.load(std::memory_order_acquire) != nullptr;
const bool wrapperBootstrapSafe = !ce::dx12_overlay_policy::ShouldDelayPostSLActivationUntilSafeBootstrapPath(
    dx12_hook_g_HadFSRFGPhase, hasRealQueueBehindWrapper, hasRealD3D12ECL, hasSLWrapperQueue);
if (wrapperBootstrapSafe) {
    return true;
}

ID3D12CommandQueue* swapchainQueue = nullptr;
ID3D12CommandQueue* commandQueue = nullptr;
ID3D12CommandQueue* originalGameQueue = nullptr;
bool hasTrackedSwapchainQueueSubmitPath = false;
{
    std::lock_guard<std::recursive_mutex> lock(g_CommandQueueMutex);
    swapchainQueue = dx12_hook_g_SwapchainQueue;
    commandQueue = g_CommandQueue.load(std::memory_order_acquire);
    originalGameQueue = dx12_hook_g_OriginalGameQueue;
    hasTrackedSwapchainQueueSubmitPath = HasTrackedExecuteCommandListsOriginal(swapchainQueue);
}
const bool hasRuntimeOwnedSwapchainQueue = swapchainQueue != nullptr && swapchainQueue != originalGameQueue;
const bool hasRealD3D12SubmitPath = dx12_hook_g_RealD3D12ECL.load(std::memory_order_acquire) != nullptr;
const bool hasSwapchainQueueSubmitPath = hasTrackedSwapchainQueueSubmitPath || hasRealD3D12SubmitPath;
const bool commandQueueMatchesSwapchainQueue =
    commandQueue != nullptr && swapchainQueue != nullptr && commandQueue == swapchainQueue;
// An admitted disabled Streamline chain retired the pending handoff flag by proving its own submission; that proof
// stands for the same handoff, so a later GetState-only DLSS-G enable on the chain is not blocked indefinitely.
const bool streamlineHandoffOrActive = DXGIShared::IsStreamlineStartupHandoffPending() ||
                                       DXGIShared::g_StreamlineFGRunning.load(std::memory_order_acquire) ||
                                       ce::fg_presenter::HasSubmittedStreamlineNormalRender();
const bool runtimeOwnedSwapchainBootstrapSafe =
    ce::dx12_overlay_policy::ShouldTreatRuntimeOwnedSwapchainQueueAsSafePostFSRBootstrap(
        dx12_hook_g_HadFSRFGPhase, hasRuntimeOwnedSwapchainQueue, streamlineHandoffOrActive, hasSwapchainQueueSubmitPath);
if (runtimeOwnedSwapchainBootstrapSafe &&
    !dx12_hook_g_SafePostFSRRuntimeOwnedSwapchainBootstrapLogged.exchange(true, std::memory_order_acq_rel)) {
    HookLogImportant(
        "DX12: Safe post-FSR bootstrap path available via runtime-owned Streamline swapchain queue "
        "(scQueue=%p cmdQ=%p origGame=%p realECL=%p wrapper=%p realBehindWrapper=%p trackedSubmit=%d "
        "cmdMatches=%d streamlineHandoffOrActive=%d)",
        swapchainQueue, commandQueue, originalGameQueue, (void*)dx12_hook_g_RealD3D12ECL.load(std::memory_order_acquire),
        dx12_hook_g_SLWrapperQueue.load(std::memory_order_acquire),
        dx12_hook_g_RealQueueBehindSLWrapper.load(std::memory_order_acquire), hasTrackedSwapchainQueueSubmitPath ? 1 : 0,
        commandQueueMatchesSwapchainQueue ? 1 : 0, streamlineHandoffOrActive ? 1 : 0);
} else if (hasRuntimeOwnedSwapchainQueue && streamlineHandoffOrActive && !runtimeOwnedSwapchainBootstrapSafe) {
    static std::atomic<int> s_runtimeOwnedBootstrapUnsafeLogCount{0};
    const int logCount = s_runtimeOwnedBootstrapUnsafeLogCount.fetch_add(1, std::memory_order_relaxed);
    if (logCount < 10 || (logCount % 120) == 0) {
        HookLogImportant(
            "DX12: Runtime-owned Streamline swapchain queue not yet safe for post-FSR bootstrap "
            "(scQueue=%p cmdQ=%p origGame=%p realECL=%p trackedSubmit=%d cmdMatches=%d "
            "streamlineHandoffOrActive=%d log=%d)",
            swapchainQueue, commandQueue, originalGameQueue, (void*)dx12_hook_g_RealD3D12ECL.load(std::memory_order_acquire),
            hasTrackedSwapchainQueueSubmitPath ? 1 : 0, commandQueueMatchesSwapchainQueue ? 1 : 0,
            streamlineHandoffOrActive ? 1 : 0, logCount + 1);
    }
}
return runtimeOwnedSwapchainBootstrapSafe;
}


bool PrewarmPostSLOverlayForFreshStreamlineHandoff(IDXGISwapChain* swapChain, ID3D12CommandQueue* swapchainQueue, const char* context) {
if (!swapChain || !swapchainQueue) {
    return false;
}

DXGI_SWAP_CHAIN_DESC desc = {};
const HRESULT descHr = swapChain->GetDesc(&desc);
if (FAILED(descHr) || desc.BufferCount == 0 || desc.BufferCount > 8) {
    HookLogImportant(
        "DX12: PostSL handoff prewarm refused invalid swapchain description "
        "(source=%s sc=%p queue=%p hr=0x%08X buffers=%u)",
        context ? context : "unknown", swapChain, swapchainQueue, (unsigned)descHr, desc.BufferCount);
    return false;
}

ID3D12Device* queueDevice = nullptr;
const HRESULT deviceHr = swapchainQueue->GetDevice(IID_PPV_ARGS(&queueDevice));
IDXGISwapChain3* swapChain3 = nullptr;
const HRESULT sc3Hr = swapChain->QueryInterface(IID_PPV_ARGS(&swapChain3));
if (FAILED(deviceHr) || !queueDevice || FAILED(sc3Hr) || !swapChain3) {
    HookLogImportant(
        "DX12: PostSL handoff prewarm missing exact queue/swapchain prerequisites "
        "(source=%s sc=%p queue=%p deviceHr=0x%08X sc3Hr=0x%08X)",
        context ? context : "unknown", swapChain, swapchainQueue, (unsigned)deviceHr, (unsigned)sc3Hr);
    if (swapChain3) {
        swapChain3->Release();
    }
    if (queueDevice) {
        queueDevice->Release();
    }
    return false;
}

const ULONGLONG startedMs = ce::hook_clock::TickCount64();
bool ready = false;
bool overlayInit = false;
bool syncInit = false;
ID3D12DescriptorHeap* rtvHeap = nullptr;
{
    std::lock_guard<std::recursive_mutex> overlayLock(dx12_hook_g_OverlayMutex);
    const HRESULT deviceReason = queueDevice->GetDeviceRemovedReason();
    if (SUCCEEDED(deviceReason)) {
        // The adapter owns only device/format-scoped objects. Reuse it even when the Streamline proxy uses a
        // different queue, then create the new swapchain RTVs and allocator/fence set without recording or
        // submitting an overlay draw. Prepare the replacement before its first Present, including when
        // Streamline leaves DLSS FG enabled across the swapchain recreation.
        dx12_hook_g_PreserveOverlayAdapterAcrossResize.store(g_OverlayAdapter.IsInitialized(), std::memory_order_release);
        // NOLINTNEXTLINE(bugprone-narrowing-conversions) - intentional narrowing; value is range-bounded by the surrounding API/geometry contract
        dx12_hook_g_State.cachedWidth = desc.BufferDesc.Width;
        // NOLINTNEXTLINE(bugprone-narrowing-conversions) - intentional narrowing; value is range-bounded by the surrounding API/geometry contract
        dx12_hook_g_State.cachedHeight = desc.BufferDesc.Height;
        dx12_hook_g_State.format = desc.BufferDesc.Format;

        const bool backendReady =
            InitImGui(queueDevice, static_cast<int>(desc.BufferCount), desc.BufferDesc.Format, desc.OutputWindow);
        if (backendReady) {
            CreateRTVs(queueDevice, swapChain3, static_cast<int>(desc.BufferCount));
            if (dx12_hook_g_State.rtvDescHeap) {
                InitOverlaySync(queueDevice, static_cast<int>(desc.BufferCount), swapchainQueue);
            }
        }
        ready = backendReady && dx12_hook_g_State.overlayInit && dx12_hook_g_State.syncInit && dx12_hook_g_State.rtvDescHeap && dx12_hook_g_State.cmdList &&
                !dx12_hook_g_State.allocators.empty();
        if (!ready && !dx12_hook_g_State.rtvDescHeap) {
            // Make the normal first-PostSL bootstrap retry the complete swapchain-scoped setup. Preserve the
            // warm adapter if initialization itself succeeded; InitImGui will reuse it on that retry.
            dx12_hook_g_State.overlayInit = false;
            dx12_hook_g_PreserveOverlayAdapterAcrossResize.store(g_OverlayAdapter.IsInitialized(), std::memory_order_release);
        }
        overlayInit = dx12_hook_g_State.overlayInit;
        syncInit = dx12_hook_g_State.syncInit;
        rtvHeap = dx12_hook_g_State.rtvDescHeap;
    } else {
        HookLogImportant(
            "DX12: PostSL handoff prewarm refused removed device "
            "(source=%s device=%p hr=0x%08X)",
            context ? context : "unknown", queueDevice, (unsigned)deviceReason);
    }
}

HookLogImportant(
    "DX12: PostSL handoff prewarm %s before first Present "
    "(source=%s sc=%p queue=%p device=%p fmt=%d buffers=%u elapsed=%llums init=%d sync=%d rtv=%p)",
    ready ? "READY" : "INCOMPLETE", context ? context : "unknown", swapChain, swapchainQueue, queueDevice,
    static_cast<int>(desc.BufferDesc.Format), desc.BufferCount,
    static_cast<unsigned long long>(ce::hook_clock::TickCount64() - startedMs),
    overlayInit ? 1 : 0, syncInit ? 1 : 0, rtvHeap);

swapChain3->Release();
queueDevice->Release();
return ready;
}


// --- CPU Prerender Limit Support (DX12) ---


bool IsSteamOverlayModulePath(const char* modulePath) {
if (!modulePath || !modulePath[0])
    return false;
return strstr(modulePath, "gameoverlayrenderer") != nullptr;
}


bool IsD3D12ModuleAddress(void* address) {
if (!address) {
    return false;
}

HMODULE module = nullptr;
if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                        reinterpret_cast<LPCSTR>(address), &module) ||
    !module) {
    return false;
}

char modulePath[MAX_PATH] = {};
if (!GetModuleFileNameA(module, modulePath, MAX_PATH)) {
    return false;
}

return strstr(modulePath, "d3d12") != nullptr || strstr(modulePath, "D3D12") != nullptr;
}


bool ResolveCurrentProcessForeground(HWND* foregroundWindowOut, DWORD* foregroundPidOut) {
HWND foregroundWindow = HookForegroundWindow();
DWORD foregroundPid = 0;
bool processHasForeground = false;
if (foregroundWindow) {
    GetWindowThreadProcessId(foregroundWindow, &foregroundPid);
    processHasForeground = (foregroundPid == GetCurrentProcessId());
}
if (foregroundWindowOut) {
    *foregroundWindowOut = foregroundWindow;
}
if (foregroundPidOut) {
    *foregroundPidOut = foregroundPid;
}
return processHasForeground;
}


const char* DX12WaitResultName(DWORD waitResult) {
switch (waitResult) {
    case WAIT_OBJECT_0:
        return "signaled";

    case WAIT_TIMEOUT:
        return "timeout";
    case WAIT_ABANDONED:
        return "abandoned";
    case WAIT_FAILED:
        return "failed";
    default:
        return "unknown";
}
}
