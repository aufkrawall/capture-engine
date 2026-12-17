// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/webui/webui_layout.h"

#include "frontend/webui/webui_json.h"

#include <algorithm>
#include <initializer_list>
#include <iterator>

namespace ce::frontend::webui {
namespace {

// The document is one data file of about 150 KiB with roughly 5,000 values in it, so the reader's defaults (64 KiB,
// 4,096 values) are one wording change away from refusing a valid layout. The caps below leave room for another
// hundred rows and still bound everything a broken or hostile asset could make the server allocate.
constexpr size_t kMaxLayoutBytes = 256 * 1024;
constexpr size_t kMaxLayoutValues = 16384;
constexpr size_t kMaxLayoutPages = 16;
constexpr size_t kMaxLayoutTabs = 32;
constexpr size_t kMaxLayoutCards = 64;
constexpr size_t kMaxLayoutRows = 2048;
constexpr size_t kMaxLabelBytes = 80;
constexpr size_t kMaxHelpBytes = 400;
constexpr size_t kMaxUnitBytes = 8;
constexpr size_t kMaxStepBytes = 12;
constexpr size_t kMinHiddenReasonBytes = 16;

// The widget names the layout document carries, indexed by LayoutWidget: one list for the enumeration, the
// parser and the page (assets/js/rows.js implements the same ones).
constexpr const char* kWidgetNames[] = {"segmented", "toggle", "select", "number", "slider", "choice", "text",
                                        "path",      "hotkey", "list",   "matrix", "ladder", "tracks"};
constexpr size_t kWidgetCount = sizeof(kWidgetNames) / sizeof(kWidgetNames[0]);
static_assert(kWidgetCount == 13, "the editor implements thirteen widgets");

// How a row's stored text is spelled, for the rows that are neither a plain number nor free text. The page knows the
// rule behind each name (assets/js/value_formats.js): how the field shows the text, and what it refuses.
constexpr const char* kFormatNames[] = {"integer", "listed",  "bitrate",       "color",          "sensor",    "resolution",
                                        "font",    "options", "stream_server", "stream_address", "stream_key"};
// The formats of a value that is typed as a number; a row without a format on a number field is one too.
constexpr const char* kNumberFormats[] = {"integer", "bitrate"};

// The card sources the page builds, in the order the error message lists them. The first group names no key: the
// shell's own three cards, the two preview panes - the Overlay page's canvas and the Face camera tab's frame - which
// paint a picture instead of rows, the Replay buffer tab's live size estimator, which computes a read-only summary
// from the current settings draft, and the Audio page's games, track overview and further devices
// (assets/js/audio_cards.js), whose sources are families and profiles rather than keys a layout can name. The second
// group is a presentation of the rows the card names, so those cards do carry rows and the page lays them out its own
// way (assets/js/enhancements_views.js): a grid of presets and an ordered load list. The Unreal Engine 5 ladder needs
// no source of its own: it is the "ladder" widget, one row rendered as an ordered list of the levels the schema
// accepts.
constexpr const char* kShellPageSources[] = {"prefs",           "file",           "backup",
                                             "overlay_preview", "camera_preview", "replay_estimator",
                                             "settings_text",   "session_logs",   "redacted_summary",
                                             "audio_apps",      "audio_tracks",   "audio_devices"};
constexpr const char* kRowPageSources[] = {"dlss_matrix", "third_party_list"};
constexpr size_t kShellPageSourceCount = sizeof(kShellPageSources) / sizeof(kShellPageSources[0]);
constexpr size_t kRowPageSourceCount = sizeof(kRowPageSources) / sizeof(kRowPageSources[0]);

char FoldAscii(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

// Layout identifiers are lowercase and hyphenated, because they end up in a page URL ("#settings/appearance").
bool IsLayoutIdentifier(std::string_view text) {
    if (text.empty() || text.size() > 32)
        return false;
    return std::all_of(text.begin(), text.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-';
    });
}

// A settings key as the schema spells it: "Section.key", both halves plain ASCII identifiers. A numbered family
// member ("SystemAudio.1") is a key too, so digits are allowed anywhere in either half.
bool IsSettingsKey(std::string_view text) {
    const size_t dot = text.find('.');
    if (dot == std::string_view::npos || dot == 0 || dot + 1 >= text.size())
        return false;
    if (text.find('.', dot + 1) != std::string_view::npos)
        return false;
    return std::all_of(text.begin(), text.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '.';
    });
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

std::string Quote(std::string_view text) {
    return "'" + std::string(text) + "'";
}

std::string Where(std::string_view path, std::string_view member) {
    std::string where(path);
    if (!member.empty()) {
        where.push_back('.');
        where.append(member);
    }
    return where;
}

std::string Indexed(std::string_view path, size_t index) {
    return std::string(path) + "[" + std::to_string(index) + "]";
}

bool Fail(std::string& error, std::string_view path, std::string_view message) {
    error.assign(path);
    error.append(": ");
    error.append(message);
    return false;
}

// Refuses a member the document shape does not define, so a typo ("lable") is a load error and not a silently
// missing word on a page. The reader already rejects duplicate member names.
bool CheckMembers(const JsonValue& object, std::initializer_list<std::string_view> allowed, std::string_view path,
                  std::string& error) {
    if (object.kind != JsonKind::Object)
        return Fail(error, path, "expected an object");
    for (const auto& member : object.members) {
        const bool known = std::any_of(allowed.begin(), allowed.end(), [&member](std::string_view name) {
            return name == member.first;
        });
        if (!known)
            return Fail(error, Where(path, member.first), "unknown member");
    }
    return true;
}

// A required string member, bounded and non-empty.
bool RequiredString(const JsonValue& object, std::string_view member, std::string_view path, size_t max_bytes,
                    std::string& out, std::string& error) {
    const JsonValue* value = object.Member(member);
    if (value == nullptr)
        return Fail(error, Where(path, member), "missing");
    if (value->kind != JsonKind::String)
        return Fail(error, Where(path, member), "expected a string");
    if (value->text.empty())
        return Fail(error, Where(path, member), "must not be empty");
    if (value->text.size() > max_bytes)
        return Fail(error, Where(path, member), "longer than " + std::to_string(max_bytes) + " bytes");
    out = value->text;
    return true;
}

// An optional string member; `present` reports whether the document carried it at all.
bool OptionalString(const JsonValue& object, std::string_view member, std::string_view path, size_t max_bytes,
                    std::string& out, bool& present, std::string& error) {
    const JsonValue* value = object.Member(member);
    present = value != nullptr;
    if (value == nullptr) {
        out.clear();
        return true;
    }
    if (value->kind != JsonKind::String)
        return Fail(error, Where(path, member), "expected a string");
    if (value->text.size() > max_bytes)
        return Fail(error, Where(path, member), "longer than " + std::to_string(max_bytes) + " bytes");
    out = value->text;
    return true;
}

bool RequiredArray(const JsonValue& object, std::string_view member, std::string_view path, const JsonValue*& out,
                   std::string& error) {
    const JsonValue* value = object.Member(member);
    if (value == nullptr)
        return Fail(error, Where(path, member), "missing");
    if (value->kind != JsonKind::Array)
        return Fail(error, Where(path, member), "expected an array");
    out = value;
    return true;
}

bool Bounded(const JsonValue& array, std::string_view path, size_t maximum, bool allow_empty, std::string& error) {
    if (array.items.size() > maximum)
        return Fail(error, path, "holds more than " + std::to_string(maximum) + " entries");
    if (!allow_empty && array.items.empty())
        return Fail(error, path, "must not be empty");
    return true;
}

// A finite decimal bound string (e.g. "0", "10", "-16", "15.99"): optional leading '-', ASCII digits with at most
// one dot, never leading or trailing dot.
bool IsDecimalBound(std::string_view text) {
    if (text.empty())
        return false;
    if (text.front() == '-')
        text.remove_prefix(1);
    if (text.empty() || text.front() == '.' || text.back() == '.')
        return false;
    bool dot = false;
    for (const char c : text) {
        if (c == '.') {
            if (dot)
                return false;
            dot = true;
        } else if (c < '0' || c > '9') {
            return false;
        }
    }
    return true;
}

// A positive decimal step string (e.g. "1", "0.1", "0.25"): ASCII digits with at most one dot, never leading/trailing
// dot, and at least one non-zero digit.
bool IsPositiveDecimalStep(std::string_view text) {
    if (!IsDecimalBound(text) || text.front() == '-')
        return false;
    for (const char c : text) {
        if (c >= '1' && c <= '9')
            return true;
    }
    return false;
}

// Stored values and their friendly text, as one row writes them out or as a set several rows share.
using ValueLabels = std::vector<std::pair<std::string, std::string>>;
using ValueSets = std::vector<std::pair<std::string, ValueLabels>>;

bool ParseValueLabels(const JsonValue& labels, const std::string& path, ValueLabels& out, std::string& error) {
    if (labels.kind != JsonKind::Object)
        return Fail(error, path, "expected an object");
    if (labels.members.empty())
        return Fail(error, path, "must not be empty");
    for (const auto& member : labels.members) {
        if (member.first.empty())
            return Fail(error, path, "has an empty value");
        if (member.second.kind != JsonKind::String || member.second.text.empty())
            return Fail(error, path + "." + member.first, "expected friendly text");
        out.emplace_back(member.first, member.second.text);
    }
    return true;
}

// A row's condition of its own, for a key the schema only describes under another section's name.
bool ParseDependsOn(const JsonValue& value, const std::string& path, LayoutRow& row, std::string& error) {
    if (!CheckMembers(value, {"key", "values"}, path, error))
        return false;
    if (!RequiredString(value, "key", path, 128, row.depends_on_key, error))
        return false;
    if (!IsSettingsKey(row.depends_on_key))
        return Fail(error, Where(path, "key"), "expected a settings key such as 'Audio.codec'");
    const JsonValue* values = nullptr;
    if (!RequiredArray(value, "values", path, values, error) ||
        !Bounded(*values, Where(path, "values"), 32, false, error))
        return false;
    for (const JsonValue& item : values->items) {
        if (item.kind != JsonKind::String || item.text.empty())
            return Fail(error, Where(path, "values"), "expected stored values");
        row.depends_on_values.push_back(item.text);
    }
    return true;
}

template <size_t kCount>
bool Contains(const char* const (&names)[kCount], std::string_view name) {
    return std::any_of(std::begin(names), std::end(names), [name](const char* known) { return name == known; });
}

// One row of one card.
bool ParseRow(const JsonValue& value, std::string_view path, const ValueSets& sets, LayoutRow& row,
              std::string& error) {
    if (!CheckMembers(value,
                      {"key", "tier", "widget", "label", "help", "format", "unit", "min", "max", "step", "start",
                       "value_labels", "switch_key", "depends_on"},
                      path, error))
        return false;
    if (!RequiredString(value, "key", path, 128, row.key, error))
        return false;
    if (!IsSettingsKey(row.key))
        return Fail(error, Where(path, "key"), "expected a settings key such as 'Video.fps'");

    std::string tier;
    if (!RequiredString(value, "tier", path, 8, tier, error))
        return false;
    if (tier != "basic" && tier != "expert")
        return Fail(error, Where(path, "tier"), "expected 'basic' or 'expert'");
    row.expert = tier == "expert";

    std::string widget;
    if (!RequiredString(value, "widget", path, 16, widget, error))
        return false;
    if (!ParseLayoutWidget(widget, row.widget))
        return Fail(error, Where(path, "widget"), "unknown widget " + Quote(widget));

    if (!RequiredString(value, "label", path, kMaxLabelBytes, row.label, error))
        return false;
    if (!RequiredString(value, "help", path, kMaxHelpBytes, row.help, error))
        return false;

    const bool is_choice = row.widget == LayoutWidget::kChoice;
    const bool is_select = row.widget == LayoutWidget::kSelect;
    bool has_format = false;
    if (!OptionalString(value, "format", path, 16, row.format, has_format, error))
        return false;
    if (has_format && !Contains(kFormatNames, row.format))
        return Fail(error, Where(path, "format"), "unknown format " + Quote(row.format));
    const bool number_format = !has_format || Contains(kNumberFormats, row.format);
    const bool is_number = row.widget == LayoutWidget::kNumber;
    // A number field cannot hold a color, and a text field has no use for a number's rule.
    const bool format_fits = (is_number && number_format) || is_choice || is_select ||
                             (row.widget == LayoutWidget::kText && !number_format);
    if (has_format && !format_fits)
        return Fail(error, Where(path, "format"), "the widget cannot show the format " + Quote(row.format));

    const bool is_numeric = is_number || row.widget == LayoutWidget::kSlider || (is_choice && number_format) ||
                            (is_select && row.format == "integer");

    bool has_unit = false;
    if (!OptionalString(value, "unit", path, kMaxUnitBytes, row.unit, has_unit, error))
        return false;
    if (has_unit && row.unit.empty())
        return Fail(error, Where(path, "unit"), "must not be empty");
    if (has_unit && !is_numeric)
        return Fail(error, Where(path, "unit"), "only a row of numbers shows a unit");

    bool has_min = false;
    if (!OptionalString(value, "min", path, kMaxStepBytes, row.min, has_min, error))
        return false;
    if (has_min && !is_numeric)
        return Fail(error, Where(path, "min"), "only a row of numbers can set a minimum");
    if (has_min && !IsDecimalBound(row.min))
        return Fail(error, Where(path, "min"), "expected a decimal number");

    bool has_max = false;
    if (!OptionalString(value, "max", path, kMaxStepBytes, row.max, has_max, error))
        return false;
    if (has_max && !is_numeric)
        return Fail(error, Where(path, "max"), "only a row of numbers can set a maximum");
    if (has_max && !IsDecimalBound(row.max))
        return Fail(error, Where(path, "max"), "expected a decimal number");

    bool has_step = false;
    if (!OptionalString(value, "step", path, kMaxStepBytes, row.step, has_step, error))
        return false;
    if (has_step && !is_numeric)
        return Fail(error, Where(path, "step"), "only a row of numbers can set a step");
    if (has_step && !IsPositiveDecimalStep(row.step))
        return Fail(error, Where(path, "step"), "expected a positive decimal step such as '0.1'");

    bool has_start = false;
    if (!OptionalString(value, "start", path, kMaxStepBytes, row.start, has_start, error))
        return false;
    if (has_start && !is_choice)
        return Fail(error, Where(path, "start"), "only a choice row has a value Custom starts from");
    if (has_start && number_format && !IsDecimalBound(row.start))
        return Fail(error, Where(path, "start"), "expected a decimal number");

    const JsonValue* depends_on = value.Member("depends_on");
    if (depends_on != nullptr && !ParseDependsOn(*depends_on, Where(path, "depends_on"), row, error))
        return false;

    bool has_switch = false;
    if (!OptionalString(value, "switch_key", path, 128, row.switch_key, has_switch, error))
        return false;
    if (has_switch && row.widget != LayoutWidget::kNumber)
        return Fail(error, Where(path, "switch_key"), "only a number row can stand for a switch");
    if (has_switch && !IsSettingsKey(row.switch_key))
        return Fail(error, Where(path, "switch_key"), "expected a settings key such as 'FpsLimiter.general_enabled'");

    const JsonValue* labels = value.Member("value_labels");
    if (labels != nullptr && labels->kind == JsonKind::String) {
        const auto shared = std::find_if(sets.begin(), sets.end(),
                                         [labels](const auto& entry) { return entry.first == labels->text; });
        if (shared == sets.end())
            return Fail(error, Where(path, "value_labels"), "names no value set " + Quote(labels->text));
        row.value_labels = shared->second;
    } else if (labels != nullptr &&
               !ParseValueLabels(*labels, Where(path, "value_labels"), row.value_labels, error)) {
        return false;
    }
    // A select or segmented control exists to show friendly words; without them it would show the stored spelling
    // of the value, which is exactly what the page must not do.
    const bool needs_labels = is_select || is_choice || row.widget == LayoutWidget::kSegmented;
    if (needs_labels && row.value_labels.empty())
        return Fail(error, Where(path, "value_labels"), "a select, choice or segmented row needs one label per value");
    return true;
}

bool ParseCard(const JsonValue& value, std::string_view path, const ValueSets& sets, LayoutCard& card,
               size_t& row_count, std::vector<std::string>& placed, std::string& error) {
    if (!CheckMembers(value, {"id", "title", "source", "rows"}, path, error))
        return false;
    if (!RequiredString(value, "id", path, 32, card.id, error))
        return false;
    if (!IsLayoutIdentifier(card.id))
        return Fail(error, Where(path, "id"), "expected a lowercase identifier");
    if (!RequiredString(value, "title", path, kMaxLabelBytes, card.title, error))
        return false;

    bool has_source = false;
    if (!OptionalString(value, "source", path, 16, card.source, has_source, error))
        return false;
    if (has_source && card.source.empty())
        return Fail(error, Where(path, "source"), "must not be empty");
    if (!card.source.empty() && !IsPageSource(card.source))
        return Fail(error, Where(path, "source"), "expected one of " + PageSourceList());

    const JsonValue* rows = nullptr;
    if (!RequiredArray(value, "rows", path, rows, error))
        return false;
    if (!Bounded(*rows, Where(path, "rows"), kMaxLayoutRows, true, error))
        return false;
    // A card the page builds from its own module either names no key at all (the shell's cards and the preview pane)
    // or names the rows a view presents; a card with neither a source nor rows is a title over nothing.
    const bool names_rows = card.source.empty() || PageSourceNamesRows(card.source);
    if (!names_rows && !rows->items.empty())
        return Fail(error, Where(path, "rows"), "a card the page builds itself names no keys");
    if (names_rows && rows->items.empty()) {
        if (card.source.empty())
            return Fail(error, Where(path, "rows"), "a card without a source needs at least one row");
        return Fail(error, Where(path, "rows"), "expected at least one row to present");
    }

    for (size_t index = 0; index < rows->items.size(); ++index) {
        const std::string row_path = Indexed(Where(path, "rows"), index);
        LayoutRow row;
        if (!ParseRow(rows->items[index], row_path, sets, row, error))
            return false;
        for (const std::string& seen : placed) {
            if (EqualsFolded(seen, row.key))
                return Fail(error, Where(row_path, "key"), "the layout places " + Quote(row.key) + " twice");
        }
        placed.push_back(row.key);
        card.rows.push_back(std::move(row));
        ++row_count;
    }
    return true;
}

bool ParseTab(const JsonValue& value, std::string_view path, const ValueSets& sets, LayoutTab& tab,
              size_t& row_count, std::vector<std::string>& placed, std::string& error) {
    if (!CheckMembers(value, {"id", "label", "cards"}, path, error))
        return false;
    if (!RequiredString(value, "id", path, 32, tab.id, error))
        return false;
    if (!IsLayoutIdentifier(tab.id))
        return Fail(error, Where(path, "id"), "expected a lowercase identifier");
    if (!RequiredString(value, "label", path, kMaxLabelBytes, tab.label, error))
        return false;

    const JsonValue* cards = nullptr;
    if (!RequiredArray(value, "cards", path, cards, error))
        return false;
    if (!Bounded(*cards, Where(path, "cards"), kMaxLayoutCards, false, error))
        return false;

    for (size_t index = 0; index < cards->items.size(); ++index) {
        const std::string card_path = Indexed(Where(path, "cards"), index);
        LayoutCard card;
        if (!ParseCard(cards->items[index], card_path, sets, card, row_count, placed, error))
            return false;
        const bool duplicate = std::any_of(tab.cards.begin(), tab.cards.end(),
                                           [&card](const LayoutCard& other) { return other.id == card.id; });
        if (duplicate)
            return Fail(error, Where(card_path, "id"), "the tab holds " + Quote(card.id) + " twice");
        tab.cards.push_back(std::move(card));
    }
    return true;
}

bool ParsePage(const JsonValue& value, std::string_view path, const ValueSets& sets, LayoutPage& page,
               size_t& row_count, std::vector<std::string>& placed, std::string& error) {
    if (!CheckMembers(value, {"id", "label", "icon", "tabs"}, path, error))
        return false;
    if (!RequiredString(value, "id", path, 32, page.id, error))
        return false;
    if (!IsLayoutIdentifier(page.id))
        return Fail(error, Where(path, "id"), "expected a lowercase identifier");
    if (!RequiredString(value, "label", path, kMaxLabelBytes, page.label, error))
        return false;
    if (!RequiredString(value, "icon", path, 32, page.icon, error))
        return false;
    if (!IsLayoutIdentifier(page.icon))
        return Fail(error, Where(path, "icon"), "expected an icon name from js/icons.js");

    const JsonValue* tabs = nullptr;
    if (!RequiredArray(value, "tabs", path, tabs, error))
        return false;
    if (!Bounded(*tabs, Where(path, "tabs"), kMaxLayoutTabs, false, error))
        return false;

    for (size_t index = 0; index < tabs->items.size(); ++index) {
        const std::string tab_path = Indexed(Where(path, "tabs"), index);
        LayoutTab tab;
        if (!ParseTab(tabs->items[index], tab_path, sets, tab, row_count, placed, error))
            return false;
        const bool duplicate = std::any_of(page.tabs.begin(), page.tabs.end(),
                                           [&tab](const LayoutTab& other) { return other.id == tab.id; });
        if (duplicate)
            return Fail(error, Where(tab_path, "id"), "the page holds " + Quote(tab.id) + " twice");
        page.tabs.push_back(std::move(tab));
    }
    return true;
}

bool ParseHidden(const JsonValue& value, std::string_view path, HiddenLayoutKey& entry, std::string& error) {
    if (!CheckMembers(value, {"key", "reason"}, path, error))
        return false;
    if (!RequiredString(value, "key", path, 128, entry.key, error))
        return false;
    if (!IsSettingsKey(entry.key))
        return Fail(error, Where(path, "key"), "expected a settings key such as 'Video.fps'");
    if (!RequiredString(value, "reason", path, kMaxHelpBytes, entry.reason, error))
        return false;
    if (entry.reason.size() < kMinHiddenReasonBytes)
        return Fail(error, Where(path, "reason"), "must explain why the pages do not show the key");
    return true;
}

// Every asset name in the bundle is content-hashed ("layout/settings_layout.9f3c...json"), so the lookup is by
// stem: the packer owns the hash and nothing on the server should have to know it. The page receives the rewritten
// name from its own script for the same reason.
//
// A second asset with that stem is refused instead of picked from. The page fetches one name, so two documents would
// leave the server validating a layout nobody sees, and which one it picked would depend on the packer's order.
bool FindLayoutAsset(const AssetBundle& assets, const AssetEntry*& found, std::string& error) {
    constexpr std::string_view kStem = "layout/settings_layout.";
    constexpr std::string_view kSuffix = ".json";
    found = nullptr;
    std::string first;
    std::string second;
    for (const AssetEntry& entry : assets.entries()) {
        if (entry.path.size() <= kStem.size() + kSuffix.size())
            continue;
        if (entry.path.compare(0, kStem.size(), kStem) != 0)
            continue;
        if (entry.path.compare(entry.path.size() - kSuffix.size(), kSuffix.size(), kSuffix) != 0)
            continue;
        if (found == nullptr) {
            found = &entry;
            first.assign(entry.path);
            continue;
        }
        if (second.empty())
            second.assign(entry.path);
    }
    if (!second.empty()) {
        found = nullptr;
        error = "the page bundle carries two copies of " + std::string(kSettingsLayoutAssetPath) + " (" + Quote(first) +
                " and " + Quote(second) + "); the page fetches one name, so both sides must read the same document";
        return false;
    }
    return true;
}

}  // namespace

const std::vector<std::string_view>& LayoutWidgetNames() {
    static const std::vector<std::string_view> names = [] {
        std::vector<std::string_view> collected;
        collected.reserve(kWidgetCount);
        for (const char* name : kWidgetNames)
            collected.emplace_back(name);
        return collected;
    }();
    return names;
}

const char* LayoutWidgetName(LayoutWidget widget) {
    const size_t index = static_cast<size_t>(widget);
    return index < kWidgetCount ? kWidgetNames[index] : nullptr;
}

bool IsPageSource(std::string_view name) {
    for (size_t index = 0; index < kShellPageSourceCount; ++index) {
        if (name == kShellPageSources[index])
            return true;
    }
    for (size_t index = 0; index < kRowPageSourceCount; ++index) {
        if (name == kRowPageSources[index])
            return true;
    }
    return false;
}

bool PageSourceNamesRows(std::string_view name) {
    for (size_t index = 0; index < kRowPageSourceCount; ++index) {
        if (name == kRowPageSources[index])
            return true;
    }
    return false;
}

std::string PageSourceList() {
    std::string text;
    for (size_t index = 0; index < kShellPageSourceCount; ++index) {
        text += index == 0 ? "'" : ", '";
        text += kShellPageSources[index];
        text += "'";
    }
    for (size_t index = 0; index < kRowPageSourceCount; ++index) {
        text += ", '";
        text += kRowPageSources[index];
        text += "'";
    }
    return text;
}

bool ParseLayoutWidget(std::string_view name, LayoutWidget& out) {
    for (size_t index = 0; index < kWidgetCount; ++index) {
        if (name == kWidgetNames[index]) {
            out = static_cast<LayoutWidget>(index);
            return true;
        }
    }
    return false;
}

std::string_view LayoutRow::LabelFor(std::string_view value) const {
    for (const auto& entry : value_labels) {
        if (entry.first == value)
            return entry.second;
    }
    return value;
}

void SettingsLayout::Clear() {
    pages_.clear();
    hidden_.clear();
    row_count_ = 0;
    parsed_ = false;
}

bool SettingsLayout::Parse(std::string_view json, std::string& error) {
    Clear();
    error.clear();
    JsonLimits limits;
    limits.max_bytes = kMaxLayoutBytes;
    limits.max_values = kMaxLayoutValues;
    JsonValue root;
    const JsonParseResult read = ParseJson(json, root, limits);
    if (!read.ok()) {
        error = "the layout is not valid JSON: ";
        error.append(JsonParseErrorMessage(read.error));
        error.append(" at byte ");
        error.append(std::to_string(read.offset));
        return false;
    }
    if (!CheckMembers(root, {"version", "value_sets", "pages", "hidden"}, "", error))
        return false;
    if (const JsonValue* version = root.Member("version")) {
        // The literal text, not the double: "1.0" is a different document than "1" for this reader, and a
        // version the loader does not know must not be accepted because it happens to equal one.
        if (version->kind != JsonKind::Number || version->text != "1")
            return Fail(error, "version", "expected 1");
    }
    ValueSets sets;
    if (const JsonValue* shared = root.Member("value_sets")) {
        if (shared->kind != JsonKind::Object)
            return Fail(error, "value_sets", "expected an object");
        for (const auto& member : shared->members) {
            ValueLabels labels;
            if (!ParseValueLabels(member.second, Where("value_sets", member.first), labels, error))
                return false;
            sets.emplace_back(member.first, std::move(labels));
        }
    }
    const JsonValue* pages = nullptr;
    if (!RequiredArray(root, "pages", "", pages, error))
        return false;
    if (!Bounded(*pages, "pages", kMaxLayoutPages, false, error))
        return false;

    std::vector<std::string> placed;
    placed.reserve(kMaxLayoutRows);
    size_t row_count = 0;
    for (size_t index = 0; index < pages->items.size(); ++index) {
        const std::string path = Indexed("pages", index);
        LayoutPage page;
        if (!ParsePage(pages->items[index], path, sets, page, row_count, placed, error))
            return false;
        const bool duplicate = std::any_of(pages_.begin(), pages_.end(),
                                           [&page](const LayoutPage& other) { return other.id == page.id; });
        if (duplicate)
            return Fail(error, Where(path, "id"), "the layout holds " + Quote(page.id) + " twice");
        pages_.push_back(std::move(page));
    }

    if (const JsonValue* hidden = root.Member("hidden")) {
        if (hidden->kind != JsonKind::Array)
            return Fail(error, "hidden", "expected an array");
        if (!Bounded(*hidden, "hidden", kMaxLayoutRows, true, error))
            return false;
        for (size_t index = 0; index < hidden->items.size(); ++index) {
            const std::string path = Indexed("hidden", index);
            HiddenLayoutKey entry;
            if (!ParseHidden(hidden->items[index], path, entry, error))
                return false;
            for (const std::string& seen : placed) {
                if (EqualsFolded(seen, entry.key))
                    return Fail(error, Where(path, "key"),
                                Quote(entry.key) + " is both hidden and placed on a page");
            }
            for (const HiddenLayoutKey& other : hidden_) {
                if (EqualsFolded(other.key, entry.key))
                    return Fail(error, Where(path, "key"), "the layout hides " + Quote(entry.key) + " twice");
            }
            placed.push_back(entry.key);
            hidden_.push_back(std::move(entry));
        }
    }

    if (row_count == 0 && hidden_.empty())
        return Fail(error, "pages", "the layout places no key at all");
    row_count_ = row_count;
    parsed_ = true;
    return true;
}

const LayoutRow* SettingsLayout::FindRow(std::string_view key) const {
    for (const LayoutPage& page : pages_) {
        for (const LayoutTab& tab : page.tabs) {
            for (const LayoutCard& card : tab.cards) {
                for (const LayoutRow& row : card.rows) {
                    if (EqualsFolded(row.key, key))
                        return &row;
                }
            }
        }
    }
    return nullptr;
}

const HiddenLayoutKey* SettingsLayout::FindHidden(std::string_view key) const {
    for (const HiddenLayoutKey& entry : hidden_) {
        if (EqualsFolded(entry.key, key))
            return &entry;
    }
    return nullptr;
}

bool LoadSettingsLayout(const AssetBundle& assets, SettingsLayout& layout, std::string& error) {
    const AssetEntry* asset = nullptr;
    if (!FindLayoutAsset(assets, asset, error))
        return false;
    if (asset == nullptr) {
        error = "the page bundle carries no " + std::string(kSettingsLayoutAssetPath) + " (a hashed copy of it)";
        return false;
    }
    if (!layout.Parse(asset->bytes, error)) {
        error = std::string(kSettingsLayoutAssetPath) + ": " + error;
        return false;
    }
    return true;
}

}  // namespace ce::frontend::webui
