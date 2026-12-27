#include <gtest/gtest.h>

#include <cwchar>
#include <cstring>
#include <filesystem>
#include <string>
#include <unordered_map>

#include "common/config/config.h"
#include "common/overlay/inject_overlay_policy.h"
#include "common/capture/recording_lifecycle.h"
#include "common/overlay/recording_indicator_policy.h"
#include "common/ipc/shared_defs.h"
#include "captureengine/display_timing/display_timing_policy.h"
#include "source_fragment_reader.h"

TEST(CaptureStateTest, RuntimeFlagsRoundTrip) {
    CaptureState state;

    EXPECT_FALSE(state.HasRuntimeFlag(kCaptureRuntimeFlagVulkanOverlayActive));

    state.SetRuntimeFlag(kCaptureRuntimeFlagVulkanOverlayActive, true);
    EXPECT_TRUE(state.HasRuntimeFlag(kCaptureRuntimeFlagVulkanOverlayActive));

    state.SetRuntimeFlag(kCaptureRuntimeFlagVulkanOverlayActive, false);
    EXPECT_FALSE(state.HasRuntimeFlag(kCaptureRuntimeFlagVulkanOverlayActive));
}

TEST(CaptureStateTest, RecordingStartIntentUpdatesAtomicallyAndPreservesUnrelatedFlags) {
    CaptureState state;
    state.SetRuntimeFlag(kCaptureRuntimeFlagInjectOverlayActive, true);

    EXPECT_EQ(state.GetRecordingStartIntent(), RecordingStartIntent::Idle);
    state.SetRecordingStartIntent(RecordingStartIntent::Video);
    EXPECT_EQ(state.GetRecordingStartIntent(), RecordingStartIntent::Video);
    EXPECT_TRUE(state.HasRuntimeFlag(kCaptureRuntimeFlagInjectOverlayActive));

    state.SetRecordingStartIntent(RecordingStartIntent::AudioOnly);
    EXPECT_EQ(state.GetRecordingStartIntent(), RecordingStartIntent::AudioOnly);
    EXPECT_TRUE(state.HasRuntimeFlag(kCaptureRuntimeFlagRecordingStartPending));
    EXPECT_TRUE(state.HasRuntimeFlag(kCaptureRuntimeFlagRecordingStartAudioOnly));
    EXPECT_TRUE(state.HasRuntimeFlag(kCaptureRuntimeFlagInjectOverlayActive));

    state.SetRecordingStartIntent(RecordingStartIntent::Streaming);
    EXPECT_EQ(state.GetRecordingStartIntent(), RecordingStartIntent::Streaming);
    EXPECT_TRUE(state.HasRuntimeFlag(kCaptureRuntimeFlagRecordingStartPending));
    EXPECT_FALSE(state.HasRuntimeFlag(kCaptureRuntimeFlagRecordingStartAudioOnly));

    state.SetRecordingStartIntent(RecordingStartIntent::Idle);
    EXPECT_EQ(state.GetRecordingStartIntent(), RecordingStartIntent::Idle);
    EXPECT_FALSE(state.HasRuntimeFlag(kCaptureRuntimeFlagRecordingStartPending));
    EXPECT_FALSE(state.HasRuntimeFlag(kCaptureRuntimeFlagRecordingStartStream));
    EXPECT_FALSE(state.HasRuntimeFlag(kCaptureRuntimeFlagRecordingStartAudioOnly));
    EXPECT_TRUE(state.HasRuntimeFlag(kCaptureRuntimeFlagInjectOverlayActive));
}

TEST(CaptureStateTest, ScreenGrabTargetSnapshotIsSeparateAndClearsAtomically) {
    CaptureState state;
    ScreenGrabTargetSnapshot snapshot;

    ASSERT_TRUE(state.ReadScreenGrabTarget(snapshot));
    EXPECT_FALSE(snapshot.active);
    EXPECT_EQ(snapshot.processId, 0u);

    state.PublishScreenGrabTarget(4242, static_cast<int32_t>(0x89ABCDEFu), 0x01234567, true);
    ASSERT_TRUE(state.ReadScreenGrabTarget(snapshot));
    EXPECT_TRUE(snapshot.active);
    EXPECT_EQ(snapshot.processId, 4242u);
    EXPECT_EQ(static_cast<uint32_t>(snapshot.adapterLuidLow), 0x89ABCDEFu);
    EXPECT_EQ(snapshot.adapterLuidHigh, 0x01234567);

    state.PublishScreenGrabTarget(0, 0, 0, false);
    ASSERT_TRUE(state.ReadScreenGrabTarget(snapshot));
    EXPECT_FALSE(snapshot.active);
    EXPECT_EQ(snapshot.processId, 0u);
    EXPECT_EQ(snapshot.adapterLuidLow, 0);
    EXPECT_EQ(snapshot.adapterLuidHigh, 0);
}

TEST(CaptureStateTest, ScreenGrabTargetPublicationCannotMasqueradeAsAHookSource) {
    SharedMemoryLayout sharedMemory;
    sharedMemory.SetSourcePid(0);
    sharedMemory.SetLuidSourcePid(0);

    sharedMemory.runtimeState.PublishScreenGrabTarget(4242, 0x11223344, 0x55667788, true);

    EXPECT_EQ(sharedMemory.GetSourcePid(), 0u);
    EXPECT_EQ(sharedMemory.GetLuidSourcePid(), 0u);
    ScreenGrabTargetSnapshot snapshot;
    ASSERT_TRUE(sharedMemory.runtimeState.ReadScreenGrabTarget(snapshot));
    EXPECT_TRUE(snapshot.active);
    EXPECT_EQ(snapshot.processId, 4242u);
}

TEST(RecordingIndicatorPolicyTest, LiveRecordingTakesPrecedenceOverStaleStartIntent) {
    using ce::recording_indicator::SelectState;
    using ce::recording_indicator::State;

    EXPECT_EQ(SelectState(false, false, RecordingStartIntent::Idle), State::Idle);
    EXPECT_EQ(SelectState(false, false, RecordingStartIntent::Video), State::StartingVideo);
    EXPECT_EQ(SelectState(false, false, RecordingStartIntent::AudioOnly), State::StartingAudio);
    EXPECT_EQ(SelectState(true, false, RecordingStartIntent::AudioOnly), State::RecordingVideo);
    EXPECT_EQ(SelectState(true, true, RecordingStartIntent::Video), State::RecordingAudio);
    EXPECT_STREQ(ce::recording_indicator::GetStartingText(State::StartingVideo), "STARTING RECORDING...");
    EXPECT_STREQ(ce::recording_indicator::GetStartingText(State::StartingAudio), "STARTING AUDIO...");
    EXPECT_EQ(SelectState(false, false, RecordingStartIntent::Streaming), State::StartingStream);
    EXPECT_TRUE(ce::recording_indicator::IsStarting(State::StartingStream));
    EXPECT_STREQ(ce::recording_indicator::GetStartingText(State::StartingStream), "STARTING STREAM...");
}

TEST(CaptureStateTest, CaptureRequestAndRecordingVisibilityAreIndependent) {
    CaptureState state;

    EXPECT_FALSE(state.captureRequested.load(std::memory_order_relaxed));
    EXPECT_FALSE(state.isRecording.load(std::memory_order_relaxed));

    state.captureRequested.store(true, std::memory_order_relaxed);
    EXPECT_TRUE(state.captureRequested.load(std::memory_order_relaxed));
    EXPECT_FALSE(state.isRecording.load(std::memory_order_relaxed));

    state.isRecording.store(true, std::memory_order_relaxed);
    EXPECT_TRUE(state.captureRequested.load(std::memory_order_relaxed));
    EXPECT_TRUE(state.isRecording.load(std::memory_order_relaxed));

    state.captureRequested.store(false, std::memory_order_relaxed);
    EXPECT_FALSE(state.captureRequested.load(std::memory_order_relaxed));
    EXPECT_TRUE(state.isRecording.load(std::memory_order_relaxed));
}

TEST(CaptureStateTest, InjectVideoRequestRequiresSessionAndActiveInjectPath) {
    CaptureState state;

    EXPECT_FALSE(state.IsInjectVideoCaptureRequested());

    state.captureRequested.store(true, std::memory_order_release);
    EXPECT_FALSE(state.IsInjectVideoCaptureRequested());

    state.SetRuntimeFlag(kCaptureRuntimeFlagInjectVideoCaptureRequested, true);
    EXPECT_TRUE(state.IsInjectVideoCaptureRequested());

    state.captureRequested.store(false, std::memory_order_release);
    EXPECT_FALSE(state.IsInjectVideoCaptureRequested());
    EXPECT_TRUE(state.HasRuntimeFlag(kCaptureRuntimeFlagInjectVideoCaptureRequested));
}

TEST(CaptureStateTest, WgcDiagnosticsFieldsDefaultToZero) {
    CaptureState state;

    EXPECT_EQ(state.wgcDeliveredFramesPerSec.load(std::memory_order_relaxed), 0u);
    EXPECT_EQ(state.wgcDeliveredMin250Fps.load(std::memory_order_relaxed), 0u);
    EXPECT_EQ(state.wgcDeliveredMin500Fps.load(std::memory_order_relaxed), 0u);
    EXPECT_EQ(state.wgcInputMin250Fps.load(std::memory_order_relaxed), 0u);
    EXPECT_EQ(state.wgcInputMin500Fps.load(std::memory_order_relaxed), 0u);
    EXPECT_EQ(state.wgcSelectionErrorAvgUs.load(std::memory_order_relaxed), 0u);
    EXPECT_EQ(state.wgcSelectionErrorMaxUs.load(std::memory_order_relaxed), 0u);
    EXPECT_EQ(state.wgcSelectionErrorSignedAvgUs.load(std::memory_order_relaxed), 0);
    EXPECT_EQ(state.wgcSelectionEarlyMaxUs.load(std::memory_order_relaxed), 0u);
    EXPECT_EQ(state.wgcSelectionLateMaxUs.load(std::memory_order_relaxed), 0u);
    EXPECT_EQ(state.wgcQueueEmptyTickPermille.load(std::memory_order_relaxed), 0u);
    EXPECT_EQ(state.wgcBufferedAtTickAvgPermille.load(std::memory_order_relaxed), 0u);
    EXPECT_EQ(state.wgcBufferedAtTickMin.load(std::memory_order_relaxed), 0u);
    EXPECT_EQ(state.wgcStarvedTickCount.load(std::memory_order_relaxed), 0u);
    EXPECT_EQ(state.wgcSingleFrameTickCount.load(std::memory_order_relaxed), 0u);
    EXPECT_EQ(state.recordingHealthFlags.load(std::memory_order_relaxed), 0u);
    EXPECT_EQ(state.recordingTimelineDebtMs.load(std::memory_order_relaxed), 0u);
    EXPECT_EQ(state.recordingPeakTimelineDebtMs.load(std::memory_order_relaxed), 0u);
}

TEST(CaptureStateTest, WgcTelemetryFieldsRepresentFreshnessAndReserveCounters) {
    CaptureState state;

    state.wgcQueueEmptyTickPermille.store(375, std::memory_order_relaxed);
    state.wgcStarvedTickCount.store(9, std::memory_order_relaxed);
    state.wgcSingleFrameTickCount.store(15, std::memory_order_relaxed);
    state.wgcSelectionErrorAvgUs.store(2200, std::memory_order_relaxed);
    state.wgcSelectionErrorMaxUs.store(8100, std::memory_order_relaxed);
    state.wgcSelectionErrorSignedAvgUs.store(-1300, std::memory_order_relaxed);
    state.wgcSelectionEarlyMaxUs.store(2700, std::memory_order_relaxed);
    state.wgcSelectionLateMaxUs.store(4500, std::memory_order_relaxed);

    EXPECT_EQ(state.wgcQueueEmptyTickPermille.load(std::memory_order_relaxed), 375u);
    EXPECT_EQ(state.wgcStarvedTickCount.load(std::memory_order_relaxed), 9u);
    EXPECT_EQ(state.wgcSingleFrameTickCount.load(std::memory_order_relaxed), 15u);
    EXPECT_EQ(state.wgcSelectionErrorAvgUs.load(std::memory_order_relaxed), 2200u);
    EXPECT_EQ(state.wgcSelectionErrorMaxUs.load(std::memory_order_relaxed), 8100u);
    EXPECT_EQ(state.wgcSelectionErrorSignedAvgUs.load(std::memory_order_relaxed), -1300);
    EXPECT_EQ(state.wgcSelectionEarlyMaxUs.load(std::memory_order_relaxed), 2700u);
    EXPECT_EQ(state.wgcSelectionLateMaxUs.load(std::memory_order_relaxed), 4500u);
}

TEST(SharedDefsTest, DlssFrameGenerationHelpersClampToSupportedRange) {
    EXPECT_EQ(NormalizeDLSSFGFactor(1), 0);
    EXPECT_EQ(NormalizeDLSSFGFactor(2), 2);
    EXPECT_EQ(NormalizeDLSSFGFactor(4), 4);
    EXPECT_EQ(NormalizeDLSSFGFactor(6), 6);
    EXPECT_EQ(NormalizeDLSSFGFactor(7), 0);

    EXPECT_EQ(DLSSFGMultiplierToGeneratedFrames(0), 0u);
    EXPECT_EQ(DLSSFGMultiplierToGeneratedFrames(2), 1u);
    EXPECT_EQ(DLSSFGMultiplierToGeneratedFrames(4), 3u);
    EXPECT_EQ(DLSSFGMultiplierToGeneratedFrames(6), 5u);

    EXPECT_EQ(StreamlineGeneratedFramesToDLSSFGMultiplier(0), 0);
    EXPECT_EQ(StreamlineGeneratedFramesToDLSSFGMultiplier(1), 2);
    EXPECT_EQ(StreamlineGeneratedFramesToDLSSFGMultiplier(3), 4);
    EXPECT_EQ(StreamlineGeneratedFramesToDLSSFGMultiplier(4), 5);
    EXPECT_EQ(StreamlineGeneratedFramesToDLSSFGMultiplier(5), 6);
    EXPECT_EQ(StreamlineGeneratedFramesToDLSSFGMultiplier(6), 0);
    EXPECT_EQ(StreamlineGeneratedFramesToDLSSFGMultiplier(UINT32_MAX), 0);
}

TEST(SharedDefsTest, NameGeneratorsIncludeExpectedPidFormatting) {
    wchar_t sharedMemName[64]{};
    wchar_t shutdownEventName[64]{};
    wchar_t shmemName[64]{};
    wchar_t hostStoppingEventName[64]{};
    wchar_t injectReactivateEventName[64]{};
    wchar_t vulkanReactivateEventName[64]{};
    wchar_t injectDormantEventName[64]{};
    wchar_t vulkanDormantEventName[64]{};

    GenerateSharedMemName(sharedMemName, std::size(sharedMemName), 0x1234ABCDu);
    GenerateShutdownEventName(shutdownEventName, std::size(shutdownEventName), 0x89ABCDEFu);
    GenerateShmemName(shmemName, std::size(shmemName), 0x00ABCDEFu);
    GenerateInjectHostStoppingEventName(hostStoppingEventName, std::size(hostStoppingEventName));
    GenerateInjectReactivateEventName(injectReactivateEventName, std::size(injectReactivateEventName), 0x1234ABCDu);
    GenerateVulkanReactivateEventName(vulkanReactivateEventName, std::size(vulkanReactivateEventName), 0x1234ABCDu);
    GenerateInjectDormantEventName(injectDormantEventName, std::size(injectDormantEventName), 0x1234ABCDu);
    GenerateVulkanDormantEventName(vulkanDormantEventName, std::size(vulkanDormantEventName), 0x1234ABCDu);

    // Generated names live in the build's session namespace (session_namespace.h).
    EXPECT_EQ(std::wcscmp(sharedMemName, CE_SESSION_NAMESPACE L"SM_95_1234ABCD"), 0);
    EXPECT_EQ(std::wcscmp(SHARED_MEM_DISCOVERY, CE_SESSION_NAMESPACE L"Disc_95"), 0);
    EXPECT_EQ(std::wcscmp(shutdownEventName, CE_SESSION_NAMESPACE L"Shutdown_89ABCDEF"), 0);
    EXPECT_EQ(std::wcscmp(shmemName, CE_SESSION_NAMESPACE L"SHM_00ABCDEF"), 0);
    EXPECT_EQ(std::wcscmp(hostStoppingEventName, CE_SESSION_NAMESPACE L"InjectHostStopping_95"), 0);
    EXPECT_EQ(std::wcscmp(injectReactivateEventName, CE_SESSION_NAMESPACE L"InjectReactivate_95_1234ABCD"), 0);
    EXPECT_EQ(std::wcscmp(vulkanReactivateEventName, CE_SESSION_NAMESPACE L"VulkanReactivate_95_1234ABCD"), 0);
    EXPECT_EQ(std::wcscmp(injectDormantEventName, CE_SESSION_NAMESPACE L"InjectDormant_95_1234ABCD"), 0);
    EXPECT_EQ(std::wcscmp(vulkanDormantEventName, CE_SESSION_NAMESPACE L"VulkanDormant_95_1234ABCD"), 0);
}

// The shipped spellings that games, the Vulkan layer and installed peers open.
TEST(SharedDefsTest, ProductSessionNamesKeepTheirShippedSpelling) {
    EXPECT_STREQ(CE_PRODUCT_SESSION_NAMESPACE L"SM_95_", L"Local\\CE_SM_95_");
    EXPECT_STREQ(CE_PRODUCT_SESSION_NAMESPACE L"Disc_95", L"Local\\CE_Disc_95");
    EXPECT_STREQ(CE_PRODUCT_SESSION_CLAIM_NAME, L"Local\\CaptureEngine_Instance_Mutex");
}

// A CaptureEngine running in this session publishes the shipped names; a test build must never reach them.
TEST(SharedDefsTest, TestBuildsNameSessionObjectsOutsideTheShippedNamespace) {
    wchar_t hostStopping[64]{};
    GenerateInjectHostStoppingEventName(hostStopping, std::size(hostStopping));
    EXPECT_STRNE(SHARED_MEM_DISCOVERY, L"Local\\CE_Disc_95");
    EXPECT_STRNE(hostStopping, L"Local\\CE_InjectHostStopping_95");
    EXPECT_STRNE(CE_SESSION_CLAIM_NAME, CE_PRODUCT_SESSION_CLAIM_NAME);
}

// A consumer has to be able to tell a resolved screen time from the flip-latch
// timestamp a deferred completion carries when the vertical-blank clock cannot
// answer for it; the two have the same shape and the same rate.
TEST(SharedDisplayTimingTest, PublicationCarriesScreenTimeProvenance) {
    SharedDisplayTiming timing;
    timing.Reset(100, 101, DisplayTimingStatus::Starting);

    timing.Publish(1'000'000, 2'000'000, 990'000, /*screenTimeResolved=*/true);
    timing.Publish(1'011'000, 2'001'000, 999'000, /*screenTimeResolved=*/false);

    int64_t screenTimeUs = 0;
    int64_t presentStartTimeUs = 0;
    bool screenTimeResolved = false;
    ASSERT_TRUE(timing.Read(1, screenTimeUs, presentStartTimeUs, screenTimeResolved));
    EXPECT_TRUE(screenTimeResolved);
    ASSERT_TRUE(timing.Read(2, screenTimeUs, presentStartTimeUs, screenTimeResolved));
    EXPECT_FALSE(screenTimeResolved);

    // A publication that says nothing about its timestamp is claiming a screen
    // time, which is what every non-service producer means.
    timing.Publish(1'022'000, 2'002'000);
    ASSERT_TRUE(timing.Read(3, screenTimeUs, presentStartTimeUs, screenTimeResolved));
    EXPECT_TRUE(screenTimeResolved);

    // A new generation must not leave a stale flag behind in a reused slot.
    timing.Reset(100, 101, DisplayTimingStatus::Starting);
    timing.Publish(2'000'000, 3'000'000, 0, /*screenTimeResolved=*/false);
    ASSERT_TRUE(timing.Read(1, screenTimeUs, presentStartTimeUs, screenTimeResolved));
    EXPECT_FALSE(screenTimeResolved);
}

TEST(SharedDisplayTimingTest, RingPublishesInOrderAndResetStartsANewGeneration) {
    SharedDisplayTiming timing;
    timing.Reset(100, 101, DisplayTimingStatus::Starting);
    const uint64_t firstGeneration = timing.publicationGeneration.load(std::memory_order_acquire);

    timing.Publish(1000000, 2000000, 990000);
    timing.Publish(1005000, 2001000, 995000);

    EXPECT_EQ(timing.GetStatus(), DisplayTimingStatus::Active);
    EXPECT_EQ(timing.writeSequence.load(std::memory_order_acquire), 2u);
    int64_t screenTimeUs = 0;
    int64_t presentStartTimeUs = 0;
    ASSERT_TRUE(timing.Read(1, screenTimeUs, presentStartTimeUs));
    EXPECT_EQ(screenTimeUs, 1000000);
    EXPECT_EQ(presentStartTimeUs, 990000);
    ASSERT_TRUE(timing.Read(2, screenTimeUs, presentStartTimeUs));
    EXPECT_EQ(screenTimeUs, 1005000);
    EXPECT_EQ(presentStartTimeUs, 995000);

    timing.Reset(200, 0, DisplayTimingStatus::Starting);
    EXPECT_GT(timing.publicationGeneration.load(std::memory_order_acquire), firstGeneration);
    EXPECT_EQ(timing.writeSequence.load(std::memory_order_acquire), 0u);
    EXPECT_FALSE(timing.Read(1, screenTimeUs, presentStartTimeUs));
    EXPECT_EQ(timing.sourcePid.load(std::memory_order_acquire), 200u);
}

// Producer and consumer are different processes: they must convert the counter
// identically, and must keep doing so on a machine that has been up for a
// while. `ticks * 1'000'000` alone overflows int64 after about ten days at a
// 10 MHz counter, which would make every published timestamp look stale.
TEST(SharedDisplayTimingTest, QpcConversionMatchesTheNaiveFormAndSurvivesLongUptime) {
    constexpr int64_t kFrequency = 10'000'000;

    EXPECT_EQ(DisplayTimingQpcToUs(0, kFrequency), 0);
    EXPECT_EQ(DisplayTimingQpcToUs(-1, kFrequency), 0);
    EXPECT_EQ(DisplayTimingQpcToUs(1000, 0), 0);
    for (const int64_t ticks : {1LL, 9LL, 10LL, 12'345'678LL, 86'400LL * kFrequency}) {
        EXPECT_EQ(DisplayTimingQpcToUs(ticks, kFrequency), (ticks * 1'000'000) / kFrequency) << "ticks=" << ticks;
    }

    // 30 days of uptime: the naive form has overflowed long before here.
    constexpr int64_t kThirtyDayTicks = 30LL * 24 * 3600 * kFrequency;
    EXPECT_EQ(DisplayTimingQpcToUs(kThirtyDayTicks, kFrequency), 30LL * 24 * 3600 * 1'000'000);
    EXPECT_GT(DisplayTimingQpcToUs(kThirtyDayTicks, kFrequency), 0);
}

TEST(SharedDisplayTimingTest, OverwrittenSlotsRejectOldReaderSequences) {
    SharedDisplayTiming timing;
    timing.Reset(100, 0, DisplayTimingStatus::Starting);
    for (std::size_t i = 0; i <= DISPLAY_TIMING_RING_SIZE; ++i)
        timing.Publish(1000000 + static_cast<int64_t>(i), 2000000 + static_cast<int64_t>(i));

    int64_t screenTimeUs = 0;
    EXPECT_FALSE(timing.Read(1, screenTimeUs));
    ASSERT_TRUE(timing.Read(DISPLAY_TIMING_RING_SIZE + 1, screenTimeUs));
    EXPECT_EQ(screenTimeUs, 1000000 + static_cast<int64_t>(DISPLAY_TIMING_RING_SIZE));
}

TEST(DisplayTimingPolicyTest, ExplicitApplicationFrameSuppressesDuplicateSyncCompletion) {
    DisplayFrameTypeState state;
    ObserveDisplayFrameType(state, 1000, 1);

    EXPECT_FALSE(ShouldPublishDisplayCompletion(DisplayCompletionKind::Sync, &state));
    EXPECT_TRUE(ShouldPublishDisplayCompletion(DisplayCompletionKind::Unconditional, &state));
}

TEST(DisplayTimingPolicyTest, GeneratedPayloadPreservesApplicationCompletion) {
    DisplayFrameTypeState state;
    ObserveDisplayFrameType(state, 1000, 50);

    EXPECT_TRUE(ShouldPublishDisplayCompletion(DisplayCompletionKind::Sync, &state));
    EXPECT_TRUE(ShouldPublishDisplayCompletion(DisplayCompletionKind::Immediate, &state));
}

TEST(DisplayTimingPolicyTest, ExplicitApplicationFrameAfterGeneratedFrameSuppressesExtraSync) {
    DisplayFrameTypeState state;
    ObserveDisplayFrameType(state, 1000, 100);
    ObserveDisplayFrameType(state, 1100, 1);

    EXPECT_FALSE(ShouldPublishDisplayCompletion(DisplayCompletionKind::Sync, &state));
}

TEST(DisplayTimingPolicyTest, MissingPayloadRetainsCompletionFallbackAfterWatermark) {
    EXPECT_TRUE(ShouldPublishDisplayCompletion(DisplayCompletionKind::Sync, nullptr));
    DisplayFrameTypeState unseen;
    EXPECT_TRUE(ShouldPublishDisplayCompletion(DisplayCompletionKind::Immediate, &unseen));
}

TEST(DisplayTimingPolicyTest, FullPresentKeyKeepsMultipleInFlightLayerAssociations) {
    using Map = std::unordered_map<DisplayLayerPresentKey, uint64_t, DisplayLayerPresentKeyHash>;
    Map associations;
    const DisplayLayerPresentKey first = {1, 2, 100};
    const DisplayLayerPresentKey second = {1, 2, 101};
    const DisplayLayerPresentKey unrelated = {1, 3, 100};
    associations.emplace(first, 10);
    associations.emplace(second, 11);

    ASSERT_EQ(associations.size(), 2u);
    EXPECT_EQ(associations.at(first), 10u);
    EXPECT_EQ(associations.at(second), 11u);
    EXPECT_EQ(associations.find(unrelated), associations.end());
}

// Measured on a DX11 title: the process emitted 865 runtime presents and 865
// present-marked kernel submissions, from two different threads of that same
// process. An exact-thread-only association produced zero correlations, so the
// whole display-timing stream stayed empty and every overlay fell back.
TEST(DisplayTimingPolicyTest, PresentSubmissionFallsBackToTheProcessOldestPresent) {
    const uint32_t pendingThreadIds[] = {4444, 5555};

    EXPECT_EQ(SelectDisplaySubmissionPresent(pendingThreadIds, 2, 5555), 1u);
    EXPECT_EQ(SelectDisplaySubmissionPresent(pendingThreadIds, 2, 4444), 0u);
    // The runtime worker thread that carries the packet is neither of them.
    EXPECT_EQ(SelectDisplaySubmissionPresent(pendingThreadIds, 2, 9999), 0u);
}

TEST(DisplayTimingPolicyTest, PresentSubmissionWithoutAnOutstandingPresentSelectsNothing) {
    const uint32_t pendingThreadIds[] = {4444};

    EXPECT_EQ(SelectDisplaySubmissionPresent(pendingThreadIds, 0, 4444), kNoPendingDisplayPresent);
    EXPECT_EQ(SelectDisplaySubmissionPresent(nullptr, 1, 4444), kNoPendingDisplayPresent);
}

// The inherited-renderer claim is one 64-bit value so that every reader sees
// the renderer PID and the client PID it was published for as a single
// consistent pair, and so that clearing it is one store that cannot leave a
// half-valid record behind.
TEST(SharedDefsTest, InheritedRendererClaimPacksBothIdentitiesIntoOneValue) {
    const uint64_t claim = ce::inherited_renderer::MakeClaim(12072, 19796);
    EXPECT_EQ(ce::inherited_renderer::RendererPid(claim), 12072u);
    EXPECT_EQ(ce::inherited_renderer::ClientPid(claim), 19796u);

    // An unpublished claim is zero in both halves at once.
    EXPECT_EQ(ce::inherited_renderer::RendererPid(0), 0u);
    EXPECT_EQ(ce::inherited_renderer::ClientPid(0), 0u);
    EXPECT_EQ(ce::inherited_renderer::MakeClaim(0, 0), 0u);

    // Neither half may bleed into the other at the top of the PID range.
    const uint64_t wide = ce::inherited_renderer::MakeClaim(0xFFFFFFFFu, 0x80000001u);
    EXPECT_EQ(ce::inherited_renderer::RendererPid(wide), 0xFFFFFFFFu);
    EXPECT_EQ(ce::inherited_renderer::ClientPid(wide), 0x80000001u);
}

TEST(SharedDefsTest, RendererPidAndRuntimeOverrideProfileHaveIndependentStorage) {
    SharedMemoryLayout sharedMemory;
    sharedMemory.SetSourcePid(41);
    sharedMemory.runtimeState.inheritedRendererClaim.store(ce::inherited_renderer::MakeClaim(42, 41),
                                                           std::memory_order_release);
    std::strcpy(sharedMemory.graphicsConfig.dlssSrDllPath, "C:\\runtime\\sl");
    std::strcpy(sharedMemory.graphicsConfig.dlssRrDllPath, "C:\\runtime\\sl");
    std::strcpy(sharedMemory.graphicsConfig.dlssFgDllPath, "C:\\runtime\\sl");
    std::strcpy(sharedMemory.graphicsConfig.streamlineDllPath, "C:\\runtime\\sl");
    std::strcpy(sharedMemory.graphicsConfig.dlssDebugOverlay, "on");

    EXPECT_EQ(sharedMemory.GetSourcePid(), 41u);
    const uint64_t claim = sharedMemory.runtimeState.inheritedRendererClaim.load(std::memory_order_acquire);
    EXPECT_EQ(ce::inherited_renderer::RendererPid(claim), 42u);
    EXPECT_EQ(ce::inherited_renderer::ClientPid(claim), 41u);
    EXPECT_STREQ(sharedMemory.graphicsConfig.dlssSrDllPath, "C:\\runtime\\sl");
    EXPECT_STREQ(sharedMemory.graphicsConfig.dlssRrDllPath, "C:\\runtime\\sl");
    EXPECT_STREQ(sharedMemory.graphicsConfig.dlssFgDllPath, "C:\\runtime\\sl");
    EXPECT_STREQ(sharedMemory.graphicsConfig.streamlineDllPath, "C:\\runtime\\sl");
    EXPECT_STREQ(sharedMemory.graphicsConfig.dlssDebugOverlay, "on");
}

// Discovery compatibility is judged on the compiled layout, never on build
// identity. The resident Vulkan layer legitimately outlives its host and is
// re-attached by a later CaptureEngine build; gating on the build number
// stranded it silently every time CaptureEngine was rebuilt or updated while a
// Vulkan title was running (session logs/20260818_231619 - no vulkan_layer.log
// at all, because the layer could not even resolve a logs path to complain).
TEST(SharedDefsTest, DiscoveryAcceptsAnyBuildWithAMatchingLayoutSignature) {
    DiscoveryInfo discovery;
    EXPECT_FALSE(ValidateDiscoveryInfo(&discovery));

    discovery.SetInjectPid(1234);
    discovery.SetMagic(DISCOVERY_MAGIC);
    discovery.SetAbiSignature(SHARED_MEMORY_ABI_SIGNATURE);
    EXPECT_TRUE(ValidateDiscoveryInfo(&discovery));

    // A different publishing build with the same layout must still be usable.
    discovery.SetBuildNumber(GetCurrentBuildNumber() ^ 1u);
    EXPECT_TRUE(ValidateDiscoveryInfo(&discovery));
    discovery.SetBuildNumber(GetCurrentBuildNumber());
    EXPECT_TRUE(ValidateDiscoveryInfo(&discovery));

    // A different layout must be rejected even at the same build number.
    discovery.SetAbiSignature(SHARED_MEMORY_ABI_SIGNATURE ^ 1u);
    EXPECT_FALSE(ValidateDiscoveryInfo(&discovery));
    discovery.SetAbiSignature(SHARED_MEMORY_ABI_SIGNATURE);
    EXPECT_TRUE(ValidateDiscoveryInfo(&discovery));

    // An unsigned mapping (host cleared it, or a pre-signature build published
    // it) is never trusted.
    discovery.SetAbiSignature(0);
    EXPECT_FALSE(ValidateDiscoveryInfo(&discovery));

    discovery.SetAbiSignature(SHARED_MEMORY_ABI_SIGNATURE);
    discovery.SetMagic(0);
    EXPECT_FALSE(ValidateDiscoveryInfo(&discovery));
}

// The layer reads this prefix out of a mapping published by a build it knows
// nothing about, so these offsets are a cross-build contract.
TEST(SharedDefsTest, DiscoveryCompatibilityPrefixKeepsStableOffsets) {
    EXPECT_EQ(offsetof(DiscoveryInfo, injectPid), 0u);
    EXPECT_EQ(offsetof(DiscoveryInfo, magic), 4u);
    EXPECT_EQ(offsetof(DiscoveryInfo, buildNumber), 8u);
    EXPECT_EQ(offsetof(DiscoveryInfo, abiSignature), 12u);
}

TEST(SharedDefsTest, DiscoveryProfileTargetIdentityIsAtomicAndClearIsGenerationSafe) {
    DiscoveryInfo discovery;
    EXPECT_EQ(discovery.GetProfileTargetPid(), 0u);
    discovery.SetProfileTargetPid(1234);
    EXPECT_EQ(discovery.GetProfileTargetPid(), 1234u);
    EXPECT_FALSE(discovery.ClearProfileTargetPid(5678));
    EXPECT_EQ(discovery.GetProfileTargetPid(), 1234u);
    EXPECT_TRUE(discovery.ClearProfileTargetPid(1234));
    EXPECT_EQ(discovery.GetProfileTargetPid(), 0u);
}

// A DiscoveryInfo layout change must move the signature, otherwise a reader that
// trusted it would parse the whitelist and logs path at the wrong offsets.
TEST(SharedDefsTest, AbiSignatureCoversDiscoveryLayout) {
    uint32_t withoutDiscovery = 2166136261u;
    withoutDiscovery = MixSharedMemoryAbiValue(withoutDiscovery, SHARED_MEMORY_VERSION);
    EXPECT_NE(SHARED_MEMORY_ABI_SIGNATURE, withoutDiscovery);

    uint32_t rolled = MixSharedMemoryAbiValue(0u, sizeof(DiscoveryInfo));
    EXPECT_NE(rolled, MixSharedMemoryAbiValue(0u, sizeof(DiscoveryInfo) + 4u));
}

// SHARED_MEMORY_VERSION 60 added the DLSS FG driver-settings fields into
// existing SharedGraphicsConfig tail padding with `sizeof` unchanged - only the
// manual version bump caught that, so a future padding-consuming field without
// the bump would have been invisible to the signature and cross-build mixes
// would silently misread. The padding-bearing struct sizes and the late field
// offsets must therefore stay in the mix.
TEST(SharedDefsTest, AbiSignatureMixesThePaddingBearingStructsAndLateFields) {
    const std::string source = ce::test_source::ReadLogicalSource(
        std::filesystem::current_path() / "common" / "ipc" / "shared_defs_detail" / "abi_signature_and_helpers.h");
    ASSERT_FALSE(source.empty());

    const size_t signature = source.find("constexpr uint32_t ComputeSharedMemoryAbiSignature()");
    ASSERT_NE(signature, std::string::npos);
    const size_t signatureEnd = source.find("static constexpr uint32_t SHARED_MEMORY_ABI_SIGNATURE", signature);
    ASSERT_NE(signatureEnd, std::string::npos);
    const std::string body = source.substr(signature, signatureEnd - signature);

    for (const char* component : {"sizeof(SharedGraphicsConfig)",
                                  "sizeof(OverlayConfig)",
                                  "offsetof(OverlayConfig, warnNotRecording)",
                                  "offsetof(SharedGraphicsConfig, dlssFGMode)",
                                  "offsetof(SharedGraphicsConfig, dlssFGFixedCount)",
                                  "offsetof(SharedGraphicsConfig, dlssFGDynamicMax)",
                                  "offsetof(SharedGraphicsConfig, dlssFGTargetFps)",
                                  "offsetof(SharedGraphicsConfig, sharpenMode)",
                                  "offsetof(SharedGraphicsConfig, sharpenColorSpace)",
                                  "offsetof(SharedGraphicsConfig, postProcessDisplayGamma)",
                                  "offsetof(SharedGraphicsConfig, postProcessGammaSource)",
                                  "offsetof(SharedGraphicsConfig, sharpenStrength)",
                                  "offsetof(SharedGraphicsConfig, sharpenIntensity)",
                                  "offsetof(SharedGraphicsConfig, mipBiasMin)",
                                  "offsetof(SharedGraphicsConfig, mipBiasMax)"}) {
        EXPECT_NE(body.find(component), std::string::npos) << component;
    }
}

TEST(SharedDefsTest, CapturePipelinePhaseStringCoversKnownAndUnknownValues) {
    EXPECT_STREQ(CapturePipelinePhaseToString(CapturePipelinePhase::kIdle), "idle");
    EXPECT_STREQ(CapturePipelinePhaseToString(CapturePipelinePhase::kWarmup), "warmup");
    EXPECT_STREQ(CapturePipelinePhaseToString(CapturePipelinePhase::kLive), "live");
    EXPECT_STREQ(CapturePipelinePhaseToString(CapturePipelinePhase::kDrain), "drain");
    EXPECT_STREQ(CapturePipelinePhaseToString(CapturePipelinePhase::kStopping), "stopping");
    EXPECT_STREQ(CapturePipelinePhaseToString(CapturePipelinePhase::kCancelling), "cancelling");
    EXPECT_STREQ(CapturePipelinePhaseToString(999u), "unknown");
}

TEST(SharedDefsTest, RecordingStopCancelsOnlyBeforeLiveOutputExists) {
    using ce::recording_lifecycle::SelectStopTransition;

    EXPECT_EQ(SelectStopTransition(CapturePipelinePhase::kIdle, 0), CapturePipelinePhase::kCancelling);
    EXPECT_EQ(SelectStopTransition(CapturePipelinePhase::kWarmup, 0), CapturePipelinePhase::kCancelling);
    EXPECT_EQ(SelectStopTransition(CapturePipelinePhase::kLive, 0), CapturePipelinePhase::kStopping);
    EXPECT_EQ(SelectStopTransition(CapturePipelinePhase::kWarmup, 1), CapturePipelinePhase::kStopping);
    EXPECT_EQ(SelectStopTransition(CapturePipelinePhase::kDrain, 0), CapturePipelinePhase::kStopping);
    EXPECT_EQ(SelectStopTransition(CapturePipelinePhase::kCancelling, 0), CapturePipelinePhase::kCancelling);
    EXPECT_EQ(SelectStopTransition(CapturePipelinePhase::kStopping, 0), CapturePipelinePhase::kStopping);
}

// Regression (20260927_195021): the controller logged "Recording is live ... 6375 ms" although
// media went live at +5453 ms, because liveness is only polled once per second. The media live
// stamp (same GetTickCount64 clock) is authoritative; implausible stamps fall back honestly.
TEST(SharedDefsTest, RecordingStartupTimingUsesMediaLiveStampNotPollObservation) {
    using ce::recording_lifecycle::ResolveRecordingStartupTiming;

    const auto exact = ResolveRecordingStartupTiming(1000000, 1005453, 1006375);
    EXPECT_TRUE(exact.exact);
    EXPECT_EQ(exact.startupMs, 5453u);
    EXPECT_EQ(exact.observedMs, 6375u);

    // Stamp not yet published (isRecording is set first) -> observation time, flagged inexact.
    const auto noStamp = ResolveRecordingStartupTiming(1000000, 0, 1006375);
    EXPECT_FALSE(noStamp.exact);
    EXPECT_EQ(noStamp.startupMs, 6375u);
    EXPECT_EQ(noStamp.observedMs, 6375u);

    // A stale stamp from before this request, or one after the observation, is never trusted.
    EXPECT_FALSE(ResolveRecordingStartupTiming(1000000, 999999, 1006375).exact);
    EXPECT_FALSE(ResolveRecordingStartupTiming(1000000, 1006376, 1006375).exact);
    EXPECT_EQ(ResolveRecordingStartupTiming(1000000, 999999, 1006375).startupMs, 6375u);

    // Boundaries: live exactly at the request or exactly at the observation are plausible.
    EXPECT_EQ(ResolveRecordingStartupTiming(1000000, 1000000, 1000500).startupMs, 0u);
    EXPECT_EQ(ResolveRecordingStartupTiming(1000000, 1000500, 1000500).startupMs, 500u);

    // No armed request (already consumed) or a clock going backwards reports nothing.
    const auto disarmed = ResolveRecordingStartupTiming(0, 1005453, 1006375);
    EXPECT_FALSE(disarmed.exact);
    EXPECT_EQ(disarmed.startupMs, 0u);
    EXPECT_EQ(disarmed.observedMs, 0u);
    EXPECT_EQ(ResolveRecordingStartupTiming(1000000, 1000000, 999999).observedMs, 0u);
}

TEST(SharedDefsTest, StopAndLiveCommitHaveOneAtomicWinner) {
    std::atomic<uint32_t> phase{static_cast<uint32_t>(CapturePipelinePhase::kIdle)};
    std::atomic<bool> requested{true};

    ASSERT_TRUE(ce::recording_lifecycle::TryArmWarmup(phase, requested));
    requested.store(false, std::memory_order_release);
    EXPECT_EQ(ce::recording_lifecycle::BeginStop(phase, 0), CapturePipelinePhase::kCancelling);
    EXPECT_FALSE(ce::recording_lifecycle::TryCommitLive(phase, requested));
    EXPECT_EQ(static_cast<CapturePipelinePhase>(phase.load()), CapturePipelinePhase::kCancelling);

    phase.store(static_cast<uint32_t>(CapturePipelinePhase::kIdle));
    requested.store(true, std::memory_order_release);
    ASSERT_TRUE(ce::recording_lifecycle::TryArmWarmup(phase, requested));
    ASSERT_TRUE(ce::recording_lifecycle::TryCommitLive(phase, requested));
    requested.store(false, std::memory_order_release);
    EXPECT_EQ(ce::recording_lifecycle::BeginStop(phase, 0), CapturePipelinePhase::kStopping);
}

TEST(SharedDefsTest, OverlayConfigSeqlockPublishesStableSnapshot) {
    SharedMemoryLayout sharedMemory;
    EXPECT_EQ(sharedMemory.overlayConfigSeq.load(std::memory_order_relaxed), 0u);

    sharedMemory.BeginWriteOverlayConfig();
    const uint32_t lockedSeq = sharedMemory.overlayConfigSeq.load(std::memory_order_relaxed);
    EXPECT_EQ(lockedSeq & 1u, 1u);
    sharedMemory.overlayConfig.showOverlay = true;
    sharedMemory.overlayConfig.observerOnly = true;
    sharedMemory.overlayConfig.observerPolicyOnly = true;
    sharedMemory.overlayConfig.observerStartupPresentOnly = true;
    sharedMemory.overlayConfig.showSystemLatency = true;
    sharedMemory.overlayConfig.padding = 18;
    sharedMemory.overlayConfig.scalePercent = 160;
    sharedMemory.EndWriteOverlayConfig();

    const uint32_t publishedSeq = sharedMemory.overlayConfigSeq.load(std::memory_order_relaxed);
    EXPECT_EQ(publishedSeq & 1u, 0u);

    const OverlayConfig snapshot = sharedMemory.ReadOverlayConfig();
    EXPECT_TRUE(snapshot.showOverlay);
    EXPECT_TRUE(snapshot.observerOnly);
    EXPECT_TRUE(snapshot.observerPolicyOnly);
    EXPECT_TRUE(snapshot.observerStartupPresentOnly);
    EXPECT_TRUE(snapshot.showSystemLatency);
    EXPECT_EQ(snapshot.padding, 18);
    EXPECT_EQ(snapshot.scalePercent, 160);
}

TEST(SharedDefsTest, ValidateSharedMemoryRequiresExplicitAbiPublication) {
    SharedMemoryLayout sharedMemory;
    EXPECT_FALSE(ValidateSharedMemory(&sharedMemory));

    sharedMemory.structSize.store(sizeof(SharedMemoryLayout), std::memory_order_relaxed);
    sharedMemory.abiSignature.store(SHARED_MEMORY_ABI_SIGNATURE, std::memory_order_relaxed);
    sharedMemory.SetMagic(SHARED_MEMORY_MAGIC);

    EXPECT_TRUE(ValidateSharedMemory(&sharedMemory));

    sharedMemory.SetMagic(0);
    EXPECT_FALSE(ValidateSharedMemory(&sharedMemory));
    sharedMemory.SetMagic(SHARED_MEMORY_MAGIC);

    sharedMemory.SetVersion(SHARED_MEMORY_VERSION + 1);
    EXPECT_FALSE(ValidateSharedMemory(&sharedMemory));
    sharedMemory.SetVersion(SHARED_MEMORY_VERSION);

    sharedMemory.structSize.store(sizeof(SharedMemoryLayout) - 1, std::memory_order_relaxed);
    EXPECT_FALSE(ValidateSharedMemory(&sharedMemory));
    sharedMemory.structSize.store(sizeof(SharedMemoryLayout), std::memory_order_relaxed);

    sharedMemory.abiSignature.store(SHARED_MEMORY_ABI_SIGNATURE ^ 1u, std::memory_order_relaxed);
    EXPECT_FALSE(ValidateSharedMemory(&sharedMemory));
}

TEST(SharedDefsTest, FrameRingWindowValidationHandlesWrapAndRejectsCorruption) {
    EXPECT_TRUE(IsFrameRingWindowValid(10, 10));
    EXPECT_TRUE(IsFrameRingWindowValid(20, 10));
    EXPECT_TRUE(IsFrameRingWindowValid(5, UINT32_MAX - 4));
    EXPECT_FALSE(IsFrameRingWindowValid(1000, 10));
    EXPECT_FALSE(IsFrameRingWindowValid(0x6C75765Bu, 0x6579616Cu));
}

// A screenshot is of one game. Every hooked game sees the request, and whichever presented next used to answer it.
TEST(ScreenshotRequestTest, OnlyTheGameItIsForAnswers) {
    constexpr uint32_t kGame = 100;
    constexpr uint32_t kOther = 200;
    CaptureState state;
    EXPECT_EQ(state.ScreenshotRequestFor(kGame), 0u);
    EXPECT_FALSE(state.PostScreenshotRequest(0, kGame, "path", "event"));
    EXPECT_FALSE(state.PostScreenshotRequest(1, 0, "path", "event"));
    EXPECT_FALSE(state.PostScreenshotRequest(1, kGame, std::string(sizeof(state.screenshotPath), 'x'), "event"));
    ASSERT_TRUE(state.PostScreenshotRequest(1, kGame, "path", "event"));
    EXPECT_STREQ(state.screenshotPath, "path");
    EXPECT_STREQ(state.screenshotCompletionEventName, "event");

    EXPECT_EQ(state.ScreenshotRequestFor(kOther), 0u);
    EXPECT_FALSE(state.ClaimScreenshotRequest(kOther, 1));
    EXPECT_EQ(state.ScreenshotRequestFor(kGame), 1u);
    EXPECT_FALSE(state.ClaimScreenshotRequest(kGame, 2)) << "a request that has been replaced";
    EXPECT_TRUE(state.ClaimScreenshotRequest(kGame, 1));
    EXPECT_FALSE(state.ClaimScreenshotRequest(kGame, 1)) << "it is being answered";
    EXPECT_EQ(state.ScreenshotRequestFor(kGame), 0u);
}

TEST(ScreenshotRequestTest, TheRendererOfASplitGameAnswersForIt) {
    CaptureState state;
    ASSERT_TRUE(state.PostScreenshotRequest(1, 100, "path", "event"));
    state.PublishVulkanLayerClaim(200, 100);
    // A second Vulkan game takes the global claim; the first game's split renderer remains valid.
    state.PublishVulkanLayerClaim(301, 300);
    EXPECT_EQ(state.ScreenshotRequestFor(200), 1u);
    EXPECT_TRUE(state.ClaimScreenshotRequest(200, 1));
}

TEST(ScreenshotRequestTest, AttachmentScopedRequestRejectsReattachedPid) {
    const auto layout = std::make_unique<SharedMemoryLayout>();
    const SourceClaim first = layout->BeginSource(100);
    ASSERT_TRUE(layout->runtimeState.PostScreenshotRequest(7, first.pid, "path", "event", first.attachment));
    EXPECT_EQ(layout->ScreenshotRequestFor(100), 7u);

    // Same PID reattaches with a new attachment generation (e.g. exit + PID reuse).
    const SourceClaim second = layout->BeginSource(100);
    ASSERT_NE(second.attachment, first.attachment);
    EXPECT_EQ(layout->ScreenshotRequestFor(100), 0u);
    EXPECT_FALSE(layout->ClaimScreenshotRequest(100, 7));
    EXPECT_EQ(layout->runtimeState.screenshotStatus.load(), static_cast<uint32_t>(ScreenshotRequestStatus::Idle));
}

TEST(ScreenshotRequestTest, SourceTransitionCancelsPendingRequestAndPreservesWritingOne) {
    const auto layout = std::make_unique<SharedMemoryLayout>();
    const SourceClaim gameA = layout->BeginSource(100);
    ASSERT_TRUE(layout->runtimeState.PostScreenshotRequest(9, gameA.pid, "path", "Local\\CE_NoSuchEvent",
                                                           gameA.attachment));
    char cancelledEvent[128]{};
    layout->BeginSource(200, cancelledEvent, sizeof(cancelledEvent));
    EXPECT_STREQ(cancelledEvent, "Local\\CE_NoSuchEvent");
    EXPECT_EQ(layout->runtimeState.screenshotRequestId.load(), 0u);
    EXPECT_EQ(layout->runtimeState.screenshotCompletedRequestId.load(), 9u);
    EXPECT_EQ(layout->runtimeState.screenshotStatus.load(), static_cast<uint32_t>(ScreenshotRequestStatus::Failed));
    EXPECT_EQ(layout->runtimeState.screenshotError.load(), static_cast<uint32_t>(ERROR_CANCELLED));

    // A request that game A already moved to Writing must not be cancelled mid-write.
    const SourceClaim gameA2 = layout->BeginSource(100);
    ASSERT_TRUE(layout->runtimeState.PostScreenshotRequest(10, gameA2.pid, "path", "Local\\CE_NoSuchEvent",
                                                           gameA2.attachment));
    ASSERT_TRUE(layout->ClaimScreenshotRequest(gameA2.pid, 10));
    char writingEvent[128]{};
    layout->BeginSource(200, writingEvent, sizeof(writingEvent));
    EXPECT_STREQ(writingEvent, "");
    EXPECT_EQ(layout->runtimeState.screenshotRequestId.load(), 10u);
    EXPECT_EQ(layout->runtimeState.screenshotStatus.load(), static_cast<uint32_t>(ScreenshotRequestStatus::Writing));

    // Withdrawing a same-PID request on reattachment also returns its event name so a waiter without SYNCHRONIZE wakes.
    const SourceClaim gameB = layout->BeginSource(300);
    ASSERT_TRUE(layout->runtimeState.PostScreenshotRequest(11, gameB.pid, "path", "Local\\CE_ReattachEvent",
                                                           gameB.attachment));
    char withdrawnEvent[128]{};
    layout->AttachSource(300, withdrawnEvent, sizeof(withdrawnEvent));
    EXPECT_STREQ(withdrawnEvent, "Local\\CE_ReattachEvent");
    EXPECT_EQ(layout->runtimeState.screenshotStatus.load(), static_cast<uint32_t>(ScreenshotRequestStatus::Idle));
}
