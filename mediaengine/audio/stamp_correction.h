#pragma once

#include <cstddef>
#include <cstdint>

#include "audio_packet.h"

namespace ce::audio {

bool IsAudio(const AudioPacket& packet);
size_t PacketFrames(const AudioPacket& packet);
int64_t FramesToHns(size_t frames, int rate);
void MoveEarlier(AudioPacket& packet, int64_t hns);

// Corrects the time stamps of one stream without anybody hearing it.
//
// The correction moves by at most 0.025 percent of the playing time, 0.4 cent of pitch and far below what can be heard,
// faster only in silence. It moves at once where nothing of the stream has been recorded yet: before the recording
// begins, and where a new capture epoch joins it.
class StampCorrection {
public:
    static constexpr double kSlewPerSecond = 250e-6;

    // `packet` holds audio. `recordingStart`: in the packets' time; 0 until it is known.
    void Apply(AudioPacket& packet, int64_t wantedHns, int64_t recordingStart);
    // The same without a wish: the correction stays what it is.
    void Keep(AudioPacket& packet);

    // How much earlier than its stamp a packet is placed.
    int64_t Hns() const {
        return hns_;
    }
    // For a stream that continues another one's sound at a place of its own.
    void Set(int64_t hns) {
        hns_ = hns;
    }
    void Reset() {
        *this = {};
    }

private:
    int64_t hns_ = 0;
    uint64_t epoch_ = 0;
    bool silentBefore_ = false;
};

}  // namespace ce::audio
