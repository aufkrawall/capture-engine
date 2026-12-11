// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The Library page's two serve paths (frontend/webui/webui_media_routes.cpp): one bounded byte range of a native
// MP4/MOV over the handle the agent leased, and one fragmented-MP4 segment the agent wrote. No socket, no agent process
// and no capture: the in-memory facade answers, and the fake link duplicates a file this test opened itself.
#include "frontend/webui/webui_media_routes.h"

#include "frontend/agent/agent_link.h"
#include "frontend/agent/agent_paths.h"
#include "frontend/agent/agent_protocol.h"
#include "frontend/webui/webui_json.h"
#include "frontend/webui/webui_media_api.h"
#include "frontend/webui/webui_prefs.h"
#include "frontend/webui/webui_router.h"
#include "tests/webui_fakes.h"

#include <windows.h>

#include <gtest/gtest.h>

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using ce::frontend::agent::AgentFrame;
using ce::frontend::agent::AgentLink;
using ce::frontend::agent::AgentOp;
using ce::frontend::agent::AgentStatus;
using ce::frontend::agent::MakeAgentPendingReply;
using ce::frontend::agent::MakeAgentRefusal;
using ce::frontend::webui::AssetBundle;
using ce::frontend::webui::HttpRequest;
using ce::frontend::webui::HttpResponse;
using ce::frontend::webui::JsonLimits;
using ce::frontend::webui::JsonValue;
using ce::frontend::webui::MemoryPreferencesStore;
using ce::frontend::webui::ParseJson;
using ce::frontend::webui::RouteContext;
using ce::frontend::webui::RouteOutcome;
using ce::frontend::webui::WebUiMediaRoutes;
using ce::frontend::webui::WebUiRouter;
using ce::frontend::webui::media_api::kMaxRangeBytes;
using ce::frontend::webui::media_api::kMaxSegmentBytes;
using ce::frontend::webui::media_api::kMaxSegmentCount;
using ce::frontend::webui::media_api::kMaxSegmentSpanMs;
using ce::frontend::webui::testing::FakeRuntime;

// The two paths as a page names them: the contract's path without the session prefix, without the leading '/'.
constexpr const char* kMediaRoute = "api/v1/library/media";
constexpr const char* kSegmentRoute = "api/v1/library/segment";

std::string Utf8(const std::filesystem::path& path) {
    std::string text;
    EXPECT_TRUE(ce::frontend::agent::WideToUtf8(path.wstring(), text));
    return text;
}

HttpRequest Request(std::string method, const std::string& path, std::string query = {}, std::string range = {}) {
    HttpRequest request;
    request.method = std::move(method);
    request.path = path;
    request.target = path;
    request.query = std::move(query);
    request.version = "HTTP/1.1";
    if (!range.empty())
        request.headers.push_back({"Range", std::move(range)});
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
    return member ? member->text : std::string();
}

// The agent as these routes read it: the two ops it asks, and the one capability the native path needs - a handle the
// test's own process may read. `native_file` is the file the fake opens when the route duplicates the handle the open
// answered, so a range read is a real read of a real file and no path ever crosses a process boundary.
class MediaAgent final : public AgentLink {
public:
    AgentFrame Call(const AgentFrame& request) override {
        requests.push_back(request);
        if (request.op == AgentOp::OpenForRead) {
            if (open_status != AgentStatus::Ok)
                return MakeAgentRefusal(ce::frontend::agent::HeaderOf(request), open_status, open_sentence);
            AgentFrame reply;
            reply.request_id = request.request_id;
            reply.op = request.op;
            reply.status = AgentStatus::Ok;
            reply.fields = {handle_value, 0};
            reply.strings = {request.strings.empty() ? std::string() : request.strings.front(), open_content_type};
            return reply;
        }
        if (request.op == AgentOp::MediaSegment) {
            if (segment_status != AgentStatus::Ok)
                return MakeAgentRefusal(ce::frontend::agent::HeaderOf(request), segment_status, segment_sentence,
                                        segment_refusal_code);
            AgentFrame reply;
            reply.request_id = request.request_id;
            reply.op = request.op;
            reply.status = AgentStatus::Ok;
            reply.fields = {segment_bytes, segment_sealed ? 1 : 0};
            reply.strings = {"the source", segment_file};
            return reply;
        }
        return MakeAgentPendingReply(request);
    }

    HANDLE DuplicateFileHandle(int64_t value) override {
        ++duplicates;
        if (value != handle_value || native_file.empty())
            return nullptr;
        return CreateFileW(native_file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    }

    const AgentFrame* LastRequest(AgentOp op) const {
        for (auto it = requests.rbegin(); it != requests.rend(); ++it) {
            if (it->op == op)
                return &*it;
        }
        return nullptr;
    }

    std::vector<AgentFrame> requests;
    std::wstring native_file;
    int64_t handle_value = 7;
    std::string open_content_type = "video/mp4";
    AgentStatus open_status = AgentStatus::Ok;
    std::string open_sentence;
    std::string segment_file;
    int64_t segment_bytes = 0;
    bool segment_sealed = true;
    AgentStatus segment_status = AgentStatus::Ok;
    ce::frontend::agent::AgentRefusalCode segment_refusal_code = ce::frontend::agent::AgentRefusalCode::None;
    std::string segment_sentence;
    int duplicates = 0;
};

// A temporary folder per test, so nothing is written into the tree and two rows cannot read each other's file.
class WebUiMediaRoutesTest : public ::testing::Test {
protected:
    // The folder is named before the routes are built, because it is also the segment cache the route confines its
    // reads to: every segment a row writes lies inside it, and a row that wants a file outside it uses outside_.
    static std::filesystem::path TestFolder(const char* suffix) {
        const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
        return std::filesystem::temp_directory_path() / ("webui_media_routes." + std::to_string(GetCurrentProcessId()) +
                                                         "." + info->name() + suffix);
    }

    void SetUp() override {
        std::error_code ignored;
        std::filesystem::remove_all(base_, ignored);
        std::filesystem::remove_all(outside_, ignored);
        ASSERT_TRUE(std::filesystem::create_directories(base_));
        ASSERT_TRUE(std::filesystem::create_directories(outside_));
        runtime.agent = &agent;
    }

    void TearDown() override {
        std::error_code ignored;
        std::filesystem::remove_all(base_, ignored);
        std::filesystem::remove_all(outside_, ignored);
    }

    // A file with a recognizable pattern: byte N is N & 0xFF, so a range's answer says which bytes it carries.
    std::filesystem::path MakePatternFile(const std::string& name, size_t size) {
        const std::filesystem::path path = base_ / name;
        std::string bytes(size, '\0');
        for (size_t index = 0; index < size; ++index)
            bytes[index] = static_cast<char>(index & 0xFF);
        WriteFileBytes(path, bytes);
        return path;
    }

    // A file whose length is set without storing the bytes: the only way to hand the range bound a file too large to
    // write, so the bound is tested rather than the disk.
    std::filesystem::path MakeSparseFile(const std::string& name, uint64_t size) {
        const std::filesystem::path path = base_ / name;
        const HANDLE file =
            CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        EXPECT_NE(file, INVALID_HANDLE_VALUE);
        LARGE_INTEGER end = {};
        end.QuadPart = static_cast<LONGLONG>(size);
        EXPECT_TRUE(SetFilePointerEx(file, end, nullptr, FILE_BEGIN) != FALSE);
        EXPECT_TRUE(SetEndOfFile(file) != FALSE);
        CloseHandle(file);
        return path;
    }

    std::filesystem::path WriteFileBytes(const std::filesystem::path& path, std::string_view bytes) {
        const HANDLE file =
            CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        EXPECT_NE(file, INVALID_HANDLE_VALUE);
        DWORD written = 0;
        EXPECT_TRUE(WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) != FALSE);
        CloseHandle(file);
        EXPECT_EQ(static_cast<size_t>(written), bytes.size());
        return path;
    }

    HttpResponse Exchange(const HttpRequest& request) {
        HttpResponse response;
        EXPECT_TRUE(routes.Handle(request, request.path, response));
        return response;
    }

    // Points the fake at a native container of `size` bytes and asks for `query`.
    HttpResponse Media(std::string query, std::string range = {}) {
        return Exchange(Request("GET", kMediaRoute, std::move(query), std::move(range)));
    }

    std::filesystem::path base_ = TestFolder("");
    std::filesystem::path outside_ = TestFolder(".outside");
    FakeRuntime runtime;
    MediaAgent agent;
    std::vector<std::pair<int32_t, std::string>> lines;
    WebUiMediaRoutes routes{runtime, base_.wstring(),
                            [this](int32_t level, const std::string& line) { lines.emplace_back(level, line); }};
};

std::string Query(const std::string& value) {
    return "path=" + ce::frontend::webui::PercentEncodePath(value);
}

// The body of a 206 is the range that was asked for and nothing else, and the headers say where it sits. Revert: a
// route that ignored `Range` would answer 200 with the whole file, and both numbers below would move.
TEST_F(WebUiMediaRoutesTest, A206CarriesExactlyTheBytesTheRangeNamed) {
    const std::filesystem::path file = MakePatternFile("capture.mp4", 100);
    agent.native_file = file.wstring();
    const HttpResponse response = Media(Query(Utf8(file)), "bytes=10-19");

    EXPECT_EQ(response.status, 206);
    ASSERT_EQ(response.body.size(), 10u);
    EXPECT_EQ(static_cast<unsigned char>(response.body.front()), 10);
    EXPECT_EQ(static_cast<unsigned char>(response.body.back()), 19);
    EXPECT_EQ(response.GetHeader("Content-Range"), "bytes 10-19/100");
    EXPECT_EQ(response.GetHeader("Accept-Ranges"), "bytes");
    EXPECT_EQ(response.GetHeader("Content-Type"), "video/mp4");
    EXPECT_EQ(agent.duplicates, 1) << "the read is the handle the agent leased, not a second open of the path";
}

// A browser asks `bytes=0-` for a recording that is longer than one answer: the route answers its first piece and the
// Content-Range says where the next one starts. Revert: without the cap the body would be the whole sparse file.
TEST_F(WebUiMediaRoutesTest, ARangeWiderThanOneAnswerIsCutAndSaysWhereToContinue) {
    const uint64_t size = kMaxRangeBytes + 4096;
    const std::filesystem::path file = MakeSparseFile("long.mp4", size);
    agent.native_file = file.wstring();
    const HttpResponse response = Media(Query(Utf8(file)), "bytes=0-");

    EXPECT_EQ(response.status, 206);
    EXPECT_EQ(response.body.size(), kMaxRangeBytes);
    EXPECT_EQ(response.GetHeader("Content-Range"),
              "bytes 0-" + std::to_string(kMaxRangeBytes - 1) + "/" + std::to_string(size));
}

// Without a Range header the request asks from the first byte, and the answer is still a 206: this address has no
// whole-file answer, so a page always learns where to continue.
TEST_F(WebUiMediaRoutesTest, ARequestWithoutARangeHeaderStartsAtTheFirstByte) {
    const std::filesystem::path file = MakePatternFile("plain.mov", 10);
    agent.native_file = file.wstring();
    agent.open_content_type = "video/quicktime";
    const HttpResponse response = Media(Query(Utf8(file)));

    EXPECT_EQ(response.status, 206);
    EXPECT_EQ(response.body.size(), 10u);
    EXPECT_EQ(response.GetHeader("Content-Range"), "bytes 0-9/10");
    EXPECT_EQ(response.GetHeader("Content-Type"), "video/quicktime") << "the container the agent opened";
}

// `bytes=-n` is the tail of the file, which is what a browser asks for when it wants the moov atom of a faststart file.
TEST_F(WebUiMediaRoutesTest, ASuffixRangeIsTheTailOfTheFile) {
    const std::filesystem::path file = MakePatternFile("tail.mp4", 100);
    agent.native_file = file.wstring();
    const HttpResponse response = Media(Query(Utf8(file)), "bytes=-20");

    EXPECT_EQ(response.status, 206);
    EXPECT_EQ(response.GetHeader("Content-Range"), "bytes 80-99/100");
    ASSERT_EQ(response.body.size(), 20u);
    EXPECT_EQ(static_cast<unsigned char>(response.body.front()), 80);
}

// A range past the end is a 416 that names the file's length, with the `bytes */<size>` Content-Range RFC 9110 asks a
// 416 to carry. Revert: answering 200 with an empty body would leave the page with nothing to correct itself with.
TEST_F(WebUiMediaRoutesTest, ARangePastTheEndIsRefusedWithTheFilesLength) {
    const std::filesystem::path file = MakePatternFile("short.mp4", 100);
    agent.native_file = file.wstring();
    const HttpResponse response = Media(Query(Utf8(file)), "bytes=200-300");

    EXPECT_EQ(response.status, 416);
    EXPECT_EQ(response.GetHeader("Content-Range"), "bytes */100");
    const JsonValue document = ParseBody(response);
    EXPECT_EQ(TextOf(document, "error"), "range_not_satisfiable");
    EXPECT_NE(TextOf(document, "message").find("100"), std::string::npos) << "the sentence names the length";
}

// The header forms this address cannot read are its own refusal, not an empty answer: another unit, two ranges, a last
// byte before the first, and no number at all.
TEST_F(WebUiMediaRoutesTest, AHeaderThisAddressCannotReadIsAnInvalidRange) {
    const std::filesystem::path file = MakePatternFile("bad.mp4", 100);
    agent.native_file = file.wstring();
    for (const char* range : {"items=0-1", "bytes=0-1,5-6", "bytes=9-2", "bytes=abc", "bytes="}) {
        const HttpResponse response = Media(Query(Utf8(file)), range);
        EXPECT_EQ(response.status, 416) << range;
        const JsonValue document = ParseBody(response);
        EXPECT_EQ(TextOf(document, "error"), "invalid_range") << range;
        EXPECT_EQ(response.GetHeader("Content-Range"), "bytes */100") << range;
    }
}

// The page plays two containers natively, so a third is refused rather than half-served: a container the browser cannot
// demux is a file the page must open in the person's own player.
TEST_F(WebUiMediaRoutesTest, AContainerThisAddressDoesNotPlayIsRefused) {
    const std::filesystem::path file = MakePatternFile("clip.mkv", 100);
    agent.native_file = file.wstring();
    agent.open_content_type = "video/x-matroska";
    const HttpResponse response = Media(Query(Utf8(file)), "bytes=0-9");

    EXPECT_EQ(response.status, 415);
    EXPECT_EQ(TextOf(ParseBody(response), "error"), "unsupported_media_type");
    EXPECT_EQ(agent.duplicates, 0) << "a container this address does not play is never read";
}

// No agent is a state, not a failure: the answer is the seam's own sentence and a code a page can word.
TEST_F(WebUiMediaRoutesTest, AMediaRequestWithoutAnAgentAnswersNoAgent) {
    runtime.agent = nullptr;
    const HttpResponse response = Media(Query("D:\\captures\\clip.mp4"), "bytes=0-9");

    EXPECT_EQ(response.status, 503);
    EXPECT_EQ(TextOf(ParseBody(response), "error"), "no_agent");
    EXPECT_EQ(agent.requests.size(), 0u);
}

// A file the agent could not open is the route's own sentence, and no part of the path travels into it: an elevated
// tray's answer must not become a file name in a page's error box.
TEST_F(WebUiMediaRoutesTest, AnOpenTheAgentRefusesNamesNoPath) {
    const std::filesystem::path file = MakePatternFile("secret.mp4", 100);
    agent.open_status = AgentStatus::Refused;
    agent.open_sentence = "The path is not inside one of the folders the settings name.";
    const HttpResponse response = Media(Query(Utf8(file)), "bytes=0-9");

    EXPECT_EQ(response.status, 404);
    const JsonValue document = ParseBody(response);
    EXPECT_EQ(TextOf(document, "error"), "media_unavailable");
    const std::string message = TextOf(document, "message");
    EXPECT_EQ(message.find(file.filename().string()), std::string::npos) << message << ": no file name in the answer";
    EXPECT_EQ(message.find("captures"), std::string::npos) << message;
    EXPECT_EQ(agent.duplicates, 0);
}

// A request without a path cannot be answered: the reason is the parameter the page forgot, before the agent is asked.
TEST_F(WebUiMediaRoutesTest, APathlessRequestIsRefusedWithoutAskingTheAgent) {
    for (const char* query : {"", "path=", "range=0-9"}) {
        const HttpResponse response = Media(query, "bytes=0-9");
        EXPECT_EQ(response.status, 400) << query;
        EXPECT_EQ(TextOf(ParseBody(response), "error"), "invalid_path") << query;
    }
    EXPECT_EQ(agent.requests.size(), 0u);
}

// The segment address answers the bytes the agent wrote, under the op's own index and sealed flag.
TEST_F(WebUiMediaRoutesTest, ASegmentAnswersTheBytesTheAgentWrote) {
    const std::filesystem::path segment = WriteFileBytes(base_ / "seg.m4s", "moof-mdat");
    agent.segment_file = Utf8(segment);
    agent.segment_bytes = 9;
    agent.segment_sealed = true;
    const HttpResponse response =
        Exchange(Request("GET", kSegmentRoute, "path=D%3A%5Cclip.mp4&start=0&end=4000&index=0&count=4"));

    EXPECT_EQ(response.status, 200);
    EXPECT_EQ(response.GetHeader("Content-Type"), "video/mp4");
    EXPECT_EQ(response.GetHeader("X-CE-Segment-Index"), "0");
    EXPECT_EQ(response.GetHeader("X-CE-Segment-Sealed"), "1");
    EXPECT_EQ(response.body, "moof-mdat");
}

// The four numbers the page sends are the op's four fields, in the op's order, with the path as its one string. Revert:
// a route that sent them in another order, or counted fields differently, would answer a range nobody asked for.
TEST_F(WebUiMediaRoutesTest, ASegmentRequestCarriesTheOpsOwnFourFields) {
    const std::filesystem::path segment = WriteFileBytes(base_ / "fields.m4s", "abcd");
    agent.segment_file = Utf8(segment);
    agent.segment_bytes = 4;
    const std::string path = "D:\\captures\\clip.mp4";
    const HttpResponse response = Exchange(
        Request("GET", kSegmentRoute,
                "path=" + ce::frontend::webui::PercentEncodePath(path) + "&start=1000&end=3000&index=2&count=3"));
    EXPECT_EQ(response.status, 200);

    const AgentFrame* request = agent.LastRequest(AgentOp::MediaSegment);
    ASSERT_NE(request, nullptr);
    EXPECT_EQ(request->fields, (std::vector<int64_t>{1000, 3000, 2, 3}));
    ASSERT_EQ(request->strings.size(), 1u);
    EXPECT_EQ(request->strings.front(), path);
    EXPECT_GT(request->request_id, 0u) << "every request carries an id of its own";
}

// The audio selection is the op's field 4, passed through unchanged, and a request without it stays the four-field request
// this op accepted before the field existed - which is what keeps an older page's answer the same.
TEST_F(WebUiMediaRoutesTest, ASegmentRequestCarriesTheAudioSelectionItWasGiven) {
    const std::filesystem::path segment = WriteFileBytes(base_ / "audio.m4s", "abcd");
    agent.segment_file = Utf8(segment);
    agent.segment_bytes = 4;
    const std::string base =
        "path=" + ce::frontend::webui::PercentEncodePath("D:\\clip.mp4") + "&start=0&end=4000&index=1&count=1";
    for (const auto& pair : {std::pair<std::string, int64_t>{"&audio=-2", -2}, {"&audio=-1", -1}, {"&audio=3", 3},
                             {"&audio=0", 0}}) {
        const HttpResponse response = Exchange(Request("GET", kSegmentRoute, base + pair.first));
        EXPECT_EQ(response.status, 200) << pair.first;
        const AgentFrame* request = agent.LastRequest(AgentOp::MediaSegment);
        ASSERT_NE(request, nullptr);
        ASSERT_EQ(request->fields.size(), 5u) << pair.first;
        EXPECT_EQ(request->fields[4], pair.second) << pair.first;
        EXPECT_EQ(request->fields[0], 0);
        EXPECT_EQ(request->fields[1], 4000);
        EXPECT_EQ(request->fields[2], 1);
        EXPECT_EQ(request->fields[3], 1);
    }
    // No parameter at all: the four fields and nothing more, which the agent answers with the file's own audio.
    const HttpResponse response = Exchange(Request("GET", kSegmentRoute, base));
    EXPECT_EQ(response.status, 200);
    const AgentFrame* request = agent.LastRequest(AgentOp::MediaSegment);
    ASSERT_NE(request, nullptr);
    EXPECT_EQ(request->fields, (std::vector<int64_t>{0, 4000, 1, 1}));
}

// An audio selection this route cannot make sense of is refused here, with its own sentence: -1, -2 and a track's number
// are the whole vocabulary, and everything else is a page that built its query wrongly.
TEST_F(WebUiMediaRoutesTest, AnAudioSelectionThisRouteCannotTakeIsRefused) {
    const std::string base = "path=D%3A%5Cclip.mp4&start=0&end=4000&index=1&count=1";
    for (const char* value : {"&audio=-3", "&audio=abc", "&audio=1.5", "&audio=", "&audio=+2", "&audio=99999999999999999999"}) {
        const HttpResponse response = Exchange(Request("GET", kSegmentRoute, base + value));
        EXPECT_EQ(response.status, 400) << value;
        EXPECT_EQ(TextOf(ParseBody(response), "error"), "invalid_segment") << value;
        EXPECT_NE(TextOf(ParseBody(response), "message").find("The audio is -1"), std::string::npos) << value;
        EXPECT_EQ(agent.LastRequest(AgentOp::MediaSegment), nullptr) << "a refused request reached the agent: " << value;
    }
}

// A build without a media segmenter answers the op's own "not implemented" sentence as a 501, which is the fallback the
// plan names: the page then opens the file in the person's own player.
TEST_F(WebUiMediaRoutesTest, ABuildWithoutASegmenterIsANotImplementedAnswer) {
    agent.segment_status = AgentStatus::NotImplementedInThisBuild;
    agent.segment_sentence = "Reading a media segment as the desktop user is not implemented in this build.";
    const HttpResponse response =
        Exchange(Request("GET", kSegmentRoute, "path=D%3A%5Cclip.mp4&start=0&end=4000&index=0&count=1"));

    EXPECT_EQ(response.status, 501);
    const JsonValue document = ParseBody(response);
    EXPECT_EQ(TextOf(document, "error"), "not_implemented");
    EXPECT_EQ(TextOf(document, "message"), agent.segment_sentence) << "the op's own words, not a second sentence";
}

// The agent's refusal is its own sentence, in a status a page can tell from a wire mismatch.
TEST_F(WebUiMediaRoutesTest, ASegmentTheAgentRefusesIsItsOwnSentence) {
    agent.segment_status = AgentStatus::Refused;
    agent.segment_sentence = "The range ends past the recording, so there is nothing to send.";
    const HttpResponse response =
        Exchange(Request("GET", kSegmentRoute, "path=D%3A%5Cclip.mp4&start=0&end=4000&index=1&count=1"));

    EXPECT_EQ(response.status, 422);
    const JsonValue document = ParseBody(response);
    EXPECT_EQ(TextOf(document, "error"), "segment_refused");
    EXPECT_EQ(TextOf(document, "message"), agent.segment_sentence);
}

// A refusal carrying AgentRefusalCode::SegmentTooLarge becomes error "segment_too_large" so the player knows to split
// into smaller pieces instead of retrying fatal refusals.
TEST_F(WebUiMediaRoutesTest, AnOversizedSegmentRefusalCarriesSegmentTooLargeCode) {
    agent.segment_status = AgentStatus::Refused;
    agent.segment_refusal_code = ce::frontend::agent::AgentRefusalCode::SegmentTooLarge;
    agent.segment_sentence = "One segment carries at most 134217728 bytes, so split the range into more segments.";
    const HttpResponse response =
        Exchange(Request("GET", kSegmentRoute, "path=D%3A%5Cclip.mp4&start=0&end=4000&index=1&count=1"));

    EXPECT_EQ(response.status, 422);
    const JsonValue document = ParseBody(response);
    EXPECT_EQ(TextOf(document, "error"), "segment_too_large");
    EXPECT_EQ(TextOf(document, "message"), agent.segment_sentence);
}

// A file that does not match the reply that promised it is never streamed: the length is checked here, where a route
// can refuse, rather than in the page, where it would become a decoder error.
TEST_F(WebUiMediaRoutesTest, ASegmentFileThatDoesNotMatchTheReplyIsNotStreamed) {
    const std::filesystem::path segment = WriteFileBytes(base_ / "short.m4s", "abc");
    agent.segment_file = Utf8(segment);
    agent.segment_bytes = 9;  // the reply promises nine bytes, the file holds three
    const HttpResponse response =
        Exchange(Request("GET", kSegmentRoute, "path=D%3A%5Cclip.mp4&start=0&end=4000&index=1&count=1"));

    EXPECT_EQ(response.status, 502);
    EXPECT_EQ(TextOf(ParseBody(response), "error"), "segment_failed");
    EXPECT_TRUE(response.body.find("abc") == std::string::npos) << "the bytes never reach the answer";

    agent.segment_bytes = 3;
    agent.segment_file = Utf8(base_ / "missing.m4s");
    const HttpResponse missing =
        Exchange(Request("GET", kSegmentRoute, "path=D%3A%5Cclip.mp4&start=0&end=4000&index=1&count=1"));
    EXPECT_EQ(missing.status, 502) << "a file the agent did not leave behind is a failure, not an empty segment";
}

// The route reads a segment with its own token, which may be an administrator's, so the file the agent names must be
// inside the segment cache this process computes: a reply naming any other file is refused and its bytes never reach
// the answer. Revert: a route that opened the reply's path as it stands would answer 200 with the outside file.
TEST_F(WebUiMediaRoutesTest, ASegmentOutsideTheCacheIsNeverRead) {
    const std::filesystem::path secret = WriteFileBytes(outside_ / "secret.m4s", "top-secret");
    agent.segment_file = Utf8(secret);
    agent.segment_bytes = 10;
    const HttpResponse response =
        Exchange(Request("GET", kSegmentRoute, "path=D%3A%5Cclip.mp4&start=0&end=4000&index=1&count=1"));

    EXPECT_EQ(response.status, 502);
    EXPECT_EQ(TextOf(ParseBody(response), "error"), "segment_failed");
    EXPECT_EQ(response.body.find("top-secret"), std::string::npos);
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_EQ(lines.front().first, 2);
    EXPECT_NE(lines.front().second.find("[WebUI.Media] segment read refused: outside_cache"), std::string::npos);
    EXPECT_EQ(lines.front().second.find("secret"), std::string::npos) << "the line names the reason, never the path";

    // The same answer again is the same event: the gate folds it rather than writing a line per request.
    (void)Exchange(Request("GET", kSegmentRoute, "path=D%3A%5Cclip.mp4&start=0&end=4000&index=1&count=1"));
    EXPECT_EQ(lines.size(), 1u);
}

// A link inside the cache folder is resolved before the check, so a junction planted there (which needs no privilege)
// cannot make an outside file look like a cache entry, and neither can a hard link, whose final name is the planted
// one: a cache entry is a file with exactly one link. Revert either half and its read answers 200.
TEST_F(WebUiMediaRoutesTest, ALinkInsideTheCacheCannotNameAnOutsideFile) {
    const std::filesystem::path secret = WriteFileBytes(outside_ / "secret.m4s", "top-secret");
    const std::filesystem::path junction = base_ / "junction";
    // mklink /J is the unprivileged way to make a directory junction, and the row needs a real one.
    const std::wstring command = L"mklink /J \"" + junction.wstring() + L"\" \"" + outside_.wstring() +
                                 L"\" >nul";
    ASSERT_EQ(_wsystem(command.c_str()), 0);
    ASSERT_TRUE(std::filesystem::exists(junction / "secret.m4s"));
    agent.segment_file = Utf8(junction / "secret.m4s");
    agent.segment_bytes = 10;
    HttpResponse response =
        Exchange(Request("GET", kSegmentRoute, "path=D%3A%5Cclip.mp4&start=0&end=4000&index=1&count=1"));
    EXPECT_EQ(response.status, 502) << "a junction out of the cache";
    EXPECT_EQ(response.body.find("top-secret"), std::string::npos);

    const std::filesystem::path hard = base_ / "hard.m4s";
    ASSERT_TRUE(CreateHardLinkW(hard.c_str(), secret.c_str(), nullptr) != FALSE);
    agent.segment_file = Utf8(hard);
    response = Exchange(Request("GET", kSegmentRoute, "path=D%3A%5Cclip.mp4&start=0&end=4000&index=1&count=1"));
    EXPECT_EQ(response.status, 502) << "a hard link to an outside file";
    EXPECT_EQ(response.body.find("top-secret"), std::string::npos);

    // A reparse point pointing to a valid file inside the cache is still refused because ReadAgentCacheFile opens
    // with FILE_FLAG_OPEN_REPARSE_POINT and rejects FILE_ATTRIBUTE_REPARSE_POINT without traversing the leaf.
    std::error_code ignored;
    const std::filesystem::path valid_inside = WriteFileBytes(base_ / "real.m4s", "inside-ok!");
    const std::filesystem::path file_link = base_ / "symlink.m4s";
    if (CreateSymbolicLinkW(file_link.c_str(), valid_inside.c_str(), SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE) !=
        FALSE) {
        agent.segment_file = Utf8(file_link);
        agent.segment_bytes = 10;
        response = Exchange(Request("GET", kSegmentRoute, "path=D%3A%5Cclip.mp4&start=0&end=4000&index=1&count=1"));
        EXPECT_EQ(response.status, 502) << "a file symlink inside the cache must be refused without traversal";
        EXPECT_EQ(response.body.find("inside-ok!"), std::string::npos);
        std::filesystem::remove(file_link, ignored);
    }

    // Passing a directory junction directly as the segment path is also refused as outside/unopenable.
    agent.segment_file = Utf8(junction);
    agent.segment_bytes = 10;
    response = Exchange(Request("GET", kSegmentRoute, "path=D%3A%5Cclip.mp4&start=0&end=4000&index=1&count=1"));
    EXPECT_EQ(response.status, 502) << "a directory junction named directly as a segment";

    std::filesystem::remove(junction, ignored);
}

// Every bound the request has is refused here, before the agent is asked: the page can then say which number it got
// wrong instead of showing an empty player.
TEST_F(WebUiMediaRoutesTest, ASegmentRequestOutsideItsBoundsIsRefused) {
    const std::string base = "path=D%3A%5Cclip.mp4";
    const std::vector<std::string> queries = {
        base + "&start=0&end=4000&index=0",          // no count
        base + "&start=0&end=4000&count=1&index=2",  // index past count
        base + "&start=0&end=4000&count=0&index=0",  // no segments at all
        base + "&start=0&end=4000&count=" + std::to_string(kMaxSegmentCount + 1) + "&index=0",
        base + "&start=4000&end=4000&count=1&index=0",                                        // an empty range
        base + "&start=0&end=" + std::to_string(2 * kMaxSegmentSpanMs) + "&count=1&index=1",  // one slice too long
        base + "&start=-1&end=10&count=1&index=0",                                            // a negative number
        base + "&start=0&end=10&count=1&index=x",                                             // not a number
    };
    for (const std::string& query : queries) {
        const HttpResponse response = Exchange(Request("GET", kSegmentRoute, query));
        EXPECT_EQ(response.status, 400) << query;
        EXPECT_EQ(TextOf(ParseBody(response), "error"), "invalid_segment") << query;
    }
    EXPECT_EQ(agent.requests.size(), 0u) << "no refusal was the agent's to make";
}

// One range per request means one read: the size the answer promises is the size it sends, so a page's buffer and its
// Content-Length cannot disagree. This is also the row that pins kMaxSegmentBytes as a bound on the reply.
TEST_F(WebUiMediaRoutesTest, ASegmentLongerThanTheBoundIsUnreadable) {
    const std::filesystem::path segment = WriteFileBytes(base_ / "huge.m4s", "abcd");
    agent.segment_file = Utf8(segment);
    agent.segment_bytes = static_cast<int64_t>(kMaxSegmentBytes) + 1;
    const HttpResponse response =
        Exchange(Request("GET", kSegmentRoute, "path=D%3A%5Cclip.mp4&start=0&end=4000&index=1&count=1"));

    EXPECT_EQ(response.status, 502);
    EXPECT_EQ(TextOf(ParseBody(response), "error"), "segment_unreadable");
}

TEST_F(WebUiMediaRoutesTest, AWrongMethodAnswersTheUniformRefusal) {
    const std::filesystem::path file = MakePatternFile("method.mp4", 10);
    for (const char* method : {"POST", "PUT", "DELETE"}) {
        for (const char* route : {kMediaRoute, kSegmentRoute}) {
            const HttpResponse response = Exchange(Request(method, route, Query(Utf8(file))));
            EXPECT_EQ(response.status, 405) << method << " " << route;
            EXPECT_EQ(TextOf(ParseBody(response), "error"), "method_not_allowed") << method << " " << route;
        }
    }
    EXPECT_EQ(agent.requests.size(), 0u);
}

TEST_F(WebUiMediaRoutesTest, AnAddressOutsideTheLibraryNamespaceIsNotOurs) {
    HttpResponse response;
    for (const char* path : {"api/v1/status", "api/v1/library", "api/v1/library/media/extra", "api/v1/games"}) {
        EXPECT_FALSE(routes.Handle(Request("GET", path), path, response)) << path;
    }
    EXPECT_EQ(response.status, 200) << "an unhandled path leaves the answer to the router";
}

// The wiring the router owns: both serve paths reach the routes, and an unknown one still answers its own 404. The two
// addresses sit beside the Games page's without shadowing it.
TEST_F(WebUiMediaRoutesTest, TheRouterServesBothServePaths) {
    const std::filesystem::path file = MakePatternFile("routed.mp4", 32);
    agent.native_file = file.wstring();
    const std::filesystem::path segment = WriteFileBytes(base_ / "routed.m4s", "moof");
    agent.segment_file = Utf8(segment);
    agent.segment_bytes = 4;

    MemoryPreferencesStore preferences;
    AssetBundle assets;
    std::string error;
    ASSERT_TRUE(assets.Parse(ce::frontend::webui::testing::PackBundleForTest({{"index.html", "<html></html>"}}), error))
        << error;
    WebUiRouter router(runtime, assets, preferences);
    RouteContext context;
    context.api_version = "2.3";

    HttpResponse media;
    EXPECT_EQ(router.Handle(Request("GET", kMediaRoute, Query(Utf8(file)), "bytes=0-3"), context, media),
              RouteOutcome::Handled);
    EXPECT_EQ(media.status, 206);
    EXPECT_EQ(media.body, std::string("\0\1\2\3", 4));

    HttpResponse served;
    EXPECT_EQ(router.Handle(Request("GET", kSegmentRoute, "path=D%3A%5Cclip.mp4&start=0&end=4000&index=0&count=1"),
                            context, served),
              RouteOutcome::Handled);
    // The router builds the route over the account's real segment cache, and the row's file lies under %TEMP%: the
    // segment route answering at all is the routing, and its refusal is the confinement holding for the default root.
    EXPECT_EQ(served.status, 502);
    EXPECT_EQ(TextOf(ParseBody(served), "error"), "segment_failed");
    EXPECT_EQ(served.body.find("moof"), std::string::npos);

    HttpResponse unknown;
    EXPECT_EQ(router.Handle(Request("GET", "api/v1/library/nonsense"), context, unknown), RouteOutcome::Handled);
    EXPECT_EQ(unknown.status, 404);
}

}  // namespace
