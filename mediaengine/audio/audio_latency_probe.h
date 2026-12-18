#pragma once

// Render->loopback audio capture-latency self-measurement.
//
// WASAPI GetStreamLatency() reports 0 for HDMI/AVR/Bluetooth render endpoints (and only the
// buffer latency, not the full render->loopback path, for others), so it cannot reliably tell us
// how late loopback audio lands vs the video content clock. This module measures the real
// render-endpoint latency directly: it renders a brief NEAR-INAUDIBLE marker (a short windowed
// tone near Nyquist / ultrasonic, low amplitude) to a render endpoint and detects its
// onset in a LOOPBACK capture of that same endpoint. Loopback taps the DIGITAL render mix before
// the DAC/speaker, so even an ultrasonic marker is captured perfectly and the measured delay is
// the driver-hidden render->loopback path latency.
//
// This header holds only the PURE, hardware-independent logic (marker synthesis, onset detection,
// latency arithmetic, and the in-process cache helpers) so it is fully unit-testable. The WASAPI
// orchestration lives in audio_latency_probe.cpp.

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include "audio_time_utils.h"

namespace ce::av_sync {
struct LatencyChannelBlock;
}  // namespace ce::av_sync

namespace ce::audio {

// Implausible measurements are rejected (fail-safe to config). A real render->loopback path is
// bounded by a few hundred ms even for deep AVR/Bluetooth buffers.
inline constexpr double kMinPlausibleLatencyMs = 0.0;
inline constexpr double kMaxPlausibleLatencyMs = 2000.0;

inline constexpr double kProbePi = 3.14159265358979323846;

// Marker design resolved per render-endpoint sample rate.
struct ProbeMarkerSpec {
    double sampleRate = 48000.0;
    double markerFreqHz = 0.0;  // near Nyquist / ultrasonic, inaudible but loopback-detectable
    double amplitude = 0.0;     // low amplitude (digital, pre-DAC); inaudible
    int leadInFrames = 0;       // silence before the marker so detection has a clean noise floor
    int markerFrames = 0;       // marker burst length
    int tailFrames = 0;         // silence after the marker so the capture overruns the onset
    bool valid = false;

    int totalFrames() const {
        return leadInFrames + markerFrames + tailFrames;
    }
};

// Resolve a marker for the given endpoint rate. The marker frequency is placed high enough to be
// inaudible to humans (>= ~19 kHz) yet below Nyquist, scaling up on high-rate (96/192 kHz)
// endpoints to fully ultrasonic. Returns valid=false for rates where the marker would be plausibly
// audible; those systems fall back to passive metadata instead of playing a risky probe tone.
inline ProbeMarkerSpec ResolveProbeMarkerSpec(int sampleRate) {
    ProbeMarkerSpec spec;
    if (sampleRate < 44100) {
        return spec;  // too low to host a near-inaudible marker below Nyquist
    }
    spec.sampleRate = static_cast<double>(sampleRate);
    const double nyquist = spec.sampleRate * 0.5;
    // Prefer fully ultrasonic (>= 20 kHz). On 44.1/48 kHz endpoints Nyquist is ~22/24 kHz, so sit
    // just below Nyquist (still inaudible to almost everyone) at 0.46*rate. On higher-rate
    // endpoints clamp to a comfortable ultrasonic band so we do not ride the anti-image filter.
    double freq = std::min(nyquist * 0.92, std::max(20000.0, spec.sampleRate * 0.46));
    if (freq >= nyquist) {
        freq = nyquist * 0.92;
    }
    spec.markerFreqHz = freq;
    spec.amplitude = 0.015;  // ~ -36.5 dBFS: detectable digitally, near-inaudible acoustically
    // Durations in milliseconds, converted to frames. Lead-in lets the loopback stream settle;
    // the marker is long enough for several Goertzel windows; the tail guarantees we capture past
    // the onset even with a deep endpoint buffer.
    spec.leadInFrames = static_cast<int>(spec.sampleRate * 0.060);  // 60 ms
    spec.markerFrames = static_cast<int>(spec.sampleRate * 0.040);  // 40 ms
    spec.tailFrames = static_cast<int>(spec.sampleRate * 0.020);    // 20 ms
    spec.valid = spec.markerFrames > 0;
    return spec;
}

// Generate the mono probe waveform: leadInFrames of silence, markerFrames of a Hann-windowed
// sine at markerFreqHz, then tailFrames of silence. The Hann window keeps the burst band-limited
// (no broadband click) so it stays inaudible and energy stays concentrated at markerFreqHz.
inline void GenerateProbeMarkerMono(const ProbeMarkerSpec& spec, std::vector<float>& out) {
    out.clear();
    if (!spec.valid) {
        return;
    }
    out.assign(static_cast<size_t>(spec.totalFrames()), 0.0f);
    const double w = 2.0 * kProbePi * spec.markerFreqHz / spec.sampleRate;
    for (int i = 0; i < spec.markerFrames; ++i) {
        const double hann = 0.5 - 0.5 * std::cos(2.0 * kProbePi * i / std::max(1, spec.markerFrames - 1));
        const double s = spec.amplitude * hann * std::sin(w * i);
        out[static_cast<size_t>(spec.leadInFrames) + static_cast<size_t>(i)] = static_cast<float>(s);
    }
}

// Goertzel power (normalized by window length) of `n` samples at freqHz. Used as a narrowband
// energy detector for the marker tone; robust against unrelated audio that is not at markerFreqHz.
inline double GoertzelPower(const float* x, int n, double sampleRate, double freqHz) {
    if (!x || n <= 0 || sampleRate <= 0.0) {
        return 0.0;
    }
    const double w = 2.0 * kProbePi * freqHz / sampleRate;
    const double coeff = 2.0 * std::cos(w);
    double s1 = 0.0, s2 = 0.0;
    for (int i = 0; i < n; ++i) {
        const double s0 = static_cast<double>(x[i]) + coeff * s1 - s2;
        s2 = s1;
        s1 = s0;
    }
    const double power = s1 * s1 + s2 * s2 - coeff * s1 * s2;
    return power / static_cast<double>(n);
}

// Detect the marker by its narrowband energy and return the frame at the CENTER of the
// highest-power window. Because the marker is Hann-windowed, its energy peak sits at the burst
// MIDPOINT, which is a deterministic, envelope-unbiased reference (a leading-edge/threshold
// detector would land somewhere on the slow Hann ramp and inject a systematic latency bias). The
// caller compares this center against the render-side marker center, so the envelope cancels.
// Returns -1 when no confident narrowband burst is present (fail-safe). A narrowband Goertzel
// detector is used so unrelated audio that is not at markerFreqHz does not move the peak.
//
// windowFrames/hopFrames default to ~5 ms / ~2.5 ms when passed <= 0. A several-ms window gives the
// narrowband Goertzel enough frequency resolution to reject loud out-of-band audio (e.g. music
// playing during the probe) while staying far shorter than the marker burst.
inline int DetectMarkerCenterFrame(const float* captured, size_t frames, int sampleRate, double markerFreqHz,
                                   int windowFrames = 0, int hopFrames = 0, double peakOverFloorMin = 8.0) {
    if (!captured || sampleRate <= 0 || markerFreqHz <= 0.0) {
        return -1;
    }
    if (windowFrames <= 0) {
        windowFrames = std::max(64, sampleRate / 200);
    }
    if (hopFrames <= 0) {
        hopFrames = std::max(1, windowFrames / 2);
    }
    if (frames < static_cast<size_t>(windowFrames)) {
        return -1;
    }

    const size_t lastStart = frames - static_cast<size_t>(windowFrames);
    std::vector<double> powers;
    std::vector<size_t> starts;
    powers.reserve(lastStart / static_cast<size_t>(hopFrames) + 1);
    starts.reserve(powers.capacity());
    double peak = 0.0;
    size_t peakIdx = 0;
    for (size_t start = 0; start <= lastStart; start += static_cast<size_t>(hopFrames)) {
        const double p = GoertzelPower(captured + start, windowFrames, static_cast<double>(sampleRate), markerFreqHz);
        if (p > peak) {
            peak = p;
            peakIdx = powers.size();
        }
        powers.push_back(p);
        starts.push_back(start);
    }
    if (peak <= 0.0 || powers.empty()) {
        return -1;
    }

    // Confidence: the peak must clearly exceed the median marker-band power. The median is a robust
    // floor (the burst occupies only a fraction of windows), and a sustained tone sits far above it
    // while white noise / silence does not.
    std::vector<double> sorted = powers;
    std::sort(sorted.begin(), sorted.end());
    const double medianFloor = sorted[sorted.size() / 2];
    const double effectiveFloor = std::max(medianFloor, peak * 1e-12);
    if (peak < effectiveFloor * peakOverFloorMin) {
        return -1;  // no confident narrowband burst above the floor
    }

    // Sustained-burst check: a real marker is a continuous tone spanning many consecutive windows,
    // so the peak sits inside a run of windows >= half the peak power. An isolated white-noise spike
    // does not. This is the key discriminator that keeps silence/noise from false-positiving.
    const double runThreshold = peak * 0.5;
    int runLen = 1;
    for (size_t i = peakIdx; i > 0 && powers[i - 1] >= runThreshold; --i) {
        ++runLen;
    }
    for (size_t i = peakIdx + 1; i < powers.size() && powers[i] >= runThreshold; ++i) {
        ++runLen;
    }
    // The marker burst is several ms long; require at least a few hops of sustained energy.
    if (runLen < 4) {
        return -1;
    }

    return static_cast<int>(starts[peakIdx]) + windowFrames / 2;
}

// Loopback that must be captured past the marker burst's end before a shot may stop early.
inline constexpr double kProbeEarlyStopGuardSeconds = 0.040;
// The newest detector window must sit this far below the marker-center window (same factor as the
// detector's own peak-over-floor confidence), proving the burst has fully decayed.
inline constexpr double kProbeEarlyStopDecayRatio = 8.0;

// Early-stop decision for one probe shot. A shot used to keep capturing a fixed ~0.5 s past the
// marker although a typical render->loopback path lands the marker ~100 ms into the capture, so the
// 5-shot probe cost ~3.2 s on the recording-start path. Returns the marker center once the burst has
// been captured COMPLETELY: the detector finds a confident burst, at least half a marker plus
// kProbeEarlyStopGuardSeconds of loopback follows that center, and the newest window has decayed
// kProbeEarlyStopDecayRatio below the center window. Otherwise -1 and the caller keeps capturing up
// to its unchanged full window. With the whole Hann burst and a quiet guard in the buffer, later
// frames hold no stronger marker window, so the center equals what DetectMarkerCenterFrame reports
// on a full-length capture: this decides only WHEN a shot stops, never what it measures.
inline int DetectCompletedMarkerCenterFrame(const float* captured, size_t frames, const ProbeMarkerSpec& spec) {
    if (!captured || !spec.valid || spec.markerFrames <= 0 || spec.sampleRate <= 0.0) {
        return -1;
    }
    const int sampleRate = static_cast<int>(spec.sampleRate);
    const size_t guardFrames = static_cast<size_t>(spec.sampleRate * kProbeEarlyStopGuardSeconds);
    const size_t halfMarkerFrames = static_cast<size_t>(spec.markerFrames / 2);
    const size_t minFrames =
        static_cast<size_t>(std::max(0, spec.leadInFrames)) + static_cast<size_t>(spec.markerFrames) + guardFrames;
    if (frames < minFrames) {
        return -1;
    }
    const int center = DetectMarkerCenterFrame(captured, frames, sampleRate, spec.markerFreqHz);
    if (center < 0) {
        return -1;
    }
    if (frames < static_cast<size_t>(center) + halfMarkerFrames + guardFrames) {
        return -1;  // the burst (or its quiet guard) is not fully captured yet
    }
    // Same default window as DetectMarkerCenterFrame, whose center is windowStart + window/2.
    const int windowFrames = std::max(64, sampleRate / 200);
    if (center < windowFrames / 2 || frames < static_cast<size_t>(windowFrames)) {
        return -1;
    }
    const double centerPower =
        GoertzelPower(captured + (center - windowFrames / 2), windowFrames, spec.sampleRate, spec.markerFreqHz);
    const double tailPower = GoertzelPower(captured + (frames - static_cast<size_t>(windowFrames)), windowFrames,
                                           spec.sampleRate, spec.markerFreqHz);
    if (!(centerPower > 0.0) || tailPower * kProbeEarlyStopDecayRatio > centerPower) {
        return -1;
    }
    return center;
}

// latency = loopback-captured marker-center QPC - render presentation QPC of the marker center.
// Both inputs are in 100-ns QPC units. Returns a signed value; the caller validates plausibility.
inline double ComputeRenderLatencyMs(uint64_t loopbackMarkerQpc100ns, uint64_t renderMarkerQpc100ns) {
    const double diff100ns =
        static_cast<double>(static_cast<int64_t>(loopbackMarkerQpc100ns) - static_cast<int64_t>(renderMarkerQpc100ns));
    return diff100ns / static_cast<double>(kHundredNanosecondsPerMillisecond);
}

inline bool IsPlausibleLatencyMs(double latencyMs) {
    return latencyMs >= kMinPlausibleLatencyMs && latencyMs <= kMaxPlausibleLatencyMs;
}

// Robust aggregation of repeated independent measurements. Going fully automatic (no hand-set
// value) means a single noisy shot must not over/under-correct, so the probe takes several shots
// and this picks the consensus: the median, then the median of the subset that agrees within
// maxSpreadMs. Returns ok=false unless at least minCount shots agree, so a flaky/contended endpoint
// falls back to "no correction" rather than a bad guess.
struct MedianLatencyResult {
    bool ok = false;
    double latencyMs = 0.0;
    int agreeingCount = 0;
};

inline MedianLatencyResult MedianWithConsistency(std::vector<double> values, int minCount, double maxSpreadMs) {
    MedianLatencyResult r;
    if (static_cast<int>(values.size()) < minCount) {
        return r;
    }
    std::sort(values.begin(), values.end());
    const double median = values[values.size() / 2];
    std::vector<double> agree;
    for (double v : values) {
        if (std::fabs(v - median) <= maxSpreadMs) {
            agree.push_back(v);
        }
    }
    if (static_cast<int>(agree.size()) < minCount) {
        return r;  // no consensus -> caller falls back to no correction
    }
    std::sort(agree.begin(), agree.end());
    r.latencyMs = agree[agree.size() / 2];
    r.agreeingCount = static_cast<int>(agree.size());
    r.ok = true;
    return r;
}

// ---- Per-process render-endpoint latency cache -----------------------------------------------

struct LatencyCacheEntry {
    std::string key;
    double latencyMs = 0.0;
};

// Cache keys are process-local, but sanitize delimiters defensively so diagnostic output stays
// single-line. The key folds in endpoint format/period metadata so a reconfigured endpoint
// re-measures.
inline std::string SanitizeCacheToken(const std::string& s) {
    std::string out = s;
    for (char& c : out) {
        if (c == '=' || c == '\r' || c == '\n') {
            c = '_';
        }
    }
    return out;
}

inline std::string MakeRenderEndpointCacheKey(const std::string& deviceId, int sampleRate, int channels,
                                              int bitsPerSample, int blockAlign, uint32_t channelMask,
                                              uint64_t defaultPeriod100ns, uint64_t minPeriod100ns) {
    return SanitizeCacheToken(deviceId) + "|sr" + std::to_string(sampleRate) + "|ch" + std::to_string(channels) +
           "|bits" + std::to_string(bitsPerSample) + "|align" + std::to_string(blockAlign) + "|mask" +
           std::to_string(channelMask) + "|period" + std::to_string(defaultPeriod100ns) + "|min" +
           std::to_string(minPeriod100ns);
}

inline bool LookupLatencyCache(const std::vector<LatencyCacheEntry>& entries, const std::string& key, double* outMs) {
    for (const auto& e : entries) {
        if (e.key == key) {
            if (outMs) {
                *outMs = e.latencyMs;
            }
            return true;
        }
    }
    return false;
}

inline void UpsertLatencyCache(std::vector<LatencyCacheEntry>& entries, const std::string& key, double latencyMs) {
    for (auto& e : entries) {
        if (e.key == key) {
            e.latencyMs = latencyMs;
            return;
        }
    }
    entries.push_back(LatencyCacheEntry{key, latencyMs});
}

// ---- WASAPI orchestration (audio_latency_probe.cpp; NOT linked into unit tests) ---------------

// Result of a render-endpoint latency probe.
struct RenderLatencyProbeResult {
    bool ok = false;         // a usable latency is available (cache hit or fresh measurement)
    bool measured = false;   // true if a fresh WASAPI measurement was performed this call
    bool fromCache = false;  // true if served from the process-memory cache
    double latencyMs = 0.0;  // render->loopback latency of the measured output
    std::string deviceKey;   // cache key (deviceId|rate|channels)
    int sampleRate = 0;
    int channels = 0;
};

// Measure (or take from the cache) how late an output's loopback delivers, by rendering a brief near-inaudible marker on
// it and finding it in a loopback capture of the same output. `selector` is the device text of an audio source
// (common/config/audio_device_selector.h). `sessionChannel` is the pipeline's attached controller-owned channel (nullptr =
// none). Fail-safe: never throws, ok=false on any error. Plays the marker once per uncached endpoint. Logs through DLL_Log.
// Once `cancel` is set no further marker is played, and without enough of them there is no answer.
RenderLatencyProbeResult MeasureRenderEndpointLatency(const std::string& selector,
                                                      ce::av_sync::LatencyChannelBlock* sessionChannel,
                                                      const std::atomic<bool>* cancel = nullptr);

// The same for several outputs at once, in their order; negative where one could not be measured.
std::vector<double> MeasureRenderEndpointLatencies(const std::vector<std::string>& selectors,
                                                   ce::av_sync::LatencyChannelBlock* sessionChannel);

// Hands `measure` every endpoint of `ids` once and gives each place its answer; negative where the id is empty. Two
// markers on one endpoint at the same moment would each be taken for the other.
template <typename Measure>
std::vector<double> MeasureEachEndpointOnce(const std::vector<std::string>& ids, Measure&& measure) {
    std::vector<std::string> endpoints;
    for (const std::string& id : ids) {
        if (!id.empty() && std::find(endpoints.begin(), endpoints.end(), id) == endpoints.end())
            endpoints.push_back(id);
    }
    const std::vector<double> answers = measure(endpoints);
    std::vector<double> latencies;
    latencies.reserve(ids.size());
    for (const std::string& id : ids) {
        const size_t at = static_cast<size_t>(std::find(endpoints.begin(), endpoints.end(), id) - endpoints.begin());
        latencies.push_back(at < answers.size() ? answers[at] : -1.0);
    }
    return latencies;
}

// Validates a controller-owned session latency channel from common/ipc/av_sync_latency_channel.h and
// returns it for the pipeline to attach (nullptr detaches). Without a channel the cache is process-local,
// and because the media process is disposable that means every recording pays the full measurement on the
// recording-start path. An incompatible block is refused, never trusted. A void* keeps the mediaengine ABI
// free of the block type.
ce::av_sync::LatencyChannelBlock* AcceptRenderLatencyChannel(void* channelBlock);

}  // namespace ce::audio
