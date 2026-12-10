// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The overlay preview route's wire contract: the one place the route (webui_overlay_routes.cpp) and the pane
// (assets/js/overlay_preview.js) agree on, as webui_settings_api.h does for the editor.
//
//  GET /api/v1/overlay/preview?sample=N[&width=W][&height=H][&draft=<json>]
//      -> 200, `Content-Type: application/octet-stream`, `X-CE-Width: W`, `X-CE-Height: H`
//         The body is one image: straight-alpha BGRA, rows top down, every row exactly width * 4 bytes with no
//         alignment padding, so the page can hand it to `putImageData` after swapping the red and blue bytes.
//         The runtime writes 16-byte aligned rows (ce_image_t), and the route repacks them here rather than
//         publishing a stride: a page that had to honour a stride would carry a second layout rule for a picture
//         it only ever shows.
//      `sample` is required: 0 normal, 1 frame generation, 2 encoder overload, 3 a game nobody records (CE_OVERLAY_SAMPLE_*).
//      Anything else is `400 {"error":"invalid_sample"}`.
//      `width` and `height` default to the constants below and are bounded by them; a value outside the range,
//      or one that is not a decimal number, is `400 {"error":"invalid_size"}`. The runtime clamps to its own
//      maximum edge, so the answer's own headers are the size the page must use rather than the one it asked for.
//      `draft` is the open edit the preview must show: a JSON object of "Section.key" to the text the page would
//      store, exactly the `values` member of a settings draft body. Only the [Overlay] and [HardwareSensors] sections reach the
//      renderer, which is the C API's own rule; a malformed document is
//      `400 {"error":"invalid_draft"}`. Without it the preview shows the saved settings. The draft travels in the
//      query string, so the server's 8 KiB request line is what bounds it - a limit of its own would describe a
//      request no client can send.
//      A non-GET (and non-HEAD) method is `405 {"error":"method_not_allowed"}`, and a runtime without a renderer
//      is `503 {"error":"unavailable"}`.
//
// Every answer goes through the request gate like the rest of the API: the cookie, the Host and Origin check, and
// `Cache-Control: no-store` (the server adds it to every /api/ answer; this route sets only its own content type and
// the two geometry headers, so a refused answer keeps the uniform JSON document).
//
// Nothing here encodes: the renderer is the overlay's CPU raster path (ce_overlay_render_preview), which the page
// previews over its own backdrop. A page that asks for a game-sized canvas gets a picture, not a frame.

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace ce::frontend::webui::overlay_api {

inline constexpr std::string_view kPreviewPath = "/api/v1/overlay/preview";

// The samples the runtime renders, in the order of CE_OVERLAY_SAMPLE_*.
inline constexpr int32_t kSampleNormal = 0;
inline constexpr int32_t kSampleFrameGeneration = 1;
inline constexpr int32_t kSampleEncoderOverload = 2;
inline constexpr int32_t kSampleIdle = 3;

// The canvas a page gets when it names none, and the edges it may name: the runtime's own ceiling is 4096
// (kOverlayPreviewMaxEdge), and a smaller floor keeps a request from asking for a picture of nothing.
inline constexpr uint32_t kDefaultWidth = 1280;
inline constexpr uint32_t kDefaultHeight = 720;
inline constexpr uint32_t kMinEdge = 16;
inline constexpr uint32_t kMaxEdge = 4096;

// The draft bound: the settings editor sends the [Overlay] keys its open edit names, which are two dozen at most. The
// text of those entries needs no bound of its own, because the request line that carries them is capped at 8 KiB.
inline constexpr size_t kMaxDraftEntries = 128;

// The answer's geometry headers, so the page sizes its canvas from the runtime's clamped canvas rather than from
// what it asked for.
inline constexpr std::string_view kWidthHeader = "X-CE-Width";
inline constexpr std::string_view kHeightHeader = "X-CE-Height";

// The content type of the pixels. Deliberately not an image type: nothing may decode this as a document, and the
// page reads it as bytes.
inline constexpr std::string_view kPixelContentType = "application/octet-stream";

}  // namespace ce::frontend::webui::overlay_api
