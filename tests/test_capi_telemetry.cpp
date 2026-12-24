// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The API 2.3 recording readings of ce_runtime_get_status, called exactly as a client calls them. The readings are
// injected through the telemetry seam (capi_telemetry_harness.h), so this file pins the extent rule and the
// "0 means not measured" contract without a recording, a disk or a clock.
#include "capi_telemetry_harness.h"

#include "include/cengine/cengine.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace {

namespace harness = capi_telemetry_test;
using harness::CapiTelemetryTest;
using ce::engine::TelemetrySample;

constexpr uint32_t kApi22Extent =
    static_cast<uint32_t>(offsetof(ce_status_info_t, recording_elapsed_us));  // a 2.2 client's struct ends here
constexpr unsigned char kCanary = 0xAB;

// The bytes of `info` from `from` to the end, as the caller left them.
bool Untouched(const ce_status_info_t& info, uint32_t from) {
    const auto* bytes = reinterpret_cast<const unsigned char*>(&info);
    for (uint32_t i = from; i < sizeof(ce_status_info_t); ++i)
        if (bytes[i] != kCanary)
            return false;
    return true;
}

TelemetrySample SampleWithReadings() {
    TelemetrySample sample;
    sample.recordings.elapsedUs = 93'400'000;  // 93.4 s
    sample.recordings.bytes = 512ULL * 1024ULL * 1024ULL;
    sample.recordings.bitrateKbps = 24'500;
    sample.recordings.framesDropped = 7;
    sample.recordings.framesRepeated = 11;
    sample.recordings.replayFillPermille = 250;
    sample.recordings.outputFreeBytes = 3ULL * 1024ULL * 1024ULL * 1024ULL;
    sample.recordings.audioWarnings = CE_AUDIO_WARNING_OUTPUT_MISSING | CE_AUDIO_WARNING_MICROPHONE_SILENT;
    sample.gpuSchedulingStuck = true;
    return sample;
}

}  // namespace

TEST_F(CapiTelemetryTest, TheStatusReportsTheSampledReadings) {
    ce_runtime_t* rt = CreateReady();
    ASSERT_NE(rt, nullptr);
    SetSample(SampleWithReadings());

    const ce_status_info_t info = ReadStatus(rt);
    EXPECT_EQ(info.runtime_state, CE_RUNTIME_READY);
    EXPECT_EQ(info.recording_state, CE_RECORDING_IDLE);
    EXPECT_EQ(info.recording_elapsed_us, 93'400'000);
    EXPECT_EQ(info.recording_bytes, 512ULL * 1024ULL * 1024ULL);
    EXPECT_EQ(info.recording_bitrate_kbps, 24'500u);
    EXPECT_EQ(info.video_frames_dropped, 7u);
    EXPECT_EQ(info.video_frames_repeated, 11u);
    EXPECT_EQ(info.replay_fill_permille, 250u);
    EXPECT_EQ(info.output_free_bytes, 3ULL * 1024ULL * 1024ULL * 1024ULL);
    EXPECT_EQ(info.streaming_available, 0u) << "streaming is not set up in these settings";
    EXPECT_EQ(info.recording_audio_warnings, CE_AUDIO_WARNING_OUTPUT_MISSING | CE_AUDIO_WARNING_MICROPHONE_SILENT);
    EXPECT_EQ(info.gpu_scheduling_stuck, 1u);

    // On its own it is news too: nothing else changes once the recording is over.
    TelemetrySample healthy = SampleWithReadings();
    healthy.gpuSchedulingStuck = false;
    SetSample(healthy);
    EXPECT_EQ(ReadStatus(rt).gpu_scheduling_stuck, 0u);
}

TEST_F(CapiTelemetryTest, AnApi24ExtentDoesNotReceiveTheGpuSchedulingField) {
    ce_runtime_t* rt = CreateReady();
    ASSERT_NE(rt, nullptr);
    SetSample(SampleWithReadings());
    constexpr uint32_t kApi24Extent = static_cast<uint32_t>(offsetof(ce_status_info_t, gpu_scheduling_stuck));
    static_assert(kApi24Extent == 88, "an API 2.4 client's struct ends here");
    ce_status_info_t info;
    std::memset(&info, kCanary, sizeof(info));
    info.struct_size = kApi24Extent;
    ASSERT_EQ(ce_runtime_get_status(rt, &info), CE_OK);
    EXPECT_NE(info.recording_audio_warnings, 0u);
    EXPECT_TRUE(Untouched(info, kApi24Extent));
}

TEST_F(CapiTelemetryTest, AnApi22ExtentSeesOnlyTheApi22Fields) {
    ce_runtime_t* rt = CreateReady();
    ASSERT_NE(rt, nullptr);
    SetSample(SampleWithReadings());

    // A client built against API 2.2 fills its own 40-byte struct and passes that extent.
    ce_status_info_t info;
    std::memset(&info, kCanary, sizeof(info));
    info.struct_size = kApi22Extent;
    ASSERT_EQ(ce_runtime_get_status(rt, &info), CE_OK);

    EXPECT_EQ(info.runtime_state, CE_RUNTIME_READY);
    EXPECT_EQ(info.recording_state, CE_RECORDING_IDLE);
    EXPECT_EQ(info.settings_revision, ReadStatus(rt).settings_revision);
    // Neither the caller's struct_size nor any byte past it is written.
    EXPECT_EQ(info.struct_size, kApi22Extent);
    EXPECT_TRUE(Untouched(info, kApi22Extent)) << "the API 2.3 readings reached a 2.2 client";
}

TEST_F(CapiTelemetryTest, TheExtentCoversEachReadingOnItsOwn) {
    ce_runtime_t* rt = CreateReady();
    ASSERT_NE(rt, nullptr);
    SetSample(SampleWithReadings());

    // 60 bytes cover recording_elapsed_us, recording_bytes and recording_bitrate_kbps, and stop inside the frame
    // counters: exactly those three are written.
    ce_status_info_t info;
    std::memset(&info, kCanary, sizeof(info));
    info.struct_size = static_cast<uint32_t>(offsetof(ce_status_info_t, video_frames_dropped));
    ASSERT_EQ(ce_runtime_get_status(rt, &info), CE_OK);
    EXPECT_EQ(info.recording_elapsed_us, 93'400'000);
    EXPECT_EQ(info.recording_bytes, 512ULL * 1024ULL * 1024ULL);
    EXPECT_EQ(info.recording_bitrate_kbps, 24'500u);
    EXPECT_TRUE(Untouched(info, static_cast<uint32_t>(offsetof(ce_status_info_t, video_frames_dropped))));

    // 72 bytes add the two frame counters and the replay fill and stop before the free space.
    std::memset(&info, kCanary, sizeof(info));
    info.struct_size = static_cast<uint32_t>(offsetof(ce_status_info_t, output_free_bytes));
    ASSERT_EQ(ce_runtime_get_status(rt, &info), CE_OK);
    EXPECT_EQ(info.video_frames_dropped, 7u);
    EXPECT_EQ(info.video_frames_repeated, 11u);
    EXPECT_EQ(info.replay_fill_permille, 250u);
    EXPECT_TRUE(Untouched(info, static_cast<uint32_t>(offsetof(ce_status_info_t, output_free_bytes))));
}

TEST_F(CapiTelemetryTest, TheFrameCounterExtentsCoverEachCounterOnItsOwn) {
    ce_runtime_t* rt = CreateReady();
    ASSERT_NE(rt, nullptr);
    SetSample(SampleWithReadings());

    // 64 bytes cover video_frames_dropped and stop inside video_frames_repeated.
    constexpr uint32_t kDroppedExtent = static_cast<uint32_t>(offsetof(ce_status_info_t, video_frames_repeated));
    static_assert(kDroppedExtent == 64, "the extent after video_frames_dropped is 64 bytes");
    ce_status_info_t info;
    std::memset(&info, kCanary, sizeof(info));
    info.struct_size = kDroppedExtent;
    ASSERT_EQ(ce_runtime_get_status(rt, &info), CE_OK);
    EXPECT_EQ(info.video_frames_dropped, 7u);
    EXPECT_TRUE(Untouched(info, kDroppedExtent)) << "video_frames_repeated reached a 64-byte caller";

    // 68 bytes add video_frames_repeated and stop before replay_fill_permille.
    constexpr uint32_t kRepeatedExtent = static_cast<uint32_t>(offsetof(ce_status_info_t, replay_fill_permille));
    static_assert(kRepeatedExtent == 68, "the extent after video_frames_repeated is 68 bytes");
    std::memset(&info, kCanary, sizeof(info));
    info.struct_size = kRepeatedExtent;
    ASSERT_EQ(ce_runtime_get_status(rt, &info), CE_OK);
    EXPECT_EQ(info.video_frames_dropped, 7u);
    EXPECT_EQ(info.video_frames_repeated, 11u);
    EXPECT_TRUE(Untouched(info, kRepeatedExtent)) << "replay_fill_permille reached a 68-byte caller";
}

TEST_F(CapiTelemetryTest, AnExtentBelowTheRuntimeStateIsRefused) {
    ce_runtime_t* rt = CreateReady();
    ASSERT_NE(rt, nullptr);
    ce_status_info_t info;
    std::memset(&info, kCanary, sizeof(info));
    info.struct_size = static_cast<uint32_t>(offsetof(ce_status_info_t, runtime_state));
    EXPECT_EQ(ce_runtime_get_status(rt, &info), CE_E_INVALID_ARGUMENT);
    EXPECT_TRUE(Untouched(info, sizeof(uint32_t)));
}

TEST_F(CapiTelemetryTest, AReadingNoSourceReportsStaysAtItsNotMeasuredZero) {
    ce_runtime_t* rt = CreateReady();
    ASSERT_NE(rt, nullptr);
    // The runtime starts with the source's default sample: nothing is live and nothing is hooked.
    const ce_status_info_t info = ReadStatus(rt);
    EXPECT_EQ(info.recording_elapsed_us, 0);
    EXPECT_EQ(info.recording_bytes, 0u);
    EXPECT_EQ(info.recording_bitrate_kbps, 0u);
    EXPECT_EQ(info.video_frames_dropped, 0u);
    EXPECT_EQ(info.video_frames_repeated, 0u);
    EXPECT_EQ(info.replay_fill_permille, 0u);
    EXPECT_EQ(info.output_free_bytes, 0u);
}

TEST_F(CapiTelemetryTest, AChangedReadingIsPublishedAgain) {
    ce_runtime_t* rt = CreateReady();
    ASSERT_NE(rt, nullptr);
    SetSample(SampleWithReadings());
    ASSERT_EQ(ReadStatus(rt).video_frames_repeated, 11u);

    TelemetrySample stopped;  // the recording ended: every reading the session carried falls back to 0
    stopped.recordings.outputFreeBytes = 1024;
    SetSample(stopped);
    const ce_status_info_t info = ReadStatus(rt);
    EXPECT_EQ(info.recording_elapsed_us, 0);
    EXPECT_EQ(info.video_frames_repeated, 0u);
    EXPECT_EQ(info.output_free_bytes, 1024u);
    EXPECT_EQ(info.recording_audio_warnings, 0u);

    stopped.recordings.audioWarnings = CE_AUDIO_WARNING_MICROPHONE_MISSING;  // a warning alone is news too
    SetSample(stopped);
    EXPECT_EQ(ReadStatus(rt).recording_audio_warnings, CE_AUDIO_WARNING_MICROPHONE_MISSING);
}
