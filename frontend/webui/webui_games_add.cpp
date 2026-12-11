// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The Games page's Add game half (webui_games_api.h, see webui_games_routes.h for what the module owns): the folder
// choice that previews a profile, and the add that creates one. The listing and the rescan live in
// webui_games_routes.cpp, and webui_games_internal.h carries what both answer with.
//
// Neither arm writes anything itself: the choice runs two agent ops (pick_folder, then find_game_executable) and the add
// composes a settings change set and hands it to `RuntimeFacade::ApplySettings`, the runtime's own edit path. So the page
// gains a profile and no second way to the settings file.
#include "frontend/webui/webui_games_routes.h"

#include "frontend/agent/discovery_markers.h"
#include "frontend/webui/webui_games_api.h"
#include "frontend/webui/webui_games_internal.h"
#include "frontend/webui/webui_ini_names.h"

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ce::frontend::webui {
namespace {

using namespace games_detail;

// The stable reason a folder choice logged: which half failed and how, so the folded line names one cause per minute.
std::string ChooseReason(AgentAnswer answer, const char* step) {
    std::string reason = "choose/";
    reason += step;
    switch (answer) {
        case AgentAnswer::NoAgent:
            return reason + "/no_agent";
        case AgentAnswer::NotImplemented:
            return reason + "/not_implemented";
        case AgentAnswer::Failed:
            return reason + "/failed";
        case AgentAnswer::Unreadable:
            return reason + "/unreadable";
        case AgentAnswer::Ok:
            break;
    }
    return reason;
}

// The folder a picker starts in: the first folder the settings resolve, which is also a folder the agent admits a start
// folder against (its roots are these five). A page cannot name one itself, so the dialog can only open where the
// settings already point.
std::string PickStartFolder(RuntimeFacade& runtime) {
    SettingsPaths paths;
    if (!runtime.ResolveSettingsPaths(paths))
        return {};
    const std::string* candidates[] = {&paths.output_dir, &paths.replay_dir, &paths.screenshot_dir, &paths.benchmark_dir,
                                       &paths.session_log_dir};
    for (const std::string* candidate : candidates) {
        if (!candidate->empty())
            return *candidate;
    }
    return {};
}

// The add's body, or a written refusal. `base_revision` is required, because the change set it becomes is applied against
// a settings document the page read: an add over a file that moved is the editor's own 409, not a silent write.
struct AddRequest {
    uint64_t base_revision = 0;
    std::string name;
    std::string executable;
    bool safe = false;
};

bool ReadAddRequest(const HttpRequest& request, AddRequest& out, HttpResponse& response) {
    if (request.body.size() > games_api::kMaxBodyBytes) {
        WebUiRouter::WriteError(response, 413, "body_too_large", "That request is larger than this address accepts.");
        return false;
    }
    JsonLimits limits;
    limits.max_bytes = games_api::kMaxBodyBytes;
    limits.max_depth = 4;
    limits.max_values = 64;
    JsonValue body;
    if (!ParseJson(request.body, body, limits).ok() || body.kind != JsonKind::Object) {
        WebUiRouter::WriteError(response, 400, games_api::kInvalidBodyCode,
                                "Send {\"base_revision\":N,\"name\":\"...\",\"executable\":\"...\"}.");
        return false;
    }
    int64_t revision = 0;
    if (!body.GetInt("base_revision", revision) || revision < 0) {
        WebUiRouter::WriteError(response, 400, games_api::kInvalidBodyCode,
                                "Say which settings revision the profile is added against.");
        return false;
    }
    out.base_revision = static_cast<uint64_t>(revision);
    if (const JsonValue* name = body.Member("name")) {
        if (name->kind != JsonKind::String) {
            WebUiRouter::WriteError(response, 400, games_api::kInvalidBodyCode, "\"name\" must be a profile name.");
            return false;
        }
        out.name = name->text;
    }
    std::string executable;
    if (!body.GetString("executable", executable) || executable.empty()) {
        WebUiRouter::WriteError(response, 400, games_api::kInvalidBodyCode,
                                "Enter the game's program, for example C:\\Games\\Game\\game.exe.");
        return false;
    }
    if (executable.size() > games_api::kMaxValueBytes) {
        WebUiRouter::WriteError(response, 400, games_api::kInvalidBodyCode,
                                "That program path is longer than config.ini allows (" +
                                    std::to_string(games_api::kMaxValueBytes) + " bytes at most).");
        return false;
    }
    // The program is written as one quoted command, so a quotation mark in it would end the program token early: Windows
    // forbids the character in a file name, which is why refusing is the honest answer rather than escaping it.
    if (executable.find('"') != std::string::npos) {
        WebUiRouter::WriteError(response, 400, games_api::kInvalidBodyCode,
                                "A program path cannot contain a quotation mark.");
        return false;
    }
    if (!ini_names::IsWritableValue(executable)) {
        WebUiRouter::WriteError(response, 400, games_api::kInvalidBodyCode, "A program path is one line of text.");
        return false;
    }
    if (LastComponent(executable).empty()) {
        WebUiRouter::WriteError(response, 400, games_api::kInvalidBodyCode,
                                "Enter the game's program file, not its folder.");
        return false;
    }
    out.executable = executable;
    if (const JsonValue* safety = body.Member("safety")) {
        if (safety->kind != JsonKind::String ||
            (safety->text != games_api::kSafeSuggestion && safety->text != games_api::kNoSuggestion)) {
            WebUiRouter::WriteError(response, 400, games_api::kInvalidBodyCode, "\"safety\" is \"safe\" or \"none\".");
            return false;
        }
        out.safe = safety->text == games_api::kSafeSuggestion;
    }
    return true;
}

// The names the profiles that exist already hold, which is what makes a new profile's name unique.
std::vector<std::string> ProfileNames(const ProfileView& profiles) {
    std::vector<std::string> names;
    names.reserve(profiles.profiles.size());
    for (const ProfileEntry& profile : profiles.profiles)
        names.push_back(profile.name);
    return names;
}

}  // namespace

void WebUiGamesRoutes::HandleChoose(HttpResponse& out) {
    const std::string start = PickStartFolder(runtime_);
    if (start.empty()) {
        WebUiRouter::WriteError(out, 503, games_api::kUnavailableCode,
                                "Capture Engine could not read its folders, so no folder can be chosen.");
        LogRefusal("choose/no_folder");
        return;
    }
    agent::AgentFrame pick = agent::MakeAgentRequest(agent::AgentOp::PickFolder, 0);
    pick.fields.push_back(0);
    pick.strings.push_back(start);
    const agent::AgentFrame pick_reply = CallAgent(pick);
    std::string sentence;
    const AgentAnswer pick_answer = AnswerOf(pick_reply, sentence);
    if (pick_answer != AgentAnswer::Ok) {
        WriteAgentFailure(out, pick_answer, sentence);
        LogRefusal(ChooseReason(pick_answer, "picker"));
        return;
    }
    // An empty folder is this op's documented answer for a cancelled picker, not a failure.
    const std::string folder = pick_reply.strings.empty() ? std::string() : pick_reply.strings[0];
    if (folder.empty()) {
        JsonWriter writer(32);
        writer.BeginObject();
        writer.Key("cancelled");
        writer.Bool(true);
        writer.EndObject();
        WriteAnswer(out, writer);
        LogLine(0, "[WebUI.Games] choose: cancelled");
        return;
    }
    agent::AgentFrame find = agent::MakeAgentRequest(agent::AgentOp::FindGameExecutable, 0);
    find.fields.push_back(0);
    find.strings.push_back(folder);
    const agent::AgentFrame find_reply = CallAgent(find);
    std::string find_sentence;
    const AgentAnswer find_answer = AnswerOf(find_reply, find_sentence);
    if (find_answer == AgentAnswer::Failed && find_reply.status == agent::AgentStatus::Refused) {
        // The ranking refuses a folder it can name no executable in, and says why: that is an answer about the folder a
        // person picked, so the preview shows the folder beside that sentence instead of an error banner.
        JsonWriter writer(256 + folder.size() + find_sentence.size());
        writer.BeginObject();
        writer.Key("cancelled");
        writer.Bool(false);
        writer.Key("found");
        writer.Bool(false);
        writer.Key("folder");
        writer.String(folder);
        writer.Key("message");
        writer.String(find_sentence);
        writer.EndObject();
        WriteAnswer(out, writer);
        LogLine(0, "[WebUI.Games] choose: no executable in the chosen folder");
        return;
    }
    if (find_answer != AgentAnswer::Ok) {
        WriteAgentFailure(out, find_answer, find_sentence);
        LogRefusal(ChooseReason(find_answer, "ranking"));
        return;
    }
    // {2,2,4,4}: the rule, the suggestion, and the executable, its selector, the marker's name and the advice.
    if (find_reply.fields.size() < 2 || find_reply.strings.size() < 4 || find_reply.strings[0].empty()) {
        WriteAgentFailure(out, AgentAnswer::Unreadable, std::string());
        LogRefusal("choose/unreadable");
        return;
    }
    ProfileView profiles;
    ReadProfiles(runtime_, profiles);
    // The name the page offers: the install folder's own name, which is what a person recognizes as the game, and the
    // executable's when the folder has none (a drive root). The INI-name rules decide what survives and the names that
    // exist decide the number; the add repeats both, because the person may edit the field before it is written.
    std::string base = LastComponent(folder);
    if (base.empty())
        base = LastComponent(find_reply.strings[0]);
    const std::string name = ini_names::UniqueProfileName(base, ProfileNames(profiles));
    const std::string suggestion = find_reply.fields[1] == static_cast<int64_t>(agent::SafetySuggestion::Safe)
                                       ? std::string(games_api::kSafeSuggestion)
                                       : std::string(games_api::kNoSuggestion);
    JsonWriter writer(768 + folder.size() + find_reply.strings[0].size() + find_reply.strings[3].size());
    writer.BeginObject();
    writer.Key("cancelled");
    writer.Bool(false);
    writer.Key("found");
    writer.Bool(true);
    writer.Key("folder");
    writer.String(folder);
    writer.Key("executable");
    writer.String(find_reply.strings[0]);
    writer.Key("selector");
    writer.String(find_reply.strings[1]);
    writer.Key("name");
    writer.String(name);
    // The line the add writes, so the preview shows exactly that rather than describing it.
    writer.Key("launch");
    writer.String("\"" + find_reply.strings[0] + "\"");
    writer.Key("safety");
    writer.String(suggestion);
    writer.Key("marker");
    writer.String(find_reply.strings[2]);
    writer.Key("sentence");
    writer.String(find_reply.strings[3]);
    writer.EndObject();
    WriteAnswer(out, writer);
    LogLine(0, "[WebUI.Games] choose: a folder was ranked");
}

void WebUiGamesRoutes::HandleAdd(const HttpRequest& request, HttpResponse& out) {
    AddRequest add;
    if (!ReadAddRequest(request, add, out)) {
        LogRefusal("add/invalid_body");
        return;
    }
    ProfileView profiles;
    if (!ReadProfiles(runtime_, profiles)) {
        WebUiRouter::WriteError(out, 503, games_api::kUnavailableCode, "Settings storage is unavailable right now.");
        LogRefusal("add/no_settings");
        return;
    }
    if (const ProfileEntry* existing = ProfileFor(profiles, add.executable)) {
        WebUiRouter::WriteError(out, 409, games_api::kAlreadyAddedCode,
                                "The profile \"" + existing->name + "\" already names this game.");
        LogRefusal("add/already_added");
        return;
    }
    // The selector a profile matches its game by is the executable's own file name (discovery_scan.h's DiscoveredGame),
    // so it is derived from the path rather than carried beside it: one fact, one source.
    const std::string name = ini_names::UniqueProfileName(add.name, ProfileNames(profiles));
    SettingsChange change;
    change.base_revision = add.base_revision;
    change.profile = name;
    change.values.push_back(SettingEdit{"process", LastComponent(add.executable)});
    // A bare file name (a recently detected process the runtime knows only by name) is not a program Windows can
    // start, so the profile then carries no launch line: it still captures the game, and Choose a folder adds one later.
    if (LastComponent(add.executable) != add.executable)
        change.values.push_back(SettingEdit{"launch", "\"" + add.executable + "\""});
    if (add.safe) {
        // The conservative route the scan suggests for a game whose folder carries an anti-cheat marker: Windows Graphics
        // Capture and no DLL in the game (captureengine/config.ini.template, "ANTI-CHEAT SAFETY").
        change.values.push_back(SettingEdit{"video_capture", "wgc"});
        change.values.push_back(SettingEdit{"dll_injection", "never"});
    }
    const size_t written = change.values.size();
    const SettingsApplyResult result = runtime_.ApplySettings(change);
    switch (result.outcome) {
        case SettingsApplyOutcome::Applied: {
            JsonWriter writer(160 + name.size());
            writer.BeginObject();
            writer.Key("name");
            writer.String(name);
            writer.Key("revision");
            writer.Unsigned(result.revision);
            writer.Key("request");
            writer.Unsigned(result.request);
            writer.EndObject();
            WriteAnswer(out, writer);
            // A press, so one line: how many settings the profile carries, never the profile's name.
            LogLine(0, "[WebUI.Games] added a profile (" + std::to_string(written) + " settings)");
            return;
        }
        case SettingsApplyOutcome::Conflict: {
            // The editor's own 409 wording, with the revision the page has to reload to, because the settings moved under
            // the document this add was made against.
            JsonWriter writer(256);
            writer.BeginObject();
            writer.Key("error");
            writer.String(games_api::kConflictCode);
            writer.Key("message");
            writer.String("The settings changed while this page was open. Reload and add the game again.");
            writer.Key("revision");
            writer.Unsigned(result.revision);
            writer.EndObject();
            if (!writer.complete()) {
                WebUiRouter::WriteError(out, 500, "internal", "The server could not build the answer.");
                return;
            }
            out.status = 409;
            out.SetHeader("Content-Type", "application/json; charset=utf-8");
            out.body = writer.str();
            LogRefusal("add/conflict");
            return;
        }
        case SettingsApplyOutcome::Refused:
            // The runtime's own diagnosis, on the key it is about: the page has no row to place it on, so the sentence is
            // the answer.
            WebUiRouter::WriteError(out, 422, games_api::kRefusedCode,
                                    result.diagnostics.empty() || result.diagnostics.front().message.empty()
                                        ? "Capture Engine refused this profile and wrote nothing."
                                        : result.diagnostics.front().message);
            LogRefusal("add/refused");
            return;
        case SettingsApplyOutcome::Unavailable:
            WebUiRouter::WriteError(out, 503, games_api::kUnavailableCode,
                                    result.message.empty() ? "The settings are not available right now."
                                                           : result.message);
            LogRefusal("add/unavailable");
            return;
    }
}

void WebUiGamesRoutes::HandleRemove(const HttpRequest& request, HttpResponse& out) {
    if (request.body.size() > games_api::kMaxBodyBytes) {
        WebUiRouter::WriteError(out, 413, "body_too_large", "That request is larger than this address accepts.");
        LogRefusal("remove/body_too_large");
        return;
    }
    JsonLimits limits;
    limits.max_bytes = games_api::kMaxBodyBytes;
    JsonValue body;
    if (!ParseJson(request.body, body, limits).ok() || body.kind != JsonKind::Object) {
        WebUiRouter::WriteError(out, 400, games_api::kInvalidBodyCode, "The request body was not valid JSON.");
        LogRefusal("remove/invalid_body");
        return;
    }
    int64_t base_revision = 0;
    std::string name;
    if (!body.GetInt("base_revision", base_revision) || base_revision < 0 || !body.GetString("name", name) ||
        name.empty()) {
        WebUiRouter::WriteError(out, 400, games_api::kInvalidBodyCode,
                                "Provide both \"base_revision\" and the profile \"name\" to remove.");
        LogRefusal("remove/invalid_body");
        return;
    }
    ProfileView profiles;
    if (!ReadProfiles(runtime_, profiles)) {
        WebUiRouter::WriteError(out, 503, games_api::kUnavailableCode, "Settings storage is unavailable right now.");
        LogRefusal("remove/no_store");
        return;
    }
    bool found = false;
    for (const ProfileEntry& profile : profiles.profiles) {
        if (ini_names::NamesEqual(profile.name, name)) {
            found = true;
            name = profile.name;
            break;
        }
    }
    if (!found) {
        WebUiRouter::WriteError(out, 404, "not_found", "There is no profile called \"" + name + "\".");
        LogRefusal("remove/not_found");
        return;
    }
    const SettingsApplyResult result = runtime_.RemoveProfile(name, static_cast<uint64_t>(base_revision));
    switch (result.outcome) {
        case SettingsApplyOutcome::Applied: {
            JsonWriter writer(160 + name.size());
            writer.BeginObject();
            writer.Key("name");
            writer.String(name);
            writer.Key("revision");
            writer.Unsigned(result.revision);
            writer.Key("request");
            writer.Unsigned(result.request);
            writer.EndObject();
            WriteAnswer(out, writer);
            LogLine(0, "[WebUI.Games] removed a profile");
            return;
        }
        case SettingsApplyOutcome::Conflict: {
            JsonWriter writer(256);
            writer.BeginObject();
            writer.Key("error");
            writer.String(games_api::kConflictCode);
            writer.Key("message");
            writer.String("The settings changed while this page was open. Reload and try removing the profile again.");
            writer.Key("revision");
            writer.Unsigned(result.revision);
            writer.EndObject();
            if (!writer.complete()) {
                WebUiRouter::WriteError(out, 500, "internal", "The server could not build the answer.");
                return;
            }
            out.status = 409;
            out.SetHeader("Content-Type", "application/json; charset=utf-8");
            out.body = writer.str();
            LogRefusal("remove/conflict");
            return;
        }
        case SettingsApplyOutcome::Refused:
            WebUiRouter::WriteError(out, 422, games_api::kRefusedCode,
                                    result.diagnostics.empty() || result.diagnostics.front().message.empty()
                                        ? "Capture Engine could not remove this profile."
                                        : result.diagnostics.front().message);
            LogRefusal("remove/refused");
            return;
        case SettingsApplyOutcome::Unavailable:
            WebUiRouter::WriteError(out, 503, games_api::kUnavailableCode,
                                    result.message.empty() ? "The settings are not available right now."
                                                           : result.message);
            LogRefusal("remove/unavailable");
            return;
    }
}

}  // namespace ce::frontend::webui
