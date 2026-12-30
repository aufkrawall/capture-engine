#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "constants.h"

// Byte budget for CFR output when the mux writer, not the encoder, is the limit.
//
// A recording never drops encoded packets: once the mux queue reaches its limit,
// WriteFrame blocks the encoder thread. Every CFR slot that falls due while it is
// blocked becomes timeline debt, and the time-based overload pacer cannot shed it,
// because a cheap cached repeat then waits for the previous fresh frame's bytes to
// drain and measures as slow as a fresh one. Bytes are the scarce resource.
//
// This controller answers two questions every window: what the writer can take on
// average while the queue absorbs its pauses, and what the recording would produce
// unbraked. Their ratio is the byte share, and the encoder's bitrate follows it
// while every fresh frame stays: a little less detail for a while is far less
// visible than missing movement (the user's decision, 2026-12-30). Frames are given
// up, in the same share, only where the bitrate cannot follow or did not help and
// the queue is nearly full. Dropping frames alone saves next to nothing: a rate
// control that is not told spends the whole bitrate on the ones left (session
// 20261230_040042: 5% fresh slots, still 90% of the bytes). Never touched: CFR PTS
// and the audio timeline.
//
// ResilientOutputSink keeps a slow destination's backlog on the local disk, so this
// only acts when that disk is full or is the slow destination itself.

namespace ce::capture_policy {

constexpr uint64_t kCfrMuxByteBudgetWindowUs = 250'000;
// A single stalled write credits no busy time until it completes; wait up to this
// long for one to finish before judging the writer stalled.
constexpr uint64_t kCfrMuxByteBudgetMaxWindowUs = 1'000'000;
// The queue absorbs short output stalls. Engage only once a quarter of it holds a
// sustained deficit, aim back below an eighth (the pressure log's own bands).
constexpr uint32_t kCfrMuxByteBudgetEngageFillPermille = 250;
constexpr uint32_t kCfrMuxByteBudgetExitFillPermille = 125;
// Share of the writer's capacity withheld at a full queue, so a backlog drains.
constexpr double kCfrMuxByteBudgetFullQueueDrainShare = 0.5;
// The byte share may at most double per window: a writer that just came back has
// shown its speed for a moment only.
constexpr double kCfrMuxByteBudgetMaxGrowthPerWindow = 2.0;
constexpr uint32_t kCfrMuxByteBudgetExitConfirmWindows = 4;
// Averages run over the time the queue could still take everything without one byte
// leaving it: long while there is room, short when it matters. The lower bound is
// what the encoder needs to follow, which is one keyframe interval.
constexpr double kCfrMuxByteBudgetMinHorizonSec = 2.0;
constexpr double kCfrMuxByteBudgetMaxHorizonSec = 30.0;
// A writer without a backlog shows bursts far above what it needs. More than this
// over the demand says nothing about the next stall and would only delay the brake.
constexpr double kCfrMuxByteBudgetCapacityHeadroom = 1.5;
// An encoder that cannot get as low as it is told fills the queue on. From here on
// frames go too, until half of it is free again: a full queue would freeze the video.
constexpr uint32_t kCfrMuxByteBudgetDropFramesFillPermille = 750;
constexpr uint32_t kCfrMuxByteBudgetKeepFramesFillPermille = 500;
constexpr double kCfrMuxByteBudgetMinShare = kWgcOverloadRepeatPacerDegradedFreshFraction;

// Cumulative counters; any counter moving backwards (a new recording) rebases.
struct CfrMuxFlowSample {
    uint64_t nowUs = 0;
    uint64_t enqueuedBytes = 0;
    uint64_t writtenBytes = 0;
    uint64_t writerBusyUs = 0;
    uint64_t queuedBytes = 0;
    uint64_t queueLimitBytes = 0;
    uint64_t freshOutputs = 0;
    uint64_t totalOutputs = 0;
    bool bitrateFollows = false;  // the encoder takes the byte share as its bitrate
};

struct CfrMuxByteBudgetWindow {
    double writerBytesPerSec = 0.0;
    double capacityBytesPerSec = 0.0;
    double enqueueBytesPerSec = 0.0;
    double observedFreshShare = 0.0;
    uint32_t fillPermille = 0;
    uint32_t busyPermille = 0;
    uint64_t windowUs = 0;
};

struct CfrMuxByteBudgetState {
    bool hasBaseline = false;
    CfrMuxFlowSample baseline{};
    bool active = false;
    double byteShare = 1.0;         // of what the recording would produce unbraked
    double freshFractionCap = 1.0;  // of all slots
    double minimumFreshFractionCap = 1.0;
    double minimumByteShare = 1.0;
    bool dropsFrames = false;
    // Averages; negative until the first window. The last two are what the recording
    // does unbraked.
    double capacityBytesPerSec = -1.0;
    double demandBytesPerSec = -1.0;
    double normalFreshShare = -1.0;
    uint32_t exitConfirmWindows = 0;
    uint64_t episodes = 0;
    uint64_t activeWindows = 0;
    CfrMuxByteBudgetWindow last{};

    void Reset() {
        const uint64_t keptEpisodes = episodes;
        const uint64_t keptActiveWindows = activeWindows;
        const double keptMinimum = minimumFreshFractionCap;
        const double keptMinimumShare = minimumByteShare;
        *this = {};
        episodes = keptEpisodes;
        activeWindows = keptActiveWindows;
        minimumFreshFractionCap = keptMinimum;
        minimumByteShare = keptMinimumShare;
    }
};

struct CfrMuxByteBudgetDecision {
    bool sampled = false;
    bool entered = false;
    bool exited = false;
    bool active = false;
    double freshFractionCap = 1.0;
    double byteShare = 1.0;
    const char* reason = "idle";
};

inline bool IsCfrMuxFlowRegression(const CfrMuxFlowSample& base, const CfrMuxFlowSample& now) {
    return now.nowUs < base.nowUs || now.enqueuedBytes < base.enqueuedBytes ||
           now.writtenBytes < base.writtenBytes || now.writerBusyUs < base.writerBusyUs ||
           now.freshOutputs < base.freshOutputs || now.totalOutputs < base.totalOutputs;
}

inline bool ShouldSampleCfrMuxFlow(const CfrMuxByteBudgetState& state, uint64_t nowUs) {
    return !state.hasBaseline || nowUs < state.baseline.nowUs ||
           nowUs - state.baseline.nowUs >= kCfrMuxByteBudgetWindowUs;
}

inline double CfrMuxAverageWeight(const CfrMuxFlowSample& sample, double enqueueBytesPerSec, double seconds) {
    const double room = static_cast<double>(sample.queueLimitBytes) -
                        static_cast<double>(std::min(sample.queuedBytes, sample.queueLimitBytes));
    const double horizon = enqueueBytesPerSec > 0.0 ? room / enqueueBytesPerSec : kCfrMuxByteBudgetMaxHorizonSec;
    return 1.0 - std::exp(-seconds / std::clamp(horizon, kCfrMuxByteBudgetMinHorizonSec,
                                                kCfrMuxByteBudgetMaxHorizonSec));
}

inline void AverageCfrMuxValue(double& average, double value, double weight) {
    average = average < 0.0 ? value : average + (value - average) * weight;
}

// The share of the unbraked bytes that fits the target rate.
inline double ComputeCfrMuxByteShare(double currentShare, double demandBytesPerSec, double targetBytesPerSec) {
    const double ceiling =
        std::min(1.0, std::max(currentShare, kCfrMuxByteBudgetMinShare) * kCfrMuxByteBudgetMaxGrowthPerWindow);
    const double fitting = demandBytesPerSec > 0.0 ? std::max(targetBytesPerSec, 0.0) / demandBytesPerSec : 1.0;
    return std::clamp(fitting, kCfrMuxByteBudgetMinShare, ceiling);
}

inline CfrMuxByteBudgetDecision UpdateCfrMuxByteBudget(CfrMuxByteBudgetState& state,
                                                       const CfrMuxFlowSample& sample, bool liveCfr) {
    CfrMuxByteBudgetDecision decision{};
    const auto finish = [&](const char* reason) {
        decision.active = state.active;
        decision.freshFractionCap = state.active ? state.freshFractionCap : 1.0;
        decision.byteShare = state.active ? state.byteShare : 1.0;
        decision.reason = reason;
        return decision;
    };
    if (!liveCfr || sample.queueLimitBytes == 0) {
        decision.exited = state.active;
        state.Reset();
        return finish(liveCfr ? "no_queue_limit" : "not_live_cfr");
    }
    if (!state.hasBaseline || IsCfrMuxFlowRegression(state.baseline, sample)) {
        decision.exited = state.active;
        state.Reset();
        state.hasBaseline = true;
        state.baseline = sample;
        return finish("baseline");
    }
    const CfrMuxFlowSample& base = state.baseline;
    const uint64_t windowUs = sample.nowUs - base.nowUs;
    const uint64_t busyUs = sample.writerBusyUs - base.writerBusyUs;
    const bool backlogHeld = base.queuedBytes > 0 && sample.queuedBytes > 0;
    if (windowUs < kCfrMuxByteBudgetWindowUs ||
        (busyUs == 0 && backlogHeld && windowUs < kCfrMuxByteBudgetMaxWindowUs)) {
        return finish("collecting");
    }

    const double seconds = static_cast<double>(windowUs) / 1e6;
    const uint64_t freshOutputs = sample.freshOutputs - base.freshOutputs;
    const uint64_t totalOutputs = sample.totalOutputs - base.totalOutputs;
    CfrMuxByteBudgetWindow window{};
    window.windowUs = windowUs;
    window.writerBytesPerSec = static_cast<double>(sample.writtenBytes - base.writtenBytes) / seconds;
    window.enqueueBytesPerSec = static_cast<double>(sample.enqueuedBytes - base.enqueuedBytes) / seconds;
    window.observedFreshShare =
        totalOutputs > 0 ? static_cast<double>(freshOutputs) / static_cast<double>(totalOutputs) : 0.0;
    window.fillPermille = static_cast<uint32_t>(
        std::min<uint64_t>(1000u, sample.queuedBytes * 1000u / sample.queueLimitBytes));
    window.busyPermille = static_cast<uint32_t>(std::min<uint64_t>(1000u, busyUs * 1000u / windowUs));
    // With a backlog the realized drain rate is the capacity, whatever slowed it
    // (output target or a starved writer thread), and a writer that completed no
    // write under a backlog has none. Without a backlog the writer idled, and its
    // bytes per busy second show the headroom; with no work at all nothing limits.
    const bool backlog = backlogHeld && window.fillPermille >= kCfrMuxByteBudgetExitFillPermille;
    if (backlog || (backlogHeld && busyUs == 0)) {
        window.capacityBytesPerSec = window.writerBytesPerSec;
    } else if (busyUs > 0) {
        window.capacityBytesPerSec =
            static_cast<double>(sample.writtenBytes - base.writtenBytes) / (static_cast<double>(busyUs) / 1e6);
    } else {
        window.capacityBytesPerSec = window.enqueueBytesPerSec;
    }
    state.last = window;
    state.baseline = sample;
    decision.sampled = true;

    const double weight = CfrMuxAverageWeight(sample, window.enqueueBytesPerSec, seconds);
    AverageCfrMuxValue(state.demandBytesPerSec, window.enqueueBytesPerSec / state.byteShare, weight);
    if (!state.active && totalOutputs > 0)
        AverageCfrMuxValue(state.normalFreshShare, window.observedFreshShare, weight);
    // With a backlog the bursts between two stalls are what the writer really takes.
    const double mostThatCounts =
        kCfrMuxByteBudgetCapacityHeadroom * std::max(window.enqueueBytesPerSec, state.demandBytesPerSec);
    AverageCfrMuxValue(state.capacityBytesPerSec,
                       backlogHeld ? window.capacityBytesPerSec : std::min(window.capacityBytesPerSec, mostThatCounts),
                       weight);

    const double excessFill =
        std::clamp((static_cast<double>(window.fillPermille) - kCfrMuxByteBudgetExitFillPermille) /
                       (1000.0 - kCfrMuxByteBudgetExitFillPermille),
                   0.0, 1.0);
    const double targetBytesPerSec =
        state.capacityBytesPerSec * (1.0 - kCfrMuxByteBudgetFullQueueDrainShare * excessFill);

    if (!state.active) {
        const bool deficit = state.demandBytesPerSec > targetBytesPerSec;
        if (window.fillPermille < kCfrMuxByteBudgetEngageFillPermille || !deficit) {
            return finish("writer_keeping_up");
        }
        state.active = true;
        state.byteShare = 1.0;
        state.dropsFrames = false;
        state.exitConfirmWindows = 0;
        ++state.episodes;
        decision.entered = true;
    }
    ++state.activeWindows;
    state.byteShare = ComputeCfrMuxByteShare(state.byteShare, state.demandBytesPerSec, targetBytesPerSec);
    state.minimumByteShare = std::min(state.minimumByteShare, state.byteShare);
    state.dropsFrames = !sample.bitrateFollows ||
                        window.fillPermille >= (state.dropsFrames ? kCfrMuxByteBudgetKeepFramesFillPermille
                                                                  : kCfrMuxByteBudgetDropFramesFillPermille);
    // A game slower than the recording leaves slots without a fresh frame anyway, so
    // the share counts from what is normally fresh.
    state.freshFractionCap = state.byteShare >= 1.0 || !state.dropsFrames
                                 ? 1.0
                                 : std::clamp(state.byteShare * (state.normalFreshShare > 0.0 ? state.normalFreshShare : 1.0),
                                              kWgcOverloadRepeatPacerDegradedFreshFraction, 1.0);
    state.minimumFreshFractionCap = std::min(state.minimumFreshFractionCap, state.freshFractionCap);
    if (state.byteShare >= 1.0 && window.fillPermille <= kCfrMuxByteBudgetExitFillPermille) {
        if (++state.exitConfirmWindows >= kCfrMuxByteBudgetExitConfirmWindows) {
            state.active = false;
            state.byteShare = 1.0;
            state.freshFractionCap = 1.0;
            state.exitConfirmWindows = 0;
            decision.exited = true;
            return finish("writer_recovered");
        }
    } else {
        state.exitConfirmWindows = 0;
    }
    return finish(totalOutputs == 0 ? "no_video_output" : "pacing");
}

}  // namespace ce::capture_policy
