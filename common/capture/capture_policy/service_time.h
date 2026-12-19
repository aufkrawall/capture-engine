#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace ce::capture_policy {

// What one frame costs the encoder thread from handing it over until the call returns, smoothed over about ten frames.
// The overload pacer and the catch-up after a delay decide by it whether there is time for fresh frames.
//
// A single call can also be held up from outside, for example by a graphics driver that stands still for 60 ms. That says
// nothing about what the next frame costs. Taken at face value, two of them raised 2 ms to 12 ms, over the budget of
// 120 fps, so the recording repeated pictures and warned about an overload while 40 fresh ones were waiting (session
// 20261219_192207, 20:14:31). A frame far beyond its time therefore counts in full only when the one before it was slow
// too, which an encoder that is really too slow confirms with its second frame.
class ServiceTime {
public:
    // More than this many frame intervals for one frame is a stall until the next frame confirms it.
    static constexpr double kStallIntervals = 2.0;

    // `wallMs`: around the whole call; `pureMs`: what the encoder itself reports. The longer one counts.
    void Observe(double wallMs, double pureMs, double smoothing, double frameIntervalMs) {
        const double measuredMs = std::max(wallMs, pureMs);
        if (!std::isfinite(measuredMs) || measuredMs <= 0.0 || !std::isfinite(smoothing) || smoothing <= 0.0 ||
            smoothing > 1.0) {
            return;
        }
        double countedMs = measuredMs;
        if (std::isfinite(frameIntervalMs) && frameIntervalMs > 0.0) {
            countedMs = std::min(measuredMs, std::max(frameIntervalMs * kStallIntervals, previousMs_));
        }
        stalls_ += countedMs < measuredMs ? 1u : 0u;
        previousMs_ = measuredMs;
        ms_ = samples_ == 0 ? countedMs : ms_ * (1.0 - smoothing) + countedMs * smoothing;
        samples_ = samples_ < UINT32_MAX ? samples_ + 1u : UINT32_MAX;
    }

    double Ms() const {
        return ms_;
    }
    uint32_t Samples() const {
        return samples_;
    }
    // Frames that did not count in full, as single stalls.
    uint32_t Stalls() const {
        return stalls_;
    }

private:
    double ms_ = 0.0;
    double previousMs_ = 0.0;
    uint32_t samples_ = 0;
    uint32_t stalls_ = 0;
};

}  // namespace ce::capture_policy
