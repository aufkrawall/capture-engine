// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// When a running recording says that something is wrong with its sound, and where that may be shown.

#include <gtest/gtest.h>

#include <vector>

#include "common/overlay/pseudo_overlay_completion.h"
#include "common/overlay/pseudo_overlay_visibility.h"
#include "mediaengine/audio/live_audio_health.h"

namespace {

using ce::audio::LiveAudioHealth;
using namespace ce::audio_warning;

constexpr int64_t kMissing = LiveAudioHealth::kMissingAfterMs;
constexpr int64_t kSilent = LiveAudioHealth::kSilentAfterMs;

TEST(LiveAudioHealthTest, ADeviceHasToStayAwayBeforeItIsMissing) {
    LiveAudioHealth health(2);
    EXPECT_EQ(health.Observe(0, false, true, 1000), 0u);
    EXPECT_EQ(health.Observe(0, false, false, 5000), 0u);
    EXPECT_EQ(health.Observe(0, false, false, 5000 + kMissing - 1), 0u);
    EXPECT_EQ(health.Observe(0, false, false, 5000 + kMissing), kOutputMissing);
    EXPECT_EQ(health.Observe(0, false, true, 9000), 0u) << "it is back";
    EXPECT_EQ(health.Observe(0, false, false, 9100), 0u) << "and the wait begins again";
    EXPECT_EQ(health.Observe(1, true, false, 1000), 0u) << "each source counts for itself";
    EXPECT_EQ(health.Observe(1, true, false, 1000 + kMissing), kMicrophoneMissing) << "absent from the start";
}

TEST(LiveAudioHealthTest, OnlyAMicrophoneThatWasNeverHeardIsSilent) {
    LiveAudioHealth health(3);
    const std::vector<float> silence(480, LiveAudioHealth::kSilencePeak);
    std::vector<float> noise = silence;
    noise[479] = -0.001f;
    for (const size_t source : {0u, 1u, 2u})
        EXPECT_EQ(health.Observe(source, source != 2, true, 0), 0u);
    health.Hear(0, silence.data(), silence.size());
    health.Hear(1, noise.data(), noise.size());
    EXPECT_TRUE(health.IsListeningTo(0));
    EXPECT_FALSE(health.IsListeningTo(1)) << "its samples are not looked at any more";
    EXPECT_EQ(health.Observe(0, true, true, kSilent - 1), 0u);
    EXPECT_EQ(health.Observe(0, true, true, kSilent), kMicrophoneSilent);
    EXPECT_EQ(health.Observe(1, true, true, 100 * kSilent), 0u) << "a pause later on is nobody's business";
    EXPECT_EQ(health.Observe(2, false, true, 100 * kSilent), 0u) << "an output may play nothing at all";
    health.Hear(0, noise.data(), noise.size());
    EXPECT_EQ(health.Observe(0, true, true, kSilent + 1), 0u);
}

TEST(LiveAudioHealthTest, AMicrophonePluggedInLateGetsTheWholeTimeToBeHeard) {
    LiveAudioHealth health(1);
    EXPECT_EQ(health.Observe(0, true, false, 0), 0u);
    EXPECT_EQ(health.Observe(0, true, true, 60000), 0u);
    EXPECT_EQ(health.Observe(0, true, true, 60000 + kSilent - 1), 0u);
    EXPECT_EQ(health.Observe(0, true, true, 60000 + kSilent), kMicrophoneSilent);
    EXPECT_EQ(health.Observe(7, true, false, 0), 0u) << "no such source";
    EXPECT_FALSE(health.IsListeningTo(7));
}

TEST(LiveAudioHealthTest, TheOverlayShowsTheMostSeriousNewWarning) {
    EXPECT_EQ(NotificationFor(0), OverlayNotificationType::None);
    EXPECT_EQ(NotificationFor(kOutputMissing | kMicrophoneMissing | kMicrophoneSilent),
              OverlayNotificationType::MicrophoneMissing);
    EXPECT_EQ(NotificationFor(kOutputMissing | kMicrophoneSilent), OverlayNotificationType::AudioOutputMissing);
    EXPECT_EQ(NotificationFor(kMicrophoneSilent), OverlayNotificationType::MicrophoneSilent);
}

// Both overlays show it in every running session and in no other state, so it cannot outlive its recording.
TEST(LiveAudioHealthTest, BothOverlaysShowItWhileTheRecordingRuns) {
    using State = ce::recording_indicator::State;
    for (const OverlayNotificationType type : {OverlayNotificationType::MicrophoneMissing,
                                               OverlayNotificationType::AudioOutputMissing,
                                               OverlayNotificationType::MicrophoneSilent}) {
        const auto kind = ToPseudoRecordingNotification(static_cast<uint32_t>(type));
        for (const State state : {State::Idle, State::StartingVideo, State::StartingAudio, State::RecordingVideo,
                                  State::RecordingAudio, State::StartingReplay, State::ReplayBuffering,
                                  State::StartingStream}) {
            const bool running = state == State::RecordingVideo || state == State::RecordingAudio ||
                                 state == State::ReplayBuffering;
            EXPECT_EQ(ce::pseudo_overlay::AllowsOverlayNotification(state, type), running) << static_cast<int>(state);
            EXPECT_EQ(ce::pseudo_overlay::AllowsOverlayNotification(state, kind), running) << static_cast<int>(state);
        }
        ce::pseudo_overlay::OverlayVisibilityInputs in;
        in.recordingState = State::RecordingVideo;
        in.nowMs = 1000;
        in.recordingNotifyUntilMs = 1000 + kNotificationMs;
        in.recordingNotification = kind;
        EXPECT_EQ(ToOutputCompletionNotification(ce::pseudo_overlay::SelectPseudoOverlayText(in)), type);
        EXPECT_TRUE(ce::output_completion::DescribeOutputCompletion(type).warning);
    }
}

}  // namespace
