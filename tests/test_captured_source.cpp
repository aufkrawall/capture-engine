#include <gtest/gtest.h>

#include <windows.h>
#include <dxgi.h>

#include <cstring>
#include <vector>

#include "hook/capture/captured_source.h"

// What a Direct3D 10/11 capture may copy into the textures it has (hook/capture/captured_source.h). A game that replaced
// its swapchain without ResizeBuffers was recorded into textures of the old size or format: the copy fails silently.

namespace {

class FakeObject : public IUnknown {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** out) override {
        *out = static_cast<IUnknown*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references; }
    ULONG STDMETHODCALLTYPE Release() override { return --references; }

    ULONG references = 1;
};

class FakeSwapChain final : public IDXGISwapChain {
public:
    explicit FakeSwapChain(FakeObject& device) : device_(device) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
        if (riid != __uuidof(IUnknown) && riid != __uuidof(IDXGIObject) && riid != __uuidof(IDXGISwapChain)) {
            *out = nullptr;
            return E_NOINTERFACE;
        }
        *out = static_cast<IDXGISwapChain*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references; }
    ULONG STDMETHODCALLTYPE Release() override { return --references; }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT size, const void* data) override {
        const auto* bytes = static_cast<const unsigned char*>(data);
        privateData_.assign(bytes, bytes + size);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT* size, void* data) override {
        if (privateData_.empty() || *size < privateData_.size())
            return DXGI_ERROR_NOT_FOUND;
        *size = static_cast<UINT>(privateData_.size());
        std::memcpy(data, privateData_.data(), privateData_.size());
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetParent(REFIID, void**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void** out) override { return device_.QueryInterface(riid, out); }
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

    // A swapchain the allocator put where a released one was.
    void BecomeAnotherAtTheSameAddress() { privateData_.clear(); }

    ULONG references = 1;

private:
    FakeObject& device_;
    std::vector<unsigned char> privateData_;
};

DXGI_SWAP_CHAIN_DESC Describe(UINT width, UINT height, DXGI_FORMAT format) {
    DXGI_SWAP_CHAIN_DESC desc{};
    desc.BufferDesc.Width = width;
    desc.BufferDesc.Height = height;
    desc.BufferDesc.Format = format;
    return desc;
}

}  // namespace

TEST(CapturedSourceTest, FollowsWhatFitsItsTextures) {
    FakeObject device;
    FakeObject otherDevice;
    FakeSwapChain first(device);
    FakeSwapChain replacement(device);
    FakeSwapChain foreign(otherDevice);
    const auto sdr = Describe(1920, 1080, DXGI_FORMAT_R8G8B8A8_UNORM);

    ce::capture::CapturedSource source;
    EXPECT_FALSE(source.Follow(&first, sdr)) << "nothing is bound";
    EXPECT_FALSE(source.Bind(nullptr, sdr));
    ASSERT_TRUE(source.Bind(&first, sdr));
    EXPECT_TRUE(source.Is(&first));
    EXPECT_TRUE(source.Follow(&first, sdr));

    EXPECT_FALSE(source.Follow(&foreign, sdr)) << "textures of another device";
    EXPECT_TRUE(source.Follow(&replacement, sdr)) << "the same size and format on the same device";
    EXPECT_TRUE(source.Is(&replacement));
    EXPECT_FALSE(source.Is(&first));
}

// HDR is switched on in a game: the new swapchain has another format, often the same size.
TEST(CapturedSourceTest, AnotherSizeOrFormatNeedsNewTextures) {
    FakeObject device;
    FakeSwapChain first(device);
    FakeSwapChain replacement(device);
    ce::capture::CapturedSource source;
    ASSERT_TRUE(source.Bind(&first, Describe(1920, 1080, DXGI_FORMAT_R8G8B8A8_UNORM)));
    EXPECT_FALSE(source.Follow(&replacement, Describe(1920, 1080, DXGI_FORMAT_R10G10B10A2_UNORM)));
    EXPECT_FALSE(source.Follow(&replacement, Describe(2560, 1080, DXGI_FORMAT_R8G8B8A8_UNORM)));
    EXPECT_FALSE(source.Follow(&replacement, Describe(1920, 1440, DXGI_FORMAT_R8G8B8A8_UNORM)));
    EXPECT_FALSE(source.Follow(&first, Describe(2560, 1440, DXGI_FORMAT_R8G8B8A8_UNORM)))
        << "a resize nobody reported";
    EXPECT_TRUE(source.Is(&first));
}

// A reference on a released flip-model swapchain makes DXGI refuse the game its next one.
TEST(CapturedSourceTest, KeepsNothingAliveAndKnowsAReusedAddress) {
    FakeObject device;
    FakeSwapChain chain(device);
    const auto desc = Describe(1920, 1080, DXGI_FORMAT_R8G8B8A8_UNORM);
    ce::capture::CapturedSource source;
    ASSERT_TRUE(source.Bind(&chain, desc));
    ASSERT_TRUE(source.Follow(&chain, desc));
    EXPECT_EQ(chain.references, 1u);
    EXPECT_EQ(device.references, 1u);

    chain.BecomeAnotherAtTheSameAddress();
    EXPECT_FALSE(source.Is(&chain));
    EXPECT_TRUE(source.Follow(&chain, desc));
    EXPECT_TRUE(source.Is(&chain));
    source.Clear();
    EXPECT_FALSE(source.Is(&chain));
}
