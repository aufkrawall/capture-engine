// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// What the preview paints before a pixel exists: the panel's draw list, its style, where the panel sits on the canvas
// and the frame-time line the draw list's graph box carries. This is the seam a test uses to paint the very same
// draw list through the overlay's other composite (CustomOverlay::Renderer behind a backend, then
// overlay_cpu_raster::UpdateCommandCache, the route hook/overlay draws the DirectDraw overlay with) and compare the
// pixels with what the renderer writes.
//
// runtime/api never includes this header: its include rule admits runtime/core/core.h alone, and this type set is only
// useful to the renderer and to a test. The heavy includes live here so that core.h stays the light header every
// runtime/api unit takes.

#include "common/overlay/overlay_panel.h"
#include "common/overlay/overlay_panel_draw.h"
#include "runtime/core/overlay_preview.h"

#include <cstdint>

struct HardwareSensorsConfig;
struct OverlayConfig;

namespace ce::engine {

struct OverlayPreviewPaint {
    // The panel as overlay_panel::Build produced it, in panel coordinates.
    ce::overlay_panel::Scene scene;
    // The colors the scene's tones and fills resolve to.
    ce::overlay_panel::SceneStyle style;
    // Where the panel's top-left corner sits on the canvas, already padded and aligned to the overlay's position.
    float x = 0.0f;
    float y = 0.0f;
    // The frame-time line, drawn after everything else, as the hook draws it: `graphSamples` is one value per slot of
    // the sample's fixed series.
    const float* graphSamples = nullptr;
    int graphSampleCount = 0;
    float graphMinMs = 0.0f;
    float graphMaxMs = 0.0f;
    uint32_t graphColor = 0;
};

// Fills `paint` for a canvas of `canvasWidth` x `canvasHeight`. `measure` is the text measure of the renderer that
// will draw the list, because the panel's width depends on the font. False when the settings show no overlay or the
// scene came out empty: nothing is painted and the canvas stays transparent.
bool BuildOverlayPreviewPaint(const OverlayPreviewSettings& settings, OverlayPreviewSample sample, int canvasWidth,
                              int canvasHeight, const ce::overlay_panel::TextMeasure& measure,
                              OverlayPreviewPaint& paint);

}  // namespace ce::engine
