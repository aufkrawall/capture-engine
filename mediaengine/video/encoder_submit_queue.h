#pragma once

// The encoder thread and the frames waiting for it.
//
// A game that fills the GPU gives other processes few turns, down to one per
// game frame, so conversions and encodes finish in bursts. The capture thread
// used to send every frame itself and therefore stood still whenever the
// encoder's own pipeline was full: a pause of a few game frames already cost
// output slots although NVENC caught up right after it. Here the capture
// thread only hands a frame over at its conversion fence. One worker waits for
// that fence, sends the frame and collects packets, and the queue in between
// absorbs the pause (measured on an RTX 5070 at 4K120 under full load:
// llm-wiki/nvenc-encoding.md "Encoder thread").
//
// The queue is elastic: up to `base` frames always, up to `max` only while the
// caller confirms that the pool may grow. When it is full, Push() blocks, so a
// lasting overload still reaches the CFR pacer as the wall time of the
// hand-over, exactly as before.

#include <windows.h>

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>

#include "av1_show_existing_session.h"
#include "encoder_device_bridge.h"

struct AVFrame;

namespace ce::media {

// A frame handed over at its work-device fence value; `frame` is an owned reference.
struct QueuedEncoderFrame {
    AVFrame* frame = nullptr;
    uint64_t fenceValue = 0;
    Av1SubmitRates rates;  // the encoder's rates from this frame on
    const char* label = "";
    bool logPacketDebug = false;
    int blockActivity = -1;  // EncoderBlockActivity's measurement of this frame
    AVFrame* firstPass = nullptr;  // EncoderFirstPass's small version of it, owned
    bool newFrame = false;         // not a repeat of the one before
    // The queue's own: how the wait for the conversion ended, once it did.
    bool settled = false;
    EncoderDeviceBridge::WaitResult conversion = EncoderDeviceBridge::WaitResult::Complete;
    uint64_t conversionWaitUs = 0;
    uint64_t handedOverUs = 0;          // both on the steady clock
    uint64_t conversionFinishedUs = 0;  // or when the encoder thread found it finished
};

struct EncoderSubmitQueueLimits {
    size_t base = 1;
    size_t max = 1;
    size_t ahead = 0;  // a frame waits until this many after it are prepared as well
};

// `base` covers the usual conversion latency (DeferredSubmitDepth). `max` is
// the pause the queue absorbs; with the frames inside the encoder it stays
// within the textures FFmpeg keeps registered with NVENC.
inline constexpr int kElasticSubmitBudgetMs = 300;
inline constexpr size_t kEncoderRegisteredFrames = 64;  // FFmpeg's MAX_REGISTERED_FRAMES
EncoderSubmitQueueLimits ResolveSubmitQueueLimits(int fps, int64_t encoderPipelineFrames, size_t framesAhead = 0);

// Whether `growthBytes` more video memory leave the process a tenth of its
// budget. An unknown budget is no room: `base` always works.
bool VideoMemoryAllowsGrowth(uint64_t usageBytes, uint64_t budgetBytes, uint64_t growthBytes);

class EncoderSubmitQueue {
public:
    using WaitResult = EncoderDeviceBridge::WaitResult;
    // Everything here runs on the worker. The queue frees the frame afterwards.
    struct Callbacks {
        std::function<WaitResult(uint64_t fenceValue, DWORD timeoutMs)> wait;
        std::function<bool(QueuedEncoderFrame& frame)> send;
        // A frame the encoder did not get. `wait` is Complete when send() refused it or it was discarded.
        std::function<void(const QueuedEncoderFrame& frame, WaitResult wait, uint64_t waitedUs)> dropped;
        // Optional. Runs in order, once per frame whose conversion is done, before its own send() and that of the
        // `ahead` frames before it. If one more is done as well, its turn comes before this frame's send(): work it
        // starts on the encoder then overlaps the encode of this one.
        std::function<void(QueuedEncoderFrame& frame)> prepare;
    };
    // A conversion that takes longer than this is lost with its GPU work. Long
    // enough for the pause of about two seconds that the first GPU work of a
    // process can take while a game fills the GPU.
    static constexpr DWORD kConversionTimeoutMs = 5000;

    EncoderSubmitQueue() = default;
    ~EncoderSubmitQueue();
    EncoderSubmitQueue(const EncoderSubmitQueue&) = delete;
    EncoderSubmitQueue& operator=(const EncoderSubmitQueue&) = delete;

    void Start(const EncoderSubmitQueueLimits& limits, Callbacks callbacks);
    bool Running() const {
        return worker_.joinable();
    }
    // Takes the frame, then blocks while more than the allowed number wait.
    void Push(const QueuedEncoderFrame& frame, const std::function<bool()>& mayGrow);
    // Sends everything still queued and ends the worker. After one conversion
    // that never finished, the rest is dropped instead of waited for. Returns
    // the number of frames dropped on the way.
    size_t DrainAndStop();
    // Ends the worker after the frame it is working on; returns the dropped rest.
    size_t DropAndStop();

    size_t Pending() const;
    // More frames wait than conversion latency explains: the encoder is behind.
    bool Backlogged() const;

    // Since the last call.
    struct Window {
        size_t pending = 0;
        size_t pendingPeak = 0;
        EncoderSubmitQueueLimits limits;
        uint64_t blocked = 0;  // hand-overs that had to wait for room
        uint64_t blockedUs = 0;
        uint64_t blockedMaxUs = 0;
        uint64_t conversions = 0;  // frames whose fence was waited for
        uint64_t conversionWaitUs = 0;
        uint64_t conversionWaitMaxUs = 0;
    };
    Window TakeWindow();

private:
    enum class Mode : uint8_t { Running, Draining, Dropping };
    void Run();
    void Settle(QueuedEncoderFrame& frame, bool wait);
    size_t Stop(Mode mode);

    mutable std::mutex mutex_;
    std::condition_variable work_;
    std::condition_variable room_;
    std::deque<QueuedEncoderFrame> frames_;
    size_t pending_ = 0;  // queued plus the one the worker holds
    size_t droppedWhileStopping_ = 0;
    Mode mode_ = Mode::Running;
    Window window_;
    EncoderSubmitQueueLimits limits_;
    Callbacks callbacks_;
    std::thread worker_;
};

}  // namespace ce::media
