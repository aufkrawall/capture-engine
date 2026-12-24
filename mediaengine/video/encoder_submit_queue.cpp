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

uint64_t NowUs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count());
}

uint64_t ElapsedUs(Clock::time_point start) {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count());
}

}  // namespace

EncoderSubmitQueueLimits ResolveSubmitQueueLimits(int fps, int64_t encoderPipelineFrames, size_t framesAhead) {
    EncoderSubmitQueueLimits limits;
    limits.ahead = framesAhead;
    limits.base = DeferredSubmitDepth(fps) + framesAhead;
    const int64_t elastic = (static_cast<int64_t>(kElasticSubmitBudgetMs) * std::max(fps, 0) + 999) / 1000 +
                            static_cast<int64_t>(framesAhead);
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
    frames_.back().handedOverUs = NowUs();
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

// Without `wait` only a conversion that is already done.
void EncoderSubmitQueue::Settle(QueuedEncoderFrame& frame, bool wait) {
    if (frame.settled)
        return;
    const auto start = Clock::now();
    const WaitResult result = callbacks_.wait(frame.fenceValue, wait ? kConversionTimeoutMs : 0);
    if (!wait && result != WaitResult::Complete)
        return;
    frame.settled = true;
    frame.conversion = result;
    frame.conversionWaitUs = ElapsedUs(start);
    frame.conversionFinishedUs = NowUs();
    if (result == WaitResult::Complete && callbacks_.prepare)
        callbacks_.prepare(frame);
}

void EncoderSubmitQueue::Run() {
    SetThreadDescription(GetCurrentThread(), L"CE Encoder Submit");
    // The capture side runs at the same priority; the work between two waits is short.
    const ce::platform::RealtimeThreadTask realtime(L"Pro Audio", AVRT_PRIORITY_HIGH);
    // Media Foundation's encoder is driven from here as well.
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    DLL_Log("[EncoderQueue] Encoder thread started (%s): %zu frames always, up to %zu while video memory allows it",
            realtime.Description(), limits_.base, limits_.max);
    bool conversionLost = false;  // the last one waited for
    std::unique_lock<std::mutex> lock(mutex_);
    while (true) {
        work_.wait(lock, [&] { return frames_.size() > limits_.ahead || mode_ != Mode::Running; });
        if (frames_.empty())
            break;
        // Push() only appends, which leaves references into the deque valid; only this thread takes entries out.
        const size_t needed = std::min(frames_.size(), limits_.ahead + 1);
        for (size_t index = 0; index <= needed && index < frames_.size(); ++index) {
            if (mode_ == Mode::Dropping || (mode_ == Mode::Draining && conversionLost))
                break;
            QueuedEncoderFrame& frame = frames_[index];
            const bool settledBefore = frame.settled;
            lock.unlock();
            // One more than needed only matters to `prepare`.
            if (index < needed || callbacks_.prepare)
                Settle(frame, index < needed);
            lock.lock();
            if (frame.settled && !settledBefore)
                conversionLost = frame.conversion != WaitResult::Complete;
        }
        QueuedEncoderFrame entry = frames_.front();
        frames_.pop_front();
        const bool discard = !entry.settled || mode_ == Mode::Dropping;
        lock.unlock();

        const bool sent = !discard && entry.conversion == WaitResult::Complete && callbacks_.send(entry);
        if (!sent)
            callbacks_.dropped(entry, entry.conversion, entry.conversionWaitUs);
        av_frame_free(&entry.frame);
        av_frame_free(&entry.firstPass);

        lock.lock();
        --pending_;
        if (!sent && mode_ != Mode::Running)
            ++droppedWhileStopping_;
        if (entry.settled) {
            ++window_.conversions;
            window_.conversionWaitUs += entry.conversionWaitUs;
            window_.conversionWaitMaxUs = std::max(window_.conversionWaitMaxUs, entry.conversionWaitUs);
        }
        room_.notify_one();
    }
    lock.unlock();
    if (SUCCEEDED(com))
        CoUninitialize();
}

}  // namespace ce::media
