#pragma once
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include "hook/runtime/resident_worker.h"

struct SystemMetrics {
    float cpuUsage;         // 0-100% (Total)
    float cpuMaxCoreUsage;  // 0-100% (Max Single Core)
    uint64_t ramUsed;       // Bytes
    uint64_t ramTotal;      // Bytes
    uint64_t vramUsed;      // Bytes (local video memory)
    uint64_t vramTotal;     // Bytes
    float gpuUsage;         // 0-100%
    float cpuTemperatureC;
    float gpuTemperatureC;
    float cpuPackagePowerW;
    float gpuPackagePowerW;
    float gpuFanRpm;
    float cpuCoreClockMhz;
    float cpuMaxCoreClockMhz;
    float gpuCoreClockMhz;
    float gpuMemoryClockMhz;
    float gpuCoreVoltageV;
    float gpuHotspotTemperatureC;
    float gpuMemoryTemperatureC;
    bool gpuUsageValid;     // True if gpuUsage is real
    bool vramUsageValid;    // True if vramUsed is real, including a valid zero
    bool cpuTemperatureValid;
    bool gpuTemperatureValid;
    bool cpuPackagePowerValid;
    bool gpuPackagePowerValid;
    bool gpuFanValid;
    bool cpuCoreClockValid;
    bool cpuMaxCoreClockValid;
    bool gpuCoreClockValid;
    bool gpuMemoryClockValid;
    bool gpuCoreVoltageValid;
    bool gpuHotspotTemperatureValid;
    bool gpuMemoryTemperatureValid;
};

class SystemMetricsCollector {
public:
    static SystemMetricsCollector& Get();

    // Initialize with the LUID of the active GPU
    void Initialize(int32_t luidLow, int32_t luidHigh);

    // Update all metrics (call once per frame or throttled)
    void Update();

    // Thread-safe snapshot
    SystemMetrics GetMetrics();

    // Explicitly set VRAM Total (safe to call from main thread hooks)
    void SetVRAMTotal(uint64_t totalBytes);

    // Explicit shutdown - call before DLL unload to stop background thread
    void Shutdown();

    // A replacement host reactivated the resident hook/layer (dormancy already cleared): restart the
    // background thread its loop parked on dormancy, so the adapter LUID reaches the new host again.
    void ResumeAfterHostReconnect();

    // Hardware Names
    const char* GetCPUName() const {
        return cachedCpuName.c_str();
    }
    const char* GetGPUName() const {
        return cachedGpuName.c_str();
    }

private:
    SystemMetricsCollector();
    ~SystemMetricsCollector();  // Keep destructor private/protected? Standard
                                // singleton.

    std::string cachedCpuName = "CPU";
    std::string cachedGpuName = "GPU";
    void DetectHardwareNames();

    // Helpers
    void InitPDH();
    void UpdateCPU();
    void UpdateRAM();
    void UpdateGPU();
    void UpdateVRAMTotal();
    bool UpdateFromHost();
    bool StartWorker();
    void LaunchWorkerLocked(uint64_t run);
    void BackgroundUpdateLoop(uint64_t run);

    // Threading. workerMutex serializes start/resume/stop around updateThread; the loop
    // never takes it.
    std::thread updateThread;
    std::atomic<bool> stopThread{false};
    ce::resident_worker::Lifecycle worker;
    std::mutex workerMutex;

    // PDH (CPU)
    void* cpuQuery = nullptr;    // Type: PDH_HQUERY
    void* cpuCounter = nullptr;  // Type: PDH_HCOUNTER
    bool pdhInitialized = false;

    // PDH (GPU) - Using Performance Counters
    void* gpuQuery = nullptr;    // Type: PDH_HQUERY
    void* gpuCounter = nullptr;  // Type: PDH_HCOUNTER
    bool gpuPdhInitialized = false;

    // PDH (VRAM)
    void* vramQuery = nullptr;    // Type: PDH_HQUERY
    void* vramCounter = nullptr;  // Type: PDH_HCOUNTER
    bool vramPdhInitialized = false;

    // GPU (DXGI for VRAM)
    LUID adapterLuid = {0, 0};
    LUID hostMetricsAdapterLuid = {0, 0};
    uint32_t hostMetricsSourcePid = 0;
    void* cachedFactory = nullptr;  // IDXGIFactory4*
    void* cachedAdapter = nullptr;  // IDXGIAdapter3*

    // Cached PDH resources
    void* pdhBuffer = nullptr;  // Allocated buffer for PDH array
    DWORD pdhBufferSize = 0;
    char cachedLuidPart[64] = {};

    SystemMetrics current{};
    bool ramCapacityQueryAttempted = false;
    std::mutex mutex;
};
