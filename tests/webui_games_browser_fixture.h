// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The Games page's half of the browser test's runtime (tests/test_webui_fixture_server.cpp): the profiles the settings
// hold, which an add, a capture switch and a removal really change, and the desktop-user agent's scripted answers. The
// page therefore shows what it wrote, as it does with the real runtime.
#pragma once

#include "common/config/config_schema.h"
#include "frontend/agent/agent_link.h"
#include "frontend/webui/webui_runtime_facade.h"

#include <algorithm>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ce::test_webui_games {

// Every setting only the in-game DLL reads, as entries of the schema document with its default and its flag, each with a
// leading comma. `Overlay.enabled` is the fixture's own entry. They are read from the real schema, so the page grays
// out in the test what it grays out in the product.
inline std::string InGameSettings() {
    std::string json;
    for (const config::SchemaEntry& entry : config::SchemaEntries()) {
        const std::string address = std::string(entry.section) + "." + entry.key;
        if ((entry.flags & config::kNeedsInjection) == 0 || address == "Overlay.enabled")
            continue;
        json += std::string(",{\"section\":\"") + entry.section + "\",\"key\":\"" + entry.key +
                "\",\"type\":\"string\",\"default\":\"" + (entry.default_text ? entry.default_text : "") +
                "\",\"flags\":[\"needs_injection\"]}";
    }
    return json;
}

class ScriptedProfiles {
public:
    // One profile, with one override of its own and its own audio: what the scope switcher, the search, the audio
    // matrix and the preview of a profile's own overlay have to find. Its capture is the injected one, so every settings
    // row is usable in it until a step turns injection off.
    ScriptedProfiles() {
        profiles_.push_back({"Racing Game",
                             {{"process", "racing.exe"},
                              {"video_capture", "inject"},
                              {"dll_injection", "always"},
                              {"audio_enabled", "true"},
                              {"audio_track", "1"}},
                             R"("Overlay.layout":"list")"});
    }

    void Apply(const frontend::webui::SettingsChange& change) {
        if (change.profile.empty() || change.profile == "global")
            return;
        auto found = std::find_if(profiles_.begin(), profiles_.end(),
                                  [&change](const Profile& profile) { return profile.name == change.profile; });
        if (found == profiles_.end())
            found = profiles_.insert(profiles_.end(), Profile{change.profile, {}, {}});
        for (const auto& edit : change.values)
            found->values[edit.key] = edit.value;
        for (const std::string& key : change.removed)
            found->values.erase(key);
    }

    void Remove(std::string_view name) {
        std::erase_if(profiles_, [name](const Profile& profile) { return profile.name == name; });
    }

    void Replace(std::string_view old_name, const frontend::webui::SettingsChange& replacement) {
        auto found = std::find_if(profiles_.begin(), profiles_.end(),
                                  [old_name](const Profile& profile) { return profile.name == old_name; });
        std::string overrides = found == profiles_.end() ? std::string() : found->overrides;
        if (found != profiles_.end())
            profiles_.erase(found);
        Profile next{replacement.profile, {}, std::move(overrides)};
        for (const auto& edit : replacement.values)
            next.values[edit.key] = edit.value;
        profiles_.push_back(std::move(next));
    }

    // `"Profile.<name>.<key>":"<value>"` for every stored line, each with a leading comma.
    std::string Values() const {
        std::string json;
        for (const Profile& profile : profiles_) {
            for (const auto& [key, value] : profile.values)
                json += ",\"Profile." + profile.name + "." + key + "\":\"" + Escaped(value) + "\"";
        }
        return json;
    }

    // The snapshot's `profiles` array.
    std::string Profiles() const {
        std::string json = "[";
        for (const Profile& profile : profiles_) {
            const std::string process = Value(profile, "process", "");
            json += json.size() > 1 ? ",{" : "{";
            const auto member = [&json](const char* key, const std::string& value) {
                json.append("\"").append(key).append("\":\"").append(value).append("\",");
            };
            member("name", Escaped(profile.name));
            member("process", Escaped(process));
            member("launch", Escaped(Value(profile, "launch", "")));
            member("injection", Value(profile, "dll_injection", "never") == "always" ? "injected" : "safe");
            member("capture", Value(profile, "video_capture", "none"));
            json.append("\"selectors\":[\"").append(Escaped(process)).append("\"],\"overrides\":{");
            json.append(profile.overrides).append("}}");
        }
        return json + "]";
    }

private:
    struct Profile {
        std::string name;
        std::map<std::string, std::string> values;
        std::string overrides;
    };

    static std::string Value(const Profile& profile, const char* key, const char* otherwise) {
        const auto found = profile.values.find(key);
        return found == profile.values.end() ? otherwise : found->second;
    }

    static std::string Escaped(std::string_view text) {
        std::string out;
        for (const char character : text) {
            if (character == '"' || character == '\\')
                out.push_back('\\');
            out.push_back(character);
        }
        return out;
    }

    std::vector<Profile> profiles_;
};

// What the installed-game scan answers, the program the dialog returns, the one the ranking suggests beside it and the
// programs with a window. Nothing here reads a folder or opens a dialog, which is what makes the whole Add game flow
// reachable from a browser. `Agent` is the fixture's own FakeAgent.
template <typename Agent>
void ScriptGamesAgent(Agent& agent) {
    using frontend::agent::AgentFrame;
    using frontend::agent::AgentOp;
    using frontend::agent::AgentStatus;
    const auto reply_with = [](std::vector<int64_t> fields, std::vector<std::string> strings) {
        AgentFrame reply;
        reply.status = AgentStatus::Ok;
        reply.fields = std::move(fields);
        reply.strings = std::move(strings);
        return reply;
    };
    agent.Answer(AgentOp::DiscoverGames, [reply_with](const AgentFrame& request) {
        // One page: a second request ends the list, as the agent's cache answers a cursor past it.
        if (!request.fields.empty() && request.fields[0] != 0)
            return reply_with({0, 0, 0, 0, 4, 1}, {});
        return reply_with({0, 4, 0, 0, 4, 1},
                          {"C:\\Games\\Scripted Game\\game.exe|game.exe|steam|", "Scripted Game",
                           "C:\\Games\\Other Game\\other.exe|other.exe|epic|com.epicgames.launcher://apps/other",
                           "Other Game", "C:\\Games\\Racing Game\\racing.exe|racing.exe|gog|", "Racing Game",
                           "C:\\Games\\Puzzle Game\\puzzle.exe|puzzle.exe|ubisoft|uplay://launch/635/0",
                           "Puzzle Game"});
    });
    agent.Answer(AgentOp::PickFolder, [reply_with](const AgentFrame& request) {
        const int64_t flags = request.fields.empty() ? 0 : request.fields[0];
        const char* answer = flags == frontend::agent::kPickProgram ? "C:\\Games\\Chosen Game\\start.exe"
                             : flags == frontend::agent::kPickDll   ? "C:\\Tools\\ReShade64.dll"
                                                                    : "C:\\Games\\Scripted Game";
        return reply_with({}, {answer});
    });
    agent.Answer(AgentOp::FindGameExecutable, [reply_with](const AgentFrame&) {
        return reply_with({1}, {"C:\\Games\\Chosen Game\\bin\\chosen.exe", "chosen.exe"});
    });
    agent.Answer(AgentOp::ListWindows, [reply_with](const AgentFrame&) {
        return reply_with({2}, {"77|C:\\Games\\Running Game\\run.exe|Running Game",
                                "78|C:\\Tools\\editor.exe|Notes - Editor"});
    });
}

}  // namespace ce::test_webui_games
