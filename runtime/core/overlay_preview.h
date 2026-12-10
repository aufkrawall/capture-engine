// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The settings preview's renderer (ce_overlay_render_preview, API 2.3): the overlay's own CPU raster path, on the
// caller's thread, over the settings a page names.
//
// Why the declaration lives here and not in common/overlay: runtime/api may include runtime/core/core.h and nothing
// else of runtime/core (tools/module_boundaries.json), so a C entry point can only reach a renderer that arrives
// through core.h. core.h includes this header for exactly that reason; the alternative - declaring the renderer in
// core.h itself - would put a preview's whole type set into the runtime's central header, and every runtime/api
// translation unit includes that header. The implementation needs common/overlay (the panel, the font atlas and the
// CPU rasterizer) and common/config (OverlayConfig), neither of which runtime/api may include, which is why the
// entry point there only resolves the settings and hands them over.
//
// Nothing here touches a capture, an encoder or the hook, and nothing is installed in the renderer's seams
// (common/overlay/overlay_renderer_seams.h): a preview in the runtime process is not the hook, so a line the overlay
// renderer logs stays unformatted and its "is the process alive" answer stays the default.

#include "include/cengine/cengine.h"
#include "runtime/settings/settings_store.h"

#include <cstddef>
#include <cstdint>
#include <vector>

struct HardwareSensorsConfig;
struct OverlayConfig;

namespace ce::engine {

// The sample codes of ce_overlay_render_preview (CE_OVERLAY_SAMPLE_*), in the same order.
enum class OverlayPreviewSample : uint8_t { Normal = 0, FrameGeneration = 1, EncoderOverload = 2, Idle = 3 };

// The longest edge a preview canvas may have. A page names a game resolution, and a preview is an image for a page,
// not a frame: 4096 covers every resolution a game is played at while keeping the worst case at 64 MiB of caller
// buffer (4096 x 4096 x 4), which is a bound a page cannot raise by asking for 64k. A clamped canvas is what the
// caller reads back from `width`/`height`.
inline constexpr uint32_t kOverlayPreviewMaxEdge = 4096;

// What the preview draws from: the overlay's own settings, and the sensors that decide which readings its rows have.
struct OverlayPreviewSettings {
    const OverlayConfig& overlay;
    const HardwareSensorsConfig& sensors;
};

// The saved [Overlay] settings with the pending values of an open edit applied - what a page must see before it
// commits. `pending` holds copies of the edit's own entries (runtime/api/settings_edit.h); only keys of the [Overlay]
// section are read, and only the ones the renderer draws, so a pending key that no preview element shows (an update
// interval, a recording flag) changes nothing here. A key the edit removes is resolved to the value the loader would
// read for a missing key, because that is what the commit would publish.
void ResolveOverlayPreviewConfig(const OverlayConfig& saved, const std::vector<ce::runtime::SettingsEdit>& pending,
                                 OverlayConfig& out);
// The same for [HardwareSensors]: which sensors are off. Which device a selector names changes no picture.
void ResolveSensorPreviewConfig(const HardwareSensorsConfig& saved,
                                const std::vector<ce::runtime::SettingsEdit>& pending, HardwareSensorsConfig& out);

// Renders one sample as the overlay would appear over a game of `gameWidth` x `gameHeight`, into the caller's buffer.
//
// The buffer contract is ce_image_t's: `pixels` NULL answers `needed` and renders nothing; a buffer smaller than
// `needed` answers CE_E_BUFFER_TOO_SMALL with `needed` and `stride` set, so the retry can size itself; otherwise the
// pixels are written top-down as straight-alpha BGRA, `width` and `height` are the clamped canvas, and `stride` is
// width * 4 rounded up to 16 bytes. The bytes of a row past width * 4 are zeroed, and nothing past `needed` is
// touched. The image is transparent everywhere the overlay does not paint, so a page composites it over its own
// picture; with [Overlay] enabled=false nothing is painted at all, which is what the game would show.
//
// Returns CE_E_UNSUPPORTED when no font at all can be rasterized (a system without any of the fallback faces), and
// CE_E_INVALID_ARGUMENT for a zero canvas: every other answer is CE_OK.
ce_status_t RenderOverlayPreview(const OverlayPreviewSettings& saved,
                                 const std::vector<ce::runtime::SettingsEdit>& pending, OverlayPreviewSample sample,
                                 uint32_t gameWidth, uint32_t gameHeight, ce_image_t* out);

}  // namespace ce::engine
