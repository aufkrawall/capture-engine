#pragma once

#include <cstdint>
#include "common/capture/output_completion_notification.h"
#include "recording_indicator_policy.h"

namespace ce::pseudo_overlay {

// What [DesktopOverlay] mode asks for: the recording dot, the "NOT RECORDING" warning, both, or neither of them - mode 3
// keeps the startup text and every message (a saved clip, an overloaded encoder) without the reminder.
enum Mode : int {
    kModeIndicator = 0,
    kModeWarningAndIndicator = 1,
    kModeWarningOnly = 2,
    kModeMessagesOnly = 3,
};

inline constexpr bool ModeShowsIndicator(int mode) {
    return mode == kModeIndicator || mode == kModeWarningAndIndicator;
}

inline constexpr bool ModeWarnsWhenNotRecording(int mode) {
    return mode == kModeWarningAndIndicator || mode == kModeWarningOnly;
}

enum class RecordingNotificationKind : uint8_t {
    None = 0,
    Finalizing,
    Saved,
    SavedDegraded,
    Canceled,
    Failed,
    StreamEnded,
    StreamEndedDegraded,
    StreamFailed,
    // SavedDegraded / StreamEndedDegraded above are VIDEO degraded.
    SavedAudioDegraded,
    SavedAudioVideoDegraded,
    StreamEndedAudioDegraded,
    StreamEndedAudioVideoDegraded,
    ReplaySaving,
    ReplaySaved,
    ReplaySavedDegraded,
    ReplaySavedAudioDegraded,
    ReplaySavedAudioVideoDegraded,
    ReplayFailed,
    ReplayBufferInactive,
    NoInjectTarget,
    MicrophoneMissing,
    AudioOutputMissing,
    MicrophoneSilent,
    GpuSchedulingStuck,
    RecordingRepairing,
};

// Pure, Windows-free decision for whether the controller-side pseudo-overlay should have
// ANY visible window this update. Extracted from the live overlay so the visibility policy
// can be unit-tested without GDI / shared memory, mirroring the focus-grace helper pattern.
//
// Invariant enforced here (and the reason this helper exists): the "NOT RECORDING" warning
// is mutually exclusive with pending and active recording states. A stale `warnVisible`
// flag can therefore never keep a layered topmost window alive once recording startup has
// begun. During an established mode-2 recording, the sanctioned overlay activity is
// recording-health warning and screenshot feedback; finalization feedback is idle-only,
// while pending startup text is shown before that established-recording contract begins.
struct OverlayVisibilityInputs {
    int mode = kModeIndicator;
    ce::recording_indicator::State recordingState = ce::recording_indicator::State::Idle;
    bool warnVisible = false;  // NOT-RECORDING blink phase currently "on"
    bool showEncoderOverloadWarn = true;
    bool ghostActive = false;  // alwaysRender keepalive (1px alpha ghost)
    uint64_t nowMs = 0;
    uint64_t overloadWarnUntilMs = 0;      // 0 = no overload warning pending
    uint64_t screenshotNotifyUntilMs = 0;  // 0 = no screenshot notification pending
    uint64_t recordingNotifyUntilMs = 0;  // 0 = no recording finalization notification pending
    RecordingNotificationKind recordingNotification = RecordingNotificationKind::None;
    // Media has armed a screen-grab capture pipeline that is about to record the desktop.
    // Screen capture records the composited screen, so the pending startup status must be
    // dark before the first captured frame; the live REC indicator is unaffected because
    // media clears the request at the same moment it publishes live recording.
    bool statusDarkForCapture = false;
};

// The startup status is the only element suppressed by the capture-dark request: idle
// feedback is not on screen during a recording start, and live indicators are governed by
// the resolved recording state after media releases the request.
inline bool IsStartupStatusDarkForCapture(const OverlayVisibilityInputs& in) {
    return in.statusDarkForCapture && ce::recording_indicator::IsStarting(in.recordingState);
}

enum class OverlayTextKind : uint8_t {
    None = 0,
    Starting,
    NotRecording,
    EncoderOverload,
    Screenshot,
    RecordingFinalizing,
    RecordingSaved,
    RecordingSavedDegraded,
    RecordingCanceled,
    RecordingFailed,
    StreamingEnded,
    StreamingEndedDegraded,
    StreamingFailed,
    RecordingSavedAudioDegraded,
    RecordingSavedAudioVideoDegraded,
    StreamingEndedAudioDegraded,
    StreamingEndedAudioVideoDegraded,
    ReplaySaving,
    ReplaySaved,
    ReplaySavedDegraded,
    ReplaySavedAudioDegraded,
    ReplaySavedAudioVideoDegraded,
    ReplayFailed,
    ReplayBufferInactive,
    NoInjectTarget,
    MicrophoneMissing,
    AudioOutputMissing,
    MicrophoneSilent,
    GpuSchedulingStuck,
    RecordingRepairing,
};

inline bool IsReplayNotificationKind(RecordingNotificationKind kind) {
    switch (kind) {
        case RecordingNotificationKind::ReplaySaving:
        case RecordingNotificationKind::ReplaySaved:
        case RecordingNotificationKind::ReplaySavedDegraded:
        case RecordingNotificationKind::ReplaySavedAudioDegraded:
        case RecordingNotificationKind::ReplaySavedAudioVideoDegraded:
        case RecordingNotificationKind::ReplayFailed:
        case RecordingNotificationKind::ReplayBufferInactive:
            return true;
        default:
            return false;
    }
}

inline bool IsLiveWarningKind(RecordingNotificationKind kind) {
    return kind == RecordingNotificationKind::MicrophoneMissing ||
           kind == RecordingNotificationKind::AudioOutputMissing || kind == RecordingNotificationKind::MicrophoneSilent ||
           kind == RecordingNotificationKind::GpuSchedulingStuck;
}

// A replay clip notification belongs to the buffered session that produced it: it is shown
// while that session starts and while it keeps buffering. A session that has moved on to a
// plain recording, or that is starting one, has nothing to do with the clip any more.
inline bool AllowsReplayNotification(ce::recording_indicator::State state) {
    return state == ce::recording_indicator::State::Idle || state == ce::recording_indicator::State::StartingReplay ||
           state == ce::recording_indicator::State::ReplayBuffering;
}

// The single rule every overlay applies to a shared-memory notification. The in-game overlay
// and the controller pseudo overlay both call this, so a notification can never be shown by
// one surface and dropped by the other. Both overloads agree on every verdict, including
// "nothing to draw" for None and for a value this build does not know.
//
// - Replay feedback follows AllowsReplayNotification.
// - Screenshots are feedback on the user's own action and are never held back.
// - A warning about the sound belongs to the recording that runs: it ends with it.
// - Finalization feedback (in progress or finished) is idle-only: it must not cover a newer
//   recording, which is why it cannot appear during a buffering or recording state.
inline bool AllowsOverlayNotification(ce::recording_indicator::State state, OverlayNotificationType type) {
    switch (type) {
        case OverlayNotificationType::ScreenshotSaved:
        case OverlayNotificationType::ScreenshotSavedColorUnverified:
        case OverlayNotificationType::ScreenshotFailed:
            return true;
        case OverlayNotificationType::None:
            return false;
        default:
            break;
    }
    if (ce::output_completion::IsReplayNotification(static_cast<uint32_t>(type))) {
        return AllowsReplayNotification(state);
    }
    if (ce::output_completion::IsLiveWarning(static_cast<uint32_t>(type))) {
        return ce::recording_indicator::IsRecording(state);
    }
    if (ce::output_completion::IsRecordingFinalizationNotification(static_cast<uint32_t>(type))) {
        return state == ce::recording_indicator::State::Idle;
    }
    // A newer producer's notification: drawing a text this build cannot name would be worse
    // than showing nothing.
    return false;
}

// The same rule for the pseudo overlay's own vocabulary, which has no separate "other" kind:
// every other kind it carries is a recording or stream completion.
inline bool AllowsOverlayNotification(ce::recording_indicator::State state, RecordingNotificationKind kind) {
    if (IsReplayNotificationKind(kind)) {
        return AllowsReplayNotification(state);
    }
    if (IsLiveWarningKind(kind)) {
        return ce::recording_indicator::IsRecording(state);
    }
    if (kind == RecordingNotificationKind::RecordingRepairing) {
        return state == ce::recording_indicator::State::Idle;
    }
    if (kind == RecordingNotificationKind::None ||
        static_cast<uint32_t>(kind) > static_cast<uint32_t>(RecordingNotificationKind::NoInjectTarget)) {
        return false;
    }
    return state == ce::recording_indicator::State::Idle;
}

inline OverlayTextKind SelectPseudoOverlayText(const OverlayVisibilityInputs& in) {
    if (ce::recording_indicator::IsStarting(in.recordingState)) {
        if (in.statusDarkForCapture) {
            return OverlayTextKind::None;
        }
        return in.mode != kModeIndicator ? OverlayTextKind::Starting : OverlayTextKind::None;
    }
    if (in.screenshotNotifyUntilMs != 0 && in.nowMs < in.screenshotNotifyUntilMs) {
        return OverlayTextKind::Screenshot;
    }
    const bool allowNotification = AllowsOverlayNotification(in.recordingState, in.recordingNotification);
    if (allowNotification && in.recordingNotifyUntilMs != 0 && in.nowMs < in.recordingNotifyUntilMs) {
        switch (in.recordingNotification) {
            case RecordingNotificationKind::Finalizing:
                return OverlayTextKind::RecordingFinalizing;
            case RecordingNotificationKind::Saved:
                return OverlayTextKind::RecordingSaved;
            case RecordingNotificationKind::SavedDegraded:
                return OverlayTextKind::RecordingSavedDegraded;
            case RecordingNotificationKind::Canceled:
                return OverlayTextKind::RecordingCanceled;
            case RecordingNotificationKind::Failed:
                return OverlayTextKind::RecordingFailed;
            case RecordingNotificationKind::StreamEnded:
                return OverlayTextKind::StreamingEnded;
            case RecordingNotificationKind::StreamEndedDegraded:
                return OverlayTextKind::StreamingEndedDegraded;
            case RecordingNotificationKind::StreamFailed:
                return OverlayTextKind::StreamingFailed;
            case RecordingNotificationKind::SavedAudioDegraded:
                return OverlayTextKind::RecordingSavedAudioDegraded;
            case RecordingNotificationKind::SavedAudioVideoDegraded:
                return OverlayTextKind::RecordingSavedAudioVideoDegraded;
            case RecordingNotificationKind::StreamEndedAudioDegraded:
                return OverlayTextKind::StreamingEndedAudioDegraded;
            case RecordingNotificationKind::StreamEndedAudioVideoDegraded:
                return OverlayTextKind::StreamingEndedAudioVideoDegraded;
            case RecordingNotificationKind::ReplaySaving:
                return OverlayTextKind::ReplaySaving;
            case RecordingNotificationKind::ReplaySaved:
                return OverlayTextKind::ReplaySaved;
            case RecordingNotificationKind::ReplaySavedDegraded:
                return OverlayTextKind::ReplaySavedDegraded;
            case RecordingNotificationKind::ReplaySavedAudioDegraded:
                return OverlayTextKind::ReplaySavedAudioDegraded;
            case RecordingNotificationKind::ReplaySavedAudioVideoDegraded:
                return OverlayTextKind::ReplaySavedAudioVideoDegraded;
            case RecordingNotificationKind::ReplayFailed:
                return OverlayTextKind::ReplayFailed;
            case RecordingNotificationKind::ReplayBufferInactive:
                return OverlayTextKind::ReplayBufferInactive;
            case RecordingNotificationKind::NoInjectTarget:
                return OverlayTextKind::NoInjectTarget;
            case RecordingNotificationKind::MicrophoneMissing:
                return OverlayTextKind::MicrophoneMissing;
            case RecordingNotificationKind::AudioOutputMissing:
                return OverlayTextKind::AudioOutputMissing;
            case RecordingNotificationKind::MicrophoneSilent:
                return OverlayTextKind::MicrophoneSilent;
            case RecordingNotificationKind::GpuSchedulingStuck:
                return OverlayTextKind::GpuSchedulingStuck;
            case RecordingNotificationKind::RecordingRepairing:
                // It can last many minutes, so it takes turns with the blinking warning below instead of hiding it.
                if (in.warnVisible)
                    break;
                return OverlayTextKind::RecordingRepairing;
            default:
                break;
        }
    }
    if (in.showEncoderOverloadWarn && in.overloadWarnUntilMs != 0 && in.nowMs < in.overloadWarnUntilMs) {
        return OverlayTextKind::EncoderOverload;
    }
    if (in.warnVisible && in.recordingState == ce::recording_indicator::State::Idle) {
        return OverlayTextKind::NotRecording;
    }
    return OverlayTextKind::None;
}

inline bool ShouldPseudoOverlayBeVisible(const OverlayVisibilityInputs& in) {
    const bool showIndicator =
        ce::recording_indicator::IsVisible(in.recordingState) && ModeShowsIndicator(in.mode) &&
        !IsStartupStatusDarkForCapture(in);
    return showIndicator || SelectPseudoOverlayText(in) != OverlayTextKind::None || in.ghostActive;
}

}  // namespace ce::pseudo_overlay
