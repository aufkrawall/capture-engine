// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The Games page's writes: the change set of an add and of a capture switch, every refusal that writes nothing, and the
// editor's own conflict. The fixture lives in tests/webui_games_test.h.
#include "frontend/webui/webui_games_routes.h"

#include "frontend/agent/agent_link.h"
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

#include "tests/webui_games_test.h"

using namespace ce::frontend::webui::games_test;

// ---- the add -------------------------------------------------------------------------------------------------

namespace {

using Edits = std::vector<std::pair<std::string, std::string>>;

constexpr const char* kWithout = ",\"injection\":false,\"capture\":\"dxgi_dup\"}";

std::string AddBody(const std::string& name, const std::string& executable, const std::string& tail = kWithout) {
    return "{\"base_revision\":7,\"name\":\"" + Escaped(name) + "\",\"executable\":\"" + Escaped(executable) + "\"" +
           tail;
}

Edits Written(const Fixture& fixture) {
    Edits written;
    for (const auto& edit : fixture.runtime.last_change.values)
        written.emplace_back(edit.key, edit.value);
    return written;
}

}  // namespace

TEST(WebUiGamesRoutes, TheAddWritesTheChangeSetAndNothingElse) {
    Fixture fixture;
    fixture.WithProfiles({});
    fixture.Applied(8);

    const HttpResponse response =
        fixture.Post(games_api::kAddPath, AddBody("Scripted Game", "C:\\Games\\Scripted Game\\game.exe"));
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
    // A profile without video_capture records no video, so the method is part of every add.
    EXPECT_EQ(Written(fixture), (Edits{{"process", "game.exe"},
                                       {"launch", "\"C:\\Games\\Scripted Game\\game.exe\""},
                                       {"video_capture", "dxgi_dup"},
                                       {"dll_injection", "never"}}));
    EXPECT_TRUE(change.removed.empty()) << "an add removes nothing";
    ASSERT_EQ(fixture.lines.size(), 1u);
    EXPECT_NE(fixture.lines[0].find("added a profile (capture=dxgi_dup, injection=off)"), std::string::npos)
        << fixture.lines[0];
    EXPECT_EQ(fixture.lines[0].find("Scripted Game"), std::string::npos) << "no log line carries a profile's name";
}

TEST(WebUiGamesRoutes, AnAddWithInjectionSaysSoInTheProfile) {
    Fixture fixture;
    fixture.WithProfiles({});
    fixture.Applied();
    fixture.Post(games_api::kAddPath,
                 AddBody("Typed", "C:\\Games\\Typed\\typed.exe", ",\"injection\":true,\"capture\":\"inject\"}"));
    EXPECT_EQ(Written(fixture), (Edits{{"process", "typed.exe"},
                                       {"launch", "\"C:\\Games\\Typed\\typed.exe\""},
                                       {"video_capture", "inject"},
                                       {"dll_injection", "always"}}));
}

TEST(WebUiGamesRoutes, AnAddKeepsTheStoresOwnStartCommand) {
    Fixture fixture;
    fixture.WithProfiles({});
    fixture.Applied();
    fixture.Post(games_api::kAddPath,
                 AddBody("Stored", "C:\\Games\\Stored\\stored.exe",
                         ",\"launch\":\"com.epicgames.launcher://apps/x?action=launch\"" + std::string(kWithout)));
    const Edits written = Written(fixture);
    ASSERT_EQ(written.size(), 4u);
    EXPECT_EQ(written[1].first, "launch");
    EXPECT_EQ(written[1].second, "com.epicgames.launcher://apps/x?action=launch");
}

TEST(WebUiGamesRoutes, TheAddMakesTheNameUnique) {
    Fixture fixture;
    fixture.WithProfiles({ProfileJson("Typed", "a.exe", "", "safe", 0)});
    fixture.Applied();
    const HttpResponse response = fixture.Post(games_api::kAddPath, AddBody("Typed", "C:\\Games\\B\\typed.exe"));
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

    const HttpResponse response = fixture.Post(games_api::kAddPath, AddBody("Typed", "C:\\Games\\Typed\\typed.exe"));
    EXPECT_EQ(response.status, 422);
    EXPECT_EQ(ErrorCode(response), games_api::kRefusedCode);
    EXPECT_EQ(ErrorMessage(response), "The value of process is not a file name this build accepts.");
    JsonValue document;
    ASSERT_TRUE(ParseJson(response.body, document, JsonLimits{}).ok()) << response.body;
    EXPECT_EQ(Number(document, "revision"), -1) << "a refusal carries no revision to apply against";
    ASSERT_EQ(fixture.lines.size(), 1u);
    EXPECT_NE(fixture.lines[0].find("refused: add/refused"), std::string::npos) << fixture.lines[0];
}

TEST(WebUiGamesRoutes, AWriteOverAMovedFileIsTheEditorsConflict) {
    Fixture fixture;
    fixture.WithProfiles({ProfileJson("Mine", "mine.exe", "", "safe", 0)});
    fixture.runtime.apply_result.outcome = SettingsApplyOutcome::Conflict;
    fixture.runtime.apply_result.revision = 9;

    for (const HttpResponse& response :
         {fixture.Post(games_api::kAddPath, AddBody("Typed", "C:\\Games\\Typed\\typed.exe")),
          fixture.Post(games_api::kCapturePath, "{\"base_revision\":7,\"name\":\"Mine\"" + std::string(kWithout))}) {
        EXPECT_EQ(response.status, 409);
        EXPECT_EQ(ErrorCode(response), games_api::kConflictCode);
        JsonValue document;
        ASSERT_TRUE(ParseJson(response.body, document, JsonLimits{}).ok()) << response.body;
        EXPECT_EQ(Number(document, "revision"), 9);
        EXPECT_NE(Text(document, "message").find("try again"), std::string::npos) << Text(document, "message");
    }
}

TEST(WebUiGamesRoutes, AGameThatAlreadyHasAProfileIsNotAddedAgain) {
    Fixture fixture;
    fixture.WithProfiles({ProfileJson("Half-Life 2", "C:\\Games\\HL2\\hl2.exe", "", "safe", 0)});
    const HttpResponse response = fixture.Post(games_api::kAddPath, AddBody("Again", "C:\\Games\\HL2\\hl2.exe"));
    EXPECT_EQ(response.status, 409);
    EXPECT_EQ(ErrorCode(response), games_api::kAlreadyAddedCode);
    EXPECT_NE(ErrorMessage(response).find("Half-Life 2"), std::string::npos) << ErrorMessage(response);
    EXPECT_EQ(fixture.runtime.applies, 0) << "nothing is written for a game that is already set up";
}

TEST(WebUiGamesRoutes, TheAddRefusesABodyItCannotWrite) {
    Fixture fixture;
    fixture.WithProfiles({});
    struct Row {
        std::string body;
        const char* message;
    };
    const Row rows[] = {
        {"", "not valid JSON"},
        {"[]", "not valid JSON"},
        {"{\"name\":\"x\",\"executable\":\"C:\\\\g.exe\"}", "Say which settings revision"},
        {AddBody("x", ""), "Enter the game's program"},
        {AddBody("x", "a\"b.exe"), "quotation mark"},
        {AddBody("x", "C:\\Games\\"), "program file, not its folder"},
        {"{\"base_revision\":7,\"name\":5,\"executable\":\"C:\\\\g.exe\"}", "\"name\" must be text"},
        {AddBody("x", "C:\\g.exe", ",\"launch\":\"a\\nb\"" + std::string(kWithout)), "one line of text"},
        // Whether Capture Engine loads into a game is never decided by leaving a field out.
        {AddBody("x", "C:\\g.exe", "}"), "with or without injection"},
        {AddBody("x", "C:\\g.exe", ",\"injection\":false}"), "how this game's video is captured"},
        {AddBody("x", "C:\\g.exe", ",\"injection\":false,\"capture\":\"gdi\"}"), "how this game's video is captured"},
        {AddBody("x", "C:\\g.exe", ",\"injection\":false,\"capture\":\"inject\"}"), "needs injection"},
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

// ---- the capture switch --------------------------------------------------------------------------------------

TEST(WebUiGamesRoutes, TheCaptureSwitchWritesBothFactsAndNothingElse) {
    Fixture fixture;
    fixture.WithProfiles({ProfileJson("Mine", "mine.exe", "", "safe", 3)});
    fixture.Applied(8);
    const HttpResponse response =
        fixture.Post(games_api::kCapturePath,
                     "{\"base_revision\":7,\"name\":\"mine\",\"injection\":true,\"capture\":\"wgc\"}");
    ASSERT_EQ(response.status, 200) << response.body;
    EXPECT_EQ(fixture.runtime.last_change.profile, "Mine") << "the profile's own spelling";
    EXPECT_EQ(fixture.runtime.last_change.base_revision, 7u);
    EXPECT_EQ(Written(fixture), (Edits{{"video_capture", "wgc"}, {"dll_injection", "always"}}))
        << "the overlay can run in a game whose video is captured without it";
    EXPECT_TRUE(fixture.runtime.last_change.removed.empty());
    ASSERT_EQ(fixture.lines.size(), 1u);
    EXPECT_EQ(fixture.lines[0].find("Mine"), std::string::npos) << fixture.lines[0];
}

TEST(WebUiGamesRoutes, TheCaptureSwitchRefusesWhatItCannotWrite) {
    Fixture fixture;
    fixture.WithProfiles({ProfileJson("Mine", "mine.exe", "", "safe", 0)});
    const auto post = [&fixture](const std::string& fields) {
        return fixture.Post(games_api::kCapturePath, "{\"base_revision\":7," + fields + "}").status;
    };
    EXPECT_EQ(post("\"name\":\"Other\",\"injection\":false,\"capture\":\"wgc\""), 404);
    EXPECT_EQ(post("\"injection\":false,\"capture\":\"wgc\""), 400);
    EXPECT_EQ(post("\"name\":\"Mine\",\"capture\":\"wgc\""), 400);
    EXPECT_EQ(post("\"name\":\"Mine\",\"injection\":false,\"capture\":\"inject\""), 400);
    EXPECT_EQ(fixture.runtime.applies, 0);
}
