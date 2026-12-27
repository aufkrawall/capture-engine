// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The Library thumbnail route (frontend/webui/webui_thumbnail_routes.cpp): the one address a tile asks, the pictures it
// serves out of the agent's cache folder, and the refusals webui_thumbnail_api.h words. No socket and no agent process:
// the facade answers from memory and the agent is a scripted AgentLink, with the cache folder injected as the test's
// own temporary directory.
//
// What each row pins, and the revert it catches:
//   - ServesTheCachedPictureWithItsType: the agent's answer is turned into a 200 with the picture's bytes, its own size
//   in
//     the headers, `image/png` and a cache rule the server leaves alone. Catches a route that swaps the type, forgets
//     the geometry, or lets the server stamp `no-store` over a picture that may be cached for a minute.
//   - ServesJpegWhenTheAgentSaysSo: the other type, taken from the reply's second string. Catches a hard-coded type.
//   - AsksTheAgentForTheBoxThePageNamed: the request the agent receives - three fields and one string - is what the
//   query
//     named. Catches a route that clamps, drops or reorders what the page asked.
//   - ARefusalAboutTheFileIsNotFound: the agent's Refused becomes 404 with its own sentence. Catches a 503 for a file
//   that
//     is simply not one of the folders.
//   - APictureOutsideTheCacheFolderIsNotServed: a reply naming any other file is refused rather than read. Catches a
//   route
//     that opens whatever path the reply carries.
//   - APictureWhoseSizeDoesNotMatchIsNotServed: the byte count is checked against the file. Catches a body sized from
//   the
//     wire.
//   - AnAnswerThisBuildCannotReadIsRefused: a type, a size or a count the contract does not have. Catches a route that
//     forwards a reply it did not understand.
//   - RefusesARequestWithoutAPathAndWithNumbersThatAreNotOnes: the 400s.
//   - AnswersOnlyGET: the 405.
//   - Answers503WithoutAnAgent, Answers501WhenTheOpHasNoBody, Answers502WhenTheAgentFails: the three statuses the
//   agent's
//     own outcome maps to.
//   - TheRouterServesThePath: the address reaches this route rather than the router's own 404.
#include "frontend/webui/webui_thumbnail_routes.h"

#include <gtest/gtest.h>

#include <windows.h>

#include <cstdint>
#include <filesystem>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "frontend/agent/agent_link.h"
#include "frontend/agent/agent_paths.h"
#include "frontend/agent/agent_protocol.h"
#include "frontend/agent/agent_thumbnail_cache.h"
#include "frontend/webui/webui_json.h"
#include "frontend/webui/webui_prefs.h"
#include "frontend/webui/webui_router.h"
#include "frontend/webui/webui_thumbnail_api.h"
#include "tests/running_test_folder.h"
#include "tests/webui_fakes.h"

namespace {

using ce::frontend::agent::AgentOp;
using ce::frontend::agent::AgentStatus;
using ce::frontend::webui::AssetBundle;
using ce::frontend::webui::HttpRequest;
using ce::frontend::webui::HttpResponse;
using ce::frontend::webui::JsonLimits;
using ce::frontend::webui::JsonValue;
using ce::frontend::webui::MemoryPreferencesStore;
using ce::frontend::webui::ParseJson;
using ce::frontend::webui::RouteContext;
using ce::frontend::webui::RouteOutcome;
using ce::frontend::webui::WebUiRouter;
using ce::frontend::webui::WebUiThumbnailRoutes;
using ce::frontend::webui::testing::FakeRuntime;
using ce::frontend::webui::testing::PackBundleForTest;

// The address as a page names it: the contract's path without the session prefix and without the leading '/'.
constexpr const char* kThumbnailRoute = "api/v1/library/thumbnail";

std::string Wire(const std::filesystem::path& path) {
    std::string text;
    ce::frontend::agent::WideToUtf8(path.wstring(), text);
    return text;
}

bool WriteBytes(const std::filesystem::path& path, std::string_view bytes) {
    const HANDLE handle =
        CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return false;
    DWORD written = 0;
    const BOOL ok = ::WriteFile(handle, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr);
    CloseHandle(handle);
    return ok != FALSE && written == bytes.size();
}

// A picture of `total` bytes whose header says `width` x `height`: the route serves the bytes it reads and the size the
// agent answered, so nothing here is decoded.
std::string Picture(uint32_t width, uint32_t height, size_t total) {
    // The signature and the IHDR chunk, appended with explicit lengths: a literal that carries a NUL ends a
    // strlen-based append at that byte, which would leave the header one chunk short of a picture.
    std::string bytes("\x89PNG\r\n\x1a\n", 8);
    bytes.append(std::string("\x00\x00\x00\x0dIHDR", 8));
    const auto append_be32 = [&bytes](uint32_t value) {
        for (int shift = 24; shift >= 0; shift -= 8)
            bytes.push_back(static_cast<char>((value >> shift) & 0xFF));
    };
    append_be32(width);
    append_be32(height);
    bytes.push_back('\x08');
    bytes.push_back('\x06');
    bytes.append(std::string("\x00\x00\x00", 3));
    if (bytes.size() < total)
        bytes.resize(total, '\x42');
    return bytes;
}

HttpRequest Request(std::string method, std::string_view path, std::string query = {}) {
    HttpRequest request;
    request.method = std::move(method);
    request.path = std::string(path);
    request.target = query.empty() ? std::string(path) : std::string(path) + "?" + query;
    request.query = std::move(query);
    request.version = "HTTP/1.1";
    return request;
}

JsonValue ParseBody(const HttpResponse& response) {
    JsonValue value;
    const auto result = ParseJson(response.body, value, JsonLimits{});
    EXPECT_TRUE(result.ok()) << ce::frontend::webui::JsonParseErrorMessage(result.error) << ": " << response.body;
    return value;
}

std::string TextOf(const JsonValue& value, const std::string& name) {
    const JsonValue* member = value.Member(name);
    EXPECT_NE(member, nullptr) << "no member \"" << name << "\"";
    return member != nullptr ? member->text : std::string();
}

// The route's cache folder is a constructor argument, so each row builds its own route over the folder this fixture
// created: no test writes into the account's own %LOCALAPPDATA%, and a row that wants a picture outside the folder has
// one to name.
class RouteTest : public ::testing::Test {
protected:
    void SetUp() override {
        base_ = ce::test_support::RunningTestFolder("webui_thumbnail_route");
        std::error_code ignored;
        std::filesystem::remove_all(base_, ignored);
        ASSERT_TRUE(std::filesystem::create_directories(base_));
        cache_ = base_ / "thumbs";
        outside_ = base_ / "outside";
        ASSERT_TRUE(std::filesystem::create_directories(cache_));
        ASSERT_TRUE(std::filesystem::create_directories(outside_));
        runtime_.agent = &agent_;
    }

    void TearDown() override {
        std::error_code ignored;
        std::filesystem::remove_all(base_, ignored);
    }

    std::filesystem::path WritePicture(std::string_view bytes, const std::filesystem::path& folder) {
        const std::filesystem::path path = folder / ("picture" + std::to_string(++written_) + ".png");
        EXPECT_TRUE(WriteBytes(path, bytes));
        return path;
    }

    // The route under test, over the fixture's own cache folder.
    WebUiThumbnailRoutes& Routes() {
        if (!routes_)
            routes_ = std::make_unique<WebUiThumbnailRoutes>(runtime_, cache_.wstring());
        return *routes_;
    }

    HttpResponse Exchange(const HttpRequest& request) {
        HttpResponse response;
        EXPECT_TRUE(Routes().Handle(request, request.path, response));
        return response;
    }

    // The query one tile sends: the recording's path, and optionally the box and the time its listing knows.
    std::string Query(const std::filesystem::path& recording, std::string_view extra = {}) const {
        std::string query = "path=" + Wire(recording);
        if (!extra.empty()) {
            query += '&';
            query += extra;
        }
        return query;
    }

    std::filesystem::path base_;
    std::filesystem::path cache_;
    std::filesystem::path outside_;
    int written_ = 0;
    FakeRuntime runtime_;
    ce::frontend::agent::FakeAgent agent_;
    std::unique_ptr<WebUiThumbnailRoutes> routes_;
};

TEST_F(RouteTest, ServesTheCachedPictureWithItsType) {
    const std::string bytes = Picture(320, 180, 128);
    const std::filesystem::path picture = WritePicture(bytes, cache_);
    agent_.Succeed(AgentOp::Thumbnail, {320, 180, 128}, {Wire(picture), "png"});

    const HttpResponse response = Exchange(Request("GET", kThumbnailRoute, Query(base_ / "clip.mkv", "width=320")));

    EXPECT_EQ(response.status, 200);
    EXPECT_EQ(response.GetHeader("Content-Type"), "image/png");
    EXPECT_EQ(response.GetHeader(ce::frontend::webui::thumbnail_api::kWidthHeader), "320");
    EXPECT_EQ(response.GetHeader(ce::frontend::webui::thumbnail_api::kHeightHeader), "180");
    EXPECT_EQ(response.GetHeader("Cache-Control"), ce::frontend::webui::thumbnail_api::kCacheControl)
        << "the route's own rule, not the server's no-store";
    EXPECT_EQ(response.GetHeader("X-Content-Type-Options"), "nosniff")
        << "a picture is never sniffed into something else";
    EXPECT_EQ(response.body, bytes);
    ASSERT_EQ(agent_.call_count(AgentOp::Thumbnail), 1u);
    const auto& request = agent_.requests().back();
    ASSERT_EQ(request.fields.size(), 3u);
    EXPECT_EQ(request.fields[0], 320);
    EXPECT_EQ(request.fields[1], 0) << "no height is a square box";
    EXPECT_EQ(request.fields[2], 0) << "no mtime is \"the page does not know\"";
    ASSERT_EQ(request.strings.size(), 1u);
    EXPECT_EQ(request.strings[0], Wire(base_ / "clip.mkv"));
}

TEST_F(RouteTest, KeepsAPictureLongerWhenTheAddressCarriesTheFilesVersion) {
    // Revert: a minute after a page was drawn, every redraw asked the agent for every visible picture again.
    const std::filesystem::path picture = WritePicture(Picture(320, 180, 64), cache_);
    agent_.Succeed(AgentOp::Thumbnail, {320, 180, 64}, {Wire(picture), "png"});
    const auto rule = [this](std::string_view extra) {
        return std::string(
            Exchange(Request("GET", kThumbnailRoute, Query(base_ / "clip.mkv", extra))).GetHeader("Cache-Control"));
    };
    EXPECT_EQ(rule("mtime=1234&v=1234"), ce::frontend::webui::thumbnail_api::kVersionedCacheControl);
    for (const std::string_view extra : {"mtime=1234", "mtime=1234&v=1233", "mtime=0&v=0", "v=1234"})
        EXPECT_EQ(rule(extra), ce::frontend::webui::thumbnail_api::kCacheControl) << extra;
}

TEST_F(RouteTest, ServesJpegWhenTheAgentSaysSo) {
    const std::filesystem::path picture = WritePicture(Picture(160, 90, 64), cache_);
    agent_.Succeed(AgentOp::Thumbnail, {160, 90, 64}, {Wire(picture), "jpeg"});
    const HttpResponse response = Exchange(Request("GET", kThumbnailRoute, Query(base_ / "clip.mkv")));
    EXPECT_EQ(response.status, 200);
    EXPECT_EQ(response.GetHeader("Content-Type"), "image/jpeg");
}

TEST_F(RouteTest, AsksTheAgentForTheBoxThePageNamed) {
    const std::filesystem::path picture = WritePicture(Picture(640, 360, 32), cache_);
    agent_.Succeed(AgentOp::Thumbnail, {640, 360, 32}, {Wire(picture), "png"});
    const HttpResponse response =
        Exchange(Request("GET", kThumbnailRoute, Query(base_ / "clip.mkv", "width=1000&height=360&mtime=1234")));
    EXPECT_EQ(response.status, 200);
    const auto& request = agent_.requests().back();
    ASSERT_EQ(request.fields.size(), 3u);
    EXPECT_EQ(request.fields[0], 1000) << "the page's own number: the agent is what clamps it";
    EXPECT_EQ(request.fields[1], 360);
    EXPECT_EQ(request.fields[2], 1234) << "the time the listing knows travels as a hint";
    EXPECT_EQ(response.GetHeader(ce::frontend::webui::thumbnail_api::kWidthHeader), "640")
        << "the answer's own width, which is what the page lays out";
    Exchange(Request("GET", kThumbnailRoute, Query(base_ / "clip.mkv") + "&retry=1"));
    ASSERT_EQ(agent_.requests().back().fields.size(), 4u) << "Refresh makes the agent look again";
    EXPECT_EQ(agent_.requests().back().fields[3], 1);
}

TEST_F(RouteTest, ARefusalAboutTheFileIsNotFound) {
    agent_.Refuse(AgentOp::Thumbnail, AgentStatus::Refused,
                  "The path is not inside one of the folders the settings name.");
    const HttpResponse response = Exchange(Request("GET", kThumbnailRoute, Query(base_ / "clip.mkv")));
    EXPECT_EQ(response.status, 404);
    const JsonValue document = ParseBody(response);
    EXPECT_EQ(TextOf(document, "error"), std::string(ce::frontend::webui::thumbnail_api::kNotFoundCode));
    EXPECT_EQ(TextOf(document, "message"), "The path is not inside one of the folders the settings name.")
        << "the agent's sentence, not one this route wrote";
}

TEST_F(RouteTest, APictureOutsideTheCacheFolderIsNotServed) {
    const std::filesystem::path elsewhere = WritePicture(Picture(320, 180, 48), outside_);
    agent_.Succeed(AgentOp::Thumbnail, {320, 180, 48}, {Wire(elsewhere), "png"});
    const HttpResponse response = Exchange(Request("GET", kThumbnailRoute, Query(base_ / "clip.mkv")));
    EXPECT_EQ(response.status, 502);
    EXPECT_EQ(TextOf(ParseBody(response), "error"), std::string(ce::frontend::webui::thumbnail_api::kAgentFailedCode));
    EXPECT_TRUE(response.body.find("<png") == std::string::npos) << "no byte of the file is sent";
}

TEST_F(RouteTest, APictureWhoseSizeDoesNotMatchIsNotServed) {
    const std::filesystem::path picture = WritePicture(Picture(320, 180, 64), cache_);
    // The agent claims a size the file does not have, which is what a body sized from the wire would trust.
    agent_.Succeed(AgentOp::Thumbnail, {320, 180, 65}, {Wire(picture), "png"});
    const HttpResponse response = Exchange(Request("GET", kThumbnailRoute, Query(base_ / "clip.mkv")));
    EXPECT_EQ(response.status, 502);
    EXPECT_EQ(TextOf(ParseBody(response), "error"), std::string(ce::frontend::webui::thumbnail_api::kAgentFailedCode));
}

TEST_F(RouteTest, AnAnswerThisBuildCannotReadIsRefused) {
    const std::filesystem::path picture = WritePicture(Picture(320, 180, 32), cache_);
    for (const auto& answer : std::vector<std::pair<std::vector<int64_t>, std::vector<std::string>>>{
             {{320, 180, 32}, {Wire(picture), "bmp"}},
             {{9000, 180, 32}, {Wire(picture), "png"}},
             {{320, 180, 32}, {"", "png"}},
             {{320, 180}, {Wire(picture), "png"}}}) {
        agent_.Reset();
        agent_.Succeed(AgentOp::Thumbnail, answer.first, answer.second);
        const HttpResponse response = Exchange(Request("GET", kThumbnailRoute, Query(base_ / "clip.mkv")));
        EXPECT_EQ(response.status, 502) << answer.second[1];
        EXPECT_EQ(TextOf(ParseBody(response), "error"),
                  std::string(ce::frontend::webui::thumbnail_api::kAgentFailedCode));
    }
}

TEST_F(RouteTest, RefusesARequestWithoutAPathAndWithNumbersThatAreNotOnes) {
    const std::filesystem::path picture = WritePicture(Picture(320, 180, 32), cache_);
    agent_.Succeed(AgentOp::Thumbnail, {320, 180, 32}, {Wire(picture), "png"});
    const auto expectBadRequest = [this](const std::string& query) {
        const HttpResponse response = Exchange(Request("GET", kThumbnailRoute, query));
        EXPECT_EQ(response.status, 400) << query;
        EXPECT_EQ(TextOf(ParseBody(response), "error"),
                  std::string(ce::frontend::webui::thumbnail_api::kInvalidRequestCode))
            << query;
    };
    expectBadRequest("");
    expectBadRequest("width=320");
    expectBadRequest("path=&width=320");
    expectBadRequest("path=" + Wire(base_ / "clip.mkv") + "&width=abc");
    expectBadRequest("path=" + Wire(base_ / "clip.mkv") + "&width=0");
    expectBadRequest("path=" + Wire(base_ / "clip.mkv") + "&width=9000");
    expectBadRequest("path=" + Wire(base_ / "clip.mkv") + "&height=9000");
    expectBadRequest("path=" + Wire(base_ / "clip.mkv") + "&mtime=-5");
    expectBadRequest("path=" + Wire(base_ / "clip.mkv") + "&mtime=abc");
    EXPECT_EQ(agent_.call_count(AgentOp::Thumbnail), 0u) << "a request this route cannot read never reaches the agent";
}

TEST_F(RouteTest, AnswersOnlyGET) {
    const HttpResponse response = Exchange(Request("POST", kThumbnailRoute, Query(base_ / "clip.mkv")));
    EXPECT_EQ(response.status, 405);
    EXPECT_EQ(agent_.call_count(AgentOp::Thumbnail), 0u);
}

TEST_F(RouteTest, Answers503WithoutAnAgent) {
    runtime_.agent = nullptr;
    const HttpResponse response = Exchange(Request("GET", kThumbnailRoute, Query(base_ / "clip.mkv")));
    EXPECT_EQ(response.status, 503);
    EXPECT_EQ(TextOf(ParseBody(response), "error"),
              std::string(ce::frontend::webui::thumbnail_api::kAgentUnavailableCode));
}

TEST_F(RouteTest, Answers501WhenTheOpHasNoBody) {
    // An agent that has no body for the op answers the table's own pending sentence; the route reports the build's
    // missing feature rather than a file it could not read.
    agent_.Reset();
    const HttpResponse response = Exchange(Request("GET", kThumbnailRoute, Query(base_ / "clip.mkv")));
    EXPECT_EQ(response.status, 501);
    EXPECT_EQ(TextOf(ParseBody(response), "error"),
              std::string(ce::frontend::webui::thumbnail_api::kAgentNotImplementedCode));
}

TEST_F(RouteTest, Answers502WhenTheAgentFails) {
    agent_.Refuse(AgentOp::Thumbnail, AgentStatus::Internal, "The thumbnail cache folder could not be created.");
    const HttpResponse response = Exchange(Request("GET", kThumbnailRoute, Query(base_ / "clip.mkv")));
    EXPECT_EQ(response.status, 502);
    EXPECT_EQ(TextOf(ParseBody(response), "message"), "The thumbnail cache folder could not be created.")
        << "this process's own failure, with the agent's words";
}

TEST_F(RouteTest, APictureThatIsNotReadyIsAskedForAgain) {
    // Revert: a recording on a drive that had to spin up kept its icon until somebody pressed Refresh.
    const std::string bytes = Picture(320, 180, 128);
    const std::filesystem::path picture = WritePicture(bytes, cache_);
    int asked = 0;
    agent_.Answer(AgentOp::Thumbnail, [&](const ce::frontend::agent::AgentFrame& request) {
        if (++asked < 3)
            return ce::frontend::agent::MakeAgentRefusal(ce::frontend::agent::HeaderOf(request), AgentStatus::Refused,
                                                         "not yet", ce::frontend::agent::AgentRefusalCode::StillWorking);
        ce::frontend::agent::AgentFrame reply;
        reply.fields = {320, 180, 128};
        reply.strings = {Wire(picture), "png"};
        return reply;
    });
    const HttpResponse response = Exchange(Request("GET", kThumbnailRoute, Query(base_ / "clip.mkv", "retry=1")));
    EXPECT_EQ(response.status, 200);
    EXPECT_EQ(response.body, bytes);
    ASSERT_EQ(agent_.requests().size(), 3u);
    EXPECT_EQ(agent_.requests()[0].fields.size(), 4u) << "Refresh looks at the file again";
    EXPECT_EQ(agent_.requests()[1].fields.size(), 3u) << "and only once";
    EXPECT_EQ(agent_.requests()[2].fields.size(), 3u);
}

TEST_F(RouteTest, ARefreshIsRepeatedUntilItsBuildHasBegun) {
    // Revert: with every build slot taken, the second question no longer said that somebody had pressed Refresh, and
    // the agent answered from memory that the file has no picture.
    using ce::frontend::agent::AgentRefusalCode;
    const std::string bytes = Picture(320, 180, 128);
    const std::filesystem::path picture = WritePicture(bytes, cache_);
    constexpr AgentRefusalCode kRefusals[] = {AgentRefusalCode::NotStarted, AgentRefusalCode::NotStarted,
                                              AgentRefusalCode::StillWorking};
    size_t asked = 0;
    agent_.Answer(AgentOp::Thumbnail, [&](const ce::frontend::agent::AgentFrame& request) {
        if (asked < std::size(kRefusals))
            return ce::frontend::agent::MakeAgentRefusal(ce::frontend::agent::HeaderOf(request), AgentStatus::Refused,
                                                         "not yet", kRefusals[asked++]);
        ce::frontend::agent::AgentFrame reply;
        reply.fields = {320, 180, 128};
        reply.strings = {Wire(picture), "png"};
        return reply;
    });
    const HttpResponse response = Exchange(Request("GET", kThumbnailRoute, Query(base_ / "clip.mkv", "retry=1")));
    EXPECT_EQ(response.status, 200);
    ASSERT_EQ(agent_.requests().size(), 4u);
    for (const size_t question : {0u, 1u, 2u})
        EXPECT_EQ(agent_.requests()[question].fields.size(), 4u) << question;
    EXPECT_EQ(agent_.requests()[3].fields.size(), 3u) << "the build has begun";
}

TEST_F(RouteTest, APictureThatIsNeverReadyEndsWithAnAnswer) {
    agent_.Answer(AgentOp::Thumbnail, [](const ce::frontend::agent::AgentFrame& request) {
        return ce::frontend::agent::MakeAgentRefusal(ce::frontend::agent::HeaderOf(request), AgentStatus::Refused,
                                                     "not yet", ce::frontend::agent::AgentRefusalCode::StillWorking);
    });
    const HttpResponse response = Exchange(Request("GET", kThumbnailRoute, Query(base_ / "clip.mkv")));
    EXPECT_EQ(response.status, 503);
    EXPECT_EQ(TextOf(ParseBody(response), "error"), "not_ready");
    EXPECT_EQ(agent_.requests().size(), static_cast<size_t>(ce::frontend::webui::thumbnail_api::kMaxQuestions));
}

TEST(RouteTestRouter, TheRouterServesThePath) {
    // The route table's own dispatch: this address is not the router's 404, which is what a page reads if it is
    // missing.
    AssetBundle assets;
    std::string error;
    ASSERT_TRUE(assets.Parse(PackBundleForTest({{"index.html", "<html></html>"}}), error)) << error;
    MemoryPreferencesStore preferences;
    FakeRuntime runtime;
    ce::frontend::agent::FakeAgent agent;
    agent.Refuse(AgentOp::Thumbnail, AgentStatus::Refused,
                 "The path is not inside one of the folders the settings name.");
    runtime.agent = &agent;
    WebUiRouter router(runtime, assets, preferences);
    HttpRequest request = Request("GET", kThumbnailRoute, std::string("path=C%3A%5Cclips%5Cclip.mkv&width=320"));
    HttpResponse response;
    RouteContext context;
    context.api_version = "2.3";
    context.app_version = "test";
    context.now_ms = 1000;
    EXPECT_EQ(router.Handle(request, context, response), RouteOutcome::Handled);
    EXPECT_EQ(response.status, 404);
    EXPECT_EQ(TextOf(ParseBody(response), "message"), "The path is not inside one of the folders the settings name.")
        << "the route answered, not the router's \"does not exist\" document";
}

}  // namespace
