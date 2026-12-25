#include "aligned_program_capture.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <exception>
#include <utility>

#include "mediaengine/engine/mediaengine.h"  // DLL_Log

namespace ce::audio {
namespace {

constexpr int64_t kSecondHns = 10'000'000;
constexpr int64_t kEarliestHns = -150'000;     // a stream starts up to half a packet early, never more
constexpr int64_t kRetryRenewHns = 60 * kSecondHns;
constexpr size_t kMaxStandbyPackets = 300;     // three seconds; it only has to reach back to the late stream
constexpr uint32_t kStandbyAnswers = 4;        // comparisons before a new stream's delay is trusted to a sample
constexpr int64_t kAskForOutputHns = kSecondHns;           // a program without an output for so long has changed it
constexpr int64_t kAskForOutputMostHns = 60 * kSecondHns;  // and may do so again

void DropHead(AudioPacket& packet, size_t frames) {
    packet.data.erase(packet.data.begin(),
                      packet.data.begin() + static_cast<std::ptrdiff_t>(frames * static_cast<size_t>(packet.blockAlign)));
    MoveEarlier(packet, -FramesToHns(frames, packet.sampleRate));
}

double Ms(int64_t hns) {
    return static_cast<double>(hns) / 10'000.0;
}

}  // namespace

AlignedProgramCapture::AlignedProgramCapture(Create create, Surroundings surroundings)
    : create_(std::move(create)),
      outputs_(std::move(surroundings.outputs)),
      findOutput_(std::move(surroundings.findOutput)),
      outputDelay_(surroundings.outputDelay),
      active_(NewStream(0.0)),
      aside_("CE program audio renewal", std::move(surroundings.runAside)) {}

AlignedProgramCapture::~AlignedProgramCapture() {
    try {
        Stop(true);
    } catch (const std::exception& error) {
        DLL_Log("[ProgramAudio] Ending the capture failed: %s", error.what());
    }
}

const char* AlignedProgramCapture::Name() const {
    return processName_.empty() ? "program" : processName_.c_str();
}

std::shared_ptr<AlignedProgramCapture::Stream> AlignedProgramCapture::NewStream(double drift) const {
    auto stream = std::make_shared<Stream>();
    stream->capture = create_();
    stream->delay = std::make_unique<ProgramDelay>(drift);
    return stream;
}

std::shared_ptr<AlignedProgramCapture::Stream> AlignedProgramCapture::Active() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return active_;
}

void AlignedProgramCapture::SetRequestedFormat(int sampleRate, int channels, uint32_t channelMask) {
    sampleRate_ = sampleRate;
    channels_ = channels;
    channelMask_ = channelMask;
    Active()->capture->SetRequestedFormat(sampleRate, channels, channelMask);
}

bool AlignedProgramCapture::StartStream(Stream& stream) const {
    return processName_.empty() ? stream.capture->StartByPID(processId_)
                                : stream.capture->StartByName(processName_, exclusions_);
}

bool AlignedProgramCapture::Started(bool started) {
    restarted_.store(true, std::memory_order_release);
    std::lock_guard<std::mutex> lock(mutex_);
    stopped_ = !started;
    ++starts_;
    retiredOverrunPackets_ = retiredOverrunFrames_ = 0;
    summary_ = {};
    return started;
}

bool AlignedProgramCapture::StartByPID(unsigned long processId) {
    processId_ = processId;
    processName_.clear();
    exclusions_.clear();
    return Started(StartStream(*Active()));
}

bool AlignedProgramCapture::StartByName(const std::string& processName, const std::vector<WhitelistEntry>& exclusions) {
    processId_ = 0;
    processName_ = processName;
    exclusions_ = exclusions;
    return Started(StartStream(*Active()));
}

void AlignedProgramCapture::Stop(bool discardPendingPackets) {
    // From here on no stream takes over any more, so these are all there are.
    std::shared_ptr<Stream> active;
    Summary summary;
    bool wasRunning = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        wasRunning = !stopped_;
        stopped_ = true;
        active = active_;
        summary = summary_;
    }
    aside_.Finish();  // a capture being started sees that it is no longer wanted
    std::shared_ptr<Stream> standby;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        standby = std::move(standby_);
    }
    if (standby) {
        standby->capture->Stop(true);
    }
    if (discardPendingPackets) {
        discardBacklog_.store(true, std::memory_order_release);
    }
    active->capture->Stop(discardPendingPackets);
    const ProgramDelay::Statistics& stats = summary.stats;
    if (wasRunning && stats.measured + stats.unmatched > 0) {
        DLL_Log(
            "[ProgramAudio] %s stopped: measured delay=%.2f ms (%s) answers=%u unmatched=%u jumps=%u score=%.2f "
            "output=%zu renewals=%u",
            Name(), Ms(summary.hns), summary.known ? "known" : "unknown, passed unchanged", stats.measured,
            stats.unmatched, stats.jumps, static_cast<double>(stats.score), stats.stream, summary.renewals);
    }
}

// The stream behind the reported epoch is a new one: its delay starts over, and what it holds joins the recording anew.
void AlignedProgramCapture::BeginEpoch(uint64_t epoch) {
    activeEpoch_ = epoch;
    recordingReached_ = false;
    correction_.Reset();
    loggedHns_ = 0;
    askAtHns_ = kAskForOutputHns;
    nextRenewHns_ = 0;
    Active()->delay = std::make_unique<ProgramDelay>();
    DropStandby("the program's stream started anew");
}

bool AlignedProgramCapture::GetNextPacket(AudioPacket& packet) {
    const bool restarted = restarted_.exchange(false, std::memory_order_acq_rel);
    if (restarted || discardBacklog_.exchange(false, std::memory_order_acq_rel)) {
        backlog_.clear();
        backlogCount_.store(0, std::memory_order_release);
    }
    if (restarted) {
        epochOffset_ = 0;
        renewals_ = 0;
        BeginEpoch(0);
    }
    const std::shared_ptr<Stream> active = Active();
    const bool fromBacklog = !backlog_.empty();
    if (fromBacklog) {
        packet = std::move(backlog_.front());
        backlog_.pop_front();
        backlogCount_.store(backlog_.size(), std::memory_order_release);
    } else if (!active->capture->GetNextPacket(packet)) {
        CollectStandby();
        return false;
    }
    if (packet.captureEpoch != 0 && packet.captureEpoch != activeEpoch_) {
        BeginEpoch(packet.captureEpoch);
    }
    if (packet.captureEpoch != 0) {
        packet.captureEpoch += epochOffset_;
    }
    CollectStandby();
    if (!IsAudio(packet)) {
        if (packet.recordType == AudioPacketRecordType::EndOfStream || packet.endOfStream) {
            DropStandby("the program's stream ended");
        }
        return true;
    }
    bool news = false;
    const bool wasRecorded = recordingReached_;
    if (!fromBacklog) {
        active->delay->Observe(packet);
        // What is recorded moves only slowly, so a start phase not known by now stays in the file for half a minute.
        const bool needed = IsLastBeforeRecording(packet) && !active->delay->Known();
        news = active->delay->Update(*outputs_, needed);
        const ProgramDelay::Statistics& stats = active->delay->Stats();
        if (stats.measured != seen_.measured || stats.unmatched != seen_.unmatched) {
            seen_ = stats;
            std::lock_guard<std::mutex> lock(mutex_);
            summary_ = {stats, active->delay->Hns(), active->delay->Known(), renewals_};
        }
        if (news) {
            loggedHns_ = active->delay->Hns();
        }
        AskForOutput(*active);
    }
    Align(*active, packet);
    if (news) {
        ReportAnswer(*active, !wasRecorded);
    }
    RenewIfLate(*active, packet);
    TakeOverIn(packet);
    return true;
}

// True once for a stream: for the last packet that can still be moved freely, whatever its delay turns out to be.
bool AlignedProgramCapture::IsLastBeforeRecording(const AudioPacket& packet) {
    const int64_t start = outputs_->RecordingStart();
    const int64_t end =
        static_cast<int64_t>(packet.qpcPosition) + FramesToHns(PacketFrames(packet), packet.sampleRate);
    if (recordingReached_ || start == 0 || end - kEarliestHns <= start) {
        return false;
    }
    recordingReached_ = true;
    return true;
}

void AlignedProgramCapture::ReportAnswer(const Stream& active, bool beforeRecording) const {
    const ProgramDelay::Statistics& stats = active.delay->Stats();
    const int64_t late = active.delay->Hns();
    const bool done = std::abs(correction_.Hns() - Wanted(active)) < 1'000;
    const char* const outcome =
        !done ? "already being recorded, so it is corrected inaudibly slowly, or at once when the program is silent"
              : (beforeRecording ? "corrected before any of it was recorded"
                                 : "already being recorded, corrected at once while the program was silent");
    DLL_Log("[ProgramAudio] %s: %s, its own stream is %.2f ms %s against output %zu (score %.2f); %s", Name(),
            stats.jumps > 0 ? "delay jumped" : "delay found", std::abs(Ms(late)), late < 0 ? "early" : "late",
            stats.stream, static_cast<double>(stats.score), outcome);
}

// How much later the output the program plays on now delivers than the one this recording makes up for.
int64_t AlignedProgramCapture::OutputDifference(const Stream& stream) const {
    const std::optional<int64_t> now = outputs_->DelayOf(stream.delay->Stats().stream);
    return outputDelay_ && now ? *now - *outputDelay_ : 0;
}

// How much later the output that `to` is timed against delivers than the one `from` is. Two outputs can play the same sound,
// and each stream is timed against the one it fits best.
int64_t AlignedProgramCapture::OutputsApart(const Stream& from, const Stream& to) const {
    const std::optional<int64_t> before = outputs_->DelayOf(from.delay->Stats().stream);
    const std::optional<int64_t> after = outputs_->DelayOf(to.delay->Stats().stream);
    return before && after ? *after - *before : 0;
}

int64_t AlignedProgramCapture::Wanted(const Stream& active) const {
    return std::min(std::max(active.delay->Hns(), kEarliestHns) + OutputDifference(active), kMaxCorrectionHns);
}

void AlignedProgramCapture::Align(Stream& active, AudioPacket& packet) {
    if (!active.delay->Known()) {
        correction_.Keep(packet);
        return;
    }
    packet.playedOn = outputs_->EndpointOf(active.delay->Stats().stream);
    correction_.Apply(packet, Wanted(active), outputs_->RecordingStart());
    if (std::abs(active.delay->Hns() - loggedHns_) >= 50'000) {
        loggedHns_ = active.delay->Hns();
        DLL_Log("[ProgramAudio] %s delay=%.2f ms output=%+.2f ms corrected=%.2f ms score=%.2f answers=%u unmatched=%u",
                Name(), Ms(active.delay->Hns()), Ms(OutputDifference(active)), Ms(correction_.Hns()),
                static_cast<double>(active.delay->Stats().score), active.delay->Stats().measured,
                active.delay->Stats().unmatched);
    }
}

void AlignedProgramCapture::AskForOutput(const Stream& active) {
    const int64_t alone = active.delay->AloneHns();
    if (alone == 0) {
        askAtHns_ = kAskForOutputHns;
    } else if (alone >= askAtHns_) {
        askAtHns_ = alone + std::min(alone, kAskForOutputMostHns);
        DLL_Log("[ProgramAudio] %s has played for %.1f s on none of the outputs heard; looking for its output", Name(),
                Ms(alone) / 1000.0);
        if (findOutput_) {
            findOutput_();
        }
    }
}

void AlignedProgramCapture::RenewIfLate(const Stream& active, const AudioPacket& packet) {
    const int64_t now = static_cast<int64_t>(packet.qpcPosition);
    if (!active.delay->Known() || active.delay->Hns() < kRenewAtHns || now < nextRenewHns_) {
        return;
    }
    uint32_t start = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopped_ || standby_) {
            return;
        }
        start = starts_;
    }
    nextRenewHns_ = now + kRetryRenewHns;
    DLL_Log("[ProgramAudio] %s runs %.2f ms late; starting a fresh stream beside it", Name(), Ms(active.delay->Hns()));
    aside_.Add([this, start, drift = active.delay->Drift()] {
        const auto unwanted = [this, start] {
            std::lock_guard<std::mutex> lock(mutex_);
            return stopped_ || start != starts_;
        };
        if (unwanted()) {
            return;
        }
        std::shared_ptr<Stream> fresh = NewStream(drift);
        fresh->capture->SetRequestedFormat(sampleRate_, channels_, channelMask_);
        if (!StartStream(*fresh)) {
            DLL_Log("[ProgramAudio] %s: the fresh stream did not start; trying again in a minute", Name());
            return;
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!stopped_ && start == starts_) {
                standby_ = std::move(fresh);
                return;
            }
        }
        fresh->capture->Stop(true);
    });
}

void AlignedProgramCapture::CollectStandby() {
    std::shared_ptr<Stream> standby;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        standby = standby_;
    }
    if (!standby) {
        return;
    }
    AudioPacket packet;
    while (standby->capture->GetNextPacket(packet)) {
        if (packet.captureEpoch != 0) {
            if (standbyEpoch_ != 0 && packet.captureEpoch != standbyEpoch_) {
                DropStandby("it was interrupted");
                return;
            }
            standbyEpoch_ = packet.captureEpoch;
        }
        if (packet.recordType == AudioPacketRecordType::EndOfStream || packet.endOfStream) {
            DropStandby("it ended");
            return;
        }
        if (!IsAudio(packet)) {
            continue;
        }
        standby->delay->Observe(packet);
        standbyPackets_.push_back(std::move(packet));
        packet = {};
        if (standbyPackets_.size() > kMaxStandbyPackets) {
            standbyPackets_.pop_front();
        }
    }
    if (standby->capture->HasIntegrityFailure()) {
        DropStandby("its transport failed");
        return;
    }
    standby->delay->Update(*outputs_);
}

// `packet` is the next one of the late stream, at its corrected time. When the fresh stream holds the same stretch of
// sound, the packet fades from one to the other and the fresh stream goes on from the sample after it.
void AlignedProgramCapture::TakeOverIn(AudioPacket& packet) {
    std::shared_ptr<Stream> standby;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        standby = standby_;
    }
    if (!standby || !standby->delay->Known() || standby->delay->Stats().measured < kStandbyAnswers) {
        return;
    }
    // The same sound is in the fresh stream that much earlier or later than in the late one. The correction moves along,
    // so what is still to be made up for by then goes on being made up for slowly.
    const std::shared_ptr<Stream> behind = Active();
    const int64_t delay =
        correction_.Hns() + standby->delay->Hns() - behind->delay->Hns() + OutputsApart(*behind, *standby);
    const int64_t wantedAt = static_cast<int64_t>(packet.qpcPosition) + delay;  // in the fresh stream's own time
    while (!standbyPackets_.empty() &&
           static_cast<int64_t>(standbyPackets_.front().qpcPosition) +
                   FramesToHns(PacketFrames(standbyPackets_.front()), standbyPackets_.front().sampleRate) <=
               wantedAt) {
        standbyPackets_.pop_front();
    }
    if (standbyPackets_.empty()) {
        return;
    }
    const AudioPacket& first = standbyPackets_.front();
    if (first.sampleRate != packet.sampleRate || first.channels != packet.channels ||
        first.bitsPerSample != packet.bitsPerSample || first.isFloat != packet.isFloat || !packet.isFloat ||
        packet.bitsPerSample != 32) {
        DropStandby("its format differs");
        return;
    }
    const int64_t headFrames =
        std::llround(static_cast<double>(wantedAt - static_cast<int64_t>(first.qpcPosition)) * first.sampleRate / kSecondHns);
    const size_t frames = PacketFrames(packet);
    size_t held = 0;
    for (size_t index = 0; index < standbyPackets_.size(); ++index) {
        const AudioPacket& part = standbyPackets_[index];
        // A hole in the fresh stream is no place to change over.
        if (index > 0 && std::abs(static_cast<int64_t>(part.qpcPosition) - static_cast<int64_t>(first.qpcPosition) -
                                  FramesToHns(held, first.sampleRate)) > 5'000) {
            return;
        }
        held += PacketFrames(part);
        if (static_cast<int64_t>(held) >= headFrames + static_cast<int64_t>(frames)) {
            break;
        }
    }
    if (headFrames < 0 || static_cast<int64_t>(held) < headFrames + static_cast<int64_t>(frames)) {
        return;
    }

    std::shared_ptr<Stream> late;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopped_ || standby_ != standby) {
            return;  // the recording ends; what the late stream still holds is its tail
        }
        late = std::exchange(active_, std::move(standby_));
    }
    if (headFrames > 0) {
        DropHead(standbyPackets_.front(), static_cast<size_t>(headFrames));
    }
    const size_t channels = static_cast<size_t>(packet.channels);
    for (size_t done = 0; done < frames;) {
        AudioPacket& from = standbyPackets_.front();
        const size_t count = std::min(frames - done, PacketFrames(from));
        for (size_t frame = 0; frame < count; ++frame) {
            const float share = static_cast<float>(
                0.5 - 0.5 * std::cos(3.14159265358979323846 * (static_cast<double>(done + frame) + 0.5) /
                                     static_cast<double>(frames)));
            for (size_t channel = 0; channel < channels; ++channel) {
                float lateSample = 0.0f;
                float freshSample = 0.0f;
                uint8_t* const target = packet.data.data() + ((done + frame) * channels + channel) * sizeof(float);
                std::memcpy(&lateSample, target, sizeof(float));
                std::memcpy(&freshSample, from.data.data() + (frame * channels + channel) * sizeof(float), sizeof(float));
                const float mixed = lateSample + (freshSample - lateSample) * share;
                std::memcpy(target, &mixed, sizeof(float));
            }
        }
        done += count;
        if (count == PacketFrames(from)) {
            standbyPackets_.pop_front();
        } else {
            DropHead(from, count);
        }
    }

    const int64_t before = correction_.Hns();
    epochOffset_ += activeEpoch_ - standbyEpoch_;
    activeEpoch_ = standbyEpoch_;
    standbyEpoch_ = 0;
    correction_.Set(delay);
    loggedHns_ = standby->delay->Hns();
    nextRenewHns_ = 0;
    ++renewals_;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        seen_ = standby->delay->Stats();
        summary_ = {seen_, standby->delay->Hns(), standby->delay->Known(), renewals_};
    }
    backlog_ = std::move(standbyPackets_);
    standbyPackets_.clear();
    backlogCount_.store(backlog_.size(), std::memory_order_release);
    DLL_Log("[ProgramAudio] %s continues on the fresh stream: delay %.2f -> %.2f ms, renewal %u", Name(), Ms(before),
            Ms(delay), renewals_);
    Retire(std::move(late));
}

void AlignedProgramCapture::DropStandby(const char* reason) {
    std::shared_ptr<Stream> standby;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        standby = std::move(standby_);
    }
    standbyPackets_.clear();
    standbyEpoch_ = 0;
    if (standby) {
        DLL_Log("[ProgramAudio] %s: the fresh stream was given up, %s", Name(), reason);
        Retire(std::move(standby));
    }
}

void AlignedProgramCapture::Retire(std::shared_ptr<Stream> stream) {
    aside_.Add([this, stream = std::move(stream)]() mutable {
        stream->capture->Stop(true);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            retiredOverrunPackets_ += stream->capture->GetQueueOverrunPacketCount();
            retiredOverrunFrames_ += stream->capture->GetQueueOverrunFrameCount();
        }
        stream.reset();
    });
}

size_t AlignedProgramCapture::PendingPacketCount() {
    const size_t backlog =
        discardBacklog_.load(std::memory_order_acquire) ? 0 : backlogCount_.load(std::memory_order_acquire);
    return backlog + Active()->capture->PendingPacketCount();
}

bool AlignedProgramCapture::IsCapturing() const {
    return Active()->capture->IsCapturing();
}

uint64_t AlignedProgramCapture::GetQueueOverrunPacketCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return retiredOverrunPackets_ + active_->capture->GetQueueOverrunPacketCount();
}

uint64_t AlignedProgramCapture::GetQueueOverrunFrameCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return retiredOverrunFrames_ + active_->capture->GetQueueOverrunFrameCount();
}

bool AlignedProgramCapture::HasIntegrityFailure() const {
    return Active()->capture->HasIntegrityFailure();
}

uint32_t AlignedProgramCapture::GetTransportStatus() const {
    return Active()->capture->GetTransportStatus();
}

}  // namespace ce::audio
