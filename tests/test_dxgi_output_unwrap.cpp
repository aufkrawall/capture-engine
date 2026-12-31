#include <gtest/gtest.h>

#include <filesystem>
#include <string>

#include "hook/wrappers/wrapper_base.h"
#include "source_fragment_reader.h"

// ---------------------------------------------------------------------------
// BioShock 2007 (x86, DX10) crashed on Alt+Enter with the Steam overlay loaded:
// CWrapDXGISwapChain::SetFullscreenState forwarded the game's IDXGIOutput - a CE
// wrapper from CWrapDXGIAdapter::EnumOutputs - unchanged into the real swapchain.
// Real DXGI then called vtable slot +0x84 (beyond the wrapper's implemented
// interface set) and executed the IDXGIOutput6 type-name string as code.
//
// The fix adds an IID_CWrapDXGIOutput marker + ICWrapDXGIOutput accessor to the
// DeWrap contract and unwraps every path where an output can flow into real DXGI.
// These tests pin the contract (pointer identity, reference balance) and the
// wiring of every forwarding site.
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

TEST(DxgiOutputUnwrapSourceTest, StreamlineBridgeUnwrapsTheFullscreenTarget) {
    const std::string cpp = ReadProjectSource("hook/streamline/streamline_bridge_present.cpp");
    EXPECT_EQ(2u, CountOccurrences(cpp, "DeWrap(target)")) << "SetFullscreenState pre and post hooks";
}
