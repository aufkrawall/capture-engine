// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The Library page's two serve paths: the one place the routes (webui_media_routes.cpp) and the page's player
// (assets/js/player.js, a later unit) agree on (the web UI plan, section 13 slice 2 items 2 and 3).
//
//  GET /api/v1/library/media?path=<utf-8 path>
//      One bounded byte range of a file the desktop-user agent opened for the tray (open_for_read), which is what the
//      page plays natively: an MP4 or a MOV whose container demuxes in the browser. The answer is always a 206: a
//      request without a `Range` header asks for `bytes=0-`, so this address has no whole-file answer and therefore no
//      answer whose body could be a multi-gigabyte recording.
//
//        Range: bytes=<first>-<last>     the range the page names
//               bytes=<first>-           from <first> to the end of the file
//               bytes=-<suffix>          the last <suffix> bytes
//
//        -> 206 Content-Type: <the container's own type>
//               Accept-Ranges: bytes
//               Content-Range: bytes <first>-<last>/<size>
//               Content-Length: <last - first + 1>          (one range per request; no multipart answer)
//           `first`/`last` are what was sent, not what was asked for: a range wider than kMaxRangeBytes is answered
//           with its first kMaxRangeBytes and a Content-Range that says so, which is how a browser's
//           `bytes=0-` over a long recording is served in pieces it can ask the next one of.
//        -> 416 {"error":"invalid_range"|"range_not_satisfiable","message":"..."} + `Content-Range: bytes */<size>`
//           for a header this address cannot read (a unit other than `bytes`, several ranges, a last byte before the
//           first, no number at all) and for a range outside the file. The sentence names the file's length, which is
//           the one number that lets a page correct itself.
//        -> 415 {"error":"unsupported_media_type"}   the container is not one this address plays
//        -> 404 {"error":"media_unavailable"}        the agent refused the open: no path of it in the sentence
//        -> 409 {"error":"in_progress"}              a file the runtime may still be writing (webui_library_api.h
//                                                    `inProgress`); the segment address answers it too
//        -> 503 {"error":"no_agent"}                 no desktop-user agent is running to open it
//        -> 500 {"error":"media_read_failed"}        the file changed under the range, or the kernel refused the read
//
//  GET /api/v1/library/segment?path=<utf-8 path>&start=<ms>&end=<ms>&index=<n>&count=<n>[&audio=<n>]
//      One piece of the media_segment op's answer (llm-wiki/webui-agent.md): the fragmented-MP4 init segment
//      (`index=0`) or the `index`-th media segment of the range `[start, end)`, split into `count` slices. The agent
//      writes the bytes; this route reads that file and streams it, so the page can drive Media Source Extensions for
//      a container the browser cannot demux on its own.
//
//      `audio` is the op's own field 4, passed through unchanged: -1 (the default when the parameter is absent) is the
//      audio the file already holds - its first stream, re-muxed as it stands, whatever its codec - 0.. is one track by
//      the ordinal `api/v1/library/info` reports for it, and -2 is a mix of every audio track. A named track whose codec
//      the browser plays is copied and anything else is encoded to AAC, and a mix is always encoded, so a chosen track is
//      always a sound this page can play; -1 is the one selection that is never re-encoded. A value below -2 names nothing
//      this op accepts, and the request is refused here rather than at the agent.
//
//        -> 200 Content-Type: video/mp4
//               X-CE-Segment-Index: <index>
//               X-CE-Segment-Sealed: 0|1     the op's own flag: 1 when the segment reached the slice's end
//               Content-Length: <the bytes sent>
//        -> 400 {"error":"invalid_segment"}   a parameter that is missing, not a number, or outside its bound - the
//                                             audio selection included
//        -> 422 {"error":"segment_refused"|"segment_too_large"}
//                                             the agent's own refusal, in its own words (its sentences name no path);
//                                             `segment_too_large` marks a piece past kMaxSegmentBytes so the player
//                                             halves its slice size instead of retrying fatal refusals
//        -> 501 {"error":"not_implemented"}   this build has no media segmenter (a build without FFmpeg answers here)
//        -> 502 {"error":"segment_failed"|"segment_unreadable"}  the agent failed, or answered a frame this route
//                                                               cannot read, or wrote a file that does not match it
//        -> 503 {"error":"no_agent"}          no desktop-user agent is running
//
//      GET /api/v1/library/info carries the track list the selection is drawn from: `audioTracks` is one record per
//      audio track the probe reported, in the file's own order, with the ordinal the `audio` parameter takes.
//
// Neither address reads a settings file, opens an edit or touches a capture: a serve path is a read of a file the
// agent handed over, and the request gate's per-session cookie is what admits it, exactly as it admits every other
// /api/ address. CSRF is not asked for on either one, because a GET changes nothing.

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "frontend/agent/agent_protocol.h"

namespace ce::frontend::webui::media_api {

// The two paths, complete: a page builds its URL from these and never from a literal of its own.
constexpr std::string_view kMediaPath = "/api/v1/library/media";
constexpr std::string_view kSegmentPath = "/api/v1/library/segment";

// The query parameters, as both sides spell them.
constexpr std::string_view kPathParameter = "path";
constexpr std::string_view kStartParameter = "start";
constexpr std::string_view kEndParameter = "end";
constexpr std::string_view kIndexParameter = "index";
constexpr std::string_view kCountParameter = "count";
// The audio selection, which is the media_segment op's own field 4: -1 the file's own audio, 0.. one track by its
// ordinal, -2 a mix of every track. Absent means -1, so a page that carries no selection still gets today's answer.
constexpr std::string_view kAudioParameter = "audio";
constexpr int64_t kAudioFileOwn = -1;
constexpr int64_t kAudioMixed = -2;

// The headers a media answer carries. `Accept-Ranges` is what tells a browser to ask with ranges at all; a 416 also
// carries `Content-Range: bytes */<size>`, which RFC 9110 makes the answer's own account of the representation.
constexpr std::string_view kRangeHeader = "Range";
constexpr std::string_view kAcceptRangesHeader = "Accept-Ranges";
constexpr std::string_view kContentRangeHeader = "Content-Range";
constexpr std::string_view kSegmentIndexHeader = "X-CE-Segment-Index";
constexpr std::string_view kSegmentSealedHeader = "X-CE-Segment-Sealed";
constexpr std::string_view kBytesUnit = "bytes";
constexpr std::string_view kMp4ContentType = "video/mp4";

// The two content types this address serves natively, as the agent's open_for_read names the container. A file whose
// type is anything else is refused here rather than half-served: a <video> element handed a Matroska body says
// nothing a person can act on.
constexpr std::string_view kMp4ContainerType = "video/mp4";
constexpr std::string_view kMovContainerType = "video/quicktime";

// One answer's body. Eight mebibytes is about two and a half seconds of a 25 Mbit/s recording and well inside one
// poll of the server's loop thread, and the range form is what makes a bound possible at all: the page asks for what
// it wants next, and the Content-Range it got back says where to continue.
constexpr uint64_t kMaxRangeBytes = 8ull * 1024ull * 1024ull;
// A path is bounded by the protocol's own bound, so a query that no path could satisfy is refused before the agent is
// asked anything.
constexpr size_t kMaxPathBytes = agent::kMaxPathBytes;
// The segment bounds. `count` is the page's own division of one range, and one slice may not ask the agent for more
// than ten minutes of media: a request is one slice's work, whatever the range it belongs to.
constexpr int64_t kMaxSegmentCount = 32;
constexpr int64_t kMaxSegmentSpanMs = 10 * 60 * 1000;
// The largest segment body this route reads from the agent's file. The agent refuses a segment longer than this, so a
// file past it is a disagreement between the two builds rather than a request a page can make.
constexpr uint64_t kMaxSegmentBytes = 128ull * 1024ull * 1024ull;

// The stable error codes, one per answer in the contract above.
constexpr std::string_view kInvalidPathCode = "invalid_path";
constexpr std::string_view kInvalidRangeCode = "invalid_range";
constexpr std::string_view kUnsatisfiableRangeCode = "range_not_satisfiable";
constexpr std::string_view kUnsupportedTypeCode = "unsupported_media_type";
constexpr std::string_view kMediaUnavailableCode = "media_unavailable";
constexpr std::string_view kMediaReadFailedCode = "media_read_failed";
constexpr std::string_view kMediaUnreadableCode = "media_unreadable";
constexpr std::string_view kInvalidSegmentCode = "invalid_segment";
constexpr std::string_view kSegmentRefusedCode = "segment_refused";
constexpr std::string_view kSegmentTooLargeCode = "segment_too_large";
constexpr std::string_view kSegmentFailedCode = "segment_failed";
constexpr std::string_view kSegmentUnreadableCode = "segment_unreadable";
// Shared with the Games page's listing and the launch route: one code for "the agent is not running", because a page
// reads that state the same way wherever it meets it.
constexpr std::string_view kNoAgentCode = "no_agent";
constexpr std::string_view kNotImplementedCode = "not_implemented";

}  // namespace ce::frontend::webui::media_api
