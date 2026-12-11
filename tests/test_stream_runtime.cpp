// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// CE_MODE_STREAM through the engine's command path: a stream is its own start, a recording never goes live, and
// neither one's toggle ends the other.
#include <gtest/gtest.h>

#include "common/config/live_stream_config.h"
#include "replay_engine_harness.h"
#include "source_fragment_reader.h"

#include <filesystem>

namespace {
using namespace replay_engine_test;

std::string IntentCall(RecordingStartIntent intent) {
    return "intent-" + std::to_string(static_cast<int>(intent));
}

std::string StreamFailedCall() {
    return "notify-" + std::to_string(static_cast<int>(OverlayNotificationType::StreamingFailed));
}

void SetUpStreaming(AppConfig& config) {
    config.video.encoder = "h264_nvenc";
    config.streaming.enabled = true;
    config.streaming.profile.service = ce::live_stream::Service::kTwitch;
    config.streaming.profile.destination = "rtmps://ingest.example/app/test_key";
}

ce_status_t RunCommand(Runtime& runtime, CommandKind kind, int32_t mode) {
    const Admission admission = runtime.Submit(Make(kind, mode));
    if (admission.status != CE_OK)
        return admission.status;
    const auto completion = WaitFor(runtime, Completion(admission.request));
    return completion ? completion->status : CE_E_TIMEOUT;
}

TEST(StreamEngineTest, AStreamStartsLiveAndStopsWithItsOwnMode) {
    ReplayEngine engine;
    SetUpStreaming(engine.settings->config);
    engine.children->live = true;
    auto runtime = engine.Start();
    ASSERT_NE(runtime, nullptr);
    EXPECT_TRUE(runtime->Status().streamingAvailable);

    ASSERT_EQ(runtime->Submit(Make(CommandKind::ToggleRecording, CE_MODE_STREAM)).status, CE_OK);
    ASSERT_TRUE(WaitFor(*runtime, RecordingState(CE_RECORDING_LIVE, CE_MODE_STREAM)));
    EXPECT_EQ(runtime->Status().recordingMode, CE_MODE_STREAM);
    EXPECT_TRUE(engine.children->Called(IntentCall(RecordingStartIntent::Streaming)));
    EXPECT_FALSE(engine.children->Called(IntentCall(RecordingStartIntent::Video)));

    ASSERT_EQ(runtime->Submit(Make(CommandKind::ToggleRecording, CE_MODE_STREAM)).status, CE_OK);
    ASSERT_TRUE(WaitFor(*runtime, RecordingState(CE_RECORDING_IDLE, CE_MODE_STREAM)));
    EXPECT_TRUE(engine.children->Called("stop-media"));
}

// Setting streaming up used to turn every recording start into a broadcast.
TEST(StreamEngineTest, ARecordingStaysARecordingWhileStreamingIsSetUp) {
    ReplayEngine engine;
    SetUpStreaming(engine.settings->config);
    engine.children->live = true;
    auto runtime = engine.Start();
    ASSERT_NE(runtime, nullptr);
    ASSERT_EQ(runtime->Submit(Make(CommandKind::ToggleRecording, CE_MODE_VIDEO)).status, CE_OK);
    ASSERT_TRUE(WaitFor(*runtime, RecordingState(CE_RECORDING_LIVE, CE_MODE_VIDEO)));
    EXPECT_TRUE(engine.children->Called(IntentCall(RecordingStartIntent::Video)));
    EXPECT_FALSE(engine.children->Called(IntentCall(RecordingStartIntent::Streaming)));
}

TEST(StreamEngineTest, NeitherToggleEndsTheOther) {
    const struct {
        int32_t running;
        int32_t pressed;
    } cases[] = {{CE_MODE_STREAM, CE_MODE_VIDEO},
                 {CE_MODE_STREAM, CE_MODE_AUDIO_ONLY},
                 {CE_MODE_STREAM, CE_MODE_REPLAY_BUFFER},
                 {CE_MODE_VIDEO, CE_MODE_STREAM},
                 {CE_MODE_AUDIO_ONLY, CE_MODE_STREAM}};
    for (const auto& entry : cases) {
        SCOPED_TRACE(std::to_string(entry.pressed) + " over " + std::to_string(entry.running));
        ReplayEngine engine;
        SetUpStreaming(engine.settings->config);
        engine.children->live = true;
        auto runtime = engine.Start();
        ASSERT_NE(runtime, nullptr);
        ASSERT_EQ(runtime->Submit(Make(CommandKind::StartRecording, entry.running)).status, CE_OK);
        ASSERT_TRUE(WaitFor(*runtime, RecordingState(CE_RECORDING_LIVE, entry.running)));

        EXPECT_EQ(RunCommand(*runtime, CommandKind::ToggleRecording, entry.pressed), CE_E_BUSY);
        EXPECT_EQ(runtime->Status().recordingState, CE_RECORDING_LIVE);
        EXPECT_EQ(runtime->Status().recordingMode, entry.running);
        EXPECT_FALSE(engine.children->Called("stop-media"));
    }
}

TEST(StreamEngineTest, AStreamThatIsNotSetUpIsRefusedBeforeTheReplayBufferStops) {
    ReplayEngine engine;
    auto runtime = engine.Start();
    ASSERT_NE(runtime, nullptr);
    EXPECT_FALSE(runtime->Status().streamingAvailable);
    ASSERT_TRUE(StartAndWaitReplayLive(engine, *runtime));

    EXPECT_EQ(RunCommand(*runtime, CommandKind::ToggleRecording, CE_MODE_STREAM), CE_E_INVALID_STATE);
    EXPECT_TRUE(engine.children->Called(StreamFailedCall())) << "a hotkey press gets an answer in the game";
    EXPECT_FALSE(engine.children->Called("stop-media")) << "the buffered footage survives a start that cannot work";
    EXPECT_EQ(runtime->Status().recordingMode, CE_MODE_REPLAY_BUFFER);
}

TEST(StreamEngineTest, AStreamReplacesARunningReplayBuffer) {
    ReplayEngine engine;
    SetUpStreaming(engine.settings->config);
    auto runtime = engine.Start();
    ASSERT_NE(runtime, nullptr);
    ASSERT_TRUE(StartAndWaitReplayLive(engine, *runtime));
    ASSERT_EQ(runtime->Submit(Make(CommandKind::StartRecording, CE_MODE_STREAM)).status, CE_OK);
    ASSERT_TRUE(WaitFor(*runtime, RecordingState(CE_RECORDING_LIVE, CE_MODE_STREAM)));
    EXPECT_TRUE(engine.children->Called("stop-media"));
}

TEST(StreamEngineTest, AnUnknownModeIsRefusedAtAdmission) {
    ReplayEngine engine;
    auto runtime = engine.Start();
    ASSERT_NE(runtime, nullptr);
    EXPECT_EQ(runtime->Submit(Make(CommandKind::StartRecording, CE_MODE_STREAM + 1)).status, CE_E_INVALID_ARGUMENT);
}

// The media helper is a process of its own, so its order is pinned in the source: the output is chosen from the
// published intent before the engine is readied for it, and the stream is applied after the profile was resolved.
TEST(StreamMediaSourceTest, TheHelperChoosesTheOutputBeforeItReadiesTheEngine) {
    const std::filesystem::path media = std::filesystem::current_path() / "captureengine" / "media";
    const std::string loop = ce::test_source::ReadLogicalSource(media / "media_main_start_loop.cpp");
    const size_t select = loop.find("selectSessionOutput(startIntent == RecordingStartIntent::Streaming);");
    ASSERT_NE(select, std::string::npos);
    EXPECT_LT(select, loop.find("ensureMediaEngineReady()", select));
    EXPECT_NE(loop.find("selectSessionOutput(false);"), std::string::npos) << "a direct start never streams";

    const std::string config = ce::test_source::ReadLogicalSource(media / "media_main_start_targets_config.cpp");
    const size_t stream = config.find("SelectStreamOutput(resolvedConfig, &error)");
    ASSERT_NE(stream, std::string::npos);
    EXPECT_LT(config.find("ApplyRecordingOutputProfile("), stream);
    EXPECT_LT(stream, config.find("MediaEngineConfigEquals(config, resolvedConfig)"));
}

}  // namespace
