#pragma once

// The four states the settings preview offers (ce_overlay_render_preview, API 2.3), as fixed content: which rows a
// state shows, the values in them and the frame times its graph plots.
//
// Nothing here reads a clock, a sensor or a random number, and nothing depends on the machine. Two previews of the
// same settings therefore paint identical pixels, which is what lets a page compare images and a test hash them.
// The samples describe the *state*, not the settings: the renderer adds the rows the overlay settings leave enabled,
// the font's scale and the canvas, then asks overlay_panel::Build for the panel's draw list.
//
// The values are shapes a user recognizes - a healthy session, a frame-generation session, an encoder that cannot
// keep up, a game nobody records - not measurements from this machine. A sensor that reads "--" in a game reads a value here, because the
// preview has to show the layout's room for a reading, not this machine's luck with a driver.

#include <cstdint>

#include "overlay_panel.h"

namespace ce::overlay_preview {

// The states of ce_overlay_render_preview, in the order of its sample codes.
enum class State : uint8_t { Normal = 0, FrameGeneration = 1, EncoderOverload = 2, Idle = 3 };

// The hook's graph span plus one guard sample past each edge (hook/overlay/overlay_adapter.h: 180 slots, 182
// points), so the preview draws the same count into the same box the hook fills.
inline constexpr int kGraphPoints = 182;

struct Sample {
    const char* name = "";               // the state, as a log line or a test name says it
    bool frameGenerationActive = false;  // the FG rows need the state, not just the [Overlay] setting
    bool recordingLive = false;          // the recording row prints a timer rather than NOT RECORDING

    // Everything the panel prints. `rowMask`, `sensorColumns`, `unit`, `maxWidth` and the whole graph section are the
    // renderer's to fill, because they follow the settings and the font rather than the state: a sample that set them would
    // override the user's own choices. `recording` holds the live text (or nothing); the renderer substitutes the
    // idle NOT RECORDING warning when the state has no live recording, as the hook does.
    overlay_panel::Inputs inputs;

    // The frame-time graph. `graphSamples` is kGraphPoints values in milliseconds, oldest first, and the labels are
    // the text the hook's scale rule prints for them at this state's frame rate; the scale is a whole number of
    // milliseconds, which is how the hook formats it too.
    const float* graphSamples = nullptr;
    float graphMinMs = 0.0f;
    float graphMaxMs = 33.0f;
    float graphScaleMs = 33.0f;
    float graphPeakMs = 0.0f;
    overlay_panel::Tone graphPeakTone = overlay_panel::Tone::Label;
};

// One of the samples. The reference is to immutable storage and stays valid for the life of the process.
const Sample& GetSample(State state);

}  // namespace ce::overlay_preview
