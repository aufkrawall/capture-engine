#include <gtest/gtest.h>

#include <array>
#include <cstdint>

#include "hook/overrides/color_calibration_guard.h"

// What the guard's log calls the game's ramp. The hooks themselves run in the flow test
// (tests/flow/test_flow_color_calibration.cpp).
namespace {

using Ramp = std::array<uint16_t, 3 * 256>;

Ramp MakeRamp(int scale) {
    Ramp ramp{};
    for (size_t i = 0; i < ramp.size(); ++i) ramp[i] = static_cast<uint16_t>((i % 256) * static_cast<size_t>(scale));
    return ramp;
}

TEST(ColorCalibrationGuardTest, BothUsualLinearRampsAreLinear) {
    EXPECT_TRUE(ce::color_calibration_guard::IsLinearRamp(MakeRamp(257).data()));
    EXPECT_TRUE(ce::color_calibration_guard::IsLinearRamp(MakeRamp(256).data()));
}

TEST(ColorCalibrationGuardTest, AChangeInAnyChannelIsCustom) {
    for (size_t channel = 0; channel < 3; ++channel) {
        Ramp ramp = MakeRamp(257);
        ramp[channel * 256 + 128] = static_cast<uint16_t>(ramp[channel * 256 + 128] + 1000);
        EXPECT_FALSE(ce::color_calibration_guard::IsLinearRamp(ramp.data())) << "channel " << channel;
    }
    EXPECT_FALSE(ce::color_calibration_guard::IsLinearRamp(MakeRamp(200).data()));
}

}  // namespace
