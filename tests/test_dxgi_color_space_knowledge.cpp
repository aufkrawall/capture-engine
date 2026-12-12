// What CE knows about a DXGI swapchain's colour space (hook/present/dxgi_presentation_color.h,
// hook/present/dxgi_color_space_knowledge.cpp).
//
// Session 20261212_092059: CE attached 65 s after a Vulkan game started; NVIDIA's DXGI transport had been set to
// HDR10 before, DXGI has no getter, and CE resolved the R10G10B10A2 chain as SDR without a word ("tracked=0
// colorSpace=0 encoding=SDR-G22-P709"). The screenshot came out washed out and as a single PNG. CE now tells
// "never set" (it saw every Present) from "set before CE attached" (unknown).

#include <gtest/gtest.h>

#include <windows.h>
#include <dxgi1_6.h>

#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "hook/capture/screenshot_hook.h"
#include "hook/present/dxgi_presentation_color.h"
#include "hook/present/dxgi_shared.h"

namespace {

namespace pc = ce::presentation_color;
using pc::ColorSpaceKnowledge;
using pc::Encoding;

// A swapchain with DXGI private data and a present count, which is all the colour-space knowledge reads.
class FakeCountingSwapChain final : public IDXGISwapChain {
public:
    explicit FakeCountingSwapChain(UINT lastPresentCount) : lastPresentCount_(lastPresentCount) {}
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
    HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT* count) override {
        *count = lastPresentCount_;
        return S_OK;
    }

    void SetLastPresentCount(UINT count) { lastPresentCount_ = count; }

private:
    static std::string Key(REFGUID guid) { return std::string(reinterpret_cast<const char*>(&guid), sizeof(GUID)); }

    UINT lastPresentCount_;
    ULONG refs_ = 1;
    std::map<std::string, std::vector<unsigned char>> data_;
};

}  // namespace

TEST(DxgiColorSpaceKnowledgeTest, AnUntrackedChainKeepsTheSdrDefault) {
    // 10-bit SDR exists: an untracked R10G10B10A2 chain is never taken for HDR10, late attach or not.
    EXPECT_EQ(pc::ResolveDXGI(DXGI_FORMAT_R10G10B10A2_UNORM, false, DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020),
              Encoding::Sdr709)
        << "untracked 10-bit storage is never proof of HDR10";
    EXPECT_EQ(pc::ResolveDXGI(DXGI_FORMAT_B8G8R8A8_UNORM, false, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709),
              Encoding::Sdr709);
}

TEST(DxgiColorSpaceKnowledgeTest, OnlyAChainMetMidStreamWithNothingTrackedIsUnknown) {
    EXPECT_EQ(pc::ClassifyColorSpaceKnowledge(/*tracked=*/true, true, 500), ColorSpaceKnowledge::kTracked);
    EXPECT_EQ(pc::ClassifyColorSpaceKnowledge(false, /*firstSightRecorded=*/true, /*presentCountAtFirstSight=*/0),
              ColorSpaceKnowledge::kDefault)
        << "CE saw its first Present: never set means DXGI's default for certain";
    EXPECT_EQ(pc::ClassifyColorSpaceKnowledge(false, true, 4000), ColorSpaceKnowledge::kUnknown);
    EXPECT_EQ(pc::ClassifyColorSpaceKnowledge(false, false, 0), ColorSpaceKnowledge::kDefault)
        << "a chain CE never intercepted keeps the default it always had";
}

TEST(DxgiColorSpaceKnowledgeTest, OnlyTenBitStorageIsAmbiguous) {
    EXPECT_TRUE(pc::IsColorSpaceAmbiguous(DXGI_FORMAT_R10G10B10A2_UNORM, ColorSpaceKnowledge::kUnknown));
    EXPECT_FALSE(pc::IsColorSpaceAmbiguous(DXGI_FORMAT_R10G10B10A2_UNORM, ColorSpaceKnowledge::kDefault));
    EXPECT_FALSE(pc::IsColorSpaceAmbiguous(DXGI_FORMAT_R16G16B16A16_FLOAT, ColorSpaceKnowledge::kUnknown))
        << "FP16 is scRGB whenever it is HDR at all";
    EXPECT_FALSE(pc::IsColorSpaceAmbiguous(DXGI_FORMAT_B8G8R8A8_UNORM, ColorSpaceKnowledge::kUnknown));
}

TEST(DxgiColorSpaceKnowledgeTest, ALateAttachMakesTheTenBitContractUnknown) {
    // The session's shape: 4000 Presents before CE's first one, no SetColorSpace1 seen.
    // Evict any prior test's address from the fast-skip slot so stack-frame reuse cannot mask `&late`.
    FakeCountingSwapChain prior(0);
    FakeCountingSwapChain late(4000);
    DXGIShared::NoteSwapChainPresentedThroughCe(&prior);
    DXGIShared::NoteSwapChainPresentedThroughCe(&late);
    EXPECT_EQ(DXGIShared::QuerySwapChainColorSpaceKnowledge(&late), ColorSpaceKnowledge::kUnknown);
    const auto contract = DXGIShared::ResolveSwapChainPresentationContract(&late, DXGI_FORMAT_R10G10B10A2_UNORM);
    EXPECT_EQ(contract.encoding, Encoding::Sdr709);
    EXPECT_TRUE(contract.colorSpaceUnknown);
    EXPECT_EQ(ScreenshotHeaderFlagsFor(contract), ScreenshotRawHeaderV2::kFlagColorSpaceUnknown);

    // The game setting its colour space again ends the uncertainty.
    ASSERT_TRUE(DXGIShared::RecordSwapChainColorSpace(&late, DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020));
    const auto tracked = DXGIShared::ResolveSwapChainPresentationContract(&late, DXGI_FORMAT_R10G10B10A2_UNORM);
    EXPECT_EQ(tracked.encoding, Encoding::Hdr10Pq);
    EXPECT_FALSE(tracked.colorSpaceUnknown);
}

TEST(DxgiColorSpaceKnowledgeTest, AChainSeenFromItsFirstPresentKeepsItsDefault) {
    FakeCountingSwapChain prior(0);
    FakeCountingSwapChain fresh(0);
    DXGIShared::NoteSwapChainPresentedThroughCe(&prior);
    DXGIShared::NoteSwapChainPresentedThroughCe(&fresh);
    // Later Presents never move the first-sight record, even across a swapchain switch.
    fresh.SetLastPresentCount(900);
    DXGIShared::NoteSwapChainPresentedThroughCe(&prior);
    DXGIShared::NoteSwapChainPresentedThroughCe(&fresh);
    EXPECT_EQ(DXGIShared::QuerySwapChainColorSpaceKnowledge(&fresh), ColorSpaceKnowledge::kDefault);
    const auto contract = DXGIShared::ResolveSwapChainPresentationContract(&fresh, DXGI_FORMAT_R10G10B10A2_UNORM);
    EXPECT_FALSE(contract.colorSpaceUnknown);
    EXPECT_EQ(ScreenshotHeaderFlagsFor(contract), 0u);
}

TEST(DxgiColorSpaceKnowledgeTest, KnownEncodingsConvertToCertainContracts) {
    const pc::PresentationContract vulkan = Encoding::Hdr10Pq;
    EXPECT_EQ(vulkan.encoding, Encoding::Hdr10Pq);
    EXPECT_FALSE(vulkan.colorSpaceUnknown) << "routes that know their encoding never raise the flag";
}

TEST(DxgiColorSpaceKnowledgeTest, DetectsDxgiSrgbRenderTargetFormatsForOverlayMode) {
    EXPECT_TRUE(pc::IsDxgiSrgbFormat(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB));
    EXPECT_TRUE(pc::IsDxgiSrgbFormat(DXGI_FORMAT_B8G8R8A8_UNORM_SRGB));
    EXPECT_TRUE(pc::IsDxgiSrgbFormat(DXGI_FORMAT_B8G8R8X8_UNORM_SRGB));
    EXPECT_FALSE(pc::IsDxgiSrgbFormat(DXGI_FORMAT_R8G8B8A8_UNORM));
    EXPECT_FALSE(pc::IsDxgiSrgbFormat(DXGI_FORMAT_B8G8R8A8_UNORM));
    EXPECT_FALSE(pc::IsDxgiSrgbFormat(DXGI_FORMAT_B8G8R8X8_UNORM));
    EXPECT_FALSE(pc::IsDxgiSrgbFormat(DXGI_FORMAT_R10G10B10A2_UNORM));
    EXPECT_FALSE(pc::IsDxgiSrgbFormat(DXGI_FORMAT_R16G16B16A16_FLOAT));
    EXPECT_FALSE(pc::IsDxgiSrgbFormat(DXGI_FORMAT_UNKNOWN));
}
