// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/webui/webui_prefs.h"

#include "frontend/webui/webui_json.h"

#include <algorithm>
#include <utility>

namespace ce::frontend::webui {
namespace {

constexpr size_t kMaxStoredDirBytes = 1024;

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

// Reads an optional local path string persisted on disk. Control characters or oversized strings are ignored.
void ReadOptionalDirField(const JsonValue& root, std::string_view key, std::string& out, bool& valid) {
    const JsonValue* member = root.Member(key);
    if (!member)
        return;
    if (member->kind != JsonKind::String) {
        valid = false;
        return;
    }
    if (member->text.size() > kMaxStoredDirBytes)
        return;
    const bool printable = std::all_of(member->text.begin(), member->text.end(),
                                       [](unsigned char ch) { return ch >= 0x20 && ch != 0x7F; });
    if (!printable)
        return;
    out = member->text;
}

void WriteViewFields(JsonWriter& writer, const UiPreferences& prefs) {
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
}

bool MergeViewFields(const JsonValue& root, UiPreferences& out, bool& valid) {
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

}  // namespace

bool IsKnownPageId(std::string_view page) {
    return IsOneOf(page, {"home", "games", "recording", "audio", "overlay", "enhancements", "library", "benchmarks",
                          "settings"});
}

bool ParseUiPreferences(std::string_view json, UiPreferences& out, bool& valid) {
    out = UiPreferences{};
    return MergeUiPreferences(json, out, valid);
}

bool ParseUiPreferencesFromDisk(std::string_view json, UiPreferences& out, bool& valid) {
    out = UiPreferences{};
    valid = true;
    JsonValue root;
    const JsonParseResult parsed = ParseJson(json, root, JsonLimits{});
    if (!parsed.ok() || root.kind != JsonKind::Object) {
        valid = false;
        return false;
    }
    MergeViewFields(root, out, valid);
    ReadOptionalDirField(root, "lastFolderDir", out.last_folder_dir, valid);
    ReadOptionalDirField(root, "lastProgramDir", out.last_program_dir, valid);
    ReadOptionalDirField(root, "lastDllDir", out.last_dll_dir, valid);
    return true;
}

bool MergeUiPreferences(std::string_view json, UiPreferences& out, bool& valid) {
    valid = true;
    JsonValue root;
    const JsonParseResult parsed = ParseJson(json, root, JsonLimits{});
    if (!parsed.ok() || root.kind != JsonKind::Object) {
        valid = false;
        return false;
    }
    return MergeViewFields(root, out, valid);
}

std::string SerializeUiPreferences(const UiPreferences& prefs) {
    JsonWriter writer(256);
    writer.BeginObject();
    WriteViewFields(writer, prefs);
    writer.EndObject();
    return writer.complete() ? writer.str()
                             : std::string("{\"theme\":\"system\",\"sidebar\":\"auto\",\"lastPage\":\"home\","
                                           "\"settingsDetail\":\"basic\",\"thumbnails\":\"all\"}");
}

std::string SerializeUiPreferencesForDisk(const UiPreferences& prefs) {
    JsonWriter writer(256 + prefs.last_folder_dir.size() + prefs.last_program_dir.size() + prefs.last_dll_dir.size());
    writer.BeginObject();
    WriteViewFields(writer, prefs);
    if (!prefs.last_folder_dir.empty()) {
        writer.Key("lastFolderDir");
        writer.String(prefs.last_folder_dir);
    }
    if (!prefs.last_program_dir.empty()) {
        writer.Key("lastProgramDir");
        writer.String(prefs.last_program_dir);
    }
    if (!prefs.last_dll_dir.empty()) {
        writer.Key("lastDllDir");
        writer.String(prefs.last_dll_dir);
    }
    writer.EndObject();
    return writer.complete() ? writer.str() : SerializeUiPreferences(prefs);
}

}  // namespace ce::frontend::webui
