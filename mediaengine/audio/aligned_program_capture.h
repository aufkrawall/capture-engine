#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "audio_backend.h"
#include "program_delay.h"

namespace ce::audio {

// One program's audio with time stamps that say when it was heard.
//
// Wraps the captures the backend makes. Every packet's time is corrected by the measured delay of its stream
// (program_delay.h). The correction moves by at most 0.025 percent of the playing time, 0.4 cent of pitch and far
// below what can be heard, faster only in silence and at once only before the recording begins. A stream that has
// fallen kRenewAtHns behind is renewed: a second capture of the same program starts beside it, is measured, and takes
// over with a fade inside a packet both of them hold, so a recording or replay buffer that runs for days never waits
// for a stream that is seconds late.
//
// Without an output that plays the program's sound there is nothing to measure against and the packets pass unchanged.
class AlignedProgramCapture final : public ProgramCapture {
public:
    static constexpr int64_t kRenewAtHns = 300'000;         // 30 ms
    static constexpr int64_t kMaxCorrectionHns = 4'000'000;  // what the engine's buffers wait for a late source
    static constexpr double kSlewPerSecond = 250e-6;

    using Create = std::function<std::unique_ptr<ProgramCapture>()>;
    // Runs a task that may take a while: starting a capture starts a process. nullptr: a thread of its own.
    using RunAside = std::function<void(std::function<void()>)>;

    AlignedProgramCapture(Create create, std::shared_ptr<const HeardOutputs> outputs, RunAside runAside = nullptr);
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
    void Align(Stream& active, AudioPacket& packet);
    void RenewIfLate(const Stream& active, const AudioPacket& packet);
    void CollectStandby();
    void TakeOverIn(AudioPacket& packet);
    void DropStandby(const char* reason);
    void Retire(std::shared_ptr<Stream> stream);
    void Aside(std::function<void()> task);
    void FinishAside();
    const char* Name() const;

    const Create create_;
    const std::shared_ptr<const HeardOutputs> outputs_;
    const RunAside runAside_;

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
    int64_t correctionHns_ = 0;
    bool silentBefore_ = false;
    uint64_t epochOffset_ = 0;  // takes a renewed stream's own epoch count to the one reported
    uint64_t activeEpoch_ = 0;
    std::deque<AudioPacket> standbyPackets_;  // with the time stamps Windows gave them
    uint64_t standbyEpoch_ = 0;
    std::deque<AudioPacket> backlog_;  // what a stream that has taken over delivered before
    int64_t nextRenewHns_ = 0;
    uint32_t renewals_ = 0;
    ProgramDelay::Statistics seen_;
    int64_t loggedHns_ = 0;

    std::atomic<size_t> backlogCount_{0};
    std::atomic<bool> discardBacklog_{false};
    std::atomic<bool> restarted_{false};

    std::mutex helperMutex_;
    std::deque<std::function<void()>> tasks_;  // guarded by helperMutex_
    bool helperRunning_ = false;               // guarded by helperMutex_
    std::thread helper_;                       // guarded by helperMutex_
};

}  // namespace ce::audio
