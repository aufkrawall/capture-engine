// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The Benchmarks page's two serve paths (frontend/webui/webui_benchmarks_routes.cpp): the reports the settings'
// benchmarks folder holds, paged out of the desktop-user agent's folder listing, and one report's bytes over the handle
// the agent leased. No socket, no agent process and no benchmark folder of the machine: the in-memory facade answers,
// and the fake link opens a file this test wrote into its own temporary folder.
#include "frontend/webui/webui_benchmarks_routes.h"

#include "frontend/agent/agent_link.h"
#include "frontend/agent/agent_paths.h"
#include "frontend/agent/agent_protocol.h"
#include "frontend/webui/webui_benchmarks_api.h"
#include "frontend/webui/webui_json.h"
#include "frontend/webui/webui_prefs.h"
#include "frontend/webui/webui_router.h"
#include "tests/webui_fakes.h"

#include <windows.h>

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "source_fragment_reader.h"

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
using ce::frontend::webui::JsonKind;
using ce::frontend::webui::JsonLimits;
using ce::frontend::webui::JsonValue;
using ce::frontend::webui::MemoryPreferencesStore;
using ce::frontend::webui::RouteContext;
using ce::frontend::webui::RouteOutcome;
using ce::frontend::webui::WebUiBenchmarksRoutes;
using ce::frontend::webui::WebUiRouter;
using ce::frontend::webui::testing::FakeRuntime;
using ce::frontend::webui::testing::PackBundleForTest;
namespace benchmarks_api = ce::frontend::webui::benchmarks_api;

constexpr const char* kWireHeaderPath = "frontend/webui/webui_benchmarks_api.h";
constexpr const char* kPagePath = "frontend/webui/assets/js/benchmarks.js";
constexpr const char* kShellPath = "frontend/webui/assets/js/boot.js";
constexpr const char* kIndexPath = "frontend/webui/assets/index.html";

constexpr const char* kListRoute = "api/v1/benchmarks";
constexpr const char* kReportRoute = "api/v1/benchmarks/report";
constexpr const char* kOpenRoute = "api/v1/benchmarks/open";

std::string ReadRepositoryFile(const char* relative) {
    return ce::test_source::ReadFile(std::filesystem::current_path() / relative);
}

HttpRequest Request(std::string method, std::string_view path, std::string query = {}) {
    HttpRequest request;
    request.method = std::move(method);
    request.path.assign(path);
    request.target = request.path;
    request.query = std::move(query);
    request.version = "HTTP/1.1";
    return request;
}

JsonValue ParseBody(const HttpResponse& response) {
    JsonValue value;
    const auto result = ce::frontend::webui::ParseJson(response.body, value, JsonLimits{});
    EXPECT_TRUE(result.ok()) << ce::frontend::webui::JsonParseErrorMessage(result.error) << ": " << response.body;
    return value;
}

std::string TextOf(const JsonValue& value, std::string_view name) {
    const JsonValue* member = value.Member(name);
    EXPECT_NE(member, nullptr) << "no member \"" << name << "\"";
    return member ? member->text : std::string();
}

std::string ErrorCode(const HttpResponse& response) {
    return TextOf(ParseBody(response), "error");
}

std::string ErrorMessage(const HttpResponse& response) {
    return TextOf(ParseBody(response), "message");
}

// The agent as these routes read it: one folder listing scripted page by page, and one open whose handle the test's own
// process may read. `pages[cursor]` is the page a request's cursor asks for, and `answer` replaces the whole script for
// a frame no body would build; nothing here touches the machine's own benchmarks folder.
class BenchmarksAgent final : public AgentLink {
public:
    AgentFrame Call(const AgentFrame& request) override {
        requests.push_back(request);
        if (answer)
            return answer(request);
        if (request.op == AgentOp::ListFolder) {
            if (list_status != AgentStatus::Ok)
                return MakeAgentRefusal(ce::frontend::agent::HeaderOf(request), list_status, list_sentence,
                                        list_code);
            const size_t page = request.fields.empty() ? 0 : static_cast<size_t>(request.fields[0]);
            if (page >= pages.size())
                return MakeAgentPendingReply(request);
            AgentFrame reply;
            reply.request_id = request.request_id;
            reply.op = request.op;
            reply.status = AgentStatus::Ok;
            const bool more = page + 1 < pages.size();
            reply.fields = {more ? static_cast<int64_t>(page + 1) : 0, static_cast<int64_t>(pages[page].size()),
                            more ? 1 : 0};
            reply.strings.push_back(folder);
            for (const std::string& record : pages[page])
                reply.strings.push_back(record);
            return reply;
        }
        if (request.op == AgentOp::OpenForRead) {
            if (open_status != AgentStatus::Ok)
                return MakeAgentRefusal(ce::frontend::agent::HeaderOf(request), open_status, open_sentence);
            AgentFrame reply;
            reply.request_id = request.request_id;
            reply.op = request.op;
            reply.status = AgentStatus::Ok;
            reply.fields = {handle_value, 0};
            reply.strings = {request.strings.empty() ? std::string() : request.strings.front(), "text/html"};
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

    // A script that answers every op itself, for the frames a body would never build: a promise its own strings do not
    // keep, or a cursor that never moves.
    std::function<AgentFrame(const AgentFrame&)> answer;
    std::vector<AgentFrame> requests;
    std::vector<std::vector<std::string>> pages;
    std::string folder = "C:\\Benchmarks";
    AgentStatus list_status = AgentStatus::Ok;
    std::string list_sentence;
    ce::frontend::agent::AgentRefusalCode list_code = ce::frontend::agent::AgentRefusalCode::None;
    std::wstring native_file;
    int64_t handle_value = 9;
    AgentStatus open_status = AgentStatus::Ok;
    std::string open_sentence;
    int duplicates = 0;
};

// A temporary folder per test, so nothing is written into the tree and two rows cannot read each other's file.
class WebUiBenchmarksRoutesTest : public ::testing::Test {
protected:
    void SetUp() override {
        const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
        base_ = std::filesystem::temp_directory_path() /
                ("webui_benchmarks_routes." + std::to_string(GetCurrentProcessId()) + "." + info->name());
        std::error_code ignored;
        std::filesystem::remove_all(base_, ignored);
        ASSERT_TRUE(std::filesystem::create_directories(base_));
        runtime.paths_known = true;
        runtime.settings_paths.benchmark_dir = Utf8(base_);
        // The folder the fake echoes is the folder the settings name: a real agent answers its own canonical folder, and
        // the route treats a reply that names a different one as a wire it cannot read.
        agent.folder = Utf8(base_);
        runtime.agent = &agent;
        routes = std::make_unique<WebUiBenchmarksRoutes>(runtime);
    }

    void TearDown() override {
        std::error_code ignored;
        std::filesystem::remove_all(base_, ignored);
    }

    static std::string Utf8(const std::filesystem::path& path) {
        std::string text;
        EXPECT_TRUE(ce::frontend::agent::WideToUtf8(path.wstring(), text));
        return text;
    }

    std::filesystem::path WriteFileBytes(const std::string& name, std::string_view bytes) {
        const std::filesystem::path path = base_ / name;
        const HANDLE file =
            CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        EXPECT_NE(file, INVALID_HANDLE_VALUE);
        DWORD written = 0;
        EXPECT_TRUE(WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) != FALSE);
        CloseHandle(file);
        EXPECT_EQ(static_cast<size_t>(written), bytes.size());
        return path;
    }

    // A file whose length is set without storing the bytes: the only way to hand the report bound a file too large to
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

    HttpResponse Exchange(const HttpRequest& request) {
        HttpResponse response;
        EXPECT_TRUE(routes->Handle(request, request.path, response));
        return response;
    }

    HttpResponse Get(std::string_view path, std::string query = {}) {
        return Exchange(Request("GET", path, std::move(query)));
    }

    std::filesystem::path base_;
    FakeRuntime runtime;
    BenchmarksAgent agent;
    std::unique_ptr<WebUiBenchmarksRoutes> routes;
};

// ---- the envelope --------------------------------------------------------------------------------------------

TEST_F(WebUiBenchmarksRoutesTest, EveryAddressAnswersOnlyItsOwnMethod) {
    agent.pages = {{"one.html|10|F|0"}};
    EXPECT_EQ(Exchange(Request("POST", kListRoute)).status, 405);
    EXPECT_EQ(ErrorCode(Exchange(Request("POST", kListRoute))), "method_not_allowed");
    EXPECT_EQ(Exchange(Request("POST", kReportRoute, "name=one.html")).status, 405);
    // A HEAD reads the listing like a GET and the serializer drops the body, as the camera route does.
    const HttpResponse head = Exchange(Request("HEAD", kListRoute));
    EXPECT_EQ(head.status, 200);
    EXPECT_EQ(agent.requests.size(), 1u) << "only the HEAD read the folder";
}

TEST_F(WebUiBenchmarksRoutesTest, AnAddressBesideThePageIsNotOurs) {
    HttpResponse response;
    EXPECT_FALSE(routes->Handle(Request("GET", "api/v1/benchmark"), "api/v1/benchmark", response));
    EXPECT_FALSE(routes->Handle(Request("GET", "api/v1/benchmarks/reports"), "api/v1/benchmarks/reports", response));
    EXPECT_FALSE(routes->Handle(Request("GET", "api/v1/library/media"), "api/v1/library/media", response));
}

TEST_F(WebUiBenchmarksRoutesTest, TheRouterServesTheBenchmarksPaths) {
    FakeRuntime runtime_with_agent;
    BenchmarksAgent scripted;
    scripted.pages = {{"one.html|10|F|0"}};
    runtime_with_agent.agent = &scripted;
    runtime_with_agent.paths_known = true;
    runtime_with_agent.settings_paths.benchmark_dir = "C:\\Benchmarks";
    MemoryPreferencesStore preferences;
    AssetBundle assets;
    std::string error;
    ASSERT_TRUE(assets.Parse(PackBundleForTest({{"index.html", "<html></html>"}}), error)) << error;
    WebUiRouter router(runtime_with_agent, assets, preferences);
    RouteContext context;
    context.api_version = "2.3";

    HttpResponse served;
    EXPECT_EQ(router.Handle(Request("GET", benchmarks_api::kListPath), context, served), RouteOutcome::Handled);
    EXPECT_EQ(served.status, 200);
    HttpResponse unknown;
    EXPECT_EQ(router.Handle(Request("GET", "/api/v1/benchmarksx"), context, unknown), RouteOutcome::Handled);
    EXPECT_EQ(unknown.status, 404);
}

// ---- the listing ---------------------------------------------------------------------------------------------

TEST_F(WebUiBenchmarksRoutesTest, TheListingCarriesTheReportsOfTheSettingsFolder) {
    agent.pages = {{"Game_2026-12-01_10-00-00.html|48123|F|0", "notes.txt|12|F|0", "Game_UPPER.HTML|77|F|0",
                    "folder.html|0|D|0", "other.html|1024|F|0"}};
    const HttpResponse response = Get(kListRoute);
    ASSERT_EQ(response.status, 200);
    ASSERT_EQ(response.GetHeader("Content-Type"), "application/json; charset=utf-8");
    const JsonValue body = ParseBody(response);
    const JsonValue* available = body.Member("available");
    ASSERT_NE(available, nullptr);
    EXPECT_TRUE(available->boolean);
    // The leaf of the folder the settings name, which is the temporary directory this row's fixture created: the answer
    // names the folder itself and never the path leading to it.
    EXPECT_EQ(TextOf(body, "folder"), base_.filename().string())
        << "the answer names the folder's own name, never the path";
    const JsonValue* truncated = body.Member("truncated");
    ASSERT_NE(truncated, nullptr);
    EXPECT_FALSE(truncated->boolean);

    // Three of the five entries are reports: the note is not one, and a folder whose name ends in .html is not a file.
    const JsonValue* reports = body.Member("reports");
    ASSERT_NE(reports, nullptr);
    ASSERT_EQ(reports->kind, JsonKind::Array);
    ASSERT_EQ(reports->items.size(), 3u);
    EXPECT_EQ(TextOf(reports->items[0], "name"), "Game_2026-12-01_10-00-00.html");
    const JsonValue* size = reports->items[0].Member("size");
    ASSERT_NE(size, nullptr);
    EXPECT_DOUBLE_EQ(size->number, 48123.0);
    EXPECT_EQ(TextOf(reports->items[1], "name"), "Game_UPPER.HTML") << "the extension is matched without case";
    EXPECT_EQ(TextOf(reports->items[2], "name"), "other.html");

    // The one request carried the folder the settings resolved, a page of the agent's own bound, and nothing else.
    ASSERT_EQ(agent.requests.size(), 1u);
    const AgentFrame& request = agent.requests.front();
    EXPECT_EQ(request.op, AgentOp::ListFolder);
    ASSERT_EQ(request.strings.size(), 1u);
    EXPECT_EQ(request.strings.front(), agent.folder);
    ASSERT_EQ(request.fields.size(), 2u);
    EXPECT_EQ(request.fields[0], 0);
    EXPECT_EQ(request.fields[1], benchmarks_api::kFolderPageEntries);
}

TEST_F(WebUiBenchmarksRoutesTest, TheListingPagesUntilTheFolderEnds) {
    agent.pages = {{"a.html|1|F|0"}, {"b.html|2|F|0", "c.html|3|F|0"}};
    const HttpResponse response = Get(kListRoute);
    ASSERT_EQ(response.status, 200);
    const JsonValue body = ParseBody(response);
    const JsonValue* reports = body.Member("reports");
    ASSERT_NE(reports, nullptr);
    ASSERT_EQ(reports->items.size(), 3u);
    EXPECT_EQ(TextOf(reports->items[2], "name"), "c.html");
    // Two requests, and the second one continued from the cursor the first page answered.
    ASSERT_EQ(agent.requests.size(), 2u);
    EXPECT_EQ(agent.requests[0].fields[0], 0);
    EXPECT_EQ(agent.requests[1].fields[0], 1);
    const JsonValue* truncated = body.Member("truncated");
    ASSERT_NE(truncated, nullptr);
    EXPECT_FALSE(truncated->boolean);
}

TEST_F(WebUiBenchmarksRoutesTest, AStuckCursorEndsTheListing) {
    // The page promises more but answers the cursor it was asked with: asking again would ask the same page forever, so
    // the listing ends itself and says it is incomplete.
    agent.answer = [](const AgentFrame& request) {
        AgentFrame reply;
        reply.request_id = request.request_id;
        reply.op = request.op;
        reply.status = AgentStatus::Ok;
        reply.fields = {request.fields.empty() ? 0 : request.fields.front(), 1, 1};
        reply.strings = {"C:\\Benchmarks", "a.html|1|F|0"};
        return reply;
    };
    const HttpResponse stuck = Get(kListRoute);
    ASSERT_EQ(stuck.status, 200);
    EXPECT_EQ(agent.requests.size(), 1u) << "a cursor that does not move must not be asked again";
    const JsonValue body = ParseBody(stuck);
    const JsonValue* truncated = body.Member("truncated");
    ASSERT_NE(truncated, nullptr);
    EXPECT_TRUE(truncated->boolean);
}

TEST_F(WebUiBenchmarksRoutesTest, TheListingStopsAtItsReportBound) {
    // Every page is full and promises another: the bound, not the folder, is what ends this listing.
    agent.pages.assign(benchmarks_api::kMaxFolderPages, std::vector<std::string>(15, "a.html|1|F|0"));
    const HttpResponse response = Get(kListRoute);
    ASSERT_EQ(response.status, 200);
    const JsonValue body = ParseBody(response);
    const JsonValue* reports = body.Member("reports");
    ASSERT_NE(reports, nullptr);
    EXPECT_EQ(reports->items.size(), benchmarks_api::kMaxListedReports);
    EXPECT_EQ(agent.requests.size(), static_cast<size_t>(benchmarks_api::kMaxFolderPages));
    const JsonValue* truncated = body.Member("truncated");
    ASSERT_NE(truncated, nullptr);
    EXPECT_TRUE(truncated->boolean) << "the folder holds more reports than this answer carries";
}

TEST_F(WebUiBenchmarksRoutesTest, AFolderTheSettingsDoNotNameIsAnsweredWithoutAnAgentCall) {
    runtime.paths_known = false;
    const HttpResponse response = Get(kListRoute);
    ASSERT_EQ(response.status, 200);
    const JsonValue body = ParseBody(response);
    const JsonValue* available = body.Member("available");
    ASSERT_NE(available, nullptr);
    EXPECT_FALSE(available->boolean);
    EXPECT_NE(TextOf(body, "message").find("benchmark"), std::string::npos);
    EXPECT_TRUE(agent.requests.empty()) << "no agent is asked for a folder nothing named";
}

TEST_F(WebUiBenchmarksRoutesTest, TheListingMapsEveryAgentAnswer) {
    runtime.agent = nullptr;
    const HttpResponse no_agent = Get(kListRoute);
    EXPECT_EQ(no_agent.status, 503);
    EXPECT_EQ(ErrorCode(no_agent), "no_agent");

    runtime.agent = &agent;
    agent.list_status = AgentStatus::NotImplementedInThisBuild;
    agent.list_sentence = "This build cannot list a folder.";
    const HttpResponse pending = Get(kListRoute);
    EXPECT_EQ(pending.status, 501);
    EXPECT_EQ(ErrorCode(pending), "not_implemented");
    EXPECT_EQ(ErrorMessage(pending), "This build cannot list a folder.") << "the op's own sentence reaches the page";

    agent.list_status = AgentStatus::Refused;
    agent.list_sentence = "The path is not inside one of the folders the settings name.";
    const HttpResponse refused = Get(kListRoute);
    EXPECT_EQ(refused.status, 409);
    EXPECT_EQ(ErrorCode(refused), "benchmarks_unavailable");
    EXPECT_EQ(ErrorMessage(refused), agent.list_sentence);

    agent.list_status = AgentStatus::Internal;
    const HttpResponse failed = Get(kListRoute);
    EXPECT_EQ(failed.status, 502);
    EXPECT_EQ(ErrorCode(failed), "benchmarks_unreadable");
}

TEST_F(WebUiBenchmarksRoutesTest, AFolderThatDoesNotExistYetIsAnEmptyList) {
    // The runtime creates the folder with the first report, so the agent's NotFound refusal is no reports rather than
    // Windows' "The system cannot find the path specified" on the page.
    agent.list_status = AgentStatus::Refused;
    agent.list_sentence = "The desktop user cannot open this item. (Win32 3)";
    agent.list_code = ce::frontend::agent::AgentRefusalCode::NotFound;
    const HttpResponse response = Get(kListRoute);
    ASSERT_EQ(response.status, 200);
    const JsonValue body = ParseBody(response);
    ASSERT_NE(body.Member("available"), nullptr);
    EXPECT_TRUE(body.Member("available")->boolean);
    ASSERT_NE(body.Member("missing"), nullptr);
    EXPECT_TRUE(body.Member("missing")->boolean);
    ASSERT_NE(body.Member("reports"), nullptr);
    EXPECT_TRUE(body.Member("reports")->items.empty());
    EXPECT_FALSE(TextOf(body, "folder").empty()) << "the page names the folder the first report will create";
    // A folder that exists carries no `missing` member at all.
    agent.list_status = AgentStatus::Ok;
    agent.list_code = ce::frontend::agent::AgentRefusalCode::None;
    agent.pages = {{"one.html|10|F|0"}};
    EXPECT_EQ(ParseBody(Get(kListRoute)).Member("missing"), nullptr);
}

TEST_F(WebUiBenchmarksRoutesTest, AFrameThisBuildCannotReadIsUnreadable) {
    // The reply promises two records and carries one: a route that trusted the count would read past its strings.
    agent.answer = [](const AgentFrame& request) {
        AgentFrame reply;
        reply.request_id = request.request_id;
        reply.op = request.op;
        reply.status = AgentStatus::Ok;
        reply.fields = {0, 2, 0};
        reply.strings = {"C:\\Benchmarks", "a.html|1|F|0"};
        return reply;
    };
    const HttpResponse response = Get(kListRoute);
    EXPECT_EQ(response.status, 502);
    EXPECT_EQ(ErrorCode(response), "benchmarks_unreadable");
}

// ---- one report ----------------------------------------------------------------------------------------------

TEST_F(WebUiBenchmarksRoutesTest, AReportIsServedAsTheBytesItHolds) {
    // CRLF, a closing script tag and a non-ASCII byte sequence: the answer is the file, not a normalised rendering of
    // it, so a report that was written on Windows reads back exactly.
    const std::string document =
        "<html>\r\n<script type=\"application/json\" id=\"ce-benchmark-meta\">\r\n"
        "{\"graphicsApi\":\"DX12\",\"profile\":\"Caf\\xC3\\xA9\"}\r\n</script>\r\n</html>\r\n";
    agent.native_file = WriteFileBytes("Game_2026-12-01_10-00-00.html", document).wstring();
    const HttpResponse response = Get(kReportRoute, "name=Game_2026-12-01_10-00-00.html");
    ASSERT_EQ(response.status, 200);
    EXPECT_EQ(response.GetHeader("Content-Type"), "text/plain; charset=utf-8")
        << "a report is user-written markup and is never served as one (invariant 5)";
    EXPECT_EQ(response.body, document);

    // The path the route joined is the settings' folder and the name, with nothing from the query beyond the name.
    const AgentFrame* request = agent.LastRequest(AgentOp::OpenForRead);
    ASSERT_NE(request, nullptr);
    ASSERT_EQ(request->strings.size(), 1u);
    EXPECT_EQ(request->strings.front(), agent.folder + "\\Game_2026-12-01_10-00-00.html");
    EXPECT_EQ(agent.duplicates, 1) << "the file is read through the handle the agent leased";
}

TEST_F(WebUiBenchmarksRoutesTest, TheReportNameRulesAreTheRoutesOwn) {
    agent.pages = {{"notes.txt|1|F|0"}};
    // A separator, a climbing name or an ending Windows rewrites would all name a different file than the text says.
    for (const char* name : {"..", "a/b.html", "a\\b.html", "trailing.html.", "trailing.html "}) {
        const HttpResponse response = Get(kReportRoute, std::string("name=") + name);
        EXPECT_EQ(response.status, 400) << name;
        EXPECT_EQ(ErrorCode(response), "invalid_path") << name;
    }
    // A name this address answers without a folder, and a name that is not a report at all.
    for (const char* name : {"notes.txt", ".html"}) {
        const HttpResponse response = Get(kReportRoute, std::string("name=") + name);
        EXPECT_EQ(response.status, 415) << name;
        EXPECT_EQ(ErrorCode(response), "unsupported_type") << name;
    }
    EXPECT_TRUE(agent.requests.empty()) << "no refused name reaches the agent";
    const HttpResponse missing = Get(kReportRoute);
    EXPECT_EQ(missing.status, 400);
    EXPECT_EQ(ErrorCode(missing), "invalid_path");
}

TEST_F(WebUiBenchmarksRoutesTest, AnOverlongNameIsRefusedBeforeTheAgentIsAsked) {
    const std::string name(static_cast<size_t>(benchmarks_api::kMaxNameBytes) + 1, 'a');
    const HttpResponse response = Get(kReportRoute, "name=" + name + ".html");
    EXPECT_EQ(response.status, 400);
    EXPECT_EQ(ErrorCode(response), "invalid_path");
    EXPECT_TRUE(agent.requests.empty());
}

TEST_F(WebUiBenchmarksRoutesTest, AReportOverTheBoundIsRefusedWithItsSize) {
    agent.native_file = MakeSparseFile("huge.html", benchmarks_api::kMaxReportBytes + 1).wstring();
    const HttpResponse response = Get(kReportRoute, "name=huge.html");
    EXPECT_EQ(response.status, 413);
    EXPECT_EQ(ErrorCode(response), "report_too_large");
    // The sentence names the size, which is the one number that tells a person why their report is not shown.
    EXPECT_NE(ErrorMessage(response).find(std::to_string(benchmarks_api::kMaxReportBytes + 1)), std::string::npos);
}

TEST_F(WebUiBenchmarksRoutesTest, AnEmptyReportIsRefused) {
    agent.native_file = WriteFileBytes("empty.html", "").wstring();
    const HttpResponse response = Get(kReportRoute, "name=empty.html");
    EXPECT_EQ(response.status, 500);
    EXPECT_EQ(ErrorCode(response), "report_read_failed");
}

TEST_F(WebUiBenchmarksRoutesTest, TheReportReadMapsEveryAgentAnswer) {
    runtime.agent = nullptr;
    const HttpResponse no_agent = Get(kReportRoute, "name=a.html");
    EXPECT_EQ(no_agent.status, 503);
    EXPECT_EQ(ErrorCode(no_agent), "no_agent");

    runtime.agent = &agent;
    agent.open_status = AgentStatus::NotImplementedInThisBuild;
    agent.open_sentence = "This build cannot open a file.";
    const HttpResponse pending = Get(kReportRoute, "name=a.html");
    EXPECT_EQ(pending.status, 501);
    EXPECT_EQ(ErrorMessage(pending), "This build cannot open a file.");

    agent.open_status = AgentStatus::Refused;
    agent.open_sentence = "The path is not inside one of the folders the settings name.";
    const HttpResponse refused = Get(kReportRoute, "name=a.html");
    EXPECT_EQ(refused.status, 404);
    EXPECT_EQ(ErrorCode(refused), "report_unavailable");
    // The agent's facts about the path stay in its log: a page shows the route's own sentence, which names no folder.
    EXPECT_EQ(ErrorMessage(refused).find(agent.folder), std::string::npos);
    EXPECT_EQ(ErrorMessage(refused), "That report could not be opened (access denied or unavailable).");

    agent.open_status = AgentStatus::Internal;
    const HttpResponse failed = Get(kReportRoute, "name=a.html");
    EXPECT_EQ(failed.status, 502);

    // A handle value nothing can be duplicated from, and a link that hands no file over: both are the server's failure.
    agent.open_status = AgentStatus::Ok;
    agent.handle_value = 0;
    EXPECT_EQ(Get(kReportRoute, "name=a.html").status, 502);
    agent.handle_value = 9;
    agent.native_file.clear();
    const HttpResponse no_file = Get(kReportRoute, "name=a.html");
    EXPECT_EQ(no_file.status, 502);
    EXPECT_EQ(ErrorCode(no_file), "report_read_failed");
}

// ---- opening a report in the desktop user's browser -----------------------------------------------------------

TEST_F(WebUiBenchmarksRoutesTest, AReportIsOpenedWithTheDesktopUsersProgram) {
    agent.answer = [](const AgentFrame& request) {
        AgentFrame reply;
        reply.request_id = request.request_id;
        reply.op = request.op;
        reply.status = AgentStatus::Ok;
        reply.strings = request.strings;
        return reply;
    };
    const HttpResponse response = Exchange(Request("POST", kOpenRoute, "name=Game_2026-12-01_10-00-00.html"));
    ASSERT_EQ(response.status, 200) << response.body;
    EXPECT_EQ(TextOf(ParseBody(response), "name"), "Game_2026-12-01_10-00-00.html");
    ASSERT_EQ(agent.requests.size(), 1u);
    EXPECT_EQ(agent.requests.front().op, AgentOp::OpenExternal);
    ASSERT_EQ(agent.requests.front().strings.size(), 1u);
    EXPECT_EQ(agent.requests.front().strings.front(), agent.folder + "\\Game_2026-12-01_10-00-00.html");
}

TEST_F(WebUiBenchmarksRoutesTest, OpeningTakesOnlyAPostOfAReportName) {
    EXPECT_EQ(Get(kOpenRoute, "name=a.html").status, 405);
    EXPECT_EQ(Exchange(Request("POST", kOpenRoute)).status, 400);
    EXPECT_EQ(Exchange(Request("POST", kOpenRoute, "name=..\\a.html")).status, 400);
    EXPECT_EQ(Exchange(Request("POST", kOpenRoute, "name=run.exe")).status, 415);
    EXPECT_TRUE(agent.requests.empty()) << "no refused name reaches the agent";
    runtime.agent = nullptr;
    EXPECT_EQ(ErrorCode(Exchange(Request("POST", kOpenRoute, "name=a.html"))), "no_agent");
}

// ---- the assumptions the page rests on ------------------------------------------------------------------------

TEST_F(WebUiBenchmarksRoutesTest, ThePageModuleNamesEveryPathTheContractDeclares) {
    const std::string header = ReadRepositoryFile(kWireHeaderPath);
    ASSERT_FALSE(header.empty()) << "the wire header is missing at " << kWireHeaderPath;
    const std::string page = ReadRepositoryFile(kPagePath);
    ASSERT_FALSE(page.empty()) << "the Benchmarks page is missing at " << kPagePath;
    for (const char* name : {"kListPath", "kReportPath"}) {
        const std::string declaration = std::string(name) + " = \"";
        const size_t start = header.find(declaration);
        ASSERT_NE(start, std::string::npos) << "the contract does not declare " << name;
        const size_t value_begin = start + declaration.size();
        const size_t value_end = header.find('"', value_begin);
        ASSERT_NE(value_end, std::string::npos);
        std::string path = header.substr(value_begin, value_end - value_begin);
        ASSERT_FALSE(path.empty());
        if (path.front() == '/')
            path.erase(0, 1);
        EXPECT_NE(page.find(path), std::string::npos) << "the page does not ask for " << path;
    }
    EXPECT_NE(page.find("ce.benchmarks = {"), std::string::npos) << "the module exports nothing the shell can mount";
    EXPECT_NE(page.find("mount: mount"), std::string::npos) << "the module has no mount";
    EXPECT_NE(page.find("textContent"), std::string::npos)
        << "every string on the page goes through the one text sink (js/dom.js)";
}

TEST_F(WebUiBenchmarksRoutesTest, TheShellMountsTheBenchmarksPageInsteadOfItsPlaceholder) {
    const std::string shell = ReadRepositoryFile(kShellPath);
    ASSERT_FALSE(shell.empty()) << "the shell is missing at " << kShellPath;
    EXPECT_NE(shell.find("ce.benchmarks"), std::string::npos) << "boot.js mounts no Benchmarks page";
    EXPECT_EQ(shell.find("Benchmark results cannot be compared here yet"), std::string::npos)
        << "the placeholder sentence is still in the shell";
    const std::string index = ReadRepositoryFile(kIndexPath);
    ASSERT_FALSE(index.empty()) << "the index document is missing at " << kIndexPath;
    EXPECT_NE(index.find("js/benchmarks.js"), std::string::npos) << "the page module is never loaded";
    EXPECT_NE(index.find("js/benchmarks_report.js"), std::string::npos) << "the extractor is never loaded";
}

}  // namespace
