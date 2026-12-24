// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// Where the API 2.3 recording telemetry and the hooked target come from (llm-wiki/webui.md, item 8). The engine takes
// one sample per status publication, on its own thread, and stores it in the shared snapshot; the C ABI and the web UI
// never sample anything themselves. Production reads the inject helper's published capture state (a read-only mapping
// of the same shared memory the pseudo overlay maps, session_readings.h) plus the output volume's free space
// (output_volume.h); the tests inject a scripted
// source, so neither the readings nor the target depend on a game, a disk or a clock.

#include "common/config/config.h"
#include "runtime/core/core.h"

#include <cstdint>
#include <memory>

namespace ce::engine {

// One sample: the recording readings, the hooked target (pid 0 = nothing hooked) and what is wrong with the PC.
struct TelemetrySample {
    RecordingReadings recordings;
    TargetSnapshot target;
    bool gpuSchedulingStuck = false;  // stuck_gpu_scheduling.h
};

// How long the engine loop may sleep. Every turn publishes a status, so while a session is live the loop turns often
// enough for its clock, size and bitrate to move; otherwise only the settings file's own check wakes it.
inline constexpr uint32_t kIdleLoopWaitMs = 2000;
inline constexpr uint32_t kLiveLoopWaitMs = 500;
constexpr uint32_t LoopWaitMs(uint32_t settingsCheckMs, bool sessionLive) {
    const uint32_t longest = sessionLive ? kLiveLoopWaitMs : kIdleLoopWaitMs;
    return settingsCheckMs < longest ? settingsCheckMs : longest;
}

class TelemetrySource {
public:
    virtual ~TelemetrySource() = default;
    // `config` is the settings snapshot the engine published with this status: the replay length, the output folder
    // and the application profiles are read from it. Called on the engine thread once per publication, so an
    // implementation stays cheap and never blocks.
    virtual void Sample(const AppConfig& config, TelemetrySample& out) = 0;
};

// The production source. The hooked game's graphics API and presented rate are the hook's PID-scoped publication
// (CaptureState::injectTarget, hook/runtime/target_telemetry_publisher.h); both stay 0 ("not reported") until the hook
// has drawn a frame, and the rate returns to 0 once the game stops presenting.
std::unique_ptr<TelemetrySource> MakeInjectTelemetrySource();

}  // namespace ce::engine
