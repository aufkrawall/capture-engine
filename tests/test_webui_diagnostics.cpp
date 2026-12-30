// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The Settings page's read-only diagnostics (webui_diagnostics_routes.cpp, webui_diagnostics_summary.cpp) over the fake
// facade and a scripted agent that serves files this test wrote under %TEMP%, plus the agent's read-only admission of
// one file (AgentRoots::AddFile) that lets the settings file be read without its folder becoming a root.
#include "frontend/agent/agent_link.h"
#include "frontend/agent/agent_paths.h"
#include "frontend/webui/webui_diagnostics_api.h"
#include "frontend/webui/webui_diagnostics_routes.h"
#include "frontend/webui/webui_diagnostics_summary.h"
#include "frontend/webui/webui_json.h"
#include "frontend/webui/webui_router.h"
#include "tests/webui_fakes.h"

#include <gtest/gtest.h>

#include <windows.h>

#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

namespace {

namespace fs = std::filesystem;
using ce::frontend::agent::AgentFrame;
using ce::frontend::agent::AgentOp;
using ce::frontend::agent::AgentStatus;
using ce::frontend::webui::DiagnosticIdentity;
using ce::frontend::webui::DiagnosticInputs;
using ce::frontend::webui::HttpRequest;
using ce::frontend::webui::HttpResponse;
using ce::frontend::webui::RouteContext;
using ce::frontend::webui::WebUiDiagnosticsRoutes;
namespace api = ce::frontend::webui::diagnostics_api;

// A scripted agent that lists the folders and opens the files of a real temporary tree, handing the tray a handle this
// process opened - which is what the tray's duplicate of the agent's handle is.
class TreeAgent final : public ce::frontend::agent::AgentLink {
public:
    AgentFrame Call(const AgentFrame& request) override {
        requests.push_back(request);
        AgentFrame reply;
        reply.request_id = request.request_id;
        reply.op = request.op;
        reply.status = AgentStatus::Ok;
        const std::string path = request.strings.empty() ? std::string() : request.strings[0];
        if (request.op == AgentOp::ListFolder) {
            if (!fs::is_directory(path))
                return ce::frontend::agent::MakeAgentRefusal(ce::frontend::agent::HeaderOf(request),
                                                             AgentStatus::Refused, "That folder is outside the roots.");
            std::vector<std::string> records;
            for (const auto& entry : fs::directory_iterator(path)) {
                ce::frontend::agent::AgentListEntry record;
                record.name = entry.path().filename().string();
                record.size = entry.is_directory() ? 0 : fs::file_size(entry.path());
                record.file = !entry.is_directory();
                records.push_back(ce::frontend::agent::FormatListEntryRecord(record));
            }
            reply.fields = {0, static_cast<int64_t>(records.size()), 0};
            reply.strings.push_back(path);
            reply.strings.insert(reply.strings.end(), records.begin(), records.end());
            return reply;
        }
        if (request.op == AgentOp::OpenForRead) {
            HANDLE file = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
            if (file == INVALID_HANDLE_VALUE)
                return ce::frontend::agent::MakeAgentRefusal(ce::frontend::agent::HeaderOf(request),
                                                             AgentStatus::Refused, "no such file");
            reply.fields = {static_cast<int64_t>(reinterpret_cast<intptr_t>(file)), 0};
            reply.strings = {path, "text/plain"};
            return reply;
        }
        return ce::frontend::agent::MakeAgentPendingReply(request);
    }
    HANDLE DuplicateFileHandle(int64_t value) override { return reinterpret_cast<HANDLE>(static_cast<intptr_t>(value)); }

    std::vector<AgentFrame> requests;
};

class Tree {
public:
    Tree() {
        root = fs::temp_directory_path() / ("ce_diag_" + std::to_string(GetCurrentProcessId()) + "_" +
                                            std::to_string(GetTickCount64()));
        fs::create_directories(root / "logs" / "20261201_100000");
        fs::create_directories(root / "logs" / "integration_20261205_090000");
        fs::create_directories(root / "logs" / "older");
        Write("config.ini", "[Streaming]\r\nstream_key=abc\r\n");
        Write("logs/20261201_100000/runtime.log", "one\r\ntwo\r\n");
        Write("logs/20261201_100000/crash.dmp", "MDMP");
        Write("logs/note.txt", "a file, not a session");
    }
    ~Tree() {
        std::error_code ignored;
        fs::remove_all(root, ignored);
    }
    void Write(const std::string& relative, const std::string& text) {
        std::ofstream(root / relative, std::ios::binary) << text;
    }
    std::string Path(const std::string& relative) const { return (root / relative).string(); }

    fs::path root;
};

struct Fixture {
    Fixture() {
        runtime.agent = &agent;
        runtime.paths_known = true;
        runtime.settings_paths.config_path = tree.Path("config.ini");
        runtime.settings_paths.session_log_dir = tree.Path("logs");
    }
    HttpResponse Get(std::string_view path, std::string query = {}) {
        HttpRequest request;
        request.method = "GET";
        request.path = std::string(path);
        request.query = std::move(query);
        HttpResponse out;
        RouteContext context;
        context.app_version = "9.9.9";
        context.api_version = "2.3";
        EXPECT_TRUE(routes.Handle(request, path, context, out));
        return out;
    }

    Tree tree;
    ce::frontend::webui::testing::FakeRuntime runtime;
    TreeAgent agent;
    WebUiDiagnosticsRoutes::Environment environment{
        [] { return DiagnosticIdentity{"C:\\Users\\TestUser", "TestUser", "DESKTOP-ABC"}; },
        [] { return std::string("10.0.26300"); }, [] { return true; }};
    HttpResponse Report(std::string body, const char* method = "POST") {
        HttpRequest request;
        request.method = method;
        request.path = std::string(api::kPageProblemPath);
        request.body = std::move(body);
        HttpResponse out;
        EXPECT_TRUE(routes.Handle(request, request.path, RouteContext{}, out));
        return out;
    }

    std::vector<std::string> log;
    WebUiDiagnosticsRoutes routes{runtime, environment,
                                  [this](int32_t, const std::string& line) { log.push_back(line); }};
};

}  // namespace

TEST(WebUiDiagnostics, TheSensorTimesAreTheRuntimesOwnDocument) {
    Fixture fixture;
    EXPECT_EQ(fixture.Get(api::kSensorTimesPath).status, 503) << "no answer from the runtime";
    fixture.runtime.sensor_times = R"({"available":true,"reads":[]})";
    const HttpResponse response = fixture.Get(api::kSensorTimesPath);
    EXPECT_EQ(response.status, 200);
    EXPECT_EQ(response.body, fixture.runtime.sensor_times);
    const int reads = fixture.runtime.sensor_times_reads;
    HttpRequest head;
    head.method = "HEAD";
    HttpResponse out;
    EXPECT_TRUE(fixture.routes.Handle(head, api::kSensorTimesPath, RouteContext{}, out));
    EXPECT_EQ(fixture.runtime.sensor_times_reads, reads) << "asking keeps the sensors reading; HEAD must not";
}

TEST(WebUiDiagnostics, AFailedLoadOfThePageLeavesOneBoundedLogLine) {
    Fixture fixture;
    EXPECT_EQ(fixture.Report(R"json({"detail":"missing: store.js (reloads: 1)"})json").status, 200);
    ASSERT_EQ(fixture.log.size(), 1u);
    EXPECT_NE(fixture.log[0].find("missing: store.js (reloads: 1)"), std::string::npos);

    fixture.Report("{\"detail\":\"two\\nlines " + std::string(2000, 'x') + "\"}");
    ASSERT_EQ(fixture.log.size(), 2u);
    EXPECT_NE(fixture.log[1].find("two?lines"), std::string::npos) << "one line whatever the page sends";
    EXPECT_LT(fixture.log[1].size(), api::kMaxProblemBytes + 100);

    for (uint32_t index = 0; index < api::kMaxProblems * 2; ++index)
        fixture.Report(R"({"detail":"again"})");
    EXPECT_EQ(fixture.log.size(), api::kMaxProblems) << "a page in a loop does not fill the log";

    EXPECT_EQ(fixture.Report("{}").status, 400);
    EXPECT_EQ(fixture.Report("", "GET").status, 405);
}

TEST(WebUiDiagnostics, TheSettingsFileIsReadThroughTheAgentAsItStands) {
    Fixture fixture;
    const HttpResponse response = fixture.Get(api::kConfigPath);
    ASSERT_EQ(response.status, 200) << response.body;
    EXPECT_EQ(response.body, "[Streaming]\r\nstream_key=abc\r\n") << "the file's own bytes; the page masks secrets";
    EXPECT_EQ(response.GetHeader("Content-Type"), std::string(api::kTextContentType));
    ASSERT_EQ(fixture.agent.requests.size(), 1u);
    EXPECT_EQ(fixture.agent.requests[0].op, AgentOp::OpenForRead) << "never a CreateFileW in the tray";
}

TEST(WebUiDiagnostics, TheSessionsAreNewestFirstAndOnlyFolders) {
    Fixture fixture;
    const HttpResponse response = fixture.Get(api::kLogsPath);
    ASSERT_EQ(response.status, 200) << response.body;
    EXPECT_NE(response.body.find("\"sessions\":[{\"name\":\"integration_20261205_090000\"},{\"name\":\"20261201_100000\"},"
                                 "{\"name\":\"older\"}]"),
              std::string::npos)
        << response.body;
    EXPECT_EQ(response.body.find("note.txt"), std::string::npos) << "a file is not a session";
}

TEST(WebUiDiagnostics, ASessionListsItsTextLogsAndATailStartsAtAWholeLine) {
    Fixture fixture;
    HttpResponse response = fixture.Get(api::kLogFilesPath, "session=20261201_100000");
    ASSERT_EQ(response.status, 200) << response.body;
    EXPECT_NE(response.body.find("runtime.log"), std::string::npos);
    EXPECT_EQ(response.body.find("crash.dmp"), std::string::npos) << "a dump is not shown as text";

    response = fixture.Get(api::kLogTailPath, "session=20261201_100000&file=runtime.log");
    ASSERT_EQ(response.status, 200) << response.body;
    EXPECT_EQ(response.body, "one\r\ntwo\r\n");
    EXPECT_EQ(response.GetHeader("X-CE-Cut"), "0");

    std::string big;
    for (int line = 0; line < 30000; ++line)
        big += "line " + std::to_string(line) + "\r\n";
    fixture.tree.Write("logs/20261201_100000/big.log", big);
    response = fixture.Get(api::kLogTailPath, "session=20261201_100000&file=big.log");
    ASSERT_EQ(response.status, 200);
    EXPECT_EQ(response.GetHeader("X-CE-Cut"), "1");
    EXPECT_EQ(response.GetHeader("X-CE-Size"), std::to_string(big.size()));
    EXPECT_LE(response.body.size(), api::kMaxTailBytes);
    EXPECT_EQ(response.body.rfind("line ", 0), 0u) << "the cut body starts at a whole line";
    EXPECT_NE(response.body.find("line 29999\r\n"), std::string::npos) << "and ends where the file does";
}

TEST(WebUiDiagnostics, ANameWithAFolderInItIsRefusedBeforeTheAgentIsAsked) {
    Fixture fixture;
    for (const char* query : {"session=..&file=runtime.log", "session=a\\b&file=runtime.log",
                              "session=20261201_100000&file=..%5Cconfig.ini", "session=20261201_100000&file=crash.dmp",
                              "session=20261201_100000", "session=x.&file=a.log"}) {
        EXPECT_EQ(fixture.Get(api::kLogTailPath, query).status, 400) << query;
    }
    EXPECT_EQ(fixture.Get(api::kLogFilesPath, "session=..").status, 400);
    EXPECT_TRUE(fixture.agent.requests.empty());
}

TEST(WebUiDiagnostics, WithoutTheAgentTheReadsSayWhyAndTheSummaryStillAnswers) {
    Fixture fixture;
    fixture.runtime.agent = nullptr;
    EXPECT_EQ(fixture.Get(api::kConfigPath).status, 503);
    EXPECT_EQ(fixture.Get(api::kLogsPath).status, 503);
    const HttpResponse summary = fixture.Get(api::kSummaryPath);
    EXPECT_EQ(summary.status, 200);
    EXPECT_NE(summary.body.find("Desktop-user agent: not running"), std::string::npos) << summary.body;
}

TEST(WebUiDiagnostics, TheSummaryHidesSecretsAndTheAccountsIdentity) {
    Fixture fixture;
    fixture.runtime.snapshot_settings.available = true;
    fixture.runtime.snapshot_settings.json =
        "{\"revision\":3,\"values\":{\"Streaming.stream_key\":\"live_abc123\",\"Video.fps\":\"60\","
        "\"Output.output_dir\":\"C:\\\\Users\\\\testuser\\\\Videos\",\"Profile.Game.Streaming.stream_key\":\"other\"},"
        "\"profiles\":[{\"name\":\"Game\"}]}";
    fixture.runtime.describe_settings.available = true;
    fixture.runtime.describe_settings.json =
        "[{\"section\":\"Streaming\",\"key\":\"stream_key\",\"flags\":[\"secret\"]},"
        "{\"section\":\"Video\",\"key\":\"fps\",\"flags\":[]}]";
    const HttpResponse response = fixture.Get(api::kSummaryPath);
    ASSERT_EQ(response.status, 200);
    const std::string& text = response.body;
    EXPECT_EQ(text.find("live_abc123"), std::string::npos) << text;
    EXPECT_EQ(text.find("other"), std::string::npos) << "a profile's override of a secret is a secret too: " << text;
    EXPECT_NE(text.find("Streaming.stream_key = <hidden>"), std::string::npos) << text;
    EXPECT_NE(text.find("Video.fps = 60"), std::string::npos) << text;
    EXPECT_NE(text.find("%USERPROFILE%\\Videos"), std::string::npos) << "the profile folder, whatever its case: " << text;
    EXPECT_EQ(text.find("DESKTOP-ABC"), std::string::npos);
    EXPECT_NE(text.find("Version: 9.9.9 (API 2.3)"), std::string::npos);
    EXPECT_NE(text.find("Windows: 10.0.26300"), std::string::npos);
    EXPECT_NE(text.find("Elevated: yes"), std::string::npos);
    EXPECT_NE(text.find("Profiles: Game"), std::string::npos);

    // Without a schema no value can be told apart from a secret, so every one is hidden.
    fixture.runtime.describe_settings.available = false;
    const std::string blind = fixture.Get(api::kSummaryPath).body;
    EXPECT_NE(blind.find("Video.fps = <hidden>"), std::string::npos) << blind;
}

TEST(WebUiDiagnostics, RedactionReplacesTheIdentityWithoutCaseAndLeavesShortNames) {
    const DiagnosticIdentity identity{"C:\\Users\\TestUser", "TestUser", "PC"};
    EXPECT_EQ(ce::frontend::webui::RedactIdentity("c:\\users\\TESTUSER\\x and TestUser on PC", identity),
              "%USERPROFILE%\\x and <user> on PC")
        << "a two-letter computer name is not replaced inside every word";
}

TEST(WebUiAgentPaths, AnAdmittedFileIsReadableAndNothingElseIs) {
    Tree tree;
    ce::frontend::agent::AgentRoots roots;
    ce::frontend::agent::AgentPathRefusal refusal = ce::frontend::agent::AgentPathRefusal::None;
    ASSERT_TRUE(roots.AddFile(fs::path(tree.Path("config.ini")).wstring(), refusal));
    EXPECT_FALSE(roots.empty());
    using ce::frontend::agent::AgentPathKind;
    const auto read = ce::frontend::agent::AdmitExistingPath(roots, tree.Path("config.ini"), AgentPathKind::File);
    EXPECT_TRUE(read.ok()) << ce::frontend::agent::AgentPathRefusalName(read.refusal);
    const auto any = ce::frontend::agent::AdmitExistingPath(roots, tree.Path("config.ini"), AgentPathKind::Any);
    EXPECT_FALSE(any.ok()) << "a rename, recycle or reveal never lands on the admitted file";
    const auto sibling = ce::frontend::agent::AdmitExistingPath(roots, tree.Path("logs/note.txt"), AgentPathKind::File);
    EXPECT_FALSE(sibling.ok()) << "the file's folder is not a root";
    EXPECT_FALSE(roots.AddFile(fs::path(tree.Path("logs")).wstring(), refusal)) << "a folder is not a file";
}
