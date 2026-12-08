// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The Games page's listing and its folder choice: the document the routes answer, the cache-only read, the
// rescan that walks once, and the picker's three answers. The fixture lives in tests/webui_games_test.h, and
// the add's own rows are in tests/test_webui_games_add.cpp.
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
    // The posture sentence is the scan's own wording (discovery_markers.cpp), rebuilt from the table rather than
    // written a second time for this page.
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
    EXPECT_NE(fixture.lines[0].find("[WebUI.Games] rescan: 2 games, generation 5"), std::string::npos)
        << fixture.lines[0];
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

TEST(WebUiGamesRoutes, APathSelectorOutranksAFileNameWhateverTheFilesOrder) {
    Fixture fixture;
    // The loader picks the most specific selector, not the first one: with a bare file name listed first, a game under
    // Modded\ is still the Modded profile's.
    fixture.WithProfiles({ProfileJson("Generic", "game.exe", "\"C:\\Games\\Generic\\game.exe\"", "safe", 0),
                          ProfileJson("Modded", "Modded\\game.exe", "\"C:\\Games\\Modded\\game.exe\"", "safe", 0)});
    fixture.agent.Succeed(AgentOp::DiscoverGames, {0, 1, 0, 0, 1, 1},
                          {Record("E:\\Games\\Modded\\game.exe", "game.exe", "steam", "none", ""), "Modded Game"});

    const HttpResponse response = fixture.Get(games_api::kListPath);
    ASSERT_EQ(response.status, 200);
    EXPECT_EQ(ProfileOfGame(response, 0), "Modded")
        << "a path selector outranks a bare file name, which is what the loader does";
}

TEST(WebUiGamesRoutes, TwoEquallySpecificSelectorsGiveTheLaterProfile) {
    Fixture fixture;
    // Equal specificity is the loader's other half: the later profile in the file wins, so the page must not show the
    // first one it meets.
    fixture.WithProfiles({ProfileJson("First", "game.exe", "\"C:\\Games\\First\\game.exe\"", "safe", 0),
                          ProfileJson("Second", "game.exe", "\"C:\\Games\\Second\\game.exe\"", "safe", 0)});
    fixture.agent.Succeed(AgentOp::DiscoverGames, {0, 1, 0, 0, 1, 1},
                          {Record("C:\\Games\\Anywhere\\game.exe", "game.exe", "steam", "none", ""), "Some Game"});

    const HttpResponse response = fixture.Get(games_api::kListPath);
    ASSERT_EQ(response.status, 200);
    EXPECT_EQ(ProfileOfGame(response, 0), "Second") << "on equal specificity the later profile is the one that applies";
}

TEST(WebUiGamesRoutes, AWindowTitleNeverClaimsAGame) {
    Fixture fixture;
    // A title that reads exactly like a file name: the snapshot keeps the two selectors apart, and the loader decides a
    // process's identity from its image name and path alone, so this profile names no game.
    fixture.WithProfiles({TitleOnlyProfileJson("Titled", "game.exe", "\"C:\\Games\\Titled\\game.exe\"", "safe", 0)});
    fixture.agent.Succeed(AgentOp::DiscoverGames, {0, 1, 0, 0, 1, 1},
                          {Record("C:\\Games\\Anywhere\\game.exe", "game.exe", "steam", "none", ""), "Some Game"});

    const HttpResponse response = fixture.Get(games_api::kListPath);
    ASSERT_EQ(response.status, 200);
    EXPECT_EQ(ProfileOfGame(response, 0), "<none>")
        << "a window title is not a process selector, even when it spells one";
}

TEST(WebUiGamesRoutes, AListOfExactlyTheCapIsNotTruncated) {
    Fixture fixture;
    fixture.WithProfiles({});
    fixture.agent.Answer(AgentOp::DiscoverGames,
                         [](const AgentFrame& request) { return GamesPage(games_api::kMaxGames, request); });

    const HttpResponse response = fixture.Get(games_api::kListPath);
    ASSERT_EQ(response.status, 200);
    JsonValue document;
    ASSERT_TRUE(ParseJson(response.body, document, LimitsFor(response.body)).ok()) << response.body;
    const JsonValue* games = document.Member("games");
    ASSERT_NE(games, nullptr);
    EXPECT_EQ(games->items.size(), games_api::kMaxGames) << "the document holds every game there is";
    EXPECT_FALSE(Flag(document, "truncated")) << "exactly the cap leaves nothing out, so the page must not say it did";
}

TEST(WebUiGamesRoutes, AListPastTheCapSaysItIsTruncated) {
    Fixture fixture;
    fixture.WithProfiles({});
    fixture.agent.Answer(AgentOp::DiscoverGames,
                         [](const AgentFrame& request) { return GamesPage(games_api::kMaxGames + 1, request); });

    const HttpResponse response = fixture.Get(games_api::kListPath);
    ASSERT_EQ(response.status, 200);
    JsonValue document;
    ASSERT_TRUE(ParseJson(response.body, document, LimitsFor(response.body)).ok()) << response.body;
    const JsonValue* games = document.Member("games");
    ASSERT_NE(games, nullptr);
    EXPECT_EQ(games->items.size(), games_api::kMaxGames);
    EXPECT_TRUE(Flag(document, "truncated")) << "the one game past the cap is what makes the document short";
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

TEST(WebUiGamesRoutes, RemoveProfileDeletesExistingProfileAndHandlesNotFoundAndConflict) {
    Fixture fixture;
    fixture.WithProfiles({ProfileJson("Cyber Game", "cyber.exe", "\"C:\\Games\\cyber.exe\"", "safe", 2)});

    // Missing profile returns 404.
    const HttpResponse missing = fixture.Post(games_api::kRemovePath, "{\"base_revision\":4,\"name\":\"Unknown\"}");
    EXPECT_EQ(missing.status, 404);
    EXPECT_EQ(fixture.runtime.profile_removals, 0);

    // Existing profile delegates to runtime_.RemoveProfile and answers 200 with revision.
    fixture.runtime.remove_profile_result.outcome = ce::frontend::webui::SettingsApplyOutcome::Applied;
    fixture.runtime.remove_profile_result.revision = 5;
    fixture.runtime.remove_profile_result.request = 17;
    const HttpResponse ok = fixture.Post(games_api::kRemovePath, "{\"base_revision\":4,\"name\":\"cyber game\"}");
    ASSERT_EQ(ok.status, 200) << ok.body;
    EXPECT_EQ(fixture.runtime.profile_removals, 1);
    EXPECT_EQ(fixture.runtime.last_removed_profile, "Cyber Game");
    EXPECT_EQ(fixture.runtime.last_removed_revision, 4u);
    JsonValue doc;
    ASSERT_TRUE(ParseJson(ok.body, doc, JsonLimits{}).ok());
    EXPECT_EQ(Text(doc, "name"), "Cyber Game");

    // Conflict answers 409 with current revision.
    fixture.runtime.remove_profile_result.outcome = ce::frontend::webui::SettingsApplyOutcome::Conflict;
    fixture.runtime.remove_profile_result.revision = 9;
    const HttpResponse conflict = fixture.Post(games_api::kRemovePath, "{\"base_revision\":4,\"name\":\"Cyber Game\"}");
    EXPECT_EQ(conflict.status, 409);
}
