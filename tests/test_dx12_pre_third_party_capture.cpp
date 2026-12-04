#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "hook/d3d12/dx12_pre_third_party_capture_tracking.h"

// Third-party injected overlay capture exclusion (dx12_pre_third_party_capture.h):
// a bounded command-list registry, the active output identity, and the per-frame
// coordination between an overlay's own ExecuteCommandLists submission and CE's
// Present site. The policy decisions themselves are pinned by
// test_third_party_capture_policy; these tests pin that this module feeds them the
// right facts.
namespace {

using ce::dx12_pre_third_party_capture::ApplicationCommandListCache;
using ce::dx12_pre_third_party_capture::CommandListRegistry;
using ce::dx12_pre_third_party_capture::ShouldInspectSubmitForPreThirdPartyCapture;
using ce::dx12_pre_third_party_capture::SubmitInspectionInputs;
using ce::dx12_pre_third_party_capture::TrackingState;
using ce::third_party_capture::EvaluateDemand;
using ce::third_party_capture::FrameCaptureState;
using ce::third_party_capture::PlanPreOverlayTrigger;
using ce::third_party_capture::PlanPresentSite;

int g_listA;
int g_listB;
int g_listGame;
int g_swapChain;
int g_queue;
int g_otherQueue;
int g_reusedList;

// The Present thread and destruction handle these tests record. A connection is either established
// with the Present thread (and matches only it) or recorded without one (and fails closed), and a
// cookie is either registered (and handed out once) or never registered at all.
constexpr uint32_t kPresentThreadId = 4242;
constexpr uint32_t kOverlayRenderThreadId = 5151;
constexpr uint32_t kCookie = 7;

struct FakeSwapChain {
    int references = 1;
    void AddRef() { ++references; }
    void Release() { --references; }
};

// Every gate open: what a below-chain, present-time overlay submission on the
// presenting thread looks like with the exclusion requested and no runtime owning
// the final output.
SubmitInspectionInputs ReadyInputs() {
    SubmitInspectionInputs inputs;
    inputs.demandNeeded = true;
    inputs.belowForeignPresentChain = true;
    inputs.gameFrameSubmitted = true;
    inputs.onPresentThread = true;
    inputs.activeOutputMatchesQueue = true;
    return inputs;
}

}  // namespace

TEST(OverlayCommandListRegistryTest, TracksOnlyWhatAnOverlayModuleCreated) {
    CommandListRegistry registry;
    EXPECT_FALSE(registry.Contains(&g_listGame));
    registry.Note(&g_listA);
    EXPECT_TRUE(registry.Contains(&g_listA));
    EXPECT_FALSE(registry.Contains(&g_listGame));
    EXPECT_EQ(registry.TrackedCount(), 1u);
    // A null list is never tracked and never matches.
    registry.Note(nullptr);
    EXPECT_FALSE(registry.Contains(nullptr));
    EXPECT_EQ(registry.TrackedCount(), 1u);
}

TEST(OverlayCommandListRegistryTest, RenotifyingTheSameListDoesNotConsumeTheBoundedWindow) {
    // Some overlays create one list and reset/submit it every frame; re-noting it must not
    // evict the other tracked lists.
    CommandListRegistry registry;
    registry.Note(&g_listA);
    for (int i = 0; i < 4; ++i)
        registry.Note(&g_listA);
    EXPECT_EQ(registry.TrackedCount(), 1u);
    registry.Note(&g_listB);
    EXPECT_TRUE(registry.Contains(&g_listA));
    EXPECT_TRUE(registry.Contains(&g_listB));
    EXPECT_EQ(registry.TrackedCount(), 2u);
}

TEST(OverlayCommandListRegistryTest, WrapsInsteadOfGrowingPastItsCapacity) {
    CommandListRegistry registry;
    std::vector<int> lists(CommandListRegistry::kCapacity + 8);
    for (int& list : lists)
        registry.Note(&list);
    EXPECT_EQ(registry.TrackedCount(), CommandListRegistry::kCapacity);
    // The oldest entries fell out of the window; the newest are still covered.
    EXPECT_FALSE(registry.Contains(&lists.front()));
    EXPECT_TRUE(registry.Contains(&lists.back()));
}

TEST(OverlayCommandListRegistryTest, ClearForgetsEveryListForANewDevice) {
    CommandListRegistry registry;
    registry.Note(&g_listA);
    registry.Clear();
    EXPECT_FALSE(registry.Contains(&g_listA));
    EXPECT_EQ(registry.TrackedCount(), 0u);
}

TEST(OverlayCommandListRegistryTest, AReusedAddressIsForgotten) {
    CommandListRegistry registry;
    registry.Note(&g_listA);
    registry.Note(&g_listB);
    // A caller that is not an overlay module created a list at g_listA's address: the record
    // belonged to an object that is gone, and keeping it would make the game's own submission look
    // like an overlay batch.
    EXPECT_TRUE(registry.Forget(&g_listA));
    EXPECT_FALSE(registry.Contains(&g_listA));
    EXPECT_TRUE(registry.Contains(&g_listB));
    EXPECT_EQ(registry.TrackedCount(), 1u);
    // Forgetting an address that was never tracked changes nothing.
    EXPECT_FALSE(registry.Forget(&g_listGame));
    EXPECT_FALSE(registry.Forget(nullptr));
    EXPECT_EQ(registry.TrackedCount(), 1u);
    // A reused address that an overlay module creates again is tracked again.
    registry.Note(&g_listA);
    EXPECT_TRUE(registry.Contains(&g_listA));
    EXPECT_EQ(registry.TrackedCount(), 2u);
}

// The lists that tell an overlay forwarding the application's submission from its own (RTSS injected into a running
// game hooks behind CE's entry, 20261203_000959).
TEST(ApplicationCommandListTrackingTest, AListANonOverlayCallerCreatedMarksTheBatchAsTheApplications) {
    // Distinct objects the size of a real command list apart: the cache keys on 16-byte granules.
    struct alignas(64) FakeList {
        int unused;
    };
    static FakeList game;
    static FakeList overlay;
    TrackingState state;
    const void* gameBatch[] = {&game};
    const void* overlayBatch[] = {&overlay};
    const void* mixedBatch[] = {&overlay, &game};
    EXPECT_FALSE(state.BatchHoldsApplicationCommandList(gameBatch, 1));
    state.NoteApplicationCommandList(&game);
    state.NoteOverlayCommandList(&overlay);
    EXPECT_TRUE(state.BatchHoldsApplicationCommandList(gameBatch, 1));
    EXPECT_FALSE(state.BatchHoldsApplicationCommandList(overlayBatch, 1));
    EXPECT_TRUE(state.BatchHoldsApplicationCommandList(mixedBatch, 2));
    EXPECT_FALSE(state.BatchHoldsApplicationCommandList(nullptr, 0));
    // The application keeps its lists across a resize or a device-scoped clear of the overlay lists.
    state.ClearAll();
    EXPECT_TRUE(state.BatchHoldsApplicationCommandList(gameBatch, 1));
    // An overlay that creates its list at the address the application's list had takes the address over, and the
    // reverse evicts the overlay's record.
    state.NoteOverlayCommandList(&game);
    EXPECT_FALSE(state.BatchHoldsApplicationCommandList(gameBatch, 1));
    EXPECT_TRUE(state.IsOverlayCommandListBatch(gameBatch, 1));
    EXPECT_TRUE(state.NoteApplicationCommandList(&game));
    EXPECT_FALSE(state.IsOverlayCommandListBatch(gameBatch, 1));
    EXPECT_TRUE(state.BatchHoldsApplicationCommandList(gameBatch, 1));
}

TEST(ApplicationCommandListTrackingTest, TheCacheStaysBoundedAndKeepsTheNewestList) {
    ApplicationCommandListCache cache;
    std::vector<int64_t> lists(ApplicationCommandListCache::kSlots * 2);
    for (int64_t& list : lists)
        cache.Note(&list);
    const void* newest[] = {&lists.back()};
    EXPECT_TRUE(cache.ContainsAny(newest, 1));
    cache.Forget(&lists.back());
    EXPECT_FALSE(cache.ContainsAny(newest, 1));
}

TEST(OverlayCommandListRegistryTest, ForgettingInsideAFullWindowKeepsTheNextWriteInBounds) {
    CommandListRegistry registry;
    std::vector<int> lists(CommandListRegistry::kCapacity);
    for (int& list : lists)
        registry.Note(&list);
    ASSERT_EQ(registry.TrackedCount(), CommandListRegistry::kCapacity);
    EXPECT_TRUE(registry.Forget(&lists[3]));
    EXPECT_EQ(registry.TrackedCount(), CommandListRegistry::kCapacity - 1);
    EXPECT_FALSE(registry.Contains(&lists[3]));
    // The next notification fills the freed slot instead of overwriting a live entry.
    registry.Note(&g_reusedList);
    EXPECT_EQ(registry.TrackedCount(), CommandListRegistry::kCapacity);
    EXPECT_TRUE(registry.Contains(&g_reusedList));
    EXPECT_TRUE(registry.Contains(&lists.back()));
    EXPECT_FALSE(registry.Contains(&lists[3]));
}

TEST(ActiveOutputTrackingTest, ASwapchainIsOnlyForgottenByItsOwnClear) {
    TrackingState state;
    state.NoteActiveSwapChain(&g_swapChain, &g_queue, kPresentThreadId);
    EXPECT_EQ(state.ActiveSwapChain(), &g_swapChain);
    // A resize of another chain must not drop this one's tracking.
    EXPECT_FALSE(state.ClearActiveSwapChain(&g_otherQueue));
    EXPECT_EQ(state.ActiveSwapChain(), &g_swapChain);
    EXPECT_TRUE(state.ClearActiveSwapChain(&g_swapChain));
    EXPECT_EQ(state.ActiveSwapChain(), nullptr);
    // Clearing an already cleared state reports nothing.
    EXPECT_FALSE(state.ClearActiveSwapChain(nullptr));
}

TEST(ActiveOutputTrackingTest, OnlyTheExactPresentingQueueMatchesTheActiveOutput) {
    TrackingState state;
    // No active output: nothing an overlay submits can be matched.
    EXPECT_FALSE(state.IsActiveOutputQueue(&g_queue));
    state.NoteActiveSwapChain(&g_swapChain, &g_queue, kPresentThreadId);
    EXPECT_TRUE(state.IsActiveOutputQueue(&g_queue));
    // The application's original queue, the current game queue and an auxiliary queue are not the
    // connection ProcessFrame saw presenting, so they never match even when CE knows them.
    EXPECT_FALSE(state.IsActiveOutputQueue(&g_otherQueue));
    EXPECT_FALSE(state.IsActiveOutputQueue(&g_swapChain));
    EXPECT_FALSE(state.IsActiveOutputQueue(nullptr));
    // The next frame's presenting queue replaces the recorded one.
    state.NoteActiveSwapChain(&g_swapChain, &g_otherQueue, kPresentThreadId);
    EXPECT_TRUE(state.IsActiveOutputQueue(&g_otherQueue));
    EXPECT_FALSE(state.IsActiveOutputQueue(&g_queue));
}

TEST(ActiveOutputTrackingTest, AReferenceIsTakenOnlyWhileTheQueueMatches) {
    FakeSwapChain swapChain;
    TrackingState state;
    ASSERT_TRUE(state.NoteActiveSwapChain(&swapChain, &g_queue, kPresentThreadId));
    state.MarkActiveSwapChainWatched(&swapChain, kCookie);
    FakeSwapChain* acquired = state.AcquireActiveSwapChainForQueue<FakeSwapChain>(&g_queue);
    ASSERT_EQ(acquired, &swapChain);
    EXPECT_EQ(swapChain.references, 2);
    acquired->Release();
    EXPECT_EQ(swapChain.references, 1);
    // A queue that does not present this chain gets no reference at all.
    EXPECT_EQ(state.AcquireActiveSwapChainForQueue<FakeSwapChain>(&g_otherQueue), nullptr);
    EXPECT_EQ(swapChain.references, 1);
}

TEST(ActiveOutputTrackingTest, AChainWhoseDestructionIsNotWatchedIsNeverAddRefd) {
    // A chain the application released without a resize leaves its address behind: taking a reference
    // there would be a use-after-free, so the trigger is refused until the destruction callback is
    // registered.
    FakeSwapChain swapChain;
    TrackingState state;
    ASSERT_TRUE(state.NoteActiveSwapChain(&swapChain, &g_queue, kPresentThreadId));
    EXPECT_EQ(state.AcquireActiveSwapChainForQueue<FakeSwapChain>(&g_queue), nullptr);
    EXPECT_EQ(swapChain.references, 1);
    state.MarkActiveSwapChainWatched(&swapChain, kCookie);
    FakeSwapChain* acquired = state.AcquireActiveSwapChainForQueue<FakeSwapChain>(&g_queue);
    ASSERT_EQ(acquired, &swapChain);
    acquired->Release();
}

TEST(ActiveOutputTrackingTest, TheWitnessBelongsToTheChainThatWasWatched) {
    FakeSwapChain swapChain;
    TrackingState state;
    EXPECT_TRUE(state.NoteActiveSwapChain(&swapChain, &g_queue, kPresentThreadId));
    // The same connection is reported once: the caller must not register a second witness.
    EXPECT_FALSE(state.NoteActiveSwapChain(&swapChain, &g_queue, kPresentThreadId));
    state.MarkActiveSwapChainWatched(&swapChain, kCookie);
    ASSERT_TRUE(state.ClearActiveSwapChain(&swapChain));
    // A reused address is a new chain: the old witness no longer applies to it.
    ASSERT_TRUE(state.NoteActiveSwapChain(&swapChain, &g_queue, kPresentThreadId));
    EXPECT_EQ(state.AcquireActiveSwapChainForQueue<FakeSwapChain>(&g_queue), nullptr);
}

TEST(PresentThreadTrackingTest, ThePresentThreadIsRecordedForTheConnection) {
    FakeSwapChain swapChain;
    TrackingState state;
    state.NoteActiveSwapChain(&swapChain, &g_queue, kPresentThreadId);
    EXPECT_EQ(state.PresentThread(), kPresentThreadId);
    EXPECT_TRUE(state.MatchesPresentingThread(kPresentThreadId));
    // A third-party overlay's own render thread submits inside that Present, but it is not the
    // thread the frame is presented on.
    EXPECT_FALSE(state.MatchesPresentingThread(kOverlayRenderThreadId));
    EXPECT_FALSE(state.MatchesPresentingThread(0));
}

// XeFG presents the application's frames from the application's thread and the generated ones from its presenter
// thread, alternately, on one chain: the overlay draws inside either Present (FlowThirdPartyCaptureFG.XeFG*). Only
// the last two presenting threads count, and a new chain starts over.
TEST(PresentThreadTrackingTest, AChainPresentedFromTwoThreadsMatchesBoth) {
    constexpr uint32_t kPresenterThreadId = 0x2222;
    FakeSwapChain swapChain;
    TrackingState state;
    state.NoteActiveSwapChain(&swapChain, &g_queue, kPresentThreadId);
    state.NoteActiveSwapChain(&swapChain, &g_queue, kPresenterThreadId);
    EXPECT_TRUE(state.MatchesPresentingThread(kPresentThreadId));
    EXPECT_TRUE(state.MatchesPresentingThread(kPresenterThreadId));
    EXPECT_FALSE(state.MatchesPresentingThread(kOverlayRenderThreadId));
    state.NoteActiveSwapChain(&swapChain, &g_queue, kPresentThreadId);
    EXPECT_TRUE(state.MatchesPresentingThread(kPresenterThreadId)) << "alternating keeps both";

    FakeSwapChain other;
    state.NoteActiveSwapChain(&other, &g_queue, kPresenterThreadId);
    EXPECT_TRUE(state.MatchesPresentingThread(kPresenterThreadId));
    EXPECT_FALSE(state.MatchesPresentingThread(kPresentThreadId)) << "the previous chain's thread is not this one's";
}

TEST(PresentThreadTrackingTest, AnUnrecordedPresentThreadNeverMatches) {
    // The event-command-list detour reaches this state before any Present recorded it: nothing may
    // match, because an unknown Present thread must never widen the present-time window.
    TrackingState state;
    EXPECT_EQ(state.PresentThread(), 0u);
    EXPECT_FALSE(state.MatchesPresentingThread(kPresentThreadId));
    EXPECT_FALSE(state.MatchesPresentingThread(0));
    // A connection recorded without a thread stays closed, and a device boundary closes it again.
    FakeSwapChain swapChain;
    state.NoteActiveSwapChain(&swapChain, &g_queue, 0);
    EXPECT_FALSE(state.MatchesPresentingThread(0));
    state.NoteActiveSwapChain(&swapChain, &g_queue, kPresentThreadId);
    ASSERT_TRUE(state.MatchesPresentingThread(kPresentThreadId));
    state.ClearAll();
    EXPECT_FALSE(state.MatchesPresentingThread(kPresentThreadId));
}

TEST(PresentThreadTrackingTest, TheSubmitGateRefusesAWorkerThreadAndAnUnknownPresentThread) {
    FakeSwapChain swapChain;
    TrackingState state;
    state.NoteActiveSwapChain(&swapChain, &g_queue, kPresentThreadId);
    // The gate input is exactly what the recorded connection answers for the calling thread, so an
    // unknown Present thread cannot be read as "every thread is the presenting one".
    SubmitInspectionInputs fromKnownThread = ReadyInputs();
    fromKnownThread.onPresentThread = state.MatchesPresentingThread(kPresentThreadId);
    EXPECT_TRUE(ShouldInspectSubmitForPreThirdPartyCapture(fromKnownThread));

    SubmitInspectionInputs fromWorkerThread = ReadyInputs();
    fromWorkerThread.onPresentThread = state.MatchesPresentingThread(kOverlayRenderThreadId);
    EXPECT_FALSE(ShouldInspectSubmitForPreThirdPartyCapture(fromWorkerThread));

    TrackingState neverRecorded;
    SubmitInspectionInputs fromUnknownThread = ReadyInputs();
    fromUnknownThread.onPresentThread = neverRecorded.MatchesPresentingThread(kPresentThreadId);
    EXPECT_FALSE(ShouldInspectSubmitForPreThirdPartyCapture(fromUnknownThread));
}

TEST(DestructionCookieTest, TheCookieIsHandedOutOnceAndOnlyForItsOwnChain) {
    FakeSwapChain swapChain;
    TrackingState state;
    state.NoteActiveSwapChain(&swapChain, &g_queue, kPresentThreadId);
    uint32_t cookie = 0;
    // A chain is watched when its callback is registered: no registration, no handle.
    EXPECT_FALSE(state.TakeDestructionCookie(&swapChain, &cookie));
    state.MarkActiveSwapChainWatched(&swapChain, kCookie);
    // Another chain's record never yields this chain's handle, and neither does a null one.
    EXPECT_FALSE(state.TakeDestructionCookie(&g_swapChain, &cookie));
    EXPECT_FALSE(state.TakeDestructionCookie(nullptr, &cookie));
    EXPECT_FALSE(state.TakeDestructionCookie(&swapChain, nullptr));
    EXPECT_EQ(cookie, 0u);
    ASSERT_TRUE(state.TakeDestructionCookie(&swapChain, &cookie));
    EXPECT_EQ(cookie, kCookie);
    // Unregistering twice would target a handle DXGI has already dropped.
    EXPECT_FALSE(state.TakeDestructionCookie(&swapChain, &cookie));
    EXPECT_EQ(cookie, kCookie);
}

TEST(DestructionCookieTest, ClearsAndDeviceBoundariesDropTheCookie) {
    FakeSwapChain swapChain;
    TrackingState state;
    state.NoteActiveSwapChain(&swapChain, &g_queue, kPresentThreadId);
    state.MarkActiveSwapChainWatched(&swapChain, kCookie);
    ASSERT_TRUE(state.ClearActiveSwapChain(&swapChain));
    uint32_t cookie = 0;
    EXPECT_FALSE(state.TakeDestructionCookie(&swapChain, &cookie));

    state.NoteActiveSwapChain(&swapChain, &g_queue, kPresentThreadId);
    state.MarkActiveSwapChainWatched(&swapChain, kCookie);
    state.ClearAll();
    EXPECT_FALSE(state.TakeDestructionCookie(&swapChain, &cookie));
    // A chain recorded again after a device boundary is a new witness with a new handle.
    state.NoteActiveSwapChain(&swapChain, &g_queue, kPresentThreadId);
    state.MarkActiveSwapChainWatched(&swapChain, kCookie + 1);
    ASSERT_TRUE(state.TakeDestructionCookie(&swapChain, &cookie));
    EXPECT_EQ(cookie, kCookie + 1);
}

TEST(FrameStateCoordinationTest, ASecondOverlayInTheSameFrameNeitherCapturesNorPostProcesses) {
    const auto demand = EvaluateDemand(true, true, false, false, true);
    ASSERT_TRUE(demand.AnyNeeded());
    TrackingState state;
    FrameCaptureState frame = state.FrameState();
    EXPECT_TRUE(PlanPreOverlayTrigger(demand, frame, 0, true, false, false).AnyWork());

    state.NoteVideoCaptured();
    state.NotePostProcessApplied();
    frame = state.FrameState();
    EXPECT_TRUE(frame.preThirdPartyVideoCaptured);
    EXPECT_TRUE(frame.preThirdPartyPostProcessApplied);
    EXPECT_FALSE(PlanPreOverlayTrigger(demand, frame, 0, true, false, false).AnyWork());
}

TEST(FrameStateCoordinationTest, ThePresentSiteSkipsWhatWasAlreadyCaptured) {
    const FrameCaptureState pristine{};
    const auto untouched = PlanPresentSite(true, true, 42, pristine);
    EXPECT_TRUE(untouched.runNormalVideoCapture);
    EXPECT_TRUE(untouched.runNormalScreenshot);
    EXPECT_TRUE(untouched.runNormalPostProcess);

    TrackingState state;
    state.NoteVideoCaptured();
    state.NoteScreenshotCaptured(42);
    state.NotePostProcessApplied();
    const auto captured = PlanPresentSite(true, true, 42, state.FrameState());
    EXPECT_FALSE(captured.runNormalVideoCapture);
    EXPECT_FALSE(captured.runNormalScreenshot);
    EXPECT_FALSE(captured.runNormalPostProcess);
}

TEST(FrameStateCoordinationTest, AScreenshotOfAnotherRequestStillRunsAtThePresentSite) {
    TrackingState state;
    state.NoteScreenshotCaptured(42);
    // Request 42 arrived, was serviced before the overlay drew, and the next request asks for
    // overlay pixels: only the one that was already handled is skipped.
    EXPECT_TRUE(PlanPresentSite(false, true, 43, state.FrameState()).runNormalScreenshot);
    EXPECT_FALSE(PlanPresentSite(false, true, 42, state.FrameState()).runNormalScreenshot);
}

TEST(FrameStateCoordinationTest, ConsumingClosesThePresentUntilTheNextOne) {
    TrackingState state;
    EXPECT_FALSE(state.PresentCaptureCommitted());
    state.NoteThirdPartyOverlayObserved();
    const FrameCaptureState consumed = state.ConsumeFrameState();
    EXPECT_TRUE(consumed.thirdPartyOverlayObserved);
    // The module's copy is clean for the next Present, and this Present's capture decision is closed:
    // a submission that arrives from here on would copy a frame CE already handled.
    EXPECT_FALSE(state.FrameState().thirdPartyOverlayObserved);
    EXPECT_TRUE(state.PresentCaptureCommitted());
    SubmitInspectionInputs inputs = ReadyInputs();
    inputs.presentCaptureCommitted = state.PresentCaptureCommitted();
    EXPECT_FALSE(ShouldInspectSubmitForPreThirdPartyCapture(inputs));
    // The Present boundary reopens it.
    state.ResetFrameState();
    inputs.presentCaptureCommitted = state.PresentCaptureCommitted();
    EXPECT_TRUE(ShouldInspectSubmitForPreThirdPartyCapture(inputs));
}

TEST(FrameStateCoordinationTest, ResetForgetsThePresentAndNotTheOutput) {
    TrackingState state;
    state.NoteActiveSwapChain(&g_swapChain, &g_queue, kPresentThreadId);
    state.NoteVideoCaptured();
    state.ResetFrameState();
    EXPECT_FALSE(state.FrameState().preThirdPartyVideoCaptured);
    EXPECT_TRUE(PlanPresentSite(true, false, 0, state.FrameState()).runNormalVideoCapture);
    // A Present boundary is not a device boundary: the presenting chain stays known.
    EXPECT_EQ(state.ActiveSwapChain(), &g_swapChain);
}

TEST(FrameStateCoordinationTest, ClearAllDropsTheOutputAndTheListsForANewDevice) {
    TrackingState state;
    state.NoteActiveSwapChain(&g_swapChain, &g_queue, kPresentThreadId);
    state.MarkActiveSwapChainWatched(&g_swapChain, kCookie);
    state.NoteOverlayCommandList(&g_listA);
    state.NoteVideoCaptured();
    state.ClearAll();
    EXPECT_EQ(state.ActiveSwapChain(), nullptr);
    EXPECT_EQ(state.TrackedOverlayCommandLists(), 0u);
    EXPECT_FALSE(state.FrameState().preThirdPartyVideoCaptured);
    EXPECT_FALSE(state.IsActiveOutputQueue(&g_queue));
    // The device's chain is gone with its witness: nothing may be AddRef'd from the record.
    EXPECT_EQ(state.AcquireActiveSwapChainForQueue<FakeSwapChain>(&g_queue), nullptr);
}

TEST(SubmitInspectionGateTest, DemandIsCheckedFirstSoAStatusQuoProcessDoesNoWork) {
    SubmitInspectionInputs inputs;
    EXPECT_FALSE(ShouldInspectSubmitForPreThirdPartyCapture(inputs));
    EXPECT_TRUE(ShouldInspectSubmitForPreThirdPartyCapture(ReadyInputs()));
}

TEST(SubmitInspectionGateTest, OnlyTheBelowChainPresentWindowQualifies) {
    // CE above the foreign chain: ProcessFrame already captured before the overlay drew, so a copy
    // here would duplicate the frame.
    SubmitInspectionInputs input = ReadyInputs();
    input.belowForeignPresentChain = false;
    EXPECT_FALSE(ShouldInspectSubmitForPreThirdPartyCapture(input));
    // CE's own swapchain wrapper owns that Present; the submission is not the frame's draw.
    input = ReadyInputs();
    input.inWrapperPresent = true;
    EXPECT_FALSE(ShouldInspectSubmitForPreThirdPartyCapture(input));
    // The overlay drew before the game submitted its frame: the back buffer is not a presented frame.
    input = ReadyInputs();
    input.gameFrameSubmitted = false;
    EXPECT_FALSE(ShouldInspectSubmitForPreThirdPartyCapture(input));
    // An overlay worker thread is not the presenting thread.
    input = ReadyInputs();
    input.onPresentThread = false;
    EXPECT_FALSE(ShouldInspectSubmitForPreThirdPartyCapture(input));
    // This Present's capture decision was already made.
    input = ReadyInputs();
    input.presentCaptureCommitted = true;
    EXPECT_FALSE(ShouldInspectSubmitForPreThirdPartyCapture(input));
}

TEST(SubmitInspectionGateTest, EveryUnsafeWindowRefusesTheTrigger) {
    const SubmitInspectionInputs ready = ReadyInputs();
    SubmitInspectionInputs input = ready;
    input.shuttingDown = true;
    EXPECT_FALSE(ShouldInspectSubmitForPreThirdPartyCapture(input));
    input = ready;
    input.deviceRemoved = true;
    EXPECT_FALSE(ShouldInspectSubmitForPreThirdPartyCapture(input));
    input = ready;
    input.insideOwnOverlayEcl = true;
    EXPECT_FALSE(ShouldInspectSubmitForPreThirdPartyCapture(input));
    input = ready;
    input.insidePostSlOverlayEcl = true;
    EXPECT_FALSE(ShouldInspectSubmitForPreThirdPartyCapture(input));
    // FSR without a callback and an FFX frame the topmost route owns already copied the final output
    // inside the runtime's own batch. (Streamline, DLSS FG, FSR with a callback and XeFG capture at
    // CE's Present site, after the overlay: those hold the clean copy for it instead.)
    input = ready;
    input.runtimeCapturedBeforeOverlays = true;
    EXPECT_FALSE(ShouldInspectSubmitForPreThirdPartyCapture(input));
    // The Present site's focus-loss hold and the swapchain's separate-GPU-work latch keep the
    // back buffer untouched, and they keep it untouched for an overlay's submission too.
    input = ready;
    input.gpuWorkHeldForFocusLoss = true;
    EXPECT_FALSE(ShouldInspectSubmitForPreThirdPartyCapture(input));
    input = ready;
    input.separateGpuWorkBlocked = true;
    EXPECT_FALSE(ShouldInspectSubmitForPreThirdPartyCapture(input));
    // Another queue's submission is not the presenting frame's.
    input = ready;
    input.activeOutputMatchesQueue = false;
    EXPECT_FALSE(ShouldInspectSubmitForPreThirdPartyCapture(input));
}
