#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <string>
#include <thread>

#include "hang_limit.h"
#include "hook/d3d12/dx12_overlay_policy.h"
#include "hook/present/swapchain_liveness.h"
#include "hook/wrappers/dxgi_destruction_callback_context.h"
#include "source_fragment_reader.h"

// ---------------------------------------------------------------------------
// Strange Brigade DX12 closed with STATUS_HEAP_CORRUPTION (0xC0000374) while OptiScaler,
// Special K, ReShade and the Steam overlay were injected (session 20260819_000437). The stack was
// CWrapDXGISwapChain::Release -> ~CWrapDXGISwapChain -> OptiScaler -> free -> RtlFreeHeap failure:
// the destructor's "net-zero" post-destruction refcount probe AddRef'd a chain its own promoted
// releases had just destroyed, and the matching Release then ran the proxy's destructor a SECOND
// time.
//
// The VirtualQuery/AV-guard the probe relied on can never detect that: a freed heap block stays
// MEM_COMMIT, its vtable pointer still resolves to real code, and the AddRef therefore SUCCEEDS on
// a corpse. The only sound rule is ownership - never call a virtual method on a COM object without
// holding a reference to it.
// ---------------------------------------------------------------------------

namespace {

std::string ReadProjectSource(const std::string& relativePath) {
    namespace fs = std::filesystem;
    const fs::path path = fs::current_path() / fs::path(relativePath);
    EXPECT_TRUE(fs::exists(path)) << path.string();
    const std::string text = ce::test_source::ReadLogicalSource(path);
    EXPECT_FALSE(text.empty()) << path.string();
    return text;
}

}  // namespace

TEST(SwapChainProbeLifetimeTest, DestructorHoldsItsOwnReferenceWheneverCEStillOwnsOne) {
    using ce::dx12_overlay_policy::ShouldHoldRealSwapchainDiagnosticReferenceDuringWrapperDestructor;

    // Promoted IDXGISwapChain1..4 references are CE-owned, so a reference can be taken safely - and
    // must be, because those promoted releases are exactly what destroyed OptiScaler's proxy.
    EXPECT_TRUE(ShouldHoldRealSwapchainDiagnosticReferenceDuringWrapperDestructor(
        /*realSwapchainAvailable=*/true, /*streamlineRuntimeNonRetaining=*/false,
        /*holdsPromotedReference=*/true, /*releasesBaseReference=*/false));

    // Base reference only (no promoted interfaces) is still a CE-owned reference.
    EXPECT_TRUE(ShouldHoldRealSwapchainDiagnosticReferenceDuringWrapperDestructor(true, false, false, true));
    EXPECT_TRUE(ShouldHoldRealSwapchainDiagnosticReferenceDuringWrapperDestructor(true, false, true, true));

    // CE owns nothing on the chain: there is no reference to take, and nothing may be touched.
    EXPECT_FALSE(ShouldHoldRealSwapchainDiagnosticReferenceDuringWrapperDestructor(true, false, false, false));

    // No real chain at all.
    EXPECT_FALSE(ShouldHoldRealSwapchainDiagnosticReferenceDuringWrapperDestructor(false, false, true, true));

    // The non-retaining Streamline-runtime wrapper borrows the runtime's creation reference and must
    // never add one: an extra ref pins the old chain across Streamline's FG recreation.
    EXPECT_FALSE(ShouldHoldRealSwapchainDiagnosticReferenceDuringWrapperDestructor(true, true, true, true));
    EXPECT_FALSE(ShouldHoldRealSwapchainDiagnosticReferenceDuringWrapperDestructor(true, true, false, true));
}

TEST(SwapChainProbeLifetimeTest, DestructorTakesTheReferenceBeforeReleasingAndDropsItLast) {
    const std::string wrapper = ReadProjectSource("hook/wrappers/dxgi_swapchain_wrap_lifetime.cpp");

    const size_t decision = wrapper.find("ShouldHoldRealSwapchainDiagnosticReferenceDuringWrapperDestructor(");
    ASSERT_NE(decision, std::string::npos) << "the destructor must decide whether it may hold a reference";
    const size_t guardAddRef = wrapper.find("pRealToFree->AddRef();", decision);
    ASSERT_NE(guardAddRef, std::string::npos);
    const size_t firstPromotedRelease = wrapper.find("pReal4ToFree->Release();");
    ASSERT_NE(firstPromotedRelease, std::string::npos);
    EXPECT_LT(guardAddRef, firstPromotedRelease)
        << "the diagnostic reference must be taken BEFORE the promoted releases - after them the chain "
           "can already be freed, which is the 20260819_000437 heap corruption";

    const size_t residualRelease = wrapper.find("residualRefs = pRealToFree->Release();");
    ASSERT_NE(residualRelease, std::string::npos)
        << "the diagnostic reference must be dropped explicitly, and its return value is the residual count";
    const size_t probeLog = wrapper.find("post-destruction real refcount=%u");
    ASSERT_NE(probeLog, std::string::npos);
    EXPECT_LT(probeLog, residualRelease) << "every diagnostic must run while the reference is still held";
    const size_t attribution = wrapper.find("FinishSwapchainLifetimeAttribution(pRealToFree)");
    ASSERT_NE(attribution, std::string::npos);
    EXPECT_LT(attribution, residualRelease);

    // Nothing may dereference the chain after the final release.
    const std::string residualStatement = "residualRefs = pRealToFree->Release();";
    EXPECT_EQ(wrapper.find("pRealToFree->", residualRelease + residualStatement.size()), std::string::npos)
        << "the real chain must never be touched again after CE drops its last reference";

    // The discredited liveness test must not come back in this destructor.
    EXPECT_EQ(wrapper.find("VirtualQuery"), std::string::npos)
        << "VirtualQuery cannot distinguish a live COM object from a freed one - a freed heap block "
           "stays MEM_COMMIT - so it must not be used to justify touching the chain";
}

TEST(SwapChainProbeLifetimeTest, PinDiagnosticsNeverDereferenceRawTrackedPointers) {
    const std::string tracking = ReadProjectSource("hook/d3d12/dx12_hook_swapchain_tracking.cpp");

    const size_t diagnostics = tracking.find("void LogAccessDeniedSwapchainPinDiagnostics(");
    ASSERT_NE(diagnostics, std::string::npos);
    const size_t diagnosticsEnd = tracking.find("\n}\n", diagnostics);
    ASSERT_NE(diagnosticsEnd, std::string::npos);
    const std::string body = tracking.substr(diagnostics, diagnosticsEnd - diagnostics);

    // The tracked pointers are raw and nothing removes them when a chain dies, so any call through
    // them can hit a corpse - including the AddRef/Release "probe" this used to do.
    EXPECT_EQ(body.find("chain->AddRef()"), std::string::npos);
    EXPECT_EQ(body.find("chain->Release()"), std::string::npos);
    EXPECT_EQ(body.find("VirtualQuery"), std::string::npos);
    EXPECT_NE(body.find("ce::swapchain_liveness::Query(chain)"), std::string::npos)
        << "the residual pin count must come from CE's own recorded observation instead";

    // Re-tracking an address means a live chain sits there now, so a stale note must be dropped.
    EXPECT_NE(tracking.find("ce::swapchain_liveness::ForgetNote(pSwapChain);"), std::string::npos);
}

TEST(SwapChainLivenessLedgerTest, RecordsAndForgetsObservations) {
    ce::swapchain_liveness::ResetForTesting();

    const void* chainA = reinterpret_cast<const void*>(0x1000);
    const void* chainB = reinterpret_cast<const void*>(0x2000);

    EXPECT_FALSE(ce::swapchain_liveness::Query(chainA).known);
    EXPECT_FALSE(ce::swapchain_liveness::Query(nullptr).known);

    ce::swapchain_liveness::NoteCeReleasedLastOwnedReference(chainA, 3);
    const auto noteA = ce::swapchain_liveness::Query(chainA);
    EXPECT_TRUE(noteA.known);
    EXPECT_TRUE(noteA.ceReleasedLastOwnedReference);
    EXPECT_EQ(noteA.residualRefsAtCeRelease, 3u);

    // The common case: CE's last release destroyed the chain, so nothing pins it.
    ce::swapchain_liveness::NoteCeReleasedLastOwnedReference(chainB, 0);
    const auto noteB = ce::swapchain_liveness::Query(chainB);
    EXPECT_TRUE(noteB.known);
    EXPECT_TRUE(noteB.ceReleasedLastOwnedReference);
    EXPECT_EQ(noteB.residualRefsAtCeRelease, 0u);

    // A live chain reusing the address invalidates the note; the allocator recycles addresses and a
    // dead chain's pin count must never be attributed to a live one.
    ce::swapchain_liveness::ForgetNote(chainA);
    EXPECT_FALSE(ce::swapchain_liveness::Query(chainA).known);
    EXPECT_TRUE(ce::swapchain_liveness::Query(chainB).known);

    ce::swapchain_liveness::ForgetNote(nullptr);
    ce::swapchain_liveness::NoteCeReleasedLastOwnedReference(nullptr, 5);
    EXPECT_EQ(ce::swapchain_liveness::NoteCount(), 1u);

    ce::swapchain_liveness::ResetForTesting();
    EXPECT_EQ(ce::swapchain_liveness::NoteCount(), 0u);
}

TEST(SwapChainLivenessLedgerTest, StaysBoundedAcrossManySwapchainRecreations) {
    ce::swapchain_liveness::ResetForTesting();

    const size_t maxNotes = ce::swapchain_liveness::MaxNotes();
    ASSERT_GT(maxNotes, 0u);
    const size_t recorded = maxNotes * 4;
    for (size_t i = 1; i <= recorded; ++i) {
        ce::swapchain_liveness::NoteCeReleasedLastOwnedReference(
            reinterpret_cast<const void*>(i * 0x100), static_cast<unsigned long>(i));
    }
    EXPECT_EQ(ce::swapchain_liveness::NoteCount(), maxNotes)
        << "FG switching recreates swapchains for hours; the ledger must not grow without limit";

    // The newest observation survives, the oldest is evicted.
    EXPECT_TRUE(ce::swapchain_liveness::Query(reinterpret_cast<const void*>(recorded * 0x100)).known);
    EXPECT_FALSE(ce::swapchain_liveness::Query(reinterpret_cast<const void*>(0x100)).known);

    // Re-recording an address must not add a second insertion-order entry for it.
    const void* repeated = reinterpret_cast<const void*>(recorded * 0x100);
    for (int i = 0; i < 10; ++i) {
        ce::swapchain_liveness::NoteCeReleasedLastOwnedReference(repeated, 7);
    }
    EXPECT_EQ(ce::swapchain_liveness::NoteCount(), maxNotes);
    EXPECT_EQ(ce::swapchain_liveness::Query(repeated).residualRefsAtCeRelease, 7u);

    ce::swapchain_liveness::ResetForTesting();
}

TEST(SwapChainProbeLifetimeTest, PromoteInterfacesDoesNotDuplicateReferencesWhenAlreadyPopulated) {
    const std::string present = ReadProjectSource("hook/wrappers/dxgi_swapchain_wrap_present.cpp");

    const size_t promote = present.find("void CWrapDXGISwapChain::PromoteInterfaces()");
    ASSERT_NE(promote, std::string::npos);
    const size_t promoteEnd = present.find("\n}\n", promote);
    ASSERT_NE(promoteEnd, std::string::npos);
    const std::string body = present.substr(promote, promoteEnd - promote);

    // When wrapping IDXGISwapChain1..4, the constructor already stores and AddRefs m_pReal1..N.
    // Promoting interfaces must check !m_pRealN before calling QueryInterface so it never overwrites
    // an existing interface pointer and leaks the duplicate reference (dumps 20260904_143301).
    EXPECT_NE(body.find("if (!m_pReal1 && SUCCEEDED(m_pReal->QueryInterface(IID_PPV_ARGS(&m_pReal1))))"),
              std::string::npos);
    EXPECT_NE(body.find("if (!m_pReal2 && SUCCEEDED(m_pReal->QueryInterface(IID_PPV_ARGS(&m_pReal2))))"),
              std::string::npos);
    EXPECT_NE(body.find("if (!m_pReal3 && SUCCEEDED(m_pReal->QueryInterface(IID_PPV_ARGS(&m_pReal3))))"),
              std::string::npos);
    EXPECT_NE(body.find("if (!m_pReal4 && SUCCEEDED(m_pReal->QueryInterface(IID_PPV_ARGS(&m_pReal4))))"),
              std::string::npos);
}

TEST(SwapChainProbeLifetimeTest, GlobalSwapchainDetoursConsumeFactoryReferenceAfterWrapping) {
    const std::string create = ReadProjectSource("hook/d3d12/dx12_hook_swapchain_create.cpp");

    const size_t createGlobal = create.find("HRESULT STDMETHODCALLTYPE DetourCreateSwapChainGlobal(");
    ASSERT_NE(createGlobal, std::string::npos);

    // The factory returns an owning reference (ref=1). CWrapDXGISwapChain constructor AddRefs (ref=2).
    // The detour must consume the factory's returned reference so the caller's eventual wrapper Release
    // drops the real swapchain to 0 instead of leaking a reference.
    const size_t wrapSite = create.find("*ppSwapChain = new CWrapDXGISwapChain(*ppSwapChain, pDevice);", createGlobal);
    ASSERT_NE(wrapSite, std::string::npos);
    const size_t releaseSite = create.find("pReal->Release();", wrapSite);
    EXPECT_NE(releaseSite, std::string::npos);

    const size_t createHwndGlobal = create.find("HRESULT STDMETHODCALLTYPE DetourCreateSwapChainForHwndGlobal(");
    ASSERT_NE(createHwndGlobal, std::string::npos);
    EXPECT_GT(createHwndGlobal, releaseSite);

    const size_t wrapHwndSite =
        create.find("*ppSC = (IDXGISwapChain1*)new CWrapDXGISwapChain(pReal, pDevice);", createHwndGlobal);
    ASSERT_NE(wrapHwndSite, std::string::npos);
    const size_t releaseHwndSite = create.find("pReal->Release();", wrapHwndSite);
    EXPECT_NE(releaseHwndSite, std::string::npos);
}

TEST(SwapChainProbeLifetimeTest, StreamlineLifecyclePreservesRuntimeAcrossModeSwitches) {
    const std::string render = ReadProjectSource("testapp/dx12_fg_switch_render.cpp");

    // Mode transitions to FSR or Native OFF must NOT unload Streamline mid-process.
    // Unloading sl.interposer.dll frees sl.dlss_g.dll while NVIDIA driver (160_E658703.bin)
    // retains registered telemetry callback pointers, causing DEP crash 0xC0000005 on DLSS return.
    const size_t fsrFunc = render.find("bool ReinitializeDX12ForFSR(");
    ASSERT_NE(fsrFunc, std::string::npos);
    const size_t fsrFuncEnd = render.find("\n}\n", fsrFunc);
    ASSERT_NE(fsrFuncEnd, std::string::npos);
    const std::string fsrBody = render.substr(fsrFunc, fsrFuncEnd - fsrFunc);
    EXPECT_EQ(fsrBody.find("ShutdownStreamlineSerialized"), std::string::npos);

    const size_t offFunc = render.find("bool ReinitializeDX12ForNativeOff(");
    ASSERT_NE(offFunc, std::string::npos);
    const size_t offFuncEnd = render.find("\n}\n", offFunc);
    ASSERT_NE(offFuncEnd, std::string::npos);
    const std::string offBody = render.substr(offFunc, offFuncEnd - offFunc);
    EXPECT_EQ(offBody.find("ShutdownStreamlineSerialized"), std::string::npos);

    const std::string swapchain = ReadProjectSource("testapp/dx12_fg_switch_swapchain.cpp");
    EXPECT_NE(swapchain.find("bool CreateSwapChainResources(HWND hwnd, bool useFfxSwapChain, bool useStreamlineSwapChain"),
              std::string::npos);
}

// Session testappslowswitchtodlssfgstoppedworkingfromfsrfgtodlssfg: after DLSS -> FSR the renderer
// re-created its device and asked Streamline to bind it again. slSetD3DDevice succeeds once per slInit
// and returned eErrorInvalidIntegration (19), which the app recorded as "unbound" and then refused every
// later FSR -> DLSS switch. Only BindStreamlineDevice may call it, and it must reuse an existing binding.
TEST(SwapChainProbeLifetimeTest, StreamlineDeviceBindingIsRequestedOncePerStreamlineInit) {
    const std::string streamline = ReadProjectSource("testapp/dx12_fg_switch_streamline.cpp");
    ASSERT_FALSE(streamline.empty());
    const char* callers[] = {"testapp/dx12_fg_switch_render.cpp", "testapp/dx12_fg_switch_swapchain.cpp",
                             "testapp/dx12_fg_switch_test.cpp", "testapp/dx12_fg_switch_render_switch.cpp"};
    for (const char* path : callers) {
        const std::string source = ReadProjectSource(path);
        ASSERT_FALSE(source.empty()) << path;
        EXPECT_EQ(source.find("g_SlSetD3DDevice("), std::string::npos) << path;
    }

    const size_t bind = streamline.find("bool BindStreamlineDevice(const char* reason)");
    ASSERT_NE(bind, std::string::npos);
    const size_t bindEnd = streamline.find("\n}\n", bind);
    ASSERT_NE(bindEnd, std::string::npos);
    const std::string body = streamline.substr(bind, bindEnd - bind);
    const size_t reuse = body.find("if (dx12_fg_switch_test_g_SlBoundDevice)");
    const size_t call = body.find("dx12_fg_switch_test_g_SlSetD3DDevice(g_Device.Get())");
    ASSERT_NE(reuse, std::string::npos);
    ASSERT_NE(call, std::string::npos);
    EXPECT_LT(reuse, call);
    EXPECT_NE(body.find("dx12_fg_switch_test_g_SlBoundDevice = g_Device"), std::string::npos);
    EXPECT_EQ(streamline.find("g_SlSetD3DDevice(", bindEnd), std::string::npos);
    EXPECT_NE(streamline.find("dx12_fg_switch_test_g_SlBoundDevice.Reset()"), std::string::npos);
}

// Session 20260925_042117 (DLSS -> OFF -> DLSS): the switch app tagged the native OFF swapchain's back
// buffers as kBufferTypeBackbuffer. sl.dlss_g kept that swapchain (the dump shows it and all three back
// buffers in sl.dlss_g-owned heap nodes after the app released everything), so Streamline's next swapchain
// on the window failed with E_ACCESSDENIED. Only a back buffer Streamline presents may be tagged.
TEST(SwapChainProbeLifetimeTest, StreamlineBackbufferTagOnlyForStreamlinePresentedSwapchain) {
    const std::string streamline = ReadProjectSource("testapp/dx12_fg_switch_streamline.cpp");
    const size_t submit = streamline.find("void SubmitStreamlineFrameInputs(sl::FrameToken* token, UINT frameIndex)");
    ASSERT_NE(submit, std::string::npos);
    const size_t submitEnd = streamline.find("\n}\n", submit);
    ASSERT_NE(submitEnd, std::string::npos);
    const std::string body = streamline.substr(submit, submitEnd - submit);

    const size_t gate = body.find("if (dx12_fg_switch_test_g_SwapChainUsesStreamline) {");
    const size_t backbufferTag = body.find("sl::kBufferTypeBackbuffer");
    ASSERT_NE(gate, std::string::npos);
    ASSERT_NE(backbufferTag, std::string::npos);
    EXPECT_LT(gate, backbufferTag);
    EXPECT_EQ(body.find("sl::kBufferTypeBackbuffer", backbufferTag + 1), std::string::npos);
    const size_t gateEnd = body.find("} else {", gate);
    ASSERT_NE(gateEnd, std::string::npos);
    EXPECT_LT(backbufferTag, gateEnd);
}

// BioShock (2007, x86 DX10) crashed in ntdll!RtlAcquireSRWLockExclusive with a WRITE AV at
// CWrapDXGISwapChain::DestructionCallback+0x1c (session 20261231_165332). Commit 13b8bc7ed fixed
// kDestructionNotifierGuid so QueryInterface succeeded, exposing that the local
// ID3DDestructionNotifier methods omitted STDMETHODCALLTYPE (__stdcall). On x86, __thiscall passes
// `this` in ECX while dxgi.dll reads `this` from [esp+4] and dereferences pCallbackFn as the
// swapchain pointer.
TEST(SwapChainProbeLifetimeTest, DestructionNotifierUsesStdcallAbi) {
    const std::string wrapper = ReadProjectSource("hook/wrappers/dxgi_swapchain_wrap_lifetime.cpp");
    EXPECT_NE(wrapper.find("0xa06eb39a, 0x50da, 0x425b, {0x8c, 0x31, 0x4e, 0xec, 0xd6, 0xc2, 0x70, 0xf3}"),
              std::string::npos);
    EXPECT_NE(wrapper.find("void WINAPI CWrapDXGISwapChain::DestructionCallback("), std::string::npos);
    EXPECT_EQ(wrapper.find("virtual HRESULT RegisterDestructionCallback"), std::string::npos)
        << "RegisterDestructionCallback must use STDMETHODCALLTYPE (__stdcall)";
    EXPECT_EQ(wrapper.find("virtual HRESULT UnregisterDestructionCallback"), std::string::npos)
        << "UnregisterDestructionCallback must use STDMETHODCALLTYPE (__stdcall)";

    for (const char* path : {"hook/wrappers/dxgi_swapchain_wrap_lifetime.cpp",
                             "hook/d3d11/dx11_pre_third_party_capture.cpp",
                             "hook/d3d12/dx12_pre_third_party_capture.cpp"}) {
        const std::string source = ReadProjectSource(path);
        EXPECT_NE(source.find("virtual HRESULT STDMETHODCALLTYPE RegisterDestructionCallback("), std::string::npos)
            << path;
        EXPECT_NE(source.find("virtual HRESULT STDMETHODCALLTYPE UnregisterDestructionCallback("), std::string::npos)
            << path;
    }
}

// ---------------------------------------------------------------------------
// Review finding on the x86 STDMETHODCALLTYPE fix (PR #32): the corrected registration exposed an
// existing use-after-free. On the final-Release path the wrapper destructor deliberately skips
// UnregisterDestructionCallback (it can trip DXGI internal debug breakpoints with Streamline/FFX/
// third-party overlays during startup), so DXGI keeps the registered callback with its pData
// pointer. Foreign overlays (RTSS/Steam) can hold references that pin the real chain past the
// wrapper's deletion (session 20260813_211734: 3 foreign refs remained); the chain's eventual
// destruction then dispatched DestructionCallback with the FREED wrapper as pData. The fix hands
// DXGI an independently owned, safely invalidated context instead
// (hook/wrappers/dxgi_destruction_callback_context.h). The tests below drive that context
// directly, including the retain-the-real-chain-beyond-wrapper-deletion scenario.
// ---------------------------------------------------------------------------

namespace {

// Stands in for CWrapDXGISwapChain: the callback body touches it exactly like the real body
// touches the wrapper (lock, flag store, pointer writes).
struct FakeWrapper {
    std::atomic<int> touches{0};
};

// Waits until the condition holds; gives up only at the shared hang limit (an upper bound for
// a hang, never a timing expectation).
template <typename Condition>
bool WaitForCondition(const Condition& condition) {
    const auto deadline = std::chrono::steady_clock::now() + ce::test_support::kHangLimit;
    while (!condition()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::yield();
    }
    return true;
}

// True when the guard statement at guardPos is immediately followed by its own `return;` with
// only whitespace in between - i.e. the executable guard AND its return, not some later return
// in the same function and not comment text mentioning the condition.
bool GuardReturnImmediatelyFollows(const std::string& text, size_t guardPos, const std::string& guardText) {
    const size_t returnPos = text.find("return;", guardPos + guardText.size());
    if (returnPos == std::string::npos) {
        return false;
    }
    const std::string between = text.substr(guardPos + guardText.size(), returnPos - guardPos - guardText.size());
    return between.find_first_not_of(" \t\r\n") == std::string::npos;
}

}  // namespace

TEST(SwapChainDestructionCallbackContextTest, DispatchAfterWrapperDeletionIsSafeNoOp) {
    using Context = ce::swapchain_destruction::CallbackContext<FakeWrapper>;
    const uint32_t liveBefore = Context::LiveCountForTesting();

    auto* wrapper = new FakeWrapper();
    auto* context = new Context(wrapper);

    // Final-Release path: the destructor skips the unregister (Streamline/FFX constraint),
    // invalidates the context and drops the wrapper's hold. A foreign client retains the real
    // chain, so the registration - and with it the context - stays live.
    context->Invalidate();
    context->ReleaseWrapperHold(/*registrationGone=*/false);
    delete wrapper;  // the wrapper's memory is freed while the registration is still live

    // The foreign client finally releases: DXGI destroys the chain and dispatches the
    // still-registered callback. This must be a safe no-op that never runs the body (which
    // would dereference the freed wrapper) and frees the context exactly once.
    std::atomic<bool> bodyRan{false};
    EXPECT_FALSE(context->Dispatch([&](FakeWrapper*) { bodyRan.store(true, std::memory_order_relaxed); }));
    EXPECT_FALSE(bodyRan.load(std::memory_order_relaxed));
    EXPECT_EQ(Context::LiveCountForTesting(), liveBefore);
}

TEST(SwapChainDestructionCallbackContextTest, DispatchWhileWrapperAliveRunsBodyAndKeepsContextForWrapper) {
    using Context = ce::swapchain_destruction::CallbackContext<FakeWrapper>;
    const uint32_t liveBefore = Context::LiveCountForTesting();

    auto* wrapper = new FakeWrapper();
    auto* context = new Context(wrapper);

    // FSR FG swapchain recreation: the real chain is destroyed while the wrapper is still
    // alive, so the callback must still run its body against the live wrapper (nulling
    // m_pReal etc.).
    std::atomic<bool> bodyRan{false};
    EXPECT_TRUE(context->Dispatch([&](FakeWrapper* target) {
        EXPECT_EQ(target, wrapper);
        target->touches.fetch_add(1, std::memory_order_relaxed);
        bodyRan.store(true, std::memory_order_relaxed);
    }));
    EXPECT_TRUE(bodyRan.load(std::memory_order_relaxed));
    EXPECT_EQ(wrapper->touches.load(std::memory_order_relaxed), 1);
    // The dispatch consumed the registration hold; the wrapper's hold keeps the context alive.
    EXPECT_EQ(Context::LiveCountForTesting(), liveBefore + 1);

    // The wrapper is destroyed later (its real-chain pointer was nulled by the body, so the
    // destructor skips the unregister): invalidate + drop the wrapper hold frees the context
    // exactly once.
    context->Invalidate();
    context->ReleaseWrapperHold(/*registrationGone=*/false);
    EXPECT_EQ(Context::LiveCountForTesting(), liveBefore);
    delete wrapper;
}

TEST(SwapChainDestructionCallbackContextTest, SucceededUnregisterFreesContextWithWrapper) {
    using Context = ce::swapchain_destruction::CallbackContext<FakeWrapper>;
    const uint32_t liveBefore = Context::LiveCountForTesting();

    auto* wrapper = new FakeWrapper();
    auto* context = new Context(wrapper);

    // Non-releasing destructor path: the unregister succeeds, so DXGI will never dispatch
    // again and both holds drop with the wrapper.
    context->Invalidate();
    context->ReleaseWrapperHold(/*registrationGone=*/true);
    EXPECT_EQ(Context::LiveCountForTesting(), liveBefore);
    delete wrapper;
}

TEST(SwapChainDestructionCallbackContextTest, InvalidateDrainsInFlightDispatchBeforeWrapperMemoryIsFreed) {
    using Context = ce::swapchain_destruction::CallbackContext<FakeWrapper>;
    const uint32_t liveBefore = Context::LiveCountForTesting();
    std::atomic<int> bodiesRan{0};
    std::atomic<int> touchesAfterFree{0};

    // DXGI dispatching the callback on a foreign thread while the wrapper destructor runs on
    // another. The body is held in flight until the destructor's Invalidate() has provably
    // entered its drain wait: Invalidate() holds the context mutex from publishing the
    // invalidated flag until it blocks there, so observing the flag through the mutex means
    // the drain is actively waiting. The destroyer frees the wrapper's memory immediately
    // after its hold release, like `delete this` at the end of the destructor. No fatal
    // assertion runs while the threads are joinable: outcomes are collected, the body is
    // always released and both threads always joined first.
    for (int iteration = 0; iteration < 64; ++iteration) {
        auto* wrapper = new FakeWrapper();
        auto* context = new Context(wrapper);

        std::atomic<bool> bodyEntered{false};
        std::atomic<bool> releaseBody{false};
        std::atomic<bool> wrapperFreed{false};

        std::thread dispatcher([&] {
            context->Dispatch([&](FakeWrapper* target) {
                EXPECT_EQ(target, wrapper);
                bodiesRan.fetch_add(1, std::memory_order_relaxed);
                bodyEntered.store(true, std::memory_order_release);
                // Unbounded on purpose: main sets releaseBody on every path below, and only
                // while the body waits is the registration hold provably held - which is what
                // keeps the context alive during main's observation of it.
                while (!releaseBody.load(std::memory_order_acquire)) {
                    std::this_thread::yield();
                }
                if (wrapperFreed.load(std::memory_order_acquire)) {
                    touchesAfterFree.fetch_add(1, std::memory_order_relaxed);
                }
                target->touches.fetch_add(1, std::memory_order_relaxed);
            });
        });

        const bool entered = WaitForCondition([&] { return bodyEntered.load(std::memory_order_acquire); });

        std::thread destroyer([&] {
            context->Invalidate();
            context->ReleaseWrapperHold(/*registrationGone=*/false);
            delete wrapper;
            wrapperFreed.store(true, std::memory_order_release);
        });

        // True only once Invalidate() has published the flag and blocked in the drain wait
        // (it holds the mutex until then). Observed only while the body is provably still
        // inside Dispatch (entered): its registration hold then keeps the context alive for
        // the observer.
        const bool drainEntered = entered && WaitForCondition([&] { return context->InvalidatedForTesting(); });

        releaseBody.store(true, std::memory_order_release);
        dispatcher.join();
        destroyer.join();

        EXPECT_TRUE(entered) << "dispatch body never entered (iteration " << iteration << ")";
        EXPECT_TRUE(drainEntered) << "invalidation never became visible; the drain was not exercised (iteration "
                                  << iteration << ")";
        // The dispatcher's Dispatch dropped the registration hold when it returned; the
        // destroyer's ReleaseWrapperHold dropped the wrapper hold. Whichever dropped last
        // freed the context - nothing may touch it now.
    }

    EXPECT_EQ(bodiesRan.load(std::memory_order_relaxed), 64);
    EXPECT_EQ(touchesAfterFree.load(std::memory_order_relaxed), 0)
        << "an in-flight callback body touched the wrapper after its memory was freed";
    EXPECT_EQ(Context::LiveCountForTesting(), liveBefore);
}

TEST(SwapChainProbeLifetimeTest, DestructionCallbackContextReplacesRawWrapperPData) {
    const std::string wrapper = ReadProjectSource("hook/wrappers/dxgi_swapchain_wrap_lifetime.cpp");

    // pData must be the independently owned context, never the raw wrapper pointer.
    const size_t registerCall = wrapper.find("RegisterDestructionCallback(reinterpret_cast<void*>(&DestructionCallback)");
    ASSERT_NE(registerCall, std::string::npos);
    const size_t callEnd = wrapper.find(';', registerCall);
    ASSERT_NE(callEnd, std::string::npos);
    const std::string call = wrapper.substr(registerCall, callEnd - registerCall);
    EXPECT_EQ(call.find("this"), std::string::npos)
        << "pData = this lets DXGI dispatch the callback into freed wrapper memory";
    EXPECT_NE(call.find("context"), std::string::npos);

    // Process teardown: the callback entry must no-op on IsProcessTerminating() BEFORE
    // Dispatch locks the context mutex - a thread terminated while holding that mutex would
    // otherwise hang the dispatch under the loader lock. Match the executable guard statement
    // and its own return, not the comments that mention IsProcessTerminating().
    const std::string kTerminatingGuard = "if (IsProcessTerminating())";
    const size_t callbackEntry = wrapper.find("void WINAPI CWrapDXGISwapChain::DestructionCallback(void* pData)");
    ASSERT_NE(callbackEntry, std::string::npos);
    const size_t callbackGuard = wrapper.find(kTerminatingGuard, callbackEntry);
    ASSERT_NE(callbackGuard, std::string::npos);
    EXPECT_TRUE(GuardReturnImmediatelyFollows(wrapper, callbackGuard, kTerminatingGuard))
        << "the callback entry must return immediately on IsProcessTerminating() before Dispatch";
    const size_t callbackDispatch = wrapper.find("context->Dispatch(", callbackEntry);
    ASSERT_NE(callbackDispatch, std::string::npos);
    EXPECT_LT(callbackGuard, callbackDispatch)
        << "the teardown guard must run before Dispatch locks the context mutex";

    // The destructor must invalidate the context before any early return that still frees the
    // wrapper's memory - the shutdown path skips the unregister too - and must skip the
    // context entirely on IsProcessTerminating() (a terminated mutex holder must not hang
    // Invalidate() under the loader lock; reclamation is left to Windows). Same rule: match
    // the executable if and its own return, and match the shutdown log by its quoted literal.
    const size_t dtor = wrapper.find("CWrapDXGISwapChain::~CWrapDXGISwapChain()");
    ASSERT_NE(dtor, std::string::npos);
    const size_t dtorGuard = wrapper.find(kTerminatingGuard, dtor);
    ASSERT_NE(dtorGuard, std::string::npos);
    EXPECT_TRUE(GuardReturnImmediatelyFollows(wrapper, dtorGuard, kTerminatingGuard))
        << "the destructor must return immediately on IsProcessTerminating(), before touching the context";
    const size_t invalidate = wrapper.find("destructionContext->Invalidate()", dtor);
    ASSERT_NE(invalidate, std::string::npos);
    EXPECT_LT(dtorGuard, invalidate)
        << "the destructor must skip the context entirely during process teardown";
    const size_t shutdownLog = wrapper.find("\"skipping cleanup\"", dtor);
    ASSERT_NE(shutdownLog, std::string::npos);
    EXPECT_LT(invalidate, shutdownLog)
        << "the shutdown early-return also frees the wrapper while the registration can still be live";
    EXPECT_NE(wrapper.find("destructionContext->ReleaseWrapperHold(", invalidate), std::string::npos)
        << "the destructor must drop the wrapper's hold on the context";
}

// Review round 3: Release()/AddRef() did loader-lock-unsafe work (WrapperLog file I/O, mirrored
// DXGI calls) on the final-release path before reaching the guarded destructor. They must step
// aside on IsProcessTerminating() before any of that, and IsWrapperZombie() must treat teardown
// as zombie so the SetPrivateData family steps aside too. All anchors below match executable
// statements - the comments above the guards deliberately do not contain them.
TEST(SwapChainProbeLifetimeTest, WrapperRefcountEntryPointsStepAsideDuringProcessTeardown) {
    const std::string com = ReadProjectSource("hook/wrappers/dxgi_swapchain_wrap_com.cpp");

    const size_t releaseFn = com.find("ULONG STDMETHODCALLTYPE CWrapDXGISwapChain::Release()");
    ASSERT_NE(releaseFn, std::string::npos);
    const size_t releaseGuard = com.find("|| IsProcessTerminating())", releaseFn);
    ASSERT_NE(releaseGuard, std::string::npos)
        << "Release() must guard on IsProcessTerminating() in addition to the shutdown flag";
    const size_t mirroredRelease = com.find("refs = m_pReal->Release();", releaseFn);
    ASSERT_NE(mirroredRelease, std::string::npos);
    EXPECT_LT(releaseGuard, mirroredRelease)
        << "Release() must step aside during teardown before its mirrored DXGI call";
    const size_t deleteLog = com.find("WrapperLog(\"SwapChain: Deleting wrapper", releaseFn);
    ASSERT_NE(deleteLog, std::string::npos);
    EXPECT_LT(releaseGuard, deleteLog)
        << "Release() must step aside before its final-release logging (loader-lock file I/O)";

    const size_t addRefFn = com.find("ULONG STDMETHODCALLTYPE CWrapDXGISwapChain::AddRef()");
    ASSERT_NE(addRefFn, std::string::npos);
    const size_t addRefGuard = com.find("|| IsProcessTerminating())", addRefFn);
    ASSERT_NE(addRefGuard, std::string::npos)
        << "AddRef() must guard on IsProcessTerminating() in addition to the shutdown flag";
    const size_t mirroredAddRef = com.find("m_pReal->AddRef();", addRefFn);
    ASSERT_NE(mirroredAddRef, std::string::npos);
    EXPECT_LT(addRefGuard, mirroredAddRef)
        << "AddRef() must step aside during teardown before its mirrored DXGI call";

    const size_t zombie = com.find("inline bool CWrapDXGISwapChain::IsWrapperZombie() const");
    ASSERT_NE(zombie, std::string::npos);
    EXPECT_NE(com.find("|| IsProcessTerminating()", zombie), std::string::npos)
        << "IsWrapperZombie() must treat process teardown as zombie so the SetPrivateData family steps aside";
}
