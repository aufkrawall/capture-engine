// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The discovery bodies of the desktop-user agent (llm-wiki/webui.md, slice 1C item 7) over the synthetic machine of
// discovery_test_access.h: the paged installed-game scan and the ranking of one folder.
//
// Every row here is about a decision the body takes rather than about the scan underneath it - which records travel,
// which order a cursor indexes, which generation a page belongs to, and what a folder the person picked answers. The
// machine is real where the file side matters (sizes, junctions, the walk) and scripted where the stores write the
// registry, so no test changes the machine it runs on. Every reply is passed back through the codec, because a body
// that built a frame its own table refuses would end the session instead of answering the page.
#include "frontend/agent/agent_discovery_ops.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "discovery_test_access.h"
#include "frontend/agent/agent_protocol.h"
#include "frontend/agent/discovery_exe.h"

namespace {

namespace agent = ce::frontend::agent;
using agent::AgentCodecError;
using agent::AgentCodecErrorName;
using agent::AgentDecodeOutcome;
using agent::AgentDiscoveryOps;
using agent::AgentDiscoveryOpsOptions;
using agent::AgentDirection;
using agent::AgentFrame;
using agent::AgentFrameReader;
using agent::AgentOp;
using agent::AgentStatus;
using agent::DiscoveryBudget;
using agent::DiscoveryCache;
using agent::DiscoveryLimiter;
using agent::DiscoveryScanOptions;
using agent::EncodeAgentFrame;
using agent::ExeRule;
using agent::kMaxGamePageEntries;
using agent::LimitReason;
using agent::SafetySuggestion;
using ce::test_discovery::DiscoveryFixture;
using ce::test_discovery::FakeDiscoveryAccess;

// One line a body or a scan handed to its log sink, with the level it chose.
struct Logged {
    int32_t level = 0;
    std::string text;
};

// A page request: cursor, page size, flags.
AgentFrame PageRequest(int64_t cursor, int64_t page_size, int64_t flags) {
    AgentFrame frame;
    frame.request_id = 21;
    frame.op = AgentOp::DiscoverGames;
    frame.status = AgentStatus::Ok;
    frame.fields = {cursor, page_size, flags};
    return frame;
}

// A ranking request: the one field is the flags, the one string the folder.
AgentFrame FindRequest(const std::string& folder, int64_t flags = 0) {
    AgentFrame frame;
    frame.request_id = 22;
    frame.op = AgentOp::FindGameExecutable;
    frame.status = AgentStatus::Ok;
    frame.fields = {flags};
    frame.strings = {folder};
    return frame;
}

// The reply must be a frame the agent can send and the tray can read: it encodes, and its own bytes decode back to the
// same fields and strings. One codec for both ends is only worth something if a body's frame survives it.
void ExpectOk(const AgentFrame& reply) {
    EXPECT_EQ(reply.status, AgentStatus::Ok);
    std::string bytes;
    AgentCodecError error = AgentCodecError::None;
    ASSERT_TRUE(EncodeAgentFrame(reply, AgentDirection::Response, bytes, error)) << AgentCodecErrorName(error);
    AgentFrameReader reader;
    ASSERT_TRUE(reader.Append(bytes, error)) << AgentCodecErrorName(error);
    AgentFrame decoded;
    ASSERT_EQ(reader.Next(decoded, AgentDirection::Response).outcome, AgentDecodeOutcome::Frame);
    EXPECT_EQ(decoded.fields, reply.fields);
    EXPECT_EQ(decoded.strings, reply.strings);
}

void ExpectRefused(const AgentFrame& reply, std::string_view sentence_part) {
    EXPECT_EQ(reply.status, AgentStatus::Refused);
    ASSERT_EQ(reply.strings.size(), 1u);
    EXPECT_TRUE(reply.fields.empty());
    EXPECT_FALSE(reply.strings[0].empty());
    if (!sentence_part.empty())
        EXPECT_NE(reply.strings[0].find(sentence_part), std::string::npos) << reply.strings[0];
    std::string bytes;
    AgentCodecError error = AgentCodecError::None;
    EXPECT_TRUE(EncodeAgentFrame(reply, AgentDirection::Response, bytes, error)) << AgentCodecErrorName(error);
}

// The five parts of one record, in the order the wire fixes. A reader splits on '|' and keeps 0..4; the display name
// is the string beside the record and never part of it.
std::vector<std::string> Parts(const std::string& record) {
    std::vector<std::string> parts;
    size_t start = 0;
    while (parts.size() < 4) {
        const size_t end = record.find('|', start);
        if (end == std::string::npos) {
            parts.push_back(record.substr(start));
            return parts;
        }
        parts.push_back(record.substr(start, end - start));
        start = end + 1;
    }
    parts.push_back(record.substr(start));  // the fifth part may itself hold no '|', so it is the rest of the string
    return parts;
}

size_t CountLines(const std::vector<Logged>& lines, std::string_view part) {
    size_t count = 0;
    for (const Logged& line : lines) {
        if (line.text.find(part) != std::string::npos)
            ++count;
    }
    return count;
}

// The two registry-written companies a test can set up with one call each: EA writes `Install Dir` and `DisplayName`
// under `EA Games`, GOG writes `path`, `gameName` and `exe` under its own key.
void AddEaGame(FakeDiscoveryAccess& access, const std::wstring& key, const std::wstring& folder,
               const std::wstring& name) {
    constexpr std::wstring_view kRoot = L"SOFTWARE\\WOW6432Node\\EA Games";
    access.AddRegistrySubkey(agent::DiscoveryHive::LocalMachine, std::wstring(kRoot), key);
    access.SetRegistryValue(agent::DiscoveryHive::LocalMachine, std::wstring(kRoot) + L"\\" + key, L"Install Dir",
                            folder);
    access.SetRegistryValue(agent::DiscoveryHive::LocalMachine, std::wstring(kRoot) + L"\\" + key, L"DisplayName",
                            name);
}

void AddGogGame(FakeDiscoveryAccess& access, const std::wstring& key, const std::wstring& folder,
                const std::wstring& name, const std::wstring& exe) {
    constexpr std::wstring_view kRoot = L"SOFTWARE\\WOW6432Node\\GOG.com\\Games";
    access.AddRegistrySubkey(agent::DiscoveryHive::LocalMachine, std::wstring(kRoot), key);
    access.SetRegistryValue(agent::DiscoveryHive::LocalMachine, std::wstring(kRoot) + L"\\" + key, L"path", folder);
    access.SetRegistryValue(agent::DiscoveryHive::LocalMachine, std::wstring(kRoot) + L"\\" + key, L"gameName", name);
    access.SetRegistryValue(agent::DiscoveryHive::LocalMachine, std::wstring(kRoot) + L"\\" + key, L"exe", exe);
}

// The ops over one synthetic machine, with the cache and the limiter they are handed owned here so a test can read the
// generation and the lines as well as the reply.
class AgentDiscoveryOpsTest : public DiscoveryFixture {
protected:
    // Builds the ops over this machine. `budget` is what the scan and the single-folder walk may spend, `stop` is the
    // parent-exit probe both obey.
    AgentDiscoveryOps& Ops(DiscoveryBudget budget = {}, std::function<bool()> stop = {}) {
        DiscoveryScanOptions scan;
        scan.budget = budget;
        scan.stop_requested = stop;
        scan.log = [this](int32_t level, const std::string& line) {
            scan_lines.push_back(Logged{level, line});
        };
        cache_ = std::make_unique<DiscoveryCache>(access(), scan);
        limiter_ = std::make_unique<DiscoveryLimiter>(budget, scan.stop_requested, std::function<int64_t()>());
        AgentDiscoveryOpsOptions options;
        options.log = [this](int32_t level, const std::string& line) { op_lines.push_back(Logged{level, line}); };
        // The gate's clock is injected: a folded line can then be read without waiting for a minute to pass.
        options.now_ms = [this] { return now_ms; };
        ops_ = std::make_unique<AgentDiscoveryOps>(access(), *cache_, *limiter_, std::move(options));
        return *ops_;
    }

    size_t scans() const { return cache_->scans(); }

    // Drops the cache's result the way a change to the settings a scan reads will, without walking anything.
    void InvalidateCache() { cache_->Invalidate(); }

    // One game with one executable: the folder, a PE image inside it and the launcher's record of both.
    void AddGame(const std::wstring& key, const std::wstring& folder, const std::wstring& name,
                 const std::wstring& exe = L"game.exe") {
        access().MakeDirectory(folder);
        access().WritePeImage(folder + L"\\" + exe, 4096);
        AddGogGame(access(), key, folder, name, exe);
    }

    std::vector<Logged> scan_lines;
    std::vector<Logged> op_lines;
    int64_t now_ms = 0;

private:
    std::unique_ptr<DiscoveryCache> cache_;
    std::unique_ptr<DiscoveryLimiter> limiter_;
    std::unique_ptr<AgentDiscoveryOps> ops_;
};

}  // namespace

TEST_F(AgentDiscoveryOpsTest, PageOneOfTwoCarriesTheRecordsAndTheNameBesideThem) {
    AddGame(L"Zulu", L"C:\\Games\\Zulu", L"Zulu", L"zulu.exe");
    AddGame(L"Alpha", L"C:\\Games\\Alpha", L"Alpha", L"alpha.exe");
    AddGame(L"Mango", L"C:\\Games\\Mango", L"Mango", L"mango.exe");
    AgentDiscoveryOps& ops = Ops();

    // Page 1 of 2: two of three, and the cursor the caller continues from. The scan's own order is the registry's,
    // so the page order is the sort's - by display name - and not the order the machine answered in.
    const AgentFrame first = ops.DiscoverGames(PageRequest(0, 2, 1));
    ExpectOk(first);
    EXPECT_EQ(first.fields, (std::vector<int64_t>{2, 2, 1, 0, 3, 1}));
    ASSERT_EQ(first.strings.size(), 4u);
    EXPECT_EQ(first.strings[0], "C:\\Games\\Alpha\\alpha.exe|alpha.exe|gog|none|");
    EXPECT_EQ(first.strings[1], "Alpha");
    EXPECT_EQ(first.strings[2], "C:\\Games\\Mango\\mango.exe|mango.exe|gog|none|");
    EXPECT_EQ(first.strings[3], "Mango");
    EXPECT_EQ(Parts(first.strings[0]).size(), 5u);

    // Page 2: the last entry, no more, and a cursor of 0 saying so. Flags 0 answers the cache the first page made.
    const AgentFrame second = ops.DiscoverGames(PageRequest(2, 2, 0));
    ExpectOk(second);
    EXPECT_EQ(second.fields, (std::vector<int64_t>{0, 1, 0, 0, 3, 1}));
    ASSERT_EQ(second.strings.size(), 2u);
    EXPECT_EQ(second.strings[0], "C:\\Games\\Zulu\\zulu.exe|zulu.exe|gog|none|");
    EXPECT_EQ(second.strings[1], "Zulu");
    EXPECT_EQ(scans(), 1u);

    // A cursor past the end answers an empty last page rather than an error, exactly as list_folder does: the list can
    // shrink between two requests, and a clamped page would be one the caller cannot detect.
    const AgentFrame beyond = ops.DiscoverGames(PageRequest(9, 2, 0));
    ExpectOk(beyond);
    EXPECT_EQ(beyond.fields, (std::vector<int64_t>{0, 0, 0, 0, 3, 1}));
    EXPECT_TRUE(beyond.strings.empty());
}

TEST_F(AgentDiscoveryOpsTest, ADisplayNameHoldingAPipeArrivesWhole) {
    AddGame(L"Pipes", L"C:\\Games\\Pipes", L"Half|Life|Two");
    AgentDiscoveryOps& ops = Ops();

    const AgentFrame reply = ops.DiscoverGames(PageRequest(0, 8, 1));
    ExpectOk(reply);
    ASSERT_EQ(reply.strings.size(), 2u);
    // The name is its own string, so its pipes are text and not structure: the record before it still splits into
    // exactly the five parts the wire fixes, with nothing of the name inside them.
    EXPECT_EQ(reply.strings[1], "Half|Life|Two");
    const std::vector<std::string> parts = Parts(reply.strings[0]);
    ASSERT_EQ(parts.size(), 5u);
    EXPECT_EQ(parts[0], "C:\\Games\\Pipes\\game.exe");
    EXPECT_EQ(parts[1], "game.exe");
    EXPECT_EQ(parts[2], "gog");
    EXPECT_EQ(parts[3], "none");
    EXPECT_TRUE(parts[4].empty());
}

TEST_F(AgentDiscoveryOpsTest, AnEntryThatCannotTravelIsLeftOutWhileTheCursorMovesPastIt) {
    AddGame(L"Alpha", L"C:\\Games\\Alpha", L"Alpha", L"alpha.exe");
    // A display name with an interior NUL is a name no frame can carry: the codec refuses that string, so the entry is
    // left out rather than turning the whole page into a reply the reader drops.
    AddGame(L"Bad", L"C:\\Games\\Bad", std::wstring(L"Bad\0Name", 8), L"bad.exe");
    AddGame(L"Zulu", L"C:\\Games\\Zulu", L"Zulu", L"zulu.exe");
    AgentDiscoveryOps& ops = Ops();

    const AgentFrame first = ops.DiscoverGames(PageRequest(0, 1, 1));
    ExpectOk(first);
    // Two of the three listable, and the dropped one is not counted: the total is what a page can show, not what the
    // scan found.
    EXPECT_EQ(first.fields, (std::vector<int64_t>{1, 1, 1, 0, 2, 1}));
    ASSERT_EQ(first.strings.size(), 2u);
    EXPECT_EQ(first.strings[1], "Alpha");

    // The cursor moved past the dropped entry rather than over a hole: page 2 is the next record that travels, which is
    // the game sorted after it. A caller never has to skip an index to reach the rest.
    const AgentFrame second = ops.DiscoverGames(PageRequest(1, 1, 0));
    ExpectOk(second);
    EXPECT_EQ(second.fields, (std::vector<int64_t>{0, 1, 0, 0, 2, 1}));
    ASSERT_EQ(second.strings.size(), 2u);
    EXPECT_EQ(second.strings[1], "Zulu");

    // One counted line for the derivation, at the warning level, and no second line for the second page: the count
    // belongs to the list, not to each redraw of it. The line names what could not travel rather than one of the three
    // causes a dropped entry can have.
    EXPECT_EQ(CountLines(op_lines, "1 left out (a name or a record the wire cannot carry)"), 1u);
    ASSERT_EQ(op_lines.size(), 1u);
    EXPECT_EQ(op_lines[0].level, 1);
    EXPECT_EQ(op_lines[0].text, "[WebUI.Discovery] page: 1 left out (a name or a record the wire cannot carry)");
}

TEST_F(AgentDiscoveryOpsTest, AnEmptyCacheAnswersGenerationZeroAndATotalOfZero) {
    AgentDiscoveryOps& ops = Ops();

    // Flags 0 with nothing cached must not walk: the page has not asked for a scan yet, and "generation 0" is how the
    // reply says this process has never scanned rather than "there are no games".
    const AgentFrame reply = ops.DiscoverGames(PageRequest(0, 8, 0));
    ExpectOk(reply);
    EXPECT_EQ(reply.fields, (std::vector<int64_t>{0, 0, 0, 0, 0, 0}));
    EXPECT_TRUE(reply.strings.empty());
    EXPECT_EQ(scans(), 0u);
}

TEST_F(AgentDiscoveryOpsTest, FlagsZeroAfterARescanDoesNotWalkAgain) {
    AddGame(L"Alpha", L"C:\\Games\\Alpha", L"Alpha", L"alpha.exe");
    AgentDiscoveryOps& ops = Ops();

    const AgentFrame walked = ops.DiscoverGames(PageRequest(0, 8, 1));
    ExpectOk(walked);
    EXPECT_EQ(walked.fields[4], 1);
    EXPECT_EQ(walked.fields[5], 1);
    EXPECT_EQ(scans(), 1u);

    for (int attempt = 0; attempt < 2; ++attempt) {
        const AgentFrame cached = ops.DiscoverGames(PageRequest(0, 8, 0));
        ExpectOk(cached);
        // The generation is the one the first page carried: a redraw answered the cache, so the machine was read
        // exactly once and the page's own rescan flag is the only thing that reads it again.
        EXPECT_EQ(cached.fields[5], 1);
        EXPECT_EQ(cached.strings, walked.strings);
    }
    EXPECT_EQ(scans(), 1u);
}

TEST_F(AgentDiscoveryOpsTest, ARescanWithADifferentSetRestartsThePageAtZero) {
    AddGame(L"Mango", L"C:\\Games\\Mango", L"Mango", L"mango.exe");
    AddGame(L"Zulu", L"C:\\Games\\Zulu", L"Zulu", L"zulu.exe");
    AgentDiscoveryOps& ops = Ops();

    // One object, one list so far: the generation a cursor belongs to is the one this page carries.
    const AgentFrame first = ops.DiscoverGames(PageRequest(0, 2, 1));
    ExpectOk(first);
    EXPECT_EQ(first.fields, (std::vector<int64_t>{0, 2, 0, 0, 2, 1}));
    ASSERT_EQ(first.strings.size(), 4u);
    EXPECT_EQ(first.strings[1], "Mango");
    EXPECT_EQ(first.strings[3], "Zulu");

    // The machine changed between the two scans, and the cursor the caller sends (> 0) is a position in the list the
    // first scan made. The second scan is a new generation, so that cursor does not index the list the memo holds: the
    // page restarts at 0 and says so through its own cursor, and every entry is the new scan's. Serving the memo here
    // would mix scan 1's list and total with scan 2's generation.
    AddGame(L"Aardvark", L"C:\\Games\\Aardvark", L"Aardvark", L"aardvark.exe");
    const AgentFrame rescanned = ops.DiscoverGames(PageRequest(1, 2, 1));
    ExpectOk(rescanned);
    EXPECT_EQ(scans(), 2u);
    EXPECT_EQ(rescanned.fields, (std::vector<int64_t>{2, 2, 1, 0, 3, 2}));
    ASSERT_EQ(rescanned.strings.size(), 4u);
    EXPECT_EQ(rescanned.strings[1], "Aardvark");
    EXPECT_EQ(rescanned.strings[3], "Mango");

    // A restart is indistinguishable from a fresh page, which is what makes the cursor the reply carries safe to use:
    // the same request without the stale cursor answers the same bytes.
    const AgentFrame fresh = ops.DiscoverGames(PageRequest(0, 2, 0));
    ExpectOk(fresh);
    EXPECT_EQ(fresh.fields, rescanned.fields);
    EXPECT_EQ(fresh.strings, rescanned.strings);
}

TEST_F(AgentDiscoveryOpsTest, AnInvalidatedCacheAnswersAPageWhoseListTotalAndReasonAgree) {
    AddGame(L"Alpha", L"C:\\Games\\Alpha", L"Alpha", L"alpha.exe");
    AgentDiscoveryOps& ops = Ops();

    const AgentFrame first = ops.DiscoverGames(PageRequest(0, 8, 1));
    ExpectOk(first);
    EXPECT_EQ(first.fields, (std::vector<int64_t>{0, 1, 0, 0, 1, 1}));

    // The drop a settings change will cause: the result goes and the count stays. Behind the memo that result is gone,
    // so serving the list and the total under the same generation would answer a page from a scan the cache no longer
    // holds while the reason is read from a result that is no longer there - "one game, no limit", about nothing.
    InvalidateCache();
    const AgentFrame dropped = ops.DiscoverGames(PageRequest(0, 8, 0));
    ExpectOk(dropped);
    EXPECT_TRUE(dropped.strings.empty());
    EXPECT_EQ(dropped.fields, (std::vector<int64_t>{0, 0, 0, 0, 0, 0}));
    // The three parts of the reply that describe the scan agree because they are one state's: nothing is cached, so
    // nothing is listed, the total counts that, and no limit ended a pass that did not run.
    EXPECT_EQ(dropped.fields[1], static_cast<int64_t>(dropped.strings.size() / 2));
    EXPECT_EQ(dropped.fields[4], static_cast<int64_t>(dropped.strings.size() / 2));
    EXPECT_EQ(dropped.fields[3], static_cast<int64_t>(LimitReason::None));

    // The next walk is a generation of its own, and it lists the machine again.
    const AgentFrame rewound = ops.DiscoverGames(PageRequest(0, 8, 1));
    ExpectOk(rewound);
    EXPECT_EQ(scans(), 2u);
    EXPECT_EQ(rewound.fields, (std::vector<int64_t>{0, 1, 0, 0, 1, 2}));
    EXPECT_EQ(rewound.strings, first.strings);
}

TEST_F(AgentDiscoveryOpsTest, ABudgetStoppedPassReportsItsReasonAndIsCachedToo) {
    AddGame(L"Alpha", L"C:\\Games\\Alpha", L"Alpha", L"alpha.exe");
    // Not one directory may be listed, so the pass is over before the second launcher can look for its manifests - the
    // Epic reader is the first to ask. Every launcher still reports, and the summary says which bound ended it.
    DiscoveryBudget budget;
    budget.max_directories = 0;
    AgentDiscoveryOps& ops = Ops(budget);

    const AgentFrame stopped = ops.DiscoverGames(PageRequest(0, 8, 1));
    ExpectOk(stopped);
    EXPECT_EQ(stopped.fields[3], static_cast<int64_t>(LimitReason::DirectoryBudget));
    EXPECT_EQ(stopped.fields[4], 0);
    EXPECT_EQ(scans(), 1u);
    EXPECT_EQ(CountLines(scan_lines, "stopped: the directory budget"), 1u);

    // A stopped pass is cached like a finished one: a redraw must not restart a scan the account's budget just ended,
    // and the reply keeps saying which bound it was.
    const AgentFrame redrawn = ops.DiscoverGames(PageRequest(0, 8, 0));
    ExpectOk(redrawn);
    EXPECT_EQ(redrawn.fields[3], static_cast<int64_t>(LimitReason::DirectoryBudget));
    EXPECT_EQ(redrawn.fields[5], stopped.fields[5]);
    EXPECT_EQ(scans(), 1u);
}

TEST_F(AgentDiscoveryOpsTest, DuplicateExecutablesKeepTheFirstLauncherAndTheOrderIsTheNames) {
    // Two launchers that name one folder: EA writes `Zulu`, GOG names the same install `Ignored`. EA comes first in the
    // launcher order, so its record is the one the page shows - and the dedupe leaves one entry, not two.
    access().MakeDirectory(L"C:\\Games\\Shared");
    access().WritePeImage(L"C:\\Games\\Shared\\shared.exe", 4096);
    AddEaGame(access(), L"Zulu", L"C:\\Games\\Shared", L"Zulu");
    AddGogGame(access(), L"Ignored", L"C:\\Games\\Shared", L"Ignored", L"shared.exe");
    // A second game, named in lower case, whose name sorts before Zulu only without case: a byte comparison would put
    // "Zulu" first, and the page order would then depend on the alphabet the locale happens to use.
    AddGame(L"Alpha", L"C:\\Games\\Small", L"alpha", L"alpha.exe");
    AgentDiscoveryOps& ops = Ops();

    const AgentFrame reply = ops.DiscoverGames(PageRequest(0, 8, 1));
    ExpectOk(reply);
    EXPECT_EQ(reply.fields[4], 2);
    ASSERT_EQ(reply.strings.size(), 4u);
    EXPECT_EQ(reply.strings[1], "alpha");
    EXPECT_EQ(reply.strings[3], "Zulu");
    // The surviving record for the shared folder is EA's, which the record's launcher part says.
    const std::vector<std::string> parts = Parts(reply.strings[2]);
    ASSERT_EQ(parts.size(), 5u);
    EXPECT_EQ(parts[0], "C:\\Games\\Shared\\shared.exe");
    EXPECT_EQ(parts[2], "ea");
    // The dropped duplicate is not a skip in the scan: both launchers found their game, and the page simply shows it
    // once.
    EXPECT_EQ(CountLines(op_lines, "left out"), 0u);
}

TEST_F(AgentDiscoveryOpsTest, FindGameExecutableNamesTheShippingBuildAndItsSelector) {
    access().WritePeImage(L"C:\\Game\\Game-Win64-Shipping.exe", 4096);
    access().WritePeImage(L"C:\\Game\\other.exe", 8192);
    AgentDiscoveryOps& ops = Ops();

    const AgentFrame reply = ops.FindGameExecutable(FindRequest("C:\\Game"));
    ExpectOk(reply);
    // Rule 2 is the plan's second step - the shape Unreal's packager produces - and it wins over the larger file,
    // which is the whole point of the order. No marker was met, so both of its strings are empty rather than absent.
    EXPECT_EQ(reply.fields.size(), 2u);
    EXPECT_EQ(reply.fields[0], static_cast<int64_t>(ExeRule::Shipping));
    EXPECT_EQ(reply.fields[1], static_cast<int64_t>(SafetySuggestion::NoSuggestion));
    ASSERT_EQ(reply.strings.size(), 4u);
    EXPECT_EQ(reply.strings[0], "C:\\Game\\Game-Win64-Shipping.exe");
    EXPECT_EQ(reply.strings[1], "Game-Win64-Shipping.exe");
    EXPECT_TRUE(reply.strings[2].empty());
    EXPECT_TRUE(reply.strings[3].empty());
}

TEST_F(AgentDiscoveryOpsTest, FindGameExecutableReportsTheMarkerItMetAndSuggestsSafe) {
    access().WritePeImage(L"C:\\Game\\Game-Win64-Shipping.exe", 4096);
    access().Write(L"C:\\Game\\EasyAntiCheat.exe", std::string(64, 'x'));
    AgentDiscoveryOps& ops = Ops();

    const AgentFrame reply = ops.FindGameExecutable(FindRequest("C:\\Game"));
    ExpectOk(reply);
    EXPECT_EQ(reply.fields[0], static_cast<int64_t>(ExeRule::Shipping));
    EXPECT_EQ(reply.fields[1], static_cast<int64_t>(SafetySuggestion::Safe));
    ASSERT_EQ(reply.strings.size(), 4u);
    // The name as the folder spelled it, and the sentence the page shows beside it: the file is the vendor's and the
    // profile it suggests never loads CaptureEngine into the game. It says nothing about the game using it.
    EXPECT_EQ(reply.strings[2], "EasyAntiCheat.exe");
    EXPECT_NE(reply.strings[3].find("Easy Anti-Cheat"), std::string::npos) << reply.strings[3];
    EXPECT_NE(reply.strings[3].find("is suggested"), std::string::npos) << reply.strings[3];
}

TEST_F(AgentDiscoveryOpsTest, FindGameExecutableRefusesAFolderItCannotRead) {
    AgentDiscoveryOps& ops = Ops();

    // A folder that is not there is the ranking's own reason, and the page shows that sentence rather than an empty
    // success - a game folder a store removed must not read as a game with no executable.
    ExpectRefused(ops.FindGameExecutable(FindRequest("C:\\Not Installed")),
                  "the install folder could not be listed");
}

TEST_F(AgentDiscoveryOpsTest, FindGameExecutableRefusesAFolderThatIsALink) {
    access().WritePeImage(L"C:\\Elsewhere\\game.exe", 4096);
    ASSERT_TRUE(access().MakeJunction(L"C:\\Linked", L"C:\\Elsewhere"));
    AgentDiscoveryOps& ops = Ops();

    // The listing refuses the link itself, so the walk never reads the folder it points at and the answer is the same
    // one an unreadable folder gets - which is what keeps this op inside the folder the person chose.
    ExpectRefused(ops.FindGameExecutable(FindRequest("C:\\Linked")), "the install folder could not be listed");
}

TEST_F(AgentDiscoveryOpsTest, FindGameExecutableRefusesAUninstallerOnlyFolder) {
    access().WritePeImage(L"C:\\Game\\unins000.exe", 4096);
    access().WritePeImage(L"C:\\Game\\_CommonRedist\\dxsetup.exe", 8192);
    AgentDiscoveryOps& ops = Ops();

    // The refused names are refused on the entry, not only on the choice, so neither the uninstaller nor the
    // redistributable inside the subfolder can be the answer.
    ExpectRefused(ops.FindGameExecutable(FindRequest("C:\\Game")), "the install folder holds no executable");
}

TEST_F(AgentDiscoveryOpsTest, FindGameExecutableRefusesWhatThisBuildCannotPerform) {
    AgentDiscoveryOps& ops = Ops();

    ExpectRefused(ops.FindGameExecutable(FindRequest("C:\\Game", 1)), "no find flags");
    // A request whose own row admits it but whose field list is short can only be built by a caller this side wrote,
    // which is why it is checked here as well: the body never trusts its caller.
    AgentFrame hollow = FindRequest("C:\\Game");
    hollow.fields.clear();
    ExpectRefused(ops.FindGameExecutable(hollow), "did not carry the folder");
}

TEST_F(AgentDiscoveryOpsTest, FindGameExecutableSpendsABudgetOfItsOwnAndObeysTheStopProbe) {
    access().WritePeImage(L"C:\\One\\One-Win64-Shipping.exe", 4096);
    access().WritePeImage(L"C:\\Two\\Two-Win64-Shipping.exe", 4096);
    // One directory may be listed per pass: a limiter shared between two calls would let the first folder spend it and
    // then refuse the second, which is exactly the failure this row is here to prevent.
    DiscoveryBudget budget;
    budget.max_files = 8;
    budget.max_directories = 1;
    budget.max_entries = 8;
    AgentDiscoveryOps& ops = Ops(budget);

    ExpectOk(ops.FindGameExecutable(FindRequest("C:\\One")));
    ExpectOk(ops.FindGameExecutable(FindRequest("C:\\Two")));

    // The same limiter's stop probe is the parent-exit rule, so a cancelled agent stops this walk at the checked point
    // a scan stops at - even though this pass is a fresh budget.
    bool stop = false;
    AgentDiscoveryOps& cancelled = Ops(budget, [&stop] { return stop; });
    ExpectOk(cancelled.FindGameExecutable(FindRequest("C:\\One")));
    stop = true;
    ExpectRefused(cancelled.FindGameExecutable(FindRequest("C:\\Two")), "the scan stopped before the walk finished");
}

TEST_F(AgentDiscoveryOpsTest, RefusesAPageOrAFindItCannotPerformAndFoldsItsLogLines) {
    AgentDiscoveryOps& ops = Ops();

    ExpectRefused(ops.DiscoverGames(PageRequest(-1, 4, 0)), "never negative");
    ExpectRefused(ops.DiscoverGames(PageRequest(0, 0, 0)), "between 1 and 8");
    ExpectRefused(
        ops.DiscoverGames(PageRequest(0, static_cast<int64_t>(kMaxGamePageEntries) + 1, 0)), "between 1 and 8");
    ExpectRefused(ops.DiscoverGames(PageRequest(0, 4, 2)), "one discover flag");
    ExpectRefused(ops.FindGameExecutable(FindRequest("C:\\Game", 1)), "no find flags");

    // One line per op and reason, at the warning level, with the reason as a stable token: a page that asks in a loop
    // must not become a line per request.
    EXPECT_EQ(CountLines(op_lines, "op discover_games refused: cursor"), 1u);
    EXPECT_EQ(CountLines(op_lines, "op discover_games refused: page_size"), 1u);
    EXPECT_EQ(CountLines(op_lines, "op discover_games refused: flags"), 1u);
    EXPECT_EQ(CountLines(op_lines, "op find_game_executable refused: flags"), 1u);
    for (const Logged& line : op_lines) {
        EXPECT_EQ(line.level, 1) << line.text;
        EXPECT_EQ(line.text.find('|'), std::string::npos) << line.text;
    }

    // The second refusal of the same reason is folded, and the folded count travels in the next line the heartbeat
    // lets through - so the suppression loses no count either.
    const size_t lines_before = CountLines(op_lines, "op discover_games refused: cursor");
    ExpectRefused(ops.DiscoverGames(PageRequest(-1, 4, 0)), "never negative");
    EXPECT_EQ(CountLines(op_lines, "op discover_games refused: cursor"), lines_before);
    now_ms += 60000;
    ExpectRefused(ops.DiscoverGames(PageRequest(-1, 4, 0)), "never negative");
    EXPECT_EQ(CountLines(op_lines, "op discover_games refused: cursor"), lines_before + 1);
    EXPECT_EQ(CountLines(op_lines, "(+1 unchanged)"), 1u);
}
