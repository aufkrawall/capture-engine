/**
 * VK_LAYER_CE_overlay - IPC Implementation
 *
 * Uses standard IPCClient to communicate with CaptureEngine.
 * Determines overlay config, styling, and publishes texture handles.
 */

#include <dxgiformat.h>
#include <vulkan/vulkan.h>
#include <cstdarg>
#include <cstdio>
#include <mutex>
#include "common/platform/ansi_path.h"
#include "common/logging/log_meter.h"
#include "common/logging/log_ring.h"
#include "common/logging/log_record.h"
#include "hook/runtime/ipc_client.h"
#include "hook/metrics/perf_logger.h"
#include "hook/metrics/system_metrics.h"
#include "hook/present/present_stage_cost.h"
#include "hook/present/speaking_swapchain.h"
#include "hook/present/vulkan_renderer_policy.h"
#include "hook/vulkan_layer/vulkan_presented_color.h"
#include "layer_participation.h"
#include "layer_main.h"
#include "vulkan_layer.h"
#include "vulkan_presentation_ownership.h"

// Global IPC Client
    // NOLINTNEXTLINE(bugprone-throwing-static-initialization) - static object default construction is non-allocating (members are trivial or empty)
IPCClient g_IPCClient;
// Shared globals needed by system_metrics.cpp and other common files
IPCClient* g_IPC = &g_IPCClient;
char g_ProcessName[260] = "CaptureLayer";
// Dummy config to satisfy EarlyLog if it checks g_LocalConfig (though our shim
// doesn't) Actually system_metrics uses EarlyLog which we redirect. But does
// system_metrics use g_LocalConfig directly? No, it uses EarlyLog.

#include "hook/runtime/hook_common.h"  // For definitions if needed
// Define globals from hook_common.h that we are missing because we don't link
// hook_common.cpp
std::atomic<bool> g_ShuttingDown{false};
// g_GraphicsOverridesActive is definition in hook_common.cpp, but do we need
// it? Only if we use GetActiveGraphicsConfig. Overlay.cpp doesn't uses it.

// Log shims moved to layer_bridge.cpp

// Initialize layer IPC
namespace {
HANDLE g_LayerReactivateEvent = nullptr;
HANDLE g_LayerHostStoppingEvent = nullptr;
HANDLE g_LayerDormantEvent = nullptr;
}

static void RefreshLayerProcessName() {
    ce::vulkan_layer_participation::GetCurrentProcessBaseName(g_ProcessName, sizeof(g_ProcessName));
}

bool LayerIPC_IsProcessEligibleByCurrentHost(DWORD* inheritedParentPid) {
    if (inheritedParentPid)
        *inheritedParentPid = 0;
    RefreshLayerProcessName();

    HANDLE discovery = OpenFileMappingW(FILE_MAP_READ, FALSE, SHARED_MEM_DISCOVERY);
    if (!discovery)
        return false;
    auto* info = static_cast<DiscoveryInfo*>(MapViewOfFile(discovery, FILE_MAP_READ, 0, 0, sizeof(DiscoveryInfo)));
    // A host that appeared after this layer loaded may be an incompatible build;
    // that is exactly the late-injection wake path, so report it from here too.
    LayerReportIncompatibleDiscovery(info);
    const auto eligibility = ce::vulkan_layer_participation::EvaluateHostEligibility(info, g_ProcessName);
    if (inheritedParentPid)
        *inheritedParentPid = eligibility.inheritedParentPid;
    if (info)
        UnmapViewOfFile(info);
    CloseHandle(discovery);
    return eligibility.eligible;
}

// Clear the inherited-renderer claim only when this process is still the
// renderer it names. The claim is one packed value, so the compare-exchange
// cannot race a newer publisher into a half-cleared state.
static void ReleaseInheritedRendererClaim(SharedMemoryLayout* sharedMemory) {
    if (!sharedMemory)
        return;
    uint64_t claim = sharedMemory->runtimeState.inheritedRendererClaim.load(std::memory_order_acquire);
    while (claim != 0 && ce::inherited_renderer::RendererPid(claim) == GetCurrentProcessId()) {
        if (sharedMemory->runtimeState.inheritedRendererClaim.compare_exchange_weak(
                claim, 0, std::memory_order_acq_rel, std::memory_order_acquire)) {
            return;
        }
    }
}

static void ReleaseVulkanLayerClaim(SharedMemoryLayout* sharedMemory) {
    if (sharedMemory)
        sharedMemory->runtimeState.ReleaseVulkanLayerClaim(GetCurrentProcessId());
}

namespace {
std::mutex g_presentationMutex;
ce::vulkan_presentation::Ownership<VkSwapchainKHR> g_presentationOwnership;
uint32_t g_presentationClientPid = 0;

// Called under g_presentationMutex, also held while the IPC mapping changes host.
void PublishPresentationOwnership(bool active) {
    auto* sharedMemory = g_IPCClient.GetSharedMem();
    if (!sharedMemory)
        return;
    const uint32_t rendererPid = GetCurrentProcessId();
    if (active) {
        const uint64_t previous =
            sharedMemory->runtimeState.PublishVulkanLayerClaim(rendererPid, g_presentationClientPid);
        LayerLog("Vulkan ownership: rendererPid=%lu clientPid=%lu established by swapchain creation/lifetime "
                 "(previous rendererPid=%lu clientPid=%lu)",
                 static_cast<unsigned long>(rendererPid), static_cast<unsigned long>(g_presentationClientPid),
                 static_cast<unsigned long>(ce::vulkan_layer_claim::RendererPid(previous)),
                 static_cast<unsigned long>(ce::vulkan_layer_claim::ClientPid(previous)));
    } else {
        ReleaseVulkanLayerClaim(sharedMemory);
        LayerLog("Vulkan ownership: rendererPid=%lu released (no live swapchain or host disconnected)",
                 static_cast<unsigned long>(rendererPid));
    }
}
}  // namespace

// Whether the connected host's logger may be relied on. The layer logs on the game's threads, where a file Windows is
// slow to write would stop the game.
static std::atomic<bool> g_HostReadsLogs{false};

// Hands the host one line nobody would miss. Once its logger has taken it, the others follow the same way.
static void OfferLogsToHost(SharedMemoryLayout& host) {
    if (!host.GetDebugLogging())
        return;
    SYSTEMTIME now;
    GetLocalTime(&now);
    char line[160];
    const int length = snprintf(line, sizeof(line),
                                "%02u:%02u:%02u.%03u T%04lX p%lu [LOGGING] The host's logger writes this file from here on",
                                now.wHour, now.wMinute, now.wSecond, now.wMilliseconds,
                                static_cast<unsigned long>(GetCurrentThreadId()),
                                static_cast<unsigned long>(GetCurrentProcessId()));
    if (length > 0 && length < static_cast<int>(sizeof(line)))
        ce::logging::TryPushLogRecord(host.logs, "vulkan_layer.log", std::string_view(line, static_cast<size_t>(length)));
    g_HostReadsLogs.store(true, std::memory_order_release);
}

void LayerIPC_BeginSwapchainCreation() {
    std::lock_guard<std::mutex> lock(g_presentationMutex);
    g_presentationOwnership.BeginCreation(PublishPresentationOwnership);
}

void LayerIPC_EndSwapchainCreation(VkSwapchainKHR swapchain, VkSwapchainKHR oldSwapchain) {
    std::lock_guard<std::mutex> lock(g_presentationMutex);
    g_presentationOwnership.CompleteCreation(swapchain, oldSwapchain, PublishPresentationOwnership);
}

void LayerIPC_SwapchainDestroyed(VkSwapchainKHR swapchain) {
    std::lock_guard<std::mutex> lock(g_presentationMutex);
    g_presentationOwnership.Destroyed(swapchain, PublishPresentationOwnership);
}

bool LayerIPC_Init() {
    std::lock_guard<std::mutex> initLock(g_presentationMutex);

    SharedMemoryLayout* current = g_IPCClient.GetSharedMem();
    if (current && !current->GetRequestExit() && g_LayerState.whitelisted.load(std::memory_order_acquire))
        return true;

    g_presentationOwnership.SetConnected(false, PublishPresentationOwnership);
    DWORD inheritedParentPid = 0;
    if (!LayerIPC_IsProcessEligibleByCurrentHost(&inheritedParentPid)) {
        g_LayerState.whitelisted.store(false, std::memory_order_release);
        LayerLog("Layer IPC: Process '%s' is not whitelisted by the published host", g_ProcessName);
        return false;
    }
    if (inheritedParentPid != 0) {
        LayerLog("Layer IPC: Process '%s' inherited Vulkan eligibility from published parent target/source PID %lu",
                 g_ProcessName, inheritedParentPid);
    }

    // Connect to host
    if (current ? g_IPCClient.Reconnect() : g_IPCClient.Connect()) {
        // Before this connection's first line: a layer that logged for an earlier host (or before any)
        // must not keep appending to that session's vulkan_layer.log.
        LayerRebindLogFile();
        SharedMemoryLayout* sharedMemory = g_IPCClient.GetSharedMem();
        const uint64_t hostGeneration = g_LayerHostGeneration.fetch_add(1, std::memory_order_acq_rel) + 1;
        LayerLog("Layer IPC: Connected to Host PID %d", sharedMemory->GetHostPID());
        OfferLogsToHost(*sharedMemory);
        const uint32_t rendererPid = GetCurrentProcessId();
        const uint32_t clientPid = inheritedParentPid != 0 ? inheritedParentPid : rendererPid;
        g_presentationClientPid = clientPid;
        g_presentationOwnership.SetConnected(true, PublishPresentationOwnership);
        g_LayerState.whitelisted.store(true, std::memory_order_release);
        g_ShuttingDown.store(false, std::memory_order_release);
        LayerLog("Layer IPC: Process '%s' whitelisted. Layer active (generation=%llu).", g_ProcessName,
                 static_cast<unsigned long long>(hostGeneration));

        if (inheritedParentPid != 0) {
            // Publish the client PID alongside our own: the claim suppresses
            // process-local runtime overrides, and it may only ever do so for
            // the client whose eligibility we just inherited. Every other
            // process - including the next game in this CE session, which can
            // still see this claim because a terminated renderer never reaches
            // the clear below - must remain free to apply its own.
            sharedMemory->runtimeState.inheritedRendererClaim.store(
                ce::inherited_renderer::MakeClaim(GetCurrentProcessId(),
                                                  static_cast<uint32_t>(inheritedParentPid)),
                std::memory_order_release);
            LayerLog("Inherited renderer: published exact runtime-override PID %lu for client PID %lu",
                     static_cast<unsigned long>(GetCurrentProcessId()),
                     static_cast<unsigned long>(inheritedParentPid));
            if (LayerBootstrapInheritedRendererHook() == InheritedRendererBootstrap::HookUnavailable) {
                // No hook in this renderer means nothing here will ever apply the
                // profile's runtime overrides. The claim exists so exactly one
                // process of the tree does, so keeping it would leave the client
                // standing down for a renderer that cannot take over. Withdrawing
                // it hands the overrides back to the client (fail-open).
                ReleaseInheritedRendererClaim(sharedMemory);
                LayerLog("Inherited renderer: withdrew the runtime-override claim for client PID %lu because "
                         "this renderer could not load the CaptureEngine hook",
                         static_cast<unsigned long>(inheritedParentPid));
            }
        }

        // Update graphics config from shared memory
        VulkanLayerState::Get().UpdateFromSharedMemory(&g_IPCClient);

        // Initialize performance logging if debug logging is enabled
        if (g_IPCClient.GetSharedMem()->GetDebugLogging()) {
            // Use logsPath from DiscoveryInfo (set by captureengine)
            char logPath[MAX_PATH] = {0};
            bool pathFound = false;

            HANDLE hDisc = OpenFileMappingW(FILE_MAP_READ, FALSE, SHARED_MEM_DISCOVERY);
            if (hDisc) {
                DiscoveryInfo* pDisc = (DiscoveryInfo*)MapViewOfFile(hDisc, FILE_MAP_READ, 0, 0, sizeof(DiscoveryInfo));
                if (ValidateDiscoveryInfo(pDisc) && pDisc->logsPath[0] != '\0') {
                    CreateDirectoryA(pDisc->logsPath, nullptr);
                    snprintf(logPath, sizeof(logPath), "%s\\perf_metrics_%lu.csv", pDisc->logsPath,
                             GetCurrentProcessId());
                    pathFound = true;
                    LayerLog("Using logsPath from discovery: %s", pDisc->logsPath);
                }
                if (pDisc)
                    UnmapViewOfFile(pDisc);
                CloseHandle(hDisc);
            }

            // Fallback to game directory if discovery path not available
            if (!pathFound) {
                // A game folder outside the code page came back '?'-mangled
                // from GetModuleFileNameA; derive it in UTF-16 instead.
                const std::string gameDir = ce::ansi_path::ModuleDirectoryAnsi(nullptr);
                if (!gameDir.empty()) {
                    char logsDir[MAX_PATH];
                    snprintf(logsDir, sizeof(logsDir), "%s\\logs", gameDir.c_str());
                    CreateDirectoryA(logsDir, nullptr);
                    snprintf(logPath, sizeof(logPath), "%s\\perf_metrics_%lu.csv", logsDir, GetCurrentProcessId());
                    LayerLog("[Hook] PerfLogger: Using fallback logs path: %s", logsDir);
                }
            }

            if (logPath[0] != '\0') {
                PerfLogger::Get().Init(logPath, true);
            }
        }

        return true;
    }

    LayerLog("Layer IPC: Failed to connect to host. Layer dormant.");
    return false;
}

// Shutdown layer IPC
void LayerIPC_Shutdown() {
    g_HostReadsLogs.store(false, std::memory_order_release);
    std::lock_guard<std::mutex> lock(g_presentationMutex);
    g_presentationOwnership.SetConnected(false, PublishPresentationOwnership);
    ReleaseVulkanLayerClaim(g_IPCClient.GetSharedMem());
    ReleaseInheritedRendererClaim(g_IPCClient.GetSharedMem());
    g_IPCClient.Disconnect();
    LayerLog("Layer IPC: Shutdown");
}

// Check if IPC is connected
bool LayerIPC_IsConnected() {
    return g_IPCClient.GetSharedMem() != nullptr;
}

bool LayerIPC_PushLogLine(const char* line, size_t length) {
    SharedMemoryLayout* sharedMemory = g_IPCClient.GetSharedMem();
    return sharedMemory && g_HostReadsLogs.load(std::memory_order_acquire) &&
           ce::logging::HasLogConsumer(sharedMemory->logs) &&
           ce::logging::TryPushLogRecord(sharedMemory->logs, "vulkan_layer.log", std::string_view(line, length)) ==
               ce::logging::LogRingPush::Published;
}

namespace {

uint32_t GetAdvertisedHostPid() {
    uint32_t hostPid = 0;
    HANDLE discovery = OpenFileMappingW(FILE_MAP_READ, FALSE, SHARED_MEM_DISCOVERY);
    if (!discovery)
        return 0;
    auto* info = static_cast<DiscoveryInfo*>(MapViewOfFile(discovery, FILE_MAP_READ, 0, 0, sizeof(DiscoveryInfo)));
    if (ValidateDiscoveryInfo(info))
        hostPid = info->GetInjectPid();
    if (info)
        UnmapViewOfFile(info);
    CloseHandle(discovery);
    return hostPid;
}

void SetLayerDormant(const char* reason) {
    g_HostReadsLogs.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(g_presentationMutex);
        g_presentationOwnership.SetConnected(false, PublishPresentationOwnership);
        g_ShuttingDown.store(true, std::memory_order_release);
        g_LayerState.whitelisted.store(false, std::memory_order_release);
        if (SharedMemoryLayout* sharedMemory = g_IPCClient.GetSharedMem()) {
            ReleaseVulkanLayerClaim(sharedMemory);
            ReleaseInheritedRendererClaim(sharedMemory);
        }
        if (g_LayerDormantEvent)
            SetEvent(g_LayerDormantEvent);
        LayerLog("[InjectLifecycle] Vulkan layer dormant (%s)", reason ? reason : "host unavailable");
    }
    // The lifecycle thread waits without a timeout from here on, so writing rows returns to the frame.
    PerfLogger::Get().StopService();
}

bool TryReactivateLayer() {
    // Consume this generation before inspecting discovery so a newer host's
    // concurrent signal remains set for the next attempt.
    if (g_LayerReactivateEvent)
        ResetEvent(g_LayerReactivateEvent);
    if (!LayerIPC_Init())
        return false;
    if (g_LayerDormantEvent)
        ResetEvent(g_LayerDormantEvent);
    // Its loop parked while the layer was dormant; the overlay of an existing device never starts it again.
    SystemMetricsCollector::Get().ResumeAfterHostReconnect();
    SharedMemoryLayout* sharedMemory = g_IPCClient.GetSharedMem();
    LayerLog("[InjectLifecycle] Vulkan layer reactivated for host PID %u",
             sharedMemory ? sharedMemory->GetHostPID() : 0);
    return true;
}

DWORD WINAPI LayerHostLifecycleThread(LPVOID) {
    for (;;) {
        if (g_LayerState.whitelisted.load(std::memory_order_acquire)) {
            SharedMemoryLayout* sharedMemory = g_IPCClient.GetSharedMem();
            const uint32_t hostPid = sharedMemory ? sharedMemory->GetHostPID() : 0;
            HANDLE hostProcess = hostPid ? OpenProcess(SYNCHRONIZE, FALSE, hostPid) : nullptr;
            if (!hostProcess) {
                SetLayerDormant(hostPid ? "host process inaccessible" : "host identity unavailable");
            } else {
                HANDLE waits[3] = {};
                DWORD count = 0;
                DWORD hostStopIndex = MAXDWORD;
                DWORD hostProcessIndex = MAXDWORD;
                DWORD reactivateIndex = MAXDWORD;
                if (g_LayerHostStoppingEvent) {
                    hostStopIndex = count;
                    waits[count++] = g_LayerHostStoppingEvent;
                }
                hostProcessIndex = count;
                waits[count++] = hostProcess;
                if (g_LayerReactivateEvent) {
                    reactivateIndex = count;
                    waits[count++] = g_LayerReactivateEvent;
                }
                // This thread also writes the perf CSV's queued rows while the layer is live, so the
                // presenting thread only queues them. Every wake also covers a host signal.
                static constexpr DWORD kPerfServiceIntervalMs = 100;
                DWORD wait = WAIT_FAILED;
                do {
                    PerfLogger::Get().Service();
                    ce::present_stage_cost::ReportPresentStageCostIfDue();
                    wait = count ? WaitForMultipleObjects(count, waits, FALSE, kPerfServiceIntervalMs) : WAIT_FAILED;
                } while (wait == WAIT_TIMEOUT);
                const DWORD signaledIndex = wait >= WAIT_OBJECT_0 && wait < WAIT_OBJECT_0 + count
                                                ? wait - WAIT_OBJECT_0
                                                : MAXDWORD;
                const bool hostDied = signaledIndex == hostProcessIndex;
                CloseHandle(hostProcess);

                if (signaledIndex == reactivateIndex && GetAdvertisedHostPid() == hostPid) {
                    // The injector signals before a newly loaded hook can connect.
                    // If this layer was already active for that same host, consume
                    // the redundant wakeup without toggling its runtime resources.
                    ResetEvent(g_LayerReactivateEvent);
                    continue;
                }

                const char* reason = hostDied                           ? "host process exited"
                                     : signaledIndex == reactivateIndex ? "replacement host signaled"
                                     : signaledIndex == hostStopIndex   ? "host requested shutdown"
                                                                        : "host wait failed";
                SetLayerDormant(reason);
                if ((hostDied || signaledIndex == reactivateIndex) && TryReactivateLayer())
                    continue;
            }
        }

        if (!g_LayerReactivateEvent || WaitForSingleObject(g_LayerReactivateEvent, INFINITE) != WAIT_OBJECT_0)
            return 0;
        if (TryReactivateLayer())
            continue;

        // The wakeup was reset before this attempt. A later target signal can
        // now retry a transient mapping/whitelist race without waiting for the
        // currently advertised host process to terminate.
        LayerLog("[InjectLifecycle] Vulkan reactivation unavailable; waiting for the next target signal");
    }
}

}  // namespace

void LayerIPC_StartHostLifecycleWatcher() {
    static std::atomic<bool> started{false};
    if (started.exchange(true, std::memory_order_acq_rel))
        return;
    wchar_t eventName[64] = {};
    GenerateInjectHostStoppingEventName(eventName, _countof(eventName));
    g_LayerHostStoppingEvent = CreateEventW(nullptr, TRUE, FALSE, eventName);
    GenerateVulkanReactivateEventName(eventName, _countof(eventName), GetCurrentProcessId());
    g_LayerReactivateEvent = CreateEventW(nullptr, TRUE, FALSE, eventName);
    GenerateVulkanDormantEventName(eventName, _countof(eventName), GetCurrentProcessId());
    g_LayerDormantEvent = CreateEventW(nullptr, TRUE, FALSE, eventName);
    if (g_LayerState.whitelisted.load(std::memory_order_acquire)) {
        // A late-injection signal can predate this watcher. The already-live IPC
        // connection consumed that generation; do not reuse it when this host
        // subsequently requests deactivation.
        if (g_LayerReactivateEvent)
            ResetEvent(g_LayerReactivateEvent);
        if (g_LayerDormantEvent)
            ResetEvent(g_LayerDormantEvent);
    }

    HANDLE thread = CreateThread(nullptr, 0, LayerHostLifecycleThread, nullptr, 0, nullptr);
    if (thread)
        CloseHandle(thread);
    else
        LayerLog("[InjectLifecycle] Failed to start Vulkan host watcher (error=%lu)", GetLastError());
}

// Global texture count
static uint32_t g_PublishedTextureCount = 2;
// Stamped on every published frame; see SharedMemoryLayout::BeginTransportGeneration.
static std::atomic<uint32_t> g_TransportGeneration{0};

static void LogFrameRingFull(uint32_t writeIndex, uint32_t readIndex) {
    static std::atomic<uint32_t> fullCount{0};
    const uint32_t count = fullCount.fetch_add(1, std::memory_order_relaxed) + 1;
    if (count <= 4 || count % 1000u == 0u) {
        LayerLog("Layer IPC: Frame ring full (w=%u r=%u distance=%u count=%u)", writeIndex, readIndex,
                 static_cast<uint32_t>(writeIndex - readIndex), count);
    }
}

static void LogPublishedFrame(uint32_t writeIndex, uint32_t readIndex, int32_t textureIndex, uint64_t fenceValue) {
    if (writeIndex <= 3 || writeIndex % 10000u == 0u) {
        LayerLog("Layer IPC: Published capture frame (w=%u r=%u texture=%d fence=%llu)", writeIndex, readIndex,
                 textureIndex, static_cast<unsigned long long>(fenceValue));
    }
}

void LayerIPC_BeginTransportGeneration() {
    auto* mem = g_IPCClient.GetSharedMem();
    if (!mem)
        return;
    // Must be visible before the handles it covers: a re-created texture or
    // fence can reuse the numeric value of one that was just closed.
    const uint32_t generation = mem->BeginTransportGeneration(GetCurrentProcessId());
    g_TransportGeneration.store(generation, std::memory_order_release);
    LayerLog("Layer IPC: Began shared transport generation %u", generation);
}

// Update shared texture handles (called when swapchain created)
void LayerIPC_SetTextures(const HANDLE* handles, uint32_t count, uint32_t width, uint32_t height, uint32_t format) {
    auto* mem = g_IPCClient.GetSharedMem();
    if (!mem)
        return;
    LayerIPC_BeginTransportGeneration();

    g_PublishedTextureCount = (count > 0 && count <= SHARED_TEXTURE_SLOT_COUNT) ? count : 2;

    // Write metadata
    mem->SetWidth(width);
    mem->SetHeight(height);
    mem->SetFormat(format);

    // Write handles up to the shared-memory layout limit.
    uint32_t maxHandles = SHARED_TEXTURE_SLOT_COUNT;
    for (uint32_t i = 0; i < count && i < maxHandles; i++) {
        // NOLINTNEXTLINE(bugprone-narrowing-conversions) - intentional narrowing; value is range-bounded by the surrounding API/geometry contract
        mem->SetSharedHandle(i, (uint64_t)handles[i]);
        LayerLog("Layer IPC: Wrote handle %d = %p to shared memory", i, handles[i]);
    }

    // Memory fence: ensure handles are written before encoder sees them
    std::atomic_thread_fence(std::memory_order_seq_cst);

    LayerLog("Layer IPC: Published %d textures (%dx%d)", count, width, height);
}

// Update frame timing (called each present)
void LayerIPC_UpdateFrameTiming(uint64_t frameCount, float fps, float avgFps) {
    auto* mem = g_IPCClient.GetSharedMem();
    if (!mem)
        return;

    // Update runtime state directly (atomics)
    // mem->runtimeState.currentFPS.store(fps, std::memory_order_relaxed); //
    // Missing in CaptureState? Wait, CaptureState has currentFPS (atomic double).
    mem->runtimeState.currentFPS.store(fps, std::memory_order_relaxed);
    mem->runtimeState.gameFPS.store(avgFps, std::memory_order_relaxed);
}

// Check if overlay should be shown
bool LayerIPC_ShouldShowOverlay() {
    auto* mem = g_IPCClient.GetSharedMem();
    if (!mem)
        return true;
    return mem->ReadOverlayConfig().showOverlay;
}

// Check if capture is requested
bool LayerIPC_IsCaptureRequested() {
    auto* mem = g_IPCClient.GetSharedMem();
    if (!mem)
        return false;
    return mem->runtimeState.IsInjectVideoCaptureRequested();
}

// Set capture active status
void LayerIPC_SetCaptureActive(bool active) {
    auto* mem = g_IPCClient.GetSharedMem();
    if (!mem)
        return;
    // ...
}

// Set overlay active status
void LayerIPC_SetOverlayActive(bool active) {
    auto* mem = g_IPCClient.GetSharedMem();
    if (!mem)
        return;
    mem->runtimeState.SetVulkanOverlayActive(GetCurrentProcessId(), active);
}

void LayerIPC_SetLUID(int32_t low, int32_t high) {
    auto* mem = g_IPCClient.GetSharedMem();
    if (!mem)
        return;

    const uint32_t publisherPid = GetCurrentProcessId();
    const bool changed = mem->GetLuidLowPart() != low || mem->GetLuidHighPart() != high ||
                         mem->GetLuidSourcePid() != publisherPid;
    mem->SetLuidLowPart(low);
    mem->SetLuidHighPart(high);
    mem->SetLuidSourcePid(publisherPid);
    if (changed) {
        LayerLog("Layer IPC: Published renderer LUID %08x:%08x (publisherPid=%u profileSourcePid=%u)",
                 static_cast<uint32_t>(high), static_cast<uint32_t>(low), publisherPid, mem->GetSourcePid());
    }
}

void LayerIPC_ReportPresentedColor(uint64_t swapchain, uint64_t pixels, PresentedColor presents) {
    static ce::SpeakingSwapchain s_speaker;
    static ce::vulkan_presented_color::Reporter s_reporter;
    static std::atomic<uint64_t> s_present{0};  // the layer reports once per present
    auto* mem = g_IPCClient.GetSharedMem();
    if (!mem || !s_speaker.Speaks(swapchain, pixels, [] { return ++s_present; }))
        return;
    const uint32_t pid = GetCurrentProcessId();
    const PresentedColor entry = mem->PresentedColors().Of(pid);
    if (!s_reporter.ShouldReport(presents, entry))
        return;
    const bool taken = mem->PresentedColors().Report(pid, presents);
    static ce::log_meter::ChangeGate s_gate;
    if (const auto verdict = s_gate.Observe(ce::log_meter::FieldKey(swapchain, presents, entry, taken))) {
        LayerLog("Layer IPC: Presented color %s reported (was %s, swapchain=0x%llx taken=%d profileSourcePid=%u)%s",
                 PresentedColorName(presents), PresentedColorName(entry), static_cast<unsigned long long>(swapchain),
                 taken ? 1 : 0, mem->GetSourcePid(), ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
    }
}

uint32_t LayerIPC_ReplacingTransportGeneration() {
    const auto* mem = g_IPCClient.GetSharedMem();
    const uint32_t own = g_TransportGeneration.load(std::memory_order_acquire);
    return mem && mem->TransportReplacedByAnother(GetCurrentProcessId(), own) ? mem->GetTransportGeneration() : 0;
}

uint32_t LayerIPC_GetWriteIndex() {
    auto* mem = g_IPCClient.GetSharedMem();
    if (!mem)
        return 0;
    return mem->frameRing.writeIndex.load(std::memory_order_acquire);  // Use frameRing
}

void LayerIPC_IncrementWriteIndex(uint64_t timestamp) {
    auto* mem = g_IPCClient.GetSharedMem();
    if (!mem)
        return;

    // Update timestamp for the current slot
    auto& ring = mem->frameRing;
    // CRITICAL FIX: Use acquire ordering to see consumer's readIndex updates
    uint32_t wIdx = ring.writeIndex.load(std::memory_order_acquire);
    uint32_t rIdx = ring.readIndex.load(std::memory_order_acquire);
    if ((uint32_t)(wIdx - rIdx) >= (uint32_t)FRAME_RING_SIZE) {
        ring.droppedFrames.fetch_add(1, std::memory_order_relaxed);
        mem->runtimeState.injectProducerMetadataFullDrops.fetch_add(1, std::memory_order_relaxed);
        LogFrameRingFull(wIdx, rIdx);
        return;
    }
    const bool ringWasEmpty = wIdx == mem->frameRing.ingestIndex.load(std::memory_order_acquire);

    uint32_t slot = wIdx % FRAME_RING_SIZE;
    if (slot < FRAME_RING_SIZE) {
        ring.slots[slot].timestamp = (int64_t)timestamp;
        ring.slots[slot].displayTimingSequence = 0;
        ring.slots[slot].frameIndex = wIdx;
        // NOLINTNEXTLINE(bugprone-narrowing-conversions) - intentional narrowing; value is range-bounded by the surrounding API/geometry contract
        ring.slots[slot].textureIndex = wIdx % g_PublishedTextureCount;  // Use tracked count
        ring.slots[slot].sourcePid = GetCurrentProcessId();
        ring.slots[slot].fenceValue = 0;
        ring.slots[slot].captureFlags = mem->PresentedColorCaptureFlag(GetCurrentProcessId());
        ring.slots[slot].displayTimingGeneration = 0;
        ring.slots[slot].transportGeneration = g_TransportGeneration.load(std::memory_order_acquire);
        ring.slots[slot].valid.store(1, std::memory_order_release);
    }

    // Increment write index to signal new frame
    ring.writeIndex.store(wIdx + 1, std::memory_order_release);
    LogPublishedFrame(wIdx + 1, rIdx, static_cast<int32_t>(ring.slots[slot].textureIndex), 0);
    if (ringWasEmpty) {
        g_IPCClient.SignalInjectFrameReady();
    }
}

// Get pointer to the ShmemBuffer for CPU staging
void* LayerIPC_GetShmemBuffer() {
    return g_IPCClient.GetShmem();
}

// Set dimensions for SHMEM mode (updates SharedMemoryLayout)
void LayerIPC_SetShmemDimensions(uint32_t width, uint32_t height, uint32_t format) {
    auto* mem = g_IPCClient.GetSharedMem();
    if (!mem)
        return;

    mem->SetWidth(width);
    mem->SetHeight(height);
    mem->SetFormat(format);
    LayerLog("Layer IPC: Set SHMEM dimensions %ux%u format=%u", width, height, format);
}

void LayerIPC_SetFence(HANDLE fenceHandle) {
    auto* mem = g_IPCClient.GetSharedMem();
    if (!mem)
        return;
    LayerIPC_BeginTransportGeneration();
    mem->SetFenceShareHandle((uint64_t)fenceHandle);
    LayerLog("Layer IPC: Set Fence Handle %p", fenceHandle);
}

// Signal frame ready for SHMEM mode (textureIndex >= 100)
void LayerIPC_SignalFrameReady(int32_t textureIndex, uint64_t fenceValue, int64_t timestampQpc,
                               const FrameCaptureMetadata* metadata) {
    auto* mem = g_IPCClient.GetSharedMem();
    if (!mem)
        return;

    auto& ring = mem->frameRing;
    // CRITICAL FIX: Use acquire ordering to see consumer's readIndex updates
    uint32_t wIdx = ring.writeIndex.load(std::memory_order_acquire);
    uint32_t rIdx = ring.readIndex.load(std::memory_order_acquire);

    // Check if ring buffer has space
    if ((uint32_t)(wIdx - rIdx) >= (uint32_t)FRAME_RING_SIZE) {
        ring.droppedFrames.fetch_add(1, std::memory_order_relaxed);
        mem->runtimeState.injectProducerMetadataFullDrops.fetch_add(1, std::memory_order_relaxed);
        LogFrameRingFull(wIdx, rIdx);
        return;
    }
    const bool ringWasEmpty = wIdx == mem->frameRing.ingestIndex.load(std::memory_order_acquire);

    uint32_t slot = wIdx % FRAME_RING_SIZE;

    if (timestampQpc <= 0) {
        LARGE_INTEGER qpc;
        QueryPerformanceCounter(&qpc);
        timestampQpc = qpc.QuadPart;
    }

    ring.slots[slot].timestamp = timestampQpc;
    ring.slots[slot].displayTimingSequence = metadata ? metadata->displayTimingSequence : 0;
    ring.slots[slot].frameIndex = wIdx;
    ring.slots[slot].textureIndex = textureIndex;  // >= 100 indicates SHMEM mode
    ring.slots[slot].sourcePid = GetCurrentProcessId();
    ring.slots[slot].fenceValue = fenceValue;
    ring.slots[slot].captureFlags =
        (metadata ? metadata->captureFlags : 0u) | mem->PresentedColorCaptureFlag(GetCurrentProcessId());
    ring.slots[slot].displayTimingGeneration = metadata ? metadata->displayTimingGeneration : 0;
    ring.slots[slot].transportGeneration = g_TransportGeneration.load(std::memory_order_acquire);
    ring.slots[slot].valid.store(1, std::memory_order_release);

    ring.writeIndex.store(wIdx + 1, std::memory_order_release);
    LogPublishedFrame(wIdx + 1, rIdx, textureIndex, fenceValue);
    if (ringWasEmpty) {
        g_IPCClient.SignalInjectFrameReady();
    }
}

// IPC Logging implementation
// Replicates hook_common.cpp LogToFileAtomic/HookLog logic but purely over IPC
void LayerIPC_Log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void LayerIPC_Log(const char* fmt, ...) {
    if (!g_IPCClient.GetSharedMem())
        return;

    auto* mem = g_IPCClient.GetSharedMem();
    if (!mem->GetDebugLogging())
        return;  // Hook respects debug flag

    static char s_formatBuffer[4096];
    static char s_lineBuffer[8192];
    static std::mutex s_logMutex;

    std::lock_guard<std::mutex> lock(s_logMutex);

    va_list args;
    va_start(args, fmt);
    int len_buf = vsnprintf(s_formatBuffer, sizeof(s_formatBuffer), fmt, args);
    va_end(args);

    if (len_buf < 0)
        len_buf = 0;

    SYSTEMTIME st;
    GetLocalTime(&st);
    DWORD tid = GetCurrentThreadId();

    int len = snprintf(s_lineBuffer, sizeof(s_lineBuffer), "%02d:%02d:%02d.%03d T%04lX p%lu %s", st.wHour,
                       st.wMinute, st.wSecond, st.wMilliseconds, (unsigned long)tid,
                       static_cast<unsigned long>(GetCurrentProcessId()), s_formatBuffer);

    if (len > 0) {
        static uint32_t fallbackFailures = 0;
        char failureRecord[160] = {};
        if (fallbackFailures) {
            snprintf(failureRecord, sizeof(failureRecord),
                     "%02d:%02d:%02d.%03d T%04lX p%lu [LOGGING] %u record(s) lost after file fallback failure",
                     st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, (unsigned long)tid,
                     (unsigned long)GetCurrentProcessId(), fallbackFailures);
            if (ce::logging::TryPushLogRecord(mem->logs, "vulkan-layer.log", failureRecord) ==
                ce::logging::LogRingPush::Published) fallbackFailures = 0;
        }
        if (ce::logging::TryPushLogRecord(mem->logs, "vulkan-layer.log", s_lineBuffer) ==
            ce::logging::LogRingPush::Published) return;

        // Full/oversized records keep the same destination and go through one
        // independent append, rather than vanishing or losing their suffix.
        char path[MAX_PATH] = {};
        HANDLE discovery = OpenFileMappingW(FILE_MAP_READ, FALSE, SHARED_MEM_DISCOVERY);
        if (discovery) {
            auto* info = static_cast<DiscoveryInfo*>(MapViewOfFile(discovery, FILE_MAP_READ, 0, 0, sizeof(DiscoveryInfo)));
            if (ValidateDiscoveryInfo(info) && info->logsPath[0]) {
                const int pathLength = snprintf(path, sizeof(path), "%.*s\\vulkan-layer.log",
                                                 static_cast<int>(sizeof(info->logsPath)), info->logsPath);
                if (pathLength <= 0 || pathLength >= static_cast<int>(sizeof(path))) path[0] = '\0';
            }
            if (info) UnmapViewOfFile(info);
            CloseHandle(discovery);
        }
        HANDLE file = path[0] ? CreateFileA(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr) : INVALID_HANDLE_VALUE;
        if (file == INVALID_HANDLE_VALUE) { ++fallbackFailures; return; }
        if (fallbackFailures && ce::logging::AppendLogRecord(file, failureRecord)) fallbackFailures = 0;
        if (!ce::logging::AppendLogRecord(file, s_lineBuffer)) ++fallbackFailures;
        CloseHandle(file);
    }
}
