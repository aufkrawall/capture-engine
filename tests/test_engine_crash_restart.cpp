// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The engine starts a recording again after its media process crashed while live: the same mode, a bounded number of
// times, never a stream, and with the repair of the interrupted file kept out of the new recording's way.
#include <gtest/gtest.h>

#include "common/config/live_stream_config.h"
#include "replay_engine_harness.h"
#include "runtime/recording/crash_restart_policy.h"

#include <atomic>
#include <string>

namespace {
using namespace replay_engine_test;
using ce::controller::CrashRestartPolicy;

void CrashMedia(ReplayEngine& engine) {
    std::lock_guard<std::mutex> lock(engine.children->mutex);
    engine.children->present[HostChild::Media] = false;
}

std::optional<SeenEvent> WaitForIdle(Runtime& runtime, int32_t mode) {
    return WaitFor(runtime, RecordingState(CE_RECORDING_IDLE, mode));
}

bool StartAndWaitLive(ReplayEngine& engine, Runtime& runtime, int32_t mode) {
    engine.children->live = true;
    return runtime.Submit(Make(CommandKind::StartRecording, mode)).status == CE_OK &&
           WaitFor(runtime, RecordingState(CE_RECORDING_LIVE, mode)).has_value();
}

// Runs engine ticks until two more commands are done: a planned restart runs in the tick after the failure.
std::vector<SeenEvent> TwoMoreTicks(Runtime& runtime) {
    std::vector<SeenEvent> seen;
    for (int tick = 0; tick < 2; ++tick) {
        const Admission command = runtime.Submit(Make(CommandKind::ToggleOverlay));
        EXPECT_EQ(command.status, CE_OK);
        EXPECT_TRUE(WaitFor(runtime, Completion(command.request), &seen));
    }
    return seen;
}

void ExpectNoRestart(Runtime& runtime) {
    for (const SeenEvent& event : TwoMoreTicks(runtime))
        EXPECT_NE(event.type, CE_EVENT_RECORDING_STATE) << "state " << event.state;
    EXPECT_EQ(runtime.Status().recordingState, CE_RECORDING_IDLE);
}

TEST(CrashRestartPolicyTest, AFewRestartsInARowAreAllowedThenNoMore) {
    CrashRestartPolicy policy;
    for (uint32_t i = 0; i < CrashRestartPolicy::kMaxInARow; ++i)
        EXPECT_TRUE(policy.Admit(1000 + i));
    EXPECT_FALSE(policy.Admit(2000));
    EXPECT_FALSE(policy.Admit(3000)) << "a refused restart must not open a new row";
}

TEST(CrashRestartPolicyTest, ARecordingThatRanLongEnoughStartsANewRow) {
    CrashRestartPolicy policy;
    uint64_t now = 1000;
    for (uint32_t i = 0; i < CrashRestartPolicy::kMaxInARow; ++i)
        ASSERT_TRUE(policy.Admit(now));
    EXPECT_FALSE(policy.Admit(now + CrashRestartPolicy::kSettledMs - 1));
    now += CrashRestartPolicy::kSettledMs;
    EXPECT_TRUE(policy.Admit(now));
    EXPECT_EQ(policy.InARow(), 1u);
}

TEST(EngineCrashRestartTest, EveryLocalModeIsStartedAgainInTheSameMode) {
    for (const int32_t mode : {CE_MODE_VIDEO, CE_MODE_AUDIO_ONLY, CE_MODE_REPLAY_BUFFER}) {
        SCOPED_TRACE(mode);
        ReplayEngine engine;
        auto runtime = engine.Start();
        ASSERT_NE(runtime, nullptr);
        ASSERT_TRUE(StartAndWaitLive(engine, *runtime, mode));
        CrashMedia(engine);
        const auto crashed = WaitForIdle(*runtime, mode);
        ASSERT_TRUE(crashed.has_value());
        const auto again = WaitFor(*runtime, RecordingState(CE_RECORDING_LIVE, mode));
        ASSERT_TRUE(again.has_value());
        if (!crashed || !again)
            return;
        EXPECT_EQ(crashed->failure, kRecordingFailureRestarting);
        EXPECT_NE(again->recordingId, crashed->recordingId) << "a recording of its own, with its own finalization";
    }
}

TEST(EngineCrashRestartTest, ARecordingThatKeepsCrashingStaysOff) {
    ReplayEngine engine;
    auto runtime = engine.Start();
    ASSERT_NE(runtime, nullptr);
    ASSERT_TRUE(StartAndWaitLive(engine, *runtime, CE_MODE_VIDEO));
    for (uint32_t i = 0; i < CrashRestartPolicy::kMaxInARow; ++i) {
        CrashMedia(engine);
        ASSERT_TRUE(WaitFor(*runtime, RecordingState(CE_RECORDING_LIVE, CE_MODE_VIDEO)));
    }
    CrashMedia(engine);
    const auto last = WaitForIdle(*runtime, CE_MODE_VIDEO);
    ASSERT_TRUE(last.has_value());
    if (last)
        EXPECT_EQ(last->failure, kRecordingFailureIntegrity);
    ExpectNoRestart(*runtime);
}

TEST(EngineCrashRestartTest, AStreamIsNotPutOnAirAgain) {
    ReplayEngine engine;
    AppConfig& config = engine.settings->config;
    config.video.encoder = "h264_nvenc";
    config.streaming.enabled = true;
    config.streaming.profile.service = ce::live_stream::Service::kTwitch;
    config.streaming.profile.destination = "rtmps://ingest.example/app/test_key";
    auto runtime = engine.Start();
    ASSERT_NE(runtime, nullptr);
    ASSERT_TRUE(StartAndWaitLive(engine, *runtime, CE_MODE_STREAM));
    CrashMedia(engine);
    const auto ended = WaitForIdle(*runtime, CE_MODE_STREAM);
    ASSERT_TRUE(ended.has_value());
    if (ended)
        EXPECT_EQ(ended->failure, kRecordingFailureIntegrity);
    ExpectNoRestart(*runtime);
}

// Clients were told that a start follows, so a refused one must be taken back: the auto-record script waits for it.
TEST(EngineCrashRestartTest, ARefusedRestartIsReportedAndNotRepeated) {
    ReplayEngine engine;
    auto runtime = engine.Start();
    ASSERT_NE(runtime, nullptr);
    ASSERT_TRUE(StartAndWaitLive(engine, *runtime, CE_MODE_VIDEO));
    engine.children->injectStartFails = true;
    CrashMedia(engine);
    const auto crashed = WaitForIdle(*runtime, CE_MODE_VIDEO);
    const auto refused = WaitForIdle(*runtime, CE_MODE_VIDEO);
    ASSERT_TRUE(crashed.has_value() && refused.has_value());
    if (!crashed || !refused)
        return;
    EXPECT_EQ(crashed->failure, kRecordingFailureRestarting);
    EXPECT_EQ(refused->failure, kRecordingFailureIntegrity);
    ExpectNoRestart(*runtime);
}

TEST(EngineCrashRestartTest, TheReplacedReplayBufferStillComesBackAfterTheRestartedRecording) {
    ReplayEngine engine;
    engine.settings->config.replayBuffer.resumeAfterRecording = true;
    auto runtime = engine.Start();
    ASSERT_NE(runtime, nullptr);
    ASSERT_TRUE(StartAndWaitReplayLive(engine, *runtime));
    ASSERT_TRUE(StartAndWaitLive(engine, *runtime, CE_MODE_VIDEO));
    CrashMedia(engine);
    ASSERT_TRUE(WaitFor(*runtime, RecordingState(CE_RECORDING_LIVE, CE_MODE_VIDEO)));
    ASSERT_EQ(runtime->Submit(Make(CommandKind::StopRecording)).status, CE_OK);
    EXPECT_TRUE(WaitFor(*runtime, RecordingState(CE_RECORDING_LIVE, CE_MODE_REPLAY_BUFFER)));
}

TEST(EngineCrashRestartTest, TheInterruptedFileIsRepairedAfterTheNewRecording) {
    ReplayEngine engine;
    std::atomic<int> passes{0};
    engine.recover = [&](const volatile long*, const std::function<void()>&) {
        ++passes;
        return std::vector<RecoveredRecordingInfo>{{"C:\\rec\\repaired.mkv", 1000}};
    };
    const auto repaired = [](const ce_event_t& e) { return e.type == CE_EVENT_RECORDING_RECOVERED; };
    auto runtime = engine.Start();
    ASSERT_NE(runtime, nullptr);
    ASSERT_TRUE(WaitFor(*runtime, repaired)) << "the pass at startup";
    ASSERT_TRUE(StartAndWaitLive(engine, *runtime, CE_MODE_VIDEO));
    CrashMedia(engine);
    ASSERT_TRUE(WaitFor(*runtime, RecordingState(CE_RECORDING_LIVE, CE_MODE_VIDEO)));
    TwoMoreTicks(*runtime);
    EXPECT_EQ(passes.load(), 1);
    EXPECT_EQ(runtime->Status().recordingRepair, RecordingRepair::Waiting);
    ASSERT_EQ(runtime->Submit(Make(CommandKind::StopRecording)).status, CE_OK);
    ASSERT_TRUE(WaitFor(*runtime, repaired));
    EXPECT_EQ(passes.load(), 2);
    TwoMoreTicks(*runtime);
    EXPECT_EQ(runtime->Status().recordingRepair, RecordingRepair::None);
}

// What the page and both overlays show: a pass that looks for files is not a repair, one that found a file is.
TEST(EngineCrashRestartTest, ARepairIsReportedFromItsFirstFileToItsEnd) {
    ReplayEngine engine;
    const auto makeEvent = [] { return std::unique_ptr<void, decltype(&CloseHandle)>(
        CreateEventW(nullptr, TRUE, FALSE, nullptr), &CloseHandle); };
    const auto searching = makeEvent();
    const auto foundFile = makeEvent();
    const auto announced = makeEvent();
    const auto finish = makeEvent();
    engine.recover = [&](const volatile long*, const std::function<void()>& repairing) {
        SetEvent(searching.get());
        WaitForSingleObject(foundFile.get(), kWaitMs);
        repairing();
        SetEvent(announced.get());
        WaitForSingleObject(finish.get(), kWaitMs);
        return std::vector<RecoveredRecordingInfo>{{"C:\\rec\\repaired.mkv", 1000}};
    };
    auto runtime = engine.Start();
    ASSERT_NE(runtime, nullptr);
    ASSERT_EQ(WaitForSingleObject(searching.get(), kWaitMs), WAIT_OBJECT_0);
    TwoMoreTicks(*runtime);
    EXPECT_EQ(runtime->Status().recordingRepair, RecordingRepair::None);
    EXPECT_FALSE(engine.children->Called("repair-notice"));
    SetEvent(foundFile.get());
    ASSERT_EQ(WaitForSingleObject(announced.get(), kWaitMs), WAIT_OBJECT_0);
    TwoMoreTicks(*runtime);
    EXPECT_EQ(runtime->Status().recordingRepair, RecordingRepair::Running);
    EXPECT_TRUE(engine.children->Called("repair-notice"));
    EXPECT_FALSE(engine.children->Called("repair-notice-over"));
    SetEvent(finish.get());
    ASSERT_TRUE(WaitFor(*runtime, [](const ce_event_t& e) { return e.type == CE_EVENT_RECORDING_RECOVERED; }));
    TwoMoreTicks(*runtime);
    EXPECT_EQ(runtime->Status().recordingRepair, RecordingRepair::None);
    EXPECT_TRUE(engine.children->Called("repair-notice-over"));
}

}  // namespace
