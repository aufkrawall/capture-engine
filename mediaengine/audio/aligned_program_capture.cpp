#include "aligned_program_capture.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <exception>
#include <utility>

#include "audio_time_utils.h"
#include "common/platform/thread_label.h"
#include "mediaengine/engine/mediaengine.h"  // DLL_Log
#include "mediaengine/engine/mediaengine_handles.h"

namespace ce::audio {
namespace {

constexpr int64_t kSecondHns = 10'000'000;
constexpr int64_t kEarliestHns = -150'000;     // a stream starts up to half a packet early, never more
constexpr int64_t kRetryRenewHns = 60 * kSecondHns;
constexpr size_t kMaxStandbyPackets = 300;     // three seconds; it only has to reach back to the late stream
constexpr uint32_t kStandbyAnswers = 4;        // comparisons before a new stream's delay is trusted to a sample
constexpr float kSilence = 1e-5f;              // -100 dBFS

bool IsAudio(const AudioPacket& packet) {
    return packet.recordType == AudioPacketRecordType::Data && !packet.endOfStream && !packet.data.empty() &&
           packet.sampleRate > 0 && packet.blockAlign > 0;
}

size_t Frames(const AudioPacket& packet) {
    return packet.data.size() / static_cast<size_t>(packet.blockAlign);
}

int64_t FramesToHns(size_t frames, int rate) {
    return static_cast<int64_t>(std::llround(static_cast<double>(frames) * kSecondHns / rate));
}

bool IsSilent(const AudioPacket& packet) {
    if (!packet.isFloat || packet.bitsPerSample != 32) {
        return std::all_of(packet.data.begin(), packet.data.end(), [](uint8_t byte) { return byte == 0; });
    }
    const size_t samples = packet.data.size() / sizeof(float);
    for (size_t index = 0; index < samples; ++index) {
        float value = 0.0f;
        std::memcpy(&value, packet.data.data() + index * sizeof(float), sizeof(value));
        if (std::abs(value) > kSilence) {
            return false;
        }
    }
    return true;
}

void MoveEarlier(AudioPacket& packet, int64_t hns) {
    packet.qpcPosition = static_cast<uint64_t>(std::max<int64_t>(1, static_cast<int64_t>(packet.qpcPosition) - hns));
    packet.timestamp = static_cast<int64_t>(HundredNanosecondsToMilliseconds(packet.qpcPosition));
}

void DropHead(AudioPacket& packet, size_t frames) {
    packet.data.erase(packet.data.begin(),
                      packet.data.begin() + static_cast<std::ptrdiff_t>(frames * static_cast<size_t>(packet.blockAlign)));
    MoveEarlier(packet, -FramesToHns(frames, packet.sampleRate));
}

double Ms(int64_t hns) {
    return static_cast<double>(hns) / 10'000.0;
}

}  // namespace

AlignedProgramCapture::AlignedProgramCapture(Create create, std::shared_ptr<const HeardOutputs> outputs,
                                             RunAside runAside)
    : create_(std::move(create)), outputs_(std::move(outputs)), runAside_(std::move(runAside)), active_(NewStream(0.0)) {}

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
    FinishAside();  // a capture being started sees that it is no longer wanted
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
    correctionHns_ = 0;
    silentBefore_ = false;
    loggedHns_ = 0;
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
    if (!fromBacklog) {
        active->delay->Observe(packet);
        const bool news = active->delay->Update(*outputs_);
        const ProgramDelay::Statistics& stats = active->delay->Stats();
        if (stats.measured != seen_.measured || stats.unmatched != seen_.unmatched) {
            seen_ = stats;
            std::lock_guard<std::mutex> lock(mutex_);
            summary_ = {stats, active->delay->Hns(), active->delay->Known(), renewals_};
        }
        if (news) {
            DLL_Log("[ProgramAudio] %s runs %.2f ms late against output %zu (score %.2f, %s); time stamps are corrected",
                    Name(), Ms(active->delay->Hns()), stats.stream, static_cast<double>(stats.score),
                    stats.jumps > 0 ? "jumped" : "first answer");
            loggedHns_ = active->delay->Hns();
        }
    }
    Align(*active, packet);
    RenewIfLate(*active, packet);
    TakeOverIn(packet);
    return true;
}

void AlignedProgramCapture::Align(Stream& active, AudioPacket& packet) {
    const bool silent = IsSilent(packet);
    if (active.delay->Known()) {
        const int64_t wanted = std::clamp(active.delay->Hns(), kEarliestHns, kMaxCorrectionHns);
        const int64_t lengthHns = FramesToHns(Frames(packet), packet.sampleRate);
        const int64_t recordingStart = outputs_->RecordingStart();
        const bool recorded = recordingStart > 0 &&
                              static_cast<int64_t>(packet.qpcPosition) + lengthHns - correctionHns_ > recordingStart;
        if (!recorded) {
            correctionHns_ = wanted;
        } else {
            // In silence the packet may move by half its length: what has to be cut or filled is then inside it,
            // and the sound that follows keeps its beginning.
            const int64_t step = silent && silentBefore_
                                     ? lengthHns / 2
                                     : std::max<int64_t>(1, static_cast<int64_t>(static_cast<double>(lengthHns) * kSlewPerSecond));
            correctionHns_ += std::clamp(wanted - correctionHns_, -step, step);
        }
        if (std::abs(active.delay->Hns() - loggedHns_) >= 50'000) {
            loggedHns_ = active.delay->Hns();
            DLL_Log("[ProgramAudio] %s delay=%.2f ms corrected=%.2f ms score=%.2f answers=%u unmatched=%u", Name(),
                    Ms(active.delay->Hns()), Ms(correctionHns_), static_cast<double>(active.delay->Stats().score),
                    active.delay->Stats().measured, active.delay->Stats().unmatched);
        }
    }
    silentBefore_ = silent;
    MoveEarlier(packet, correctionHns_);
}

void AlignedProgramCapture::RenewIfLate(const Stream& active, const AudioPacket& packet) {
    const int64_t now = static_cast<int64_t>(packet.qpcPosition);
    if (!active.delay->Known() || active.delay->Hns() < kRenewAtHns || now < nextRenewHns_) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopped_ || standby_) {
            return;
        }
    }
    nextRenewHns_ = now + kRetryRenewHns;
    DLL_Log("[ProgramAudio] %s runs %.2f ms late; starting a fresh stream beside it", Name(), Ms(active.delay->Hns()));
    Aside([this, drift = active.delay->Drift()] {
        const auto unwanted = [this] {
            std::lock_guard<std::mutex> lock(mutex_);
            return stopped_;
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
            if (!stopped_) {
                standby_ = fresh;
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
    const int64_t delay = standby->delay->Hns();
    const int64_t wantedAt = static_cast<int64_t>(packet.qpcPosition) + delay;  // in the fresh stream's own time
    while (!standbyPackets_.empty() &&
           static_cast<int64_t>(standbyPackets_.front().qpcPosition) +
                   FramesToHns(Frames(standbyPackets_.front()), standbyPackets_.front().sampleRate) <=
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
    const size_t frames = Frames(packet);
    size_t held = 0;
    for (size_t index = 0; index < standbyPackets_.size(); ++index) {
        const AudioPacket& part = standbyPackets_[index];
        // A hole in the fresh stream is no place to change over.
        if (index > 0 && std::abs(static_cast<int64_t>(part.qpcPosition) - static_cast<int64_t>(first.qpcPosition) -
                                  FramesToHns(held, first.sampleRate)) > 5'000) {
            return;
        }
        held += Frames(part);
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
        const size_t count = std::min(frames - done, Frames(from));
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
        if (count == Frames(from)) {
            standbyPackets_.pop_front();
        } else {
            DropHead(from, count);
        }
    }

    const int64_t before = correctionHns_;
    epochOffset_ += activeEpoch_ - standbyEpoch_;
    activeEpoch_ = standbyEpoch_;
    standbyEpoch_ = 0;
    correctionHns_ = delay;
    loggedHns_ = delay;
    nextRenewHns_ = 0;
    ++renewals_;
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
    Aside([this, stream = std::move(stream)]() mutable {
        stream->capture->Stop(true);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            retiredOverrunPackets_ += stream->capture->GetQueueOverrunPacketCount();
            retiredOverrunFrames_ += stream->capture->GetQueueOverrunFrameCount();
        }
        stream.reset();
    });
}

void AlignedProgramCapture::Aside(std::function<void()> task) {
    if (runAside_) {
        runAside_(std::move(task));
        return;
    }
    std::lock_guard<std::mutex> lock(helperMutex_);
    tasks_.push_back(std::move(task));
    if (helperRunning_) {
        return;
    }
    if (helper_.joinable()) {
        helper_.join();  // it has run out of tasks and needs the mutex no more
    }
    try {
        helper_ = std::thread(WithInheritedLogRoute([this] {
            ce::platform::NameCurrentThread("CE program audio renewal");
            for (;;) {
                std::function<void()> next;
                {
                    std::lock_guard<std::mutex> tasksLock(helperMutex_);
                    if (tasks_.empty()) {
                        helperRunning_ = false;
                        return;
                    }
                    next = std::move(tasks_.front());
                    tasks_.pop_front();
                }
                next();
            }
        }));
        helperRunning_ = true;
    } catch (const std::exception& error) {
        DLL_Log("[ProgramAudio] %s: no thread for the fresh stream: %s", Name(), error.what());
    }
}

void AlignedProgramCapture::FinishAside() {
    std::thread helper;
    std::deque<std::function<void()>> left;
    {
        std::lock_guard<std::mutex> lock(helperMutex_);
        helper = std::move(helper_);
        if (!helperRunning_) {
            left.swap(tasks_);  // a thread could not be created for them
        }
    }
    if (helper.joinable()) {
        helper.join();
    }
    for (auto& task : left) {
        task();
    }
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
