// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The Games page's writing half (webui_games_api.h, see webui_games_routes.h for what the module owns): the program
// choice that fills the Add game form, the add that creates a profile, the capture route a listed game is switched to,
// and the removal. The listing and the rescan live in webui_games_routes.cpp, and webui_games_internal.h carries what
// both answer with.
//
// Nothing here writes a file: every change is a settings change set handed to `RuntimeFacade::ApplySettings`, the
// runtime's own edit path. So the page gains a profile and no second way to the settings file.
#include "frontend/webui/webui_games_routes.h"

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

// The stable reason a program choice logged: how it failed, so the folded line names one cause per minute.
std::string ChooseReason(AgentAnswer answer) {
    switch (answer) {
        case AgentAnswer::NoAgent:
            return "choose/no_agent";
        case AgentAnswer::NotImplemented:
            return "choose/not_implemented";
        case AgentAnswer::Unreadable:
            return "choose/unreadable";
        case AgentAnswer::Failed:
        case AgentAnswer::Ok:
            break;
    }
    return "choose/failed";
}

std::string FolderOf(std::string_view path) {
    const size_t separator = path.find_last_of("\\/");
    if (separator == std::string_view::npos)
        return {};
    // A drive's own folder keeps its separator: "D:" is whatever folder is current on that drive.
    return std::string(path.substr(0, separator == 2 ? 3 : separator));
}

// The folders games keep their programs in, which say nothing about the game.
bool IsProgramFolder(std::string_view name) {
    for (const std::string_view known : {"bin", "bin32", "bin64", "binaries", "win32", "win64", "wingdk", "x64", "x86",
                                         "x64_dx12", "system", "retail", "_retail_", "release", "shipping", "support64",
                                         "windowsnoeditor", "windows"}) {
        if (EqualIgnoringCase(name, known))
            return true;
    }
    return false;
}

// The name a profile for this program is offered: the folder the game is installed in, which is what a person
// recognizes, or the program's own name when no folder says more than "bin" or a whole drive.
std::string ProfileNameOf(const std::string& executable) {
    std::string folder = FolderOf(executable);
    while (folder.size() > 3 && IsProgramFolder(LastComponent(folder)))
        folder = FolderOf(folder);
    const std::string name = LastComponent(folder);
    if (folder.size() > 3 && !name.empty() && !IsProgramFolder(name))
        return name;
    const std::string program = LastComponent(executable);
    return program.substr(0, program.find_last_of('.'));
}

// How a game is captured, as the page names it: the two facts a person decides, and the two settings they become.
struct CaptureRoute {
    bool injection = false;
    std::string capture;
};

void AppendRoute(SettingsChange& change, const CaptureRoute& route) {
    change.values.push_back(SettingEdit{"video_capture", route.capture});
    // Always written, never left to follow the video source: what the page shows as off has to stay off when somebody
    // changes the global capture method.
    change.values.push_back(SettingEdit{"dll_injection", route.injection ? "always" : "never"});
}

void RefuseBody(HttpResponse& response, const std::string& sentence) {
    WebUiRouter::WriteError(response, 400, games_api::kInvalidBodyCode, sentence);
}

// The body every write carries: an object with the revision the page read, because a change set over a document that
// moved is the editor's own 409 and not a silent write. False with a written refusal.
bool ReadWriteBody(const HttpRequest& request, JsonValue& body, uint64_t& base_revision, HttpResponse& response) {
    if (request.body.size() > games_api::kMaxBodyBytes) {
        WebUiRouter::WriteError(response, 413, "body_too_large", "That request is larger than this address accepts.");
        return false;
    }
    JsonLimits limits;
    limits.max_bytes = games_api::kMaxBodyBytes;
    limits.max_depth = 4;
    limits.max_values = 64;
    if (!ParseJson(request.body, body, limits).ok() || body.kind != JsonKind::Object) {
        RefuseBody(response, "The request body was not valid JSON.");
        return false;
    }
    int64_t revision = 0;
    if (!body.GetInt("base_revision", revision) || revision < 0) {
        RefuseBody(response, "Say which settings revision this change is made against.");
        return false;
    }
    base_revision = static_cast<uint64_t>(revision);
    return true;
}

// The capture route of a body. Both facts are required: a profile without them records nothing at all, and whether
// Capture Engine loads into a game is never decided by leaving a field out.
bool ReadRoute(const JsonValue& body, CaptureRoute& route, HttpResponse& response) {
    if (!body.GetBool("injection", route.injection)) {
        RefuseBody(response, "Choose whether this game is captured with or without injection.");
        return false;
    }
    bool known = false;
    if (body.GetString("capture", route.capture)) {
        for (const std::string_view method : games_api::kCaptureMethods)
            known = known || route.capture == method;
    }
    if (!known) {
        RefuseBody(response, "Choose how this game's video is captured.");
        return false;
    }
    if (route.capture == games_api::kCaptureInject && !route.injection) {
        RefuseBody(response, "The in-game hook needs injection. Turn injection on or choose another capture method.");
        return false;
    }
    return true;
}

// One line of text a setting can hold, or a written refusal.
bool ReadLine(const std::string& text, const char* what, HttpResponse& response) {
    if (text.size() > games_api::kMaxValueBytes) {
        RefuseBody(response, std::string(what) + " is longer than config.ini allows (" +
                                 std::to_string(games_api::kMaxValueBytes) + " bytes at most).");
        return false;
    }
    if (!ini_names::IsWritableValue(text)) {
        RefuseBody(response, std::string(what) + " has to be one line of text.");
        return false;
    }
    return true;
}

struct AddRequest {
    uint64_t base_revision = 0;
    std::string name;
    std::string executable;
    std::string launch;
    CaptureRoute route;
};

bool ReadAddRequest(const HttpRequest& request, AddRequest& out, HttpResponse& response) {
    JsonValue body;
    if (!ReadWriteBody(request, body, out.base_revision, response))
        return false;
    for (const auto& field : {std::pair{"name", &out.name}, std::pair{"launch", &out.launch}}) {
        if (body.Member(field.first) && !body.GetString(field.first, *field.second)) {
            RefuseBody(response, std::string("\"") + field.first + "\" must be text.");
            return false;
        }
    }
    if (!body.GetString("executable", out.executable) || out.executable.empty()) {
        RefuseBody(response, "Enter the game's program, for example C:\\Games\\Game\\game.exe.");
        return false;
    }
    if (!ReadLine(out.executable, "A program path", response) || !ReadLine(out.launch, "A start command", response))
        return false;
    // The program is written as one quoted command, so a quotation mark in it would end the program token early: Windows
    // forbids the character in a file name, which is why refusing is the honest answer rather than escaping it.
    if (out.executable.find('"') != std::string::npos) {
        RefuseBody(response, "A program path cannot contain a quotation mark.");
        return false;
    }
    const std::string program = LastComponent(out.executable);
    if (program.empty()) {
        RefuseBody(response, "Enter the game's program file, not its folder.");
        return false;
    }
    // A bare file name (a recently detected process the runtime knows only by name) is not a program Windows can start,
    // so the profile then carries no launch line: it still captures the game.
    if (out.launch.empty() && program != out.executable)
        out.launch = "\"" + out.executable + "\"";
    return ReadRoute(body, out.route, response);
}

// The names the profiles that exist already hold, which is what makes a new profile's name unique.
std::vector<std::string> ProfileNames(const ProfileView& profiles) {
    std::vector<std::string> names;
    names.reserve(profiles.profiles.size());
    for (const ProfileEntry& profile : profiles.profiles)
        names.push_back(profile.name);
    return names;
}

// The answer of one settings write, whichever action made it. `action` is the stable word its refusals are logged
// under, and true means the change was accepted.
bool WriteApplyAnswer(HttpResponse& out, const SettingsApplyResult& result, const std::string& name,
                      std::string& refusal) {
    const auto first_diagnostic = [&result](const char* otherwise) {
        return result.diagnostics.empty() || result.diagnostics.front().message.empty()
                   ? std::string(otherwise)
                   : result.diagnostics.front().message;
    };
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
            return true;
        }
        case SettingsApplyOutcome::Conflict: {
            // The editor's own 409, with the revision the page has to reload to, because the settings moved under the
            // document this change was made against.
            JsonWriter writer(256);
            writer.BeginObject();
            writer.Key("error");
            writer.String(games_api::kConflictCode);
            writer.Key("message");
            writer.String("The settings changed while this page was open. The list was reloaded; try again.");
            writer.Key("revision");
            writer.Unsigned(result.revision);
            writer.EndObject();
            WriteAnswer(out, writer);
            if (out.status == 200)
                out.status = 409;
            refusal = "conflict";
            return false;
        }
        case SettingsApplyOutcome::Refused:
            // The runtime's own diagnosis, on the key it is about: the page has no row to place it on, so the sentence is
            // the answer.
            WebUiRouter::WriteError(out, 422, games_api::kRefusedCode,
                                    first_diagnostic("Capture Engine refused this change and wrote nothing."));
            refusal = "refused";
            return false;
        case SettingsApplyOutcome::Unavailable:
            WebUiRouter::WriteError(
                out, 503, games_api::kUnavailableCode,
                result.message.empty() ? "The settings are not available right now." : result.message);
            refusal = "unavailable";
            return false;
    }
    return false;
}

}  // namespace

void WebUiGamesRoutes::HandleChoose(HttpResponse& out) {
    agent::AgentFrame pick = agent::MakeAgentRequest(agent::AgentOp::PickFolder, 0);
    pick.fields.push_back(agent::kPickProgram);
    // No start folder: the dialog opens where the last game was chosen, which no setting knows.
    pick.strings.emplace_back();
    const agent::AgentFrame pick_reply = CallAgent(pick);
    std::string sentence;
    const AgentAnswer pick_answer = AnswerOf(pick_reply, sentence);
    if (pick_answer != AgentAnswer::Ok) {
        WriteAgentFailure(out, pick_answer, sentence);
        LogRefusal(ChooseReason(pick_answer));
        return;
    }
    // An empty answer is this op's documented word for a cancelled dialog, not a failure.
    const std::string executable = pick_reply.strings.empty() ? std::string() : pick_reply.strings[0];
    if (executable.empty()) {
        JsonWriter writer(32);
        writer.BeginObject();
        writer.Key("cancelled");
        writer.Bool(true);
        writer.EndObject();
        WriteAnswer(out, writer);
        LogLine(0, "[WebUI.Games] choose: cancelled");
        return;
    }
    // What a person finds in a game's folder is often a small program that only starts the game, and a profile is
    // matched by process name. The ranking the scan uses names the program it would have chosen there, as a suggestion:
    // the choice stands until the person takes it. A folder it can say nothing about is no failure of the choice.
    std::string game;
    agent::AgentFrame find = agent::MakeAgentRequest(agent::AgentOp::FindGameExecutable, 0);
    find.fields.push_back(0);
    find.strings.push_back(FolderOf(executable));
    const agent::AgentFrame find_reply = CallAgent(find);
    if (AnswerOf(find_reply, sentence) == AgentAnswer::Ok && !find_reply.strings.empty() &&
        !EqualIgnoringCase(LastComponent(find_reply.strings[0]), LastComponent(executable)))
        game = find_reply.strings[0];

    ProfileView profiles;
    ReadProfiles(runtime_, profiles);
    const std::string name = ini_names::UniqueProfileName(ProfileNameOf(executable), ProfileNames(profiles));
    const ProfileEntry* owner = ProfileFor(profiles, executable);
    JsonWriter writer(256 + executable.size() + game.size());
    writer.BeginObject();
    writer.Key("cancelled");
    writer.Bool(false);
    writer.Key("executable");
    writer.String(executable);
    writer.Key("name");
    writer.String(name);
    writer.Key("suggested");
    if (game.empty())
        writer.Null();
    else
        writer.String(game);
    writer.Key("profile");
    if (owner)
        writer.String(owner->name);
    else
        writer.Null();
    writer.EndObject();
    WriteAnswer(out, writer);
    LogLine(0, game.empty() ? "[WebUI.Games] choose: a program was chosen"
                            : "[WebUI.Games] choose: a program was chosen, another one was suggested");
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
    if (!add.launch.empty())
        change.values.push_back(SettingEdit{"launch", add.launch});
    AppendRoute(change, add.route);
    std::string refusal;
    if (!WriteApplyAnswer(out, runtime_.ApplySettings(change), name, refusal)) {
        LogRefusal("add/" + refusal);
        return;
    }
    // A press, so one line: how the profile captures, never the profile's name.
    LogLine(0, "[WebUI.Games] added a profile (capture=" + add.route.capture +
                   ", injection=" + (add.route.injection ? "on" : "off") + ")");
}

void WebUiGamesRoutes::HandleCapture(const HttpRequest& request, HttpResponse& out) {
    JsonValue body;
    uint64_t base_revision = 0;
    std::string name;
    CaptureRoute route;
    ProfileView profiles;
    if (!ReadWriteBody(request, body, base_revision, out) || !ReadRoute(body, route, out)) {
        LogRefusal("capture/invalid_body");
        return;
    }
    if (!ReadNamedProfile(body, profiles, name, "capture", out))
        return;
    SettingsChange change;
    change.base_revision = base_revision;
    change.profile = name;
    AppendRoute(change, route);
    std::string refusal;
    if (!WriteApplyAnswer(out, runtime_.ApplySettings(change), name, refusal)) {
        LogRefusal("capture/" + refusal);
        return;
    }
    LogLine(0, "[WebUI.Games] changed a profile (capture=" + route.capture +
                   ", injection=" + (route.injection ? "on" : "off") + ")");
}

void WebUiGamesRoutes::HandleRemove(const HttpRequest& request, HttpResponse& out) {
    JsonValue body;
    uint64_t base_revision = 0;
    std::string name;
    ProfileView profiles;
    if (!ReadWriteBody(request, body, base_revision, out)) {
        LogRefusal("remove/invalid_body");
        return;
    }
    if (!ReadNamedProfile(body, profiles, name, "remove", out))
        return;
    std::string refusal;
    if (!WriteApplyAnswer(out, runtime_.RemoveProfile(name, base_revision), name, refusal)) {
        LogRefusal("remove/" + refusal);
        return;
    }
    LogLine(0, "[WebUI.Games] removed a profile");
}

bool WebUiGamesRoutes::ReadNamedProfile(const JsonValue& body, games_detail::ProfileView& profiles, std::string& name,
                                        const std::string& action, HttpResponse& out) {
    if (!body.GetString("name", name) || name.empty()) {
        RefuseBody(out, "Say which profile this is about.");
        LogRefusal(action + "/invalid_body");
        return false;
    }
    if (!ReadProfiles(runtime_, profiles)) {
        WebUiRouter::WriteError(out, 503, games_api::kUnavailableCode, "Settings storage is unavailable right now.");
        LogRefusal(action + "/no_settings");
        return false;
    }
    for (const ProfileEntry& profile : profiles.profiles) {
        if (ini_names::NamesEqual(profile.name, name)) {
            name = profile.name;
            return true;
        }
    }
    WebUiRouter::WriteError(out, 404, "not_found", "There is no profile called \"" + name + "\".");
    LogRefusal(action + "/not_found");
    return false;
}

}  // namespace ce::frontend::webui
