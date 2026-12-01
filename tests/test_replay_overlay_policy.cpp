#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <iterator>

#include "common/capture/output_completion_notification.h"
#include "common/overlay/pseudo_overlay_completion.h"
#include "common/overlay/pseudo_overlay_visibility.h"
#include "common/overlay/recording_indicator_policy.h"

namespace ri = ce::recording_indicator;
namespace oc = ce::output_completion;
namespace pov = ce::pseudo_overlay;

namespace {

using State = ri::State;

// Every notification type the shared enum defines, so a value added later is covered here
// instead of silently escaping the completeness checks.
constexpr uint32_t kLastNotificationType = static_cast<uint32_t>(OverlayNotificationType::ReplayBufferInactive);

constexpr OverlayNotificationType kReplayNotificationTypes[] = {
    OverlayNotificationType::ReplaySaving,
    OverlayNotificationType::ReplaySaved,
    OverlayNotificationType::ReplaySavedDegraded,
    OverlayNotificationType::ReplaySavedAudioDegraded,
    OverlayNotificationType::ReplaySavedAudioVideoDegraded,
    OverlayNotificationType::ReplayFailed,
    OverlayNotificationType::ReplayBufferInactive,
};

// Mirrors the in-game overlay's notification gate (hook/overlay/overlay_adapter_render_frame.cpp):
// replay clip feedback is shown while the buffered session that produced it keeps buffering,
// and recording finalization feedback stays idle-only so it cannot cover a newer recording.
bool HookNotificationVisible(uint32_t type, State state) {
    if (oc::IsReplayNotification(type)) {
        return state == State::Idle || ri::IsReplayBuffering(state);
    }
    return !oc::IsRecordingFinalizationNotification(type) || state == State::Idle;
}

// A pseudo-overlay update with nothing pending: mode 2 (text only) and a fixed clock.
pov::OverlayVisibilityInputs Base() {
    pov::OverlayVisibilityInputs in;
    in.mode = 2;
    in.recordingState = State::Idle;
    in.warnVisible = false;
    in.showEncoderOverloadWarn = true;
    in.ghostActive = false;
    in.nowMs = 100'000;
    in.overloadWarnUntilMs = 0;
    in.screenshotNotifyUntilMs = 0;
    in.recordingNotifyUntilMs = 0;
    in.recordingNotification = pov::RecordingNotificationKind::None;
    return in;
}

}  // namespace

// ---- Recording indicator state ----

// Replay buffering is published as recordingActive plus the media-owned replay flag, and it
// must win over the audio-only bit: a buffered session has no track layout to report.
TEST(ReplayIndicatorPolicyTest, ReplayFlagWinsOverAudioOnlyWhileRecordingIsActive) {
    EXPECT_EQ(ri::SelectState(true, false, RecordingStartIntent::Idle, true), State::ReplayBuffering);
    EXPECT_EQ(ri::SelectState(true, true, RecordingStartIntent::Idle, true), State::ReplayBuffering);
    EXPECT_EQ(ri::SelectState(true, true, RecordingStartIntent::ReplayBuffer, true), State::ReplayBuffering);
    EXPECT_EQ(ri::SelectState(true, false, RecordingStartIntent::Idle, false), State::RecordingVideo);
    EXPECT_EQ(ri::SelectState(true, true, RecordingStartIntent::Idle, false), State::RecordingAudio);
}

TEST(ReplayIndicatorPolicyTest, ReplayStartIntentIsThePendingStateWithoutTheLiveFlag) {
    EXPECT_EQ(ri::SelectState(false, false, RecordingStartIntent::ReplayBuffer, false), State::StartingReplay);
    // The live flag alone means nothing: media publishes it with isRecording, and a stale bit
    // must not turn an idle overlay into a buffering one.
    EXPECT_EQ(ri::SelectState(false, false, RecordingStartIntent::Idle, true), State::Idle);
    EXPECT_EQ(ri::SelectState(false, true, RecordingStartIntent::Idle, true), State::Idle);
}

TEST(ReplayIndicatorPolicyTest, ReplayStatesAreStartingRecordingAndVisibleInTheRightWay) {
    EXPECT_TRUE(ri::IsStarting(State::StartingReplay));
    EXPECT_FALSE(ri::IsRecording(State::StartingReplay));
    EXPECT_FALSE(ri::IsReplayBuffering(State::StartingReplay));
    EXPECT_TRUE(ri::IsVisible(State::StartingReplay));

    EXPECT_FALSE(ri::IsStarting(State::ReplayBuffering));
    EXPECT_TRUE(ri::IsRecording(State::ReplayBuffering));
    EXPECT_TRUE(ri::IsReplayBuffering(State::ReplayBuffering));
    EXPECT_TRUE(ri::IsVisible(State::ReplayBuffering));

    for (const State state : {State::RecordingVideo, State::RecordingAudio}) {
        EXPECT_FALSE(ri::IsReplayBuffering(state));
        EXPECT_TRUE(ri::IsRecording(state));
    }
    EXPECT_FALSE(ri::IsVisible(State::Idle));
}

TEST(ReplayIndicatorPolicyTest, StartingReplayHasItsOwnText) {
    EXPECT_STREQ(ri::GetStartingText(State::StartingReplay), "STARTING REPLAY...");
    EXPECT_STREQ(ri::GetStartingText(State::StartingVideo), "STARTING RECORDING...");
    EXPECT_STREQ(ri::GetStartingText(State::StartingAudio), "STARTING AUDIO...");
}

// ---- Shared completion wording ----

TEST(ReplayOverlayPolicyTest, EveryReplayCompletionNamesTheOutcomeAndItsTrack) {
    const auto saved = oc::DescribeOutputCompletion(OverlayNotificationType::ReplaySaved);
    ASSERT_NE(saved.text, nullptr);
    EXPECT_STREQ(saved.text, "Replay saved");
    EXPECT_FALSE(saved.warning);

    const auto videoDegraded = oc::DescribeOutputCompletion(OverlayNotificationType::ReplaySavedDegraded);
    ASSERT_NE(videoDegraded.text, nullptr);
    EXPECT_STREQ(videoDegraded.text, "Replay saved - video degraded");
    EXPECT_TRUE(videoDegraded.warning);

    const auto audioDegraded = oc::DescribeOutputCompletion(OverlayNotificationType::ReplaySavedAudioDegraded);
    ASSERT_NE(audioDegraded.text, nullptr);
    EXPECT_STREQ(audioDegraded.text, "Replay saved - audio degraded");
    EXPECT_TRUE(audioDegraded.warning);
    EXPECT_EQ(std::strstr(audioDegraded.text, "video"), nullptr);

    const auto bothDegraded = oc::DescribeOutputCompletion(OverlayNotificationType::ReplaySavedAudioVideoDegraded);
    ASSERT_NE(bothDegraded.text, nullptr);
    EXPECT_STREQ(bothDegraded.text, "Replay saved - audio and video degraded");
    EXPECT_TRUE(bothDegraded.warning);

    const auto failed = oc::DescribeOutputCompletion(OverlayNotificationType::ReplayFailed);
    ASSERT_NE(failed.text, nullptr);
    EXPECT_STREQ(failed.text, "Replay save failed");
    EXPECT_TRUE(failed.warning);

    const auto inactive = oc::DescribeOutputCompletion(OverlayNotificationType::ReplayBufferInactive);
    ASSERT_NE(inactive.text, nullptr);
    EXPECT_STREQ(inactive.text, "Replay buffer inactive");
    EXPECT_TRUE(inactive.warning);
}

// A save in progress is not a result: it has no entry in the completion table, and both
// overlays render "Saving replay..." themselves with the warning tone.
TEST(ReplayOverlayPolicyTest, SavingReplayIsProgressNotACompletion) {
    EXPECT_EQ(oc::DescribeOutputCompletion(OverlayNotificationType::ReplaySaving).text, nullptr);
    EXPECT_TRUE(oc::IsReplayNotification(static_cast<uint32_t>(OverlayNotificationType::ReplaySaving)));
    bool listed = false;
    for (const OverlayNotificationType type : oc::kOutputCompletionNotificationTypes) {
        listed = listed || type == OverlayNotificationType::ReplaySaving;
    }
    EXPECT_FALSE(listed);
}

TEST(ReplayOverlayPolicyTest, ReplayNotificationClassificationIsExact) {
    for (const OverlayNotificationType type : kReplayNotificationTypes) {
        EXPECT_TRUE(oc::IsReplayNotification(static_cast<uint32_t>(type))) << static_cast<uint32_t>(type);
    }
    for (const OverlayNotificationType type : {OverlayNotificationType::None, OverlayNotificationType::ScreenshotSaved,
                                               OverlayNotificationType::ScreenshotFailed,
                                               OverlayNotificationType::RecordingFinalizing,
                                               OverlayNotificationType::RecordingSaved,
                                               OverlayNotificationType::RecordingCanceled,
                                               OverlayNotificationType::StreamingFailed}) {
        EXPECT_FALSE(oc::IsReplayNotification(static_cast<uint32_t>(type))) << static_cast<uint32_t>(type);
    }
}

// The gate that hides finalization feedback during a newer recording must not classify any
// replay notification as a recording finalization: that classification is what would keep
// "Replay saved" off screen for the whole buffering session that produced it.
TEST(ReplayOverlayPolicyTest, NoReplayNotificationIsTreatedAsRecordingFinalization) {
    for (const OverlayNotificationType type : kReplayNotificationTypes) {
        EXPECT_FALSE(oc::IsRecordingFinalizationNotification(static_cast<uint32_t>(type)))
            << static_cast<uint32_t>(type);
    }
    EXPECT_TRUE(oc::IsRecordingFinalizationNotification(
        static_cast<uint32_t>(OverlayNotificationType::RecordingFinalizing)));
    EXPECT_TRUE(oc::IsRecordingFinalizationNotification(
        static_cast<uint32_t>(OverlayNotificationType::RecordingSaved)));
    EXPECT_TRUE(oc::IsRecordingFinalizationNotification(
        static_cast<uint32_t>(OverlayNotificationType::StreamingEndedAudioVideoDegraded)));
    EXPECT_FALSE(oc::IsRecordingFinalizationNotification(static_cast<uint32_t>(OverlayNotificationType::None)));
    EXPECT_FALSE(
        oc::IsRecordingFinalizationNotification(static_cast<uint32_t>(OverlayNotificationType::ScreenshotSaved)));
}

// The in-game overlay reserves the panel width of every text a completion can become. A
// replay type missing from that list lets the panel resize the moment a clip is saved.
TEST(ReplayOverlayPolicyTest, WidthListCoversEveryDescribedReplayCompletion) {
    size_t described = 0;
    size_t listedReplay = 0;
    for (uint32_t value = 0; value <= kLastNotificationType; ++value) {
        const auto type = static_cast<OverlayNotificationType>(value);
        if (oc::DescribeOutputCompletion(type).text == nullptr) {
            continue;
        }
        ++described;
        bool listed = false;
        for (const OverlayNotificationType candidate : oc::kOutputCompletionNotificationTypes) {
            listed = listed || candidate == type;
        }
        EXPECT_TRUE(listed) << "completion " << value << " missing from the overlay width list";
    }
    for (const OverlayNotificationType candidate : oc::kOutputCompletionNotificationTypes) {
        ASSERT_NE(oc::DescribeOutputCompletion(candidate).text, nullptr) << static_cast<uint32_t>(candidate);
        if (oc::IsReplayNotification(static_cast<uint32_t>(candidate))) {
            ++listedReplay;
        }
    }
    EXPECT_EQ(described, std::size(oc::kOutputCompletionNotificationTypes));
    EXPECT_EQ(listedReplay, std::size(kReplayNotificationTypes));
}

// ---- In-game overlay notification gate ----

TEST(ReplayOverlayPolicyTest, ReplayNotificationsSurviveAnActiveBufferAndAnIdleOverlay) {
    for (const OverlayNotificationType type : kReplayNotificationTypes) {
        const auto value = static_cast<uint32_t>(type);
        EXPECT_TRUE(HookNotificationVisible(value, State::ReplayBuffering)) << value;
        EXPECT_TRUE(HookNotificationVisible(value, State::Idle)) << value;
    }
}

// A clip save that finishes after the user stopped buffering and started a real recording
// must not draw over that recording: replay feedback belongs to the session it came from.
TEST(ReplayOverlayPolicyTest, ReplayNotificationsStayOffAPlainRecording) {
    for (const OverlayNotificationType type : kReplayNotificationTypes) {
        const auto value = static_cast<uint32_t>(type);
        EXPECT_FALSE(HookNotificationVisible(value, State::RecordingVideo)) << value;
        EXPECT_FALSE(HookNotificationVisible(value, State::RecordingAudio)) << value;
        EXPECT_FALSE(HookNotificationVisible(value, State::StartingVideo)) << value;
    }
}

TEST(ReplayOverlayPolicyTest, RecordingFinalizationStaysIdleOnly) {
    for (const OverlayNotificationType type : {OverlayNotificationType::RecordingFinalizing,
                                               OverlayNotificationType::RecordingSaved,
                                               OverlayNotificationType::RecordingSavedAudioVideoDegraded,
                                               OverlayNotificationType::StreamingFailed}) {
        const auto value = static_cast<uint32_t>(type);
        EXPECT_TRUE(HookNotificationVisible(value, State::Idle)) << value;
        EXPECT_FALSE(HookNotificationVisible(value, State::RecordingVideo)) << value;
        EXPECT_FALSE(HookNotificationVisible(value, State::ReplayBuffering)) << value;
    }
}

// ---- Pseudo (desktop) overlay ----

TEST(ReplayOverlayPolicyTest, SharedMemoryReplayNotificationMapsToItsPseudoKind) {
    EXPECT_EQ(ToPseudoRecordingNotification(static_cast<uint32_t>(OverlayNotificationType::ReplaySaving)),
              pov::RecordingNotificationKind::ReplaySaving);
    EXPECT_EQ(ToPseudoRecordingNotification(static_cast<uint32_t>(OverlayNotificationType::ReplaySaved)),
              pov::RecordingNotificationKind::ReplaySaved);
    EXPECT_EQ(ToPseudoRecordingNotification(static_cast<uint32_t>(OverlayNotificationType::ReplaySavedDegraded)),
              pov::RecordingNotificationKind::ReplaySavedDegraded);
    EXPECT_EQ(ToPseudoRecordingNotification(static_cast<uint32_t>(OverlayNotificationType::ReplaySavedAudioDegraded)),
              pov::RecordingNotificationKind::ReplaySavedAudioDegraded);
    EXPECT_EQ(
        ToPseudoRecordingNotification(static_cast<uint32_t>(OverlayNotificationType::ReplaySavedAudioVideoDegraded)),
        pov::RecordingNotificationKind::ReplaySavedAudioVideoDegraded);
    EXPECT_EQ(ToPseudoRecordingNotification(static_cast<uint32_t>(OverlayNotificationType::ReplayFailed)),
              pov::RecordingNotificationKind::ReplayFailed);
    EXPECT_EQ(ToPseudoRecordingNotification(static_cast<uint32_t>(OverlayNotificationType::ReplayBufferInactive)),
              pov::RecordingNotificationKind::ReplayBufferInactive);
    EXPECT_EQ(ToPseudoRecordingNotification(static_cast<uint32_t>(OverlayNotificationType::RecordingFinalizing)),
              pov::RecordingNotificationKind::Finalizing);
}

TEST(ReplayOverlayPolicyTest, ReplayFeedbackShowsWhileBufferingContinues) {
    const auto in = [](State state, pov::RecordingNotificationKind kind) {
        pov::OverlayVisibilityInputs inputs = Base();
        inputs.recordingState = state;
        inputs.recordingNotification = kind;
        inputs.recordingNotifyUntilMs = inputs.nowMs + 7000;
        return inputs;
    };

    EXPECT_EQ(pov::SelectPseudoOverlayText(in(State::ReplayBuffering, pov::RecordingNotificationKind::ReplaySaving)),
              pov::OverlayTextKind::ReplaySaving);
    EXPECT_EQ(pov::SelectPseudoOverlayText(in(State::ReplayBuffering, pov::RecordingNotificationKind::ReplaySaved)),
              pov::OverlayTextKind::ReplaySaved);
    EXPECT_EQ(pov::SelectPseudoOverlayText(
                  in(State::ReplayBuffering, pov::RecordingNotificationKind::ReplaySavedAudioVideoDegraded)),
              pov::OverlayTextKind::ReplaySavedAudioVideoDegraded);
    EXPECT_EQ(pov::SelectPseudoOverlayText(in(State::ReplayBuffering, pov::RecordingNotificationKind::ReplayFailed)),
              pov::OverlayTextKind::ReplayFailed);
    EXPECT_EQ(pov::SelectPseudoOverlayText(
                  in(State::ReplayBuffering, pov::RecordingNotificationKind::ReplayBufferInactive)),
              pov::OverlayTextKind::ReplayBufferInactive);
    // Idle keeps showing them, which is the path a save noticed after the buffer stopped takes.
    EXPECT_EQ(pov::SelectPseudoOverlayText(in(State::Idle, pov::RecordingNotificationKind::ReplaySaved)),
              pov::OverlayTextKind::ReplaySaved);
}

TEST(ReplayOverlayPolicyTest, RecordingFinalizationIsNotShownWhileBufferingOrRecording) {
    const auto in = [](State state, pov::RecordingNotificationKind kind) {
        pov::OverlayVisibilityInputs inputs = Base();
        inputs.recordingState = state;
        inputs.recordingNotification = kind;
        inputs.recordingNotifyUntilMs = inputs.nowMs + 7000;
        return inputs;
    };
    EXPECT_EQ(pov::SelectPseudoOverlayText(in(State::ReplayBuffering, pov::RecordingNotificationKind::Saved)),
              pov::OverlayTextKind::None);
    EXPECT_EQ(pov::SelectPseudoOverlayText(in(State::ReplayBuffering, pov::RecordingNotificationKind::Finalizing)),
              pov::OverlayTextKind::None);
    EXPECT_EQ(pov::SelectPseudoOverlayText(in(State::RecordingVideo, pov::RecordingNotificationKind::Saved)),
              pov::OverlayTextKind::None);
    EXPECT_EQ(pov::SelectPseudoOverlayText(in(State::Idle, pov::RecordingNotificationKind::Finalizing)),
              pov::OverlayTextKind::RecordingFinalizing);
}

// Buffering is a recording state, so the NOT RECORDING warning is suppressed by the state
// itself: IsRecording() covers ReplayBuffering, and a stale visible blink phase must not
// bring the warning back.
TEST(ReplayOverlayPolicyTest, NotRecordingWarningIsSuppressedWhileBuffering) {
    pov::OverlayVisibilityInputs in = Base();
    in.mode = 1;
    in.recordingState = State::ReplayBuffering;
    in.warnVisible = true;
    EXPECT_EQ(pov::SelectPseudoOverlayText(in), pov::OverlayTextKind::None);
    EXPECT_TRUE(pov::ShouldPseudoOverlayBeVisible(in));

    in.recordingState = State::Idle;
    EXPECT_EQ(pov::SelectPseudoOverlayText(in), pov::OverlayTextKind::NotRecording);

    // Mode 2 with the indicator hidden: the buffering state alone shows nothing, because the
    // warning is the only element that mode draws.
    pov::OverlayVisibilityInputs modeTwo = Base();
    modeTwo.recordingState = State::ReplayBuffering;
    modeTwo.warnVisible = true;
    EXPECT_EQ(pov::SelectPseudoOverlayText(modeTwo), pov::OverlayTextKind::None);
    EXPECT_FALSE(pov::ShouldPseudoOverlayBeVisible(modeTwo));
}

TEST(ReplayOverlayPolicyTest, ReplayStateKeepsTheIndicatorAndBannersAlive) {
    pov::OverlayVisibilityInputs in = Base();
    in.mode = 2;
    in.recordingState = State::ReplayBuffering;
    in.recordingNotification = pov::RecordingNotificationKind::ReplaySaved;
    in.recordingNotifyUntilMs = in.nowMs + 7000;
    EXPECT_TRUE(pov::ShouldPseudoOverlayBeVisible(in));

    // Mode 0/1 draw the dot for the buffering state itself.
    pov::OverlayVisibilityInputs indicator = Base();
    indicator.mode = 0;
    indicator.recordingState = State::ReplayBuffering;
    EXPECT_TRUE(pov::ShouldPseudoOverlayBeVisible(indicator));

    // The capture-dark request only suppresses startup status, never a live buffered session.
    indicator.statusDarkForCapture = true;
    EXPECT_TRUE(pov::ShouldPseudoOverlayBeVisible(indicator));

    pov::OverlayVisibilityInputs starting = Base();
    starting.mode = 0;
    starting.recordingState = State::StartingReplay;
    starting.statusDarkForCapture = true;
    EXPECT_FALSE(pov::ShouldPseudoOverlayBeVisible(starting));
    starting.statusDarkForCapture = false;
    starting.mode = 1;
    EXPECT_EQ(pov::SelectPseudoOverlayText(starting), pov::OverlayTextKind::Starting);
}

TEST(ReplayOverlayPolicyTest, PseudoTextKindRoundTripsToTheSharedWording) {
    using Kind = pov::OverlayTextKind;
    for (const Kind kind : {Kind::ReplaySaved, Kind::ReplaySavedDegraded, Kind::ReplaySavedAudioDegraded,
                            Kind::ReplaySavedAudioVideoDegraded, Kind::ReplayFailed, Kind::ReplayBufferInactive}) {
        const auto type = ToOutputCompletionNotification(kind);
        const auto completion = oc::DescribeOutputCompletion(type);
        ASSERT_NE(completion.text, nullptr) << static_cast<uint32_t>(kind);
        EXPECT_TRUE(oc::IsReplayNotification(static_cast<uint32_t>(type))) << static_cast<uint32_t>(kind);

        pov::OverlayVisibilityInputs in = Base();
        in.recordingState = State::ReplayBuffering;
        in.recordingNotification = ToPseudoRecordingNotification(static_cast<uint32_t>(type));
        in.recordingNotifyUntilMs = in.nowMs + 7000;
        EXPECT_EQ(pov::SelectPseudoOverlayText(in), kind) << static_cast<uint32_t>(kind);
    }
    // The in-progress text is the overlays' own, so it has no shared completion entry.
    EXPECT_EQ(ToOutputCompletionNotification(Kind::ReplaySaving), OverlayNotificationType::None);
    EXPECT_EQ(oc::DescribeOutputCompletion(ToOutputCompletionNotification(Kind::ReplaySaving)).text, nullptr);
    EXPECT_EQ(ToOutputCompletionNotification(Kind::None), OverlayNotificationType::None);
}

TEST(ReplayOverlayPolicyTest, ExpiredReplayFeedbackIsNotShown) {
    pov::OverlayVisibilityInputs in = Base();
    in.recordingState = State::ReplayBuffering;
    in.recordingNotification = pov::RecordingNotificationKind::ReplaySaved;
    in.recordingNotifyUntilMs = in.nowMs;
    EXPECT_EQ(pov::SelectPseudoOverlayText(in), pov::OverlayTextKind::None);
}

// The completion wording is shared, so the replay text a user reads must never be a copy of
// the recording text with a different prefix alone: "failed" and "degraded" stay comparable.
TEST(ReplayOverlayPolicyTest, ReplayAndRecordingWordingStayComparable) {
    for (uint32_t value = 0; value <= kLastNotificationType; ++value) {
        const auto type = static_cast<OverlayNotificationType>(value);
        const char* text = oc::DescribeOutputCompletion(type).text;
        if (text == nullptr) {
            continue;
        }
        const bool replayText = std::strncmp(text, "Replay", 6) == 0;
        EXPECT_EQ(replayText, oc::IsReplayNotification(value)) << value << " '" << text << "'";
    }
}
