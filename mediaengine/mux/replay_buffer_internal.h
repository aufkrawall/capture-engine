// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// Internals of the replay ring shared by its translation units: the buffered packet/GOP records, the
// disk-chunk file format, and the remux plan the saver builds before it writes a single byte.
// replay_buffer.h is the only public surface; nothing here is exported.

#include "mediaengine/mux/replay_buffer.h"

#include <algorithm>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/mathematics.h>
}

namespace ce::mux {

namespace replay_detail {

// ---------------------------------------------------------------------------------------------------------------
// Ring tuning
// ---------------------------------------------------------------------------------------------------------------

// Book-keeping cost of one buffered packet beside its payload: the AVPacket itself, the record, and allocator slack.
inline constexpr uint64_t kBufferedPacketOverheadBytes = 64;

// Audio kept before a keyframe survives in staging only this long past the GOP start (compressors prime with one
// frame; older packets cannot warm a decoder that the clip does not start at).
inline constexpr int64_t kAudioPrerollMarginUs = 250000;

// A pre-keyframe audio staging deque is small on purpose: it only has to hold the frames that overlap the very first
// keyframe, so the first GOP is not silent.
inline constexpr size_t kMaxStagedAudioPackets = 32;
inline constexpr uint64_t kMaxStagedAudioBytes = 512ull * 1024ull;

// One free-space query per sealed chunk, and that query plus the chunk write itself happen outside the ring mutex
// (replay_buffer.cpp) so a slow volume never holds the ring lock across snapshots or telemetry reads.

inline constexpr char kChunkMagic[4] = {'C', 'E', 'R', 'B'};
inline constexpr uint16_t kChunkFormatVersion = 1;

// ---------------------------------------------------------------------------------------------------------------
// Small shared conversions (the same definitions recording_recovery.cpp uses for its cut)
// ---------------------------------------------------------------------------------------------------------------

inline int64_t TimestampToUs(int64_t value, AVRational timeBase) {
    if (value == AV_NOPTS_VALUE || timeBase.num <= 0 || timeBase.den <= 0)
        return AV_NOPTS_VALUE;
    return av_rescale_q(value, timeBase, AVRational{1, AV_TIME_BASE});
}

inline int64_t UsToSamples(int64_t valueUs, int sampleRate) {
    if (valueUs == AV_NOPTS_VALUE || sampleRate <= 0)
        return AV_NOPTS_VALUE;
    return av_rescale_rnd(valueUs, sampleRate, AV_TIME_BASE, AV_ROUND_NEAR_INF);
}

// A packet's start (pts when present) and end (start + duration) in microseconds. Video packets without a duration
// last one frame of avg_frame_rate, exactly as recording_recovery.cpp measures a track end.
int64_t PacketStartUs(const AVPacket& packet, AVRational timeBase);
int64_t PacketEndUs(const AVPacket& packet, AVRational timeBase, bool video, AVRational avgFrameRate);

// The same measures for timestamps that are no longer inside a packet (a chunk record being planned, for example).
inline int64_t StartUsFromTimestamps(int64_t pts, int64_t dts, AVRational timeBase) {
    return TimestampToUs(pts != AV_NOPTS_VALUE ? pts : dts, timeBase);
}

inline int64_t EndUsFromTimestamps(int64_t pts, int64_t dts, int64_t duration, AVRational timeBase, bool video,
                                   AVRational avgFrameRate) {
    const int64_t startUs = StartUsFromTimestamps(pts, dts, timeBase);
    if (startUs == AV_NOPTS_VALUE)
        return AV_NOPTS_VALUE;
    int64_t value = duration;
    if (value <= 0 && video && avgFrameRate.num > 0 && avgFrameRate.den > 0)
        value = av_rescale_q(1, av_inv_q(avgFrameRate), timeBase);
    const int64_t durationUs =
        value > 0 ? std::max<int64_t>(0, av_rescale_q(value, timeBase, AVRational{1, AV_TIME_BASE})) : 0;
    return startUs + durationUs;
}

// A timestamp in audio samples of `sampleRate` (the time base every audio track is written in).
inline int64_t TimestampToSamples(int64_t value, AVRational timeBase, int sampleRate) {
    if (value == AV_NOPTS_VALUE || sampleRate <= 0 || timeBase.num <= 0 || timeBase.den <= 0)
        return AV_NOPTS_VALUE;
    return av_rescale_q_rnd(value, timeBase, AVRational{1, sampleRate},
                            static_cast<AVRounding>(AV_ROUND_NEAR_INF | AV_ROUND_PASS_MINMAX));
}

// PCM needs byte-exact trimming; the compressed codecs need container-level priming instead.
bool IsPcmCodec(const AVCodecParameters* parameters);

// AAC and Opus are overlap-add/MDCT coded: the decoder needs its predecessor's history for the first kept frame,
// so one preroll packet travels with the clip (its samples are discarded by the container priming).
bool NeedsDecoderPrerollPacket(AVCodecID codecId);

std::string Utf8Path(const std::filesystem::path& path);
// The leaf a log line may carry: never the user's directory layout (common/logging/log_privacy.h).
std::string LogPath(const std::filesystem::path& path);

// ---------------------------------------------------------------------------------------------------------------
// Ring records
// ---------------------------------------------------------------------------------------------------------------

struct StreamDescriptor {
    int index = -1;
    bool video = false;
    bool audio = false;
    AVCodecParameters* codecpar = nullptr;
    AVRational timeBase{0, 1};
    AVRational avgFrameRate{0, 1};
    int disposition = 0;
    AVDictionary* metadata = nullptr;
    int sampleRate = 0;

    void Release();
};

bool CloneStreamDescriptor(const StreamDescriptor& source, StreamDescriptor* destination);

struct BufferedPacket {
    AVPacket* packet = nullptr;  // owned; av_packet_clone shares the payload with the encoder's buffer
    int streamIndex = -1;
    int64_t startUs = AV_NOPTS_VALUE;
    int64_t endUs = AV_NOPTS_VALUE;
    uint64_t bytes = 0;
    bool video = false;
    bool keyframe = false;
};

struct DiskChunkGuard;

// One GOP of the ring. Packets stay in RAM until the GOP closes; in kDisk mode a closed GOP becomes an immutable
// `.rbuf` chunk and only the guard (its pin and its deleter) is retained.
struct BufferedGop {
    uint32_t gopId = 0;
    int64_t videoStartUs = AV_NOPTS_VALUE;  // the keyframe's pts in microseconds
    int64_t videoStartPts = AV_NOPTS_VALUE;  // the keyframe's pts in the video stream time base
    int64_t videoEndUs = AV_NOPTS_VALUE;
    int64_t audioEndUs = AV_NOPTS_VALUE;
    uint64_t bytes = 0;        // RAM bytes of `packets`
    uint64_t chunkBytes = 0;   // file size once sealed
    uint64_t packetCount = 0;  // packets represented by this GOP, RAM or on disk
    bool sealed = false;
    bool sealing = false;      // a chunk write is in flight on a worker that released the ring mutex
    std::shared_ptr<DiskChunkGuard> chunk;
    std::vector<BufferedPacket> packets;
};

// The GOP whose keyframe opens a save: the newest one that starts at or before `latestEndUs - durationUs`, so the clip
// covers the configured window. The ring keeps one GOP behind it (EvictForWindow) for the audio that straddles the clip
// start, so the result is normally >= 1 and everything before it is head audio, never video.
size_t SelectStartGop(const std::vector<BufferedGop>& gops, int64_t latestEndUs, int64_t durationUs);

// Owns one `.rbuf` chunk file. It is shared with every ReplaySnapshot that saved the chunk: the file is deleted when
// the last owner lets go, so a ring reset or an eviction can never pull data out from under a running save.
struct DiskChunkGuard {
    DiskChunkGuard(const std::filesystem::path& file, uint64_t fileBytes) : path(file), bytes(fileBytes) {}
    ~DiskChunkGuard();
    DiskChunkGuard(const DiskChunkGuard&) = delete;
    DiskChunkGuard& operator=(const DiskChunkGuard&) = delete;

    std::filesystem::path path;
    uint64_t bytes = 0;
};

// A closed GOP handed to the writer that runs outside the ring mutex. It holds ref-counted shares of the GOP's
// packets (never payload copies) plus the identity the ring uses to accept or discard the result afterwards.
struct PendingChunkSeal {
    uint32_t gopId = 0;
    uint32_t processId = 0;
    uint32_t sessionId = 0;
    uint64_t generation = 0;  // the ring generation that queued it; a Reset/ClearBuffered in between discards it
    int64_t videoStartPts = AV_NOPTS_VALUE;
    int64_t videoStartUs = AV_NOPTS_VALUE;
    std::filesystem::path file;
    std::vector<AVPacket*> packets;
    uint64_t bytes = 0;
    bool written = false;
    std::string detail;
};

// ---------------------------------------------------------------------------------------------------------------
// Disk chunk format (binary, little endian)
//   header: magic "CERB" (4) | version (2) | flags (2) | pid (4) | session (4) | gop id (4) | packet count (4)
//           | keyframe pts (8) | keyframe start us (8) | payload bytes (8)
//   packet: stream index (4) | flags (4) | pts (8) | dts (8) | duration (8) | side data count (4) | payload size (4)
//           | side data entries: type (4) | size (4) | bytes | payload
// Side data travels verbatim, so AV_PKT_DATA_SKIP_SAMPLES, AV_PKT_DATA_NEW_EXTRADATA and the HDR mastering/
// content-light entries survive a RAM eviction into a chunk and back out again.
// ---------------------------------------------------------------------------------------------------------------

struct ChunkSideData {
    int type = 0;
    std::vector<uint8_t> data;
};

struct ChunkPacketRecord {
    int streamIndex = -1;
    int flags = 0;
    int64_t pts = AV_NOPTS_VALUE;
    int64_t dts = AV_NOPTS_VALUE;
    int64_t duration = 0;
    int size = 0;
    size_t payloadOffset = 0;  // into ChunkFileImage::bytes
    std::vector<ChunkSideData> sideData;
};

struct ChunkFileImage {
    std::vector<uint8_t> bytes;
    std::vector<ChunkPacketRecord> packets;
    uint32_t gopId = 0;
    uint32_t processId = 0;
    uint32_t sessionId = 0;
    int64_t videoStartPts = AV_NOPTS_VALUE;
    int64_t videoStartUs = AV_NOPTS_VALUE;
    uint64_t payloadBytes = 0;
    void Clear();
};

std::filesystem::path ChunkFilePath(const std::filesystem::path& directory, uint32_t processId, uint32_t sessionId,
                                    uint32_t gopId);
bool WriteChunkFile(const std::filesystem::path& file, uint32_t processId, uint32_t sessionId, uint32_t gopId,
                    int64_t videoStartPts, int64_t videoStartUs, const std::vector<AVPacket*>& packets,
                    uint64_t* outBytes, std::string* detail);
// Writes one queued seal. Runs outside the ring mutex; the caller re-acquires it to publish the result.
void WritePendingSeal(PendingChunkSeal& seal);
bool LoadChunkFile(const std::filesystem::path& file, ChunkFileImage* image, std::string* detail);
bool QueryFreeBytes(const std::filesystem::path& directory, uint64_t* freeBytes);
std::filesystem::path DefaultDiskBufferDirectory();
uint32_t CleanupStaleDiskBuffersIn(const std::filesystem::path& directory);

// ---------------------------------------------------------------------------------------------------------------
// Remux plan: derived from snapshot packet timestamps before any byte is written
// ---------------------------------------------------------------------------------------------------------------

struct AudioPacketTiming {
    size_t globalIndex = 0;   // position in the snapshot packet stream
    int64_t samples = AV_NOPTS_VALUE;  // pts in {1, sampleRate}
    int64_t dts = AV_NOPTS_VALUE;      // dts in {1, sampleRate}
    int64_t durationSamples = 0;
    // The source packet's own AV_PKT_DATA_SKIP_SAMPLES end skip, in samples. A fixed-frame encoder trims the packet's
    // duration by its end padding and reports the trimmed samples here, so a packet that declares one is one codec
    // frame long while every other packet is as long as its duration says.
    int64_t endSkipSamples = 0;
    int size = 0;
};

struct AudioTrackPlan {
    int streamIndex = -1;
    int sampleRate = 0;
    bool pcm = false;
    bool structExact = false;  // the cut is representable in this container/codec pair
    int64_t clipStartSamples = 0;
    int64_t clipEndSamples = 0;
    int64_t targetSamples = 0;
    int64_t sourcePriming = 0;   // the source stream's own initial_padding, in samples
    int64_t cutStartSamples = 0; // where the clip starts in the packets' own timeline: time 0 of the written track
    int frontSkipSamples = 0;    // leading decoded samples the container must drop
    int64_t tailSkipSamples = 0; // trailing decoded samples the last packet carries too many
    size_t firstPacket = 0;      // index into the track's own timing list
    size_t lastPacket = 0;
};

enum class PacketActionKind : uint8_t {
    kDrop = 0,
    kWrite = 1,
    kPcmTrim = 2,  // write a sliced copy of the PCM payload
};

struct PacketAction {
    PacketActionKind kind = PacketActionKind::kDrop;
    int64_t pts = AV_NOPTS_VALUE;  // final, in the output stream's time base
    int64_t dts = AV_NOPTS_VALUE;
    int64_t duration = 0;
    int64_t leadBytes = 0;    // PCM: payload bytes to skip
    int64_t keepBytes = -1;   // PCM: payload bytes to keep (-1 = all)
    int64_t tailSkipSamples = 0;  // compressed: AV_PKT_DATA_SKIP_SAMPLES end skip on this packet
};

struct SnapshotPacketView {
    int streamIndex = -1;
    int flags = 0;
    int64_t pts = AV_NOPTS_VALUE;
    int64_t dts = AV_NOPTS_VALUE;
    int64_t duration = 0;
    int size = 0;
    // The packet's own AV_PKT_DATA_SKIP_SAMPLES end skip, read without materializing the packet: the remux plan needs
    // it to size the last packet of an audio track (its duration may already be trimmed by it).
    int64_t endSkipSamples = 0;
    size_t sourceIndex = 0;  // which snapshot source this packet came from
    // Set only when the caller asked for a materialized packet: a mutable AVPacket owned by the source and valid
    // until the next Next() call. RAM sources hand out the snapshot's own packet, chunks a freshly decoded one.
    AVPacket* packet = nullptr;
};

// Streams the snapshot's packets in stored order. Chunk sources are read one file at a time, so a save never needs
// more than a single chunk in memory beside its own output buffer.
class SnapshotPacketSource {
public:
    explicit SnapshotPacketSource(ReplaySnapshot& snapshot);
    ~SnapshotPacketSource();
    SnapshotPacketSource(const SnapshotPacketSource&) = delete;
    SnapshotPacketSource& operator=(const SnapshotPacketSource&) = delete;

    // False means "no more packets"; a non-empty *detail then explains which chunk could not be read.
    bool Next(bool materialize, SnapshotPacketView* out, std::string* detail);
    void Rewind();

private:
    bool LoadCurrentChunk(std::string* detail);
    void ReleaseImage();

    ReplaySnapshot& snapshot_;
    size_t sourceIndex_ = 0;
    size_t packetIndex_ = 0;
    bool imageLoaded_ = false;
    ChunkFileImage image_;
    AVPacket* packet_ = nullptr;
};

enum class PlanStatus : uint8_t {
    kPlanned = 0,
    kEmpty,     // nothing buffered that could form a clip
    kCanceled,  // the caller asked to stop
    kFailed,    // a chunk could not be read back
};

// Builds the per-packet actions for one snapshot. Implemented in replay_buffer_remux_plan.cpp and its audio unit.
PlanStatus BuildRemuxPlan(ReplaySnapshot& snapshot, std::vector<PacketAction>* actions,
                          std::vector<AudioTrackPlan>* audioPlans, int64_t* clipStartUs, int64_t* commonEndUs,
                          uint64_t* videoPackets, std::string* detail, const volatile long* cancel);

bool PlanAudioTrack(const StreamDescriptor& stream, const std::vector<AudioPacketTiming>& timings, int64_t clipStartUs,
                    int64_t clipEndUs, AudioTrackPlan* plan);
void ApplyAudioPlan(const StreamDescriptor& stream, const AudioTrackPlan& plan,
                    const std::vector<AudioPacketTiming>& timings, std::vector<PacketAction>* actions);

// The time base a PacketAction's timestamps are expressed in: the source time base for video, decoded samples for
// audio. The output stream's own time base can differ once avformat_write_header() has run, so a writer has to
// rescale from here to the stream it writes into.
AVRational ActionTimeBase(const StreamDescriptor& stream);

// Live ring state. ReplayBuffer::Impl owns one of these behind its mutex; the translation units below add
// behaviour (RAM ring, disk chunks, snapshots) to the same state.
struct BufferState {
    ReplayBuffer::Config config;
    bool configured = false;
    bool diskMode = false;
    std::filesystem::path directory;
    int videoStreamIndex = -1;
    std::vector<StreamDescriptor> streams;
    uint32_t processId = 0;
    uint32_t sessionId = 0;

    std::vector<BufferedGop> gops;  // oldest first; the last one accumulates
    std::deque<BufferedPacket> stagedAudio;
    int64_t latestVideoEndUs = AV_NOPTS_VALUE;
    int64_t durationUs = 0;
    uint64_t ramBytes = 0;
    uint64_t diskBytes = 0;
    uint64_t packetCount = 0;
    bool haveKeyframe = false;
    bool trimmedByMemoryCap = false;
    bool trimmedByDiskCap = false;
    bool storageWriteError = false;
    uint32_t nextGopId = 1;  // strictly monotonic for the life of this buffer; never reused for a chunk name
    uint32_t memoryCapLogs = 0;
    uint32_t diskCapLogs = 0;
    uint32_t evictionLogs = 0;
    uint32_t writeErrorLogs = 0;
    uint64_t bufferGeneration = 0;  // bumped by every Reset/ClearBuffered so an in-flight chunk write is discarded
    std::vector<PendingChunkSeal> pendingSeals;

    bool Configure(const ReplayBuffer::Config& newConfig, const AVFormatContext* templateCtx, int videoStreamIndex);
    bool PushPacket(const AVPacket* packet);
    bool SnapshotForSave(std::unique_ptr<ReplaySnapshot>& outSnapshot);
    ReplayBuffer::Stats Stats() const;
    void Reset();

    bool MakeBuffered(const AVPacket& packet, const StreamDescriptor& descriptor, BufferedPacket* out) const;
    void ClearBuffered();  // drops every buffered packet but stays configured (clearAfterSave)
    void StartGop(BufferedPacket keyframe);
    void AppendToActiveGop(BufferedPacket packet);
    void StageAudio(BufferedPacket packet);
    void DrainStagedAudio();
    void TrimStagedAudio();
    void EvictForWindow();
    void EnforceMemoryCap();
    void DropOldestGop();
    void DropBufferedPacket(BufferedGop& gop, size_t index);
    void TrimOldestGopPreroll();
    void ReleaseGop(BufferedGop& gop);
    void ReleasePacket(BufferedPacket& packet);
    void RecomputeLatestVideoEnd();
    void WarnMemoryCap();

    // replay_buffer_disk_ring.cpp
    void CloseActiveGop();
    void QueueSeal(BufferedGop& gop);
    std::vector<PendingChunkSeal> TakePendingSeals();
    void CompleteSeals(std::vector<PendingChunkSeal>& seals);
    void EnforceDiskCaps();
    void ApplyFreeSpaceReserve(bool queried, uint64_t freeBytes);
};

}  // namespace replay_detail

// A snapshot taken from a live ring: stream metadata plus either ref-counted packet shares (RAM mode) or pinned
// chunk guards (Disk mode). The public header only carries the pImpl handle, so a TU that includes replay_buffer.h
// alone can own a std::unique_ptr<ReplaySnapshot>; the fields live here.
struct ReplaySnapshot::Impl {
    struct Source {
        std::shared_ptr<replay_detail::DiskChunkGuard> chunk;
        std::vector<AVPacket*> packets;
    };

    std::vector<replay_detail::StreamDescriptor> streams;
    std::vector<Source> sources;
    // The source that holds the clip's keyframe. Earlier sources are the GOP before it, carried only for the audio
    // that overlaps the keyframe (the head packet of every track), never for video.
    size_t firstClipSource = 0;
    int videoStreamIndex = -1;
    int64_t clipStartUs = 0;
    int64_t clipStartPts = AV_NOPTS_VALUE;
    int64_t latestEndUs = 0;
    int64_t durationUs = 0;
    uint64_t bytes = 0;
    uint64_t packetCount = 0;
    bool diskBacked = false;
};

}  // namespace ce::mux
