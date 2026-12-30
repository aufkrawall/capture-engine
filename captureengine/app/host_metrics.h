#pragma once
#include <dxgi1_6.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <windows.h>
#include <string>
#include <vector>
#include "common/ipc/shared_defs.h"
#include "gpu_engine_breakdown.h"
#include "gpu_load_policy.h"
#include "gpu_load_sampler.h"
#include "host_metrics_policy.h"

namespace ce::hardware_sensors {
struct HardwareSensorSnapshot;
}
namespace ce::sensor_times {
class Recorder;
}

#ifdef _MSC_VER
#pragma comment(lib, "pdh.lib")
#pragma comment(lib, "dxgi.lib")
#endif

namespace scan_host {

// Internal state for host-side metrics
struct HostMetricsState {
    bool pdhInitialized = false;
    PDH_HQUERY cpuQuery = nullptr;
    PDH_HCOUNTER cpuCounter = nullptr;

    // GPU PDH
    bool gpuPdhInitialized = false;
    PDH_HQUERY gpuQuery = nullptr;
    PDH_HCOUNTER gpuCounter = nullptr;
    void* pdhBuffer = nullptr;
    DWORD pdhBufferSize = 0;

    // VRAM PDH (Usage only - Total counter doesn't exist on all systems)
    bool vramPdhInitialized = false;
    // The per-process VRAM counter instance vanishes for a poll or two when a
    // process goes briefly idle; the last reading is held across a bounded run
    // of absences so the overlay row does not flap at the poll rate.
    uint64_t lastVramUsedBytes = 0;
    uint32_t vramUsageMissingSamples = 0;
    bool haveVramUsedBytes = false;
    PDH_HQUERY vramQuery = nullptr;
    PDH_HCOUNTER vramCounter = nullptr;  // Dedicated Usage

    // DXGI for VRAM Total (64-bit host only)
    IDXGIFactory1* dxgiFactory = nullptr;
    uint64_t cachedVRAMTotal = 0;
    LUID cachedAdapterLuid = {0, 0};
    int64_t lastLoggedMissingGpuLuid = 0;
    int64_t lastLoggedMissingVramLuid = 0;
    int64_t lastLoggedMissingDxgiLuid = 0;
    int64_t lastLoggedVramTotalLuid = 0;
    uint64_t lastLoggedVramTotal = 0;
    uint32_t processResolvedPid = 0;
    int64_t processResolvedLuid = 0;
    uint32_t lastPublishedPid = 0;
    int64_t lastPublishedLuid = 0;
    uint32_t lastPublishedAdapterSource = 0;
    // Per-engine-type utilization window for encoder diagnostics.
    metrics_policy::GpuEngineWindow engineWindow;
    uint32_t engineWindowPid = 0;
    int64_t engineWindowLuid = 0;

    // Native hardware/kernel GPU load sampler (NVML PMU -> D3DKMT node -> PDH fallback)
    // and temporal stabilizer.
    GpuLoadSampler gpuLoadSampler;
    metrics_policy::GpuLoadStabilizer gpuLoadStabilizer;
    uint32_t gpuLoadPid = 0;
    int64_t gpuLoadLuid = 0;
    metrics_policy::GpuLoadSource activeGpuLoadSource = metrics_policy::GpuLoadSource::Unavailable;
    metrics_policy::GpuLoadSource lastLoggedGpuLoadSource = metrics_policy::GpuLoadSource::Unavailable;
    uint32_t lastLoggedGpuLoadPid = 0;
    int64_t lastLoggedGpuLoadLuid = 0;
    uint32_t lastLoggedHeldCorrupt = 0;
    uint32_t lastLoggedSuppressedDropouts = 0;

    // Helper
    void Initialize(bool includeGpuMetrics);
    void Cleanup();

    // Query VRAM total from DXGI (64-bit safe)
    uint64_t QueryVRAMTotalFromDXGI(int32_t luidLow, int32_t luidHigh);
};

struct GpuLoadDiagnosticsSnapshot {
    metrics_policy::GpuLoadSource source = metrics_policy::GpuLoadSource::Unavailable;
    uint32_t heldCorruptPolls = 0;
    uint32_t suppressedDropouts = 0;
    uint32_t confirmedDrops = 0;
};

GpuLoadDiagnosticsSnapshot GetLastGpuLoadDiagnostics();

// Main update function called by CaptureEngine loop
// targetPid: The process ID we are capturing (to filter GPU usage if possible)
// knownLuid: A directly observed capture/hook adapter, or zero for process-engine inference.
// times: when given, learns how long each of the reads took.
// readGpuLoad: false leaves the GPU load unread and invalid, for a hidden GPU display.
void UpdateSystemMetrics(
    SharedMemoryLayout* shm, uint32_t targetPid, int64_t knownLuid,
    metrics_policy::AdapterResolutionSource knownSource,
    const ce::hardware_sensors::HardwareSensorSnapshot& hardwareSensors, bool readGpuLoad,
    ce::sensor_times::Recorder* times = nullptr);

}  // namespace scan_host
