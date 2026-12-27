// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// Runs the media engine's real audio path - routing, ingest, timeline placement, drift correction, mixing, encoding -
// against simulated sound cards and microphones on a simulated clock, single-threaded and without waiting.
//
// Every device plays a time code: a ramp whose value is the moment the sample was captured (modulo one second). Reading
// a recorded sample therefore tells which moment it holds, so a shift, a cut, an inserted gap, a fade or a click is
// visible at the sample it happens. A device can be given one channel of the stereo pair, which keeps two devices apart
// after they were mixed into one track.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "mediaengine/audio/audio_backend.h"
#include "mediaengine/engine/mediaengine_audio_state.h"

namespace ce::audio_sim {

constexpr int kRate = 48000;               // of every recorded track
constexpr int64_t kSecond = 10'000'000;    // the engine's 100-ns units
constexpr int64_t kMs = kSecond / 1000;
constexpr int64_t kBoot = 1000 * kSecond;  // the clock's value when a simulation begins

constexpr double kCodeSpan = 0.8;

// The time code of a moment, and how far apart two codes are in samples.
inline float TimeCode(double seconds) {
    return static_cast<float>(kCodeSpan * (seconds - std::floor(seconds) - 0.5));
}

struct Device {
    std::string id;
    bool input = false;
    int rate = 48000;
    int channels = 2;
    int periodFrames = 480;
    double clockPpm = 0.0;        // how much faster than real time its sample clock runs
    int64_t phase = 0;            // when its first packet begins after the clock's start
    int64_t deliveryDelay = kMs;  // from a packet's last sample to its arrival
    int onlyChannel = -1;         // -1: the code on every channel
    // Whether an output renders at that moment; an idle output delivers no loopback packets at all.
    std::function<bool(int64_t)> playing = [](int64_t) { return true; };
    // Whether a packet of that moment never arrives although the device plays it.
    std::function<bool(int64_t)> lost = [](int64_t) { return false; };
    // Whether the device is connected at that moment.
    std::function<bool(int64_t)> connected = [](int64_t) { return true; };
    // Whether the device delivers silence at that moment, as a muted microphone does.
    std::function<bool(int64_t)> muted = [](int64_t) { return false; };
    // Of a program: how late its sound is in a capture of it that has just begun.
    int64_t captureLag = 0;
    // How long before the moment a stream holds it in the sound was played, as a loopback delivers it: every output's own
    // delay, which the engine finds out with MeasureOutputDelayMs. Of a program: of the output it plays on at that moment.
    std::function<int64_t(int64_t)> delay = [](int64_t) { return int64_t{0}; };
    bool measurable = true;
};

class Machine;

// One capture stream on a simulated device, with the records and the order the WASAPI worker produces.
class Capture final : public ce::audio::EndpointCapture {
public:
    explicit Capture(Machine& machine, bool program = false);
    ~Capture() override;
    Capture(const Capture&) = delete;
    Capture& operator=(const Capture&) = delete;

    bool Start(const std::string& deviceId, bool isLoopback) override;
    bool Begin(const std::string& deviceId, bool isLoopback) {
        requested_ = deviceId;
        loopback_ = isLoopback;
        running_ = true;
        Service();
        if (!active_)
            ++episodes_;
        return true;
    }
    void Stop(bool discardPendingPackets) override {
        running_ = false;
        if (discardPendingPackets)
            queue_.clear();
    }
    bool GetNextPacket(AudioPacket& packet) override {
        if (queue_.empty()) {
            NoteEmpty();
            return false;
        }
        packet = std::move(queue_.front());
        queue_.pop_front();
        return true;
    }
    size_t PendingPacketCount() override {
        return queue_.size();
    }
    bool HasLiveDevice() const override {
        return active_ != nullptr;
    }
    uint32_t GetDeviceUnavailableEpisodes() const override {
        return episodes_;
    }

    void Service();

private:
    void NoteEmpty();
    AudioPacket Packet(const Device& device, int64_t firstFrame) const;
    void ServiceProgram();

    Machine& machine_;
    bool program_ = false;
    std::string requested_;
    bool loopback_ = false;
    bool running_ = false;
    const Device* active_ = nullptr;
    int64_t nextFrame_ = 0;
    int64_t nextTick_ = 0;
    uint64_t epoch_ = 0;
    uint32_t episodes_ = 0;
    std::deque<AudioPacket> queue_;
};

// What one program plays: a device of its own with the clock of the output it plays on, heard through process loopback.
// Windows hands out a packet every 10 ms of the system clock and stamps it with that moment. Inside is whatever the
// sound card rendered next, so the sound of a fast card comes later and later, and a slow card leaves a tick empty
// whenever it has fallen a packet behind (as recorded 2026-12-18: 27 ppm over 18 minutes, 57 ms after half an hour).
class Program final : public ce::audio::ProgramCapture {
public:
    explicit Program(Machine& machine) : capture_(machine, true) {}
    void SetRequestedFormat(int, int, uint32_t) override {}
    bool StartByPID(unsigned long) override {
        return false;
    }
    bool StartByName(const std::string& processName, const std::vector<WhitelistEntry>&) override {
        return capture_.Begin(processName, true);
    }
    void Stop(bool discardPendingPackets) override {
        capture_.Stop(discardPendingPackets);
    }
    bool GetNextPacket(AudioPacket& packet) override {
        return capture_.GetNextPacket(packet);
    }
    size_t PendingPacketCount() override {
        return capture_.PendingPacketCount();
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

    Capture capture_;
};

class Machine final : public ce::audio::AudioBackend {
public:
    std::unique_ptr<ce::audio::ProgramCapture> CreateProgramCapture(const std::wstring&) override {
        ++programCaptures_;
        return std::make_unique<Program>(*this);
    }
    std::unique_ptr<ce::audio::EndpointCapture> CreateEndpointCapture() override {
        return std::make_unique<Capture>(*this);
    }
    bool ProbeMixFormat(const std::string& deviceId, bool isLoopback, AudioPacket* format) override {
        const Device* device = Resolve(deviceId, isLoopback);
        if (!device)
            device = Resolve("", isLoopback);
        if (!device)
            return false;
        *format = {};
        format->channels = device->channels;
        format->sampleRate = device->rate;
        format->bitsPerSample = 32;
        format->isFloat = true;
        return true;
    }
    std::string EndpointName(const std::string& deviceId, bool isLoopback) override {
        const Device* device = Resolve(deviceId, isLoopback);
        return device ? device->id : std::string();
    }
    int64_t NowQpc100ns() const override {
        return now_;
    }
    static uint64_t KeyOf(const std::string& id) {
        return AudioEndpointKey(std::wstring(id.begin(), id.end()));
    }
    uint64_t EndpointKey(const std::string& deviceId, bool isLoopback) override {
        const Device* device = Resolve(deviceId, isLoopback);
        return device ? KeyOf(device->id) : 0;
    }
    std::vector<std::string> OutputsOfProgram(const std::string& processName, uint32_t) override {
        ++outputsAskedFor;
        return outputsOf ? outputsOf(processName) : std::vector<std::string>{};
    }
    double MeasureOutputDelayMs(uint64_t endpointKey, const std::atomic<bool>&) override {
        for (const auto& device : devices_) {
            if (KeyOf(device->id) == endpointKey) {
                measured.push_back(device->id);
                return device->measurable ? static_cast<double>(device->delay(now_)) / kMs : -1.0;
            }
        }
        return -1.0;
    }
    std::function<std::vector<std::string>(const std::string&)> outputsOf;  // where a program plays now
    int outputsAskedFor = 0;
    std::vector<std::string> measured;  // the outputs whose delay was asked for
    std::vector<std::string> refused;   // devices whose capture cannot even be started
    bool announcesReconnects = true;    // false: a device that comes back delivers sound without a record of the change
    std::function<void()> whenFoundEmpty;  // runs once, right after a capture told the engine that it has nothing

    Device& Add(Device device) {
        devices_.push_back(std::make_unique<Device>(std::move(device)));
        return *devices_.back();
    }
    void SetDefault(bool loopback, const std::string& id) {
        defaults_[loopback] = id;
    }
    // A device called like a program is one program's sound, which no endpoint stands for.
    const Device* Resolve(const std::string& id, bool loopback, bool program = false) const {
        const auto preset = defaults_.find(loopback);
        const std::string& wanted = !id.empty() || preset == defaults_.end() ? id : preset->second;
        for (const auto& device : devices_) {
            if (device->id.ends_with(".exe") == program && device->input != loopback && device->connected(now_) && (wanted.empty() || device->id == wanted))
                return device.get();
        }
        return nullptr;
    }
    void Attach(Capture* capture) {
        captures_.push_back(capture);
    }
    void Detach(Capture* capture) {
        std::erase(captures_, capture);
    }
    // How many captures of programs there have been, and how many of any kind are running now.
    int ProgramCaptures() const {
        return programCaptures_;
    }
    size_t Captures() const {
        return captures_.size();
    }
    void AdvanceTo(int64_t now) {
        now_ = now;
        for (Capture* capture : captures_)
            capture->Service();
    }

private:
    int64_t now_ = kBoot;
    std::vector<std::unique_ptr<Device>> devices_;
    std::map<bool, std::string> defaults_;
    std::vector<Capture*> captures_;
    int programCaptures_ = 0;
};

inline Capture::Capture(Machine& machine, bool program) : machine_(machine), program_(program) {
    machine_.Attach(this);
}
inline Capture::~Capture() {
    machine_.Detach(this);
}

inline bool Capture::Start(const std::string& deviceId, bool isLoopback) {
    return std::ranges::find(machine_.refused, deviceId) == machine_.refused.end() && Begin(deviceId, isLoopback);
}

inline void Capture::NoteEmpty() {
    if (machine_.whenFoundEmpty)
        std::exchange(machine_.whenFoundEmpty, nullptr)();
}

inline double FrameTime(const Device& device, int64_t frame) {
    return static_cast<double>(device.phase) / kSecond +
           static_cast<double>(frame) / (device.rate * (1.0 + device.clockPpm * 1e-6));
}

inline AudioPacket Capture::Packet(const Device& device, int64_t firstFrame) const {
    AudioPacket packet;
    packet.channels = device.channels;
    packet.sampleRate = device.rate;
    packet.bitsPerSample = packet.validBitsPerSample = 32;
    packet.blockAlign = device.channels * 4;
    packet.isFloat = true;
    packet.devicePosition = static_cast<uint64_t>(firstFrame);
    packet.qpcPosition = static_cast<uint64_t>(kBoot + std::llround(FrameTime(device, firstFrame) * kSecond));
    packet.rawQpcPosition = packet.qpcPosition;
    packet.timestamp = static_cast<int64_t>(packet.qpcPosition / kMs);
    packet.captureEpoch = epoch_;
    if (!program_)
        packet.endpointKey = Machine::KeyOf(device.id);
    std::vector<float> samples(static_cast<size_t>(device.periodFrames) * device.channels, 0.0f);
    for (int frame = 0; frame < device.periodFrames; ++frame) {
        const double stamped = FrameTime(device, firstFrame + frame);
        const double time = stamped - static_cast<double>(device.delay(kBoot + std::llround(stamped * kSecond))) / kSecond;
        const float code = device.muted(kBoot + std::llround(time * kSecond)) ? 0.0f : TimeCode(time);
        for (int channel = 0; channel < device.channels; ++channel) {
            if (device.onlyChannel < 0 || device.onlyChannel == channel)
                samples[static_cast<size_t>(frame) * device.channels + channel] = code;
        }
    }
    packet.data.resize(samples.size() * sizeof(float));
    std::memcpy(packet.data.data(), samples.data(), packet.data.size());
    return packet;
}

inline void Capture::Service() {
    if (!running_)
        return;
    const int64_t now = machine_.NowQpc100ns();
    const Device* device = machine_.Resolve(requested_, loopback_, program_);
    if (device != active_) {
        if (!device && active_)
            ++episodes_;
        active_ = device;
        if (active_) {
            ++epoch_;
            AudioPacket start;
            start.recordType = AudioPacketRecordType::EpochStart;
            start.captureEpoch = epoch_;
            start.endpointKey = program_ ? 0 : Machine::KeyOf(active_->id);
            if (epoch_ == 1 || machine_.announcesReconnects)
                queue_.push_back(std::move(start));
            // The stream hears the device from now on.
            const double since = static_cast<double>(now - kBoot - active_->phase) / kSecond;
            const double rate = active_->rate * (1.0 + active_->clockPpm * 1e-6);
            nextFrame_ = std::max<int64_t>(0, static_cast<int64_t>(std::ceil(since * rate)));
            nextFrame_ += (active_->periodFrames - nextFrame_ % active_->periodFrames) % active_->periodFrames;
            nextTick_ = kBoot + std::llround(FrameTime(*active_, nextFrame_) * kSecond) + active_->captureLag;
        }
    }
    if (program_) {
        ServiceProgram();
        return;
    }
    while (active_) {
        const int64_t end = nextFrame_ + active_->periodFrames;
        const int64_t begins = kBoot + std::llround(FrameTime(*active_, nextFrame_) * kSecond);
        const int64_t arrives = kBoot + std::llround(FrameTime(*active_, end) * kSecond) + active_->deliveryDelay;
        if (arrives > now)
            return;
        if ((!loopback_ || active_->playing(begins)) && !active_->lost(begins))
            queue_.push_back(Packet(*active_, nextFrame_));
        nextFrame_ = end;
    }
}

inline void Capture::ServiceProgram() {
    while (active_) {
        const int64_t end = nextFrame_ + active_->periodFrames;
        const int64_t tickEnds = nextTick_ + kSecond * active_->periodFrames / active_->rate;
        if (tickEnds + active_->deliveryDelay > machine_.NowQpc100ns())
            return;
        const int64_t rendered = kBoot + std::llround(FrameTime(*active_, end) * kSecond);
        if (rendered <= tickEnds + kMs) {
            const int64_t begins = kBoot + std::llround(FrameTime(*active_, nextFrame_) * kSecond);
            if (active_->playing(begins) && !active_->lost(begins)) {
                AudioPacket packet = Packet(*active_, nextFrame_);
                packet.qpcPosition = packet.rawQpcPosition = static_cast<uint64_t>(nextTick_);
                packet.timestamp = nextTick_ / kMs;
                queue_.push_back(std::move(packet));
            }
            nextFrame_ = end;
        }
        nextTick_ = tickEnds;
    }
}

inline AudioConfig Source(AudioConfig::SourceType type, const std::string& device, std::vector<int> tracks,
                          float latencyMs = 0.0f) {
    AudioConfig source;
    source.enabled = true;
    source.sourceType = type;
    source.device = device;
    source.tracks = std::move(tracks);
    source.codec = "pcm";
    source.bitDepth = "32";
    source.sampleRate = "48000";
    source.captureLatencyMs = latencyMs;
    return source;
}
inline AudioConfig Output(const std::string& device, std::vector<int> tracks, float latencyMs = 0.0f) {
    return Source(AudioConfig::SystemAudio, device, std::move(tracks), latencyMs);
}
inline AudioConfig Input(const std::string& device, std::vector<int> tracks, float latencyMs = 0.0f) {
    return Source(AudioConfig::Microphone, device, std::move(tracks), latencyMs);
}
inline AudioConfig Game(const std::string& program, std::vector<int> tracks, float latencyMs = 0.0f) {
    AudioConfig source = Source(AudioConfig::AppAudio, "", std::move(tracks), latencyMs);
    source.processName = program;
    return source;
}

}  // namespace ce::audio_sim

// The engine's audio path without a video encoder or worker threads (friend of MediaEngine).
struct MediaEngineAudioTestAccess {
    using Machine = ce::audio_sim::Machine;

    // `constantFrameRate` false: the pull policy of variable-frame-rate and audio-only recordings.
    MediaEngineAudioTestAccess(std::unique_ptr<Machine> devices, std::vector<AudioConfig> sources,
                               bool constantFrameRate = true)
        : machine(*devices) {
        instance.audioBackend = std::move(devices);
        instance.runAudioAside = [](const std::function<void()>& task) { task(); };
        engine = std::make_unique<MediaEngine>(instance);
        engine->qpcFreq = ce::audio_sim::kSecond;
        engine->config.audioSources = std::move(sources);
        engine->config.video.useVFR = !constantFrameRate;
        engine->config.video.fps = 60;
        engine->trackAudioFormats = engine->ResolveTrackAudioFormats(engine->config);
        for (const auto& [track, encoder] : engine->BuildAudioSources(
                 engine->config, [this](AVPacket* packet) { Collect(packet); })) {
            encoder->SetStreamIndex(track);
        }
        engine->recording = true;
        engine->audioSyncPending = true;
        engine->AudioLoopInit(loop);
        engine->StartAudioCaptures();
    }
    ~MediaEngineAudioTestAccess() {
        engine->recording = false;
    }

    // Runs the devices before the first video frame, while the engine only listens.
    void Preroll(int64_t duration) {
        Run(duration, false);
    }

    // Commits the first video frame, whose content is `age` old.
    void Start(int64_t age = 0) {
        start = machine.NowQpc100ns() - age;
        opened = machine.NowQpc100ns();
        engine->SyncAudioToFirstVideoFrame(start / ce::audio_sim::kMs, start);
    }

    // Records for `duration`, pulling audio with every video frame.
    void Record(int64_t duration) {
        Run(duration, true);
    }

    // The devices go on while no video frame comes out of the encoder.
    void Stall(int64_t duration) {
        Run(duration, false);
    }

    // Ends the recording at the last pulled frame and returns the length every track must have.
    int64_t Finish() {
        const int64_t endUs = (machine.NowQpc100ns() - opened) / 10;
        const int64_t samples = ce::audio::ComputeDurationUsToSamples(endUs, ce::audio_sim::kRate);
        RequestStopDrain();
        AwaitStopDrain();
        for (auto& source : engine->audioSources)
            source.sharedEncoderPtr->SetRecordingEndUs(endUs);
        engine->audioFinalizingCfrStop = true;
        for (int pass = 0; pass < 16; ++pass)
            engine->PullAndEncodeAudio(endUs, true);
        engine->recording = false;
        for (auto& source : engine->audioSources) {
            if (source.encoder)
                source.encoder->Stop();
        }
        return samples;
    }

    // The engine's stop protocol (StopCaptureSourcesAndDrainAudioLoop), with this thread as the audio worker.
    void RequestStopDrain() {
        engine->StopAudioCaptureSources(false);
        engine->audioStopDrainComplete = false;
        engine->audioStopDrainRequested = true;
    }
    void AwaitStopDrain() {
        while (!engine->audioStopDrainComplete)
            engine->AudioLoopIteration(loop);
        engine->audioStopDrainRequested = false;
    }
    void ServeAudioLoopOnce() {
        engine->AudioLoopIteration(loop);
    }
    // What the captures and the engine's hand-over queues still hold.
    size_t Pending() const {
        return engine->CountUndeliveredRecords(loop);
    }

    // One recorded track, interleaved stereo or as many channels as the track has.
    const std::vector<float>& Track(int track) {
        return tracks[track];
    }
    int Channels(int track) const {
        return engine->GetTrackAudioFormat(track).channels;
    }
    const MediaEngine::AudioSource& EngineSource(size_t index) const {
        return engine->audioSources[index];
    }
    size_t EngineSourceCount() const {
        return engine->audioSources.size();
    }

    // How much of its shortest track an engine that runs by itself has recorded, in samples.
    static int64_t Recorded(MediaEngine& engine) {
        std::lock_guard<std::mutex> lock(engine.audioCursorSyncMutex);
        int64_t shortest = engine.trackTimelineSamples.empty() ? 0 : std::numeric_limits<int64_t>::max();
        for (const auto& [track, samples] : engine.trackTimelineSamples)
            shortest = std::min(shortest, samples);
        return shortest;
    }

    // The position on the recorded timeline, in samples, of something captured at `moment`.
    double PositionOf(int64_t moment) const {
        return static_cast<double>(moment - start) / ce::audio_sim::kSecond * ce::audio_sim::kRate;
    }

    Machine& machine;
    MediaEngineInstance instance;
    std::unique_ptr<MediaEngine> engine;
    int64_t start = 0;
    int64_t opened = 0;

private:
    void Run(int64_t duration, bool pull) {
        constexpr int64_t kFrame = ce::audio_sim::kSecond / 60;
        const int64_t end = machine.NowQpc100ns() + duration;
        while (machine.NowQpc100ns() < end) {
            machine.AdvanceTo(std::min(end, machine.NowQpc100ns() + kFrame));
            Pump();
            if (pull)
                engine->PullAndEncodeAudio((machine.NowQpc100ns() - opened) / 10);
            Pump();
        }
    }
    void Pump() {
        // Every round polls each source once; stop when nothing is consumed any more (a gate or an epoch hand-over).
        for (size_t idle = 0; idle < 2;) {
            const size_t before = Pending();
            engine->AudioLoopIteration(loop);
            idle = Pending() < before ? 0 : idle + 1;
        }
    }
    void Collect(const AVPacket* packet) {
        auto& samples = tracks[packet->stream_index];
        const size_t offset = samples.size();
        samples.resize(offset + static_cast<size_t>(packet->size) / sizeof(float));
        std::memcpy(samples.data() + offset, packet->data, static_cast<size_t>(packet->size));
    }

    AudioLoopState loop;
    std::map<int, std::vector<float>> tracks;
};
