// A Vulkan/OpenGL driver's own DXGI transport swapchain (hook/present/graphics_driver_transport*.h).
//
// Session 20261212_092059 (longshot-game.exe, a Vulkan title on NVIDIA): CE attached 65 s after the game started,
// so the CE Vulkan layer could not load and only the DXGI hooks saw the game. NVIDIA's ICD presents a DXGI flip
// swapchain of its own ([PRESENT ORIGIN] originator=application module=nvoglv64.dll); CE treated it as the game's
// D3D12 swapchain: the overlay said "DX12" while RTSS said "Vulkan", and CE's D3D presentation policy (flip-queue
// pacing, frame-latency and buffer-count overrides) applied to a swapchain whose presenter thread the driver joins
// in vkDestroySwapchainKHR - the DOOM Eternal deadlock (20260819_020933) by another route.

#include <gtest/gtest.h>

#include <windows.h>
#include <dxgi.h>

#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "hook/present/dxgi_shared.h"
#include "hook/present/graphics_driver_transport.h"
#include "hook/present/present_pacing_policy.h"
#include "hook/metrics/perf_logger.h"
#include "hook/present/swapchain_flag_apply.h"

namespace {

namespace transport = ce::graphics_driver_transport;
using transport::DriverApi;

// A swapchain whose only behaviour is DXGI private data, which is all the transport tag uses.
class FakePrivateDataSwapChain final : public IDXGISwapChain {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
        if (!out)
            return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDXGIObject) || riid == __uuidof(IDXGISwapChain)) {
            *out = static_cast<IDXGISwapChain*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override { return --refs_; }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID guid, UINT size, const void* data) override {
        ++setCalls_;
        const auto* bytes = static_cast<const unsigned char*>(data);
        data_[Key(guid)] = std::vector<unsigned char>(bytes, bytes + size);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID guid, UINT* size, void* data) override {
        const auto it = data_.find(Key(guid));
        if (it == data_.end())
            return DXGI_ERROR_NOT_FOUND;
        if (*size < it->second.size())
            return DXGI_ERROR_MORE_DATA;
        *size = static_cast<UINT>(it->second.size());
        std::memcpy(data, it->second.data(), it->second.size());
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetParent(REFIID, void**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID, void**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Present(UINT, UINT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetBuffer(UINT, REFIID, void**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL, IDXGIOutput*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL*, IDXGIOutput**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT, UINT, UINT, DXGI_FORMAT, UINT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT*) override { return E_NOTIMPL; }

    int setCalls() const { return setCalls_; }

private:
    static std::string Key(REFGUID guid) { return std::string(reinterpret_cast<const char*>(&guid), sizeof(GUID)); }

    ULONG refs_ = 1;
    int setCalls_ = 0;
    std::map<std::string, std::vector<unsigned char>> data_;
};

class ScopedVulkanPresentFlag {
public:
    ScopedVulkanPresentFlag() : previous_(DXGIShared::IsVulkanActive()) {}
    ~ScopedVulkanPresentFlag() { DXGIShared::SetVulkanActiveForDXGIPresentPath(previous_); }

private:
    bool previous_;
};

}  // namespace

TEST(GraphicsDriverTransportPolicyTest, OneModuleThatIsBothIcdsIsNamedByTheLoadedLoader) {
    // nvoglv64.dll exports both ICD interfaces: the loaders mapped in the process say which one presents.
    const uint8_t both = transport::kVulkanIcdExports | transport::kOpenGLIcdExports;
    EXPECT_EQ(transport::ResolveDriverApi(both, /*vulkanLoaderLoaded=*/true, /*openglRuntimeLoaded=*/false),
              DriverApi::kVulkan);
    EXPECT_EQ(transport::ResolveDriverApi(both, false, true), DriverApi::kOpenGL);
    EXPECT_EQ(transport::ResolveDriverApi(both, true, true), DriverApi::kVulkanOrOpenGL)
        << "both loaders mapped: CE cannot tell, and must not guess";
    EXPECT_EQ(transport::ResolveDriverApi(both, false, false), DriverApi::kVulkanOrOpenGL);
}

TEST(GraphicsDriverTransportPolicyTest, SingleInterfaceIcdNamesItsApiWhateverIsLoaded) {
    EXPECT_EQ(transport::ResolveDriverApi(transport::kVulkanIcdExports, false, true), DriverApi::kVulkan);
    EXPECT_EQ(transport::ResolveDriverApi(transport::kOpenGLIcdExports, true, false), DriverApi::kOpenGL);
    EXPECT_EQ(transport::ResolveDriverApi(transport::kNoIcdExports, true, true), DriverApi::kNone)
        << "a module without ICD exports (the game, DXVK, vkd3d, a Vulkan layer) is never a driver transport";
}

TEST(GraphicsDriverTransportPolicyTest, LabelsNameTheApplicationApiAndFitThePerfColumn) {
    EXPECT_STREQ(transport::OverlayApiLabel(DriverApi::kVulkan), "Vulkan (via DXGI)");
    EXPECT_STREQ(transport::OverlayApiLabel(DriverApi::kOpenGL), "OpenGL (via DXGI)");
    EXPECT_STREQ(transport::OverlayApiLabel(DriverApi::kVulkanOrOpenGL), "Vulkan/OpenGL (via DXGI)");
    EXPECT_EQ(transport::OverlayApiLabel(DriverApi::kNone), nullptr) << "no transport keeps the D3D12 label";
    for (DriverApi api : {DriverApi::kVulkan, DriverApi::kOpenGL, DriverApi::kVulkanOrOpenGL}) {
        const char* name = transport::PerfApiName(api);
        ASSERT_NE(name, nullptr);
        EXPECT_LT(std::strlen(name), sizeof(FrameMetrics{}.api)) << name << " must fit FrameMetrics::api";
    }
    EXPECT_EQ(transport::PerfApiName(DriverApi::kNone), nullptr);
}

TEST(GraphicsDriverTransportPolicyTest, EitherRuntimeOwnerKeepsCePresentationPolicyOff) {
    using ce::present_pacing_policy::ShouldApplyCePresentationPolicy;
    using ce::present_pacing_policy::ShouldWaitForFlipQueueRoom;
    EXPECT_FALSE(transport::IsPresentationOwnedByGraphicsRuntime(false, false));
    EXPECT_TRUE(transport::IsPresentationOwnedByGraphicsRuntime(true, false));
    EXPECT_TRUE(transport::IsPresentationOwnedByGraphicsRuntime(false, true))
        << "a late attach has no CE Vulkan layer; the driver still owns its transport";
    const bool lateAttachOwner = transport::IsPresentationOwnedByGraphicsRuntime(false, true);
    EXPECT_FALSE(ShouldApplyCePresentationPolicy(lateAttachOwner));
    EXPECT_FALSE(ShouldWaitForFlipQueueRoom(/*backbufferCountOverrideActive=*/true, lateAttachOwner,
                                            /*pacingLatchedOff=*/false, /*ceAddedWaitableObject=*/true));
}

TEST(GraphicsDriverTransportTest, DriverPresentTagsOnlyThatSwapchain) {
    ScopedVulkanPresentFlag restore;
    DXGIShared::SetVulkanActiveForDXGIPresentPath(false);
    FakePrivateDataSwapChain driverSwapchain;
    FakePrivateDataSwapChain gameSwapchain;
    EXPECT_FALSE(DXGIShared::IsGraphicsDriverTransportSwapchain(&driverSwapchain));

    DXGIShared::NotePresentFromGraphicsDriver(&driverSwapchain, transport::kVulkanIcdExports, "nvoglv64.dll");
    EXPECT_TRUE(DXGIShared::IsGraphicsDriverTransportSwapchain(&driverSwapchain));
    EXPECT_TRUE(DXGIShared::IsPresentationOwnedByGraphicsRuntime(&driverSwapchain));
    EXPECT_FALSE(DXGIShared::IsGraphicsDriverTransportSwapchain(&gameSwapchain))
        << "a D3D swapchain in the same process keeps CE's presentation policy";
    EXPECT_FALSE(DXGIShared::IsPresentationOwnedByGraphicsRuntime(&gameSwapchain));
    EXPECT_FALSE(DXGIShared::IsPresentationOwnedByGraphicsRuntime(nullptr));
    EXPECT_NE(DXGIShared::ObservedGraphicsDriverTransportApi(), DriverApi::kNone);
}

TEST(GraphicsDriverTransportTest, RepeatedDriverPresentsTagOnce) {
    FakePrivateDataSwapChain driverSwapchain;
    for (int i = 0; i < 5; ++i)
        DXGIShared::NotePresentFromGraphicsDriver(&driverSwapchain, transport::kVulkanIcdExports, "nvoglv64.dll");
    EXPECT_EQ(driverSwapchain.setCalls(), 1) << "the per-Present cost after the first is one private-data read";
}

TEST(GraphicsDriverTransportTest, NonDriverPresentsLeaveTheSwapchainAlone) {
    FakePrivateDataSwapChain swapchain;
    DXGIShared::NotePresentFromGraphicsDriver(&swapchain, transport::kNoIcdExports, "game.exe");
    DXGIShared::NotePresentFromGraphicsDriver(nullptr, transport::kVulkanIcdExports, "nvoglv64.dll");
    EXPECT_EQ(swapchain.setCalls(), 0);
    EXPECT_FALSE(DXGIShared::IsGraphicsDriverTransportSwapchain(&swapchain));
}

TEST(GraphicsDriverTransportTest, SystemModulesAndTheTestBinaryAreNoIcd) {
    EXPECT_EQ(DXGIShared::ClassifyGraphicsDriverModule(nullptr), transport::kNoIcdExports);
    EXPECT_EQ(DXGIShared::ClassifyGraphicsDriverModule(GetModuleHandleA("kernel32.dll")), transport::kNoIcdExports);
    EXPECT_EQ(DXGIShared::ClassifyGraphicsDriverModule(GetModuleHandleA(nullptr)), transport::kNoIcdExports);
    EXPECT_FALSE(DXGIShared::IsSwapchainCreationRequestedByGraphicsDriver())
        << "a creation from application code is the game's own";
}

TEST(GraphicsDriverTransportTest, ApplicationCreatesStillGetTheBackbufferCountOverride) {
    // The creation gate walks the stack; from application code it must leave the override exactly as it was.
    DXGI_SWAP_CHAIN_DESC1 desc = {};
    desc.BufferCount = 3;
    desc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;  // blit model: the depth is BufferCount alone
    GraphicsConfig gfx{};
    gfx.backbufferCount = 2;
    const auto decision = ce::swapchain_flag_policy::ApplyBackbufferCountOverrideToDesc(desc, gfx, "unit-test");
    EXPECT_EQ(decision.bufferCountAction, ce::swapchain_flag_policy::BufferCountAction::Applied);
    EXPECT_EQ(desc.BufferCount, 2u);
}
