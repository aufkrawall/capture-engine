// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/agent/discovery_budget.h"

#include <chrono>
#include <utility>

namespace ce::frontend::agent {
namespace {

// The clock a scan reads when its caller injected none. Steady rather than system time because only differences
// matter here, and a system clock that steps (a time zone or an NTP correction) must not end a scan early.
int64_t SteadyMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

}  // namespace

const char* LimitReasonName(LimitReason reason) {
    switch (reason) {
        case LimitReason::None:
            return "none";
        // The names read after "stopped: ", so each says what ended the pass rather than repeating that it ended.
        case LimitReason::StopRequested:
            return "a cancel or the parent's exit";
        case LimitReason::TimeBudget:
            return "the time budget";
        case LimitReason::FileBudget:
            return "the file budget";
        case LimitReason::DirectoryBudget:
            return "the directory budget";
        case LimitReason::EntryBudget:
            return "the entry budget";
    }
    return "unknown";
}

DiscoveryLimiter::DiscoveryLimiter(DiscoveryBudget budget, std::function<bool()> stop_requested,
                                   std::function<int64_t()> now_ms)
    : budget_(budget), stop_requested_(std::move(stop_requested)), now_ms_(std::move(now_ms)) {
    // The deadline runs from the moment the limiter exists, which is the moment before the first launcher is read:
    // a caller that constructs it and then waits has spent its own scan's time, which is what the wall clock means.
    started_ms_ = this->now_ms();
}

DiscoveryLimiter DiscoveryLimiter::Fresh() const {
    // The same budget and the same two injected functions, so the fresh limiter counts its deadline from the moment it
    // exists and asks the same question about a cancel as this one does.
    return DiscoveryLimiter(budget_, stop_requested_, now_ms_);
}

int64_t DiscoveryLimiter::now_ms() {
    if (now_ms_)
        return now_ms_();
    return SteadyMs();
}

bool DiscoveryLimiter::Continue() {
    if (reason_ != LimitReason::None)
        return false;
    // The probe first: a cancelled scan must not spend a file read just because it happens to have budget left, and
    // the probe is the only rule a caller can trip from outside.
    if (stop_requested_ && stop_requested_()) {
        reason_ = LimitReason::StopRequested;
        return false;
    }
    if (budget_.max_ms > 0 && now_ms() - started_ms_ >= budget_.max_ms) {
        reason_ = LimitReason::TimeBudget;
        return false;
    }
    return true;
}

bool DiscoveryLimiter::Spend(LimitReason kind, size_t& counter, size_t limit, size_t count) {
    if (!Continue())
        return false;
    // Subtraction rather than `counter + count > limit`, because a size_t sum of two large values can wrap and pass
    // the check; `limit - counter` cannot.
    if (count > limit - counter) {
        reason_ = kind;
        return false;
    }
    counter += count;
    return true;
}

bool DiscoveryLimiter::TakeFile() {
    return Spend(LimitReason::FileBudget, files_, budget_.max_files, 1);
}

bool DiscoveryLimiter::TakeDirectory() {
    return Spend(LimitReason::DirectoryBudget, directories_, budget_.max_directories, 1);
}

bool DiscoveryLimiter::TakeEntries(size_t count) {
    return Spend(LimitReason::EntryBudget, entries_, budget_.max_entries, count);
}

}  // namespace ce::frontend::agent
