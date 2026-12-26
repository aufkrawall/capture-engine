// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// What a simulated recording (audio_device_simulation.h) holds, compared with what its devices played.

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <memory>
#include <vector>

#include "audio_device_simulation.h"

namespace ce::audio_sim {

inline std::unique_ptr<Machine> Devices(const std::vector<Device>& devices) {
    auto machine = std::make_unique<Machine>();
    for (const Device& device : devices)
        machine->Add(device);
    return machine;
}

struct Span {
    double fromSeconds = 0.0;  // on the recorded timeline
    double toSeconds = 0.0;
};

struct Reading {
    int compared = 0;
    double worstMs = 0.0;       // furthest a recorded sample is from its place
    double worstAtSeconds = 0.0;
    double meanMs = 0.0;        // positive: the sound is in the file too late
};

// Compares one channel of a track with the time code of what was captured there. `delayMs`: how much later than its
// capture the sound belongs in the file. The code's wrap once a second is skipped, with the resampler ringing it causes.
inline Reading Read(MediaEngineAudioTestAccess& session, int track, int channel, Span span, double delayMs = 0.0) {
    const std::vector<float>& samples = session.Track(track);
    const int channels = session.Channels(track);
    Reading reading;
    double sum = 0.0;
    const double origin = static_cast<double>(session.start - kBoot) / kSecond;
    for (int64_t index = std::llround(span.fromSeconds * kRate); index < std::llround(span.toSeconds * kRate); ++index) {
        const double captured = origin + static_cast<double>(index) / kRate - delayMs / 1000.0;
        const double phase = captured - std::floor(captured);
        if (phase < 0.02 || phase > 0.98)
            continue;
        const size_t at = static_cast<size_t>(index) * channels + channel;
        if (at >= samples.size()) {
            ADD_FAILURE() << "track " << track << " ends before " << span.toSeconds << " s";
            return reading;
        }
        double errorMs = (TimeCode(captured) - samples[at]) / kCodeSpan * 1000.0;
        errorMs -= std::round(errorMs / 1000.0) * 1000.0;  // the code repeats every second
        sum += errorMs;
        ++reading.compared;
        if (std::abs(errorMs) > std::abs(reading.worstMs)) {
            reading.worstMs = errorMs;
            reading.worstAtSeconds = static_cast<double>(index) / kRate;
        }
    }
    reading.meanMs = reading.compared ? sum / reading.compared : 0.0;
    return reading;
}

#define EXPECT_IN_PLACE(reading, toleranceMs)                                                                  \
    do {                                                                                                       \
        const ce::audio_sim::Reading result = (reading);                                                                      \
        EXPECT_GT(result.compared, 1000);                                                                      \
        EXPECT_LE(std::abs(result.worstMs), toleranceMs)                                                       \
            << "worst sample at " << result.worstAtSeconds << " s, mean " << result.meanMs << " ms";           \
    } while (false)

inline double Loudest(MediaEngineAudioTestAccess& session, int track, int channel, Span span) {
    const std::vector<float>& samples = session.Track(track);
    const int channels = session.Channels(track);
    double loudest = 0.0;
    for (int64_t index = std::llround(span.fromSeconds * kRate); index < std::llround(span.toSeconds * kRate); ++index) {
        const size_t at = static_cast<size_t>(index) * channels + channel;
        if (at < samples.size())
            loudest = std::max(loudest, std::abs(static_cast<double>(samples[at])));
    }
    return loudest;
}

inline int64_t At(double seconds) {
    return kBoot + std::llround(seconds * kSecond);
}

}  // namespace ce::audio_sim
