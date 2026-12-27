#include <gtest/gtest.h>

#include "hook/d3d12/dx12_overlay_policy/coverage_inheritance.h"
#include "hook/d3d12/dx12_overlay_policy/fsr_layer_order.h"

namespace {

using ce::dx12_overlay_policy::FsrLayerOrder;

// One output from its composition to its Present; the answer is what the composition was told.
bool Output(FsrLayerOrder& order, bool layerDraws) {
    const bool mayWait = order.BeginOutput();
    if (mayWait)
        order.NoteWaiting();
    if (layerDraws)
        order.NoteLayer();
    order.EndOutput();
    return mayWait;
}

TEST(FsrLayerOrderTest, WithoutAnotherOverlayTheCompositionAlwaysDraws) {
    FsrLayerOrder order;
    for (int i = 0; i < 100; ++i)
        EXPECT_FALSE(Output(order, false)) << i;
}

TEST(FsrLayerOrderTest, TheOverlayGoesLastFromTheOutputAfterAnotherOverlayFirstDrew) {
    FsrLayerOrder order;
    EXPECT_FALSE(Output(order, false));
    EXPECT_FALSE(Output(order, true)) << "the layer had not drawn yet when this output was composed";
    for (int i = 0; i < 100; ++i)
        EXPECT_TRUE(Output(order, true)) << i;
}

TEST(FsrLayerOrderTest, TheVeryFirstOutputNeverWaits) {
    FsrLayerOrder order;
    EXPECT_FALSE(Output(order, true));
    EXPECT_TRUE(Output(order, true));
}

// A layer drawing on every second or eighth output must not make the overlay change places with it.
TEST(FsrLayerOrderTest, ALayerThatSkipsOutputsKeepsTheOverlayLast) {
    for (const int every : {2, 3, 8, static_cast<int>(FsrLayerOrder::kQuietOutputs)}) {
        FsrLayerOrder order;
        Output(order, true);
        for (int i = 1; i < 200; ++i)
            EXPECT_TRUE(Output(order, i % every == 0)) << "every " << every << " output " << i;
    }
}

TEST(FsrLayerOrderTest, TheOverlayReturnsToTheCompositionOnceTheLayerStopped) {
    FsrLayerOrder order;
    Output(order, true);
    uint32_t waited = 0;
    while (waited < 1000 && Output(order, false))
        ++waited;
    EXPECT_EQ(waited, FsrLayerOrder::kQuietOutputs);
    EXPECT_FALSE(Output(order, false));
}

// AMD composing ahead: the first output of the pair has not been presented when the second is composed.
TEST(FsrLayerOrderTest, OutputsComposedBeforeThePreviousPresentNeverWait) {
    FsrLayerOrder order;
    for (int i = 0; i < 20; ++i) {
        EXPECT_FALSE(order.BeginOutput()) << i;
        order.NoteLayer();
        EXPECT_FALSE(order.BeginOutput()) << i;
        order.NoteLayer();
        order.EndOutput();
        order.EndOutput();
    }
    EXPECT_FALSE(order.LostOutput());
}

TEST(FsrLayerOrderTest, APresentWithoutACompositionHasToBeFollowedByAnOrderedOutput) {
    FsrLayerOrder order;
    Output(order, true);
    order.EndOutput();
    EXPECT_FALSE(Output(order, true));
    EXPECT_TRUE(Output(order, true));
}

// Never flicker: one output shown without its overlay ends the waiting, whatever the outputs do afterwards.
TEST(FsrLayerOrderTest, OneLostOverlayEndsTheWaitingForGood) {
    FsrLayerOrder order;
    Output(order, true);
    ASSERT_TRUE(order.BeginOutput());
    order.NoteWaiting();
    EXPECT_FALSE(order.BeginOutput()) << "the Present of the waiting output never came";
    EXPECT_TRUE(order.LostOutput());
    order.EndOutput();
    for (int i = 0; i < 100; ++i)
        EXPECT_FALSE(Output(order, true)) << i;
}

TEST(FsrLayerOrderTest, AnOverlayDrawnByTheCompositionIsNotLostWithItsPresent) {
    FsrLayerOrder order;
    Output(order, true);
    ASSERT_TRUE(order.BeginOutput());
    // The composition drew after all (nothing could be prepared): its Present may go unseen without harm.
    EXPECT_FALSE(order.BeginOutput());
    EXPECT_FALSE(order.LostOutput());
    order.EndOutput();
    EXPECT_FALSE(order.LostOutput());
}

// Frame generation resumed or paused: the runtime presents from another thread for a while.
TEST(FsrLayerOrderTest, AfterAnAbandonedOutputTheNextOneHasToBeObservedAgain) {
    FsrLayerOrder order;
    order.BeginOutput();
    order.NoteLayer();
    order.EndOutput();
    order.AbandonOutput();
    EXPECT_FALSE(order.Open());
    EXPECT_FALSE(order.LostOutput()) << "nothing waited";
    EXPECT_FALSE(order.BeginOutput());
    order.NoteLayer();
    order.EndOutput();
    EXPECT_TRUE(order.BeginOutput());
    order.NoteWaiting();
    order.AbandonOutput();
    EXPECT_TRUE(order.LostOutput()) << "its overlay waited for a Present that never came";
    EXPECT_FALSE(order.BeginOutput());
}

TEST(FsrLayerOrderTest, SubmissionsBetweenOutputsAreNotLayers) {
    FsrLayerOrder order;
    for (int i = 0; i < 20; ++i) {
        order.NoteLayer();
        EXPECT_FALSE(Output(order, false)) << i;
        order.NoteLayer();
    }
}

TEST(FsrRecordingCopyTest, ThePictureTheRecordingAsksForDecidesWhereItIsCopied) {
    using ce::dx12_overlay_policy::FsrRecordingCopy;
    using ce::dx12_overlay_policy::PlanFsrRecordingCopy;
    for (const bool excludesLayers : {false, true}) {
        for (const bool includesOverlay : {false, true})
            EXPECT_EQ(PlanFsrRecordingCopy(false, excludesLayers, includesOverlay), FsrRecordingCopy::kWithComposition);
    }
    EXPECT_EQ(PlanFsrRecordingCopy(true, false, true), FsrRecordingCopy::kAtPresent);
    EXPECT_EQ(PlanFsrRecordingCopy(true, false, false), FsrRecordingCopy::kAtPresent);
    EXPECT_EQ(PlanFsrRecordingCopy(true, true, false), FsrRecordingCopy::kWithComposition);
    EXPECT_EQ(PlanFsrRecordingCopy(true, true, true), FsrRecordingCopy::kWithCompositionPainted);
}

// The overlay drawn at the Present covers that Present's output, and only that Present.
TEST(FFXCallbackOutputCoverageTest, AnOverlayDrawnAtThePresentCoversItsOutputOnce) {
    ce::dx12_overlay_policy::FFXCallbackOutputCoverage coverage;
    coverage.BeginPresent();
    EXPECT_FALSE(coverage.Covers(0x1000));
    coverage.CoverPresent(0x1000);
    EXPECT_TRUE(coverage.Covers(0x1000));
    EXPECT_FALSE(coverage.Covers(0x2000));
    coverage.EndPresent();
    EXPECT_FALSE(coverage.Covers(0x1000));
    coverage.BeginPresent();
    EXPECT_FALSE(coverage.Covers(0x1000));
}

}  // namespace
