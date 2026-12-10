// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The settings preview's paint step and pixel step: the panel scene for one sample, the overlay's own draw list, the
// CPU rasterizer and the straight-alpha image ce_image_t promises.
//
// Everything happens on the caller's thread and nothing is shared: each call builds its own font atlas, renderer and
// backend, so two pages previewing at the same time cannot see each other's state, and a preview never competes with
// a recording for an encoder or a device. The cost - one GDI font atlas and one canvas-sized raster - is what a
// preview click pays; it is not on any capture, encode or hook thread.

#include "runtime/core/overlay_preview.h"
#include "runtime/core/overlay_preview_paint.h"

#include "common/config/config.h"
#include "common/overlay/custom_overlay_cpu_raster_backend.h"
#include "common/overlay/overlay_cpu_raster.h"
#include "common/overlay/overlay_layout_policy.h"
#include "common/overlay/overlay_panel.h"
#include "common/overlay/overlay_panel_draw.h"
#include "common/overlay/overlay_preview_samples.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace ce::engine {
namespace {

// The panel is laid out for a 14 px base font, so every spacing in it scales with the font the user chose. The hook
// takes the same ratio from its renderer (hook/overlay/overlay_adapter_render.cpp).
constexpr float kLayoutBasePixels = 14.0f;

static_assert(static_cast<int>(OverlayPreviewSample::Normal) == CE_OVERLAY_SAMPLE_NORMAL,
              "the preview's sample order is the C API's");
static_assert(static_cast<int>(OverlayPreviewSample::FrameGeneration) == CE_OVERLAY_SAMPLE_FRAME_GENERATION,
              "the preview's sample order is the C API's");
static_assert(static_cast<int>(OverlayPreviewSample::EncoderOverload) == CE_OVERLAY_SAMPLE_ENCODER_OVERLOAD,
              "the preview's sample order is the C API's");
static_assert(static_cast<int>(OverlayPreviewSample::Idle) == CE_OVERLAY_SAMPLE_IDLE,
              "the preview's sample order is the C API's");

overlay_preview::State ToSampleState(OverlayPreviewSample sample) {
    switch (sample) {
        case OverlayPreviewSample::FrameGeneration:
            return overlay_preview::State::FrameGeneration;
        case OverlayPreviewSample::EncoderOverload:
            return overlay_preview::State::EncoderOverload;
        case OverlayPreviewSample::Idle:
            return overlay_preview::State::Idle;
        case OverlayPreviewSample::Normal:
            break;
    }
    return overlay_preview::State::Normal;
}

overlay_panel::Layout ToPanelLayout(OverlayLayout layout) {
    switch (layout) {
        case OverlayLayout::List:
            return overlay_panel::Layout::List;
        case OverlayLayout::Meters:
            return overlay_panel::Layout::Meters;
        case OverlayLayout::Strip:
            return overlay_panel::Layout::Strip;
        case OverlayLayout::Hero:
            break;
    }
    return overlay_panel::Layout::Hero;
}

// The word the graph's scale label carries: the two states the [Overlay] frametime_source selects, named the way the
// hook names them (OverlayAdapter::FrameTimingLabel).
const char* FrameTimeWord(FrameTimeSource source) {
    return source == FrameTimeSource::Presentation ? "Present" : "Display";
}

// The rows of a sample, gated by the settings that decide whether a row exists at all.
uint32_t RowMaskFor(const OverlayConfig& overlay, const overlay_preview::Sample& content) {
    overlay_layout::RowInputs rows;
    rows.showGPU = overlay.showGPU;
    // The clock rows follow the readings, as in a game (HardwareHistory).
    rows.showCPU = overlay.showCPU;
    rows.showVRAM = overlay.showVRAM;
    rows.showRAM = overlay.showRAM;
    rows.showFPS = overlay.showFPS;
    rows.showFPSAverages = overlay.showFPS;
    rows.showSystemLatency = overlay.showSystemLatency;
    rows.showFG = overlay.showFG;
    rows.fgActive = content.frameGenerationActive;
    rows.showRecording = overlay.showRecording;
    rows.recordingActive = content.recordingLive;
    // The blinking idle warning is a setting, not a state: it only appears when the user asked for it.
    rows.warnNotRecording = overlay.warnNotRecording && !content.recordingLive;
    return overlay_layout::BuildOverlayRowMask(rows);
}

// Takes the readings of switched-off sensors out of a sample, so its rows and columns are the ones a game would show.
// The load and the memory in use come from Windows and stay.
void ApplySensors(const HardwareSensorsConfig& sensors, overlay_panel::Inputs& inputs) {
    const bool all = NormalizeConfigToken(sensors.enabled) != "off";
    const auto keep = [all](const std::string& selector, overlay_panel::Reading& reading) {
        if (!all || NormalizeConfigToken(selector) == "off")
            reading = {};
    };
    keep(sensors.gpuTemperature, inputs.gpu.temperatureC);
    keep(sensors.gpuPackagePower, inputs.gpu.powerW);
    keep(sensors.gpuFan, inputs.gpu.fanRpm);
    keep(sensors.gpuCoreClock, inputs.gpu.coreMhz);
    keep(sensors.gpuMemoryClock, inputs.gpu.memoryMhz);
    keep(sensors.gpuVoltage, inputs.gpu.voltageV);
    keep(sensors.cpuTemperature, inputs.cpu.temperatureC);
    keep(sensors.cpuPackagePower, inputs.cpu.powerW);
    keep(sensors.cpuCoreClock, inputs.cpu.coreMhz);
    keep(sensors.cpuCoreClock, inputs.cpu.peakCoreMhz);
    overlay_panel::HardwareHistory columns;
    columns.Apply(inputs);
}

// The rasterizer blends with premultiplied color in 0xAARRGGBB, which is ce_image_t's BGRA byte order already, while
// ce_image_t promises straight alpha: a page composites the image over its own picture, and a premultiplied pixel
// would darken the overlay's own text there. Fully opaque and fully transparent pixels are their own straight form,
// which is what most of a panel is.
uint32_t ToStraightAlpha(uint32_t premultiplied) {
    const uint32_t alpha = (premultiplied >> 24) & 0xFFu;
    if (alpha == 0 || alpha == 0xFF)
        return premultiplied;
    const auto unscale = [alpha](uint32_t channel) { return (std::min)(255u, (channel * 255u + alpha / 2u) / alpha); };
    return (alpha << 24) | (unscale((premultiplied >> 16) & 0xFFu) << 16) |
           (unscale((premultiplied >> 8) & 0xFFu) << 8) | unscale(premultiplied & 0xFFu);
}

// Copies a premultiplied canvas into the caller's buffer, straightening the alpha and zeroing each row's padding so
// a page that hashes or compares `needed` bytes sees the same bytes twice. Nothing past `needed` is written.
void WriteImage(const std::vector<uint32_t>& premultiplied, uint32_t width, uint32_t height, uint32_t stride,
                uint8_t* pixels) {
    for (uint32_t y = 0; y < height; ++y) {
        uint32_t* row = reinterpret_cast<uint32_t*>(pixels + static_cast<size_t>(y) * stride);
        const uint32_t* source = premultiplied.data() + static_cast<size_t>(y) * width;
        for (uint32_t x = 0; x < width; ++x)
            row[x] = ToStraightAlpha(source[x]);
        std::memset(row + width, 0, stride - width * 4u);
    }
}

}  // namespace

bool BuildOverlayPreviewPaint(const OverlayPreviewSettings& settings, OverlayPreviewSample sample, int canvasWidth,
                              int canvasHeight, const ce::overlay_panel::TextMeasure& measure,
                              OverlayPreviewPaint& paint) {
    const OverlayConfig& overlay = settings.overlay;
    paint = OverlayPreviewPaint{};
    if (!overlay.showOverlay || canvasWidth <= 0 || canvasHeight <= 0)
        return false;

    const overlay_preview::Sample& content = overlay_preview::GetSample(ToSampleState(sample));
    overlay_panel::Inputs inputs = content.inputs;
    inputs.rowMask = RowMaskFor(overlay, content);
    ApplySensors(settings.sensors, inputs);
    if ((inputs.rowMask & overlay_layout::kRowRecording) == 0) {
        inputs.recording = {};
    } else if (!content.recordingLive) {
        // An idle session keeps the row only to warn, and then it says NOT RECORDING instead of a timer, exactly as
        // the hook's frame layout decides it.
        inputs.recording = {};
        inputs.recording.kind = overlay_panel::RecordingKind::NotRecording;
        inputs.recording.text = "NOT RECORDING";
    }

    // The graph's own labels: the scale the hook would print for this series, and its peak. A whole number of
    // milliseconds is the hook's format too ("33 ms | Display").
    char scaleLabel[64];
    char peakLabel[32];
    std::snprintf(scaleLabel, sizeof(scaleLabel), "%ld ms | %s", std::lround(content.graphScaleMs),
                  FrameTimeWord(overlay.frameTimeSource));
    std::snprintf(peakLabel, sizeof(peakLabel), "%.1f ms", content.graphPeakMs);
    inputs.graph.shown = overlay.showFrameTime;
    inputs.graph.scaleLabel = scaleLabel;
    inputs.graph.peakLabel = peakLabel;
    inputs.graph.peakTone = content.graphPeakTone;

    const overlay_panel::FontMetrics base = measure.Font(overlay_panel::Size::Base);
    inputs.unit = base.pixelSize > 0.0f ? base.pixelSize / kLayoutBasePixels : 1.0f;
    const float padding = static_cast<float>(overlay.padding);
    // A panel wider than the canvas has to wrap to it, as it does in a game window that is smaller than the overlay
    // was designed for.
    inputs.maxWidth = (std::max)(0.0f, static_cast<float>(canvasWidth) - padding * 2.0f);

    overlay_panel::Build(ToPanelLayout(overlay.layout), inputs, measure, paint.scene);
    if (paint.scene.width <= 0.0f || paint.scene.height <= 0.0f)
        return false;

    paint.x = padding;
    paint.y = padding;
    if (overlay.position == OverlayPosition::TopRight || overlay.position == OverlayPosition::BottomRight)
        paint.x = (std::max)(0.0f, static_cast<float>(canvasWidth) - padding - paint.scene.width);
    if (overlay.position == OverlayPosition::BottomLeft || overlay.position == OverlayPosition::BottomRight)
        paint.y = (std::max)(0.0f, static_cast<float>(canvasHeight) - padding - paint.scene.height);

    // At 100%, like the atlas (RenderOverlayPreview).
    paint.style = overlay_panel::StyleFrom(overlay, 1.0f);
    paint.graphSamples = content.graphSamples;
    paint.graphSampleCount = overlay_preview::kGraphPoints;
    paint.graphMinMs = content.graphMinMs;
    paint.graphMaxMs = content.graphMaxMs;
    paint.graphColor = overlay.frametimeColor ? overlay.frametimeColor : paint.style.fps;
    return true;
}

ce_status_t RenderOverlayPreview(const OverlayPreviewSettings& saved,
                                 const std::vector<ce::runtime::SettingsEdit>& pending, OverlayPreviewSample sample,
                                 uint32_t gameWidth, uint32_t gameHeight, ce_image_t* out) {
    if (!out || gameWidth == 0 || gameHeight == 0)
        return CE_E_INVALID_ARGUMENT;

    // The canvas is the game's resolution, clamped per edge: a page cannot ask for a 64k x 64k image, and the bound
    // is a constant rather than a budget so the answer never depends on how much memory the machine has.
    const uint32_t width = (std::min)(gameWidth, kOverlayPreviewMaxEdge);
    const uint32_t height = (std::min)(gameHeight, kOverlayPreviewMaxEdge);
    // 16 bytes per row keeps a row a whole number of the widest vector word, so a page copying the image row by row
    // never starts a load or a store on an unaligned address.
    const uint32_t stride = (width * 4u + 15u) & ~15u;
    const size_t needed = static_cast<size_t>(stride) * height;
    out->width = width;
    out->height = height;
    out->stride = stride;
    out->needed = needed;
    if (!out->pixels)
        return CE_OK;
    if (out->capacity < needed)
        return CE_E_BUFFER_TOO_SMALL;

    OverlayConfig resolved;
    ResolveOverlayPreviewConfig(saved.overlay, pending, resolved);
    HardwareSensorsConfig sensors;
    ResolveSensorPreviewConfig(saved.sensors, pending, sensors);
    if (!resolved.showOverlay) {
        // The overlay is off: the game shows none of it, and a page gets a transparent canvas rather than an error,
        // because "nothing is drawn" is a state a preview has to be able to show.
        std::memset(out->pixels, 0, needed);
        return CE_OK;
    }

    CustomOverlay::CpuRasterBackend backend;
    CustomOverlay::Renderer renderer;
    // 100 %: the runtime process does not know the game's DPI, and the image is the overlay's own layout in physical
    // pixels, which the page scales to its preview box. A scale the caller picked would change the panel's pixel
    // sizes and with them the hash a page or a test compares.
    if (!renderer.Initialize(&backend, 1.0f, overlay_panel::FontFrom(resolved)))
        return CE_E_UNSUPPORTED;

    overlay_panel::RendererMeasure measure(renderer);
    OverlayPreviewPaint paint;
    const bool painted =
        BuildOverlayPreviewPaint({resolved, sensors}, sample, static_cast<int>(width), static_cast<int>(height),
                                 measure, paint);

    renderer.BeginFrame(static_cast<int>(width), static_cast<int>(height));
    if (painted) {
        overlay_panel::DrawScene(renderer, paint.scene, paint.x, paint.y, paint.style);
        // The graph last, over everything that stays the same between text updates - the order the hook draws in.
        if (paint.scene.graph.valid && paint.graphSamples && paint.graphSampleCount >= 4) {
            renderer.DrawFrameTimeGraph(paint.x + paint.scene.graph.x, paint.y + paint.scene.graph.y,
                                        paint.scene.graph.width, paint.scene.graph.height, paint.graphSamples,
                                        paint.graphSampleCount, paint.graphMinMs, paint.graphMaxMs, paint.graphColor);
        }
    }
    renderer.EndFrame();

    ce::overlay_cpu_raster::FontAtlasView atlas;
    atlas.pixels = renderer.GetFont()->GetTextureData();
    atlas.width = renderer.GetFont()->GetTextureWidth();
    atlas.height = renderer.GetFont()->GetTextureHeight();
    ce::overlay_cpu_raster::Target target;
    target.width = static_cast<int>(width);
    target.height = static_cast<int>(height);
    std::vector<uint32_t> premultiplied;
    const bool rasterized =
        painted && ce::overlay_cpu_raster::Rasterize(renderer.GetVertices(), renderer.GetIndices(),
                                                     renderer.GetCommands(), atlas, target, premultiplied);
    if (!rasterized) {
        premultiplied.assign(static_cast<size_t>(width) * height, 0u);
    }
    WriteImage(premultiplied, width, height, stride, out->pixels);
    renderer.Shutdown();
    return CE_OK;
}

}  // namespace ce::engine
