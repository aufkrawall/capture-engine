// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/webui/webui_prefs.h"

#include "frontend/webui/webui_json.h"

#include <utility>

namespace ce::frontend::webui {
namespace {

bool IsOneOf(std::string_view value, std::initializer_list<std::string_view> allowed) {
    for (std::string_view candidate : allowed) {
        if (value == candidate)
            return true;
    }
    return false;
}

// Reads an optional string member. A wrong type is a validation failure, an absent one keeps the default.
bool ReadEnumField(const JsonValue& root, std::string_view key, std::initializer_list<std::string_view> allowed,
                   std::string& out, bool& valid) {
    const JsonValue* member = root.Member(key);
    if (!member)
        return true;
    if (member->kind != JsonKind::String) {
        valid = false;
        return false;
    }
    if (!IsOneOf(member->text, allowed)) {
        valid = false;
        return false;
    }
    out = member->text;
    return true;
}

}  // namespace

bool IsKnownPageId(std::string_view page) {
    return IsOneOf(page, {"home", "games", "recording", "audio", "overlay", "enhancements", "library", "benchmarks",
                          "settings"});
}

bool ParseUiPreferences(std::string_view json, UiPreferences& out, bool& valid) {
    out = UiPreferences{};
    return MergeUiPreferences(json, out, valid);
}

bool MergeUiPreferences(std::string_view json, UiPreferences& out, bool& valid) {
    valid = true;
    JsonValue root;
    const JsonParseResult parsed = ParseJson(json, root, JsonLimits{});
    if (!parsed.ok() || root.kind != JsonKind::Object) {
        valid = false;
        return false;
    }
    const bool theme_ok = ReadEnumField(root, "theme", {"system", "dark", "light"}, out.theme, valid);
    const bool sidebar_ok = ReadEnumField(root, "sidebar", {"auto", "rail", "full"}, out.sidebar, valid);
    const bool page_ok = ReadEnumField(root, "lastPage", {"home", "games", "recording", "audio", "overlay",
                                                          "enhancements", "library", "benchmarks", "settings"},
                                       out.last_page, valid);
    const bool detail_ok = ReadEnumField(root, "settingsDetail", {"basic", "advanced"}, out.settings_detail, valid);
    const bool thumbnails_ok = ReadEnumField(root, "thumbnails", {"all", "local", "off"}, out.thumbnails, valid);
    (void)ReadEnumField(root, "gamesView", {"mine", "find"}, out.games_view, valid);
    (void)ReadEnumField(root, "gamesSort", {"name", "added", "injection", "capture"}, out.games_sort, valid);
    (void)ReadEnumField(root, "findSort", {"name", "store", "new"}, out.find_sort, valid);
    (void)theme_ok;
    (void)sidebar_ok;
    (void)page_ok;
    (void)detail_ok;
    (void)thumbnails_ok;
    if (!IsKnownPageId(out.last_page))
        out.last_page = "home";
    return true;
}

std::string SerializeUiPreferences(const UiPreferences& prefs) {
    JsonWriter writer(256);
    writer.BeginObject();
    writer.Key("theme");
    writer.String(prefs.theme);
    writer.Key("sidebar");
    writer.String(prefs.sidebar);
    writer.Key("lastPage");
    writer.String(prefs.last_page);
    writer.Key("settingsDetail");
    writer.String(prefs.settings_detail);
    writer.Key("thumbnails");
    writer.String(prefs.thumbnails);
    writer.Key("gamesView");
    writer.String(prefs.games_view);
    writer.Key("gamesSort");
    writer.String(prefs.games_sort);
    writer.Key("findSort");
    writer.String(prefs.find_sort);
    writer.EndObject();
    return writer.complete() ? writer.str()
                             : std::string("{\"theme\":\"system\",\"sidebar\":\"auto\",\"lastPage\":\"home\","
                                           "\"settingsDetail\":\"basic\",\"thumbnails\":\"all\"}");
}

}  // namespace ce::frontend::webui
