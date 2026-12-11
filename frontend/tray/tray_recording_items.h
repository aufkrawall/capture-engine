#pragma once

// The tray menu's recording and streaming items, chosen from what the runtime runs. Pure, like tray_icon_state.h:
// tests/test_tray_recording_items.cpp drives the whole mapping without a window or a runtime.

#include <cstdint>

namespace ce::frontend {

// What the runtime runs for the user. One at a time: the engine never records and streams together.
enum class TrayActivity : uint8_t {
    Idle,
    Recording,  // video or audio only
    Streaming,
    ReplayBuffer,
};

struct TrayRecordingInputs {
    bool ready = false;  // the runtime accepts commands
    TrayActivity activity = TrayActivity::Idle;
    bool streamingAvailable = false;  // streaming is set up (ce_status_info_t.streaming_available)
};

struct TrayRecordingItem {
    const wchar_t* text;
    bool enabled;
    bool stops;  // the item ends what runs; false = it starts its mode
};

struct TrayRecordingItems {
    TrayRecordingItem record;
    TrayRecordingItem stream;
    bool replayToggleEnabled;
    bool replayActive;
};

// The running one offers its stop and grays the other: neither may end the other by accident. A running replay buffer
// blocks nothing, because both starts take over from it.
constexpr TrayRecordingItems SelectTrayRecordingItems(TrayRecordingInputs inputs) {
    const bool recording = inputs.activity == TrayActivity::Recording;
    const bool streaming = inputs.activity == TrayActivity::Streaming;
    TrayRecordingItems items{};
    items.record = recording ? TrayRecordingItem{L"Stop recording", inputs.ready, true}
                             : TrayRecordingItem{L"Start recording", inputs.ready && !streaming, false};
    const bool canStream = inputs.ready && !recording && inputs.streamingAvailable;
    items.stream = streaming ? TrayRecordingItem{L"Stop streaming", inputs.ready, true}
                             : TrayRecordingItem{L"Start streaming", canStream, false};
    items.replayToggleEnabled = !recording && !streaming;
    items.replayActive = inputs.activity == TrayActivity::ReplayBuffer;
    return items;
}

}  // namespace ce::frontend
