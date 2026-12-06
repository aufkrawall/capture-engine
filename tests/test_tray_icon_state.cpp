// The tray icon follows the runtime state (frontend/tray/tray_icon_state.h): the neutral viewfinder when idle, a red
// dot while recording, a sky ring while the Replay Buffer runs without a recording, and the hollow shutdown frame
// while stopping. The selection is a pure function, so every combination of the three flags the tray tracks is
// covered here without a window, a shell call or a capture thread.
#include "frontend/tray/tray_icon_state.h"

#include <gtest/gtest.h>

namespace {

using ce::frontend::SelectTrayIconState;
using ce::frontend::TrayIconInputs;
using ce::frontend::TrayIconState;

TrayIconInputs Inputs(bool recording, bool replayBuffer, bool shuttingDown) {
    TrayIconInputs inputs;
    inputs.recording = recording;
    inputs.replayBuffer = replayBuffer;
    inputs.shuttingDown = shuttingDown;
    return inputs;
}

// One expectation per flag combination: the table stays one plain line per row, and a failure names the flags.
void ExpectState(bool recording, bool replayBuffer, bool shuttingDown, TrayIconState expected) {
    EXPECT_EQ(SelectTrayIconState(Inputs(recording, replayBuffer, shuttingDown)), expected)
        << "recording=" << recording << " replayBuffer=" << replayBuffer << " shuttingDown=" << shuttingDown;
}

}  // namespace

TEST(TrayIconState, AnIdleTrayShowsThePlainViewfinder) {
    EXPECT_EQ(SelectTrayIconState(TrayIconInputs{}), TrayIconState::Idle);
}

TEST(TrayIconState, ARecordingShowsTheRecordingIcon) {
    EXPECT_EQ(SelectTrayIconState(Inputs(true, false, false)), TrayIconState::Recording);
}

TEST(TrayIconState, AReplayBufferWithoutARecordingShowsTheReplayIcon) {
    EXPECT_EQ(SelectTrayIconState(Inputs(false, true, false)), TrayIconState::ReplayBuffer);
}

TEST(TrayIconState, AStoppingEngineShowsTheShutdownIcon) {
    EXPECT_EQ(SelectTrayIconState(Inputs(false, false, true)), TrayIconState::ShuttingDown);
}

// Every combination of the three flags, including the ones the runtime only reaches for a moment: the precedence is
// part of the contract, not an accident of the order of the conditions, so a new flag or a reordered check cannot
// quietly change what the user sees.
TEST(TrayIconState, EveryFlagCombinationSelectsTheDocumentedState) {
    ExpectState(false, false, false, TrayIconState::Idle);
    ExpectState(true, false, false, TrayIconState::Recording);
    ExpectState(false, true, false, TrayIconState::ReplayBuffer);
    ExpectState(false, false, true, TrayIconState::ShuttingDown);
    ExpectState(true, true, false, TrayIconState::Recording);
    ExpectState(true, false, true, TrayIconState::ShuttingDown);
    ExpectState(false, true, true, TrayIconState::ShuttingDown);
    ExpectState(true, true, true, TrayIconState::ShuttingDown);
}

// A recording is stopped before the buffer can start, so both can be set at once for a moment; the recording owns the
// icon then, because it is the state the user started.
TEST(TrayIconState, ARecordingOutranksTheBufferItSuspends) {
    ExpectState(true, true, false, TrayIconState::Recording);
}

// A shutdown is what the user is waiting on, so a late recording or buffer event must not paint the icon back to a
// live state while the engine is stopping.
TEST(TrayIconState, ShutdownOutranksEveryLiveState) {
    ExpectState(true, false, true, TrayIconState::ShuttingDown);
    ExpectState(false, true, true, TrayIconState::ShuttingDown);
    ExpectState(true, true, true, TrayIconState::ShuttingDown);
}
