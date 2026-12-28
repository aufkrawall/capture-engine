#include <gtest/gtest.h>

#include "hook/capture/screenshot_hook.h"

#include "hook/capture/screenshot_worker.h"
#include "tests/hang_limit.h"

#include <windows.h>

#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {

std::atomic<uint32_t> g_sequence{1};

std::string WideToUtf8(const std::wstring& value) {
    if (value.empty())
        return {};
    const int required = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(),
                                             static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (required <= 0)
        return {};
    std::string result(static_cast<size_t>(required), '\0');
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), result.data(),
                            required, nullptr, nullptr) != required) {
        return {};
    }
    return result;
}

std::filesystem::path UniqueDirectory() {
    return std::filesystem::temp_directory_path() /
           (L"ce_screenshot_worker_" + std::to_wstring(GetCurrentProcessId()) + L"_" +
            std::to_wstring(g_sequence.fetch_add(1, std::memory_order_relaxed)));
}

std::string UniqueEventName() {
    return "Local\\CaptureEngineScreenshotWorkerTest_" + std::to_string(GetCurrentProcessId()) + "_" +
           std::to_string(g_sequence.fetch_add(1, std::memory_order_relaxed));
}

class ScreenshotWorkerTest : public testing::Test {
protected:
    void TearDown() override {
        ShutdownScreenshotWorker();
        if (!directory_.empty()) {
            std::error_code error;
            std::filesystem::remove_all(directory_, error);
        }
    }

    bool PrepareRequest(const std::filesystem::path& partPath, uint64_t requestId) {
        const std::string utf8Path = WideToUtf8(partPath.wstring());
        eventName_ = UniqueEventName();
        if (utf8Path.empty() || utf8Path.size() >= sizeof(shared_.runtimeState.screenshotPath) ||
            eventName_.size() >= sizeof(shared_.runtimeState.screenshotCompletionEventName)) {
            return false;
        }
        event_.reset(CreateEventA(nullptr, FALSE, FALSE, eventName_.c_str()));
        if (!event_)
            return false;
        return shared_.runtimeState.PostScreenshotRequest(requestId, GetCurrentProcessId(), utf8Path, eventName_);
    }

    struct HandleCloser {
        void operator()(void* handle) const {
            if (handle)
                CloseHandle(static_cast<HANDLE>(handle));
        }
    };

    using UniqueHandle = std::unique_ptr<void, HandleCloser>;

    SharedMemoryLayout shared_{};
    UniqueHandle event_;
    std::string eventName_;
    std::filesystem::path directory_;
};

}  // namespace

TEST_F(ScreenshotWorkerTest, PublishesExactRawPayloadBeforeSignalingSuccess) {
    directory_ = UniqueDirectory();
    ASSERT_TRUE(std::filesystem::create_directories(directory_));
    const std::filesystem::path partPath = directory_ / L"capture.part";
    const std::filesystem::path readyPath = directory_ / L"capture.ready";
    constexpr uint64_t requestId = 17;
    const SourceClaim source = shared_.BeginSource(GetCurrentProcessId());
    ASSERT_TRUE(PrepareRequest(partPath, requestId));

    const std::array<uint8_t, 16> pixels{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    ASSERT_TRUE(QueueScreenshotPixels(&shared_, requestId, pixels.data(), 2, 2, 8, ScreenshotPixelFormat::BGRA8,
                                      ScreenshotColorEncoding::SRGB));
    ASSERT_EQ(WaitForSingleObject(event_.get(), ce::test_support::kHangLimitMs), WAIT_OBJECT_0);

    // The injector sees the game exit before the waiting controller gets to consume the result.
    char wake[128]{};
    ASSERT_TRUE(shared_.RetireSource(source, wake, sizeof(wake)));
    EXPECT_STREQ(wake, eventName_.c_str());
    EXPECT_EQ(shared_.runtimeState.ScreenshotRequest().id, requestId);
    EXPECT_EQ(shared_.runtimeState.ScreenshotRequest().status, ScreenshotRequestStatus::Succeeded);
    EXPECT_EQ(shared_.runtimeState.ScreenshotRequest().payload, ScreenshotPayloadKind::RawV2);
    EXPECT_FALSE(std::filesystem::exists(partPath));
    ASSERT_TRUE(std::filesystem::exists(readyPath));

    std::ifstream input(readyPath, std::ios::binary);
    ScreenshotRawHeaderV2 header{};
    std::array<uint8_t, 16> storedPixels{};
    input.read(reinterpret_cast<char*>(&header), sizeof(header));
    input.read(reinterpret_cast<char*>(storedPixels.data()), storedPixels.size());
    ASSERT_TRUE(input.good());
    EXPECT_EQ(header.requestId, requestId);
    EXPECT_EQ(header.totalSize, sizeof(header) + pixels.size());
    EXPECT_EQ(header.payloadSize, pixels.size());
    EXPECT_EQ(storedPixels, pixels);
}

TEST_F(ScreenshotWorkerTest, PublishesOwnedPixelsWithoutASecondProducerCopy) {
    directory_ = UniqueDirectory();
    ASSERT_TRUE(std::filesystem::create_directories(directory_));
    const std::filesystem::path partPath = directory_ / L"owned.part";
    const std::filesystem::path readyPath = directory_ / L"owned.ready";
    constexpr uint64_t requestId = 19;
    ASSERT_TRUE(PrepareRequest(partPath, requestId));

    std::vector<uint8_t> pixels{10, 20, 30, 255, 40, 50, 60, 255};
    const std::vector<uint8_t> expected = pixels;
    ASSERT_TRUE(QueueOwnedScreenshotPixels(&shared_, requestId, std::move(pixels), 2, 1, 8,
                                           ScreenshotPixelFormat::BGRA8, ScreenshotColorEncoding::SRGB));
    ASSERT_EQ(WaitForSingleObject(event_.get(), ce::test_support::kHangLimitMs), WAIT_OBJECT_0);

    std::ifstream input(readyPath, std::ios::binary);
    ScreenshotRawHeaderV2 header{};
    std::vector<uint8_t> stored(expected.size());
    input.read(reinterpret_cast<char*>(&header), sizeof(header));
    input.read(reinterpret_cast<char*>(stored.data()), static_cast<std::streamsize>(stored.size()));
    ASSERT_TRUE(input.good());
    EXPECT_EQ(header.requestId, requestId);
    EXPECT_EQ(stored, expected);
}

TEST_F(ScreenshotWorkerTest, ReportsWorkerPublicationFailureWithoutLeavingPartFile) {
    directory_ = UniqueDirectory();
    const std::filesystem::path partPath = directory_ / L"missing" / L"capture.part";
    constexpr uint64_t requestId = 23;
    ASSERT_TRUE(PrepareRequest(partPath, requestId));

    const std::array<uint8_t, 4> pixel{1, 2, 3, 4};
    ASSERT_TRUE(QueueScreenshotPixels(&shared_, requestId, pixel.data(), 1, 1, 4, ScreenshotPixelFormat::BGRA8,
                                      ScreenshotColorEncoding::SRGB));
    ASSERT_EQ(WaitForSingleObject(event_.get(), ce::test_support::kHangLimitMs), WAIT_OBJECT_0);

    EXPECT_EQ(shared_.runtimeState.ScreenshotRequest().id, requestId);
    EXPECT_EQ(shared_.runtimeState.ScreenshotRequest().status, ScreenshotRequestStatus::Failed);
    EXPECT_NE(shared_.runtimeState.ScreenshotRequest().error, ERROR_SUCCESS);
    EXPECT_EQ(shared_.runtimeState.ScreenshotRequest().payload, ScreenshotPayloadKind::None);
    EXPECT_FALSE(std::filesystem::exists(partPath));
}

namespace {

using Microsoft::WRL::ComPtr;

constexpr UINT kSourceWidth = 4;
constexpr UINT kSourceHeight = 2;

// A 4x2 BGRA8 render target on WARP and the direct queue it is read back on.
class PreparedDx12ScreenshotTest : public ScreenshotWorkerTest {
protected:
    void SetUp() override {
        ComPtr<IDXGIFactory4> factory;
        ComPtr<IDXGIAdapter> warp;
        ASSERT_EQ(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)), S_OK);
        ASSERT_EQ(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)), S_OK);
        ASSERT_EQ(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device_)), S_OK);
        D3D12_COMMAND_QUEUE_DESC queueDesc{};
        ASSERT_EQ(device_->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue_)), S_OK);
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                         D3D12_MEMORY_POOL_UNKNOWN, 0, 0};
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = kSourceWidth;
        desc.Height = kSourceHeight;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        ASSERT_EQ(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON,
                                                   nullptr, IID_PPV_ARGS(&source_)),
                  S_OK);
        directory_ = UniqueDirectory();
        ASSERT_TRUE(std::filesystem::create_directories(directory_));
    }

    bool Prepare(PreparedDx12Screenshot& screenshot, uint64_t requestId) {
        IUnknown* const keepAlive[] = {source_.Get()};
        return screenshot.Prepare(device_.Get(), source_.Get(), &shared_, requestId,
                                  ce::presentation_color::Encoding::Sdr709, keepAlive, std::size(keepAlive));
    }

    ScreenshotRequestStatus Status() const {
        return shared_.runtimeState.ScreenshotRequest().status;
    }

    ComPtr<ID3D12Device> device_;
    ComPtr<ID3D12CommandQueue> queue_;
    ComPtr<ID3D12Resource> source_;
};

}  // namespace

// Talos, 20261211_092313: a second route found the held screenshot's request still pending, served it and took the
// worker slot, and the held copy's readback was refused with its GPU work already submitted.
TEST_F(PreparedDx12ScreenshotTest, APreparedRequestIsServedByNobodyElseAndItsReadbackIsNotRefused) {
    constexpr uint64_t requestId = 31;
    ASSERT_TRUE(PrepareRequest(directory_ / L"held.part", requestId));
    PreparedDx12Screenshot held;
    ASSERT_TRUE(Prepare(held, requestId));
    EXPECT_EQ(GetPendingScreenshotRequestId(&shared_), 0u) << "another route would serve the request as well";
    EXPECT_FALSE(ReserveScreenshotWorkerSlot()) << "another producer could take the slot the held copy needs";

    // The producer lets go of the source right after submitting, as the held screenshot does.
    ASSERT_TRUE(held.Submit(queue_.Get()));
    source_.Reset();
    ASSERT_EQ(WaitForSingleObject(event_.get(), ce::test_support::kHangLimitMs), WAIT_OBJECT_0);
    EXPECT_EQ(Status(), ScreenshotRequestStatus::Succeeded);
    EXPECT_TRUE(std::filesystem::exists(directory_ / L"held.ready"));
    EXPECT_FALSE(held.Submit(queue_.Get())) << "submitted once";
}

// Both paths had seen the request as pending. The second one found the worker taken by the first and reported the first
// one's request as busy, which woke the controller before the picture was there.
TEST_F(PreparedDx12ScreenshotTest, ASecondPathCannotEndTheRequestTheFirstOneClaimed) {
    constexpr uint64_t requestId = 43;
    ASSERT_TRUE(PrepareRequest(directory_ / L"competing.part", requestId));
    PreparedDx12Screenshot first;
    ASSERT_TRUE(Prepare(first, requestId));

    PreparedDx12Screenshot second;
    EXPECT_FALSE(Prepare(second, requestId));
    // What the callers do when their capture came to nothing.
    CompleteScreenshotRequest(&shared_, requestId, ScreenshotRequestStatus::Failed, ERROR_READ_FAULT);
    EXPECT_EQ(Status(), ScreenshotRequestStatus::Writing);
    EXPECT_EQ(shared_.runtimeState.ScreenshotRequest().error, 0u);
    EXPECT_EQ(WaitForSingleObject(event_.get(), 0), static_cast<DWORD>(WAIT_TIMEOUT));

    ASSERT_TRUE(first.Submit(queue_.Get()));
    ASSERT_EQ(WaitForSingleObject(event_.get(), ce::test_support::kHangLimitMs), WAIT_OBJECT_0);
    EXPECT_EQ(Status(), ScreenshotRequestStatus::Succeeded);
    EXPECT_TRUE(std::filesystem::exists(directory_ / L"competing.ready"));
}

TEST_F(PreparedDx12ScreenshotTest, ABusyWorkerRefusesBeforeAnyGpuWorkAndKeepsNoReference) {
    constexpr uint64_t requestId = 37;
    ASSERT_TRUE(PrepareRequest(directory_ / L"busy.part", requestId));
    ASSERT_TRUE(ReserveScreenshotWorkerSlot());
    source_->AddRef();
    const ULONG references = source_->Release();
    PreparedDx12Screenshot refused;
    EXPECT_FALSE(Prepare(refused, requestId));
    EXPECT_FALSE(refused.Submit(queue_.Get()));
    EXPECT_EQ(Status(), ScreenshotRequestStatus::Busy);
    source_->AddRef();
    EXPECT_EQ(source_->Release(), references);
    ReleaseScreenshotWorkerSlot();
}

TEST_F(PreparedDx12ScreenshotTest, OneNeverSubmittedReturnsTheSlotAndFailsItsRequest) {
    constexpr uint64_t requestId = 41;
    ASSERT_TRUE(PrepareRequest(directory_ / L"dropped.part", requestId));
    source_->AddRef();
    const ULONG references = source_->Release();
    {
        PreparedDx12Screenshot dropped;
        ASSERT_TRUE(Prepare(dropped, requestId));
    }
    EXPECT_EQ(WaitForSingleObject(event_.get(), 0), WAIT_OBJECT_0);
    EXPECT_EQ(Status(), ScreenshotRequestStatus::Failed);
    source_->AddRef();
    EXPECT_EQ(source_->Release(), references);
    EXPECT_TRUE(ReserveScreenshotWorkerSlot());
    ReleaseScreenshotWorkerSlot();
}
