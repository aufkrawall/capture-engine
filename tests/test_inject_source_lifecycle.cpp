#include <gtest/gtest.h>

#include <atomic>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>

#include "common/ipc/shared_defs.h"
#include "source_fragment_reader.h"

// The hook lives inside the game process and dies with it, so the injector is the only component that can retire what
// the game published. A stale source makes desktop screenshots wait for an event no one will ever signal.

namespace {

std::string ReadProjectSource(const std::filesystem::path& relativePath) {
    const std::string source =
        ce::test_source::ReadLogicalSource(std::filesystem::current_path() / relativePath);
    EXPECT_FALSE(source.empty()) << relativePath.string();
    return source;
}

}  // namespace

TEST(InjectSourceLifecycleTest, InjectorRetiresTheSourceItFoundEndedAndNoOther) {
    const std::string source = ReadProjectSource("captureengine/injection/inject_main.cpp");

    const size_t monitor = source.find("// Monitor sourcePid for config reloads (CBT hook support)");
    const size_t read = source.find("currentSource = pSharedMem->GetSource()", monitor);
    const size_t liveness = source.find("!IsProcessAlive(currentSource.pid)", read);
    const size_t retire = source.find("RetireEndedHookSource(pSharedMem, currentSource)", liveness);
    const size_t reload = source.find("GetProcessIdentityFromPID(currentSourcePid)", retire);
    ASSERT_NE(monitor, std::string::npos);
    ASSERT_NE(read, std::string::npos);
    ASSERT_NE(liveness, std::string::npos);
    ASSERT_NE(retire, std::string::npos);
    ASSERT_NE(reload, std::string::npos);
}

namespace {

constexpr uint32_t kGame = 100;
constexpr uint32_t kNextGame = 200;

class SourceRetirementTest : public ::testing::Test {
protected:
    void PublishAsSource(uint32_t pid) {
        layout_->BeginSource(pid);
        layout_->PresentedColors().Report(pid, {PresentedColor::Hdr, pid + 1});
        layout_->PublishAdapter(pid, static_cast<int32_t>(pid), 0);
    }
    void RequestScreenshotOf(uint32_t pid) {
        ASSERT_TRUE(layout_->runtimeState.PostScreenshotRequest(7, pid, "path", "event"));
    }
    ScreenshotRequestStatus ScreenshotStatus() const {
        return layout_->runtimeState.ScreenshotRequest().status;
    }

    const std::unique_ptr<SharedMemoryLayout> layout_ = std::make_unique<SharedMemoryLayout>();
};

}  // namespace

TEST_F(SourceRetirementTest, EverythingTheEndedGamePublishedGoes) {
    PublishAsSource(kGame);
    RequestScreenshotOf(kGame);
    ASSERT_TRUE(layout_->RetireSource(layout_->GetSource()));
    EXPECT_FALSE(layout_->GetSource());
    EXPECT_EQ(layout_->PresentedColors().Of(kGame), PresentedColor::NotReported);
    EXPECT_EQ(layout_->PresentedColors().WindowOf(kGame), 0u);
    EXPECT_EQ(layout_->GetLuidSourcePid(), 0u);
    // A request left behind by a dying hook must not make the next game's screenshot skip the hook path.
    EXPECT_EQ(layout_->runtimeState.ScreenshotRequest().id, 0u);
    EXPECT_EQ(ScreenshotStatus(), ScreenshotRequestStatus::Idle);
}

TEST_F(SourceRetirementTest, ANewControllerCanReuseACompletedRequestNumber) {
    const SourceClaim first = layout_->BeginSource(kGame);
    auto& state = layout_->runtimeState;
    ASSERT_TRUE(state.PostScreenshotRequest(1, kGame, "path", "first", first.attachment));
    ASSERT_TRUE(layout_->ClaimScreenshotRequest(kGame, 1));
    ASSERT_TRUE(state.FinishScreenshotRequest(1, ScreenshotRequestStatus::Succeeded, 0, ScreenshotPayloadKind::RawV2));
    ASSERT_TRUE(layout_->AttachSource(kGame));
    EXPECT_EQ(ScreenshotStatus(), ScreenshotRequestStatus::Succeeded);
    ASSERT_TRUE(state.PostScreenshotRequest(1, kGame, "path", "second", layout_->GetSource().attachment));
    EXPECT_TRUE(layout_->ClaimScreenshotRequest(kGame, 1));
    ASSERT_TRUE(layout_->RetireSource(layout_->GetSource()));
    EXPECT_EQ(ScreenshotStatus(), ScreenshotRequestStatus::Idle);
}

// The injector looked at the source, asked Windows whether it lives, and cleared the source. A game that attached in
// between lost its place, its HDR report and its screenshot request, and nobody gave them back.
TEST_F(SourceRetirementTest, AGameThatAttachedMeanwhileKeepsEverything) {
    PublishAsSource(kGame);
    const SourceClaim seen = layout_->GetSource();
    PublishAsSource(kNextGame);
    RequestScreenshotOf(kNextGame);

    EXPECT_FALSE(layout_->RetireSource(seen));
    EXPECT_EQ(layout_->GetSourcePid(), kNextGame);
    EXPECT_TRUE(layout_->SourcePresentsHDR());
    EXPECT_EQ(layout_->GetLuidSourcePid(), kNextGame);
    EXPECT_EQ(layout_->runtimeState.ScreenshotRequest().id, 7u);
    EXPECT_EQ(ScreenshotStatus(), ScreenshotRequestStatus::Pending);
}

// Windows gives the id of an ended process to the next one.
TEST_F(SourceRetirementTest, AnAttachmentIsNotMistakenForALaterOneWithTheSameProcessId) {
    PublishAsSource(kGame);
    const SourceClaim seen = layout_->GetSource();
    layout_->BeginSource(kGame);
    EXPECT_FALSE(layout_->RetireSource(seen));
    EXPECT_EQ(layout_->GetSourcePid(), kGame);
    EXPECT_EQ(layout_->SourcePresentedColor(), PresentedColor::NotReported) << "the old process's answer is not its own";
}

// Two games run, one of them goes dormant or ends in order: it used to empty the place the other one had.
TEST_F(SourceRetirementTest, AGameOnlyGivesUpItsOwnPlace) {
    PublishAsSource(kGame);
    PublishAsSource(kNextGame);
    layout_->ReleaseSource(kGame);
    EXPECT_EQ(layout_->GetSourcePid(), kNextGame);
    EXPECT_TRUE(layout_->SourcePresentsHDR());
    EXPECT_EQ(layout_->PresentedColors().Of(kGame), PresentedColor::NotReported);
    layout_->ReleaseSource(kNextGame);
    EXPECT_FALSE(layout_->GetSource());
}

// A second hooked program that was started during a recording took the place of the recorded game, whose frames were
// refused from then on: the recording went on with a still picture.
TEST_F(SourceRetirementTest, ARecordingKeepsItsGame) {
    PublishAsSource(kGame);
    const SourceClaim before = layout_->GetSource();
    EXPECT_TRUE(layout_->AttachSource(kNextGame)) << "nothing is recorded yet";
    ASSERT_TRUE(layout_->AttachSource(kGame));
    EXPECT_FALSE(layout_->HoldSource(before)) << "a later attachment with the same process id";
    const SourceClaim recorded = layout_->GetSource();
    EXPECT_TRUE(layout_->HoldSource(recorded));
    EXPECT_TRUE(layout_->HoldSource(recorded)) << "with every frame";
    EXPECT_EQ(layout_->GetSource(), recorded) << "being held changes nothing about who it is";

    EXPECT_FALSE(layout_->AttachSource(kNextGame));
    EXPECT_FALSE(layout_->TakeSourcePlace(kNextGame));
    EXPECT_EQ(layout_->GetSource(), recorded);
    EXPECT_TRUE(layout_->MayProduceFrames(kGame));

    // The recording ends, and the other one is asked again.
    layout_->LetSourceGo();
    EXPECT_TRUE(layout_->TakeSourcePlace(kNextGame));
    EXPECT_EQ(layout_->GetSourcePid(), kNextGame);
}

TEST_F(SourceRetirementTest, ARecordedGameThatEndsLeavesItsPlace) {
    PublishAsSource(kGame);
    ASSERT_TRUE(layout_->HoldSource(layout_->GetSource()));
    ASSERT_TRUE(layout_->RetireSource(layout_->GetSource()));
    EXPECT_TRUE(layout_->ClaimVacantSource(kNextGame));
    PublishAsSource(kGame);
    ASSERT_TRUE(layout_->HoldSource(layout_->GetSource()));
    layout_->ReleaseSource(kGame);
    EXPECT_TRUE(layout_->AttachSource(kNextGame));

    // The next recording starts with nothing recorded.
    PublishAsSource(kGame);
    ASSERT_TRUE(layout_->HoldSource(layout_->GetSource()));
    layout_->LetSourceGo();
    EXPECT_TRUE(layout_->AttachSource(kNextGame));
}

// A game attached between the look at the source and the hold. The hold failed without a word, the frame opened the file,
// and the other game's frames went into it.
TEST_F(SourceRetirementTest, AFrameIsRecordedOnlyOfTheGameThatIsHeld) {
    constexpr int kRecordings = 5000;
    std::atomic<int> attaching{0};
    std::thread other([&] {
        for (int i = 0; i < kRecordings; ++i) {
            while (attaching.load(std::memory_order_acquire) <= i)
                std::this_thread::yield();
            layout_->AttachSource(kNextGame);
        }
    });
    for (int i = 0; i < kRecordings; ++i) {
        layout_->LetSourceGo();
        const SourceClaim admitted = layout_->BeginSource(kGame);
        attaching.store(i + 1, std::memory_order_release);
        const bool held = layout_->HoldSource(admitted);
        const SourceClaim now = layout_->GetSource();
        if (held)
            EXPECT_EQ(now, admitted) << "recorded, so it stays";
        else
            EXPECT_EQ(now.pid, kNextGame);
    }
    other.join();
}

// The game a screenshot was asked of ended, and Windows gave its id to the next one.
TEST_F(SourceRetirementTest, AScreenshotOfAnEndedGameIsNotAnsweredByTheNextWithItsProcessId) {
    PublishAsSource(kGame);
    RequestScreenshotOf(kGame);
    ASSERT_TRUE(layout_->AttachSource(kGame));
    EXPECT_EQ(layout_->runtimeState.ScreenshotRequestFor(kGame), 0u);
    EXPECT_EQ(ScreenshotStatus(), ScreenshotRequestStatus::Idle);

    // An already-claimed Writing request belongs to the first game and is left to finish.
    RequestScreenshotOf(kGame);
    ASSERT_TRUE(layout_->runtimeState.ClaimScreenshotRequest(kGame, 7));
    EXPECT_TRUE(layout_->AttachSource(kNextGame));
    EXPECT_EQ(ScreenshotStatus(), ScreenshotRequestStatus::Writing);
    EXPECT_EQ(layout_->runtimeState.ScreenshotRequest().id, 7u);

    // An unclaimed Pending request becomes unanswerable once another game becomes the session source, so cancel it
    // instead of letting the caller block until timeout.
    PublishAsSource(kGame);
    RequestScreenshotOf(kGame);
    EXPECT_TRUE(layout_->AttachSource(kNextGame));
    EXPECT_EQ(layout_->runtimeState.ScreenshotRequestFor(kGame), 0u);
    EXPECT_EQ(layout_->runtimeState.ScreenshotRequestFor(kNextGame), 0u);
    EXPECT_EQ(ScreenshotStatus(), ScreenshotRequestStatus::Failed);
    EXPECT_EQ(layout_->runtimeState.ScreenshotRequest().error, 1223u);
    EXPECT_EQ(layout_->runtimeState.ScreenshotRequest().id, 7u);
}

TEST_F(SourceRetirementTest, WhatEndedProcessesLeftBehindGoesAlsoWhenTheyWereNotTheSource) {
    PublishAsSource(kNextGame);
    layout_->PresentedColors().Report(kGame, {PresentedColor::Hdr});
    layout_->runtimeState.PublishVulkanLayerClaim(kGame, kGame);
    ASSERT_TRUE(layout_->frameRing.TryBeginWrite(kGame)) << "it was terminated while it wrote";

    layout_->RetireEndedProcesses([](uint32_t pid) { return pid != kGame; });
    EXPECT_EQ(layout_->PresentedColors().Of(kGame), PresentedColor::NotReported);
    EXPECT_EQ(layout_->runtimeState.vulkanLayerClaim.load(), 0u);
    EXPECT_TRUE(layout_->frameRing.TryBeginWrite(kNextGame));
    EXPECT_TRUE(layout_->SourcePresentsHDR());
}

TEST(InjectSourceLifecycleTest, LivenessHelperTreatsProtectedProcessesAsAlive) {
    const std::string source = ReadProjectSource("captureengine/injection/inject_main.cpp");

    const size_t helper = source.find("static bool IsProcessAlive(uint32_t processId)");
    const size_t helperEnd = source.find("static bool RetireEndedHookSource", helper);
    ASSERT_NE(helper, std::string::npos);
    ASSERT_NE(helperEnd, std::string::npos);
    const std::string body = source.substr(helper, helperEnd - helper);

    EXPECT_NE(body.find("OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION"), std::string::npos);
    EXPECT_NE(body.find("GetExitCodeProcess"), std::string::npos);
    EXPECT_NE(body.find("STILL_ACTIVE"), std::string::npos);
    // Protected sources may deny even the limited query; only a positive dead
    // result may retire the identity.
    EXPECT_NE(body.find("ERROR_ACCESS_DENIED"), std::string::npos);
    // Only a pid no process object answers to, or a reported exit code, counts as ended; a failed open or query
    // leaves liveness unknown, and unknown keeps what the process holds (the frame-ring leases included).
    EXPECT_NE(body.find("ERROR_INVALID_PARAMETER"), std::string::npos);
}
