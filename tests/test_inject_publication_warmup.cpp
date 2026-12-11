#include <gtest/gtest.h>

#include <windows.h>

#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <system_error>

#include "captureengine/injection/inject_config_publication.h"
#include "common/config/config.h"
#include "common/ipc/shared_defs.h"

// The inject role's profile prewarm across runs of the role in one process (DR-38): a thread-hosted inject role
// can be restarted, or the runtime recreated, inside the same client. The stop of one run must not keep the next
// run from prewarming (StopPublicationWarmup used to leave its stop flag set for the rest of the process).

TEST(InjectPublicationWarmupTest, AStoppedPrewarmStartsAgainForTheNextRunOfTheRole) {
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path() / ("ce_publication_warmup_" + std::to_string(GetCurrentProcessId()));
    std::filesystem::create_directories(dir);
    const std::filesystem::path configPath = dir / "config.ini";
    { std::ofstream(configPath) << "[General]\n"; }
    AppConfig config;
    config.gameWhitelist.push_back({.pattern = "game.exe", .windowName = {}});

    StopPublicationWarmup();  // whatever an earlier test left running
    SetPublicationBaseConfig(configPath.string(), config, dir.string());
    EXPECT_TRUE(PublicationWarmupRunningForTesting());
    StopPublicationWarmup();
    EXPECT_FALSE(PublicationWarmupRunningForTesting());

    // The next run of the role publishes again and must get its own prewarm.
    SetPublicationBaseConfig(configPath.string(), config, dir.string());
    EXPECT_TRUE(PublicationWarmupRunningForTesting());
    StopPublicationWarmup();
    EXPECT_FALSE(PublicationWarmupRunningForTesting());

    std::error_code ignored;
    std::filesystem::remove_all(dir, ignored);
}

// The hook paces capture at the published rate: a 60 fps stream from 120 fps recording settings needs its own, and the
// next recording gets the recording rate back.
TEST(InjectPublicationStreamTest, TheCaptureCadenceFollowsTheSessionOutput) {
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path() / ("ce_publication_stream_" + std::to_string(GetCurrentProcessId()));
    std::filesystem::create_directories(dir);
    AppConfig config;
    config.video.fps = 120;
    config.video.useVFR = true;
    config.video.encoder = "h264_nvenc";
    config.streaming.enabled = true;
    config.streaming.profile.service = ce::live_stream::Service::kTwitch;
    config.streaming.profile.destination = "rtmps://ingest.example/app/key";
    const auto memory = std::make_unique<SharedMemoryLayout>();

    ClearPublicationTarget();
    SetPublicationBaseConfig("", config, dir.string());
    PublishResolvedConfig(memory.get(), "test");
    EXPECT_EQ(memory->fpsLimiter.GetCaptureFps(), 120);

    SetPublicationStreamOutput(memory.get(), true);
    EXPECT_EQ(memory->fpsLimiter.GetCaptureFps(), 60);
    EXPECT_FALSE(memory->fpsLimiter.GetUseVFR());
    PublishResolvedConfig(memory.get(), "reload while live");
    EXPECT_EQ(memory->fpsLimiter.GetCaptureFps(), 60) << "a later publication keeps the stream's rate";

    SetPublicationStreamOutput(memory.get(), false);
    EXPECT_EQ(memory->fpsLimiter.GetCaptureFps(), 120);
    EXPECT_TRUE(memory->fpsLimiter.GetUseVFR());
    StopPublicationWarmup();
    std::error_code ignored;
    std::filesystem::remove_all(dir, ignored);
}
