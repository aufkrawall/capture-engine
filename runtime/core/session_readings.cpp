// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "runtime/core/session_readings.h"

#include <algorithm>

#include "common/capture/recording_audio_warnings.h"

namespace ce::engine {
namespace {

static_assert(ce::audio_warning::kOutputMissing == CE_AUDIO_WARNING_OUTPUT_MISSING &&
                  ce::audio_warning::kMicrophoneMissing == CE_AUDIO_WARNING_MICROPHONE_MISSING &&
                  ce::audio_warning::kMicrophoneSilent == CE_AUDIO_WARNING_MICROPHONE_SILENT,
              "the status passes the media engine's bits on as they are");

// The bitrate is the average over this long: short enough to follow the scene, long enough that one keyframe or one
// muxer flush does not show as a jump.
constexpr uint64_t kRateWindowMs = 4000;
// Below this the first packets would be reported as a rate.
constexpr uint64_t kRateMinimumMs = 1000;

uint32_t ToKbps(uint64_t bytes, uint64_t overMs) {
    if (overMs == 0)
        return 0;
    // Bits per millisecond are kilobits per second.
    return static_cast<uint32_t>((std::min<uint64_t>)(bytes * 8ULL / overMs, UINT32_MAX));
}

uint32_t ReplayFillPermille(uint64_t bufferedMs, const AppConfig& config) {
    const uint64_t lengthMs = static_cast<uint64_t>(config.replayBuffer.durationSeconds) * 1000ULL;
    return lengthMs == 0 ? 0 : static_cast<uint32_t>((std::min<uint64_t>)(1000ULL, bufferedMs * 1000ULL / lengthMs));
}

}  // namespace

RecordingReadings SessionReadings::Read(const CaptureState& state, const AppConfig& config, uint64_t nowMs) {
    RecordingReadings readings;
    const int64_t liveSince = state.recordingStartTime.load(std::memory_order_acquire);
    if (liveSince != liveSince_) {
        liveSince_ = liveSince;
        written_.clear();
    }
    if (liveSince <= 0 || nowMs < static_cast<uint64_t>(liveSince))
        return readings;
    readings.elapsedUs = static_cast<int64_t>(nowMs - static_cast<uint64_t>(liveSince)) * 1000;
    readings.framesDropped = state.hostDroppedFrames.load(std::memory_order_relaxed);
    readings.framesRepeated = state.duplicateFrames.load(std::memory_order_relaxed);
    readings.bytes = state.sessionBytes.load(std::memory_order_relaxed);
    readings.audioWarnings = state.recordingAudioWarnings.load(std::memory_order_relaxed);
    if (state.HasRuntimeFlag(kCaptureRuntimeFlagReplayBufferActive)) {
        // The buffer drops its oldest packets once it is full, so its rate is what it holds over the time it covers.
        const uint64_t bufferedMs = state.replayBufferedMs.load(std::memory_order_relaxed);
        readings.replayFillPermille = ReplayFillPermille(bufferedMs, config);
        readings.bitrateKbps = ToKbps(readings.bytes, bufferedMs);
    } else {
        readings.bitrateKbps = WriteRateKbps(readings.bytes, nowMs);
    }
    return readings;
}

uint32_t SessionReadings::WriteRateKbps(uint64_t bytes, uint64_t nowMs) {
    // A count that went back belongs to another file, and so does everything remembered before it.
    if (!written_.empty() && (bytes < written_.back().bytes || nowMs < written_.back().atMs))
        written_.clear();
    written_.push_back({nowMs, bytes});
    // The newest count that is at least a window old stays: it is where the average starts.
    while (written_.size() > 1 && nowMs - written_[1].atMs >= kRateWindowMs)
        written_.pop_front();
    const uint64_t spanMs = nowMs - written_.front().atMs;
    return spanMs < kRateMinimumMs ? 0 : ToKbps(bytes - written_.front().bytes, spanMs);
}

}  // namespace ce::engine
