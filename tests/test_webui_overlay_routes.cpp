// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The overlay preview route (frontend/webui/webui_overlay_routes.cpp): the statuses webui_overlay_api.h names, the
// geometry headers, the rows it repacks and the draft it carries. No socket, no clock and no runtime: the in-memory
// facade answers, and the last tests prove the router serves the path and the page speaks it.
#include "frontend/webui/webui_overlay_routes.h"

#include "frontend/webui/webui_json.h"
#include "frontend/webui/webui_layout.h"
#include "frontend/webui/webui_overlay_api.h"
#include "frontend/webui/webui_prefs.h"
#include "frontend/webui/webui_router.h"
#include "tests/webui_fakes.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include "source_fragment_reader.h"

namespace {

using ce::frontend::webui::AssetBundle;
using ce::frontend::webui::HttpRequest;
using ce::frontend::webui::HttpResponse;
using ce::frontend::webui::MemoryPreferencesStore;
using ce::frontend::webui::PreviewImage;
using ce::frontend::webui::RouteContext;
using ce::frontend::webui::RouteOutcome;
using ce::frontend::webui::WebUiOverlayRoutes;
using ce::frontend::webui::WebUiRouter;
using ce::frontend::webui::overlay_api::kPreviewPath;
using ce::frontend::webui::testing::FakeRuntime;
using ce::frontend::webui::testing::PackBundleForTest;

namespace overlay_api = ce::frontend::webui::overlay_api;

constexpr const char* kWireHeaderPath = "frontend/webui/webui_overlay_api.h";
constexpr const char* kPanePath = "frontend/webui/assets/js/overlay_preview.js";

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

// One two-by-two RGBA picture whose rows are padded to the runtime's 16-byte alignment, so a test can see the padding
// leave the answer.
PreviewImage PaddedImage() {
    PreviewImage image;
    image.available = true;
    image.width = 2;
    image.height = 2;
    image.stride = 16;
    image.pixels.assign(static_cast<size_t>(image.stride) * image.height, 0);
    const uint8_t first[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    const uint8_t second[8] = {9, 10, 11, 12, 13, 14, 15, 16};
    for (size_t index = 0; index < 8; ++index) {
        image.pixels[index] = first[index];
        image.pixels[image.stride + index] = second[index];
    }
    return image;
}

struct Fixture {
    FakeRuntime runtime;
    WebUiOverlayRoutes routes{runtime};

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

}  // namespace

// The answer is the runtime's own canvas, repacked: no stride, four bytes a pixel, and the size in the headers rather
// than the size the page asked for.
TEST(WebUiOverlayRoutes, TheSampleIsAnsweredAsTightRowsAndItsRenderedSize) {
    Fixture fixture;
    fixture.runtime.preview_image = PaddedImage();
    const HttpResponse response = fixture.Exchange(Request("GET", "sample=0&width=64&height=64"));

    EXPECT_EQ(response.status, 200);
    EXPECT_EQ(HeaderOf(response, "Content-Type"), std::string(overlay_api::kPixelContentType));
    EXPECT_EQ(HeaderOf(response, "X-CE-Width"), "2") << "the canvas the runtime rendered, not the one requested";
    EXPECT_EQ(HeaderOf(response, "X-CE-Height"), "2");
    EXPECT_EQ(fixture.runtime.last_preview_width, 64u);
    EXPECT_EQ(fixture.runtime.last_preview_height, 64u);
    // Two rows of two pixels, four bytes each: the runtime's eight padding bytes per row are not in the body.
    ASSERT_EQ(response.body.size(), 16u);
    for (size_t index = 0; index < 16; ++index) {
        const int value = static_cast<int>(static_cast<uint8_t>(response.body[index]));
        EXPECT_EQ(value, static_cast<int>(index) + 1) << "byte " << index;
    }
}

// The route forwards what the page named and nothing of its own: the sample, both edges and the draft's entries.
TEST(WebUiOverlayRoutes, TheSampleTheCanvasAndTheDraftReachTheRuntime) {
    Fixture fixture;
    fixture.runtime.preview_image = PaddedImage();
    const std::string draft = "%7B%22Overlay.layout%22%3A%22hero%22%2C%22Overlay.text_color%22%3A%22FFFFFF%22%7D";
    const HttpResponse response =
        fixture.Exchange(Request("GET", "sample=2&width=320&height=200&draft=" + draft));

    EXPECT_EQ(response.status, 200);
    EXPECT_EQ(fixture.runtime.preview_renders, 1);
    EXPECT_EQ(fixture.runtime.last_preview_sample, 2u);
    EXPECT_EQ(fixture.runtime.last_preview_width, 320u);
    EXPECT_EQ(fixture.runtime.last_preview_height, 200u);
    ASSERT_EQ(fixture.runtime.last_preview_draft.size(), 2u);
    EXPECT_EQ(fixture.runtime.last_preview_draft[0].key, "Overlay.layout");
    EXPECT_EQ(fixture.runtime.last_preview_draft[0].value, "hero");
    EXPECT_EQ(fixture.runtime.last_preview_draft[1].key, "Overlay.text_color");
    EXPECT_EQ(fixture.runtime.last_preview_draft[1].value, "FFFFFF");
}

// A page that names no sample, a sample the renderer does not have, or an edge outside the route's bounds is refused
// with the uniform document rather than answered with a picture nobody asked for.
TEST(WebUiOverlayRoutes, ASampleOrACanvasOutsideTheContractIsRefused) {
    Fixture fixture;
    fixture.runtime.preview_image = PaddedImage();
    const std::vector<std::pair<std::string, std::string>> cases = {
        {"", "invalid_sample"},
        {"width=64", "invalid_sample"},
        {"sample=4", "invalid_sample"},
        {"sample=-1", "invalid_sample"},
        {"sample=two", "invalid_sample"},
        {"sample=1&width=8", "invalid_size"},
        {"sample=1&width=5000", "invalid_size"},
        {"sample=1&height=0", "invalid_size"},
        {"sample=1&height=lots", "invalid_size"},
        // The draft is the settings editor's `values` object and nothing else.
        {"sample=1&draft=%5B1%2C2%5D", "invalid_draft"},
        {"sample=1&draft=not-json", "invalid_draft"},
        {"sample=1&draft=%7B%22Overlay.layout%22%3A7%7D", "invalid_draft"},
    };
    for (const auto& test : cases) {
        SCOPED_TRACE(test.first);
        const HttpResponse response = fixture.Exchange(Request("GET", test.first));
        EXPECT_EQ(response.status, 400);
        EXPECT_EQ(ErrorCode(response), test.second);
    }
    EXPECT_EQ(fixture.runtime.preview_renders, 0) << "a refused request never reaches the renderer";
}

// The pane is a read: every other method is the uniform refusal, and the renderer is not asked at all.
TEST(WebUiOverlayRoutes, AWriteMethodIsRefusedAndRendersNothing) {
    Fixture fixture;
    fixture.runtime.preview_image = PaddedImage();
    for (const char* method : {"POST", "PUT", "DELETE", "PATCH"}) {
        SCOPED_TRACE(method);
        const HttpResponse response = fixture.Exchange(Request(method, "sample=0"));
        EXPECT_EQ(response.status, 405);
        EXPECT_EQ(ErrorCode(response), "method_not_allowed");
    }
    EXPECT_EQ(fixture.runtime.preview_renders, 0);
    // HEAD is a GET without the body (the server drops it), so the route answers it as the read it is.
    const HttpResponse head = fixture.Exchange(Request("HEAD", "sample=0"));
    EXPECT_EQ(head.status, 200);
    EXPECT_EQ(fixture.runtime.preview_renders, 1);
}

// A runtime with no renderer says so in its own words, and the route passes the sentence on.
TEST(WebUiOverlayRoutes, ARuntimeWithoutAPreviewAnswersItsSentence) {
    Fixture fixture;
    fixture.runtime.preview_image = PreviewImage{};
    const HttpResponse response = fixture.Exchange(Request("GET", "sample=1"));

    EXPECT_EQ(response.status, 503);
    EXPECT_EQ(ErrorCode(response), "unavailable");
    EXPECT_NE(response.body.find("The preview is not available right now."), std::string::npos) << response.body;
}

// The preview is the only address this module owns; everything else stays with the router.
TEST(WebUiOverlayRoutes, AnAddressBesideThePreviewIsNotOurs) {
    Fixture fixture;
    HttpResponse response;
    EXPECT_FALSE(fixture.routes.Handle(Request("GET", "sample=0"), "api/v1/overlay", response));
    EXPECT_FALSE(fixture.routes.Handle(Request("GET", "sample=0"), "api/v1/settings/snapshot", response));
    EXPECT_FALSE(fixture.routes.Handle(Request("GET", "sample=0"), "api/v1/overlay/previews", response));
}

// The wiring the router owns: the preview path reaches the route, and a neighbouring path is still its own 404.
TEST(WebUiOverlayRoutes, TheRouterServesThePreview) {
    FakeRuntime runtime;
    runtime.preview_image = PaddedImage();
    MemoryPreferencesStore preferences;
    AssetBundle assets;
    std::string error;
    ASSERT_TRUE(assets.Parse(PackBundleForTest({{"index.html", "<html></html>"}}), error)) << error;
    WebUiRouter router(runtime, assets, preferences);
    RouteContext context;
    context.api_version = "2.3";

    HttpResponse served;
    EXPECT_EQ(router.Handle(Request("GET", "sample=0"), context, served), RouteOutcome::Handled);
    EXPECT_EQ(served.status, 200);
    EXPECT_EQ(HeaderOf(served, "X-CE-Width"), "2");

    // A neighbour of the preview is still the router's own 404, not this module's answer.
    HttpResponse unknown;
    EXPECT_EQ(router.Handle(RequestAt("GET", "/api/v1/overlay/previews", "sample=0"), context, unknown),
              RouteOutcome::Handled);
    EXPECT_EQ(unknown.status, 404);
}

// A browser asset cannot include a C++ constant, so the pane repeats the path the header declares. This keeps the two
// one path: a rename on either side fails here instead of reaching the browser as a 404.
TEST(WebUiOverlayRoutes, ThePaneSpeaksThePathTheHeaderDeclares) {
    const std::string header = ReadRepositoryFile(kWireHeaderPath);
    ASSERT_FALSE(header.empty()) << "the wire header is missing at " << kWireHeaderPath;
    const std::string pane = ReadRepositoryFile(kPanePath);
    ASSERT_FALSE(pane.empty()) << "the preview pane is missing at " << kPanePath;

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
}

TEST(WebUiOverlayRoutes, OverlayScaleIsABasicSliderFrom50To300PercentIn1PercentSteps) {
    const std::string text = ReadRepositoryFile("frontend/webui/assets/layout/settings_layout.json");
    ASSERT_FALSE(text.empty());
    ce::frontend::webui::SettingsLayout layout;
    std::string error;
    ASSERT_TRUE(layout.Parse(text, error)) << error;
    const ce::frontend::webui::LayoutRow* row = layout.FindRow("Overlay.scale");
    ASSERT_NE(row, nullptr);
    EXPECT_FALSE(row->expert) << "Overlay.scale must be visible in Basic settings";
    EXPECT_EQ(row->widget, ce::frontend::webui::LayoutWidget::kSlider);
    EXPECT_EQ(row->min, "50");
    EXPECT_EQ(row->max, "300");
    EXPECT_EQ(row->step, "1");
    EXPECT_EQ(row->unit, "%");
    EXPECT_EQ(layout.FindRow("Overlay.font_size"), nullptr);
}
