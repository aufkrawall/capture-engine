#include "output_watch.h"

#include <algorithm>
#include <cmath>
#include <utility>

#include "mediaengine/engine/mediaengine.h"  // DLL_Log

namespace ce::audio {

OutputWatch::OutputWatch(AudioBackend& backend, SideTasks::Run runAside)
    : backend_(backend), aside_("CE audio outputs", std::move(runAside)) {}

OutputWatch::~OutputWatch() {
    Stop();
}

void OutputWatch::Start(const std::vector<std::string>& recorded, const std::vector<std::string>& played,
                        size_t firstStream, bool measure) {
    Stop();
    heard_->Clear();
    uint64_t recording = 0;
    auto stopping = std::make_shared<std::atomic<bool>>(false);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        recording = ++recording_;
        running_ = true;
        stopping_ = std::move(stopping);
        nextStream_ = firstStream;
        measure_ = measure;
        hears_.clear();
        delays_.clear();
    }
    if (played.empty()) {
        return;
    }
    // The same output can be meant by two names, and a program that follows the Windows default is heard by a source that
    // names the device.
    std::vector<std::string> names = recorded;
    std::vector<uint64_t> keys;
    keys.reserve(recorded.size() + played.size());
    for (const std::string& device : recorded) {
        keys.push_back(backend_.EndpointKey(device, true));
    }
    for (const std::string& device : played) {
        const uint64_t key = backend_.EndpointKey(device, true);
        if (std::find(names.begin(), names.end(), device) != names.end() ||
            (key != 0 && std::find(keys.begin(), keys.end(), key) != keys.end())) {
            continue;
        }
        names.push_back(device);
        keys.push_back(key);
        ListenTo(device, key, recording);
    }
}

void OutputWatch::ListenTo(const std::string& device, uint64_t endpointKey, uint64_t recording) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!running_ || recording != recording_) {
            return;
        }
        const auto hearsIt = [endpointKey](const auto& entry) { return entry.second == endpointKey; };
        if (endpointKey != 0 && std::any_of(hears_.begin(), hears_.end(), hearsIt)) {
            return;
        }
    }
    const std::shared_ptr<EndpointCapture> capture = backend_.CreateEndpointCapture();
    const bool listening = capture->Start(device, true);
    DLL_Log("[ProgramAudio] Output %s is %s to time the programs' own audio; it is not recorded",
            device.empty() ? "default" : device.c_str(), listening ? "listened to" : "not available");
    if (!listening) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto hearsIt = [endpointKey](const auto& entry) { return entry.second == endpointKey; };
        if (running_ && recording == recording_ &&
            (endpointKey == 0 || std::none_of(hears_.begin(), hears_.end(), hearsIt))) {
            hears_[nextStream_] = endpointKey;
            references_.push_back({nextStream_++, capture});
            return;
        }
    }
    capture->Stop(true);
}

void OutputWatch::Stop() {
    std::vector<Reference> references;
    std::shared_ptr<std::atomic<bool>> stopping;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        running_ = false;
        references.swap(references_);
        stopping = stopping_;
    }
    if (stopping) {
        stopping->store(true, std::memory_order_release);
    }
    for (const Reference& reference : references) {
        reference.capture->Stop(true);
    }
}

std::optional<int64_t> OutputWatch::DelayOf(uint64_t endpointKey) {
    uint64_t recording = 0;
    std::shared_ptr<std::atomic<bool>> stopping;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!measure_ || endpointKey == 0) {
            return std::nullopt;
        }
        const auto [entry, unknown] = delays_.try_emplace(endpointKey);
        if (!unknown || !running_) {
            return entry->second;
        }
        recording = recording_;
        stopping = stopping_;
    }
    aside_.Add([this, endpointKey, recording, stopping] {
        const double milliseconds = backend_.MeasureOutputDelayMs(endpointKey, *stopping);
        std::lock_guard<std::mutex> lock(mutex_);
        if (recording != recording_ || stopping->load(std::memory_order_acquire)) {
            return;
        }
        if (milliseconds > 0.0) {
            delays_[endpointKey] = std::llround(milliseconds * 10'000.0);
            DLL_Log("[ProgramAudio] An output heard in this recording delivers %.3f ms late (endpoint %016llx)", milliseconds,
                    static_cast<unsigned long long>(endpointKey));
        } else {
            DLL_Log("[ProgramAudio] How late endpoint %016llx delivers could not be measured; the delay known at the start "
                    "is used",
                    static_cast<unsigned long long>(endpointKey));
        }
    });
    std::lock_guard<std::mutex> lock(mutex_);
    const auto known = delays_.find(endpointKey);
    return known != delays_.end() ? known->second : std::nullopt;
}

std::optional<int64_t> OutputWatch::Observe(size_t stream, const AudioPacket& packet, std::optional<int64_t> fixed) {
    if (packet.endpointKey != 0) {
        std::lock_guard<std::mutex> lock(mutex_);
        hears_[stream] = packet.endpointKey;
    }
    const std::optional<int64_t> delay = fixed ? fixed : DelayOf(packet.endpointKey);
    heard_->Observe(stream, packet);
    if (packet.endpointKey != 0) {
        heard_->SetEndpoint(stream, packet.endpointKey);
        heard_->SetDelay(stream, delay);
    }
    return delay;
}

void OutputWatch::Collect() {
    std::vector<Reference> references;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        references = references_;
    }
    AudioPacket packet;
    for (const Reference& reference : references) {
        while (reference.capture->GetNextPacket(packet)) {
            Observe(reference.stream, packet, std::nullopt);
        }
    }
}

void OutputWatch::Find(const std::string& processName, uint32_t processId) {
    uint64_t recording = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!running_) {
            return;
        }
        recording = recording_;
    }
    aside_.Add([this, name = processName, processId, recording] {
        const std::vector<std::string> outputs = backend_.OutputsOfProgram(name, processId);
        DLL_Log("[ProgramAudio] %s: the volume mixer has it playing on %zu output(s)",
                name.empty() ? ("process " + std::to_string(processId)).c_str() : name.c_str(), outputs.size());
        for (const std::string& output : outputs) {
            ListenTo(output, backend_.EndpointKey(output, true), recording);
        }
    });
}

}  // namespace ce::audio
