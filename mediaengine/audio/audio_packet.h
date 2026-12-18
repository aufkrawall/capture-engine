#pragma once

#include <cstdint>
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
    uint64_t captureEpoch = 0;    // Successful WASAPI activation generation
    AudioPacketRecordType recordType = AudioPacketRecordType::Data;
    bool endOfStream = false;  // Legacy mirror of recordType==EndOfStream during protocol migration
};
