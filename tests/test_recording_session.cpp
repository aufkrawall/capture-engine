#include <gtest/gtest.h>

#include <string>
#include <functional>
#include <optional>
#include <vector>

// Exercise the product session implementation without the controller's UI/process globals.
// NOLINTNEXTLINE(bugprone-suspicious-include) - deliberately compile the actual controller owner
#include "runtime/recording/recording_session.cpp"
#include "runtime/children/host_children.h"
#include "runtime/core/recording_owner.h"

namespace {
using namespace ce::controller;

struct Effects final : RecordingEffects {
    std::vector<std::string> events;
    bool ready = true;
    bool inject = true;
    bool publication = true;
    CommandOutcome start = CommandOutcome::Accepted;
    CommandOutcome audio = CommandOutcome::Accepted;
    CommandOutcome stop = CommandOutcome::Accepted;
    int failures = 0;
    int lives = 0;
    int finalizing = 0;
    int stops = 0;
    int injectStops = 0;
    int mediaReleases = 0;
    int stopResults = 0;
    int endedByMedia = 0;
    std::string endedReason;
    std::optional<CommandOutcome> injectStop;
    std::function<void()> onStop;
    int starts = 0;
    int automaticDisabled = 0;
    int mediaLost = 0;
    uint64_t pendingMs = 0;
    uint64_t liveMs = 0;
    bool exact = false;
    bool streamingFailure = false;
    uint32_t failureCode = 0;
    bool deadMediaCleared = false;
    std::function<void()> onReady;

    void PrepareIdentity() override { events.emplace_back("identity"); }
    bool PublishIntent(RecordingStartIntent intent, const char*) override {
        events.emplace_back(intent == RecordingStartIntent::Idle ? "idle" : "intent");
        return publication;
    }
    bool EnsureMedia() override {
        events.emplace_back("ready");
        if (onReady)
            onReady();
        return ready;
    }
    void EnsureSensor() override { events.emplace_back("sensor"); }
    bool InjectConnected() const override { return inject; }
    CommandOutcome StartInject() override { ++starts; return start; }
    CommandOutcome StartAudioMedia() override { events.emplace_back("audio"); return audio; }
    CommandOutcome StopMedia(const char*, uint32_t) override {
        events.emplace_back("stop"); ++stops;
        if (onStop) onStop();
        return stop;
    }
    CommandOutcome StopInject(const char*, uint32_t) override {
        events.emplace_back("inject-stop"); ++injectStops;
        return injectStop.value_or(stop);
    }
    void ReleaseMedia() override { events.emplace_back("release-media"); ++mediaReleases; }
    void Notice(RecordingNotice notice, const RecordingSnapshot& snapshot, const char* reason, uint64_t elapsed,
                bool mediaExact) override {
        if (notice == RecordingNotice::StopResult) ++stopResults;
        if (notice == RecordingNotice::Requested)
            events.emplace_back(snapshot.requested ? "requested" : "released");
        if (notice == RecordingNotice::Failed) { ++failures; streamingFailure = snapshot.streaming; failureCode = snapshot.lastFailure; }
        if (notice == RecordingNotice::Finalizing) { ++finalizing; pendingMs = elapsed; }
        if (notice == RecordingNotice::Live) { ++lives; liveMs = elapsed; exact = mediaExact; }
        if (notice == RecordingNotice::EndedByMedia) {
            ++endedByMedia;
            endedReason = reason ? reason : "";
            events.emplace_back("ended-by-media");
        }
    }
    void ClearMediaFailure(uint32_t, bool mediaGone) override { deadMediaCleared = mediaGone; }
    void Failed(ce::controller::RecordingFailure failure) override {
        automaticDisabled += failure == ce::controller::RecordingFailure::Integrity;
        mediaLost += failure == ce::controller::RecordingFailure::MediaLost;
    }
};

class RecordingSessionTest : public testing::Test {
protected:
    Effects effects;
    RecordingSession session{effects};
    CommandOutcome Start(RecordingStartIntent intent = RecordingStartIntent::Video) {
        return session.Start(intent, 100, "test start");
    }
    RecordingObservation Observation() {
        RecordingObservation result;
        result.request = session.Snapshot().request;
        result.now = 500;
        return result;
    }
};
}  // namespace

TEST_F(RecordingSessionTest, AcceptedStartPublishesBeforeReadinessAndDoesNotClaimLive) {
    EXPECT_EQ(Start(), CommandOutcome::Accepted);
    EXPECT_EQ(effects.events, (std::vector<std::string>{"identity", "intent", "requested", "sensor", "ready"}));
    EXPECT_TRUE(session.Snapshot().requested);
    EXPECT_FALSE(session.Snapshot().observedLive);
    EXPECT_EQ(session.Snapshot().pendingSince, 100u);
    EXPECT_EQ(Start(), CommandOutcome::Rejected);
}

TEST_F(RecordingSessionTest, PendingStopClearsOwnershipBeforeChildAcceptanceAndAllowsImmediateRestart) {
    Start();
    effects.events.clear();
    EXPECT_EQ(session.Stop("stop", 250), CommandOutcome::Accepted);
    EXPECT_EQ(effects.events, (std::vector<std::string>{"idle", "released", "stop", "release-media"}));
    EXPECT_EQ(effects.pendingMs, 150u);
    EXPECT_FALSE(session.Snapshot().requested);
    EXPECT_EQ(session.Snapshot().pendingSince, 0u);
    EXPECT_EQ(session.Snapshot().pendingIntent, RecordingStartIntent::Idle);
    EXPECT_EQ(session.Stop("repeat", 251), CommandOutcome::Accepted);
    EXPECT_EQ(effects.finalizing, 1);
    EXPECT_EQ(effects.stops, 1);
    EXPECT_EQ(session.Start(RecordingStartIntent::AudioOnly, 300, "next"), CommandOutcome::Accepted);
    EXPECT_EQ(session.Snapshot().request, 2u);
}

TEST_F(RecordingSessionTest, UnknownAndRejectedStopsDoNotRestoreRequestedOwnership) {
    for (auto outcome : {CommandOutcome::AcknowledgementUnknown, CommandOutcome::Rejected}) {
        Start();
        effects.stop = outcome;
        EXPECT_EQ(session.Stop("stop", 150), outcome);
        EXPECT_FALSE(session.Snapshot().requested);
        EXPECT_EQ(session.Snapshot().lastStop, outcome);
    }
}

TEST_F(RecordingSessionTest, MediaStampCommitsLiveExactlyOnceAndStaleRequestsCannotConfirmNextStart) {
    Start();
    auto old = Observation();
    old.live = true;
    old.liveSince = 300;
    session.Observe(old);
    session.Observe(old);
    EXPECT_EQ(effects.lives, 1);
    EXPECT_EQ(effects.liveMs, 200u);
    EXPECT_TRUE(effects.exact);
    session.Stop("stop", 550);
    session.Start(RecordingStartIntent::Video, 600, "next");
    session.Observe(old);
    EXPECT_EQ(effects.lives, 1);
    auto staleStamp = Observation();
    staleStamp.live = true;
    staleStamp.liveSince = 300;
    session.Observe(staleStamp);
    EXPECT_EQ(effects.lives, 1);
    EXPECT_FALSE(session.Snapshot().observedLive);
}

TEST_F(RecordingSessionTest, MissingLiveStampUsesObservationWithoutClaimingExactTiming) {
    Start();
    auto observation = Observation();
    observation.live = true;
    session.Observe(observation);
    EXPECT_EQ(effects.liveMs, 400u);
    EXPECT_FALSE(effects.exact);
}

TEST_F(RecordingSessionTest, ReadinessAndStartFailuresRollbackAndPublishOneFailure) {
    effects.ready = false;
    EXPECT_EQ(Start(), CommandOutcome::Rejected);
    EXPECT_EQ(effects.failures, 1);
    EXPECT_FALSE(effects.streamingFailure) << "a recording never reports a failed stream";
    EXPECT_FALSE(session.Snapshot().requested);
    effects.ready = true;
    effects.start = CommandOutcome::AcknowledgementUnknown;
    EXPECT_EQ(Start(), CommandOutcome::AcknowledgementUnknown);
    EXPECT_EQ(effects.starts, 2);
    EXPECT_EQ(effects.failures, 2);
    EXPECT_EQ(session.Snapshot().pendingSince, 0u);
}

TEST_F(RecordingSessionTest, AudioOnlyCanStartWithoutInjectAndDoesNotUseStreamingOrSensors) {
    effects.inject = false;
    effects.publication = false;
    EXPECT_EQ(Start(RecordingStartIntent::AudioOnly), CommandOutcome::Accepted);
    EXPECT_FALSE(session.Snapshot().streaming);
    EXPECT_EQ(effects.starts, 0);
    EXPECT_EQ(effects.events, (std::vector<std::string>{"identity", "intent", "requested", "ready", "intent", "audio"}));
    EXPECT_EQ(session.Toggle(RecordingStartIntent::Video, 250, "toggle"), CommandOutcome::Accepted);
    EXPECT_EQ(effects.stops, 1);
}

TEST_F(RecordingSessionTest, ChildLossBeforeLiveAndIntegrityFailureAreReconciledOnce) {
    Start();
    auto observation = Observation();
    observation.injectAvailable = false;
    session.Observe(observation);
    session.Observe(observation);
    EXPECT_EQ(effects.failures, 1);
    EXPECT_EQ(effects.stops, 1);
    EXPECT_EQ(effects.automaticDisabled, 0);
    Start(RecordingStartIntent::AudioOnly);
    observation = Observation();
    observation.failure = 1;
    session.Observe(observation);
    session.Observe(observation);
    EXPECT_EQ(effects.failures, 2);
    EXPECT_EQ(effects.automaticDisabled, 1);
    EXPECT_EQ(effects.mediaLost, 0) << "a failure the media reported is not a crash";
    EXPECT_FALSE(effects.streamingFailure);
}

TEST_F(RecordingSessionTest, MediaDeathAfterLiveClearsVisibleStateAndIsReportedAsACrash) {
    Start();
    auto observation = Observation();
    observation.live = true;
    observation.liveSince = 200;
    session.Observe(observation);
    observation.mediaAvailable = false;
    session.Observe(observation);
    EXPECT_TRUE(effects.deadMediaCleared);
    EXPECT_EQ(effects.failures, 1);
    EXPECT_EQ(effects.mediaLost, 1);
    EXPECT_EQ(effects.automaticDisabled, 0);
    EXPECT_EQ(effects.stops, 0);
    EXPECT_FALSE(session.Snapshot().requested);
}

TEST_F(RecordingSessionTest, MediaEndedRecordingRetiresMediaWithoutFailureOrAutomaticDisable) {
    Start();
    auto observation = Observation();
    observation.live = true;
    observation.liveSince = 200;
    session.Observe(observation);
    effects.events.clear();

    // The media process stopped the recording on its own (for example after a write failure on a dropped share),
    // cleared its live bit, finalized the committed prefix, and exited before or during this observation.
    observation.live = false;
    observation.liveSince = 0;
    observation.mediaAvailable = false;
    observation.mediaEnded = ce::media_end::Encode(ce::media_end::Reason::OutputFailed, 200);
    session.Observe(observation);

    EXPECT_FALSE(session.Snapshot().requested);
    EXPECT_EQ(effects.failures, 0);
    EXPECT_EQ(effects.automaticDisabled, 0);
    EXPECT_EQ(effects.stops, 0);
    EXPECT_EQ(effects.injectStops, 0);
    EXPECT_EQ(effects.mediaReleases, 1);
    EXPECT_EQ(effects.endedByMedia, 1);
    EXPECT_EQ(effects.endedReason, "output_failed");
    EXPECT_TRUE(effects.deadMediaCleared);
    EXPECT_EQ(effects.events, (std::vector<std::string>{"idle", "released", "ended-by-media", "release-media"}));
}

TEST_F(RecordingSessionTest, MediaEndedNoticeBeforeControllerObservesLiveStillRetiresWithoutFailure) {
    Start();
    auto observation = Observation();
    // Media went live at 150 and ended itself before the controller's first health poll at 500.
    observation.live = false;
    observation.mediaAvailable = false;
    observation.mediaEnded = ce::media_end::Encode(ce::media_end::Reason::VideoOutputFailed, 150);
    session.Observe(observation);

    EXPECT_FALSE(session.Snapshot().requested);
    EXPECT_EQ(effects.failures, 0);
    EXPECT_EQ(effects.automaticDisabled, 0);
    EXPECT_EQ(effects.mediaReleases, 1);
    EXPECT_EQ(effects.endedByMedia, 1);
    EXPECT_EQ(effects.endedReason, "video_output_failed");
}

TEST_F(RecordingSessionTest, StaleMediaEndedNoticeFromEarlierRecordingDoesNotEndNewRequest) {
    Start();
    session.Stop("stop first", 250);
    ASSERT_EQ(session.Start(RecordingStartIntent::Video, 600, "second"), CommandOutcome::Accepted);

    auto observation = Observation();
    observation.mediaEnded = ce::media_end::Encode(ce::media_end::Reason::OutputFailed, 300);
    session.Observe(observation);

    EXPECT_TRUE(session.Snapshot().requested);
    EXPECT_EQ(effects.endedByMedia, 0);
    EXPECT_EQ(effects.failures, 0);
}

TEST(MediaEndedRecordingPolicyTest, RequestStopEncodesFirstReasonPerLiveStampAndPublishesFinalizing) {
    CaptureState state{};
    // Before the recording has a live stamp, RequestStop only sets cmdStopRecording.
    ce::media_end::RequestStop(state, ce::media_end::Reason::OutputFailed, 1000);
    EXPECT_TRUE(state.cmdStopRecording.load(std::memory_order_acquire));
    EXPECT_EQ(state.mediaEndedRecording.load(std::memory_order_acquire), 0u);

    state.cmdStopRecording.store(false, std::memory_order_release);
    state.recordingStartTime.store(500, std::memory_order_release);
    ce::media_end::RequestStop(state, ce::media_end::Reason::OutputFailed, 1200);
    EXPECT_TRUE(state.cmdStopRecording.load(std::memory_order_acquire));
    EXPECT_EQ(state.notificationType.load(std::memory_order_acquire),
              static_cast<uint32_t>(OverlayNotificationType::RecordingFinalizing));
    EXPECT_EQ(state.notificationExpiry.load(std::memory_order_acquire), 61200u);

    // A second self-stop in the same recording keeps the first reason.
    ce::media_end::RequestStop(state, ce::media_end::Reason::VideoOutputFailed, 1300);
    const ce::media_end::Notice first = ce::media_end::Decode(state.mediaEndedRecording.load(std::memory_order_acquire));
    EXPECT_EQ(first.reason, ce::media_end::Reason::OutputFailed);
    EXPECT_EQ(first.liveSinceMs, 500u);

    // A later recording with a new live stamp replaces the notice.
    state.recordingStartTime.store(900, std::memory_order_release);
    ce::media_end::RequestStop(state, ce::media_end::Reason::OutputSpoolExhausted, 2000);
    const ce::media_end::Notice second =
        ce::media_end::Decode(state.mediaEndedRecording.load(std::memory_order_acquire));
    EXPECT_EQ(second.reason, ce::media_end::Reason::OutputSpoolExhausted);
    EXPECT_EQ(second.liveSinceMs, 900u);
}

TEST_F(RecordingSessionTest, ShutdownDisarmsPendingStartWithoutClaimingFinalization) {
    Start();
    session.Shutdown("shutdown");
    EXPECT_FALSE(session.Snapshot().requested);
    EXPECT_EQ(session.Snapshot().pendingSince, 0u);
    EXPECT_EQ(effects.finalizing, 0);
}

TEST_F(RecordingSessionTest, ReentrantStopDuringReadinessCancelsTheInFlightStartWithoutSendingStart) {
    effects.onReady = [&] {
        EXPECT_EQ(session.Start(RecordingStartIntent::AudioOnly, 120, "nested"), CommandOutcome::Rejected);
        EXPECT_EQ(session.Stop("cancel during readiness", 150), CommandOutcome::Accepted);
    };
    EXPECT_EQ(Start(), CommandOutcome::Rejected);
    EXPECT_FALSE(session.Snapshot().requested);
    EXPECT_EQ(effects.starts, 0);
    EXPECT_EQ(effects.stops, 1);
    EXPECT_EQ(effects.failures, 0);
    effects.onReady = {};
    EXPECT_EQ(Start(), CommandOutcome::Accepted);
}

TEST_F(RecordingSessionTest, MissingInjectAndAudioCommandFailuresDisarmEveryStart) {
    effects.inject = false;
    EXPECT_EQ(Start(), CommandOutcome::Rejected);
    EXPECT_FALSE(session.Snapshot().requested);
    effects.audio = CommandOutcome::Rejected;
    EXPECT_EQ(Start(RecordingStartIntent::AudioOnly), CommandOutcome::Rejected);
    EXPECT_EQ(effects.failures, 2);
    EXPECT_FALSE(effects.streamingFailure);
    EXPECT_EQ(session.Snapshot().pendingSince, 0u);
}

TEST_F(RecordingSessionTest, StopOwnerClassifiesEveryEndpointCombinationAndReleasesExactlyOnce) {
    for (auto media : {CommandOutcome::Accepted, CommandOutcome::Rejected, CommandOutcome::AcknowledgementUnknown}) {
        for (auto inject : {CommandOutcome::Accepted, CommandOutcome::Rejected, CommandOutcome::AcknowledgementUnknown}) {
            Start();
            effects.stop = media;
            effects.injectStop = inject;
            effects.events.clear();
            const int releases = effects.mediaReleases;
            const int results = effects.stopResults;
            effects.onStop = [&] {
                EXPECT_FALSE(session.Snapshot().requested);
                EXPECT_EQ(session.Snapshot().pendingIntent, RecordingStartIntent::Idle);
                EXPECT_EQ(session.Start(RecordingStartIntent::AudioOnly, 200, "reentry"), CommandOutcome::Rejected);
            };
            const auto expected = media == CommandOutcome::Accepted || inject == CommandOutcome::Accepted
                ? CommandOutcome::Accepted
                : media == CommandOutcome::AcknowledgementUnknown || inject == CommandOutcome::AcknowledgementUnknown
                    ? CommandOutcome::AcknowledgementUnknown : CommandOutcome::Rejected;
            EXPECT_EQ(session.Stop("stop", 250), expected);
            EXPECT_EQ(session.Snapshot().lastStop, expected);
            std::vector<std::string> order{"idle", "released", "stop"};
            if (media != CommandOutcome::Accepted) order.emplace_back("inject-stop");
            order.emplace_back("release-media");
            EXPECT_EQ(effects.events, order);
            EXPECT_EQ(effects.mediaReleases, releases + 1);
            EXPECT_EQ(effects.stopResults, results + 1);
            EXPECT_EQ(session.Stop("repeat", 251), CommandOutcome::Accepted);
            EXPECT_EQ(effects.mediaReleases, releases + 1);
            EXPECT_EQ(effects.stopResults, results + 1);
        }
    }
}

namespace {
// The engine-side consumers of recording transitions (desktop overlay, events) as a probe. Each call
// is one event, in the order the recording owner reports it.
struct ObserverProbe final : ce::engine::RecordingObserver {
    std::vector<std::string> events;
    void OnStartIntent(RecordingStartIntent intent) override {
        events.emplace_back(intent == RecordingStartIntent::Video       ? "intent-video"
                            : intent == RecordingStartIntent::AudioOnly ? "intent-audio"
                                                                        : "intent-idle");
    }
    void OnRequestedChanged(bool requested) override { events.emplace_back(requested ? "requested" : "released"); }
    void OnFinalizing() override { events.emplace_back("finalizing"); }
    void OnFailed(ce::controller::RecordingFailure failure) override {
        events.emplace_back(failure == ce::controller::RecordingFailure::Generic     ? "failure"
                            : failure == ce::controller::RecordingFailure::Integrity ? "integrity-failure"
                                                                                     : "media-lost");
    }
};

uint64_t FixedNowMs() noexcept {
    return 100;
}
int64_t FixedNowUs() noexcept {
    return 100000;
}

// Helper children that exist only on paper: inject is connected, media never becomes ready, every
// shared-memory transaction is unavailable. Nothing spawns and nothing waits.
struct PaperChildren final : ce::runtime::HostChildren {
    bool Ensure(ce::runtime::HostChild child, uint32_t) override { return child != ce::runtime::HostChild::Media; }
    bool Ready(ce::runtime::HostChild child) const override { return child == ce::runtime::HostChild::Inject; }
    bool Present(ce::runtime::HostChild child) const override { return Ready(child); }
    bool Running(ce::runtime::HostChild child) const override { return Ready(child); }
    bool Send(ce::runtime::HostChild, ProcessCommand, const char*, ProcessResponse*, uint32_t) override {
        return false;
    }
    void SendToAll(ProcessCommand) override {}
    void RetireMedia(uint64_t) override {}
    std::vector<ce::runtime::FinalizedMedia> CollectFinalizedMedia() override { return {}; }
    uint32_t FinalizingCount() const override { return 0; }
    CommandOutcome StopRecording(ce::runtime::HostChild, uint32_t) override { return CommandOutcome::Accepted; }
    void Service(ce::runtime::AuxiliaryServices, const std::function<void()>&) override {}
    void ReconfigureServices(ce::runtime::AuxiliaryServices) override {}
    bool StopSensorsForSetup() override { return true; }
    void ResumeSensorsAfterSetup() override {}
    bool Shutdown() override { return true; }
    ce::ipc::ControlResult PublishRecordingIntent(RecordingStartIntent) override { return {}; }
    OverlayNotificationType lastNotification = OverlayNotificationType::None;
    ce::ipc::ControlResult PublishRepairNotice(uint64_t) override { return {}; }
    ce::ipc::ControlResult PublishNotification(OverlayNotificationType type, uint64_t) override {
        lastNotification = type;
        return {};
    }
    ce::ipc::ControlResult ReadRecordingHealth(ce::ipc::RecordingHealthObservation& observation) override {
        observation = {};
        return {};
    }
    void ClearMediaFailure(uint32_t, bool) override {}
    ce::ipc::InjectControlChannel InjectChannel() const override { return ce::ipc::InjectControlChannel(); }
};

// The real recording owner over paper children: media readiness fails, so every start rolls back.
class RecordingObserverTest : public testing::Test {
protected:
    ObserverProbe probe;
    PaperChildren children;
    ce::engine::RecordingOwner owner{children, probe, ce::engine::Clock{&FixedNowMs, &FixedNowUs}};
    RecordingEffects& effects = owner.EffectsForTesting();
};
}  // namespace

TEST_F(RecordingObserverTest, StartIntentReachesTheObserverBeforeMediaReadinessAndFailureReleasesIt) {
    EXPECT_EQ(owner.Start(RecordingStartIntent::Video, "test start"), CommandOutcome::Rejected);
    // Intent and ownership are reported first, in the order the overlay needs them; the rollback follows
    // only because the media readiness step, which comes after them, failed (a plain failure).
    EXPECT_EQ(probe.events,
              (std::vector<std::string>{"intent-video", "requested", "intent-idle", "released", "failure"}));
    EXPECT_FALSE(owner.Snapshot().requested);
}

TEST_F(RecordingSessionTest, AStreamStartCapturesVideoAndFailsAsAStream) {
    EXPECT_EQ(Start(RecordingStartIntent::Streaming), CommandOutcome::Accepted);
    EXPECT_EQ(effects.events, (std::vector<std::string>{"identity", "intent", "requested", "sensor", "ready"}));
    EXPECT_TRUE(session.Snapshot().streaming);
    // Like a recording, a stream that is not live yet needs the inject endpoint.
    auto observation = Observation();
    observation.mediaAvailable = true;
    observation.injectAvailable = false;
    session.Observe(observation);
    EXPECT_EQ(effects.failures, 1);
    EXPECT_TRUE(effects.streamingFailure) << "the overlay says the stream failed, not a recording";
}

// Without the published intent the helpers would take the start for a recording and write a local file.
TEST_F(RecordingSessionTest, AStreamWhoseIntentCannotBePublishedNeverReachesTheHelpers) {
    effects.publication = false;
    EXPECT_EQ(Start(RecordingStartIntent::Streaming), CommandOutcome::Rejected);
    EXPECT_EQ(effects.starts, 0);
    EXPECT_TRUE(effects.streamingFailure);
    EXPECT_FALSE(session.Snapshot().requested);
}

TEST_F(RecordingObserverTest, AudioOnlyStartReportsItsOwnIntent) {
    EXPECT_EQ(owner.Start(RecordingStartIntent::AudioOnly, "test start"), CommandOutcome::Rejected);
    EXPECT_EQ(probe.events,
              (std::vector<std::string>{"intent-audio", "requested", "intent-idle", "released", "failure"}));
}

TEST_F(RecordingObserverTest, ShutdownAndStopOfAnIdleSessionReleaseOwnershipOnly) {
    owner.Shutdown("test shutdown");
    EXPECT_EQ(probe.events, (std::vector<std::string>{"intent-idle", "released"}));
    probe.events.clear();
    // Not active: no finalization is announced.
    EXPECT_TRUE(owner.Stop("test stop"));
    EXPECT_EQ(probe.events, (std::vector<std::string>{"intent-idle", "released"}));
}

TEST_F(RecordingObserverTest, FinalizingAndFailuresAreForwardedAtTheirEffectsSteps) {
    RecordingSnapshot snapshot;
    snapshot.requested = true;
    effects.Notice(RecordingNotice::Requested, snapshot, "test");
    effects.Notice(RecordingNotice::Finalizing, snapshot, "test", 120);
    effects.Notice(RecordingNotice::Failed, snapshot, "test");
    effects.Failed(ce::controller::RecordingFailure::Generic);
    effects.Failed(ce::controller::RecordingFailure::Integrity);
    effects.Failed(ce::controller::RecordingFailure::MediaLost);
    snapshot.requested = false;
    effects.Notice(RecordingNotice::Requested, snapshot, "test");
    EXPECT_EQ(probe.events, (std::vector<std::string>{"requested", "finalizing", "failure", "integrity-failure",
                                                      "media-lost", "released"}));
}

TEST_F(RecordingObserverTest, NoticesWithoutAPresentationEffectDoNotReachTheObserver) {
    RecordingSnapshot snapshot;
    for (auto notice :
         {RecordingNotice::Clear, RecordingNotice::Live, RecordingNotice::StopResult, RecordingNotice::EndedByMedia})
        effects.Notice(notice, snapshot, "test", 10, true);
    EXPECT_TRUE(probe.events.empty());
}

TEST_F(RecordingSessionTest, MediaFailureCodeReachesFailedNoticeAndResetsOnNextStart) {
    EXPECT_EQ(Start(), CommandOutcome::Accepted);
    auto observation = Observation();
    observation.failure = static_cast<uint32_t>(RecordingFailureCode::NoInjectTarget);
    session.Observe(observation);
    EXPECT_EQ(effects.failures, 1);
    EXPECT_EQ(effects.failureCode, static_cast<uint32_t>(RecordingFailureCode::NoInjectTarget));
    EXPECT_EQ(session.Snapshot().lastFailure, static_cast<uint32_t>(RecordingFailureCode::NoInjectTarget));

    EXPECT_EQ(Start(), CommandOutcome::Accepted);
    EXPECT_EQ(session.Snapshot().lastFailure, 0u);
}

TEST_F(RecordingObserverTest, NoInjectTargetFailurePublishesSpecificOverlayNotification) {
    RecordingSnapshot snapshot;
    snapshot.lastFailure = static_cast<uint32_t>(RecordingFailureCode::NoInjectTarget);
    effects.Notice(RecordingNotice::Failed, snapshot, "no inject target");
    EXPECT_EQ(children.lastNotification, OverlayNotificationType::NoInjectTarget);

    snapshot.streaming = true;
    effects.Notice(RecordingNotice::Failed, snapshot, "no inject target");
    EXPECT_EQ(children.lastNotification, OverlayNotificationType::NoInjectTarget);

    snapshot.lastFailure = static_cast<uint32_t>(RecordingFailureCode::RecordingStartFailed);
    effects.Notice(RecordingNotice::Failed, snapshot, "generic stream failure");
    EXPECT_EQ(children.lastNotification, OverlayNotificationType::StreamingFailed);

    snapshot.streaming = false;
    effects.Notice(RecordingNotice::Failed, snapshot, "generic recording failure");
    EXPECT_EQ(children.lastNotification, OverlayNotificationType::RecordingFailed);
}
