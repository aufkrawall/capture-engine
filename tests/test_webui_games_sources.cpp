// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The Games page's "Recently detected" and "Running windows" (webui_games_sources.cpp) over the fake facade and a scripted
// agent, the add of a game the runtime knows only by name, and the agent's list_windows body (agent_windows.cpp) over an
// injected enumeration and file system: the record format, the ranking, the marker walk and the reply it builds.
#include "frontend/agent/agent_windows.h"
#include "frontend/webui/webui_games_routes.h"

#include <gtest/gtest.h>

#include <map>
#include <string>
#include <vector>

#include "tests/webui_games_test.h"

using namespace ce::frontend::webui::games_test;
using ce::frontend::agent::AgentWindowOps;
using ce::frontend::agent::AgentWindowOpsOptions;
using ce::frontend::agent::AgentWindowRecord;
using ce::frontend::agent::FindAncestorMarker;
using ce::frontend::agent::FormatWindowRecord;
using ce::frontend::agent::RankProgramWindows;
using ce::frontend::agent::ReadWindowRecord;
using ce::frontend::agent::WindowFact;
using ce::frontend::webui::TargetSnapshot;

namespace {

std::string WindowRecordText(uint32_t pid, const char* safety, const char* marker, const char* exe, const char* title) {
    AgentWindowRecord record;
    record.pid = pid;
    record.safety = safety;
    record.marker = marker;
    record.executable = exe;
    record.title = title;
    return FormatWindowRecord(record);
}

// A folder tree: folder -> entries (name, is_directory).
using Tree = std::map<std::wstring, std::vector<std::pair<std::wstring, bool>>>;

ce::frontend::agent::ListFolderNames Lister(const Tree& tree, std::vector<std::wstring>* listed) {
    return [&tree, listed](const std::wstring& folder, std::vector<std::wstring>& names, std::vector<bool>& dirs) {
        if (listed)
            listed->push_back(folder);
        auto found = tree.find(folder);
        if (found == tree.end())
            return false;
        for (const auto& entry : found->second) {
            names.push_back(entry.first);
            dirs.push_back(entry.second);
        }
        return true;
    };
}

}  // namespace

TEST(WebUiGamesSources, RecentlyDetectedListsTheRuntimesTargetsAndTheirProfile) {
    Fixture fixture;
    fixture.WithProfiles({ProfileJson("Half-Life 2", "hl2.exe", "", "safe", 0)});
    TargetSnapshot hooked;
    hooked.pid = 42;
    hooked.process_name = "hl2.exe";
    hooked.graphics_api = 5;
    hooked.injected = true;
    TargetSnapshot other;
    other.pid = 7;
    other.process_name = "Other.exe";
    TargetSnapshot nameless;  // a target without a name is nothing a person could add
    fixture.runtime.recent_targets = {hooked, other, nameless};

    const HttpResponse response = fixture.Get(games_api::kRecentPath);
    ASSERT_EQ(response.status, 200);
    JsonValue document;
    ASSERT_TRUE(ParseJson(response.body, document, JsonLimits{}).ok()) << response.body;
    const JsonValue* targets = document.Member("targets");
    ASSERT_NE(targets, nullptr);
    ASSERT_EQ(targets->items.size(), 2u);
    EXPECT_EQ(Text(targets->items[0], "process"), "hl2.exe");
    EXPECT_EQ(Number(targets->items[0], "pid"), 42);
    EXPECT_TRUE(Flag(targets->items[0], "injected"));
    EXPECT_EQ(Text(targets->items[0], "profile"), "Half-Life 2") << "the join the installed list uses";
    EXPECT_EQ(targets->items[1].Member("profile")->kind, JsonKind::Null);
    EXPECT_EQ(fixture.agent.requests().size(), 0u) << "the runtime's list needs no agent";
}

TEST(WebUiGamesSources, RunningWindowsAreTheAgentsListJoinedToTheProfiles) {
    Fixture fixture;
    fixture.WithProfiles({ProfileJson("Half-Life 2", "hl2.exe", "", "safe", 0)});
    fixture.agent.Succeed(AgentOp::ListWindows, {20},
                          {WindowRecordText(10, "safe", "EasyAntiCheat", "C:\\Games\\X\\x.exe", "X | the game"),
                           WindowRecordText(11, "none", "", "C:\\Games\\HL2\\hl2.exe", "Half-Life 2")});

    const HttpResponse response = fixture.Get(games_api::kRunningPath);
    ASSERT_EQ(response.status, 200);
    JsonValue document;
    ASSERT_TRUE(ParseJson(response.body, document, JsonLimits{}).ok()) << response.body;
    EXPECT_EQ(Text(document, "state"), games_api::kStateListed);
    EXPECT_EQ(Number(document, "total"), 20);
    EXPECT_TRUE(Flag(document, "truncated")) << "twenty found, two listed";
    const JsonValue* windows = document.Member("windows");
    ASSERT_NE(windows, nullptr);
    ASSERT_EQ(windows->items.size(), 2u);
    EXPECT_EQ(Text(windows->items[0], "title"), "X | the game") << "the title keeps the record's own separator";
    EXPECT_EQ(Text(windows->items[0], "selector"), "x.exe");
    EXPECT_EQ(Text(windows->items[0], "safety"), "safe");
    EXPECT_NE(Text(windows->items[0], "sentence").find("EasyAntiCheat"), std::string::npos);
    EXPECT_EQ(windows->items[0].Member("profile")->kind, JsonKind::Null);
    EXPECT_EQ(Text(windows->items[1], "profile"), "Half-Life 2");
}

TEST(WebUiGamesSources, RunningWindowsWithoutTheAgentSayWhyAndARecordItCannotReadIsAnError) {
    Fixture fixture;
    fixture.WithProfiles({});
    fixture.agent.Refuse(AgentOp::ListWindows, AgentStatus::Unavailable, "The agent did not start.");
    HttpResponse response = fixture.Get(games_api::kRunningPath);
    ASSERT_EQ(response.status, 200);
    JsonValue document;
    ASSERT_TRUE(ParseJson(response.body, document, JsonLimits{}).ok());
    EXPECT_EQ(Text(document, "state"), games_api::kStateNoAgent);
    EXPECT_EQ(Text(document, "sentence"), "The agent did not start.");

    fixture.agent.Succeed(AgentOp::ListWindows, {1}, {"not a record"});
    response = fixture.Get(games_api::kRunningPath);
    EXPECT_GE(response.status, 500) << response.body;
    EXPECT_EQ(fixture.Post(games_api::kRunningPath).status, 405);
    EXPECT_EQ(fixture.Post(games_api::kRecentPath).status, 405);
}

// A recently detected process is known by its name only: the add writes its selector and no launch line, because a
// bare name is not a program Windows can start.
TEST(WebUiGamesSources, AnAddByNameWritesNoLaunchLine) {
    Fixture fixture;
    fixture.WithProfiles({});
    fixture.Applied();
    fixture.Post(games_api::kAddPath,
                 "{\"base_revision\":7,\"name\":\"Named\",\"executable\":\"named.exe\",\"safety\":\"none\"}");
    ASSERT_EQ(fixture.runtime.applies, 1);
    ASSERT_EQ(fixture.runtime.last_change.values.size(), 1u);
    EXPECT_EQ(fixture.runtime.last_change.values[0].key, "process");
    EXPECT_EQ(fixture.runtime.last_change.values[0].value, "named.exe");
}

TEST(WebUiAgentWindows, ARecordRoundTripsAndATitleStaysOneLine) {
    AgentWindowRecord read;
    ASSERT_TRUE(ReadWindowRecord(WindowRecordText(99, "safe", "BattlEye", "C:\\G\\g.exe", "a|b\nc"), read));
    EXPECT_EQ(read.pid, 99u);
    EXPECT_EQ(read.safety, "safe");
    EXPECT_EQ(read.marker, "BattlEye");
    EXPECT_EQ(read.executable, "C:\\G\\g.exe");
    EXPECT_EQ(read.title, "a|b c") << "a line break becomes a space; '|' survives because the title is last";
    for (const char* refused : {"", "x|none||C:\\a.exe|t", "1|maybe||C:\\a.exe|t", "1|none||", "1|none|C:\\a.exe"})
        EXPECT_FALSE(ReadWindowRecord(refused, read)) << refused;
    const std::string long_title(5000, 'x');
    ASSERT_TRUE(ReadWindowRecord(WindowRecordText(1, "none", "", "C:\\a.exe", long_title.c_str()), read));
    EXPECT_EQ(read.title.size(), ce::frontend::agent::kMaxNameBytes);
}

TEST(WebUiAgentWindows, TheRankingKeepsOneWindowPerProgramLargestFirst) {
    std::vector<WindowFact> facts = {
        {5, L"C:\\Games\\a.exe", L"small", 100},     {5, L"C:\\Games\\a.exe", L"A main", 5000},
        {6, L"C:\\Games\\b.exe", L"B", 9000},        {7, L"C:\\Windows\\explorer.exe", L"Explorer", 99999},
        {1, L"C:\\CE\\captureengine.exe", L"tray", 50000}, {2, L"C:\\CE\\captureengine.exe", L"agent", 50000},
        {8, L"", L"unreadable", 7000},              {9, L"C:\\Games\\c.exe", L"", 7000},
        {10, L"C:\\Games\\d.exe", L"D", 0}};
    size_t total = 0;
    const std::vector<WindowFact> ranked = RankProgramWindows(facts, 2, 1, L"C:\\Windows", 16, total);
    ASSERT_EQ(total, 2u);
    ASSERT_EQ(ranked.size(), 2u);
    EXPECT_EQ(ranked[0].pid, 6u) << "largest first";
    EXPECT_EQ(ranked[1].title, L"A main") << "a program's largest window names it";
    const std::vector<WindowFact> capped = RankProgramWindows(facts, 2, 1, L"C:\\Windows", 1, total);
    EXPECT_EQ(capped.size(), 1u);
    EXPECT_EQ(total, 2u) << "the count is taken before the cap";
}

TEST(WebUiAgentWindows, TheMarkerWalkClimbsToTheGameFolderAndStopsAtASharedOne) {
    const Tree tree = {
        {L"C:\\Games\\Shooter\\Binaries\\Win64", {{L"Shooter-Win64-Shipping.exe", false}}},
        {L"C:\\Games\\Shooter\\Binaries", {{L"Win64", true}}},
        {L"C:\\Games\\Shooter", {{L"EasyAntiCheat", true}, {L"Binaries", true}}},
        {L"C:\\Program Files (x86)\\Tool", {{L"tool.exe", false}}},
        {L"C:\\Program Files (x86)", {{L"EasyAntiCheat_EOS", true}}},
    };
    std::vector<std::wstring> listed;
    const auto shared = [](const std::wstring& folder) { return folder == L"C:\\Program Files (x86)"; };
    const auto found =
        FindAncestorMarker(L"C:\\Games\\Shooter\\Binaries\\Win64\\Shooter-Win64-Shipping.exe", Lister(tree, &listed), shared);
    ASSERT_NE(found.marker, nullptr);
    EXPECT_EQ(found.matched, L"EasyAntiCheat");
    EXPECT_EQ(listed.size(), 3u) << "the walk stops at the folder that holds the marker";

    listed.clear();
    const auto tool = FindAncestorMarker(L"C:\\Program Files (x86)\\Tool\\tool.exe", Lister(tree, &listed), shared);
    EXPECT_EQ(tool.marker, nullptr) << "a shared folder's anti-cheat service marks no program inside it";
    EXPECT_EQ(listed, std::vector<std::wstring>{L"C:\\Program Files (x86)\\Tool"});

    listed.clear();
    FindAncestorMarker(L"C:\\a\\b\\c\\d\\e\\f.exe", Lister(tree, &listed), shared);
    EXPECT_EQ(listed.size(), ce::frontend::agent::kMarkerLevels) << "the walk is bounded";
    listed.clear();
    FindAncestorMarker(L"C:\\game.exe", Lister(tree, &listed), shared);
    EXPECT_TRUE(listed.empty()) << "a drive root is never listed";
}

TEST(WebUiAgentWindows, TheReplyCarriesTheCountAndOneRecordPerProgram) {
    const Tree tree = {{L"C:\\Games\\X", {{L"BEService.exe", false}}}};
    AgentWindowOpsOptions options;
    options.enumerate = []() {
        return std::vector<WindowFact>{{30, L"C:\\Games\\X\\x.exe", L"X", 400}, {31, L"C:\\Apps\\y.exe", L"Y", 300}};
    };
    options.list_names = Lister(tree, nullptr);
    options.shared_folder = [](const std::wstring&) { return false; };
    options.windows_dir = L"C:\\Windows";
    std::vector<std::string> lines;
    options.log = [&lines](int32_t, const std::string& line) { lines.push_back(line); };
    AgentWindowOps ops(std::move(options));
    const AgentFrame reply = ops.ListWindows(ce::frontend::agent::MakeAgentRequest(AgentOp::ListWindows, 3));
    ASSERT_EQ(reply.status, AgentStatus::Ok);
    ce::frontend::agent::AgentCodecError error = ce::frontend::agent::AgentCodecError::None;
    EXPECT_TRUE(ce::frontend::agent::ValidateAgentFrameShape(reply, ce::frontend::agent::AgentDirection::Response,
                                                             error))
        << ce::frontend::agent::AgentCodecErrorName(error);
    ASSERT_EQ(reply.fields.size(), 1u);
    EXPECT_EQ(reply.fields[0], 2);
    ASSERT_EQ(reply.strings.size(), 2u);
    AgentWindowRecord first;
    ASSERT_TRUE(ReadWindowRecord(reply.strings[0], first));
    EXPECT_EQ(first.safety, "safe");
    EXPECT_EQ(first.marker, "BEService.exe");
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_EQ(lines[0].find("x.exe"), std::string::npos) << "no path or title in the log: " << lines[0];
    ops.ListWindows(ce::frontend::agent::MakeAgentRequest(AgentOp::ListWindows, 4));
    EXPECT_EQ(lines.size(), 1u) << "an unchanged count is not logged again";
}
