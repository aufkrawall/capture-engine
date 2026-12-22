#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "audio_backend.h"
#include "program_delay.h"
#include "side_tasks.h"
#include "stamp_correction.h"

namespace ce::audio {

// One program's audio with time stamps that say when it was heard.
//
// Wraps the captures the backend makes. Every packet's time is corrected by the measured delay of its stream
// (program_delay.h), changing inaudibly slowly (stamp_correction.h). A stream that has fallen kRenewAtHns behind is
// renewed: a second capture of the same program starts beside it, is measured, and takes over with a fade inside a
// packet both of them hold, so a recording or replay buffer that runs for days never waits for a stream that is seconds
// late.
//
// The program may go on on another output, which delivers its sound earlier or later than the one it began on. The
// difference is part of the correction, so the sound keeps its place next to the picture.
//
// Without an output that plays the program's sound there is nothing to measure against and the packets pass unchanged.
class AlignedProgramCapture final : public ProgramCapture {
public:
    static constexpr int64_t kRenewAtHns = 300'000;         // 30 ms
    static constexpr int64_t kMaxCorrectionHns = 4'000'000;  // what the engine's buffers wait for a late source

    using Create = std::function<std::unique_ptr<ProgramCapture>()>;

    struct Surroundings {
        std::shared_ptr<const HeardOutputs> outputs;
        // Called from GetNextPacket, less and less often, while the program plays on none of the outputs.
        std::function<void()> findOutput;
        // The delay the recording makes up for in this source, as measured for the output the program began on. Empty
        // when the settings name one: it then stays whatever the output.
        std::optional<int64_t> outputDelay;
        SideTasks::Run runAside;  // how to start another capture, which starts a process; nullptr: on a thread
    };

    AlignedProgramCapture(Create create, Surroundings surroundings);
    ~AlignedProgramCapture() override;
    AlignedProgramCapture(const AlignedProgramCapture&) = delete;
    AlignedProgramCapture& operator=(const AlignedProgramCapture&) = delete;

    void SetRequestedFormat(int sampleRate, int channels, uint32_t channelMask) override;
    bool StartByPID(unsigned long processId) override;
    bool StartByName(const std::string& processName, const std::vector<WhitelistEntry>& exclusions) override;
    void Stop(bool discardPendingPackets = true) override;

    bool GetNextPacket(AudioPacket& packet) override;
    size_t PendingPacketCount() override;

    bool IsCapturing() const override;
    uint64_t GetQueueOverrunPacketCount() const override;
    uint64_t GetQueueOverrunFrameCount() const override;
    bool HasIntegrityFailure() const override;
    uint32_t GetTransportStatus() const override;

private:
    struct Stream {
        std::unique_ptr<ProgramCapture> capture;
        std::unique_ptr<ProgramDelay> delay;
    };

    std::shared_ptr<Stream> Active() const;
    std::shared_ptr<Stream> NewStream(double drift) const;
    bool StartStream(Stream& stream) const;
    bool Started(bool started);
    void BeginEpoch(uint64_t epoch);
    bool IsLastBeforeRecording(const AudioPacket& packet);
    void Align(Stream& active, AudioPacket& packet);
    void ReportAnswer(const Stream& active, bool beforeRecording) const;
    int64_t OutputDifference(const Stream& stream) const;
    int64_t OutputsApart(const Stream& from, const Stream& to) const;
    int64_t Wanted(const Stream& active) const;
    void AskForOutput(const Stream& active);
    void RenewIfLate(const Stream& active, const AudioPacket& packet);
    void CollectStandby();
    void TakeOverIn(AudioPacket& packet);
    void DropStandby(const char* reason);
    void Retire(std::shared_ptr<Stream> stream);
    const char* Name() const;

    const Create create_;
    const std::shared_ptr<const HeardOutputs> outputs_;
    const std::function<void()> findOutput_;
    const std::optional<int64_t> outputDelay_;

    // What a second capture needs to start like the first. Set before a start, constant until the stop.
    int sampleRate_ = 48000;
    int channels_ = 2;
    uint32_t channelMask_ = 0;
    unsigned long processId_ = 0;
    std::string processName_;
    std::vector<WhitelistEntry> exclusions_;

    mutable std::mutex mutex_;  // which streams there are; not held while one starts, stops or is read
    std::shared_ptr<Stream> active_;
    std::shared_ptr<Stream> standby_;
    bool stopped_ = true;
    uint32_t starts_ = 0;  // tells a task which start it belongs to
    uint64_t retiredOverrunPackets_ = 0;
    uint64_t retiredOverrunFrames_ = 0;
    // The active stream's delay as last measured, for the line a stop writes: it can come from another thread.
    struct Summary {
        ProgramDelay::Statistics stats;
        int64_t hns = 0;
        bool known = false;
        uint32_t renewals = 0;
    };
    Summary summary_;

    // Of the thread that reads the packets.
    StampCorrection correction_;
    uint64_t epochOffset_ = 0;  // takes a renewed stream's own epoch count to the one reported
    uint64_t activeEpoch_ = 0;
    bool recordingReached_ = false;  // by the active stream
    std::deque<AudioPacket> standbyPackets_;  // with the time stamps Windows gave them
    uint64_t standbyEpoch_ = 0;
    std::deque<AudioPacket> backlog_;  // what a stream that has taken over delivered before
    int64_t nextRenewHns_ = 0;
    uint32_t renewals_ = 0;
    ProgramDelay::Statistics seen_;
    int64_t loggedHns_ = 0;
    int64_t askAtHns_ = 0;  // how long without an output before it is asked for again

    std::atomic<size_t> backlogCount_{0};
    std::atomic<bool> discardBacklog_{false};
    std::atomic<bool> restarted_{false};

    SideTasks aside_;  // last: its tasks use the rest
};

}  // namespace ce::audio
