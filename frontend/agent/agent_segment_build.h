// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The FFmpeg re-muxing half of media_segment (frontend/agent/agent_media_segment.h): one range of one recording turned
// into the fragmented MP4 bytes a Media Source player appends, with audio selection and conversion delegated to
// agent_segment_audio.h.
//
// Split from agent_media_segment.cpp so that file owns the wire op, path admission, refusal gating and cache lifecycle
// while this unit owns container I/O, seeking, audio pre-roll and fragmented MP4 muxing.

#include <cstdint>
#include <string>

#include "frontend/agent/agent_media_segment.h"

namespace ce::frontend::agent {

// The range one request names, in the terms the wire uses.
struct SegmentBounds {
    int64_t start_ms = 0;
    int64_t end_ms = 0;
    int64_t index = 0;
    int64_t count = 0;
};

enum class SegmentBuildOutcome {
    Ok,
    OpenFailed,    // the demuxer could not read the container
    NoStreams,     // no video and no audio this build copies
    SeekFailed,    // the container has no index to seek with
    WriteFailed,   // the muxer, the encoder copy or the sink refused
    Empty,         // the slice holds no packet: the recording ends before it
    TooLarge,      // the piece is longer than the caller's byte cap
    NoAudio,       // a track or a mix was named, and the recording holds no audio at all
    AudioTrack,    // the ordinal is past the last audio track the recording holds
    AudioFailed,   // the decoder or the encoder of the chosen audio refused (or this build has no such decoder)
    AudioMix       // two audio tracks are further apart than one segment can sum
};

struct BuiltSegment {
    SegmentBuildOutcome outcome = SegmentBuildOutcome::Ok;
    std::string bytes;
    bool sealed = false;
    int code = 0;              // the FFmpeg error behind a failure, 0 for the reasons that are not a library answer
    int64_t audio_tracks = 0;  // how many audio tracks the file holds, for the sentence an ordinal past them earns
};

#if CE_WEBUI_MEDIA_SEGMENT
// One range of one recording, re-muxed into the fragmented MP4 a Media Source player appends. Index 0 produces the init
// segment and no media at all; indices 1..count produce the slice, from the keyframe at or before its start. `selection`
// is the op's field 4: which audio the segment carries (agent_segment_audio.h owns that decision). `max_bytes` caps the
// resulting segment body (defaults to kMaxSegmentBytes).
BuiltSegment BuildMediaSegment(const std::wstring& path, const SegmentBounds& bounds, int64_t selection,
                               uint64_t max_bytes = kMaxSegmentBytes);
#endif

}  // namespace ce::frontend::agent
