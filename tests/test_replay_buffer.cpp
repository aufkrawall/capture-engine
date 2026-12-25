// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// Ring behaviour of ce::mux::ReplayBuffer that needs no encoder: which packets survive, what a snapshot holds, and
// what the disk store creates, pins, evicts and sweeps. The container and A/V exactness of a saved clip is covered
// by test_replay_buffer_mux.cpp with real encoded tracks.

#include <gtest/gtest.h>

#include "mediaengine/mux/replay_buffer_internal.h"
#include "scoped_test_directory.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
}

namespace {

namespace fs = std::filesystem;

constexpr int kVideoFps = 30;
constexpr int kAudioSampleRate = 48000;
constexpr int kAudioFrameSamples = 1024;
constexpr int64_t kMicrosPerSecond = 1000000;

struct PacketDeleter {
    void operator()(AVPacket* packet) const { av_packet_free(&packet); }
};
using PacketPtr = std::unique_ptr<AVPacket, PacketDeleter>;

struct FormatDeleter {
    void operator()(AVFormatContext* context) const {
        if (context)
            avformat_free_context(context);
    }
};
using FormatPtr = std::unique_ptr<AVFormatContext, FormatDeleter>;

// A template stream description only: the muxer context is never opened, it just gives the streams a well-formed
// home (avformat_new_stream() expects an output format).
FormatPtr NewTemplateContext() {
    AVFormatContext* raw = nullptr;
    if (avformat_alloc_output_context2(&raw, nullptr, "matroska", nullptr) < 0 || !raw)
        return FormatPtr(nullptr);
    return FormatPtr(raw);
}

// A stream description without an encoder: the ring only reads codecpar, time bases and frame rates from it.
FormatPtr BuildTemplateContext(bool withAac = false) {
    FormatPtr format = NewTemplateContext();
    if (!format)
        return format;
    AVStream* video = avformat_new_stream(format.get(), nullptr);
    video->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    video->codecpar->codec_id = AV_CODEC_ID_MPEG4;
    video->codecpar->width = 64;
    video->codecpar->height = 64;
    video->codecpar->format = AV_PIX_FMT_YUV420P;
    video->time_base = AVRational{1, kVideoFps};
    video->avg_frame_rate = AVRational{kVideoFps, 1};
    AVStream* audio = avformat_new_stream(format.get(), nullptr);
    audio->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
    audio->codecpar->codec_id = withAac ? AV_CODEC_ID_AAC : AV_CODEC_ID_PCM_S16LE;
    audio->codecpar->sample_rate = kAudioSampleRate;
    audio->codecpar->ch_layout = AV_CHANNEL_LAYOUT_STEREO;
    audio->codecpar->block_align = withAac ? 0 : 4;
    audio->codecpar->initial_padding = withAac ? 1024 : 0;
    audio->time_base = AVRational{1, kAudioSampleRate};
    return format;
}

PacketPtr MakePacket(int streamIndex, int64_t pts, int64_t duration, int payloadBytes, bool keyframe) {
    PacketPtr packet(av_packet_alloc());
    if (!packet || av_new_packet(packet.get(), payloadBytes) < 0)
        return PacketPtr();
    if (packet->data && payloadBytes > 0)
        std::memset(packet->data, 0x5a, static_cast<size_t>(payloadBytes));
    packet->stream_index = streamIndex;
    packet->pts = pts;
    packet->dts = pts;
    packet->duration = duration;
    packet->flags = keyframe ? AV_PKT_FLAG_KEY : 0;
    return packet;
}

std::vector<fs::path> ChunkFiles(const fs::path& directory) {
    std::vector<fs::path> files;
    std::error_code error;
    if (!fs::is_directory(directory, error))
        return files;
    for (const fs::directory_entry& entry : fs::directory_iterator(directory, error)) {
        if (entry.path().extension() == L".rbuf")
            files.push_back(entry.path());
    }
    std::sort(files.begin(), files.end());
    return files;
}

void WritePlaceholder(const fs::path& path) {
    HANDLE handle = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return;
    const char payload[4] = {'x', 'x', 'x', 'x'};
    DWORD written = 0;
    WriteFile(handle, payload, sizeof(payload), &written, nullptr);
    CloseHandle(handle);
}

std::wstring ChunkName(uint32_t processId, uint32_t sessionId, uint32_t gopId) {
    return std::wstring(L"ce_replay_buf_p") + std::to_wstring(processId) + L"_s" + std::to_wstring(sessionId) + L"_g" +
           std::to_wstring(gopId) + L".rbuf";
}

class ReplayBufferTest : public ::testing::Test {
protected:
    void TearDown() override {
        buffer_.Reset();
        template_.reset();
    }

    ce::mux::ReplayBuffer::Config RamConfig(uint32_t seconds, uint64_t memoryCap = 512ull * 1024ull * 1024ull) {
        ce::mux::ReplayBuffer::Config config;
        config.durationSeconds = seconds;
        config.storage = ce::replay::StorageMode::kRam;
        config.maxMemoryBytes = memoryCap;
        // kRam must never resolve this, and never create it.
        config.bufferDirectory = directory_.path() / L"ram_buffer_never_created";
        return config;
    }

    ce::mux::ReplayBuffer::Config DiskConfig(uint32_t seconds, uint64_t maxDiskBytes = 0,
                                             uint64_t freeReserve = 0) {
        ce::mux::ReplayBuffer::Config config;
        config.durationSeconds = seconds;
        config.storage = ce::replay::StorageMode::kDisk;
        config.bufferDirectory = directory_.path() / L"chunks";
        config.maxDiskBytes = maxDiskBytes;
        config.diskFreeSafetyReserveBytes = freeReserve;
        return config;
    }

    void Configure(const ce::mux::ReplayBuffer::Config& config) {
        template_ = BuildTemplateContext();
        ASSERT_TRUE(template_ != nullptr);
        ASSERT_TRUE(buffer_.Configure(config, template_.get(), 0));
    }

    // Interleaved like a muxer delivers them: the ring assigns audio to the GOP that is open when it arrives.
    void PushSeconds(double seconds, int payloadBytes = 1024) {
        const int frames = static_cast<int>(seconds * kVideoFps);
        const int audioPackets = static_cast<int>(seconds * kAudioSampleRate / kAudioFrameSamples);
        // Whole microseconds, as the muxer's time base has them.
        const int64_t videoStepUs = kMicrosPerSecond / kVideoFps;
        const int64_t audioStepUs = kMicrosPerSecond * kAudioFrameSamples / kAudioSampleRate;
        int frame = 0;
        int audio = 0;
        while (frame < frames || audio < audioPackets) {
            const double nextVideoUs = frame < frames ? static_cast<double>(frame * videoStepUs) : 1e30;
            const double nextAudioUs = audio < audioPackets ? static_cast<double>(audio * audioStepUs) : 1e30;
            if (nextVideoUs <= nextAudioUs) {
                PacketPtr packet = MakePacket(0, frame, 1, payloadBytes, frame % kVideoFps == 0);
                ASSERT_TRUE(packet != nullptr);
                buffer_.PushPacket(packet.get());
                ++frame;
            } else {
                PacketPtr packet =
                    MakePacket(1, static_cast<int64_t>(audio) * kAudioFrameSamples, kAudioFrameSamples, payloadBytes,
                               false);
                ASSERT_TRUE(packet != nullptr);
                buffer_.PushPacket(packet.get());
                ++audio;
            }
        }
    }

    void PushVideoFrames(int count, int startFrame, int payloadBytes = 1024) {
        for (int frame = 0; frame < count; ++frame) {
            const int index = startFrame + frame;
            PacketPtr packet = MakePacket(0, index, 1, payloadBytes, index % kVideoFps == 0);
            ASSERT_TRUE(packet != nullptr);
            buffer_.PushPacket(packet.get());
        }
    }

    void PushAudioPackets(int count, int startIndex) {
        for (int index = 0; index < count; ++index) {
            PacketPtr packet = MakePacket(1, static_cast<int64_t>(startIndex + index) * kAudioFrameSamples,
                                          kAudioFrameSamples, 2048, false);
            ASSERT_TRUE(packet != nullptr);
            buffer_.PushPacket(packet.get());
        }
    }

    ce::test_support::ScopedTestDirectory directory_{"replay_buffer"};
    ce::mux::ReplayBuffer buffer_;
    FormatPtr template_;
};

// ---------------------------------------------------------------------------------------------------------------
// RAM mode
// ---------------------------------------------------------------------------------------------------------------

TEST_F(ReplayBufferTest, RamModeNeverCreatesAFileOrADirectory) {
    Configure(RamConfig(2));
    PushSeconds(4.0);
    std::unique_ptr<ce::mux::ReplaySnapshot> snapshot;
    EXPECT_TRUE(buffer_.SnapshotForSave(snapshot));
    snapshot.reset();
    buffer_.Reset();

    EXPECT_FALSE(fs::exists(directory_.path() / L"ram_buffer_never_created"));
    size_t entries = 0;
    std::error_code error;
    for (const fs::directory_entry& entry : fs::directory_iterator(directory_.path(), error))
        (void)entry, ++entries;
    EXPECT_EQ(entries, 0u) << "kRam must not leave anything behind in its configured path";
}

TEST_F(ReplayBufferTest, RamModeRollsTheWindowAndKeepsAtLeastTwoGops) {
    Configure(RamConfig(2));
    PushSeconds(5.0);
    const ce::mux::ReplayBuffer::Stats stats = buffer_.GetStats();
    EXPECT_GE(stats.gopCount, 2u);
    EXPECT_LE(stats.gopCount, 3u);
    EXPECT_LE(stats.bufferedDurationUs, 2 * kMicrosPerSecond + kMicrosPerSecond / kVideoFps);
    EXPECT_GT(stats.bufferedDurationUs, 0);
    EXPECT_FALSE(stats.trimmedByMemoryCap);
    EXPECT_FALSE(stats.trimmedByDiskCap);
    EXPECT_EQ(stats.diskChunkCount, 0u);
    EXPECT_TRUE(ChunkFiles(directory_.path()).empty());
}

// Every video frame of a surviving source, in decode order: the first must be the GOP's keyframe and the rest must
// follow it one frame at a time. A mid-GOP eviction would show up here as a missing or non-key picture.
void ExpectIntactDecodeChains(const ce::mux::ReplaySnapshot& snapshot, int videoStream) {
    ASSERT_TRUE(snapshot.impl);
    ASSERT_FALSE(snapshot.impl->sources.empty());
    for (const ce::mux::ReplaySnapshot::Impl::Source& source : snapshot.impl->sources) {
        EXPECT_EQ(source.chunk, nullptr) << "a RAM snapshot never references a chunk file";
        int64_t previousPts = AV_NOPTS_VALUE;
        bool sawKeyframeFirst = false;
        for (const AVPacket* packet : source.packets) {
            if (!packet || packet->stream_index != videoStream)
                continue;
            if (previousPts == AV_NOPTS_VALUE) {
                EXPECT_NE(packet->flags & AV_PKT_FLAG_KEY, 0) << "a surviving GOP must open on its keyframe";
                sawKeyframeFirst = true;
            } else {
                EXPECT_EQ(packet->pts, previousPts + 1) << "the decode chain has a hole";
            }
            previousPts = packet->pts;
        }
        EXPECT_TRUE(sawKeyframeFirst);
    }
}

TEST_F(ReplayBufferTest, RamCapEvictsWholeGopsAndKeepsEveryDecodeChainIntact) {
    // 1 KiB packets: one GOP is well under the cap, so the budget is met by dropping whole GOPs and nothing else.
    const uint64_t cap = 200ull * 1024ull;
    Configure(RamConfig(30, cap));
    PushSeconds(5.0);
    const ce::mux::ReplayBuffer::Stats stats = buffer_.GetStats();
    EXPECT_TRUE(stats.trimmedByMemoryCap);
    EXPECT_LE(stats.bufferedBytes, cap);
    EXPECT_GE(stats.gopCount, 1u) << "the active GOP is never evicted by the RAM cap";
    EXPECT_LE(stats.gopCount, 3u);
    EXPECT_TRUE(ChunkFiles(directory_.path()).empty()) << "kRam never spills to disk";

    std::unique_ptr<ce::mux::ReplaySnapshot> snapshot;
    ASSERT_TRUE(buffer_.SnapshotForSave(snapshot));
    EXPECT_NO_FATAL_FAILURE(ExpectIntactDecodeChains(*snapshot, 0));
}

TEST_F(ReplayBufferTest, RamCapBelowASingleGopReportsTheOverrunWithoutCuttingTheChain) {
    // A budget smaller than one GOP: the GOP is kept whole and the overrun is reported, never repaired by dropping
    // frames out of the middle of the chain.
    const uint64_t cap = 16ull * 1024ull;
    Configure(RamConfig(30, cap));
    PushSeconds(2.0);
    const ce::mux::ReplayBuffer::Stats stats = buffer_.GetStats();
    EXPECT_TRUE(stats.trimmedByMemoryCap);
    EXPECT_EQ(stats.gopCount, 1u);
    EXPECT_GT(stats.bufferedBytes, cap) << "the single GOP cannot be cut to the budget";

    std::unique_ptr<ce::mux::ReplaySnapshot> snapshot;
    ASSERT_TRUE(buffer_.SnapshotForSave(snapshot));
    EXPECT_NO_FATAL_FAILURE(ExpectIntactDecodeChains(*snapshot, 0));
}

TEST_F(ReplayBufferTest, SnapshotHonoursClearAfterSaveAndKeepsBuffering) {
    ce::mux::ReplayBuffer::Config config = RamConfig(2);
    config.clearAfterSave = true;
    Configure(config);
    PushSeconds(3.0);

    std::unique_ptr<ce::mux::ReplaySnapshot> snapshot;
    ASSERT_TRUE(buffer_.SnapshotForSave(snapshot));
    ASSERT_TRUE(snapshot != nullptr);
    EXPECT_GT(snapshot->impl->durationUs, 0);
    EXPECT_FALSE(snapshot->impl->sources.empty());
    EXPECT_TRUE(buffer_.IsConfigured()) << "clearing after a save must not disable the ring";
    EXPECT_EQ(buffer_.GetStats().gopCount, 0u);
    EXPECT_EQ(buffer_.GetStats().packetCount, 0u);

    // Buffering resumes as soon as the next keyframe arrives.
    PushVideoFrames(kVideoFps, kVideoFps);
    PushAudioPackets(40, 48);
    EXPECT_EQ(buffer_.GetStats().gopCount, 1u);
}

TEST_F(ReplayBufferTest, SnapshotWithoutClearAfterSaveLeavesTheRingIntact) {
    Configure(RamConfig(2));
    PushSeconds(3.0);
    const ce::mux::ReplayBuffer::Stats before = buffer_.GetStats();
    std::unique_ptr<ce::mux::ReplaySnapshot> snapshot;
    ASSERT_TRUE(buffer_.SnapshotForSave(snapshot));
    const ce::mux::ReplayBuffer::Stats after = buffer_.GetStats();
    EXPECT_EQ(after.gopCount, before.gopCount);
    EXPECT_EQ(after.packetCount, before.packetCount);
    EXPECT_EQ(after.bufferedBytes, before.bufferedBytes);
}

TEST_F(ReplayBufferTest, SnapshotStartsAtTheNewestKeyframeInsideTheWindow) {
    Configure(RamConfig(2));
    PushSeconds(5.0);
    std::unique_ptr<ce::mux::ReplaySnapshot> snapshot;
    ASSERT_TRUE(buffer_.SnapshotForSave(snapshot));
    ASSERT_TRUE(snapshot != nullptr);
    // A two second window over one second GOPs starts at a whole keyframe, never at a mid-GOP frame.
    EXPECT_EQ(snapshot->impl->clipStartPts % kVideoFps, 0);
    EXPECT_GT(snapshot->impl->clipStartUs, 0);
    EXPECT_LE(snapshot->impl->durationUs, 2 * kMicrosPerSecond + kMicrosPerSecond / kVideoFps);
    EXPECT_GE(snapshot->impl->firstClipSource, 1u) << "the GOP before the clip start comes along for its head audio";
}

TEST_F(ReplayBufferTest, ConcurrentPushAndSnapshotStayConsistent) {
    Configure(RamConfig(2));
    std::atomic<bool> stop{false};
    std::atomic<bool> pushed{false};
    std::thread pusher([this, &stop, &pushed] {
        int frame = 0;
        int audio = 0;
        while (!stop.load(std::memory_order_relaxed)) {
            PacketPtr video = MakePacket(0, frame, 1, 4096, frame % kVideoFps == 0);
            if (video)
                buffer_.PushPacket(video.get());
            PacketPtr sound = MakePacket(1, static_cast<int64_t>(audio) * kAudioFrameSamples, kAudioFrameSamples, 1024,
                                         false);
            if (sound)
                buffer_.PushPacket(sound.get());
            ++frame;
            ++audio;
            pushed.store(true, std::memory_order_release);
        }
    });
    // 64 snapshots of an empty ring finish faster than the producer thread gets scheduled, which would leave the
    // final assertions looking at a buffer nothing ever pushed into.
    while (!pushed.load(std::memory_order_acquire))
        std::this_thread::yield();
    for (int attempt = 0; attempt < 64; ++attempt) {
        std::unique_ptr<ce::mux::ReplaySnapshot> snapshot;
        buffer_.SnapshotForSave(snapshot);
        EXPECT_LT(buffer_.GetStats().gopCount, 1000u);
        snapshot.reset();
    }
    stop.store(true, std::memory_order_relaxed);
    pusher.join();
    EXPECT_TRUE(buffer_.IsConfigured());
    EXPECT_GE(buffer_.GetStats().packetCount, 1u);
}

TEST_F(ReplayBufferTest, AudioBeforeTheFirstKeyframeIsStagedUntilOneArrives) {
    Configure(RamConfig(2));
    PushAudioPackets(8, 0);  // audio only: nothing anchors a clip yet
    EXPECT_EQ(buffer_.GetStats().gopCount, 0u);
    PushVideoFrames(kVideoFps, kVideoFps);  // the first keyframe opens the ring
    ASSERT_EQ(buffer_.GetStats().gopCount, 1u);
    EXPECT_GT(buffer_.GetStats().packetCount, 1u);
    std::unique_ptr<ce::mux::ReplaySnapshot> snapshot;
    EXPECT_TRUE(buffer_.SnapshotForSave(snapshot));
}

TEST_F(ReplayBufferTest, ConfigureRejectsAVideoIndexThatIsNotVideo) {
    template_ = BuildTemplateContext();
    ASSERT_TRUE(template_ != nullptr);
    EXPECT_FALSE(buffer_.Configure(RamConfig(2), template_.get(), 1));
    EXPECT_FALSE(buffer_.IsConfigured());
    EXPECT_FALSE(buffer_.PushPacket(nullptr));
}

// ---------------------------------------------------------------------------------------------------------------
// Disk mode
// ---------------------------------------------------------------------------------------------------------------

TEST_F(ReplayBufferTest, DiskModeWritesChunksIntoTheConfiguredDirectory) {
    Configure(DiskConfig(2));
    PushSeconds(5.0);
    const ce::mux::ReplayBuffer::Stats stats = buffer_.GetStats();
    EXPECT_GE(stats.diskChunkCount, 1u);
    EXPECT_FALSE(stats.storageWriteError);
    const std::vector<fs::path> chunks = ChunkFiles(directory_.path() / L"chunks");
    EXPECT_EQ(chunks.size(), static_cast<size_t>(stats.diskChunkCount));
    for (const fs::path& chunk : chunks) {
        EXPECT_EQ(chunk.filename().wstring().rfind(L"ce_replay_buf_p", 0), 0u);
        EXPECT_GT(fs::file_size(chunk), 0u);
    }
}

TEST_F(ReplayBufferTest, DiskModeEvictsChunksWithTheWindowAndResetRemovesTheRest) {
    Configure(DiskConfig(2));
    PushSeconds(6.0);
    const size_t retained = ChunkFiles(directory_.path() / L"chunks").size();
    EXPECT_LE(retained, 3u) << "a two second window over one second GOPs cannot keep six chunks";
    buffer_.Reset();
    EXPECT_TRUE(ChunkFiles(directory_.path() / L"chunks").empty());
    EXPECT_FALSE(buffer_.IsConfigured());
}

TEST_F(ReplayBufferTest, DiskModeKeepsPinnedChunksReadableUntilTheSnapshotIsReleased) {
    Configure(DiskConfig(4));
    PushSeconds(5.0);
    const fs::path chunks = directory_.path() / L"chunks";
    ASSERT_FALSE(ChunkFiles(chunks).empty());

    std::unique_ptr<ce::mux::ReplaySnapshot> snapshot;
    ASSERT_TRUE(buffer_.SnapshotForSave(snapshot));
    ASSERT_TRUE(snapshot != nullptr);
    buffer_.Reset();  // deletes every chunk no snapshot holds
    const std::vector<fs::path> pinned = ChunkFiles(chunks);
    EXPECT_FALSE(pinned.empty()) << "a running save keeps its chunks on disk";

    snapshot.reset();
    EXPECT_TRUE(ChunkFiles(chunks).empty()) << "the last owner deletes the chunk";
}

TEST_F(ReplayBufferTest, DiskClearAfterSaveNeverOverwritesAChunkAPinnedSnapshotReads) {
    ce::mux::ReplayBuffer::Config config = DiskConfig(2);
    config.clearAfterSave = true;
    Configure(config);
    PushSeconds(4.0);
    const fs::path chunks = directory_.path() / L"chunks";
    const std::vector<fs::path> pinned = ChunkFiles(chunks);
    ASSERT_FALSE(pinned.empty());

    std::unique_ptr<ce::mux::ReplaySnapshot> first;
    ASSERT_TRUE(buffer_.SnapshotForSave(first));  // clearAfterSave drops the ring but pins these files
    ASSERT_TRUE(first != nullptr);
    ASSERT_TRUE(buffer_.IsConfigured());

    // A second window of GOPs after the clear: a reused GOP id would rename a new chunk onto a pinned file.
    PushSeconds(4.0);
    std::unique_ptr<ce::mux::ReplaySnapshot> second;
    ASSERT_TRUE(buffer_.SnapshotForSave(second));

    for (const fs::path& file : pinned)
        EXPECT_TRUE(fs::exists(file)) << file.filename().wstring() << " was taken over by a later GOP";
    EXPECT_GT(ChunkFiles(chunks).size(), pinned.size()) << "the new GOPs need chunk names of their own";

    first.reset();
    second.reset();
    buffer_.Reset();
    EXPECT_TRUE(ChunkFiles(chunks).empty());
}

TEST_F(ReplayBufferTest, DiskModeEnforcesTheByteBudgetAndFlagsIt) {
    Configure(DiskConfig(30, 64ull * 1024ull, 0));
    PushSeconds(3.0, 8 * 1024);
    const ce::mux::ReplayBuffer::Stats stats = buffer_.GetStats();
    EXPECT_TRUE(stats.trimmedByDiskCap);
    EXPECT_LE(stats.diskChunkCount, 1u);
}

TEST_F(ReplayBufferTest, DiskModeEnforcesTheFreeSpaceReserveAndFlagsIt) {
    // A reserve no volume can satisfy: every unpinned chunk has to go, which is deterministic on any disk.
    Configure(DiskConfig(30, 0, UINT64_MAX / 2));
    PushSeconds(4.0);
    const ce::mux::ReplayBuffer::Stats stats = buffer_.GetStats();
    EXPECT_TRUE(stats.trimmedByDiskCap);
    EXPECT_LE(stats.diskChunkCount, 1u);
    buffer_.Reset();
    EXPECT_TRUE(ChunkFiles(directory_.path() / L"chunks").empty());
}

TEST_F(ReplayBufferTest, CleanupStaleDiskBuffersRemovesOnlyDeadOwners) {
    const fs::path chunks = directory_.path() / L"stale";
    fs::create_directories(chunks);
    const fs::path deadOwner = chunks / ChunkName(4294967000u, 7, 1);
    const fs::path liveOwner = chunks / ChunkName(GetCurrentProcessId(), 7, 1);
    const fs::path foreign = chunks / L"unrelated.rbuf";
    WritePlaceholder(deadOwner);
    WritePlaceholder(liveOwner);
    WritePlaceholder(foreign);
    ASSERT_TRUE(fs::exists(deadOwner));

    EXPECT_EQ(ce::mux::ReplayBuffer::CleanupStaleDiskBuffers(chunks), 1u);
    EXPECT_FALSE(fs::exists(deadOwner));
    EXPECT_TRUE(fs::exists(liveOwner)) << "a live process owns its chunks";
    EXPECT_TRUE(fs::exists(foreign)) << "only this ring's file names are swept";

    EXPECT_EQ(ce::mux::ReplayBuffer::CleanupStaleDiskBuffers(directory_.path() / L"absent"), 0u);
}

TEST_F(ReplayBufferTest, DefaultDiskBufferDirectoryIsUnderTheTempFolder) {
    const fs::path directory = ce::mux::ReplayBuffer::DefaultDiskBufferDirectory();
    ASSERT_FALSE(directory.empty());
    EXPECT_EQ(directory.filename().wstring(), L"replay_buffer");
    EXPECT_EQ(directory.parent_path().filename().wstring(), L"CaptureEngine");
}

}  // namespace
