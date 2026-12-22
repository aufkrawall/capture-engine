#pragma once

// What the encoder has in hand and how long it takes: written by the thread
// that drives it (the capture thread, or the encoder thread of
// encoder_submit_queue.h), read once per second for [VideoEncoder Timing] and
// lock-free by the audio pull, which subtracts the frames still in flight.

#include <atomic>
#include <cstdint>
#include <mutex>
#include <unordered_map>

namespace ce::media {

class EncoderSubmitTelemetry {
public:
    void Reset();

    // A frame CE counts on the encoder for, from the hand-over on.
    void OnAccepted();
    // An accepted frame the encoder never got.
    void OnDropped();
    // The encoder took it: its latency starts.
    void OnSubmitted(int64_t pts);
    void OnPacket(int64_t pts);
    void OnSendCall(uint64_t us);
    void OnReceiveCall(uint64_t us);
    // A submit that had to collect packets first.
    void OnPipelineFull();

    uint64_t InFlight() const {
        const int64_t frames = inFlight_.load(std::memory_order_acquire);
        return frames > 0 ? static_cast<uint64_t>(frames) : 0;
    }
    uint64_t Submitted() const {
        return submitted_.load(std::memory_order_acquire);
    }

    struct Window {
        uint64_t sends = 0;
        uint64_t sendAvgUs = 0;
        uint64_t receiveAvgUs = 0;
        uint64_t packetLatencyAvgUs = 0;
        uint64_t packetLatencyMaxUs = 0;
        uint64_t inFlight = 0;
        uint64_t inFlightPeak = 0;
        uint64_t pipelineFull = 0;
        size_t awaitingPacket = 0;
    };
    // At most once per second; false in between.
    bool TakeWindow(uint64_t nowMs, Window* window);

private:
    struct Sums {
        uint64_t sendUs = 0;
        uint64_t sends = 0;
        uint64_t receiveUs = 0;
        uint64_t receives = 0;
        uint64_t latencyUs = 0;
        uint64_t latencies = 0;
        uint64_t latencyMaxUs = 0;
        uint64_t inFlightPeak = 0;
        uint64_t pipelineFull = 0;
    };

    std::atomic<int64_t> inFlight_{0};
    std::atomic<uint64_t> submitted_{0};
    std::mutex mutex_;
    std::unordered_map<int64_t, int64_t> submitQpcByPts_;
    Sums sums_;
    uint64_t lastWindowMs_ = 0;
};

}  // namespace ce::media
