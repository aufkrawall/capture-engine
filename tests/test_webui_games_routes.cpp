// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The Games page's four routes (frontend/webui/webui_games_routes.cpp, webui_games_add.cpp, webui_games_api.h): the
// document they answer, the cache-only listing, the rescan that walks once, the folder choice's three answers, the add's
// change set and every refusal. No socket, no clock, no runtime and no process: the in-memory facade answers the settings
// and the scripted AgentLink answers the three agent ops. The last tests prove the router serves the paths and that the
// shipped page carries the module the shell mounts.
#include "frontend/webui/webui_games_routes.h"

#include "frontend/agent/agent_link.h"
#include "frontend/agent/discovery_markers.h"
#include "frontend/webui/webui_games_api.h"
#include "frontend/webui/webui_http.h"
#include "frontend/webui/webui_json.h"
#include "frontend/webui/webui_prefs.h"
#include "frontend/webui/webui_router.h"
#include "tests/webui_fakes.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "source_fragment_reader.h"

namespace {

using ce::frontend::agent::AgentFrame;
using ce::frontend::agent::AgentOp;
using ce::frontend::agent::AgentStatus;
using ce::frontend::agent::FakeAgent;
using ce::frontend::agent::NoAgentLink;
using ce::frontend::webui::AssetBundle;
using ce::frontend::webui::HttpRequest;
using ce::frontend::webui::HttpResponse;
using ce::frontend::webui::JsonKind;
using ce::frontend::webui::JsonLimits;
using ce::frontend::webui::JsonValue;
using ce::frontend::webui::MemoryPreferencesStore;
using ce::frontend::webui::ParseJson;
using ce::frontend::webui::RouteContext;
using ce::frontend::webui::RouteOutcome;
using ce::frontend::webui::SettingsApplyOutcome;
using ce::frontend::webui::SettingsChange;
using ce::frontend::webui::SettingsDiagnostic;
using ce::frontend::webui::WebUiGamesRoutes;
using ce::frontend::webui::WebUiRouter;
using ce::frontend::webui::testing::FakeRuntime;
using ce::frontend::webui::testing::PackBundleForTest;

namespace games_api = ce::frontend::webui::games_api;

constexpr const char* kWireHeaderPath = "frontend/webui/webui_games_api.h";
constexpr const char* kPagePath = "frontend/webui/assets/js/games.js";
constexpr const char* kShellPath = "frontend/webui/assets/js/boot.js";
constexpr const char* kIndexPath = "frontend/webui/assets/index.html";

std::string ReadRepositoryFile(const char* relative) {
    return ce::test_source::ReadFile(std::filesystem::current_path() / relative);
}

HttpRequest RequestAt(std::string method, std::string path) {
    HttpRequest request;
    request.method = std::move(method);
    request.path = std::move(path);
    request.target = request.path;
    request.version = "HTTP/1.1";
    return request;
}

HttpRequest Request(std::string method, std::string_view path) {
    return RequestAt(std::move(method), std::string(path));
}

std::string Escaped(std::string_view text) {
    std::string out;
    for (const char character : text) {
        if (character == '"' || character == '\\')
            out.push_back('\\');
        out.push_back(character);
    }
    return out;
}

// One profile entry of the snapshot, in the shape webui_settings_api.h documents: a name, its selectors, the command it
// starts, the runtime's own injection decision and how many settings it overrides.
std::string ProfileJson(std::string_view name, std::string_view selector, std::string_view launch,
                        std::string_view injection, int overrides) {
    std::string json = "{\"name\":\"" + Escaped(name) + "\",\"selectors\":[";
    if (!selector.empty())
        json += "\"" + Escaped(selector) + "\"";
    json += "],\"launch\":\"" + Escaped(launch) + "\",\"injection\":\"" + std::string(injection) + "\",\"overrides\":{";
    for (int index = 0; index < overrides; ++index) {
        if (index != 0)
            json += ',';
        json += "\"Video.override" + std::to_string(index) + "\":\"1\"";
    }
    json += "}}";
    return json;
}

std::string SnapshotWith(const std::vector<std::string>& profiles) {
    std::string json = "{\"revision\":7,\"values\":{},\"profiles\":[";
    for (size_t index = 0; index < profiles.size(); ++index) {
        if (index != 0)
            json += ',';
        json += profiles[index];
    }
    json += "],\"effective\":{\"global\":{}}}";
    return json;
}

// One game as the agent's discover_games record carries it: "exe|selector|launcher|safety|marker".
std::string Record(std::string_view executable, std::string_view selector, std::string_view launcher,
                   std::string_view safety, std::string_view marker) {
    return std::string(executable) + "|" + std::string(selector) + "|" + std::string(launcher) + "|" +
           std::string(safety) + "|" + std::string(marker);
}

// The six fields of one page: next cursor, entries, more, stop reason, total, generation.
AgentFrame Page(std::vector<int64_t> fields, std::vector<std::string> strings) {
    AgentFrame reply;
    reply.status = AgentStatus::Ok;
    reply.fields = std::move(fields);
    reply.strings = std::move(strings);
    return reply;
}

// Two games, one page: the answer a scan of two titles gives.
AgentFrame TwoGames() {
    return Page({0, 2, 0, 0, 2, 3},
                {Record("C:\\Games\\Half-Life 2\\hl2.exe", "hl2.exe", "steam", "safe", "EasyAntiCheat.exe"), "Half-Life 2",
                 Record("C:\\Games\\Other\\other.exe", "other.exe", "gog", "none", ""), "Other"});
}

std::string Text(const JsonValue& document, std::string_view key) {
    std::string text;
    return document.GetString(key, text) ? text : std::string();
}

int64_t Number(const JsonValue& document, std::string_view key) {
    int64_t value = -1;
    return document.GetInt(key, value) ? value : -1;
}

bool Flag(const JsonValue& document, std::string_view key) {
    bool value = false;
    return document.GetBool(key, value) && value;
}

std::string ErrorCode(const HttpResponse& response) {
    JsonValue document;
    if (!ParseJson(response.body, document, JsonLimits{}).ok())
        return {};
    return Text(document, "error");
}

std::string ErrorMessage(const HttpResponse& response) {
    JsonValue document;
    if (!ParseJson(response.body, document, JsonLimits{}).ok())
        return {};
    return Text(document, "message");
}

std::string HeaderOf(const HttpResponse& response, const char* name) {
    return std::string(response.GetHeader(name));
}

struct Fixture {
    FakeRuntime runtime;
    FakeAgent agent;
    std::vector<std::string> lines;

    WebUiGamesRoutes routes{runtime, [this](int32_t, const std::string& line) { lines.push_back(line); }};

    Fixture() { runtime.agent = &agent; }

    // The settings the snapshot answers: the profiles a test scripts, in the file's order.
    void WithProfiles(const std::vector<std::string>& profiles) {
        runtime.snapshot_settings.available = true;
        runtime.snapshot_settings.json = SnapshotWith(profiles);
    }

    // The folders the settings resolve. The output folder is one of the agent's roots, which is what a picker's start
    // folder has to be.
    void WithPaths(std::string_view output = "D:\\Recordings", std::string_view screenshots = "") {
        runtime.paths_known = true;
        runtime.settings_paths.output_dir = std::string(output);
        runtime.settings_paths.screenshot_dir = std::string(screenshots);
    }

    void Applied(uint64_t revision = 8) {
        runtime.apply_result.outcome = SettingsApplyOutcome::Applied;
        runtime.apply_result.revision = revision;
        runtime.apply_result.request = 77;
    }

    HttpResponse Exchange(const HttpRequest& request) {
        HttpResponse response;
        EXPECT_TRUE(routes.Handle(request, request.path, response));
        return response;
    }

    HttpResponse Get(std::string_view path) { return Exchange(Request("GET", path)); }

    HttpResponse Post(std::string_view path, std::string body = std::string()) {
        HttpRequest request = RequestAt("POST", std::string(path));
        request.body = std::move(body);
        return Exchange(request);
    }

    size_t Calls(AgentOp op) const { return agent.call_count(op); }
};

// ---- the listing ---------------------------------------------------------------------------------------------

TEST(WebUiGamesRoutes, TheListingCarriesTheScansGamesAndTheProfiles) {
    Fixture fixture;
    fixture.WithProfiles(
        {ProfileJson("Half-Life 2", "hl2.exe", "\"C:\\Games\\Half-Life 2\\hl2.exe\" -novid", "safe", 2)});
    fixture.agent.Succeed(AgentOp::DiscoverGames, TwoGames().fields, TwoGames().strings);

    const HttpResponse response = fixture.Get(games_api::kListPath);
    ASSERT_EQ(response.status, 200);
    EXPECT_EQ(HeaderOf(response, "Content-Type"), "application/json; charset=utf-8");
    JsonValue document;
    ASSERT_TRUE(ParseJson(response.body, document, JsonLimits{}).ok()) << response.body;
    EXPECT_EQ(Text(document, "state"), games_api::kStateCached);
    EXPECT_EQ(Text(document, "stop"), "none");
    EXPECT_EQ(Number(document, "generation"), 3);
    EXPECT_EQ(Number(document, "total"), 2);
    EXPECT_EQ(Text(document, "sentence"), "") << "a finished scan with games has nothing to say";
    EXPECT_FALSE(Flag(document, "truncated"));
    EXPECT_TRUE(Flag(document, "profilesAvailable"));

    const JsonValue* profiles = document.Member("profiles");
    ASSERT_NE(profiles, nullptr);
    ASSERT_EQ(profiles->kind, JsonKind::Array);
    ASSERT_EQ(profiles->items.size(), 1u);
    EXPECT_EQ(Text(profiles->items[0], "name"), "Half-Life 2");
    EXPECT_EQ(Text(profiles->items[0], "launch"), "\"C:\\Games\\Half-Life 2\\hl2.exe\" -novid");
    EXPECT_EQ(Text(profiles->items[0], "injection"), "safe");
    EXPECT_EQ(Number(profiles->items[0], "overrides"), 2) << "the count of what the profile overrides itself";

    const JsonValue* games = document.Member("games");
    ASSERT_NE(games, nullptr);
    ASSERT_EQ(games->items.size(), 2u);
    const JsonValue& first = games->items[0];
    EXPECT_EQ(Text(first, "name"), "Half-Life 2");
    EXPECT_EQ(Text(first, "executable"), "C:\\Games\\Half-Life 2\\hl2.exe");
    EXPECT_EQ(Text(first, "selector"), "hl2.exe");
    EXPECT_EQ(Text(first, "launcher"), "steam");
    EXPECT_EQ(Text(first, "safety"), std::string(games_api::kSafeSuggestion));
    EXPECT_EQ(Text(first, "marker"), "EasyAntiCheat.exe");
    // The posture sentence is the scan's own wording (discovery_markers.cpp), rebuilt from the table rather than written a
    // second time for this page.
    EXPECT_NE(Text(first, "sentence").find("Easy Anti-Cheat's own file"), std::string::npos) << Text(first, "sentence");
    EXPECT_EQ(Text(first, "profile"), "Half-Life 2") << "the profile whose selector names this game";
    // The second game has no marker and no profile: no suggestion is not a claim that the game is unprotected.
    const JsonValue* profile_of_second = games->items[1].Member("profile");
    ASSERT_NE(profile_of_second, nullptr);
    EXPECT_EQ(profile_of_second->kind, JsonKind::Null);
    EXPECT_EQ(Text(games->items[1], "sentence"), "");
}

TEST(WebUiGamesRoutes, TheListingAsksForTheCacheAndNeverWalks) {
    Fixture fixture;
    fixture.WithProfiles({});
    // Two pages of one scan: the second answer carries the last entry and says the list ends.
    fixture.agent.Answer(AgentOp::DiscoverGames, [](const AgentFrame& request) {
        EXPECT_EQ(request.strings.size(), 0u) << "the machine is the agent's own, so a page names no root";
        if (request.fields[0] == 0)
            return Page({1, 1, 1, 0, 2, 3}, {Record("C:\\Games\\A\\a.exe", "a.exe", "steam", "none", ""), "A"});
        return Page({0, 1, 0, 0, 2, 3}, {Record("C:\\Games\\B\\b.exe", "b.exe", "epic", "none", ""), "B"});
    });

    const HttpResponse response = fixture.Get(games_api::kListPath);
    ASSERT_EQ(response.status, 200);
    JsonValue document;
    ASSERT_TRUE(ParseJson(response.body, document, JsonLimits{}).ok()) << response.body;
    EXPECT_EQ(Number(document, "total"), 2);
    const JsonValue* games = document.Member("games");
    ASSERT_NE(games, nullptr);
    EXPECT_EQ(games->items.size(), 2u) << "both pages of one scan arrive as one list";
    ASSERT_EQ(fixture.Calls(AgentOp::DiscoverGames), 2u);
    for (const AgentFrame& request : fixture.agent.requests()) {
        EXPECT_EQ(request.fields[2], 0) << "a read asks for the cached scan, never for a walk";
        EXPECT_EQ(request.fields[1], static_cast<int64_t>(ce::frontend::agent::kMaxGamePageEntries));
    }
}

TEST(WebUiGamesRoutes, AScanThatNeverRanSaysSo) {
    Fixture fixture;
    fixture.WithProfiles({});
    fixture.agent.Succeed(AgentOp::DiscoverGames, {0, 0, 0, 0, 0, 0}, {});

    const HttpResponse response = fixture.Get(games_api::kListPath);
    ASSERT_EQ(response.status, 200);
    JsonValue document;
    ASSERT_TRUE(ParseJson(response.body, document, JsonLimits{}).ok()) << response.body;
    EXPECT_EQ(Text(document, "state"), games_api::kStateNeverScanned);
    EXPECT_EQ(Text(document, "sentence"), "Installed games have not been looked for yet.");
    EXPECT_EQ(Number(document, "generation"), 0);
    ASSERT_EQ(fixture.Calls(AgentOp::DiscoverGames), 1u);
    EXPECT_EQ(fixture.agent.requests()[0].fields[2], 0) << "the page's own load never starts a walk";
}

TEST(WebUiGamesRoutes, AStoppedPassSaysWhatStoppedIt) {
    Fixture fixture;
    fixture.WithProfiles({});
    fixture.agent.Succeed(AgentOp::DiscoverGames, {0, 1, 0, 2, 1, 4},
                          {Record("C:\\Games\\A\\a.exe", "a.exe", "steam", "none", ""), "A"});

    const HttpResponse response = fixture.Get(games_api::kListPath);
    JsonValue document;
    ASSERT_TRUE(ParseJson(response.body, document, JsonLimits{}).ok()) << response.body;
    EXPECT_EQ(Text(document, "state"), games_api::kStateStopped);
    EXPECT_EQ(Text(document, "stop"), "time_budget");
    const std::string sentence = Text(document, "sentence");
    EXPECT_NE(sentence.find("the time budget"), std::string::npos) << sentence;
    EXPECT_NE(sentence.find("may be missing some"), std::string::npos) << sentence;
    EXPECT_EQ(Number(document, "generation"), 4);
}

TEST(WebUiGamesRoutes, AnEmptyScanIsNotAnEmptyMachine) {
    Fixture fixture;
    fixture.WithProfiles({});
    fixture.agent.Succeed(AgentOp::DiscoverGames, {0, 0, 0, 0, 0, 9}, {});

    const HttpResponse response = fixture.Get(games_api::kListPath);
    JsonValue document;
    ASSERT_TRUE(ParseJson(response.body, document, JsonLimits{}).ok()) << response.body;
    EXPECT_EQ(Text(document, "state"), games_api::kStateCached) << "a finished pass is not 'never scanned'";
    EXPECT_EQ(Text(document, "sentence"), "No installed game was found.");
    EXPECT_EQ(Number(document, "generation"), 9);
}

TEST(WebUiGamesRoutes, WithoutAnAgentTheProfilesStillArrive) {
    Fixture fixture;
    fixture.runtime.agent = nullptr;
    fixture.WithProfiles({ProfileJson("Typed Profile", "typed.exe", "", "injected", 0)});

    const HttpResponse response = fixture.Get(games_api::kListPath);
    ASSERT_EQ(response.status, 200) << "the profiles are the settings' own, so a page without an agent is still a page";
    JsonValue document;
    ASSERT_TRUE(ParseJson(response.body, document, JsonLimits{}).ok()) << response.body;
    EXPECT_EQ(Text(document, "state"), games_api::kStateNoAgent);
    EXPECT_EQ(Text(document, "sentence"), "The desktop-user agent is not running.");
    const JsonValue* profiles = document.Member("profiles");
    ASSERT_NE(profiles, nullptr);
    EXPECT_EQ(profiles->items.size(), 1u);
    const JsonValue* games = document.Member("games");
    ASSERT_NE(games, nullptr);
    EXPECT_EQ(games->items.size(), 0u);
}

TEST(WebUiGamesRoutes, ARefusedStartShowsTheSessionsOwnReason) {
    const std::string reason = "The desktop-user agent could not be started: the pipe is busy.";
    NoAgentLink refused(reason);
    Fixture fixture;
    fixture.runtime.agent = &refused;

    const HttpResponse listing = fixture.Get(games_api::kListPath);
    ASSERT_EQ(listing.status, 200);
    JsonValue document;
    ASSERT_TRUE(ParseJson(listing.body, document, JsonLimits{}).ok()) << listing.body;
    EXPECT_EQ(Text(document, "state"), games_api::kStateNoAgent);
    EXPECT_EQ(Text(document, "sentence"), reason) << "the session's own sentence, not a second copy of it";

    const HttpResponse rescan = fixture.Post(games_api::kRescanPath);
    EXPECT_EQ(rescan.status, 503);
    EXPECT_EQ(ErrorCode(rescan), games_api::kAgentUnavailableCode);
    EXPECT_EQ(ErrorMessage(rescan), reason);

    fixture.WithPaths();
    const HttpResponse choose = fixture.Post(games_api::kChoosePath);
    EXPECT_EQ(choose.status, 503);
    EXPECT_EQ(ErrorCode(choose), games_api::kAgentUnavailableCode);
    EXPECT_EQ(ErrorMessage(choose), reason);
}

TEST(WebUiGamesRoutes, TheRescanWalksOnceAndAnswersTheSameDocument) {
    Fixture fixture;
    fixture.WithProfiles({});
    fixture.agent.Answer(AgentOp::DiscoverGames, [](const AgentFrame& request) {
        // The walk flag is the rescan's own: the first request of the pass carries 1 and every later page 0.
        EXPECT_EQ(request.fields[2], request.fields[0] == 0 ? 1 : 0);
        if (request.fields[0] == 0)
            return Page({1, 1, 1, 0, 2, 5}, {Record("C:\\Games\\A\\a.exe", "a.exe", "steam", "none", ""), "A"});
        return Page({0, 1, 0, 0, 2, 5}, {Record("C:\\Games\\B\\b.exe", "b.exe", "steam", "none", ""), "B"});
    });

    const HttpResponse response = fixture.Post(games_api::kRescanPath);
    ASSERT_EQ(response.status, 200);
    JsonValue document;
    ASSERT_TRUE(ParseJson(response.body, document, JsonLimits{}).ok()) << response.body;
    EXPECT_EQ(Text(document, "state"), games_api::kStateCached);
    EXPECT_EQ(Number(document, "generation"), 5);
    const JsonValue* games = document.Member("games");
    ASSERT_NE(games, nullptr);
    EXPECT_EQ(games->items.size(), 2u);
    ASSERT_EQ(fixture.lines.size(), 1u) << "a rescan is one press and one line";
    EXPECT_NE(fixture.lines[0].find("[WebUI.Games] rescan: 2 games, generation 5"), std::string::npos) << fixture.lines[0];
    // The line names counts and a generation, never a game or a path.
    EXPECT_EQ(fixture.lines[0].find("C:"), std::string::npos) << fixture.lines[0];

    // A page that redraws after it asks for the cache again, and a redraw is not an event.
    fixture.agent.Reset();
    fixture.agent.Succeed(AgentOp::DiscoverGames, {0, 0, 0, 0, 0, 5}, {});
    EXPECT_EQ(fixture.Exchange(Request("GET", games_api::kListPath)).status, 200);
    ASSERT_GE(fixture.agent.requests().size(), 1u);
    EXPECT_EQ(fixture.agent.requests()[0].fields[2], 0);
    EXPECT_EQ(fixture.lines.size(), 1u);
}

TEST(WebUiGamesRoutes, AnAgentWithoutTheBodyIsNotImplemented) {
    Fixture fixture;
    const std::string sentence = "Finding installed games as the desktop user is not implemented in this build.";
    fixture.agent.Refuse(AgentOp::DiscoverGames, AgentStatus::NotImplementedInThisBuild, sentence);

    const HttpResponse response = fixture.Get(games_api::kListPath);
    EXPECT_EQ(response.status, 501);
    EXPECT_EQ(ErrorCode(response), games_api::kAgentNotImplementedCode);
    EXPECT_EQ(ErrorMessage(response), sentence);
    ASSERT_EQ(fixture.lines.size(), 1u);
    EXPECT_NE(fixture.lines[0].find("refused: scan/not_implemented"), std::string::npos) << fixture.lines[0];
}

TEST(WebUiGamesRoutes, TheAgentsRefusalIsTheAnswer) {
    Fixture fixture;
    const std::string sentence = "A page holds between 1 and 8 games.";
    fixture.agent.Refuse(AgentOp::DiscoverGames, AgentStatus::Refused, sentence);

    const HttpResponse response = fixture.Get(games_api::kListPath);
    EXPECT_EQ(response.status, 503);
    EXPECT_EQ(ErrorCode(response), games_api::kAgentFailedCode);
    EXPECT_EQ(ErrorMessage(response), sentence) << "the agent's own words travel";
}

TEST(WebUiGamesRoutes, AReplyThisBuildCannotReadIsTheRoutessOwnSentence) {
    Fixture fixture;
    // Ten entries in one page is more than the frame's shape promises, so the page is refused rather than trusted.
    std::vector<std::string> strings;
    for (int index = 0; index < 10; ++index) {
        strings.push_back(Record("C:\\Games\\A\\a.exe", "a.exe", "steam", "none", ""));
        strings.push_back("A");
    }
    fixture.agent.Succeed(AgentOp::DiscoverGames, {9, 10, 0, 0, 10, 1}, strings);

    const HttpResponse response = fixture.Get(games_api::kListPath);
    EXPECT_EQ(response.status, 503);
    EXPECT_EQ(ErrorCode(response), games_api::kAgentFailedCode);
    EXPECT_NE(ErrorMessage(response).find("cannot read"), std::string::npos) << ErrorMessage(response);
}

// ---- the folder choice --------------------------------------------------------------------------------------

TEST(WebUiGamesRoutes, AChoiceThatIsCancelledIsAnAnswer) {
    Fixture fixture;
    fixture.WithPaths();
    fixture.agent.Succeed(AgentOp::PickFolder, {}, {std::string()});

    const HttpResponse response = fixture.Post(games_api::kChoosePath);
    ASSERT_EQ(response.status, 200);
    JsonValue document;
    ASSERT_TRUE(ParseJson(response.body, document, JsonLimits{}).ok()) << response.body;
    EXPECT_TRUE(Flag(document, "cancelled"));
    EXPECT_EQ(fixture.Calls(AgentOp::FindGameExecutable), 0u) << "a cancelled pick names no folder to rank";
    ASSERT_EQ(fixture.lines.size(), 1u);
    EXPECT_NE(fixture.lines[0].find("choose: cancelled"), std::string::npos) << fixture.lines[0];
}

TEST(WebUiGamesRoutes, ThePickerStartsInTheRuntimesOwnFolder) {
    Fixture fixture;
    // The output folder is empty, so the next resolved folder is the one a start folder has to be.
    fixture.WithPaths("", "D:\\Captures");
    fixture.agent.Succeed(AgentOp::PickFolder, {}, {std::string()});
    fixture.Post(games_api::kChoosePath);

    ASSERT_EQ(fixture.Calls(AgentOp::PickFolder), 1u);
    const AgentFrame& request = fixture.agent.requests()[0];
    ASSERT_EQ(request.strings.size(), 1u);
    EXPECT_EQ(request.strings[0], "D:\\Captures") << "a start folder is admitted against the agent's roots";
    EXPECT_EQ(request.fields[0], 0);
}

TEST(WebUiGamesRoutes, AChoiceWithoutFoldersIsUnavailable) {
    Fixture fixture;
    const HttpResponse response = fixture.Post(games_api::kChoosePath);
    EXPECT_EQ(response.status, 503);
    EXPECT_EQ(ErrorCode(response), games_api::kUnavailableCode);
    EXPECT_NE(ErrorMessage(response).find("could not read its folders"), std::string::npos);
    EXPECT_EQ(fixture.Calls(AgentOp::PickFolder), 0u);
}

TEST(WebUiGamesRoutes, AChoiceWithNoExecutableShowsTheFolderBesideTheReason) {
    Fixture fixture;
    fixture.WithPaths();
    fixture.agent.Succeed(AgentOp::PickFolder, {}, {"C:\\Games\\Empty"});
    fixture.agent.Refuse(AgentOp::FindGameExecutable, AgentStatus::Refused,
                         "No game executable was found (the install folder holds none).");

    const HttpResponse response = fixture.Post(games_api::kChoosePath);
    ASSERT_EQ(response.status, 200) << "a folder without an executable is an answer about the folder";
    JsonValue document;
    ASSERT_TRUE(ParseJson(response.body, document, JsonLimits{}).ok()) << response.body;
    EXPECT_FALSE(Flag(document, "cancelled"));
    EXPECT_FALSE(Flag(document, "found"));
    EXPECT_EQ(Text(document, "folder"), "C:\\Games\\Empty");
    EXPECT_NE(Text(document, "message").find("holds none"), std::string::npos) << Text(document, "message");
}

TEST(WebUiGamesRoutes, AChoicePreviewSuggestsTheNameAndTheLaunchLine) {
    Fixture fixture;
    fixture.WithPaths();
    fixture.WithProfiles({ProfileJson("Scripted Game", "other.exe", "", "safe", 0)});
    fixture.agent.Succeed(AgentOp::PickFolder, {}, {"C:\\Games\\Scripted Game"});
    fixture.agent.Succeed(AgentOp::FindGameExecutable,
                          {1, static_cast<int64_t>(ce::frontend::agent::SafetySuggestion::Safe)},
                          {"C:\\Games\\Scripted Game\\game.exe", "game.exe", "EasyAntiCheat.exe",
                           "EasyAntiCheat.exe is Easy Anti-Cheat's own file in this game's folder."});

    const HttpResponse response = fixture.Post(games_api::kChoosePath);
    ASSERT_EQ(response.status, 200);
    JsonValue document;
    ASSERT_TRUE(ParseJson(response.body, document, JsonLimits{}).ok()) << response.body;
    EXPECT_FALSE(Flag(document, "cancelled"));
    EXPECT_TRUE(Flag(document, "found"));
    const std::pair<const char*, const char*> expected[] = {
        {"folder", "C:\\Games\\Scripted Game"},
        {"executable", "C:\\Games\\Scripted Game\\game.exe"},
        {"selector", "game.exe"},
        // The folder's own name, made unique against the profiles that exist.
        {"name", "Scripted Game 2"},
        // The line the add writes, so the preview shows exactly that.
        {"launch", "\"C:\\Games\\Scripted Game\\game.exe\""},
        {"safety", "safe"},
        {"marker", "EasyAntiCheat.exe"},
        {"sentence", "EasyAntiCheat.exe is Easy Anti-Cheat's own file in this game's folder."},
    };
    for (const auto& pair : expected)
        EXPECT_EQ(Text(document, pair.first), pair.second) << pair.first;
    ASSERT_EQ(fixture.Calls(AgentOp::FindGameExecutable), 1u);
    const AgentFrame& find = fixture.agent.requests()[1];
    ASSERT_EQ(find.strings.size(), 1u);
    EXPECT_EQ(find.strings[0], "C:\\Games\\Scripted Game");
    EXPECT_EQ(find.fields[0], 0);
    ASSERT_EQ(fixture.lines.size(), 1u);
    EXPECT_NE(fixture.lines[0].find("choose: a folder was ranked"), std::string::npos) << fixture.lines[0];
}

// ---- the add -------------------------------------------------------------------------------------------------

TEST(WebUiGamesRoutes, TheAddWritesTheChangeSetAndNothingElse) {
    Fixture fixture;
    fixture.WithProfiles({});
    fixture.Applied(8);

    const HttpResponse response = fixture.Post(
        games_api::kAddPath,
        "{\"base_revision\":7,\"name\":\"Scripted Game\",\"executable\":\"C:\\\\Games\\\\Scripted Game\\\\game.exe\","
        "\"safety\":\"safe\"}");
    ASSERT_EQ(response.status, 200);
    JsonValue document;
    ASSERT_TRUE(ParseJson(response.body, document, JsonLimits{}).ok()) << response.body;
    EXPECT_EQ(Text(document, "name"), "Scripted Game");
    EXPECT_EQ(Number(document, "revision"), 8);
    EXPECT_EQ(Number(document, "request"), 77);

    EXPECT_EQ(fixture.runtime.applies, 1);
    const SettingsChange& change = fixture.runtime.last_change;
    EXPECT_EQ(change.profile, "Scripted Game");
    EXPECT_EQ(change.base_revision, 7u);
    ASSERT_EQ(change.values.size(), 4u) << "process, launch and the conservative capture route";
    EXPECT_EQ(change.values[0].key, "process");
    EXPECT_EQ(change.values[0].value, "game.exe") << "the selector a profile matches its game by";
    EXPECT_EQ(change.values[1].key, "launch");
    EXPECT_EQ(change.values[1].value, "\"C:\\Games\\Scripted Game\\game.exe\"");
    EXPECT_EQ(change.values[2].key, "video_capture");
    EXPECT_EQ(change.values[2].value, "wgc");
    EXPECT_EQ(change.values[3].key, "dll_injection");
    EXPECT_EQ(change.values[3].value, "never");
    EXPECT_TRUE(change.removed.empty()) << "an add removes nothing";
    ASSERT_EQ(fixture.lines.size(), 1u);
    EXPECT_NE(fixture.lines[0].find("added a profile (4 settings)"), std::string::npos) << fixture.lines[0];
    EXPECT_EQ(fixture.lines[0].find("Scripted Game"), std::string::npos) << "no log line carries a profile's name";
}

TEST(WebUiGamesRoutes, TheAddWithoutASuggestionWritesOnlyTheSelectorAndTheCommand) {
    Fixture fixture;
    fixture.WithProfiles({});
    fixture.Applied();
    fixture.Post(games_api::kAddPath,
                 "{\"base_revision\":7,\"name\":\"Typed\",\"executable\":\"C:\\\\Games\\\\Typed\\\\typed.exe\","
                 "\"safety\":\"none\"}");
    ASSERT_EQ(fixture.runtime.applies, 1);
    ASSERT_EQ(fixture.runtime.last_change.values.size(), 2u);
    EXPECT_EQ(fixture.runtime.last_change.values[0].key, "process");
    EXPECT_EQ(fixture.runtime.last_change.values[1].key, "launch");
}

TEST(WebUiGamesRoutes, TheAddMakesTheNameUnique) {
    Fixture fixture;
    fixture.WithProfiles({ProfileJson("Typed", "a.exe", "", "safe", 0)});
    fixture.Applied();
    const HttpResponse response = fixture.Post(
        games_api::kAddPath, "{\"base_revision\":7,\"name\":\"Typed\",\"executable\":\"C:\\\\Games\\\\B\\\\typed.exe\"}");
    JsonValue document;
    ASSERT_TRUE(ParseJson(response.body, document, JsonLimits{}).ok()) << response.body;
    EXPECT_EQ(Text(document, "name"), "Typed 2") << "a taken name gets a number instead of a refusal";
    EXPECT_EQ(fixture.runtime.last_change.profile, "Typed 2");
}

TEST(WebUiGamesRoutes, ARefusedAddSaysWhyAndWritesNothing) {
    Fixture fixture;
    fixture.WithProfiles({});
    fixture.runtime.apply_result.outcome = SettingsApplyOutcome::Refused;
    fixture.runtime.apply_result.diagnostics.push_back(
        SettingsDiagnostic{true, "process", "The value of process is not a file name this build accepts."});

    const HttpResponse response = fixture.Post(
        games_api::kAddPath, "{\"base_revision\":7,\"name\":\"Typed\",\"executable\":\"C:\\\\Games\\\\Typed\\\\typed.exe\"}");
    EXPECT_EQ(response.status, 422);
    EXPECT_EQ(ErrorCode(response), games_api::kRefusedCode);
    EXPECT_EQ(ErrorMessage(response), "The value of process is not a file name this build accepts.");
    JsonValue document;
    ASSERT_TRUE(ParseJson(response.body, document, JsonLimits{}).ok()) << response.body;
    EXPECT_EQ(Number(document, "revision"), -1) << "a refusal carries no revision to apply against";
    ASSERT_EQ(fixture.lines.size(), 1u);
    EXPECT_NE(fixture.lines[0].find("refused: add/refused"), std::string::npos) << fixture.lines[0];
}

TEST(WebUiGamesRoutes, AnAddOverAMovedFileIsTheEditorsConflict) {
    Fixture fixture;
    fixture.WithProfiles({});
    fixture.runtime.apply_result.outcome = SettingsApplyOutcome::Conflict;
    fixture.runtime.apply_result.revision = 9;

    const HttpResponse response = fixture.Post(
        games_api::kAddPath, "{\"base_revision\":7,\"name\":\"Typed\",\"executable\":\"C:\\\\Games\\\\Typed\\\\typed.exe\"}");
    EXPECT_EQ(response.status, 409);
    EXPECT_EQ(ErrorCode(response), games_api::kConflictCode);
    JsonValue document;
    ASSERT_TRUE(ParseJson(response.body, document, JsonLimits{}).ok()) << response.body;
    EXPECT_EQ(Number(document, "revision"), 9);
    EXPECT_NE(Text(document, "message").find("Reload"), std::string::npos) << Text(document, "message");
}

TEST(WebUiGamesRoutes, AGameThatAlreadyHasAProfileIsNotAddedAgain) {
    Fixture fixture;
    fixture.WithProfiles({ProfileJson("Half-Life 2", "C:\\Games\\HL2\\hl2.exe", "", "safe", 0)});
    const HttpResponse response = fixture.Post(
        games_api::kAddPath, "{\"base_revision\":7,\"name\":\"Again\",\"executable\":\"C:\\\\Games\\\\HL2\\\\hl2.exe\"}");
    EXPECT_EQ(response.status, 409);
    EXPECT_EQ(ErrorCode(response), games_api::kAlreadyAddedCode);
    EXPECT_NE(ErrorMessage(response).find("Half-Life 2"), std::string::npos) << ErrorMessage(response);
    EXPECT_EQ(fixture.runtime.applies, 0) << "nothing is written for a game that is already set up";
}

TEST(WebUiGamesRoutes, TheAddRefusesABodyItCannotWrite) {
    Fixture fixture;
    fixture.WithProfiles({});
    struct Row {
        const char* body;
        const char* message;
    };
    const Row rows[] = {
        {"", "Send {"},
        {"[]", "Send {"},
        {"{\"name\":\"x\",\"executable\":\"C:\\\\g.exe\"}", "Say which settings revision"},
        {"{\"base_revision\":7,\"executable\":\"\"}", "Enter the game's program"},
        {"{\"base_revision\":7,\"executable\":\"a\\\"b.exe\"}", "quotation mark"},
        {"{\"base_revision\":7,\"executable\":\"C:\\\\Games\\\\\"}", "program file, not its folder"},
        {"{\"base_revision\":7,\"name\":5,\"executable\":\"C:\\\\g.exe\"}", "\"name\" must be a profile name"},
        {"{\"base_revision\":7,\"executable\":\"C:\\\\g.exe\",\"safety\":\"maybe\"}", "\"safety\" is"},
    };
    for (const Row& row : rows) {
        const HttpResponse response = fixture.Post(games_api::kAddPath, row.body);
        EXPECT_EQ(response.status, 400) << row.body;
        EXPECT_EQ(ErrorCode(response), games_api::kInvalidBodyCode) << row.body;
        EXPECT_NE(ErrorMessage(response).find(row.message), std::string::npos)
            << row.body << " -> " << ErrorMessage(response);
    }
    EXPECT_EQ(fixture.runtime.applies, 0) << "a body this route cannot read is never written";
}

// ---- the envelope --------------------------------------------------------------------------------------------

TEST(WebUiGamesRoutes, EveryAddressAnswersOnlyItsOwnMethod) {
    Fixture fixture;
    fixture.WithProfiles({});
    fixture.agent.Succeed(AgentOp::DiscoverGames, {0, 0, 0, 0, 0, 0}, {});
    EXPECT_EQ(fixture.Post(games_api::kListPath).status, 405);
    EXPECT_EQ(ErrorCode(fixture.Post(games_api::kListPath)), "method_not_allowed");
    EXPECT_EQ(fixture.Get(games_api::kRescanPath).status, 405);
    EXPECT_EQ(fixture.Get(games_api::kChoosePath).status, 405);
    EXPECT_EQ(fixture.Get(games_api::kAddPath).status, 405);
    // A HEAD reads the listing like a GET and the serializer drops the body, as the camera route does.
    EXPECT_EQ(fixture.Exchange(Request("HEAD", games_api::kListPath)).status, 200);
    EXPECT_EQ(fixture.Calls(AgentOp::DiscoverGames), 1u) << "only the HEAD read the scan";
}

TEST(WebUiGamesRoutes, AnAddressBesideThePageIsNotOurs) {
    Fixture fixture;
    HttpResponse response;
    EXPECT_FALSE(fixture.routes.Handle(Request("GET", "api/v1/gamess"), "api/v1/gamess", response));
    EXPECT_FALSE(fixture.routes.Handle(Request("GET", "api/v1/games/near"), "api/v1/games/near", response));
    EXPECT_FALSE(fixture.routes.Handle(Request("GET", "api/v1/camera/preview"), "api/v1/camera/preview", response));
}

TEST(WebUiGamesRoutes, TheRouterServesTheGamesPaths) {
    FakeRuntime runtime;
    FakeAgent agent;
    runtime.agent = &agent;
    agent.Succeed(AgentOp::DiscoverGames, {0, 0, 0, 0, 0, 0}, {});
    MemoryPreferencesStore preferences;
    AssetBundle assets;
    std::string error;
    ASSERT_TRUE(assets.Parse(PackBundleForTest({{"index.html", "<html></html>"}}), error)) << error;
    WebUiRouter router(runtime, assets, preferences);
    RouteContext context;
    context.api_version = "2.3";

    HttpResponse served;
    EXPECT_EQ(router.Handle(Request("GET", games_api::kListPath), context, served), RouteOutcome::Handled);
    EXPECT_EQ(served.status, 200);
    HttpResponse unknown;
    EXPECT_EQ(router.Handle(Request("GET", "/api/v1/gamesx"), context, unknown), RouteOutcome::Handled);
    EXPECT_EQ(unknown.status, 404);
}

// ---- the assumptions the page rests on ------------------------------------------------------------------------

TEST(WebUiGamesRoutes, NoMarkerNameIsInBothHalvesOfTheTable) {
    // The posture sentence asks the table without knowing whether the walk met a file or a folder (the wire's record
    // carries only the name), so a name in both halves would make the sentence depend on the order the two asks happen in.
    size_t count = 0;
    const ce::frontend::agent::AntiCheatMarker* markers = ce::frontend::agent::AntiCheatMarkers(count);
    ASSERT_GT(count, 0u);
    for (size_t left = 0; left < count; ++left) {
        for (size_t right = 0; right < count; ++right) {
            if (left == right || markers[left].directory == markers[right].directory)
                continue;
            EXPECT_NE(std::wstring(markers[left].name), std::wstring(markers[right].name))
                << "one name is both a file and a folder entry";
        }
    }
}

TEST(WebUiGamesRoutes, ThePageModuleNamesEveryPathTheContractDeclares) {
    const std::string header = ReadRepositoryFile(kWireHeaderPath);
    ASSERT_FALSE(header.empty()) << "the wire header is missing at " << kWireHeaderPath;
    const std::string page = ReadRepositoryFile(kPagePath);
    ASSERT_FALSE(page.empty()) << "the Games page is missing at " << kPagePath;
    const char* names[] = {"kListPath", "kRescanPath", "kChoosePath", "kAddPath"};
    for (const char* name : names) {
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
    // The page is a page module the shell mounts, not a card source and not a placeholder.
    EXPECT_NE(page.find("ce.games = {"), std::string::npos) << "the module exports nothing the shell can mount";
    EXPECT_NE(page.find("mount: mount"), std::string::npos) << "the module has no mount";
    EXPECT_NE(page.find("textContent"), std::string::npos)
        << "every string on the page goes through the one text sink (js/dom.js)";
}

TEST(WebUiGamesRoutes, TheShellMountsTheGamesPageInsteadOfItsPlaceholder) {
    const std::string shell = ReadRepositoryFile(kShellPath);
    ASSERT_FALSE(shell.empty()) << "the shell is missing at " << kShellPath;
    EXPECT_NE(shell.find("ce.games"), std::string::npos) << "boot.js mounts no Games page";
    EXPECT_EQ(shell.find("Game profiles cannot be edited here yet"), std::string::npos)
        << "the placeholder sentence is still in the shell";
    const std::string index = ReadRepositoryFile(kIndexPath);
    ASSERT_FALSE(index.empty()) << "the index document is missing at " << kIndexPath;
    EXPECT_NE(index.find("js/games.js"), std::string::npos) << "the page module is never loaded";
}

}  // namespace
