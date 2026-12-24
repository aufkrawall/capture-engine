#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <string>

#include "common/capture/output_completion_notification.h"
#include "common/overlay/pseudo_overlay_completion.h"
#include "common/overlay/pseudo_overlay_visibility.h"
#include "common/overlay/recording_indicator_policy.h"
#include "common/overlay/overlay_layout_policy.h"
#include "common/overlay/overlay_panel.h"

namespace ri = ce::recording_indicator;
namespace oc = ce::output_completion;
namespace pov = ce::pseudo_overlay;
namespace panel = ce::overlay_panel;
namespace layout = ce::overlay_layout;

namespace {

using State = ri::State;

// Every notification type the shared enum defines, so a value added later is covered here
// instead of silently escaping the completeness checks.
constexpr uint32_t kLastNotificationType =
    static_cast<uint32_t>(OverlayNotificationType::GpuSchedulingStuck);

constexpr OverlayNotificationType kReplayNotificationTypes[] = {
    OverlayNotificationType::ReplaySaving,
    OverlayNotificationType::ReplaySaved,
    OverlayNotificationType::ReplaySavedDegraded,
    OverlayNotificationType::ReplaySavedAudioDegraded,
    OverlayNotificationType::ReplaySavedAudioVideoDegraded,
    OverlayNotificationType::ReplayFailed,
    OverlayNotificationType::ReplayBufferInactive,
};

// The production predicate both overlays call (common/overlay/pseudo_overlay_visibility.h):
// replay clip feedback belongs to the buffered session that produced it, and recording
// finalization feedback stays idle-only so it cannot cover a newer recording.
bool Allows(uint32_t type, State state) {
    return pov::AllowsOverlayNotification(state, static_cast<OverlayNotificationType>(type));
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
                                               OverlayNotificationType::ScreenshotSavedColorUnverified,
                                               OverlayNotificationType::RecordingFinalizing,
                                               OverlayNotificationType::RecordingSaved,
                                               OverlayNotificationType::RecordingCanceled,
                                               OverlayNotificationType::StreamingFailed,
                                               OverlayNotificationType::NoInjectTarget}) {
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
        // "Saving replay..." is progress text the overlays draw themselves, so it must not be
        // reserved as a completion: it would widen the panel for a state it never reaches.
        EXPECT_NE(candidate, OverlayNotificationType::ReplaySaving);
    }
    EXPECT_EQ(described, std::size(oc::kOutputCompletionNotificationTypes));
    // Every replay type except ReplaySaving is a completion with a reserved width.
    EXPECT_EQ(listedReplay, std::size(kReplayNotificationTypes) - 1);
    EXPECT_EQ(listedReplay, 6U);
}

// ---- Shared notification gate (both overlays call this) ----

TEST(ReplayOverlayPolicyTest, ReplayNotificationsSurviveAnIdleBufferAndAPendingStart) {
    for (const OverlayNotificationType type : kReplayNotificationTypes) {
        const auto value = static_cast<uint32_t>(type);
        EXPECT_TRUE(Allows(value, State::Idle)) << value;
        EXPECT_TRUE(Allows(value, State::ReplayBuffering)) << value;
        // A clip that finishes while media is still arming the next buffer must not be lost:
        // the desktop overlay keeps it stored until the buffering state publishes.
        EXPECT_TRUE(Allows(value, State::StartingReplay)) << value;
        EXPECT_FALSE(Allows(value, State::RecordingVideo)) << value;
        EXPECT_FALSE(Allows(value, State::RecordingAudio)) << value;
        EXPECT_FALSE(Allows(value, State::StartingVideo)) << value;
        EXPECT_FALSE(Allows(value, State::StartingAudio)) << value;
    }
}

// A clip save that finishes after the user stopped buffering and started a real recording
// must not draw over that recording: replay feedback belongs to the session it came from.
TEST(ReplayOverlayPolicyTest, ReplayNotificationsStayOffAPlainRecording) {
    for (const OverlayNotificationType type : kReplayNotificationTypes) {
        const auto value = static_cast<uint32_t>(type);
        EXPECT_FALSE(Allows(value, State::RecordingVideo)) << value;
        EXPECT_FALSE(Allows(value, State::RecordingAudio)) << value;
        EXPECT_FALSE(Allows(value, State::StartingVideo)) << value;
    }
}

TEST(ReplayOverlayPolicyTest, RecordingFinalizationStaysIdleOnly) {
    for (const OverlayNotificationType type : {OverlayNotificationType::RecordingFinalizing,
                                               OverlayNotificationType::RecordingSaved,
                                               OverlayNotificationType::RecordingSavedAudioVideoDegraded,
                                               OverlayNotificationType::StreamingFailed}) {
        const auto value = static_cast<uint32_t>(type);
        EXPECT_TRUE(Allows(value, State::Idle)) << value;
        EXPECT_FALSE(Allows(value, State::ReplayBuffering)) << value;
        EXPECT_FALSE(Allows(value, State::StartingReplay)) << value;
        EXPECT_FALSE(Allows(value, State::RecordingVideo)) << value;
        EXPECT_FALSE(Allows(value, State::StartingAudio)) << value;
    }
}

// Screenshots are neither a completion nor replay feedback, so a recording never hides them.
TEST(ReplayOverlayPolicyTest, ScreenshotFeedbackIsNeverHeldBack) {
    for (const OverlayNotificationType type :
         {OverlayNotificationType::ScreenshotSaved, OverlayNotificationType::ScreenshotFailed,
          OverlayNotificationType::ScreenshotSavedColorUnverified}) {
        const auto value = static_cast<uint32_t>(type);
        for (const State state : {State::Idle, State::StartingVideo, State::RecordingVideo, State::RecordingAudio,
                                  State::StartingReplay, State::ReplayBuffering}) {
            EXPECT_TRUE(Allows(value, state)) << value << " state " << static_cast<int>(state);
        }
    }
}

// "Nothing to draw" is one verdict for both vocabularies, and a notification a newer producer
// invented is not something this build can name on screen.
TEST(ReplayOverlayPolicyTest, NoneAndUnknownTypesAreRefusedByBothOverloads) {
    const auto unknown = static_cast<OverlayNotificationType>(kLastNotificationType + 1);
    for (const State state : {State::Idle, State::StartingVideo, State::RecordingVideo, State::StartingReplay,
                              State::ReplayBuffering}) {
        EXPECT_FALSE(pov::AllowsOverlayNotification(state, OverlayNotificationType::None)) << static_cast<int>(state);
        EXPECT_FALSE(pov::AllowsOverlayNotification(state, pov::RecordingNotificationKind::None))
            << static_cast<int>(state);
        EXPECT_FALSE(pov::AllowsOverlayNotification(state, unknown)) << static_cast<int>(state);
    }
}

// The pseudo overlay's own vocabulary has to reach the same verdict as the shared enum, or
// the desktop overlay would store a notification the in-game one drops (and vice versa).
TEST(ReplayOverlayPolicyTest, PseudoKindGateMatchesTheSharedEnumGate) {
    using Kind = pov::RecordingNotificationKind;
    for (const OverlayNotificationType type : oc::kOutputCompletionNotificationTypes) {
        const auto value = static_cast<uint32_t>(type);
        const Kind kind = ToPseudoRecordingNotification(value);
        ASSERT_NE(kind, Kind::None) << value;
        for (const State state : {State::Idle, State::StartingVideo, State::StartingReplay, State::RecordingVideo,
                                  State::ReplayBuffering}) {
            EXPECT_EQ(pov::AllowsOverlayNotification(state, kind), Allows(value, state))
                << value << " state " << static_cast<int>(state);
        }
    }
    for (const State state : {State::Idle, State::StartingReplay, State::RecordingVideo}) {
        EXPECT_FALSE(pov::AllowsOverlayNotification(state, Kind::None)) << static_cast<int>(state);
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

// ---- In-game overlay panel: what the recording slot actually draws ----

namespace {

// A font whose metrics are known, so a layout's output can be inspected without a renderer.
class FakeMeasure final : public panel::TextMeasure {
public:
    float Width(const char* text, panel::Size size) const override {
        return static_cast<float>(std::strlen(text)) * CharWidth(size);
    }
    panel::FontMetrics Font(panel::Size size) const override {
        switch (size) {
            case panel::Size::Small:
                return {12.0f, 11.0f, 8.0f};
            case panel::Size::Hero:
                return {32.0f, 28.0f, 23.0f};
            case panel::Size::Base:
                break;
        }
        return {14.0f, 13.0f, 10.0f};
    }

private:
    static float CharWidth(panel::Size size) {
        return size == panel::Size::Small ? 6.0f : (size == panel::Size::Hero ? 18.0f : 7.0f);
    }
};

constexpr panel::Layout kLayouts[] = {panel::Layout::Hero, panel::Layout::List, panel::Layout::Meters,
                                      panel::Layout::Strip, panel::Layout::StripVertical};

const char* LayoutName(panel::Layout layout) {
    switch (layout) {
        case panel::Layout::Hero:
            return "hero";
        case panel::Layout::List:
            return "list";
        case panel::Layout::Meters:
            return "meters";
        case panel::Layout::Strip:
            return "strip";
        case panel::Layout::StripVertical:
            return "strip_vertical";
    }
    return "?";
}

// Only the recording slot: what it draws is the whole subject here.
panel::Inputs RecordingInputs(panel::RecordingKind kind, const char* text, const char* warning = "") {
    panel::Inputs in;
    in.rowMask = layout::kRowRecording;
    in.recording.kind = kind;
    in.recording.text = text;
    in.recording.warning = warning;
    return in;
}

panel::Scene BuildScene(panel::Layout layout, const panel::Inputs& in) {
    panel::Scene scene;
    const FakeMeasure measure;
    panel::Build(layout, in, measure, scene);
    return scene;
}

const panel::TextOp* FindExact(const panel::Scene& scene, const char* text) {
    for (const panel::TextOp& op : scene.texts) {
        if (std::strcmp(op.text, text) == 0)
            return &op;
    }
    return nullptr;
}

bool Shows(const panel::Scene& scene, const char* fragment) {
    return std::any_of(scene.texts.begin(), scene.texts.end(),
                       [fragment](const panel::TextOp& op) { return std::strstr(op.text, fragment) != nullptr; });
}

// The recording-red chip is the one thing a buffered session must never be drawn as.
bool HasChip(const panel::Scene& scene) {
    return std::any_of(scene.rects.begin(), scene.rects.end(),
                       [](const panel::RectOp& rect) { return rect.fill == panel::Fill::Chip; });
}

}  // namespace

TEST(ReplayOverlayPolicyTest, ReplayBadgeReplacesTheRecordingChipInEveryLayout) {
    for (const panel::Layout layout : kLayouts) {
        SCOPED_TRACE(LayoutName(layout));
        const panel::Scene scene = BuildScene(layout, RecordingInputs(panel::RecordingKind::Replay, "REPLAY 00:24"));
        const panel::TextOp* text = FindExact(scene, "REPLAY 00:24");
        ASSERT_NE(text, nullptr);
        EXPECT_EQ(text->tone, panel::Tone::Replay);
        EXPECT_FALSE(HasChip(scene));
    }
}

// The contrast is the point: a live recording keeps its chip and its white-on-red text.
TEST(ReplayOverlayPolicyTest, LiveRecordingKeepsItsChipSoTheTwoStayDistinguishable) {
    for (const panel::Layout layout : kLayouts) {
        SCOPED_TRACE(LayoutName(layout));
        const panel::Scene scene = BuildScene(layout, RecordingInputs(panel::RecordingKind::Live, "REC 00:00:01"));
        const panel::TextOp* text = FindExact(scene, "REC 00:00:01");
        ASSERT_NE(text, nullptr);
        EXPECT_EQ(text->tone, panel::Tone::OnChip);
        EXPECT_TRUE(HasChip(scene));
        EXPECT_FALSE(Shows(scene, "REPLAY"));
    }
}

// Encoder overload during replay buffering rides along with the teal label instead of forcing
// the session back into the red recording chip.
TEST(ReplayOverlayPolicyTest, EncoderOverloadDuringReplayStaysOnTheReplayLabel) {
    for (const panel::Layout layout : kLayouts) {
        SCOPED_TRACE(LayoutName(layout));
        const panel::Scene scene =
            BuildScene(layout, RecordingInputs(panel::RecordingKind::Replay, "REPLAY 00:24", "!ENCODER OVERLOAD!"));
        const panel::TextOp* text = FindExact(scene, "REPLAY 00:24 !ENCODER OVERLOAD!");
        ASSERT_NE(text, nullptr);
        EXPECT_EQ(text->tone, panel::Tone::Replay);
        EXPECT_FALSE(HasChip(scene));
    }
}

// A live recording keeps its own overload path, so the panel change above did not swallow it.
TEST(ReplayOverlayPolicyTest, EncoderOverloadDuringLiveRecordingStillUsesTheRecordingChip) {
    for (const panel::Layout layout : kLayouts) {
        SCOPED_TRACE(LayoutName(layout));
        const panel::Scene scene =
            BuildScene(layout, RecordingInputs(panel::RecordingKind::Live, "REC 00:00:01", "!ENCODER OVERLOAD!"));
        const panel::TextOp* text = FindExact(scene, "REC 00:00:01 !ENCODER OVERLOAD!");
        ASSERT_NE(text, nullptr);
        EXPECT_EQ(text->tone, panel::Tone::OnChip);
        EXPECT_TRUE(HasChip(scene));
    }
}

// The buffer has not filled yet, so the label says REPLAY rather than a timer counting from 0.
TEST(ReplayOverlayPolicyTest, EmptyReplayBufferSaysReplayWithoutATimer) {
    for (const panel::Layout layout : kLayouts) {
        SCOPED_TRACE(LayoutName(layout));
        const panel::Scene scene = BuildScene(layout, RecordingInputs(panel::RecordingKind::Replay, "REPLAY"));
        const panel::TextOp* text = FindExact(scene, "REPLAY");
        ASSERT_NE(text, nullptr);
        EXPECT_EQ(text->tone, panel::Tone::Replay);
        EXPECT_FALSE(Shows(scene, "00:00"));
    }
}
