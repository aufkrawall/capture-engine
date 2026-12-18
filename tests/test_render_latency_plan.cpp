// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

#include <gtest/gtest.h>

#include <map>
#include <string>
#include <vector>

#include "captureengine/media/render_latency_plan.h"

namespace {

using ce::media::ForgetUnmeasuredOutputs;
using ce::media::GiveRenderLatencies;
using ce::media::OutputsToAskFor;
using ce::media::OutputsToMeasure;

AudioConfig Source(AudioConfig::SourceType type, const char* device, float latencyMs = 0.0f) {
    AudioConfig source;
    source.enabled = true;
    source.sourceType = type;
    source.device = device;
    source.captureLatencyMs = latencyMs;
    return source;
}

TEST(RenderLatencyPlanTest, EveryOutputSomebodyHearsIsMeasuredOnceTheDefaultFirst) {
    AudioConfig off = Source(AudioConfig::SystemAudio, "TV");
    off.enabled = false;
    EXPECT_EQ(OutputsToMeasure({Source(AudioConfig::SystemAudio, "Headset"), Source(AudioConfig::SystemAudio, ""),
                                Source(AudioConfig::SystemAudio, "Headset"), Source(AudioConfig::AppAudio, ""),
                                Source(AudioConfig::SystemAudio, "communications"),
                                Source(AudioConfig::Microphone, "Desk"), off}),
              (std::vector<std::string>{"", "Headset", "communications"}));
}

TEST(RenderLatencyPlanTest, NothingIsMeasuredForMicrophonesAndDelaysSetByHand) {
    EXPECT_TRUE(OutputsToMeasure({}).empty());
    EXPECT_TRUE(OutputsToMeasure({Source(AudioConfig::Microphone, ""), Source(AudioConfig::SystemAudio, "TV", 80.0f)})
                    .empty());
}

TEST(RenderLatencyPlanTest, EverySourceGetsTheDelayOfItsOwnOutput) {
    std::vector<AudioConfig> sources{Source(AudioConfig::SystemAudio, ""), Source(AudioConfig::SystemAudio, "Headset"),
                                     Source(AudioConfig::AppAudio, ""), Source(AudioConfig::Microphone, ""),
                                     Source(AudioConfig::SystemAudio, "TV", 80.0f)};
    const auto result = GiveRenderLatencies(sources, {{"", 30.0}, {"Headset", 190.0}, {"TV", 5.0}});
    EXPECT_FLOAT_EQ(sources[0].captureLatencyMs, 30.0f);
    EXPECT_FLOAT_EQ(sources[1].captureLatencyMs, 190.0f);
    EXPECT_FLOAT_EQ(sources[2].captureLatencyMs, 30.0f);
    EXPECT_FLOAT_EQ(sources[3].captureLatencyMs, 0.0f) << "a microphone has no output";
    EXPECT_FLOAT_EQ(sources[4].captureLatencyMs, 80.0f) << "set by hand";
    EXPECT_EQ(result.measured, 3);
    EXPECT_EQ(result.assumed + result.unknown, 0);
    EXPECT_FLOAT_EQ(result.longestMs, 190.0f);
}

TEST(RenderLatencyPlanTest, AProgramTakesTheDelayOfTheOutputItPlaysOn) {
    std::vector<AudioConfig> sources{Source(AudioConfig::AppAudio, "{headset}"), Source(AudioConfig::SystemAudio, "")};
    EXPECT_EQ(OutputsToMeasure(sources), (std::vector<std::string>{"", "{headset}"}));
    GiveRenderLatencies(sources, {{"", 30.0}, {"{headset}", 190.0}});
    EXPECT_FLOAT_EQ(sources[0].captureLatencyMs, 190.0f);
    EXPECT_FLOAT_EQ(sources[1].captureLatencyMs, 30.0f);
}

TEST(RenderLatencyPlanTest, AnOutputThatCannotBeMeasuredTakesTheDefaultsDelay) {
    std::vector<AudioConfig> sources{Source(AudioConfig::SystemAudio, "Busy"), Source(AudioConfig::SystemAudio, "New")};
    auto result = GiveRenderLatencies(sources, {{"", 30.0}, {"Busy", -1.0}});
    EXPECT_FLOAT_EQ(sources[0].captureLatencyMs, 30.0f);
    EXPECT_FLOAT_EQ(sources[1].captureLatencyMs, 30.0f);
    EXPECT_EQ(result.assumed, 2);

    sources = {Source(AudioConfig::SystemAudio, "Busy")};
    result = GiveRenderLatencies(sources, {{"", -1.0}, {"Busy", -1.0}});
    EXPECT_FLOAT_EQ(sources[0].captureLatencyMs, 0.0f) << "no delay is guessed";
    EXPECT_EQ(result.unknown, 1);
}

TEST(RenderLatencyPlanTest, OnlyWhatCouldNotBeMeasuredWaitsForTheNextRecording) {
    const std::vector<AudioConfig> sources{Source(AudioConfig::SystemAudio, ""), Source(AudioConfig::SystemAudio, "Headset"),
                                           Source(AudioConfig::SystemAudio, "TV")};
    std::map<std::string, double> latencies{{"", 30.0}, {"Headset", -1.0}};
    // The default may be another device than it was, so a known delay is no reason not to ask.
    EXPECT_EQ(OutputsToAskFor(sources, latencies), (std::vector<std::string>{"", "TV"}));
    ForgetUnmeasuredOutputs(latencies);
    EXPECT_EQ(latencies, (std::map<std::string, double>{{"", 30.0}}));
    EXPECT_EQ(OutputsToAskFor(sources, latencies), (std::vector<std::string>{"", "Headset", "TV"}));
}

TEST(RenderLatencyPlanTest, GivingTheDelaysTwiceChangesNothing) {
    std::vector<AudioConfig> sources{Source(AudioConfig::SystemAudio, "")};
    GiveRenderLatencies(sources, {{"", 30.0}});
    const auto again = GiveRenderLatencies(sources, {{"", 45.0}});
    EXPECT_EQ(again.measured + again.assumed + again.unknown, 0);
    EXPECT_FLOAT_EQ(sources[0].captureLatencyMs, 30.0f);
}

}  // namespace
