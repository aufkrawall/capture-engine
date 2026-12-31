#include <gtest/gtest.h>

#include <filesystem>
#include <string>

#include "hook/present/dxgi_shared_internal.h"
#include "hook/present/fullscreen_state_unwrap_policy.h"
#include "hook/wrappers/wrapper_base.h"
#include "source_fragment_reader.h"

// ---------------------------------------------------------------------------
// BioShock 2007 (x86, DX10) crashed on Alt+Enter with the Steam overlay loaded:
// CWrapDXGISwapChain::SetFullscreenState forwarded the game's IDXGIOutput - a CE
// wrapper from CWrapDXGIAdapter::EnumOutputs - unchanged into the real swapchain.
// Real DXGI then called vtable slot +0x84 (beyond the wrapper's implemented
// interface set) and executed the IDXGIOutput6 type-name string as code.
//
// Round 1 added the IID_CWrapDXGIOutput marker + ICWrapDXGIOutput accessor to the
// DeWrap contract and unwrapped every wrapper/factory/detour hop. Review round 2
// found the remaining hole: a game can hold a RAW chain (D3D10 compatibility
// mode, preserved identity below a foreign chain, FG bypass) plus a wrapped
// output and call SetFullscreenState directly on the raw chain - no CE wrapper
// hop exists there. DetourSetFullscreenStateUnwrapOnly now sits on the native
// DXGI body below any foreign entry patch (fullscreen_state_unwrap_policy.h) and
// unwraps only pTarget, preserving raw chain identity and the foreign chain
// order. The Streamline bridge hooks were reverted in round 2: target goes by
// value to the plugin callbacks, so unwrapping there cannot change the
// interposer's native call - the native boundary above is what covers it.
// ---------------------------------------------------------------------------

namespace {

// Shared IDXGIOutput stubs; IUnknown stays pure for the concrete fakes.
class FakeOutputStubs : public IDXGIOutput {
public:
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT*, void*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetParent(REFIID, void**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetDesc(DXGI_OUTPUT_DESC*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetDisplayModeList(DXGI_FORMAT, UINT, UINT*, DXGI_MODE_DESC*) override {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE FindClosestMatchingMode(const DXGI_MODE_DESC*, DXGI_MODE_DESC*, IUnknown*) override {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE WaitForVBlank() override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE TakeOwnership(IUnknown*, BOOL) override { return E_NOTIMPL; }
    void STDMETHODCALLTYPE ReleaseOwnership() override {}
    HRESULT STDMETHODCALLTYPE GetGammaControlCapabilities(DXGI_GAMMA_CONTROL_CAPABILITIES*) override {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE SetGammaControl(const DXGI_GAMMA_CONTROL*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetGammaControl(DXGI_GAMMA_CONTROL*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetDisplaySurface(IDXGISurface*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetDisplaySurfaceData(IDXGISurface*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS*) override { return E_NOTIMPL; }
};

// Models a real DXGI output or a foreign overlay's output: only the standard
// output identities are answered, every CE marker IID fails WITHOUT AddRef
// (standard COM behavior for a failed QueryInterface).
class FakeForeignOutput final : public FakeOutputStubs {
public:
    FakeForeignOutput() : m_refs(1) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObj) override {
        if (!ppvObj)
            return E_POINTER;
        *ppvObj = nullptr;
        if (riid == IID_IUnknown || riid == IID_IDXGIObject || riid == IID_IDXGIOutput) {
            AddRef();
            *ppvObj = static_cast<IDXGIOutput*>(this);
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&m_refs); }
    ULONG STDMETHODCALLTYPE Release() override { return InterlockedDecrement(&m_refs); }

    LONG Refs() const { return m_refs; }

private:
    LONG m_refs;
};

// Mirrors CWrapDXGIOutput's QueryInterface semantics: the private unwrap marker
// is answered by the wrapper itself (AddRef + accessor interface) BEFORE the
// fallthrough that forwards unknown IIDs to the real output.
class FakeCeOutputWrapper final : public FakeOutputStubs, public ICWrapDXGIOutput {
public:
    explicit FakeCeOutputWrapper(IDXGIOutput* real) : m_real(real), m_refs(1) {
        if (m_real)
            m_real->AddRef();  // production constructor holds the real output
    }
    ~FakeCeOutputWrapper() {
        if (m_real)
            m_real->Release();
    }

    IDXGIOutput* GetReal() override { return m_real; }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObj) override {
        if (!ppvObj)
            return E_POINTER;
        *ppvObj = nullptr;
        if (riid == IID_CWrapDXGIOutput) {
            AddRef();
            *ppvObj = static_cast<ICWrapDXGIOutput*>(this);
            return S_OK;
        }
        if (riid == IID_IUnknown || riid == IID_IDXGIObject || riid == IID_IDXGIOutput) {
            AddRef();
            *ppvObj = static_cast<IDXGIOutput*>(this);
            return S_OK;
        }
        return m_real ? m_real->QueryInterface(riid, ppvObj) : E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&m_refs); }
    ULONG STDMETHODCALLTYPE Release() override { return InterlockedDecrement(&m_refs); }

    LONG Refs() const { return m_refs; }

private:
    IDXGIOutput* m_real;
    LONG m_refs;
};

std::string ReadProjectSource(const std::string& relativePath) {
    namespace fs = std::filesystem;
    const fs::path path = fs::current_path() / fs::path(relativePath);
    EXPECT_TRUE(fs::exists(path)) << path.string();
    const std::string text = ce::test_source::ReadLogicalSource(path);
    EXPECT_FALSE(text.empty()) << path.string();
    return text;
}

size_t CountOccurrences(const std::string& text, const std::string& needle) {
    size_t count = 0;
    for (size_t pos = text.find(needle); pos != std::string::npos; pos = text.find(needle, pos + needle.size()))
        ++count;
    return count;
}

}  // namespace

// ---------------------------------------------------------------------------
// Behavior: the real DeWrap template from wrapper_base.h against COM fakes.
// ---------------------------------------------------------------------------

TEST(DxgiOutputUnwrapTest, NullOutputStaysNull) {
    EXPECT_TRUE(DeWrap<IDXGIOutput>(nullptr) == nullptr);
}

TEST(DxgiOutputUnwrapTest, ForeignOutputIsReturnedUnchangedWithoutRefChange) {
    FakeForeignOutput foreign;
    IDXGIOutput* foreignPtr = static_cast<IDXGIOutput*>(&foreign);
    const LONG refsBefore = foreign.Refs();

    EXPECT_EQ(foreignPtr, DeWrap(foreignPtr));
    EXPECT_EQ(refsBefore, foreign.Refs()) << "failed marker QIs must not change the refcount";
}

TEST(DxgiOutputUnwrapTest, WrappedOutputYieldsTheRealOutputWithNetZeroRefs) {
    FakeForeignOutput real;
    FakeCeOutputWrapper wrapper(static_cast<IDXGIOutput*>(&real));
    IDXGIOutput* wrapperPtr = static_cast<IDXGIOutput*>(&wrapper);
    const LONG wrapperRefsBefore = wrapper.Refs();
    const LONG realRefsBefore = real.Refs();

    IDXGIOutput* unwrapped = DeWrap(wrapperPtr);

    EXPECT_EQ(static_cast<IDXGIOutput*>(&real), unwrapped)
        << "a CE-wrapped output must unwrap to the real IDXGIOutput so real DXGI never sees the wrapper";
    EXPECT_EQ(wrapperRefsBefore, wrapper.Refs()) << "marker QI AddRef and caller Release must balance to net zero";
    EXPECT_EQ(realRefsBefore, real.Refs()) << "the returned real pointer is borrowed; DeWrap must not AddRef it";
}

TEST(DxgiOutputUnwrapTest, UnwrapIsIdempotent) {
    FakeForeignOutput real;
    FakeCeOutputWrapper wrapper(static_cast<IDXGIOutput*>(&real));
    IDXGIOutput* wrapperPtr = static_cast<IDXGIOutput*>(&wrapper);
    const LONG wrapperRefsBefore = wrapper.Refs();
    const LONG realRefsBefore = real.Refs();

    EXPECT_EQ(static_cast<IDXGIOutput*>(&real), DeWrap(wrapperPtr));
    EXPECT_EQ(static_cast<IDXGIOutput*>(&real), DeWrap(wrapperPtr));
    EXPECT_EQ(wrapperRefsBefore, wrapper.Refs());
    EXPECT_EQ(realRefsBefore, real.Refs());
}

TEST(DxgiOutputUnwrapTest, MarkerQiAddRefsAndTheCallerReleaseBalances) {
    FakeForeignOutput real;
    FakeCeOutputWrapper wrapper(static_cast<IDXGIOutput*>(&real));
    const LONG refsBefore = wrapper.Refs();

    ICWrapDXGIOutput* accessor = nullptr;
    ASSERT_HRESULT_SUCCEEDED(
        static_cast<IDXGIOutput*>(&wrapper)->QueryInterface(IID_CWrapDXGIOutput, reinterpret_cast<void**>(&accessor)));
    ASSERT_NE(nullptr, accessor);
    EXPECT_EQ(refsBefore + 1, wrapper.Refs()) << "a successful QI must AddRef";
    EXPECT_EQ(static_cast<IDXGIOutput*>(&real), accessor->GetReal());

    accessor->Release();
    EXPECT_EQ(refsBefore, wrapper.Refs()) << "Releasing the accessor must restore the exact prior count";
}

TEST(DxgiOutputUnwrapTest, ForeignOutputRefusesTheMarkerQiWithoutRefChange) {
    FakeForeignOutput foreign;
    const LONG refsBefore = foreign.Refs();

    void* obj = nullptr;
    EXPECT_EQ(E_NOINTERFACE,
              static_cast<IDXGIOutput*>(&foreign)->QueryInterface(IID_CWrapDXGIOutput, &obj));
    EXPECT_EQ(nullptr, obj);
    EXPECT_EQ(refsBefore, foreign.Refs());
}

TEST(DxgiOutputUnwrapTest, WrapperForwardsOtherMarkerIidsToRealAndTheyFail) {
    // DeWrap probes the device/queue/adapter markers BEFORE the output marker. On an
    // output wrapper those QIs forward to the real output and must fail cleanly, so
    // they can never misfire and return a wrongly-typed pointer.
    FakeForeignOutput real;
    FakeCeOutputWrapper wrapper(static_cast<IDXGIOutput*>(&real));
    IDXGIOutput* wrapperPtr = static_cast<IDXGIOutput*>(&wrapper);
    const LONG wrapperRefsBefore = wrapper.Refs();
    const LONG realRefsBefore = real.Refs();

    for (REFIID marker : {IID_CWrapD3D10Device, IID_CWrapD3D11Device, IID_CWrapD3D12CommandQueue, IID_CWrapDXGIAdapter}) {
        void* obj = nullptr;
        EXPECT_EQ(E_NOINTERFACE, wrapperPtr->QueryInterface(marker, &obj)) << "marker must not match an output wrapper";
        EXPECT_EQ(nullptr, obj);
    }
    EXPECT_EQ(wrapperRefsBefore, wrapper.Refs());
    EXPECT_EQ(realRefsBefore, real.Refs());
}

// ---------------------------------------------------------------------------
// Wiring: source-text assertions for every site that must unwrap (the hook
// .cpps are not linked into the unit-test binary, so the established repo
// pattern for wiring is asserting on the logical source text).
// ---------------------------------------------------------------------------

TEST(DxgiOutputUnwrapSourceTest, WrapperBaseDeclaresTheOutputMarkerContract) {
    const std::string base = ReadProjectSource("hook/wrappers/wrapper_base.h");
    EXPECT_NE(std::string::npos, base.find("static const GUID IID_CWrapDXGIOutput"));
    EXPECT_NE(std::string::npos, base.find("struct ICWrapDXGIOutput : public IUnknown"));
    EXPECT_NE(std::string::npos, base.find("p->QueryInterface(IID_CWrapDXGIOutput, (void**)&pOutputWrap)"))
        << "DeWrap must probe the output marker";
}

TEST(DxgiOutputUnwrapSourceTest, OutputWrapperImplementsTheMarkerBeforeTheRealFallthrough) {
    const std::string header = ReadProjectSource("hook/wrappers/dxgi_output_wrap.h");
    EXPECT_NE(std::string::npos, header.find("public IDXGIOutput6, public ICWrapDXGIOutput"));
    EXPECT_NE(std::string::npos, header.find("IDXGIOutput* GetReal() override"));

    const std::string cpp = ReadProjectSource("hook/wrappers/dxgi_output_wrap.cpp");
    const size_t marker = cpp.find("if (riid == IID_CWrapDXGIOutput)");
    ASSERT_NE(std::string::npos, marker) << "CWrapDXGIOutput::QueryInterface must answer the marker itself";
    const size_t fallthrough = cpp.find("return m_pReal->QueryInterface(riid, ppvObj);");
    ASSERT_NE(std::string::npos, fallthrough);
    EXPECT_LT(marker, fallthrough)
        << "the marker must be intercepted before unknown IIDs forward to the real output, or DeWrap "
           "would receive the real output's E_NOINTERFACE and keep forwarding the wrapper";
}

TEST(DxgiOutputUnwrapSourceTest, SwapchainSetFullscreenStateUnwrapsTheTarget) {
    const std::string cpp = ReadProjectSource("hook/wrappers/dxgi_swapchain_wrap_com.cpp");
    EXPECT_NE(std::string::npos, cpp.find("SetFullscreenState(Fullscreen, DeWrap(pTarget))"))
        << "the real swapchain must never receive a CE-wrapped output (the BioShock/Steam Alt+Enter crash)";
}

TEST(DxgiOutputUnwrapSourceTest, FactoryWrapperUnwrapsEveryRestrictToOutputPath) {
    const std::string cpp = ReadProjectSource("hook/wrappers/dxgi_factory_wrap.cpp");
    EXPECT_EQ(9u, CountOccurrences(cpp, "DeWrap(pRestrictToOutput)"))
        << "3 forward sites in each of CreateSwapChainForHwnd/CoreWindow/Composition";
    EXPECT_EQ(0u, CountOccurrences(cpp, "pFullscreenDesc, pRestrictToOutput"));
    EXPECT_EQ(0u, CountOccurrences(cpp, "pWindow, pDesc, pRestrictToOutput"));
    EXPECT_EQ(0u, CountOccurrences(cpp, "pDevice), pDesc, pRestrictToOutput"));
}

TEST(DxgiOutputUnwrapSourceTest, Dx11FactoryDetourUnwrapsRestrictToOutput) {
    const std::string cpp = ReadProjectSource("hook/d3d11/dx11_hook_detours.cpp");
    EXPECT_EQ(3u, CountOccurrences(cpp, "DeWrap(pRestrictToOutput)"));
}

TEST(DxgiOutputUnwrapSourceTest, Dx12FactoryDetoursUnwrapTheOutputAtEveryEntry) {
    const std::string create = ReadProjectSource("hook/d3d12/dx12_hook_swapchain_create.cpp");
    EXPECT_EQ(2u, CountOccurrences(create, "pOut = DeWrap(pOut);"))
        << "RunCreateSwapChainForHwndEntrySemantics and DetourCreateSwapChainForHwndGlobal";
    const std::string tracking = ReadProjectSource("hook/d3d12/dx12_hook_swapchain_tracking.cpp");
    EXPECT_EQ(1u, CountOccurrences(tracking, "pOut = DeWrap(pOut);")) << "DeepHookCreateSwapChainForHwnd";
}

TEST(DxgiOutputUnwrapSourceTest, VulkanFifoFactoryDetoursUnwrapRestrictToOutput) {
    const std::string cpp = ReadProjectSource("hook/wrappers/vulkan_dxgi_fifo_present.cpp");
    EXPECT_EQ(3u, CountOccurrences(cpp, "DeWrap(restrictToOutput)"));
}

// ---------------------------------------------------------------------------
// Review round 2, finding 1: the native body boundary for raw chains.
// ---------------------------------------------------------------------------

namespace {
// Records what the native detour forwarded; stands in for the real DXGI body.
struct RecordedFullscreenCall {
    IDXGISwapChain* chain = nullptr;
    BOOL fullscreen = FALSE;
    IDXGIOutput* target = nullptr;
    int count = 0;
};
RecordedFullscreenCall g_recordedFullscreen;

HRESULT STDMETHODCALLTYPE FakeOriginalSetFullscreenState(IDXGISwapChain* chain, BOOL fullscreen, IDXGIOutput* target) {
    g_recordedFullscreen.chain = chain;
    g_recordedFullscreen.fullscreen = fullscreen;
    g_recordedFullscreen.target = target;
    ++g_recordedFullscreen.count;
    return S_OK;
}

// The detour forwards the chain pointer without dereferencing it, so a sentinel
// address stands in for the raw chain object and makes identity preservation
// directly assertable.
char g_rawChainStorage;
IDXGISwapChain* RawChainSentinel() {
    return reinterpret_cast<IDXGISwapChain*>(&g_rawChainStorage);
}
}  // namespace

TEST(DxgiOutputUnwrapTest, NativeBodyDetourUnwrapsTargetForRawChain) {
    // The round-2 finding's scenario: the game holds a RAW chain plus a wrapped
    // output and calls SetFullscreenState directly on the raw chain. Without the
    // native body detour this reaches real DXGI unsanitized and crashes; with it
    // the chain pointer goes down untouched and only the output is unwrapped.
    FakeForeignOutput real;
    FakeCeOutputWrapper wrapper(static_cast<IDXGIOutput*>(&real));
    const LONG wrapperRefsBefore = wrapper.Refs();
    const LONG realRefsBefore = real.Refs();

    DXGIShared::dxgi_shared_oSetFullscreenStateUnwrap = &FakeOriginalSetFullscreenState;
    g_recordedFullscreen = RecordedFullscreenCall{};
    const HRESULT hr = DXGIShared::DetourSetFullscreenStateUnwrapOnly(RawChainSentinel(), TRUE,
                                                                     static_cast<IDXGIOutput*>(&wrapper));
    DXGIShared::dxgi_shared_oSetFullscreenStateUnwrap = nullptr;

    EXPECT_HRESULT_SUCCEEDED(hr);
    EXPECT_EQ(1, g_recordedFullscreen.count);
    EXPECT_EQ(RawChainSentinel(), g_recordedFullscreen.chain)
        << "raw chain identity must be preserved - the detour never substitutes the chain pointer";
    EXPECT_EQ(TRUE, g_recordedFullscreen.fullscreen);
    EXPECT_EQ(static_cast<IDXGIOutput*>(&real), g_recordedFullscreen.target)
        << "the wrapped output must be unwrapped at the native body boundary";
    EXPECT_EQ(wrapperRefsBefore, wrapper.Refs()) << "marker QI AddRef and caller Release must balance to net zero";
    EXPECT_EQ(realRefsBefore, real.Refs()) << "the returned real pointer is borrowed; the detour must not AddRef it";
}

TEST(DxgiOutputUnwrapTest, NativeBodyDetourPassesForeignAndNullTargetsThrough) {
    FakeForeignOutput foreign;
    const LONG refsBefore = foreign.Refs();
    DXGIShared::dxgi_shared_oSetFullscreenStateUnwrap = &FakeOriginalSetFullscreenState;

    g_recordedFullscreen = RecordedFullscreenCall{};
    EXPECT_HRESULT_SUCCEEDED(DXGIShared::DetourSetFullscreenStateUnwrapOnly(RawChainSentinel(), FALSE,
                                                                            static_cast<IDXGIOutput*>(&foreign)));
    EXPECT_EQ(static_cast<IDXGIOutput*>(&foreign), g_recordedFullscreen.target);
    EXPECT_EQ(refsBefore, foreign.Refs());

    g_recordedFullscreen = RecordedFullscreenCall{};
    EXPECT_HRESULT_SUCCEEDED(DXGIShared::DetourSetFullscreenStateUnwrapOnly(RawChainSentinel(), TRUE, nullptr));
    EXPECT_EQ(nullptr, g_recordedFullscreen.target);

    DXGIShared::dxgi_shared_oSetFullscreenStateUnwrap = nullptr;
}

TEST(DxgiOutputUnwrapTest, NativeBodyDetourStillUnwrapsDuringOrdinaryHostDisconnect) {
    // Review round 3, finding 2: RequestHookShutdown() also runs during ordinary host
    // disconnection while the game keeps running (DeactivateHookRuntimeAndWaitForHost in
    // main_host_lifecycle.cpp), so the teardown exception must key on IsProcessTerminating()
    // (true DllMain process detach) and not on the hook-shutdown flag. Between
    // RequestHookShutdown() and ResumeHookRuntime() the detour must STILL unwrap a wrapped
    // target - otherwise the dormant runtime reintroduces the exact crash. The test host
    // supplies IsProcessTerminating() as false (tests/test_stubs.cpp), so the unwrap path
    // is the one under test here.
    FakeForeignOutput real;
    FakeCeOutputWrapper wrapper(static_cast<IDXGIOutput*>(&real));
    const LONG wrapperRefsBefore = wrapper.Refs();

    DXGIShared::dxgi_shared_oSetFullscreenStateUnwrap = &FakeOriginalSetFullscreenState;
    RequestHookShutdown();
    g_recordedFullscreen = RecordedFullscreenCall{};
    const HRESULT hr = DXGIShared::DetourSetFullscreenStateUnwrapOnly(RawChainSentinel(), TRUE,
                                                                     static_cast<IDXGIOutput*>(&wrapper));
    ResumeHookRuntime();
    DXGIShared::dxgi_shared_oSetFullscreenStateUnwrap = nullptr;

    EXPECT_HRESULT_SUCCEEDED(hr);
    EXPECT_EQ(1, g_recordedFullscreen.count);
    EXPECT_EQ(static_cast<IDXGIOutput*>(&real), g_recordedFullscreen.target)
        << "ordinary host disconnect is not process termination: the wrapped target must still be unwrapped";
    EXPECT_EQ(RawChainSentinel(), g_recordedFullscreen.chain);
    EXPECT_EQ(wrapperRefsBefore, wrapper.Refs());
}

TEST(DxgiOutputUnwrapTest, NativeBodyDetourFailsClosedWithoutPredecessor) {
    DXGIShared::dxgi_shared_oSetFullscreenStateUnwrap = nullptr;
    EXPECT_EQ(DXGI_ERROR_INVALID_CALL,
              DXGIShared::DetourSetFullscreenStateUnwrapOnly(RawChainSentinel(), TRUE, nullptr));
}

TEST(DxgiOutputUnwrapTest, BodyHookSitePolicyKeepsForeignEntryOrder) {
    using ce::fullscreen_state_unwrap::ChooseSiteAfterBodyHookRefused;
    using ce::fullscreen_state_unwrap::Site;
    // Body hook refused with an overlay loaded: CE takes NO site rather than
    // fight the overlay for its entry (the Talos resize lesson).
    EXPECT_EQ(Site::kNone, ChooseSiteAfterBodyHookRefused(true));
    // No overlay loaded: the entry prepend is the fallback.
    EXPECT_EQ(Site::kEntry, ChooseSiteAfterBodyHookRefused(false));
}

TEST(DxgiOutputUnwrapSourceTest, NativeBodyDetourUnwrapsOnlyTheTarget) {
    const std::string cpp = ReadProjectSource("hook/present/dxgi_shared_fullscreen_state.cpp");
    // The raw-chain regression: without this detour a raw chain plus a wrapped
    // output reaches real DXGI unsanitized (no wrapper hop exists on that path).
    EXPECT_NE(std::string::npos, cpp.find("original(pSwapChain, Fullscreen, DeWrap(pTarget))"))
        << "the native body detour must unwrap pTarget and forward the chain pointer untouched";
    EXPECT_EQ(0u, CountOccurrences(cpp, "DeWrap(pSwapChain)"))
        << "the chain pointer must never be unwrapped or substituted";
    EXPECT_NE(std::string::npos, cpp.find("IsProcessTerminating()"))
        << "the teardown exception must key on true process termination, not the hook-shutdown flag "
           "(ordinary host disconnect sets the latter while the game keeps running)";
    EXPECT_EQ(0u, CountOccurrences(cpp, "IsShuttingDown()"))
        << "the hook-shutdown flag must not gate the unwrap (review round 3, finding 2)";
    EXPECT_NE(std::string::npos, cpp.find("DXGI_ERROR_INVALID_CALL"))
        << "the detour must fail closed when no predecessor was published";
}

TEST(DxgiOutputUnwrapSourceTest, NativeBodyInstallerFollowsTheResizeClaimPattern) {
    const std::string cpp = ReadProjectSource("hook/present/dxgi_shared_fullscreen_state.cpp");
    EXPECT_NE(std::string::npos, cpp.find("InstallDeepHookPublishedWithRetry"))
        << "the body hook goes below any foreign entry patch, preserving the foreign chain order";
    EXPECT_NE(std::string::npos, cpp.find("IsAddressInsideSystemDXGI"))
        << "a slot owned by another component (or a CE wrapper vtable) must be refused";
    EXPECT_NE(std::string::npos, cpp.find("kSetFullscreenStateSlot = 10"));
    EXPECT_NE(std::string::npos, cpp.find("ChooseSiteAfterBodyHookRefused"));
    EXPECT_NE(std::string::npos, cpp.find("s_fullscreenStateHookedVTable"))
        << "one process-wide claim; later witnesses early-out on the latched vtable";
}

TEST(DxgiOutputUnwrapSourceTest, NativeBodyInstallerIsWitnessedAtEveryRealChainSite) {
    EXPECT_EQ(1u, CountOccurrences(ReadProjectSource("hook/wrappers/dxgi_factory_wrap.cpp"),
                                   "InstallFullscreenStateUnwrapHook("));
    EXPECT_EQ(3u, CountOccurrences(ReadProjectSource("hook/wrappers/wrapper_hooks_devices.cpp"),
                                   "InstallFullscreenStateUnwrapHook("));
    EXPECT_EQ(3u, CountOccurrences(ReadProjectSource("hook/d3d11/dx11_hook_detours.cpp"),
                                   "InstallFullscreenStateUnwrapHook("));
    EXPECT_EQ(1u, CountOccurrences(ReadProjectSource("hook/d3d12/dx12_hook_hook_install.cpp"),
                                   "InstallFullscreenStateUnwrapHook("));
    EXPECT_EQ(3u, CountOccurrences(ReadProjectSource("hook/d3d12/dx12_hook_swapchain_create.cpp"),
                                   "InstallFullscreenStateUnwrapHook("));
    EXPECT_EQ(2u, CountOccurrences(ReadProjectSource("hook/d3d12/dx12_hook_swapchain_tracking.cpp"),
                                   "InstallFullscreenStateUnwrapHook("));
    EXPECT_EQ(1u, CountOccurrences(ReadProjectSource("hook/present/dxgi_shared_detail/types_and_state.h"),
                                   "InstallFullscreenStateUnwrapHook("))
        << "the installer declaration";
}
