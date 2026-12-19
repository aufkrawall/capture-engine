// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// What one frame costs the encoder thread (service_time.h), and what the overload pacer and the catch-up make of it: a
// stall from outside must not look like an encoder that is too slow, and an encoder that is too slow must not look like
// a stall.

#include <gtest/gtest.h>

#include <cmath>
#include <limits>

#include "common/capture/capture_pipeline_policy.h"

namespace {

namespace policy = ce::capture_policy;
using policy::ServiceTime;

constexpr double kFrameMs = 1000.0 / 120.0;
constexpr double kSmoothing = 0.1;  // the encoder thread's

// A recording in which fresh frames cost about 2 ms and repeats 1.6, long after its start.
struct Recording {
    Recording() {
        for (int frame = 0; frame < 200; ++frame) {
            Fresh(2.2);
            repeat.Observe(1.65, 0.1, kSmoothing, kFrameMs);
        }
    }
    void Fresh(double ms) {
        fresh.Observe(ms, 0.4, kSmoothing, kFrameMs);
    }
    policy::WgcOverloadRepeatPacerDecision Pace() {
        return policy::UpdateWgcOverloadRepeatPacer(pacer, true, true, true, true, true, fresh.Ms(), repeat.Ms(), kFrameMs,
                                                    fresh.Samples(), repeat.Samples());
    }
    // How many of the frames a delay of two ticks asks for may be fresh ones, with six more waiting than needed.
    uint32_t FreshCatchup() const {
        return policy::GetWgcFreshCatchupBudgetThisLoop(2, false, false, fresh.Ms(), kFrameMs, 46, 40);
    }
    ServiceTime fresh;
    ServiceTime repeat;
    policy::WgcOverloadRepeatPacerState pacer;
};

// Session 20261219_192207, 20:14:31: the graphics driver stood still for 60 and 43 ms within a tenth of a second. The
// average rose to 12 ms, the pacer took that for an overload, and the delay was made up for with repeated pictures.
TEST(CfrServiceTimeTest, StallsFromOutsideAreNoOverload) {
    Recording recording;
    recording.Fresh(60.4);
    EXPECT_FALSE(recording.Pace().active);
    EXPECT_EQ(recording.FreshCatchup(), 1u);
    for (int frame = 0; frame < 3; ++frame) {
        recording.Fresh(2.0);
        EXPECT_FALSE(recording.Pace().active);
    }
    recording.Fresh(43.3);
    EXPECT_FALSE(recording.Pace().active) << recording.fresh.Ms() << " ms";
    EXPECT_EQ(recording.FreshCatchup(), 1u);
    EXPECT_EQ(recording.pacer.episodes, 0u);
    EXPECT_EQ(recording.fresh.Stalls(), 2u);
}

TEST(CfrServiceTimeTest, AnEncoderThatIsTooSlowIsStillFoundAtOnce) {
    const struct {
        double slowMs;
        int framesUntilPaced;  // each at most one more than without the rule for stalls
    } cases[] = {{12.0, 9}, {18.0, 5}, {55.0, 2}};
    for (const auto& [slowMs, framesUntilPaced] : cases) {
        SCOPED_TRACE(::testing::Message() << slowMs << " ms a frame");
        Recording recording;
        int frames = 0;
        while (!recording.Pace().active && frames < 100) {
            recording.Fresh(slowMs);
            ++frames;
        }
        EXPECT_LE(frames, framesUntilPaced);
        EXPECT_LE(recording.fresh.Stalls(), 1u) << "from its second frame on it counts in full";
        for (int frame = 0; frame < 100; ++frame)
            recording.Fresh(slowMs);
        EXPECT_NEAR(recording.fresh.Ms(), slowMs, 0.01);
    }
}

// Frames that are slow without being stalls count as they are, however irregular.
TEST(CfrServiceTimeTest, OrdinarySlowFramesAreAveraged) {
    ServiceTime service;
    for (int frame = 0; frame < 400; ++frame)
        service.Observe(frame % 2 == 0 ? 4.0 : 16.0, 0.4, kSmoothing, kFrameMs);
    EXPECT_NEAR(service.Ms(), 10.0, 0.5);
    EXPECT_EQ(service.Stalls(), 0u);
}

TEST(CfrServiceTimeTest, TheLongerOfBothTimesCountsAndNonsenseDoesNot) {
    ServiceTime service;
    service.Observe(4.0, 6.0, 0.25, kFrameMs);
    EXPECT_DOUBLE_EQ(service.Ms(), 6.0);
    service.Observe(10.0, 8.0, 0.25, kFrameMs);
    EXPECT_DOUBLE_EQ(service.Ms(), 7.0);
    service.Observe(std::numeric_limits<double>::quiet_NaN(), 8.0, 0.25, kFrameMs);
    service.Observe(8.0, 8.0, 0.0, kFrameMs);
    service.Observe(0.0, 0.0, 0.25, kFrameMs);
    EXPECT_DOUBLE_EQ(service.Ms(), 7.0);
    EXPECT_EQ(service.Samples(), 2u);
    service.Observe(107.0, 0.0, 0.25, 0.0);  // no frame rate, no stalls
    EXPECT_DOUBLE_EQ(service.Ms(), 32.0);
}

}  // namespace
