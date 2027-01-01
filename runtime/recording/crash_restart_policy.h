// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

#include <cstdint>

namespace ce::controller {

// Whether a recording whose media process crashed may be started again without the user. A driver that crashes now and
// then costs a few seconds of a long recording; one that crashes every time must not leave a row of broken files, so
// only a few restarts may follow each other closely.
class CrashRestartPolicy {
public:
    static constexpr uint32_t kMaxInARow = 3;
    // A recording that ran this long after its restart was not broken by what crashed the one before it.
    static constexpr uint64_t kSettledMs = 10ULL * 60 * 1000;

    // Counts the restart when it is allowed.
    bool Admit(uint64_t nowMs) {
        if (inARow_ != 0 && nowMs - lastMs_ >= kSettledMs)
            inARow_ = 0;
        if (inARow_ >= kMaxInARow)
            return false;
        ++inARow_;
        lastMs_ = nowMs;
        return true;
    }
    uint32_t InARow() const { return inARow_; }

private:
    uint32_t inARow_ = 0;
    uint64_t lastMs_ = 0;
};

}  // namespace ce::controller
