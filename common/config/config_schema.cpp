// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The settings schema registry: the merged, sorted set of every known key and the JSON the C API publishes.
#include "common/config/config_schema.h"

#include "common/config/config_json.h"
#include "common/config/config_schema_entries.h"
#include "common/config/config_schema_internal.h"

#include <algorithm>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

namespace ce::config {
namespace {

// The keys' names compare the way a loader lookup compares them: case-insensitively, one ASCII byte at a time.
// Section and key names are ASCII in every loader, so a full Unicode fold is not needed here.
char FoldAscii(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

bool EqualsFolded(std::string_view left, std::string_view right) {
    if (left.size() != right.size())
        return false;
    for (size_t index = 0; index < left.size(); ++index) {
        if (FoldAscii(left[index]) != FoldAscii(right[index]))
            return false;
    }
    return true;
}

bool LessFolded(std::string_view left, std::string_view right) {
    const size_t common = std::min(left.size(), right.size());
    for (size_t index = 0; index < common; ++index) {
        const char a = FoldAscii(left[index]);
        const char b = FoldAscii(right[index]);
        if (a != b)
            return a < b;
    }
    return left.size() < right.size();
}

// The families the loader expands into numbered or named members. A named family takes the file's own label
// ("[Profile.hots]"), a numbered one only a number ("[SystemAudio.3]").
struct SectionFamily {
    const char* name;
    bool numbered;
};

constexpr SectionFamily kSectionFamilies[] = {
    {"Profile", false},
    {"App", false},  // the legacy spelling of a named profile section
    {"SystemAudio", true},
    {"Microphone", true},
    {"Audio", true},  // the legacy spelling of [SystemAudio.N]
    {"AppAudio", true},
};

// True when `section` is `family`, a dot and at least one more character. The names compare the way a loader lookup
// compares them; what the suffix may hold is the caller's rule, because a profile label is the file's own text while
// a numbered family's is a number.
bool MatchesFamilySection(std::string_view section, std::string_view family) {
    return section.size() > family.size() + 1 && section[family.size()] == '.' &&
           EqualsFolded(section.substr(0, family.size()), family);
}

// `<family>.<number>`, or the family itself as the schema names it, `<family>.*`.
bool MatchesNumberedFamily(std::string_view section, std::string_view family) {
    if (!MatchesFamilySection(section, family))
        return false;
    const std::string_view number = section.substr(family.size() + 1);
    return number == "*" || std::all_of(number.begin(), number.end(), [](char c) { return c >= '0' && c <= '9'; });
}

void AppendJsonStringArray(std::string& out, const char* const* values, size_t count) {
    out.push_back('[');
    for (size_t index = 0; index < count; ++index) {
        if (index != 0)
            out.push_back(',');
        AppendJsonString(out, values[index]);
    }
    out.push_back(']');
}

const char* SchemaTypeName(SchemaType type) {
    switch (type) {
        case SchemaType::kBool: return "bool";
        case SchemaType::kInt: return "int";
        case SchemaType::kFloatText: return "float_text";
        case SchemaType::kString: return "string";
        case SchemaType::kEnum: return "enum";
        case SchemaType::kPath: return "path";
        case SchemaType::kHotkey: return "hotkey";
        case SchemaType::kList: return "list";
    }
    return "string";
}

// The flag names the page reads; the C API and the tests share them so they cannot drift.
struct FlagName {
    uint32_t bit;
    const char* name;
};

constexpr FlagName kFlagNames[] = {
    {kProfileOverridable, "profile"},
    {kAntiCheatSensitive, "anticheat"},
    {kSecret, "secret"},
    {kAppliesLive, "live"},
    {kRequiresAppRestart, "app_restart"},
    {kRequiresGameRestart, "game_restart"},
    {kNeedsInjection, "needs_injection"},
};

void AppendEntry(std::string& out, const SchemaEntry& entry, const std::string* initial) {
    out += "{\"section\":";
    AppendJsonString(out, entry.section ? entry.section : "");
    out += ",\"key\":";
    AppendJsonString(out, entry.key ? entry.key : "");
    out += ",\"type\":\"";
    out += SchemaTypeName(entry.type);
    out += "\",\"default\":";
    AppendJsonString(out, entry.default_text ? entry.default_text : "");
    if (initial && *initial != (entry.default_text ? entry.default_text : "")) {
        out += ",\"initial\":";
        AppendJsonString(out, *initial);
    }
    if (entry.min_text) {
        out += ",\"min\":";
        AppendJsonString(out, entry.min_text);
    }
    if (entry.max_text) {
        out += ",\"max\":";
        AppendJsonString(out, entry.max_text);
    }
    if (entry.values && entry.value_count != 0) {
        out += ",\"values\":";
        AppendJsonStringArray(out, entry.values, entry.value_count);
    }
    if (entry.aliases && entry.alias_count != 0) {
        out += ",\"aliases\":";
        AppendJsonStringArray(out, entry.aliases, entry.alias_count);
    }
    out += ",\"flags\":[";
    bool first = true;
    for (const FlagName& flag : kFlagNames) {
        if ((entry.flags & flag.bit) == 0)
            continue;
        if (!first)
            out.push_back(',');
        AppendJsonString(out, flag.name);
        first = false;
    }
    out.push_back(']');
    if (entry.depends_on.key) {
        out += ",\"depends_on\":{\"key\":";
        AppendJsonString(out, entry.depends_on.key);
        out += ",\"values\":";
        AppendJsonStringArray(out, entry.depends_on.values, entry.depends_on.value_count);
        out.push_back('}');
    }
    out.push_back('}');
}

}  // namespace

namespace detail {

namespace {

// The spelling lists and required-value lists the builders register. A deque never moves the blocks it already handed
// out, so the pointer an entry keeps stays valid for the lifetime of the process while later entries register theirs.
std::deque<std::vector<const char*>>& RegisteredLists() {
    static std::deque<std::vector<const char*>> lists;
    return lists;
}

// The production registry is built from one function-local static, but a caller may build its own copy of the
// builders (the completeness tests do), so registration is serialized rather than assumed single-threaded.
std::mutex& RegistrationMutex() {
    static std::mutex guard;
    return guard;
}

}  // namespace

namespace entry_detail {

const char* const* RegisterTextList(const char* const* values, size_t count) {
    const std::lock_guard<std::mutex> lock(RegistrationMutex());
    std::deque<std::vector<const char*>>& lists = RegisteredLists();
    lists.emplace_back(values, values + count);
    return lists.back().data();
}

}  // namespace entry_detail

std::vector<SchemaEntry> MergeAndSort(std::vector<SchemaEntry> entries) {
    std::sort(entries.begin(), entries.end(), [](const SchemaEntry& left, const SchemaEntry& right) {
        if (!EqualsFolded(left.section ? left.section : "", right.section ? right.section : ""))
            return LessFolded(left.section ? left.section : "", right.section ? right.section : "");
        return LessFolded(left.key ? left.key : "", right.key ? right.key : "");
    });
    entries.erase(std::unique(entries.begin(), entries.end(),
                              [](const SchemaEntry& left, const SchemaEntry& right) {
                                  return EqualsFolded(left.section ? left.section : "", right.section ? right.section : "") &&
                                         EqualsFolded(left.key ? left.key : "", right.key ? right.key : "");
                              }),
                  entries.end());
    return entries;
}

}  // namespace detail

const std::vector<SchemaEntry>& SchemaEntries() {
    static const std::vector<SchemaEntry> entries = [] {
        std::vector<SchemaEntry> merged = detail::BuildCaptureSchema();
        std::vector<SchemaEntry> output = detail::BuildOutputSchema();
        std::vector<SchemaEntry> overlay = detail::BuildOverlaySchema();
        std::vector<SchemaEntry> tweaks = detail::BuildTweaksSchema();
        std::vector<SchemaEntry> audio = detail::BuildAudioSchema();
        std::vector<SchemaEntry> app = detail::BuildAppSchema();
        merged.insert(merged.end(), output.begin(), output.end());
        merged.insert(merged.end(), overlay.begin(), overlay.end());
        merged.insert(merged.end(), tweaks.begin(), tweaks.end());
        merged.insert(merged.end(), audio.begin(), audio.end());
        merged.insert(merged.end(), app.begin(), app.end());
        return detail::MergeAndSort(std::move(merged));
    }();
    return entries;
}

const SchemaEntry* FindSchemaEntry(std::string_view section, std::string_view key) {
    for (const SchemaEntry& entry : SchemaEntries()) {
        if (EqualsFolded(entry.section ? entry.section : "", section) && EqualsFolded(entry.key ? entry.key : "", key))
            return &entry;
    }
    return nullptr;
}

bool IsSchemaSectionPattern(std::string_view section) {
    for (const SectionFamily& family : kSectionFamilies) {
        const bool matched = family.numbered ? MatchesNumberedFamily(section, family.name)
                                             : MatchesFamilySection(section, family.name);
        if (matched)
            return true;
    }
    return false;
}

std::string DescribeSchemaJson(const std::vector<ce::config_text::IniStoredValue>& initial) {
    std::string out;
    const std::vector<SchemaEntry>& entries = SchemaEntries();
    out.reserve(entries.size() * 96 + 2);
    out.push_back('[');
    for (size_t index = 0; index < entries.size(); ++index) {
        if (index != 0)
            out.push_back(',');
        const SchemaEntry& entry = entries[index];
        const auto carried = std::find_if(initial.begin(), initial.end(), [&entry](const auto& line) {
            return EqualsFolded(line.section, entry.section ? entry.section : "") &&
                   EqualsFolded(line.key, entry.key ? entry.key : "");
        });
        AppendEntry(out, entry, carried == initial.end() ? nullptr : &carried->value);
    }
    out.push_back(']');
    return out;
}

}  // namespace ce::config
