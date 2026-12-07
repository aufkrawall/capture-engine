// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The Games unit's shared fixture: the in-memory runtime and the scripted agent a row answers through, the
// snapshot and page builders, and the readers that take a document apart. Three units include it - the routes
// that list and choose (test_webui_games_routes.cpp), the add's change set and its refusals
// (test_webui_games_add.cpp), and the contract, the router and the shipped page (test_webui_games_page.cpp) - so
// none of them carries the whole suite and all three stay under the file-size ceiling.
#pragma once

#include "frontend/webui/webui_games_routes.h"

#include "frontend/agent/agent_link.h"
#include "frontend/agent/discovery_markers.h"
#include "frontend/webui/webui_games_api.h"
#include "frontend/webui/webui_http.h"
#include "frontend/webui/webui_json.h"
#include "frontend/webui/webui_prefs.h"
#include "frontend/webui/webui_router.h"
#include "tests/webui_fakes.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "source_fragment_reader.h"

namespace ce::frontend::webui::games_test {


using ce::frontend::agent::AgentFrame;
using ce::frontend::agent::AgentOp;
using ce::frontend::agent::AgentStatus;
using ce::frontend::agent::FakeAgent;
using ce::frontend::agent::NoAgentLink;
using ce::frontend::webui::AssetBundle;
using ce::frontend::webui::HttpRequest;
using ce::frontend::webui::HttpResponse;
using ce::frontend::webui::JsonKind;
using ce::frontend::webui::JsonLimits;
using ce::frontend::webui::JsonValue;
using ce::frontend::webui::MemoryPreferencesStore;
using ce::frontend::webui::ParseJson;
using ce::frontend::webui::RouteContext;
using ce::frontend::webui::RouteOutcome;
using ce::frontend::webui::SettingsApplyOutcome;
using ce::frontend::webui::SettingsChange;
using ce::frontend::webui::SettingsDiagnostic;
using ce::frontend::webui::WebUiGamesRoutes;
using ce::frontend::webui::WebUiRouter;
using ce::frontend::webui::testing::FakeRuntime;
using ce::frontend::webui::testing::PackBundleForTest;

namespace games_api = ce::frontend::webui::games_api;

constexpr const char* kWireHeaderPath = "frontend/webui/webui_games_api.h";
constexpr const char* kPagePath = "frontend/webui/assets/js/games.js";
constexpr const char* kShellPath = "frontend/webui/assets/js/boot.js";
constexpr const char* kIndexPath = "frontend/webui/assets/index.html";

inline std::string ReadRepositoryFile(const char* relative) {
    return ce::test_source::ReadFile(std::filesystem::current_path() / relative);
}

inline HttpRequest RequestAt(std::string method, std::string path) {
    HttpRequest request;
    request.method = std::move(method);
    request.path = std::move(path);
    request.target = request.path;
    request.version = "HTTP/1.1";
    return request;
}

inline HttpRequest Request(std::string method, std::string_view path) {
    return RequestAt(std::move(method), std::string(path));
}

inline std::string Escaped(std::string_view text) {
    std::string out;
    for (const char character : text) {
        if (character == '"' || character == '\\')
            out.push_back('\\');
        out.push_back(character);
    }
    return out;
}

// One profile entry of the snapshot, in the shape webui_settings_api.h documents: a name, its selectors, the two
// selector fields kept apart, the command it starts, the runtime's own injection decision and how many settings it
// overrides itself.
inline std::string ProfileJsonCore(std::string_view name, const std::vector<std::string>& selectors, std::string_view process,
                            std::string_view window_title, std::string_view launch, std::string_view injection,
                            int overrides) {
    std::string json = "{\"name\":\"" + Escaped(name) + "\",\"selectors\":[";
    for (size_t index = 0; index < selectors.size(); ++index) {
        if (index != 0)
            json += ',';
        json += "\"" + Escaped(selectors[index]) + "\"";
    }
    json += "],\"process\":\"" + Escaped(process) + "\",\"window_title\":\"" + Escaped(window_title) + "\"";
    json += ",\"launch\":\"" + Escaped(launch) + "\",\"injection\":\"" + std::string(injection) + "\",\"overrides\":{";
    for (int index = 0; index < overrides; ++index) {
        if (index != 0)
            json += ',';
        json += "\"Video.override" + std::to_string(index) + "\":\"1\"";
    }
    json += "}}";
    return json;
}

// A profile that selects by its process selector, which is both the text a page lists and the one that decides which
// profile a game is set up under.
inline std::string ProfileJson(std::string_view name, std::string_view selector, std::string_view launch,
                        std::string_view injection, int overrides) {
    std::vector<std::string> selectors;
    if (!selector.empty())
        selectors.emplace_back(selector);
    return ProfileJsonCore(name, selectors, selector, "", launch, injection, overrides);
}

// A profile that selects by its window title only: `process` is empty and `window_title` carries the text. The loader
// decides a process's identity from its image name and path alone, so this profile names no game.
inline std::string TitleOnlyProfileJson(std::string_view name, std::string_view title, std::string_view launch,
                                 std::string_view injection, int overrides) {
    return ProfileJsonCore(name, {std::string(title)}, "", title, launch, injection, overrides);
}

inline std::string SnapshotWith(const std::vector<std::string>& profiles) {
    std::string json = "{\"revision\":7,\"values\":{},\"profiles\":[";
    for (size_t index = 0; index < profiles.size(); ++index) {
        if (index != 0)
            json += ',';
        json += profiles[index];
    }
    json += "],\"effective\":{\"global\":{}}}";
    return json;
}

// One game as the agent's discover_games record carries it: "exe|selector|launcher|safety|marker".
inline std::string Record(std::string_view executable, std::string_view selector, std::string_view launcher,
                   std::string_view safety, std::string_view marker) {
    return std::string(executable) + "|" + std::string(selector) + "|" + std::string(launcher) + "|" +
           std::string(safety) + "|" + std::string(marker);
}

// The six fields of one page: next cursor, entries, more, stop reason, total, generation.
inline AgentFrame Page(std::vector<int64_t> fields, std::vector<std::string> strings) {
    AgentFrame reply;
    reply.status = AgentStatus::Ok;
    reply.fields = std::move(fields);
    reply.strings = std::move(strings);
    return reply;
}

// Two games, one page: the answer a scan of two titles gives.
inline AgentFrame TwoGames() {
    return Page({0, 2, 0, 0, 2, 3},
                {Record("C:\\Games\\Half-Life 2\\hl2.exe", "hl2.exe", "steam", "safe", "EasyAntiCheat.exe"),
                 "Half-Life 2", Record("C:\\Games\\Other\\other.exe", "other.exe", "gog", "none", ""), "Other"});
}

inline std::string Text(const JsonValue& document, std::string_view key) {
    std::string text;
    return document.GetString(key, text) ? text : std::string();
}

inline int64_t Number(const JsonValue& document, std::string_view key) {
    int64_t value = -1;
    return document.GetInt(key, value) ? value : -1;
}

inline bool Flag(const JsonValue& document, std::string_view key) {
    bool value = false;
    return document.GetBool(key, value) && value;
}

inline std::string ErrorCode(const HttpResponse& response) {
    JsonValue document;
    if (!ParseJson(response.body, document, JsonLimits{}).ok())
        return {};
    return Text(document, "error");
}

inline std::string ErrorMessage(const HttpResponse& response) {
    JsonValue document;
    if (!ParseJson(response.body, document, JsonLimits{}).ok())
        return {};
    return Text(document, "message");
}

inline std::string HeaderOf(const HttpResponse& response, const char* name) {
    return std::string(response.GetHeader(name));
}

struct Fixture {
    FakeRuntime runtime;
    FakeAgent agent;
    std::vector<std::string> lines;

    WebUiGamesRoutes routes{runtime, [this](int32_t, const std::string& line) { lines.push_back(line); }};

    Fixture() {
        runtime.agent = &agent;
    }

    // The settings the snapshot answers: the profiles a test scripts, in the file's order.
    void WithProfiles(const std::vector<std::string>& profiles) {
        runtime.snapshot_settings.available = true;
        runtime.snapshot_settings.json = SnapshotWith(profiles);
    }

    // The folders the settings resolve. The output folder is one of the agent's roots, which is what a picker's start
    // folder has to be.
    void WithPaths(std::string_view output = "D:\\Recordings", std::string_view screenshots = "") {
        runtime.paths_known = true;
        runtime.settings_paths.output_dir = std::string(output);
        runtime.settings_paths.screenshot_dir = std::string(screenshots);
    }

    void Applied(uint64_t revision = 8) {
        runtime.apply_result.outcome = SettingsApplyOutcome::Applied;
        runtime.apply_result.revision = revision;
        runtime.apply_result.request = 77;
    }

    HttpResponse Exchange(const HttpRequest& request) {
        HttpResponse response;
        EXPECT_TRUE(routes.Handle(request, request.path, response));
        return response;
    }

    HttpResponse Get(std::string_view path) {
        return Exchange(Request("GET", path));
    }

    HttpResponse Post(std::string_view path, std::string body = std::string()) {
        HttpRequest request = RequestAt("POST", std::string(path));
        request.body = std::move(body);
        return Exchange(request);
    }

    size_t Calls(AgentOp op) const {
        return agent.call_count(op);
    }
};

// A parser sized for a document this test built, rather than the route's 64 KiB default: the cap rows answer a list of
// 512 games, which is far past what an ordinary default accepts.
inline JsonLimits LimitsFor(const std::string& body) {
    JsonLimits limits;
    limits.max_bytes = body.size() + 1;
    limits.max_depth = 32;
    limits.max_values = 1u << 20;
    return limits;
}

// One page of a list of `count` games, in the shape the cache answers: eight games at a time, and the cursor is the
// index of the first game the page carries.
inline AgentFrame GamesPage(size_t count, const AgentFrame& request) {
    const size_t cursor = static_cast<size_t>(request.fields[0]);
    std::vector<std::string> strings;
    size_t carried = 0;
    for (size_t offset = cursor;
         offset < count && carried < static_cast<size_t>(ce::frontend::agent::kMaxGamePageEntries);
         ++offset, ++carried) {
        strings.push_back(
            Record("C:\\Games\\G" + std::to_string(offset) + "\\game.exe", "game.exe", "steam", "none", ""));
        strings.push_back("Game " + std::to_string(offset));
    }
    const size_t next = cursor + carried;
    const bool more = next < count;
    return Page({more ? static_cast<int64_t>(next) : 0, static_cast<int64_t>(carried), more ? 1 : 0, 0,
                 static_cast<int64_t>(count), 1},
                strings);
}

// The profile one listed game is reported as set up under, or "<none>" when the document says null.
inline std::string ProfileOfGame(const HttpResponse& response, size_t index) {
    JsonValue document;
    if (!ParseJson(response.body, document, LimitsFor(response.body)).ok())
        return "<unreadable>";
    const JsonValue* games = document.Member("games");
    if (!games || games->kind != JsonKind::Array || games->items.size() <= index)
        return "<no game>";
    const JsonValue* profile = games->items[index].Member("profile");
    if (!profile || profile->kind == JsonKind::Null)
        return "<none>";
    return profile->text;
}

}  // namespace ce::frontend::webui::games_test
