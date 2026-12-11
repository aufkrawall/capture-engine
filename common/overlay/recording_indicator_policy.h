#pragma once

#include "common/ipc/shared_defs.h"

namespace ce::recording_indicator {

enum class State : uint8_t {
    Idle = 0,
    StartingVideo,
    StartingAudio,
    RecordingVideo,
    RecordingAudio,
    StartingReplay,
    ReplayBuffering,
    StartingStream,
};

inline State SelectState(bool recordingActive, bool recordingAudioOnly, RecordingStartIntent startIntent,
                         bool replayBufferActive = false) {
    if (recordingActive) {
        if (replayBufferActive)
            return State::ReplayBuffering;
        return recordingAudioOnly ? State::RecordingAudio : State::RecordingVideo;
    }
    if (startIntent == RecordingStartIntent::ReplayBuffer) {
        return State::StartingReplay;
    }
    if (startIntent == RecordingStartIntent::AudioOnly) {
        return State::StartingAudio;
    }
    if (startIntent == RecordingStartIntent::Streaming) {
        return State::StartingStream;
    }
    if (startIntent == RecordingStartIntent::Video) {
        return State::StartingVideo;
    }
    return State::Idle;
}

inline bool IsStarting(State state) {
    return state == State::StartingVideo || state == State::StartingAudio || state == State::StartingReplay ||
           state == State::StartingStream;
}

inline bool IsReplayBuffering(State state) {
    return state == State::ReplayBuffering;
}

inline bool IsRecording(State state) {
    return state == State::RecordingVideo || state == State::RecordingAudio || state == State::ReplayBuffering;
}

inline bool IsVisible(State state) {
    return state != State::Idle;
}

inline const char* GetStartingText(State state) {
    if (state == State::StartingReplay)
        return "STARTING REPLAY...";
    if (state == State::StartingStream)
        return "STARTING STREAM...";
    return state == State::StartingAudio ? "STARTING AUDIO..." : "STARTING RECORDING...";
}

inline bool IsWarningBlinkVisible(uint64_t nowMs, uint64_t cycleStartMs = 0) {
    const uint64_t elapsed = nowMs >= cycleStartMs ? (nowMs - cycleStartMs) : nowMs;
    return (elapsed % 3000) < 2000;
}

}  // namespace ce::recording_indicator
