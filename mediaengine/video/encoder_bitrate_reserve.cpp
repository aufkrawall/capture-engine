#include "encoder_bitrate_reserve.h"

#include <algorithm>
#include <limits>

namespace ce::media {

void EncoderBitrateReserve::Reset(int fps, int64_t averageRate, int64_t maxRate, int64_t keyframeFrames,
                                  double reserveSeconds) {
    *this = EncoderBitrateReserve{};
    // FFmpeg reports an endless GOP as the largest number.
    active_ = fps > 0 && averageRate > 0 && maxRate > averageRate && reserveSeconds > 0.0 && keyframeFrames > 0 &&
              keyframeFrames < std::numeric_limits<int32_t>::max() / 4;
    if (!active_)
        return;
    fps_ = static_cast<double>(fps);
    capacityBits_ = static_cast<double>(maxRate - averageRate) * reserveSeconds;
    keyframeFrames_ = keyframeFrames;
}

double EncoderBitrateReserve::SavedBits() const {
    return budgetBits_ - packetBits_ - static_cast<double>(inFlight_) * frameBudgetBits_;
}

bool EncoderBitrateReserve::OnSend(int64_t averageRate, bool forcedKey) {
    if (!active_)
        return false;
    const bool keyDue = !anyFrame_ || forcedKey || framesSinceKey_ + 1 >= keyframeFrames_;
    bool restart = false;
    if (keyDue && anyFrame_) {
        // The next interval is taken to save what the last one did.
        const double saved = SavedBits();
        restart = saved + std::max(0.0, saved - savedAtLastKey_) > capacityBits_;
        savedAtLastKey_ = restart ? 0.0 : saved;
        if (restart) {
            budgetBits_ = 0.0;
            packetBits_ = 0.0;
            inFlightOld_ += inFlight_;
            inFlight_ = 0;
            ++restarts_;
        }
    }
    anyFrame_ = true;
    framesSinceKey_ = keyDue ? 0 : framesSinceKey_ + 1;
    frameBudgetBits_ = static_cast<double>(std::max<int64_t>(0, averageRate)) / fps_;
    budgetBits_ += frameBudgetBits_;
    ++inFlight_;
    return restart;
}

void EncoderBitrateReserve::OnPacket(uint64_t bytes) {
    if (!active_)
        return;
    if (inFlightOld_ > 0) {
        --inFlightOld_;
        return;
    }
    if (inFlight_ > 0)
        --inFlight_;
    packetBits_ += static_cast<double>(bytes) * 8.0;
}

}  // namespace ce::media
