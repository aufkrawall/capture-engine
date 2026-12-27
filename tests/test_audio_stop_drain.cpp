// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The end of a recording: everything the captures got is taken over before the audio worker reports that it is done.

#include <gtest/gtest.h>

#include "audio_device_readings.h"

namespace {

using namespace ce::audio_sim;
using Session = MediaEngineAudioTestAccess;

// The last packets arrive while the worker looks through its sources, after it has looked at theirs, and the stop asks
// at that moment. The scan found nothing, but it had begun before the request: taken for proof, it lost the packets.
TEST(AudioStopDrainTest, AScanThatBeganBeforeTheStopProvesNothing) {
    Session session(Devices({{.id = "speakers"}}), {Output("speakers", {1, 2})});
    session.Preroll(300 * kMs);
    session.Start();
    session.Record(kSecond);
    session.machine.whenFoundEmpty = [&] {
        session.machine.AdvanceTo(session.machine.NowQpc100ns() + 60 * kMs);
        session.RequestStopDrain();
    };
    session.ServeAudioLoopOnce();
    ASSERT_GT(session.Pending(), 0u) << "the scan must have missed them, or this tests nothing";
    session.AwaitStopDrain();
    EXPECT_EQ(session.Pending(), 0u);

    const int64_t length = session.Finish();
    for (const int track : {1, 2}) {
        SCOPED_TRACE(::testing::Message() << "track " << track);
        EXPECT_EQ(static_cast<int64_t>(session.Track(track).size()) / session.Channels(track), length);
        EXPECT_IN_PLACE(Read(session, track, 0, {0.1, 1.045}), 0.3);
    }
}

// A device that changes shortly before the end: the pull side still has the old one's sound to encode, so the worker has
// to wait for it before it takes the new one's. In a stop nobody pulls any more.
TEST(AudioStopDrainTest, ADeviceThatChangedJustBeforeTheEndIsRecordedToTheEnd) {
    for (const int rate : {48000, 44100}) {
        SCOPED_TRACE(::testing::Message() << "rate " << rate);
        Device mic{.id = "mic", .input = true, .rate = rate, .channels = 1, .periodFrames = rate / 100};
        mic.connected = [](int64_t moment) { return moment < At(1.9) || moment >= At(2.0); };
        Session session(Devices({{.id = "speakers"}, mic}), {Output("speakers", {1}), Input("mic", {2, 3})});
        session.Preroll(800 * kMs);
        session.Start();
        session.Record(kSecond);
        session.Stall(500 * kMs);  // frames the encoder still holds: their sound is pulled at the very end
        ASSERT_GT(session.Pending(), 0u) << "the change must still be waiting, or this tests nothing";
        const int64_t length = session.Finish();
        EXPECT_IN_PLACE(Read(session, 1, 0, {0.1, 1.48}), 0.3);
        for (const int track : {2, 3}) {
            SCOPED_TRACE(::testing::Message() << "track " << track);
            EXPECT_EQ(static_cast<int64_t>(session.Track(track).size()) / session.Channels(track), length);
            EXPECT_IN_PLACE(Read(session, track, 0, {0.1, 1.08}), 0.5);
            EXPECT_EQ(Loudest(session, track, 0, {1.11, 1.19}), 0.0);
            EXPECT_IN_PLACE(Read(session, track, 0, {1.23, 1.48}), 0.5);
        }
    }
}

// Two tracks share one microphone, and the very last packet is the first of a new device. The track that only gets
// copies held it back for the hand-over and was then passed over, because no further copy was waiting for it.
TEST(AudioStopDrainTest, ALastPacketThatBeginsANewDeviceReachesEveryTrackOfItsCapture) {
    Device mic{.id = "mic", .input = true, .channels = 1};
    mic.connected = [](int64_t moment) { return moment < At(1.9) || moment >= At(2.26); };
    Session session(Devices({{.id = "speakers"}, mic}), {Output("speakers", {1}), Input("mic", {2, 3})});
    session.machine.announcesReconnects = false;
    session.Preroll(800 * kMs);
    session.Start();
    session.Record(kSecond);
    session.Stall(485 * kMs);  // the packet of 2.27 to 2.28 s has arrived, the one after it has not
    ASSERT_EQ(session.Pending(), 2u) << "one packet held back per track, or this tests nothing";
    const int64_t length = session.Finish();
    EXPECT_EQ(session.Pending(), 0u);
    for (const int track : {2, 3}) {
        SCOPED_TRACE(::testing::Message() << "track " << track);
        EXPECT_EQ(static_cast<int64_t>(session.Track(track).size()) / session.Channels(track), length);
        EXPECT_GT(Loudest(session, track, 0, {1.472, 1.479}), 0.05);
    }
}

}  // namespace
