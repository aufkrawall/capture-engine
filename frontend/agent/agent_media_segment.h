// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The media_segment body of the desktop-user agent (llm-wiki/webui.md, plan slice 2 item 2).
//
// One row of the protocol table, and the piece of Library playback the browser cannot do on its own: a container the
// page cannot demux (Matroska today, any container whose codecs the page's Media Source implementation would need
// re-wrapped) is re-muxed into the fragmented MP4 a Media Source player appends. The tray asks for one piece at a time,
// so the work of a request is bounded by one slice of one range and no whole-recording file is ever produced.
//
//   request: fields 0..3 = start and end in milliseconds, the segment index and the segment count;
//            field 4 (optional) = the audio selection, -1 when the request carries four fields;
//            string 0 = the path.
//   reply:   field 0 = the segment's byte count, field 1 = 1 when the segment reached its slice's end;
//            string 0 = the source's canonical path, string 1 = the segment file's own path.
//
// Index 0 is the init segment: the `ftyp` and `moov` boxes the player appends to its `SourceBuffer` first, produced
// with an empty movie (`empty_moov`) and no media at all. Indices 1..count are the media segments: index i covers the
// i-th equal slice of `[start, end)` - computed as `start + (i-1) * (end-start) / count` - and each begins at the
// keyframe at or before its slice's start, which is what makes a segment decodable on its own. A player that seeks
// therefore asks for the index whose slice holds the time it wants, and the audio it may start a little before.
//
// Why it is re-muxed rather than copied: `MediaSource.isTypeSupported` decides what a page can append, and the
// fragmented MP4 of an H.264/AAC recording is the one combination every browser family accepts. The picture is always
// copied - no video decoder is opened and no frame is encoded. The sound is field 4: -1 for the audio the file already
// holds, 0..kMaxAudioTracks-1 for one track by its audio-stream ordinal, or -2 for a mix of every track on the CPU.
// agent_segment_audio.h owns that half: -1 is a plain re-mux of the file's first audio stream, whatever its codec; a track
// a browser decodes out of MP4 (AAC, Opus, FLAC) is copied and ALAC and PCM are decoded and encoded to AAC; and a mix is
// summed with libswresample and encoded to AAC. A copied track therefore costs a re-mux on every machine; an encoded one,
// a decode and an encode of one audio track.
//
// Bounds (the refusals their own sentences name):
//   - the audio selection is -1, -2, or an ordinal from 0 to kMaxAudioTracks-1 (the wire's own bound, which is also what
//     probe_media reports); a file with no audio answers a picture-only segment when the selection is -1, and its own
//     sentence when a track or a mix was named;
//   - start >= 0, end > start, and the whole range may not span more than count * kMaxSegmentSpanMs, so no request can
//     ask one slice for an hour of media;
//   - 1 <= count <= kMaxSegmentCount, and 0 <= index <= count;
//   - the segment a request produces is at most kMaxSegmentBytes; a slice of a long video at a high bitrate that does
//     not fit is refused with the number, and the page's answer is to split the range into more segments.
//
// The path is admitted exactly as the six file operations and the probe admit theirs (agent_paths.h): resolved as the
// desktop user, refused when it is a link or outside the roots, and a folder is refused as a folder. This body adds no
// path rule of its own.
//
// The segment files are written into the agent's own cache - `%LOCALAPPDATA%\CaptureEngine\webui_cache\segments` unless
// an option names another folder - under a name derived from the request, so the tray can read a segment back without
// a byte of media crossing the pipe and asking for the same segment twice rewrites the same file. A file older than
// one hour is swept when the next segment is written: the cache is a handing-over place, not a library.
//
// A build without FFmpeg (#if below) compiles this unit and answers NotImplementedInThisBuild with its own sentence
// instead of failing to build. The tray then answers the page's request with the plan's own fallback - "open it in your
// video player" - rather than an empty player.

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "frontend/agent/agent_paths.h"
#include "frontend/agent/agent_protocol.h"
#include "frontend/agent/agent_server.h"
#include "frontend/app/log_change_gate.h"

// Whether this build carries the segmenter. Defined here rather than by the build scripts because FFmpeg is not a
// configuration of this project today (tools/build/build_ffmpeg.py always builds it): the guard is what keeps this unit
// buildable in a tree assembled without it, and a build that sets it to 0 gets the honest refusal instead.
#ifndef CE_WEBUI_MEDIA_SEGMENT
#define CE_WEBUI_MEDIA_SEGMENT 1
#endif

namespace ce::frontend::agent {

// One range is split into at most this many segments: 32 pieces of a ten-minute range is eighteen seconds each, and a
// page that wants finer pieces asks for shorter ranges.
constexpr int64_t kMaxSegmentCount = 32;
// The most media one slice may hold. A player that seeks asks for one slice at a time, and a slice is a request.
constexpr int64_t kMaxSegmentSpanMs = 10 * 60 * 1000;
// The largest segment this body writes. A segment starts at the keyframe before its slice, so it can never be shorter
// than one group of pictures: two seconds of a 200 Mbit/s recording are 50 MB, and the 32 MiB this bound once was refused
// such a file whatever slice the page asked for. The route that streams it refuses a longer file, so the two agree.
constexpr uint64_t kMaxSegmentBytes = 128ull * 1024ull * 1024ull;
// How long a segment file may stay in the cache before the next write sweeps it. The tray reads a segment immediately
// after the reply, so an hour is two orders of magnitude of headroom over that read.
constexpr int64_t kSegmentCacheLifetimeMs = 60 * 60 * 1000;

// The roots the path is admitted against, the folder the segments are written to, the log sink and the clock, injected.
// A default-constructed struct has no roots, no cache and no log, which is the state a test starts from.
struct AgentMediaSegmentOptions {
    AgentRoots roots;
    // "" selects the product's own cache folder under %LOCALAPPDATA%, resolved and created on first use.
    std::wstring cache_dir;
    // One complete line per call, the agent's own sink (0 info, 1 warning, 2 error).
    std::function<void(int32_t, const std::string&)> log;
    // The refusal gate's clock. Empty selects GetTickCount64; a test injects its own.
    std::function<int64_t()> now_ms;
    // Maximum bytes for one built media segment. 0 selects kMaxSegmentBytes; tests inject a smaller bound to exercise
    // SegmentTooLarge without writing a recording that large.
    uint64_t max_segment_bytes = kMaxSegmentBytes;
};

// The body. One object per agent session: it owns the cache folder's name and the gate that keeps a refused op from
// writing one log line per request, and nothing else outlives a call.
class AgentMediaSegment {
public:
    explicit AgentMediaSegment(AgentMediaSegmentOptions options);
    AgentMediaSegment(const AgentMediaSegment&) = delete;
    AgentMediaSegment& operator=(const AgentMediaSegment&) = delete;

    // Installs the body into `service`. This object must outlive that use.
    void Install(AgentService& service);

    AgentFrame MediaSegment(const AgentFrame& request);

private:
    // An Ok reply for `request` with these fields and strings.
    AgentFrame Reply(const AgentFrame& request, std::vector<int64_t> fields, std::vector<std::string> strings) const;
    // A refusal of `request` carrying the sentence for `answer`, with the Win32 code appended when there is one.
    AgentFrame Refuse(const AgentFrame& request, const AgentPathAnswer& answer);
    // A refusal of `request` carrying `sentence`, for a reason that is not a path rule. `reason` is the stable token
    // the log line carries, `code` the Win32 or FFmpeg number behind it (0 when neither applies), and `refusal_code`
    // the optional machine-readable wire code on the failed reply.
    AgentFrame Refuse(const AgentFrame& request, const char* reason, const std::string& sentence, int64_t code = 0,
                      AgentRefusalCode refusal_code = AgentRefusalCode::None);
    // One gated line per refusal, folded to one per op and reason so a page asking in a loop cannot flood the log.
    void LogRefusal(const AgentFrame& request, const char* reason, int64_t code);
    int64_t NowMs() const;
    // The folder segments are written to, resolved and created on first use. Empty when it cannot be.
    const std::wstring& CacheDir();

    AgentMediaSegmentOptions options_;
    std::wstring cache_dir_;
    bool cache_dir_resolved_ = false;
    // A refused op is worth one line per reason and minute; a page that retries a refusal is not an event.
    ::ce::frontend::ChangeGate refusal_gate_{60000};
};

}  // namespace ce::frontend::agent
