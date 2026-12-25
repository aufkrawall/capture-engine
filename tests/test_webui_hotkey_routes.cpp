// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The two hotkey capture routes (frontend/webui/webui_hotkey_routes.cpp): the envelope, the statuses webui_hotkey_api.h
// names, the bound on a request body and the wait a page can ask for. No socket, no clock and no runtime: the in-memory
// facade answers, and the last two tests prove the router serves these paths.
#include "frontend/webui/webui_hotkey_routes.h"

#include "frontend/webui/webui_hotkey_api.h"
#include "frontend/webui/webui_json.h"
#include "frontend/webui/webui_prefs.h"
#include "frontend/webui/webui_router.h"
#include "tests/webui_fakes.h"

#include <gtest/gtest.h>

#include <string>

namespace {

using ce::frontend::webui::AssetBundle;
using ce::frontend::webui::HotkeyCaptureOutcome;
using ce::frontend::webui::HotkeyCaptureResult;
using ce::frontend::webui::HttpRequest;
using ce::frontend::webui::HttpResponse;
using ce::frontend::webui::JsonLimits;
using ce::frontend::webui::JsonValue;
using ce::frontend::webui::MemoryPreferencesStore;
using ce::frontend::webui::ParseJson;
using ce::frontend::webui::RouteContext;
using ce::frontend::webui::RouteOutcome;
using ce::frontend::webui::WebUiHotkeyRoutes;
using ce::frontend::webui::WebUiRouter;
using ce::frontend::webui::hotkey_api::kMaxBodyBytes;
using ce::frontend::webui::hotkey_api::kMaxTimeoutMs;
using ce::frontend::webui::testing::FakeRuntime;
using ce::frontend::webui::testing::PackBundleForTest;

HttpRequest Request(std::string method, const std::string& path, std::string body = {}) {
    HttpRequest request;
    request.method = std::move(method);
    request.path = path;
    request.target = path;
    request.body = std::move(body);
    request.version = "HTTP/1.1";
    return request;
}

// The two paths as a page names them: the contract's path without the session prefix, without the leading '/'.
constexpr const char* kCaptureRoute = "api/v1/hotkey/capture";
constexpr const char* kCancelRoute = "api/v1/hotkey/capture/cancel";

JsonValue ParseBody(const HttpResponse& response) {
    JsonValue value;
    const auto result = ParseJson(response.body, value, JsonLimits{});
    EXPECT_TRUE(result.ok()) << ce::frontend::webui::JsonParseErrorMessage(result.error) << ": " << response.body;
    return value;
}

std::string TextOf(const JsonValue& value, const std::string& name) {
    const JsonValue* member = value.Member(name);
    EXPECT_NE(member, nullptr) << "no member \"" << name << "\"";
    return member ? member->text : std::string();
}

double NumberOf(const JsonValue& value, const std::string& name) {
    const JsonValue* member = value.Member(name);
    EXPECT_NE(member, nullptr) << "no member \"" << name << "\"";
    return member ? member->number : 0.0;
}

bool BoolOf(const JsonValue& value, const std::string& name) {
    const JsonValue* member = value.Member(name);
    EXPECT_NE(member, nullptr) << "no member \"" << name << "\"";
    return member ? member->boolean : false;
}

struct Fixture {
    FakeRuntime runtime;
    WebUiHotkeyRoutes routes{runtime};

    HttpResponse Exchange(const HttpRequest& request) {
        HttpResponse response;
        EXPECT_TRUE(routes.Handle(request, request.path, response));
        return response;
    }
};

// A begin answers the request id the runtime gave and the wait it chose, so the page's countdown is the runtime's
// number rather than the zero it sent.
TEST(WebUiHotkeyRoutes, TheBeginAnswersTheRequestAndTheWaitTheRuntimeChose) {
    Fixture fixture;
    const HttpResponse response = fixture.Exchange(Request("POST", kCaptureRoute));

    EXPECT_EQ(response.status, 200);
    EXPECT_EQ(response.GetHeader("Content-Type"), "application/json; charset=utf-8");
    const JsonValue document = ParseBody(response);
    EXPECT_EQ(NumberOf(document, "request"), 21.0);
    EXPECT_EQ(NumberOf(document, "timeout_ms"), 5000.0) << "the runtime's default, not the 0 the page sent";
    EXPECT_EQ(fixture.runtime.capture_begins, 1);
    EXPECT_EQ(fixture.runtime.last_capture_timeout, 0u) << "no body asks for the runtime's own default";
}

// A body is optional and carries only the wait: a page that asks for a shorter one gets it, forwarded and echoed.
TEST(WebUiHotkeyRoutes, ABodyAsksForAShorterWaitAndItIsForwarded) {
    Fixture fixture;
    fixture.runtime.begin_capture_result.timeout_ms = 2500;
    const HttpResponse response = fixture.Exchange(Request("POST", kCaptureRoute, "{\"timeout_ms\":2500}"));

    EXPECT_EQ(response.status, 200);
    EXPECT_EQ(fixture.runtime.last_capture_timeout, 2500u);
    EXPECT_EQ(NumberOf(ParseBody(response), "timeout_ms"), 2500.0) << "the wait the runtime answered, echoed";
}

// A second begin while one runs is the runtime's own busy answer: the route passes its words on and invents no second
// sentence, which is what keeps one capture at a time a rule of the runtime rather than of a page.
TEST(WebUiHotkeyRoutes, ASecondBeginIsTheRuntimesBusyAnswer) {
    Fixture fixture;
    fixture.runtime.begin_capture_result.outcome = HotkeyCaptureOutcome::Busy;
    fixture.runtime.begin_capture_result.message = "a hotkey capture is already running";
    const HttpResponse response = fixture.Exchange(Request("POST", kCaptureRoute));

    EXPECT_EQ(response.status, 409);
    const JsonValue document = ParseBody(response);
    EXPECT_EQ(TextOf(document, "error"), "capture_busy");
    EXPECT_EQ(TextOf(document, "message"), "a hotkey capture is already running")
        << "the runtime's sentence, not one the route wrote";
    EXPECT_EQ(fixture.runtime.capture_cancels, 0) << "a refused begin changes nothing";
}

// A runtime whose keyboard hook is not installed cannot record a chord at all: its own code and a sentence that says
// what to do instead, because nothing failed.
TEST(WebUiHotkeyRoutes, ARuntimeThatCannotWatchTheKeyboardAnswersItsOwnCode) {
    Fixture fixture;
    fixture.runtime.begin_capture_result.outcome = HotkeyCaptureOutcome::Unsupported;
    fixture.runtime.begin_capture_result.message = "capability unavailable on this system";
    const HttpResponse response = fixture.Exchange(Request("POST", kCaptureRoute));

    EXPECT_EQ(response.status, 503);
    const JsonValue document = ParseBody(response);
    EXPECT_EQ(TextOf(document, "error"), "capture_unsupported")
        << "the ABI's own state has its own code, not the generic unavailable";
    const std::string message = TextOf(document, "message");
    EXPECT_NE(message.find("settings file"), std::string::npos) << message << ": the sentence says what to do instead";
}

// A cancel answers whether one was running: true for a capture it disarmed, and false - a 200, not an error - for a
// page that asks about one it never saw end.
TEST(WebUiHotkeyRoutes, TheCancelAnswersWhetherOneWasRunning) {
    Fixture fixture;
    const HttpResponse running = fixture.Exchange(Request("POST", kCancelRoute));
    EXPECT_EQ(running.status, 200);
    EXPECT_TRUE(BoolOf(ParseBody(running), "running"));
    EXPECT_EQ(fixture.runtime.capture_cancels, 1);

    fixture.runtime.cancel_capture_result.outcome = HotkeyCaptureOutcome::NotRunning;
    const HttpResponse idle = fixture.Exchange(Request("POST", kCancelRoute));
    EXPECT_EQ(idle.status, 200) << "there was nothing to stop, which is not a refusal";
    EXPECT_FALSE(BoolOf(ParseBody(idle), "running"));
    EXPECT_EQ(fixture.runtime.capture_cancels, 2);
}

TEST(WebUiHotkeyRoutes, TheCancelOfARuntimeWithoutTheHookAnswersItsOwnCode) {
    Fixture fixture;
    fixture.runtime.cancel_capture_result.outcome = HotkeyCaptureOutcome::Unsupported;
    const HttpResponse response = fixture.Exchange(Request("POST", kCancelRoute));

    EXPECT_EQ(response.status, 503);
    EXPECT_EQ(TextOf(ParseBody(response), "error"), "capture_unsupported");
}

// Everything the route can refuse on its own, before a runtime is asked: an unreadable body, a wait over the bound the
// page can honour, and a body larger than the address accepts.
TEST(WebUiHotkeyRoutes, AMalformedBodyOrAWrongWaitIsRefusedBeforeTheRuntimeSeesIt) {
    Fixture fixture;
    const HttpResponse unreadable = fixture.Exchange(Request("POST", kCaptureRoute, "not json"));
    EXPECT_EQ(unreadable.status, 400);
    EXPECT_EQ(TextOf(ParseBody(unreadable), "error"), "invalid_body");

    const HttpResponse not_a_number =
        fixture.Exchange(Request("POST", kCaptureRoute, "{\"timeout_ms\":\"soon\"}"));
    EXPECT_EQ(not_a_number.status, 400);
    EXPECT_EQ(TextOf(ParseBody(not_a_number), "error"), "invalid_body");

    const HttpResponse negative = fixture.Exchange(Request("POST", kCaptureRoute, "{\"timeout_ms\":-1}"));
    EXPECT_EQ(negative.status, 400);

    const HttpResponse too_long =
        fixture.Exchange(Request("POST", kCaptureRoute, "{\"timeout_ms\":" + std::to_string(kMaxTimeoutMs + 1) + "}"));
    EXPECT_EQ(too_long.status, 400);
    const JsonValue document = ParseBody(too_long);
    EXPECT_EQ(TextOf(document, "error"), "invalid_timeout");
    EXPECT_NE(TextOf(document, "message").find(std::to_string(kMaxTimeoutMs)), std::string::npos)
        << "the sentence names the bound";

    const HttpResponse too_large =
        fixture.Exchange(Request("POST", kCaptureRoute, std::string(kMaxBodyBytes + 1, 'x')));
    EXPECT_EQ(too_large.status, 413);
    EXPECT_EQ(TextOf(ParseBody(too_large), "error"), "body_too_large");

    EXPECT_EQ(fixture.runtime.capture_begins, 0) << "none of these asked the runtime for a capture";
}

TEST(WebUiHotkeyRoutes, AWrongMethodAnswersTheUniformRefusal) {
    Fixture fixture;
    for (const char* method : {"GET", "PUT", "DELETE", "HEAD"}) {
        const HttpResponse capture = fixture.Exchange(Request(method, kCaptureRoute));
        EXPECT_EQ(capture.status, 405) << method;
        const JsonValue document = ParseBody(capture);
        EXPECT_EQ(TextOf(document, "error"), "method_not_allowed") << method;
        EXPECT_FALSE(TextOf(document, "message").empty()) << method;
    }
    const HttpResponse cancel = fixture.Exchange(Request("GET", kCancelRoute));
    EXPECT_EQ(cancel.status, 405);
    EXPECT_EQ(fixture.runtime.capture_begins, 0);
    EXPECT_EQ(fixture.runtime.capture_cancels, 0);
}

TEST(WebUiHotkeyRoutes, AnAddressOutsideTheCaptureNamespaceIsNotOurs) {
    Fixture fixture;
    HttpResponse response;
    EXPECT_FALSE(fixture.routes.Handle(Request("POST", "api/v1/status"), "api/v1/status", response));
    EXPECT_FALSE(
        fixture.routes.Handle(Request("POST", "api/v1/hotkey/capture/canceled"), "api/v1/hotkey/capture/canceled",
                              response));
    EXPECT_FALSE(fixture.routes.Handle(Request("POST", "api/v1/hotkey"), "api/v1/hotkey", response));
    EXPECT_EQ(response.status, 200) << "an unhandled path leaves the answer to the router";
}

// The wiring the router owns: both capture paths reach the routes, and an unknown one still answers its own 404. A
// settings path and a capture path never shadow each other.
TEST(WebUiHotkeyRoutes, TheRouterServesTheCapturePaths) {
    FakeRuntime runtime;
    MemoryPreferencesStore preferences;
    AssetBundle assets;
    std::string error;
    ASSERT_TRUE(assets.Parse(PackBundleForTest({{"index.html", "<html></html>"}}), error)) << error;
    WebUiRouter router(runtime, assets, preferences);
    RouteContext context;
    context.api_version = "2.3";

    HttpResponse served;
    EXPECT_EQ(router.Handle(Request("POST", kCaptureRoute), context, served), RouteOutcome::Handled);
    EXPECT_EQ(served.status, 200);
    EXPECT_EQ(NumberOf(ParseBody(served), "request"), 21.0);

    HttpResponse canceled;
    EXPECT_EQ(router.Handle(Request("POST", kCancelRoute), context, canceled), RouteOutcome::Handled);
    EXPECT_EQ(canceled.status, 200);
    EXPECT_TRUE(BoolOf(ParseBody(canceled), "running"));

    HttpResponse missing;
    EXPECT_EQ(router.Handle(Request("POST", "api/v1/hotkey/nonsense"), context, missing), RouteOutcome::Handled);
    EXPECT_EQ(missing.status, 404);
}

}  // namespace
