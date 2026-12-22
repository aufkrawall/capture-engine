#include "encoder_submit_telemetry.h"

#include <windows.h>

#include <algorithm>

namespace ce::media {

namespace {

// Frames whose packet never came back; far more than any encoder holds.
constexpr size_t kMaxAwaitingPackets = 256;
constexpr uint64_t kWindowMs = 1000;

int64_t QpcNow() {
    LARGE_INTEGER now = {};
    QueryPerformanceCounter(&now);
    return now.QuadPart;
}

int64_t QpcPerSecond() {
    static const int64_t frequency = [] {
        LARGE_INTEGER value = {};
        QueryPerformanceFrequency(&value);
        return value.QuadPart;
    }();
    return frequency;
}

uint64_t Average(uint64_t sum, uint64_t count) {
    return count > 0 ? sum / count : 0;
}

}  // namespace

void EncoderSubmitTelemetry::Reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    inFlight_.store(0, std::memory_order_release);
    submitted_.store(0, std::memory_order_release);
    submitQpcByPts_.clear();
    sums_ = {};
    lastWindowMs_ = 0;
}

void EncoderSubmitTelemetry::OnAccepted() {
    const int64_t frames = inFlight_.fetch_add(1, std::memory_order_acq_rel) + 1;
    std::lock_guard<std::mutex> lock(mutex_);
    sums_.inFlightPeak = std::max(sums_.inFlightPeak, static_cast<uint64_t>(std::max<int64_t>(frames, 0)));
}

void EncoderSubmitTelemetry::OnDropped() {
    inFlight_.fetch_sub(1, std::memory_order_acq_rel);
}

void EncoderSubmitTelemetry::OnSubmitted(int64_t pts) {
    submitted_.fetch_add(1, std::memory_order_acq_rel);
    std::lock_guard<std::mutex> lock(mutex_);
    submitQpcByPts_[pts] = QpcNow();
    while (submitQpcByPts_.size() > kMaxAwaitingPackets)
        submitQpcByPts_.erase(submitQpcByPts_.begin());
}

void EncoderSubmitTelemetry::OnPacket(int64_t pts) {
    inFlight_.fetch_sub(1, std::memory_order_acq_rel);
    std::lock_guard<std::mutex> lock(mutex_);
    const auto submitted = submitQpcByPts_.find(pts);
    if (submitted == submitQpcByPts_.end())
        return;
    const int64_t ticks = std::max<int64_t>(QpcNow() - submitted->second, 0);
    submitQpcByPts_.erase(submitted);
    const auto latencyUs = static_cast<uint64_t>(ticks * 1000000 / std::max<int64_t>(QpcPerSecond(), 1));
    sums_.latencyUs += latencyUs;
    ++sums_.latencies;
    sums_.latencyMaxUs = std::max(sums_.latencyMaxUs, latencyUs);
}

void EncoderSubmitTelemetry::OnSendCall(uint64_t us) {
    std::lock_guard<std::mutex> lock(mutex_);
    sums_.sendUs += us;
    ++sums_.sends;
}

void EncoderSubmitTelemetry::OnReceiveCall(uint64_t us) {
    std::lock_guard<std::mutex> lock(mutex_);
    sums_.receiveUs += us;
    ++sums_.receives;
}

void EncoderSubmitTelemetry::OnPipelineFull() {
    std::lock_guard<std::mutex> lock(mutex_);
    ++sums_.pipelineFull;
}

bool EncoderSubmitTelemetry::TakeWindow(uint64_t nowMs, Window* window) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (lastWindowMs_ != 0 && nowMs - lastWindowMs_ < kWindowMs)
        return false;
    window->sends = sums_.sends;
    window->sendAvgUs = Average(sums_.sendUs, sums_.sends);
    window->receiveAvgUs = Average(sums_.receiveUs, sums_.receives);
    window->packetLatencyAvgUs = Average(sums_.latencyUs, sums_.latencies);
    window->packetLatencyMaxUs = sums_.latencyMaxUs;
    window->inFlight = InFlight();
    window->inFlightPeak = std::max(sums_.inFlightPeak, window->inFlight);
    window->pipelineFull = sums_.pipelineFull;
    window->awaitingPacket = submitQpcByPts_.size();
    sums_ = {};
    sums_.inFlightPeak = window->inFlight;
    lastWindowMs_ = nowMs;
    return true;
}

}  // namespace ce::media
