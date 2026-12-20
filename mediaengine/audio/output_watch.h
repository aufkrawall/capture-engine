#pragma once

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "audio_backend.h"
#include "program_delay.h"
#include "side_tasks.h"

namespace ce::audio {

// The outputs of the machine while a recording runs: what they play, and how late each of them delivers it.
//
// A program is timed against the output that plays it (program_delay.h). An output that nobody records is listened to for
// this alone; nothing of it reaches the file. Outputs change during a recording: Windows moves everything to the headset
// that was just plugged in, or somebody sends the game to other speakers in the volume mixer. A program heard on none of
// the outputs is therefore looked up, and the output it plays on now is listened to from then on.
//
// Every output hands out its sound after a delay of its own. The picture waits for the longest one known when the
// recording starts; for an output that only comes into play later the delay is asked for here, so that its sound can be
// placed as much earlier or later as it differs. An output this session has not seen yet is measured for it, with the
// near-inaudible marker of audio_latency_probe.h.
class OutputWatch {
public:
    explicit OutputWatch(AudioBackend& backend, SideTasks::Run runAside = nullptr);
    ~OutputWatch();
    OutputWatch(const OutputWatch&) = delete;
    OutputWatch& operator=(const OutputWatch&) = delete;

    // With a recording. `recorded`: the device texts of the outputs it records, which come through Observe(); `played`:
    // of those the recorded programs play on. Numbers from `firstStream` on are used for the ones listened to here.
    // `measure`: whether delays may be asked for; otherwise none is known.
    void Start(const std::vector<std::string>& recorded, const std::vector<std::string>& played, size_t firstStream,
               bool measure);
    // Any thread. Waits for no task; what is still being opened is closed again.
    void Stop();

    // The rest is for the thread that reads the sound.

    // A record of the recorded output `stream`, with the time stamp Windows gave it. Returns how late that output delivers
    // in 100-ns units: `fixed` when the settings say so, otherwise what is known about the device it hears now.
    std::optional<int64_t> Observe(size_t stream, const AudioPacket& packet, std::optional<int64_t> fixed);
    // Reads the outputs listened to here.
    void Collect();
    // The program plays, but on none of the outputs heard.
    void Find(const std::string& processName, uint32_t processId);

    const std::shared_ptr<HeardOutputs>& Heard() const {
        return heard_;
    }

private:
    struct Reference {
        size_t stream = 0;
        std::shared_ptr<EndpointCapture> capture;
    };

    std::optional<int64_t> DelayOf(uint64_t endpointKey);
    void ListenTo(const std::string& device, uint64_t endpointKey, uint64_t recording);

    AudioBackend& backend_;
    const std::shared_ptr<HeardOutputs> heard_ = std::make_shared<HeardOutputs>();

    std::mutex mutex_;  // never held while a device is opened, closed or measured
    std::vector<Reference> references_;
    std::map<size_t, uint64_t> hears_;  // the endpoint each stream hears now
    std::map<uint64_t, std::optional<int64_t>> delays_;  // by endpoint; empty while it is asked for, or not measurable
    size_t nextStream_ = 0;
    bool measure_ = false;
    uint64_t recording_ = 0;  // counts them; tasks of an earlier one do nothing more
    bool running_ = false;
    std::shared_ptr<std::atomic<bool>> stopping_;  // one per recording, so a restart never un-cancels an older task

    SideTasks aside_;  // last: its tasks use the rest
};

}  // namespace ce::audio
