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
#include "frontend/webui/webui_running_programs.h"
#include "tests/webui_fakes.h"

#include <gtest/gtest.h>

#include <windows.h>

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
    EXPECT_NE(fixture.lines[0].find("added a profile (capture=dxgi_dup, injection=off, running=no)"), std::string::npos)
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

// ---- several games at once -------------------------------------------------------------------------------------

namespace {

std::string Game(const std::string& name, const std::string& executable, const std::string& extra = std::string()) {
    return "{\"name\":\"" + Escaped(name) + "\",\"executable\":\"" + Escaped(executable) + "\"" + extra + "}";
}

std::string ManyBody(const std::vector<std::string>& games, const std::string& route = kWithout) {
    std::string body = "{\"base_revision\":7,\"games\":[";
    for (size_t index = 0; index < games.size(); ++index)
        body += (index == 0 ? "" : ",") + games[index];
    return body + "]" + route;
}

Edits WrittenOf(const SettingsChange& change) {
    Edits written;
    for (const auto& edit : change.values)
        written.emplace_back(edit.key, edit.value);
    return written;
}

}  // namespace

TEST(WebUiGamesRoutes, AddManyWritesEveryGameInOneCommit) {
    Fixture fixture;
    fixture.WithProfiles({});
    fixture.Applied(8);

    const HttpResponse response = fixture.Post(
        games_api::kAddManyPath,
        ManyBody({Game("One", "C:\\Games\\One\\one.exe"),
                  Game("Two", "C:\\Games\\Two\\two.exe", ",\"launch\":\"steam://rungameid/2\"")}));
    ASSERT_EQ(response.status, 200) << response.body;
    EXPECT_EQ(fixture.runtime.together_applies, 1) << "one commit, so the games are written all or none";
    EXPECT_EQ(fixture.runtime.applies, 0);
    EXPECT_EQ(fixture.runtime.last_together_revision, 7u);
    const std::vector<SettingsChange>& changes = fixture.runtime.last_changes;
    ASSERT_EQ(changes.size(), 2u);
    EXPECT_EQ(changes[0].profile, "One");
    // Each game becomes exactly what a single add writes, the one answer to the question included.
    EXPECT_EQ(WrittenOf(changes[0]), (Edits{{"process", "one.exe"},
                                            {"launch", "\"C:\\Games\\One\\one.exe\""},
                                            {"video_capture", "dxgi_dup"},
                                            {"dll_injection", "never"}}));
    EXPECT_EQ(changes[1].profile, "Two");
    EXPECT_EQ(WrittenOf(changes[1]), (Edits{{"process", "two.exe"},
                                            {"launch", "steam://rungameid/2"},
                                            {"video_capture", "dxgi_dup"},
                                            {"dll_injection", "never"}}));

    JsonValue document;
    ASSERT_TRUE(ParseJson(response.body, document, JsonLimits{}).ok()) << response.body;
    const JsonValue* added = document.Member("added");
    ASSERT_NE(added, nullptr);
    ASSERT_EQ(added->items.size(), 2u);
    EXPECT_EQ(Text(added->items[1], "executable"), "C:\\Games\\Two\\two.exe");
    EXPECT_EQ(Text(added->items[1], "name"), "Two");
    EXPECT_EQ(Number(document, "skipped"), 0);
    EXPECT_EQ(Number(document, "revision"), 8);
    EXPECT_EQ(Number(document, "request"), 77);
    ASSERT_EQ(fixture.lines.size(), 1u);
    EXPECT_NE(fixture.lines[0].find("added 2 profiles at once (skipped=0, running=0, capture=dxgi_dup, injection=off)"),
              std::string::npos)
        << fixture.lines[0];
    EXPECT_EQ(fixture.lines[0].find("One"), std::string::npos) << "no log line carries a profile's name";
}

TEST(WebUiGamesRoutes, AddManySkipsGamesThatAreSetUpAndKeepsNamesApart) {
    Fixture fixture;
    fixture.WithProfiles({ProfileJson("Half-Life 2", "C:\\Games\\HL2\\hl2.exe", "", "safe", 0),
                          ProfileJson("Game", "taken.exe", "", "safe", 0)});
    fixture.Applied();

    const HttpResponse response = fixture.Post(
        games_api::kAddManyPath,
        ManyBody({Game("Again", "C:\\Games\\HL2\\hl2.exe"), Game("Game", "C:\\Games\\A\\a.exe"),
                  Game("Game", "C:\\Games\\B\\b.exe"), Game("Twice", "D:\\Other\\A.EXE")},
                 ",\"injection\":true,\"capture\":\"inject\"}"));
    ASSERT_EQ(response.status, 200) << response.body;
    const std::vector<SettingsChange>& changes = fixture.runtime.last_changes;
    ASSERT_EQ(changes.size(), 2u) << "a set-up game and a second program of one name are skipped, not refused";
    EXPECT_EQ(changes[0].profile, "Game 2") << "unique against the profiles";
    EXPECT_EQ(changes[1].profile, "Game 3") << "and against the games of the same request";
    EXPECT_EQ(WrittenOf(changes[1]).back(), (std::pair<std::string, std::string>{"dll_injection", "always"}));
    JsonValue document;
    ASSERT_TRUE(ParseJson(response.body, document, JsonLimits{}).ok()) << response.body;
    EXPECT_EQ(Number(document, "skipped"), 2);
    EXPECT_NE(fixture.lines[0].find("added 2 profiles at once (skipped=2"), std::string::npos) << fixture.lines[0];
}

TEST(WebUiGamesRoutes, AddManyOfOnlySetUpGamesWritesNothing) {
    Fixture fixture;
    fixture.WithProfiles({ProfileJson("Half-Life 2", "C:\\Games\\HL2\\hl2.exe", "", "safe", 0)});
    const HttpResponse response =
        fixture.Post(games_api::kAddManyPath, ManyBody({Game("Again", "C:\\Games\\HL2\\hl2.exe")}));
    EXPECT_EQ(response.status, 409);
    EXPECT_EQ(ErrorCode(response), games_api::kAlreadyAddedCode);
    EXPECT_EQ(fixture.runtime.together_applies, 0);
}

TEST(WebUiGamesRoutes, AddManyRefusesTheWholeRequestForOneBadGame) {
    Fixture fixture;
    fixture.WithProfiles({});
    fixture.Applied();
    std::vector<std::string> too_many;
    for (size_t index = 0; index <= games_api::kMaxAddGames; ++index)
        too_many.push_back(Game("G", "C:\\G\\g" + std::to_string(index) + ".exe"));
    struct Row {
        std::string body;
        const char* message;
    };
    const Row rows[] = {
        {ManyBody({}), "at least one game"},
        {"{\"base_revision\":7" + std::string(kWithout), "at least one game"},
        {ManyBody({Game("A", "C:\\A\\a.exe"), Game("B", "C:\\B\\")}), "program file, not its folder"},
        {ManyBody({Game("A", "C:\\A\\a.exe"), "5"}), "has to be an object"},
        {ManyBody({Game("A", "C:\\A\\a.exe")}, "}"), "with or without injection"},
        {ManyBody({Game("A", "C:\\A\\a.exe")}, ",\"injection\":false,\"capture\":\"inject\"}"), "needs injection"},
        {ManyBody(too_many), "At most 64 games"},
    };
    for (const Row& row : rows) {
        const HttpResponse response = fixture.Post(games_api::kAddManyPath, row.body);
        EXPECT_EQ(response.status, 400) << row.body.substr(0, 120);
        EXPECT_NE(ErrorMessage(response).find(row.message), std::string::npos)
            << row.body.substr(0, 120) << " -> " << ErrorMessage(response);
    }
    EXPECT_EQ(fixture.runtime.together_applies, 0) << "nothing of a refused request is written";
}

TEST(WebUiGamesRoutes, AddManyPassesTheEditorsAnswersThrough) {
    Fixture fixture;
    fixture.WithProfiles({});
    fixture.runtime.apply_result.outcome = SettingsApplyOutcome::Conflict;
    fixture.runtime.apply_result.revision = 9;
    HttpResponse response = fixture.Post(games_api::kAddManyPath, ManyBody({Game("A", "C:\\A\\a.exe")}));
    EXPECT_EQ(response.status, 409);
    EXPECT_EQ(ErrorCode(response), games_api::kConflictCode);
    fixture.runtime.apply_result.outcome = SettingsApplyOutcome::Refused;
    response = fixture.Post(games_api::kAddManyPath, ManyBody({Game("A", "C:\\A\\a.exe")}));
    EXPECT_EQ(response.status, 422);
    ASSERT_FALSE(fixture.lines.empty());
    EXPECT_NE(fixture.lines.back().find("refused: add_many/refused"), std::string::npos) << fixture.lines.back();
}

// ---- a game that is running already --------------------------------------------------------------------------

// Session 20261212_092059: a Vulkan game was added while it ran. Capture Engine attached late - no Vulkan layer, an
// HDR colour space it could not see - and nothing told the person a restart would fix both. The add says so now.
TEST(WebUiGamesRoutes, TheAddSaysWhetherTheGameIsRunningAlready) {
    Fixture fixture;
    fixture.WithProfiles({});
    fixture.Applied(8);
    const HttpResponse response =
        fixture.Post(games_api::kAddPath, AddBody("Not Running", "C:\\Games\\Nowhere\\ce_not_a_running_game.exe"));
    ASSERT_EQ(response.status, 200) << response.body;
    JsonValue document;
    ASSERT_TRUE(ParseJson(response.body, document, JsonLimits{}).ok()) << response.body;
    const JsonValue* running = document.Member("running");
    ASSERT_NE(running, nullptr) << response.body;
    EXPECT_EQ(running->kind, JsonKind::Bool);
    EXPECT_FALSE(running->boolean);
}

TEST(WebUiRunningPrograms, APathNamesOnlyThatFileAndABareNameAnyProcessOfIt) {
    using ce::frontend::webui::ProgramMatchesProcessPath;
    EXPECT_TRUE(ProgramMatchesProcessPath("F:\\Games\\Longshot\\longshot-game.exe",
                                          "f:\\games\\longshot\\LONGSHOT-GAME.EXE"));
    EXPECT_FALSE(ProgramMatchesProcessPath("F:\\Games\\Longshot\\longshot-game.exe",
                                           "D:\\Other\\longshot-game.exe"))
        << "another copy of the same program is another game";
    EXPECT_FALSE(ProgramMatchesProcessPath("F:\\Games\\Longshot\\longshot-game.exe", "longshot-game.exe"))
        << "a process known by name only cannot prove it is that file";
    EXPECT_TRUE(ProgramMatchesProcessPath("longshot-game.exe", "F:\\Games\\Longshot\\longshot-game.exe"));
    EXPECT_FALSE(ProgramMatchesProcessPath("longshot-game.exe", "F:\\Games\\Longshot\\longshot-launcher.exe"));
}

TEST(WebUiRunningPrograms, TheTestBinaryItselfIsRunning) {
    wchar_t image[MAX_PATH * 2] = {};
    const DWORD length = GetModuleFileNameW(nullptr, image, static_cast<DWORD>(std::size(image)));
    ASSERT_GT(length, 0u);
    const std::u8string utf8 = std::filesystem::path(std::wstring(image, length)).u8string();
    const std::string self(reinterpret_cast<const char*>(utf8.data()), utf8.size());
    const std::vector<std::string> processes = ce::frontend::webui::RunningProcessPaths();
    EXPECT_TRUE(ce::frontend::webui::IsProgramRunning(self, processes)) << self;
    EXPECT_FALSE(ce::frontend::webui::IsProgramRunning("C:\\Nowhere\\ce_not_a_running_game.exe", processes));
}

TEST(WebUiGamesRoutes, AddWithMatchPathWritesFullPathAndAllowsDisambiguatingSameExeName) {
    Fixture fixture;
    // Another profile already matches bare game.exe; adding a specific install with match_path=true is allowed.
    fixture.WithProfiles({ProfileJson("Generic Game", "game.exe", "", "safe", 0)});
    fixture.Applied(8);
    const HttpResponse response = fixture.Post(
        games_api::kAddPath,
        AddBody("Modded Game", "D:\\Games\\Modded\\game.exe", ",\"match_path\":true,\"injection\":false,\"capture\":\"dxgi_dup\"}"));
    ASSERT_EQ(response.status, 200) << response.body;
    EXPECT_EQ(Written(fixture), (Edits{{"process", "D:\\Games\\Modded\\game.exe"},
                                       {"launch", "\"D:\\Games\\Modded\\game.exe\""},
                                       {"video_capture", "dxgi_dup"},
                                       {"dll_injection", "never"}}));

    // A second add targeting the exact same path selector is refused as already_added.
    fixture.WithProfiles({ProfileJson("Modded Game", "D:\\Games\\Modded\\game.exe", "", "safe", 0)});
    const HttpResponse dup = fixture.Post(
        games_api::kAddPath,
        AddBody("Copy", "d:/games/modded/game.exe", ",\"match_path\":true,\"injection\":false,\"capture\":\"dxgi_dup\"}"));
    EXPECT_EQ(dup.status, 409);
    EXPECT_EQ(ErrorCode(dup), games_api::kAlreadyAddedCode);
}

TEST(WebUiGamesRoutes, AddWithPartialPathKeepsRelativeSelectorWithoutBogusLaunch) {
    Fixture fixture;
    fixture.WithProfiles({});
    fixture.Applied(8);
    const HttpResponse response =
        fixture.Post(games_api::kAddPath, AddBody("Partial", "MyGame\\Binaries\\game.exe"));
    ASSERT_EQ(response.status, 200) << response.body;
    EXPECT_EQ(Written(fixture),
              (Edits{{"process", "MyGame\\Binaries\\game.exe"}, {"video_capture", "dxgi_dup"}, {"dll_injection", "never"}}));
}

TEST(WebUiGamesRoutes, EditProfileUpdatesProcessAndLaunchInPlace) {
    Fixture fixture;
    fixture.WithProfiles({ProfileJson("Racing Game", "racing.exe", "\"C:\\Games\\Racing\\racing.exe\"", "injected", 1, "inject")});
    fixture.Applied(9);

    const HttpResponse ok = fixture.Post(
        games_api::kEditPath,
        "{\"base_revision\":7,\"name\":\"Racing Game\",\"new_name\":\"Racing Game\","
        "\"process\":\"Racing\\\\Bin\\\\racing.exe\",\"launch\":\"\"}");
    ASSERT_EQ(ok.status, 200) << ok.body;
    EXPECT_EQ(fixture.runtime.applies, 1);
    EXPECT_EQ(fixture.runtime.profile_replacements, 0);
    EXPECT_EQ(fixture.runtime.last_change.profile, "Racing Game");
    EXPECT_EQ(Written(fixture), (Edits{{"process", "Racing\\Bin\\racing.exe"}}));
    EXPECT_EQ(fixture.runtime.last_change.removed, (std::vector<std::string>{"launch"}));
    ASSERT_EQ(fixture.lines.size(), 1u);
    EXPECT_NE(fixture.lines[0].find("edited a profile (renamed=no)"), std::string::npos);
    EXPECT_EQ(fixture.lines[0].find("Racing Game"), std::string::npos);
}

TEST(WebUiGamesRoutes, EditProfileRenamesAtomicallyAndPreservesStoredValues) {
    Fixture fixture;
    fixture.runtime.snapshot_settings.available = true;
    fixture.runtime.snapshot_settings.json =
        "{\"revision\":7,\"values\":{"
        "\"Profile.Racing Game.process\":\"racing.exe\","
        "\"Profile.Racing Game.video_capture\":\"inject\","
        "\"Profile.Racing Game.dll_injection\":\"always\","
        "\"Profile.Racing Game.Overlay.layout\":\"list\","
        "\"Profile.Racing Game.audio_enabled\":\"true\""
        "},\"profiles\":[" +
        ProfileJson("Racing Game", "racing.exe", "", "injected", 1, "inject") +
        "],\"effective\":{\"global\":{}}}";
    fixture.runtime.replace_profile_result.outcome = SettingsApplyOutcome::Applied;
    fixture.runtime.replace_profile_result.revision = 10;
    fixture.runtime.replace_profile_result.request = 88;

    const HttpResponse ok = fixture.Post(
        games_api::kEditPath,
        "{\"base_revision\":7,\"name\":\"Racing Game\",\"new_name\":\"My Racing\","
        "\"process\":\"C:\\\\Games\\\\Racing\\\\racing.exe\",\"launch\":\"\\\"C:\\\\Games\\\\Racing\\\\racing.exe\\\"\"}");
    ASSERT_EQ(ok.status, 200) << ok.body;
    EXPECT_EQ(fixture.runtime.applies, 0);
    EXPECT_EQ(fixture.runtime.profile_replacements, 1);
    EXPECT_EQ(fixture.runtime.last_replaced_old, "Racing Game");
    EXPECT_EQ(fixture.runtime.last_replacement.profile, "My Racing");
    EXPECT_EQ(fixture.runtime.last_replaced_revision, 7u);
    Edits copied;
    for (const auto& edit : fixture.runtime.last_replacement.values)
        copied.emplace_back(edit.key, edit.value);
    EXPECT_EQ(copied, (Edits{{"video_capture", "inject"},
                             {"dll_injection", "always"},
                             {"Overlay.layout", "list"},
                             {"audio_enabled", "true"},
                             {"process", "C:\\Games\\Racing\\racing.exe"},
                             {"launch", "\"C:\\Games\\Racing\\racing.exe\""}}));
    ASSERT_EQ(fixture.lines.size(), 1u);
    EXPECT_NE(fixture.lines[0].find("edited a profile (renamed=yes)"), std::string::npos);
}

TEST(WebUiGamesRoutes, EditProfileRefusesMissingInvalidAndConflictingInputs) {
    Fixture fixture;
    fixture.WithProfiles({ProfileJson("Game A", "a.exe", "", "safe", 0),
                          ProfileJson("Game B", "b.exe", "", "safe", 0)});

    // Unknown profile -> 404.
    EXPECT_EQ(fixture.Post(games_api::kEditPath,
                           "{\"base_revision\":7,\"name\":\"Missing\",\"new_name\":\"X\",\"process\":\"x.exe\"}")
                  .status,
              404);
    // Invalid profile name (brackets) -> 400.
    EXPECT_EQ(fixture.Post(games_api::kEditPath,
                           "{\"base_revision\":7,\"name\":\"Game A\",\"new_name\":\"Bad [Name]\",\"process\":\"a.exe\"}")
                  .status,
              400);
    // Folder path ending in separator -> 400.
    EXPECT_EQ(fixture.Post(games_api::kEditPath,
                           "{\"base_revision\":7,\"name\":\"Game A\",\"new_name\":\"Game A\",\"process\":\"C:\\\\Games\\\\\"}")
                  .status,
              400);
    // Target name already taken by another profile -> 409.
    const HttpResponse dup_name = fixture.Post(
        games_api::kEditPath,
        "{\"base_revision\":7,\"name\":\"Game A\",\"new_name\":\"game b\",\"process\":\"a.exe\"}");
    EXPECT_EQ(dup_name.status, 409);
    EXPECT_EQ(ErrorCode(dup_name), games_api::kAlreadyAddedCode);
    // Target process selector already used by another profile -> 409.
    const HttpResponse dup_proc = fixture.Post(
        games_api::kEditPath,
        "{\"base_revision\":7,\"name\":\"Game A\",\"new_name\":\"Game A\",\"process\":\"B.EXE\"}");
    EXPECT_EQ(dup_proc.status, 409);
    EXPECT_EQ(ErrorCode(dup_proc), games_api::kAlreadyAddedCode);
    EXPECT_EQ(fixture.runtime.applies, 0);
    EXPECT_EQ(fixture.runtime.profile_replacements, 0);
}
