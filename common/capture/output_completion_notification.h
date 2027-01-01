#pragma once

// User-facing text for the end of a recording or stream, and for what goes wrong while it runs. The in-game
// overlay (hook) and the controller's pseudo overlay both render these, so the wording lives in one place.
// A degraded completion names the track that lost content: an audio-only loss used to be
// reported as "video degraded" because only one degraded bit existed.

#include <cstdint>

#include "common/ipc/shared_defs.h"

namespace ce::output_completion {

struct CompletionText {
    const char* text = nullptr;  // nullptr: not a recording/stream completion notification
    bool warning = false;        // degraded or failed: drawn in the warning color
};

inline CompletionText DescribeOutputCompletion(OverlayNotificationType type) {
    switch (type) {
        case OverlayNotificationType::RecordingSaved:
            return {"Recording saved", false};
        case OverlayNotificationType::RecordingSavedDegraded:
            return {"Recording saved - video degraded", true};
        case OverlayNotificationType::RecordingSavedAudioDegraded:
            return {"Recording saved - audio degraded", true};
        case OverlayNotificationType::RecordingSavedAudioVideoDegraded:
            return {"Recording saved - audio and video degraded", true};
        case OverlayNotificationType::RecordingCanceled:
            return {"Recording canceled", false};
        case OverlayNotificationType::RecordingFailed:
            return {"Recording failed", true};
        case OverlayNotificationType::StreamingEnded:
            return {"Stream ended", false};
        case OverlayNotificationType::StreamingEndedDegraded:
            return {"Stream ended - video degraded", true};
        case OverlayNotificationType::StreamingEndedAudioDegraded:
            return {"Stream ended - audio degraded", true};
        case OverlayNotificationType::StreamingEndedAudioVideoDegraded:
            return {"Stream ended - audio and video degraded", true};
        case OverlayNotificationType::StreamingFailed:
            return {"Stream failed", true};
        case OverlayNotificationType::ReplaySaved:
            return {"Replay saved", false};
        case OverlayNotificationType::ReplaySavedDegraded:
            return {"Replay saved - video degraded", true};
        case OverlayNotificationType::ReplaySavedAudioDegraded:
            return {"Replay saved - audio degraded", true};
        case OverlayNotificationType::ReplaySavedAudioVideoDegraded:
            return {"Replay saved - audio and video degraded", true};
        case OverlayNotificationType::ReplayFailed:
            return {"Replay save failed", true};
        case OverlayNotificationType::ReplayBufferInactive:
            return {"Replay buffer inactive", true};
        case OverlayNotificationType::NoInjectTarget:
            return {"No injected game active", true};
        case OverlayNotificationType::MicrophoneMissing:
            return {"Microphone not connected - not recorded", true};
        case OverlayNotificationType::AudioOutputMissing:
            return {"Audio output not connected - not recorded", true};
        case OverlayNotificationType::MicrophoneSilent:
            return {"No sound from the microphone", true};
        case OverlayNotificationType::GpuSchedulingStuck:
            return {"GPU scheduling is stuck - restart the PC", true};
        case OverlayNotificationType::RecordingRepairing:
            return {"Repairing an interrupted recording...", false};
        default:
            return {};
    }
}

// One mapping from recording start failure code to the overlay notification both the media
// helper and the controller publish, so they never overwrite a specific start rejection
// (such as NoInjectTarget) with a generic failure notice.
inline OverlayNotificationType SelectStartFailureNotification(RecordingFailureCode failureCode, bool streaming) {
    if (failureCode == RecordingFailureCode::NoInjectTarget) {
        return OverlayNotificationType::NoInjectTarget;
    }
    return streaming ? OverlayNotificationType::StreamingFailed : OverlayNotificationType::RecordingFailed;
}

// Replay clip save notifications may appear while ReplayBuffering stays active (unlike recording
// finalization notices, which are idle-only so they never cover a newer recording).
inline bool IsReplayNotification(uint32_t type) {
    const auto notification = static_cast<OverlayNotificationType>(type);
    switch (notification) {
        case OverlayNotificationType::ReplaySaving:
        case OverlayNotificationType::ReplaySaved:
        case OverlayNotificationType::ReplaySavedDegraded:
        case OverlayNotificationType::ReplaySavedAudioDegraded:
        case OverlayNotificationType::ReplaySavedAudioVideoDegraded:
        case OverlayNotificationType::ReplayFailed:
        case OverlayNotificationType::ReplayBufferInactive:
            return true;
        default:
            return false;
    }
}

// A warning about the recording that is running right now.
inline bool IsLiveWarning(uint32_t type) {
    const auto notification = static_cast<OverlayNotificationType>(type);
    return notification == OverlayNotificationType::MicrophoneMissing ||
           notification == OverlayNotificationType::AudioOutputMissing ||
           notification == OverlayNotificationType::MicrophoneSilent ||
           notification == OverlayNotificationType::GpuSchedulingStuck;
}

// Finalization feedback (in progress or completed) is idle-only: it must not cover a
// newer recording. Replay notifications are excluded from the idle-only restriction when
// replay buffering continues.
inline bool IsRecordingFinalizationNotification(uint32_t type) {
    const auto notification = static_cast<OverlayNotificationType>(type);
    if (IsReplayNotification(type) || IsLiveWarning(type)) {
        return false;
    }
    return notification == OverlayNotificationType::RecordingFinalizing ||
           DescribeOutputCompletion(notification).text != nullptr;
}

// Every completion type, for overlay panels that size themselves to the widest text
// they may ever show.
inline constexpr OverlayNotificationType kOutputCompletionNotificationTypes[] = {
    OverlayNotificationType::RecordingSaved,
    OverlayNotificationType::RecordingSavedDegraded,
    OverlayNotificationType::RecordingSavedAudioDegraded,
    OverlayNotificationType::RecordingSavedAudioVideoDegraded,
    OverlayNotificationType::RecordingCanceled,
    OverlayNotificationType::RecordingFailed,
    OverlayNotificationType::StreamingEnded,
    OverlayNotificationType::StreamingEndedDegraded,
    OverlayNotificationType::StreamingEndedAudioDegraded,
    OverlayNotificationType::StreamingEndedAudioVideoDegraded,
    OverlayNotificationType::StreamingFailed,
    OverlayNotificationType::ReplaySaved,
    OverlayNotificationType::ReplaySavedDegraded,
    OverlayNotificationType::ReplaySavedAudioDegraded,
    OverlayNotificationType::ReplaySavedAudioVideoDegraded,
    OverlayNotificationType::ReplayFailed,
    OverlayNotificationType::ReplayBufferInactive,
    OverlayNotificationType::NoInjectTarget,
    OverlayNotificationType::MicrophoneMissing,
    OverlayNotificationType::AudioOutputMissing,
    OverlayNotificationType::MicrophoneSilent,
    OverlayNotificationType::GpuSchedulingStuck,
    OverlayNotificationType::RecordingRepairing,
};

}  // namespace ce::output_completion
