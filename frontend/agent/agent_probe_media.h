// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The probe_media body of the desktop-user agent (llm-wiki/webui.md, plan slice 2 item 1).
//
// One row of the protocol table, and the first thing a Library page asks about a file it wants to show: how long the
// recording is, how large the picture is, whether it carries a picture at all, which container it is, and which audio
// tracks it holds. The request carries the path and nothing else; the reply carries exactly the six fields its row
// declares - duration in milliseconds, width, height, 1 when the file has a video stream, 1 when it has an audio
// stream, and how many audio tracks the reply lists - then two strings, the canonical path and the container's short
// name, and then one record per audio track as "ordinal|codec|channels|sample_rate|language".
//
// The track records are what makes a choice of audio possible without a second op: the ordinal is the number
// media_segment's field 4 takes, so the page hands back the number it was given. A file with more audio tracks than
// kMaxAudioTracks reports its first kMaxAudioTracks and field 5 counts what was sent - truncated, not refused, because
// a page that can offer seven of nine tracks is better than one that offers none. Each record is written and read by one
// pair of functions in agent_protocol.h (FormatAudioTrackRecord / ReadAudioTrackRecord): the parts are the ordinal, the
// codec's own libavcodec name, the channel count, the sample rate and the file's language tag, and a part the file did not
// state is written as 0 for the two numbers and as "und" for the language. One rule for both ends is what makes every
// record this op answers a record the Library route can read - a second set of bounds on the reader would turn one
// unusual track into a recording the page cannot open at all.
//
// The path is admitted exactly as the six file operations admit theirs (agent_paths.h): resolved as the desktop user,
// refused when it is a link or outside the roots, and a folder is refused as a folder rather than probed. This body
// adds no path rule of its own, so the page cannot ask it about anything the other ops would not touch either.
//
// What it reads is the container header and no media data, through the demuxer layer this project already links
// (libavformat, with the concat, matroska, mov and mp4 demuxers enabled - tools/build/build_ffmpeg.py):
//   - duration is the container's own value (AVFormatContext::duration, AV_TIME_BASE microseconds) cut down to whole
//     milliseconds, and 0 when the container does not carry one. A recording written without a trailer - the shape the
//     crash-safe muxer leaves behind - therefore answers 0 instead of an estimate derived from a bitrate;
//   - width and height are the first video stream's in the order the file lists its streams, and 0 when there is no
//     video stream. A container whose dimensions only become known from decoded frames answers 0 for them, because
//     this op reads no packet at all: it opens the container, reads its header, closes it, and is done. A truncated
//     body is not this op's business; media_segment and thumbnail read packets and have to say so;
//   - the two stream flags are computed over every stream, not only over the first;
//   - the container name is the extension the demuxer that actually opened the file claims for itself
//     (AVInputFormat::extensions: "mp4", "mkv", "mka", "webm", "mov"), and otherwise that demuxer's first name -
//     "matroska" for a Matroska file someone renamed to .mp4, "concat" for a virtual concatenation script, "mov" for a
//     QuickTime file under an extension no demuxer claims. It therefore describes what was read and never what the
//     file's name promised.
//
// A refusal is one renderable sentence, and the reasons this body adds to the path rules are:
//   - too_large: the file is larger than kMaxProbeBytes. The bound exists so that a path naming something no recorder
//     could have written - a disk image, a sparse VM file - is refused before the demuxer touches it, and the sentence
//     names the bound;
//   - not_media: nothing in the file belongs to a container this build demuxes;
//   - corrupt: the file's first bytes carry a container signature (an ISO base-media box such as `ftyp`, or the EBML
//     magic) and the demuxer could not read its header - what a capture cut off inside its first second looks like;
//   - shape / encode: the request carried no path, or the canonical path could not be written as UTF-8.
//
// HDR: the plan asks this op for "HDR flags", and the row has no field for them - its reply shape is exactly the six
// values above, and every wire field is fixed by the table rather than by a caller, so this unit adds none. What a
// later revision needs is available at the same open, on the first video stream's AVCodecParameters, without reading a
// single packet: color_trc (AVCOL_TRC_SMPTE2084 for PQ, AVCOL_TRC_ARIB_STD_B67 for HLG, anything else for SDR),
// color_primaries (AVCOL_PRI_BT2020 for wide gamut), and the two coded_side_data entries the demuxers fill from the
// file's own metadata - AV_PKT_DATA_MASTERING_DISPLAY_METADATA (has_luminance / max_luminance) and
// AV_PKT_DATA_CONTENT_LIGHT_LEVEL (MaxCLL / MaxFALL). Matroska fills all four from the track's Colour element
// (matroskadec.c, mkv_parse_colour) and mov/mp4 from `colr` plus its mastering and content-light atoms (mov.c), at
// open time. A revised row - one flags field (bit 0 PQ, bit 1 HLG, bit 2 BT.2020 primaries, bit 3 mastering present,
// bit 4 content light present) and one field for MaxCLL, say - would be answered here with no further I/O; deciding
// that shape is the Library page's, which is the unit that will read it.

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "frontend/agent/agent_paths.h"
#include "frontend/agent/agent_protocol.h"
#include "frontend/agent/agent_server.h"
#include "frontend/app/log_change_gate.h"

namespace ce::frontend::agent {

// The largest file this op will describe. A capture is bounded by the disk it was written to, and the largest single
// recording a desktop produces is tens of gigabytes, so this is two orders of magnitude of headroom rather than a
// limit a person meets: what it refuses is a path that names something a recorder never wrote. The refusal sentence
// names the bound, and the number below is the only place it is written down.
constexpr uint64_t kMaxProbeBytes = 128ull * 1024ull * 1024ull * 1024ull;

// The roots the path is admitted against and the log sink, injected. A default-constructed struct has no roots, no log
// and no clock, which is the state a test starts from.
struct AgentProbeMediaOptions {
    AgentRoots roots;
    // One complete line per call, the agent's own sink (0 info, 1 warning, 2 error).
    std::function<void(int32_t, const std::string&)> log;
    // The refusal gate's clock. Empty selects GetTickCount64, which is monotonic milliseconds and all the gate needs; a
    // test injects its own so the folded counts can be read without waiting.
    std::function<int64_t()> now_ms;
};

// The body. One object per agent session and no state beyond the log gate: the demuxer context is opened and closed
// inside one call, so nothing here outlives a request.
class AgentProbeMedia {
public:
    explicit AgentProbeMedia(AgentProbeMediaOptions options);
    AgentProbeMedia(const AgentProbeMedia&) = delete;
    AgentProbeMedia& operator=(const AgentProbeMedia&) = delete;

    // Installs the body into `service`. This object must outlive that use.
    void Install(AgentService& service);

    AgentFrame ProbeMedia(const AgentFrame& request);

private:
    // An Ok reply for `request` with these fields and strings.
    AgentFrame Reply(const AgentFrame& request, std::vector<int64_t> fields, std::vector<std::string> strings) const;
    // A refusal of `request` carrying the sentence for `answer`, with the Win32 code appended when there is one.
    AgentFrame Refuse(const AgentFrame& request, const AgentPathAnswer& answer);
    // A refusal of `request` carrying `sentence`, for a reason that is not a path rule. `reason` is the stable token
    // the log line carries; `demuxer_error` is FFmpeg's code behind a demuxer failure, 0 for every other reason.
    AgentFrame Refuse(const AgentFrame& request, const char* reason, const std::string& sentence, int demuxer_error = 0);
    // The one line a refused op writes, folded to one per op and reason so a page asking in a loop cannot flood the
    // log. `reason` is the stable name, never the path.
    // One gated line per refusal. The code is labelled with where it came from: Windows for a path the admission
    // refused, FFmpeg for a demuxer answer, so a reader can tell ERROR_FILE_NOT_FOUND from an AVERROR.
    void LogRefusal(const AgentFrame& request, const char* reason, int code, bool from_win32 = false);
    int64_t NowMs() const;

    AgentProbeMediaOptions options_;
    // A refused op is worth one line per reason and minute; a page that retries a refusal is not an event.
    ::ce::frontend::ChangeGate refusal_gate_{60000};
};

}  // namespace ce::frontend::agent
