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
#include "frontend/webui/webui_running_programs.h"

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
    std::string name = LastComponent(folder);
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
// moved is the editor's own 409 and not a silent write. False with a written refusal. `max_values` bounds the parse: a
// single write's body is a handful of fields, add_many's a list of games.
bool ReadWriteBody(const HttpRequest& request, JsonValue& body, uint64_t& base_revision, HttpResponse& response,
                   size_t max_values = 64) {
    if (request.body.size() > games_api::kMaxBodyBytes) {
        WebUiRouter::WriteError(response, 413, "body_too_large", "That request is larger than this address accepts.");
        return false;
    }
    JsonLimits limits;
    limits.max_bytes = games_api::kMaxBodyBytes;
    limits.max_depth = 4;
    limits.max_values = max_values;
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

// One game an add writes: what the person chose or a list found. add_many reads one of these per entry.
struct AddedGame {
    std::string name;
    std::string executable;
    std::string launch;
    bool match_path = false;
};

struct AddRequest {
    uint64_t base_revision = 0;
    AddedGame game;
    CaptureRoute route;
};

std::string TrimBlanks(std::string_view text) {
    size_t start = 0;
    while (start < text.size() && (text[start] == ' ' || text[start] == '\t'))
        ++start;
    size_t end = text.size();
    while (end > start && (text[end - 1] == ' ' || text[end - 1] == '\t'))
        --end;
    return std::string(text.substr(start, end - start));
}

// The `process=` selector written for an added game: the full/partial path when `match_path` is true or when the user
// typed a relative path suffix (e.g. `SubDir\game.exe`), otherwise the executable's own file name.
std::string SelectorFor(const AddedGame& game) {
    if (game.match_path)
        return game.executable;
    if (game.executable.find_first_of("\\/") != std::string::npos && !IsAbsolutePath(game.executable))
        return game.executable;
    return LastComponent(game.executable);
}

const ProfileEntry* FindBySelector(const ProfileView& profiles, std::string_view selector,
                                   std::string_view exclude_profile = {}) {
    if (selector.empty())
        return nullptr;
    for (const ProfileEntry& profile : profiles.profiles) {
        if (!exclude_profile.empty() && ini_names::NamesEqual(profile.name, exclude_profile))
            continue;
        if (!profile.process.empty() && SelectorsEqual(profile.process, selector))
            return &profile;
    }
    return nullptr;
}

bool ValidateProcessSelector(const std::string& process, HttpResponse& response) {
    if (process.empty()) {
        RefuseBody(response, "Enter the game's program, for example game.exe or C:\\Games\\Game\\game.exe.");
        return false;
    }
    if (!ReadLine(process, "A program path", response))
        return false;
    if (process.find('"') != std::string::npos) {
        RefuseBody(response, "A program path cannot contain a quotation mark.");
        return false;
    }
    if (LastComponent(process).empty()) {
        RefuseBody(response, "Enter the game's program file, not its folder.");
        return false;
    }
    return true;
}

// The game fields of `object` (an add's body or one entry of add_many's list). False with a written refusal.
bool ReadGame(const JsonValue& object, AddedGame& out, HttpResponse& response) {
    if (object.kind != JsonKind::Object) {
        RefuseBody(response, "Each game has to be an object.");
        return false;
    }
    for (const auto& field : {std::pair{"name", &out.name}, std::pair{"launch", &out.launch}}) {
        if (object.Member(field.first) && !object.GetString(field.first, *field.second)) {
            RefuseBody(response, std::string("\"") + field.first + "\" must be text.");
            return false;
        }
    }
    if (object.Member("match_path") && !object.GetBool("match_path", out.match_path)) {
        RefuseBody(response, "\"match_path\" must be true or false.");
        return false;
    }
    if (!object.GetString("executable", out.executable) || out.executable.empty()) {
        RefuseBody(response, "Enter the game's program, for example C:\\Games\\Game\\game.exe.");
        return false;
    }
    if (!ValidateProcessSelector(out.executable, response) || !ReadLine(out.launch, "A start command", response))
        return false;
    // Only an absolute path can be started directly by Windows; a bare name or partial path suffix carries no launch
    // line unless the caller supplied one explicitly.
    if (out.launch.empty() && IsAbsolutePath(out.executable))
        out.launch = "\"" + out.executable + "\"";
    return true;
}

bool ReadAddRequest(const HttpRequest& request, AddRequest& out, HttpResponse& response) {
    JsonValue body;
    return ReadWriteBody(request, body, out.base_revision, response) && ReadGame(body, out.game, response) &&
           ReadRoute(body, out.route, response);
}

// The profile change set one game becomes, under `name`.
SettingsChange ProfileChange(const AddedGame& game, const std::string& name, const CaptureRoute& route,
                             uint64_t base_revision) {
    SettingsChange change;
    change.base_revision = base_revision;
    change.profile = name;
    change.values.push_back(SettingEdit{"process", SelectorFor(game)});
    if (!game.launch.empty())
        change.values.push_back(SettingEdit{"launch", game.launch});
    AppendRoute(change, route);
    return change;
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
// `running` (an add only): the game is running already, written as the answer's "running" (webui_running_programs.h).
bool WriteApplyAnswer(HttpResponse& out, const SettingsApplyResult& result, const std::string& name,
                      std::string& refusal, const bool* running = nullptr) {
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
            if (running) {
                writer.Key("running");
                writer.Bool(*running);
            }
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
    std::string start;
    if (preferences_) {
        UiPreferences prefs;
        if (preferences_->Load(prefs))
            start = prefs.last_program_dir;
    }
    pick.strings.push_back(std::move(start));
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
    const std::string chosen_folder = FolderOf(executable);
    if (!chosen_folder.empty() && preferences_) {
        (void)preferences_->Update([&](UiPreferences& prefs) {
            if (prefs.last_program_dir == chosen_folder)
                return false;
            prefs.last_program_dir = chosen_folder;
            return true;
        });
    }
    // What a person finds in a game's folder is often a small program that only starts the game, and a profile is
    // matched by process name. The ranking the scan uses names the program it would have chosen there, as a suggestion:
    // the choice stands until the person takes it. A folder it can say nothing about is no failure of the choice, and
    // neither is one of the game's other builds (strings 2 on): choosing the DX12 program of a game whose ranking
    // chose its Vulkan one is a choice of build, not of a starter.
    std::string game;
    agent::AgentFrame find = agent::MakeAgentRequest(agent::AgentOp::FindGameExecutable, 0);
    find.fields.push_back(0);
    find.strings.push_back(FolderOf(executable));
    const agent::AgentFrame find_reply = CallAgent(find);
    if (AnswerOf(find_reply, sentence) == AgentAnswer::Ok && !find_reply.strings.empty()) {
        bool known = EqualIgnoringCase(LastComponent(find_reply.strings[0]), LastComponent(executable));
        for (size_t index = 2; index < find_reply.strings.size() && !known; ++index)
            known = EqualIgnoringCase(LastComponent(find_reply.strings[index]), LastComponent(executable));
        if (!known)
            game = find_reply.strings[0];
    }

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
    const std::string selector = SelectorFor(add.game);
    const ProfileEntry* existing = FindBySelector(profiles, selector);
    if (!existing && !add.game.match_path && selector.find_first_of("\\/") == std::string::npos)
        existing = ProfileFor(profiles, add.game.executable);
    if (existing) {
        WebUiRouter::WriteError(out, 409, games_api::kAlreadyAddedCode,
                                "The profile \"" + existing->name + "\" already names this game.");
        LogRefusal("add/already_added");
        return;
    }
    const std::string name = ini_names::UniqueProfileName(add.game.name, ProfileNames(profiles));
    std::string refusal;
    const SettingsApplyResult applied =
        runtime_.ApplySettings(ProfileChange(add.game, name, add.route, add.base_revision));
    // Asked only once the profile exists: a running game is attached to now, so the page can say what that misses.
    const bool running = applied.outcome == SettingsApplyOutcome::Applied &&
                         IsProgramRunning(add.game.executable, RunningProcessPaths());
    if (!WriteApplyAnswer(out, applied, name, refusal, &running)) {
        LogRefusal("add/" + refusal);
        return;
    }
    // A press, so one line: how the profile captures, never the profile's name.
    LogLine(0, "[WebUI.Games] added a profile (capture=" + add.route.capture +
                   ", injection=" + (add.route.injection ? "on" : "off") + ", running=" + (running ? "yes" : "no") +
                   ")");
}

void WebUiGamesRoutes::HandleAddMany(const HttpRequest& request, HttpResponse& out) {
    JsonValue body;
    uint64_t base_revision = 0;
    CaptureRoute route;
    // The body's byte cap is what bounds the parse (every value costs at least two bytes), so a list over the game cap
    // still parses and is told that cap below instead of "not valid JSON".
    if (!ReadWriteBody(request, body, base_revision, out, games_api::kMaxBodyBytes / 2) ||
        !ReadRoute(body, route, out)) {
        LogRefusal("add_many/invalid_body");
        return;
    }
    const JsonValue* list = body.Member("games");
    if (!list || list->kind != JsonKind::Array || list->items.empty()) {
        RefuseBody(out, "Choose at least one game to add.");
        LogRefusal("add_many/invalid_body");
        return;
    }
    if (list->items.size() > games_api::kMaxAddGames) {
        RefuseBody(out, "At most " + std::to_string(games_api::kMaxAddGames) + " games can be added at once.");
        LogRefusal("add_many/too_many");
        return;
    }
    // Every game is read before anything is decided, so one an add would refuse refuses the whole request.
    std::vector<AddedGame> games(list->items.size());
    for (size_t index = 0; index < games.size(); ++index) {
        if (!ReadGame(list->items[index], games[index], out)) {
            LogRefusal("add_many/invalid_body");
            return;
        }
    }
    ProfileView profiles;
    if (!ReadProfiles(runtime_, profiles)) {
        WebUiRouter::WriteError(out, 503, games_api::kUnavailableCode, "Settings storage is unavailable right now.");
        LogRefusal("add_many/no_settings");
        return;
    }
    // A game a profile already names - or one this request named earlier, because two profiles for one process would
    // leave which one applies to the file's order - is skipped: the list the person chose from may be older than the
    // settings, and that is no reason to add none of the others.
    std::vector<std::string> names = ProfileNames(profiles);
    std::vector<std::string> processes;
    std::vector<SettingsChange> changes;
    std::vector<std::pair<std::string, std::string>> added;  // executable, profile name
    for (const AddedGame& game : games) {
        const std::string process = LastComponent(game.executable);
        bool repeated = ProfileFor(profiles, game.executable) != nullptr;
        for (const std::string& earlier : processes)
            repeated = repeated || EqualIgnoringCase(earlier, process);
        if (repeated)
            continue;
        processes.push_back(process);
        const std::string name = ini_names::UniqueProfileName(game.name, names);
        names.push_back(name);
        changes.push_back(ProfileChange(game, name, route, base_revision));
        added.emplace_back(game.executable, name);
    }
    const size_t skipped = games.size() - added.size();
    if (changes.empty()) {
        WebUiRouter::WriteError(out, 409, games_api::kAlreadyAddedCode, "Every chosen game is set up already.");
        LogRefusal("add_many/already_added");
        return;
    }
    const SettingsApplyResult result = runtime_.ApplySettingsTogether(base_revision, changes);
    if (result.outcome != SettingsApplyOutcome::Applied) {
        std::string refusal;
        WriteApplyAnswer(out, result, std::string(), refusal);
        LogRefusal("add_many/" + refusal);
        return;
    }
    size_t capacity = 128;
    for (const auto& [executable, name] : added)
        capacity += 48 + 2 * (executable.size() + name.size());
    const std::vector<std::string> processPaths = RunningProcessPaths();
    size_t running = 0;
    JsonWriter writer(capacity);
    writer.BeginObject();
    writer.Key("added");
    writer.BeginArray();
    for (const auto& [executable, name] : added) {
        writer.BeginObject();
        writer.Key("executable");
        writer.String(executable);
        writer.Key("name");
        writer.String(name);
        const bool isRunning = IsProgramRunning(executable, processPaths);
        running += isRunning ? 1 : 0;
        writer.Key("running");
        writer.Bool(isRunning);
        writer.EndObject();
    }
    writer.EndArray();
    writer.Key("skipped");
    writer.Unsigned(skipped);
    writer.Key("revision");
    writer.Unsigned(result.revision);
    writer.Key("request");
    writer.Unsigned(result.request);
    writer.EndObject();
    WriteAnswer(out, writer);
    // A press, so one line: how many and how they capture, never a name.
    LogLine(0, "[WebUI.Games] added " + std::to_string(added.size()) + " profiles at once (skipped=" +
                   std::to_string(skipped) + ", running=" + std::to_string(running) + ", capture=" + route.capture +
                   ", injection=" + (route.injection ? "on" : "off") + ")");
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

void WebUiGamesRoutes::HandleEdit(const HttpRequest& request, HttpResponse& out) {
    JsonValue body;
    uint64_t base_revision = 0;
    std::string current_name;
    ProfileView profiles;
    if (!ReadWriteBody(request, body, base_revision, out)) {
        LogRefusal("edit/invalid_body");
        return;
    }
    if (!ReadNamedProfile(body, profiles, current_name, "edit", out))
        return;
    const ProfileEntry* current = nullptr;
    for (const ProfileEntry& profile : profiles.profiles) {
        if (ini_names::NamesEqual(profile.name, current_name)) {
            current = &profile;
            break;
        }
    }
    if (!current) {
        WebUiRouter::WriteError(out, 404, "not_found", "There is no profile called \"" + current_name + "\".");
        LogRefusal("edit/not_found");
        return;
    }
    std::string raw_new_name;
    if (!body.GetString("new_name", raw_new_name)) {
        RefuseBody(out, "Enter a name for this profile.");
        LogRefusal("edit/invalid_body");
        return;
    }
    const std::string new_name = TrimBlanks(raw_new_name);
    if (new_name.empty() || new_name.size() > ini_names::kMaxProfileNameBytes || !ini_names::IsWritableName(new_name)) {
        RefuseBody(out, "Enter a valid profile name without brackets, '=' or line breaks.");
        LogRefusal("edit/invalid_body");
        return;
    }
    for (const ProfileEntry& other : profiles.profiles) {
        if (!ini_names::NamesEqual(other.name, current_name) && ini_names::NamesEqual(other.name, new_name)) {
            WebUiRouter::WriteError(out, 409, games_api::kAlreadyAddedCode,
                                    "A profile called \"" + other.name + "\" already exists.");
            LogRefusal("edit/already_added");
            return;
        }
    }
    std::string raw_process;
    if (!body.GetString("process", raw_process)) {
        RefuseBody(out, "Enter the game's program, for example game.exe or C:\\Games\\Game\\game.exe.");
        LogRefusal("edit/invalid_body");
        return;
    }
    const std::string process = TrimBlanks(raw_process);
    if (!ValidateProcessSelector(process, out)) {
        LogRefusal("edit/invalid_body");
        return;
    }
    if (const ProfileEntry* conflict = FindBySelector(profiles, process, current_name)) {
        WebUiRouter::WriteError(out, 409, games_api::kAlreadyAddedCode,
                                "The profile \"" + conflict->name + "\" already uses this program selector.");
        LogRefusal("edit/already_added");
        return;
    }
    const bool has_launch = body.Member("launch") != nullptr;
    std::string launch;
    if (has_launch) {
        if (!body.GetString("launch", launch)) {
            RefuseBody(out, "\"launch\" must be text.");
            LogRefusal("edit/invalid_body");
            return;
        }
        launch = TrimBlanks(launch);
        if (!ReadLine(launch, "A start command", out)) {
            LogRefusal("edit/invalid_body");
            return;
        }
    }
    const bool renamed = new_name != current_name;
    SettingsApplyResult applied;
    if (!renamed) {
        SettingsChange change;
        change.base_revision = base_revision;
        change.profile = current_name;
        change.values.push_back(SettingEdit{"process", process});
        if (has_launch) {
            if (launch.empty())
                change.removed.push_back("launch");
            else
                change.values.push_back(SettingEdit{"launch", launch});
        }
        applied = runtime_.ApplySettings(change);
    } else {
        SettingsChange replacement;
        replacement.base_revision = base_revision;
        replacement.profile = new_name;
        const std::string effective_launch = has_launch ? launch : current->launch;
        if (!current->stored_values.empty()) {
            for (const SettingEdit& item : current->stored_values) {
                if (EqualIgnoringCase(item.key, "process") || EqualIgnoringCase(item.key, "launch"))
                    continue;
                replacement.values.push_back(item);
            }
        } else {
            if (!current->window_title.empty())
                replacement.values.push_back(SettingEdit{"window_title", current->window_title});
            if (!current->capture.empty())
                replacement.values.push_back(SettingEdit{"video_capture", current->capture});
            replacement.values.push_back(
                SettingEdit{"dll_injection", current->injection == "injected" ? "always" : "never"});
            for (const SettingEdit& item : current->override_values)
                replacement.values.push_back(item);
        }
        replacement.values.push_back(SettingEdit{"process", process});
        if (!effective_launch.empty())
            replacement.values.push_back(SettingEdit{"launch", effective_launch});
        applied = runtime_.ReplaceProfile(current_name, replacement, base_revision);
    }
    std::string refusal;
    if (!WriteApplyAnswer(out, applied, new_name, refusal)) {
        LogRefusal("edit/" + refusal);
        return;
    }
    LogLine(0, std::string("[WebUI.Games] edited a profile (renamed=") + (renamed ? "yes" : "no") + ")");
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
