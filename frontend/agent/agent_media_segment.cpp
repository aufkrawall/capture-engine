// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The media_segment body of the desktop-user agent (see agent_media_segment.h for what it owes and why).
#include "frontend/agent/agent_media_segment.h"
#include "frontend/agent/agent_segment_audio.h"
#include "frontend/agent/agent_cache_folder.h"

#include <windows.h>

#if CE_WEBUI_MEDIA_SEGMENT
// The FFmpeg headers this build ships carry no `extern "C"` guard of their own (the mediaengine units wrap them the
// same way), so without this the body would reference mangled C++ names the import libraries do not export.
extern "C" {
#include <libavformat/avformat.h>
#include <libavutil/dict.h>
#include <libavutil/log.h>
#include <libavutil/mathematics.h>
}
#endif

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ce::frontend::agent {
namespace {

// One sweep deletes at most this many expired files, so the first segment after a long pause is not a directory walk
// of everything the cache ever held.
constexpr size_t kMaxSweptFiles = 256;

// An Ok reply's fields and strings, and a refusal's sentence, are the only things this body answers with.
bool HasArguments(const AgentFrame& request, size_t fields, size_t strings) {
    return request.fields.size() >= fields && request.strings.size() >= strings;
}

// The range one request names, in the terms the wire uses.
struct SegmentBounds {
    int64_t start_ms = 0;
    int64_t end_ms = 0;
    int64_t index = 0;
    int64_t count = 0;
};

#if CE_WEBUI_MEDIA_SEGMENT

// The file a request writes, named by the request itself: the same range, index and audio find the same file, so a page
// that asks twice rewrites nothing new and the tray reads what the reply names. The audio selection is part of the name
// because two pieces of one range with different sound are two files: one name would let the second request overwrite
// the piece the first reply named before the tray read it.
std::wstring SegmentFileName(std::string_view canonical, const SegmentBounds& bounds, int64_t selection) {
    uint64_t hash = 1469598103934665603ull;  // FNV-1a, 64-bit
    const auto mix = [&hash](std::string_view text) {
        for (const char byte : text) {
            hash ^= static_cast<unsigned char>(byte);
            hash *= 1099511628211ull;
        }
    };
    mix(canonical);
    const std::string numbers = std::to_string(bounds.start_ms) + "," + std::to_string(bounds.end_ms) + "," +
                                std::to_string(bounds.index) + "," + std::to_string(bounds.count) + "," +
                                std::to_string(selection);
    mix(numbers);
    std::string name;
    name.reserve(20);
    for (int shift = 60; shift >= 0; shift -= 4) {
        const unsigned digit = static_cast<unsigned>((hash >> shift) & 0xF);
        name.push_back(static_cast<char>(digit < 10 ? '0' + digit : 'a' + (digit - 10)));
    }
    return std::wstring(name.begin(), name.end()) + L".m4s";
}

bool WriteSegmentFile(const std::wstring& path, std::string_view bytes) {
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return false;
    size_t written = 0;
    bool ok = true;
    while (written < bytes.size()) {
        DWORD step = 0;
        const DWORD want = static_cast<DWORD>(bytes.size() - written);
        if (WriteFile(file, bytes.data() + written, want, &step, nullptr) == FALSE || step == 0) {
            ok = false;
            break;
        }
        written += step;
    }
    CloseHandle(file);
    if (!ok)
        DeleteFileW(path.c_str());
    return ok;
}

// Deletes the cache files a previous session left behind. The comparison is against the wall clock, because a file's
// last write is an absolute time and the refusal gate's clock is a monotonic count.
void SweepCache(const std::wstring& folder) {
    FILETIME now = {};
    GetSystemTimeAsFileTime(&now);
    ULARGE_INTEGER current = {};
    current.LowPart = now.dwLowDateTime;
    current.HighPart = now.dwHighDateTime;
    constexpr uint64_t kFileTimePerMs = 10000;  // 100 ns ticks
    const uint64_t lifetime = static_cast<uint64_t>(kSegmentCacheLifetimeMs) * kFileTimePerMs;
    WIN32_FIND_DATAW found = {};
    const std::wstring pattern = folder + L"\\*.m4s";
    const HANDLE search = FindFirstFileW(pattern.c_str(), &found);
    if (search == INVALID_HANDLE_VALUE)
        return;
    size_t deleted = 0;
    do {
        if (deleted >= kMaxSweptFiles)
            break;
        if ((found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
            continue;
        ULARGE_INTEGER stamp = {};
        stamp.LowPart = found.ftLastWriteTime.dwLowDateTime;
        stamp.HighPart = found.ftLastWriteTime.dwHighDateTime;
        if (stamp.QuadPart == 0 || current.QuadPart < stamp.QuadPart + lifetime)
            continue;
        const std::wstring path = folder + L"\\" + found.cFileName;
        if (DeleteFileW(path.c_str()) != FALSE)
            ++deleted;
    } while (FindNextFileW(search, &found) != FALSE);
    FindClose(search);
}

// The slice index 1..count covers, in milliseconds: the count equal parts of [start, end), so two builds of the page
// that ask for the same index ask for the same piece of media.
void SliceOf(const SegmentBounds& bounds, int64_t index, int64_t& begin_ms, int64_t& end_ms) {
    const int64_t span = bounds.end_ms - bounds.start_ms;
    begin_ms = bounds.start_ms + span * (index - 1) / bounds.count;
    end_ms = bounds.start_ms + span * index / bounds.count;
    if (end_ms <= begin_ms)
        end_ms = begin_ms + 1;  // a range shorter than its own count still names one millisecond per slice
}

// FFmpeg writes its diagnostics to stderr, and several demuxers name the file they could not read. This process logs
// through its own DebuggerLog lines and none of them may carry a path, so the level is quieted for one call and put
// back afterwards. The agent has one session running on one thread, so borrowing the global for a call is safe.
class QuietAvLog {
public:
    QuietAvLog() : previous_(av_log_get_level()) {
        av_log_set_level(AV_LOG_QUIET);
    }
    ~QuietAvLog() {
        av_log_set_level(previous_);
    }
    QuietAvLog(const QuietAvLog&) = delete;
    QuietAvLog& operator=(const QuietAvLog&) = delete;

private:
    int previous_ = 0;
};

struct InputCloser {
    void operator()(AVFormatContext* context) const {
        if (context != nullptr)
            avformat_close_input(&context);
    }
};
struct OutputCloser {
    void operator()(AVFormatContext* context) const {
        if (context != nullptr)
            avformat_free_context(context);
    }
};
struct PacketCloser {
    void operator()(AVPacket* packet) const {
        if (packet != nullptr)
            av_packet_free(&packet);
    }
};
using Input = std::unique_ptr<AVFormatContext, InputCloser>;
using Output = std::unique_ptr<AVFormatContext, OutputCloser>;
using Packet = std::unique_ptr<AVPacket, PacketCloser>;

// The write side of the output context: the muxer writes into this buffer and the segment's bytes are what it holds,
// so nothing touches the disk until the whole piece is built and its size is known.
struct MemorySink {
    std::vector<uint8_t> data;
    int64_t position = 0;
};

int SinkWrite(void* opaque, const uint8_t* buffer, int size) {
    auto* sink = static_cast<MemorySink*>(opaque);
    if (size <= 0 || sink->position < 0)
        return 0;
    const size_t end = static_cast<size_t>(sink->position) + static_cast<size_t>(size);
    if (sink->data.size() < end)
        sink->data.resize(end, 0);
    std::memcpy(sink->data.data() + static_cast<size_t>(sink->position), buffer, static_cast<size_t>(size));
    sink->position = static_cast<int64_t>(end);
    return size;
}

// The fragmented muxer patches its own boxes (the `mfro` at the end of a trailer names the fragments' offsets), so a
// seekable buffer is what it expects even though every write goes forward.
int64_t SinkSeek(void* opaque, int64_t offset, int whence) {
    auto* sink = static_cast<MemorySink*>(opaque);
    if ((whence & AVSEEK_SIZE) != 0)
        return static_cast<int64_t>(sink->data.size());
    int64_t target = 0;
    switch (whence & ~AVSEEK_FORCE) {
        case SEEK_SET:
            target = offset;
            break;
        case SEEK_CUR:
            target = sink->position + offset;
            break;
        case SEEK_END:
            target = static_cast<int64_t>(sink->data.size()) + offset;
            break;
        default:
            return -1;
    }
    if (target < 0)
        return -1;
    sink->position = target;
    return target;
}

// The AVIOContext's own struct is freed here; its buffer belongs to the vector the caller owns, and with
// AVFMT_FLAG_CUSTOM_IO set the output context never closes it.
struct IoOwner {
    AVIOContext* context = nullptr;
    ~IoOwner() {
        if (context != nullptr)
            avio_context_free(&context);
    }
};

// The time of the first keyframe of `video_index` from the input's current position, on that stream's time base, or
// AV_NOPTS_VALUE when the file holds none past it. Reads and drops the packets on the way.
int64_t FirstKeyframeStamp(AVFormatContext& input, int video_index, AVPacket& packet) {
    while (av_read_frame(&input, &packet) >= 0) {
        const bool key = packet.stream_index == video_index && (packet.flags & AV_PKT_FLAG_KEY) != 0;
        const int64_t stamp = packet.pts != AV_NOPTS_VALUE ? packet.pts : packet.dts;
        av_packet_unref(&packet);
        if (key && stamp != AV_NOPTS_VALUE)
            return stamp;
    }
    return AV_NOPTS_VALUE;
}

enum class BuildOutcome {
    Ok,
    OpenFailed,    // the demuxer could not read the container
    NoStreams,     // no video and no audio this build copies
    SeekFailed,    // the container has no index to seek with
    WriteFailed,   // the muxer, the encoder copy or the sink refused
    Empty,         // the slice holds no packet: the recording ends before it
    TooLarge,      // the piece is longer than kMaxSegmentBytes
    NoAudio,       // a track or a mix was named, and the recording holds no audio at all
    AudioTrack,    // the ordinal is past the last audio track the recording holds
    AudioFailed,   // the decoder or the encoder of the chosen audio refused (or this build has no such decoder)
    AudioMix       // two audio tracks are further apart than one segment can sum
};

struct BuiltSegment {
    BuildOutcome outcome = BuildOutcome::Ok;
    std::string bytes;
    bool sealed = false;
    int code = 0;            // the FFmpeg error behind a failure, 0 for the reasons that are not a library answer
    int64_t audio_tracks = 0;  // how many audio tracks the file holds, for the sentence an ordinal past them earns
};

// One range of one recording, re-muxed into the fragmented MP4 a Media Source player appends. Index 0 produces the init
// segment and no media at all; indices 1..count produce the slice, from the keyframe at or before its start. `selection`
// is the op's field 4: which audio the segment carries (agent_segment_audio.h owns that decision).
BuiltSegment BuildSegment(const std::wstring& path, const SegmentBounds& bounds, int64_t selection) {
    BuiltSegment built;
    std::string utf8;
    if (!WideToUtf8(path, utf8)) {
        built.outcome = BuildOutcome::OpenFailed;
        return built;
    }
    QuietAvLog quiet;
    AVFormatContext* raw_input = nullptr;
    const int opened = avformat_open_input(&raw_input, utf8.c_str(), nullptr, nullptr);
    if (opened < 0 || raw_input == nullptr) {
        built.outcome = BuildOutcome::OpenFailed;
        built.code = opened;
        return built;
    }
    Input input(raw_input);
    if (avformat_find_stream_info(input.get(), nullptr) < 0) {
        built.outcome = BuildOutcome::NoStreams;
        return built;
    }
    int video_index = -1;
    int audio_index = -1;
    for (unsigned index = 0; index < input->nb_streams; ++index) {
        const AVCodecParameters* parameters = input->streams[index]->codecpar;
        if (parameters == nullptr)
            continue;
        if (video_index < 0 && parameters->codec_type == AVMEDIA_TYPE_VIDEO)
            video_index = static_cast<int>(index);
        if (audio_index < 0 && parameters->codec_type == AVMEDIA_TYPE_AUDIO)
            audio_index = static_cast<int>(index);
    }
    if (video_index < 0 && audio_index < 0) {
        built.outcome = BuildOutcome::NoStreams;
        return built;
    }
    AVFormatContext* raw_output = nullptr;
    if (avformat_alloc_output_context2(&raw_output, nullptr, "mp4", nullptr) < 0 || raw_output == nullptr) {
        built.outcome = BuildOutcome::WriteFailed;
        return built;
    }
    Output output(raw_output);
    MemorySink sink;
    std::vector<uint8_t> io_buffer(64 * 1024);
    IoOwner io;
    io.context = avio_alloc_context(io_buffer.data(), static_cast<int>(io_buffer.size()), 1, &sink, nullptr, SinkWrite,
                                    SinkSeek);
    if (io.context == nullptr) {
        built.outcome = BuildOutcome::WriteFailed;
        return built;
    }
    output->pb = io.context;
    output->flags |= AVFMT_FLAG_CUSTOM_IO;

    // The tracks the segment carries: the container's first video stream, copied as it stands, and the one audio stream
    // the selection names - copied, or decoded and encoded, which is SegmentAudio's business and not this loop's.
    int video_output = -1;
    if (video_index >= 0) {
        const AVStream* source = input->streams[video_index];
        AVStream* target = avformat_new_stream(output.get(), nullptr);
        if (target == nullptr || avcodec_parameters_copy(target->codecpar, source->codecpar) < 0) {
            built.outcome = BuildOutcome::WriteFailed;
            return built;
        }
        // A copied stream's tag describes the demuxer that read it; the muxer picks its own for the container it writes.
        target->codecpar->codec_tag = 0;
        target->time_base = source->time_base;
        video_output = target->index;
    }
    // The slice's own span, read before the sound is configured because its end is the last sample this piece may write:
    // the audio unit stops the encoded stream there, so a converter's delay can never make the sound of one piece run
    // into the next.
    int64_t slice_begin_ms = 0;
    int64_t slice_end_ms = 0;
    SliceOf(bounds, bounds.index, slice_begin_ms, slice_end_ms);
    SegmentAudio audio;
    SegmentAudioFailure audio_failure;
    switch (audio.Configure(*input, *output, selection, slice_end_ms, audio_failure)) {
        case SegmentAudioOutcome::Ok:
            break;
        case SegmentAudioOutcome::NoAudio:
            built.outcome = BuildOutcome::NoAudio;
            return built;
        case SegmentAudioOutcome::OutOfRange:
            built.outcome = BuildOutcome::AudioTrack;
            built.audio_tracks = audio_failure.available;
            return built;
        case SegmentAudioOutcome::Encoder:
            built.outcome = BuildOutcome::AudioFailed;
            built.code = static_cast<int>(audio_failure.code);
            return built;
        case SegmentAudioOutcome::Mix:
            built.outcome = BuildOutcome::AudioMix;
            return built;
    }

    const bool init_only = bounds.index == 0;
    AVDictionary* options = nullptr;
    // empty_moov writes the movie box in the header, so the first bytes are the init segment a player appends first;
    // frag_keyframe cuts a new fragment at every keyframe, which is what makes one media segment decodable on its own.
    //
    // Every piece is written by a fresh muxer, and a player appends them all to one SourceBuffer, which places a
    // fragment at the decode time its `tfdt` names. So a piece has to carry the recording's own times, and the muxer's
    // defaults do the opposite: avoid_negative_ts=make_zero moves the first packet of every output to 0, and without
    // frag_discont the first fragment's tfdt is written relative to that packet. Three settings restore the file's
    // timeline: frag_discont writes the fragment's real decode time, use_editlist=0 keeps the movie free of an edit
    // list that no fragment of a fresh muxer could honour, and make_non_negative only moves a piece whose earliest
    // timestamp would be negative - the head of a recording whose encoder primes or reorders - rather than every piece.
    av_dict_set(&options, "movflags",
                init_only ? "empty_moov+default_base_moof" : "empty_moov+default_base_moof+frag_keyframe+frag_discont",
                0);
    av_dict_set(&options, "use_editlist", "0", 0);
    output->avoid_negative_ts = AVFMT_AVOID_NEG_TS_MAKE_NON_NEGATIVE;
    const int header = avformat_write_header(output.get(), &options);
    av_dict_free(&options);
    if (header < 0) {
        built.outcome = BuildOutcome::WriteFailed;
        built.code = header;
        return built;
    }
    const size_t init_bytes = sink.data.size();
    if (init_only) {
        built.bytes.assign(reinterpret_cast<const char*>(sink.data.data()), init_bytes);
        // No trailer: it would append a random-access index to the init bytes, and a player appends those to a
        // SourceBuffer that already carries the movie.
        if (built.bytes.empty())
            built.outcome = BuildOutcome::Empty;
        return built;
    }

    // The container's own span, when it carries one: a slice that begins at or past it has no packet to copy, and the
    // answer has to say so rather than seek to the last keyframe and send the media before the range.
    const int64_t duration_ms = input->duration > 0 ? input->duration / (AV_TIME_BASE / 1000) : 0;
    if (duration_ms > 0 && slice_begin_ms >= duration_ms) {
        built.outcome = BuildOutcome::Empty;
        return built;
    }
    constexpr AVRational kMicroseconds = {1, 1000000};
    const int seek_index = video_index >= 0 ? video_index : audio_index;
    const AVStream* seek_stream = input->streams[seek_index];
    const int64_t seek_target = av_rescale_q(slice_begin_ms * 1000, kMicroseconds, seek_stream->time_base);
    // Backwards to the keyframe at or before the slice: a segment that began mid-GOP could not be decoded on its own,
    // and the player reaches the slice it asked for by the timestamps the packets carry.
    const int sought = av_seek_frame(input.get(), seek_index, seek_target, AVSEEK_FLAG_BACKWARD);
    if (sought < 0) {
        built.outcome = BuildOutcome::SeekFailed;
        built.code = sought;
        return built;
    }
    Packet packet(av_packet_alloc());
    if (!packet) {
        built.outcome = BuildOutcome::WriteFailed;
        return built;
    }
    // Where the piece's picture begins - the keyframe the seek landed on, or the slice's start for a file without a
    // picture - and the sound from kSegmentAudioPrerollMs before it: the walk re-seeks there, so the encoder primes on
    // the file's own sound and the piece's kept sound reaches back to its first picture (SegmentAudio::SetStart). A file
    // with no earlier keyframe to seek to starts its sound where the picture does.
    const int64_t start_stamp = video_index >= 0 ? FirstKeyframeStamp(*input, video_index, *packet) : seek_target;
    int64_t audio_from_us = INT64_MIN;
    if (start_stamp != AV_NOPTS_VALUE) {
        audio.SetStart(start_stamp, seek_stream->time_base);
        audio_from_us = av_rescale_q(start_stamp, seek_stream->time_base, kMicroseconds) - kSegmentAudioPrerollMs * 1000;
        const int64_t preroll_target = av_rescale_q(audio_from_us, kMicroseconds, seek_stream->time_base);
        if (av_seek_frame(input.get(), seek_index, preroll_target, AVSEEK_FLAG_BACKWARD) < 0) {
            const int resought = av_seek_frame(input.get(), seek_index, start_stamp, AVSEEK_FLAG_BACKWARD);
            if (resought < 0) {
                built.outcome = BuildOutcome::SeekFailed;
                built.code = resought;
                return built;
            }
        }
    }
    // The picture's packets are written one behind: a container that stores no per-packet duration (Matroska's
    // SimpleBlock) hands them over with none, and the muxer then gives a fragment's last picture a single tick - a hole in
    // the player's buffered range at every piece boundary. The packet that follows is what says how long one lasted.
    Packet held(av_packet_alloc());
    if (!held) {
        built.outcome = BuildOutcome::WriteFailed;
        return built;
    }
    bool holding = false;
    const AVStream* video_source = video_index >= 0 ? input->streams[video_index] : nullptr;
    const auto release_held = [&](int64_t next_dts) -> int {
        if (!holding)
            return 0;
        holding = false;
        // Matroska stores presentation times only, so a demuxed picture may carry no decode time: its own time is then
        // the presentation one, exactly as the stamp the walk compares is. The successor's time always wins over the
        // packet's own duration: a demuxer that stored none invents one (a single tick, for a SimpleBlock), and the
        // muxer measures every other sample of a fragment the same way.
        const int64_t own = held->dts != AV_NOPTS_VALUE ? held->dts : held->pts;
        if (next_dts != AV_NOPTS_VALUE && own != AV_NOPTS_VALUE && next_dts > own)
            held->duration = next_dts - own;
        av_packet_rescale_ts(held.get(), video_source->time_base, output->streams[video_output]->time_base);
        held->stream_index = video_output;
        // Takes ownership of the packet's payload and blanks it, so the packet is not unreferenced here.
        return av_interleaved_write_frame(output.get(), held.get());
    };
    // A container interleaves its streams by time, not exactly: the first packet of one stream past the slice's end can
    // come before the last packets of another that still belong to it. So each stream ends on its own, and the walk
    // ends when every stream the piece carries has.
    bool keyframe_seen = video_index < 0;  // an audio-only file has no keyframe to wait for
    std::vector<char> carried(input->nb_streams, 0);
    size_t pending = 0;
    for (unsigned index = 0; index < input->nb_streams; ++index) {
        const int stream = static_cast<int>(index);
        if (stream == video_index || audio.Wants(stream)) {
            carried[index] = 1;
            ++pending;
        }
    }
    bool reached_end = false;
    int failure = 0;
    while (pending > 0 && av_read_frame(input.get(), packet.get()) >= 0) {
        const int source_index = packet->stream_index;
        const bool is_video = source_index == video_index;
        if (source_index < 0 || static_cast<unsigned>(source_index) >= input->nb_streams ||
            carried[static_cast<size_t>(source_index)] == 0) {
            av_packet_unref(packet.get());
            continue;
        }
        const AVStream* source = input->streams[source_index];
        // Decode order is what ends a stream: a reordered picture whose presentation lies past the end is still a
        // reference of the pictures before it, and the decode time is the one that only ever grows.
        const int64_t stamp = packet->dts != AV_NOPTS_VALUE ? packet->dts : packet->pts;
        // The sound runs kSegmentAudioOverlapMs past the slice so the next piece's first usable audio packet, which lies a
        // frame or two after its first sample, lands on sound this piece already gave the player.
        const int64_t end_ms = is_video ? slice_end_ms : slice_end_ms + kSegmentAudioOverlapMs;
        const int64_t limit = av_rescale_q(end_ms * 1000, kMicroseconds, source->time_base);
        if (stamp != AV_NOPTS_VALUE && stamp >= limit) {
            reached_end = true;
            carried[static_cast<size_t>(source_index)] = 0;
            --pending;
            if (is_video)
                failure = release_held(stamp);
            av_packet_unref(packet.get());
            if (failure < 0)
                break;
            continue;
        }
        if (!is_video && audio_from_us != INT64_MIN && packet->pts != AV_NOPTS_VALUE &&
            av_rescale_q(packet->pts + packet->duration, source->time_base, kMicroseconds) <= audio_from_us) {
            av_packet_unref(packet.get());  // sound that ends before the pre-roll: the previous piece's
            continue;
        }
        if (!keyframe_seen && is_video) {
            // The seek lands on a keyframe for a container that carries an index - the pre-roll's, which may be an
            // earlier one than the piece's. The picture's packets are dropped until the piece's own keyframe, so a
            // segment never starts with frames nothing can decode and never carries the GOP before its slice.
            const int64_t own = packet->pts != AV_NOPTS_VALUE ? packet->pts : packet->dts;
            if ((packet->flags & AV_PKT_FLAG_KEY) == 0 ||
                (start_stamp != AV_NOPTS_VALUE && own != AV_NOPTS_VALUE && own < start_stamp)) {
                av_packet_unref(packet.get());
                continue;
            }
            keyframe_seen = true;
        } else if (!keyframe_seen && audio_from_us == INT64_MIN) {
            // No picture start to pre-roll against: every audio packet is a keyframe, so only the picture opens the
            // gate, and the sound before it is the previous piece's.
            av_packet_unref(packet.get());
            continue;
        }
        if (!is_video) {
            // The audio unit copies the packet or decodes and encodes it, and always consumes the reference.
            const bool fed = audio.Feed(*packet, audio_failure);
            av_packet_unref(packet.get());
            if (!fed) {
                built.outcome = audio_failure.outcome == SegmentAudioOutcome::Mix ? BuildOutcome::AudioMix
                                                                                 : BuildOutcome::AudioFailed;
                built.code = static_cast<int>(audio_failure.code);
                return built;
            }
            continue;
        }
        failure = release_held(packet->dts != AV_NOPTS_VALUE ? packet->dts : packet->pts);
        if (failure < 0)
            break;
        av_packet_move_ref(held.get(), packet.get());
        holding = true;
    }
    // The recording's last picture, or one the walk did not reach a successor of: the container's own duration, or the
    // muxer's guess when it stored none.
    if (failure >= 0)
        failure = release_held(AV_NOPTS_VALUE);
    if (failure < 0) {
        built.outcome = BuildOutcome::WriteFailed;
        built.code = failure;
        return built;
    }
    // What the decoders and the encoder still hold is this slice's tail: it goes in before the trailer closes the file.
    if (!audio.Drain(audio_failure)) {
        built.outcome =
            audio_failure.outcome == SegmentAudioOutcome::Mix ? BuildOutcome::AudioMix : BuildOutcome::AudioFailed;
        built.code = static_cast<int>(audio_failure.code);
        return built;
    }
    const int trailer = av_write_trailer(output.get());
    if (trailer < 0) {
        built.outcome = BuildOutcome::WriteFailed;
        built.code = trailer;
        return built;
    }
    built.bytes.assign(sink.data.begin() + static_cast<std::ptrdiff_t>(init_bytes), sink.data.end());
    if (built.bytes.empty()) {
        built.outcome = BuildOutcome::Empty;
        return built;
    }
    if (built.bytes.size() > kMaxSegmentBytes) {
        built.outcome = BuildOutcome::TooLarge;
        return built;
    }
    // Sealed means "there was more media at or past this slice's end, or the slice reaches the recording's own end": a
    // player that reads 0 knows the next index has nothing to send.
    built.sealed = reached_end || (duration_ms > 0 && slice_end_ms >= duration_ms);
    return built;
}

#endif  // CE_WEBUI_MEDIA_SEGMENT

}  // namespace

AgentMediaSegment::AgentMediaSegment(AgentMediaSegmentOptions options) : options_(std::move(options)) {}

void AgentMediaSegment::Install(AgentService& service) {
    // One handler, and installing it is what changes this op's answer from the table's "not implemented in this build".
    service.SetHandler(AgentOp::MediaSegment, [this](const AgentFrame& request) { return MediaSegment(request); });
}

int64_t AgentMediaSegment::NowMs() const {
    if (options_.now_ms)
        return options_.now_ms();
    return static_cast<int64_t>(GetTickCount64());
}

void AgentMediaSegment::LogRefusal(const AgentFrame& request, const char* reason, int64_t code) {
    if (!options_.log)
        return;
    const std::string op = AgentOpName(static_cast<uint16_t>(request.op));
    std::string value(reason);
    if (code != 0)
        value += " (" + std::to_string(code) + ")";
    const auto verdict = refusal_gate_.Observe(op + "/" + reason, value, NowMs());
    if (!verdict)
        return;
    options_.log(1, "op " + op + " refused: " + value + ::ce::frontend::SuppressedNote(verdict.suppressed));
}

AgentFrame AgentMediaSegment::Reply(const AgentFrame& request, std::vector<int64_t> fields,
                                    std::vector<std::string> strings) const {
    AgentFrame reply;
    reply.request_id = request.request_id;
    reply.op = request.op;
    reply.status = AgentStatus::Ok;
    reply.fields = std::move(fields);
    reply.strings = std::move(strings);
    return reply;
}

AgentFrame AgentMediaSegment::Refuse(const AgentFrame& request, const AgentPathAnswer& answer) {
    std::string sentence = AgentPathRefusalSentence(answer.refusal);
    if (answer.win32 != 0)
        sentence += " (Win32 " + std::to_string(answer.win32) + ")";
    LogRefusal(request, AgentPathRefusalName(answer.refusal), static_cast<int64_t>(answer.win32));
    return MakeAgentRefusal(HeaderOf(request), AgentStatus::Refused, sentence);
}

AgentFrame AgentMediaSegment::Refuse(const AgentFrame& request, const char* reason, const std::string& sentence,
                                     int64_t code) {
    LogRefusal(request, reason, code);
    return MakeAgentRefusal(HeaderOf(request), AgentStatus::Refused, sentence);
}

const std::wstring& AgentMediaSegment::CacheDir() {
    if (cache_dir_resolved_)
        return cache_dir_;
    cache_dir_resolved_ = true;
    if (!options_.cache_dir.empty()) {
        cache_dir_ = options_.cache_dir;
    } else {
        // The product's own folder, read once: %LOCALAPPDATA% is the person's own per-user tree, which is where a cache
        // that outlives one recording belongs. The name is agent_cache_folder.h's, because the tray proves every segment
        // it reads back lies inside the folder that same function names for it.
        cache_dir_ = DefaultSegmentCacheRoot();
        if (cache_dir_.empty())
            return cache_dir_;
    }
    // The folder and its parents, inwards out: %LOCALAPPDATA%\CaptureEngine may already exist (the thumbnail cache
    // shares it) and the two folders under it are this body's own. Creating them here is what makes the answer "the
    // folder is there" rather than a write failing after the media was already re-muxed.
    std::vector<std::wstring> missing;
    std::wstring step = cache_dir_;
    while (!step.empty()) {
        if (CreateDirectoryW(step.c_str(), nullptr) == FALSE) {
            const DWORD error = GetLastError();
            if (error != ERROR_PATH_NOT_FOUND && error != ERROR_FILE_NOT_FOUND)
                break;                // it exists, or was refused: the attributes below are the answer either way
            missing.push_back(step);  // Windows cannot create a child before its parent
        }
        const size_t slash = step.rfind(L'\\');
        if (slash == std::wstring::npos || slash < 3)
            break;
        step.resize(slash);
    }
    for (auto it = missing.rbegin(); it != missing.rend(); ++it)
        CreateDirectoryW(it->c_str(), nullptr);
    const DWORD attributes = GetFileAttributesW(cache_dir_.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
        cache_dir_.clear();
    return cache_dir_;
}

AgentFrame AgentMediaSegment::MediaSegment(const AgentFrame& request) {
    if (!HasArguments(request, 4, 1))
        return Refuse(request, "shape", "The request did not carry the range, the segment and the path this needs.");
    SegmentBounds bounds;
    bounds.start_ms = request.fields[0];
    bounds.end_ms = request.fields[1];
    bounds.index = request.fields[2];
    bounds.count = request.fields[3];
    // Field 4 is the audio selection, and a four-field request is the audio the file already holds - which is what every
    // caller sent before the field existed.
    const int64_t selection = request.fields.size() > 4 ? request.fields[4] : -1;
    if (selection < -2 || selection >= static_cast<int64_t>(kMaxAudioTracks))
        return Refuse(request, "audio",
                      "The audio is -1 for the recording's own, -2 for a mix of every track, or a track number the probe "
                      "reported.");
    if (bounds.count < 1 || bounds.count > kMaxSegmentCount)
        return Refuse(request, "count",
                      "A range is split into 1 to " + std::to_string(kMaxSegmentCount) + " segments.");
    if (bounds.index < 0 || bounds.index > bounds.count)
        return Refuse(request, "index", "Index 0 is the init segment and 1 to count are the media segments.");
    if (bounds.start_ms < 0 || bounds.end_ms <= bounds.start_ms)
        return Refuse(request, "range", "The range has to end after it starts, in milliseconds.");
    if (bounds.end_ms - bounds.start_ms > bounds.count * kMaxSegmentSpanMs)
        return Refuse(request, "span",
                      "One segment covers at most " + std::to_string(kMaxSegmentSpanMs) +
                          " milliseconds, so split the range into more segments.");
    AgentPathAnswer answer = AdmitExistingPath(options_.roots, request.strings[0], AgentPathKind::File);
    if (!answer.ok())
        return Refuse(request, answer);
    std::string canonical;
    if (!WideToUtf8(answer.canonical, canonical))
        return Refuse(request, "encode", "The recording could not be described to the page.");
#if CE_WEBUI_MEDIA_SEGMENT
    const std::wstring& cache = CacheDir();
    if (cache.empty())
        return Refuse(request, "cache", "The folder media segments are written to could not be found.");
    const BuiltSegment built = BuildSegment(answer.canonical, bounds, selection);
    switch (built.outcome) {
        case BuildOutcome::Ok:
            break;
        case BuildOutcome::OpenFailed:
            return Refuse(request, "open", "That recording's container could not be read.", built.code);
        case BuildOutcome::NoStreams:
            return Refuse(request, "streams", "That recording carries no picture and no sound this build can read.");
        case BuildOutcome::SeekFailed:
            return Refuse(request, "seek", "That recording has no index to seek with, so a part of it cannot be sent.",
                          built.code);
        case BuildOutcome::WriteFailed:
            return Refuse(request, "mux", "The segment could not be built from that recording.", built.code);
        case BuildOutcome::Empty:
            return Refuse(request, "empty", "The recording ends before that range, so there is nothing to send.");
        case BuildOutcome::TooLarge:
            return Refuse(request, "too_large",
                          "One segment carries at most " + std::to_string(kMaxSegmentBytes) +
                              " bytes, so split the range into more segments.");
        case BuildOutcome::NoAudio:
            return Refuse(request, "no_audio", "That recording holds no audio track, so there is no track to choose.");
        case BuildOutcome::AudioTrack:
            return Refuse(request, "audio_track",
                          "That recording holds " + std::to_string(built.audio_tracks) +
                              " audio tracks, so that one is not among them.");
        case BuildOutcome::AudioFailed:
            return Refuse(request, "audio_encode",
                          "That recording's audio could not be turned into something the browser plays.", built.code);
        case BuildOutcome::AudioMix:
            return Refuse(request, "audio_mix",
                          "That recording's audio tracks are too far apart in time to be mixed into one segment.");
    }
    SweepCache(cache);
    const std::wstring file = cache + L"\\" + SegmentFileName(canonical, bounds, selection);
    if (!WriteSegmentFile(file, built.bytes))
        return Refuse(request, "write", "The segment could not be written to the cache.");
    std::string file_utf8;
    if (!WideToUtf8(file, file_utf8))
        return Refuse(request, "encode", "The segment's own path could not be described to the page.");
    return Reply(request, {static_cast<int64_t>(built.bytes.size()), built.sealed ? 1 : 0},
                 {std::move(canonical), std::move(file_utf8)});
#else
    (void)canonical;
    // The path was admitted, so the answer is about this build and not about the file: the page falls back to opening
    // the recording in the person's own player.
    return MakeAgentRefusal(HeaderOf(request), AgentStatus::NotImplementedInThisBuild,
                            "This build has no media segmenter, so open the recording in your own video player.");
#endif
}

}  // namespace ce::frontend::agent
