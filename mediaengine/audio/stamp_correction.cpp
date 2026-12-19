#include "stamp_correction.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "audio_time_utils.h"

namespace ce::audio {
namespace {

constexpr int64_t kSecondHns = 10'000'000;
constexpr float kSilence = 1e-5f;  // -100 dBFS

bool IsSilent(const AudioPacket& packet) {
    if (!packet.isFloat || packet.bitsPerSample != 32) {
        return std::all_of(packet.data.begin(), packet.data.end(), [](uint8_t byte) { return byte == 0; });
    }
    const size_t samples = packet.data.size() / sizeof(float);
    for (size_t index = 0; index < samples; ++index) {
        float value = 0.0f;
        std::memcpy(&value, packet.data.data() + index * sizeof(float), sizeof(value));
        if (std::abs(value) > kSilence) {
            return false;
        }
    }
    return true;
}

}  // namespace

bool IsAudio(const AudioPacket& packet) {
    return packet.recordType == AudioPacketRecordType::Data && !packet.endOfStream && !packet.data.empty() &&
           packet.sampleRate > 0 && packet.blockAlign > 0;
}

size_t PacketFrames(const AudioPacket& packet) {
    return packet.data.size() / static_cast<size_t>(packet.blockAlign);
}

int64_t FramesToHns(size_t frames, int rate) {
    return static_cast<int64_t>(std::llround(static_cast<double>(frames) * kSecondHns / rate));
}

void MoveEarlier(AudioPacket& packet, int64_t hns) {
    packet.qpcPosition = static_cast<uint64_t>(std::max<int64_t>(1, static_cast<int64_t>(packet.qpcPosition) - hns));
    packet.timestamp = static_cast<int64_t>(HundredNanosecondsToMilliseconds(packet.qpcPosition));
}

void StampCorrection::Apply(AudioPacket& packet, int64_t wantedHns, int64_t recordingStart) {
    const bool silent = IsSilent(packet);
    const int64_t lengthHns = FramesToHns(PacketFrames(packet), packet.sampleRate);
    const bool joins = packet.captureEpoch != epoch_;
    const bool recorded =
        recordingStart > 0 && static_cast<int64_t>(packet.qpcPosition) + lengthHns - hns_ > recordingStart;
    if (joins || !recorded) {
        hns_ = wantedHns;
    } else {
        // In silence the packet may move by half its length: what has to be cut or filled is then inside it, and the
        // sound that follows keeps its beginning.
        const int64_t step =
            silent && silentBefore_
                ? lengthHns / 2
                : std::max<int64_t>(1, static_cast<int64_t>(static_cast<double>(lengthHns) * kSlewPerSecond));
        const int64_t moved = std::clamp(wantedHns - hns_, -step, step);
        hns_ += moved;
        const double slew = static_cast<double>(moved) / static_cast<double>(std::max<int64_t>(1, lengthHns));
        if (std::abs(slew) <= 2.0 * kSlewPerSecond) {
            packet.stampSlew = slew;
        } else {
            packet.stampStepHns = moved;
        }
    }
    epoch_ = packet.captureEpoch;
    silentBefore_ = silent;
    MoveEarlier(packet, hns_);
}

void StampCorrection::Keep(AudioPacket& packet) {
    epoch_ = packet.captureEpoch;
    silentBefore_ = IsSilent(packet);
    MoveEarlier(packet, hns_);
}

}  // namespace ce::audio
