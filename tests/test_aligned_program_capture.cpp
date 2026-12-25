// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The capture of one program with corrected time stamps (aligned_program_capture.h): what it passes on, and how it
// changes from a late stream to a fresh one. How it sounds in a recording is tested in test_audio_device_simulation.cpp.

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "mediaengine/audio/aligned_program_capture.h"
#include "mediaengine/audio/audio_sync/source_silence_policy.h"
#include "tests/hang_limit.h"

namespace {

using ce::audio::AlignedProgramCapture;
using ce::audio::HeardOutputs;
using ce::audio::ProgramCapture;

constexpr int64_t kSecond = 10'000'000;
constexpr int64_t kMs = kSecond / 1000;
constexpr int64_t kBegin = 7000 * kSecond;
constexpr int kRate = 48000;
constexpr int kFrames = 480;

float Sound(int64_t frame) {
    static const std::vector<float> noise = [](unsigned seed) {
        std::vector<float> samples(kRate * 64);
        std::mt19937 random(seed);
        std::uniform_real_distribution<float> range(-0.3f, 0.3f);
        for (size_t index = 0; index < samples.size(); index += 4) {
            const float value = range(random);
            for (size_t part = 0; part < 4; ++part)
                samples[index + part] = value;
        }
        return samples;
    }(11);
    return noise[static_cast<size_t>(frame) % noise.size()];
}

AudioPacket Packet(int64_t stamp, int64_t firstFrame, uint64_t epoch, bool audible = true) {
    AudioPacket packet;
    packet.sampleRate = kRate;
    packet.channels = 1;
    packet.bitsPerSample = 32;
    packet.blockAlign = 4;
    packet.isFloat = true;
    packet.qpcPosition = packet.rawQpcPosition = static_cast<uint64_t>(stamp);
    packet.timestamp = stamp / kMs;
    packet.captureEpoch = epoch;
    packet.data.resize(kFrames * sizeof(float));
    for (int frame = 0; frame < kFrames; ++frame) {
        const float value = audible ? Sound(firstFrame + frame) : 0.0f;
        std::memcpy(packet.data.data() + frame * sizeof(float), &value, sizeof(value));
    }
    return packet;
}

// Another program's sound, on top and half as loud.
void MixIn(AudioPacket& packet, int64_t firstFrame) {
    for (int frame = 0; frame < kFrames; ++frame) {
        float value = 0.0f;
        std::memcpy(&value, packet.data.data() + frame * sizeof(float), sizeof(value));
        value += Sound(firstFrame + frame) / 2.0f;
        std::memcpy(packet.data.data() + frame * sizeof(float), &value, sizeof(value));
    }
}

// A program on a fast card, every capture of which starts punctual and falls behind, and the output that plays it.
struct World {
    class Capture final : public ProgramCapture {
    public:
        explicit Capture(World& world) : world_(world) {
            ++world_.alive;
            world_.captures.push_back(this);
        }
        ~Capture() override {
            --world_.alive;
            std::erase(world_.captures, this);
        }
        void SetRequestedFormat(int, int channels, uint32_t) override {
            requestedChannels = channels;
        }
        bool StartByPID(unsigned long processId) override {
            return Start("pid " + std::to_string(processId));
        }
        bool StartByName(const std::string& name, const std::vector<WhitelistEntry>&) override {
            return Start(name);
        }
        void Stop(bool discard) override {
            running = false;
            if (discard)
                queue.clear();
        }
        bool GetNextPacket(AudioPacket& packet) override {
            if (this != world_.captures.front() && world_.onFreshRead)
                world_.onFreshRead();
            if (queue.empty())
                return false;
            packet = std::move(queue.front());
            queue.pop_front();
            return true;
        }
        size_t PendingPacketCount() override {
            return queue.size();
        }
        bool IsCapturing() const override {
            return running;
        }
        uint64_t GetQueueOverrunPacketCount() const override {
            return 3;
        }
        uint64_t GetQueueOverrunFrameCount() const override {
            return 300;
        }
        bool HasIntegrityFailure() const override {
            return broken;
        }
        uint32_t GetTransportStatus() const override {
            return 0;
        }

        int requestedChannels = 0;
        bool running = false;
        bool broken = false;
        std::string target;
        std::deque<AudioPacket> queue;

    private:
        bool Start(const std::string& name) {
            target = name;
            if (world_.refuseStarts)
                return false;
            running = true;
            started_ = world_.tick;
            epoch_ = 1;
            AudioPacket marker;
            marker.recordType = AudioPacketRecordType::EpochStart;
            marker.captureEpoch = epoch_;
            queue.push_back(marker);
            return true;
        }
        World& world_;

    public:
        int64_t started_ = 0;
        uint64_t epoch_ = 0;
    };

    // 250 ppm: ten times the card this was found on, 30 ms behind after two minutes.
    explicit World(double ppm = 250.0) : ppm(ppm) {}

    std::unique_ptr<AlignedProgramCapture> Open(ce::audio::SideTasks::Run aside = nullptr) {
        if (!aside)
            aside = [](const std::function<void()>& task) { task(); };
        return std::make_unique<AlignedProgramCapture>(
            [this] { return std::make_unique<Capture>(*this); },
            AlignedProgramCapture::Surroundings{outputs, findOutput, outputDelay, std::move(aside)});
    }
    // One packet from every running capture and from the output.
    void Tick() {
        const int64_t stamp = kBegin + tick * 10 * kMs;
        const int64_t frame = tick * kFrames;
        if (outputPlays) {
            AudioPacket heard = Packet(stamp, frame, 1, soundPlays);
            if (otherProgramPlays)
                MixIn(heard, frame + 20 * kRate);
            outputs->Observe(0, heard);
        }
        if (secondOutputPlays)
            outputs->Observe(1, Packet(stamp, frame - kSecondOutputLate * kRate / kSecond, 1, soundPlays));
        for (Capture* capture : captures) {
            if (capture->running) {
                const double late = static_cast<double>(tick - capture->started_) * kFrames * ppm * 1e-6;
                capture->queue.push_back(Packet(stamp, frame - std::llround(late), capture->epoch_, soundPlays));
            }
        }
        ++tick;
    }

    static constexpr int64_t kSecondOutputLate = 8 * kMs;

    double ppm;
    bool outputPlays = true;
    bool otherProgramPlays = false;  // on the first output, half as loud
    bool secondOutputPlays = false;  // the same sound, that much later
    bool soundPlays = true;  // false: the program runs on, silent
    bool refuseStarts = false;
    int alive = 0;
    int64_t tick = 0;
    std::vector<Capture*> captures;
    std::function<void()> onFreshRead;  // while a fresh stream is read beside the late one
    std::function<void()> findOutput;
    std::optional<int64_t> outputDelay;
    std::shared_ptr<HeardOutputs> outputs = std::make_shared<HeardOutputs>();
};

// How far from the time a packet claims its samples were heard, as the output plays them.
double OffsetMs(const AudioPacket& packet) {
    const int64_t first = std::llround(static_cast<double>(static_cast<int64_t>(packet.qpcPosition) - kBegin) * kRate / kSecond);
    const size_t frames = packet.data.size() / sizeof(float);
    double bestError = 1e9;
    int best = 0;
    for (int shift = -96; shift <= 96; ++shift) {
        double error = 0.0;
        for (size_t frame = 0; frame < frames; ++frame) {
            float value = 0.0f;
            std::memcpy(&value, packet.data.data() + frame * sizeof(float), sizeof(value));
            const double difference = value - Sound(first + static_cast<int64_t>(frame) + shift);
            error += difference * difference;
        }
        if (error < bestError) {
            bestError = error;
            best = shift;
        }
    }
    return best * 1000.0 / kRate;
}

}  // namespace

TEST(AlignedProgramCaptureTest, RenewsAStreamBeforeItIsFarBehindWithoutAnyoneNoticing) {
    World world(100.0);  // four times the card this was found on
    world.outputs->SetRecordingStart(kBegin + 10 * kSecond);
    const auto capture = world.Open();
    capture->SetRequestedFormat(kRate, 1, 4);
    ASSERT_TRUE(capture->StartByName("game.exe", {}));
    AudioPacket packet;
    int64_t expected = 0;  // where the next packet has to begin, by its corrected time
    int starts = 0;
    int packets = 0;
    double worstMs = 0.0;
    for (int tick = 0; tick < 1000 * 100; ++tick) {
        world.Tick();
        while (capture->GetNextPacket(packet)) {
            if (packet.recordType == AudioPacketRecordType::EpochStart) {
                ++starts;
                EXPECT_EQ(packet.captureEpoch, 1u);
                continue;
            }
            ++packets;
            ASSERT_EQ(packet.captureEpoch, 1u) << "a renewal is not a new stream to the recording";
            ASSERT_EQ(packet.timestamp, static_cast<int64_t>(packet.qpcPosition) / kMs);
            const int64_t at = static_cast<int64_t>(packet.qpcPosition);
            const int64_t length = static_cast<int64_t>(packet.data.size() / 4) * kSecond / kRate;
            if (packets > 2000) {  // the drift is known by now
                // Nothing missing and nothing twice, also where a fresh stream takes over: a sample at most.
                ASSERT_LE(std::abs(at - expected), kSecond / kRate + 30) << "packet " << packets;
                if (packets % 10 == 0 || packet.data.size() != kFrames * sizeof(float)) {
                    worstMs = std::max(worstMs, std::abs(OffsetMs(packet)));
                }
            }
            expected = at + length;
        }
    }
    EXPECT_EQ(starts, 1);
    EXPECT_LE(worstMs, 0.3);
    EXPECT_EQ(world.alive, 1) << "late streams are ended";
    ASSERT_EQ(world.captures.size(), 1u);
    EXPECT_EQ(world.captures[0]->target, "game.exe");
    EXPECT_EQ(world.captures[0]->requestedChannels, 1);
    EXPECT_GE(capture->GetQueueOverrunPacketCount(), 9u) << "losses of ended streams still count";
}

// A second output joins in with the same sound, 8 ms later, and fits a little better because nothing else plays there.
// The late stream stays with the output it was found on, the fresh one is timed against the better one.
TEST(AlignedProgramCaptureTest, AFreshStreamTimedAgainstAnotherOutputTakesOverInPlace) {
    World world(100.0);  // 30 ms behind after five minutes
    world.outputs->SetRecordingStart(kBegin + 10 * kSecond);
    world.outputDelay = 30 * kMs;
    world.outputs->SetDelay(0, 30 * kMs);
    world.outputs->SetDelay(1, 30 * kMs + World::kSecondOutputLate);
    world.otherProgramPlays = true;
    const auto capture = world.Open();
    ASSERT_TRUE(capture->StartByName("game.exe", {}));
    AudioPacket packet;
    int64_t expected = 0;
    int packets = 0;
    double worstMs = 0.0;
    for (int tick = 0; tick < 34000; ++tick) {
        world.secondOutputPlays = tick >= 2000;
        world.Tick();
        while (capture->GetNextPacket(packet)) {
            if (packet.data.empty())
                continue;
            const int64_t at = static_cast<int64_t>(packet.qpcPosition);
            if (++packets > 20000) {  // the drift is known to a few samples by now
                ASSERT_LE(std::abs(at - expected), kSecond / kRate + 30) << "packet " << packets;
                if (packets % 10 == 0 || packet.data.size() != kFrames * sizeof(float))
                    worstMs = std::max(worstMs, std::abs(OffsetMs(packet)));
            }
            expected = at + static_cast<int64_t>(packet.data.size() / 4) * kSecond / kRate;
        }
    }
    ASSERT_EQ(world.captures.size(), 1u);
    EXPECT_GT(world.captures[0]->started_, 0) << "a fresh stream has taken over";
    EXPECT_LE(worstMs, 0.1);
}

TEST(AlignedProgramCaptureTest, WithoutAMatchingOutputEveryPacketPassesUnchanged) {
    World world(27.0);
    world.outputPlays = false;
    const auto capture = world.Open();
    ASSERT_TRUE(capture->StartByPID(4711));
    AudioPacket packet;
    int packets = 0;
    for (int tick = 0; tick < 3000; ++tick) {
        world.Tick();
        while (capture->GetNextPacket(packet)) {
            if (packet.data.empty())
                continue;
            EXPECT_EQ(packet.qpcPosition, packet.rawQpcPosition);
            ++packets;
        }
    }
    EXPECT_EQ(packets, 3000);
    EXPECT_EQ(world.captures[0]->target, "pid 4711");
}

TEST(AlignedProgramCaptureTest, AProgramNoOutputPlaysIsLookedForLessAndLess) {
    World world(0.0);
    int asked = 0;
    world.findOutput = [&] { ++asked; };
    const auto capture = world.Open();
    ASSERT_TRUE(capture->StartByName("game.exe", {}));
    AudioPacket packet;
    const auto play = [&](int seconds) {
        for (int tick = 0; tick < seconds * 100; ++tick) {
            world.Tick();
            while (capture->GetNextPacket(packet)) {
            }
        }
    };
    play(60);
    EXPECT_EQ(asked, 0) << "the output plays it";
    world.outputPlays = false;
    play(4);
    EXPECT_GE(asked, 1) << "gone to another one";
    play(296);
    EXPECT_GE(asked, 6);
    EXPECT_LE(asked, 12) << "five minutes of it";
    world.outputPlays = true;
    play(20);
    const int before = asked;
    world.outputPlays = false;
    play(4);
    EXPECT_GT(asked, before) << "gone once more: as fast as the first time";
}

TEST(AlignedProgramCaptureTest, AnOutputThatDeliversLaterIsPartOfTheCorrection) {
    // The recording makes up for 30 ms, as measured for the output the program began on. This one takes 38.
    World world(0.0);
    world.outputDelay = 30 * kMs;
    const auto offsetAfterASecond = [&] {
        const auto capture = world.Open();
        EXPECT_TRUE(capture->StartByName("game.exe", {}));
        AudioPacket packet;
        for (int tick = 0; tick < 200; ++tick) {
            world.Tick();
            while (capture->GetNextPacket(packet)) {
            }
        }
        return static_cast<double>(static_cast<int64_t>(packet.rawQpcPosition) - static_cast<int64_t>(packet.qpcPosition)) / kMs;
    };
    EXPECT_NEAR(offsetAfterASecond(), 0.0, 0.1) << "nothing is known about the output";
    world.outputs->SetDelay(0, 38 * kMs);
    EXPECT_NEAR(offsetAfterASecond(), 8.0, 0.1);
    world.outputs->SetDelay(0, 10 * kMs);
    EXPECT_NEAR(offsetAfterASecond(), -20.0, 0.1) << "and earlier than the one before";
    world.outputDelay.reset();
    EXPECT_NEAR(offsetAfterASecond(), 0.0, 0.1) << "the settings say how late it is, whatever the output";
}

TEST(AlignedProgramCaptureTest, WhatIsRecordedMovesTooSlowlyToBeHeard) {
    World world(0.0);
    const auto capture = world.Open();
    ASSERT_TRUE(capture->StartByName("game.exe", {}));
    world.outputs->SetRecordingStart(kBegin);
    AudioPacket packet;
    int64_t last = 0;
    for (int tick = 0; tick < 6000; ++tick) {
        world.Tick();
        // Ten milliseconds behind from the beginning: far more than a capture's start phase.
        for (AudioPacket& queued : world.captures[0]->queue) {
            if (!queued.data.empty() && queued.rawQpcPosition == queued.qpcPosition)
                queued.qpcPosition += 10 * kMs;
        }
        while (capture->GetNextPacket(packet)) {
            if (packet.data.empty())
                continue;
            const int64_t at = static_cast<int64_t>(packet.qpcPosition);
            if (last > 0) {
                ASSERT_LE(std::abs(at - last - 10 * kMs), 10 * kMs * ce::audio::StampCorrection::kSlewPerSecond + 1) << tick;
            }
            last = at;
        }
    }
    EXPECT_NEAR(static_cast<double>(last - (kBegin + 5999 * 10 * kMs)) / kMs, 0.0, 0.1);
}

// Session 20261219_192207: the next comparison was due a few milliseconds after the recording's start, so the first sound
// was recorded with the stream's start phase of 7 ms, and making up for that took half a minute.
TEST(AlignedProgramCaptureTest, TheFirstRecordedPacketIsCorrectedAlready) {
    World world(0.0);
    const auto capture = world.Open();
    ASSERT_TRUE(capture->StartByName("game.exe", {}));
    world.outputs->SetRecordingStart(kBegin + 95 * 10 * kMs);
    AudioPacket packet;
    int64_t expected = 0;
    int recorded = 0;
    for (int tick = 0; tick < 300; ++tick) {
        world.soundPlays = tick >= 76;  // nothing to compare when there is enough of both for the first time
        world.Tick();
        for (AudioPacket& queued : world.captures[0]->queue) {
            if (!queued.data.empty())
                queued.qpcPosition -= 7 * kMs;
        }
        while (capture->GetNextPacket(packet)) {
            if (packet.data.empty())
                continue;
            const int64_t at = static_cast<int64_t>(packet.qpcPosition);
            if (at + 10 * kMs > world.outputs->RecordingStart()) {
                EXPECT_NEAR(OffsetMs(packet), 0.0, 0.1) << "tick " << tick;
                if (++recorded > 1) {
                    EXPECT_LE(std::abs(at - expected), kSecond / kRate) << "tick " << tick;
                }
                EXPECT_FALSE(packet.stampStepHns != 0) << "tick " << tick;
            }
            expected = at + 10 * kMs;
        }
    }
    EXPECT_GT(recorded, 190);
}

// What is made up for in silence is a step, and says so: it is no hole in the sound.
TEST(AlignedProgramCaptureTest, AStepInSilenceSaysHowFarItWent) {
    World world(0.0);
    const auto capture = world.Open();
    ASSERT_TRUE(capture->StartByName("game.exe", {}));
    world.outputs->SetRecordingStart(kBegin);
    AudioPacket packet;
    int64_t stepped = 0;
    int64_t slewed = 0;
    int64_t last = 0;
    for (int tick = 0; tick < 400; ++tick) {
        world.soundPlays = tick < 300;
        world.Tick();
        for (AudioPacket& queued : world.captures[0]->queue) {
            if (!queued.data.empty())
                queued.qpcPosition -= 7 * kMs;
        }
        while (capture->GetNextPacket(packet)) {
            if (packet.data.empty())
                continue;
            const int64_t at = static_cast<int64_t>(packet.qpcPosition);
            if (last != 0) {
                (packet.stampStepHns != 0 ? stepped : slewed) += at - last - 10 * kMs;
                EXPECT_TRUE(packet.stampStepHns == 0 || packet.stampStepHns == last + 10 * kMs - at) << tick;
                EXPECT_TRUE(packet.stampStepHns == 0 || tick > 300) << tick;
            }
            last = at;
        }
    }
    EXPECT_NEAR(static_cast<double>(stepped + slewed) / kMs, 7.0, 0.1);
    EXPECT_GT(stepped, 6 * kMs);
}

TEST(AlignedProgramCaptureTest, CorrectionInSilenceChecksTheDirectionOfTheStep) {
    constexpr int64_t kRateHz = 48'000;
    constexpr int64_t kSlack = kRateHz * 5 / 1000;  // 5 ms
    // Moving 10 ms earlier (+10 ms step) explains a -10 ms seam (and small jitter), not a real +10 ms gap.
    EXPECT_TRUE(ce::audio::IsCorrectionInSilence(10 * kMs, -480, kRateHz, kSlack));
    EXPECT_FALSE(ce::audio::IsCorrectionInSilence(10 * kMs, 480, kRateHz, kSlack));
    EXPECT_FALSE(ce::audio::IsCorrectionInSilence(10 * kMs, 0, kRateHz, kSlack));
    // Moving 10 ms later (-10 ms step) explains a +10 ms seam, not a real -10 ms overlap.
    EXPECT_TRUE(ce::audio::IsCorrectionInSilence(-10 * kMs, 480, kRateHz, kSlack));
    EXPECT_FALSE(ce::audio::IsCorrectionInSilence(-10 * kMs, -480, kRateHz, kSlack));
    EXPECT_FALSE(ce::audio::IsCorrectionInSilence(0, 0, kRateHz, kSlack));
    EXPECT_FALSE(ce::audio::IsCorrectionInSilence(10 * kMs, -480, 0, kSlack));
}

TEST(AlignedProgramCaptureTest, AFreshStreamThatFailsLeavesTheLateOneAlone) {
    World world;
    const auto capture = world.Open();
    ASSERT_TRUE(capture->StartByName("game.exe", {}));
    AudioPacket packet;
    int packets = 0;
    size_t frames = 0;
    int64_t expected = 0;
    for (int tick = 0; tick < 40000; ++tick) {
        world.refuseStarts = tick < 20000;
        world.Tick();
        if (world.captures.size() > 1 && tick < 30000)
            world.captures[1]->broken = true;  // the first one that starts breaks, too
        while (capture->GetNextPacket(packet)) {
            if (packet.data.empty())
                continue;
            ++packets;
            const int64_t at = static_cast<int64_t>(packet.qpcPosition);
            if (packets > 2000) {  // the drift is known by now
                ASSERT_LE(std::abs(at - expected), kMs) << tick;
            }
            expected = at + static_cast<int64_t>(packet.data.size() / 4) * kSecond / kRate;
            frames += packet.data.size() / 4;
        }
        ASSERT_FALSE(capture->HasIntegrityFailure());
    }
    EXPECT_NEAR(static_cast<double>(frames) / kFrames, 40000.0, 12.0);
    EXPECT_LE(world.alive, 2);
}

TEST(AlignedProgramCaptureTest, StoppingKeepsOrDropsWhatIsPendingAndEndsEveryStream) {
    for (const bool discard : {false, true}) {
        World world;
        std::vector<std::function<void()>> waiting;
        const auto capture = world.Open([&](std::function<void()> task) { waiting.push_back(std::move(task)); });
        ASSERT_TRUE(capture->StartByName("game.exe", {}));
        AudioPacket packet;
        for (int tick = 0; tick < 14000; ++tick) {
            world.Tick();
            while (capture->GetNextPacket(packet)) {
            }
        }
        ASSERT_EQ(waiting.size(), 1u) << "a fresh stream was asked for and is still starting";
        for (int tick = 0; tick < 5; ++tick)
            world.Tick();
        EXPECT_TRUE(capture->IsCapturing());
        capture->Stop(discard);
        EXPECT_FALSE(capture->IsCapturing());
        EXPECT_EQ(capture->PendingPacketCount(), discard ? 0u : 5u);
        waiting[0]();  // it comes too late and must not start anything
        EXPECT_EQ(world.alive, 1);
        size_t read = 0;
        while (capture->GetNextPacket(packet))
            ++read;
        EXPECT_EQ(read, discard ? 0u : 5u);
        // The same object records again.
        ASSERT_TRUE(capture->StartByName("game.exe", {}));
        world.Tick();
        ASSERT_TRUE(capture->GetNextPacket(packet));
        EXPECT_EQ(packet.recordType, AudioPacketRecordType::EpochStart);
        ASSERT_TRUE(capture->GetNextPacket(packet));
        EXPECT_EQ(packet.qpcPosition, packet.rawQpcPosition) << "a new recording starts uncorrected";
    }
}

TEST(AlignedProgramCaptureTest, ARecordingCanEndInTheMiddleOfARenewal) {
    // The stop comes from another thread; here it comes between any two steps of a renewal.
    std::vector<int> stops{0};  // after that many reads of the fresh stream; 0: never, to count them
    for (size_t session = 0; session < stops.size(); ++session) {
        const int stopAfter = stops[session];
        World world;
        const auto capture = world.Open();
        ASSERT_TRUE(capture->StartByName("game.exe", {}));
        int reads = 0;
        bool stopped = false;
        world.onFreshRead = [&] {
            ++reads;
            if (stopAfter > 0 && reads >= stopAfter && !stopped) {
                stopped = true;
                capture->Stop(false);
            }
        };
        AudioPacket packet;
        int packets = 0;
        int64_t end = 0;  // of the sound passed on, by its corrected time
        const auto readAll = [&] {
            while (capture->GetNextPacket(packet)) {
                if (packet.data.empty())
                    continue;
                const int64_t at = static_cast<int64_t>(packet.qpcPosition);
                if (++packets > 2000) {
                    EXPECT_LE(std::abs(at - end), kMs) << "stop " << stopAfter << ", packet " << packets;
                }
                end = at + static_cast<int64_t>(packet.data.size() / 4) * kSecond / kRate;
            }
        };
        for (int tick = 0; tick < 16000 && !stopped; ++tick) {
            world.Tick();
            readAll();
        }
        readAll();
        if (stopAfter == 0) {
            ASSERT_GT(reads, 200);
            ASSERT_EQ(world.alive, 1) << "one renewal, completed";
            for (int at = 1; at < reads - 4; at += 211)
                stops.push_back(at);
            for (int at = reads - 4; at <= reads; ++at)
                stops.push_back(at);
            continue;
        }
        ASSERT_TRUE(stopped) << stopAfter;
        EXPECT_FALSE(capture->IsCapturing()) << stopAfter;
        EXPECT_LE(world.alive, 2) << stopAfter;
        for (const World::Capture* left : world.captures)
            EXPECT_FALSE(left->running) << stopAfter;
        // The late stream's last sound is heard up to 32 ms before the end; nothing before it may be missing.
        EXPECT_GE(end, kBegin + world.tick * 10 * kMs - 35 * kMs) << stopAfter;
    }
}

// A capture whose start takes as long as the test wants, on the thread that renews streams.
class SlowCapture final : public ProgramCapture {
public:
    struct Gate {
        std::mutex mutex;
        std::condition_variable changed;
        bool starting = false;
        bool released = false;
        int stops = 0;
        int alive = 0;
    };
    explicit SlowCapture(Gate& gate) : gate_(gate) {
        std::lock_guard<std::mutex> lock(gate_.mutex);
        ++gate_.alive;
    }
    ~SlowCapture() override {
        std::lock_guard<std::mutex> lock(gate_.mutex);
        --gate_.alive;
    }
    void SetRequestedFormat(int, int, uint32_t) override {}
    bool StartByPID(unsigned long) override {
        return false;
    }
    bool StartByName(const std::string&, const std::vector<WhitelistEntry>&) override {
        std::unique_lock<std::mutex> lock(gate_.mutex);
        gate_.starting = true;
        gate_.changed.notify_all();
        gate_.changed.wait(lock, [&] { return gate_.released; });
        return true;
    }
    void Stop(bool) override {
        std::lock_guard<std::mutex> lock(gate_.mutex);
        ++gate_.stops;
    }
    bool GetNextPacket(AudioPacket&) override {
        return false;
    }
    size_t PendingPacketCount() override {
        return 0;
    }
    bool IsCapturing() const override {
        return true;
    }
    uint64_t GetQueueOverrunPacketCount() const override {
        return 0;
    }
    uint64_t GetQueueOverrunFrameCount() const override {
        return 0;
    }
    bool HasIntegrityFailure() const override {
        return false;
    }
    uint32_t GetTransportStatus() const override {
        return 0;
    }

private:
    Gate& gate_;
};

TEST(AlignedProgramCaptureTest, AStreamStillStartingNeitherHoldsUpTheSoundNorOutlivesTheRecording) {
    World world;
    SlowCapture::Gate gate;
    int created = 0;
    auto capture = std::make_unique<AlignedProgramCapture>(
        [&]() -> std::unique_ptr<ProgramCapture> {
            if (created++ == 0)
                return std::make_unique<World::Capture>(world);
            return std::make_unique<SlowCapture>(gate);
        },
        AlignedProgramCapture::Surroundings{world.outputs, nullptr, std::nullopt, nullptr});
    ASSERT_TRUE(capture->StartByName("game.exe", {}));
    AudioPacket packet;
    int packets = 0;
    for (int tick = 0; tick < 14000; ++tick) {
        world.Tick();
        while (capture->GetNextPacket(packet))
            packets += packet.data.empty() ? 0 : 1;
    }
    {
        std::unique_lock<std::mutex> lock(gate.mutex);
        // The limit only keeps a failure from hanging the suite.
        ASSERT_TRUE(gate.changed.wait_for(lock, ce::test_support::kHangLimit, [&] { return gate.starting; }));
    }
    for (int tick = 0; tick < 100; ++tick) {  // it starts and starts; the late stream plays on
        world.Tick();
        while (capture->GetNextPacket(packet))
            packets += packet.data.empty() ? 0 : 1;
    }
    EXPECT_EQ(packets, 14100);
    std::thread stopper([&] { capture->Stop(true); });
    {
        std::lock_guard<std::mutex> lock(gate.mutex);
        gate.released = true;
        gate.changed.notify_all();
    }
    stopper.join();
    capture.reset();
    EXPECT_EQ(world.alive, 0);
    EXPECT_EQ(gate.alive, 0);
    EXPECT_GE(gate.stops, 1);
}
