#include "sensor_service.h"
#include <windows.h>
#include <tlhelp32.h>
#include <algorithm>
#include <atomic>
#include <map>
#include <memory>
#include <string_view>
#include <vector>
#include "common/logging/logging.h"
#include "common/ipc/shared_defs.h"
#include "common/platform/strict_integer_parse.h"
#include "captureengine/app/host_metrics.h"  // Reuse existing logic for native sensors
#include "captureengine/display_timing/display_timing_service.h"
#include "common/graphics/fg_cost_probe_mask.h"
#include "common/ipc/sensor_read_times.h"

namespace {
// Resolved once: the probe mask is a process-lifetime diagnostic switch, and a
// consumer that appeared or vanished mid-session would make its own measurement
// unreadable.
bool DisplayTimingSuppressedByCostProbe() {
    static const bool suppressed = [] {
        char buffer[16] = {};
        const DWORD length = GetEnvironmentVariableA("CE_FG_COST_PROBE", buffer, sizeof(buffer));
        const uint32_t mask = length > 0 && length < sizeof(buffer) ? ce::fg_cost_probe::ParseMask(buffer) : 0;
        const bool off = (mask & ce::fg_cost_probe::kDisplayTimingEtwOff) != 0;
        if (off) {
            LogInfo("[DisplayTiming] SUPPRESSED by CE_FG_COST_PROBE=0x%X - no screen-change ETW session is started. "
                    "This removes the display-change frame-time source and every present-to-display measurement; "
                    "it is a diagnostic configuration, not a supported one",
                    mask);
        }
        return off;
    }();
    return suppressed;
}
}  // namespace
#include "captureengine/display_timing/display_timing_policy.h"
#include "native_sensors.h"
#include "sensor_idle_policy.h"
#include "sensor_plugin.h"

struct SensorSession {
    HANDLE hMap;
    SharedMemoryLayout* shm;
    int64_t cachedLuid = 0;  // Cache valid LUID once discovered
    uint32_t lastSourcePid = 0;
    int64_t lastEffectiveLuid = 0;
    uint32_t lastLuidPublisherPid = 0;
    uint32_t lastLuidPublisherParentPid = 0;
    bool lastLuidPublisherEligible = false;
    bool lastSourceWasScreenGrab = false;
    uint32_t updatesSinceSummary = 0;
    uint64_t lastSummaryTickMs = 0;
    bool loggedInitialSummary = false;
};

// `processFound` distinguishes "the process is gone" from "the snapshot did not
// answer", which a parent PID of 0 alone cannot. Callers that reap state on a
// dead process must not act on a failed snapshot; it stays true in that case.
static uint32_t QueryDirectParentProcessId(uint32_t processId, bool* processFound = nullptr) {
    if (processFound)
        *processFound = true;
    if (processId == 0)
        return 0;

    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE)
        return 0;

    uint32_t parentProcessId = 0;
    bool found = false;
    PROCESSENTRY32W entry = {};
    entry.dwSize = sizeof(entry);
    if (Process32FirstW(snapshot, &entry)) {
        do {
            if (entry.th32ProcessID == processId) {
                parentProcessId = entry.th32ParentProcessID;
                found = true;
                break;
            }
        } while (Process32NextW(snapshot, &entry));
        if (processFound)
            *processFound = found;
    }
    CloseHandle(snapshot);
    return parentProcessId;
}

static void ResetGpuTelemetryForSource(SharedMemoryLayout* shm, uint32_t sourcePid) {
    if (!shm)
        return;
    auto& metrics = shm->systemMetrics;
    metrics.publicationSequence.fetch_add(1, std::memory_order_acq_rel);
    metrics.validityMask.store(0, std::memory_order_release);
    metrics.gpuUsage.store(0.0f, std::memory_order_relaxed);
    metrics.vramUsage.store(0.0f, std::memory_order_relaxed);
    metrics.vramTotal.store(0, std::memory_order_relaxed);
    metrics.cpuTemperatureC.store(0.0f, std::memory_order_relaxed);
    metrics.gpuTemperatureC.store(0.0f, std::memory_order_relaxed);
    metrics.cpuPackagePowerW.store(0.0f, std::memory_order_relaxed);
    metrics.gpuPackagePowerW.store(0.0f, std::memory_order_relaxed);
    metrics.gpuFanRpm.store(0.0f, std::memory_order_relaxed);
    metrics.cpuMaxCoreClockMhz.store(0.0f, std::memory_order_relaxed);
    metrics.gpuHotspotTemperatureC.store(0.0f, std::memory_order_relaxed);
    metrics.gpuMemoryTemperatureC.store(0.0f, std::memory_order_relaxed);
    metrics.adapterLuidLow.store(0, std::memory_order_relaxed);
    metrics.adapterLuidHigh.store(0, std::memory_order_relaxed);
    metrics.adapterSource.store(SYSTEM_METRICS_ADAPTER_UNAVAILABLE, std::memory_order_relaxed);
    metrics.sourcePid.store(sourcePid, std::memory_order_release);
    metrics.publicationSequence.fetch_add(1, std::memory_order_release);
}

int SensorProcessMain(const AppConfig& config) {
    Log_SetLevel(config.logLevel);
    LogInfo("[Sensors] Dedicated sensor service started");

    // Handle Windows shutdown/logoff when controller may already be gone
    static std::atomic<bool> g_SensorRunning{true};
    SetConsoleCtrlHandler(
        [](DWORD ctrlType) -> BOOL {
            if (ctrlType == CTRL_C_EVENT || ctrlType == CTRL_BREAK_EVENT || ctrlType == CTRL_CLOSE_EVENT ||
                ctrlType == CTRL_LOGOFF_EVENT || ctrlType == CTRL_SHUTDOWN_EVENT) {
                g_SensorRunning.store(false, std::memory_order_release);
                return TRUE;
            }
            return FALSE;
        },
        TRUE);

    // Parse controller PID from command line for shutdown signaling
    uint32_t controllerPid = 0;
    const char* cmdLine = GetCommandLineA();
    const char* pidArg = strstr(cmdLine, "--parent-pid=");
    if (pidArg) {
        const char* value = pidArg + 13;
        const char* end = value;
        while (*end >= '0' && *end <= '9')
            ++end;
        if ((*end == '\0' || *end == ' ' || *end == '\t') &&
            !ce::TryParseUInt32(std::string_view(value, static_cast<size_t>(end - value)), controllerPid)) {
            controllerPid = 0;
        }
    }

    // Create/open shutdown event keyed to controller PID and monitor the
    // controller handle so a hard parent exit cannot orphan this service.
    HANDLE hShutdownEvent = nullptr;
    HANDLE hControllerProcess = nullptr;
    if (controllerPid != 0) {
        wchar_t eventName[64];
        GenerateShutdownEventName(eventName, 64, controllerPid);
        hShutdownEvent = CreateEventW(NULL, TRUE, FALSE, eventName);
        if (!hShutdownEvent) {
            LogError("[Sensors] Cannot create the controller shutdown event (error=%lu)", GetLastError());
            return 1;
        }
        hControllerProcess = OpenProcess(SYNCHRONIZE, FALSE, controllerPid);
        if (!hControllerProcess) {
            LogError("[Sensors] Cannot monitor controller PID %u lifetime (error=%lu)", controllerPid,
                     GetLastError());
            CloseHandle(hShutdownEvent);
            return 1;
        }
    }

    // Cache DiscoveryInfo handle/mapping once, avoid kernel calls per iteration
    HANDLE hDisc = INVALID_HANDLE_VALUE;
    DiscoveryInfo* pDisc = nullptr;
    bool loggedDiscMissing = false;

    std::map<uint32_t, SensorSession> sessions;
    std::unique_ptr<DisplayTimingService> displayTimingService;
    static bool loggedDiscoveryAttempt = false;
    const HardwareSensorsConfig effectiveHardwareSensors = ce::hardware_sensors::WithoutHiddenSensors(
        config.hardwareSensors, config.overlay.showCPU, config.overlay.showGPU);
    // Start native providers and the optional LibreHardwareMonitor bridge lazily only while a target is active,
    // and stop them after the idle retention window so an idle machine pays no sensor polling or bridge memory.
    std::unique_ptr<ce::hardware_sensors::HardwareSensorSources> hardwareSensorPlugin;
    bool hardwareSensorPluginActive = false;
    ce::hardware_sensors::idle_policy::IdleLifecycle sensorLifecycle;
    // How long the reads take, for the web UI's Sensor read times card, which may also ask for them without a game.
    ce::sensor_times::Recorder readTimes;
    ce::sensor_times::Publisher readTimesPublisher(controllerPid != 0 ? controllerPid : GetCurrentProcessId());
    if (!readTimesPublisher.Ready())
        LogWarn("[Sensors] Cannot publish the sensor read times (error=%lu)", GetLastError());
    bool loggedWaitFailure = false;

    SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
    while (g_SensorRunning.load(std::memory_order_acquire)) {
        // 1. Discover new sessions (cached handle, open/map once)
        if (hDisc == INVALID_HANDLE_VALUE) {
            hDisc = OpenFileMappingW(FILE_MAP_READ, FALSE, SHARED_MEM_DISCOVERY);
            if (hDisc) {
                pDisc = (DiscoveryInfo*)MapViewOfFile(hDisc, FILE_MAP_READ, 0, 0, sizeof(DiscoveryInfo));
                if (!pDisc) {
                    CloseHandle(hDisc);
                    hDisc = INVALID_HANDLE_VALUE;
                }
            }
        }
        if (hDisc != INVALID_HANDLE_VALUE && pDisc) {
            if (ValidateDiscoveryInfo(pDisc)) {
                uint32_t pid = pDisc->GetInjectPid();
                if (!loggedDiscoveryAttempt) {
                    LogInfo("[Sensors] Discovery found inject PID %u", pid);
                    loggedDiscoveryAttempt = true;
                }
                if (pid != 0 && sessions.find(pid) == sessions.end()) {
                    wchar_t smName[64];
                    GenerateSharedMemName(smName, 64, pid);
                    HANDLE hSM = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, smName);
                    if (hSM) {
                        SharedMemoryLayout* shm = (SharedMemoryLayout*)MapViewOfFile(hSM, FILE_MAP_ALL_ACCESS, 0, 0,
                                                                                     sizeof(SharedMemoryLayout));
                        if (shm && ValidateSharedMemory(shm)) {
                            LogInfo(
                                "[Sensors] Discovered new session: Inject PID %u, Game "
                                "PID %u, ABI 0x%08X",
                                pid, shm->GetSourcePid(), SHARED_MEMORY_ABI_SIGNATURE);
                            sessions[pid] = {hSM, shm};
                        } else {
                            if (shm) {
                                LogError(
                                    "[Sensors] Rejected incompatible shared memory for PID %u "
                                    "(version=%u size=%u abi=0x%08X)",
                                    pid, shm->GetVersion(), shm->structSize.load(std::memory_order_acquire),
                                    shm->abiSignature.load(std::memory_order_acquire));
                                UnmapViewOfFile(shm);
                            } else {
                                LogError("[Sensors] Failed to map shared memory for PID %u", pid);
                            }
                            CloseHandle(hSM);
                        }
                    } else {
                        LogError("[Sensors] Failed to open shared memory for PID %u: %lu", pid, GetLastError());
                    }
                }
            }
        } else if (!loggedDiscMissing) {
            LogInfo("[Sensors] Waiting for discovery shared memory...");
            loggedDiscMissing = true;
        }

        // 2. Identify active sessions before polling hardware sensors so an idle desktop skips NVML/PDH/bridge work.
        struct ActiveSessionTarget {
            uint32_t injectPid = 0;
            SensorSession* session = nullptr;
            uint32_t sourcePid = 0;
            ScreenGrabTargetSnapshot screenGrabTarget{};
            bool useScreenGrabTarget = false;
        };
        std::vector<ActiveSessionTarget> activeTargets;
        activeTargets.reserve(sessions.size());
        for (auto& [injectPid, s] : sessions) {
            const uint32_t hookSourcePid = s.shm->GetSourcePid();
            ScreenGrabTargetSnapshot screenGrabTarget;
            const bool haveScreenGrabSnapshot = s.shm->runtimeState.ReadScreenGrabTarget(screenGrabTarget);
            const bool useScreenGrabTarget =
                hookSourcePid == 0 && haveScreenGrabSnapshot && screenGrabTarget.active;
            const uint32_t sourcePid = useScreenGrabTarget ? screenGrabTarget.processId : hookSourcePid;
            const bool haveTarget = hookSourcePid != 0 || useScreenGrabTarget;

            // No hooked source yet: skip expensive PDH/DXGI/sensor work while idle, but
            // keep checking shared memory so metrics come online quickly once a game
            // is attached.
            if (!haveTarget) {
                if (s.lastSourcePid != 0 || s.lastSourceWasScreenGrab) {
                    s.cachedLuid = 0;
                    s.lastEffectiveLuid = 0;
                    s.lastSourcePid = 0;
                    s.lastSourceWasScreenGrab = false;
                    s.updatesSinceSummary = 0;
                    s.lastSummaryTickMs = 0;
                    s.loggedInitialSummary = false;
                    ResetGpuTelemetryForSource(s.shm, 0);
                    LogInfo("[Sensors] Session target cleared: injectPid=%u", injectPid);
                }
                continue;
            }
            activeTargets.push_back({injectPid, &s, sourcePid, screenGrabTarget, useScreenGrabTarget});
        }

        const bool anyTargetActive = !activeTargets.empty();
        const bool readTimesWanted = readTimesPublisher.Wanted(GetTickCount64());
        const bool anyHardwareSensorTargetActive =
            readTimesWanted ||
            std::any_of(activeTargets.begin(), activeTargets.end(), [](const ActiveSessionTarget& target) {
                return ce::hardware_sensors::idle_policy::TargetNeedsHardwareSensors(
                    target.sourcePid != 0 && !target.useScreenGrabTarget, target.useScreenGrabTarget);
            });
        switch (sensorLifecycle.Step(anyHardwareSensorTargetActive, GetTickCount64())) {
            case ce::hardware_sensors::idle_policy::LifecycleAction::Start:
                readTimes.Clear();
                hardwareSensorPlugin = std::make_unique<ce::hardware_sensors::HardwareSensorSources>(
                    effectiveHardwareSensors, ce::hardware_sensors::HardwareSensorSources::ProviderFactory{},
                    &readTimes);
                hardwareSensorPluginActive = hardwareSensorPlugin->Start();
                LogInfo("[Sensors] %s; hardware sensor sources started (active=%d)",
                        readTimesWanted ? "Read times wanted" : "Active injected target detected",
                        hardwareSensorPluginActive ? 1 : 0);
                break;
            case ce::hardware_sensors::idle_policy::LifecycleAction::Stop:
                hardwareSensorPlugin.reset();
                hardwareSensorPluginActive = false;
                LogInfo("[Sensors] No active injected target for %llums; stopped idle hardware sensor sources",
                        static_cast<unsigned long long>(sensorLifecycle.RetentionMs()));
                break;
            case ce::hardware_sensors::idle_policy::LifecycleAction::None:
                break;
        }

        ce::hardware_sensors::HardwareSensorSnapshot hardwareSensors;
        if (sensorLifecycle.ShouldSample(anyHardwareSensorTargetActive) && hardwareSensorPlugin) {
            hardwareSensorPlugin->Poll();
            hardwareSensors = hardwareSensorPlugin->GetSnapshot();
        }

        // 3. Poll metrics for all active sessions
        std::vector<DisplayTimingTarget> displayTimingTargets;
        for (const ActiveSessionTarget& active : activeTargets) {
            const uint32_t injectPid = active.injectPid;
            SensorSession& s = *active.session;
            const uint32_t sourcePid = active.sourcePid;
            const ScreenGrabTargetSnapshot& screenGrabTarget = active.screenGrabTarget;
            const bool useScreenGrabTarget = active.useScreenGrabTarget;

            if (sourcePid != s.lastSourcePid || useScreenGrabTarget != s.lastSourceWasScreenGrab) {
                s.cachedLuid = 0;
                s.lastEffectiveLuid = 0;
                s.updatesSinceSummary = 0;
                s.lastSummaryTickMs = GetTickCount64();
                s.loggedInitialSummary = false;
                ResetGpuTelemetryForSource(s.shm, sourcePid);
            }

            // A LUID belongs to this source only when the publishing hook stamped
            // the same process ID or a live direct child renderer. The latter is
            // the split-renderer case: the configured/injected parent remains the
            // profile source while its child owns final Vulkan presentation.
            const uint32_t luidSourcePid = s.shm->GetLuidSourcePid();
            const uint32_t luidSourceParentPid =
                luidSourcePid != 0 && luidSourcePid != sourcePid ? QueryDirectParentProcessId(luidSourcePid) : 0;
            const bool luidPublisherEligible = scan_host::metrics_policy::IsGpuTelemetryPublisherEligible(
                sourcePid, luidSourcePid, luidSourceParentPid);
            const uint64_t vulkanLayerClaim =
                s.shm->runtimeState.vulkanLayerClaim.load(std::memory_order_acquire);
            const uint32_t vulkanRendererPid =
                ce::vulkan_layer_claim::RendererPid(vulkanLayerClaim);
            bool vulkanRendererAlive = true;
            if (vulkanRendererPid != 0 && vulkanRendererPid != sourcePid)
                QueryDirectParentProcessId(vulkanRendererPid, &vulkanRendererAlive);
            if (vulkanRendererPid != 0 && !vulkanRendererAlive &&
                s.shm->runtimeState.ReleaseVulkanLayerClaim(vulkanRendererPid)) {
                LogInfo("[Sensors] Cleared stale Vulkan ownership: rendererPid=%u clientPid=%u",
                        vulkanRendererPid,
                        ce::vulkan_layer_claim::ClientPid(vulkanLayerClaim));
            }
            const uint64_t inheritedRendererClaim =
                s.shm->runtimeState.inheritedRendererClaim.load(std::memory_order_acquire);
            const uint32_t inheritedRendererPid = ce::inherited_renderer::RendererPid(inheritedRendererClaim);
            bool inheritedRendererAlive = true;
            const uint32_t inheritedRendererParentPid =
                inheritedRendererPid != 0 && inheritedRendererPid != sourcePid
                    ? QueryDirectParentProcessId(inheritedRendererPid, &inheritedRendererAlive)
                    : 0;
            // Only the publishing renderer clears its own claim, so a renderer
            // terminated without a layer shutdown would otherwise leave it set
            // for the rest of the session. Reap it here rather than leaving a
            // dead PID for later readers to interpret. Ownership of the
            // process-local DLSS/Streamline overrides is already scoped to the
            // publishing client, so this is hygiene and never the guard.
            if (inheritedRendererPid != 0 && !inheritedRendererAlive) {
                uint64_t staleClaim = inheritedRendererClaim;
                if (s.shm->runtimeState.inheritedRendererClaim.compare_exchange_strong(
                        staleClaim, 0, std::memory_order_acq_rel, std::memory_order_acquire)) {
                    LogInfo("[Sensors] Cleared stale inherited-renderer claim: rendererPid=%u clientPid=%u",
                            inheritedRendererPid,
                            ce::inherited_renderer::ClientPid(inheritedRendererClaim));
                }
            }
            uint32_t rendererPid = 0;
            if (inheritedRendererPid != sourcePid && inheritedRendererParentPid == sourcePid) {
                rendererPid = inheritedRendererPid;
            } else if (luidSourcePid != sourcePid && luidPublisherEligible) {
                rendererPid = luidSourcePid;
            }
            const OverlayConfig overlayConfig = s.shm->ReadOverlayConfig();
            const RecordingStartIntent startIntent = s.shm->runtimeState.GetRecordingStartIntent();
            const bool injectVideoTimingNeeded = s.shm->runtimeState.IsInjectVideoCaptureRequested() ||
                                                 startIntent == RecordingStartIntent::Video ||
                                                 startIntent == RecordingStartIntent::Streaming;
            if (!DisplayTimingSuppressedByCostProbe() &&
                ShouldCollectDisplayTiming(
                    useScreenGrabTarget, overlayConfig.frameTimeSource,
                    injectVideoTimingNeeded,
                    overlayConfig.showOverlay && overlayConfig.showSystemLatency)) {
                displayTimingTargets.push_back({sourcePid, rendererPid, &s.shm->displayTiming});
            }
            int64_t luid = 0;
            if (!useScreenGrabTarget && luidPublisherEligible) {
                const uint64_t high = static_cast<uint32_t>(s.shm->GetLuidHighPart());
                const uint64_t low = static_cast<uint32_t>(s.shm->GetLuidLowPart());
                luid = static_cast<int64_t>((high << 32) | low);
            }
            if (useScreenGrabTarget) {
                const uint64_t high = static_cast<uint32_t>(screenGrabTarget.adapterLuidHigh);
                const uint64_t low = static_cast<uint32_t>(screenGrabTarget.adapterLuidLow);
                luid = static_cast<int64_t>((high << 32) | low);
            }

            // Cache valid LUID once discovered (it may reset during game restart)
            if (luid != 0) {
                s.cachedLuid = luid;
            }

            // Use cached LUID if current is 0
            int64_t effectiveLuid = (luid != 0) ? luid : s.cachedLuid;

            if (sourcePid != s.lastSourcePid || effectiveLuid != s.lastEffectiveLuid ||
                luidSourcePid != s.lastLuidPublisherPid ||
                luidSourceParentPid != s.lastLuidPublisherParentPid ||
                luidPublisherEligible != s.lastLuidPublisherEligible ||
                useScreenGrabTarget != s.lastSourceWasScreenGrab) {
                LogInfo(
                    "[Sensors] Session update: injectPid=%u targetPid=%u targetSource=%s adapterLuid=0x%llX "
                    "graphicsLuidPublisherPid=%u publisherParentPid=%u publisherEligible=%d",
                    injectPid, sourcePid, useScreenGrabTarget ? "screen-grab-media" : "inject-hook", effectiveLuid,
                    luidSourcePid, luidSourceParentPid, luidPublisherEligible ? 1 : 0);
                s.lastSourcePid = sourcePid;
                s.lastEffectiveLuid = effectiveLuid;
                s.lastLuidPublisherPid = luidSourcePid;
                s.lastLuidPublisherParentPid = luidSourceParentPid;
                s.lastLuidPublisherEligible = luidPublisherEligible;
                s.lastSourceWasScreenGrab = useScreenGrabTarget;
            }

            // Update metrics using the existing host_metrics logic
            scan_host::UpdateSystemMetrics(
                s.shm, sourcePid, effectiveLuid,
                useScreenGrabTarget ? scan_host::metrics_policy::AdapterResolutionSource::CaptureDeviceLuid
                                    : scan_host::metrics_policy::AdapterResolutionSource::HookLuid,
                hardwareSensors, config.overlay.showGPU, &readTimes);

            s.updatesSinceSummary++;
            const uint64_t summaryNowMs = GetTickCount64();
            if (s.lastSummaryTickMs == 0)
                s.lastSummaryTickMs = summaryNowMs;
            const uint64_t summaryIntervalMs = s.loggedInitialSummary ? 30000ull : 10000ull;
            if (IsDebugLoggingEnabled(config.logLevel) && summaryNowMs - s.lastSummaryTickMs >= summaryIntervalMs) {
                const auto& metrics = s.shm->systemMetrics;
                const scan_host::GpuLoadDiagnosticsSnapshot gpuDiag = scan_host::GetLastGpuLoadDiagnostics();
                LogInfo(
                    "[Sensors] Summary: injectPid=%u gamePid=%u luid=0x%llX updates=%u cpu=%.1f maxCore=%u "
                    "gpu=%.1f gpuSrc=%s gpuHeld=%u gpuDrop=%u vramMB=%.1f vramTotalMB=%llu cpuTemp=%.1f gpuTemp=%.1f "
                    "gpuHotspot=%.1f gpuMemTemp=%.1f "
                    "cpuW=%.1f gpuW=%.1f gpuFan=%.0f cpuClock=%.0f cpuMaxClock=%.0f validity=0x%X publisherPid=%u "
                    "publisherParentPid=%u publisherEligible=%d",
                    injectPid, sourcePid, effectiveLuid, s.updatesSinceSummary,
                    metrics.cpuUsage.load(std::memory_order_relaxed),
                    metrics.maxCoreLoad.load(std::memory_order_relaxed),
                    metrics.gpuUsage.load(std::memory_order_relaxed),
                    scan_host::metrics_policy::GpuLoadSourceName(gpuDiag.source), gpuDiag.heldCorruptPolls,
                    gpuDiag.suppressedDropouts, metrics.vramUsage.load(std::memory_order_relaxed),
                    metrics.vramTotal.load(std::memory_order_relaxed) / (1024 * 1024),
                    metrics.cpuTemperatureC.load(std::memory_order_relaxed),
                    metrics.gpuTemperatureC.load(std::memory_order_relaxed),
                    metrics.gpuHotspotTemperatureC.load(std::memory_order_relaxed),
                    metrics.gpuMemoryTemperatureC.load(std::memory_order_relaxed),
                    metrics.cpuPackagePowerW.load(std::memory_order_relaxed),
                    metrics.gpuPackagePowerW.load(std::memory_order_relaxed),
                    metrics.gpuFanRpm.load(std::memory_order_relaxed),
                    metrics.cpuCoreClockMhz.load(std::memory_order_relaxed),
                    metrics.cpuMaxCoreClockMhz.load(std::memory_order_relaxed),
                    metrics.validityMask.load(std::memory_order_relaxed), luidSourcePid, luidSourceParentPid,
                    luidPublisherEligible ? 1 : 0);
                LogInfo("[Sensors] Read times (typical/highest us): %s", ce::sensor_times::Describe(readTimes).c_str());
                s.updatesSinceSummary = 0;
                s.lastSummaryTickMs = summaryNowMs;
                s.loggedInitialSummary = true;
            }

        }

        if (anyTargetActive || readTimesWanted)
            readTimesPublisher.Publish(readTimes, effectiveHardwareSensors.pollIntervalMs, GetTickCount64());

        if (!displayTimingTargets.empty()) {
            if (displayTimingService && displayTimingService->NeedsRestart()) {
                LogInfo("[DisplayTiming] Timing backend changed; reconnecting the collector");
                displayTimingService.reset();
            }
            if (!displayTimingService) {
                displayTimingService = std::make_unique<DisplayTimingService>(config.displayStallTrace);
                displayTimingService->Start();
            }
            displayTimingService->UpdateTargets(displayTimingTargets);
        } else if (displayTimingService) {
            displayTimingService->UpdateTargets({});
            displayTimingService.reset();
        }

        HANDLE waitHandles[2] = {};
        DWORD waitCount = 0;
        DWORD shutdownIndex = MAXDWORD;
        DWORD controllerIndex = MAXDWORD;
        if (hShutdownEvent) {
            shutdownIndex = waitCount;
            waitHandles[waitCount++] = hShutdownEvent;
        }
        if (hControllerProcess) {
            controllerIndex = waitCount;
            waitHandles[waitCount++] = hControllerProcess;
        }
        // Active game sessions poll host metrics at 500 ms (matching the overlay's
        // default text refresh) unless a shorter sensor interval was configured,
        // keeping GPU load responsive while idle sessions stay at 1000 ms.
        const DWORD activeTargetWaitMs =
            hardwareSensorPluginActive && effectiveHardwareSensors.pollIntervalMs < 500
                ? effectiveHardwareSensors.pollIntervalMs
                : 500;
        const DWORD loopWaitMs =
            sensorLifecycle.WaitMs(anyTargetActive || readTimesWanted, GetTickCount64(), activeTargetWaitMs);
        if (waitCount == 0) {
            Sleep(loopWaitMs);
            continue;
        }
        const DWORD waitResult = WaitForMultipleObjects(waitCount, waitHandles, FALSE, loopWaitMs);
        if (waitResult < WAIT_OBJECT_0 + waitCount) {
            const DWORD signaledIndex = waitResult - WAIT_OBJECT_0;
            if (signaledIndex == shutdownIndex)
                LogInfo("[Sensors] Shutdown signal received, exiting");
            else if (signaledIndex == controllerIndex)
                LogInfo("[Sensors] Controller exited; stopping the sensor service and optional bridge");
            break;
        }
        if (waitResult == WAIT_FAILED) {
            if (!loggedWaitFailure) {
                LogWarn("[Sensors] Lifetime wait failed (error=%lu); retaining bounded polling", GetLastError());
                loggedWaitFailure = true;
            }
            Sleep(loopWaitMs);
        }
    }

    if (hControllerProcess)
        CloseHandle(hControllerProcess);
    if (hShutdownEvent)
        CloseHandle(hShutdownEvent);

    // Cleanup cached DiscoveryInfo handles
    if (pDisc)
        UnmapViewOfFile(pDisc);
    if (hDisc != INVALID_HANDLE_VALUE)
        CloseHandle(hDisc);

    return 0;
}
