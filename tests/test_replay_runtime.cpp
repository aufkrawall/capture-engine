// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The Replay Buffer lifecycle (llm-wiki/library 03 "Replay Buffer", 04 "runtime/core"): the recording session's replay
// intent, the engine's replay commands and smart-mode handoff over fake helpers, and the ce_replay_save entry point of
// the C ABI. Nothing spawns, registers a hotkey or opens a window; every wait is on an event with a generous bound.
#include <gtest/gtest.h>

#include "common/ipc/shared_defs.h"
#include "engine_runtime_harness.h"
#include "include/cengine/cengine.h"
#include "runtime/api/capi_testing.h"
#include "runtime/api/capi_text.h"
#include "runtime/core/runtime_internal.h"
#include "runtime/recording/recording_session.h"

#include <algorithm>
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {
using namespace ce::controller;
using namespace ce::engine;
using namespace engine_runtime_test;
using ce::runtime::HostChild;

constexpr const char* kClipPath = "D:\\Captures\\replay_1.mp4";

// ---- The recording session's replay intent ----------------------------------------------------------------------

// A scripted RecordingEffects: no children and no shared memory. It records what the session asked it to do.
struct ReplayEffects final : RecordingEffects {
    RecordingStartIntent publishedIntent = RecordingStartIntent::Idle;
    bool ready = true;
    bool inject = true;
    CommandOutcome start = CommandOutcome::Accepted;
    int sensors = 0;
    int starts = 0;
    int audioStarts = 0;
    int stops = 0;
    int lives = 0;
    int finalizing = 0;
    int failures = 0;
    std::string failureReason;

    void PrepareIdentity() override {}
    bool PublishIntent(RecordingStartIntent intent, const char*) override {
        publishedIntent = intent;
        return true;
    }
    bool EnsureMedia() override { return ready; }
    void EnsureSensor() override { ++sensors; }
    bool InjectConnected() const override { return inject; }
    CommandOutcome StartInject() override {
        ++starts;
        return start;
    }
    CommandOutcome StartAudioMedia() override {
        ++audioStarts;
        return start;
    }
    CommandOutcome StopMedia(const char*, uint32_t) override {
        ++stops;
        return CommandOutcome::Accepted;
    }
    CommandOutcome StopInject(const char*, uint32_t) override { return CommandOutcome::Accepted; }
    void ReleaseMedia() override {}
    void Notice(RecordingNotice notice, const RecordingSnapshot&, const char* reason, uint64_t, bool) override {
        if (notice == RecordingNotice::Live)
            ++lives;
        if (notice == RecordingNotice::Finalizing)
            ++finalizing;
        if (notice == RecordingNotice::Failed) {
            ++failures;
            failureReason = reason ? reason : "";
        }
    }
    void ClearMediaFailure(uint32_t, bool) override {}
    void DisableAutomaticRecording() override {}
};

TEST(ReplaySessionTest, TheReplayIntentRunsTheVideoCapturePathAndNeverStreams) {
    ReplayEffects effects;
    RecordingSession session(effects);
    ASSERT_EQ(session.Start(RecordingStartIntent::ReplayBuffer, true, 1000, "replay start"),
              CommandOutcome::Accepted);
    const RecordingSnapshot snapshot = session.Snapshot();
    EXPECT_TRUE(snapshot.requested);
    EXPECT_EQ(snapshot.pendingIntent, RecordingStartIntent::ReplayBuffer);
    EXPECT_FALSE(snapshot.streaming) << "a replay buffer is never the live-stream target, even when streaming";
    EXPECT_EQ(effects.publishedIntent, RecordingStartIntent::ReplayBuffer);
    EXPECT_EQ(effects.sensors, 1) << "the media needs display-timing telemetry exactly as a video recording does";
    EXPECT_EQ(effects.starts, 1);
    EXPECT_EQ(effects.audioStarts, 0) << "the replay buffer never uses the audio-only media start";
    EXPECT_FALSE(snapshot.observedLive);
}

TEST(ReplaySessionTest, TheBufferGoesLiveAndStopsWithoutAStreamingFailure) {
    ReplayEffects effects;
    RecordingSession session(effects);
    ASSERT_EQ(session.Start(RecordingStartIntent::ReplayBuffer, false, 2000, "replay start"),
              CommandOutcome::Accepted);
    RecordingObservation observation;
    observation.request = session.Snapshot().request;
    observation.now = 2100;
    observation.live = true;
    observation.liveSince = 2050;
    session.Observe(observation);
    EXPECT_EQ(effects.lives, 1);
    EXPECT_TRUE(session.Snapshot().observedLive);

    EXPECT_EQ(session.Stop("replay stop", 4000), CommandOutcome::Accepted);
    EXPECT_EQ(effects.finalizing, 1);
    EXPECT_EQ(effects.stops, 1);
    EXPECT_FALSE(session.Snapshot().requested);
    EXPECT_EQ(effects.failures, 0) << "a stopped buffer is not a failed recording";
}

TEST(ReplaySessionTest, AReplayStartWithoutTheInjectEndpointIsRejected) {
    ReplayEffects effects;
    effects.inject = false;
    RecordingSession session(effects);
    EXPECT_EQ(session.Start(RecordingStartIntent::ReplayBuffer, false, 5000, "replay start"),
              CommandOutcome::Rejected);
    EXPECT_EQ(effects.failures, 1);
    EXPECT_EQ(effects.failureReason, "inject unavailable");
}

TEST(ReplaySessionTest, APendingReplayStartFailsWhenTheInjectEndpointLeaves) {
    ReplayEffects effects;
    RecordingSession session(effects);
    ASSERT_EQ(session.Start(RecordingStartIntent::ReplayBuffer, false, 6000, "replay start"),
              CommandOutcome::Accepted);
    RecordingObservation observation;
    observation.request = session.Snapshot().request;
    observation.now = 6100;
    observation.mediaAvailable = true;
    observation.injectAvailable = false;
    session.Observe(observation);
    EXPECT_EQ(effects.failures, 1) << "a replay buffer needs both endpoints before it is live";
    EXPECT_EQ(effects.failureReason, "required child exited before recording live");
}

// ---- The engine's replay commands -------------------------------------------------------------------------------

// What the fake children did and what the fake media published. The harness's own fake is final and records no
// notification, so the replay tests bring the little they need beyond it: the clip slot and the notification type.
struct ReplayScript {
    std::mutex mutex;
    std::vector<std::string> calls;
    std::map<HostChild, bool> present;
    std::atomic<bool> live{false};
    std::atomic<bool> injectStartFails{false};  // the inject endpoint refuses the recording start
    std::atomic<bool> saveOnStop{false};        // the media finishes a clip while its stop waits for it
    std::vector<uint64_t> retired;
    uint32_t finalizing = 0;
    uint32_t saveSeq = 0;
    int32_t saveStatus = CE_OK;
    uint32_t saveDegraded = 0;
    std::string savePath;

    void Record(std::string call) {
        std::lock_guard<std::mutex> lock(mutex);
        calls.push_back(std::move(call));
    }
    bool Called(const std::string& call) {
        std::lock_guard<std::mutex> lock(mutex);
        return std::find(calls.begin(), calls.end(), call) != calls.end();
    }
    // A finished clip: the media writes status, degraded flags and path, then publishes the sequence.
    void PublishSave(uint32_t publishedSeq, int32_t publishedStatus, const std::string& publishedPath) {
        std::lock_guard<std::mutex> lock(mutex);
        saveSeq = publishedSeq;
        saveStatus = publishedStatus;
        savePath = publishedPath;
    }
    // The clip the media was already writing when the stop arrived: it is published as the stop is answered.
    void PublishSaveOnStop() {
        std::lock_guard<std::mutex> lock(mutex);
        saveSeq += 2;
        savePath = kClipPath;
    }
};

class ReplayChildren final : public ce::runtime::HostChildren {
public:
    explicit ReplayChildren(std::shared_ptr<ReplayScript> script) : script_(std::move(script)) {}

    bool Ensure(HostChild child, uint32_t) override {
        Record("ensure-" + Name(child));
        std::lock_guard<std::mutex> lock(script_->mutex);
        script_->present[child] = true;
        return true;
    }
    bool Ready(HostChild child) const override { return Present(child); }
    bool Present(HostChild child) const override {
        std::lock_guard<std::mutex> lock(script_->mutex);
        const auto it = script_->present.find(child);
        return it != script_->present.end() && it->second;
    }
    bool Running(HostChild child) const override { return Present(child); }
    bool Send(HostChild child, ProcessCommand command, const char*, ProcessResponse* response, uint32_t) override {
        Record("send-" + Name(child) + "-" + std::to_string(static_cast<int>(command)));
        if (!Present(child))
            return false;
        const bool refuseStart =
            child == HostChild::Inject && command == ProcessCommand::StartRecording && script_->injectStartFails.load();
        if (response)
            *response = refuseStart ? ProcessResponse::Error : ProcessResponse::Ack;
        return true;
    }
    void SendToAll(ProcessCommand command) override {
        Record("send-all-" + std::to_string(static_cast<int>(command)));
    }
    void RetireMedia(uint64_t recordingRequest) override {
        Record("retire-media");
        std::lock_guard<std::mutex> lock(script_->mutex);
        script_->retired.push_back(recordingRequest);
        if (script_->present[HostChild::Media])
            ++script_->finalizing;
        script_->present[HostChild::Media] = false;
    }
    std::vector<ce::runtime::FinalizedMedia> CollectFinalizedMedia() override { return {}; }
    uint32_t FinalizingCount() const override {
        std::lock_guard<std::mutex> lock(script_->mutex);
        return script_->finalizing;
    }
    ce::ipc::CommandOutcome StopRecording(HostChild child, uint32_t) override {
        Record("stop-" + Name(child));
        if (child == HostChild::Media && script_->saveOnStop.exchange(false))
            script_->PublishSaveOnStop();
        return ce::ipc::CommandOutcome::Accepted;
    }
    void Service(ce::runtime::AuxiliaryServices, const std::function<void()>& beforeRecovery) override {
        if (beforeRecovery)
            beforeRecovery();
    }
    void ReconfigureServices(ce::runtime::AuxiliaryServices) override { Record("reconfigure"); }
    bool StopSensorsForSetup() override { return true; }
    void ResumeSensorsAfterSetup() override {}
    bool Shutdown() override {
        Record("shutdown");
        return true;
    }
    ce::ipc::ControlResult PublishRecordingIntent(RecordingStartIntent) override { return {}; }
    ce::ipc::ControlResult PublishNotification(OverlayNotificationType type, uint64_t) override {
        Record("notify-" + std::to_string(static_cast<int>(type)));
        return {};
    }
    ce::ipc::ControlResult ReadRecordingHealth(ce::ipc::RecordingHealthObservation& observation) override {
        observation = {};
        observation.live = script_->live.load();  // no live stamp: never stale against the start
        std::lock_guard<std::mutex> lock(script_->mutex);
        observation.replaySaveSeq = script_->saveSeq;
        observation.replaySaveStatus = script_->saveStatus;
        observation.replaySaveDegradedFlags = script_->saveDegraded;
        observation.replaySavedPath = script_->savePath;
        return {};
    }
    void ClearMediaFailure(uint32_t, bool) override {}
    ce::ipc::InjectControlChannel InjectChannel() const override { return ce::ipc::InjectControlChannel(); }

private:
    void Record(std::string call) { script_->Record(std::move(call)); }
    static std::string Name(HostChild child) {
        switch (child) {
            case HostChild::Inject:
                return "inject";
            case HostChild::Media:
                return "media";
            case HostChild::Logger:
                return "logger";
            case HostChild::Sensors:
                return "sensors";
        }
        return "?";
    }
    std::shared_ptr<ReplayScript> script_;
};

// An engine over the fake settings and the children above, assembled through the runtime's own test seam.
struct ReplayEngine {
    std::shared_ptr<SettingsScript> settings = std::make_shared<SettingsScript>();
    std::shared_ptr<ReplayScript> children = std::make_shared<ReplayScript>();

    // The runtime over these fakes, once it reached READY (nullptr when it did not start).
    std::unique_ptr<Runtime> Start() {
        RuntimeParts parts;
        parts.options.features = CE_FEATURE_WATCH_SETTINGS;
        auto script = children;
        parts.makeChildren = [script](void (*)(), bool (*)()) {
            return std::unique_ptr<ce::runtime::HostChildren>(std::make_unique<ReplayChildren>(script));
        };
        parts.settings = std::make_unique<FakeSettings>(settings);
        ce_status_t status = CE_E_INTERNAL;
        std::unique_ptr<Runtime> runtime = RuntimeFactory::Assemble(std::move(parts), &status);
        EXPECT_EQ(status, CE_OK);
        if (runtime)
            EXPECT_TRUE(WaitFor(*runtime, [](const ce_event_t& e) { return IsRuntimeState(e, CE_RUNTIME_READY); }));
        return runtime;
    }
};

std::string SaveSendCall() {
    return "send-media-" + std::to_string(static_cast<int>(ProcessCommand::SaveReplay));
}

std::string InactiveNoticeCall() {
    return "notify-" + std::to_string(static_cast<int>(OverlayNotificationType::ReplayBufferInactive));
}

std::string FinalizingNoticeCall() {
    return "notify-" + std::to_string(static_cast<int>(OverlayNotificationType::RecordingFinalizing));
}

// A RECORDING_STATE matcher: the state and the mode it names.
std::function<bool(const ce_event_t&)> RecordingState(int32_t state, int32_t mode) {
    return [state, mode](const ce_event_t& e) {
        return e.type == CE_EVENT_RECORDING_STATE && e.data.recording.state == state &&
               e.data.recording.mode == mode;
    };
}

std::function<bool(const ce_event_t&)> Completion(uint64_t request) {
    return [request](const ce_event_t& e) { return e.type == CE_EVENT_COMMAND_COMPLETED && e.request == request; };
}

// Starts the replay buffer and waits until the engine publishes it live.
bool StartAndWaitReplayLive(ReplayEngine& engine, Runtime& runtime) {
    engine.children->live = true;
    if (runtime.Submit(Make(CommandKind::StartRecording, CE_MODE_REPLAY_BUFFER)).status != CE_OK)
        return false;
    return WaitFor(runtime, RecordingState(CE_RECORDING_LIVE, CE_MODE_REPLAY_BUFFER)).has_value();
}

TEST(ReplayEngineTest, TheBufferStartsAndStopsWithItsOwnMode) {
    ReplayEngine engine;
    auto runtime = engine.Start();
    ASSERT_NE(runtime, nullptr);
    engine.children->live = true;
    const Admission start = runtime->Submit(Make(CommandKind::StartRecording, CE_MODE_REPLAY_BUFFER));
    ASSERT_EQ(start.status, CE_OK);
    ASSERT_TRUE(WaitFor(*runtime, RecordingState(CE_RECORDING_STARTING, CE_MODE_REPLAY_BUFFER)));
    ASSERT_TRUE(WaitFor(*runtime, RecordingState(CE_RECORDING_LIVE, CE_MODE_REPLAY_BUFFER)));
    EXPECT_EQ(runtime->Status().recordingMode, CE_MODE_REPLAY_BUFFER);
    EXPECT_TRUE(engine.children->Called("ensure-sensors"));
    EXPECT_FALSE(engine.children->Called(SaveSendCall())) << "starting a buffer saves nothing";

    const Admission stop = runtime->Submit(Make(CommandKind::StopRecording));
    ASSERT_EQ(stop.status, CE_OK);
    ASSERT_TRUE(WaitFor(*runtime, RecordingState(CE_RECORDING_IDLE, CE_MODE_REPLAY_BUFFER)));
    EXPECT_EQ(runtime->Status().recordingState, CE_RECORDING_IDLE);
    // A stopped buffer has no clip: the 60 s "Finalizing recording..." banner must not cover the game.
    EXPECT_FALSE(engine.children->Called(FinalizingNoticeCall()));
    EXPECT_TRUE(engine.children->Called("stop-media"));
}

TEST(ReplayEngineTest, SaveReplayWithoutABufferIsRefusedAndAnnounced) {
    ReplayEngine engine;
    auto runtime = engine.Start();
    ASSERT_NE(runtime, nullptr);
    const Admission save = runtime->Submit(Make(CommandKind::SaveReplay));
    ASSERT_EQ(save.status, CE_OK) << "the engine, not the admission, decides whether a buffer runs";
    const auto completion = WaitFor(*runtime, Completion(save.request));
    ASSERT_TRUE(completion.has_value());
    if (!completion)
        return;
    EXPECT_EQ(completion->status, CE_E_INVALID_STATE);
    EXPECT_TRUE(engine.children->Called(InactiveNoticeCall())) << "the overlay says the buffer is not active";
    EXPECT_FALSE(engine.children->Called(SaveSendCall())) << "nothing is asked of the media";
}

TEST(ReplayEngineTest, SaveReplayAsksTheMediaForTheBufferedTail) {
    ReplayEngine engine;
    auto runtime = engine.Start();
    ASSERT_NE(runtime, nullptr);
    ASSERT_TRUE(StartAndWaitReplayLive(engine, *runtime));
    const Admission save = runtime->Submit(Make(CommandKind::SaveReplay));
    ASSERT_EQ(save.status, CE_OK);
    const auto completion = WaitFor(*runtime, Completion(save.request));
    ASSERT_TRUE(completion.has_value());
    if (!completion)
        return;
    EXPECT_EQ(completion->status, CE_OK);
    EXPECT_TRUE(engine.children->Called(SaveSendCall())) << "the media owns the clip and is asked for it";
    EXPECT_FALSE(engine.children->Called(InactiveNoticeCall())) << "an active buffer is not inactive";
}

TEST(ReplayEngineTest, AFinishedClipIsAnnouncedOncePerPublication) {
    ReplayEngine engine;
    auto runtime = engine.Start();
    ASSERT_NE(runtime, nullptr);
    ASSERT_TRUE(StartAndWaitReplayLive(engine, *runtime));

    std::string savedPath;
    ce_status_t savedStatus = CE_E_INTERNAL;
    uint64_t savedRecording = 0;
    engine.children->PublishSave(2u, CE_OK, kClipPath);
    ASSERT_TRUE(WaitFor(*runtime, [&](const ce_event_t& e) {
        if (e.type != CE_EVENT_REPLAY_SAVED)
            return false;
        savedPath = e.data.finalized.output_path ? e.data.finalized.output_path : "";
        savedStatus = e.status;
        savedRecording = e.data.finalized.recording_id;
        return true;
    }));
    EXPECT_EQ(savedStatus, CE_OK);
    EXPECT_EQ(savedPath, kClipPath);
    EXPECT_NE(savedRecording, 0u) << "the clip belongs to the recording that buffered it";

    // A new publication sequence is a second clip; it carries the failure status and the reason.
    std::string failureMessage;
    engine.children->PublishSave(4u, CE_E_IO, "");
    ASSERT_TRUE(WaitFor(*runtime, [&](const ce_event_t& e) {
        if (e.type != CE_EVENT_REPLAY_SAVED)
            return false;
        savedStatus = e.status;
        savedPath = e.data.finalized.output_path ? e.data.finalized.output_path : "";
        failureMessage = e.message ? e.message : "";
        return true;
    }));
    EXPECT_EQ(savedStatus, CE_E_IO);
    EXPECT_TRUE(savedPath.empty());
    EXPECT_EQ(failureMessage, "replay save failed");
}

TEST(ReplayEngineTest, AutoStartBringsTheBufferUpAtReady) {
    ReplayEngine engine;
    engine.settings->config.replayBuffer.autoStart = true;
    engine.children->live = true;
    auto runtime = engine.Start();
    ASSERT_NE(runtime, nullptr);
    ASSERT_TRUE(WaitFor(*runtime, RecordingState(CE_RECORDING_LIVE, CE_MODE_REPLAY_BUFFER)));
    EXPECT_TRUE(engine.children->Called("ensure-media"));
    EXPECT_EQ(runtime->Status().recordingMode, CE_MODE_REPLAY_BUFFER);
}

TEST(ReplayEngineTest, TogglingReplayOverARegularRecordingIsRefused) {
    ReplayEngine engine;
    engine.children->live = true;
    auto runtime = engine.Start();
    ASSERT_NE(runtime, nullptr);
    const Admission video = runtime->Submit(Make(CommandKind::StartRecording, CE_MODE_VIDEO));
    ASSERT_EQ(video.status, CE_OK);
    ASSERT_TRUE(WaitFor(*runtime, RecordingState(CE_RECORDING_LIVE, CE_MODE_VIDEO)));

    const Admission toggle = runtime->Submit(Make(CommandKind::ToggleRecording, CE_MODE_REPLAY_BUFFER));
    ASSERT_EQ(toggle.status, CE_OK);
    const auto completion = WaitFor(*runtime, Completion(toggle.request));
    ASSERT_TRUE(completion.has_value());
    if (!completion)
        return;
    EXPECT_EQ(completion->status, CE_E_BUSY) << "an accidental replay hotkey must not interrupt a recording";
    EXPECT_EQ(runtime->Status().recordingState, CE_RECORDING_LIVE) << "the regular recording keeps running";
    EXPECT_EQ(runtime->Status().recordingMode, CE_MODE_VIDEO);
}

TEST(ReplayEngineTest, TogglingTheBufferOffStopsItWithoutResumingIt) {
    ReplayEngine engine;
    engine.settings->config.replayBuffer.resumeAfterRecording = true;
    auto runtime = engine.Start();
    ASSERT_NE(runtime, nullptr);
    ASSERT_TRUE(StartAndWaitReplayLive(engine, *runtime));
    std::vector<SeenEvent> seen;
    const Admission toggle = runtime->Submit(Make(CommandKind::ToggleRecording, CE_MODE_REPLAY_BUFFER));
    ASSERT_EQ(toggle.status, CE_OK);
    ASSERT_TRUE(WaitFor(*runtime, RecordingState(CE_RECORDING_IDLE, CE_MODE_REPLAY_BUFFER), &seen));
    ASSERT_TRUE(engine.children->Called("stop-media"));

    // Nothing restarts on its own: the next command completes without a recording having started.
    const Admission overlay = runtime->Submit(Make(CommandKind::ToggleOverlay));
    ASSERT_EQ(overlay.status, CE_OK);
    ASSERT_TRUE(WaitFor(*runtime, Completion(overlay.request), &seen));
    for (const SeenEvent& event : seen)
        EXPECT_FALSE(event.type == CE_EVENT_RECORDING_STATE && event.state == CE_RECORDING_STARTING)
            << "a stop that was not a smart-mode handoff must not resume the buffer";
}

TEST(ReplayEngineTest, ReplayHandsOffToARecordingAndResumesAfterwards) {
    ReplayEngine engine;
    engine.settings->config.replayBuffer.resumeAfterRecording = true;
    auto runtime = engine.Start();
    ASSERT_NE(runtime, nullptr);
    ASSERT_TRUE(StartAndWaitReplayLive(engine, *runtime));

    // Replay -> video: the buffer stops and the video recording starts at once.
    const Admission handoff = runtime->Submit(Make(CommandKind::ToggleRecording, CE_MODE_VIDEO));
    ASSERT_EQ(handoff.status, CE_OK);
    ASSERT_TRUE(WaitFor(*runtime, RecordingState(CE_RECORDING_LIVE, CE_MODE_VIDEO)));
    EXPECT_EQ(runtime->Status().recordingMode, CE_MODE_VIDEO);

    // Stopping the video recording arms the smart-mode restart of the buffer.
    const Admission stop = runtime->Submit(Make(CommandKind::StopRecording));
    ASSERT_EQ(stop.status, CE_OK);
    ASSERT_TRUE(WaitFor(*runtime, RecordingState(CE_RECORDING_LIVE, CE_MODE_REPLAY_BUFFER)));
    EXPECT_EQ(runtime->Status().recordingMode, CE_MODE_REPLAY_BUFFER);
}

TEST(ReplayEngineTest, ARecordingThatReplacedNoBufferDoesNotResumeOne) {
    ReplayEngine engine;
    engine.settings->config.replayBuffer.resumeAfterRecording = true;
    engine.children->live = true;
    auto runtime = engine.Start();
    ASSERT_NE(runtime, nullptr);
    ASSERT_EQ(runtime->Submit(Make(CommandKind::StartRecording, CE_MODE_VIDEO)).status, CE_OK);
    ASSERT_TRUE(WaitFor(*runtime, RecordingState(CE_RECORDING_LIVE, CE_MODE_VIDEO)));
    std::vector<SeenEvent> seen;
    ASSERT_EQ(runtime->Submit(Make(CommandKind::StopRecording)).status, CE_OK);
    ASSERT_TRUE(WaitFor(*runtime, RecordingState(CE_RECORDING_IDLE, CE_MODE_VIDEO), &seen));
    const Admission overlay = runtime->Submit(Make(CommandKind::ToggleOverlay));
    ASSERT_EQ(overlay.status, CE_OK);
    ASSERT_TRUE(WaitFor(*runtime, Completion(overlay.request), &seen));
    for (const SeenEvent& event : seen)
        EXPECT_FALSE(event.type == CE_EVENT_RECORDING_STATE && event.state == CE_RECORDING_STARTING)
            << "only a recording that replaced a buffer resumes one";
}

TEST(ReplayEngineTest, TheSameClipPublicationIsAnnouncedOnlyOnce) {
    ReplayEngine engine;
    auto runtime = engine.Start();
    ASSERT_NE(runtime, nullptr);
    ASSERT_TRUE(StartAndWaitReplayLive(engine, *runtime));

    int saves = 0;
    engine.children->PublishSave(2u, CE_OK, kClipPath);
    ASSERT_TRUE(WaitFor(*runtime, [&](const ce_event_t& e) {
        if (e.type != CE_EVENT_REPLAY_SAVED)
            return false;
        ++saves;
        return true;
    }));
    EXPECT_EQ(saves, 1);

    // The media keeps the sequence published; later ticks must not announce the same clip again.
    std::vector<SeenEvent> seen;
    const Admission overlay = runtime->Submit(Make(CommandKind::ToggleOverlay));
    ASSERT_EQ(overlay.status, CE_OK);
    ASSERT_TRUE(WaitFor(*runtime, Completion(overlay.request), &seen));
    for (const SeenEvent& event : seen)
        EXPECT_FALSE(event.type == CE_EVENT_REPLAY_SAVED) << "one publication sequence is one clip";
}

TEST(ReplayEngineTest, StoppingTheSessionStopsTheClipPolling) {
    ReplayEngine engine;
    auto runtime = engine.Start();
    ASSERT_NE(runtime, nullptr);
    ASSERT_TRUE(StartAndWaitReplayLive(engine, *runtime));
    ASSERT_EQ(runtime->Submit(Make(CommandKind::StopRecording)).status, CE_OK);
    ASSERT_TRUE(WaitFor(*runtime, RecordingState(CE_RECORDING_IDLE, CE_MODE_REPLAY_BUFFER)));

    // A publication that arrives after the session ended is not read: an idle engine opens no shared memory for it.
    std::vector<SeenEvent> seen;
    engine.children->PublishSave(2u, CE_OK, kClipPath);
    const Admission overlay = runtime->Submit(Make(CommandKind::ToggleOverlay));
    ASSERT_EQ(overlay.status, CE_OK);
    ASSERT_TRUE(WaitFor(*runtime, Completion(overlay.request), &seen));
    for (const SeenEvent& event : seen)
        EXPECT_FALSE(event.type == CE_EVENT_REPLAY_SAVED) << "a finished session publishes no clip";
}

TEST(ReplayEngineTest, StartRecordingHandsOffFromTheBuffer) {
    ReplayEngine engine;
    engine.settings->config.replayBuffer.resumeAfterRecording = true;
    auto runtime = engine.Start();
    ASSERT_NE(runtime, nullptr);
    ASSERT_TRUE(StartAndWaitReplayLive(engine, *runtime));

    // ce_recording_start(CE_MODE_VIDEO) replaces the buffer exactly as the toggle does.
    const Admission video = runtime->Submit(Make(CommandKind::StartRecording, CE_MODE_VIDEO));
    ASSERT_EQ(video.status, CE_OK);
    ASSERT_TRUE(WaitFor(*runtime, RecordingState(CE_RECORDING_LIVE, CE_MODE_VIDEO)));
    EXPECT_EQ(runtime->Status().recordingMode, CE_MODE_VIDEO);
    ASSERT_TRUE(engine.children->Called("stop-media")) << "the buffer stopped before the recording started";

    const Admission stop = runtime->Submit(Make(CommandKind::StopRecording));
    ASSERT_EQ(stop.status, CE_OK);
    ASSERT_TRUE(WaitFor(*runtime, RecordingState(CE_RECORDING_LIVE, CE_MODE_REPLAY_BUFFER)));
}

TEST(ReplayEngineTest, AFailedHandoffDoesNotArmTheResume) {
    ReplayEngine engine;
    engine.settings->config.replayBuffer.resumeAfterRecording = true;
    auto runtime = engine.Start();
    ASSERT_NE(runtime, nullptr);
    ASSERT_TRUE(StartAndWaitReplayLive(engine, *runtime));

    // The handoff starts the video recording on the inject endpoint: make that start fail.
    engine.children->injectStartFails = true;
    const Admission handoff = runtime->Submit(Make(CommandKind::StartRecording, CE_MODE_VIDEO));
    ASSERT_EQ(handoff.status, CE_OK);
    const auto completion = WaitFor(*runtime, Completion(handoff.request));
    ASSERT_TRUE(completion.has_value());
    if (!completion)
        return;
    EXPECT_EQ(completion->status, CE_E_PROCESS) << "the handoff start failed";
    engine.children->injectStartFails = false;

    // A later, unrelated recording ends: the buffer the failed handoff replaced must not come back.
    ASSERT_EQ(runtime->Submit(Make(CommandKind::StartRecording, CE_MODE_VIDEO)).status, CE_OK);
    ASSERT_TRUE(WaitFor(*runtime, RecordingState(CE_RECORDING_LIVE, CE_MODE_VIDEO)));
    ASSERT_EQ(runtime->Submit(Make(CommandKind::StopRecording)).status, CE_OK);
    ASSERT_TRUE(WaitFor(*runtime, RecordingState(CE_RECORDING_IDLE, CE_MODE_VIDEO)));

    bool replayRestart = false;
    const Admission overlay = runtime->Submit(Make(CommandKind::ToggleOverlay));
    ASSERT_EQ(overlay.status, CE_OK);
    ASSERT_TRUE(WaitFor(*runtime, [&](const ce_event_t& e) {
        if (e.type == CE_EVENT_RECORDING_STATE && e.data.recording.state == CE_RECORDING_STARTING &&
            e.data.recording.mode == CE_MODE_REPLAY_BUFFER)
            replayRestart = true;
        return e.type == CE_EVENT_COMMAND_COMPLETED && e.request == overlay.request;
    }));
    EXPECT_FALSE(replayRestart) << "a handoff that did not start its recording must not arm the resume";
}

TEST(ReplayEngineTest, AClipFinishedDuringTheStopIsStillAnnounced) {
    ReplayEngine engine;
    auto runtime = engine.Start();
    ASSERT_NE(runtime, nullptr);
    ASSERT_TRUE(StartAndWaitReplayLive(engine, *runtime));
    const uint64_t session = runtime->Status().recordingId;
    ASSERT_NE(session, 0u);
    // The media is writing a clip when the stop arrives and publishes it as the stop is answered.
    engine.children->saveOnStop = true;

    std::string savedPath;
    uint64_t savedRecording = 0;
    ASSERT_EQ(runtime->Submit(Make(CommandKind::StopRecording)).status, CE_OK);
    ASSERT_TRUE(WaitFor(*runtime, [&](const ce_event_t& e) {
        if (e.type != CE_EVENT_REPLAY_SAVED)
            return false;
        savedPath = e.data.finalized.output_path ? e.data.finalized.output_path : "";
        savedRecording = e.data.finalized.recording_id;
        return true;
    }));
    EXPECT_EQ(savedPath, kClipPath) << "the clip the stop waited for is not dropped";
    EXPECT_EQ(savedRecording, session) << "it belongs to the session that buffered it";
}

TEST(ReplayEngineTest, ANewSessionAdoptsAClipItDidNotBuffer) {
    ReplayEngine engine;
    // The slot still holds a clip an earlier session or runtime published.
    engine.children->PublishSave(2u, CE_OK, kClipPath);
    auto runtime = engine.Start();
    ASSERT_NE(runtime, nullptr);
    ASSERT_TRUE(StartAndWaitReplayLive(engine, *runtime));
    std::vector<SeenEvent> seen;
    const Admission overlay = runtime->Submit(Make(CommandKind::ToggleOverlay));
    ASSERT_EQ(overlay.status, CE_OK);
    ASSERT_TRUE(WaitFor(*runtime, Completion(overlay.request), &seen));
    for (const SeenEvent& event : seen)
        EXPECT_FALSE(event.type == CE_EVENT_REPLAY_SAVED) << "a clip the slot already held is not this session's";
}

TEST(ReplayEngineTest, AFailedReplacementRecordingDoesNotResumeTheBuffer) {
    ReplayEngine engine;
    engine.settings->config.replayBuffer.resumeAfterRecording = true;
    auto runtime = engine.Start();
    ASSERT_NE(runtime, nullptr);
    ASSERT_TRUE(StartAndWaitReplayLive(engine, *runtime));

    // The handoff replaces the buffer with a video recording, and that media helper dies while it records.
    ASSERT_EQ(runtime->Submit(Make(CommandKind::StartRecording, CE_MODE_VIDEO)).status, CE_OK);
    ASSERT_TRUE(WaitFor(*runtime, RecordingState(CE_RECORDING_LIVE, CE_MODE_VIDEO)));
    {
        std::lock_guard<std::mutex> lock(engine.children->mutex);
        engine.children->present[HostChild::Media] = false;
    }
    ASSERT_TRUE(WaitFor(*runtime, RecordingState(CE_RECORDING_IDLE, CE_MODE_VIDEO)))
        << "the lost media helper ended the recording on a failure";

    // A later, unrelated recording ends: the failed replacement must not have left the resume armed.
    ASSERT_EQ(runtime->Submit(Make(CommandKind::StartRecording, CE_MODE_VIDEO)).status, CE_OK);
    ASSERT_TRUE(WaitFor(*runtime, RecordingState(CE_RECORDING_LIVE, CE_MODE_VIDEO)));
    ASSERT_EQ(runtime->Submit(Make(CommandKind::StopRecording)).status, CE_OK);
    ASSERT_TRUE(WaitFor(*runtime, RecordingState(CE_RECORDING_IDLE, CE_MODE_VIDEO)));

    bool replayRestart = false;
    const Admission overlay = runtime->Submit(Make(CommandKind::ToggleOverlay));
    ASSERT_EQ(overlay.status, CE_OK);
    ASSERT_TRUE(WaitFor(*runtime, [&](const ce_event_t& e) {
        if (e.type == CE_EVENT_RECORDING_STATE && e.data.recording.state == CE_RECORDING_STARTING &&
            e.data.recording.mode == CE_MODE_REPLAY_BUFFER)
            replayRestart = true;
        return e.type == CE_EVENT_COMMAND_COMPLETED && e.request == overlay.request;
    }));
    EXPECT_FALSE(replayRestart) << "a failed replacement recording must not bring the buffer back";
}

// ---- ce_replay_save ---------------------------------------------------------------------------------------------

// Reads events of a C ABI runtime until `match` accepts one, bounded by the harness's wait budget.
std::optional<int32_t> WaitForCapiEvent(ce_runtime_t* rt, const std::function<bool(const ce_event_t&)>& match,
                                        ce_status_t* status = nullptr) {
    for (int reads = 0; reads < 4096; ++reads) {
        const ce_event_t* event = nullptr;
        if (ce_runtime_next_event(rt, kWaitMs, &event) != CE_OK || !event)
            return std::nullopt;
        const bool matched = match(*event);
        const int32_t type = event->type;
        if (matched && status)
            *status = event->status;
        EXPECT_EQ(ce_runtime_release_event(rt, event), CE_OK);
        if (matched)
            return type;
    }
    return std::nullopt;
}

// A C ABI runtime over the fakes above: ce_replay_save then reaches the engine's own policy.
class CapiReplayRuntime {
public:
    explicit CapiReplayRuntime(ReplayEngine& engine) {
        ce::capi::testing::SetRuntimeFactory([&engine](const RuntimeOptions&, ce_status_t* status) {
            RuntimeParts parts;
            parts.options.features = CE_FEATURE_WATCH_SETTINGS;
            auto script = engine.children;
            parts.makeChildren = [script](void (*)(), bool (*)()) {
                return std::unique_ptr<ce::runtime::HostChildren>(std::make_unique<ReplayChildren>(script));
            };
            parts.settings = std::make_unique<FakeSettings>(engine.settings);
            return RuntimeFactory::Assemble(std::move(parts), status);
        });
        ce_runtime_desc_t desc{};
        EXPECT_EQ(ce_runtime_desc_init(&desc, sizeof(desc), CE_API_VERSION), CE_OK);
        desc.client_name = "replay-test";
        desc.features = 0;
        EXPECT_EQ(ce_runtime_create(&desc, &rt_), CE_OK);
        if (rt_)
            EXPECT_TRUE(WaitForCapiEvent(rt_, [](const ce_event_t& e) { return IsRuntimeState(e, CE_RUNTIME_READY); }));
    }
    ~CapiReplayRuntime() {
        if (rt_) {
            ce_runtime_request_shutdown(rt_);
            ce_runtime_shutdown(rt_, kWaitMs);
            ce_runtime_destroy(rt_);
        }
        ce::capi::testing::SetRuntimeFactory({});
    }
    CapiReplayRuntime(const CapiReplayRuntime&) = delete;
    CapiReplayRuntime& operator=(const CapiReplayRuntime&) = delete;

    ce_runtime_t* get() const { return rt_; }

private:
    ce_runtime_t* rt_ = nullptr;
};

TEST(ReplayCapiTest, CeReplaySaveRefusesBadArguments) {
    ce_request_t request = 9;
    EXPECT_EQ(ce_replay_save(nullptr, "reason", &request), CE_E_INVALID_ARGUMENT);
    EXPECT_EQ(request, 0u) << "a refused call clears the request id";
    EXPECT_EQ(ce_replay_save(reinterpret_cast<ce_runtime_t*>(0x1), "reason", &request), CE_E_INVALID_ARGUMENT);
    EXPECT_EQ(ce_replay_save(nullptr, nullptr, nullptr), CE_E_INVALID_ARGUMENT);
}

TEST(ReplayCapiTest, CeReplaySaveReportsTheEngineVerdictThroughItsCompletion) {
    ReplayEngine engine;
    CapiReplayRuntime api(engine);
    ASSERT_NE(api.get(), nullptr);

    const std::string tooLong(ce::capi::kMaxReasonBytes + 1, 'r');
    ce_request_t request = 0;
    EXPECT_EQ(ce_replay_save(api.get(), "\xC3\x28", &request), CE_E_INVALID_ARGUMENT) << "invalid UTF-8 is refused";
    EXPECT_EQ(ce_replay_save(api.get(), tooLong.c_str(), &request), CE_E_INVALID_ARGUMENT) << "over-long is refused";

    // No buffer is running: the save is admitted and the completion says why it did nothing.
    ASSERT_EQ(ce_replay_save(api.get(), "capi save", &request), CE_OK);
    ASSERT_NE(request, 0u);
    ce_status_t status = CE_OK;
    ASSERT_TRUE(WaitForCapiEvent(api.get(), Completion(request), &status));
    EXPECT_EQ(status, CE_E_INVALID_STATE);
    EXPECT_TRUE(engine.children->Called(InactiveNoticeCall()));

    // A running buffer takes the save, and its mode passes the runtime's own recording validation.
    engine.children->live = true;
    ce_request_t started = 0;
    ASSERT_EQ(ce_recording_start(api.get(), CE_MODE_REPLAY_BUFFER, "capi replay", &started), CE_OK);
    ASSERT_TRUE(WaitForCapiEvent(api.get(), RecordingState(CE_RECORDING_LIVE, CE_MODE_REPLAY_BUFFER)));
    ASSERT_EQ(ce_replay_save(api.get(), "capi save", &request), CE_OK);
    ASSERT_TRUE(WaitForCapiEvent(api.get(), Completion(request), &status));
    EXPECT_EQ(status, CE_OK);
    EXPECT_TRUE(engine.children->Called(SaveSendCall()));
}

}  // namespace
