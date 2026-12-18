// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// How late a program's own stream is, measured against the output that plays it (program_delay.h).

#include <gtest/gtest.h>

#include <cmath>
#include <cstring>
#include <functional>
#include <random>
#include <vector>

#include "mediaengine/audio/program_delay.h"

namespace {

using ce::audio::HeardOutputs;
using ce::audio::HeardSignal;
using ce::audio::ProgramDelay;

constexpr int64_t kSecond = 10'000'000;
constexpr int64_t kMs = kSecond / 1000;
constexpr int64_t kBegin = 5000 * kSecond;

using Sound = std::function<float(double)>;  // by the second it is heard

// Band-limited noise: a game's sound as far as a comparison is concerned. `seed` tells two sounds apart.
Sound Noise(unsigned seed) {
    constexpr int kSamplesPerSecond = 16000;
    auto samples = std::make_shared<std::vector<float>>(kSamplesPerSecond * 128);
    std::mt19937 random(seed);
    std::uniform_real_distribution<float> range(-0.25f, 0.25f);
    for (float& sample : *samples)
        sample = range(random);
    return [samples](double seconds) {
        const double at = seconds * kSamplesPerSecond;
        const double whole = std::floor(at);
        const size_t index = static_cast<size_t>(whole) % (samples->size() - 1);
        const float part = static_cast<float>(at - whole);
        return (*samples)[index] * (1.0f - part) + (*samples)[index + 1] * part;
    };
}

struct Format {
    int rate = 48000;
    int channels = 2;
    int bits = 32;
    bool isFloat = true;
};

// `stamped`: the time the packet claims; `heard`: when its first sample was heard.
AudioPacket Packet(const Sound& sound, int64_t stamped, double heard, Format format = {}) {
    AudioPacket packet;
    const int frames = format.rate / 100;
    packet.sampleRate = format.rate;
    packet.channels = format.channels;
    packet.bitsPerSample = format.bits;
    packet.blockAlign = format.channels * format.bits / 8;
    packet.isFloat = format.isFloat;
    packet.qpcPosition = static_cast<uint64_t>(stamped);
    for (int frame = 0; frame < frames; ++frame) {
        const float value = sound(heard + static_cast<double>(frame) / format.rate);
        for (int channel = 0; channel < format.channels; ++channel) {
            uint8_t bytes[4] = {};
            if (format.isFloat) {
                std::memcpy(bytes, &value, sizeof(value));
            } else {
                const int64_t whole = std::llround(value * std::pow(2.0, format.bits - 1));
                for (int byte = 0; byte < format.bits / 8; ++byte)
                    bytes[byte] = static_cast<uint8_t>(whole >> (8 * byte));
            }
            packet.data.insert(packet.data.end(), bytes, bytes + format.bits / 8);
        }
    }
    return packet;
}

// Plays a program and an output side by side for `seconds`; the program's stream is `lateMs(second)` late.
struct Playback {
    Sound program = Noise(1);
    Sound output = program;
    std::function<double(double)> lateMs = [](double) { return 0.0; };
    Format programFormat;
    Format outputFormat;

    ProgramDelay delay;
    HeardOutputs outputs;
    int64_t tick = 0;

    void Run(double seconds) {
        for (const int64_t end = tick + std::llround(seconds * 100); tick < end; ++tick) {
            const int64_t stamp = kBegin + tick * 10 * kMs;
            const double second = static_cast<double>(tick) / 100.0;
            outputs.Observe(0, Packet(output, stamp, second, outputFormat));
            delay.Observe(Packet(program, stamp, second - lateMs(second) / 1000.0, programFormat));
            delay.Update(outputs);
        }
    }
    double Ms() const {
        return static_cast<double>(delay.Hns()) / kMs;
    }
};

}  // namespace

TEST(ProgramDelayTest, FindsTheDelayWithinTheFirstSecondOfSound) {
    for (const double late : {-5.0, 0.0, 3.7, 9.9, 60.0}) {
        Playback playback;
        playback.lateMs = [late](double) { return late; };
        playback.Run(1.1);
        ASSERT_TRUE(playback.delay.Known()) << late;
        EXPECT_NEAR(playback.Ms(), late, 0.05);
    }
}

TEST(ProgramDelayTest, FollowsADriftingCardAndGoesOnWhileNothingCanBeHeard) {
    // The card this was found on ran 27 ppm fast. The program is muted for twenty minutes in between.
    Playback playback;
    const Sound sound = playback.program;
    const Sound muted = [sound](double second) { return second > 120.0 && second < 1320.0 ? 0.0f : sound(second); };
    playback.program = playback.output = muted;
    playback.lateMs = [](double second) { return 4.0 + second * 0.027; };
    playback.Run(60.0);
    EXPECT_NEAR(playback.Ms(), 4.0 + 60.0 * 0.027, 0.1);
    playback.Run(60.0);
    EXPECT_NEAR(playback.Ms(), 4.0 + 120.0 * 0.027, 0.05);
    playback.Run(1190.0);
    EXPECT_NEAR(playback.Ms(), 4.0 + 1310.0 * 0.027, 1.0);
    playback.Run(60.0);
    EXPECT_NEAR(playback.Ms(), 4.0 + 1370.0 * 0.027, 0.1);
    EXPECT_EQ(playback.delay.Stats().jumps, 0u);
}

TEST(ProgramDelayTest, OtherSoundInTheOutputDoesNotMoveTheAnswer) {
    Playback playback;
    const Sound game = playback.program;
    const Sound music = Noise(2);
    playback.output = [game, music](double second) { return 0.3f * game(second) + music(second); };
    playback.lateMs = [](double) { return 12.0; };
    playback.Run(20.0);
    ASSERT_TRUE(playback.delay.Known());
    EXPECT_NEAR(playback.Ms(), 12.0, 0.1);
    EXPECT_LT(playback.delay.Stats().score, 0.6f);
}

TEST(ProgramDelayTest, WithoutTheProgramsSoundThereIsNoAnswer) {
    Playback playback;
    playback.output = Noise(3);
    playback.Run(120.0);
    EXPECT_FALSE(playback.delay.Known());
    EXPECT_EQ(playback.delay.Hns(), 0);
    EXPECT_EQ(playback.delay.Stats().measured, 0u);
    EXPECT_GT(playback.delay.Stats().unmatched, 10u);
}

TEST(ProgramDelayTest, ASoundThatRepeatsItselfTooSoonIsNoEvidence) {
    // A steady tone fits at every period; taking one of them would move the sound by tens of milliseconds.
    Playback playback;
    playback.program = playback.output = [](double second) {
        return static_cast<float>(0.3 * std::sin(2.0 * 3.14159265358979 * 100.0 * second));
    };
    playback.lateMs = [](double) { return 8.0; };
    playback.Run(60.0);
    if (playback.delay.Known()) {
        EXPECT_NEAR(playback.Ms(), 8.0, 0.2);
    }
    Playback silent;
    silent.program = silent.output = [](double) { return 0.0f; };
    silent.Run(30.0);
    EXPECT_FALSE(silent.delay.Known());
    EXPECT_EQ(silent.delay.Stats().unmatched, 0u);
}

TEST(ProgramDelayTest, AnOutputThatPassesTheSoundOnLaterIsNoReference) {
    // A virtual mixer plays the game's sound 40 ms later on another device: the program is not early.
    Playback playback;
    playback.lateMs = [](double) { return -40.0; };
    playback.Run(60.0);
    EXPECT_FALSE(playback.delay.Known());
}

TEST(ProgramDelayTest, AJumpIsBelievedWhenItLasts) {
    Playback playback;
    playback.lateMs = [](double second) { return second < 20.0 ? 2.0 : 22.0; };
    playback.Run(20.0);
    EXPECT_NEAR(playback.Ms(), 2.0, 0.1);
    playback.Run(20.0);
    EXPECT_NEAR(playback.Ms(), 22.0, 0.1);
    EXPECT_EQ(playback.delay.Stats().jumps, 1u);
}

TEST(ProgramDelayTest, EveryDeviceFormatCanBeCompared) {
    const Format formats[] = {{44100, 2, 32, true}, {96000, 8, 32, true}, {48000, 2, 16, false},
                              {48000, 2, 24, false}, {192000, 2, 32, false}};
    for (const Format& format : formats) {
        Playback playback;
        playback.outputFormat = format;
        playback.lateMs = [](double) { return 6.0; };
        playback.Run(8.0);
        ASSERT_TRUE(playback.delay.Known()) << format.rate << "/" << format.bits;
        EXPECT_NEAR(playback.Ms(), 6.0, 0.06) << format.rate << "/" << format.bits;
    }
}

TEST(ProgramDelayTest, TheBestOfSeveralOutputsDecides) {
    ProgramDelay delay;
    HeardOutputs outputs;
    const Sound game = Noise(4);
    const Sound other = Noise(5);
    for (int64_t tick = 0; tick < 500; ++tick) {
        const int64_t stamp = kBegin + tick * 10 * kMs;
        const double second = static_cast<double>(tick) / 100.0;
        outputs.Observe(0, Packet(other, stamp, second));
        outputs.Observe(7, Packet(game, stamp, second));
        delay.Observe(Packet(game, stamp, second - 0.005));
        delay.Update(outputs);
    }
    ASSERT_TRUE(delay.Known());
    EXPECT_EQ(delay.Stats().stream, 7u);
    EXPECT_NEAR(static_cast<double>(delay.Hns()) / kMs, 5.0, 0.05);
}

TEST(ProgramDelayTest, AnOutputThatDeliversLaterThanTheOthersIsStillCompared) {
    // The game plays on a headset whose packets always come after those of the speakers, which play something else.
    ProgramDelay delay;
    HeardOutputs outputs;
    const Sound game = Noise(4);
    const Sound other = Noise(5);
    for (int64_t tick = 0; tick < 1000; ++tick) {
        const int64_t stamp = kBegin + tick * 10 * kMs;
        const double second = static_cast<double>(tick) / 100.0;
        outputs.Observe(0, Packet(other, stamp, second));
        if (tick >= 5)
            outputs.Observe(7, Packet(game, stamp - 50 * kMs, second - 0.05));
        delay.Observe(Packet(game, stamp, second - 0.005));
        delay.Update(outputs);
    }
    ASSERT_TRUE(delay.Known());
    EXPECT_EQ(delay.Stats().stream, 7u);
    EXPECT_NEAR(static_cast<double>(delay.Hns()) / kMs, 5.0, 0.05);
    EXPECT_LE(delay.Stats().unmatched, 1u);
}

TEST(ProgramDelayTest, OfTwoOutputsWithTheSameSoundTheFirstOneStays) {
    // Windows can play one output's sound on another one too. Going back and forth would move the sound each time, since
    // each output has a delay of its own.
    ProgramDelay delay;
    HeardOutputs outputs;
    const Sound game = Noise(4);
    const Sound hiss = Noise(6);
    size_t stream = 99;
    for (int64_t tick = 0; tick < 6000; ++tick) {
        const int64_t stamp = kBegin + tick * 10 * kMs;
        const double second = static_cast<double>(tick) / 100.0;
        // First the one, then the other carries a little other sound as well.
        const bool late = tick >= 3000;
        const Sound first = [&](double at) { return game(at) + (late ? 0.2f : 0.0f) * hiss(at); };
        const Sound other = [&](double at) { return game(at) + (late ? 0.0f : 0.2f) * hiss(at); };
        outputs.Observe(3, Packet(first, stamp, second));
        outputs.Observe(5, Packet(other, stamp, second));
        delay.Observe(Packet(game, stamp, second - 0.005));
        delay.Update(outputs);
        if (delay.Known() && stream == 99)
            stream = delay.Stats().stream;
    }
    EXPECT_EQ(stream, 3u);
    EXPECT_EQ(delay.Stats().stream, 3u);
    EXPECT_EQ(delay.Stats().jumps, 0u);
}

TEST(ProgramDelayTest, AnOutputThatHasStoppedIsNotAskedAgain) {
    // The headset is unplugged: what it played last must not be found again and again in the same place.
    Playback playback;
    playback.lateMs = [](double) { return 5.0; };
    playback.Run(10.0);
    const uint32_t answers = playback.delay.Stats().measured;
    ASSERT_GT(answers, 2u);
    for (const int64_t end = playback.tick + 1000; playback.tick < end; ++playback.tick) {
        const double second = static_cast<double>(playback.tick) / 100.0;
        playback.delay.Observe(Packet(playback.program, kBegin + playback.tick * 10 * kMs, second - 0.005));
        playback.delay.Update(playback.outputs);
    }
    EXPECT_LE(playback.delay.Stats().measured, answers + 1);
    EXPECT_GE(playback.delay.AloneHns(), 5 * kSecond) << "nothing plays the program now";
    EXPECT_LE(playback.delay.AloneHns(), 10 * kSecond);
    EXPECT_NEAR(playback.Ms(), 5.0, 0.05);
}

TEST(HeardSignalTest, KeepsTheLastSecondsAndIgnoresWhatIsNotAudio) {
    HeardSignal signal;
    const Sound one = [](double) { return 1.0f; };
    signal.Add(Packet(one, kBegin, 0.0));
    const int64_t first = kBegin / HeardSignal::kCellHns;
    EXPECT_EQ(signal.BeginCell(), first);
    float cells[4] = {};
    signal.Read(first - 2, 4, cells);
    EXPECT_EQ(cells[0], 0.0f);
    EXPECT_NEAR(cells[2], 1.0f, 1e-6f);

    AudioPacket broken = Packet(one, kBegin + kSecond, 1.0);
    broken.channels = 0;
    signal.Add(broken);
    broken = Packet(one, 0, 1.0);
    signal.Add(broken);
    broken = {};
    broken.recordType = AudioPacketRecordType::EpochStart;
    signal.Add(broken);
    EXPECT_LT(signal.EndCell(), first + 200);

    for (int tick = 1; tick < 2000; ++tick)
        signal.Add(Packet(one, kBegin + tick * 10 * kMs, 0.0));
    EXPECT_LE(signal.EndCell() - signal.BeginCell(), static_cast<int64_t>(HeardSignal::kCapacity));
    const int64_t end = signal.EndCell();
    signal.Add(Packet(one, kBegin - 100 * kSecond, 0.0));  // another clock: the history starts over
    EXPECT_LT(signal.EndCell(), end);
    signal.Read(signal.BeginCell(), 1, cells);
    EXPECT_NEAR(cells[0], 1.0f, 1e-6f);
}
