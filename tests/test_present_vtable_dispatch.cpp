#include <gtest/gtest.h>

#include "hook/present/dxgi_shared_internal.h"
#include "hook/present/present_vtable_dispatch.h"
#include "hook/present/dxgi_shared_detail/present_vtable_call.h"

#include <array>

namespace {
struct Probe {
    IDXGISwapChain* receiver = nullptr;
    const DXGI_PRESENT_PARAMETERS* parameters = nullptr;
    unsigned presentCalls = 0;
    unsigned present1Calls = 0;
} probe;

constexpr UINT kInterval = 3;
constexpr UINT kFlags = DXGI_PRESENT_TEST | DXGI_PRESENT_DO_NOT_WAIT;

void CheckReentry(IDXGISwapChain* receiver) {
    HRESULT result = E_UNEXPECTED;
    const void* inlineCaller = reinterpret_cast<void*>(&CheckReentry);
    EXPECT_EQ(DXGIShared::ResolvePresentDetourCaller(receiver, inlineCaller), inlineCaller);
    EXPECT_EQ(DXGIShared::ResolvePresent1DetourCaller(receiver, inlineCaller), inlineCaller);
    // A predecessor can reach the inline view on this receiver. Neither method
    // may reuse the vtable link currently being forwarded, or borrow another view.
    EXPECT_FALSE(DXGIShared::TryForwardPresentVTableCall(receiver, kInterval, kFlags, result));
    EXPECT_FALSE(DXGIShared::TryForwardPresent1VTableCall(receiver, kInterval, kFlags, probe.parameters, result));
    void** otherVTable = nullptr;
    auto* otherReceiver = reinterpret_cast<IDXGISwapChain*>(&otherVTable);
    EXPECT_FALSE(DXGIShared::TryForwardPresentVTableCall(otherReceiver, kInterval, kFlags, result));
    EXPECT_FALSE(DXGIShared::TryForwardPresent1VTableCall(otherReceiver, kInterval, kFlags, probe.parameters, result));
    EXPECT_EQ(result, E_UNEXPECTED);
}

HRESULT STDMETHODCALLTYPE ForeignPresent(IDXGISwapChain* receiver, UINT interval, UINT flags) {
    EXPECT_EQ(receiver, probe.receiver);
    EXPECT_EQ(interval, kInterval);
    EXPECT_EQ(flags, kFlags);
    if (++probe.presentCalls == 1)
        CheckReentry(receiver);
    return S_FALSE;
}

HRESULT STDMETHODCALLTYPE ForeignPresent1(IDXGISwapChain* receiver, UINT interval, UINT flags,
                                          const DXGI_PRESENT_PARAMETERS* parameters) {
    EXPECT_EQ(receiver, probe.receiver);
    EXPECT_EQ(interval, kInterval);
    EXPECT_EQ(flags, kFlags);
    EXPECT_EQ(parameters, probe.parameters);
    if (++probe.present1Calls == 1)
        CheckReentry(receiver);
    return DXGI_STATUS_OCCLUDED;
}

class PresentVTableFixture : public ::testing::Test {
protected:
    void SetUp() override {
        previousPresent_ = DXGIShared::dxgi_shared_oPresent;
        previousPresent1_ = DXGIShared::dxgi_shared_oPresent1;
        vtable_[8] = reinterpret_cast<void*>(&ForeignPresent);
        vtable_[22] = reinterpret_cast<void*>(&ForeignPresent1);
        receiverVTable_ = vtable_.data();
        probe = {};
        probe.receiver = reinterpret_cast<IDXGISwapChain*>(&receiverVTable_);
        probe.parameters = &parameters_;
        ASSERT_TRUE(DXGIShared::InstallSwapchainPresentVTableHooks(probe.receiver));
    }
    void TearDown() override {
        DXGIShared::ReleaseSwapchainPresentVTableHooksForRuntimeHandoff("native dispatch fixture");
        EXPECT_EQ(vtable_[8], reinterpret_cast<void*>(&ForeignPresent));
        EXPECT_EQ(vtable_[22], reinterpret_cast<void*>(&ForeignPresent1));
        DXGIShared::dxgi_shared_oPresent = previousPresent_;
        DXGIShared::dxgi_shared_oPresent1 = previousPresent1_;
        probe = {};
    }
    void ExpectScopeClosed() {
        HRESULT result = E_UNEXPECTED;
        EXPECT_FALSE(DXGIShared::TryForwardPresentVTableCall(probe.receiver, kInterval, kFlags, result));
        EXPECT_FALSE(DXGIShared::TryForwardPresent1VTableCall(probe.receiver, kInterval, kFlags, &parameters_, result));
        EXPECT_EQ(result, E_UNEXPECTED);
    }
    std::array<void*, 40> vtable_{};
    void** receiverVTable_ = nullptr;
    DXGI_PRESENT_PARAMETERS parameters_{};
    PFN_Present previousPresent_ = nullptr;
    PFN_Present1 previousPresent1_ = nullptr;
};

TEST_F(PresentVTableFixture, AnotherReceiverCannotBorrowAnIdleScope) {
    DXGIShared::detail::ScopedVTableCall<PFN_Present1> scope(probe.receiver, &ForeignPresent1);
    void** otherVTable = nullptr;
    auto* otherReceiver = reinterpret_cast<IDXGISwapChain*>(&otherVTable);
    HRESULT result = E_UNEXPECTED;
    EXPECT_FALSE(DXGIShared::TryForwardPresent1VTableCall(otherReceiver, kInterval, kFlags, &parameters_, result));
    EXPECT_EQ(probe.present1Calls, 0u);
    EXPECT_EQ(result, E_UNEXPECTED);
    EXPECT_TRUE(DXGIShared::TryForwardPresent1VTableCall(probe.receiver, kInterval, kFlags, &parameters_, result));
    EXPECT_EQ(result, DXGI_STATUS_OCCLUDED);
    EXPECT_EQ(probe.present1Calls, 1u);
}

TEST_F(PresentVTableFixture, BothInterceptionViewsAreRecognizedWithoutForeignOrCrossMethodTargets) {
    EXPECT_TRUE(DXGIShared::IsPresentDetourAddress(vtable_[8]));
    EXPECT_TRUE(DXGIShared::IsPresent1DetourAddress(vtable_[22]));
    EXPECT_TRUE(DXGIShared::IsPresentDetourAddress(reinterpret_cast<void*>(&DXGIShared::DetourPresent)));
    EXPECT_TRUE(DXGIShared::IsPresent1DetourAddress(reinterpret_cast<void*>(&DXGIShared::DetourPresent1)));
    EXPECT_FALSE(DXGIShared::IsPresentDetourAddress(vtable_[22]));
    EXPECT_FALSE(DXGIShared::IsPresent1DetourAddress(vtable_[8]));
    EXPECT_FALSE(DXGIShared::IsPresentDetourAddress(reinterpret_cast<void*>(&ForeignPresent)));
    EXPECT_FALSE(DXGIShared::IsPresent1DetourAddress(reinterpret_cast<void*>(&ForeignPresent1)));
}

TEST_F(PresentVTableFixture, ForeignChainDetachUsesTheAdaptersExactPredecessorsAndPreservesFollowers) {
    void* adapter = vtable_[8];
    vtable_[8] = reinterpret_cast<void*>(&CheckReentry);
    void* present = nullptr;
    void* present1 = nullptr;
    {
        std::lock_guard<std::mutex> lock(DXGIShared::g_SharedMutex);
        EXPECT_FALSE(DXGIShared::DetachPresentVTableSlotsForForeignChain(vtable_.data(), present, present1, "fixture"));
    }
    EXPECT_EQ(vtable_[8], reinterpret_cast<void*>(&CheckReentry));
    EXPECT_EQ(DXGIShared::dxgi_shared_s_hookedVTable, vtable_.data());
    vtable_[8] = adapter;
    DXGIShared::dxgi_shared_oPresent = nullptr;  // shared routing state is not the retained vtable predecessor
    {
        std::lock_guard<std::mutex> lock(DXGIShared::g_SharedMutex);
        EXPECT_TRUE(DXGIShared::DetachPresentVTableSlotsForForeignChain(vtable_.data(), present, present1, "fixture"));
    }
    EXPECT_EQ(present, reinterpret_cast<void*>(&ForeignPresent));
    EXPECT_EQ(present1, reinterpret_cast<void*>(&ForeignPresent1));
    EXPECT_EQ(vtable_[8], present);
    EXPECT_EQ(vtable_[22], present1);
}

TEST(PresentPacingTransaction, WrapperVTableInlineAndPresent1FallbackConsumeOneWaitPerReceiver) {
    int first = 0, second = 0;
    using DXGIShared::detail::PresentPacingScope;
    {
        PresentPacingScope wrapper(&first, true);
        EXPECT_TRUE(PresentPacingScope::ClaimWait(&first));
        PresentPacingScope vtable(&first, true);
        PresentPacingScope inlineView(&first, true);
        EXPECT_FALSE(PresentPacingScope::ClaimWait(&first));
        PresentPacingScope nestedOutput(&second, true);
        EXPECT_TRUE(PresentPacingScope::ClaimWait(&second));
        EXPECT_FALSE(PresentPacingScope::ClaimWait(&first));
    }
    PresentPacingScope nextFrame(&first, true);
    EXPECT_TRUE(PresentPacingScope::ClaimWait(&first));
}

TEST(PresentPacingTransaction, ProbesAndDelegatedFrontendsNeverConsumeNativePacing) {
    int frontend = 0, native = 0;
    using DXGIShared::detail::PresentPacingScope;
    PresentPacingScope outer(&frontend, false);
    PresentPacingScope forwarding(&frontend, true);
    EXPECT_FALSE(PresentPacingScope::ClaimWait(&frontend));
    PresentPacingScope output(&native, true);
    EXPECT_TRUE(PresentPacingScope::ClaimWait(&native));
    output.Suppress();
    EXPECT_FALSE(PresentPacingScope::ClaimWait(&native));
}

TEST_F(PresentVTableFixture, OriginalCallerIsScopedToTheReceiverMethodAndInterceptionView) {
    const void* originalCaller = reinterpret_cast<void*>(&ForeignPresent1);
    const void* inlineCaller = reinterpret_cast<void*>(&ForeignPresent);
    void** otherVTable = nullptr;
    auto* otherReceiver = reinterpret_cast<IDXGISwapChain*>(&otherVTable);
    {
        DXGIShared::detail::ScopedVTableCall<PFN_Present> scope(probe.receiver, &ForeignPresent, originalCaller);
        EXPECT_EQ(DXGIShared::ResolvePresentDetourCaller(probe.receiver, inlineCaller), originalCaller);
        EXPECT_EQ(DXGIShared::ResolvePresentDetourCaller(otherReceiver, inlineCaller), inlineCaller);
        EXPECT_EQ(DXGIShared::ResolvePresent1DetourCaller(probe.receiver, inlineCaller), inlineCaller);
        HRESULT result = E_UNEXPECTED;
        EXPECT_TRUE(DXGIShared::TryForwardPresentVTableCall(probe.receiver, kInterval, kFlags, result));
        EXPECT_EQ(result, S_FALSE);
    }
    EXPECT_EQ(DXGIShared::ResolvePresentDetourCaller(probe.receiver, inlineCaller), inlineCaller);
}

TEST_F(PresentVTableFixture, NestedReceiverScopeRestoresTheOuterReceiver) {
    auto* outerReceiver = probe.receiver;
    DXGIShared::detail::ScopedVTableCall<PFN_Present> outer(probe.receiver, &ForeignPresent);
    void** otherVTable = vtable_.data();
    auto* otherReceiver = reinterpret_cast<IDXGISwapChain*>(&otherVTable);
    HRESULT result = E_UNEXPECTED;
    {
        DXGIShared::detail::ScopedVTableCall<PFN_Present> inner(otherReceiver, &ForeignPresent);
        EXPECT_FALSE(DXGIShared::TryForwardPresentVTableCall(probe.receiver, kInterval, kFlags, result));
        probe.receiver = otherReceiver;
        EXPECT_TRUE(DXGIShared::TryForwardPresentVTableCall(probe.receiver, kInterval, kFlags, result));
    }
    probe.receiver = outerReceiver;
    EXPECT_TRUE(DXGIShared::TryForwardPresentVTableCall(probe.receiver, kInterval, kFlags, result));
    EXPECT_EQ(probe.presentCalls, 2u);
    EXPECT_EQ(result, S_FALSE);
}

TEST_F(PresentVTableFixture, PresentForwardsExactArgumentsAndResultWithoutReusingAnActiveLink) {
    const auto present = reinterpret_cast<PFN_Present>(vtable_[8]);
    EXPECT_EQ(present(probe.receiver, kInterval, kFlags), S_FALSE);
    EXPECT_EQ(probe.presentCalls, 1u);
    EXPECT_EQ(probe.present1Calls, 0u);
    ExpectScopeClosed();
}

TEST_F(PresentVTableFixture, Present1ForwardsItsParametersAndResultWithoutBorrowingPresent) {
    const auto present1 = reinterpret_cast<PFN_Present1>(vtable_[22]);
    EXPECT_EQ(present1(probe.receiver, kInterval, kFlags, &parameters_), DXGI_STATUS_OCCLUDED);
    EXPECT_EQ(probe.presentCalls, 0u);
    EXPECT_EQ(probe.present1Calls, 1u);
    ExpectScopeClosed();
}

TEST_F(PresentVTableFixture, ReentrantVTableForwardingPresentsDistinctNestedSwapchainAndBreaksCycles) {
    auto* outerReceiver = probe.receiver;
    void** innerVTable = vtable_.data();
    auto* innerReceiver = reinterpret_cast<IDXGISwapChain*>(&innerVTable);
    HRESULT result = E_UNEXPECTED;

    DXGIShared::detail::ScopedVTableCall<PFN_Present> outer(outerReceiver, &ForeignPresent);
    {
        // Same-swapchain recursion (outer -> outer) must be rejected so the caller breaks the loop.
        DXGIShared::detail::ScopedVTableCall<PFN_Present> sameLoop(outerReceiver, &ForeignPresent);
        EXPECT_TRUE(DXGIShared::detail::ScopedVTableCall<PFN_Present>::IsReceiverActiveInEnclosingCall(outerReceiver));
        EXPECT_FALSE(DXGIShared::TryForwardReentrantPresentVTableCall(outerReceiver, kInterval, kFlags, result));
        EXPECT_EQ(probe.presentCalls, 0u);
        EXPECT_EQ(result, E_UNEXPECTED);
    }
    {
        // Distinct nested swapchain (outer -> inner) sharing the hooked vtable must forward.
        DXGIShared::detail::ScopedVTableCall<PFN_Present> inner(innerReceiver, &ForeignPresent);
        EXPECT_FALSE(DXGIShared::detail::ScopedVTableCall<PFN_Present>::IsReceiverActiveInEnclosingCall(innerReceiver));
        probe.receiver = innerReceiver;
        EXPECT_TRUE(DXGIShared::TryForwardReentrantPresentVTableCall(innerReceiver, kInterval, kFlags, result));
        EXPECT_EQ(result, S_FALSE);
        EXPECT_EQ(probe.presentCalls, 1u);

        // Mutual recursion (outer -> inner -> outer) must also be detected and rejected.
        DXGIShared::detail::ScopedVTableCall<PFN_Present> mutualLoop(outerReceiver, &ForeignPresent);
        EXPECT_TRUE(DXGIShared::detail::ScopedVTableCall<PFN_Present>::IsReceiverActiveInEnclosingCall(outerReceiver));
        result = E_UNEXPECTED;
        EXPECT_FALSE(DXGIShared::TryForwardReentrantPresentVTableCall(outerReceiver, kInterval, kFlags, result));
        EXPECT_EQ(probe.presentCalls, 1u);
        EXPECT_EQ(result, E_UNEXPECTED);
    }
    probe.receiver = outerReceiver;
}

TEST_F(PresentVTableFixture, ReentrantVTableForwardingHandlesPresent1NestedSwapchainsAndCycles) {
    auto* outerReceiver = probe.receiver;
    void** innerVTable = vtable_.data();
    auto* innerReceiver = reinterpret_cast<IDXGISwapChain*>(&innerVTable);
    HRESULT result = E_UNEXPECTED;

    DXGIShared::detail::ScopedVTableCall<PFN_Present1> outer(outerReceiver, &ForeignPresent1);
    {
        DXGIShared::detail::ScopedVTableCall<PFN_Present1> sameLoop(outerReceiver, &ForeignPresent1);
        EXPECT_FALSE(
            DXGIShared::TryForwardReentrantPresent1VTableCall(outerReceiver, kInterval, kFlags, &parameters_, result));
        EXPECT_EQ(probe.present1Calls, 0u);
    }
    {
        DXGIShared::detail::ScopedVTableCall<PFN_Present1> inner(innerReceiver, &ForeignPresent1);
        probe.receiver = innerReceiver;
        EXPECT_TRUE(
            DXGIShared::TryForwardReentrantPresent1VTableCall(innerReceiver, kInterval, kFlags, &parameters_, result));
        EXPECT_EQ(result, DXGI_STATUS_OCCLUDED);
        EXPECT_EQ(probe.present1Calls, 1u);
    }
    probe.receiver = outerReceiver;
}
}  // namespace
