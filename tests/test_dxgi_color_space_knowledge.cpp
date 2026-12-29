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
#include <memory>
#include <string>
#include <vector>

#include "common/ipc/shared_defs.h"
#include "hook/capture/screenshot_hook.h"
#include "hook/present/dxgi_presentation_color.h"
#include "hook/present/dxgi_present_color_scope.h"
#include "hook/present/dxgi_shared.h"
#include "hook/present/dxgi_shared_internal.h"
#include "hook/present/presented_color_report.h"

namespace {

namespace pc = ce::presentation_color;
using pc::ColorSpaceKnowledge;
using pc::Encoding;

// A swapchain with DXGI private data and a present count, which is all the colour-space knowledge reads.
class FakeCountingSwapChain final : public IDXGISwapChain {
public:
    explicit FakeCountingSwapChain(UINT lastPresentCount) : lastPresentCount_(lastPresentCount) {}
    ~FakeCountingSwapChain() {
        for (auto& [key, iface] : interfaces_) {
            if (iface)
                iface->Release();
        }
    }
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
        if (refusesPrivateData_)
            return E_NOTIMPL;
        if (refusesNonEmptyPrivateData_ && size != 0)
            return E_OUTOFMEMORY;
        const std::string key = Key(guid);
        if (size == 0) {
            data_.erase(key);
            return S_OK;
        }
        const auto* bytes = static_cast<const unsigned char*>(data);
        data_[key] = std::vector<unsigned char>(bytes, bytes + size);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID guid, const IUnknown* iface) override {
        if (refusesPrivateData_)
            return E_NOTIMPL;
        const std::string key = Key(guid);
        if (auto it = interfaces_.find(key); it != interfaces_.end()) {
            if (it->second)
                it->second->Release();
            interfaces_.erase(it);
        }
        if (iface) {
            auto* mutableIface = const_cast<IUnknown*>(iface);
            mutableIface->AddRef();
            interfaces_[key] = mutableIface;
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID guid, UINT* size, void* data) override {
        const std::string key = Key(guid);
        if (const auto ifaceIt = interfaces_.find(key); ifaceIt != interfaces_.end()) {
            if (*size < sizeof(IUnknown*))
                return DXGI_ERROR_MORE_DATA;
            *size = sizeof(IUnknown*);
            if (ifaceIt->second)
                ifaceIt->second->AddRef();
            std::memcpy(data, static_cast<const void*>(&ifaceIt->second), sizeof(IUnknown*));
            return S_OK;
        }
        const auto it = data_.find(key);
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
        if (failsPresentCount_)
            return E_FAIL;
        *count = lastPresentCount_;
        return S_OK;
    }

    void SetLastPresentCount(UINT count) { lastPresentCount_ = count; }
    void RefusePrivateData() { refusesPrivateData_ = true; }
    void RefuseNonEmptyPrivateData(bool refuse) { refusesNonEmptyPrivateData_ = refuse; }
    void FailPresentCount() { failsPresentCount_ = true; }

protected:
    static std::string Key(REFGUID guid) { return std::string(reinterpret_cast<const char*>(&guid), sizeof(GUID)); }

    UINT lastPresentCount_;
    ULONG refs_ = 1;
    bool refusesPrivateData_ = false;
    bool refusesNonEmptyPrivateData_ = false;
    bool failsPresentCount_ = false;
    std::map<std::string, std::vector<unsigned char>> data_;
    std::map<std::string, IUnknown*> interfaces_;
};

// Minimal IDXGISwapChain3 stub with distinct SetColorSpace1 vtable targets.
class FakeColorSpaceSwapChain : public IDXGISwapChain3 {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
        if (!out)
            return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDXGIObject) || riid == __uuidof(IDXGISwapChain) ||
            riid == __uuidof(IDXGISwapChain1) || riid == __uuidof(IDXGISwapChain2) ||
            riid == __uuidof(IDXGISwapChain3)) {
            *out = static_cast<IDXGISwapChain3*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override { return --refs_; }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID guid, UINT size, const void* data) override {
        const std::string key(reinterpret_cast<const char*>(&guid), sizeof(GUID));
        if (size == 0) {
            data_.erase(key);
            return S_OK;
        }
        const auto* bytes = static_cast<const unsigned char*>(data);
        data_[key] = std::vector<unsigned char>(bytes, bytes + size);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID guid, UINT* size, void* data) override {
        const std::string key(reinterpret_cast<const char*>(&guid), sizeof(GUID));
        const auto it = data_.find(key);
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
        *count = 0;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_SWAP_CHAIN_DESC1*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetHwnd(HWND*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetCoreWindow(REFIID, void**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Present1(UINT, UINT, const DXGI_PRESENT_PARAMETERS*) override { return E_NOTIMPL; }
    BOOL STDMETHODCALLTYPE IsTemporaryMonoSupported() override { return FALSE; }
    HRESULT STDMETHODCALLTYPE GetRestrictToOutput(IDXGIOutput**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetBackgroundColor(const DXGI_RGBA*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetBackgroundColor(DXGI_RGBA*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetRotation(DXGI_MODE_ROTATION) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetRotation(DXGI_MODE_ROTATION*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetSourceSize(UINT, UINT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetSourceSize(UINT*, UINT*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT*) override { return E_NOTIMPL; }
    HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override { return nullptr; }
    HRESULT STDMETHODCALLTYPE SetMatrixTransform(const DXGI_MATRIX_3X2_F*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetMatrixTransform(DXGI_MATRIX_3X2_F*) override { return E_NOTIMPL; }
    UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex() override { return 0; }
    HRESULT STDMETHODCALLTYPE CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE, UINT*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetColorSpace1(DXGI_COLOR_SPACE_TYPE) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE ResizeBuffers1(UINT, UINT, UINT, DXGI_FORMAT, UINT, const UINT*,
                                             IUnknown* const*) override {
        return E_NOTIMPL;
    }

private:
    ULONG refs_ = 1;
    std::map<std::string, std::vector<unsigned char>> data_;
    std::map<std::string, IUnknown*> interfaces_;
};

class OtherColorSpaceSwapChain final : public FakeColorSpaceSwapChain {
public:
    HRESULT STDMETHODCALLTYPE SetColorSpace1(DXGI_COLOR_SPACE_TYPE) override { return S_OK; }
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

TEST(DxgiColorSpaceKnowledgeTest, OnlyAChainWatchedSinceItsCreationHasDxgisDefaultForCertain) {
    EXPECT_EQ(pc::ClassifyColorSpaceKnowledge(/*tracked=*/true, false), ColorSpaceKnowledge::kTracked);
    EXPECT_EQ(pc::ClassifyColorSpaceKnowledge(false, /*watchedSinceCreation=*/true), ColorSpaceKnowledge::kDefault);
    EXPECT_EQ(pc::ClassifyColorSpaceKnowledge(false, false), ColorSpaceKnowledge::kUnknown);
}

TEST(DxgiColorSpaceKnowledgeTest, OnlyStorageThatCanHoldHdrIsAmbiguous) {
    EXPECT_TRUE(pc::IsColorSpaceAmbiguous(DXGI_FORMAT_R10G10B10A2_UNORM, ColorSpaceKnowledge::kUnknown));
    EXPECT_FALSE(pc::IsColorSpaceAmbiguous(DXGI_FORMAT_R10G10B10A2_UNORM, ColorSpaceKnowledge::kDefault));
    EXPECT_FALSE(pc::IsColorSpaceAmbiguous(DXGI_FORMAT_R16G16B16A16_FLOAT, ColorSpaceKnowledge::kTracked));
    EXPECT_TRUE(pc::IsColorSpaceAmbiguous(DXGI_FORMAT_R16G16B16A16_FLOAT, ColorSpaceKnowledge::kDefault))
        << "scRGB for certain, but HDR on an HDR display only";
    EXPECT_TRUE(pc::IsColorSpaceAmbiguous(DXGI_FORMAT_R16G16B16A16_FLOAT, ColorSpaceKnowledge::kUnknown));
    EXPECT_FALSE(pc::IsColorSpaceAmbiguous(DXGI_FORMAT_B8G8R8A8_UNORM, ColorSpaceKnowledge::kUnknown));
}

TEST(DxgiColorSpaceKnowledgeTest, ALateAttachMakesTheTenBitContractUnknown) {
    // The session's shape: 4000 Presents before CE's first one, no SetColorSpace1 seen.
    FakeCountingSwapChain late(4000);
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
    // The wrapper sees every SetColorSpace1 call from the swapchain's creation on.
    FakeCountingSwapChain fresh(0);
    DXGIShared::NoteSwapChainWrapped(&fresh);
    DXGIShared::NoteSwapChainPresentedThroughCe(&fresh);
    // Later Presents never move the first-sight record.
    fresh.SetLastPresentCount(900);
    DXGIShared::NoteSwapChainPresentedThroughCe(&fresh);
    EXPECT_EQ(DXGIShared::QuerySwapChainColorSpaceKnowledge(&fresh), ColorSpaceKnowledge::kDefault);
    const auto contract = DXGIShared::ResolveSwapChainPresentationContract(&fresh, DXGI_FORMAT_R10G10B10A2_UNORM);
    EXPECT_FALSE(contract.colorSpaceUnknown);
    EXPECT_EQ(ScreenshotHeaderFlagsFor(contract), 0u);
}

// A game can set HDR10 between creating its swapchain and its first Present. A swapchain first met at that Present used
// to count as SDR for certain.
TEST(DxgiColorSpaceKnowledgeTest, AChainWhoseCreationNobodySawIsUnknownFromItsFirstPresent) {
    const PFN_SetColorSpace1 previousTrampoline = DXGIShared::dxgi_shared_oSetColorSpace1Trampoline.load();
    void* const previousTarget = DXGIShared::dxgi_shared_oSetColorSpace1Target.load();
    FakeColorSpaceSwapChain created;
    OtherColorSpaceSwapChain otherImpl;
    void* const watchedMethod = DXGIShared::ReadSwapChainSetColorSpace1Method(&created);
    ASSERT_NE(watchedMethod, nullptr);
    ASSERT_NE(watchedMethod, DXGIShared::ReadSwapChainSetColorSpace1Method(&otherImpl));
    DXGIShared::PublishSetColorSpace1Trampoline(
        reinterpret_cast<void*>(+[](IDXGISwapChain*, DXGI_COLOR_SPACE_TYPE) -> HRESULT { return S_OK; }), watchedMethod);

    FakeCountingSwapChain met(0);
    EXPECT_EQ(DXGIShared::QuerySwapChainColorSpaceKnowledge(&met), ColorSpaceKnowledge::kUnknown);
    DXGIShared::NoteSwapChainPresentedThroughCe(&met);
    EXPECT_EQ(DXGIShared::QuerySwapChainColorSpaceKnowledge(&met), ColorSpaceKnowledge::kUnknown);
    DXGIShared::NoteSwapChainCreated(S_OK, &met);
    EXPECT_EQ(DXGIShared::QuerySwapChainColorSpaceKnowledge(&met), ColorSpaceKnowledge::kUnknown)
        << "a later creation hook cannot vouch for what was missed";

    DXGIShared::NoteSwapChainCreated(S_OK, &created);
    DXGIShared::NoteSwapChainPresentedThroughCe(&created);
    EXPECT_EQ(DXGIShared::QuerySwapChainColorSpaceKnowledge(&created), ColorSpaceKnowledge::kDefault);

    // A different swapchain implementation whose SetColorSpace1 vtable slot is not the hooked target stays unknown.
    DXGIShared::NoteSwapChainCreated(S_OK, &otherImpl);
    DXGIShared::NoteSwapChainPresentedThroughCe(&otherImpl);
    EXPECT_EQ(DXGIShared::QuerySwapChainColorSpaceKnowledge(&otherImpl), ColorSpaceKnowledge::kUnknown);

    DXGIShared::PublishSetColorSpace1Trampoline(nullptr, nullptr);
    FakeCountingSwapChain unwatched(0);
    DXGIShared::NoteSwapChainCreated(S_OK, &unwatched);
    EXPECT_EQ(DXGIShared::QuerySwapChainColorSpaceKnowledge(&unwatched), ColorSpaceKnowledge::kUnknown)
        << "without a hook nothing says it was never set";
    DXGIShared::NoteSwapChainWrapped(&unwatched);
    EXPECT_EQ(DXGIShared::QuerySwapChainColorSpaceKnowledge(&unwatched), ColorSpaceKnowledge::kDefault)
        << "the wrapper sees every call from the creation on";
    DXGIShared::NoteSwapChainCreated(E_FAIL, &unwatched);
    DXGIShared::NoteSwapChainCreated(S_OK, nullptr);

    FakeCountingSwapChain running(4000);
    DXGIShared::NoteSwapChainWrapped(&running);
    EXPECT_EQ(DXGIShared::QuerySwapChainColorSpaceKnowledge(&running), ColorSpaceKnowledge::kUnknown)
        << "wrapped long after its creation";
    DXGIShared::PublishSetColorSpace1Trampoline(reinterpret_cast<void*>(previousTrampoline), previousTarget);
}

TEST(DxgiColorSpaceKnowledgeTest, FailedColorSpaceUpdateClearsPreviousCertainSdr) {
    FakeCountingSwapChain chain(0);
    DXGIShared::NoteSwapChainWrapped(&chain);
    ASSERT_TRUE(DXGIShared::RecordSwapChainColorSpace(&chain, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709));
    ASSERT_EQ(DXGIShared::QuerySwapChainColorSpaceKnowledge(&chain), ColorSpaceKnowledge::kTracked);

    chain.RefuseNonEmptyPrivateData(true);
    EXPECT_FALSE(DXGIShared::RecordSwapChainColorSpace(&chain, DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020));
    DXGI_COLOR_SPACE_TYPE tracked = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    EXPECT_FALSE(DXGIShared::QuerySwapChainColorSpace(&chain, tracked))
        << "stale SDR must not remain readable after a failed HDR update";
    EXPECT_EQ(DXGIShared::QuerySwapChainColorSpaceKnowledge(&chain), ColorSpaceKnowledge::kUnknown);
    const auto contract = DXGIShared::ResolveSwapChainPresentationContract(&chain, DXGI_FORMAT_R10G10B10A2_UNORM);
    EXPECT_TRUE(contract.colorSpaceUnknown);
}

// A swapchain that keeps no private data or counts no Presents says nothing about itself.
TEST(DxgiColorSpaceKnowledgeTest, AChainThatAnswersNothingIsUnknown) {
    FakeCountingSwapChain silent(0);
    silent.RefusePrivateData();
    DXGIShared::NoteSwapChainWrapped(&silent);
    DXGIShared::NoteSwapChainPresentedThroughCe(&silent);
    EXPECT_EQ(DXGIShared::QuerySwapChainColorSpaceKnowledge(&silent), ColorSpaceKnowledge::kUnknown);
}

// Windows shows FP16 pixels a game declares nothing about as scRGB. They used to be drawn on and recorded as something
// CE did not support.
TEST(DxgiColorSpaceKnowledgeTest, AnUndeclaredFp16ChainIsScRgbWhoseHdrDependsOnTheDisplay) {
    FakeCountingSwapChain game(0);
    DXGIShared::NoteSwapChainWrapped(&game);
    const auto undeclared = DXGIShared::ResolveSwapChainPresentationContract(&game, DXGI_FORMAT_R16G16B16A16_FLOAT);
    EXPECT_EQ(undeclared.encoding, Encoding::LinearScRgb);
    EXPECT_TRUE(undeclared.colorSpaceUnknown);
    EXPECT_EQ(pc::ReportedColor(undeclared), PresentedColor::UndeclaredScRgb);

    ASSERT_TRUE(DXGIShared::RecordSwapChainColorSpace(&game, DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709));
    const auto declared = DXGIShared::ResolveSwapChainPresentationContract(&game, DXGI_FORMAT_R16G16B16A16_FLOAT);
    EXPECT_FALSE(declared.colorSpaceUnknown);
    EXPECT_EQ(pc::ReportedColor(declared), PresentedColor::Hdr);
}

TEST(DxgiColorSpaceKnowledgeTest, OnlyTheMatchingSuccessfulPresentPublishesItsColour) {
    const auto memory = std::make_unique<SharedMemoryLayout>();
    const uint32_t pid = GetCurrentProcessId();
    DXGI_SWAP_CHAIN_DESC desc{};
    desc.BufferDesc.Width = 7680;
    desc.BufferDesc.Height = 4320;
    desc.BufferDesc.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
    FakeCountingSwapChain game(0), nested(0);
    ASSERT_TRUE(DXGIShared::RecordSwapChainColorSpace(&game, DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020));
    using DXGIShared::PresentColorScope;
    PresentColorScope outer(&game, true);
    ASSERT_TRUE(DXGIShared::ReportPresentedColor(memory.get(), &game, desc));
    EXPECT_EQ(memory->PresentedColors().Of(pid), PresentedColor::NotReported);
    desc.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    {
        PresentColorScope inner(&nested, true);
        DXGIShared::detail::PresentPacingScope forwarding(&nested, true);
        EXPECT_TRUE(DXGIShared::detail::PresentPacingScope::ClaimWait(&nested));
        EXPECT_FALSE(DXGIShared::detail::PresentPacingScope::ClaimWait(&nested));
        ASSERT_TRUE(DXGIShared::ReportPresentedColor(memory.get(), &nested, desc));
        PresentColorScope::Finish(S_OK, memory.get());
    }
    EXPECT_EQ(memory->PresentedColors().Of(pid), PresentedColor::Sdr);
    PresentColorScope::Finish(DXGI_ERROR_WAS_STILL_DRAWING, memory.get());
    EXPECT_EQ(memory->PresentedColors().Of(pid), PresentedColor::Sdr);
    desc.BufferDesc.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
    for (HRESULT result : {static_cast<HRESULT>(DXGI_STATUS_OCCLUDED), S_OK}) {
        PresentColorScope wrapper(&nested, true, &game);
        ASSERT_TRUE(DXGIShared::ReportPresentedColor(memory.get(), &game, desc));
        PresentColorScope::Finish(result, memory.get());
        EXPECT_EQ(memory->PresentedColors().Of(pid), result == S_OK ? PresentedColor::Hdr : PresentedColor::Sdr);
    }
}

// What every site that sees a swapchain reports to the host, a stale answer included: a Direct3D 12 game that went from
// HDR10 to a swapchain CE knew nothing about stayed HDR.
TEST(DxgiColorSpaceKnowledgeTest, TheReportFollowsTheSwapchainAlsoIntoTheUnknown) {
    const auto memory = std::make_unique<SharedMemoryLayout>();
    const uint32_t pid = GetCurrentProcessId();
    DXGI_SWAP_CHAIN_DESC desc{};
    desc.BufferDesc.Width = 7680;  // speaks before any swapchain of another test
    desc.BufferDesc.Height = 4320;
    desc.BufferDesc.Format = DXGI_FORMAT_R10G10B10A2_UNORM;

    FakeCountingSwapChain hdr(0);
    ASSERT_TRUE(DXGIShared::RecordSwapChainColorSpace(&hdr, DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020));
    DXGIShared::ReportPresentedColor(memory.get(), &hdr, desc);
    EXPECT_EQ(memory->PresentedColors().Of(pid), PresentedColor::Hdr);

    FakeCountingSwapChain late(4000);
    DXGIShared::NoteSwapChainPresentedThroughCe(&late);
    DXGIShared::ReportPresentedColor(memory.get(), &late, desc);
    EXPECT_EQ(memory->PresentedColors().Of(pid), PresentedColor::Undeclared);

    desc.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    DXGIShared::ReportPresentedColor(memory.get(), &late, desc);
    EXPECT_EQ(memory->PresentedColors().Of(pid), PresentedColor::Sdr);
    DXGIShared::ReportPresentedColor(nullptr, &late, desc);  // no host
}

// Every Present of a game with the overlay on is reported where it is captured and where the overlay is drawn. A small
// SDR window of the game used to win with that, and the HDR game was recorded as SDR.
TEST(DxgiColorSpaceKnowledgeTest, AToolWindowReportedTwiceInOnePresentDoesNotOverrideTheGame) {
    const auto memory = std::make_unique<SharedMemoryLayout>();
    const uint32_t pid = GetCurrentProcessId();
    DXGI_SWAP_CHAIN_DESC gameDesc{};
    gameDesc.BufferDesc.Width = 7680;
    gameDesc.BufferDesc.Height = 4320;
    gameDesc.BufferDesc.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
    DXGI_SWAP_CHAIN_DESC toolDesc{};
    toolDesc.BufferDesc.Width = 400;
    toolDesc.BufferDesc.Height = 300;
    toolDesc.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;

    FakeCountingSwapChain game(0);
    ASSERT_TRUE(DXGIShared::RecordSwapChainColorSpace(&game, DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020));
    FakeCountingSwapChain tool(0);
    for (UINT present = 0; present < 3; ++present) {
        game.SetLastPresentCount(present);
        tool.SetLastPresentCount(present);
        DXGIShared::ReportPresentedColor(memory.get(), &game, gameDesc);
        DXGIShared::ReportPresentedColor(memory.get(), &tool, toolDesc);
        DXGIShared::ReportPresentedColor(memory.get(), &tool, toolDesc);
        EXPECT_EQ(memory->PresentedColors().Of(pid), PresentedColor::Hdr) << "Present " << present;
    }
    tool.SetLastPresentCount(3);
    DXGIShared::ReportPresentedColor(memory.get(), &tool, toolDesc);
    EXPECT_EQ(memory->PresentedColors().Of(pid), PresentedColor::Sdr) << "the game's own window is gone";
}

// CaptureEngine was closed while the game switched to HDR10 and started again afterwards: the hook in the game must
// have kept watching, or the game counts as what it showed before.
TEST(DxgiColorSpaceKnowledgeTest, AColorSpaceSetWhileCaptureEngineIsClosedIsRecorded) {
    static int forwarded = 0;
    const PFN_SetColorSpace1 previous = DXGIShared::dxgi_shared_oSetColorSpace1Trampoline.load();
    DXGIShared::dxgi_shared_oSetColorSpace1Trampoline.store(+[](IDXGISwapChain*, DXGI_COLOR_SPACE_TYPE) -> HRESULT {
        ++forwarded;
        return S_OK;
    });
    FakeCountingSwapChain game(0);
    ASSERT_TRUE(DXGIShared::RecordSwapChainColorSpace(&game, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709));
    RequestHookShutdown();
    EXPECT_EQ(DXGIShared::DetourSetColorSpace1(&game, DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020), S_OK);
    ResumeHookRuntime();
    DXGIShared::dxgi_shared_oSetColorSpace1Trampoline.store(previous);
    EXPECT_EQ(forwarded, 1);
    EXPECT_EQ(DXGIShared::ResolveSwapChainPresentationContract(&game, DXGI_FORMAT_R10G10B10A2_UNORM).encoding,
              Encoding::Hdr10Pq);
}

TEST(DxgiColorSpaceKnowledgeTest, KnownEncodingsConvertToCertainContracts) {
    const pc::PresentationContract vulkan = Encoding::Hdr10Pq;
    EXPECT_EQ(vulkan.encoding, Encoding::Hdr10Pq);
    EXPECT_FALSE(vulkan.colorSpaceUnknown) << "routes that know their encoding never raise the flag";
}

TEST(DxgiColorSpaceKnowledgeTest, UncountedSwapChainObservationsInOnePresentShareFallbackId) {
    const auto memory = std::make_unique<SharedMemoryLayout>();
    const uint32_t pid = GetCurrentProcessId();
    DXGI_SWAP_CHAIN_DESC gameDesc{};
    gameDesc.BufferDesc.Width = 7680;
    gameDesc.BufferDesc.Height = 4320;
    gameDesc.BufferDesc.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
    DXGI_SWAP_CHAIN_DESC toolDesc{};
    toolDesc.BufferDesc.Width = 400;
    toolDesc.BufferDesc.Height = 300;
    toolDesc.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;

    FakeCountingSwapChain game(0);
    ASSERT_TRUE(DXGIShared::RecordSwapChainColorSpace(&game, DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020));
    FakeCountingSwapChain tool(0);
    tool.FailPresentCount();

    using DXGIShared::PresentColorScope;
    {
        PresentColorScope scope(&game, true);
        ASSERT_TRUE(DXGIShared::ReportPresentedColor(memory.get(), &game, gameDesc));
        PresentColorScope::Finish(S_OK, memory.get());
    }
    EXPECT_EQ(memory->PresentedColors().Of(pid), PresentedColor::Hdr);

    // Three observations inside a single Present must count as one Present even when GetLastPresentCount fails.
    {
        PresentColorScope scope(&tool, true);
        EXPECT_FALSE(DXGIShared::ReportPresentedColor(memory.get(), &tool, toolDesc));
        EXPECT_FALSE(DXGIShared::ReportPresentedColor(memory.get(), &tool, toolDesc));
        EXPECT_FALSE(DXGIShared::ReportPresentedColor(memory.get(), &tool, toolDesc));
        PresentColorScope::Finish(S_OK, memory.get());
    }
    EXPECT_EQ(memory->PresentedColors().Of(pid), PresentedColor::Hdr);

    // A second genuine Present of the smaller window succeeds and takes over.
    {
        PresentColorScope scope(&tool, true);
        EXPECT_TRUE(DXGIShared::ReportPresentedColor(memory.get(), &tool, toolDesc));
        PresentColorScope::Finish(DXGI_STATUS_OCCLUDED, memory.get());
    }
    EXPECT_EQ(memory->PresentedColors().Of(pid), PresentedColor::Hdr) << "failed Present must not commit takeover";
    {
        PresentColorScope scope(&tool, true);
        EXPECT_TRUE(DXGIShared::ReportPresentedColor(memory.get(), &tool, toolDesc));
        PresentColorScope::Finish(S_OK, memory.get());
    }
    EXPECT_EQ(memory->PresentedColors().Of(pid), PresentedColor::Sdr);
}

TEST(DxgiColorSpaceKnowledgeTest, SeparateVisibleDxgiWindowsCannotStealOwnership) {
    const auto memory = std::make_unique<SharedMemoryLayout>();
    const uint32_t pid = GetCurrentProcessId();
    const HWND gameWindow = CreateWindowExW(0, L"STATIC", L"", WS_POPUP | WS_VISIBLE, 0, 0, 64, 64, nullptr, nullptr,
                                            GetModuleHandleW(nullptr), nullptr);
    const HWND toolWindow = CreateWindowExW(0, L"STATIC", L"", WS_POPUP | WS_VISIBLE, 80, 0, 64, 64, nullptr, nullptr,
                                            GetModuleHandleW(nullptr), nullptr);
    ASSERT_TRUE(gameWindow && toolWindow);

    DXGI_SWAP_CHAIN_DESC gameDesc{};
    gameDesc.BufferDesc.Width = 7680;
    gameDesc.BufferDesc.Height = 4320;
    gameDesc.BufferDesc.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
    gameDesc.OutputWindow = gameWindow;
    DXGI_SWAP_CHAIN_DESC toolDesc = gameDesc;
    toolDesc.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    toolDesc.OutputWindow = toolWindow;

    FakeCountingSwapChain game(0);
    ASSERT_TRUE(DXGIShared::RecordSwapChainColorSpace(&game, DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020));
    FakeCountingSwapChain tool(0);

    ASSERT_TRUE(DXGIShared::ReportPresentedColor(memory.get(), &game, gameDesc));
    EXPECT_EQ(memory->PresentedColors().Of(pid), PresentedColor::Hdr);
    for (UINT present = 1; present <= 5; ++present) {
        tool.SetLastPresentCount(present);
        EXPECT_FALSE(DXGIShared::ReportPresentedColor(memory.get(), &tool, toolDesc));
        EXPECT_EQ(memory->PresentedColors().Of(pid), PresentedColor::Hdr);
    }

    // Destroy the game window first so the tool window can take over cleanly and no visible HWND lingers in s_speaker.
    DestroyWindow(gameWindow);
    tool.SetLastPresentCount(6);
    EXPECT_TRUE(DXGIShared::ReportPresentedColor(memory.get(), &tool, toolDesc));
    EXPECT_EQ(memory->PresentedColors().Of(pid), PresentedColor::Sdr);
    DestroyWindow(toolWindow);
}

TEST(DxgiColorSpaceKnowledgeTest, ReleasingSpeakingSwapChainReleasesOwnershipWhileWindowRemainsVisible) {
    const auto memory = std::make_unique<SharedMemoryLayout>();
    const uint32_t pid = GetCurrentProcessId();
    const HWND splashWindow = CreateWindowExW(0, L"STATIC", L"", WS_POPUP | WS_VISIBLE, 0, 0, 64, 64, nullptr, nullptr,
                                              GetModuleHandleW(nullptr), nullptr);
    const HWND nextWindow = CreateWindowExW(0, L"STATIC", L"", WS_POPUP | WS_VISIBLE, 80, 0, 64, 64, nullptr, nullptr,
                                            GetModuleHandleW(nullptr), nullptr);
    ASSERT_TRUE(splashWindow && nextWindow);

    DXGI_SWAP_CHAIN_DESC splashDesc{};
    splashDesc.BufferDesc.Width = 7680;
    splashDesc.BufferDesc.Height = 4320;
    splashDesc.BufferDesc.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
    splashDesc.OutputWindow = splashWindow;
    DXGI_SWAP_CHAIN_DESC nextDesc = splashDesc;
    nextDesc.BufferDesc.Width = 1920;
    nextDesc.BufferDesc.Height = 1080;
    nextDesc.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    nextDesc.OutputWindow = nextWindow;

    {
        FakeCountingSwapChain splash(0);
        ASSERT_TRUE(DXGIShared::RecordSwapChainColorSpace(&splash, DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020));
        ASSERT_TRUE(DXGIShared::ReportPresentedColor(memory.get(), &splash, splashDesc));
        EXPECT_EQ(memory->PresentedColors().Of(pid), PresentedColor::Hdr);
        // `splash` is destroyed here while `splashWindow` remains visible.
    }

    FakeCountingSwapChain next(1);
    EXPECT_TRUE(DXGIShared::ReportPresentedColor(memory.get(), &next, nextDesc))
        << "destroyed swapchain must not pin ownership to a lingering visible window";
    EXPECT_EQ(memory->PresentedColors().Of(pid), PresentedColor::Sdr);
    DestroyWindow(splashWindow);
    DestroyWindow(nextWindow);
}

TEST(DxgiColorSpaceKnowledgeTest, FailedLifetimeSentinelRegistrationKeepsOwnership) {
    const auto memory = std::make_unique<SharedMemoryLayout>();
    const uint32_t pid = GetCurrentProcessId();
    const HWND gameWindow = CreateWindowExW(0, L"STATIC", L"", WS_POPUP | WS_VISIBLE, 0, 0, 64, 64, nullptr, nullptr,
                                            GetModuleHandleW(nullptr), nullptr);
    const HWND toolWindow = CreateWindowExW(0, L"STATIC", L"", WS_POPUP | WS_VISIBLE, 80, 0, 64, 64, nullptr, nullptr,
                                            GetModuleHandleW(nullptr), nullptr);
    ASSERT_TRUE(gameWindow && toolWindow);

    DXGI_SWAP_CHAIN_DESC gameDesc{};
    gameDesc.BufferDesc.Width = 3840;
    gameDesc.BufferDesc.Height = 2160;
    gameDesc.BufferDesc.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
    gameDesc.OutputWindow = gameWindow;
    DXGI_SWAP_CHAIN_DESC toolDesc = gameDesc;
    toolDesc.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    toolDesc.OutputWindow = toolWindow;

    FakeCountingSwapChain game(0);
    ASSERT_TRUE(DXGIShared::RecordSwapChainColorSpace(&game, DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020));
    game.RefusePrivateData();
    FakeCountingSwapChain tool(0);

    // Failed SetPrivateDataInterface must not release ownership of the still-live swapchain.
    ASSERT_TRUE(DXGIShared::ReportPresentedColor(memory.get(), &game, gameDesc));
    EXPECT_EQ(memory->PresentedColors().Of(pid), PresentedColor::Hdr);
    for (UINT present = 1; present <= 5; ++present) {
        tool.SetLastPresentCount(present);
        EXPECT_FALSE(DXGIShared::ReportPresentedColor(memory.get(), &tool, toolDesc));
        EXPECT_EQ(memory->PresentedColors().Of(pid), PresentedColor::Hdr);
    }

    DXGIShared::NoteSwapChainEnded(&game);
    DestroyWindow(gameWindow);
    DestroyWindow(toolWindow);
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
