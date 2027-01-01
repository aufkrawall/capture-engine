// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The recording recovery's run on the engine (libcengine 11, part 3): a worker thread repairs what the in-flight
// journal names, the engine thread publishes each repaired file as CE_EVENT_RECORDING_RECOVERED. One worker at a time;
// a trigger while it runs schedules one more pass. Shutdown cancels it: a canceled file stays in the journal.
#include "runtime/core/engine_internal.h"

#include "common/logging/logging.h"
#include "runtime/core/event_draft.h"

#include <cstdio>
#include <exception>
#include <utility>

namespace ce::engine {
namespace {
// The notice outlives a busy engine loop by far, and ends by itself soon after a runtime that died.
constexpr uint64_t kRepairNoticeMs = 10000;
constexpr uint64_t kRepairNoticeRefreshMs = 3000;
}  // namespace

void Engine::StartRecovery(const char* reason) {
    if (!parts_.recoverRecordings || stopping_)
        return;
    if (recovery_.worker.joinable()) {
        recovery_.rerun = true;
        return;
    }
    if (RecordingToFile()) {
        // A repair reads and rewrites a whole file, usually on the drive the recording is going to.
        if (!recovery_.deferred)
            LogInfo("[RecordingRecovery] pass waits for the end of the recording (%s)", reason ? reason : "-");
        recovery_.deferred = true;
        return;
    }
    recovery_.deferred = false;
    recovery_.interrupted = false;
    recovery_.done.store(false, std::memory_order_relaxed);
    recovery_.cancel = 0;
    recovery_.results.clear();
    LogInfo("[RecordingRecovery] pass started (%s)", reason ? reason : "-");
    try {
        recovery_.worker = std::thread([this]() {
            try {
                recovery_.results = parts_.recoverRecordings(&recovery_.cancel, [this]() {
                    if (!recovery_.repairing.exchange(true, std::memory_order_acq_rel) && shared_.wake)
                        SetEvent(shared_.wake);
                });
            } catch (const std::exception& error) {
                LogError("[RecordingRecovery] pass failed: %s", error.what());
            } catch (...) {
                LogError("[RecordingRecovery] pass failed");
            }
            recovery_.done.store(true, std::memory_order_release);
            if (shared_.wake)
                SetEvent(shared_.wake);  // the engine collects on its next loop turn
        });
    } catch (const std::exception& error) {
        LogError("[RecordingRecovery] the recovery thread could not start: %s", error.what());
    }
}

// A recording that is being written to a file, or is about to be started again after a crash.
bool Engine::RecordingToFile() const {
    if (!crashRestart_ && !recording_->Snapshot().requested)
        return false;
    const int32_t mode = crashRestart_ ? crashRestart_->mode : activeRecordingMode_;
    return mode == CE_MODE_VIDEO || mode == CE_MODE_AUDIO_ONLY;
}

RecordingRepair Engine::RepairState() const {
    if (recovery_.repairing.load(std::memory_order_acquire))
        return RecordingRepair::Running;
    return recovery_.interrupted ? RecordingRepair::Waiting : RecordingRepair::None;
}

void Engine::PublishRepairNotice() {
    if (RepairState() != RecordingRepair::Running) {
        if (std::exchange(recovery_.noticeMs, 0) != 0)
            children_->PublishRepairNotice(0);
        return;
    }
    const uint64_t now = clock_.nowMs();
    if (recovery_.noticeMs != 0 && now - recovery_.noticeMs < kRepairNoticeRefreshMs)
        return;
    recovery_.noticeMs = now;
    children_->PublishRepairNotice(now + kRepairNoticeMs);
}

void Engine::RunDeferredRecovery() {
    if (recovery_.deferred && !RecordingToFile())
        StartRecovery("after the recording");
}

void Engine::CollectRecovery() {
    if (!recovery_.worker.joinable() || !recovery_.done.load(std::memory_order_acquire))
        return;
    recovery_.worker.join();
    recovery_.repairing.store(false, std::memory_order_release);
    for (const RecoveredRecordingInfo& recording : recovery_.results) {
        char message[96];
        snprintf(message, sizeof(message), "recovered an interrupted recording (tracks end at %lld ms)",
                 static_cast<long long>(recording.endUs / 1000));
        // Guaranteed delivery when a slot is free; a full queue still coalesces the newest repair into state.
        EventQueue::Reservation slot = shared_.events->Reserve(recording.outputUtf8.size() + sizeof(message) + 2);
        const EventDraft draft = RecordingRecoveredEvent(recording.outputUtf8, message);
        if (!slot || !shared_.events->PushReserved(std::move(slot), draft))
            shared_.events->PushState(draft);
    }
    recovery_.results.clear();
    if (recovery_.rerun) {
        recovery_.rerun = false;
        StartRecovery("rerun");
    }
}

void Engine::StopRecovery() {
    if (recovery_.worker.joinable()) {
        recovery_.cancel = 1;
        recovery_.worker.join();
        recovery_.results.clear();
        recovery_.rerun = false;
        LogInfo("[RecordingRecovery] pass canceled at shutdown; unfinished files stay for the next run");
    }
    // Shutdown leaves no repair running or waiting: a canceled pass gave its flag up above, and a deferred one never
    // started, so its interrupted mark goes with it. The final status snapshot is published here because nothing
    // republishes it once the recording is idle - a stopped runtime must not keep reporting a repair.
    recovery_.repairing.store(false, std::memory_order_release);
    recovery_.interrupted = false;
    if (children_)
        PublishRepairNotice();
    PublishStatus();
}

}  // namespace ce::engine
