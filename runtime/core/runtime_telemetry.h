// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// Where the API 2.3 recording telemetry and the hooked target come from (llm-wiki/webui.md, item 8). The engine takes
// one sample per status publication, on its own thread, and stores it in the shared snapshot; the C ABI and the web UI
// never sample anything themselves. Production reads the inject helper's published capture state (a read-only mapping
// of the same shared memory the pseudo overlay maps) plus the output volume's free space; the tests inject a scripted
// source, so neither the readings nor the target depend on a game, a disk or a clock.

#include "common/config/config.h"
#include "runtime/core/core.h"

#include <memory>

namespace ce::engine {

// One sample: the recording readings and the hooked target (pid 0 = nothing hooked).
struct TelemetrySample {
    RecordingReadings recordings;
    TargetSnapshot target;
};

class TelemetrySource {
public:
    virtual ~TelemetrySource() = default;
    // `config` is the settings snapshot the engine published with this status: the replay length, the output folder
    // and the application profiles are read from it. Called on the engine thread once per publication, so an
    // implementation stays cheap and never blocks.
    virtual void Sample(const AppConfig& config, TelemetrySample& out) = 0;
};

// The production source. Nothing in the tree publishes the hooked graphics API or the bytes and bitrate the muxer
// writes, so those readings stay 0 (their "not measured" value) until hook/ or the media helper publishes them.
std::unique_ptr<TelemetrySource> MakeInjectTelemetrySource();

}  // namespace ce::engine
