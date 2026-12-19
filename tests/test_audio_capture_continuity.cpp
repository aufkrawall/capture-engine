// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// What keeps a capture stream whole: the queue between capture and reader, the search for sound that never arrived, and
// the scheduling of the threads involved.

#include <gtest/gtest.h>

#include "common/platform/realtime_thread_task.h"
#include "mediaengine/audio/capture_continuity.h"
#include "mediaengine/audio/capture_packet_queue.h"
#include "mediaengine/audio/poll_timer.h"

namespace {

using ce::audio::CaptureContinuity;
using ce::audio::CapturePacketQueue;

constexpr int64_t kMs = 10'000;

AudioPacket Sound(uint64_t number, int rate = 48000, int frames = 480) {
    AudioPacket packet;
    packet.sampleRate = rate;
    packet.channels = 2;
    packet.bitsPerSample = 32;
    packet.blockAlign = 8;
    packet.devicePosition = number;
    packet.data.resize(static_cast<size_t>(frames) * 8);
    return packet;
}

AudioPacket Marker(AudioPacketRecordType type) {
    AudioPacket packet;
    packet.recordType = type;
    return packet;
}

// Session 20261219_073241: the encoder took 2.9 s to start, and the queue reported sound from before the recording as lost.
TEST(CapturePacketQueueTest, SoundFromBeforeTheRecordingIsNoLoss) {
    CapturePacketQueue queue;
    queue.Push(Marker(AudioPacketRecordType::EpochStart));
    for (uint64_t number = 0; number < 2000; ++number)
        EXPECT_EQ(queue.Push(Sound(number)).packets, 0u);
    EXPECT_EQ(queue.Size(), 301u) << "three seconds and the stream's start";
    AudioPacket packet;
    ASSERT_TRUE(queue.Pop(packet));
    EXPECT_EQ(packet.recordType, AudioPacketRecordType::EpochStart);
    ASSERT_TRUE(queue.Pop(packet));
    EXPECT_EQ(packet.devicePosition, 1700u) << "the latest sound is what stays";
}

TEST(CapturePacketQueueTest, AReaderMayFallBehindByTenSecondsWhateverThePacketSize) {
    for (const int frames : {144, 480}) {
        SCOPED_TRACE(frames);
        CapturePacketQueue queue;
        AudioPacket packet;
        queue.Push(Sound(0, 48000, frames));
        ASSERT_TRUE(queue.Pop(packet));
        const uint64_t tenSeconds = 480000u / static_cast<unsigned>(frames);
        uint64_t lost = 0;
        for (uint64_t number = 1; number <= tenSeconds; ++number)
            lost += queue.Push(Sound(number, 48000, frames)).packets;
        EXPECT_EQ(lost, 0u);
        const CapturePacketQueue::Loss loss = queue.Push(Sound(tenSeconds + 1, 48000, frames));
        EXPECT_EQ(loss.packets, 1u);
        EXPECT_EQ(loss.frames, static_cast<uint64_t>(frames));
        ASSERT_TRUE(queue.Pop(packet));
        EXPECT_EQ(packet.devicePosition, 2u);
    }
}

TEST(CapturePacketQueueTest, StreamMarkersOutlastEverySound) {
    CapturePacketQueue queue;
    queue.Push(Sound(0));
    AudioPacket packet;
    ASSERT_TRUE(queue.Pop(packet));
    queue.Push(Marker(AudioPacketRecordType::EndOfStream));
    queue.Push(Marker(AudioPacketRecordType::EpochStart));
    for (uint64_t number = 0; number < 1500; ++number)
        queue.Push(Sound(number));
    ASSERT_TRUE(queue.Pop(packet));
    EXPECT_EQ(packet.recordType, AudioPacketRecordType::EndOfStream);
    ASSERT_TRUE(queue.Pop(packet));
    EXPECT_EQ(packet.recordType, AudioPacketRecordType::EpochStart);
    ASSERT_TRUE(queue.Pop(packet));
    EXPECT_EQ(packet.devicePosition, 500u);
}

TEST(CapturePacketQueueTest, ANewRecordingStartsOver) {
    CapturePacketQueue queue;
    queue.Push(Sound(0));
    AudioPacket packet;
    ASSERT_TRUE(queue.Pop(packet));
    queue.Push(Sound(1));
    EXPECT_EQ(queue.Clear(), 1u);
    EXPECT_FALSE(queue.Pop(packet));
    for (uint64_t number = 0; number < 2000; ++number)
        EXPECT_EQ(queue.Push(Sound(number)).packets, 0u);
}

TEST(CapturePacketQueueTest, TheReaderIsToldWhileThereIsSomething) {
    const HANDLE ready = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    ASSERT_NE(ready, nullptr);
    {
        CapturePacketQueue queue;
        queue.SignalOn(ready);
        EXPECT_EQ(WaitForSingleObject(ready, 0), static_cast<DWORD>(WAIT_TIMEOUT));
        queue.Push(Sound(0));
        queue.Push(Sound(1));
        AudioPacket packet;
        EXPECT_EQ(WaitForSingleObject(ready, 0), WAIT_OBJECT_0);
        ASSERT_TRUE(queue.Pop(packet));
        EXPECT_EQ(WaitForSingleObject(ready, 0), WAIT_OBJECT_0) << "one is left";
        ASSERT_TRUE(queue.Pop(packet));
        EXPECT_EQ(WaitForSingleObject(ready, 0), static_cast<DWORD>(WAIT_TIMEOUT));
        queue.Push(Sound(2));
        queue.Clear();
        EXPECT_EQ(WaitForSingleObject(ready, 0), static_cast<DWORD>(WAIT_TIMEOUT));
    }
    CloseHandle(ready);
}

TEST(CaptureContinuityTest, TellsALateReaderFromAPacketWindowsNeverGave) {
    CaptureContinuity continuity;
    const int64_t base = 1'000'000'000;
    for (int64_t tick = 0; tick < 100; ++tick) {
        continuity.Look(base + tick * 10 * kMs + 5 * kMs);
        EXPECT_FALSE(continuity.Take(base + tick * 10 * kMs, 10 * kMs));
        continuity.Look(base + tick * 10 * kMs + 10 * kMs);  // nothing there yet
    }
    // Packet 100 is missing although the stream was looked at every 5 ms.
    continuity.Look(base + 1005 * kMs);
    continuity.Look(base + 1010 * kMs);
    continuity.Look(base + 1015 * kMs);
    auto loss = continuity.Take(base + 1010 * kMs, 10 * kMs);
    if (!loss)
        FAIL() << "no loss reported";
    EXPECT_EQ(loss->missingHns, 10 * kMs);
    EXPECT_FALSE(loss->readerLate);
    // The reader was away for 60 ms: one look, one packet that was kept, 40 ms missing, the next packet.
    continuity.Look(base + 1080 * kMs);
    EXPECT_FALSE(continuity.Take(base + 1020 * kMs, 10 * kMs));
    loss = continuity.Take(base + 1070 * kMs, 10 * kMs);
    if (!loss)
        FAIL() << "no loss reported";
    EXPECT_EQ(loss->missingHns, 40 * kMs);
    EXPECT_EQ(loss->unreadHns, 65 * kMs);
    EXPECT_TRUE(loss->readerLate);
    EXPECT_EQ(continuity.Stats().losses, 2u);
    EXPECT_EQ(continuity.Stats().readerLate, 1u);
    EXPECT_EQ(continuity.Stats().missingHns, 50 * kMs);
}

TEST(CaptureContinuityTest, APauseOrANewStreamIsNoLoss) {
    CaptureContinuity continuity;
    continuity.Look(kMs);
    EXPECT_FALSE(continuity.Take(100 * kMs, 10 * kMs));
    EXPECT_FALSE(continuity.Take(900 * kMs, 10 * kMs)) << "the program played nothing";
    continuity.Restart();
    EXPECT_FALSE(continuity.Take(950 * kMs, 10 * kMs));
    EXPECT_EQ(continuity.Stats().losses, 0u);
}

TEST(PollTimerTest, AnEventEndsTheWait) {
    const HANDLE event = CreateEventW(nullptr, TRUE, TRUE, nullptr);
    ASSERT_NE(event, nullptr);
    ce::audio::PollTimer timer;
    timer.Wait(event, 600'000);  // hangs the test if the event does not count
    timer.Wait(nullptr, 1);
    CloseHandle(event);
}

TEST(RealtimeThreadTaskTest, TheThreadGetsItsPriorityBack) {
    const int before = GetThreadPriority(GetCurrentThread());
    {
        const ce::platform::RealtimeThreadTask task(L"Pro Audio", AVRT_PRIORITY_HIGH);
        EXPECT_NE(task.Result(), ce::platform::RealtimeThreadTask::Outcome::kUnchanged);
    }
    {
        const ce::platform::RealtimeThreadTask refused(L"No such task", AVRT_PRIORITY_HIGH);
        EXPECT_EQ(refused.Result(), ce::platform::RealtimeThreadTask::Outcome::kHighestOrdinary);
        EXPECT_NE(refused.Error(), static_cast<DWORD>(ERROR_SUCCESS));
        EXPECT_EQ(GetThreadPriority(GetCurrentThread()), THREAD_PRIORITY_HIGHEST);
    }
    EXPECT_EQ(GetThreadPriority(GetCurrentThread()), before);
}

}  // namespace
