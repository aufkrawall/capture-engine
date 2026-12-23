#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "common/config/benchmark_config.h"
#include "common/ipc/shared_defs.h"
#include "system_metrics.h"

enum class BenchmarkState {
    Idle = 0,
    Delaying = 1,
    Recording = 2,
    Results = 3,
};

enum BenchmarkSensorFlags : uint32_t {
    kBenchSensorCpuUsage      = 1u << 0,
    kBenchSensorCpuMaxCore    = 1u << 1,
    kBenchSensorRam           = 1u << 2,
    kBenchSensorVram          = 1u << 3,
    kBenchSensorGpuUsage      = 1u << 4,
    kBenchSensorCpuTemp       = 1u << 5,
    kBenchSensorGpuTemp       = 1u << 6,
    kBenchSensorCpuPower      = 1u << 7,
    kBenchSensorGpuPower      = 1u << 8,
    kBenchSensorGpuFan        = 1u << 9,
    kBenchSensorCpuClock      = 1u << 10,
    kBenchSensorGpuClock      = 1u << 11,
    kBenchSensorGpuMemClock   = 1u << 12,
    kBenchSensorGpuVoltage    = 1u << 13,
    kBenchSensorGpuHotspot    = 1u << 14,
    kBenchSensorGpuMemTemp    = 1u << 15,
};

struct BenchmarkFrameRecord {
    float timeSeconds = 0.0f;
    float presentationFrameTimeMs = 0.0f;
    float displayFrameTimeMs = 0.0f;
    float presentationFps = 0.0f;
    float displayFps = 0.0f;
    float cpuUsage = 0.0f;
    float cpuMaxCoreUsage = 0.0f;
    float ramUsedGb = 0.0f;
    float ramTotalGb = 0.0f;
    float vramUsedGb = 0.0f;
    float vramTotalGb = 0.0f;
    float gpuUsage = 0.0f;
    float cpuTempC = 0.0f;
    float gpuTempC = 0.0f;
    float cpuPowerW = 0.0f;
    float gpuPowerW = 0.0f;
    float gpuFanRpm = 0.0f;
    float cpuClockMhz = 0.0f;
    float gpuClockMhz = 0.0f;
    float gpuMemClockMhz = 0.0f;
    float gpuVoltageV = 0.0f;
    float gpuHotspotC = 0.0f;
    float gpuMemTempC = 0.0f;
    uint32_t validMask = 0;
};

struct BenchmarkStats {
    float avgFps = 0.0f;
    float maxFps = 0.0f;
    float minFps = 0.0f;
    float onePercentLowFps = 0.0f;
    float zeroPointOnePercentLowFps = 0.0f;
    float avgFrameTimeMs = 0.0f;
};

struct BenchmarkSensorSummary {
    float avg = 0.0f;
    float max = 0.0f;
    float min = 0.0f;
    bool valid = false;
};

struct BenchmarkResults {
    std::string profileName;
    std::string executableName;
    std::string cpuName;
    std::string gpuName;
    std::string timestampStr;
    std::string htmlFilePath;
    float durationSeconds = 0.0f;
    uint64_t totalFrames = 0;

    // Run identity for the report's machine-readable header. It describes the conditions the
    // run was measured under, not the frames inside it, so it is filled once when the run is
    // published. The defaults are the values of a run nobody described: no API published, no
    // generated frames, no resolution seen. A report must stay readable when a caller only
    // fills the measurements, as the report tests do.
    std::string graphicsApi = "Unknown";
    std::string frameGenerationKind = "None";
    uint32_t frameGenerationFactor = 1;
    uint32_t frameWidth = 0;
    uint32_t frameHeight = 0;

    BenchmarkStats presentationStats;
    BenchmarkStats displayStats;

    BenchmarkSensorSummary cpuUsage;
    BenchmarkSensorSummary cpuMaxCoreUsage;
    BenchmarkSensorSummary ramUsedGb;
    float ramTotalGb = 0.0f;
    BenchmarkSensorSummary vramUsedGb;
    float vramTotalGb = 0.0f;
    BenchmarkSensorSummary gpuUsage;
    BenchmarkSensorSummary cpuTemp;
    BenchmarkSensorSummary gpuTemp;
    BenchmarkSensorSummary cpuPower;
    BenchmarkSensorSummary gpuPower;
    BenchmarkSensorSummary gpuFan;
    BenchmarkSensorSummary cpuClock;
    BenchmarkSensorSummary gpuClock;
    BenchmarkSensorSummary gpuMemClock;
    BenchmarkSensorSummary gpuVoltage;
    BenchmarkSensorSummary gpuHotspot;
    BenchmarkSensorSummary gpuMemTemp;

    std::vector<BenchmarkFrameRecord> records;
};

// The hotkey's press counter as one game process reads it. The counter lives in shared memory and outlives the game, so
// the value a process finds there counts presses that were meant for an earlier one: it is where this process starts
// counting, never a press. A counter that went back is a new Capture Engine session's, and is adopted the same way.
class BenchmarkTogglePresses {
public:
    // True while Observe() has something to learn from `sequence`, so an idle frame costs one comparison.
    bool Unread(uint64_t sequence) const { return !m_known || sequence != m_last; }

    // Takes the counter's current value and answers whether the hotkey was pressed since the last one.
    bool Observe(uint64_t sequence) {
        const bool pressed = m_known && sequence > m_last;
        m_known = true;
        m_last = sequence;
        return pressed;
    }

private:
    uint64_t m_last = 0;
    bool m_known = false;
};

class BenchmarkManager {
public:
    static BenchmarkManager& Get();

    void Init(const BenchmarkConfig& config, const std::string& profileName);
    void UpdateConfig(const BenchmarkConfig& config, const std::string& profileName);

    // presentedWidth/presentedHeight: the extent the presenter drew into this frame. Only the
    // presenter knows it and the report needs it, so it travels with the frame instead of being
    // read back out of capture state that a run without recording never fills.
    void OnFrame(int64_t currentQpcUs, float presentationFrameTimeMs, float displayFrameTimeMs,
                 const SystemMetrics& sysMetrics, SharedMemoryLayout* sharedMem, uint32_t presentedWidth = 0,
                 uint32_t presentedHeight = 0);

    void Toggle();

    BenchmarkState GetState() const;
    bool IsActiveOrShowingResults() const;
    bool NeedsFrame(uint64_t toggleSequence) const;

    float GetDelayRemainingSeconds() const;
    float GetRecordingElapsedSeconds() const;
    uint64_t GetRecordingFrameCount() const;
    uint32_t GetDurationSeconds() const;

    const BenchmarkResults& GetResults() const;
    BenchmarkStats GetRunningStats(bool displayCadence = false) const;

    // Frames without a measured time (not a number, or not above zero) belong to no statistic.
    static BenchmarkStats CalculateStats(const std::vector<float>& frameTimesMs);
    static void ComputeSensorSummary(const std::vector<BenchmarkFrameRecord>& records,
                                     BenchmarkSensorSummary& summary,
                                     uint32_t validFlag,
                                     float BenchmarkFrameRecord::*member);

private:
    BenchmarkManager();

    void StartDelayOrRecording();
    void StartRecording();
    void StopRecordingAndPublish();
    void ClearResults();

    mutable std::mutex m_mutex;
    BenchmarkState m_state = BenchmarkState::Idle;
    BenchmarkConfig m_config;
    std::string m_profileName;
    std::string m_executableName;
    BenchmarkTogglePresses m_togglePresses;

    int64_t m_delayStartQpcUs = 0;
    int64_t m_recordingStartQpcUs = 0;
    int64_t m_lastFrameQpcUs = 0;
    int64_t m_lastRunningStatsUpdateQpcUs = 0;

    // Last extent seen while this run recorded. Cleared with the run so a resize during the
    // next one never inherits this one's size.
    uint32_t m_lastPresentedWidth = 0;
    uint32_t m_lastPresentedHeight = 0;

    BenchmarkStats m_runningPresStats;
    BenchmarkStats m_runningDispStats;

    std::vector<BenchmarkFrameRecord> m_records;
    BenchmarkResults m_results;
};
