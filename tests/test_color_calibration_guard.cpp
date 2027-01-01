#include <gtest/gtest.h>

#include <array>
#include <cstdint>

#include "hook/overrides/color_calibration_guard.h"
#include "hook/runtime/hook_diag_isolate.h"

namespace calibration = ce::color_calibration_guard;
namespace diag = ce::hook_diag_isolate;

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

TEST(ColorCalibrationGuardTest, SimultaneousGamesKeepOppositeValidatedSettings) {
    calibration::ProcessCalibrationSetting first;
    calibration::ProcessCalibrationSetting second;
    first.ResolveLocalProfile(true);
    second.ResolveLocalProfile(false);

    // Later service passes and host target changes cannot replace either process's validated value.
    first.ResolveLocalProfile(false);
    second.ResolveLocalProfile(true);
    EXPECT_TRUE(first.keep());
    EXPECT_FALSE(second.keep());
}

TEST(ColorCalibrationGuardTest, FailedRoutesStayPendingWhileInstalledRoutesAreNotRetried) {
    calibration::CalibrationRouteRetry<3> routes;
    EXPECT_TRUE(routes.NeedsAttempt());
    EXPECT_TRUE(routes.ShouldAttempt(0));
    EXPECT_TRUE(routes.ShouldAttempt(1));
    EXPECT_TRUE(routes.ShouldAttempt(2));

    routes.MarkUnavailable(2);  // missing export: no transient retry
    EXPECT_FALSE(routes.ShouldAttempt(2));

    // The first patch transaction refused routes 0 and 1, so neither is marked installed.
    EXPECT_TRUE(routes.ShouldAttempt(0));
    EXPECT_TRUE(routes.ShouldAttempt(1));

    // A later pass protects route 0; only route 1 remains for the next one.
    routes.MarkInstalled(0);
    EXPECT_FALSE(routes.ShouldAttempt(0));
    EXPECT_TRUE(routes.ShouldAttempt(1));
    EXPECT_TRUE(routes.NeedsAttempt());
    routes.MarkInstalled(1);
    EXPECT_FALSE(routes.NeedsAttempt());
}

TEST(ColorCalibrationGuardTest, D3dkmtExportsFollowBothIsolationPresets) {
    const calibration::CalibrationRouteKind routes[] = {
        calibration::CalibrationRouteKind::kSetDeviceGammaRamp,
        calibration::CalibrationRouteKind::kD3DKMTSetGammaRamp,
        calibration::CalibrationRouteKind::kD3DKMTAdjustFullscreenGamma,
    };
    for (const char* preset : {"no_opengl_hooks", "minimal_dx12"}) {
        diag::SetMaskForTesting(diag::ParseSpecification(preset, "game.exe").mask);
        EXPECT_TRUE(diag::SkipOpenGLHooks()) << preset;
        for (const calibration::CalibrationRouteKind route : routes) {
            const bool expected = route == calibration::CalibrationRouteKind::kSetDeviceGammaRamp;
            EXPECT_EQ(calibration::IsCalibrationRouteAllowed(route, diag::SkipOpenGLHooks()), expected)
                << preset << " route " << static_cast<int>(route);
        }
    }
    diag::SetMaskForTesting(diag::kNone);
    for (const calibration::CalibrationRouteKind route : routes) {
        EXPECT_TRUE(calibration::IsCalibrationRouteAllowed(route, diag::SkipOpenGLHooks()));
    }
}

}  // namespace
