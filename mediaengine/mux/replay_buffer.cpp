// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The replay ring itself: configuration, packet intake, GOP bookkeeping, window and RAM-budget eviction, and the
// small state the disk unit and the remuxer extend. kRam mode only ever touches memory here - no path is created,
// opened or even stat'ed until a clip is actually saved.

#include <windows.h>

#include "mediaengine/mux/replay_buffer_internal.h"

#include "common/logging/log_meter.h"
#include "common/logging/log_privacy.h"
#include "mediaengine/engine/mediaengine.h"

#include <algorithm>
#include <atomic>
#include <limits>
#include <system_error>
#include <utility>

namespace ce::mux {

namespace replay_detail {

namespace {

uint32_t NextSessionId() {
    static std::atomic<uint32_t> counter{0};
    return counter.fetch_add(1, std::memory_order_relaxed) + 1;
}

size_t SideDataBytes(const AVPacket& packet) {
    size_t total = 0;
    for (int index = 0; index < packet.side_data_elems; ++index) {
        const AVPacketSideData& sideData = packet.side_data[index];
        total += sideData.size;
    }
    return total;
}

}  // namespace

std::string Utf8Path(const std::filesystem::path& path) {
    const std::wstring wide = path.wstring();
    if (wide.empty())
        return {};
    const int bytes =
        WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    std::string utf8(static_cast<size_t>(std::max(bytes, 0)), '\0');
    if (bytes > 0) {
        WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), static_cast<int>(wide.size()), utf8.data(), bytes, nullptr,
                            nullptr);
    }
    return utf8;
}

std::string LogPath(const std::filesystem::path& path) {
    return ce::privacy::CollapsePathForLog(Utf8Path(path));
}

int64_t PacketStartUs(const AVPacket& packet, AVRational timeBase) {
    return StartUsFromTimestamps(packet.pts, packet.dts, timeBase);
}

int64_t PacketEndUs(const AVPacket& packet, AVRational timeBase, bool video, AVRational avgFrameRate) {
    return EndUsFromTimestamps(packet.pts, packet.dts, packet.duration, timeBase, video, avgFrameRate);
}

bool IsPcmCodec(const AVCodecParameters* parameters) {
    if (!parameters || parameters->block_align <= 0)
        return false;
    switch (parameters->codec_id) {
        case AV_CODEC_ID_PCM_S16LE:
        case AV_CODEC_ID_PCM_S24LE:
        case AV_CODEC_ID_PCM_S32LE:
        case AV_CODEC_ID_PCM_F32LE:
        case AV_CODEC_ID_PCM_F64LE:
            return true;
        default:
            return false;
    }
}

bool NeedsDecoderPrerollPacket(AVCodecID codecId) {
    return codecId == AV_CODEC_ID_AAC || codecId == AV_CODEC_ID_OPUS;
}

void StreamDescriptor::Release() {
    if (codecpar)
        avcodec_parameters_free(&codecpar);
    if (metadata)
        av_dict_free(&metadata);
    video = false;
    audio = false;
    timeBase = AVRational{0, 1};
    avgFrameRate = AVRational{0, 1};
    disposition = 0;
    sampleRate = 0;
}

bool CloneStreamDescriptor(const StreamDescriptor& source, StreamDescriptor* destination) {
    if (!destination)
        return false;
    *destination = StreamDescriptor{};
    destination->index = source.index;
    destination->video = source.video;
    destination->audio = source.audio;
    destination->timeBase = source.timeBase;
    destination->avgFrameRate = source.avgFrameRate;
    destination->disposition = source.disposition;
    destination->sampleRate = source.sampleRate;
    if (source.codecpar) {
        destination->codecpar = avcodec_parameters_alloc();
        if (!destination->codecpar || avcodec_parameters_copy(destination->codecpar, source.codecpar) < 0) {
            destination->Release();
            return false;
        }
    }
    if (source.metadata && av_dict_copy(&destination->metadata, source.metadata, 0) < 0) {
        destination->Release();
        return false;
    }
    return true;
}

// -----------------------------------------------------------------------------------------------------------------
// Configuration
// -----------------------------------------------------------------------------------------------------------------

bool BufferState::Configure(const ReplayBuffer::Config& newConfig, const AVFormatContext* templateCtx,
                            int videoIndex) {
    Reset();
    if (!templateCtx || templateCtx->nb_streams == 0) {
        DLL_Log("[ReplayBuffer] ERROR: no template streams to configure from");
        return false;
    }
    if (videoIndex < 0 || videoIndex >= static_cast<int>(templateCtx->nb_streams) ||
        !templateCtx->streams[videoIndex] || !templateCtx->streams[videoIndex]->codecpar ||
        templateCtx->streams[videoIndex]->codecpar->codec_type != AVMEDIA_TYPE_VIDEO) {
        DLL_Log("[ReplayBuffer] ERROR: video stream %d is not a video stream", videoIndex);
        return false;
    }
    config = newConfig;
    const uint32_t seconds =
        std::clamp<uint32_t>(newConfig.durationSeconds, 1u, ce::replay::kMaxDurationSeconds);
    durationUs = static_cast<int64_t>(seconds) * 1000000;
    diskMode = newConfig.storage == ce::replay::StorageMode::kDisk;
    processId = GetCurrentProcessId();
    sessionId = NextSessionId();
    videoStreamIndex = videoIndex;

    streams.resize(templateCtx->nb_streams);
    for (unsigned index = 0; index < templateCtx->nb_streams; ++index) {
        const AVStream* input = templateCtx->streams[index];
        StreamDescriptor& descriptor = streams[index];
        descriptor.index = static_cast<int>(index);
        if (!input || !input->codecpar)
            continue;
        descriptor.video = input->codecpar->codec_type == AVMEDIA_TYPE_VIDEO;
        descriptor.audio = input->codecpar->codec_type == AVMEDIA_TYPE_AUDIO;
        if (!descriptor.video && !descriptor.audio)
            continue;
        descriptor.codecpar = avcodec_parameters_alloc();
        if (!descriptor.codecpar || avcodec_parameters_copy(descriptor.codecpar, input->codecpar) < 0) {
            DLL_Log("[ReplayBuffer] ERROR: stream %u metadata could not be retained", index);
            Reset();
            return false;
        }
        descriptor.timeBase = input->time_base;
        if (descriptor.timeBase.num <= 0 || descriptor.timeBase.den <= 0) {
            DLL_Log("[ReplayBuffer] ERROR: stream %u has an invalid time base %d/%d", index, input->time_base.num,
                    input->time_base.den);
            Reset();
            return false;
        }
        descriptor.avgFrameRate = input->avg_frame_rate;
        descriptor.disposition = input->disposition;
        av_dict_copy(&descriptor.metadata, input->metadata, 0);
        descriptor.sampleRate = descriptor.audio ? input->codecpar->sample_rate : 0;
    }

    if (diskMode) {
        directory = newConfig.bufferDirectory.empty() ? DefaultDiskBufferDirectory() : newConfig.bufferDirectory;
        std::error_code error;
        std::filesystem::create_directories(directory, error);
        if (!std::filesystem::is_directory(directory, error)) {
            DLL_Log("[ReplayBuffer] ERROR: disk buffer directory is unusable: %s",
                    LogPath(directory).c_str());
            Reset();
            return false;
        }
    } else {
        // kRam never resolves, creates or stats a buffer path: the ring lives and dies in memory.
        directory.clear();
    }

    configured = true;
    DLL_Log("[ReplayBuffer] configured storage=%s duration=%us ram_cap_bytes=%llu disk_cap_bytes=%llu "
            "free_reserve_bytes=%llu clear_after_save=%d streams=%zu video_stream=%d dir=%s",
            ce::replay::StorageModeToString(config.storage), seconds,
            static_cast<unsigned long long>(config.maxMemoryBytes),
            static_cast<unsigned long long>(config.maxDiskBytes),
            static_cast<unsigned long long>(config.diskFreeSafetyReserveBytes), config.clearAfterSave ? 1 : 0,
            streams.size(), videoStreamIndex, diskMode ? LogPath(directory).c_str() : "");
    return true;
}

// -----------------------------------------------------------------------------------------------------------------
// Packet intake
// -----------------------------------------------------------------------------------------------------------------

bool BufferState::MakeBuffered(const AVPacket& packet, const StreamDescriptor& descriptor,
                               BufferedPacket* out) const {
    AVPacket* clone = av_packet_clone(&packet);
    if (!clone)
        return false;
    const int64_t startUs = PacketStartUs(*clone, descriptor.timeBase);
    if (startUs == AV_NOPTS_VALUE) {
        av_packet_free(&clone);
        return false;
    }
    out->packet = clone;
    out->streamIndex = descriptor.index;
    out->video = descriptor.video;
    out->keyframe = descriptor.video && (packet.flags & AV_PKT_FLAG_KEY) != 0;
    out->startUs = startUs;
    out->endUs = PacketEndUs(*clone, descriptor.timeBase, descriptor.video, descriptor.avgFrameRate);
    if (out->endUs == AV_NOPTS_VALUE)
        out->endUs = startUs;
    out->bytes = static_cast<uint64_t>(std::max(clone->size, 0)) + kBufferedPacketOverheadBytes + SideDataBytes(*clone);
    return true;
}

void BufferState::ReleasePacket(BufferedPacket& packet) {
    if (packet.packet)
        av_packet_free(&packet.packet);
    packet = BufferedPacket{};
}

bool BufferState::PushPacket(const AVPacket* packet) {
    if (!configured || !packet)
        return false;
    const int index = packet->stream_index;
    if (index < 0 || index >= static_cast<int>(streams.size()))
        return false;
    const StreamDescriptor& descriptor = streams[static_cast<size_t>(index)];
    if (!descriptor.video && !descriptor.audio)
        return true;  // a stream the replay clip never carries (data, attachments, subtitles)
    BufferedPacket buffered;
    if (!MakeBuffered(*packet, descriptor, &buffered))
        return false;

    if (descriptor.video) {
        if (buffered.keyframe) {
            CloseActiveGop();
            StartGop(std::move(buffered));
        } else if (gops.empty()) {
            // Nothing before the first keyframe anchors a decodable clip: dropped cleanly.
            ReleasePacket(buffered);
            return true;
        } else {
            AppendToActiveGop(std::move(buffered));
        }
    } else if (gops.empty()) {
        StageAudio(std::move(buffered));
    } else {
        AppendToActiveGop(std::move(buffered));
    }

    EvictForWindow();
    EnforceMemoryCap();
    if (diskMode)
        EnforceDiskCaps();
    return true;
}

void BufferState::StartGop(BufferedPacket&& keyframe) {
    BufferedGop gop;
    gop.gopId = nextGopId++;
    gop.videoStartUs = keyframe.startUs;
    gop.videoStartPts = keyframe.packet->pts != AV_NOPTS_VALUE ? keyframe.packet->pts : keyframe.packet->dts;
    gop.videoEndUs = keyframe.endUs;
    gops.push_back(std::move(gop));
    if (!haveKeyframe) {
        haveKeyframe = true;
        // Audio that overlapped the very first keyframe joins its GOP, so the clip does not open into silence.
        DrainStagedAudio();
    }
    AppendToActiveGop(std::move(keyframe));
}

void BufferState::AppendToActiveGop(BufferedPacket&& packet) {
    BufferedGop& gop = gops.back();
    ramBytes += packet.bytes;
    gop.bytes += packet.bytes;
    ++packetCount;
    ++gop.packetCount;
    if (packet.video) {
        if (gop.videoEndUs == AV_NOPTS_VALUE || packet.endUs > gop.videoEndUs)
            gop.videoEndUs = packet.endUs;
        if (latestVideoEndUs == AV_NOPTS_VALUE || packet.endUs > latestVideoEndUs)
            latestVideoEndUs = packet.endUs;
    } else if (gop.audioEndUs == AV_NOPTS_VALUE || packet.endUs > gop.audioEndUs) {
        gop.audioEndUs = packet.endUs;
    }
    gop.packets.push_back(std::move(packet));
}

void BufferState::StageAudio(BufferedPacket&& packet) {
    ramBytes += packet.bytes;
    ++packetCount;
    stagedAudio.push_back(std::move(packet));
    TrimStagedAudio();
}

void BufferState::DrainStagedAudio() {
    if (gops.empty()) {
        TrimStagedAudio();
        return;
    }
    const int64_t keyframeStartUs = gops.back().videoStartUs;
    // A primed codec (AAC, Opus) carries its decoder delay in the packet that ends at or before the keyframe: its
    // samples already sit before the clip start, but the container skips them by priming, so dropping it would move
    // every later sample of the track and leave the track shorter than its priming claims. Keep the newest such packet
    // per primed track; anything older is decode warm-up the saved GOP carries through its own preroll rule.
    std::vector<size_t> primingKeep(streams.size(), stagedAudio.size());
    for (size_t index = 0; index < stagedAudio.size(); ++index) {
        const BufferedPacket& staged = stagedAudio[index];
        if (staged.video || staged.streamIndex < 0 || static_cast<size_t>(staged.streamIndex) >= streams.size())
            continue;
        const AVCodecParameters* parameters = streams[static_cast<size_t>(staged.streamIndex)].codecpar;
        if (!parameters || parameters->initial_padding <= 0)
            continue;
        if (staged.endUs == AV_NOPTS_VALUE || keyframeStartUs == AV_NOPTS_VALUE || staged.endUs > keyframeStartUs)
            continue;
        primingKeep[static_cast<size_t>(staged.streamIndex)] = index;
    }
    for (size_t index = 0; !stagedAudio.empty(); ++index) {
        BufferedPacket staged = std::move(stagedAudio.front());
        stagedAudio.pop_front();
        const bool carriesPriming = staged.streamIndex >= 0 &&
                                    static_cast<size_t>(staged.streamIndex) < primingKeep.size() &&
                                    primingKeep[static_cast<size_t>(staged.streamIndex)] == index;
        if (!carriesPriming && staged.endUs != AV_NOPTS_VALUE && keyframeStartUs != AV_NOPTS_VALUE &&
            staged.endUs <= keyframeStartUs) {
            // Entirely before the clip: only used for decode warm-up if the codec needs it, which the saved GOP
            // keeps through its one-preroll rule instead.
            ramBytes -= staged.bytes;
            --packetCount;
            ReleasePacket(staged);
            continue;
        }
        AppendToActiveGop(std::move(staged));
    }
}

void BufferState::TrimStagedAudio() {
    uint64_t stagedBytes = 0;
    for (const BufferedPacket& staged : stagedAudio)
        stagedBytes += staged.bytes;
    while (!stagedAudio.empty() &&
           (stagedAudio.size() > kMaxStagedAudioPackets || stagedBytes > kMaxStagedAudioBytes)) {
        BufferedPacket& oldest = stagedAudio.front();
        stagedBytes -= std::min<uint64_t>(stagedBytes, oldest.bytes);
        ramBytes -= oldest.bytes;
        --packetCount;
        ReleasePacket(oldest);
        stagedAudio.pop_front();
    }
}

// -----------------------------------------------------------------------------------------------------------------
// Eviction
// -----------------------------------------------------------------------------------------------------------------

void BufferState::EvictForWindow() {
    // A save opens on the newest keyframe at or before the window start (SelectStartGop), and the ring keeps one GOP
    // behind that keyframe: the audio packet that straddles the clip start was pushed while the older GOP was active,
    // and for a codec with a decoder delay it *is* the head trim (the audio the clip would otherwise open into
    // silence, or drop the priming samples of). The eviction therefore has to leave one more GOP behind the clip
    // start than the window strictly needs, which is why the coverage test looks one further than the next GOP.
    while (gops.size() >= 3 && latestVideoEndUs != AV_NOPTS_VALUE) {
        const BufferedGop& oldest = gops.front();
        if (oldest.videoStartUs == AV_NOPTS_VALUE)
            break;
        if (latestVideoEndUs - oldest.videoStartUs <= durationUs)
            break;
        // Dropping the oldest GOP has to leave a full window behind the new clip start, otherwise the clip would
        // suddenly be shorter than the configured duration while the ring had the data.
        const int64_t remainingStartUs = gops[2].videoStartUs;
        if (remainingStartUs == AV_NOPTS_VALUE || latestVideoEndUs - remainingStartUs < durationUs)
            break;
        const int64_t droppedStartUs = oldest.videoStartUs;
        DropOldestGop();
        if (ce::log_meter::ShouldLogCadence(++evictionLogs, 3, 64)) {
            DLL_Log("[ReplayBuffer] evicted_oldest_gop gop_start_ms=%lld window_ms=%lld gops=%zu bytes=%llu",
                    static_cast<long long>(droppedStartUs / 1000), static_cast<long long>(durationUs / 1000),
                    gops.size(), static_cast<unsigned long long>(ramBytes + diskBytes));
        }
    }
    TrimOldestGopPreroll();
    TrimStagedAudio();
}

void BufferState::EnforceMemoryCap() {
    const uint64_t cap = config.maxMemoryBytes;
    if (cap == 0)
        return;
    bool trimmed = false;
    // Only whole GOPs are ever evicted: every surviving GOP keeps the complete decode chain from its IDR keyframe, so
    // a saved clip never contains a frame whose references were dropped.
    while (ramBytes > cap && gops.size() > 1) {
        DropOldestGop();
        trimmed = true;
    }
    if (ramBytes > cap && !gops.empty()) {
        // One GOP alone is larger than the whole budget. It is kept intact and reported: publishing a truncated or
        // unreferenced chain would be worse than a clip shorter than the configured window.
        trimmed = true;
    }
    if (ramBytes > cap) {
        while (ramBytes > cap && !stagedAudio.empty()) {
            BufferedPacket& oldest = stagedAudio.front();
            ramBytes -= oldest.bytes;
            if (packetCount > 0)
                --packetCount;
            ReleasePacket(oldest);
            stagedAudio.pop_front();
            trimmed = true;
        }
    }
    if (trimmed) {
        trimmedByMemoryCap = true;
        WarnMemoryCap();
    }
}

void BufferState::WarnMemoryCap() {
    if (!ce::log_meter::ShouldLogCadence(++memoryCapLogs, 3, 64))
        return;
    DLL_Log("[ReplayBuffer] WARNING: RAM budget reached cap_bytes=%llu buffered_bytes=%llu gops=%zu "
            "staged_audio=%zu (the replay window is shorter than configured; kRam never spills to disk)",
            static_cast<unsigned long long>(config.maxMemoryBytes), static_cast<unsigned long long>(ramBytes),
            gops.size(), stagedAudio.size());
}

void BufferState::DropBufferedPacket(BufferedGop& gop, size_t index) {
    if (index >= gop.packets.size())
        return;
    BufferedPacket& packet = gop.packets[index];
    ramBytes -= std::min<uint64_t>(ramBytes, packet.bytes);
    gop.bytes -= std::min<uint64_t>(gop.bytes, packet.bytes);
    if (packetCount > 0)
        --packetCount;
    if (gop.packetCount > 0)
        --gop.packetCount;
    ReleasePacket(packet);
    gop.packets.erase(gop.packets.begin() + static_cast<std::ptrdiff_t>(index));
    if (gop.chunk == nullptr) {
        int64_t videoEndUs = AV_NOPTS_VALUE;
        for (const BufferedPacket& remaining : gop.packets) {
            if (remaining.video && (videoEndUs == AV_NOPTS_VALUE || remaining.endUs > videoEndUs))
                videoEndUs = remaining.endUs;
        }
        gop.videoEndUs = videoEndUs;
        if (gops.size() == 1)
            latestVideoEndUs = videoEndUs;
    }
}

void BufferState::DropOldestGop() {
    if (gops.size() <= 1)
        return;
    ReleaseGop(gops.front());
    gops.erase(gops.begin());
    RecomputeLatestVideoEnd();
}

void BufferState::TrimOldestGopPreroll() {
    if (gops.empty())
        return;
    BufferedGop& oldest = gops.front();
    if (oldest.videoStartUs == AV_NOPTS_VALUE || oldest.packets.empty())
        return;  // a sealed chunk is immutable and was trimmed when it closed
    const int64_t marginStartUs = oldest.videoStartUs - kAudioPrerollMarginUs;
    size_t removable = 0;
    while (removable < oldest.packets.size()) {
        const BufferedPacket& packet = oldest.packets[removable];
        if (packet.video || packet.endUs == AV_NOPTS_VALUE || packet.endUs >= marginStartUs)
            break;
        ++removable;
    }
    for (size_t index = 0; index < removable; ++index)
        DropBufferedPacket(oldest, 0);
}

void BufferState::ReleaseGop(BufferedGop& gop) {
    for (BufferedPacket& packet : gop.packets) {
        ramBytes -= std::min<uint64_t>(ramBytes, packet.bytes);
        ReleasePacket(packet);
    }
    gop.packets.clear();
    packetCount -= std::min<uint64_t>(packetCount, gop.packetCount);
    gop.packetCount = 0;
    gop.bytes = 0;
    diskBytes -= std::min<uint64_t>(diskBytes, gop.chunkBytes);
    gop.chunkBytes = 0;
    gop.chunk.reset();  // deletes the .rbuf file unless a snapshot still pins it
    gop.sealed = false;
    gop.sealing = false;
}

void BufferState::RecomputeLatestVideoEnd() {
    latestVideoEndUs = AV_NOPTS_VALUE;
    for (const BufferedGop& gop : gops) {
        if (gop.videoEndUs != AV_NOPTS_VALUE &&
            (latestVideoEndUs == AV_NOPTS_VALUE || gop.videoEndUs > latestVideoEndUs))
            latestVideoEndUs = gop.videoEndUs;
    }
}

// -----------------------------------------------------------------------------------------------------------------
// Stats and reset
// -----------------------------------------------------------------------------------------------------------------

ReplayBuffer::Stats BufferState::Stats() const {
    ReplayBuffer::Stats stats;
    // The reported span is the one a save would clip, measured from the keyframe that opens it - not from the GOP
    // retained in front of that keyframe, which only carries the head audio the clip start needs.
    if (!gops.empty() && latestVideoEndUs != AV_NOPTS_VALUE) {
        const int64_t clipStartUs = gops[SelectStartGop(gops, latestVideoEndUs, durationUs)].videoStartUs;
        if (clipStartUs != AV_NOPTS_VALUE)
            stats.bufferedDurationUs = std::max<int64_t>(0, latestVideoEndUs - clipStartUs);
    }
    stats.bufferedBytes = ramBytes + diskBytes;
    stats.gopCount = static_cast<uint32_t>(gops.size());
    stats.packetCount = packetCount;
    uint32_t chunks = 0;
    for (const BufferedGop& gop : gops) {
        if (gop.chunk)
            ++chunks;
    }
    stats.diskChunkCount = chunks;
    stats.trimmedByMemoryCap = trimmedByMemoryCap;
    stats.trimmedByDiskCap = trimmedByDiskCap;
    stats.storageWriteError = storageWriteError;
    return stats;
}

void BufferState::ClearBuffered() {
    // Only the buffered data goes. `nextGopId` keeps climbing for the life of this buffer and the generation moves
    // on, so a chunk still pinned by an in-flight save can never be overwritten by a later GOP of this same session.
    ++bufferGeneration;
    for (BufferedGop& gop : gops)
        ReleaseGop(gop);
    gops.clear();
    for (BufferedPacket& staged : stagedAudio)
        ReleasePacket(staged);
    stagedAudio.clear();
    for (PendingChunkSeal& seal : pendingSeals) {
        for (AVPacket* packet : seal.packets)
            av_packet_free(&packet);
    }
    pendingSeals.clear();
    ramBytes = 0;
    diskBytes = 0;
    packetCount = 0;
    latestVideoEndUs = AV_NOPTS_VALUE;
    haveKeyframe = false;
    trimmedByMemoryCap = false;
    trimmedByDiskCap = false;
}

void BufferState::Reset() {
    ClearBuffered();
    for (StreamDescriptor& descriptor : streams)
        descriptor.Release();
    streams.clear();
    storageWriteError = false;
    memoryCapLogs = 0;
    diskCapLogs = 0;
    evictionLogs = 0;
    writeErrorLogs = 0;
    configured = false;
    diskMode = false;
    videoStreamIndex = -1;
    durationUs = 0;
    directory.clear();
}

}  // namespace replay_detail

// -----------------------------------------------------------------------------------------------------------------
// Public surface
// -----------------------------------------------------------------------------------------------------------------

struct ReplayBuffer::Impl {
    mutable std::mutex mutex;
    replay_detail::BufferState state;
};

ReplayBuffer::ReplayBuffer() : impl_(std::make_unique<Impl>()) {}

ReplayBuffer::~ReplayBuffer() {
    if (impl_)
        Reset();
}

bool ReplayBuffer::Configure(const Config& config, const AVFormatContext* templateCtx, int videoStreamIndex) {
    if (!impl_)
        return false;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->state.Configure(config, templateCtx, videoStreamIndex);
}

bool ReplayBuffer::PushPacket(const AVPacket* packet) {
    if (!impl_)
        return false;
    std::vector<replay_detail::PendingChunkSeal> seals;
    std::filesystem::path probeDirectory;
    bool result = false;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        result = impl_->state.PushPacket(packet);
        seals = impl_->state.TakePendingSeals();
        if (!seals.empty() && impl_->state.config.diskFreeSafetyReserveBytes > 0)
            probeDirectory = impl_->state.directory;
    }
    if (seals.empty())
        return result;

    // The chunk write, its rename and the volume query all happen without the ring mutex: a stalled or dying
    // volume must never block packet intake. Intake only ever waits for the ref-counted shares taken above.
    uint64_t freeBytes = 0;
    bool queriedFree = false;
    for (replay_detail::PendingChunkSeal& seal : seals)
        replay_detail::WritePendingSeal(seal);
    if (!probeDirectory.empty())
        queriedFree = replay_detail::QueryFreeBytes(probeDirectory, &freeBytes);

    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->state.CompleteSeals(seals);
    if (!probeDirectory.empty())
        impl_->state.ApplyFreeSpaceReserve(queriedFree, freeBytes);
    return result;
}

bool ReplayBuffer::SnapshotForSave(std::unique_ptr<ReplaySnapshot>& outSnapshot) {
    outSnapshot.reset();
    if (!impl_)
        return false;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->state.SnapshotForSave(outSnapshot);
}

ReplayBuffer::Stats ReplayBuffer::GetStats() const {
    if (!impl_)
        return Stats{};
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->state.Stats();
}

bool ReplayBuffer::IsConfigured() const {
    if (!impl_)
        return false;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->state.configured;
}

void ReplayBuffer::Reset() {
    if (!impl_)
        return;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->state.Reset();
}

uint32_t ReplayBuffer::CleanupStaleDiskBuffers(const std::filesystem::path& bufferDirectory) {
    return replay_detail::CleanupStaleDiskBuffersIn(bufferDirectory);
}

std::filesystem::path ReplayBuffer::DefaultDiskBufferDirectory() {
    return replay_detail::DefaultDiskBufferDirectory();
}

}  // namespace ce::mux
