// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/agent/agent_probe_media.h"

#include <windows.h>

// The FFmpeg headers this build ships carry no `extern "C"` guard of their own (the mediaengine units wrap them the
// same way), so without this the probe would reference mangled C++ names the import libraries do not export.
extern "C" {
#include <libavformat/avformat.h>
#include <libavutil/log.h>
}

#include <cstddef>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ce::frontend::agent {
namespace {

// FFmpeg closes its context through a pointer it also clears, so the deleter hands it a copy of its own.
struct DemuxerCloser {
    void operator()(AVFormatContext* context) const {
        if (context != nullptr)
            avformat_close_input(&context);
    }
};
using Demuxer = std::unique_ptr<AVFormatContext, DemuxerCloser>;

// FFmpeg writes its diagnostics to stderr, and several demuxers name the file they could not read. This process logs
// through the tray's own [WebUI.Agent] lines and none of its lines may carry a path, so the level is quieted for the
// duration of one probe and put back afterwards. The agent has no other libavformat user and its session runs on one
// thread, so borrowing the global for the length of a call is safe here; the destructor restores what the process had.
class QuietDemuxerLog {
public:
    QuietDemuxerLog() : previous_(av_log_get_level()) { av_log_set_level(AV_LOG_QUIET); }
    ~QuietDemuxerLog() { av_log_set_level(previous_); }
    QuietDemuxerLog(const QuietDemuxerLog&) = delete;
    QuietDemuxerLog& operator=(const QuietDemuxerLog&) = delete;

private:
    int previous_ = 0;
};

bool HasArguments(const AgentFrame& request, size_t fields, size_t strings) {
    return request.fields.size() >= fields && request.strings.size() >= strings;
}

// Membership in one of the comma-separated lists AVInputFormat carries (`name` and `extensions`).
bool ListContains(std::string_view list, std::string_view item) {
    size_t start = 0;
    for (;;) {
        const size_t comma = list.find(',', start);
        const std::string_view entry =
            list.substr(start, comma == std::string_view::npos ? std::string_view::npos : comma - start);
        if (entry == item)
            return true;
        if (comma == std::string_view::npos)
            return false;
        start = comma + 1;
    }
}

std::string_view FirstItem(std::string_view list) { return list.substr(0, list.find(',')); }

// The extension of the admitted path, folded to lower case. Only ASCII letters and digits can match an extension a
// demuxer claims, and a name carrying anything else is left unmatched rather than folded into a different extension.
std::string ExtensionOf(std::wstring_view path) {
    const size_t separator = path.rfind(L'\\');
    const size_t dot = path.rfind(L'.');
    if (dot == std::wstring_view::npos || dot + 1 >= path.size())
        return {};
    // A dot in a folder name is not this file's extension.
    if (separator != std::wstring_view::npos && dot < separator)
        return {};
    std::string extension;
    extension.reserve(path.size() - dot - 1);
    for (size_t index = dot + 1; index < path.size(); ++index) {
        const wchar_t character = path[index];
        if (character >= L'A' && character <= L'Z')
            extension.push_back(static_cast<char>(character - L'A' + L'a'));
        else if ((character >= L'a' && character <= L'z') || (character >= L'0' && character <= L'9'))
            extension.push_back(static_cast<char>(character));
        else
            return {};
    }
    return extension;
}

// The container's short name: the extension the demuxer that read the file claims for it, else that demuxer's first
// name. Both come from the demuxer itself, so the answer describes what was read - "matroska" for a Matroska file
// renamed to .mp4, "mp4" for one the mov demuxer read as an MP4.
std::string ContainerName(const AVInputFormat& format, const std::string& extension) {
    const std::string_view claimed = format.extensions == nullptr ? std::string_view() : format.extensions;
    if (!extension.empty() && ListContains(claimed, extension))
        return extension;
    const std::string_view first = FirstItem(format.name == nullptr ? std::string_view() : format.name);
    // The row's reply requires a string of at least one byte, so a demuxer that named itself nothing must not turn a
    // probe into a frame the codec refuses.
    return first.empty() ? std::string("unknown") : std::string(first);
}

// How the two stream flags read in one log line.
const char* StreamNote(bool video, bool audio) {
    if (video && audio)
        return "video+audio";
    if (video)
        return "video";
    if (audio)
        return "audio";
    return "none";
}

constexpr size_t kSignatureBytes = 16;
// What Matroska and WebM start with (EBML).
constexpr uint8_t kEbmlMagic[4] = {0x1A, 0x45, 0xDF, 0xA3};
// The box names mov_probe recognises at offset 4 behind the size word: what a QuickTime or MP4 file starts with.
constexpr const char* kMovBoxTags[] = {"ftyp", "moov", "mdat", "free", "wide", "skip", "udta", "pnot"};

bool TagAt(const uint8_t* bytes, size_t read, size_t offset, const char* tag) {
    return read >= offset + 4 && std::memcmp(bytes + offset, tag, 4) == 0;
}

// True when the file's own first bytes claim a container one of this build's demuxers reads. It is read from the handle
// admission opened, so the answer describes the object the page asked about; FFmpeg then opens the canonical path.
bool HasContainerSignature(HANDLE file) {
    uint8_t bytes[kSignatureBytes] = {};
    LARGE_INTEGER start = {};
    if (!SetFilePointerEx(file, start, nullptr, FILE_BEGIN))
        return false;
    DWORD received = 0;
    if (!::ReadFile(file, bytes, static_cast<DWORD>(sizeof(bytes)), &received, nullptr))
        return false;
    const size_t read = received;
    if (read >= sizeof(kEbmlMagic) && std::memcmp(bytes, kEbmlMagic, sizeof(kEbmlMagic)) == 0)
        return true;
    for (const char* tag : kMovBoxTags) {
        if (TagAt(bytes, read, 4, tag))
            return true;
    }
    return false;
}

// One token of an audio-track record: the characters a codec name, a channel count and a language tag are written with,
// and nothing else. A record is split on '|' by whoever reads it, so a part that carried one - or a control byte, or a
// byte past ASCII - would make the record ambiguous; such a part is replaced by `fallback` rather than sent.
std::string TokenOf(std::string_view text, std::string_view fallback, size_t max_bytes) {
    if (text.empty() || text.size() > max_bytes)
        return std::string(fallback);
    for (const char character : text) {
        const auto byte = static_cast<unsigned char>(character);
        const bool plain = (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
                           (byte >= '0' && byte <= '9') || character == '_' || character == '-' || character == '.';
        if (!plain)
            return std::string(fallback);
    }
    return std::string(text);
}

// The record of one audio stream: "ordinal|codec|channels|sample_rate|language". `ordinal` counts audio streams in the
// order the file lists them, which is the number media_segment's field 4 takes, so the page hands back what it read.
// The codec is libavcodec's own lower-case name ("aac", "opus", "flac", "alac", "pcm_s16le"), the language the file's
// own `language` tag or "und" when it names none. Everything here comes from the stream's codec parameters, so no
// packet is read to answer it.
std::string AudioTrackRecord(int ordinal, const AVStream& stream) {
    const AVCodecParameters* parameters = stream.codecpar;
    const std::string codec = TokenOf(parameters == nullptr ? std::string_view() : std::string_view(avcodec_get_name(
                                                                                        parameters->codec_id)),
                                      "other", 32);
    int channels = 0;
    if (parameters != nullptr && parameters->ch_layout.nb_channels > 0)
        channels = parameters->ch_layout.nb_channels;
    const int rate = parameters == nullptr || parameters->sample_rate < 0 ? 0 : parameters->sample_rate;
    const AVDictionaryEntry* language = av_dict_get(stream.metadata, "language", nullptr, 0);
    const std::string tag = TokenOf(language == nullptr ? std::string_view() : std::string_view(language->value), "und",
                                    15);
    return std::to_string(ordinal) + "|" + codec + "|" + std::to_string(channels) + "|" + std::to_string(rate) + "|" +
           tag;
}

}  // namespace

AgentProbeMedia::AgentProbeMedia(AgentProbeMediaOptions options) : options_(std::move(options)) {}

void AgentProbeMedia::Install(AgentService& service) {
    service.SetHandler(AgentOp::ProbeMedia, [this](const AgentFrame& request) { return ProbeMedia(request); });
}

AgentFrame AgentProbeMedia::Reply(const AgentFrame& request, std::vector<int64_t> fields,
                                  std::vector<std::string> strings) const {
    AgentFrame reply;
    reply.request_id = request.request_id;
    reply.op = request.op;
    reply.status = AgentStatus::Ok;
    reply.fields = std::move(fields);
    reply.strings = std::move(strings);
    return reply;
}

int64_t AgentProbeMedia::NowMs() const {
    if (options_.now_ms)
        return options_.now_ms();
    return static_cast<int64_t>(GetTickCount64());
}

void AgentProbeMedia::LogRefusal(const AgentFrame& request, const char* reason, int code, bool from_win32) {
    if (!options_.log)
        return;
    const std::string op = AgentOpName(static_cast<uint16_t>(request.op));
    std::string value(reason);
    if (code != 0)
        value += from_win32 ? " (Win32 " + std::to_string(code) + ")" : " (av " + std::to_string(code) + ")";
    // The gate is measured on the clock it is handed: without one the elapsed time would always be zero and a refused
    // op would log once per reason for the whole session instead of once per reason and minute.
    const auto verdict = refusal_gate_.Observe(op + "/" + reason, value, NowMs());
    if (!verdict)
        return;
    options_.log(1, "op " + op + " refused: " + value + ::ce::frontend::SuppressedNote(verdict.suppressed));
}

AgentFrame AgentProbeMedia::Refuse(const AgentFrame& request, const AgentPathAnswer& answer) {
    std::string sentence = AgentPathRefusalSentence(answer.refusal);
    if (answer.win32 != 0)
        sentence += " (Win32 " + std::to_string(answer.win32) + ")";
    LogRefusal(request, AgentPathRefusalName(answer.refusal), answer.win32, true);
    return MakeAgentRefusal(HeaderOf(request), AgentStatus::Refused, sentence);
}

AgentFrame AgentProbeMedia::Refuse(const AgentFrame& request, const char* reason, std::string sentence,
                                   int demuxer_error) {
    LogRefusal(request, reason, demuxer_error);
    return MakeAgentRefusal(HeaderOf(request), AgentStatus::Refused, sentence);
}

AgentFrame AgentProbeMedia::ProbeMedia(const AgentFrame& request) {
    if (!HasArguments(request, 0, 1))
        return Refuse(request, "shape", "The request did not carry the path this operation needs.");
    // The same admission the file operations use, asking for the bytes because the header is what gets read: a path
    // outside the roots, a link, a device spelling or a folder is answered by that rule and by nothing here.
    AgentPathAnswer answer = AdmitExistingPath(options_.roots, request.strings[0], AgentPathKind::File);
    if (!answer.ok())
        return Refuse(request, answer);
    if (answer.size_bytes > kMaxProbeBytes) {
        // The bound is named in the sentence and written down in exactly one place, so the page's words and the
        // constant cannot drift apart.
        const std::string bound = std::to_string(kMaxProbeBytes / (1024ull * 1024ull * 1024ull));
        return Refuse(request, "too_large", "This file is larger than " + bound + " GiB, so it cannot be a capture.");
    }
    std::string path;
    if (!WideToUtf8(answer.canonical, path))
        return Refuse(request, "encode", "The path could not be described to the page.");

    {
        // FFmpeg may name the file in a diagnostic, so nothing it logs may reach a sink of ours.
        QuietDemuxerLog quiet;
        AVFormatContext* raw = nullptr;
        const int opened = avformat_open_input(&raw, path.c_str(), nullptr, nullptr);
        // A failed open has already freed the context and cleared the pointer, so the guard owns either the opened
        // context or nothing.
        Demuxer demuxer(raw);
        if (opened < 0) {
            // A file whose first bytes claim a container this build demuxes is damaged, not foreign: that difference is
            // what lets the page say "this recording is damaged" instead of "this is not a video".
            if (HasContainerSignature(answer.handle.get()))
                return Refuse(request, "corrupt", "This media file is damaged: its header could not be read.", opened);
            return Refuse(request, "not_media", "This file is not a media file this build can read.", opened);
        }

        // A muxer that never wrote a segment duration leaves the format context without one; the streams still carry
        // their own, and reading them once is what turns "no duration" into the real span. A file whose header is
        // readable but whose streams cannot be, answers 0 rather than being refused.
        if (demuxer->duration == AV_NOPTS_VALUE)
            (void)avformat_find_stream_info(demuxer.get(), nullptr);
        const int64_t duration_us = demuxer->duration == AV_NOPTS_VALUE ? 0 : demuxer->duration;
        const int64_t duration_ms = duration_us > 0 ? duration_us / (AV_TIME_BASE / 1000) : 0;
        int64_t width = 0;
        int64_t height = 0;
        bool video = false;
        bool audio = false;
        // The audio tracks a page can offer, in the file's own audio-stream order: the nth of them is the ordinal
        // media_segment's field 4 takes. A file with more than kMaxAudioTracks reports its first kMaxAudioTracks, and
        // the reply's field 5 counts what was sent rather than what the file holds - a page that offered a number the
        // segmenter refuses would be the bug this bound exists to prevent.
        std::vector<std::string> tracks;
        bool truncated = false;
        for (unsigned index = 0; index < demuxer->nb_streams; ++index) {
            const AVCodecParameters* parameters = demuxer->streams[index]->codecpar;
            if (parameters->codec_type == AVMEDIA_TYPE_VIDEO) {
                // The first video stream, in the file's own order: a capture and its cover art are not the same thing,
                // and the op names the one a player would show.
                if (!video) {
                    width = parameters->width;
                    height = parameters->height;
                }
                video = true;
            } else if (parameters->codec_type == AVMEDIA_TYPE_AUDIO) {
                audio = true;
                if (tracks.size() >= kMaxAudioTracks) {
                    truncated = true;
                    continue;
                }
                tracks.push_back(AudioTrackRecord(static_cast<int>(tracks.size()), *demuxer->streams[index]));
            }
        }
        const std::string container = ContainerName(*demuxer->iformat, ExtensionOf(answer.canonical));
        // One line per probe, at the agent's own shape: what the reply carries and never the path it carries it for.
        if (options_.log) {
            const std::string track_count =
                std::to_string(tracks.size()) + (truncated ? "+" : std::string());
            options_.log(0, "probe_media ok: " + std::to_string(duration_ms) + " ms, " + std::to_string(width) + "x" +
                                std::to_string(height) + ", streams=" + StreamNote(video, audio) +
                                ", container=" + container + ", tracks=" + track_count);
        }
        std::vector<std::string> strings;
        strings.push_back(std::move(path));
        strings.push_back(container);
        for (std::string& track : tracks)
            strings.push_back(std::move(track));
        return Reply(request, {duration_ms, width, height, video ? 1 : 0, audio ? 1 : 0,
                              static_cast<int64_t>(tracks.size())},
                     std::move(strings));
    }
}

}  // namespace ce::frontend::agent
