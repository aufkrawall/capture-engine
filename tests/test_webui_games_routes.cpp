// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The Games page's listing and its program choice: the document the routes answer, the cache-only read, the
// rescan that walks once, and the picker's three answers. The fixture lives in tests/webui_games_test.h, and
// the add's own rows are in tests/test_webui_games_add.cpp.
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

// ---- the listing ---------------------------------------------------------------------------------------------

TEST(WebUiGamesRoutes, TheListingCarriesTheScansGamesAndTheProfiles) {
    Fixture fixture;
    fixture.WithProfiles(
        {ProfileJson("Half-Life 2", "hl2.exe", "\"C:\\Games\\Half-Life 2\\hl2.exe\" -novid", "safe", 2, "dxgi_dup")});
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
    EXPECT_EQ(Text(profiles->items[0], "capture"), "dxgi_dup");
    EXPECT_EQ(Number(profiles->items[0], "overrides"), 2) << "the count of what the profile overrides itself";

    const JsonValue* games = document.Member("games");
    ASSERT_NE(games, nullptr);
    ASSERT_EQ(games->items.size(), 2u);
    const JsonValue& first = games->items[0];
    EXPECT_EQ(Text(first, "name"), "Half-Life 2");
    EXPECT_EQ(Text(first, "executable"), "C:\\Games\\Half-Life 2\\hl2.exe");
    EXPECT_EQ(Text(first, "selector"), "hl2.exe");
    EXPECT_EQ(Text(first, "launcher"), "steam");
    EXPECT_EQ(Text(first, "launch"), "") << "starting the program is enough";
    EXPECT_EQ(Text(first, "profile"), "Half-Life 2") << "the profile whose selector names this game";
    EXPECT_EQ(Text(games->items[1], "launch"), "com.epicgames.launcher://apps/other") << "the store starts this one";
    // Nothing in the document says a game has no anti-cheat software: no file proves that, so nothing claims it.
    for (const char* claim : {"safety", "marker", "sentence"})
        EXPECT_EQ(first.Member(claim), nullptr) << claim;
    const JsonValue* profile_of_second = games->items[1].Member("profile");
    ASSERT_NE(profile_of_second, nullptr);
    EXPECT_EQ(profile_of_second->kind, JsonKind::Null);
}

TEST(WebUiGamesRoutes, TheListingAsksForTheCacheAndNeverWalks) {
    Fixture fixture;
    fixture.WithProfiles({});
    // Two pages of one scan: the second answer carries the last entry and says the list ends.
    fixture.agent.Answer(AgentOp::DiscoverGames, [](const AgentFrame& request) {
        EXPECT_EQ(request.strings.size(), 0u) << "the machine is the agent's own, so a page names no root";
        if (request.fields[0] == 0)
            return Page({1, 1, 1, 0, 2, 3}, {Record("C:\\Games\\A\\a.exe", "a.exe", "steam"), "A"});
        return Page({0, 1, 0, 0, 2, 3}, {Record("C:\\Games\\B\\b.exe", "b.exe", "epic"), "B"});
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
                          {Record("C:\\Games\\A\\a.exe", "a.exe", "steam"), "A"});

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
            return Page({1, 1, 1, 0, 2, 5}, {Record("C:\\Games\\A\\a.exe", "a.exe", "steam"), "A"});
        return Page({0, 1, 0, 0, 2, 5}, {Record("C:\\Games\\B\\b.exe", "b.exe", "steam"), "B"});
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
        strings.push_back(Record("C:\\Games\\A\\a.exe", "a.exe", "steam"));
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
                          {Record("E:\\Games\\Modded\\game.exe", "game.exe", "steam"), "Modded Game"});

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
                          {Record("C:\\Games\\Anywhere\\game.exe", "game.exe", "steam"), "Some Game"});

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
                          {Record("C:\\Games\\Anywhere\\game.exe", "game.exe", "steam"), "Some Game"});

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

// ---- the program choice --------------------------------------------------------------------------------------

namespace {

JsonValue Chosen(Fixture& fixture) {
    const HttpResponse response = fixture.Post(games_api::kChoosePath);
    EXPECT_EQ(response.status, 200) << response.body;
    JsonValue document;
    EXPECT_TRUE(ParseJson(response.body, document, JsonLimits{}).ok()) << response.body;
    return document;
}

// The folder the ranking was asked about by the last request.
std::string RankedFolder(const Fixture& fixture) {
    const AgentFrame& request = fixture.agent.requests().back();
    return request.op == AgentOp::FindGameExecutable && request.strings.size() == 1 ? request.strings[0] : "<none>";
}

}  // namespace

TEST(WebUiGamesRoutes, AChoiceThatIsCancelledIsAnAnswer) {
    Fixture fixture;
    fixture.agent.Succeed(AgentOp::PickFolder, {}, {std::string()});

    const JsonValue document = Chosen(fixture);
    EXPECT_TRUE(Flag(document, "cancelled"));
    EXPECT_EQ(fixture.Calls(AgentOp::FindGameExecutable), 0u) << "a cancelled pick names no folder to rank";
    ASSERT_EQ(fixture.lines.size(), 1u);
    EXPECT_NE(fixture.lines[0].find("choose: cancelled"), std::string::npos) << fixture.lines[0];
}

TEST(WebUiGamesRoutes, TheChoiceAsksForAProgramAndNotForAFolder) {
    Fixture fixture;
    fixture.agent.Succeed(AgentOp::PickFolder, {}, {std::string()});
    Chosen(fixture);

    ASSERT_EQ(fixture.Calls(AgentOp::PickFolder), 1u);
    const AgentFrame& request = fixture.agent.requests()[0];
    ASSERT_EQ(request.fields.size(), 1u);
    EXPECT_EQ(request.fields[0], ce::frontend::agent::kPickProgram);
    ASSERT_EQ(request.strings.size(), 1u);
    EXPECT_EQ(request.strings[0], "") << "the first dialog opens without a stored start folder";

    // Picking a program remembers its parent folder for the next Browse press, and cancelling preserves it.
    fixture.agent.Succeed(AgentOp::PickFolder, {}, {"C:\\Games\\Cyberpunk\\bin\\x64\\Cyberpunk2077.exe"});
    fixture.agent.Refuse(AgentOp::FindGameExecutable, AgentStatus::Refused, "none");
    Chosen(fixture);
    EXPECT_EQ(fixture.preferences.prefs().last_program_dir, "C:\\Games\\Cyberpunk\\bin\\x64");

    fixture.agent.Succeed(AgentOp::PickFolder, {}, {std::string()});
    Chosen(fixture);
    ASSERT_EQ(fixture.Calls(AgentOp::PickFolder), 3u);
    const AgentFrame& third = fixture.agent.requests().back();
    ASSERT_EQ(third.strings.size(), 1u);
    EXPECT_EQ(third.strings[0], "C:\\Games\\Cyberpunk\\bin\\x64");
    EXPECT_EQ(fixture.preferences.prefs().last_program_dir, "C:\\Games\\Cyberpunk\\bin\\x64");
}

TEST(WebUiGamesRoutes, TheChosenProgramStandsAndABetterOneIsOnlySuggested) {
    Fixture fixture;
    fixture.WithProfiles({ProfileJson("Scripted Game", "other.exe", "", "safe", 0)});
    fixture.agent.Succeed(AgentOp::PickFolder, {}, {"C:\\Games\\Scripted Game\\start.exe"});
    fixture.agent.Succeed(AgentOp::FindGameExecutable, {1}, {"C:\\Games\\Scripted Game\\bin\\game.exe", "game.exe"});

    const JsonValue document = Chosen(fixture);
    EXPECT_FALSE(Flag(document, "cancelled"));
    EXPECT_EQ(Text(document, "executable"), "C:\\Games\\Scripted Game\\start.exe");
    EXPECT_EQ(Text(document, "suggested"), "C:\\Games\\Scripted Game\\bin\\game.exe");
    EXPECT_EQ(Text(document, "name"), "Scripted Game 2") << "the folder's own name, made unique";
    EXPECT_EQ(RankedFolder(fixture), "C:\\Games\\Scripted Game");
    ASSERT_EQ(fixture.lines.size(), 1u);
    EXPECT_EQ(fixture.lines[0].find("C:"), std::string::npos) << "no path in the log: " << fixture.lines[0];
}

TEST(WebUiGamesRoutes, AChoiceTheRankingAgreesWithOrCannotRankSuggestsNothing) {
    Fixture fixture;
    fixture.WithProfiles({ProfileJson("Mine", "game.exe", "", "safe", 0)});
    fixture.agent.Succeed(AgentOp::PickFolder, {}, {"C:\\Games\\Scripted Game\\Game.exe"});
    fixture.agent.Succeed(AgentOp::FindGameExecutable, {1}, {"C:\\Games\\Scripted Game\\game.exe", "game.exe"});
    JsonValue document = Chosen(fixture);
    EXPECT_EQ(document.Member("suggested")->kind, JsonKind::Null);
    EXPECT_EQ(Text(document, "profile"), "Mine") << "the page says at once that this game is already set up";

    fixture.agent.Refuse(AgentOp::FindGameExecutable, AgentStatus::Refused, "No game executable was found.");
    document = Chosen(fixture);
    EXPECT_EQ(Text(document, "executable"), "C:\\Games\\Scripted Game\\Game.exe") << "the person's choice stands";
    EXPECT_EQ(document.Member("suggested")->kind, JsonKind::Null);
}

// Strange Brigade: the ranking chose StrangeBrigade_Vulkan.exe and names StrangeBrigade_DX12.exe as another build, so
// choosing the DX12 program is a choice of build. It used to be told it "may only start the game".
TEST(WebUiGamesRoutes, ChoosingAnotherBuildOfTheGameSuggestsNothing) {
    Fixture fixture;
    fixture.WithProfiles({});
    fixture.agent.Succeed(AgentOp::PickFolder, {}, {"C:\\Games\\Brigade\\bin\\Brigade_DX12.exe"});
    fixture.agent.Succeed(AgentOp::FindGameExecutable, {3},
                          {"C:\\Games\\Brigade\\bin\\Brigade_Vulkan.exe", "Brigade_Vulkan.exe",
                           "C:\\Games\\Brigade\\bin\\Brigade_DX12.exe"});
    JsonValue document = Chosen(fixture);
    EXPECT_EQ(Text(document, "executable"), "C:\\Games\\Brigade\\bin\\Brigade_DX12.exe");
    EXPECT_EQ(document.Member("suggested")->kind, JsonKind::Null);

    // The starter beside them is still told about the build the ranking chose.
    fixture.agent.Succeed(AgentOp::PickFolder, {}, {"C:\\Games\\Brigade\\bin\\Brigade.exe"});
    document = Chosen(fixture);
    EXPECT_EQ(Text(document, "suggested"), "C:\\Games\\Brigade\\bin\\Brigade_Vulkan.exe");
}

TEST(WebUiGamesRoutes, TheSuggestedNameIsTheGamesFolderAndNotItsProgramFolder) {
    struct Row {
        const char* executable;
        const char* name;
        const char* ranked;
    };
    const Row rows[] = {
        {"C:\\Games\\Shooter\\Binaries\\Win64\\Shooter-Win64-Shipping.exe", "Shooter",
         "C:\\Games\\Shooter\\Binaries\\Win64"},
        {"D:\\Arena\\_retail_\\arena.exe", "Arena", "D:\\Arena\\_retail_"},
        // "D:" alone would be the folder that happens to be current on that drive.
        {"D:\\game.exe", "game", "D:\\"},
        {"D:\\bin\\tool.exe", "tool", "D:\\bin"},
    };
    for (const Row& row : rows) {
        Fixture fixture;
        fixture.WithProfiles({});
        fixture.agent.Succeed(AgentOp::PickFolder, {}, {row.executable});
        fixture.agent.Refuse(AgentOp::FindGameExecutable, AgentStatus::Refused, "nothing");
        EXPECT_EQ(Text(Chosen(fixture), "name"), row.name) << row.executable;
        EXPECT_EQ(RankedFolder(fixture), row.ranked) << row.executable;
    }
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
