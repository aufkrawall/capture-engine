// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The Games page's add: the change set one press writes, every refusal that writes nothing, and the editor's own
// conflict. The fixture lives in tests/webui_games_test.h.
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

#include "tests/webui_games_test.h"

using namespace ce::frontend::webui::games_test;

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
    const HttpResponse response =
        fixture.Post(games_api::kAddPath,
                     "{\"base_revision\":7,\"name\":\"Typed\",\"executable\":\"C:\\\\Games\\\\B\\\\typed.exe\"}");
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

    const HttpResponse response =
        fixture.Post(games_api::kAddPath,
                     "{\"base_revision\":7,\"name\":\"Typed\",\"executable\":\"C:\\\\Games\\\\Typed\\\\typed.exe\"}");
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

    const HttpResponse response =
        fixture.Post(games_api::kAddPath,
                     "{\"base_revision\":7,\"name\":\"Typed\",\"executable\":\"C:\\\\Games\\\\Typed\\\\typed.exe\"}");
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
    const HttpResponse response =
        fixture.Post(games_api::kAddPath,
                     "{\"base_revision\":7,\"name\":\"Again\",\"executable\":\"C:\\\\Games\\\\HL2\\\\hl2.exe\"}");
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
