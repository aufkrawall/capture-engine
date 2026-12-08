// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The Games routes of webui_games_api.h (see webui_games_routes.h for what they own): the dispatch, the installed-game
// scan behind the listing and the rescan, and the document they answer. The folder choice and the add live in
// webui_games_add.cpp; what both sides answer with is webui_games_internal.h.
#include "frontend/webui/webui_games_routes.h"

#include "frontend/agent/agent_link.h"
#include "frontend/agent/discovery_budget.h"
#include "frontend/agent/discovery_markers.h"
#include "frontend/agent/discovery_sources.h"
#include "frontend/webui/webui_games_api.h"
#include "frontend/webui/webui_games_internal.h"

#include <chrono>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ce::frontend::webui {
namespace {

using namespace games_detail;

// The four paths as the router hands them over: relative to the session prefix and without the leading '/'.
constexpr std::string_view kListPath = games_api::kListPath.substr(1);
constexpr std::string_view kRescanPath = games_api::kRescanPath.substr(1);
constexpr std::string_view kChoosePath = games_api::kChoosePath.substr(1);
constexpr std::string_view kAddPath = games_api::kAddPath.substr(1);
constexpr std::string_view kRemovePath = games_api::kRemovePath.substr(1);
constexpr std::string_view kRecentPath = games_api::kRecentPath.substr(1);
constexpr std::string_view kRunningPath = games_api::kRunningPath.substr(1);

// The refusal gate's clock. Any monotonic millisecond count does, and steady_clock needs no Windows header here.
int64_t NowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

// One page of a discover_games answer, in the terms a cursor means: the entries it carried end at `end` - the next
// cursor while more follow, the total on the last page - which is what lets the caller tell a page of the list it holds
// from the first page of a list it does not.
struct PageReply {
    int64_t begin = 0;
    int64_t end = 0;
    int64_t next = 0;
    int64_t count = 0;
    bool more = false;
    int64_t stop = 0;
    int64_t total = 0;
    int64_t generation = 0;
    std::vector<std::string> strings;
};

bool ReadPageReply(const agent::AgentFrame& reply, PageReply& out) {
    // The reply the agent's own table promises: six fields and exactly two strings per game.
    if (reply.fields.size() < 6)
        return false;
    const int64_t count = reply.fields[1];
    if (count < 0 || count > static_cast<int64_t>(agent::kMaxGamePageEntries))
        return false;
    if (reply.strings.size() != static_cast<size_t>(count) * 2)
        return false;
    out.next = reply.fields[0];
    out.count = count;
    out.more = reply.fields[2] != 0;
    out.stop = reply.fields[3];
    out.total = reply.fields[4];
    out.generation = reply.fields[5];
    if (out.next < 0 || out.stop < 0 || out.stop > 5 || out.total < 0 || out.generation < 0)
        return false;
    out.end = out.more ? out.next : out.total;
    if (out.end < count)
        return false;
    out.begin = out.end - count;
    out.strings = reply.strings;
    return true;
}

// One game of the listing.
struct GameEntry {
    std::string name;
    std::string executable;
    std::string selector;
    std::string launcher;
    std::string safety;
    std::string marker;
    std::string sentence;
    std::string profile;  // the profile whose selector names this game, empty for none
};

// One game from the two strings of one entry: the five-part record and the display name. A record with fewer than five
// parts is dropped rather than guessed at, which is the same rule the agent's own reader documents.
bool ReadGame(const std::string& record, const std::string& name, GameEntry& out) {
    std::string_view parts[5];
    size_t begin = 0;
    for (size_t index = 0; index < 5; ++index) {
        const size_t bar = record.find('|', begin);
        if (bar == std::string::npos) {
            if (index != 4)
                return false;
            parts[index] = std::string_view(record).substr(begin);
            break;
        }
        parts[index] = std::string_view(record).substr(begin, bar - begin);
        begin = bar + 1;
    }
    out.name = name;
    out.executable = std::string(parts[0]);
    out.selector = std::string(parts[1]);
    out.launcher = std::string(parts[2]);
    out.safety = std::string(parts[3]);
    out.marker = std::string(parts[4]);
    if (out.executable.empty())
        return false;
    out.sentence.clear();
    return true;
}

// The anti-cheat posture sentence the scan words for a marker, rebuilt from the table and the function the agent used
// (discovery_markers.h), so the page shows one wording rather than a second copy of it. The record does not say whether
// the marker was a file or a folder, and no name is in both halves of the table, so both halves are asked.
std::string PostureSentence(std::string_view safety, std::string_view marker) {
    if (marker.empty() || safety != games_api::kSafeSuggestion)
        return {};
    const std::wstring wide = agent::WideFromUtf8(marker);
    const agent::AntiCheatMarker* entry = agent::FindAntiCheatMarker(wide, /*directory=*/false);
    if (!entry)
        entry = agent::FindAntiCheatMarker(wide, /*directory=*/true);
    if (!entry)
        return {};
    return agent::SuggestSafety(entry, wide).reason;
}

// What the document says about the scan besides the games themselves.
struct ScanView {
    bool agent_missing = false;
    std::string agent_sentence;
    int64_t generation = 0;
    int64_t total = 0;
    int64_t stop = 0;  // a LimitReason code, 0 = the pass finished inside its budget
    bool truncated = false;
    std::vector<GameEntry> games;
};

// Why a scan stopped early, as the stable token webui_games_api.h documents. The switch is over the agent's own enum,
// so a reason added there fails to compile here instead of reaching a page as "unknown".
const char* StopCode(int64_t reason) {
    switch (static_cast<agent::LimitReason>(reason)) {
        case agent::LimitReason::None:
            return "none";
        case agent::LimitReason::StopRequested:
            return "stop_requested";
        case agent::LimitReason::TimeBudget:
            return "time_budget";
        case agent::LimitReason::FileBudget:
            return "file_budget";
        case agent::LimitReason::DirectoryBudget:
            return "directory_budget";
        case agent::LimitReason::EntryBudget:
            return "entry_budget";
    }
    return "none";
}

void DescribeScan(const ScanView& scan, std::string& state, std::string& sentence) {
    sentence.clear();
    if (scan.agent_missing) {
        state = games_api::kStateNoAgent;
        sentence = scan.agent_sentence;
        return;
    }
    if (scan.generation == 0) {
        state = games_api::kStateNeverScanned;
        sentence = "Installed games have not been looked for yet.";
        return;
    }
    if (scan.stop != 0) {
        state = games_api::kStateStopped;
        sentence = "Looking for installed games stopped early (" +
                   std::string(agent::LimitReasonName(static_cast<agent::LimitReason>(scan.stop))) +
                   "), so the list may be missing some.";
        return;
    }
    state = games_api::kStateCached;
    if (scan.truncated)
        sentence = "This machine lists more games than this page shows.";
    else if (scan.total == 0)
        sentence = "No installed game was found.";
}

// One page request: the cursor of the page this module holds, the page size the frame's string bound allows, and the
// walk flag - which only a rescan sets.
agent::AgentFrame PageRequest(int64_t cursor, bool walk) {
    agent::AgentFrame request = agent::MakeAgentRequest(agent::AgentOp::DiscoverGames, 0);
    request.fields.push_back(cursor);
    request.fields.push_back(static_cast<int64_t>(agent::kMaxGamePageEntries));
    request.fields.push_back(walk ? 1 : 0);
    return request;
}

// Collects one scan's list. The first request carries the walk flag, every later page asks the same generation for its
// next page; a generation that changed under the cursor (another request rescanned, or the cache was invalidated) makes
// the agent answer from the top of the newer list, so what was collected is dropped and that list starts again.
template <class PageCall>
AgentResult ReadScan(const PageCall& call, bool walk, ScanView& view) {
    AgentResult result;
    int64_t cursor = 0;
    bool walking = walk;
    for (size_t round = 0; round < games_api::kMaxPages; ++round) {
        const agent::AgentFrame reply = call(cursor, walking);
        walking = false;
        std::string sentence;
        const AgentAnswer answer = AnswerOf(reply, sentence);
        if (answer != AgentAnswer::Ok) {
            result.answer = answer;
            result.sentence = std::move(sentence);
            return result;
        }
        PageReply page;
        if (!ReadPageReply(reply, page)) {
            result.answer = AgentAnswer::Unreadable;
            return result;
        }
        if (page.begin != cursor) {
            // Not the page this cursor asked for: the scan it belonged to is gone, and the agent answered from the top
            // of a newer list. What was collected belongs to the older one, so it goes and the newer starts at its
            // first page (the walk, if this call asked for one, has already happened).
            if (cursor == 0) {
                // The first page of a list always starts at 0, so a mismatch here is a wire this build cannot read.
                result.answer = AgentAnswer::Unreadable;
                return result;
            }
            view.games.clear();
            view.generation = page.generation;
            view.total = page.total;
            view.stop = page.stop;
            view.truncated = false;
            cursor = 0;
            continue;
        }
        if (cursor == 0) {
            // The first page of the list this document describes: the generation, the total and the reason the pass
            // ended with are its own, and every later page of it repeats them.
            view.generation = page.generation;
            view.total = page.total;
            view.stop = page.stop;
        }
        bool capReached = false;
        size_t recordsLeft = 0;
        for (size_t index = 0; index + 1 < page.strings.size(); index += 2) {
            GameEntry entry;
            if (!ReadGame(page.strings[index], page.strings[index + 1], entry))
                continue;  // a record this build cannot read is left out, as the agent's own reader leaves one out
            view.games.push_back(std::move(entry));
            if (view.games.size() >= games_api::kMaxGames) {
                capReached = true;
                recordsLeft = page.strings.size() - (index + 2);
                break;
            }
        }
        if (capReached) {
            // The document holds kMaxGames, so it is truncated only when the list really is longer: this page carried
            // more records, or the agent said another page follows. A machine with exactly kMaxGames games is not told
            // that anything was left out.
            view.truncated = recordsLeft > 0 || page.more;
            result.answer = AgentAnswer::Ok;
            return result;
        }
        if (!page.more) {
            view.total = page.total;
            view.stop = page.stop;
            result.answer = AgentAnswer::Ok;
            return result;
        }
        if (page.next <= cursor) {
            // A cursor that does not advance cannot be followed: the two builds disagree about the wire, which is not
            // something a person can act on, so the route answers its own sentence instead of looping.
            result.answer = AgentAnswer::Unreadable;
            return result;
        }
        cursor = page.next;
    }
    result.answer = AgentAnswer::Unreadable;
    return result;
}

void WriteListing(HttpResponse& out, const ScanView& scan, const ProfileView& profiles) {
    std::string state;
    std::string sentence;
    DescribeScan(scan, state, sentence);
    JsonWriter writer(1024 + scan.games.size() * 256 + profiles.profiles.size() * 96);
    writer.BeginObject();
    writer.Key("state");
    writer.String(state);
    writer.Key("sentence");
    writer.String(sentence);
    writer.Key("stop");
    writer.String(StopCode(scan.stop));
    writer.Key("generation");
    writer.Unsigned(static_cast<uint64_t>(scan.generation));
    writer.Key("total");
    writer.Unsigned(static_cast<uint64_t>(scan.total));
    writer.Key("truncated");
    writer.Bool(scan.truncated);
    writer.Key("profilesAvailable");
    writer.Bool(profiles.available);
    writer.Key("profiles");
    writer.BeginArray();
    for (const ProfileEntry& profile : profiles.profiles) {
        writer.BeginObject();
        writer.Key("name");
        writer.String(profile.name);
        writer.Key("selectors");
        writer.BeginArray();
        for (const std::string& selector : profile.selectors)
            writer.String(selector);
        writer.EndArray();
        writer.Key("launch");
        writer.String(profile.launch);
        writer.Key("injection");
        writer.String(profile.injection);
        writer.Key("overrides");
        writer.Unsigned(profile.overrides);
        writer.EndObject();
    }
    writer.EndArray();
    writer.Key("games");
    writer.BeginArray();
    for (const GameEntry& game : scan.games) {
        writer.BeginObject();
        writer.Key("name");
        writer.String(game.name);
        writer.Key("executable");
        writer.String(game.executable);
        writer.Key("selector");
        writer.String(game.selector);
        writer.Key("launcher");
        writer.String(game.launcher);
        writer.Key("safety");
        writer.String(game.safety);
        writer.Key("marker");
        writer.String(game.marker);
        writer.Key("sentence");
        writer.String(game.sentence);
        writer.Key("profile");
        if (game.profile.empty())
            writer.Null();
        else
            writer.String(game.profile);
        writer.EndObject();
    }
    writer.EndArray();
    writer.EndObject();
    WriteAnswer(out, writer);
}

}  // namespace

WebUiGamesRoutes::WebUiGamesRoutes(RuntimeFacade& runtime, LogSink log) : runtime_(runtime), log_(std::move(log)) {}

void WebUiGamesRoutes::LogLine(int32_t level, const std::string& line) {
    if (log_)
        log_(level, line);
}

void WebUiGamesRoutes::LogRefusal(std::string_view reason) {
    ::ce::frontend::ChangeGate::Verdict verdict;
    {
        std::lock_guard<std::mutex> lock(log_mutex_);
        verdict = refusal_gate_.Observe(reason, reason, NowMs());
    }
    if (!verdict)
        return;
    LogLine(1, "[WebUI.Games] refused: " + std::string(reason) + ::ce::frontend::SuppressedNote(verdict.suppressed));
}

agent::AgentFrame WebUiGamesRoutes::CallAgent(const agent::AgentFrame& request) const {
    if (agent::AgentLink* link = runtime_.Agent())
        return link->Call(request);
    // The seam's own "not running" answer, so a session whose agent refused to start shows that reason rather than a
    // second copy of it (webui_launch.cpp's rule for the launch route).
    agent::NoAgentLink none;
    return none.Call(request);
}

bool WebUiGamesRoutes::Handle(const HttpRequest& request, std::string_view path, HttpResponse& out) {
    if (!path.empty() && path.front() == '/')
        path.remove_prefix(1);
    const bool list = path == kListPath;
    const bool rescan = path == kRescanPath;
    const bool choose = path == kChoosePath;
    const bool add = path == kAddPath;
    const bool remove = path == kRemovePath;
    const bool recent = path == kRecentPath;
    const bool running = path == kRunningPath;
    if (!list && !rescan && !choose && !add && !remove && !recent && !running)
        return false;
    if (list || recent || running) {
        // A read, and the only method that could be made to compute a document for a request with no body. HEAD is
        // served like GET and the serializer drops the body, as the camera route does.
        if (request.method != "GET" && request.method != "HEAD") {
            WebUiRouter::WriteError(out, 405, "method_not_allowed", "This address only answers GET.");
            return true;
        }
        if (recent)
            HandleRecent(out);
        else if (running)
            HandleRunning(out);
        else
            HandleScan(/*walk=*/false, out);
        return true;
    }
    if (request.method != "POST") {
        WebUiRouter::WriteError(out, 405, "method_not_allowed", "This address only accepts POST.");
        return true;
    }
    if (rescan)
        HandleScan(/*walk=*/true, out);
    else if (choose)
        HandleChoose(out);
    else if (remove)
        HandleRemove(request, out);
    else
        HandleAdd(request, out);
    return true;
}

void WebUiGamesRoutes::HandleScan(bool walk, HttpResponse& out) {
    ProfileView profiles;
    ReadProfiles(runtime_, profiles);
    ScanView view;
    const AgentResult result =
        ReadScan([this](int64_t cursor, bool walking) { return CallAgent(PageRequest(cursor, walking)); }, walk, view);
    switch (result.answer) {
        case AgentAnswer::Ok:
            break;
        case AgentAnswer::NoAgent:
            if (walk) {
                // The rescan is the request that reads the machine, and it cannot without the process that may: one
                // sentence, the agent's own.
                WriteAgentFailure(out, result.answer, result.sentence);
                LogRefusal("scan/no_agent");
                return;
            }
            // The listing still answers: the profiles are the settings' own, and a page that can edit them is worth
            // more than an error page because no agent is running.
            view.agent_missing = true;
            view.agent_sentence = result.sentence;
            view.games.clear();
            break;
        case AgentAnswer::NotImplemented:
        case AgentAnswer::Failed:
        case AgentAnswer::Unreadable:
            WriteAgentFailure(out, result.answer, result.sentence);
            LogRefusal(result.answer == AgentAnswer::NotImplemented ? "scan/not_implemented"
                       : result.answer == AgentAnswer::Unreadable   ? "scan/unreadable"
                                                                    : "scan/failed");
            return;
    }
    // The join a page reads as "this game is set up": a profile whose selector names this game's process. The route
    // decides it, not the page, because the runtime's selector rule is the one that has to be honoured.
    for (GameEntry& game : view.games) {
        if (const ProfileEntry* profile = ProfileFor(profiles, game.executable))
            game.profile = profile->name;
        game.sentence = PostureSentence(game.safety, game.marker);
    }
    WriteListing(out, view, profiles);
    if (walk) {
        // A press, so one line: counts and a generation, never a path or a game's name.
        LogLine(0, "[WebUI.Games] rescan: " + std::to_string(view.games.size()) + " games, generation " +
                       std::to_string(view.generation));
    }
}

}  // namespace ce::frontend::webui
