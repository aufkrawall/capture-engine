#include <gtest/gtest.h>

#include <d3d11_4.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <functional>
#include <future>
#include <latch>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "common/platform/raii_helpers.h"
#include "mediaengine/engine/mediaengine_instance.h"
#include "mediaengine/engine/pipeline_device_lock.h"

namespace {

// A device whose own lock only notes what happens to it.
class RecordingDevice final : public ID3D11Multithread {
public:
    explicit RecordingDevice(std::vector<std::string>& events) : events_(events) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** object) override {
        *object = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references; }
    ULONG STDMETHODCALLTYPE Release() override { return --references; }
    void STDMETHODCALLTYPE Enter() override {
        events_.emplace_back("enter");
        if (onEnter)
            onEnter();
    }
    void STDMETHODCALLTYPE Leave() override { events_.emplace_back("leave"); }
    BOOL STDMETHODCALLTYPE SetMultithreadProtected(BOOL) override { return TRUE; }
    BOOL STDMETHODCALLTYPE GetMultithreadProtected() override { return TRUE; }

    ULONG references = 1;
    std::function<void()> onEnter;

private:
    std::vector<std::string>& events_;
};

using Events = std::vector<std::string>;

}  // namespace

TEST(PipelineDeviceLockTest, TheDeviceIsEnteredOncePerHoldAndLeftWithIt) {
    Events events;
    RecordingDevice device(events);
    PipelineDeviceLock lock;
    lock.Bind(&device);

    lock.lock();
    lock.lock();
    events.emplace_back("held twice");
    lock.unlock();
    events.emplace_back("held once");
    lock.unlock();
    EXPECT_EQ(events, (Events{"enter", "held twice", "held once", "leave"}));

    lock.Bind(nullptr);
    EXPECT_EQ(device.references, 1u) << "the lock must not keep a released device alive";
}

// A thread waiting for the device's lock must not hold anything another thread needs on its way to unlocking it.
TEST(PipelineDeviceLockTest, NothingIsHeldWhileTheDeviceLockIsAwaited) {
    Events events;
    RecordingDevice waitedFor(events);
    PipelineDeviceLock lock;
    lock.Bind(&waitedFor);
    bool takenMeanwhile = false;
    bool first = true;
    waitedFor.onEnter = [&] {
        if (!std::exchange(first, false))
            return;
        std::thread other([&] {
            lock.lock();
            takenMeanwhile = true;
            lock.unlock();
        });
        other.join();
    };

    lock.lock();
    lock.unlock();
    EXPECT_TRUE(takenMeanwhile);
    lock.Bind(nullptr);
}

TEST(PipelineDeviceLockTest, ADeviceBoundWhileWaitingIsEnteredToo) {
    Events oldEvents;
    Events newEvents;
    RecordingDevice oldDevice(oldEvents);
    RecordingDevice newDevice(newEvents);
    PipelineDeviceLock lock;
    lock.Bind(&oldDevice);
    oldDevice.onEnter = [&] { lock.Bind(&newDevice); };

    lock.lock();
    EXPECT_EQ(oldEvents, (Events{"enter", "leave"}));
    EXPECT_EQ(newEvents, (Events{"enter"}));
    lock.unlock();
    EXPECT_EQ(newEvents, (Events{"enter", "leave"}));
    lock.Bind(nullptr);
    EXPECT_EQ(oldDevice.references, 1u);
    EXPECT_EQ(newDevice.references, 1u);
}

TEST(PipelineDeviceLockTest, WithoutADeviceItIsAnOrdinaryRecursiveLock) {
    PipelineDeviceLock lock;
    int value = 0;
    auto work = [&] {
        for (int i = 0; i < 10000; ++i) {
            std::lock_guard<PipelineDeviceLock> outer(lock);
            std::lock_guard<PipelineDeviceLock> inner(lock);
            ++value;
        }
    };
    std::thread other(work);
    work();
    other.join();
    EXPECT_EQ(value, 20000);
}

// The reported freeze, with a real device: Windows 10 calls the capture callback on a thread that owns the device's
// lock, and the callback takes the pipeline's, while the encoder thread takes the pipeline's and then calls Direct3D.
// With a pipeline lock that is only a mutex beside the device's, this stands still within the first rounds.
TEST(PipelineDeviceLockTest, ACallbackThatOwnsTheDeviceLockAndTheEncoderDoNotBlockEachOther) {
    MediaEngineInstance instance;
    ID3D11Device* device = instance.GetSharedDevice();
    if (!device)
        GTEST_SKIP() << "no D3D11 adapter";
    ce::ComGuard<ID3D11Multithread> deviceLock;
    ASSERT_TRUE(SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(deviceLock.addressof()))));
    ASSERT_TRUE(deviceLock->GetMultithreadProtected());
    D3D11_BUFFER_DESC desc = {};
    desc.ByteWidth = 256;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    ce::ComGuard<ID3D11Buffer> source;
    ce::ComGuard<ID3D11Buffer> target;
    ASSERT_TRUE(SUCCEEDED(device->CreateBuffer(&desc, nullptr, source.addressof())));
    ASSERT_TRUE(SUCCEEDED(device->CreateBuffer(&desc, nullptr, target.addressof())));
    ID3D11DeviceContext* context = instance.sharedContext;

    constexpr int kRounds = 20000;
    std::latch start(2);
    std::atomic<bool> insideCallback{false};
    std::atomic<int> splitSequences{0};
    std::thread callback([&] {
        start.arrive_and_wait();
        for (int round = 0; round < kRounds; ++round) {
            deviceLock->Enter();
            insideCallback.store(true);
            {
                std::lock_guard<PipelineDeviceLock> lock(instance.d3d11Mutex);
                context->CopyResource(target.get(), source.get());
            }
            insideCallback.store(false);
            deviceLock->Leave();
        }
    });
    std::thread encoder([&] {
        start.arrive_and_wait();
        for (int round = 0; round < kRounds; ++round) {
            std::lock_guard<PipelineDeviceLock> lock(instance.d3d11Mutex);
            if (insideCallback.load())
                splitSequences.fetch_add(1);
            context->CopyResource(target.get(), source.get());
        }
    });

    std::future<void> finished = std::async(std::launch::async, [&] {
        callback.join();
        encoder.join();
    });
    // Not a measurement: only a deadlock gets here, and its threads can never be joined.
    if (finished.wait_for(std::chrono::minutes(2)) != std::future_status::ready) {
        std::fprintf(stderr, "the capture callback and the encoder are deadlocked\n");
        std::fflush(stderr);
        TerminateProcess(GetCurrentProcess(), 1);
    }
    EXPECT_EQ(splitSequences.load(), 0);
    source.reset();
    target.reset();
    deviceLock.reset();
    instance.ReleaseSharedDevice();
}
