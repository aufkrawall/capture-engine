#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <deque>
#include <vector>

#include "mediaengine/video/encoder_bitrate_reserve.h"

// Against an encoder that keeps its account the way NVENC was measured to
// (llm-wiki/nvenc-bitrate-reserve.md): what a frame does not take of
// `average / fps` is spent later, at up to the maximum, until a new start.

namespace {

using ce::media::EncoderBitrateReserve;

constexpr int kFps = 120;
constexpr int64_t kAverage = 125'000'000;
constexpr int64_t kMaximum = 200'000'000;
constexpr int kKeyframeFrames = 240;
constexpr size_t kInFlight = 25;

class SavingEncoder {
public:
    explicit SavingEncoder(double reserveSeconds) {
        reserve.Reset(kFps, kAverage, kMaximum, kKeyframeFrames, reserveSeconds);
    }
    // Encodes a picture that would take `demand` bits per second; the rate of each keyframe interval (2 s).
    std::vector<double> Run(int seconds, double demand) {
        std::vector<double> rates;
        for (int interval = 0; interval < seconds / 2; ++interval) {
            double bits = 0.0;
            for (int frame = 0; frame < kKeyframeFrames; ++frame) {
                if (reserve.OnSend(kAverage, false)) {
                    EXPECT_EQ(frame, 0) << "a new start belongs to a keyframe";
                    account = 0.0;
                }
                account += static_cast<double>(kAverage) / kFps;
                const double allowed = static_cast<double>(account > 0.0 ? kMaximum : kAverage) / kFps;
                const double size = std::min(demand / kFps, allowed);
                account -= size;
                most = std::max(most, account);
                bits += size;
                pending.push_back(static_cast<uint64_t>(size / 8.0));
                if (pending.size() > kInFlight) {
                    reserve.OnPacket(pending.front());
                    pending.pop_front();
                }
            }
            rates.push_back(bits / 2.0);
        }
        return rates;
    }

    EncoderBitrateReserve reserve;
    double account = 0.0;
    double most = 0.0;
    std::deque<uint64_t> pending;
};

// Seconds in intervals above `level`.
int Above(const std::vector<double>& rates, double level) {
    return 2 * static_cast<int>(std::count_if(rates.begin(), rates.end(), [&](double rate) { return rate > level; }));
}

// A user's recording: two minutes of black were followed by minutes at 200 Mbps.
TEST(EncoderBitrateReserveTest, QuietPartsPayForSecondsNotMinutes) {
    SavingEncoder unlimited(100000.0);
    unlimited.Run(120, 0.0);
    EXPECT_GE(Above(unlimited.Run(120, 1e9), 0.95 * kMaximum), 118) << "the model does not show the problem";

    SavingEncoder encoder(EncoderBitrateReserve::kReserveSeconds);
    encoder.Run(120, 0.0);
    const auto grass = encoder.Run(120, 1e9);
    EXPECT_LE(Above(grass, 1.05 * kAverage), 8);
    EXPECT_NEAR(grass[30], static_cast<double>(kAverage), 0.03 * kAverage);
}

TEST(EncoderBitrateReserveTest, TheAccountNeverOutgrowsTheReserve) {
    for (double demand : {0.0, 20e6, 60e6, 110e6}) {
        SCOPED_TRACE(demand);
        SavingEncoder encoder(EncoderBitrateReserve::kReserveSeconds);
        encoder.Run(600, demand);
        // The frames still in flight are the encoder's, not yet ours.
        const double inFlight = static_cast<double>(kInFlight + 1) * kAverage / kFps;
        EXPECT_LE(encoder.most, encoder.reserve.CapacityBits() + inFlight);
        EXPECT_NEAR(encoder.reserve.SavedBits(), encoder.account, inFlight);
        EXPECT_GT(encoder.reserve.Restarts(), 0u);
    }
}

TEST(EncoderBitrateReserveTest, ASceneThatTakesTheAverageIsLeftAlone) {
    SavingEncoder encoder(EncoderBitrateReserve::kReserveSeconds);
    encoder.Run(600, static_cast<double>(kAverage));
    EXPECT_EQ(encoder.reserve.Restarts(), 0u);
}

// Keyframes of the caller's own move the ones the encoder places.
TEST(EncoderBitrateReserveTest, CountsFromAForcedKeyframe) {
    EncoderBitrateReserve reserve;
    reserve.Reset(kFps, kAverage, kMaximum, kKeyframeFrames, 1.0);
    std::vector<int> restarts;
    for (int frame = 0; frame < 600; ++frame) {
        if (reserve.OnSend(kAverage, frame == 100))
            restarts.push_back(frame);
        reserve.OnPacket(0);
    }
    EXPECT_EQ(restarts, (std::vector<int>{100, 340, 580}));
}

TEST(EncoderBitrateReserveTest, NeedsAMaximumAboveTheAverageAndRegularKeyframes) {
    struct Rates {
        int fps;
        int64_t average, maximum, keyframeFrames;
    };
    for (const Rates& rates : {Rates{0, kAverage, kMaximum, 240}, Rates{kFps, 0, kMaximum, 240},
                               Rates{kFps, kAverage, 0, 240}, Rates{kFps, kAverage, kAverage, 240},
                               Rates{kFps, kAverage, kMaximum, 0}, Rates{kFps, kAverage, kMaximum, -1},
                               Rates{kFps, kAverage, kMaximum, INT32_MAX}}) {
        EncoderBitrateReserve reserve;
        reserve.Reset(rates.fps, rates.average, rates.maximum, rates.keyframeFrames);
        EXPECT_FALSE(reserve.Active());
        EXPECT_FALSE(reserve.OnSend(rates.average, true));
    }
}

TEST(EncoderBitrateReserveTest, SwitchedOffItAsksForNothing) {
    EncoderBitrateReserve reserve;
    reserve.Reset(kFps, kAverage, kMaximum, kKeyframeFrames, 1.0);
    reserve.Disable();
    for (int frame = 0; frame < 1000; ++frame)
        ASSERT_FALSE(reserve.OnSend(kAverage, false));
}

}  // namespace
