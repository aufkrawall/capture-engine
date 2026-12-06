// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The camera preview route of webui_camera_api.h (see webui_camera_routes.h for what it owns).
#include "frontend/webui/webui_camera_routes.h"

#include "frontend/webui/webui_camera_api.h"
#include "frontend/webui/webui_router.h"

#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace ce::frontend::webui {
namespace {

// The path as the router hands it over: relative to the session prefix and without the leading '/'.
constexpr std::string_view kPreviewPath = camera_api::kPreviewPath.substr(1);

// The request's bound and the answer's are one number: the route refuses a request over camera_api::kMaxEdge and the
// facade refuses an answer over its own kMaxCameraPreviewEdge, so a drift between the two would publish a ceiling
// neither of them enforces.
static_assert(camera_api::kMaxEdge == kMaxCameraPreviewEdge, "the camera preview's request and answer share one edge");

// One query parameter, or nullptr when the request does not name it. ParseQuery keeps the first occurrence of a
// repeated name and drops what it cannot decode, so this cannot see two answers for one question.
const std::string* FindParameter(const std::vector<std::pair<std::string, std::string>>& pairs,
                                 std::string_view name) {
    for (const auto& pair : pairs) {
        if (pair.first == name)
            return &pair.second;
    }
    return nullptr;
}

// A decimal number and nothing else: no sign, no blank, no exponent. The query decoder already removed the control
// bytes, so the remaining question is whether the text is a number at all.
bool ReadDecimal(std::string_view text, uint32_t& out) {
    if (text.empty() || text.size() > 9)
        return false;
    uint32_t value = 0;
    for (const char character : text) {
        if (character < '0' || character > '9')
            return false;
        value = value * 10 + static_cast<uint32_t>(character - '0');
    }
    out = value;
    return true;
}

// One canvas edge: present and inside the route's own bounds, or the answer is a refusal rather than a clamp the page
// never learns about. The runtime answers the device's own frame, which is why the answer carries the returned size.
bool ReadEdge(const std::string& text, uint32_t& out) {
    uint32_t value = 0;
    if (!ReadDecimal(text, value))
        return false;
    if (value < camera_api::kMinEdge || value > camera_api::kMaxEdge)
        return false;
    out = value;
    return true;
}

// The one fold this route applies, ASCII only: the capture path compares the row's text with _wcsicmp, so a Windows
// name matches regardless of case, and a byte outside 'A'..'Z' is compared as it stands. A non-ASCII name therefore
// matches only its own spelling, which is the one case the capture path's wide fold answers and this one does not.
bool EqualIgnoreCase(std::string_view left, std::string_view right) {
    if (left.size() != right.size())
        return false;
    for (size_t index = 0; index < left.size(); ++index) {
        unsigned char a = static_cast<unsigned char>(left[index]);
        unsigned char b = static_cast<unsigned char>(right[index]);
        if (a >= 'A' && a <= 'Z')
            a = static_cast<unsigned char>(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z')
            b = static_cast<unsigned char>(b - 'A' + 'a');
        if (a != b)
            return false;
    }
    return true;
}

// The words the FaceCamera.device row holds for "the camera the settings name": the row's default value is "default",
// face_camera_capture.cpp compares it case-insensitively, and the C API spells the same camera "".
bool IsConfiguredCamera(std::string_view text) {
    return EqualIgnoreCase(text, "default");
}

// What the page named, in the three answers this route has for it: the configured camera (which the ABI spells ""),
// a camera the runtime may know as its name or its id, or a name too long for the ABI to hold. The last one is its own
// answer because its sentence is: a request that already named a camera is told the bound it broke, not asked to name
// one.
enum class DeviceAnswer { Configured, Named, TooLong };

DeviceAnswer ReadDevice(const std::string* text, std::string& out) {
    if (!text || text->empty() || IsConfiguredCamera(*text))
        return DeviceAnswer::Configured;
    if (text->size() > camera_api::kMaxDeviceBytes)
        return DeviceAnswer::TooLong;
    out = *text;
    return DeviceAnswer::Named;
}

// The id for the camera the page named. The row's help invites the camera's Windows name and the ABI takes the id, so a
// ce_enumerate_cameras row is matched by its friendly name or by its id, both case-insensitively, exactly as
// mediaengine/video/face_camera_capture.cpp matches the row's text for a recording. No match - or a runtime that
// enumerated nothing, which is a camera-less machine or one without the call - leaves the text as it stands: the frame
// call then answers, and a name nothing answers to is its own 404 rather than this route's guess.
std::string ResolveDevice(const std::vector<CameraEntry>& cameras, const std::string& text) {
    for (const CameraEntry& camera : cameras) {
        if (EqualIgnoreCase(camera.name, text) || EqualIgnoreCase(camera.id, text))
            return camera.id;
    }
    return text;
}

// The runtime's rows written out as width * 4 bytes each. ce_image_t rows are 16-byte aligned, and the page must not
// have to know: a stride is a second layout rule for a picture the pane only ever shows.
bool PackRows(const PreviewImage& image, std::string& out) {
    const size_t row = static_cast<size_t>(image.width) * 4;
    const size_t needed = static_cast<size_t>(image.stride) * image.height;
    if (image.stride < row || image.height == 0 || image.pixels.size() < needed)
        return false;
    out.assign(row * image.height, '\0');
    for (uint32_t y = 0; y < image.height; ++y) {
        std::memcpy(out.data() + row * y, image.pixels.data() + static_cast<size_t>(image.stride) * y, row);
    }
    return true;
}

}  // namespace

WebUiCameraRoutes::WebUiCameraRoutes(RuntimeFacade& runtime) : runtime_(runtime) {}

bool WebUiCameraRoutes::Handle(const HttpRequest& request, std::string_view path, HttpResponse& out) {
    if (!path.empty() && path.front() == '/')
        path.remove_prefix(1);
    if (path != kPreviewPath)
        return false;
    // GET only, as webui_camera_api.h says: a frame is a read, and an address that also took a write would be a second
    // way to open a camera beside the one the capture path owns.
    if (request.method != "GET" && request.method != "HEAD") {
        WebUiRouter::WriteError(out, 405, "method_not_allowed", "This address only answers GET.");
        return true;
    }
    const std::vector<std::pair<std::string, std::string>> pairs = ParseQuery(request.query);
    // An absent, empty or "default" device is the camera the settings name, and the ABI's word for it is "": the pane
    // sends the FaceCamera.device row's text as it stands, and that row's own default is "default", so refusing those
    // three would refuse a fresh install. Any other text is resolved against the runtime's own camera list first -
    // both of the row's spellings, the Windows name and the symbolic id - because the ABI takes the id and the row's
    // help invites the name. The one device refusal left is a name longer than the ABI's id field.
    std::string device;
    switch (ReadDevice(FindParameter(pairs, "device"), device)) {
        case DeviceAnswer::TooLong:
            WebUiRouter::WriteError(out, 400, camera_api::kInvalidDeviceCode,
                                    "A camera name is at most " + std::to_string(camera_api::kMaxDeviceBytes) +
                                        " bytes, and this one is longer.");
            return true;
        case DeviceAnswer::Named:
            device = ResolveDevice(runtime_.EnumerateCameras(), device);
            break;
        case DeviceAnswer::Configured:
            // The configured camera is the settings' own answer, so no list is read for it.
            break;
    }
    uint32_t width = camera_api::kDefaultWidth;
    uint32_t height = camera_api::kDefaultHeight;
    if (const std::string* text = FindParameter(pairs, "width")) {
        if (!ReadEdge(*text, width)) {
            WebUiRouter::WriteError(out, 400, camera_api::kInvalidSizeCode,
                                    "The picture width must be 16 to 4096 pixels.");
            return true;
        }
    }
    if (const std::string* text = FindParameter(pairs, "height")) {
        if (!ReadEdge(*text, height)) {
            WebUiRouter::WriteError(out, 400, camera_api::kInvalidSizeCode,
                                    "The picture height must be 16 to 4096 pixels.");
            return true;
        }
    }
    // The requested edges travel on even though the ABI has no argument for them: they are what the page asked for,
    // and the facade is where a size would land once ce_camera_preview_frame takes one. The answer's headers are the
    // frame that came back.
    const PreviewImage frame = runtime_.RenderCameraPreview(device, width, height);
    switch (frame.refusal) {
        case PreviewRefusal::UnknownDevice:
            WebUiRouter::WriteError(out, 404, camera_api::kUnknownDeviceCode,
                                    "No camera with that name is connected, so choose another camera.");
            return true;
        case PreviewRefusal::Busy:
            // Its own sentence, because nothing failed: the recording owns the device and will give it back.
            WebUiRouter::WriteError(out, 409, camera_api::kBusyCode,
                                    "A recording is using the camera, so stop the recording or the replay buffer to "
                                    "see its picture.");
            return true;
        case PreviewRefusal::Unsupported:
            // A state the runtime names rather than an answer it failed to give, so it carries its own code: a client
            // that reads codes must be able to tell "this build has no preview" from "nothing could be rendered".
            WebUiRouter::WriteError(out, 503, camera_api::kUnsupportedCode,
                                    "This version cannot show a camera picture yet.");
            return true;
        case PreviewRefusal::None:
            break;
    }
    if (!frame.available) {
        WebUiRouter::WriteError(out, 503, camera_api::kUnavailableCode,
                                frame.message.empty() ? "The camera picture is not available right now."
                                                      : frame.message);
        return true;
    }
    std::string body;
    if (!PackRows(frame, body)) {
        WebUiRouter::WriteError(out, 500, "internal", "The server could not build the answer.");
        return true;
    }
    out.status = 200;
    out.SetHeader("Content-Type", camera_api::kPixelContentType);
    out.SetHeader(camera_api::kWidthHeader, std::to_string(frame.width));
    out.SetHeader(camera_api::kHeightHeader, std::to_string(frame.height));
    out.body = std::move(body);
    return true;
}

}  // namespace ce::frontend::webui
