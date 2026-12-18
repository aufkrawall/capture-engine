#pragma once

// What is wrong with the sound of the running recording, while there is still time to do something about it: a source
// without its device, or a microphone nothing is heard from. The media engine publishes the bits
// (CaptureState::recordingAudioWarnings), the runtime's status passes them on, and a bit that appears is told to the
// player through both overlays.

#include <cstdint>

#include "common/ipc/shared_defs.h"

namespace ce::audio_warning {

inline constexpr uint32_t kOutputMissing = 1u << 0;
inline constexpr uint32_t kMicrophoneMissing = 1u << 1;
// Not one sound since the recording began, although the microphone is there: muted, or its switch is off.
inline constexpr uint32_t kMicrophoneSilent = 1u << 2;

// How long a warning stays on the overlay.
inline constexpr uint64_t kNotificationMs = 8000;

// The notice for bits that just appeared, None for none. The overlay has room for one: what is lost for good comes first.
inline OverlayNotificationType NotificationFor(uint32_t appeared) {
    if ((appeared & kMicrophoneMissing) != 0)
        return OverlayNotificationType::MicrophoneMissing;
    if ((appeared & kOutputMissing) != 0)
        return OverlayNotificationType::AudioOutputMissing;
    if ((appeared & kMicrophoneSilent) != 0)
        return OverlayNotificationType::MicrophoneSilent;
    return OverlayNotificationType::None;
}

}  // namespace ce::audio_warning
