#pragma once

// One recorded sound source: an output, a microphone or a program.

#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

#include "application_profile.h"

static constexpr int kMaxAudioSections = 8;

struct AudioConfig {
    enum SourceType { SystemAudio, Microphone, AppAudio };

    bool enabled;
    std::string device;       // Device ID or Name
    std::string processName;  // Process name for app audio (e.g., "chrome.exe")
    DWORD processId = 0;      // Optional explicit PID (0 = use processName)
    SourceType sourceType = SystemAudio;
    std::vector<int> tracks;  // Target tracks
    std::string codec;
    int bitrate = 0;         // kbps; 0 = use codec default
    std::string sampleRate;  // "default", "44100", "48000", "96000"
    std::string bitDepth;    // "default", "16", "24", "32"
    bool downmix = false;
    int outputChannels = 0;          // resolved internal track layout; 0 = stereo fallback
    uint32_t outputChannelMask = 0;  // WAVEFORMATEXTENSIBLE/FFmpeg-compatible channel mask
    std::string trackTitle;          // resolved title of the track this source's encoder writes; "" = its number
    // How late this source's sound arrives compared to the picture, in ms; the picture and the faster sources wait for the
    // longest one. It belongs to the device: an output's is measured (audio_latency_probe.h) unless [AudioSync]
    // audio_capture_latency_ms or the section's capture_latency_ms names it, and a program has that of the output it plays
    // on. A microphone never takes an output's, only mic_capture_latency_ms or its section's own.
    float captureLatencyMs = 0.0f;
    // captureLatencyMs is what was measured for the output this source hears, not a wish of the settings. Where that
    // output changes during a recording, the new one's delay takes its place.
    bool captureLatencyMeasured = false;
    // Of a program: its sound is left out of a track that records the output it plays on anyway, where it would be heard
    // twice. The output can change while recording.
    bool onlyWhereOutputIsNot = false;
    // More-specific (or later equally specific) profile selectors that own
    // matching processes instead of this profile-local audio source.
    std::vector<WhitelistEntry> processExclusions;
};
