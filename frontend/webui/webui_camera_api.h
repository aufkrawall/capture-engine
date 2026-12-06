// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The camera preview route's wire contract: the one place the route (webui_camera_routes.cpp) and the pane
// (assets/js/camera_preview.js) agree on, as webui_overlay_api.h does for the overlay preview.
//
//  GET /api/v1/camera/preview?device=<name|id>&width=W&height=H   (every parameter is optional)
//      -> 200, `Content-Type: application/octet-stream`, `X-CE-Width: W`, `X-CE-Height: H`
//         The body is one frame: straight-alpha BGRA, rows top down, every row exactly width * 4 bytes with no
//         alignment padding, so the page can hand it to `putImageData` after swapping the red and blue bytes. The
//         runtime writes 16-byte aligned rows (ce_image_t) and the route repacks them here, exactly as the overlay
//         route does: a page that had to honour a stride would carry a second layout rule for a picture it shows.
//      `device` speaks the FaceCamera.device row's vocabulary, and the pane sends that row's text back as it stands.
//      An absent, empty or "default" device is the camera the settings name: "default" is the row's own default value
//      (common/config/config_defaults.h), matched here case-insensitively the way mediaengine/video/
//      face_camera_capture.cpp matches it, and the route passes "" to the C API for all three, which is the ABI's own
//      word for that camera. A fresh install therefore asks for its configured camera instead of being refused.
//      Any other text is resolved against ce_enumerate_cameras, and that is how both of the row's spellings reach the
//      camera they name: the row whose friendly name - the one Windows lists, and the one the row's help invites - or
//      whose id (the camera's symbolic link) matches the text case-insensitively, exactly as the capture path matches
//      both, is the camera this route asks ce_camera_preview_frame for, and that row's `id` is what it passes. Text
//      that matches no row travels on as an id, so a runtime whose enumeration answers nothing (no camera connected,
//      or no list to read) cannot make a connected camera unreachable; the runtime is then what answers
//      CE_E_NOT_FOUND, i.e. the 404 below - "No camera with that name is connected, so choose another camera." - which
//      is a sentence about a name nothing answered to.
//      A device longer than 255 bytes (the ABI's own id length, ce_camera_info_t::id) is the one device refusal this
//      route raises: `400 {"error":"invalid_device"}`, with a sentence that names the bound. A query carrying `%00`
//      never reaches the route: webui_http_parse.cpp refuses an encoded NUL anywhere in the target with `400`
//      (`BadPercentEscape`), because a NUL cannot be a path or a query byte. Any other control byte decodes, and the
//      query decoder drops that whole pair (ParseQuery in the same file), so the request arrives as the absent device
//      it became - the configured camera - rather than truncating at the C string.
//      `width` and `height` default to the constants below and are bounded by them; a value outside the range, or one
//      that is not a decimal number, is `400 {"error":"invalid_size"}`. They are the canvas the page would like, not
//      a promise: ce_camera_preview_frame takes no size, so the runtime answers the frame the device produces and the
//      two X-CE headers are the size the page must use rather than the one it asked for.
//
// The C API's answers, one status and one machine code each, so a page can tell three states apart instead of showing
// one generic refusal. Every one of them is one renderable sentence, and the page shows it as written:
//      404 {"error":"unknown_device"}      no camera answers to that name or id (CE_E_NOT_FOUND). What to do: name
//                                          another camera, or plug this one back in.
//      409 {"error":"camera_busy"}         a recording or the replay buffer owns the camera (CE_E_BUSY). This is its
//                                          own sentence rather than a refusal, because nothing failed: two clients on
//                                          one device is what the capture path forbids, and the picture comes back
//                                          when the recording stops.
//      503 {"error":"camera_unsupported"}  this runtime has no camera preview at all (CE_E_UNSUPPORTED). A state the
//                                          runtime names, and its own code rather than `unavailable`, so a client that
//                                          reads codes does not have to parse a sentence to tell the two apart.
//                                          Today's runtime answers CE_E_UNSUPPORTED for every device, because the
//                                          device unit behind ce_camera_preview_frame has not landed yet, and the word
//                                          for that is "this version cannot show a camera picture yet" rather than
//                                          an error.
//      503 {"error":"unavailable"}         the runtime answered nothing for another reason - then its own sentence is
//                                          passed on, and the route's own when it has none. The same status as the
//                                          state above and a different code: "not yet" and "not now" are not the same
//                                          thing to tell a person.
//      500 {"error":"internal"}            the runtime's answer could not be repacked into the body.
//
// A non-GET (and non-HEAD) method is `405 {"error":"method_not_allowed"}`. HEAD runs the same route and builds the same
// answer - the same headers, the same frame read, the same body - and the serializer then writes neither the body
// (RFC 9110 9.3.2) nor a Content-Length for it (webui_http_response.cpp's `head_only`, pinned by
// tests/test_webui_http.cpp and by the route test), because a length without a body is a claim a HEAD answer does not
// carry out. So a HEAD goes on the wire with the frame's size in the two X-CE headers and no length at all, and the
// route still reads the frame: a page that sized a canvas from a HEAD would otherwise size it from nothing.
//
// Every answer goes through the request gate like the rest of the API, and the server adds CSP, nosniff and
// `Cache-Control: no-store` to it, so this route sets only its own content type and the two geometry headers: a
// refused answer keeps the uniform JSON document the no-store rule is keyed on.
//
// Nothing here encodes, nothing persists and no setting is opened: a frame is a read of a device, and no edit is
// created for it (unlike the overlay preview, which opens the page's draft).

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace ce::frontend::webui::camera_api {

inline constexpr std::string_view kPreviewPath = "/api/v1/camera/preview";

// The canvas a page gets when it names none, and the edges it may name. The ceiling is the preview family's 4096 (the
// runtime's kOverlayPreviewMaxEdge) on the request and on the answer alike: the facade refuses a frame a device reports
// wider or taller than this rather than allocating it, so the worst legal answer really is 64 MiB - webui_camera_routes
// asserts that this bound and the facade's kMaxCameraPreviewEdge are the same number. A floor of 16 keeps a request from
// asking for a picture of nothing.
inline constexpr uint32_t kDefaultWidth = 1280;
inline constexpr uint32_t kDefaultHeight = 720;
inline constexpr uint32_t kMinEdge = 16;
inline constexpr uint32_t kMaxEdge = 4096;

// The ABI's device length: ce_camera_info_t::id is char[256], so a name the runtime can hold is at most 255 bytes.
inline constexpr size_t kMaxDeviceBytes = 255;

// The answer's geometry headers, so the page sizes its canvas from the frame the runtime returned rather than from
// what it asked for.
inline constexpr std::string_view kWidthHeader = "X-CE-Width";
inline constexpr std::string_view kHeightHeader = "X-CE-Height";

// The content type of the pixels: deliberately not an image type, because nothing may decode this as a document and
// the page reads it as bytes.
inline constexpr std::string_view kPixelContentType = "application/octet-stream";

// The refusal codes of the two geometry and device mistakes, which are the route's own 400s.
inline constexpr std::string_view kInvalidDeviceCode = "invalid_device";
inline constexpr std::string_view kInvalidSizeCode = "invalid_size";
// The C API's three answers, each with its own code and status (see the block above). The two 503s are apart because a
// runtime that names its state and a runtime that answered nothing are different things to say.
inline constexpr std::string_view kUnknownDeviceCode = "unknown_device";
inline constexpr std::string_view kBusyCode = "camera_busy";
inline constexpr std::string_view kUnsupportedCode = "camera_unsupported";
inline constexpr std::string_view kUnavailableCode = "unavailable";

}  // namespace ce::frontend::webui::camera_api
