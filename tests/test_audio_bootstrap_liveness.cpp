// Track bootstrap, pending epoch-reset, and shared startup-rebase liveness policies,
// split out of test_audio_sync_utils.cpp to stay under the source-size ceiling.

#include "test_audio_sync_utils_shared.h"

// Regression for session 20261206_123813 r0003 & r0005: a co-mixed app source (Brave.exe)
// delivered 708/818 post-start samples (< 1200 priming threshold), then hit ordered EOS and
// requested a generation-2 epoch reset before Track 1 finished bootstrap. Bootstrap waited
// forever for the closed epoch to reach 1200 samples while Pull never drained the 708-sample
// tail needed to acknowledge epoch 2, freezing the sibling game source (Fortnite) at cursor 0
// until stop force-drain trimmed ~13 minutes of audio.
TEST(AudioSyncUtilsTest, ClosedAppRouteWithShortTailDoesNotDeadlockTrackBootstrap) {
    constexpr size_t kRequiredRealSamples = 1200;
    constexpr size_t kShortTailSamples = 708;
    constexpr int64_t kTargetSamples = 400;

    // A live source with only 708 samples still waits for its 25 ms startup cushion.
    EXPECT_FALSE(ce::audio::IsSourceStartupPrimed(false, true, true, false, false));
    EXPECT_FALSE(ce::audio::IsSourceBootstrapReady(false, true, false, true, kShortTailSamples, kRequiredRealSamples,
                                                   false, false));

    // Once ordered EOS or a pending epoch reset closes the epoch, no more samples can enter
    // this epoch; it must never block priming, bootstrap readiness, or timeline coverage.
    EXPECT_TRUE(ce::audio::IsSourceStartupPrimed(false, true, true, false, true));
    EXPECT_TRUE(ce::audio::IsSourceBootstrapReady(false, true, false, true, kShortTailSamples, kRequiredRealSamples,
                                                  false, true));
    EXPECT_TRUE(ce::audio::IsSourceBootstrapTimelineReady(
        /*sourceBootstrapComplete*/ false, /*optionalUnstartedSource*/ false, /*sourceReady*/ true,
        /*packetlessSilenceReady*/ false, /*bufferedTimelineSamples*/ kShortTailSamples,
        /*targetTimelineSamples*/ kTargetSamples, /*sourceEpochClosed*/ true));

    // Even when targetSamples advances past the finite tail (e.g. 1863 samples buffered while
    // a sibling source takes 50 ms = 2400 samples to prime), the closed epoch stays ready.
    EXPECT_FALSE(ce::audio::IsSourceBootstrapTimelineReady(false, false, true, false, 1863, 2400, false));
    EXPECT_TRUE(ce::audio::IsSourceBootstrapTimelineReady(false, false, true, false, 1863, 2400, true));
}

TEST(AudioSyncUtilsTest, PendingEpochResetUnblocksBootstrapLivePullAndFinalCatchup) {
    EXPECT_FALSE(ce::audio::IsAudioSourceEpochResetPending(0, 0));
    EXPECT_FALSE(ce::audio::IsAudioSourceEpochResetPending(2, 2));
    EXPECT_TRUE(ce::audio::IsAudioSourceEpochResetPending(2, 0));
    EXPECT_TRUE(ce::audio::IsAudioSourceEpochResetPending(3, 2));

    // Non-app and app sources alike cannot receive new samples while an epoch reset is pending:
    // the pull side must drain the remaining partial tail without deferring or holding.
    EXPECT_TRUE(ce::audio::ShouldTreatClosedEpochSourceAsSilence(true, true, true));
    EXPECT_FALSE(ce::audio::ShouldTreatClosedEpochSourceAsSilence(false, true, true));
    EXPECT_FALSE(ce::audio::ShouldTreatClosedEpochSourceAsSilence(true, false, true));
    EXPECT_FALSE(ce::audio::ShouldTreatClosedEpochSourceAsSilence(true, true, false));

    const bool closedEpochMaySilence = ce::audio::ShouldTreatClosedEpochSourceAsSilence(true, true, true);
    EXPECT_FALSE(ce::audio::ShouldDeferCfrAudioPullForSourceBuffer(true, false, false, closedEpochMaySilence, 400,
                                                                   200));
    EXPECT_FALSE(ce::audio::ShouldHoldCfrAudioPullForLateLiveSource(
        /*isCfrRecording*/ true, /*forceDrain*/ false, /*sourceTimelineValid*/ true, /*sourceBootstrapComplete*/ true,
        /*sourceCaptureActive*/ false, /*sourceRecentlyDeliveredRealPackets*/ true, /*requestedSamples*/ 400,
        /*bufferedTimelineSamples*/ 200, /*reservoirExtraMs*/ 0));
    EXPECT_FALSE(ce::audio::ShouldWaitForFinalCfrSourceCatchup(true, true, false, closedEpochMaySilence, 400, 200));
}

TEST(AudioSyncUtilsTest, StalledLiveBootstrapSourceReleasesAfterBoundedWindow) {
    constexpr int64_t kMaxWaitSamples = (ce::audio::kMaxCfrBootstrapWaitMs * 48000) / 1000;
    EXPECT_FALSE(ce::audio::ShouldReleaseStalledBootstrapSource(true, false, kMaxWaitSamples - 1, kMaxWaitSamples));
    EXPECT_TRUE(ce::audio::ShouldReleaseStalledBootstrapSource(true, false, kMaxWaitSamples, kMaxWaitSamples));
    EXPECT_FALSE(ce::audio::ShouldReleaseStalledBootstrapSource(false, false, kMaxWaitSamples, kMaxWaitSamples));
    EXPECT_FALSE(ce::audio::ShouldReleaseStalledBootstrapSource(true, true, kMaxWaitSamples, kMaxWaitSamples));
    EXPECT_FALSE(ce::audio::ShouldReleaseStalledBootstrapSource(true, false, kMaxWaitSamples, 0));

    // An app source that saw pre-start packets but never delivered a post-start packet blocks
    // optionality only while bootstrap is still pending; once bootstrap settles it becomes
    // optional until a real post-start packet arrives and live-joins.
    EXPECT_FALSE(ce::audio::IsOptionalUnstartedAppAudioSource(true, false, true, false));
    EXPECT_TRUE(ce::audio::IsOptionalUnstartedAppAudioSource(true, false, true, true));
    EXPECT_FALSE(ce::audio::IsOptionalUnstartedAppAudioSource(true, true, true, true));
}

TEST(AudioSyncUtilsTest, SharedStartupRebaseExcludesClosedEpochsAndBoundsAbsentWait) {
    EXPECT_TRUE(ce::audio::ShouldSourceParticipateInSharedStartupRebase(true, true, true, false, false));
    EXPECT_FALSE(ce::audio::ShouldSourceParticipateInSharedStartupRebase(true, true, true, false, true));
    EXPECT_FALSE(ce::audio::ShouldSourceParticipateInSharedStartupRebase(true, true, true, true, false));
    EXPECT_FALSE(ce::audio::ShouldSourceParticipateInSharedStartupRebase(false, true, true, false, false));

    EXPECT_FALSE(ce::audio::ShouldBypassAbsentSharedStartupRebaseParticipants(false, 2, 2, 0));
    EXPECT_FALSE(ce::audio::ShouldBypassAbsentSharedStartupRebaseParticipants(false, 1, 2, 249));
    EXPECT_TRUE(ce::audio::ShouldBypassAbsentSharedStartupRebaseParticipants(false, 1, 2, 250));
    EXPECT_FALSE(ce::audio::ShouldBypassAbsentSharedStartupRebaseParticipants(false, 0, 2, 250));
    EXPECT_TRUE(ce::audio::ShouldBypassAbsentSharedStartupRebaseParticipants(true, 0, 2, 0));
}
