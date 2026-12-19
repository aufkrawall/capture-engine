#pragma once

#include <cstdint>
#include <string_view>
#include <vector>

// One ordered record of a capture stream: audio with the format and the time it was captured at, or the start or end
// of a stream (a capture epoch). Every capture source of the engine delivers these.

enum class AudioPacketRecordType : uint8_t {
    Data,
    EpochStart,
    EndOfStream,
};

struct AudioPacket {
    std::vector<uint8_t> data;
    int64_t timestamp = 0;  // ms
    int channels = 0;
    int sampleRate = 0;
    int bitsPerSample = 0;
    int blockAlign = 0;
    int validBitsPerSample = 0;
    uint32_t channelMask = 0;
    bool isFloat = false;
    uint64_t devicePosition = 0;  // For debug drift analysis
    uint64_t qpcPosition = 0;     // Latency-compensated WASAPI packet QPC position in 100-ns units
    uint64_t rawQpcPosition = 0;  // Raw WASAPI GetBuffer QPC position in 100-ns units
    uint64_t streamLatency = 0;   // IAudioClient stream latency in 100-ns units used for compensation
    double stampSlew = 0.0;       // How fast a correction moves the stamps (stamp_correction.h), per time; > 0: earlier
    int64_t stampStepHns = 0;     // How far a correction moved the stamp at once, in silence, in 100-ns units; > 0: earlier
    uint64_t captureEpoch = 0;    // Successful WASAPI activation generation
    uint64_t endpointKey = 0;     // AudioEndpointKey of the endpoint this was heard on; 0 for a program's own audio
    uint64_t playedOn = 0;        // Of a program's own audio: the endpoint that plays it too, once that is known
    AudioPacketRecordType recordType = AudioPacketRecordType::Data;
    bool endOfStream = false;  // Legacy mirror of recordType==EndOfStream during protocol migration
};

// Tells endpoints apart whatever name they were asked for by: the same for "the default output" and for the device that is
// the default. Never 0.
inline uint64_t AudioEndpointKey(std::wstring_view endpointId) {
    uint64_t key = 14695981039346656037ull;  // FNV-1a
    for (const wchar_t ch : endpointId)
        key = (key ^ static_cast<uint64_t>(ch)) * 1099511628211ull;
    return key != 0 ? key : 1;
}
