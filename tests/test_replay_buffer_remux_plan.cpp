// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// Plan-only tests for a replay clip's audio cut. No encoder, no container: they pin the arithmetic the writer relies on
// to make every track decode to exactly the clip's sample count (test_replay_buffer_mux.cpp covers the same contract
// end to end, with real codecs and files).
//
// The three shapes that matter are the ones the project's encoders produce:
//   * a fixed-frame codec whose decoder delay is baked into the packet grid as a negative first pts (AAC, Opus),
//   * the same track without packet durations (libopus leaves them to the container),
//   * a track whose buffered audio ends before the clip does, which has to be reported as inexact instead of guessed.

#include <gtest/gtest.h>

#include "mediaengine/mux/replay_buffer_internal.h"

#include <cstdint>
#include <memory>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
}

namespace {

using ce::mux::replay_detail::AudioPacketTiming;
using ce::mux::replay_detail::AudioTrackPlan;
using ce::mux::replay_detail::PlanAudioTrack;
using ce::mux::replay_detail::StreamDescriptor;

constexpr int kSampleRate = 48000;
constexpr int kClipStartUs = 0;
constexpr int64_t kClipEndUs = 3000000;  // 3.0 s == 144000 samples at 48 kHz
constexpr int64_t kTargetSamples = 144000;

struct ParametersDeleter {
    void operator()(AVCodecParameters* parameters) const { avcodec_parameters_free(&parameters); }
};
using ParametersPtr = std::unique_ptr<AVCodecParameters, ParametersDeleter>;

struct Track {
    ParametersPtr parameters{avcodec_parameters_alloc()};
    StreamDescriptor descriptor;

    Track(AVCodecID codecId, int initialPadding) {
        parameters->codec_id = codecId;
        parameters->codec_type = AVMEDIA_TYPE_AUDIO;
        parameters->sample_rate = kSampleRate;
        parameters->initial_padding = initialPadding;
        descriptor.index = 0;
        descriptor.audio = true;
        descriptor.codecpar = parameters.get();
        descriptor.sampleRate = kSampleRate;
        descriptor.timeBase = AVRational{1, kSampleRate};
    }
};

// A contiguous fixed-frame track from `firstPts` to the end of the buffered audio. The last packet carries the padding
// the encoder appended: its duration is trimmed by `endSkip` and it declares that discard, exactly as
// AV_PKT_DATA_SKIP_SAMPLES reports it.
std::vector<AudioPacketTiming> FixedFrameTrack(int64_t firstPts, int frameSize, int packetCount, int endSkip,
                                               bool withDurations) {
    std::vector<AudioPacketTiming> timings;
    timings.reserve(static_cast<size_t>(packetCount));
    for (int index = 0; index < packetCount; ++index) {
        AudioPacketTiming timing;
        timing.globalIndex = timings.size();
        timing.samples = firstPts + static_cast<int64_t>(index) * frameSize;
        timing.dts = timing.samples;
        timing.durationSamples = withDurations ? frameSize : 0;
        timing.size = 256;
        timings.push_back(timing);
    }
    if (endSkip > 0) {
        AudioPacketTiming& last = timings.back();
        last.durationSamples = withDurations ? frameSize - endSkip : 0;
        last.endSkipSamples = endSkip;
    }
    return timings;
}

// What the plan promises the container: the kept packets cover the clip, and the two skips add up to exactly the
// samples the codec padding and the trim put around it. Every packet of a fixed-frame track decodes to one frame.
void ExpectDecodesToTheClip(const AudioTrackPlan& plan, int frameSize) {
    const int64_t decoded = static_cast<int64_t>(plan.lastPacket - plan.firstPacket + 1) * frameSize;
    EXPECT_EQ(decoded - plan.frontSkipSamples - plan.tailSkipSamples, kTargetSamples);
}

TEST(ReplayBufferRemuxPlanTest, PrimedGridKeepsTheCodecDelayOutOfTheClip) {
    // libopus: 312 samples of lookahead, 960-sample frames, and a terminal frame trimmed by 648 samples.
    Track track(AV_CODEC_ID_OPUS, 312);
    const std::vector<AudioPacketTiming> timings = FixedFrameTrack(-312, 960, 151, 648, true);
    AudioTrackPlan plan;
    ASSERT_TRUE(PlanAudioTrack(track.descriptor, timings, kClipStartUs, kClipEndUs, &plan));
    ASSERT_TRUE(plan.structExact) << "a primed grid can be cut exactly";
    ASSERT_FALSE(plan.pcm);
    // The delay is the negative pts of the first packet, so it is the front skip and not a second one on top of it.
    EXPECT_EQ(plan.frontSkipSamples, 312);
    EXPECT_EQ(plan.tailSkipSamples, 648);
    EXPECT_EQ(plan.firstPacket, 0u);
    EXPECT_EQ(plan.lastPacket, 150u);
    EXPECT_NO_FATAL_FAILURE(ExpectDecodesToTheClip(plan, 960));
}

TEST(ReplayBufferRemuxPlanTest, MissingPacketDurationsComeFromTheContiguousGrid) {
    // The same track as the container stores it when the encoder leaves the durations unset.
    Track track(AV_CODEC_ID_OPUS, 312);
    const std::vector<AudioPacketTiming> timings = FixedFrameTrack(-312, 960, 151, 648, false);
    AudioTrackPlan plan;
    ASSERT_TRUE(PlanAudioTrack(track.descriptor, timings, kClipStartUs, kClipEndUs, &plan));
    ASSERT_TRUE(plan.structExact) << "the grid is contiguous, so every packet spans up to the next one";
    EXPECT_EQ(plan.frontSkipSamples, 312);
    EXPECT_EQ(plan.tailSkipSamples, 648);
    EXPECT_EQ(plan.lastPacket, 150u);
    EXPECT_NO_FATAL_FAILURE(ExpectDecodesToTheClip(plan, 960));
}

TEST(ReplayBufferRemuxPlanTest, AACDelayIsSkippedOnlyOnce) {
    // The native AAC encoder writes a 1024-sample delay, 1024-sample frames and 384 samples of terminal padding.
    Track track(AV_CODEC_ID_AAC, 1024);
    const std::vector<AudioPacketTiming> timings = FixedFrameTrack(-1024, 1024, 142, 384, true);
    AudioTrackPlan plan;
    ASSERT_TRUE(PlanAudioTrack(track.descriptor, timings, kClipStartUs, kClipEndUs, &plan));
    ASSERT_TRUE(plan.structExact);
    EXPECT_EQ(plan.frontSkipSamples, 1024) << "the delay is the negative first pts, not priming on top of it";
    EXPECT_EQ(plan.tailSkipSamples, 384);
    EXPECT_NO_FATAL_FAILURE(ExpectDecodesToTheClip(plan, 1024));
}

TEST(ReplayBufferRemuxPlanTest, PrimingIsAddedWhenTheGridDoesNotCarryIt) {
    // A source that declares priming but starts its grid at zero still has those samples in front of its first packet:
    // the plan adds them to the cut, so the same track is cut just as exactly as the primed grid above.
    Track track(AV_CODEC_ID_AAC, 1024);
    const std::vector<AudioPacketTiming> timings = FixedFrameTrack(0, 1024, 142, 384, true);
    AudioTrackPlan plan;
    ASSERT_TRUE(PlanAudioTrack(track.descriptor, timings, kClipStartUs, kClipEndUs, &plan));
    ASSERT_TRUE(plan.structExact);
    EXPECT_EQ(plan.frontSkipSamples, 1024);
    EXPECT_EQ(plan.tailSkipSamples, 384);
    EXPECT_NO_FATAL_FAILURE(ExpectDecodesToTheClip(plan, 1024));
}

TEST(ReplayBufferRemuxPlanTest, ATrackThatEndsBeforeTheClipEndIsReportedAsInexact) {
    // The buffered audio stops one codec frame short of the clip (the ring dropped the packet that carries the
    // priming): the plan keeps what it has and flags the save instead of publishing a short track as exact.
    Track track(AV_CODEC_ID_AAC, 1024);
    const std::vector<AudioPacketTiming> timings = FixedFrameTrack(0, 1024, 141, 384, true);
    AudioTrackPlan plan;
    ASSERT_TRUE(PlanAudioTrack(track.descriptor, timings, kClipStartUs, kClipEndUs, &plan));
    EXPECT_FALSE(plan.structExact);
    EXPECT_EQ(plan.frontSkipSamples, 1024);
    EXPECT_EQ(plan.tailSkipSamples, 0);
    EXPECT_EQ(plan.lastPacket, timings.size() - 1);
}

}  // namespace
