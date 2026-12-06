// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The hotkey capture routes' wire contract: the one place the routes (webui_hotkey_routes.cpp) and the Settings page
// (assets/js/hotkey_capture.js) agree on, as webui_camera_api.h does for the camera preview.
//
// The Settings page's hotkey rows record the combination a person presses, and the runtime records it: its low-level
// keyboard hook consumes every key press while a capture is armed (llm-wiki/webui-plan.md, section 13 slice 1C item 1),
// so a chord such as Ctrl+W cannot reach the browser, the page or a CaptureEngine hotkey. The browser's own keydown is
// therefore not the recorder any more: these two routes arm and disarm the runtime's capture, and the chord arrives
// afterwards as a `hotkey` event (webui_events.h) carrying the config text the settings loader reads back.
//
//  POST /api/v1/hotkey/capture
//      Optional body: {"timeout_ms":N} - how long the runtime waits for a chord (0 or an absent body means its own
//      default, which is 5 s today). N above kMaxTimeoutMs is 400 {"error":"invalid_timeout"} with a sentence that
//      names the bound; a body that is not a JSON object, or whose timeout_ms is not a number, is
//      400 {"error":"invalid_body"}.
//      -> 200 {"request":R,"timeout_ms":T}
//         The capture is armed. R is the ce_request_t the runtime gave the begin (its CE_EVENT_COMMAND_COMPLETED and
//         its CE_EVENT_HOTKEY_CAPTURED both carry it), and T is the number of milliseconds the runtime will wait before
//         it ends the capture itself - the value the page counts down, answered rather than assumed, because 0 asks for
//         the runtime's default and only the runtime knows what that is.
//      -> 409 {"error":"capture_busy","message":"<the runtime's sentence>"}
//         A capture already runs. The route does not invent a second sentence for it: the runtime answered CE_E_BUSY,
//         its own words are the answer, and a page that starts a second capture shows them. Two rows of one page
//         therefore cannot both wait for a chord, and a second tab's begin is answered by the runtime rather than by
//         the first tab's page.
//      -> 503 {"error":"capture_unsupported","message":"<sentence>"}
//         This runtime cannot observe a chord at all: its low-level keyboard hook is not installed, so the C API
//         answers CE_E_UNSUPPORTED instead of arming a capture that could only reach its timeout. The sentence says
//         what to do instead (type the combination into the settings file), because nothing is broken.
//      -> 503 {"error":"unavailable","message":"<sentence>"}
//         The runtime answered nothing for another reason - then its own sentence is passed on, and the route's own
//         when it has none. A different code from the state above: "not yet" and "not now" are not the same thing.
//
//  POST /api/v1/hotkey/capture/cancel      (no body)
//      -> 200 {"running":true}   a capture was armed; it is disarmed now and records nothing
//      -> 200 {"running":false}  nothing was armed (the runtime answered CE_E_INVALID_STATE). An idle page asks this
//                                on a page it reopened, and "there was nothing to stop" is not an error for it.
//      -> 503 {"error":"capture_unsupported"} / 503 {"error":"unavailable"} as above
//      The begin's completion still arrives (CE_E_CANCELED) and its `hotkey` event carries "": a cancel that made the
//      page wait forever for an event that never comes would be worse than the event it cannot use.
//
// Both routes take POST only; anything else is 405 {"error":"method_not_allowed"}. Both go through the request gate
// like the rest of the API, so a POST without X-CE-CSRF never reaches them, and the server adds CSP, nosniff and
// `Cache-Control: no-store` to every answer, so a route sets only its content type. A capture body over kMaxBodyBytes
// is 413 {"error":"body_too_large"}; the cancel path reads no body at all, because there is nothing for one to say.
//
// Nothing here writes a setting. The chord travels into the row's draft on the page and reaches the settings file
// through the ordinary apply (webui_settings_api.h), which is what keeps a recorded combination a change a person
// reviews and can reset.

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace ce::frontend::webui::hotkey_api {

inline constexpr std::string_view kCapturePath = "/api/v1/hotkey/capture";
inline constexpr std::string_view kCancelPath = "/api/v1/hotkey/capture/cancel";

// The longest wait this address accepts. It mirrors CE_HOTKEY_CAPTURE_TIMEOUT_MAX_MS (include/cengine/cengine.h),
// which webui_runtime_facade_capi.cpp asserts against this value, because a route never includes the C API header.
inline constexpr uint32_t kMaxTimeoutMs = 15000;

// A capture request is a number, not a document: anything larger is a mistake, not an edit.
inline constexpr size_t kMaxBodyBytes = 512;

// The C API's answers, each with its own code and status (see the block above).
inline constexpr std::string_view kBusyCode = "capture_busy";
inline constexpr std::string_view kUnsupportedCode = "capture_unsupported";
inline constexpr std::string_view kUnavailableCode = "unavailable";
// The two refusals the route raises itself.
inline constexpr std::string_view kInvalidTimeoutCode = "invalid_timeout";
inline constexpr std::string_view kInvalidBodyCode = "invalid_body";

}  // namespace ce::frontend::webui::hotkey_api
