// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The vocabulary the Games routes share between their two translation units: webui_games_routes.cpp owns the dispatch,
// the installed-game scan and the listing document, webui_games_add.cpp owns the program choice and the writes. Nothing
// here is part of the wire contract - webui_games_api.h is - and nothing outside this directory includes this header.
//
// Two pieces are here rather than in one of the two units because both answer with them:
//
//   - `AgentAnswer`/`AnswerOf`: what one agent frame means for this module. It is the launch route's mapping
//     (webui_launch.cpp) applied to the two discovery ops, so "no agent", "not implemented in this build" and "the
//     agent refused, with its own sentence" are the same three things on both sides of the page.
//   - `ProfileView`/`ReadProfiles`/`ProfileFor`: the settings snapshot's profiles and the join that says which profile
//     names a game's process. The rule is common/config/process_selector.h's, written out because a frontend unit
//     includes no common/ header (as webui_ini_names.h writes the loader's name comparison out), and the fold is ASCII
//     - so a non-ASCII selector matches only its own spelling, the one case the loader's UTF-16 comparison also decides
//     and this one does not.

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "frontend/agent/agent_protocol.h"
#include "frontend/webui/webui_games_api.h"
#include "frontend/webui/webui_http.h"
#include "frontend/webui/webui_ini_names.h"
#include "frontend/webui/webui_json.h"
#include "frontend/webui/webui_router.h"
#include "frontend/webui/webui_runtime_facade.h"

namespace ce::frontend::webui::games_detail {

// What one answer from the agent means for this module: the payload, no agent process, an op this build has no body
// for, a refusal (which carries the agent's own sentence), or a frame this build cannot read.
enum class AgentAnswer { Ok, NoAgent, NotImplemented, Failed, Unreadable };

struct AgentResult {
    AgentAnswer answer = AgentAnswer::Unreadable;
    std::string sentence;
};

inline AgentAnswer AnswerOf(const agent::AgentFrame& reply, std::string& sentence) {
    if (agent::AgentStatusIsOk(static_cast<uint16_t>(reply.status)))
        return AgentAnswer::Ok;
    // A reply that is not Ok carries exactly one string, the sentence the page shows (kFailedReplyShape), so the
    // agent's own words travel and this module invents none of them.
    sentence = reply.strings.empty() ? std::string("The desktop-user agent did not say why.") : reply.strings[0];
    switch (reply.status) {
        case agent::AgentStatus::Unavailable:
            return AgentAnswer::NoAgent;
        case agent::AgentStatus::NotImplementedInThisBuild:
            return AgentAnswer::NotImplemented;
        case agent::AgentStatus::Refused:
        case agent::AgentStatus::Internal:
            return AgentAnswer::Failed;
        case agent::AgentStatus::Ok:
            return AgentAnswer::Ok;
    }
    return AgentAnswer::Failed;
}

// The agent's answer as this module's refusal: one sentence and the status that says what kind of answer it is.
inline void WriteAgentFailure(HttpResponse& out, AgentAnswer answer, const std::string& sentence) {
    switch (answer) {
        case AgentAnswer::NoAgent:
            WebUiRouter::WriteError(out, 503, games_api::kAgentUnavailableCode, sentence);
            return;
        case AgentAnswer::NotImplemented:
            WebUiRouter::WriteError(out, 501, games_api::kAgentNotImplementedCode, sentence);
            return;
        case AgentAnswer::Failed:
            WebUiRouter::WriteError(out, 503, games_api::kAgentFailedCode, sentence);
            return;
        case AgentAnswer::Unreadable:
            WebUiRouter::WriteError(out, 503, games_api::kAgentFailedCode,
                                    "The desktop-user agent answered something this build cannot read.");
            return;
        case AgentAnswer::Ok:
            return;  // never reached: a failure is what this arm is asked about
    }
}

inline void WriteAnswer(HttpResponse& out, const JsonWriter& writer) {
    if (!writer.complete()) {
        WebUiRouter::WriteError(out, 500, "internal", "The server could not build the answer.");
        return;
    }
    out.status = 200;
    out.SetHeader("Content-Type", "application/json; charset=utf-8");
    out.body = writer.str();
}

// ---- text -------------------------------------------------------------------------------------------------

inline char FoldAscii(char value) {
    return value >= 'A' && value <= 'Z' ? static_cast<char>(value - 'A' + 'a') : value;
}

inline char FoldSeparator(char value) {
    return value == '/' ? '\\' : FoldAscii(value);
}

inline bool Separator(char value) {
    return value == '\\' || value == '/';
}

inline bool EqualIgnoringCase(std::string_view left, std::string_view right) {
    if (left.size() != right.size())
        return false;
    for (size_t index = 0; index < left.size(); ++index) {
        if (FoldAscii(left[index]) != FoldAscii(right[index]))
            return false;
    }
    return true;
}

// True when `left` and `right` spell the same process selector (case- and separator-insensitively).
inline bool SelectorsEqual(std::string_view left, std::string_view right) {
    if (left.size() != right.size())
        return false;
    for (size_t index = 0; index < left.size(); ++index) {
        if (FoldSeparator(left[index]) != FoldSeparator(right[index]))
            return false;
    }
    return true;
}

// True when `path` is an absolute Windows drive path (`C:\...`, `C:/...`) or UNC path (`\\...`).
inline bool IsAbsolutePath(std::string_view path) {
    if (path.size() >= 3 && ((path[0] >= 'A' && path[0] <= 'Z') || (path[0] >= 'a' && path[0] <= 'z')) &&
        path[1] == ':' && Separator(path[2])) {
        return true;
    }
    return path.size() >= 2 && path[0] == '\\' && path[1] == '\\';
}

// The text after the last separator: a file name for a program path, the folder's own name for a folder. Windows
// forbids both separators inside a name and UTF-8 never puts either inside a multi-byte sequence, so this is exactly
// what splitting the wide path would answer.
inline std::string LastComponent(std::string_view path) {
    const size_t separator = path.find_last_of("\\/");
    return std::string(separator == std::string_view::npos ? path : path.substr(separator + 1));
}

// True when `selector` names the executable at `executable`: a selector without a separator is a file name, and one
// with a separator is a path suffix that has to end on a component boundary, so "game\app.exe" does not name
// "notgame\app.exe" and the whole path names exactly itself. A selector that itself starts with a separator is anchored
// by it, which is the loader's own third clause (ProcessPathSelectorMatches, common/config/process_selector.h).
inline bool SelectorNamesExecutable(std::string_view selector, std::string_view executable) {
    if (selector.empty() || executable.empty())
        return false;
    if (selector.find_first_of("\\/") == std::string_view::npos)
        return EqualIgnoringCase(selector, LastComponent(executable));
    if (selector.size() > executable.size())
        return false;
    const size_t offset = executable.size() - selector.size();
    if (offset > 0 && !Separator(executable[offset - 1]) && !Separator(selector.front()))
        return false;
    for (size_t index = 0; index < selector.size(); ++index) {
        if (FoldSeparator(selector[index]) != FoldSeparator(executable[offset + index]))
            return false;
    }
    return true;
}

// How specific `selector` is, by the loader's own ranking (ProcessSelectorSpecificity,
// common/config/process_selector.h): a file name scores 0, a path scores a million plus the length of the normalized
// selector, so any path outranks any file name and a longer path outranks a shorter one. The length is measured the way
// that function measures it - separators folded, ASCII folded, and the extended-length prefix dropped.
inline long long SelectorSpecificity(std::string_view selector) {
    if (selector.find_first_of("\\/") == std::string_view::npos)
        return 0;
    std::string_view normalized = selector;
    if (normalized.size() >= 4 && normalized[0] == '\\' && normalized[1] == '?' && normalized[2] == '?' &&
        normalized[3] == '\\')
        normalized.remove_prefix(4);
    return 1000000 + static_cast<long long>(normalized.size());
}

// ---- the settings' profiles --------------------------------------------------------------------------------

// One [Profile.<name>] entry of the settings snapshot, as the page shows it: what the profile selects with, the command
// it starts, the runtime's own injection decision and how many settings it overrides itself.
struct ProfileEntry {
    std::string name;
    std::string launch;
    std::string injection;
    std::string capture;  // the video source the profile chose, the settings' own word for it
    std::vector<std::string> selectors;
    // The selector that decides which profile a game is set up under: the process name or path, never the window
    // title. The snapshot keeps the two apart (`process`, `window_title`) because a title that reads like a file name
    // would otherwise claim a game the loader routes elsewhere.
    std::string process;
    std::string window_title;
    size_t overrides = 0;
    std::vector<SettingEdit> stored_values;
    std::vector<SettingEdit> override_values;
};

struct ProfileView {
    bool available = false;
    std::vector<ProfileEntry> profiles;
};

// The snapshot's profile list, or `available` false when this runtime has no settings store (or answered a document
// this build cannot read): the games are still listed then, and the page says profiles cannot be read.
inline bool ReadProfiles(RuntimeFacade& runtime, ProfileView& out) {
    out = ProfileView{};
    const SettingsDocument document = runtime.SnapshotSettings();
    if (!document.available)
        return false;
    JsonLimits limits;
    limits.max_bytes = document.json.size() + 1;
    limits.max_depth = 8;
    limits.max_values = 1u << 20;
    JsonValue root;
    if (!ParseJson(document.json, root, limits).ok() || root.kind != JsonKind::Object)
        return false;
    const JsonValue* profiles = root.Member("profiles");
    if (!profiles || profiles->kind != JsonKind::Array)
        return false;
    for (const JsonValue& item : profiles->items) {
        if (item.kind != JsonKind::Object)
            continue;
        ProfileEntry entry;
        if (!item.GetString("name", entry.name) || entry.name.empty())
            continue;
        item.GetString("launch", entry.launch);
        item.GetString("injection", entry.injection);
        item.GetString("capture", entry.capture);
        item.GetString("process", entry.process);
        item.GetString("window_title", entry.window_title);
        if (const JsonValue* selectors = item.Member("selectors")) {
            for (const JsonValue& value : selectors->items) {
                if (value.kind == JsonKind::String && !value.text.empty())
                    entry.selectors.push_back(value.text);
            }
        }
        if (const JsonValue* overrides = item.Member("overrides")) {
            entry.overrides = overrides->members.size();
            for (const auto& [key, val] : overrides->members) {
                if (val.kind == JsonKind::String)
                    entry.override_values.push_back(SettingEdit{key, val.text});
            }
        }
        out.profiles.push_back(std::move(entry));
    }
    if (const JsonValue* values = root.Member("values"); values && values->kind == JsonKind::Object) {
        for (const auto& [address, value] : values->members) {
            if (value.kind != JsonKind::String)
                continue;
            ProfileEntry* owner = nullptr;
            size_t best_prefix = 0;
            for (ProfileEntry& profile : out.profiles) {
                const std::string prefix = ini_names::ProfileSectionName(profile.name) + ".";
                if (address.size() <= prefix.size() || prefix.size() <= best_prefix)
                    continue;
                if (ini_names::NamesEqual(std::string_view(address).substr(0, prefix.size()), prefix)) {
                    owner = &profile;
                    best_prefix = prefix.size();
                }
            }
            if (owner)
                owner->stored_values.push_back(SettingEdit{address.substr(best_prefix), value.text});
        }
    }
    out.available = true;
    return true;
}

// The profile a game is set up under, by the rule the loader applies (FindApplicationProfileForProcessIdentity,
// common/config/application_profile.h): the most specific process selector wins, a path outranks a file name, and
// between two equally specific selectors the later profile in the file wins. Only `process` is compared, because the
// loader decides process identity from the image name and path alone - a window title can never say which profile a
// program is set up under - and a profile the snapshot gives no process selector for claims nothing.
inline const ProfileEntry* ProfileFor(const ProfileView& view, std::string_view executable) {
    const ProfileEntry* selected = nullptr;
    long long selected_specificity = -1;
    for (const ProfileEntry& profile : view.profiles) {
        if (!SelectorNamesExecutable(profile.process, executable))
            continue;
        const long long specificity = SelectorSpecificity(profile.process);
        if (!selected || specificity >= selected_specificity) {
            selected = &profile;
            selected_specificity = specificity;
        }
    }
    return selected;
}

}  // namespace ce::frontend::webui::games_detail
