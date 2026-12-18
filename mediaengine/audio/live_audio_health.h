#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "common/capture/recording_audio_warnings.h"

// Watches the devices of a running recording and says what is wrong with them (common/capture/recording_audio_warnings.h).

namespace ce::audio {

class LiveAudioHealth {
public:
    // Switching to another default device or re-plugging one takes less; what lasts longer is worth a word.
    static constexpr int64_t kMissingAfterMs = 2000;
    // A microphone hears at least its own noise, unless a filter between it and Windows mutes everything but speech, so
    // silence has to last before it says anything.
    static constexpr int64_t kSilentAfterMs = 20000;
    static constexpr float kSilencePeak = 1.0e-4f;  // -80 dBFS

    explicit LiveAudioHealth(size_t sources = 0) : sources_(sources) {}

    // Whether the samples of `source` still matter: only until the first sound.
    bool IsListeningTo(size_t source) const {
        return source < sources_.size() && !sources_[source].heard;
    }
    void Hear(size_t source, const float* samples, size_t count) {
        for (size_t index = 0; index < count; ++index) {
            if (std::abs(samples[index]) > kSilencePeak) {
                sources_[source].heard = true;
                return;
            }
        }
    }

    // The warnings one source deserves at `nowMs`. Called while the recording runs; the first call is its beginning.
    uint32_t Observe(size_t source, bool microphone, bool hasDevice, int64_t nowMs) {
        if (source >= sources_.size())
            return 0;
        Source& state = sources_[source];
        if (state.hasDevice != hasDevice || !state.observed) {
            state.hasDevice = hasDevice;
            state.observed = true;
            state.sinceMs = nowMs;
        }
        const int64_t lastedMs = nowMs - state.sinceMs;
        if (!hasDevice) {
            if (lastedMs < kMissingAfterMs)
                return 0;
            return microphone ? ce::audio_warning::kMicrophoneMissing : ce::audio_warning::kOutputMissing;
        }
        return microphone && !state.heard && lastedMs >= kSilentAfterMs ? ce::audio_warning::kMicrophoneSilent : 0;
    }

private:
    struct Source {
        bool observed = false;
        bool hasDevice = false;
        bool heard = false;
        int64_t sinceMs = 0;  // how long the device has been there, or gone
    };
    std::vector<Source> sources_;
};

}  // namespace ce::audio
