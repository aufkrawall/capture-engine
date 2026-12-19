#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <vector>

#include "audio_packet.h"

// How late a program's own audio stream is, measured against the output the program plays on.
//
// Windows captures one program through a virtual device that runs on the system clock: it hands out a packet every
// 10 ms and stamps it with that moment. What is in the packet was rendered on the sound card's clock, which runs a
// little faster or slower. Nothing is lost, so on a fast card the stream falls further and further behind its own time
// stamps: 27 ppm on the card where this was found, 1.6 ms per recorded minute, 57 ms after half an hour. Neither the
// time stamps nor the packet rate show it, and the phase the stream starts with adds up to 10 ms.
//
// The output's own loopback stream contains the same sound with time stamps that are right. Comparing the two
// therefore tells the delay as it is, without assuming anything about how Windows buffers.

namespace ce::audio {

// One stream as a coarse mono signal on the capture clock: cells of 80 us, the last few seconds.
class HeardSignal {
public:
    static constexpr int64_t kCellHns = 800;  // 12.5 kHz; 100-ns units divide evenly
    static constexpr size_t kCapacity = 1u << 17;

    // Places a packet's samples at its time stamp. Packets that are not audio, or older than the history, are ignored.
    void Add(const AudioPacket& packet);
    void Clear();

    // The cells heard so far are [BeginCell, EndCell); equal when there are none.
    int64_t BeginCell() const {
        return begin_;
    }
    int64_t EndCell() const {
        return end_;
    }
    // Copies cells; moments nothing was heard read as silence.
    void Read(int64_t firstCell, size_t count, float* out) const;
    bool IsSilent(int64_t firstCell, size_t count) const;

private:
    std::vector<float> sums_;
    std::vector<uint16_t> counts_;
    int64_t begin_ = 0;
    int64_t end_ = 0;
};

// What the recorded machine's outputs played, for every program stream to compare itself with. Used by the audio
// thread only, apart from the recording start.
class HeardOutputs {
public:
    // `stream`: any number that tells the captures apart; one capture keeps its number when its device changes.
    void Observe(size_t stream, const AudioPacket& packet) {
        streams_[stream].Add(packet);
    }
    const std::map<size_t, HeardSignal>& Streams() const {
        return streams_;
    }
    void Clear() {
        streams_.clear();
        delays_.clear();
        endpoints_.clear();
        recordingStart_.store(0, std::memory_order_release);
    }

    // How late the output a stream hears now delivers its sound, in 100-ns units; empty when that is not known.
    void SetDelay(size_t stream, std::optional<int64_t> hns) {
        delays_[stream] = hns;
    }
    std::optional<int64_t> DelayOf(size_t stream) const {
        const auto found = delays_.find(stream);
        return found != delays_.end() ? found->second : std::nullopt;
    }

    // The endpoint a stream hears now (AudioPacket::endpointKey); 0 when that is not known.
    void SetEndpoint(size_t stream, uint64_t endpointKey) {
        endpoints_[stream] = endpointKey;
    }
    uint64_t EndpointOf(size_t stream) const {
        const auto found = endpoints_.find(stream);
        return found != endpoints_.end() ? found->second : 0;
    }

    // The moment the recording's timeline begins, in the packets' time; 0 until it is known. What a program played
    // before it is not recorded, so its stream may still be moved freely.
    void SetRecordingStart(int64_t hns) {
        recordingStart_.store(hns, std::memory_order_release);
    }
    int64_t RecordingStart() const {
        return recordingStart_.load(std::memory_order_acquire);
    }

private:
    std::map<size_t, HeardSignal> streams_;
    std::map<size_t, std::optional<int64_t>> delays_;
    std::map<size_t, uint64_t> endpoints_;
    std::atomic<int64_t> recordingStart_{0};
};

// The delay of one program stream. Observe() every packet with the time stamp Windows gave it, then Update().
class ProgramDelay {
public:
    // `drift`: of another stream of the same program, whose sound comes from the same card; 0 when nothing is known.
    explicit ProgramDelay(double drift = 0.0);
    ~ProgramDelay();
    ProgramDelay(const ProgramDelay&) = delete;
    ProgramDelay& operator=(const ProgramDelay&) = delete;

    void Observe(const AudioPacket& packet);
    // Compares the two when it is time to, which costs about a millisecond every two seconds. True when the delay
    // has been found, or found to have jumped. `now`: a little before it would be time as well, because the answer is
    // needed now.
    bool Update(const HeardOutputs& outputs, bool now = false);

    bool Known() const {
        return known_;
    }
    // At the newest packet, in 100-ns units; positive when the stream is late. 0 while unknown. Follows the drift
    // seen so far where nothing can be compared, as while the program is muted.
    int64_t Hns() const;
    // How fast the delay grows, as a fraction of time.
    double Drift() const;
    // For how long the program has been heard playing without any output that plays the same, in 100-ns units; 0 as soon
    // as one does.
    int64_t AloneHns() const {
        return aloneCells_ * HeardSignal::kCellHns;
    }

    struct Statistics {
        uint32_t measured = 0;   // comparisons that gave an answer
        uint32_t unmatched = 0;  // comparisons in which the program played, but no output the same
        uint32_t jumps = 0;
        float score = 0.0f;      // of the last answer: 1 for identical signals, below 0.04 for unrelated ones
        size_t stream = 0;       // the output the delay is measured against
    };
    const Statistics& Stats() const {
        return stats_;
    }

private:
    struct Correlator;
    struct Match {
        bool valid = false;
        double hns = 0.0;
        float score = 0.0f;
        size_t stream = 0;
        int64_t endCell = 0;      // of the stretch that was compared
        int64_t windowCells = 0;  // and its length
    };

    Match Compare(const HeardOutputs& outputs, int64_t expected, int64_t beginCell, int64_t endCell);

    HeardSignal signal_;
    std::unique_ptr<Correlator> correlator_;
    double At(int64_t cell) const;

    bool known_ = false;
    double hns_ = 0.0;        // at measuredCell_
    double hnsPerCell_;       // the drift
    int64_t measuredCell_ = 0;
    int answers_ = 0;         // that the line through delay and drift rests on
    double candidate_ = 0.0;
    int candidateCount_ = 0;
    int64_t nextCell_ = 0;          // when the next comparison is due
    int64_t lastMatchCell_ = 0;
    int64_t aloneCells_ = 0;
    bool returned_ = false;  // an output plays the program again after none did, and its delay is not settled yet
    std::map<size_t, int64_t> comparedTo_;  // how far each output has been compared
    Statistics stats_;
};

}  // namespace ce::audio
