#pragma once

// The icon the notification area shows, chosen from the runtime state the tray already tracks. Pure: no window,
// no shell call and no runtime handle, so tests/test_tray_icon_state.cpp drives the whole mapping and the tray
// only has to translate the answer into one of its loaded HICONs.

#include <cstdint>

namespace ce::frontend {

// One icon per runtime state; the drawing and its file per state live in assets/icon/captureengine_icon.svg and
// captureengine/icon_*.ico, the resource ids in frontend/tray/tray_resources.h.
enum class TrayIconState : uint8_t {
    Idle,
    ReplayBuffer,
    Recording,
    ShuttingDown,
};

// The runtime state the icon depends on: a regular recording, a Replay Buffer that is buffering, and a shutdown
// that has been requested. The tray owns these as flags and never derives one of them from the others.
struct TrayIconInputs {
    bool recording = false;
    bool replayBuffer = false;
    bool shuttingDown = false;
};

// A recording outranks the buffer it suspends, and a shutdown outranks both: the engine reports a recording's last
// state while it is already stopping, and the shutdown icon is the one the user is waiting on, so a late event must
// not paint the icon back to something alive.
constexpr TrayIconState SelectTrayIconState(TrayIconInputs inputs) {
    if (inputs.shuttingDown)
        return TrayIconState::ShuttingDown;
    if (inputs.recording)
        return TrayIconState::Recording;
    if (inputs.replayBuffer)
        return TrayIconState::ReplayBuffer;
    return TrayIconState::Idle;
}

}  // namespace ce::frontend
