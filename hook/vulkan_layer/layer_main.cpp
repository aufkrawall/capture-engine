/**
 * VK_LAYER_CE_overlay - Entry Points
 *
 * Implements vkGetInstanceProcAddr and vkGetDeviceProcAddr.
 * Handles layer negotiation and delegation to Capture_ hooks.
 */

#include "layer_main.h"
#include "vulkan_flip_metering_bridge.h"
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <new>
#include <string_view>

#include "common/platform/ansi_path.h"
#include "common/logging/direct_log_file_sink.h"
#include "common/logging/log_privacy.h"
#include "common/logging/log_record.h"
#include "common/overlay/overlay_renderer_seams.h"
#include "common/graphics/vulkan_layer_target_list.h"
#include "layer_participation.h"

#include <atomic>

// Get the directory where this DLL is located, as an ANSI-API path. Derived in
// UTF-16: GetModuleFileNameA '?'-mangled an install folder outside the code
// page, and the layer's fallback logs then went nowhere.
static std::string GetLayerDllDirectory() {
    HMODULE hModule = NULL;

    // Get handle to this DLL
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCSTR)&GetLayerDllDirectory, &hModule);

    if (hModule) {
        const std::string directory = ce::ansi_path::ModuleDirectoryAnsi(hModule);
        if (!directory.empty()) {
            return directory;
        }
    }
    return ".";
}

// Resolve the session-specific logs directory.
// Reads DiscoveryInfo.logsPath from shared memory (set by captureengine host).
// Falls back to {DLL directory}\logs if DiscoveryInfo is not yet available.
static std::string GetSessionLogsDirectory() {
    HANDLE hDisc = OpenFileMappingW(FILE_MAP_READ, FALSE, SHARED_MEM_DISCOVERY);
    if (hDisc) {
        DiscoveryInfo* pDisc = (DiscoveryInfo*)MapViewOfFile(hDisc, FILE_MAP_READ, 0, 0, sizeof(DiscoveryInfo));
        if (ValidateDiscoveryInfo(pDisc) && pDisc->logsPath[0] != '\0') {
            std::string dir(pDisc->logsPath);
            UnmapViewOfFile(pDisc);
            CloseHandle(hDisc);
            CreateDirectoryA(dir.c_str(), nullptr);
            return dir;
        }
        if (pDisc)
            UnmapViewOfFile(pDisc);
        CloseHandle(hDisc);
    }
    return GetLayerDllDirectory() + "\\logs";
}

// Simple early logging to file before file logging is initialized
// Uses absolute path based on DLL location to avoid CWD issues
static bool IsLayerDebugLoggingEnabled() {
    auto* shm = g_IPCClient.GetSharedMem();
    if (shm) {
        return shm->GetDebugLogging();
    }
    return ce::vulkan_layer_participation::ReadPublishedHostLogging(nullptr, 0);
}

// The layer never writes to the host process's stdout/stderr. Those streams
// belong to the game, not to CE, and an injected DLL cannot know what is on the
// other end of them. DOOM Eternal session `20260819_034454` is the failure that
// proves it: the game's stderr was an inherited pipe nobody drained, the pipe
// buffer filled, and one `fprintf(stderr, ...)` carrying an FPS-limiter stats
// line left the game's present thread parked in NtWriteFile forever - a hard
// game freeze caused entirely by CE diagnostics. Every line already reaches
// vulkan_layer_early.log / vulkan_layer.log, OutputDebugString, and the IPC log,
// so staying out of the host's streams loses no diagnostic.
__attribute__((format(printf, 1, 2))) static void LayerEarlyLog(const char* fmt, ...) {
    if (!IsLayerDebugLoggingEnabled())
        return;

    // One initialization, not a check-then-assign: LayerEarlyLog runs on several
    // threads before the IPC log exists, and two of them racing on the same
    // std::string is a data race, not a harmless duplicate assignment.
    static const std::string logPath = GetSessionLogsDirectory() + "\\vulkan_layer_early.log";

    FILE* earlyLog = fopen(logPath.c_str(), "a");
    if (!earlyLog)
        return;

    va_list args;
    va_start(args, fmt);
    SYSTEMTIME st;
    GetLocalTime(&st);
    char line[2048];
    vsnprintf(line, sizeof(line), fmt, args);
    ce::privacy::RedactUserAccountComponents(line);
    fprintf(earlyLog, "[%02d:%02d:%02d.%03d] [VulkanLayer-Init] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    fputs(line, earlyLog);
    fprintf(earlyLog, "\n");
    fflush(earlyLog);
    fclose(earlyLog);
    va_end(args);
}

// A resident layer whose layout no longer matches the running CaptureEngine can
// reach none of the usual diagnostics: the whitelist, the session logs path, and
// the debug-logging flag all live behind a discovery mapping it must not parse.
// Write one line next to the layer image instead, so the failure names itself
// rather than presenting as "the overlay simply never appeared".
void LayerReportIncompatibleDiscovery(const DiscoveryInfo* discovery) {
    if (!discovery)
        return;
    // Only the compatibility prefix may be read here; its offsets are fixed.
    if (discovery->GetMagic() != DISCOVERY_MAGIC)
        return;
    if (discovery->GetAbiSignature() == SHARED_MEMORY_ABI_SIGNATURE)
        return;

    static std::atomic<bool> reported{false};
    if (reported.exchange(true, std::memory_order_acq_rel))
        return;

    const std::string logsDir = GetLayerDllDirectory() + "\\logs";
    CreateDirectoryA(logsDir.c_str(), nullptr);
    const std::string logPath = logsDir + "\\vulkan_layer_incompatible.log";
    FILE* file = fopen(logPath.c_str(), "a");
    if (!file)
        return;
    SYSTEMTIME st;
    GetLocalTime(&st);
    char processPath[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, processPath, sizeof(processPath));
    char line[1024];
    snprintf(line, sizeof(line),
             "[%04d-%02d-%02d %02d:%02d:%02d.%03d] Resident CE Vulkan layer build %u (layout 0x%08X) cannot attach to "
             "CaptureEngine build %u (layout 0x%08X) in '%s'. This title was started against a different CaptureEngine "
             "layout; restart it to load the current layer.\n",
             st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
             static_cast<unsigned>(GetCurrentBuildNumber()), SHARED_MEMORY_ABI_SIGNATURE,
             static_cast<unsigned>(discovery->GetBuildNumber()), discovery->GetAbiSignature(), processPath);
    ce::privacy::RedactUserAccountComponents(line);
    fputs(line, file);
    fclose(file);
}

static bool IsExecutableFunctionPointer(const void* ptr) {
    if (!ptr)
        return false;
    MEMORY_BASIC_INFORMATION mbi = {};
    if (VirtualQuery(ptr, &mbi, sizeof(mbi)) == 0)
        return false;
    if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
        return false;
    return (mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
}

namespace {

// The overlay renderer logs through a seam instead of calling the hook, which this layer does not
// link. "[Important]" is the prefix layer_bridge.cpp's HookLogImportant() gave those lines, so the
// layer's log keeps reading as it did.
void LayerOverlaySeamLogSink(const char* line) {
    LayerLog("[Important] %s", line);
}

}  // namespace

BOOL WINAPI DllMain(HINSTANCE hInst, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hInst);
        // Not pinned here: a process the layer declines at negotiation must get
        // the module unloaded again. Negotiation pins it once it participates.
        LayerEarlyLog("DLL_PROCESS_ATTACH - Layer DLL loaded");
        // A single function pointer store under the loader lock: no allocation and no call into
        // the renderer, which only reaches the sink once an overlay exists and draws.
        ce::overlay_renderer_seams::InstallLogSink(&LayerOverlaySeamLogSink);
    } else if (reason == DLL_PROCESS_DETACH) {
        // Never call IPC, logging, Vulkan, or C++ cleanup while the loader lock is
        // held. Cooperative host deactivation is performed by the lifecycle
        // watcher; process termination leaves remaining resources to the OS.
        g_LayerState.whitelisted.store(false, std::memory_order_release);
    }
    return TRUE;
}

// Global states
CELayerState g_LayerState;

// Forward declarations
extern "C" __declspec(dllexport) VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance instance,
                                                                                                const char* pName);
extern "C" __declspec(dllexport) VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice device,
                                                                                              const char* pName);

static bool ResolveLayerLogDirectory(char* directory, size_t directorySize) {
    const std::string resolved = GetSessionLogsDirectory();
    if (resolved.empty() || resolved.size() >= directorySize)
        return false;
    std::memcpy(directory, resolved.c_str(), resolved.size() + 1);
    return true;
}

// Maps this process's p<pid> column to its executable; several processes can share the file,
// and a reactivated layer writes it again into the replacement host's session file.
static void WriteLayerLogLegend(HANDLE file, bool /*emptyFile*/) {
    char exePath[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, exePath, MAX_PATH);
    const char* exeName = std::strrchr(exePath, '\\');
    char legend[MAX_PATH + 64];
    const int length = snprintf(legend, sizeof(legend), "=== Layer DLL Loaded: %s pid=%lu %s ===",
                                exeName ? exeName + 1 : exePath, static_cast<unsigned long>(GetCurrentProcessId()),
                                sizeof(void*) == 8 ? "x64" : "x86");
    ce::logging::AppendLogRecord(file, "");
    if (length > 0 && length < static_cast<int>(sizeof(legend)))
        ce::logging::AppendLogRecord(file, std::string_view(legend, static_cast<size_t>(length)));
}

// Never destroyed: the layer stays mapped until the process dies, and a line logged during
// static destruction must not reach a destroyed handle cache. The OS closes the handle.
static ce::logging::DirectLogFileSink& LayerLogFile() {
    alignas(ce::logging::DirectLogFileSink) static unsigned char storage[sizeof(ce::logging::DirectLogFileSink)];
    static ce::logging::DirectLogFileSink* const sink = ::new (static_cast<void*>(storage))
        ce::logging::DirectLogFileSink(&ResolveLayerLogDirectory, &WriteLayerLogLegend);
    return *sink;
}

void LayerRebindLogFile() {
    const std::string previous = LayerLogFile().Rebind();
    LayerLog("[InjectLifecycle] vulkan_layer.log follows the connected host's session now (previous=%s)",
             previous.empty() ? "<unbound>" : previous.c_str());
}

// Logging implementation
void LayerLog(const char* fmt, ...) {
    if (!IsLayerDebugLoggingEnabled())
        return;

    va_list args;
    va_start(args, fmt);
    char buf[2048];
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    // Log privacy: strip user-profile account names before fan-out.
    ce::privacy::RedactUserAccountComponents(buf);

    // Output to debug console
    OutputDebugStringA(buf);
    OutputDebugStringA("\n");

    // Deliberately no write to the host process's stdout/stderr - see LayerEarlyLog.

    // One file per message: vulkan_layer.log, through the host's logger once it reads, before that written here, and
    // the host's vulkan-layer.log when this process cannot open it. Writing both duplicated every layer line.
    SYSTEMTIME st;
    GetLocalTime(&st);
    char line[2112];
    const int length = snprintf(line, sizeof(line), "%02u:%02u:%02u.%03u T%04lX p%lu %s", st.wHour, st.wMinute,
                                st.wSecond, st.wMilliseconds, static_cast<unsigned long>(GetCurrentThreadId()),
                                static_cast<unsigned long>(GetCurrentProcessId()), buf);
    const size_t written = length > 0 ? std::min(static_cast<size_t>(length), sizeof(line) - 1) : 0;
    if (written > 0 && (LayerIPC_PushLogLine(line, written) ||
                        LayerLogFile().Write("vulkan_layer.log", std::string_view(line, written)) ==
                            ce::logging::DirectLogFileSink::Append::kWritten)) {
        return;
    }
    if (LayerIPC_IsConnected())
        LayerIPC_Log("%s", buf);
}

// ============================================================================
// Layer Negotiation
// ============================================================================

// Decided once per process; see common/graphics/vulkan_layer_target_list.h. The gate
// (layer_gate.cpp) made the same decision before loading this image. Deciding
// again keeps this image correct on its own, and a host that appeared in
// between adds eligibility here as well - while never masking the persisted
// list, so a target cannot be locked out by a host that has not caught up yet.
static bool ShouldParticipateInThisProcess() {
    static std::atomic<int> s_decision{-1};
    const int cached = s_decision.load(std::memory_order_acquire);
    if (cached >= 0)
        return cached != 0;
    wchar_t processName[MAX_PATH] = {};
    ce::vulkan_layer_participation::GetCurrentProcessBaseNameWide(processName, _countof(processName));
    const auto decision = ce::vulkan_layer_participation::DecideParticipation(processName);
    g_LayerState.whitelisted.store(decision.eligibleByHost, std::memory_order_release);
    s_decision.store(decision.participate ? 1 : 0, std::memory_order_release);
    LayerEarlyLog("Participation decision: participate=%d hostPublished=%d eligibleByHost=%d listedTarget=%d denied=%d "
                  "inheritedParentPid=%lu", decision.participate ? 1 : 0, decision.hostPublished ? 1 : 0,
                  decision.eligibleByHost ? 1 : 0, decision.listedTarget ? 1 : 0,
                  decision.explicitlyDeniedByHost ? 1 : 0, decision.inheritedParentPid);
    return decision.participate;
}

// vk_layer.h declares this entry without the DLL export required by the loader.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdll-attribute-on-redeclaration"
extern "C" __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL
vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface* pVersionStruct) {
    LayerEarlyLog("NegotiateLoaderLayerInterfaceVersion called");

    if (!pVersionStruct) {
        LayerEarlyLog("ERROR: pVersionStruct is NULL");
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    uint32_t requestedVersion = pVersionStruct->loaderLayerInterfaceVersion;
    LayerEarlyLog("Loader interface version requested: %u", requestedVersion);
    LayerLog(
        "Vulkan Layer: vkNegotiateLoaderLayerInterfaceVersion called, "
        "requested version=%u, sType=%u, struct size=%zu",
        requestedVersion, pVersionStruct->sType, sizeof(*pVersionStruct));

    if (pVersionStruct->loaderLayerInterfaceVersion < 2) {
        LayerEarlyLog("Interface version too low (need >= 2, got %u)", pVersionStruct->loaderLayerInterfaceVersion);
        LayerLog(
            "Vulkan Layer: Negotiation FAILED - interface version %u too old, "
            "minimum required is 2",
            pVersionStruct->loaderLayerInterfaceVersion);
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    // A process CE may never inject into gets no CE layer at all: declining
    // here makes the loader treat the layer as unusable and build the instance
    // without it, and the unpinned module is unloaded again. Neither the call
    // chain nor a watcher thread of CE's is left in that application - that is
    // what `dll_injection=never` and anti-cheat-protected titles need.
    LayerEarlyLog("Checking whitelist...");
    if (!ShouldParticipateInThisProcess()) {
        LayerEarlyLog("Process is not a CaptureEngine injection target - declining the layer");
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (!g_LayerState.whitelisted) {
        LayerEarlyLog("Whitelisted target without a running host - resident and dormant until one appears");
        LayerLog("Vulkan Layer: Whitelisted target, no host yet - dormant");
    } else {
        LayerLog("Vulkan Layer: Process whitelisted - full layer mode enabled");
    }

    // From here on the loader holds this module's function pointers, and games
    // or other layers may save them: the image must never be unmapped.
    static std::atomic<bool> s_pinned{false};
    if (!s_pinned.exchange(true, std::memory_order_acq_rel)) {
        HMODULE pinnedLayer = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                                reinterpret_cast<LPCWSTR>(&vkNegotiateLoaderLayerInterfaceVersion), &pinnedLayer)) {
            s_pinned.store(false, std::memory_order_release);
            LayerEarlyLog("Could not pin the layer module - declining");
            return VK_ERROR_INITIALIZATION_FAILED;
        }
    }

    LayerEarlyLog("Initializing IPC...");
    if (!LayerIPC_Init()) {
        if (g_LayerState.whitelisted) {
            LayerEarlyLog("IPC connection failed - layer dormant");
            LayerLog("Vulkan Layer: IPC initialization FAILED - layer will be dormant");
            g_LayerState.whitelisted = false;
            // Do NOT return error, continue as passthrough
        } else {
            LayerEarlyLog("Skipping IPC connection in passthrough mode (not whitelisted)");
            LayerLog("Vulkan Layer: Passthrough mode active (process not whitelisted)");
        }
    } else {
        LayerLog("Vulkan Layer: IPC initialized successfully");
    }

    if (LayerIPC_IsConnected()) {
        LayerEarlyLog("IPC connected, initializing layer functions...");
    }

    pVersionStruct->loaderLayerInterfaceVersion = 2;
    pVersionStruct->pfnGetInstanceProcAddr = vkGetInstanceProcAddr;
    pVersionStruct->pfnGetDeviceProcAddr = vkGetDeviceProcAddr;
    pVersionStruct->pfnGetPhysicalDeviceProcAddr = nullptr;

    g_LayerState.initialized = true;
    LayerIPC_StartHostLifecycleWatcher();
    LayerLog(
        "Vulkan Layer: Negotiation SUCCESS - version set to 2, "
        "pfnGetInstanceProcAddr=%p, pfnGetDeviceProcAddr=%p",
        (void*)vkGetInstanceProcAddr, (void*)vkGetDeviceProcAddr);
    return VK_SUCCESS;
}
#pragma clang diagnostic pop

// ============================================================================
// ProcAddr Implementations
// ============================================================================

extern "C" __declspec(dllexport) VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance instance,
                                                                                                const char* pName) {
    if (!pName)
        return nullptr;

    // Layer-level functions (no instance needed)
    if (strcmp(pName, "vkNegotiateLoaderLayerInterfaceVersion") == 0) {
        return (PFN_vkVoidFunction)vkNegotiateLoaderLayerInterfaceVersion;
    }
    if (strcmp(pName, "vkGetInstanceProcAddr") == 0) {
        return (PFN_vkVoidFunction)vkGetInstanceProcAddr;
    }
    if (strcmp(pName, "vkCreateInstance") == 0) {
        return (PFN_vkVoidFunction)Capture_vkCreateInstance;
    }
    // Always intercept CreateDevice to ensure dispatch table creation
    if (strcmp(pName, "vkCreateDevice") == 0) {
        return (PFN_vkVoidFunction)Capture_vkCreateDevice;
    }
    // Always intercept EnumeratePhysicalDevices to track instance-PD mapping.
    // The device-group entry points produce the same handles and must be
    // tracked too: a multi-GPU-aware Vulkan 1.1 title may use only those, and
    // vkCreateDevice needs the owning instance for whichever route was taken.
    if (strcmp(pName, "vkEnumeratePhysicalDevices") == 0) {
        return (PFN_vkVoidFunction)Capture_vkEnumeratePhysicalDevices;
    }
    if (strcmp(pName, "vkEnumeratePhysicalDeviceGroups") == 0) {
        return (PFN_vkVoidFunction)Capture_vkEnumeratePhysicalDeviceGroups;
    }
    if (strcmp(pName, "vkEnumeratePhysicalDeviceGroupsKHR") == 0) {
        return (PFN_vkVoidFunction)Capture_vkEnumeratePhysicalDeviceGroupsKHR;
    }

    // Capabilities CE withholds have to be absent from what the application can
    // discover, not only from the calls it makes afterwards: hardware present
    // metering replaces the swapchain's vertical-blank rate contract for the
    // life of the device (vulkan_layer_capabilities.cpp).
    if (strcmp(pName, "vkEnumerateDeviceExtensionProperties") == 0) {
        return (PFN_vkVoidFunction)Capture_vkEnumerateDeviceExtensionProperties;
    }
    if (strcmp(pName, "vkGetPhysicalDeviceFeatures2") == 0) {
        return (PFN_vkVoidFunction)Capture_vkGetPhysicalDeviceFeatures2;
    }
    if (strcmp(pName, "vkGetPhysicalDeviceFeatures2KHR") == 0) {
        return (PFN_vkVoidFunction)Capture_vkGetPhysicalDeviceFeatures2KHR;
    }

    if (strcmp(pName, "vkEnumerateInstanceLayerProperties") == 0 ||
        strcmp(pName, "vkEnumerateInstanceExtensionProperties") == 0) {
        return nullptr;
    }

    if (!instance)
        return nullptr;

    // Always intercept cleanup
    if (strcmp(pName, "vkDestroyInstance") == 0)
        return (PFN_vkVoidFunction)Capture_vkDestroyInstance;

    // Always intercept DeviceProcAddr to handle chain
    if (strcmp(pName, "vkGetDeviceProcAddr") == 0)
        return (PFN_vkVoidFunction)vkGetDeviceProcAddr;

    // Always expose forwarding hooks. Each hook performs only the minimal chain
    // bookkeeping while dormant; the stable address can be cached before CE starts.
    if (strcmp(pName, "vkCreateWin32SurfaceKHR") == 0)
        return (PFN_vkVoidFunction)Capture_vkCreateWin32SurfaceKHR;
    if (strcmp(pName, "vkDestroySurfaceKHR") == 0)
        return (PFN_vkVoidFunction)Capture_vkDestroySurfaceKHR;
    if (strcmp(pName, "vkGetDeviceQueue") == 0)
        return (PFN_vkVoidFunction)Capture_vkGetDeviceQueue;
    if (strcmp(pName, "vkGetDeviceQueue2") == 0)
        return (PFN_vkVoidFunction)Capture_vkGetDeviceQueue2;
    if (strcmp(pName, "vkQueueSubmit") == 0)
        return (PFN_vkVoidFunction)Capture_vkQueueSubmit;
    if (strcmp(pName, "vkQueueSubmit2") == 0)
        return (PFN_vkVoidFunction)Capture_vkQueueSubmit2;
    if (strcmp(pName, "vkQueueSubmit2KHR") == 0)
        return (PFN_vkVoidFunction)Capture_vkQueueSubmit2KHR;
    if (strcmp(pName, "vkCreateSwapchainKHR") == 0)
        return (PFN_vkVoidFunction)Capture_vkCreateSwapchainKHR;
    if (strcmp(pName, "vkDestroySwapchainKHR") == 0)
        return (PFN_vkVoidFunction)Capture_vkDestroySwapchainKHR;
    if (strcmp(pName, "vkGetSwapchainImagesKHR") == 0)
        return (PFN_vkVoidFunction)Capture_vkGetSwapchainImagesKHR;
    if (strcmp(pName, "vkAcquireNextImageKHR") == 0)
        return (PFN_vkVoidFunction)Capture_vkAcquireNextImageKHR;
    if (strcmp(pName, "vkAcquireNextImage2KHR") == 0)
        return (PFN_vkVoidFunction)Capture_vkAcquireNextImage2KHR;
    if (strcmp(pName, "vkQueuePresentKHR") == 0)
        return (PFN_vkVoidFunction)Capture_vkQueuePresentKHR;
    if (strcmp(pName, "vkCreateSampler") == 0)
        return (PFN_vkVoidFunction)Capture_vkCreateSampler;
    // Which swapchain image a submit is drawing into, so a capture taken below a
    // third-party overlay reads the frame that overlay was about to draw over.
    if (strcmp(pName, "vkCreateImageView") == 0)
        return (PFN_vkVoidFunction)Capture_vkCreateImageView;
    if (strcmp(pName, "vkDestroyImageView") == 0)
        return (PFN_vkVoidFunction)Capture_vkDestroyImageView;
    if (strcmp(pName, "vkCreateFramebuffer") == 0)
        return (PFN_vkVoidFunction)Capture_vkCreateFramebuffer;
    if (strcmp(pName, "vkDestroyFramebuffer") == 0)
        return (PFN_vkVoidFunction)Capture_vkDestroyFramebuffer;
    if (strcmp(pName, "vkAllocateCommandBuffers") == 0)
        return (PFN_vkVoidFunction)Capture_vkAllocateCommandBuffers;
    if (strcmp(pName, "vkFreeCommandBuffers") == 0)
        return (PFN_vkVoidFunction)Capture_vkFreeCommandBuffers;
    if (strcmp(pName, "vkBeginCommandBuffer") == 0)
        return (PFN_vkVoidFunction)Capture_vkBeginCommandBuffer;
    if (strcmp(pName, "vkResetCommandBuffer") == 0)
        return (PFN_vkVoidFunction)Capture_vkResetCommandBuffer;
    if (strcmp(pName, "vkCmdBeginRenderPass") == 0)
        return (PFN_vkVoidFunction)Capture_vkCmdBeginRenderPass;
    if (strcmp(pName, "vkCmdBeginRendering") == 0)
        return (PFN_vkVoidFunction)Capture_vkCmdBeginRendering;
    if (strcmp(pName, "vkSetLatencySleepModeNV") == 0)
        return (PFN_vkVoidFunction)Capture_vkSetLatencySleepModeNV;
    if (strcmp(pName, "vkLatencySleepNV") == 0)
        return (PFN_vkVoidFunction)Capture_vkLatencySleepNV;
    if (strcmp(pName, "vkSetLatencyMarkerNV") == 0)
        return (PFN_vkVoidFunction)Capture_vkSetLatencyMarkerNV;

    // Default: chain to next layer
    InstanceDispatch* disp = VulkanLayerState::Get().GetInstanceDispatch(instance);
    if (disp && disp->fp_vkGetInstanceProcAddr) {
        return disp->fp_vkGetInstanceProcAddr(instance, pName);
    }

    return nullptr;
}

extern "C" __declspec(dllexport) VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice device,
                                                                                              const char* pName) {
    if (!pName || !device)
        return nullptr;

    if (strcmp(pName, "vkGetDeviceProcAddr") == 0)
        return (PFN_vkVoidFunction)vkGetDeviceProcAddr;
    if (strcmp(pName, "vkDestroyDevice") == 0)
        return (PFN_vkVoidFunction)Capture_vkDestroyDevice;

    if (strcmp(pName, "vkGetDeviceQueue") == 0)
        return (PFN_vkVoidFunction)Capture_vkGetDeviceQueue;
    if (strcmp(pName, "vkGetDeviceQueue2") == 0)
        return (PFN_vkVoidFunction)Capture_vkGetDeviceQueue2;
    if (strcmp(pName, "vkCreateSwapchainKHR") == 0)
        return (PFN_vkVoidFunction)Capture_vkCreateSwapchainKHR;
    if (strcmp(pName, "vkDestroySwapchainKHR") == 0)
        return (PFN_vkVoidFunction)Capture_vkDestroySwapchainKHR;
    if (strcmp(pName, "vkGetSwapchainImagesKHR") == 0)
        return (PFN_vkVoidFunction)Capture_vkGetSwapchainImagesKHR;
    if (strcmp(pName, "vkAcquireNextImageKHR") == 0)
        return (PFN_vkVoidFunction)Capture_vkAcquireNextImageKHR;
    if (strcmp(pName, "vkAcquireNextImage2KHR") == 0)
        return (PFN_vkVoidFunction)Capture_vkAcquireNextImage2KHR;
    if (strcmp(pName, "vkQueuePresentKHR") == 0)
        return (PFN_vkVoidFunction)Capture_vkQueuePresentKHR;
    if (strcmp(pName, "vkQueueSubmit") == 0)
        return (PFN_vkVoidFunction)Capture_vkQueueSubmit;
    if (strcmp(pName, "vkQueueSubmit2") == 0)
        return (PFN_vkVoidFunction)Capture_vkQueueSubmit2;
    if (strcmp(pName, "vkQueueSubmit2KHR") == 0)
        return (PFN_vkVoidFunction)Capture_vkQueueSubmit2KHR;
    if (strcmp(pName, "vkCreateSampler") == 0)
        return (PFN_vkVoidFunction)Capture_vkCreateSampler;
    // Which swapchain image a submit is drawing into, so a capture taken below a
    // third-party overlay reads the frame that overlay was about to draw over.
    if (strcmp(pName, "vkCreateImageView") == 0)
        return (PFN_vkVoidFunction)Capture_vkCreateImageView;
    if (strcmp(pName, "vkDestroyImageView") == 0)
        return (PFN_vkVoidFunction)Capture_vkDestroyImageView;
    if (strcmp(pName, "vkCreateFramebuffer") == 0)
        return (PFN_vkVoidFunction)Capture_vkCreateFramebuffer;
    if (strcmp(pName, "vkDestroyFramebuffer") == 0)
        return (PFN_vkVoidFunction)Capture_vkDestroyFramebuffer;
    if (strcmp(pName, "vkAllocateCommandBuffers") == 0)
        return (PFN_vkVoidFunction)Capture_vkAllocateCommandBuffers;
    if (strcmp(pName, "vkFreeCommandBuffers") == 0)
        return (PFN_vkVoidFunction)Capture_vkFreeCommandBuffers;
    if (strcmp(pName, "vkBeginCommandBuffer") == 0)
        return (PFN_vkVoidFunction)Capture_vkBeginCommandBuffer;
    if (strcmp(pName, "vkResetCommandBuffer") == 0)
        return (PFN_vkVoidFunction)Capture_vkResetCommandBuffer;
    if (strcmp(pName, "vkCmdBeginRenderPass") == 0)
        return (PFN_vkVoidFunction)Capture_vkCmdBeginRenderPass;
    if (strcmp(pName, "vkCmdBeginRendering") == 0)
        return (PFN_vkVoidFunction)Capture_vkCmdBeginRendering;
    if (strcmp(pName, "vkSetLatencySleepModeNV") == 0)
        return (PFN_vkVoidFunction)Capture_vkSetLatencySleepModeNV;
    if (strcmp(pName, "vkLatencySleepNV") == 0)
        return (PFN_vkVoidFunction)Capture_vkLatencySleepNV;
    if (strcmp(pName, "vkSetLatencyMarkerNV") == 0)
        return (PFN_vkVoidFunction)Capture_vkSetLatencyMarkerNV;

    DeviceDispatch* disp = VulkanLayerState::Get().GetDeviceDispatch(device);
    if (disp && disp->fp_vkGetDeviceProcAddr) {
        PFN_vkGetDeviceProcAddr nextGetDeviceProcAddr = disp->fp_vkGetDeviceProcAddr;
        if (!IsExecutableFunctionPointer((const void*)nextGetDeviceProcAddr)) {
            LayerLog("Vulkan Layer: [Warn] Invalid next vkGetDeviceProcAddr=%p for device=%p name=%s",
                     (void*)nextGetDeviceProcAddr, (void*)device, pName ? pName : "(null)");
            return nullptr;
        }
        return nextGetDeviceProcAddr(device, pName);
    }

    return nullptr;
}
