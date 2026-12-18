// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// How loud each connected sound device is right now, for the Audio page's list of devices.
//
// Reading costs nothing a person could notice: Windows meters every output by itself, so no stream is opened and no
// headset changes its mode. A microphone is only metered while somebody records it. Listen() records one for a few
// seconds, only ever on a person's press, because opening a Bluetooth headset's microphone switches the headset to call
// quality.

#include <cmath>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ce::frontend::webui {

struct AudioLevelEntry {
    std::string id;  // the endpoint id, as the device list names it
    bool capture = false;
    bool is_default = false;         // the Windows default device of its kind
    bool is_communications = false;  // the one Windows uses for calls
    // 0 (silent) to 100 (full scale); absent for a microphone nobody records at the moment.
    std::optional<uint32_t> level;
};

struct AudioLevels {
    bool available = false;  // false: Windows did not answer
    std::vector<AudioLevelEntry> endpoints;
};

enum class ListenOutcome {
    Listening,
    Stopped,
    UnknownDevice,  // no connected microphone has that id
    Denied,         // Windows keeps apps from using microphones
    Failed,
};

inline constexpr uint32_t kMicrophoneTestSeconds = 15;

// Where a peak of full scale 1.0 stands on the bar: in decibels, as ears hear it, with -60 dB as its left end.
inline uint32_t LevelOfPeak(float peak) {
    if (!(peak > 0.0f))
        return 0;
    const float position = (20.0f * std::log10(peak) + 60.0f) / 60.0f * 100.0f;
    return position <= 0.0f ? 0u : position >= 100.0f ? 100u : static_cast<uint32_t>(std::lround(position));
}

// The machine's devices. Safe to call from several threads.
class AudioLevelMeter {
public:
    AudioLevelMeter();
    ~AudioLevelMeter();
    AudioLevelMeter(const AudioLevelMeter&) = delete;
    AudioLevelMeter& operator=(const AudioLevelMeter&) = delete;

    AudioLevels Read();
    // Records the microphone `id` for kMicrophoneTestSeconds so Read() has a level for it; one at a time, and "" stops it.
    // Nothing of what it hears is kept.
    ListenOutcome Listen(std::string_view id);

private:
    class Microphone;
    std::mutex listenMutex_;  // one Listen() after the other
    std::mutex mutex_;        // microphone_; never held while a device is opened or closed
    std::shared_ptr<Microphone> microphone_;
};

}  // namespace ce::frontend::webui
