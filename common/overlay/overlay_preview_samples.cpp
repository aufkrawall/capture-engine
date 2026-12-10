#include "overlay_preview_samples.h"

#include <iterator>

// Fixed content for the settings preview. The series below are literals rather than a formula or a clock read: two
// previews of the same settings have to paint the same pixels, and a table is the only form of that promise nothing
// can drift from. The shapes follow the states the plan asks for - a healthy session around 140 fps, a
// frame-generation session whose base frames are 21.7 ms apart, and an encoder that falls behind to 84 ms - not
// measurements of this machine.

namespace ce::overlay_preview {
namespace {

// The labels the latency row can become, so the row keeps its width when the estimate changes source.
const char* const kLatencyLabels[] = {"PC Latency~", "Latency est.", "PC Latency"};

// A steady 140 fps session: a tight band just under the 7.1 ms one frame takes, with the occasional long frame
// the peak label names.
const float kNormalFrameMs[kGraphPoints] = {
    13.8f, 7.1f,  7.2f,  7.3f, 7.4f, 7.2f,  7.3f,  7.4f,  7.5f,  7.0f,  7.4f, 7.5f, 7.0f,  7.1f,  7.2f, 7.0f, 7.1f,
    7.2f,  7.3f,  7.4f,  7.2f, 7.3f, 7.4f,  13.5f, 7.0f,  7.4f,  7.5f,  7.0f, 7.1f, 7.2f,  7.0f,  7.1f, 7.2f, 7.3f,
    7.4f,  7.2f,  7.3f,  7.4f, 7.5f, 7.0f,  7.4f,  7.5f,  7.0f,  7.1f,  7.2f, 7.0f, 13.1f, 13.8f, 7.3f, 7.4f, 7.2f,
    7.3f,  7.4f,  7.5f,  7.0f, 7.4f, 7.5f,  7.0f,  7.1f,  7.2f,  7.0f,  7.1f, 7.2f, 7.3f,  7.4f,  7.2f, 7.3f, 7.4f,
    7.5f,  13.0f, 7.4f,  7.5f, 7.0f, 7.1f,  7.2f,  7.0f,  7.1f,  7.2f,  7.3f, 7.4f, 7.2f,  7.3f,  7.4f, 7.5f, 7.0f,
    7.4f,  7.5f,  7.0f,  7.1f, 7.2f, 7.0f,  7.1f,  13.2f, 7.3f,  13.8f, 7.2f, 7.3f, 7.4f,  7.5f,  7.0f, 7.4f, 7.5f,
    7.0f,  7.1f,  7.2f,  7.0f, 7.1f, 7.2f,  7.3f,  7.4f,  7.2f,  7.3f,  7.4f, 7.5f, 7.0f,  13.4f, 7.5f, 7.0f, 7.1f,
    7.2f,  7.0f,  7.1f,  7.2f, 7.3f, 7.4f,  7.2f,  7.3f,  7.4f,  7.5f,  7.0f, 7.4f, 7.5f,  7.0f,  7.1f, 7.2f, 7.0f,
    7.1f,  7.2f,  13.3f, 7.4f, 7.2f, 13.8f, 7.4f,  7.5f,  7.0f,  7.4f,  7.5f, 7.0f, 7.1f,  7.2f,  7.0f, 7.1f, 7.2f,
    7.3f,  7.4f,  7.2f,  7.3f, 7.4f, 7.5f,  7.0f,  7.4f,  13.5f, 7.0f,  7.1f, 7.2f, 7.0f,  7.1f,  7.2f, 7.3f, 7.4f,
    7.2f,  7.3f,  7.4f,  7.5f, 7.0f, 7.4f,  7.5f,  7.0f,  7.1f,  7.2f,  7.0f, 7.1f,
};

// Frame generation at 3x: the output frames land about 7 ms apart, with the composed gaps the multiplier leaves
// behind as the taller points.
const float kFrameGenerationFrameMs[kGraphPoints] = {
    6.9f, 7.1f, 7.3f, 7.0f, 7.2f, 7.2f, 6.9f, 7.1f, 7.3f, 7.0f, 7.0f, 7.2f, 9.4f, 7.1f, 7.3f, 7.3f, 7.0f, 7.2f, 6.9f,
    7.1f, 7.1f, 7.3f, 7.0f, 7.2f, 6.9f, 6.9f, 7.1f, 7.3f, 7.0f, 7.2f, 7.2f, 6.9f, 7.1f, 7.3f, 7.0f, 9.5f, 9.4f, 6.9f,
    7.1f, 7.3f, 7.3f, 7.0f, 7.2f, 6.9f, 7.1f, 7.1f, 7.3f, 7.0f, 7.2f, 6.9f, 6.9f, 7.1f, 7.3f, 7.0f, 7.2f, 7.2f, 6.9f,
    7.1f, 9.8f, 7.0f, 7.0f, 7.2f, 6.9f, 7.1f, 7.3f, 7.3f, 7.0f, 7.2f, 6.9f, 7.1f, 7.1f, 7.3f, 7.0f, 7.2f, 6.9f, 6.9f,
    7.1f, 7.3f, 7.0f, 7.2f, 7.2f, 9.4f, 7.1f, 9.4f, 7.0f, 7.0f, 7.2f, 6.9f, 7.1f, 7.3f, 7.3f, 7.0f, 7.2f, 6.9f, 7.1f,
    7.1f, 7.3f, 7.0f, 7.2f, 6.9f, 6.9f, 7.1f, 7.3f, 7.0f, 9.7f, 7.2f, 6.9f, 7.1f, 7.3f, 7.0f, 7.0f, 7.2f, 6.9f, 7.1f,
    7.3f, 7.3f, 7.0f, 7.2f, 6.9f, 7.1f, 7.1f, 7.3f, 7.0f, 7.2f, 6.9f, 6.9f, 7.1f, 9.8f, 7.0f, 7.2f, 9.4f, 6.9f, 7.1f,
    7.3f, 7.0f, 7.0f, 7.2f, 6.9f, 7.1f, 7.3f, 7.3f, 7.0f, 7.2f, 6.9f, 7.1f, 7.1f, 7.3f, 7.0f, 7.2f, 6.9f, 9.4f, 7.1f,
    7.3f, 7.0f, 7.2f, 7.2f, 6.9f, 7.1f, 7.3f, 7.0f, 7.0f, 7.2f, 6.9f, 7.1f, 7.3f, 7.3f, 7.0f, 7.2f, 6.9f, 7.1f, 7.1f,
    7.3f, 7.0f, 9.7f, 6.9f, 6.9f, 7.1f, 9.4f, 7.0f, 7.2f, 7.2f, 6.9f,
};

// An encoder that cannot keep up: frames from 25 ms to 84 ms, the shape a page has to show the alert over.
const float kEncoderOverloadFrameMs[kGraphPoints] = {
    25.0f, 25.7f, 26.4f, 27.1f, 27.8f, 28.8f, 29.5f, 30.2f, 30.9f, 31.6f, 32.6f, 33.3f, 25.0f, 25.7f, 26.4f, 27.4f,
    28.1f, 28.8f, 29.5f, 30.2f, 63.2f, 31.9f, 32.6f, 33.3f, 25.0f, 26.0f, 26.7f, 27.4f, 28.1f, 28.8f, 29.8f, 30.5f,
    31.2f, 31.9f, 32.6f, 33.6f, 25.3f, 26.0f, 26.7f, 27.4f, 28.4f, 29.1f, 29.8f, 62.5f, 84.1f, 32.2f, 32.9f, 33.6f,
    25.3f, 26.0f, 27.0f, 27.7f, 28.4f, 29.1f, 29.8f, 30.8f, 31.5f, 32.2f, 32.9f, 33.6f, 25.6f, 26.3f, 27.0f, 27.7f,
    28.4f, 29.4f, 62.1f, 30.8f, 31.5f, 32.2f, 33.2f, 33.9f, 25.6f, 26.3f, 27.0f, 28.0f, 28.7f, 29.4f, 30.1f, 30.8f,
    31.8f, 32.5f, 33.2f, 33.9f, 25.6f, 26.6f, 27.3f, 28.0f, 28.7f, 61.4f, 30.4f, 84.1f, 31.8f, 32.5f, 33.2f, 25.2f,
    25.9f, 26.6f, 27.3f, 28.0f, 29.0f, 29.7f, 30.4f, 31.1f, 31.8f, 32.8f, 33.5f, 25.2f, 25.9f, 26.6f, 27.6f, 28.3f,
    61.0f, 29.7f, 30.4f, 31.4f, 32.1f, 32.8f, 33.5f, 25.2f, 26.2f, 26.9f, 27.6f, 28.3f, 29.0f, 30.0f, 30.7f, 31.4f,
    32.1f, 32.8f, 33.8f, 25.5f, 26.2f, 26.9f, 27.6f, 60.6f, 29.3f, 30.0f, 84.1f, 31.4f, 32.4f, 33.1f, 33.8f, 25.5f,
    26.2f, 27.2f, 27.9f, 28.6f, 29.3f, 30.0f, 31.0f, 31.7f, 32.4f, 33.1f, 33.8f, 25.8f, 26.5f, 27.2f, 59.9f, 28.6f,
    29.6f, 30.3f, 31.0f, 31.7f, 32.4f, 33.4f, 25.1f, 25.8f, 26.5f, 27.2f, 28.2f, 28.9f, 29.6f, 30.3f, 31.0f, 32.0f,
    32.7f, 33.4f, 25.1f, 25.8f, 26.8f, 59.5f,
};

Sample MakeNormal() {
    Sample sample;
    sample.name = "normal";
    sample.recordingLive = true;
    overlay_panel::Inputs& in = sample.inputs;
    in.api = "DX11 -> DX12 (DXUP)";
    in.fps = 140.0f;
    in.averageFps = 100.0f;
    in.low1Fps = 20.0f;
    in.low01Fps = 20.0f;
    in.latencyLabel = "Latency est.";
    in.latencyLabelChoices = kLatencyLabels;
    in.latencyLabelChoiceCount = std::size(kLatencyLabels);
    in.latencyValid = true;
    in.latencyMs = 14.9f;
    in.gpu.name = "RTX 5070";
    in.gpu.load = {true, 60.0f};
    in.gpu.temperatureC = {true, 60.0f};
    in.gpu.powerW = {true, 135.0f};
    in.gpu.fanRpm = {true, 769.0f};
    in.gpu.coreMhz = {true, 2910.0f};
    in.gpu.memoryMhz = {true, 17001.0f};
    in.gpu.voltageV = {true, 0.92f};
    in.cpu.name = "5700X";
    in.cpu.load = 14.0f;
    in.cpu.peakCoreLoad = 52.0f;
    in.cpu.temperatureC = {true, 73.0f};
    in.cpu.powerW = {true, 72.0f};
    in.cpu.coreMhz = {true, 4191.0f};
    in.cpu.peakCoreMhz = {true, 4569.0f};
    in.sensorColumns = overlay_panel::kColumnTemperature | overlay_panel::kColumnPower | overlay_panel::kColumnClock |
                       overlay_panel::kColumnFan;
    in.vram = {true, true, 4.31f, 11.66f};
    in.ram = {true, true, 12.76f, 31.93f};
    in.recording.kind = overlay_panel::RecordingKind::Live;
    in.recording.text = "REC 00:00:01";
    sample.graphSamples = kNormalFrameMs;
    sample.graphMinMs = 0.0f;
    sample.graphMaxMs = 33.0f;
    sample.graphScaleMs = 33.0f;
    sample.graphPeakMs = 13.8f;
    sample.graphPeakTone = overlay_panel::Tone::Warn;
    return sample;
}

Sample MakeFrameGeneration() {
    Sample sample;
    sample.name = "frame-generation";
    sample.frameGenerationActive = true;
    overlay_panel::Inputs& in = sample.inputs;
    in.api = "DX11 -> DX12 (DXUP)";
    in.fps = 139.0f;
    in.averageFps = 136.0f;
    in.low1Fps = 112.0f;
    in.low01Fps = 94.0f;
    in.latencyLabel = "Latency est.";
    in.latencyLabelChoices = kLatencyLabels;
    in.latencyLabelChoiceCount = std::size(kLatencyLabels);
    in.latencyValid = true;
    in.latencyMs = 31.6f;
    in.fgLabel = "DLSS FG";
    in.fgMultiplier = 3;
    in.fgBaseFps = 46.0f;
    in.fgOutputFps = 139.0f;
    in.gpu.name = "RTX 5070";
    in.gpu.load = {true, 60.0f};
    in.gpu.temperatureC = {true, 60.0f};
    in.gpu.powerW = {true, 135.0f};
    in.gpu.fanRpm = {true, 769.0f};
    in.gpu.coreMhz = {true, 2910.0f};
    in.gpu.memoryMhz = {true, 17001.0f};
    in.gpu.voltageV = {true, 0.92f};
    in.cpu.name = "5700X";
    in.cpu.load = 14.0f;
    in.cpu.peakCoreLoad = 52.0f;
    in.cpu.temperatureC = {true, 73.0f};
    in.cpu.powerW = {true, 72.0f};
    in.cpu.coreMhz = {true, 4191.0f};
    in.cpu.peakCoreMhz = {true, 4569.0f};
    in.sensorColumns = overlay_panel::kColumnTemperature | overlay_panel::kColumnPower | overlay_panel::kColumnClock |
                       overlay_panel::kColumnFan;
    in.vram = {true, true, 4.31f, 11.66f};
    in.ram = {true, true, 12.76f, 31.93f};
    sample.graphSamples = kFrameGenerationFrameMs;
    sample.graphMinMs = 0.0f;
    sample.graphMaxMs = 33.0f;
    sample.graphScaleMs = 33.0f;
    sample.graphPeakMs = 9.4f;
    sample.graphPeakTone = overlay_panel::Tone::Label;
    return sample;
}

Sample MakeEncoderOverload() {
    Sample sample;
    sample.name = "encoder-overload";
    sample.recordingLive = true;
    overlay_panel::Inputs& in = sample.inputs;
    in.api = "DX11 -> DX12 (DXUP)";
    in.fps = 38.0f;
    in.averageFps = 61.0f;
    in.low1Fps = 19.0f;
    in.low01Fps = 11.0f;
    in.latencyLabel = "Latency est.";
    in.latencyLabelChoices = kLatencyLabels;
    in.latencyLabelChoiceCount = std::size(kLatencyLabels);
    in.latencyValid = true;
    in.latencyMs = 62.4f;
    in.gpu.name = "RTX 5070";
    in.gpu.load = {true, 99.0f};
    in.gpu.temperatureC = {true, 84.0f};
    in.gpu.powerW = {true, 214.0f};
    in.gpu.fanRpm = {true, 2140.0f};
    in.gpu.coreMhz = {true, 2910.0f};
    in.gpu.memoryMhz = {true, 17001.0f};
    in.gpu.voltageV = {true, 0.92f};
    in.cpu.name = "5700X";
    in.cpu.load = 96.0f;
    in.cpu.peakCoreLoad = 100.0f;
    in.cpu.temperatureC = {true, 73.0f};
    in.cpu.powerW = {true, 72.0f};
    in.cpu.coreMhz = {true, 4191.0f};
    in.cpu.peakCoreMhz = {true, 4569.0f};
    in.sensorColumns = overlay_panel::kColumnTemperature | overlay_panel::kColumnPower | overlay_panel::kColumnClock |
                       overlay_panel::kColumnFan;
    in.vram = {true, true, 11.40f, 11.66f};
    in.ram = {true, true, 29.00f, 31.93f};
    in.recording.kind = overlay_panel::RecordingKind::Live;
    in.recording.text = "REC 00:12:47";
    in.recording.warning = "!ENCODER OVERLOAD!";
    sample.graphSamples = kEncoderOverloadFrameMs;
    sample.graphMinMs = 0.0f;
    sample.graphMaxMs = 100.0f;
    sample.graphScaleMs = 100.0f;
    sample.graphPeakMs = 84.1f;
    sample.graphPeakTone = overlay_panel::Tone::Crit;
    return sample;
}

// The healthy session with nobody recording it, which is the state [Overlay] warn_not_recording is about.
Sample MakeIdle() {
    Sample sample = MakeNormal();
    sample.name = "idle";
    sample.recordingLive = false;
    sample.inputs.recording = {};
    return sample;
}

}  // namespace

const Sample& GetSample(State state) {
    static const Sample normal = MakeNormal();
    static const Sample frameGeneration = MakeFrameGeneration();
    static const Sample encoderOverload = MakeEncoderOverload();
    static const Sample idle = MakeIdle();
    switch (state) {
        case State::FrameGeneration:
            return frameGeneration;
        case State::EncoderOverload:
            return encoderOverload;
        case State::Idle:
            return idle;
        case State::Normal:
            break;
    }
    return normal;
}

}  // namespace ce::overlay_preview
