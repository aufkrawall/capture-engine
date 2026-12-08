// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The two hotkey capture routes of webui_hotkey_api.h (see webui_hotkey_routes.h for what they own).
#include "frontend/webui/webui_hotkey_routes.h"

#include "frontend/webui/webui_hotkey_api.h"
#include "frontend/webui/webui_json.h"
#include "frontend/webui/webui_router.h"

#include <string>
#include <string_view>

namespace ce::frontend::webui {
namespace {

// The two paths as the router hands them over: relative to the session prefix and without the leading '/'.
constexpr std::string_view kCapturePath = hotkey_api::kCapturePath.substr(1);
constexpr std::string_view kCancelPath = hotkey_api::kCancelPath.substr(1);

void WriteAnswer(HttpResponse& out, const JsonWriter& writer) {
    if (!writer.complete()) {
        WebUiRouter::WriteError(out, 500, "internal", "The server could not build the answer.");
        return;
    }
    out.status = 200;
    out.SetHeader("Content-Type", "application/json; charset=utf-8");
    out.body = writer.str();
}

// The wait a page asked for: absent or empty means the runtime's default, and only `timeout_ms` is read. A number over
// the bound is refused here rather than by the C API, so the sentence names the limit the page can honour.
bool ReadTimeout(const HttpRequest& request, uint32_t& out, HttpResponse& response) {
    out = 0;
    if (request.body.size() > hotkey_api::kMaxBodyBytes) {
        WebUiRouter::WriteError(response, 413, "body_too_large",
                                "That request is larger than this address accepts.");
        return false;
    }
    if (request.body.empty())
        return true;
    JsonLimits limits;
    limits.max_bytes = hotkey_api::kMaxBodyBytes;
    limits.max_depth = 2;
    limits.max_values = 8;
    JsonValue body;
    if (!ParseJson(request.body, body, limits).ok() || body.kind != JsonKind::Object) {
        // A body is optional, so a malformed one is a body this route cannot read rather than a missing one; saying
        // which of the two went wrong is what lets a page fix it.
        WebUiRouter::WriteError(response, 400, hotkey_api::kInvalidBodyCode,
                                "Send {\"timeout_ms\":<milliseconds>} or no body at all.");
        return false;
    }
    if (!body.Member("timeout_ms"))
        return true;
    int64_t timeout = 0;
    if (!body.GetInt("timeout_ms", timeout) || timeout < 0) {
        WebUiRouter::WriteError(response, 400, hotkey_api::kInvalidBodyCode,
                                "\"timeout_ms\" must be a whole number of milliseconds.");
        return false;
    }
    if (timeout > static_cast<int64_t>(hotkey_api::kMaxTimeoutMs)) {
        WebUiRouter::WriteError(response, 400, hotkey_api::kInvalidTimeoutCode,
                                "A capture waits at most " + std::to_string(hotkey_api::kMaxTimeoutMs) +
                                    " milliseconds.");
        return false;
    }
    out = static_cast<uint32_t>(timeout);
    return true;
}

// The one sentence a capture the runtime cannot offer gets: a state, not a failure, and what to do instead.
void WriteUnsupported(HttpResponse& out) {
    WebUiRouter::WriteError(out, 503, hotkey_api::kUnsupportedCode,
                            "This Capture Engine cannot watch the keyboard, so the combination has to be typed into "
                            "the settings file.");
}

// The runtime's own words where it has them, and the route's where it has none.
void WriteUnavailable(HttpResponse& out, const std::string& message) {
    WebUiRouter::WriteError(out, 503, hotkey_api::kUnavailableCode,
                            message.empty() ? "The keyboard cannot record a combination right now." : message);
}

}  // namespace

WebUiHotkeyRoutes::WebUiHotkeyRoutes(RuntimeFacade& runtime) : runtime_(runtime) {}

bool WebUiHotkeyRoutes::Handle(const HttpRequest& request, std::string_view path, HttpResponse& out) {
    if (!path.empty() && path.front() == '/')
        path.remove_prefix(1);
    const bool capture = path == kCapturePath;
    if (!capture && path != kCancelPath)
        return false;
    // POST only, as webui_hotkey_api.h says: both are writes to the runtime's keyboard state, and the request gate has
    // already refused a POST without the session's CSRF token.
    if (request.method != "POST") {
        WebUiRouter::WriteError(out, 405, "method_not_allowed", "This address only accepts POST.");
        return true;
    }
    if (capture)
        HandleCapture(request, out);
    else
        HandleCancel(out);
    return true;
}

void WebUiHotkeyRoutes::HandleCapture(const HttpRequest& request, HttpResponse& out) {
    uint32_t timeout_ms = 0;
    if (!ReadTimeout(request, timeout_ms, out))
        return;
    const HotkeyCaptureResult result = runtime_.BeginHotkeyCapture(timeout_ms);
    switch (result.outcome) {
        case HotkeyCaptureOutcome::Started: {
            JsonWriter writer(96);
            writer.BeginObject();
            writer.Key("request");
            writer.Unsigned(result.request);
            writer.Key("timeout_ms");
            writer.Unsigned(result.timeout_ms);
            writer.EndObject();
            WriteAnswer(out, writer);
            return;
        }
        case HotkeyCaptureOutcome::Busy:
            // The runtime's own busy answer, not a second sentence written here: a page that asked to record a chord
            // somebody else is recording shows what the runtime said about it.
            WebUiRouter::WriteError(out, 409, hotkey_api::kBusyCode,
                                    result.message.empty() ? "A capture is already running." : result.message);
            return;
        case HotkeyCaptureOutcome::Unsupported:
            WriteUnsupported(out);
            return;
        case HotkeyCaptureOutcome::Canceled:
        case HotkeyCaptureOutcome::NotRunning:
        case HotkeyCaptureOutcome::Unavailable:
            // A begin cannot answer "nothing was running"; the remaining case is a runtime that said nothing.
            WriteUnavailable(out, result.message);
            return;
    }
}

void WebUiHotkeyRoutes::HandleCancel(HttpResponse& out) {
    const HotkeyCaptureResult result = runtime_.CancelHotkeyCapture();
    switch (result.outcome) {
        case HotkeyCaptureOutcome::Canceled:
        case HotkeyCaptureOutcome::NotRunning: {
            // Whether one was running is the answer, and an idle row asks it on a page it just opened: "there was
            // nothing to stop" is a 200, not a refusal.
            JsonWriter writer(48);
            writer.BeginObject();
            writer.Key("running");
            writer.Bool(result.outcome == HotkeyCaptureOutcome::Canceled);
            writer.EndObject();
            WriteAnswer(out, writer);
            return;
        }
        case HotkeyCaptureOutcome::Unsupported:
            WriteUnsupported(out);
            return;
        case HotkeyCaptureOutcome::Busy:
        case HotkeyCaptureOutcome::Started:
        case HotkeyCaptureOutcome::Unavailable:
            // A cancel cannot answer "armed" or "busy"; the remaining case is a runtime that said nothing.
            WriteUnavailable(out, result.message);
            return;
    }
}

}  // namespace ce::frontend::webui
