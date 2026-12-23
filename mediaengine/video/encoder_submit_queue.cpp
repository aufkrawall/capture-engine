#include "encoder_submit_queue.h"

#include <objbase.h>

#include <algorithm>
#include <chrono>
#include <utility>

#include "common/platform/realtime_thread_task.h"
#include "mediaengine/engine/mediaengine.h"
#include "mediaengine/engine/mediaengine_handles.h"

extern "C" {
#include <libavutil/frame.h>
}

namespace ce::media {

namespace {

using Clock = std::chrono::steady_clock;

uint64_t ElapsedUs(Clock::time_point start) {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count());
}

}  // namespace

EncoderSubmitQueueLimits ResolveSubmitQueueLimits(int fps, int64_t encoderPipelineFrames) {
    EncoderSubmitQueueLimits limits;
    limits.base = DeferredSubmitDepth(fps);
    const int64_t elastic = (static_cast<int64_t>(kElasticSubmitBudgetMs) * std::max(fps, 0) + 999) / 1000;
    // One texture is being converted while the queue and the encoder are full.
    const int64_t registered = static_cast<int64_t>(kEncoderRegisteredFrames) - 1 - std::max<int64_t>(encoderPipelineFrames, 0);
    limits.max = std::max(limits.base, static_cast<size_t>(std::max<int64_t>(std::min(elastic, registered), 1)));
    return limits;
}

bool VideoMemoryAllowsGrowth(uint64_t usageBytes, uint64_t budgetBytes, uint64_t growthBytes) {
    const uint64_t usable = budgetBytes - budgetBytes / 10;
    return usageBytes < usable && growthBytes <= usable - usageBytes;
}

EncoderSubmitQueue::~EncoderSubmitQueue() {
    DropAndStop();
}

void EncoderSubmitQueue::Start(const EncoderSubmitQueueLimits& limits, Callbacks callbacks) {
    DropAndStop();
    limits_ = limits;
    callbacks_ = std::move(callbacks);
    mode_ = Mode::Running;
    droppedWhileStopping_ = 0;
    window_ = {};
    worker_ = std::thread(WithInheritedLogRoute([this] { Run(); }));
}

void EncoderSubmitQueue::Push(const QueuedEncoderFrame& frame, const std::function<bool()>& mayGrow) {
    std::unique_lock<std::mutex> lock(mutex_);
    frames_.push_back(frame);
    ++pending_;
    window_.pendingPeak = std::max(window_.pendingPeak, pending_);
    work_.notify_one();
    const auto fits = [&] {
        return pending_ <= limits_.base || (pending_ <= limits_.max && mayGrow && mayGrow());
    };
    if (fits())
        return;
    const auto start = Clock::now();
    room_.wait(lock, fits);
    const uint64_t waitedUs = ElapsedUs(start);
    ++window_.blocked;
    window_.blockedUs += waitedUs;
    window_.blockedMaxUs = std::max(window_.blockedMaxUs, waitedUs);
}

size_t EncoderSubmitQueue::DrainAndStop() {
    return Stop(Mode::Draining);
}

size_t EncoderSubmitQueue::DropAndStop() {
    return Stop(Mode::Dropping);
}

size_t EncoderSubmitQueue::Stop(Mode mode) {
    if (!worker_.joinable())
        return 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        mode_ = mode;
    }
    work_.notify_one();
    worker_.join();
    return droppedWhileStopping_;
}

size_t EncoderSubmitQueue::Pending() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return pending_;
}

bool EncoderSubmitQueue::Backlogged() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return pending_ > limits_.base;
}

EncoderSubmitQueue::Window EncoderSubmitQueue::TakeWindow() {
    std::lock_guard<std::mutex> lock(mutex_);
    Window taken = window_;
    taken.pending = pending_;
    taken.limits = limits_;
    window_ = {};
    window_.pendingPeak = pending_;
    return taken;
}

void EncoderSubmitQueue::PrepareNext() {
    QueuedEncoderFrame* next = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // Push() only appends, which leaves references into the deque valid; only the worker takes entries out.
        if (mode_ != Mode::Dropping && !frames_.empty())
            next = &frames_.front();
    }
    if (!next || next->prepared || callbacks_.wait(next->fenceValue, 0) != WaitResult::Complete)
        return;
    callbacks_.prepare(*next);
    next->prepared = true;
}

void EncoderSubmitQueue::Run() {
    SetThreadDescription(GetCurrentThread(), L"CE Encoder Submit");
    // The capture side runs at the same priority; the work between two waits is short.
    const ce::platform::RealtimeThreadTask realtime(L"Pro Audio", AVRT_PRIORITY_HIGH);
    // Media Foundation's encoder is driven from here as well.
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    DLL_Log("[EncoderQueue] Encoder thread started (%s): %zu frames always, up to %zu while video memory allows it",
            realtime.Description(), limits_.base, limits_.max);
    bool conversionsLost = false;
    std::unique_lock<std::mutex> lock(mutex_);
    while (true) {
        work_.wait(lock, [&] { return !frames_.empty() || mode_ != Mode::Running; });
        if (frames_.empty())
            break;
        QueuedEncoderFrame entry = frames_.front();
        frames_.pop_front();
        const bool stopping = mode_ != Mode::Running;
        const bool discard = mode_ == Mode::Dropping || (stopping && conversionsLost);
        lock.unlock();

        WaitResult result = WaitResult::Complete;
        uint64_t waitedUs = 0;
        bool sent = false;
        if (!discard) {
            const auto start = Clock::now();
            result = callbacks_.wait(entry.fenceValue, kConversionTimeoutMs);
            waitedUs = ElapsedUs(start);
            conversionsLost = result != WaitResult::Complete;
            if (result == WaitResult::Complete && callbacks_.prepare) {
                if (!std::exchange(entry.prepared, true))
                    callbacks_.prepare(entry);
                PrepareNext();
            }
            sent = result == WaitResult::Complete && callbacks_.send(entry);
        }
        if (!sent)
            callbacks_.dropped(entry, result, waitedUs);
        av_frame_free(&entry.frame);
        av_frame_free(&entry.firstPass);

        lock.lock();
        --pending_;
        if (!sent && mode_ != Mode::Running)
            ++droppedWhileStopping_;
        if (!discard) {
            ++window_.conversions;
            window_.conversionWaitUs += waitedUs;
            window_.conversionWaitMaxUs = std::max(window_.conversionWaitMaxUs, waitedUs);
        }
        room_.notify_one();
    }
    lock.unlock();
    if (SUCCEEDED(com))
        CoUninitialize();
}

}  // namespace ce::media
