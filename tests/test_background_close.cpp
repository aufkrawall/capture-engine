#include <gtest/gtest.h>

#include <windows.h>
#include <objbase.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "captureengine/media/background_close.h"
#include "captureengine/media/wgc_ended_capture.h"

#if __has_include(<winrt/Windows.Graphics.Capture.h>)
#define CE_TEST_WGC 1
#include <winrt/Windows.Graphics.h>
#include <winrt/Windows.System.h>

#include "captureengine/media/wgc_capture.h"
#else
#define CE_TEST_WGC 0
#endif

// User report 2026-12-19 (Windows 10): stopping a WGC recording left the file unfinished, the yellow capture border on
// screen and CaptureEngine impossible to close. GraphicsCaptureSession.Close() is a call into another Windows process
// that sometimes never returns there, and it ran on the thread that finalizes the recording.

namespace {

using ce::wgc::BackgroundClose;

constexpr DWORD kBoundMs = 60000;  // an upper bound for a hang, never a timing expectation

struct Event {
    HANDLE handle = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    Event() = default;
    Event(const Event&) = delete;
    Event& operator=(const Event&) = delete;
    ~Event() { CloseHandle(handle); }
    void Set() const { SetEvent(handle); }
    bool Wait() const { return WaitForSingleObject(handle, kBoundMs) == WAIT_OBJECT_0; }
};

// Runs `body` on a fresh single-threaded apartment that never pumps messages, as the engine thread is during a
// screenshot, and returns whether it came back.
bool ReturnsOnSingleThreadedApartment(std::function<void()> body) {
    auto* owned = new std::function<void()>(std::move(body));
    HANDLE thread = CreateThread(
        nullptr, 0,
        [](void* parameter) -> DWORD {
            const std::unique_ptr<std::function<void()>> run(static_cast<std::function<void()>*>(parameter));
            const HRESULT apartment = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
            (*run)();
            if (SUCCEEDED(apartment))
                CoUninitialize();
            return 0;
        },
        owned, 0, nullptr);
    if (!thread) {
        delete owned;
        return false;
    }
    const bool returned = WaitForSingleObject(thread, kBoundMs) == WAIT_OBJECT_0;
    CloseHandle(thread);
    return returned;
}

bool StopsBeingStuck(const BackgroundClose& closes) {
    const ULONGLONG give_up = GetTickCount64() + kBoundMs;
    while (closes.HasStuck()) {
        if (GetTickCount64() > give_up)
            return false;
        std::this_thread::yield();
    }
    return true;
}

}  // namespace

TEST(BackgroundCloseTest, ACloseThatNeverReturnsHoldsUpNobody) {
    const auto release = std::make_shared<Event>();
    const auto closes = std::make_shared<BackgroundClose>();
    ASSERT_TRUE(ReturnsOnSingleThreadedApartment(
        [release, closes] { closes->Begin("stuck session", [release] { release->Wait(); }); }));

    const auto unfinished = closes->Finish(0);
    ASSERT_EQ(unfinished.size(), 1u);
    EXPECT_EQ(unfinished.front().what, "stuck session");
    EXPECT_TRUE(closes->HasStuck());

    // A later close is still waited for, the stuck one is not: waiting for it would report it again after the bound.
    const auto later = std::make_shared<std::atomic<bool>>(false);
    closes->Begin("next session", [later] { *later = true; });
    EXPECT_TRUE(closes->Finish(kBoundMs).empty());
    EXPECT_TRUE(later->load());
    EXPECT_TRUE(closes->HasStuck());

    release->Set();
    EXPECT_TRUE(StopsBeingStuck(*closes));
}

TEST(BackgroundCloseTest, FinishedMeansEverythingTheWorkOwnedIsGone) {
    struct Seen {
        std::atomic<int> apartment{-1};
        std::atomic<DWORD> thread{0};
    };
    const auto seen = std::make_shared<Seen>();
    auto owned = std::make_shared<int>(1);
    const std::weak_ptr<int> watched = owned;
    BackgroundClose closes;
    ASSERT_TRUE(ReturnsOnSingleThreadedApartment([&closes, seen, held = std::move(owned)]() mutable {
        closes.Begin("session", [seen, object = std::move(held)] {
            APTTYPE type{};
            APTTYPEQUALIFIER qualifier{};
            if (SUCCEEDED(CoGetApartmentType(&type, &qualifier)))
                seen->apartment = static_cast<int>(type);
            seen->thread = GetCurrentThreadId();
        });
    }));
    EXPECT_TRUE(closes.Finish(kBoundMs).empty());
    EXPECT_TRUE(watched.expired());
    // Also with no other thread of the process in the multithreaded apartment, and after the caller left its own.
    EXPECT_EQ(seen->apartment.load(), static_cast<int>(APTTYPE_MTA));
    EXPECT_NE(seen->thread.load(), GetCurrentThreadId());
    EXPECT_FALSE(closes.HasStuck());
}

TEST(BackgroundCloseTest, WorkThatThrowsIsFinished) {
    BackgroundClose closes;
    closes.Begin("session", [] { throw 1; });
    closes.Begin("nothing", nullptr);
    EXPECT_TRUE(closes.Finish(kBoundMs).empty());
}

TEST(BackgroundCloseTest, OnlyAStuckCloseIsDumpedAndOnlyOnce) {
    int dumps = 0;
    const auto dump = [&dumps] {
        ++dumps;
        return true;
    };
    BackgroundClose closes;
    EXPECT_TRUE(ce::wgc::FinishCaptureCloses(closes, 0, dump));
    closes.Begin("session", [] {});
    EXPECT_TRUE(ce::wgc::FinishCaptureCloses(closes, kBoundMs, dump));
    EXPECT_EQ(dumps, 0);

    const auto release = std::make_shared<Event>();
    closes.Begin("stuck session", [release] { release->Wait(); });
    closes.Begin("stuck item", [release] { release->Wait(); });
    EXPECT_FALSE(ce::wgc::FinishCaptureCloses(closes, 0, dump));
    EXPECT_EQ(dumps, 1);
    EXPECT_TRUE(ce::wgc::FinishCaptureCloses(closes, 0, dump)) << "what is stuck was reported already";
    EXPECT_EQ(dumps, 1);
    release->Set();
    EXPECT_TRUE(StopsBeingStuck(closes));
}

#if CE_TEST_WGC
namespace {

namespace capture = winrt::Windows::Graphics::Capture;
namespace foundation = winrt::Windows::Foundation;

struct Steps {
    void Add(const char* step) {
        std::lock_guard<std::mutex> lock(mutex);
        list.emplace_back(step);
    }
    std::vector<std::string> List() {
        std::lock_guard<std::mutex> lock(mutex);
        return list;
    }
    std::mutex mutex;
    std::vector<std::string> list;
};

constexpr int64_t kFrameToken = 41;
constexpr int64_t kItemToken = 42;

struct FakeSession : winrt::implements<FakeSession, capture::IGraphicsCaptureSession, foundation::IClosable> {
    FakeSession(std::shared_ptr<Steps> steps, std::shared_ptr<Event> entered, std::shared_ptr<Event> answer)
        : steps_(std::move(steps)), entered_(std::move(entered)), answer_(std::move(answer)) {}
    void StartCapture() {}
    void Close() {
        steps_->Add("close session");
        entered_->Set();
        answer_->Wait();
    }

private:
    std::shared_ptr<Steps> steps_;
    std::shared_ptr<Event> entered_;
    std::shared_ptr<Event> answer_;
};

struct FakeFramePool
    : winrt::implements<FakeFramePool, capture::IDirect3D11CaptureFramePool, foundation::IClosable> {
    FakeFramePool(std::shared_ptr<Steps> steps, bool closeFails) : steps_(std::move(steps)), closeFails_(closeFails) {}
    void Recreate(winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice const&,
                  winrt::Windows::Graphics::DirectX::DirectXPixelFormat, int32_t,
                  winrt::Windows::Graphics::SizeInt32 const&) {}
    capture::Direct3D11CaptureFrame TryGetNextFrame() { return nullptr; }
    winrt::event_token FrameArrived(foundation::TypedEventHandler<capture::Direct3D11CaptureFramePool,
                                                                  foundation::IInspectable> const&) {
        return {kFrameToken};
    }
    void FrameArrived(winrt::event_token const& token) noexcept {
        steps_->Add(token.value == kFrameToken ? "unsubscribe frames" : "unsubscribe frames with a wrong token");
    }
    capture::GraphicsCaptureSession CreateCaptureSession(capture::GraphicsCaptureItem const&) { return nullptr; }
    winrt::Windows::System::DispatcherQueue DispatcherQueue() { return nullptr; }
    void Close() {
        steps_->Add("close pool");
        if (closeFails_)
            throw winrt::hresult_error(E_FAIL);
    }

private:
    std::shared_ptr<Steps> steps_;
    bool closeFails_;
};

struct FakeItem : winrt::implements<FakeItem, capture::IGraphicsCaptureItem> {
    explicit FakeItem(std::shared_ptr<Steps> steps) : steps_(std::move(steps)) {}
    winrt::hstring DisplayName() { return L"test"; }
    winrt::Windows::Graphics::SizeInt32 Size() { return {}; }
    winrt::event_token Closed(
        foundation::TypedEventHandler<capture::GraphicsCaptureItem, foundation::IInspectable> const&) {
        return {kItemToken};
    }
    void Closed(winrt::event_token const& token) noexcept {
        steps_->Add(token.value == kItemToken ? "unsubscribe item" : "unsubscribe item with a wrong token");
    }

private:
    std::shared_ptr<Steps> steps_;
};

struct FakeCapture {
    std::shared_ptr<Steps> steps = std::make_shared<Steps>();
    std::shared_ptr<Event> closeEntered = std::make_shared<Event>();
    std::shared_ptr<Event> answer = std::make_shared<Event>();

    ce::wgc::EndedCapture End(bool poolCloseFails) const {
        ce::wgc::EndedCapture ended;
        ended.framePool =
            winrt::make<FakeFramePool>(steps, poolCloseFails).as<capture::Direct3D11CaptureFramePool>();
        ended.frameArrived = {kFrameToken};
        ended.session = winrt::make<FakeSession>(steps, closeEntered, answer).as<capture::GraphicsCaptureSession>();
        return ended;
    }
};

}  // namespace

// The report itself: Windows does not answer the close, and the caller (the thread that finalizes the recording) goes
// on. Frames and frame events have ended before Windows is asked, so the hang holds no frame back either.
TEST(WgcEndedCaptureTest, TheCallerGoesOnWhileWindowsNeverClosesTheSession) {
    const FakeCapture fake;
    const auto closes = std::make_shared<BackgroundClose>();
    ASSERT_TRUE(ReturnsOnSingleThreadedApartment(
        [&fake, closes] { ce::wgc::CloseEndedCapture("capture session", fake.End(false), *closes); }))
        << "ending a capture waited for Windows";
    ASSERT_TRUE(fake.closeEntered->Wait());
    EXPECT_EQ(fake.steps->List(), (std::vector<std::string>{"unsubscribe frames", "close pool", "close session"}));
    const auto unfinished = closes->Finish(0);
    ASSERT_EQ(unfinished.size(), 1u);
    EXPECT_EQ(unfinished.front().what, "capture session");
    fake.answer->Set();
    EXPECT_TRUE(StopsBeingStuck(*closes));
}

TEST(WgcEndedCaptureTest, AFramePoolThatFailsToCloseDoesNotKeepTheSessionOpen) {
    const FakeCapture fake;
    fake.answer->Set();
    BackgroundClose closes;
    ce::wgc::CloseEndedCapture("capture session", fake.End(true), closes);
    EXPECT_TRUE(closes.Finish(kBoundMs).empty());
    EXPECT_EQ(fake.steps->List(), (std::vector<std::string>{"unsubscribe frames", "close pool", "close session"}));
}

TEST(WgcEndedCaptureTest, TheCaptureItemIsOnlyUnsubscribed) {
    const auto steps = std::make_shared<Steps>();
    BackgroundClose closes;
    ce::wgc::EndedCapture ended;
    ended.item = winrt::make<FakeItem>(steps).as<capture::GraphicsCaptureItem>();
    ended.itemClosed = {kItemToken};
    ce::wgc::CloseEndedCapture("capture item", std::move(ended), closes);
    EXPECT_TRUE(closes.Finish(kBoundMs).empty());
    EXPECT_EQ(steps->List(), (std::vector<std::string>{"unsubscribe item"}));
}

// A probe against the real Windows objects, not part of a gate because it captures the screen of whoever runs it:
// sessions are created on one apartment (recordings: multithreaded, desktop screenshots: the engine's single-threaded
// one, which does not pump meanwhile) and closed by the background thread. Run with --gtest_also_run_disabled_tests.
TEST(WgcEndedCaptureTest, DISABLED_RealCapturesCloseInTheBackground) {
    constexpr int kCycles = 15;
    std::atomic<uint64_t> slowestStopMs{0};
    std::atomic<uint64_t> slowestCloseMs{0};
    const auto cycle = [&](std::atomic<int>& captured) {
        winrt::com_ptr<ID3D11Device> device;
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                     nullptr, 0, D3D11_SDK_VERSION, device.put(), nullptr, nullptr)))
            return;
        WGCCapture wgc;
        if (!wgc.Init(device.get()) || !wgc.StartCapture())
            return;
        WaitForSingleObject(wgc.GetFrameArrivedEvent(), 2000);
        WGCCapturedFrame last;
        if (wgc.GetNextFrame(last) && last.texture) {
            last.texture->Release();
            ++captured;
        }
        const ULONGLONG stopping = GetTickCount64();
        wgc.StopCapture();
        const ULONGLONG stopped = GetTickCount64();
        // The same capture starts again at once, as after a failed retarget.
        if (wgc.StartCapture())
            wgc.StopCapture();
        const ULONGLONG waiting = GetTickCount64();
        EXPECT_TRUE(ce::wgc::SystemCaptureClose().Finish(kBoundMs).empty());
        slowestStopMs = std::max<uint64_t>(slowestStopMs, stopped - stopping);
        slowestCloseMs = std::max<uint64_t>(slowestCloseMs, GetTickCount64() - waiting);
    };
    std::atomic<int> sta{0};
    std::atomic<int> mta{0};
    EXPECT_TRUE(ReturnsOnSingleThreadedApartment([&] {
        for (int i = 0; i < kCycles; ++i)
            cycle(sta);
    }));
    std::thread([&] {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        for (int i = 0; i < kCycles; ++i)
            cycle(mta);
        winrt::uninit_apartment();
    }).join();
    EXPECT_TRUE(ce::wgc::SystemCaptureClose().Finish(kBoundMs).empty());
    EXPECT_EQ(sta.load(), kCycles);
    EXPECT_EQ(mta.load(), kCycles);
    printf("slowest stop %llu ms, slowest wait for both closes behind it %llu ms\n",
           static_cast<unsigned long long>(slowestStopMs.load()),
           static_cast<unsigned long long>(slowestCloseMs.load()));
}
#endif
