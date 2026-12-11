// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

#include <algorithm>
#include <cstdint>

namespace ce::hardware_sensors::idle_policy {

// Keep warm sensor providers (including the optional out-of-process CLR/LHM bridge) alive briefly after the last
// target exits so quick game restarts or launcher handoffs do not pay a cold start, then tear them down so an idle
// desktop carries zero sensor polling, zero PawnIO/NVML wakeups, and zero bridge memory.
inline constexpr uint64_t kIdleRetentionMs = 15'000;
inline constexpr uint32_t kIdleServiceWaitMs = 1000;

// Hardware sensor polling (NVML/PDH/LHM/PawnIO) feeds the in-game injected
// overlay and benchmark log; non-injected WGC/DXGI screen-grab recordings have
// no in-game overlay and do not need to spin up hardware sensor backends.
inline bool TargetNeedsHardwareSensors(bool hasInjectedHookSource, bool useScreenGrabTarget) {
    return hasInjectedHookSource && !useScreenGrabTarget;
}

enum class LifecycleAction { None, Start, Stop };

class IdleLifecycle {
public:
    explicit IdleLifecycle(uint64_t retentionMs = kIdleRetentionMs) : retentionMs_(retentionMs) {}

    LifecycleAction Step(bool anyTargetActive, uint64_t nowMs) {
        if (anyTargetActive) {
            hasIdleSince_ = false;
            idleSinceMs_ = 0;
            if (!running_) {
                running_ = true;
                return LifecycleAction::Start;
            }
            return LifecycleAction::None;
        }

        if (!running_)
            return LifecycleAction::None;

        if (!hasIdleSince_) {
            if (retentionMs_ == 0) {
                running_ = false;
                return LifecycleAction::Stop;
            }
            hasIdleSince_ = true;
            idleSinceMs_ = nowMs;
            return LifecycleAction::None;
        }

        if (nowMs >= idleSinceMs_ && nowMs - idleSinceMs_ >= retentionMs_) {
            running_ = false;
            hasIdleSince_ = false;
            idleSinceMs_ = 0;
            return LifecycleAction::Stop;
        }
        return LifecycleAction::None;
    }

    bool ShouldSample(bool anyTargetActive) const {
        return anyTargetActive && running_;
    }

    uint32_t WaitMs(bool anyTargetActive, uint64_t nowMs, uint32_t activeTargetWaitMs,
                    uint32_t idleWaitMs = kIdleServiceWaitMs) const {
        if (anyTargetActive)
            return activeTargetWaitMs;
        if (running_ && hasIdleSince_) {
            if (nowMs >= idleSinceMs_ && nowMs - idleSinceMs_ >= retentionMs_)
                return 0;
            const uint64_t remaining =
                nowMs >= idleSinceMs_ ? retentionMs_ - (nowMs - idleSinceMs_) : retentionMs_;
            return static_cast<uint32_t>((std::min<uint64_t>)(idleWaitMs, remaining));
        }
        return idleWaitMs;
    }

    bool Active() const {
        return running_;
    }

    uint64_t RetentionMs() const {
        return retentionMs_;
    }

private:
    uint64_t retentionMs_;
    bool running_ = false;
    bool hasIdleSince_ = false;
    uint64_t idleSinceMs_ = 0;
};

}  // namespace ce::hardware_sensors::idle_policy
