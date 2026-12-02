#include <gtest/gtest.h>

#include "hook/hooking/inline_hook_policy.h"

namespace {

using ce::inline_hook_policy::ChainedForwardChoice;
using ce::inline_hook_policy::ChainedForwardState;
using ce::inline_hook_policy::ChooseChainedForward;
using ce::inline_hook_policy::ClassifyChainedForward;

// Strange Brigade DX12, logs/20261201_220607. D3D12Core!ID3D12CommandQueue::ExecuteCommandLists at
// 0x7FFB9BBB9820 already held RTSSHooks64.dll's 5-byte E9 to 0x7FFB5BB30178, so CE prepended over it
// and published a trampoline that jumped straight into RTSS's relay. RTSSHooks64.dll unloaded at
// 22:08:05.092; by 22:08:10.765 the relay address was MEM_FREE and the next overlay submit died on
// it. These cases pin the decision that keeps the chain while the component is there and drops it
// once its bytes are gone.
TEST(InlineHookChainedForward, AnOrdinaryInstallHasNoChainToReconsider) {
    EXPECT_EQ(ClassifyChainedForward(false, true, true), ChainedForwardState::kNone);
    EXPECT_EQ(ClassifyChainedForward(false, false, false), ChainedForwardState::kNone);
}

TEST(InlineHookChainedForward, AChainWhoseOwnerIsStillLoadedStaysTheForwardTarget) {
    EXPECT_EQ(ClassifyChainedForward(true, true, true), ChainedForwardState::kLive);
}

TEST(InlineHookChainedForward, UnloadedOwnerBytesEndTheChain) {
    // The crash: the foreign relay is no longer committed executable memory.
    EXPECT_EQ(ClassifyChainedForward(true, false, true), ChainedForwardState::kOwnerGone);
    EXPECT_EQ(ClassifyChainedForward(true, false, false), ChainedForwardState::kOwnerGone);
}

TEST(InlineHookChainedForward, AComponentThatRestoredTheEntryHasUnhookedItself) {
    // Its handler may still be mapped, but it put the module's own bytes back and took CE's five with
    // them, so entering its code is not a state CE may reach through this method any more.
    EXPECT_EQ(ClassifyChainedForward(true, true, false), ChainedForwardState::kOwnerGone);
}

TEST(InlineHookChainedForward, OnlyAGoneOwnerWithAFallbackSwitchesToCEsOwnContinuation) {
    EXPECT_EQ(ChooseChainedForward(ChainedForwardState::kLive, true), ChainedForwardChoice::kChainedEntry);
    EXPECT_EQ(ChooseChainedForward(ChainedForwardState::kOwnerGone, true),
              ChainedForwardChoice::kChainFreeOriginal);
}

TEST(InlineHookChainedForward, WithoutAFallbackTheChainStaysTheOnlyWayToTheMethod) {
    // CreateBypassTrampoline can refuse (unreadable image, unverifiable resume offset). Keeping the
    // chained entry then preserves the old behaviour instead of turning a missing fallback into a
    // call through nullptr.
    EXPECT_EQ(ChooseChainedForward(ChainedForwardState::kOwnerGone, false), ChainedForwardChoice::kChainedEntry);
    EXPECT_EQ(ChooseChainedForward(ChainedForwardState::kNone, false), ChainedForwardChoice::kChainedEntry);
    EXPECT_EQ(ChooseChainedForward(ChainedForwardState::kNone, true), ChainedForwardChoice::kChainedEntry);
}

}  // namespace
