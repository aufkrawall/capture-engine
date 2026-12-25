// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// Which outputs are listened to beside the recorded ones, and how late each of them delivers (output_watch.h). What that
// does to a recording is tested in test_audio_device_simulation.cpp.

#include <gtest/gtest.h>

#include <chrono>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "mediaengine/audio/output_watch.h"
#include "mediaengine/audio/side_tasks.h"
#include "tests/hang_limit.h"

namespace {

using ce::audio::AudioBackend;
using ce::audio::EndpointCapture;
using ce::audio::OutputWatch;
using ce::audio::ProgramCapture;
using ce::audio::SideTasks;

constexpr int64_t kMs = 10'000;

// Two outputs: "" follows the default, and every device has an id and a name.
class FakeBackend final : public AudioBackend {
public:
    class Capture final : public EndpointCapture {
    public:
        explicit Capture(FakeBackend& backend) : backend_(backend) {}
        ~Capture() override = default;
        Capture(const Capture&) = delete;
        Capture& operator=(const Capture&) = delete;
        bool Start(const std::string& deviceId, bool) override {
            std::unique_lock<std::mutex> lock(backend_.mutex);
            backend_.opened.push_back(deviceId);
            backend_.changed.notify_all();
            backend_.changed.wait(lock, [&] { return !backend_.held; });
            if (backend_.failNextStart) {
                backend_.failNextStart = false;
                return false;
            }
            return true;
        }
        void Stop(bool) override {
            std::lock_guard<std::mutex> lock(backend_.mutex);
            ++backend_.closed;
            backend_.changed.notify_all();
        }
        bool GetNextPacket(AudioPacket&) override {
            return false;
        }
        size_t PendingPacketCount() override {
            return 0;
        }
        bool HasLiveDevice() const override {
            return true;
        }
        uint32_t GetDeviceUnavailableEpisodes() const override {
            return 0;
        }

    private:
        FakeBackend& backend_;
    };

    std::unique_ptr<EndpointCapture> CreateEndpointCapture() override {
        return std::make_unique<Capture>(*this);
    }
    std::unique_ptr<ProgramCapture> CreateProgramCapture(const std::wstring&) override {
        return nullptr;
    }
    bool ProbeMixFormat(const std::string&, bool, AudioPacket*) override {
        return false;
    }
    std::string EndpointName(const std::string&, bool) override {
        return {};
    }
    uint64_t EndpointKey(const std::string& deviceId, bool) override {
        const std::map<std::string, uint64_t> keys{{"", 1}, {"Speakers", 1}, {"{speakers}", 1}, {"{headset}", 2}};
        const auto found = keys.find(deviceId);
        return found != keys.end() ? found->second : 0;
    }
    std::vector<std::string> OutputsOfProgram(const std::string&, uint32_t) override {
        return playsOn;
    }
    double MeasureOutputDelayMs(uint64_t endpointKey, const std::atomic<bool>&) override {
        asked.push_back(endpointKey);
        return endpointKey == 2 ? 38.5 : -1.0;
    }
    int64_t NowQpc100ns() const override {
        return 1;
    }

    std::vector<std::string> playsOn;
    std::vector<uint64_t> asked;
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<std::string> opened;  // guarded by mutex
    int closed = 0;                   // guarded by mutex
    bool held = false;                // guarded by mutex: opening a device does not return
    bool failNextStart = false;       // guarded by mutex: the next reference open fails
};

SideTasks::Run AtOnce() {
    return [](const std::function<void()>& task) { task(); };
}

AudioPacket From(uint64_t endpointKey) {
    AudioPacket packet;
    packet.endpointKey = endpointKey;
    return packet;
}

TEST(OutputWatchTest, ListensToWhatTheProgramsPlayOnUnlessItIsRecordedUnderAnyName) {
    FakeBackend backend;
    OutputWatch watch(backend, AtOnce());
    watch.Start({"Speakers"}, {"", "{headset}", "{headset}", ""}, 2, true);
    EXPECT_EQ(backend.opened, (std::vector<std::string>{"{headset}"}));
    watch.Start({"Speakers"}, {}, 1, true);
    EXPECT_EQ(backend.opened.size(), 1u) << "no program, no reference";
    watch.Start({}, {"", "{speakers}"}, 1, true);
    EXPECT_EQ(backend.opened.size(), 2u) << "one output by two names";
}

TEST(OutputWatchTest, AnOutputAProgramMovesToIsListenedToOnce) {
    FakeBackend backend;
    OutputWatch watch(backend, AtOnce());
    watch.Start({""}, {""}, 2, true);
    EXPECT_TRUE(backend.opened.empty());
    watch.Observe(0, From(1), std::nullopt);
    backend.playsOn = {"{speakers}"};
    watch.Find("game.exe", 0);
    EXPECT_TRUE(backend.opened.empty()) << "heard already; the program is only quiet, or louder sound covers it";
    backend.playsOn = {"{speakers}", "{headset}"};
    watch.Find("game.exe", 0);
    watch.Find("game.exe", 0);
    EXPECT_EQ(backend.opened, (std::vector<std::string>{"{headset}"}));
    // The recorded source follows the Windows default to the headset: nobody hears the speakers any more.
    watch.Observe(0, From(2), std::nullopt);
    watch.Find("game.exe", 0);
    EXPECT_EQ(backend.opened, (std::vector<std::string>{"{headset}", "{speakers}"}));
    watch.Stop();
    EXPECT_EQ(backend.closed, 2);
    watch.Find("game.exe", 0);
    EXPECT_EQ(backend.opened.size(), 2u) << "the recording is over";
}

TEST(OutputWatchTest, EveryOutputsDelayIsAskedForOnce) {
    FakeBackend backend;
    OutputWatch watch(backend, AtOnce());
    watch.Start({""}, {}, 1, true);
    EXPECT_EQ(watch.Observe(0, From(2), std::nullopt), std::optional<int64_t>(385 * kMs / 10));
    EXPECT_EQ(watch.Heard()->DelayOf(0), std::optional<int64_t>(385 * kMs / 10));
    EXPECT_EQ(watch.Observe(0, From(1), std::nullopt), std::nullopt) << "it cannot be measured";
    EXPECT_EQ(watch.Heard()->DelayOf(0), std::nullopt);
    watch.Observe(0, From(1), std::nullopt);
    watch.Observe(0, From(2), std::nullopt);
    EXPECT_EQ(backend.asked, (std::vector<uint64_t>{2, 1}));
    EXPECT_EQ(watch.Observe(0, From(2), 50 * kMs), std::optional<int64_t>(50 * kMs)) << "the settings name it";

    watch.Start({""}, {}, 1, false);
    EXPECT_EQ(watch.Observe(0, From(2), std::nullopt), std::nullopt);
    EXPECT_EQ(backend.asked.size(), 2u) << "measuring is switched off";
}

TEST(OutputWatchTest, AFailedOpenCanBeRetriedAndRestartClosesPreviousReferences) {
    FakeBackend backend;
    OutputWatch watch(backend, AtOnce());
    backend.failNextStart = true;
    watch.Start({""}, {"{headset}"}, 1, false);
    EXPECT_EQ(backend.opened, (std::vector<std::string>{"{headset}"}));
    backend.playsOn = {"{headset}"};
    watch.Find("game.exe", 0);
    EXPECT_EQ(backend.opened.size(), 2u) << "a failed open must not block retrying that endpoint";
    EXPECT_EQ(backend.closed, 0);
    watch.Start({""}, {}, 1, false);
    EXPECT_EQ(backend.closed, 1) << "restarting without Stop closes the previous recording's references";
}

TEST(OutputWatchTest, AnOutputStillBeingOpenedDoesNotOutliveTheRecording) {
    FakeBackend backend;
    OutputWatch watch(backend);  // on a thread, as in a recording
    watch.Start({""}, {}, 1, false);
    backend.held = true;
    backend.playsOn = {"{headset}"};
    watch.Find("game.exe", 0);
    {
        std::unique_lock<std::mutex> lock(backend.mutex);
        // The limit only keeps a failure from hanging the suite.
        ASSERT_TRUE(backend.changed.wait_for(lock, ce::test_support::kHangLimit,
                                             [&] { return !backend.opened.empty(); }));
    }
    watch.Stop();  // returns although the device is still being opened
    std::unique_lock<std::mutex> lock(backend.mutex);
    EXPECT_EQ(backend.closed, 0);
    backend.held = false;
    backend.changed.notify_all();
    EXPECT_TRUE(backend.changed.wait_for(lock, ce::test_support::kHangLimit, [&] { return backend.closed == 1; }));
}

TEST(SideTasksTest, RunsWhatIsAddedInOrderAndAgainAfterARest) {
    std::vector<int> done;
    std::thread::id worker;
    SideTasks tasks("CE test tasks");
    for (int round = 0; round < 3; ++round) {
        for (int task = 0; task < 4; ++task) {
            tasks.Add([&done, &worker, value = round * 4 + task] {
                done.push_back(value);
                worker = std::this_thread::get_id();
            });
        }
        tasks.Finish();
        EXPECT_EQ(done.size(), static_cast<size_t>(round + 1) * 4);
    }
    for (size_t index = 0; index < done.size(); ++index)
        EXPECT_EQ(done[index], static_cast<int>(index));
    EXPECT_NE(worker, std::this_thread::get_id());
}

}  // namespace
