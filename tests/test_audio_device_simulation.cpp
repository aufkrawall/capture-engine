// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// Several sound cards and microphones recorded at once, through the engine's real audio path
// (audio_device_simulation.h). Each test states where every device's sound must be in the file, sample by sample.

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <vector>

#include "audio_device_simulation.h"

namespace {

using namespace ce::audio_sim;
using Session = MediaEngineAudioTestAccess;

std::unique_ptr<Machine> Devices(const std::vector<Device>& devices) {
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
Reading Read(Session& session, int track, int channel, Span span, double delayMs = 0.0) {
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
        const Reading result = (reading);                                                                      \
        EXPECT_GT(result.compared, 1000);                                                                      \
        EXPECT_LE(std::abs(result.worstMs), toleranceMs)                                                       \
            << "worst sample at " << result.worstAtSeconds << " s, mean " << result.meanMs << " ms";           \
    } while (false)

double Loudest(Session& session, int track, int channel, Span span) {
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

TEST(AudioDeviceSimulationTest, OneOutputIsRecordedWhereItWasHeard) {
    Session session(Devices({{.id = "speakers"}}), {Output("", {1})});
    session.Preroll(300 * kMs);
    session.Start();
    session.Record(5 * kSecond);
    const int64_t length = session.Finish();
    EXPECT_EQ(static_cast<int64_t>(session.Track(1).size()) / 2, length);
    EXPECT_IN_PLACE(Read(session, 1, 0, {0.1, 4.9}), 0.2);
}

// The source that owns a track's encoder hands its stream to the muxer, title included.
TEST(AudioDeviceSimulationTest, EveryTrackGetsTheTitleOfItsDevices) {
    Session session(Devices({{.id = "Speakers (Card)"}, {.id = "Desk (USB)", .input = true, .channels = 1}}),
                    {Output("", {1}), Input("Desk (USB)", {1, 2})});
    ASSERT_EQ(session.EngineSourceCount(), 3u);
    for (size_t index = 0; index < 3; ++index) {
        const auto& source = session.EngineSource(index);
        EXPECT_EQ(source.config.trackTitle, source.track == 1 ? "System audio + Desk" : "Desk");
    }
}

// Four devices, each with its own sample rate, layout, packet size and clock error, over a minute: every track is as
// long as the others, and no device is ever more than a fraction of a video frame from its place.
TEST(AudioDeviceSimulationTest, SeveralDevicesWithTheirOwnClocksStayInPlaceForAMinute) {
    Session session(Devices({{.id = "speakers", .rate = 192000, .periodFrames = 1920, .clockPpm = 45.0},
                             {.id = "headset", .rate = 44100, .periodFrames = 441, .clockPpm = -70.0, .phase = 3 * kMs},
                             {.id = "desk mic", .input = true, .channels = 1, .clockPpm = 90.0, .phase = 7 * kMs},
                             {.id = "webcam mic",
                              .input = true,
                              .rate = 16000,
                              .channels = 1,
                              .periodFrames = 160,
                              .clockPpm = -120.0,
                              .deliveryDelay = 12 * kMs}}),
                    {Output("speakers", {1}), Output("headset", {2}), Input("desk mic", {3}), Input("webcam mic", {4})});
    session.Preroll(300 * kMs);
    session.Start();
    session.Record(60 * kSecond);
    const int64_t length = session.Finish();
    for (const int track : {1, 2, 3, 4}) {
        SCOPED_TRACE(::testing::Message() << "track " << track);
        EXPECT_EQ(static_cast<int64_t>(session.Track(track).size()) / session.Channels(track), length);
        EXPECT_IN_PLACE(Read(session, track, 0, {0.2, 59.8}), 2.5);
        EXPECT_EQ(session.EngineSource(static_cast<size_t>(track) - 1).steadyPlacement.gapEvents, 0u);
        EXPECT_EQ(session.EngineSource(static_cast<size_t>(track) - 1).steadyPlacement.overlapEvents, 0u);
    }
}

// The same holds when two outputs and a microphone are mixed into one track: nobody drags the others along.
TEST(AudioDeviceSimulationTest, DevicesMixedIntoOneTrackKeepTheirOwnPlaces) {
    Session session(Devices({{.id = "speakers", .clockPpm = 60.0, .onlyChannel = 0},
                             {.id = "headset", .rate = 44100, .periodFrames = 441, .clockPpm = -60.0, .onlyChannel = 1}}),
                    {Output("speakers", {1}), Output("headset", {1})});
    session.Preroll(300 * kMs);
    session.Start();
    session.Record(30 * kSecond);
    session.Finish();
    EXPECT_IN_PLACE(Read(session, 1, 0, {0.2, 29.8}), 2.5);
    EXPECT_IN_PLACE(Read(session, 1, 1, {0.2, 29.8}), 2.5);
}

// An output that played before the recording and is silent when it starts: what it plays later belongs where it is heard.
// The first packet after the silence used to be pulled to the start of the file, and everything after it along.
TEST(AudioDeviceSimulationTest, AnOutputSilentAtTheStartIsRecordedInPlaceWhenItPlaysAgain) {
    for (const int64_t silence : {60 * kMs, 120 * kMs, 2 * kSecond}) {
        SCOPED_TRACE(::testing::Message() << "silent for " << silence / kMs << " ms");
        const int64_t firstFrame = kBoot + 300 * kMs;
        Session session(Devices({{.id = "speakers", .playing =
                                      [=](int64_t moment) {
                                          return moment < firstFrame - 20 * kMs || moment >= firstFrame + silence;
                                      }}}),
                        {Output("", {1})});
        session.Preroll(300 * kMs);
        session.Start();
        session.Record(silence + 4 * kSecond);
        session.Finish();
        const double resumes = static_cast<double>(silence) / kSecond;
        EXPECT_IN_PLACE(Read(session, 1, 0, {resumes + 0.1, resumes + 3.9}), 0.5);
        EXPECT_EQ(Loudest(session, 1, 0, {0.0, resumes - 0.005}), 0.0);
    }
}

// The video is delayed by the slowest device; a faster one is held back to match. The hold must survive the start.
TEST(AudioDeviceSimulationTest, AFastOutputWaitsForASlowDeviceFromTheFirstSample) {
    for (const float slow : {30.0f, 70.0f, 150.0f}) {
        SCOPED_TRACE(::testing::Message() << "slow device at " << slow << " ms");
        Session session(Devices({{.id = "speakers"}, {.id = "headset"}, {.id = "mic", .input = true, .channels = 1}}),
                        {Output("speakers", {1}), Output("headset", {2}, 10.0f), Input("mic", {3}, slow)});
        session.Preroll(300 * kMs);
        session.Start();
        session.Record(4 * kSecond);
        session.Finish();
        EXPECT_IN_PLACE(Read(session, 1, 0, {0.4, 3.9}, slow), 0.5);
        EXPECT_IN_PLACE(Read(session, 2, 0, {0.4, 3.9}, slow - 10.0), 0.5);
        EXPECT_IN_PLACE(Read(session, 3, 0, {0.4, 3.9}, 0.0), 0.5);
    }
}

// The first video frame shows a moment before its commit. The sound since that moment is in the file, for every device.
TEST(AudioDeviceSimulationTest, TheFirstFramesSoundIsKept) {
    Session session(Devices({{.id = "speakers", .phase = 2 * kMs},
                             {.id = "mic", .input = true, .rate = 44100, .channels = 1, .periodFrames = 441,
                              .phase = 6 * kMs}}),
                    {Output("speakers", {1}), Input("mic", {2})});
    session.Preroll(800 * kMs);
    session.Start(250 * kMs);
    session.Record(4 * kSecond);
    session.Finish();
    EXPECT_IN_PLACE(Read(session, 1, 0, {0.06, 3.9}), 0.3);
    EXPECT_IN_PLACE(Read(session, 2, 0, {0.06, 3.9}), 0.3);
}

// The recording starts anywhere inside a packet. What that packet holds from the start on is in the file: it used to be
// dropped whole when it began more than 5 ms before the start, and up to 15 ms of a 20 ms packet were silence.
TEST(AudioDeviceSimulationTest, ThePacketAcrossTheStartIsKeptFromTheStartOn) {
    for (const int64_t period : {10, 20}) {
        for (int64_t lead = 1; lead < period; ++lead) {
            SCOPED_TRACE(::testing::Message() << lead << " ms of a " << period << " ms packet before the start");
            const int64_t phase = (period - lead) * kMs;
            const int frames = static_cast<int>(period * kRate / 1000);
            Session session(Devices({{.id = "speakers", .periodFrames = frames, .phase = phase},
                                     {.id = "game.exe", .periodFrames = frames, .phase = phase},
                                     {.id = "mic", .input = true, .channels = 1, .periodFrames = frames, .phase = phase}}),
                            {Output("speakers", {1}), Game("game.exe", {2}), Input("mic", {3, 4})});
            session.Preroll(400 * kMs);
            session.Start(100 * kMs);
            session.Record(kSecond / 2);
            session.Finish();
            for (const int track : {1, 2, 3, 4}) {
                SCOPED_TRACE(::testing::Message() << "track " << track);
                // Every track fades in, but from its first millisecond on.
                EXPECT_GT(Loudest(session, track, 0, {0.0, 0.001}), 0.0);
                EXPECT_IN_PLACE(Read(session, track, 0, {0.06, 0.4}), 0.3);
            }
        }
    }
}

// A video shown late (a slow output, a first frame that took a while) leaves sound waiting in the buffer. Waiting is not
// being late: the sound keeps its place and its speed for as long as that lasts. The buffer used to be "drained" by
// playing faster, which moved the sound ahead of the picture a little more every second.
TEST(AudioDeviceSimulationTest, SoundWaitingForTheVideoIsNeverSpedUp) {
    Session session(Devices({{.id = "speakers"}, {.id = "game.exe"}, {.id = "mic", .input = true, .channels = 1}}),
                    {Output("speakers", {1}), Game("game.exe", {2}), Input("mic", {3}), Output("speakers", {4}, 180.0f)});
    session.Preroll(800 * kMs);
    session.Start(180 * kMs);
    session.Record(40 * kSecond);
    session.Finish();
    for (const int track : {1, 2, 3}) {
        SCOPED_TRACE(::testing::Message() << "track " << track);
        EXPECT_IN_PLACE(Read(session, track, 0, {0.4, 39.8}, 180.0), 0.5);
    }
}

// Variable-frame-rate and audio-only recordings pull the sound by the same clock and owe it the same places.
TEST(AudioDeviceSimulationTest, WithoutAConstantFrameRateEveryDeviceStaysInPlaceToo) {
    for (const float slow : {0.0f, 180.0f}) {
        SCOPED_TRACE(::testing::Message() << "slow device at " << slow << " ms");
        Session session(Devices({{.id = "speakers", .clockPpm = 60.0},
                                 {.id = "game.exe", .rate = 44100, .periodFrames = 441},
                                 {.id = "mic", .input = true, .channels = 1, .clockPpm = -90.0, .deliveryDelay = 20 * kMs}}),
                        {Output("speakers", {1}), Game("game.exe", {2}), Input("mic", {3}), Output("speakers", {4}, slow)},
                        false);
        session.Preroll(500 * kMs);
        session.Start(static_cast<int64_t>(slow) * kMs);
        session.Record(40 * kSecond);
        session.Finish();
        for (const int track : {1, 2, 3}) {
            SCOPED_TRACE(::testing::Message() << "track " << track);
            EXPECT_IN_PLACE(Read(session, track, 0, {0.4, 39.8}, slow), 2.5);
        }
    }
}

int64_t At(double seconds) {
    return kBoot + std::llround(seconds * kSecond);
}

// A microphone pulled out and put back: silence meanwhile, and its sound in place again, while the rest of the track goes
// on undisturbed.
TEST(AudioDeviceSimulationTest, AMicrophoneComesBackInPlaceWithoutDisturbingItsTrack) {
    Session session(Devices({{.id = "speakers", .onlyChannel = 0},
                             {.id = "mic", .input = true, .clockPpm = 80.0, .onlyChannel = 1, .connected =
                                  [](int64_t moment) { return moment < At(5.0) || moment >= At(9.0); }}}),
                    {Output("speakers", {1}), Input("mic", {1, 2})});
    session.Preroll(kSecond);
    session.Start();
    session.Record(14 * kSecond);
    const int64_t length = session.Finish();
    EXPECT_IN_PLACE(Read(session, 1, 0, {0.2, 13.9}), 0.5);
    for (const int track : {1, 2}) {
        SCOPED_TRACE(::testing::Message() << "track " << track);
        EXPECT_EQ(static_cast<int64_t>(session.Track(track).size()) / session.Channels(track), length);
        EXPECT_IN_PLACE(Read(session, track, 1, {0.2, 3.9}), 1.5);
        EXPECT_EQ(Loudest(session, track, 1, {4.05, 7.95}), 0.0);
        EXPECT_IN_PLACE(Read(session, track, 1, {8.2, 13.9}), 1.5);
    }
    EXPECT_EQ(session.EngineSource(1).capture->GetDeviceUnavailableEpisodes(), 1u);
}

// A track of one channel, as a mono microphone on a track of its own gets: the bound for its resampler's tail wrapped to
// -1, no tail ever fitted, and the microphone stayed silent for the rest of the recording once it had been away. The
// tail itself, which another sample rate leaves behind, is not heard in the silence either.
TEST(AudioDeviceSimulationTest, AMicrophoneOnItsOwnTrackComesBackTooWhateverItsFormat) {
    for (const int channels : {1, 2}) {
        for (const int rate : {48000, 44100}) {
            SCOPED_TRACE(::testing::Message() << channels << " channels, rate " << rate);
            Device mic{.id = "mic", .input = true, .rate = rate, .channels = channels, .periodFrames = rate / 100};
            mic.connected = [](int64_t moment) { return moment < At(5.0) || moment >= At(9.0); };
            Session session(Devices({mic}), {Input("mic", {1})});
            session.Preroll(kSecond);
            session.Start();
            session.Record(14 * kSecond);
            const int64_t length = session.Finish();
            ASSERT_EQ(session.Channels(1), channels);
            EXPECT_EQ(static_cast<int64_t>(session.Track(1).size()) / channels, length);
            EXPECT_IN_PLACE(Read(session, 1, 0, {0.2, 3.9}), 1.5);
            EXPECT_EQ(Loudest(session, 1, 0, {4.05, 7.95}), 0.0);
            EXPECT_IN_PLACE(Read(session, 1, 0, {8.2, 13.9}), 1.5);
        }
    }
}

// A device named in the settings that is not there at the start is taken up when it arrives.
TEST(AudioDeviceSimulationTest, ADeviceThatArrivesLateIsRecordedFromThen) {
    Session session(Devices({{.id = "speakers"},
                             {.id = "headset", .rate = 44100, .periodFrames = 441, .connected =
                                  [](int64_t moment) { return moment >= At(6.0); }}}),
                    {Output("speakers", {1}), Output("headset", {2})});
    session.Preroll(kSecond);
    session.Start();
    session.Record(10 * kSecond);
    session.Finish();
    EXPECT_EQ(Loudest(session, 2, 0, {0.0, 4.95}), 0.0);
    EXPECT_IN_PLACE(Read(session, 2, 0, {5.1, 9.9}), 0.5);
    EXPECT_IN_PLACE(Read(session, 1, 0, {0.2, 9.9}), 0.5);
}

// What is wrong with the sound is said while it still can be put right, and taken back once it is: by the overlay for a
// moment, by the runtime's status for as long as it lasts.
TEST(AudioDeviceSimulationTest, AMissingOrSilentDeviceIsReportedWhileItIsRecorded) {
    Session session(Devices({{.id = "speakers"},
                             {.id = "headset", .connected = [](int64_t moment) { return moment < At(10.0) || moment >= At(13.0); }},
                             {.id = "mic", .input = true, .channels = 1, .muted = [](int64_t moment) { return moment < At(30.0); }},
                             {.id = "late mic", .input = true, .connected = [](int64_t moment) { return moment >= At(6.0); }}}),
                    {Output("speakers", {1}), Output("headset", {2}), Input("mic", {3}), Input("late mic", {4})});
    const auto memory = std::make_unique<SharedMemoryLayout>();
    session.instance.recordingMemory.Retarget(memory.get(), nullptr);
    const CaptureState& state = memory->runtimeState;
    const auto warnings = [&] { return state.recordingAudioWarnings.load(); };
    const auto notice = [&] { return static_cast<OverlayNotificationType>(state.notificationType.load()); };
    session.Preroll(kSecond);
    session.Start();
    session.Record(1500 * kMs);
    EXPECT_EQ(warnings(), 0u) << "a device that only just went missing may be back in a moment";
    EXPECT_EQ(notice(), OverlayNotificationType::None);
    session.Record(2 * kSecond);  // 3.5 s in, 4.5 s after the devices started
    EXPECT_EQ(warnings(), ce::audio_warning::kMicrophoneMissing);
    EXPECT_EQ(notice(), OverlayNotificationType::MicrophoneMissing);
    EXPECT_GT(state.notificationExpiry.load(), GetTickCount64());
    session.Record(3 * kSecond);
    EXPECT_EQ(warnings(), 0u) << "the microphone was plugged in";
    session.Record(5 * kSecond);  // at 12.5 s the headset has been gone for 2.5 s
    EXPECT_EQ(warnings(), ce::audio_warning::kOutputMissing);
    EXPECT_EQ(notice(), OverlayNotificationType::AudioOutputMissing);
    session.Record(2 * kSecond);
    EXPECT_EQ(warnings(), 0u);
    session.Record(8 * kSecond);
    EXPECT_EQ(warnings(), ce::audio_warning::kMicrophoneSilent) << "not one sound in over 20 s";
    EXPECT_EQ(notice(), OverlayNotificationType::MicrophoneSilent);
    session.Record(9 * kSecond);
    EXPECT_EQ(warnings(), 0u) << "unmuted";
    session.Finish();
}

// The shared memory the overlay reads can be attached after the warning came up.
TEST(AudioDeviceSimulationTest, AWarningNobodyCouldReadYetIsToldLater) {
    Session session(Devices({{.id = "speakers"}}), {Output("speakers", {1}), Input("mic", {2})});
    session.Preroll(kSecond);
    session.Start();
    session.Record(5 * kSecond);
    const auto memory = std::make_unique<SharedMemoryLayout>();
    session.instance.recordingMemory.Retarget(memory.get(), nullptr);
    session.Record(2 * kSecond);
    EXPECT_EQ(memory->runtimeState.recordingAudioWarnings.load(), ce::audio_warning::kMicrophoneMissing);
    EXPECT_EQ(static_cast<OverlayNotificationType>(memory->runtimeState.notificationType.load()),
              OverlayNotificationType::MicrophoneMissing);
    session.Finish();
}

// The source that follows the Windows default changes cards mid-recording, to one with another format and clock.
TEST(AudioDeviceSimulationTest, TheDefaultOutputChangesWithoutMovingTheSound) {
    Session session(Devices({{.id = "speakers", .rate = 192000, .periodFrames = 1920},
                             {.id = "headset", .rate = 44100, .periodFrames = 441, .phase = 4 * kMs}}),
                    {Output("", {1})});
    session.machine.SetDefault(true, "speakers");
    session.Preroll(kSecond);
    session.Start();
    session.Record(4 * kSecond);
    session.machine.SetDefault(true, "headset");
    session.Record(4 * kSecond);
    session.Finish();
    EXPECT_IN_PLACE(Read(session, 1, 0, {0.2, 3.95}), 0.5);
    EXPECT_IN_PLACE(Read(session, 1, 0, {4.1, 7.9}), 0.5);
}

AudioConfig Measured(AudioConfig source) {
    source.captureLatencyMeasured = true;
    return source;
}

// The new default output hands out its sound later, or earlier, than the one the picture waits for. The sound stays
// where it belongs next to the picture. A delay named in the settings is left alone.
TEST(AudioDeviceSimulationTest, ADefaultOutputWithAnotherDelayKeepsTheSoundInPlace) {
    for (const int64_t delay : {12, 75}) {
        for (const bool measured : {true, false}) {
            SCOPED_TRACE(::testing::Message() << delay << " ms, " << (measured ? "measured" : "set by hand"));
            Session session(Devices({{.id = "speakers", .delay = [](int64_t) { return 30 * kMs; }},
                                     {.id = "headset", .rate = 44100, .periodFrames = 441,
                                      .delay = [delay](int64_t) { return delay * kMs; }}}),
                            {measured ? Measured(Output("", {1}, 30.0f)) : Output("", {1}, 30.0f)});
            session.machine.SetDefault(true, "speakers");
            session.Preroll(kSecond);
            session.Start();
            session.Record(4 * kSecond);
            session.machine.SetDefault(true, "headset");
            session.Record(26 * kSecond);
            const int64_t length = session.Finish();
            const double after = measured ? 30.0 : static_cast<double>(delay);
            EXPECT_EQ(static_cast<int64_t>(session.Track(1).size()) / 2, length);
            EXPECT_IN_PLACE(Read(session, 1, 0, {0.2, 3.95}, 30.0), 0.5);
            // Where the sound comes later than the track was waiting for it, the first packets fit to a few milliseconds.
            EXPECT_IN_PLACE(Read(session, 1, 0, {4.2, 29.8}, after), 5.0);
            EXPECT_IN_PLACE(Read(session, 1, 0, {24.0, 29.8}, after), 0.5);
            EXPECT_EQ(session.machine.measured,
                      measured ? (std::vector<std::string>{"speakers", "headset"}) : std::vector<std::string>{});
        }
    }
}

// The card that was recorded first runs fast, the one the recording moves to does not. What was learned about the first
// one's clock must not bend the second one's sound.
TEST(AudioDeviceSimulationTest, ANewOutputIsNotBentByTheOldOnesClock) {
    Session session(Devices({{.id = "speakers", .clockPpm = 100.0}, {.id = "headset"}}), {Output("", {1})});
    session.machine.SetDefault(true, "speakers");
    session.Preroll(kSecond);
    session.Start();
    session.Record(150 * kSecond);
    session.machine.SetDefault(true, "headset");
    session.Record(40 * kSecond);
    session.Finish();
    EXPECT_IN_PLACE(Read(session, 1, 0, {150.5, 189.5}), 0.2);
}

// An encoder that stands still longer than the buffer holds costs what the buffer could not hold, and nothing more: the
// rest is where it belongs.
TEST(AudioDeviceSimulationTest, WhatOutlastsTheBufferKeepsItsPlace) {
    Session session(Devices({{.id = "speakers"}, {.id = "mic", .input = true, .channels = 1}}),
                    {Output("speakers", {1}), Input("mic", {2})});
    session.Preroll(300 * kMs);
    session.Start();
    session.Record(3 * kSecond);
    session.Stall(36 * kSecond);
    session.Record(5 * kSecond);
    session.Finish();
    for (const int track : {1, 2}) {
        SCOPED_TRACE(::testing::Message() << "track " << track);
        EXPECT_IN_PLACE(Read(session, track, 0, {0.2, 2.8}), 0.5);
        EXPECT_EQ(Loudest(session, track, 0, {4.0, 8.0}), 0.0) << "the span that did not fit";
        EXPECT_IN_PLACE(Read(session, track, 0, {10.0, 43.9}), 0.5);
    }
}

// Closing sound: both cards and the microphone end on the same sample as the video, whatever is still on its way.
TEST(AudioDeviceSimulationTest, EveryTrackEndsWithTheVideo) {
    for (const int64_t tail : {3 * kMs, 11 * kMs, 250 * kMs}) {
        SCOPED_TRACE(::testing::Message() << "stopped after " << tail / kMs << " ms more");
        Session session(Devices({{.id = "speakers", .playing = [](int64_t moment) { return moment < At(2.0); }},
                                 {.id = "headset", .rate = 44100, .periodFrames = 441},
                                 {.id = "mic", .input = true, .channels = 1, .deliveryDelay = 30 * kMs}}),
                        {Output("speakers", {1}), Output("headset", {2}), Input("mic", {3})});
        session.Preroll(300 * kMs);
        session.Start(60 * kMs);
        session.Record(3 * kSecond + tail);
        const int64_t length = session.Finish();
        for (const int track : {1, 2, 3})
            EXPECT_EQ(static_cast<int64_t>(session.Track(track).size()) / session.Channels(track), length) << track;
        EXPECT_IN_PLACE(Read(session, 2, 0, {0.1, 2.9}), 0.5);
    }
}

// Two sources that mean the same device - by the Windows default and by name - on one track: recorded once, at its own
// level. Each keeps its own track where it has one.
TEST(AudioDeviceSimulationTest, OneDeviceThroughTwoSourcesIsRecordedOncePerTrack) {
    Session session(Devices({{.id = "speakers"}, {.id = "mic", .input = true, .channels = 1}}),
                    {Output("", {1}), Output("speakers", {1, 2}), Output("", {1}), Input("", {3}), Input("mic", {3})});
    EXPECT_EQ(session.EngineSourceCount(), 5u) << "the third entry repeats the first one";
    session.Preroll(300 * kMs);
    session.Start();
    session.Record(4 * kSecond);
    session.Finish();
    for (const int track : {1, 2, 3})
        EXPECT_IN_PLACE(Read(session, track, 0, {0.2, 3.9}), 0.5);
}

// The default moves onto the named device and away again. Track 1 always holds each device once.
TEST(AudioDeviceSimulationTest, TheDefaultMovingOntoANamedDeviceDoesNotDoubleIt) {
    Session session(Devices({{.id = "speakers", .onlyChannel = 0}, {.id = "headset", .onlyChannel = 1}}),
                    {Output("", {1}), Output("headset", {1})});
    session.machine.SetDefault(true, "speakers");
    session.Preroll(kSecond);
    session.Start();
    session.Record(3 * kSecond);
    session.machine.SetDefault(true, "headset");
    session.Record(3 * kSecond);
    session.machine.SetDefault(true, "speakers");
    session.Record(3 * kSecond);
    session.Finish();
    EXPECT_IN_PLACE(Read(session, 1, 0, {0.2, 2.95}), 0.5);
    EXPECT_EQ(Loudest(session, 1, 0, {3.1, 5.95}), 0.0);
    EXPECT_IN_PLACE(Read(session, 1, 0, {6.1, 8.9}), 0.5);
    EXPECT_IN_PLACE(Read(session, 1, 1, {0.2, 8.9}), 0.5);  // never interrupted
}

// Of two sources on one device, the one being recorded loses it: the other one carries on.
TEST(AudioDeviceSimulationTest, TheOtherSourceCarriesOnWhenTheRecordedOneMovesAway) {
    Session session(Devices({{.id = "speakers", .onlyChannel = 0}, {.id = "headset", .onlyChannel = 1}}),
                    {Output("", {1}), Output("headset", {1})});
    session.machine.SetDefault(true, "headset");
    session.Preroll(kSecond);
    session.Start();
    session.Record(3 * kSecond);
    session.machine.SetDefault(true, "speakers");
    session.Record(3 * kSecond);
    session.Finish();
    EXPECT_IN_PLACE(Read(session, 1, 1, {0.2, 2.95}), 0.5);
    EXPECT_IN_PLACE(Read(session, 1, 1, {3.1, 5.9}), 0.5);
    EXPECT_IN_PLACE(Read(session, 1, 0, {3.1, 5.9}), 0.5);
}

// How much faster or slower a stretch of sound plays than it was heard, in the worst second of it, as a factor. A
// trained ear notices 0.3 percent (five cents).
double WorstPitchError(Session& session, int track, int channel, Span span) {
    double worst = 0.0;
    double before = 0.0;
    const int seconds = static_cast<int>(span.toSeconds - span.fromSeconds);
    for (int second = 0; second < seconds; ++second) {
        const double at = span.fromSeconds + second;
        const double mean = Read(session, track, channel, {at, at + 1.0}).meanMs;
        if (second > 0)
            worst = std::max(worst, std::abs(mean - before) / 1000.0);
        before = mean;
    }
    return worst;
}

// A game on its own track beside the output it plays on, on a card whose clock is fast. Windows delivers the game's
// stream later and later without saying so. It has to stay with the output, without a cut, a click or audible pitch,
// also where a fresh capture takes over.
TEST(AudioDeviceSimulationTest, AGamesOwnTrackStaysWithTheOutputThatPlaysIt) {
    const Device speakers{.id = "speakers", .clockPpm = 100.0, .phase = 3 * kMs};
    Device game = speakers;
    game.id = "game.exe";
    game.captureLag = 7 * kMs;
    Session session(Devices({speakers, game}), {Output("", {1}), Game("game.exe", {2})});
    session.machine.SetDefault(true, "speakers");
    session.Preroll(500 * kMs);
    session.Start();
    session.Record(320 * kSecond);
    const int64_t length = session.Finish();
    EXPECT_EQ(session.machine.ProgramCaptures(), 2) << "the stream is renewed once on the way";
    EXPECT_EQ(static_cast<int64_t>(session.Track(1).size()) / 2, length);
    EXPECT_EQ(static_cast<int64_t>(session.Track(2).size()) / 2, length);
    EXPECT_IN_PLACE(Read(session, 1, 0, {1.0, 319.0}), 2.0);
    EXPECT_IN_PLACE(Read(session, 1, 0, {150.0, 319.0}), 0.1);  // the drift is known: nothing is left of it
    EXPECT_IN_PLACE(Read(session, 2, 0, {0.1, 90.0}), 8.0);  // the start phase fades out inaudibly
    EXPECT_IN_PLACE(Read(session, 2, 0, {90.0, 319.0}), 2.0);
    EXPECT_IN_PLACE(Read(session, 2, 0, {180.0, 319.0}), 0.3);
    for (int at = 90; at < 318; at += 4) {
        const double output = Read(session, 1, 0, {at * 1.0, at + 1.0}).meanMs;
        const double own = Read(session, 2, 0, {at * 1.0, at + 1.0}).meanMs;
        EXPECT_NEAR(own, output, at < 120 ? 0.5 : 0.2) << at << " s";
    }
    EXPECT_LE(WorstPitchError(session, 2, 0, {0.1, 319.0}), 0.0005);
}

// The game's stream begins with a phase of its own. It is known before the recording begins, whichever source the settings
// name first, and the first recorded sound is in its place already. The game falls silent before the next comparison would
// be due, and has been silent when the first one was (session 20261219_192207: 7 ms early for the first seconds).
TEST(AudioDeviceSimulationTest, AGamesFirstSoundIsInPlaceAlready) {
    for (const bool gameFirst : {false, true}) {
        SCOPED_TRACE(::testing::Message() << "game first: " << gameFirst);
        const Device speakers{.id = "speakers", .muted = [](int64_t moment) { return moment < At(0.76); }};
        Device game = speakers;
        game.id = "game.exe";
        game.captureLag = 7 * kMs;
        std::vector<AudioConfig> sources{Output("", {1}), Game("game.exe", {2})};
        if (gameFirst)
            std::swap(sources[0], sources[1]);
        Session session(Devices({speakers, game}), sources);
        session.machine.SetDefault(true, "speakers");
        session.Preroll(980 * kMs);
        session.Start();
        session.Record(10 * kSecond);
        const int64_t length = session.Finish();
        EXPECT_EQ(static_cast<int64_t>(session.Track(2).size()) / 2, length);
        EXPECT_IN_PLACE(Read(session, 1, 0, {0.1, 9.9}), 0.5);
        EXPECT_IN_PLACE(Read(session, 2, 0, {0.1, 9.9}), 0.5);
        EXPECT_EQ(session.EngineSource(gameFirst ? 0 : 1).steadyPlacement.gapEvents, 0u);
    }
}

// The comparison comes too late for the start here, but the game soon pauses: its time is put right there at once. That
// is no hole in its sound, and is not counted as one.
TEST(AudioDeviceSimulationTest, ACorrectionInAPauseIsNoGap) {
    const Device speakers{.id = "speakers", .muted = [](int64_t moment) { return moment >= At(4.0) && moment < At(5.0); }};
    Device game = speakers;
    game.id = "game.exe";
    game.captureLag = 7 * kMs;
    Session session(Devices({speakers, game}), {Output("", {1}), Game("game.exe", {2})});
    session.machine.SetDefault(true, "speakers");
    session.Preroll(300 * kMs);
    session.Start();
    session.Record(10 * kSecond);
    session.Finish();
    const auto place = [&](double seconds) { return seconds - static_cast<double>(session.start - kBoot) / kSecond; };
    EXPECT_IN_PLACE(Read(session, 2, 0, {0.1, 3.5}), 8.0);
    EXPECT_IN_PLACE(Read(session, 2, 0, {place(5.1), 9.9}), 0.5);
    const auto& source = session.EngineSource(1);
    EXPECT_EQ(source.steadyPlacement.gapEvents, 0u);
    EXPECT_EQ(source.steadyPlacement.overlapEvents, 0u);
    EXPECT_GE(source.steadyPlacement.silentCorrections, 1u);
    EXPECT_EQ(source.packetTimelineOverlapSamples, 0u);
    EXPECT_EQ(source.gapConcealer.Stats().bridges, 0u);
}

// Only the game is recorded: the output it plays on is listened to for its time alone.
TEST(AudioDeviceSimulationTest, AGameRecordedAloneKeepsItsTimeToo) {
    const Device speakers{.id = "speakers", .clockPpm = 100.0, .onlyChannel = 1};
    Device game{.id = "game.exe", .clockPpm = 100.0, .onlyChannel = 0, .captureLag = 4 * kMs};
    Session session(Devices({speakers, game}), {Game("game.exe", {1})});
    session.machine.SetDefault(true, "speakers");
    session.Preroll(500 * kMs);
    session.Start();
    session.Record(90 * kSecond);
    const int64_t length = session.Finish();
    EXPECT_EQ(static_cast<int64_t>(session.Track(1).size()) / 2, length);
    EXPECT_IN_PLACE(Read(session, 1, 0, {60.0, 89.0}), 2.0);
    EXPECT_EQ(Loudest(session, 1, 1, {0.0, 89.0}), 0.0);  // nothing of the output itself is in the file
}

// The game plays on a slower headset nobody records, next to the recorded default output: it is timed against the
// headset and gets the headset's delay, so both tracks fit the picture.
TEST(AudioDeviceSimulationTest, AGameOnAnotherOutputIsTimedAgainstThatOne) {
    const Device speakers{.id = "speakers"};
    const Device headset{.id = "headset", .clockPpm = 100.0, .onlyChannel = 1};
    Device game{.id = "game.exe", .clockPpm = 100.0, .onlyChannel = 0, .captureLag = 6 * kMs};
    AudioConfig source = Game("game.exe", {2}, 150.0f);
    source.device = "headset";
    Session session(Devices({speakers, headset, game}), {Output("", {1}, 30.0f), source});
    session.machine.SetDefault(true, "speakers");
    session.Preroll(500 * kMs);
    session.Start(150 * kMs);
    session.Record(90 * kSecond);
    const int64_t length = session.Finish();
    EXPECT_EQ(static_cast<int64_t>(session.Track(1).size()) / 2, length);
    EXPECT_EQ(static_cast<int64_t>(session.Track(2).size()) / 2, length);
    EXPECT_IN_PLACE(Read(session, 1, 0, {1.0, 89.0}, 120.0), 0.5);  // waits for the slower one
    EXPECT_IN_PLACE(Read(session, 2, 0, {60.0, 89.0}), 2.0);
}

// The game is sent from the recorded speakers to a headset nobody records, which delivers later: its new output is
// looked up, listened to and measured, and the game's track goes back to its place.
TEST(AudioDeviceSimulationTest, AGameThatMovesToAnotherOutputIsFollowed) {
    const auto before = [](int64_t moment) { return moment < At(20.0); };
    const auto after = [](int64_t moment) { return moment >= At(20.0); };
    const Device speakers{.id = "speakers", .playing = before, .delay = [](int64_t) { return 30 * kMs; }};
    const Device headset{.id = "headset", .playing = after, .delay = [](int64_t) { return 38 * kMs; }};
    const Device game{.id = "game.exe", .captureLag = 5 * kMs,
                      .delay = [before](int64_t moment) { return before(moment) ? 30 * kMs : 38 * kMs; }};
    Session session(Devices({speakers, headset, game}),
                    {Measured(Output("speakers", {1}, 30.0f)), Measured(Game("game.exe", {2}, 30.0f))});
    session.machine.SetDefault(true, "speakers");
    session.machine.outputsOf = [&](const std::string&) {
        return std::vector<std::string>{session.machine.NowQpc100ns() < At(20.0) ? "speakers" : "headset"};
    };
    session.Preroll(1500 * kMs);
    session.Start();
    EXPECT_EQ(session.machine.Captures(), 2u) << "the default output is the recorded one, so nothing else is listened to";
    session.Record(90 * kSecond);
    const int64_t length = session.Finish();
    EXPECT_EQ(static_cast<int64_t>(session.Track(1).size()) / 2, length);
    EXPECT_EQ(static_cast<int64_t>(session.Track(2).size()) / 2, length);
    EXPECT_EQ(session.machine.measured, (std::vector<std::string>{"speakers", "headset"}));
    EXPECT_LE(session.machine.outputsAskedFor, 2);
    EXPECT_IN_PLACE(Read(session, 2, 0, {0.2, 18.0}, 30.0), 0.3);
    EXPECT_IN_PLACE(Read(session, 2, 0, {19.0, 89.0}, 30.0), 9.0);  // eight late at first, taken back unheard
    EXPECT_IN_PLACE(Read(session, 2, 0, {60.0, 89.0}, 30.0), 0.3);
    EXPECT_LE(WorstPitchError(session, 2, 0, {21.0, 89.0}), 0.0005);
}

// A live stream has one track for system audio and the game. The game is added only while it plays on an output that is
// not in the stream: never twice, and never missing.
TEST(AudioDeviceSimulationTest, AGameJoinsATrackOnlyWhereItsOutputIsNotOnIt) {
    const auto before = [](int64_t moment) { return moment < At(20.0); };
    const auto after = [](int64_t moment) { return moment >= At(20.0); };
    const Device speakers{.id = "speakers", .onlyChannel = 0, .playing = before};
    const Device headset{.id = "headset", .onlyChannel = 0, .playing = after};
    const Device game{.id = "game.exe", .onlyChannel = 1, .captureLag = 2 * kMs};
    AudioConfig own = Game("game.exe", {1});
    own.onlyWhereOutputIsNot = true;
    Session session(Devices({speakers, headset, game}), {Output("speakers", {1}), own});
    session.machine.SetDefault(true, "speakers");
    session.machine.outputsOf = [](const std::string&) { return std::vector<std::string>{"headset"}; };
    session.Preroll(kSecond);
    session.Start();
    session.Record(60 * kSecond);
    const int64_t length = session.Finish();
    EXPECT_EQ(static_cast<int64_t>(session.Track(1).size()) / 2, length);
    EXPECT_IN_PLACE(Read(session, 1, 0, {0.2, 18.9}), 0.5);
    EXPECT_EQ(Loudest(session, 1, 1, {0.0, 19.0}), 0.0) << "the speakers have it already";
    EXPECT_IN_PLACE(Read(session, 1, 1, {26.0, 59.0}), 2.5);  // found on the headset and added
}

// The game plays on an output of its own from the start: no need to find that out first.
TEST(AudioDeviceSimulationTest, AGameOnAnotherOutputIsInTheStreamFromTheStart) {
    AudioConfig own = Game("game.exe", {1});
    own.onlyWhereOutputIsNot = true;
    own.device = "headset";
    // What the speakers play is 200 ms older, so it is not mistaken for the game.
    Session session(Devices({{.id = "speakers", .onlyChannel = 0, .delay = [](int64_t) { return 200 * kMs; }},
                             {.id = "headset"},
                             {.id = "game.exe", .onlyChannel = 1}}),
                    {Output("", {1}), own});
    session.machine.SetDefault(true, "speakers");
    session.Preroll(300 * kMs);
    session.Start();
    session.Record(5 * kSecond);
    session.Finish();
    EXPECT_IN_PLACE(Read(session, 1, 0, {0.2, 4.9}, 200.0), 0.5);
    EXPECT_IN_PLACE(Read(session, 1, 1, {0.2, 4.9}), 0.5);
}

// A game that pauses its sound: whole packets are missing, and the pause is in the file where it was.
TEST(AudioDeviceSimulationTest, AGamesPausesStayWhereTheyWere) {
    const auto paused = [](int64_t moment) { return moment < At(40.0) || moment >= At(43.0); };
    const Device speakers{.id = "speakers", .clockPpm = 100.0, .playing = paused};
    Device game = speakers;
    game.id = "game.exe";
    game.captureLag = 2 * kMs;
    Session session(Devices({speakers, game}), {Output("", {1}), Game("game.exe", {2})});
    session.machine.SetDefault(true, "speakers");
    session.Preroll(500 * kMs);
    session.Start();
    session.Record(80 * kSecond);
    const int64_t length = session.Finish();
    EXPECT_EQ(static_cast<int64_t>(session.Track(2).size()) / 2, length);
    EXPECT_IN_PLACE(Read(session, 2, 0, {30.0, 39.4}), 2.0);
    EXPECT_IN_PLACE(Read(session, 2, 0, {43.3, 79.0}), 2.0);
    EXPECT_EQ(Loudest(session, 2, 0, {39.7, 42.3}), 0.0);
}

// Windows loses packets of a game while every core is busy (session 20261219_073241: holes of 10 to 100 ms, heard as
// dropouts). What is around a hole keeps its place to the sample, the hole is covered, and the output's own track, which
// lost nothing, is untouched.
TEST(AudioDeviceSimulationTest, LostPacketsAreCoveredAndMoveNothing) {
    const auto lost = [](int64_t moment) {
        const double seconds = static_cast<double>(moment - kBoot) / kSecond;
        return (seconds >= 3.30 && seconds < 3.31) || (seconds >= 5.40 && seconds < 5.44);
    };
    Session session(Devices({{.id = "speakers"}, {.id = "game.exe", .lost = lost}}),
                    {Output("", {1}), Game("game.exe", {2})});
    session.machine.SetDefault(true, "speakers");
    session.Preroll(500 * kMs);
    session.Start();
    session.Record(8 * kSecond);
    const int64_t length = session.Finish();
    EXPECT_EQ(static_cast<int64_t>(session.Track(2).size()) / 2, length);
    const auto place = [&](double seconds) { return seconds - static_cast<double>(session.start - kBoot) / kSecond; };
    EXPECT_IN_PLACE(Read(session, 1, 0, {0.2, 7.9}), 0.5);
    EXPECT_IN_PLACE(Read(session, 2, 0, {0.2, place(3.295)}), 0.5);
    EXPECT_IN_PLACE(Read(session, 2, 0, {place(3.315), place(5.395)}), 0.5);
    EXPECT_IN_PLACE(Read(session, 2, 0, {place(5.445), 7.9}), 0.5);
    const auto& game = session.EngineSource(1);
    EXPECT_EQ(game.steadyPlacement.gapEvents, 2u);
    EXPECT_EQ(game.gapConcealer.Stats().bridges, 2u);
    // The time code is at -0.16 and -0.08 there: neither silent nor torn.
    const std::vector<float>& samples = session.Track(2);
    const size_t begin = static_cast<size_t>(std::llround(place(3.295) * kRate));
    const size_t end = static_cast<size_t>(std::llround(place(3.315) * kRate));
    for (size_t frame = begin; frame < end; ++frame) {
        ASSERT_NEAR(samples[frame * 2], -0.16f, 0.03f) << "frame " << frame;
        ASSERT_LT(std::abs(samples[frame * 2] - samples[frame * 2 - 2]), 0.005f) << "frame " << frame;
    }
}

// A game on an output nothing can listen to: there is nothing to measure, and its sound is recorded as Windows gives it.
TEST(AudioDeviceSimulationTest, AGameWithoutItsOutputIsRecordedUnchanged) {
    Session session(Devices({{.id = "game.exe", .captureLag = 5 * kMs}}), {Game("game.exe", {1})});
    session.Preroll(500 * kMs);
    session.Start();
    session.Record(10 * kSecond);
    session.Finish();
    const Reading reading = Read(session, 1, 0, {0.1, 9.9});
    EXPECT_NEAR(reading.meanMs, 5.0, 0.2);
    EXPECT_NEAR(reading.worstMs, 5.0, 0.2);
}

}  // namespace
