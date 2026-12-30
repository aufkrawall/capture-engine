#pragma once

// Bounds what a VBR recording may save up in quiet parts and spend later.
//
// NVENC keeps `average / fps - packet` of every frame on account for the whole
// session: minutes of menu or black picture were followed by minutes at the
// maximum bitrate. This class keeps the same account. When a keyframe is due
// and the account would outgrow the reserve before the next one, the encoder's
// rate control is to start anew with it, which empties the account. Neither
// bitrate is ever changed: a lowered average starved the first frames of the
// next scene. Measurements: llm-wiki/nvenc-bitrate-reserve.md.
//
// Belongs to the thread that drives the encoder.

#include <cstdint>

namespace ce::media {

class EncoderBitrateReserve {
public:
    // How long a full reserve lasts at the maximum bitrate. NVENC takes a few
    // more seconds to come down from there.
    static constexpr double kReserveSeconds = 5.0;

    // Inactive unless the maximum is above the average and keyframes are due
    // every `keyframeFrames` frames.
    void Reset(int fps, int64_t averageRate, int64_t maxRate, int64_t keyframeFrames,
               double reserveSeconds = kReserveSeconds);
    // The encoder refuses to start anew.
    void Disable() {
        active_ = false;
    }
    bool Active() const {
        return active_;
    }

    // One frame about to be sent, encoded with `averageRate`; `forcedKey` when
    // the caller makes it a keyframe. True when the rate control is to start
    // anew with it, which only happens where a keyframe is due anyway.
    bool OnSend(int64_t averageRate, bool forcedKey);
    void OnPacket(uint64_t bytes);

    // Bits on the encoder's account, without the frames it still works on.
    double SavedBits() const;
    double CapacityBits() const {
        return capacityBits_;
    }
    uint64_t Restarts() const {
        return restarts_;
    }

private:
    bool active_ = false;
    double fps_ = 1.0;
    double capacityBits_ = 0.0;
    int64_t keyframeFrames_ = 0;
    int64_t framesSinceKey_ = 0;
    bool anyFrame_ = false;
    double frameBudgetBits_ = 0.0;
    double budgetBits_ = 0.0;  // since the last start
    double packetBits_ = 0.0;
    uint64_t inFlight_ = 0;     // sent since the last start, no packet yet
    uint64_t inFlightOld_ = 0;  // sent before it
    double savedAtLastKey_ = 0.0;
    uint64_t restarts_ = 0;
};

}  // namespace ce::media
