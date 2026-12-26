// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The settings pages' layout: where a settings key appears, under which widget and under which words (the web UI
// plan, sections 9.5 and 10, and llm-wiki/webui.md).
//
// The split is the plan's: common/config/config_schema.h says what a key *means* (type, bounds, enum values,
// defaults), and this document says where a person finds it. The page itself renders from the same
// assets/layout/settings_layout.json, so a wording or grouping change is one data file and never a rebuild of
// cengine.dll.
//
// The document is deliberately strict. An unknown member, a widget the editor does not implement, a key placed
// twice or a card without rows is refused at load time with the JSON path of the first problem, because a typo
// here is a setting a user cannot reach. Validation needs no schema knowledge: this file is placement only, and
// tests/test_webui_settings_layout.cpp is what checks the placement against the schema.
//
// Shape (paths relative to the page root):
//   {"version":1,
//    "value_sets":{"dlss_presets":{"default":"Default","A":"Preset A"}},
//    "pages":[{"id":"recording","label":"Recording","icon":"recording",
//              "tabs":[{"id":"capture","label":"Capture and video",
//                       "cards":[{"id":"video","title":"Video",
//                                 "rows":[{"key":"Video.fps","tier":"basic","widget":"number",
//                                          "label":"Frame rate","help":"...","unit":"fps"}]}]}]}],
//    "hidden":[{"key":"UI.first_run_done","reason":"..."}]}
//
// A row's `tier` is "basic" or "expert"; expert rows sit behind the card's disclosure. `value_labels` maps a
// stored value to the friendly text the select or segmented control shows for it, and `unit` is the suffix a
// number row displays; instead of writing the labels out, rows with the same ones name a `value_sets` entry. `format`
// says how the stored text is spelled where that is not plain ("bitrate" is the number in the field plus a unit in the
// file), `start` is the value a choice row's Custom begins with, and `depends_on` hides a row the way the schema's own
// member does, for a key the schema describes under another section or a second condition beside the schema's; its
// `except` names the values that hide the row where `values` would have to list every other one. `load_note` is what a
// setting costs the graphics card, shown under the row while its value is none of the note's `off`. A card may instead carry `source`, naming the page module that builds its body: "prefs" for
// the theme and sidebar the shell owns, "file" for the settings file card and "backup" for exporting and importing
// the settings name no key at all, "overlay_preview" is the Overlay page's sticky preview pane and "camera_preview"
// the Face camera tab's frame, neither of them naming a key either. "audio_apps", "audio_tracks" and "audio_devices"
// are the Audio page's games, its overview of the finished tracks and its further devices: profiles and numbered
// families, which no layout can name; "audio_levels" lists what is connected, with live levels.
// "platform_setup" is autostart, administrator rights, the elevation service and the PawnIO driver, which Windows keeps
// and no settings key names. "dlss_matrix" and "third_party_list" are presentations of the rows the card does
// name - a grid of presets and an ordered load list. Those two are the only view sources: the Unreal Engine 5 ladder is
// a widget ("ladder"), one row of the card it sits in, so it needs no source of its own. A view source therefore
// carries rows and a shell source may not.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "frontend/webui/webui_asset_bundle.h"

namespace ce::frontend::webui {

// The widgets the editor implements (assets/js/rows.js). The name is what the layout document carries, so the
// enumeration, the parser and the page cannot disagree.
enum class LayoutWidget : uint8_t {
    kSegmented,
    kToggle,
    kSelect,
    kNumber,
    kSlider,
    // The row's words with "Custom" at the end and a field for a value of its own, which is a number or a checked text.
    kChoice,
    kText,
    kPath,
    kHotkey,
    kList,
    kMatrix,
    // An ordered list of the values the schema accepts, lowest level first: the Unreal Engine 5 ray reconstruction
    // preset is a strict ladder where each level keeps everything the level below it sets, so the order is the point.
    kLadder,
    // The tracks one audio source is recorded on, as one button per track any source uses and one for a new track.
    kTracks,
};

// Every widget name, in the order of this enumeration.
const std::vector<std::string_view>& LayoutWidgetNames();
// The name of one widget, null-terminated; nullptr for a value that is no LayoutWidget.
const char* LayoutWidgetName(LayoutWidget widget);
bool ParseLayoutWidget(std::string_view name, LayoutWidget& out);

// A word a row does not offer while the setting its `depends_on` names has one value: `Audio.bit_depth` offers no
// 32-bit for ALAC, whose encoder writes 24 bits per sample whatever it is asked for. The sentence says what the
// runtime does with the word instead, so a settings file that already states it is read rather than silently reduced.
struct OmittedLayoutWord {
    std::string gate_value;  // the value of the row's depends_on key, e.g. "alac"
    std::string value;       // the stored word the row withholds, e.g. "32"
    std::string sentence;    // what happens instead, shown under the row
};

// Words of a row that some encoders refuse. An encoder is named by its family ("amf"), its codec ("h264") or both
// ("h264_amf"). A rule without a word says that the encoder does not read the setting at all, which hides the row.
struct EncoderLimit {
    std::vector<std::string> encoders;
    std::vector<std::string> values;   // the words the list leaves out
    std::vector<std::string> advised;  // the words that stay but fail for some sources; `text` says for which
    std::string while_key;             // the setting that has to have one of `while_values`; empty: always
    std::vector<std::string> while_values;
    std::string text;  // what happens and what to choose; empty for the page's own sentence (assets/js/encoder_rows.js)
};

struct LayoutRow {
    std::string key;     // "Video.fps"
    bool expert = false;  // behind the card's disclosure
    LayoutWidget widget = LayoutWidget::kText;
    std::string label;
    std::string help;
    std::string format;  // how the stored text is spelled (kFormatNames); empty for a plain number or free text
    std::string unit;  // the suffix a number row shows; empty when the value has no unit
    std::string min;   // optional decimal lower bound for number rows whose schema type is string; empty = schema bound
    std::string max;   // optional decimal upper bound for number rows whose schema type is string; empty = schema bound
    std::string step;  // optional positive decimal step for number rows (e.g. "0.1", "0.01"); empty = default
    std::string start;  // what a choice row's Custom begins with; empty opens an empty field
    // The key this row waits for, and either the values that show it or (`except`) the ones that hide it; empty unless
    // the layout states a condition of its own.
    std::string depends_on_key;
    std::vector<std::string> depends_on_values;
    std::vector<std::string> depends_on_except;
    // The words this row withholds for one of those values, each with the sentence that says what happens instead
    // (assets/js/rows.js drops them from a select, assets/js/row_binding.js shows the sentence).
    std::vector<OmittedLayoutWord> omitted;
    // What some encoders cannot do with this setting (assets/js/encoder_rows.js).
    // tests/test_webui_encoder_limits.cpp holds the rules against the media engine.
    std::vector<EncoderLimit> encoder_limits;
    // The on/off key this number also stands for: 0 switches it off, anything else on. Empty for a row of one key. The
    // layout lists that key as hidden, because this row is where it is edited.
    std::string switch_key;
    // What the setting costs while it is in use, and the values that are not "in use" (assets/js/row_binding.js).
    std::string load_note;
    std::vector<std::string> load_note_off;
    std::vector<std::pair<std::string, std::string>> value_labels;

    // The friendly text for a stored value: its label, or the value itself when the layout has none, because a
    // value the runtime accepts must stay readable even where the page has no wording for it yet.
    std::string_view LabelFor(std::string_view value) const;

    // The withheld word for that pair of a condition value and a word, or nullptr while the row offers it.
    const OmittedLayoutWord* Omitted(std::string_view gate_value, std::string_view value) const;
};

// True for the ways an EncoderLimit names an encoder: "amf", "h264" or "h264_amf".
bool IsLayoutEncoderName(std::string_view name);

// The card source names a document may carry. True for every one of them, so the loader and the page cannot drift.
// Not every accepted name comes from the registry: assets/js/card_sources.js registers the two preview panes and the
// two view sources, while the shell's own prefs, file and backup cards are branches of assets/js/settings_view.js.
bool IsPageSource(std::string_view name);
// True for the sources whose card names the rows it presents (the two view sources); false for the shell's own cards
// and the two preview panes, which carry no rows.
bool PageSourceNamesRows(std::string_view name);
// The accepted source names as one quoted list, for the refusal a document with an unknown source receives.
std::string PageSourceList();

struct LayoutCard {
    std::string id;
    std::string title;
    std::string source;  // a name IsPageSource accepts, or empty for a card of rows
    std::vector<LayoutRow> rows;
};

struct LayoutTab {
    std::string id;
    std::string label;
    std::vector<LayoutCard> cards;
};

struct LayoutPage {
    std::string id;
    std::string label;
    std::string icon;  // a name from assets/js/icons.js
    std::vector<LayoutTab> tabs;
};

struct HiddenLayoutKey {
    std::string key;
    std::string reason;  // why the pages do not show it, shown to whoever reads the document
};

// A parsed and validated layout document. Cheap to copy and small: the shipped document holds a few hundred rows.
class SettingsLayout {
public:
    // Parses one document and validates it completely. On failure `error` names the first problem with its JSON
    // path (pages[0].tabs[1].cards[2].rows[3].widget: unknown widget 'dial'), and the layout stays empty.
    bool Parse(std::string_view json, std::string& error);

    bool parsed() const { return parsed_; }
    bool empty() const { return pages_.empty(); }
    const std::vector<LayoutPage>& pages() const { return pages_; }
    const std::vector<HiddenLayoutKey>& hidden() const { return hidden_; }
    // Rows and hidden entries together: what a page could ever show.
    size_t row_count() const { return row_count_; }

    // nullptr when the pages do not place that key. The comparison is case-insensitive, the way a config lookup
    // is, so a schema key and a layout key cannot differ only by case.
    const LayoutRow* FindRow(std::string_view key) const;
    const HiddenLayoutKey* FindHidden(std::string_view key) const;

private:
    void Clear();

    std::vector<LayoutPage> pages_;
    std::vector<HiddenLayoutKey> hidden_;
    size_t row_count_ = 0;
    bool parsed_ = false;
};

// The layout document's authored name, which is what the page asks for and what a person finds in the tree. The
// packed bundle stores it content-hashed next to the scripts, so LoadSettingsLayout matches the name's stem rather
// than this exact string.
inline constexpr std::string_view kSettingsLayoutAssetPath = "layout/settings_layout.json";

// Reads the layout out of the packed bundle and parses it. The bundle is where the executable's own copy lives, so
// the server and the page always validate the same bytes. A bundle that carries two copies of the stem is a load
// error rather than a choice: the page fetches exactly one name, and the server must validate that same document.
bool LoadSettingsLayout(const AssetBundle& assets, SettingsLayout& layout, std::string& error);

}  // namespace ce::frontend::webui
