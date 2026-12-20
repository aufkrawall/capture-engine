// Recording a DLSS frame generation game whose factor as CE reads it changes per game frame while the output rate
// holds, as dynamic MFG can do. W3 at 138 fps output (session 20261106_195839) read false 2x/4x flips up to 67 times a
// second, and the recording's repeated frames followed them (r=0.91 over 94 s; about 2 repeats/s at <=10 flips/s, about
// 20 at >=30). CE's final-output clock must stamp what the runtime does: the same output spacing whatever the factor.

#include "common/capture/capture_policy/final_output_display_timing_engine.h"
#include "tests/flow/flow_capture_reader.h"
#include "tests/flow/flow_test_support.h"

#include <algorithm>
#include <cstdlib>
#include <deque>

namespace {

using namespace ce::flow;

GameOptions StreamlineGameOptions() {
    GameOptions options;
    options.streamline = true;
    options.swapchain = SwapchainKind::kStreamline;
    return options;
}

// The recorded outputs from `first` on are spaced `expectedUs` apart, with half an interval of slack.
void ExpectEvenlySpaced(const CaptureReader& reader, size_t first, double expectedUs, FlowGame& game) {
    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    double minimumUs = 1e12;
    double maximumUs = 0.0;
    for (size_t i = first + 1; i < reader.timeline.size(); ++i) {
        const double us = static_cast<double>(reader.timeline[i] - reader.timeline[i - 1]) * 1e6 /
                          static_cast<double>(frequency.QuadPart);
        minimumUs = (std::min)(minimumUs, us);
        maximumUs = (std::max)(maximumUs, us);
    }
    ASSERT_GT(reader.timeline.size(), first + 8);
    EXPECT_GE(minimumUs, expectedUs * 0.5) << "outputs stamped together; logs: " << game.LogDirectory();
    EXPECT_LE(maximumUs, expectedUs * 1.5) << "a stamped gap the runtime did not present; logs: " << game.LogDirectory();
}

struct Recording {
    explicit Recording(FlowGame& game) : game_(game), memory_(game.CaptureMemory()) {
        capture_ = reinterpret_cast<void (*)(bool)>(
            GetProcAddress(GetModuleHandleW(L"capture_hook_x64.dll"), "CEFlow_SetInjectCapture"));
        capture_(true);
        memory_->fpsLimiter.SetCaptureFps(0);  // observe every output, independently of the CFR cadence gate
        reader = std::make_unique<CaptureReader>(game);
    }
    ~Recording() { capture_(false); }
    bool Record(int frames) {
        for (int frame = 0; frame < frames; ++frame) {
            if (!game_.RenderFrame() || !reader->Consume())
                return false;
        }
        return true;
    }
    std::unique_ptr<CaptureReader> reader;

private:
    FlowGame& game_;
    SharedMemoryLayout* memory_;
    void (*capture_)(bool) = nullptr;
};

TEST(FlowDLSSDynamicFactor, FactorFlipsKeepTheRecordedOutputsEvenlySpaced) {
    FlowGame game(CurrentTestName());
    ASSERT_TRUE(game.CreateDeviceAndSwapchain(StreamlineGameOptions())) << game.Error();
    ASSERT_TRUE(game.RenderFrames(300)) << game.Error();
    ASSERT_TRUE(game.SetDLSSFrameGeneration(true, 3)) << game.Error();
    constexpr int64_t kOutputIntervalUs = FlowGame::kFrameIntervalMicroseconds / 2;
    ASSERT_TRUE(game.SetDLSSConstantOutputInterval(kOutputIntervalUs)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(600)) << game.Error();

    Recording recording(game);
    ASSERT_TRUE(recording.Record(30)) << game.Error();
    const size_t settled = recording.reader->timeline.size();
    for (int frame = 0; frame < 120; ++frame) {
        ASSERT_TRUE(game.SetDLSSFrameGeneration(true, frame % 2 == 0 ? 1u : 3u)) << game.Error();
        ASSERT_TRUE(recording.Record(1)) << game.Error();
    }
    EXPECT_GE(recording.reader->frames, settled + 300u) << "every output of both factors; logs: " << game.LogDirectory();
    ExpectEvenlySpaced(*recording.reader, settled + 8, static_cast<double>(kOutputIntervalUs), game);

    ExpectEveryPresentCoveredOnce(game);
    ExpectNoDebugLayerErrors();
}

// A fixed factor changed in a menu moves the output rate instead: the clock must follow it once the rate is measured.
TEST(FlowDLSSDynamicFactor, AFixedFactorChangeReachesTheNewOutputSpacing) {
    FlowGame game(CurrentTestName());
    ASSERT_TRUE(game.CreateDeviceAndSwapchain(StreamlineGameOptions())) << game.Error();
    ASSERT_TRUE(game.RenderFrames(300)) << game.Error();
    ASSERT_TRUE(game.SetDLSSFrameGeneration(true, 1)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(600)) << game.Error();

    Recording recording(game);
    ASSERT_TRUE(recording.Record(60)) << game.Error();
    ExpectEvenlySpaced(*recording.reader, 8, FlowGame::kFrameIntervalMicroseconds / 2.0, game);

    ASSERT_TRUE(game.SetDLSSFrameGeneration(true, 3)) << game.Error();
    ASSERT_TRUE(recording.Record(288)) << game.Error();  // two seconds of game frames to measure the new rate
    const size_t settled = recording.reader->timeline.size();
    ASSERT_TRUE(recording.Record(60)) << game.Error();
    ExpectEvenlySpaced(*recording.reader, settled, FlowGame::kFrameIntervalMicroseconds / 4.0, game);

    ExpectEveryPresentCoveredOnce(game);
    ExpectNoDebugLayerErrors();
}

// End-to-end bridge across hook producer (capture_hook_x64.dll) and media consumer policy
// (FinalOutputDisplayTimingEngine): runs 6x MFG -> 2x FG -> 6x MFG at 138.4 fps output with the
// real 60 fps CFR cadence gate active (120 fps publication target) and feeds every published
// frameRing slot through the production display-timing correlation and ordering engine with a
// +10 ms phase shift and dropped samples on the 6x -> 2x switch (sessions white2 / 20261220_194939).
TEST(FlowDLSSDynamicFactor, SixToTwoSwitchWithCfrGateFeedsMediaDisplayTimingEngineCleanly) {
    FlowGame game(CurrentTestName());
    ASSERT_TRUE(game.CreateDeviceAndSwapchain(StreamlineGameOptions())) << game.Error();
    ASSERT_TRUE(game.RenderFrames(180)) << game.Error();

    constexpr int64_t kOutputIntervalUs = 7225;  // 138.4 fps output (matches Talos / white2)
    ASSERT_TRUE(game.SetDLSSFrameGeneration(true, /*framesToGenerate=*/5)) << game.Error();
    ASSERT_TRUE(game.SetDLSSConstantOutputInterval(kOutputIntervalUs)) << game.Error();
    ASSERT_TRUE(game.RenderFrames(160)) << game.Error();

    auto* memory = game.CaptureMemory();
    memory->displayTiming.Reset(GetCurrentProcessId(), 1, DisplayTimingStatus::Active);
    const auto capture = reinterpret_cast<void (*)(bool)>(
        GetProcAddress(GetModuleHandleW(L"capture_hook_x64.dll"), "CEFlow_SetInjectCapture"));
    ASSERT_NE(capture, nullptr);
    capture(true);
    // Real 60 fps CFR capture cadence gate -> 120 fps final-output publication headroom (must not halve 138.4 fps).
    memory->fpsLimiter.SetCaptureFps(60);

    CaptureReader reader(game);
    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    const int64_t qpcFreq = frequency.QuadPart;
    ASSERT_GT(qpcFreq, 0);

    ce::capture_policy::FinalOutputDisplayTimingEngine engine;
    std::deque<CaptureReader::ConsumedSlot> mediaBuffer;
    size_t consumedCursor = 0;
    int64_t lastEmitted = 0;
    int64_t maxDeviationUs = 0;
    int emittedCount = 0;

    auto pumpMedia = [&](int64_t phaseOffsetUs, bool dropSomeSamples) {
        const size_t firstNew = mediaBuffer.size();
        while (consumedCursor < reader.consumed.size()) {
            const auto& slot = reader.consumed[consumedCursor++];
            mediaBuffer.push_back(slot);
            if (!dropSomeSamples || (slot.frameIndex % 3 != 0)) {
                const int64_t rawUs = (slot.rawTimestamp * 1'000'000) / qpcFreq;
                const int64_t dispUs = rawUs + phaseOffsetUs;
                memory->displayTiming.Publish(dispUs, dispUs, 0, /*screenTimeResolved=*/true);
            }
        }
        // Run multiple ordering passes without emitting to verify strict pass idempotence on live ring metadata.
        for (int pass = 0; pass < 4; ++pass) {
            engine.Refresh(memory->displayTiming, mediaBuffer, pass == 0 ? firstNew : mediaBuffer.size(),
                           lastEmitted, qpcFreq);
        }
        for (size_t i = 0; i < mediaBuffer.size(); ++i) {
            if (i > 0) {
                ASSERT_GT(mediaBuffer[i].timestamp, mediaBuffer[i - 1].timestamp)
                    << "non-monotonic ordered timestamp; logs: " << game.LogDirectory();
            }
            if (lastEmitted > 0) {
                ASSERT_GT(mediaBuffer[i].timestamp, lastEmitted)
                    << "ordered timestamp regressed behind lastEmitted; logs: " << game.LogDirectory();
            }
            const int64_t devUs =
                (std::llabs(mediaBuffer[i].timestamp - mediaBuffer[i].rawTimestamp) * 1'000'000) / qpcFreq;
            maxDeviationUs = (std::max)(maxDeviationUs, devUs);
        }
        while (mediaBuffer.size() > 8) {
            lastEmitted = mediaBuffer.front().timestamp;
            mediaBuffer.pop_front();
            ++emittedCount;
        }
    };

    // Phase 1: 6x MFG (50 game frames = 300 presented outputs).
    for (int i = 0; i < 50; ++i) {
        ASSERT_TRUE(game.RenderFrame()) << game.Error();
        ASSERT_TRUE(reader.Consume()) << game.Error();
        pumpMedia(/*phaseOffsetUs=*/-32000, /*dropSomeSamples=*/false);
    }
    const uint64_t framesAfterSixX = reader.frames;
    // At 138.4 fps vs 120 fps publication target, phase-advancing gate keeps ~85% (~255 of 300),
    // whereas the old greedy gate halved it to ~150.
    EXPECT_GT(framesAfterSixX, 200u)
        << "phase-advancing capture gate must not halve 138.4 fps 6x MFG; logs: " << game.LogDirectory();

    // Phase 2: switch 6x -> 2x FG with +10 ms phase jump and dropped/claimed samples (exact 20261220_194939 trigger).
    ASSERT_TRUE(game.SetDLSSFrameGeneration(true, /*framesToGenerate=*/1)) << game.Error();
    for (int i = 0; i < 150; ++i) {
        ASSERT_TRUE(game.RenderFrame()) << game.Error();
        ASSERT_TRUE(reader.Consume()) << game.Error();
        pumpMedia(/*phaseOffsetUs=*/-22000, /*dropSomeSamples=*/(i < 40));
    }
    const uint64_t framesAfterTwoX = reader.frames;
    EXPECT_GT(framesAfterTwoX - framesAfterSixX, 200u) << "logs: " << game.LogDirectory();

    // Phase 3: switch back 2x -> 6x MFG.
    ASSERT_TRUE(game.SetDLSSFrameGeneration(true, /*framesToGenerate=*/5)) << game.Error();
    for (int i = 0; i < 50; ++i) {
        ASSERT_TRUE(game.RenderFrame()) << game.Error();
        ASSERT_TRUE(reader.Consume()) << game.Error();
        pumpMedia(/*phaseOffsetUs=*/-32000, /*dropSomeSamples=*/false);
    }

    capture(false);
    ASSERT_TRUE(reader.Consume()) << game.Error();
    pumpMedia(/*phaseOffsetUs=*/-32000, /*dropSomeSamples=*/false);

    EXPECT_GT(engine.Metrics().resolvedCount, 100u) << "logs: " << game.LogDirectory();
    EXPECT_LT(maxDeviationUs, 40000)
        << "media display-timing engine must keep timestamps tightly bounded across 6x <-> 2x switches; logs: "
        << game.LogDirectory();
    EXPECT_GT(emittedCount, 500) << "logs: " << game.LogDirectory();
    ExpectEveryPresentCoveredOnce(game);
    ExpectNoDebugLayerErrors();
}

}  // namespace
