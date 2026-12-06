// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The camera preview route (frontend/webui/webui_camera_routes.cpp): the statuses webui_camera_api.h names, the
// geometry headers, the rows it repacks, the device row's two spellings resolved to the one id the ABI takes, the two
// edges it forwards, and the pane that speaks the same path. No socket, no clock and no runtime: the in-memory facade
// answers, and the last tests prove the router serves the path and that the shipped layout carries the card.
#include "frontend/webui/webui_camera_routes.h"

#include "frontend/webui/webui_camera_api.h"
#include "frontend/webui/webui_http.h"
#include "frontend/webui/webui_json.h"
#include "frontend/webui/webui_prefs.h"
#include "frontend/webui/webui_router.h"
#include "tests/webui_fakes.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "source_fragment_reader.h"

namespace {

using ce::frontend::webui::AssetBundle;
using ce::frontend::webui::HttpLimits;
using ce::frontend::webui::HttpParseError;
using ce::frontend::webui::HttpParseOutcome;
using ce::frontend::webui::HttpParseState;
using ce::frontend::webui::HttpRequest;
using ce::frontend::webui::HttpResponse;
using ce::frontend::webui::MemoryPreferencesStore;
using ce::frontend::webui::ParseHttpRequest;
using ce::frontend::webui::PreviewImage;
using ce::frontend::webui::PreviewRefusal;
using ce::frontend::webui::RouteContext;
using ce::frontend::webui::RouteOutcome;
using ce::frontend::webui::WebUiCameraRoutes;
using ce::frontend::webui::WebUiRouter;
using ce::frontend::webui::camera_api::kPreviewPath;
using ce::frontend::webui::testing::FakeRuntime;
using ce::frontend::webui::testing::PackBundleForTest;

namespace camera_api = ce::frontend::webui::camera_api;

constexpr const char* kWireHeaderPath = "frontend/webui/webui_camera_api.h";
constexpr const char* kPanePath = "frontend/webui/assets/js/camera_preview.js";

std::string ReadRepositoryFile(const char* relative) {
    return ce::test_source::ReadFile(std::filesystem::current_path() / relative);
}

// A request for any path, so a test can ask the router for a neighbour of the preview.
HttpRequest RequestAt(std::string method, std::string path, std::string query) {
    HttpRequest request;
    request.method = std::move(method);
    request.path = std::move(path);
    request.query = std::move(query);
    request.target = request.path + (request.query.empty() ? "" : "?" + request.query);
    request.version = "HTTP/1.1";
    return request;
}

// A request with the query the route parses; `target` carries the query the way the parser hands it over.
HttpRequest Request(std::string method, std::string query) {
    return RequestAt(std::move(method), std::string(kPreviewPath), std::move(query));
}

// The request the server's own parser hands over for `target`, with its outcome: a test needs this wherever the
// difference between what a page can send and what a route can be handed matters, because ParseHttpRequest refuses
// some targets before any route sees them.
HttpRequest ParsedRequest(const std::string& target, HttpParseOutcome& outcome) {
    const std::string wire = "GET " + target + " HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
    HttpRequest request;
    outcome = ParseHttpRequest(wire, HttpLimits{}, request);
    return request;
}

// One two-by-two frame whose rows are padded to the runtime's 16-byte alignment, so a test can see the padding
// leave the answer.
PreviewImage PaddedFrame() {
    PreviewImage image;
    image.available = true;
    image.width = 2;
    image.height = 2;
    image.stride = 16;
    image.pixels.assign(static_cast<size_t>(image.stride) * image.height, 0);
    for (size_t index = 0; index < 8; ++index) {
        image.pixels[index] = static_cast<uint8_t>(index + 1);
        image.pixels[image.stride + index] = static_cast<uint8_t>(index + 9);
    }
    return image;
}

struct Fixture {
    FakeRuntime runtime;
    WebUiCameraRoutes routes{runtime};

    HttpResponse Exchange(const HttpRequest& request) {
        HttpResponse response;
        EXPECT_TRUE(routes.Handle(request, request.path, response));
        return response;
    }
};

std::string HeaderOf(const HttpResponse& response, const char* name) {
    return std::string(response.GetHeader(name));
}

// The uniform refusal's error code, or the empty string when the answer is not a refusal document.
std::string ErrorCode(const HttpResponse& response) {
    if (response.body.empty() || response.body.front() != '{')
        return {};
    ce::frontend::webui::JsonValue document;
    if (!ce::frontend::webui::ParseJson(response.body, document, ce::frontend::webui::JsonLimits{}).ok())
        return {};
    std::string code;
    document.GetString("error", code);
    return code;
}

std::string ErrorMessage(const HttpResponse& response) {
    ce::frontend::webui::JsonValue document;
    if (!ce::frontend::webui::ParseJson(response.body, document, ce::frontend::webui::JsonLimits{}).ok())
        return {};
    std::string message;
    document.GetString("message", message);
    return message;
}

}  // namespace

// The answer is the runtime's own frame, repacked: no stride, four bytes a pixel, and the size in the headers
// rather than the size the page asked for.
TEST(WebUiCameraRoutes, TheFrameIsAnsweredAsTightRowsAndItsRenderedSize) {
    Fixture fixture;
    fixture.runtime.camera_image = PaddedFrame();
    const HttpResponse response = fixture.Exchange(Request("GET", "device=cam-1&width=64&height=64"));

    EXPECT_EQ(response.status, 200);
    EXPECT_EQ(HeaderOf(response, "Content-Type"), std::string(camera_api::kPixelContentType));
    EXPECT_EQ(HeaderOf(response, "X-CE-Width"), "2") << "the frame the runtime answered, not the one requested";
    EXPECT_EQ(HeaderOf(response, "X-CE-Height"), "2");
    // Two rows of two pixels, four bytes each: the runtime's eight padding bytes per row are not in the body.
    ASSERT_EQ(response.body.size(), 16u);
    for (size_t index = 0; index < 16; ++index) {
        const int value = static_cast<int>(static_cast<uint8_t>(response.body[index]));
        EXPECT_EQ(value, static_cast<int>(index) + 1) << "byte " << index;
    }
}

// The route forwards what the page named and nothing of its own: the device, both edges, and the route's own defaults
// when the page names none.
TEST(WebUiCameraRoutes, TheDeviceAndBothEdgesReachTheRuntime) {
    Fixture fixture;
    fixture.runtime.camera_image = PaddedFrame();
    // A device id is a symbolic link such as \\?\usb#vid..., which only fits in a query encoded: %5C%5C%3F is the two
    // backslashes and the question mark, %23 is a '#'.
    const HttpResponse named =
        fixture.Exchange(Request("GET", "device=%5C%5C%3Fusb%23cam2&width=320&height=200"));
    EXPECT_EQ(named.status, 200);
    EXPECT_EQ(fixture.runtime.camera_previews, 1);
    EXPECT_EQ(fixture.runtime.last_camera_device, "\\\\?usb#cam2");
    EXPECT_EQ(fixture.runtime.last_camera_width, 320u);
    EXPECT_EQ(fixture.runtime.last_camera_height, 200u);

    const HttpResponse defaults = fixture.Exchange(Request("GET", "device=cam-1"));
    EXPECT_EQ(defaults.status, 200);
    EXPECT_EQ(fixture.runtime.last_camera_width, camera_api::kDefaultWidth);
    EXPECT_EQ(fixture.runtime.last_camera_height, camera_api::kDefaultHeight);
}

// The FaceCamera.device row's vocabulary, as the pane sends it back: absent, empty and "default" (the row's own default
// value, which is what a fresh install holds, matched case-insensitively as the capture path matches it) are the camera
// the settings name, which is the ABI's "". No list is read for them and no name is resolved: the configured camera is
// the settings' own answer. The one spelling the query decoder cannot hold has its own test below.
TEST(WebUiCameraRoutes, TheConfiguredCameraIsAnsweredAsTheAbisEmptyDevice) {
    Fixture fixture;
    fixture.runtime.camera_image = PaddedFrame();
    // A list that names another camera: the route must not resolve any of the row's three words against it.
    fixture.runtime.cameras = {{"cam-one", "TestCamera"}};
    const std::vector<std::string> queries = {
        "",
        "width=64",
        "device=",
        "device=default",
        "device=Default",
        "device=DEFAULT",
    };
    for (const std::string& query : queries) {
        SCOPED_TRACE(query);
        const HttpResponse response = fixture.Exchange(Request("GET", query));
        EXPECT_EQ(response.status, 200) << "the configured camera is a camera, not a mistake: " << ErrorCode(response);
        EXPECT_EQ(fixture.runtime.last_camera_device, "") << "the ABI's word for the camera the settings name";
    }
    // A device is not a canvas: naming the configured camera still leaves both edges at the route's defaults.
    const HttpResponse plain = fixture.Exchange(Request("GET", "device=default"));
    EXPECT_EQ(plain.status, 200);
    EXPECT_EQ(fixture.runtime.last_camera_width, camera_api::kDefaultWidth);
    EXPECT_EQ(fixture.runtime.last_camera_height, camera_api::kDefaultHeight);
    EXPECT_EQ(fixture.runtime.camera_previews, static_cast<int>(queries.size()) + 1)
        << "every one of the row's words reaches the runtime as an ask";
    EXPECT_EQ(fixture.runtime.camera_enumerations, 0) << "the configured camera is not a list lookup";
}

// Both of the row's spellings reach the camera they name. The row's help invites the Windows friendly name, the ABI
// takes the id, so the route resolves the text against the runtime's own camera list the way the capture path matches
// it - friendly name or id, case-insensitively - and passes the id. A name that is connected is therefore not answered
// "No camera with that name is connected"; only a text no row matches travels on unchanged and becomes the runtime's
// own 404.
TEST(WebUiCameraRoutes, TheRowsNameAndIdBothReachTheCameraTheyName) {
    Fixture fixture;
    fixture.runtime.camera_image = PaddedFrame();
    const std::string first_id = "\\\\?\\usb#vid_0bda&pid_5822#cam-two";
    const std::string second_id = "\\\\?\\usb#vid_046d&pid_0892#cam-three";
    fixture.runtime.cameras = {{first_id, "TestCamera"}, {second_id, "Logi Capture"}};

    // The Windows name the row's help invites, in the case the user typed and in the two other cases: the capture path
    // compares it with _wcsicmp, so the route does not make a name case-sensitive that a recording does not.
    for (const char* spelling : {"TestCamera", "testcamera", "TESTCAMERA"}) {
        SCOPED_TRACE(spelling);
        const HttpResponse response = fixture.Exchange(Request("GET", std::string("device=") + spelling));
        EXPECT_EQ(response.status, 200);
        EXPECT_EQ(fixture.runtime.last_camera_device, first_id)
            << "the ABI takes the id, so the name is resolved before the frame call";
    }
    // The second row's name, so the first match is not the only one that works.
    EXPECT_EQ(fixture.Exchange(Request("GET", "device=Logi%20Capture")).status, 200);
    EXPECT_EQ(fixture.runtime.last_camera_device, second_id);
    // The id is a spelling of its own, and the fold applies to it too.
    EXPECT_EQ(fixture.Exchange(Request("GET", "device=%5C%5C%3F%5Cusb%23vid_0bda%26pid_5822%23cam-two")).status, 200);
    EXPECT_EQ(fixture.runtime.last_camera_device, first_id) << "an id travels as the row's own id";
    EXPECT_EQ(fixture.Exchange(Request("GET", "device=%5C%5C%3F%5CUSB%23VID_0BDA%26PID_5822%23CAM-TWO")).status, 200);
    EXPECT_EQ(fixture.runtime.last_camera_device, first_id);

    // A text no row matches is not a mistake of this route: it travels on as it stands, so the runtime is what answers,
    // and its 404 is the sentence about a name nothing answered to.
    PreviewImage unknown;
    unknown.refusal = PreviewRefusal::UnknownDevice;
    fixture.runtime.camera_image = unknown;
    const HttpResponse nothing = fixture.Exchange(Request("GET", "device=NoSuchCamera"));
    EXPECT_EQ(nothing.status, 404);
    EXPECT_EQ(ErrorCode(nothing), std::string(camera_api::kUnknownDeviceCode));
    EXPECT_EQ(fixture.runtime.last_camera_device, "NoSuchCamera")
        << "an unmatched name must reach the runtime, which is what decides it is not connected";
    // The list is read once per named device and never for the configured camera, which no list can change.
    EXPECT_EQ(fixture.runtime.camera_enumerations, 7);
    // The refusal above is this test's own fixture state, not the runtime's mood: the configured camera answers a frame.
    fixture.runtime.camera_image = PaddedFrame();
    EXPECT_EQ(fixture.Exchange(Request("GET", "device=default")).status, 200);
    EXPECT_EQ(fixture.runtime.camera_enumerations, 7) << "the configured camera is not a list lookup";
}

// A device the query decoder cannot hold, decided where it is decided. The parser refuses a `%00` anywhere in the target
// before any route runs, so that spelling is a 400 and not an answer about a camera; another control byte decodes, and
// the query decoder drops that whole pair, so the request arrives as the absent device it became - the configured
// camera - rather than truncating at the C string. Both go through the server's own parser, because a request this test
// built by hand would be a request no page can send.
TEST(WebUiCameraRoutes, ADeviceTheQueryDecoderCannotHold) {
    Fixture fixture;
    fixture.runtime.camera_image = PaddedFrame();
    const std::string target = std::string(kPreviewPath);

    HttpParseOutcome refused;
    ParsedRequest(target + "?device=%00cam", refused);
    EXPECT_EQ(refused.state, HttpParseState::Rejected) << "a NUL cannot be a query byte, so no route may see it";
    EXPECT_EQ(refused.error, HttpParseError::BadPercentEscape);
    EXPECT_EQ(refused.status, 400);
    EXPECT_EQ(fixture.runtime.camera_previews, 0);

    HttpParseOutcome accepted;
    const HttpRequest request = ParsedRequest(target + "?device=%01cam&width=64", accepted);
    ASSERT_EQ(accepted.state, HttpParseState::Complete) << "the parser refuses a non-NUL control byte in the raw query";
    const HttpResponse response = fixture.Exchange(request);
    EXPECT_EQ(response.status, 200);
    EXPECT_EQ(fixture.runtime.last_camera_device, "") << "the dropped pair is not a device and not a truncation";
    EXPECT_EQ(fixture.runtime.last_camera_width, 64u) << "the rest of the query survives the dropped pair";
}

// The two refusals the route raises itself: a name longer than the ABI's id field, and an edge outside its bounds. The
// ABI's own id length is the device bound (255 bytes, ce_camera_info_t::id), and that refusal has to say so - it
// answers a request that already named a camera, so "name a camera" would be advice about a different request.
TEST(WebUiCameraRoutes, ADeviceOrACanvasOutsideTheContractIsRefused) {
    Fixture fixture;
    fixture.runtime.camera_image = PaddedFrame();
    const std::string too_long(camera_api::kMaxDeviceBytes + 1, 'a');
    const std::vector<std::pair<std::string, std::string>> cases = {
        {"device=" + too_long, "invalid_device"},
        {"device=cam&width=8", "invalid_size"},
        {"device=cam&width=5000", "invalid_size"},
        {"device=cam&width=0", "invalid_size"},
        {"device=cam&width=wide", "invalid_size"},
        {"device=cam&height=15", "invalid_size"},
        {"device=cam&height=4097", "invalid_size"},
    };
    for (const auto& test : cases) {
        SCOPED_TRACE(test.first);
        const HttpResponse response = fixture.Exchange(Request("GET", test.first));
        EXPECT_EQ(response.status, 400);
        EXPECT_EQ(ErrorCode(response), test.second);
    }
    // The over-long sentence names the bound, so the person who pasted 300 bytes knows what to shorten.
    const std::string sentence = ErrorMessage(fixture.Exchange(Request("GET", "device=" + too_long)));
    SCOPED_TRACE(sentence);
    EXPECT_NE(sentence.find(std::to_string(camera_api::kMaxDeviceBytes)), std::string::npos)
        << "the over-long device refusal does not name the bound it broke";
    EXPECT_NE(sentence.find("longer"), std::string::npos) << "the refusal does not say what is wrong with the name";
    // The two bounds are inclusive on both ends: 16 and 4096 are legal questions.
    EXPECT_EQ(fixture.Exchange(Request("GET", "device=cam&width=16&height=4096")).status, 200);
    EXPECT_EQ(fixture.runtime.camera_previews, 1) << "a refused request never reaches the runtime";
}

// The C API's three answers, one status and one machine code each: a recording that owns the camera, a camera that is
// not connected, and a runtime without the preview. Each carries its own sentence, because the three things to do are
// not the same, and the last one its own code, because "this version cannot show a camera picture yet" is a state the
// runtime names rather than an answer it failed to give.
TEST(WebUiCameraRoutes, EveryRefusalCarriesItsOwnStatusSentenceAndCode) {
    Fixture fixture;
    struct Answer {
        PreviewRefusal refusal;
        int status;
        std::string_view code;
    };
    const std::vector<Answer> cases = {
        {PreviewRefusal::Busy, 409, camera_api::kBusyCode},
        {PreviewRefusal::UnknownDevice, 404, camera_api::kUnknownDeviceCode},
        {PreviewRefusal::Unsupported, 503, camera_api::kUnsupportedCode},
    };
    std::vector<std::string> sentences;
    for (const Answer& test : cases) {
        SCOPED_TRACE(std::string(test.code));
        PreviewImage refusal;
        refusal.refusal = test.refusal;
        fixture.runtime.camera_image = refusal;
        const HttpResponse response = fixture.Exchange(Request("GET", "device=cam-1"));
        EXPECT_EQ(response.status, test.status);
        EXPECT_EQ(ErrorCode(response), std::string(test.code));
        EXPECT_EQ(HeaderOf(response, "Content-Type"), "application/json; charset=utf-8");
        const std::string sentence = ErrorMessage(response);
        EXPECT_FALSE(sentence.empty()) << "a refusal without a sentence is not renderable";
        sentences.push_back(sentence);
    }
    EXPECT_EQ(std::set<std::string>(sentences.begin(), sentences.end()).size(), 3u)
        << "the three answers share one of their sentences";

    // An answer that named no state at all shares the 503 status with the runtime that has no preview, so the code is
    // the only thing that tells them apart: it is the generic `unavailable`, with the route's own sentence standing in
    // for the runtime's silence, and never the state's code.
    EXPECT_NE(std::string(camera_api::kUnsupportedCode), std::string(camera_api::kUnavailableCode))
        << "two states under one code are one state to a client that reads codes";
    fixture.runtime.camera_image = PreviewImage{};
    const HttpResponse nothing = fixture.Exchange(Request("GET", "device=cam-1"));
    EXPECT_EQ(nothing.status, 503);
    EXPECT_EQ(ErrorCode(nothing), std::string(camera_api::kUnavailableCode));
    EXPECT_EQ(nothing.body.find(std::string(camera_api::kUnsupportedCode)), std::string::npos) << nothing.body;
    EXPECT_NE(nothing.body.find("The camera picture is not available right now."), std::string::npos) << nothing.body;

    // The busy answer says which state owns the camera and what ends it, rather than "it did not work".
    fixture.runtime.camera_image = PreviewImage{};
    fixture.runtime.camera_image.refusal = PreviewRefusal::Busy;
    const HttpResponse busy = fixture.Exchange(Request("GET", "device=cam-1"));
    EXPECT_EQ(ErrorCode(busy), std::string(camera_api::kBusyCode));
    EXPECT_NE(busy.body.find("recording"), std::string::npos) << busy.body;

    // A runtime that answered nothing for another reason is passed on in its own words, under the same generic code.
    PreviewImage explained;
    explained.message = "This camera answered too slowly.";
    fixture.runtime.camera_image = explained;
    const HttpResponse explained_answer = fixture.Exchange(Request("GET", "device=cam-1"));
    EXPECT_EQ(explained_answer.status, 503);
    EXPECT_EQ(ErrorCode(explained_answer), std::string(camera_api::kUnavailableCode));
    EXPECT_NE(explained_answer.body.find("too slowly"), std::string::npos) << explained_answer.body;
}

// A frame whose rows do not describe a picture is the server's own failure, not the device's: the answer is 500 and not
// a body built from bytes that are not there.
TEST(WebUiCameraRoutes, AFrameWhoseRowsDoNotFitIsTheServersOwnRefusal) {
    Fixture fixture;
    PreviewImage broken = PaddedFrame();
    broken.pixels.assign(8, 0);  // two rows of stride 16 need 32 bytes
    fixture.runtime.camera_image = broken;
    const HttpResponse response = fixture.Exchange(Request("GET", "device=cam-1"));
    EXPECT_EQ(response.status, 500);
    EXPECT_EQ(ErrorCode(response), "internal");
}

// The pane is a read: every other method is the uniform refusal, and the runtime is not asked at all.
TEST(WebUiCameraRoutes, AWriteMethodIsRefusedAndReadsNothing) {
    Fixture fixture;
    fixture.runtime.camera_image = PaddedFrame();
    for (const char* method : {"POST", "PUT", "DELETE", "PATCH"}) {
        SCOPED_TRACE(method);
        const HttpResponse response = fixture.Exchange(Request(method, "device=cam-1"));
        EXPECT_EQ(response.status, 405);
        EXPECT_EQ(ErrorCode(response), "method_not_allowed");
    }
    EXPECT_EQ(fixture.runtime.camera_previews, 0);
    // HEAD is answered by the same route: the same frame is read and the same body built, and the serializer is what
    // drops it (webui_server.cpp sets `head_only` for a HEAD, and webui_http_response.cpp writes no Content-Length for
    // one - tests/test_webui_http.cpp pins that, and this pins that the frame's answer really goes out that way).
    const HttpResponse get = fixture.Exchange(Request("GET", "device=cam-1&width=32&height=32"));
    const HttpResponse head = fixture.Exchange(Request("HEAD", "device=cam-1&width=32&height=32"));
    EXPECT_EQ(head.status, 200);
    EXPECT_EQ(HeaderOf(head, "X-CE-Width"), HeaderOf(get, "X-CE-Width"));
    EXPECT_EQ(HeaderOf(head, "X-CE-Height"), HeaderOf(get, "X-CE-Height"));
    EXPECT_EQ(HeaderOf(head, "Content-Type"), HeaderOf(get, "Content-Type"));
    EXPECT_EQ(head.body, get.body) << "the route builds the frame either way; the server is what drops it";
    // The route sets no length of its own, and the wire says so: the GET carries the frame's 16 bytes, the HEAD carries
    // no length at all because it sends no body, and both carry the size in the two geometry headers.
    EXPECT_EQ(HeaderOf(get, "Content-Length"), "") << "the length is the serializer's, not the route's";
    ASSERT_EQ(get.body.size(), 16u);
    const std::string get_wire = SerializeHttpResponse(get);
    EXPECT_NE(get_wire.find("Content-Length: 16\r\n"), std::string::npos) << get_wire;
    HttpResponse head_wire = head;
    head_wire.head_only = true;
    const std::string head_text = SerializeHttpResponse(head_wire);
    EXPECT_EQ(head_text.find("Content-Length"), std::string::npos)
        << "a HEAD answer claims no length it does not send: " << head_text;
    EXPECT_NE(head_text.find("X-CE-Width: 2\r\n"), std::string::npos) << head_text;
    EXPECT_EQ(head_text.find("\r\n\r\n") + 4, head_text.size()) << "a HEAD answer ends at its headers: " << head_text;
    EXPECT_EQ(fixture.runtime.camera_previews, 2);
}

// The frame is the only address this module owns; everything else stays with the router.
TEST(WebUiCameraRoutes, AnAddressBesideThePreviewIsNotOurs) {
    Fixture fixture;
    HttpResponse response;
    EXPECT_FALSE(fixture.routes.Handle(Request("GET", "device=cam-1"), "api/v1/camera", response));
    EXPECT_FALSE(fixture.routes.Handle(Request("GET", "device=cam-1"), "api/v1/overlay/preview", response));
    EXPECT_FALSE(fixture.routes.Handle(Request("GET", "device=cam-1"), "api/v1/camera/previews", response));
}

// The wiring the router owns: the preview path reaches the route, and a neighbouring path is still its own 404.
TEST(WebUiCameraRoutes, TheRouterServesTheCameraPreview) {
    FakeRuntime runtime;
    runtime.camera_image = PaddedFrame();
    MemoryPreferencesStore preferences;
    AssetBundle assets;
    std::string error;
    ASSERT_TRUE(assets.Parse(PackBundleForTest({{"index.html", "<html></html>"}}), error)) << error;
    WebUiRouter router(runtime, assets, preferences);
    RouteContext context;
    context.api_version = "2.3";

    HttpResponse served;
    EXPECT_EQ(router.Handle(Request("GET", "device=cam-1"), context, served), RouteOutcome::Handled);
    EXPECT_EQ(served.status, 200);
    EXPECT_EQ(HeaderOf(served, "X-CE-Width"), "2");

    HttpResponse unknown;
    EXPECT_EQ(router.Handle(RequestAt("GET", "/api/v1/camera/previews", "device=cam-1"), context, unknown),
              RouteOutcome::Handled);
    EXPECT_EQ(unknown.status, 404);
}

// A browser asset cannot include a C++ constant, so the pane repeats the path and the two header names the contract
// declares. This keeps the two one: a rename on either side fails here instead of reaching the browser as a 404 or a
// canvas with no size.
TEST(WebUiCameraRoutes, ThePaneSpeaksThePathTheHeaderDeclares) {
    const std::string header = ReadRepositoryFile(kWireHeaderPath);
    ASSERT_FALSE(header.empty()) << "the wire header is missing at " << kWireHeaderPath;
    const std::string pane = ReadRepositoryFile(kPanePath);
    ASSERT_FALSE(pane.empty()) << "the camera pane is missing at " << kPanePath;

    const std::string declaration = "kPreviewPath = \"";
    const size_t start = header.find(declaration);
    ASSERT_NE(start, std::string::npos) << "the header does not declare kPreviewPath";
    const size_t value_begin = start + declaration.size();
    const size_t value_end = header.find('"', value_begin);
    ASSERT_NE(value_end, std::string::npos);
    std::string path = header.substr(value_begin, value_end - value_begin);
    ASSERT_FALSE(path.empty());
    if (path.front() == '/')
        path.erase(0, 1);
    EXPECT_NE(pane.find(path), std::string::npos)
        << "the pane does not ask for " << path << ", which the wire header declares";
    EXPECT_NE(pane.find("X-CE-Width"), std::string::npos)
        << "the pane does not read the width header the contract names";
    EXPECT_NE(pane.find("X-CE-Height"), std::string::npos)
        << "the pane does not read the height header the contract names";
    // The pane paints a frame, so it must build a canvas of its own: a card without one is a sentence beside rows.
    EXPECT_NE(pane.find("dom.el('canvas'"), std::string::npos) << "the pane builds no canvas";
    EXPECT_NE(pane.find("putImageData"), std::string::npos) << "the pane paints no frame";
    // The row's word for the configured camera is `default` (its schema default), and the row's help calls that camera
    // "Automatic", so the label must name the camera that word rather than printing the token beside the picture.
    EXPECT_NE(pane.find("'Camera: Automatic'"), std::string::npos)
        << "the default row is labelled with the row's own word for it";
    // And it is the source the shipped layout names, under the name the layout loader accepts.
    EXPECT_NE(pane.find("ce.cards.register('camera_preview'"), std::string::npos)
        << "the module registers no card the layout can name";
}
