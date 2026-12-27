#include "system_latency_metrics.h"

#include "common/logging/log_meter.h"
#include "common/logging/log_privacy.h"
#include "hook/metrics/perf_logger.h"
#include "hook/pacing/reflex_defs.h"
#include "hook/runtime/hook_common.h"

#include <windows.h>

#include <mutex>
#include <string>

namespace ce::system_latency {
namespace {

struct NvApiLatencyProbe {
    bool resolved = false;
    NvAPI_Status status = NVAPI_ERROR;
    uint32_t validFrames = 0;
    uint64_t sampleSimUs = 0;
    uint64_t samplePresentUs = 0;
    uint64_t sampleInputUs = 0;
    uint64_t sampleGpuEndUs = 0;
    // The newest PresentStart lies within a minute of CE's QPC clock. Without that no display can match the report.
    bool qpcClock = false;
};

HMODULE LoadedNvApiModule() {
#ifdef _WIN64
    return GetModuleHandleW(L"nvapi64.dll");
#else
    return GetModuleHandleW(L"nvapi.dll");
#endif
}

PFN_NvAPI_D3D_GetLatency ResolveGetLatency() {
    static std::mutex resolveMutex;
    static HMODULE resolvedModule = nullptr;
    static PFN_NvAPI_D3D_GetLatency getLatency = nullptr;

    HMODULE module = LoadedNvApiModule();
    if (!module)
        return nullptr;

    std::lock_guard<std::mutex> lock(resolveMutex);
    if (module == resolvedModule && getLatency)
        return getLatency;

    // A caller-filtered GetProcAddress hook can be arming while the first
    // overlay query runs. Cache successes, but retry a null resolution on the
    // next bounded telemetry poll instead of disabling Reflex data forever.
    resolvedModule = module;
    getLatency = nullptr;
    const auto queryInterface =
        reinterpret_cast<PFN_NvAPI_QueryInterface>(GetProcAddress(module, "nvapi_QueryInterface"));
    if (queryInterface) {
        getLatency = reinterpret_cast<PFN_NvAPI_D3D_GetLatency>(queryInterface(NVAPI_ID_D3D_GetLatency));
    }
    return getLatency;
}

bool TryQueryNvApiDevice(PFN_NvAPI_D3D_GetLatency getLatency, IUnknown* device, NativeReport& report,
                         NvApiLatencyProbe& probe) {
    probe = {};
    probe.resolved = getLatency != nullptr;
    if (!getLatency || !device)
        return false;

    NV_LATENCY_RESULT_PARAMS nativeReport{};
    nativeReport.version = NV_LATENCY_RESULT_PARAMS_VER;
    probe.status = getLatency(device, &nativeReport);
    if (probe.status != NVAPI_OK)
        return false;

    bool hasMarkers = false;
    report = {};
    report.count = report.frames.size();
    for (size_t i = 0; i < report.frames.size(); ++i) {
        const auto& source = nativeReport.frameReport[i];
        auto& destination = report.frames[i];
        // NVAPI returns the Reflex timeline in microseconds. NVIDIA's
        // Streamline D3D adapter preserves these values verbatim; they are
        // not raw QueryPerformanceCounter ticks.
        destination.frameId = source.frameID;
        destination.inputSampleTimeUs = source.inputSampleTime;
        destination.simulationStartTimeUs = source.simStartTime;
        destination.presentStartTimeUs = source.presentStartTime;
        destination.gpuRenderEndTimeUs = source.gpuRenderEndTime;
        if (source.simStartTime != 0 || source.presentStartTime != 0 || source.inputSampleTime != 0 ||
            source.gpuRenderEndTime != 0) {
            probe.sampleSimUs = source.simStartTime;
            probe.samplePresentUs = source.presentStartTime;
            probe.sampleInputUs = source.inputSampleTime;
            probe.sampleGpuEndUs = source.gpuRenderEndTime;
        }
        if (source.simStartTime != 0 && source.presentStartTime != 0) {
            ++probe.validFrames;
            hasMarkers = true;
        }
    }
    if (!hasMarkers)
        report = {};
    const int64_t clockDeltaUs = static_cast<int64_t>(probe.samplePresentUs) - PerfLogger::GetQpcUs();
    probe.qpcClock = probe.samplePresentUs != 0 && clockDeltaUs > -60'000'000 && clockDeltaUs < 60'000'000;
    return hasMarkers;
}

void LogNvApiLatencyProbeOnChange(HMODULE nvapiModule, const NvApiLatencyProbe& probe, bool fallbackTried,
                                  bool fallbackSucceeded) {
    static ce::log_meter::ChangeGate s_probeGate;
    const uint64_t stateKey = ce::log_meter::FieldKey(
        nvapiModule, probe.resolved, static_cast<int32_t>(probe.status), probe.validFrames > 0,
        probe.sampleSimUs != 0, probe.samplePresentUs != 0, probe.sampleInputUs != 0, probe.sampleGpuEndUs != 0,
        probe.qpcClock, fallbackTried, fallbackSucceeded);
    const auto verdict = s_probeGate.Observe(stateKey);
    if (!verdict)
        return;

    char modulePath[MAX_PATH] = {};
    std::string displayPath = "none";
    if (nvapiModule && GetModuleFileNameA(nvapiModule, modulePath, static_cast<DWORD>(sizeof(modulePath))) != 0) {
        displayPath = ce::privacy::CollapsePathForLog(modulePath);
    }
    HookLogImportant(
        "[SystemLatency] NvAPI_D3D_GetLatency: nvapi=%s resolved=%d status=%d valid=%u simUs=%llu "
        "presentUs=%llu inputUs=%llu gpuEndUs=%llu qpcClock=%d fallbackTried=%d fallbackOk=%d%s",
        displayPath.c_str(), probe.resolved ? 1 : 0, static_cast<int>(probe.status), probe.validFrames,
        static_cast<unsigned long long>(probe.sampleSimUs), static_cast<unsigned long long>(probe.samplePresentUs),
        static_cast<unsigned long long>(probe.sampleInputUs), static_cast<unsigned long long>(probe.sampleGpuEndUs),
        probe.qpcClock ? 1 : 0,
        fallbackTried ? 1 : 0, fallbackSucceeded ? 1 : 0, ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
}

}  // namespace

bool QueryNativeReport(void* device, NativeReport& report) {
    report = {};

    // Prefer the game's own marker calls captured by the Streamline hook: they carry
    // CE's QPC clock. NvAPI_D3D_GetLatency only knows markers that reached
    // NvAPI_D3D_SetLatencyMarker (Streamline up to 2.2 sends them there), and current
    // drivers stamp its report in Unix-epoch microseconds that run tens of
    // milliseconds apart from the system time, so no display matches it.
    const SupplementalNativeReportProvider supplementalProvider = GetSupplementalNativeReportProvider();
    if (supplementalProvider && supplementalProvider(report))
        return true;

    const auto getLatency = ResolveGetLatency();
    HMODULE nvapiModule = LoadedNvApiModule();
    if (!getLatency) {
        if (nvapiModule) {
            NvApiLatencyProbe probe{};
            LogNvApiLatencyProbeOnChange(nvapiModule, probe, false, false);
        }
        return false;
    }

    NvApiLatencyProbe primaryProbe{};
    if (device && TryQueryNvApiDevice(getLatency, static_cast<IUnknown*>(device), report, primaryProbe)) {
        LogNvApiLatencyProbeOnChange(nvapiModule, primaryProbe, false, false);
        return true;
    }

    bool fallbackTried = false;
    bool fallbackSucceeded = false;
    NvApiLatencyProbe finalProbe = primaryProbe;
    const FallbackLatencyDeviceProvider fallbackProvider = GetFallbackLatencyDeviceProvider();
    if (fallbackProvider) {
        if (void* fallbackRaw = fallbackProvider()) {
            auto* fallbackDevice = static_cast<IUnknown*>(fallbackRaw);
            if (fallbackRaw != device) {
                fallbackTried = true;
                NvApiLatencyProbe fallbackProbe{};
                fallbackSucceeded = TryQueryNvApiDevice(getLatency, fallbackDevice, report, fallbackProbe);
                if (fallbackSucceeded || !device || fallbackProbe.validFrames > finalProbe.validFrames ||
                    (finalProbe.status != NVAPI_OK && fallbackProbe.status == NVAPI_OK)) {
                    finalProbe = fallbackProbe;
                }
            }
            fallbackDevice->Release();
        }
    }

    LogNvApiLatencyProbeOnChange(nvapiModule, finalProbe, fallbackTried, fallbackSucceeded);
    return fallbackSucceeded;
}

}  // namespace ce::system_latency
