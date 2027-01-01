// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

#include <cstdint>

namespace ce::media {

// When a repair that runs for a long time says how far it is. It reads the whole recording twice, which takes many
// minutes for a long one on a network share; a repair of a few seconds says nothing in between.
class RepairProgress {
public:
    static constexpr uint64_t kIntervalMs = 30000;

    RepairProgress(uint64_t totalBytes, uint64_t nowMs) : totalBytes_(totalBytes), startMs_(nowMs), lastMs_(nowMs) {}

    // Whether the progress is to be logged now.
    bool Due(uint64_t nowMs) {
        if (nowMs - lastMs_ < kIntervalMs)
            return false;
        lastMs_ = nowMs;
        return true;
    }
    uint32_t Percent(uint64_t bytes) const {
        if (totalBytes_ == 0 || bytes >= totalBytes_)
            return 100;
        return static_cast<uint32_t>(static_cast<double>(bytes) * 100.0 / static_cast<double>(totalBytes_));
    }
    uint64_t ElapsedMs(uint64_t nowMs) const { return nowMs - startMs_; }

private:
    const uint64_t totalBytes_;
    const uint64_t startMs_;
    uint64_t lastMs_;
};

}  // namespace ce::media
