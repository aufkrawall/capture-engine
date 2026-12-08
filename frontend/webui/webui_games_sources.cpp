// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The Games page's two other ways to find a game (webui_games_api.h): "Recently detected", the runtime's own list of the
// processes it hooked, and "Running windows", the desktop-user agent's list of the programs with a window open. Both
// join each entry to the profile that already names it, by the rule the installed list uses (webui_games_internal.h).
#include "frontend/webui/webui_games_routes.h"

#include "frontend/agent/agent_link.h"
#include "frontend/agent/agent_windows.h"
#include "frontend/webui/webui_games_api.h"
#include "frontend/webui/webui_games_internal.h"
#include "frontend/webui/webui_json.h"

#include <string>
#include <vector>

namespace ce::frontend::webui {
namespace {

using namespace games_detail;

// The sentence a running program's posture gets: the marker the agent met and what the suggestion means, or nothing.
std::string RunningPostureSentence(const agent::AgentWindowRecord& record) {
    if (record.safety != games_api::kSafeSuggestion || record.marker.empty())
        return {};
    return "Its folder holds " + record.marker +
           ", an anti-cheat file, so the profile captures without loading anything into the game.";
}

}  // namespace

void WebUiGamesRoutes::HandleRecent(HttpResponse& out) {
    ProfileView profiles;
    ReadProfiles(runtime_, profiles);
    const std::vector<TargetSnapshot> targets = runtime_.RecentTargets();
    JsonWriter writer(256 + targets.size() * 256);
    writer.BeginObject();
    writer.Key("targets");
    writer.BeginArray();
    for (const TargetSnapshot& target : targets) {
        if (target.process_name.empty())
            continue;
        writer.BeginObject();
        writer.Key("process");
        writer.String(target.process_name);
        writer.Key("pid");
        writer.Unsigned(target.pid);
        writer.Key("graphicsApi");
        writer.String(GraphicsApiName(target.graphics_api));
        writer.Key("frameGeneration");
        writer.String(FrameGenerationName(target.fg_kind));
        writer.Key("injected");
        writer.Bool(target.injected);
        writer.Key("profile");
        if (const ProfileEntry* profile = ProfileFor(profiles, target.process_name))
            writer.String(profile->name);
        else
            writer.Null();
        writer.EndObject();
    }
    writer.EndArray();
    writer.EndObject();
    WriteAnswer(out, writer);
}

void WebUiGamesRoutes::HandleRunning(HttpResponse& out) {
    ProfileView profiles;
    ReadProfiles(runtime_, profiles);
    const agent::AgentFrame reply = CallAgent(agent::MakeAgentRequest(agent::AgentOp::ListWindows, 1));
    std::string sentence;
    const AgentAnswer answer = AnswerOf(reply, sentence);
    JsonWriter writer(512 + reply.strings.size() * 512);
    writer.BeginObject();
    if (answer == AgentAnswer::NoAgent) {
        // The other lists still work without the agent, so this one says why it is empty rather than failing the tab.
        writer.Key("state");
        writer.String(games_api::kStateNoAgent);
        writer.Key("sentence");
        writer.String(sentence);
        writer.Key("total");
        writer.Unsigned(0);
        writer.Key("truncated");
        writer.Bool(false);
        writer.Key("windows");
        writer.BeginArray();
        writer.EndArray();
        writer.EndObject();
        WriteAnswer(out, writer);
        LogRefusal("running/no_agent");
        return;
    }
    if (answer != AgentAnswer::Ok) {
        WriteAgentFailure(out, answer, sentence);
        LogRefusal(answer == AgentAnswer::NotImplemented ? "running/not_implemented" : "running/failed");
        return;
    }
    std::vector<agent::AgentWindowRecord> records;
    for (const std::string& text : reply.strings) {
        agent::AgentWindowRecord record;
        if (agent::ReadWindowRecord(text, record))
            records.push_back(std::move(record));
    }
    if (records.size() != reply.strings.size()) {
        // A record this build did not write is a protocol mismatch between two builds, not something a person can act on.
        WriteAgentFailure(out, AgentAnswer::Unreadable, "");
        LogRefusal("running/unreadable");
        return;
    }
    const int64_t total = reply.fields.empty() ? 0 : reply.fields[0];
    writer.Key("state");
    writer.String(games_api::kStateListed);
    writer.Key("sentence");
    writer.String(records.empty() ? "No program has a window open right now." : "");
    writer.Key("total");
    writer.Unsigned(total < 0 ? 0u : static_cast<uint64_t>(total));
    writer.Key("truncated");
    writer.Bool(total > static_cast<int64_t>(records.size()));
    writer.Key("windows");
    writer.BeginArray();
    for (const agent::AgentWindowRecord& record : records) {
        writer.BeginObject();
        writer.Key("title");
        writer.String(record.title);
        writer.Key("executable");
        writer.String(record.executable);
        writer.Key("selector");
        writer.String(LastComponent(record.executable));
        writer.Key("pid");
        writer.Unsigned(record.pid);
        writer.Key("safety");
        writer.String(record.safety);
        writer.Key("marker");
        writer.String(record.marker);
        writer.Key("sentence");
        writer.String(RunningPostureSentence(record));
        writer.Key("profile");
        if (const ProfileEntry* profile = ProfileFor(profiles, record.executable))
            writer.String(profile->name);
        else
            writer.Null();
        writer.EndObject();
    }
    writer.EndArray();
    writer.EndObject();
    WriteAnswer(out, writer);
}

}  // namespace ce::frontend::webui
