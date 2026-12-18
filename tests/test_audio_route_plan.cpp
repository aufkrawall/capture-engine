// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

#include <gtest/gtest.h>

#include <vector>

#include "mediaengine/audio/audio_packet.h"
#include "mediaengine/audio/audio_route_plan.h"

namespace {

AudioConfig Device(AudioConfig::SourceType type, const char* device, std::vector<int> tracks) {
    AudioConfig source;
    source.enabled = true;
    source.sourceType = type;
    source.device = device;
    source.tracks = std::move(tracks);
    return source;
}

AudioConfig Program(const char* name, std::vector<int> tracks) {
    AudioConfig source = Device(AudioConfig::AppAudio, "", std::move(tracks));
    source.processName = name;
    return source;
}

std::vector<std::pair<size_t, int>> Pairs(const std::vector<ce::audio::AudioRoutePlan::Route>& routes) {
    std::vector<std::pair<size_t, int>> pairs;
    pairs.reserve(routes.size());
    for (const auto& route : routes)
        pairs.emplace_back(route.source, route.track);
    return pairs;
}

using Expected = std::vector<std::pair<size_t, int>>;

TEST(AudioRoutePlanTest, ASourceFeedsEachOfItsTracksAndATrackMixesSeveralSources) {
    const auto plan = ce::audio::PlanAudioRoutes({Device(AudioConfig::SystemAudio, "", {1, 3}),
                                                  Device(AudioConfig::SystemAudio, "Headset", {1}),
                                                  Device(AudioConfig::Microphone, "", {2, 1}), Program("game.exe", {3})});
    EXPECT_EQ(Pairs(plan.routes), (Expected{{0, 1}, {0, 3}, {1, 1}, {2, 2}, {2, 1}, {3, 3}}));
    EXPECT_TRUE(plan.duplicates.empty()) << "the default output and the default microphone are two devices";
}

TEST(AudioRoutePlanTest, OneCaptureNeverFeedsATrackTwice) {
    const auto plan = ce::audio::PlanAudioRoutes(
        {Device(AudioConfig::SystemAudio, "Headset", {1}), Device(AudioConfig::SystemAudio, "HEADSET", {1, 2}),
         Device(AudioConfig::Microphone, "Desk", {2}), Device(AudioConfig::Microphone, "desk", {2}),
         Program("Game.exe", {3}), Program("game.exe", {3, 3, 4})});
    EXPECT_EQ(Pairs(plan.routes), (Expected{{0, 1}, {1, 2}, {2, 2}, {4, 3}, {5, 4}}));
    EXPECT_EQ(Pairs(plan.duplicates), (Expected{{1, 1}, {3, 2}, {5, 3}, {5, 3}}));
}

TEST(AudioRoutePlanTest, SwitchedOffSourcesTakeNoTrackAndAnEmptyListFallsBackToThePosition) {
    AudioConfig off = Device(AudioConfig::SystemAudio, "Headset", {1});
    off.enabled = false;
    const auto plan = ce::audio::PlanAudioRoutes({off, Device(AudioConfig::SystemAudio, "Headset", {})});
    EXPECT_EQ(Pairs(plan.routes), (Expected{{1, 2}}));
}

TEST(AudioRoutePlanTest, EndpointKeysDependOnTheEndpointAlone) {
    EXPECT_EQ(AudioEndpointKey(L"{0.0.0.00000000}.{a}"), AudioEndpointKey(L"{0.0.0.00000000}.{a}"));
    EXPECT_NE(AudioEndpointKey(L"{0.0.0.00000000}.{a}"), AudioEndpointKey(L"{0.0.0.00000000}.{b}"));
    EXPECT_NE(AudioEndpointKey(L"{0.0.0.00000000}.{a}"), AudioEndpointKey(L"{0.0.1.00000000}.{a}"));
    EXPECT_NE(AudioEndpointKey(L""), 0u);
}

}  // namespace
