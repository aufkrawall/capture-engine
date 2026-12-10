// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// What one status publication says about the running session: elapsed time, bytes, bitrate, frame counters and the
// replay fill, read from the state the media helper publishes. The counters there outlive a stop, so everything is
// reported only while the session has a live stamp. The object remembers a few seconds of byte counts, because a
// recording publishes how much it wrote and not how fast.

#include "common/config/config.h"
#include "common/ipc/shared_defs.h"
#include "runtime/core/core.h"

#include <cstdint>
#include <deque>

namespace ce::engine {

class SessionReadings {
public:
    // `nowMs` is GetTickCount64's clock, the one media stamps the live transition with. outputFreeBytes stays 0: it
    // belongs to the volume, not to the session (runtime/core/output_volume.h).
    RecordingReadings Read(const CaptureState& state, const AppConfig& config, uint64_t nowMs);

private:
    struct ByteCount {
        uint64_t atMs = 0;
        uint64_t bytes = 0;
    };

    uint32_t WriteRateKbps(uint64_t bytes, uint64_t nowMs);

    int64_t liveSince_ = 0;
    std::deque<ByteCount> written_;
};

}  // namespace ce::engine
