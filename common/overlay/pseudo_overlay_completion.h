#pragma once

// Maps the shared-memory completion notification onto the controller pseudo overlay's
// text selection and back, so the pseudo overlay draws the same wording and warning
// color as the in-game overlay (common/capture/output_completion_notification.h). Kept out of
// runtime/desktop/pseudo_overlay_internal.h so the round trip is unit-testable.

#include <cstdint>

#include "common/capture/output_completion_notification.h"
#include "pseudo_overlay_visibility.h"
#include "common/ipc/shared_defs.h"

inline ce::pseudo_overlay::RecordingNotificationKind ToPseudoRecordingNotification(uint32_t notificationType) {
    switch (static_cast<OverlayNotificationType>(notificationType)) {
        case OverlayNotificationType::RecordingFinalizing:
            return ce::pseudo_overlay::RecordingNotificationKind::Finalizing;
        case OverlayNotificationType::RecordingSaved:
            return ce::pseudo_overlay::RecordingNotificationKind::Saved;
        case OverlayNotificationType::RecordingSavedDegraded:
            return ce::pseudo_overlay::RecordingNotificationKind::SavedDegraded;
        case OverlayNotificationType::RecordingCanceled:
            return ce::pseudo_overlay::RecordingNotificationKind::Canceled;
        case OverlayNotificationType::RecordingFailed:
            return ce::pseudo_overlay::RecordingNotificationKind::Failed;
        case OverlayNotificationType::StreamingEnded:
            return ce::pseudo_overlay::RecordingNotificationKind::StreamEnded;
        case OverlayNotificationType::StreamingEndedDegraded:
            return ce::pseudo_overlay::RecordingNotificationKind::StreamEndedDegraded;
        case OverlayNotificationType::StreamingFailed:
            return ce::pseudo_overlay::RecordingNotificationKind::StreamFailed;
        case OverlayNotificationType::RecordingSavedAudioDegraded:
            return ce::pseudo_overlay::RecordingNotificationKind::SavedAudioDegraded;
        case OverlayNotificationType::RecordingSavedAudioVideoDegraded:
            return ce::pseudo_overlay::RecordingNotificationKind::SavedAudioVideoDegraded;
        case OverlayNotificationType::StreamingEndedAudioDegraded:
            return ce::pseudo_overlay::RecordingNotificationKind::StreamEndedAudioDegraded;
        case OverlayNotificationType::StreamingEndedAudioVideoDegraded:
            return ce::pseudo_overlay::RecordingNotificationKind::StreamEndedAudioVideoDegraded;
        case OverlayNotificationType::ReplaySaving:
            return ce::pseudo_overlay::RecordingNotificationKind::ReplaySaving;
        case OverlayNotificationType::ReplaySaved:
            return ce::pseudo_overlay::RecordingNotificationKind::ReplaySaved;
        case OverlayNotificationType::ReplaySavedDegraded:
            return ce::pseudo_overlay::RecordingNotificationKind::ReplaySavedDegraded;
        case OverlayNotificationType::ReplaySavedAudioDegraded:
            return ce::pseudo_overlay::RecordingNotificationKind::ReplaySavedAudioDegraded;
        case OverlayNotificationType::ReplaySavedAudioVideoDegraded:
            return ce::pseudo_overlay::RecordingNotificationKind::ReplaySavedAudioVideoDegraded;
        case OverlayNotificationType::ReplayFailed:
            return ce::pseudo_overlay::RecordingNotificationKind::ReplayFailed;
        case OverlayNotificationType::ReplayBufferInactive:
            return ce::pseudo_overlay::RecordingNotificationKind::ReplayBufferInactive;
        case OverlayNotificationType::NoInjectTarget:
            return ce::pseudo_overlay::RecordingNotificationKind::NoInjectTarget;
        case OverlayNotificationType::MicrophoneMissing:
            return ce::pseudo_overlay::RecordingNotificationKind::MicrophoneMissing;
        case OverlayNotificationType::AudioOutputMissing:
            return ce::pseudo_overlay::RecordingNotificationKind::AudioOutputMissing;
        case OverlayNotificationType::MicrophoneSilent:
            return ce::pseudo_overlay::RecordingNotificationKind::MicrophoneSilent;
        case OverlayNotificationType::GpuSchedulingStuck:
            return ce::pseudo_overlay::RecordingNotificationKind::GpuSchedulingStuck;
        case OverlayNotificationType::RecordingRepairing:
            return ce::pseudo_overlay::RecordingNotificationKind::RecordingRepairing;
        default:
            return ce::pseudo_overlay::RecordingNotificationKind::None;
    }
}

// The completion a pseudo-overlay text kind shows, so its wording and warning color come
// from the same table as the in-game overlay (common/capture/output_completion_notification.h).
inline OverlayNotificationType ToOutputCompletionNotification(ce::pseudo_overlay::OverlayTextKind kind) {
    using Kind = ce::pseudo_overlay::OverlayTextKind;
    switch (kind) {
        case Kind::RecordingSaved:
            return OverlayNotificationType::RecordingSaved;
        case Kind::RecordingSavedDegraded:
            return OverlayNotificationType::RecordingSavedDegraded;
        case Kind::RecordingSavedAudioDegraded:
            return OverlayNotificationType::RecordingSavedAudioDegraded;
        case Kind::RecordingSavedAudioVideoDegraded:
            return OverlayNotificationType::RecordingSavedAudioVideoDegraded;
        case Kind::RecordingCanceled:
            return OverlayNotificationType::RecordingCanceled;
        case Kind::RecordingFailed:
            return OverlayNotificationType::RecordingFailed;
        case Kind::StreamingEnded:
            return OverlayNotificationType::StreamingEnded;
        case Kind::StreamingEndedDegraded:
            return OverlayNotificationType::StreamingEndedDegraded;
        case Kind::StreamingEndedAudioDegraded:
            return OverlayNotificationType::StreamingEndedAudioDegraded;
        case Kind::StreamingEndedAudioVideoDegraded:
            return OverlayNotificationType::StreamingEndedAudioVideoDegraded;
        case Kind::StreamingFailed:
            return OverlayNotificationType::StreamingFailed;
        case Kind::ReplaySaved:
            return OverlayNotificationType::ReplaySaved;
        case Kind::ReplaySavedDegraded:
            return OverlayNotificationType::ReplaySavedDegraded;
        case Kind::ReplaySavedAudioDegraded:
            return OverlayNotificationType::ReplaySavedAudioDegraded;
        case Kind::ReplaySavedAudioVideoDegraded:
            return OverlayNotificationType::ReplaySavedAudioVideoDegraded;
        case Kind::ReplayFailed:
            return OverlayNotificationType::ReplayFailed;
        case Kind::ReplayBufferInactive:
            return OverlayNotificationType::ReplayBufferInactive;
        case Kind::NoInjectTarget:
            return OverlayNotificationType::NoInjectTarget;
        case Kind::MicrophoneMissing:
            return OverlayNotificationType::MicrophoneMissing;
        case Kind::AudioOutputMissing:
            return OverlayNotificationType::AudioOutputMissing;
        case Kind::MicrophoneSilent:
            return OverlayNotificationType::MicrophoneSilent;
        case Kind::GpuSchedulingStuck:
            return OverlayNotificationType::GpuSchedulingStuck;
        case Kind::RecordingRepairing:
            return OverlayNotificationType::RecordingRepairing;
        default:
            return OverlayNotificationType::None;
    }
}
