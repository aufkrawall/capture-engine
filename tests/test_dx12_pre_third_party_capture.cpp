#include <gtest/gtest.h>

#include <filesystem>
#include <string>
#include <vector>

#include "hook/d3d12/dx12_pre_third_party_capture_tracking.h"
#include "source_fragment_reader.h"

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

size_t CountOccurrences(const std::string& haystack, const std::string& needle) {
    if (needle.empty())
        return 0;
    size_t count = 0;
    for (size_t at = haystack.find(needle); at != std::string::npos; at = haystack.find(needle, at + needle.size()))
        ++count;
    return count;
}

std::string ReadHookSource(const char* name) {
    namespace fs = std::filesystem;
    return ce::test_source::ReadFile(fs::current_path() / "hook" / "d3d12" / name);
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

TEST(PreThirdPartyCaptureWiringTest, TheEclDetourAsksBeforeForwardingTheOverlaySubmission) {
    const std::string ecl = ReadHookSource("dx12_hook_ecl.cpp");
    ASSERT_FALSE(ecl.empty());
    // FSR with a present callback forwards every submission transparently: it asks there first, while the
    // exclusion is configured (FlowThirdPartyCaptureFG.FSRWithAPresentCallback*).
    const size_t transparent = ecl.find("if (ce::dx12_pre_third_party_capture::ExclusionConfigured()) {");
    ASSERT_NE(transparent, std::string::npos);
    const size_t transparentAsk = ecl.find("MaybeCaptureBeforeThirdPartyOverlayECL(", transparent);
    const size_t transparentForward = ecl.find("ce::dx12_ecl_forward::TransparentNativeFSRCallback(pThis", transparent);
    ASSERT_NE(transparentAsk, std::string::npos);
    ASSERT_NE(transparentForward, std::string::npos);
    EXPECT_LT(transparentAsk, transparentForward);
    const size_t ask = ecl.find("MaybeCaptureBeforeThirdPartyOverlayECL(", transparentForward);
    ASSERT_NE(ask, std::string::npos);
    // It must carry the detour's own return address and what the detour already proved about the
    // caller, and it must run before the forward whose submission draws the overlay.
    const size_t forward = ecl.find("original(pThis, NumCommandLists, ppCommandLists);", ask);
    ASSERT_NE(forward, std::string::npos);
    const std::string call = ecl.substr(ask, forward - ask);
    EXPECT_NE(call.find("CE_RETURN_ADDRESS()"), std::string::npos);
    EXPECT_NE(call.find("callerFromThirdPartyOverlay"), std::string::npos);
    EXPECT_NE(call.find("original,"), std::string::npos);
}

TEST(PreThirdPartyCaptureWiringTest, AbsentAConfigurationBothVariantsKeepTheirPublishedDefault) {
    const std::string observer = ReadHookSource("dx12_hook_observer.cpp");
    ASSERT_FALSE(observer.empty());
    // A value-initialized OverlayConfig would request the exclusion by accident, so the
    // no-shared-memory default has to be spelled out.
    const size_t begin = observer.find("GetActiveDX12OverlayConfig(SharedMemoryLayout* shm)");
    ASSERT_NE(begin, std::string::npos);
    const size_t end = observer.find("\n}\n", begin);
    ASSERT_NE(end, std::string::npos);
    const std::string body = observer.substr(begin, end - begin);
    EXPECT_NE(body.find("cfg.captureIncludeThirdPartyOverlays = true;"), std::string::npos);
    EXPECT_NE(body.find("cfg.screenshotIncludeThirdPartyOverlays = true;"), std::string::npos);
}

TEST(PreThirdPartyCaptureWiringTest, TheDetourStopsOnOneRelaxedLoadBeforeAnyConfigurationRead) {
    const std::string source = ReadHookSource("dx12_pre_third_party_capture.cpp");
    ASSERT_FALSE(source.empty());
    const size_t trigger = source.find("void MaybeCaptureBeforeThirdPartyOverlayECL(");
    ASSERT_NE(trigger, std::string::npos);
    const size_t fastPath = source.find("if (!g_ExclusionConfigured.load(std::memory_order_relaxed))", trigger);
    ASSERT_NE(fastPath, std::string::npos);
    // The latch is read before shared memory, the pending screenshot request and the configuration,
    // so a status-quo process (both flags `true`) never touches any of them.
    const size_t sharedMem = source.find("GetSharedMem()", trigger);
    ASSERT_NE(sharedMem, std::string::npos);
    EXPECT_LT(fastPath, sharedMem);
    EXPECT_LT(fastPath, source.find("GetPendingScreenshotRequestId(", trigger));
    EXPECT_LT(fastPath, source.find("GetActiveDX12OverlayConfig(", trigger));
    // Published once per frame from the one place that reads OverlayConfig.
    const std::string session = ReadHookSource("dx12_hook_process_session_stage4_sync_focus_hold.cpp");
    ASSERT_FALSE(session.empty());
    const size_t publish = session.find("NoteExclusionConfigured(");
    ASSERT_NE(publish, std::string::npos);
    EXPECT_LT(session.find("captureOverlayCfg = GetActiveDX12OverlayConfig("), publish);
    EXPECT_NE(session.substr(publish, 220).find("!captureOverlayCfg.captureIncludeThirdPartyOverlays"), std::string::npos);
    EXPECT_NE(session.substr(publish, 220).find("!captureOverlayCfg.screenshotIncludeThirdPartyOverlays"),
              std::string::npos);
}

TEST(PreThirdPartyCaptureWiringTest, EveryCallerClassificationIsQualified) {
    // IsThirdPartyOverlayCallerForCaptureExclusion lives in ce::overlay_compat, not in this module's
    // namespace: an unqualified call does not compile.
    const std::string source = ReadHookSource("dx12_pre_third_party_capture.cpp");
    ASSERT_FALSE(source.empty());
    const std::string qualified = "ce::overlay_compat::IsThirdPartyOverlayCallerForCaptureExclusion(";
    const std::string bare = "IsThirdPartyOverlayCallerForCaptureExclusion(";
    EXPECT_EQ(CountOccurrences(source, bare), CountOccurrences(source, qualified));
    EXPECT_GT(CountOccurrences(source, qualified), 0u);
    // The reuse rule lives beside the classification: a non-overlay caller must evict the address.
    EXPECT_NE(source.find("NoteNonOverlayCommandListCreated(created);"), std::string::npos);
}

TEST(PreThirdPartyCaptureWiringTest, TheGateAsksForTheBelowChainPresentWindowAndTheGpuHolds) {
    const std::string source = ReadHookSource("dx12_pre_third_party_capture.cpp");
    ASSERT_FALSE(source.empty());
    // Injection order: CE must be below a foreign chain and outside its own wrapper Present.
    EXPECT_NE(source.find("DXGIShared::IsPresentInterceptedBelowForeignChain()"), std::string::npos);
    EXPECT_NE(source.find("inputs.inWrapperPresent = IsInWrapperPresent();"), std::string::npos);
    // Present-time facts: the game's frame is already submitted and this is the presenting thread.
    EXPECT_NE(source.find("dx12_hook_g_CommandListsExecutedThisFrame.load(std::memory_order_relaxed) > 0"),
              std::string::npos);
    // A frame generation runtime's presenter thread submits and presents its own outputs.
    EXPECT_NE(source.find("t_submissionsSincePresent > 0;"), std::string::npos);
    EXPECT_NE(source.find("inputs.onPresentThread = g_tracking.MatchesPresentingThread(GetCurrentThreadId());"),
              std::string::npos);
    // Present-site GPU safety holds and the runtime-owned final-output routes. The overlay's own
    // separate-work latch decides which route draws CE's overlay, not whether a capture copy may run.
    EXPECT_NE(source.find("inputs.separateGpuWorkBlocked = ShouldQuiesceCESideEffectsForProtectedOfficialFFXStartup();"),
              std::string::npos);
    EXPECT_EQ(source.find("ShouldSkipSeparateOverlayGpuWorkForCurrentSwapchain("), std::string::npos);
    EXPECT_NE(source.find("g_FocusLossBackbufferWorkHeld.load(std::memory_order_relaxed)"), std::string::npos);
    EXPECT_NE(source.find("DX12_ShouldUseStreamlineFinalOutputCapture()"), std::string::npos);
    EXPECT_NE(source.find("DX12_IsNativeFSRInternalNoCallbackCompositionActive()"), std::string::npos);
    EXPECT_NE(source.find("DX12_IsFFXComposingFrameOwnedByTopmost()"), std::string::npos);
    // The focus-loss latch is published where the Present site decides the hold.
    const std::string session = ReadHookSource("dx12_hook_process_session_stage4_sync_focus_hold.cpp");
    const size_t hold = session.find("holdFocusLossBackbufferWork = pendingFocusLossBackbufferWorkHold ||");
    ASSERT_NE(hold, std::string::npos);
    EXPECT_NE(session.find("NoteFocusLossBackbufferWorkHeld(holdFocusLossBackbufferWork);", hold), std::string::npos);
}

TEST(PreThirdPartyCaptureWiringTest, TheActiveChainIsWatchedForDestructionBeforeAnyReference) {
    const std::string source = ReadHookSource("dx12_pre_third_party_capture.cpp");
    ASSERT_FALSE(source.empty());
    // A destruction callback, not a probe: DXGI tells this module when the chain is gone. The handle
    // has to be the real IID_ID3DDestructionNotifier that d3dcommon.h declares
    // ({A06EB39A-50DA-425B-8C31-4EECD6C270F3}) - any other value fails the QueryInterface and the
    // exclusion is silently withheld forever.
    const std::string notifierGuid =
        "0xa06eb39a, 0x50da, 0x425b, {0x8c, 0x31, 0x4e, 0xec, 0xd6, 0xc2, 0x70, 0xf3}";
    const size_t guid = source.find(notifierGuid);
    ASSERT_NE(guid, std::string::npos) << "kDestructionNotifierGuid must be IID_ID3DDestructionNotifier";
    EXPECT_EQ(source.find("0xa05c8c18"), std::string::npos)
        << "the placeholder IID is not ID3DDestructionNotifier: the callback would never register";
    EXPECT_NE(source.find("RegisterDestructionCallback", guid), std::string::npos);
    const size_t watch = source.find("if (g_tracking.NoteActiveSwapChain(swapChain, queue, GetCurrentThreadId())) {");
    ASSERT_NE(watch, std::string::npos);
    // Registered once per chain, from the note that saw it for the first time.
    EXPECT_NE(source.find("WatchActiveSwapChainDestruction(swapChain);", watch), std::string::npos);
    // Only a watched chain may be AddRef'd, and only through the tracking state's helper.
    const std::string tracking = ReadHookSource("dx12_pre_third_party_capture_tracking.h");
    ASSERT_FALSE(tracking.empty());
    EXPECT_NE(tracking.find("if (!watchRegistered_ || !IsActiveOutputQueueLocked(queue))"), std::string::npos);
    EXPECT_NE(tracking.find("swapChain->AddRef();"), std::string::npos);
}

TEST(PreThirdPartyCaptureWiringTest, TheDestructionCallbackIsUnregisteredBeforeTheRecordGoes) {
    const std::string source = ReadHookSource("dx12_pre_third_party_capture.cpp");
    ASSERT_FALSE(source.empty());
    // The registered handle is kept, or it could never be removed again.
    EXPECT_NE(source.find("g_tracking.MarkActiveSwapChainWatched(swapChain, static_cast<uint32_t>(cookie));"),
              std::string::npos);

    // The remover takes the cookie out of the state and only then touches DXGI: the QueryInterface,
    // the unregister and the Release must run with no tracking lock held, or a re-entrant DXGI drop
    // deadlocks the Present thread.
    const size_t remover = source.find("void UnregisterActiveSwapChainWitness() {");
    ASSERT_NE(remover, std::string::npos);
    const size_t removerEnd = source.find("\n}\n", remover);
    ASSERT_NE(removerEnd, std::string::npos);
    const std::string body = source.substr(remover, removerEnd - remover);
    EXPECT_NE(body.find("g_tracking.TakeDestructionCookie(chain, &cookie)"), std::string::npos);
    EXPECT_NE(body.find("notifier->UnregisterDestructionCallback(cookie);"), std::string::npos);
    EXPECT_NE(body.find("notifier->Release();"), std::string::npos);
    EXPECT_EQ(body.find("lock_guard"), std::string::npos);
    EXPECT_EQ(body.find("g_tracking.mutex_"), std::string::npos);

    // A caller-driven clear (a resize) and the hook's own shutdown unregister; the destruction
    // callback itself passes the chain's identity and must only ever clear the record.
    const size_t clear = source.find("void ClearActiveSwapChain(IDXGISwapChain* swapChain) {");
    ASSERT_NE(clear, std::string::npos);
    const size_t unregisterInClear = source.find("UnregisterActiveSwapChainWitness();", clear);
    const size_t clearCall = source.find("g_tracking.ClearActiveSwapChain(swapChain)", clear);
    ASSERT_NE(unregisterInClear, std::string::npos);
    ASSERT_NE(clearCall, std::string::npos);
    EXPECT_LT(unregisterInClear, clearCall);
    const size_t shutdown = source.find("void Shutdown() {");
    ASSERT_NE(shutdown, std::string::npos);
    EXPECT_NE(source.find("UnregisterActiveSwapChainWitness();", shutdown), std::string::npos);
    // Never from the callback: that chain is being destroyed and must not be queried again.
    const size_t callback = source.find("void WINAPI OnActiveSwapChainDestroyed(void* context) {");
    ASSERT_NE(callback, std::string::npos);
    const size_t callbackEnd = source.find("\n}\n", callback);
    ASSERT_NE(callbackEnd, std::string::npos);
    const std::string callbackBody = source.substr(callback, callbackEnd - callback);
    EXPECT_EQ(callbackBody.find("UnregisterActiveSwapChainWitness"), std::string::npos);
    EXPECT_NE(callbackBody.find("ClearActiveSwapChain(static_cast<IDXGISwapChain*>(context));"),
              std::string::npos);
    // A device boundary cannot prove the chain is alive, so it drops the record without unregistering.
    const size_t deviceClear = source.find("void ClearDeviceState() {");
    ASSERT_NE(deviceClear, std::string::npos);
    const size_t deviceClearEnd = source.find("\n}\n", deviceClear);
    ASSERT_NE(deviceClearEnd, std::string::npos);
    EXPECT_EQ(source.substr(deviceClear, deviceClearEnd - deviceClear)
                  .find("UnregisterActiveSwapChainWitness"),
              std::string::npos);

    // The shutdown path the hook actually runs is the one that unregisters.
    const std::string hookMain = ReadHookSource("dx12_hook_main.cpp");
    ASSERT_FALSE(hookMain.empty());
    const size_t hookShutdown = hookMain.find("void DX12Hook::Shutdown() {");
    ASSERT_NE(hookShutdown, std::string::npos);
    EXPECT_NE(hookMain.find("ce::dx12_pre_third_party_capture::Shutdown();", hookShutdown), std::string::npos);
}

TEST(PreThirdPartyCaptureWiringTest, TheGateFailsClosedOnAnUnknownPresentThread) {
    const std::string source = ReadHookSource("dx12_pre_third_party_capture.cpp");
    ASSERT_FALSE(source.empty());
    // The thread comes from the recorded connection and an unknown one never matches: the
    // `presentThread == 0 ||` form let every thread through whenever the Present thread was unknown.
    EXPECT_NE(source.find("inputs.onPresentThread = g_tracking.MatchesPresentingThread(GetCurrentThreadId());"),
              std::string::npos);
    EXPECT_EQ(source.find("presentThread == 0 ||"), std::string::npos);
    EXPECT_EQ(source.find("DX12_GetGamePresentThreadId()"), std::string::npos)
        << "the recorded connection's Present thread is unconditional; the Present-site provenance only "
           "exists for an application source Present";
    // Recorded on every Present, not only when the identity changed.
    const size_t note = source.find("void NoteActiveSwapChain(IDXGISwapChain* swapChain, ID3D12CommandQueue* queue) {");
    ASSERT_NE(note, std::string::npos);
    EXPECT_NE(source.find("g_tracking.NoteActiveSwapChain(swapChain, queue, GetCurrentThreadId())", note),
              std::string::npos);
    const std::string tracking = ReadHookSource("dx12_pre_third_party_capture_tracking.h");
    ASSERT_FALSE(tracking.empty());
    EXPECT_NE(tracking.find("return currentThreadId != 0 && ((presentThread_ != 0 && currentThreadId == presentThread_) ||"),
              std::string::npos);
    EXPECT_NE(tracking.find("(previousPresentThread_ != 0 && currentThreadId == previousPresentThread_));"),
              std::string::npos);
}

TEST(PreThirdPartyCaptureWiringTest, BothCleanCopiesWaitForCEsOverlayAndOnlyAFailedScreenshotHoldIsDiagnosed) {
    const std::string source = ReadHookSource("dx12_pre_third_party_capture.cpp");
    ASSERT_FALSE(source.empty());
    // A recorded clean copy waits for CE's overlay pass (FlowThirdPartyCapture.CEsOwnOverlay*): with
    // capture_include_overlay it is taken held, never published bare (20261202_092925).
    const size_t videoHold = source.find("? DX12CaptureHandoff::kHoldForOwnOverlay");
    ASSERT_NE(videoHold, std::string::npos);
    EXPECT_NE(source.rfind("cfg.captureIncludeOverlay)", videoHold), std::string::npos);
    EXPECT_EQ(source.find("capture_include_overlay is not applied"), std::string::npos);
    // So does a screenshot's, in a render-target copy read back after the overlay pass
    // (FlowThirdPartyCapture.AScreenshot*); only a hold that failed takes the bare readback.
    const size_t hold = source.find("ShouldHoldCleanFrameForOwnOverlay(cfg.showOverlay,");
    ASSERT_NE(hold, std::string::npos);
    EXPECT_NE(source.find("cfg.screenshotIncludeOverlay) &&", hold), std::string::npos);
    EXPECT_NE(source.find("DX12_HoldScreenshotForOwnOverlay(swapChain, shm, pendingScreenshotRequestId, queue,"),
              std::string::npos);
    EXPECT_NE(source.find("if (!screenshotHeld)\n            CaptureRequestedDX12Screenshot("), std::string::npos);
    // The operator is told once per chain when CE's overlay could not be held for a screenshot.
    const size_t log = source.find("void LogScreenshotOverlaySuperseded(");
    ASSERT_NE(log, std::string::npos);
    const size_t logEnd = source.find("\n}\n", log);
    ASSERT_NE(logEnd, std::string::npos);
    const std::string body = source.substr(log, logEnd - log);
    EXPECT_NE(body.find("if (!cfg.showOverlay)"), std::string::npos)
        << "without the overlay on screen the configuration is exactly what was asked for";
    EXPECT_NE(body.find("cfg.screenshotIncludeOverlay"), std::string::npos);
    EXPECT_EQ(body.find("cfg.captureIncludeOverlay"), std::string::npos);
    EXPECT_EQ(CountOccurrences(body, "static ce::log_meter::ChangeGate gate;"), 1u) << "rate-limited";
    EXPECT_NE(body.find("ce::log_meter::SuppressedNote(verdict.suppressed).c_str()"), std::string::npos);
    // Called where the copy is actually taken, so it never reports a shot that was not captured.
    const size_t call =
        source.find("LogScreenshotOverlaySuperseded(swapChain, cfg, plan.triggerScreenshot && !screenshotHeld);");
    ASSERT_NE(call, std::string::npos);
    const size_t screenshot = source.find("g_tracking.NoteScreenshotCaptured(pendingScreenshotRequestId);");
    ASSERT_NE(screenshot, std::string::npos);
    EXPECT_LT(screenshot, call);
}

TEST(PreThirdPartyCaptureWiringTest, AFrameWithoutAThirdPartyOverlayStillCapturesCEsOwnOverlay) {
    // capture_include_overlay with the third-party exclusion on: CE's own overlay is part of the
    // recording whenever no third-party overlay ran, and drawn onto the held clean copy when one did.
    const std::string drawCapture = ReadHookSource("dx12_hook_process_session_draw_capture.cpp");
    ASSERT_FALSE(drawCapture.empty());
    const size_t thirdParty = drawCapture.find("const bool thirdPartyCapturedThisFrame = "
                                               "thirdPartyFrameState.preThirdPartyVideoCaptured;");
    ASSERT_NE(thirdParty, std::string::npos);
    const size_t run = drawCapture.find("if (captureAfterOverlay || overlayFreeCaptureMissedByDraw) {", thirdParty);
    ASSERT_NE(run, std::string::npos);
    // The overlay-included copy runs only while no pre-third-party copy owns the frame.
    const size_t guard = drawCapture.find("if (!thirdPartyCapturedThisFrame) {", run);
    ASSERT_NE(guard, std::string::npos);
    EXPECT_LT(run, guard);
    EXPECT_NE(drawCapture.find("PublishDX12CapturedFrame(", guard), std::string::npos);
    // The capture decision itself never consults the third-party state: captureBeforeOverlay and
    // captureAfterOverlay stay independent of it, so a frame no overlay drew is never suppressed.
    const std::string stage4 = ReadHookSource("dx12_hook_process_session_stage4_sync_focus_hold.cpp");
    ASSERT_FALSE(stage4.empty());
    const size_t decision = stage4.find("captureAfterOverlay = processCapture && recording && captureWantsOverlay");
    ASSERT_NE(decision, std::string::npos);
    const size_t decisionEnd = stage4.find("delayOverlayRenderAfterSyncInit = false;", decision);
    ASSERT_NE(decisionEnd, std::string::npos);
    EXPECT_EQ(stage4.substr(decision, decisionEnd - decision).find("thirdParty"), std::string::npos);
}

TEST(PreThirdPartyCaptureWiringTest, TheActiveOutputMatchesOnlyTheRecordedQueue) {
    const std::string tracking = ReadHookSource("dx12_pre_third_party_capture_tracking.h");
    ASSERT_FALSE(tracking.empty());
    // Neither the application's original queue nor the current game queue may stand in for the
    // connection ProcessFrame saw presenting.
    EXPECT_NE(tracking.find("return queue && swapChain_ && queue == queue_;"), std::string::npos);
    EXPECT_EQ(tracking.find("originalGameQueue"), std::string::npos);
    EXPECT_EQ(tracking.find("currentGameQueue"), std::string::npos);
    const std::string source = ReadHookSource("dx12_pre_third_party_capture.cpp");
    EXPECT_EQ(source.find("dx12_hook_g_OriginalGameQueue"), std::string::npos);
    EXPECT_NE(source.find("g_tracking.AcquireActiveSwapChainForQueue<IDXGISwapChain>(queue)"), std::string::npos);
}

TEST(PreThirdPartyCaptureWiringTest, ThePresentSiteConsumesOnceAndTheExitCoversEarlyReturns) {
    const std::string session = ReadHookSource("dx12_hook_process_session.cpp");
    ASSERT_FALSE(session.empty());
    // Consumed where the presenting output is resolved, and cleared again on every exit path.
    EXPECT_NE(session.find("ConsumeFrameCaptureStateForPresent()"), std::string::npos);
    EXPECT_NE(session.find("ResetFrameCaptureStateForPresent();"), std::string::npos);
    const std::string source = ReadHookSource("dx12_pre_third_party_capture.cpp");
    EXPECT_NE(source.find("return g_tracking.ConsumeFrameState();"), std::string::npos);
}
