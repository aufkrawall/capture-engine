// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// Reads a finished recording back and says where each of its tracks ends for a player. The recording compares that with
// the length it meant to write, so the answer must count codec padding exactly once.
//
// What the stated length of an audio track covers depends on the container:
// - Matroska states it as the end of the last packet, counted from the codec's priming samples on (DURATION tag). Both
//   paddings still have to come off.
// - A finished mp4/mov states what its edit list plays, without any padding. One left in fragments states the length
//   with the priming. The last packet's own end is exact in both, so that is used instead.

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

struct AVPacket;

namespace ce::mux {

struct PostMuxProbeControl {
    std::atomic<bool> cancel{false};
    uint64_t deadlineTickMs = 0;  // GetTickCount64; 0 = none

    bool ShouldCancel() const;
};

struct ProbedTrack {
    bool video = false;
    int64_t statedEndUs = 0;  // what the container says
    int64_t endUs = 0;        // audio: the last sample a decoder outputs; video: statedEndUs
    uint64_t initialPaddingSamples = 0;
    uint64_t terminalPaddingSamples = 0;
    int64_t toleranceUs = 1;  // audio: one sample or one tick of the track's time base
};

struct RecordingEnds {
    std::vector<ProbedTrack> tracks;  // without those that state no length
    // False when the end of the file could not be read within the probe's bounds. The audio `endUs` are then only the
    // stated ends and prove nothing.
    bool tailRead = false;
    std::string note;  // one line for the log when something was cut short or failed
};

// False when the file cannot be opened or the probe was cancelled; `ends->note` says which.
// `expectedDurationUs` hints where the tail begins when the container states no duration (0 = use container duration).
bool ReadRecordingEnds(const std::string& filename, const PostMuxProbeControl* control, RecordingEnds* ends,
                       int64_t expectedDurationUs = 0);

// The samples this packet tells a decoder to drop at its end.
uint32_t TerminalDiscardSamples(const AVPacket* packet);

}  // namespace ce::mux
