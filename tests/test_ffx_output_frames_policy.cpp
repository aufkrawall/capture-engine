// Attribution of AMD frame generation outputs to the game frame they show (dx12_overlay_policy/ffx_output_frames.h)
// and the source contracts that keep it exact. The end-to-end proof is the FG flow scenario FlowFSR without a present
// callback, whose fake runtime composes like FidelityFX SDK 1.1.4 and reports each output's true frame.

#include <gtest/gtest.h>

#include <filesystem>
#include <string>

#include "hook/d3d12/dx12_overlay_policy/ffx_output_frames.h"
#include "hook/d3d12/ffx_ui_substitutes.h"

#include "source_fragment_reader.h"

namespace {

using ce::dx12_overlay_policy::ChooseFFXProxyPreworkRoute;
using ce::dx12_overlay_policy::FFXComposingFrame;
using ce::dx12_overlay_policy::FFXFrameOverlayOwner;
using ce::dx12_overlay_policy::FFXFrameOwnerRecord;
using ce::dx12_overlay_policy::FFXFrameOwnerRing;
using ce::dx12_overlay_policy::FFXProxyPreworkRoute;
using ce::dx12_overlay_policy::FFXProxyPreworkRouteName;
using ce::dx12_overlay_policy::IsFFXProxyBackbufferRoute;
using ce::dx12_overlay_policy::JudgeFrameExactFFXOutput;
using ce::dx12_overlay_policy::ShouldDrawTopmostOnFFXOutput;
using ce::dx12_overlay_policy::ShouldRetireKeptTopmostRoute;

std::string ReadSource(const std::filesystem::path& relativePath) {
    return ce::test_source::ReadLogicalSource(std::filesystem::current_path() / relativePath);
}

FFXFrameOwnerRecord Owned(FFXFrameOverlayOwner owner) {
    FFXFrameOwnerRecord record;
    record.owner = owner;
    return record;
}

TEST(FFXOutputFramesPolicyTest, RingReturnsOnlyTheRecordedFrame) {
    FFXFrameOwnerRing ring;
    ring.Record(5, Owned(FFXFrameOverlayOwner::kTopmost));
    EXPECT_EQ(ring.Lookup(5).owner, FFXFrameOverlayOwner::kTopmost);
    // Another frame in the same slot, and a frame never recorded, are unknown.
    EXPECT_EQ(ring.Lookup(5 + 16).owner, FFXFrameOverlayOwner::kUnknown);
    EXPECT_EQ(ring.Lookup(6).owner, FFXFrameOverlayOwner::kUnknown);
    ring.Record(5 + 16, Owned(FFXFrameOverlayOwner::kBaseline));
    EXPECT_EQ(ring.Lookup(5).owner, FFXFrameOverlayOwner::kUnknown);
    EXPECT_EQ(ring.Lookup(5 + 16).owner, FFXFrameOverlayOwner::kBaseline);
    ring.Record(0, Owned(FFXFrameOverlayOwner::kTopmost));
    EXPECT_EQ(ring.Lookup(0).owner, FFXFrameOverlayOwner::kUnknown);
    ring.Clear();
    EXPECT_EQ(ring.Lookup(5 + 16).owner, FFXFrameOverlayOwner::kUnknown);
}

TEST(FFXOutputFramesPolicyTest, ComposingFrameOnlyAdvances) {
    FFXComposingFrame composing;
    EXPECT_TRUE(composing.AdvanceTo(3));
    EXPECT_FALSE(composing.AdvanceTo(3));  // the Present's return after its first submission already advanced it
    EXPECT_FALSE(composing.AdvanceTo(2));
    EXPECT_EQ(composing.Current(), 3u);
    EXPECT_TRUE(composing.AdvanceTo(4));
    EXPECT_EQ(composing.Current(), 4u);
}

// The enable handover as AMD orders it (session 20261003_120641, 12:07:04.937): prework N retires the UI baseline and
// grants the final-batch route while AMD still composes frame N-1, whose outputs already carry the baseline.
TEST(FFXOutputFramesPolicyTest, GrantDrawsOnlyOnFramesWhoseBaselineWasRetired) {
    const FFXFrameOwnerRecord previous = Owned(FFXFrameOverlayOwner::kBaseline);
    const FFXFrameOwnerRecord retired = Owned(FFXFrameOverlayOwner::kTopmost);
    EXPECT_FALSE(ShouldDrawTopmostOnFFXOutput(previous, /*ownershipGranted=*/true));
    EXPECT_TRUE(ShouldDrawTopmostOnFFXOutput(retired, true));
    // A routing change already revoked the grant: the frames the route owned keep their draw.
    EXPECT_TRUE(ShouldDrawTopmostOnFFXOutput(retired, false));

    // Without a frame record (the prework did not run) the grant decides.
    EXPECT_FALSE(ShouldDrawTopmostOnFFXOutput(FFXFrameOwnerRecord{}, false));
    EXPECT_TRUE(ShouldDrawTopmostOnFFXOutput(FFXFrameOwnerRecord{}, true));
}

// Menu entry with a nested presenter: the configure-off for frame 428 kept the route for 427, whose real output the
// nested presenter presented after AMD had started composing 428.
TEST(FFXOutputFramesPolicyTest, AKeptRouteOutlivesItsFramesUntilTheirOutputsWerePresented) {
    EXPECT_FALSE(ShouldRetireKeptTopmostRoute(427, 427));
    EXPECT_FALSE(ShouldRetireKeptTopmostRoute(428, 427));
    EXPECT_TRUE(ShouldRetireKeptTopmostRoute(429, 427));
    EXPECT_FALSE(ShouldRetireKeptTopmostRoute(429, 0));
}

TEST(FFXOutputFramesPolicyTest, OutputIsCoveredByExactlyOneOwner) {
    EXPECT_TRUE(JudgeFrameExactFFXOutput(FFXFrameOverlayOwner::kBaseline, false).covered);
    EXPECT_FALSE(JudgeFrameExactFFXOutput(FFXFrameOverlayOwner::kBaseline, false).doubleDrawn);
    EXPECT_TRUE(JudgeFrameExactFFXOutput(FFXFrameOverlayOwner::kTopmost, true).covered);
    EXPECT_FALSE(JudgeFrameExactFFXOutput(FFXFrameOverlayOwner::kTopmost, true).doubleDrawn);
    // The old handover: a baseline frame's output drawn again by the route.
    EXPECT_TRUE(JudgeFrameExactFFXOutput(FFXFrameOverlayOwner::kBaseline, true).doubleDrawn);
    // A retired frame's output the route missed (the routing change or teardown cleared it too early).
    EXPECT_FALSE(JudgeFrameExactFFXOutput(FFXFrameOverlayOwner::kTopmost, false).covered);
    EXPECT_FALSE(JudgeFrameExactFFXOutput(FFXFrameOverlayOwner::kNone, false).covered);
    // Drawn at its Present: covered only once that happened, and never by the final-batch route as well.
    EXPECT_TRUE(JudgeFrameExactFFXOutput(FFXFrameOverlayOwner::kAtPresent, true).covered);
    EXPECT_FALSE(JudgeFrameExactFFXOutput(FFXFrameOverlayOwner::kAtPresent, true).doubleDrawn);
    EXPECT_FALSE(JudgeFrameExactFFXOutput(FFXFrameOverlayOwner::kAtPresent, false).covered);
    EXPECT_FALSE(ShouldDrawTopmostOnFFXOutput(Owned(FFXFrameOverlayOwner::kAtPresent), true));
}

// Talos + OptiScaler (session 20261024_010934): an empty UI resource every frame kept the overlay in the proxy
// backbuffer for the whole FSR FG run, interpolated by AMD and updated 45 times a second on a 90 fps output.
TEST(FFXOutputFramesPolicyTest, WithoutAUiResourceTheProvenFinalBatchRouteOwnsTheFrame) {
    EXPECT_EQ(ChooseFFXProxyPreworkRoute(false, false, false, /*topmostActivationComplete=*/true),
              FFXProxyPreworkRoute::kNoUiResourceTopmost);
    // Make before break: the backbuffer keeps the overlay until the route is proven, and again once it is lost.
    EXPECT_EQ(ChooseFFXProxyPreworkRoute(false, false, false, false), FFXProxyPreworkRoute::kNoUiResourceBackbuffer);
    EXPECT_TRUE(IsFFXProxyBackbufferRoute(FFXProxyPreworkRoute::kNoUiResourceBackbuffer));
    EXPECT_FALSE(IsFFXProxyBackbufferRoute(FFXProxyPreworkRoute::kNoUiResourceTopmost));
}

TEST(FFXOutputFramesPolicyTest, UninterpolatedPresentsAndUiResourcesKeepTheirOwnRoutes) {
    for (const bool topmostReady : {false, true}) {
        // AMD presents the proxy backbuffer 1:1 while suspended or starting up: no generated output to cover.
        EXPECT_EQ(ChooseFFXProxyPreworkRoute(true, false, false, topmostReady),
                  FFXProxyPreworkRoute::kProtectedStartupBackbuffer);
        EXPECT_EQ(ChooseFFXProxyPreworkRoute(true, true, true, topmostReady),
                  FFXProxyPreworkRoute::kProtectedStartupBackbuffer);
        EXPECT_EQ(ChooseFFXProxyPreworkRoute(false, true, false, topmostReady),
                  FFXProxyPreworkRoute::kSuspendBackbuffer);
        EXPECT_EQ(ChooseFFXProxyPreworkRoute(false, true, true, topmostReady),
                  FFXProxyPreworkRoute::kSuspendBackbuffer);
        // A UI resource hands over through its own retirement rules, not through this proof.
        EXPECT_EQ(ChooseFFXProxyPreworkRoute(false, false, true, topmostReady),
                  FFXProxyPreworkRoute::kActiveUiResource);
    }
    EXPECT_TRUE(IsFFXProxyBackbufferRoute(FFXProxyPreworkRoute::kProtectedStartupBackbuffer));
    EXPECT_TRUE(IsFFXProxyBackbufferRoute(FFXProxyPreworkRoute::kSuspendBackbuffer));
    EXPECT_FALSE(IsFFXProxyBackbufferRoute(FFXProxyPreworkRoute::kActiveUiResource));
}

TEST(FFXOutputFramesPolicyTest, PreworkRouteNamesAreStableDiagnostics) {
    EXPECT_STREQ(FFXProxyPreworkRouteName(FFXProxyPreworkRoute::kActiveUiResource), "active-ui-resource");
    EXPECT_STREQ(FFXProxyPreworkRouteName(FFXProxyPreworkRoute::kSuspendBackbuffer), "suspend-backbuffer");
    EXPECT_STREQ(FFXProxyPreworkRouteName(FFXProxyPreworkRoute::kProtectedStartupBackbuffer),
                 "protected-startup-backbuffer");
    EXPECT_STREQ(FFXProxyPreworkRouteName(FFXProxyPreworkRoute::kNoUiResourceBackbuffer), "no-ui-resource-backbuffer");
    EXPECT_STREQ(FFXProxyPreworkRouteName(FFXProxyPreworkRoute::kNoUiResourceTopmost), "no-ui-resource-topmost");
}

TEST(FFXOutputFramesSourceTest, ProxyPresentBracketsAMDPresentAndRecordsTheFrameOwner) {
    const std::string proxy = ReadSource("hook/d3d12/dx12_hook_ffx_proxy_present.cpp");
    ASSERT_FALSE(proxy.empty());
    for (const char* detour : {"DX12_FFXProxyDetourPresent(IDXGISwapChain* self", "DX12_FFXProxyDetourPresent1("}) {
        const size_t begin = proxy.find(detour);
        ASSERT_NE(begin, std::string::npos) << detour;
        const size_t frame = proxy.find("DX12_BeginFFXProxyFrame()", begin);
        const size_t prework = proxy.find("DX12_RunFFXProxyPrePresentWork(self", begin);
        const size_t forward = proxy.find("DX12_BeginFFXProxyForward(frame)", begin);
        const size_t original = proxy.find("const HRESULT hr = original(self", begin);
        const size_t end = proxy.find("DX12_EndFFXProxyForward(frame)", begin);
        EXPECT_LT(frame, prework) << detour;
        EXPECT_LT(prework, forward) << detour;
        EXPECT_LT(forward, original) << detour;
        EXPECT_LT(original, end) << detour;
    }
    const size_t prework = proxy.find("static void DX12_RunFFXProxyPrePresentWork(");
    EXPECT_NE(proxy.find("DX12_RecordFFXFrameOverlayOwner(frame, owner);", prework), std::string::npos);
    // The route takes over only from a UI resource that keeps each frame's pixels (AMD's copy or a per-frame
    // texture); one texture AMD reads live keeps the UI baseline as the only owner.
    EXPECT_NE(proxy.find("DX12_IsNoCallbackFSRTopmostBatchReadyForOwnership() && DX12_IsFFXUiResourceKeptPerFrame()",
                         prework),
              std::string::npos);
    const size_t perFrame = proxy.find("static bool DX12_IsFFXUiResourceKeptPerFrame()");
    EXPECT_NE(proxy.find("kUiCompositionEnableInternalDoubleBuffering", perFrame), std::string::npos);
    EXPECT_NE(proxy.find("s_consecutiveChanges >= 2", perFrame), std::string::npos);
    const size_t account = proxy.find("void DX12_AccountFFXRuntimeOutputForOverlayCoverage(");
    EXPECT_NE(proxy.find("AccountPresentForOverlayCoverageVerdict(", account), std::string::npos);
}

TEST(FFXOutputFramesSourceTest, OutputsTakeTheFrameAtTheirFinalBatch) {
    const std::string topmost = ReadSource("hook/d3d12/dx12_hook_ffx_topmost_batch.cpp");
    ASSERT_FALSE(topmost.empty());
    // AMD's first submission inside its Present advances the composing frame before that batch is recorded. A batch
    // inside the runtime's Present call (a nested presenter's, a Present-chain layer's) keeps the frame of the last
    // composition outside it: the game's next Present may have advanced the composing frame meanwhile.
    const size_t record = topmost.find("uintptr_t RecordECLBatch(");
    const size_t advance = topmost.find("AdvanceFFXComposingFrame(t_FFXForwardFrame", record);
    const size_t read = topmost.find("uint64_t composingFrame = g_FFXComposingFrame.Current();", record);
    const size_t inherit = topmost.find("composingFrame = t_PresenterFrameTrace.lastCompositionFrame;", read);
    const size_t store = topmost.find("submitSite, queue, composingFrame, immediateSite, relayed", record);
    ASSERT_NE(record, std::string::npos);
    ASSERT_NE(store, std::string::npos);
    EXPECT_LT(advance, read);
    EXPECT_LT(read, inherit);
    EXPECT_LT(inherit, store);
    // The draw decision and the presented output both read the final batch's frame.
    const size_t append = topmost.find("bool DX12_TryAppendNoCallbackFSRTopmostOverlayToECL(");
    const size_t appendedBatch =
        topmost.find("OutputAttributionForBatch(t_PresenterFrameTrace.count - 1, &output)", append);
    const size_t draw = topmost.find("ShouldDrawTopmostOnFFXOutput(frameOwner, ownershipGranted)", append);
    ASSERT_NE(draw, std::string::npos);
    EXPECT_LT(appendedBatch, draw);
    const size_t observe = topmost.find("void DX12_ObserveNoCallbackFSRTopmostPresent(");
    const size_t anchor = topmost.find("&anchorIndex,", observe);
    const size_t stash = topmost.find("OutputAttributionForBatch(anchorIndex, &t_PresentedOutput)", anchor);
    const size_t reset = topmost.find("ResetPresenterFrameTrace();", stash);
    ASSERT_NE(reset, std::string::npos);
    EXPECT_LT(stash, reset);
}

// The last FSR FG frame's outputs are composed after the game's configure for its next frame and after it destroys
// the FG context: neither may end the route those outputs need.
TEST(FFXOutputFramesSourceTest, RoutingChangesAndEffectContextTeardownSpareInFlightFrames) {
    const std::string core = ReadSource("hook/present/dxgi_shared_present_core.cpp");
    const std::string ffx = ReadSource("hook/d3d12/dx12_hook_ffx.cpp");
    const std::string context = ReadSource("hook/ffx/ffx_hook_context_destroy.cpp");
    ASSERT_FALSE(core.empty());
    ASSERT_FALSE(ffx.empty());
    ASSERT_FALSE(context.empty());
    EXPECT_NE(core.find("(amdActivelyInterpolatingOnFGQueue || DX12_IsFFXComposingFrameOwnedByTopmost())"),
              std::string::npos);
    const size_t configured = ffx.find("void DX12_OnNativeFSRPresentCallbackRoutingConfigured(");
    const size_t nextBrace = ffx.find("\n}", configured);
    const size_t immediate = ffx.find("DX12_ClearNoCallbackFSRTopmostBatch(", configured);
    EXPECT_TRUE(immediate == std::string::npos || immediate > nextBrace);
    const size_t destroy = context.find("ffxReturnCode_t Hooked_ffxDestroyContext(");
    const size_t gate = context.find("if (isFGSwapchainContext || !isKnownContext) {", destroy);
    const size_t unregister = context.find("DX12_UnregisterNativeFSRSwapchainPresentationQueue(contextHandle", destroy);
    ASSERT_NE(gate, std::string::npos);
    EXPECT_LT(gate, unregister);
}

// A switch to a present callback takes effect with the game's next frame: the no-callback ECL and Present paths stay
// on while AMD composes a frame the topmost route owns, and that state ends with the FFX presentation.
TEST(FFXOutputFramesSourceTest, NoCallbackPathsFollowTheComposedFrame) {
    const std::string ecl = ReadSource("hook/d3d12/dx12_hook_ecl.cpp");
    const std::string core = ReadSource("hook/present/dxgi_shared_present_core.cpp");
    const std::string topmost = ReadSource("hook/d3d12/dx12_hook_ffx_topmost_batch.cpp");
    ASSERT_FALSE(ecl.empty());
    ASSERT_FALSE(core.empty());
    const size_t flag = ecl.find("const bool noCallbackFSR =");
    const size_t composing = ecl.find("DX12_IsFFXComposingFrameOwnedByTopmost()", flag);
    const size_t transparent = ecl.find("ShouldTransparentForwardNativeFSRCallbackEcl(", flag);
    const size_t append = ecl.find("DX12_TryAppendNoCallbackFSRTopmostOverlayToECL(", flag);
    ASSERT_NE(flag, std::string::npos);
    EXPECT_LT(composing, transparent);
    EXPECT_LT(transparent, append);
    EXPECT_NE(core.find("DX12_IsNativeFSRInternalNoCallbackCompositionActive() || DX12_IsFFXComposingFrameOwnedByTopmost()"),
              std::string::npos);
    const size_t owned = topmost.find("bool DX12_IsFFXComposingFrameOwnedByTopmost()");
    EXPECT_NE(topmost.find("g_TopmostBatchRouteTracked.load(", owned), std::string::npos);
}

// A bridge CE keeps in AMD across the game's switch to a null callback is still the route AMD calls.
TEST(FFXOutputFramesSourceTest, RetainedCallbackBridgeKeepsTheCallbackRoute) {
    const std::string context = ReadSource("hook/ffx/ffx_hook_context.cpp");
    ASSERT_FALSE(context.empty());
    const size_t active = context.find("const bool bridgeActiveForConfigure =");
    ASSERT_NE(active, std::string::npos);
    const size_t end = context.find(';', active);
    EXPECT_NE(context.substr(active, end - active).find("retainedBridgeForNullCallbackToggle"), std::string::npos);
}

struct FakeTexture {
    int references = 1;
    void AddRef() {
        ++references;
    }
    void Release() {
        --references;
    }
};
using Substitutes = ce::ffx_ui::SubstituteTextures<FakeTexture, int>;

// Without AMD's copy of the UI resource CE alternates its two substitutes, one per registration.
TEST(FfxUiSubstitutesTest, AlternatesWithoutAmdsCopy) {
    Substitutes substitutes;
    EXPECT_EQ(substitutes.TakeSlot(false), 0u);
    EXPECT_EQ(substitutes.TakeSlot(false), 1u);
    EXPECT_EQ(substitutes.TakeSlot(false), 0u);
    EXPECT_EQ(substitutes.TakeSlot(true), 0u);
    EXPECT_EQ(substitutes.TakeSlot(true), 0u);
    EXPECT_EQ(substitutes.TakeSlot(false), 0u);
}

// The game registers its placeholder in another state from frame 3 on. Frame 3 replaces the texture of slot 0; slot 1
// still holds the one created in the old state, which must not pass for one in the new state on frame 4.
TEST(FfxUiSubstitutesTest, ATextureIsOnlyFoundInTheStateItWasCreatedIn) {
    constexpr int kOldState = 0;  // COMMON is zero and a state like any other
    constexpr int kNewState = 128;
    Substitutes substitutes;
    FakeTexture first;
    FakeTexture second;
    FakeTexture replacement;
    EXPECT_EQ(substitutes.Find(0, kOldState), nullptr);
    substitutes.Commit(0, &first, kOldState);
    substitutes.Commit(1, &second, kOldState);
    EXPECT_EQ(substitutes.Find(0, kOldState), &first);
    EXPECT_EQ(substitutes.Find(1, kOldState), &second);

    EXPECT_EQ(substitutes.Find(0, kNewState), nullptr);
    substitutes.Commit(0, &replacement, kNewState);
    EXPECT_EQ(first.references, 1) << "the slot gave its reference back";
    EXPECT_EQ(substitutes.Find(0, kNewState), &replacement);
    EXPECT_EQ(substitutes.Find(1, kNewState), nullptr);
    EXPECT_EQ(substitutes.Find(1, kOldState), &second);
}

TEST(FfxUiSubstitutesTest, HoldsOneReferencePerSlotAndKnowsTheRegisteredTexture) {
    Substitutes substitutes;
    FakeTexture first;
    FakeTexture second;
    EXPECT_FALSE(substitutes.IsRegistered(nullptr));
    substitutes.Commit(0, &first, 4);
    substitutes.Commit(0, &first, 4);
    EXPECT_EQ(first.references, 2);
    EXPECT_TRUE(substitutes.IsRegistered(&first));
    substitutes.Commit(1, &second, 4);
    EXPECT_TRUE(substitutes.IsRegistered(&second));
    EXPECT_FALSE(substitutes.IsRegistered(&first));
    substitutes.Release();
    EXPECT_EQ(first.references, 1);
    EXPECT_EQ(second.references, 1);
    EXPECT_FALSE(substitutes.IsRegistered(&second));
    EXPECT_EQ(substitutes.Find(0, 4), nullptr);
    EXPECT_EQ(substitutes.TakeSlot(false), 0u);
}

}  // namespace
