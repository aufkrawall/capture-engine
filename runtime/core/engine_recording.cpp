// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The engine's recording commands: which mode may start, stop or replace which, for clients and hotkeys alike.

#include "runtime/core/engine_internal.h"

#include "common/config/live_stream_config.h"
#include "common/ipc/shared_defs.h"
#include "common/logging/logging.h"

#include <utility>

namespace ce::engine {
namespace {

int32_t ModeOf(RecordingStartIntent intent) {
    if (intent == RecordingStartIntent::ReplayBuffer)
        return CE_MODE_REPLAY_BUFFER;
    if (intent == RecordingStartIntent::Streaming)
        return CE_MODE_STREAM;
    return intent == RecordingStartIntent::AudioOnly ? CE_MODE_AUDIO_ONLY : CE_MODE_VIDEO;
}

RecordingStartIntent IntentOf(int32_t mode) {
    if (mode == CE_MODE_REPLAY_BUFFER)
        return RecordingStartIntent::ReplayBuffer;
    if (mode == CE_MODE_STREAM)
        return RecordingStartIntent::Streaming;
    return mode == CE_MODE_AUDIO_ONLY ? RecordingStartIntent::AudioOnly : RecordingStartIntent::Video;
}

const char* ReasonOr(const std::string& text, const char* fallback) {
    return text.empty() ? fallback : text.c_str();
}

}  // namespace

// Recording commands share one admission policy with the hotkeys; RecordingSession owns the toggle semantics.
ce_status_t Engine::RunRecordingCommand(const Command& command, std::string& message) {
    const ce::controller::RecordingSnapshot before = recording_->Snapshot();
    const bool replayActive = before.requested && activeRecordingMode_ == CE_MODE_REPLAY_BUFFER;
    const bool toReplay = command.mode == CE_MODE_REPLAY_BUFFER;
    // An accidental replay hotkey must never interrupt a live recording: refused before anything changes.
    if (command.kind == CommandKind::ToggleRecording && toReplay && before.requested && !replayActive) {
        message = "cannot toggle replay buffer while a regular recording is active";
        return CE_E_BUSY;
    }
    const bool streamActive = before.requested && activeRecordingMode_ == CE_MODE_STREAM;
    const bool toStream = command.mode == CE_MODE_STREAM;
    const bool regularActive = before.requested && !replayActive;
    // The record key must never take a live stream off the air, nor the stream key cut a recording short: each is
    // ended by its own toggle or by a stop.
    if (command.kind == CommandKind::ToggleRecording && regularActive && streamActive != toStream) {
        message = streamActive ? "cannot start a recording while a stream is live"
                               : "cannot start a stream while a recording is active";
        return CE_E_BUSY;
    }
    // Refused before a running replay buffer is stopped for a stream that cannot start.
    if ((command.kind == CommandKind::StartRecording || command.kind == CommandKind::ToggleRecording) && toStream &&
        !regularActive) {
        std::string reason;
        if (!ce::live_stream::StreamingOffered(parts_.settings->Current(), &reason)) {
            children_->PublishNotification(OverlayNotificationType::StreamingFailed, clock_.nowMs() + 7000ULL);
            message = "cannot start a stream: " + reason;
            return CE_E_INVALID_STATE;
        }
    }
    // A start or a toggle of a regular mode replaces a running replay buffer: the buffer stops and the recording
    // starts on the freed endpoints, and the smart mode brings the buffer back when that recording ends.
    const bool handoff = replayActive && !toReplay &&
                         (command.kind == CommandKind::StartRecording ||
                          command.kind == CommandKind::ToggleRecording);
    const bool stopping = handoff || command.kind == CommandKind::StopRecording ||
                          (command.kind == CommandKind::ToggleRecording && before.requested);
    if (stopping && before.requested) {
        // State first, then the event: a client that sees STOPPING already reads it in the status.
        publishedRecordingState_ = CE_RECORDING_STOPPING;
        PublishStatus();
        shared_.events->PushState(RecordingStateEvent(0, before.request, CE_RECORDING_STOPPING,
                                                      activeRecordingMode_, 0));
    }
    const char* reason = ReasonOr(command.text, command.kind == CommandKind::StopRecording ? "client stop"
                                                                                          : "client toggle");
    switch (command.kind) {
        case CommandKind::StartRecording:
        case CommandKind::StopRecording:
        case CommandKind::ToggleRecording:
            break;  // the shared policy below: stop a running recording, then start the requested mode
        case CommandKind::SaveReplay: {
            if (!replayActive) {
                children_->PublishNotification(OverlayNotificationType::ReplayBufferInactive, clock_.nowMs() + 3000ULL);
                message = "replay buffer is not active";
                return CE_E_INVALID_STATE;
            }
            if (!children_->Ready(ce::runtime::HostChild::Media)) {
                message = "replay buffer is not ready yet";  // the media helper is gone or still starting
                return CE_E_INVALID_STATE;
            }
            const auto outcome = recording_->SaveReplay(ReasonOr(command.text, "client save replay"));
            if (outcome == ce::controller::CommandOutcome::Accepted)
                return CE_OK;
            if (outcome == ce::controller::CommandOutcome::Rejected) {
                message = "replay buffer is empty or a save is already in progress";
                return CE_E_BUSY;
            }
            message = "the media helper did not answer the replay save";
            return CE_E_IPC;
        }
        default:
            message = "unknown recording command";
            return CE_E_INVALID_ARGUMENT;
    }
    // A command that arrives before a planned restart decides instead of it.
    const bool canceledRestart = std::exchange(crashRestart_, std::nullopt).has_value();
    // A stop or a toggle while a restart is planned ends that restart, not a recording: the last state event told
    // clients a start follows (failure kRecordingFailureRestarting), so the cancellation goes out as a plain IDLE
    // event, and a toggle against the pending restart must not turn into a start.
    if (canceledRestart && !before.requested &&
        (command.kind == CommandKind::StopRecording || command.kind == CommandKind::ToggleRecording)) {
        pendingFailure_ = 0;
        republishRecordingState_ = true;
        return CE_OK;
    }
    if (command.kind == CommandKind::StopRecording && !before.requested) {
        message = "no recording is requested";
        return CE_E_INVALID_STATE;
    }
    if (command.kind == CommandKind::StartRecording && before.requested && !handoff) {
        message = "a recording is already requested";
        return CE_E_INVALID_STATE;
    }
    if (replayActive) {
        // The buffer stops first: a stop or a toggle to replay ends there, a handoff starts the recording below.
        if (!recording_->Stop(reason)) {
            message = "a helper did not acknowledge the stop";
            return CE_E_IPC;
        }
        // The stop may have waited for a clip the media was already writing: one last read announces it instead of
        // dropping it, under the session that is ending (its request is still the current one).
        PollReplaySave(false);
        resumeReplayAfterRecording_ = handoff && parts_.settings->Current().replayBuffer.resumeAfterRecording;
        if (!handoff)
            return CE_OK;
    }
    // Nothing requested starts a recording; a regular recording is stopped, and the handoff start happens here too.
    const bool stopsRegular = regularActive;
    const auto outcome = recording_->Toggle(IntentOf(command.mode), reason);
    if (outcome != ce::controller::CommandOutcome::Accepted) {
        // A handoff whose recording did not start must not bring the buffer back after a later, unrelated recording.
        if (handoff)
            resumeReplayAfterRecording_ = false;
        message = stopsRegular ? "a helper did not acknowledge the stop" : "recording did not start";
        return stopsRegular ? CE_E_IPC : CE_E_PROCESS;
    }
    if (stopsRegular) {
        // Smart mode: the recording that replaced the replay buffer ended, so the buffer comes back on its own.
        pendingResumeReplay_ = resumeReplayAfterRecording_;
        resumeReplayAfterRecording_ = false;
    }
    return CE_OK;
}

// The media process is gone while the user still wants the recording: without a restart nothing is recorded until they
// notice. A stream is left alone: going on air again is the user's decision.
bool Engine::PlanCrashRestart() {
    if (stopping_ || activeRecordingMode_ == CE_MODE_STREAM)
        return false;
    if (!crashRestartPolicy_.Admit(clock_.nowMs())) {
        LogError("[Controller] Media process crashed again after %u restarts in a row; the recording stays off",
                 crashRestartPolicy_.InARow());
        return false;
    }
    LogWarn("[Controller] Media process crashed while recording; starting the recording again (mode=%d restart=%u/%u)",
            activeRecordingMode_, crashRestartPolicy_.InARow(), ce::controller::CrashRestartPolicy::kMaxInARow);
    crashRestart_ = CrashRestart{activeRecordingMode_, resumeReplayAfterRecording_};
    return true;
}

// Through the same command path a client uses, so admission and the published state agree.
void Engine::RunCrashRestart() {
    if (!crashRestart_)
        return;
    const CrashRestart restart = *std::exchange(crashRestart_, std::nullopt);
    Command command;
    command.kind = CommandKind::StartRecording;
    command.mode = restart.mode;
    command.text = "restart after media crash";
    std::string message;
    if (RunRecordingCommand(command, message) == CE_OK) {
        resumeReplayAfterRecording_ = restart.resumeReplayAfterwards;
        // Held until this recording reports live: one that fails before that is a failed restart (OnFailed).
        crashRestartRequest_ = recording_->Snapshot().request;
        return;
    }
    LogError("[Controller] Restart after the media crash was refused: %s", message.c_str());
    // Clients were told that a start follows; this IDLE takes it back.
    pendingFailure_ = (std::max)(pendingFailure_, kRecordingFailureIntegrity);
}

void Engine::OnStartIntent(RecordingStartIntent intent) {
    if (intent != RecordingStartIntent::Idle)
        activeRecordingMode_ = ModeOf(intent);
    if (desktop_)
        desktop_->OnStartIntent(intent);
}

}  // namespace ce::engine
