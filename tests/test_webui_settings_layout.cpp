// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The settings layout against the settings schema: every key the runtime knows has exactly one home on a page, or
// an explicit reason not to be there (the web UI plan, sections 9.5 and 10, and llm-wiki/webui.md).
//
// This is the test that keeps the two halves of a settings page honest. common/config/config_schema.h owns what a
// key means; frontend/webui/assets/layout/settings_layout.json owns where a person finds it. A key the schema
// publishes and the layout forgets is a setting nobody can reach, a key the layout invents is a row that can never
// save, and an enum value without friendly words is a select that shows an INI spelling to the user.
//
// The schema registry is filled by its own unit, so while it is still empty the second direction below covers
// nothing. The first direction therefore also accepts the keys the shipped config.ini template writes: a row may
// only name a key the product actually has.
#include "common/config/config_schema.h"
#include "frontend/webui/webui_layout.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "source_fragment_reader.h"
#include "tests/webui_fakes.h"

namespace {

using ce::config::IsSchemaSectionPattern;
using ce::config::SchemaEntries;
using ce::config::SchemaEntry;
using ce::frontend::webui::AssetBundle;
using ce::frontend::webui::LayoutCard;
using ce::frontend::webui::LayoutPage;
using ce::frontend::webui::LayoutRow;
using ce::frontend::webui::LayoutTab;
using ce::frontend::webui::LayoutWidget;
using ce::frontend::webui::LoadSettingsLayout;
using ce::frontend::webui::PageSourceNamesRows;
using ce::frontend::webui::SettingsLayout;
using ce::frontend::webui::testing::PackBundleForTest;

constexpr const char* kLayoutPath = "frontend/webui/assets/layout/settings_layout.json";
constexpr const char* kTemplatePath = "captureengine/config.ini.template";
constexpr const char* kEditorPath = "frontend/webui/assets/js/rows.js";
constexpr const char* kStorePath = "frontend/webui/assets/js/store.js";
constexpr const char* kStoreImportPath = "frontend/webui/assets/js/store_import.js";
constexpr const char* kWireHeaderPath = "frontend/webui/webui_settings_api.h";

std::string ReadRepositoryFile(const char* relative) {
    return ce::test_source::ReadFile(std::filesystem::current_path() / relative);
}

char Fold(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

std::string Folded(std::string_view text) {
    std::string folded(text);
    std::transform(folded.begin(), folded.end(), folded.begin(), Fold);
    return folded;
}

bool SameFolded(std::string_view left, std::string_view right) {
    return Folded(left) == Folded(right);
}

// A stored value a person reads as a quantity: digits alone ("200"), or a number and a short unit ("2x", "1.5x").
// Only such a value may be repeated as its own label, because that is how the page writes it anyway. Everything
// else - "p2", "hq", "ull", "dxgi_dup", "highQuality" - is the file's own spelling, so its label needs words.
bool ReadsAsQuantity(std::string_view value) {
    size_t index = 0;
    bool digit = false;
    bool point = false;
    while (index < value.size()) {
        const char c = value[index];
        if (c == '.') {
            if (point)
                return false;
            point = true;
        } else if (c >= '0' && c <= '9') {
            digit = true;
        } else {
            break;
        }
        ++index;
    }
    if (!digit || value.back() == '.')
        return false;
    if (index == value.size())
        return true;
    // What follows the number is a unit ("x"), never a word.
    if (value.size() - index > 3)
        return false;
    for (; index < value.size(); ++index) {
        const char c = value[index];
        const bool letter = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
        if (!letter)
            return false;
    }
    return true;
}

// "Section.key" as one string, which is how both sides spell a key.
std::string Join(const SchemaEntry& entry) {
    std::string text(entry.section ? entry.section : "");
    text.push_back('.');
    text.append(entry.key ? entry.key : "");
    return text;
}

// A line that is nothing but "[Section]". A comment can open with a bracket ("; [Video] rate_control also accepts
// QVBR and ICQ"), and that sentence must not become the section the keys behind it are counted in.
bool SectionHeader(const std::string& line, std::string& section) {
    if (line.size() < 3 || line.front() != '[' || line.back() != ']')
        return false;
    const std::string name = line.substr(1, line.size() - 2);
    const char first = name.front();
    const bool starts = (first >= 'A' && first <= 'Z') || (first >= 'a' && first <= 'z') ||
                        (first >= '0' && first <= '9');
    if (!starts)
        return false;
    for (const char c : name) {
        const bool plain = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                           c == ' ' || c == '.' || c == '_' || c == '-';
        if (!plain)
            return false;
    }
    section = name;
    return true;
}

// A key as the INI writes it left of '=': no blanks and no punctuation an example sentence would add, so prose that
// happens to carry an '=' is not read as a key.
bool KeyText(const std::string& text) {
    if (text.empty())
        return false;
    for (const char c : text) {
        const bool plain = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                           c == '_' || c == '.' || c == '-';
        if (!plain)
            return false;
    }
    return true;
}

// A value as a commented example writes one: a token ("auto", "game.exe", "-0.5"), a quoted list, or a short phrase
// ("My Game", "Speakers (Realtek)"). A sentence carries a bracket, sentence punctuation or more words than a value
// has, so prose that happens to start with "key=" is not read as a documented key either.
bool PlainValue(const std::string& value) {
    if (value.empty())
        return false;
    if (value.find_first_of("[]") != std::string::npos)
        return false;
    for (size_t index = 0; index < value.size(); ++index) {
        const char c = value[index];
        const bool mark = c == '.' || c == ',' || c == ':' || c == ';';
        if (!mark)
            continue;
        if (index + 1 == value.size() || value[index + 1] == ' ' || value[index + 1] == '\t')
            return false;
    }
    size_t words = 0;
    bool in_word = false;
    for (const char c : value) {
        if (c == ' ' || c == '\t') {
            in_word = false;
        } else if (!in_word) {
            in_word = true;
            ++words;
        }
    }
    return words <= 3;
}

// Every key the template writes or documents, folded. The template is the authored fresh profile and the reference a
// page is checked against: a key it writes is a key the product has, and so is a key it shows in a commented example
// (";async_depth=auto"). That comment is how the template says an optional key exists without writing it, so a
// commented example is read exactly like a written line - and a key documented nowhere still fails. An example only
// counts where it is plain INI, because ";inherit = use capture_method from [Capture]." is prose about the word
// inherit: reading it as a key would let a page name a key the product does not have.
std::set<std::string> TemplateKeys(std::string_view document) {
    std::set<std::string> keys;
    std::string section;
    size_t position = 0;
    while (position < document.size()) {
        const size_t end = document.find('\n', position);
        std::string line(document.substr(position, end == std::string::npos ? std::string::npos : end - position));
        position = end == std::string::npos ? document.size() : end + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t'))
            line.pop_back();
        if (line.empty())
            continue;
        bool commented = false;
        if (line.front() == ';' || line.front() == '#') {
            // Strip the marker and the blanks behind it; what is left is the example the comment documents.
            const size_t start = line.find_first_not_of(" \t", 1);
            if (start == std::string::npos)
                continue;
            line = line.substr(start);
            commented = true;
        }
        if (SectionHeader(line, section))
            continue;
        const size_t equals = line.find('=');
        if (equals == std::string::npos)
            continue;
        std::string key = line.substr(0, equals);
        while (!key.empty() && (key.back() == ' ' || key.back() == '\t'))
            key.pop_back();
        if (!KeyText(key))
            continue;
        // Plain INI runs the key straight into the '=' and gives it a value. A blank on the key side, or a sentence
        // behind the '=', belongs to the words around the example rather than to a documented key.
        if (commented && (key.size() != equals || !PlainValue(line.substr(equals + 1))))
            continue;
        keys.insert(Folded(section + "." + key));
    }
    return keys;
}

// The quoted strings of one line, so a document that is not ours, and not the language this test is written in, can
// still be read for the names it carries.
std::vector<std::string> QuotedValues(const std::string& line) {
    std::vector<std::string> values;
    size_t position = 0;
    while (position < line.size()) {
        const size_t open = line.find_first_of("\"'", position);
        if (open == std::string::npos)
            break;
        const size_t close = line.find(line[open], open + 1);
        if (close == std::string::npos)
            break;
        values.push_back(line.substr(open + 1, close - open - 1));
        position = close + 1;
    }
    return values;
}

// The settings paths a document names, as "api/v1/settings/<name>": the wire header declares them in its kXxxPath
// strings and the page spells them in its ROUTES table, both relative to the session prefix. `marker` picks the lines
// to read, because neither file is parsed as the language it is written in.
std::set<std::string> NamedSettingsPaths(std::string_view document, std::string_view marker) {
    const std::string prefix = "api/v1/settings/";
    std::set<std::string> paths;
    size_t position = 0;
    while (position < document.size()) {
        const size_t end = document.find('\n', position);
        const std::string line(
            document.substr(position, end == std::string::npos ? std::string::npos : end - position));
        position = end == std::string::npos ? document.size() : end + 1;
        if (line.find(marker) == std::string::npos)
            continue;
        for (std::string value : QuotedValues(line)) {
            if (!value.empty() && value.front() == '/')
                value.erase(0, 1);
            if (value.rfind(prefix, 0) != 0)
                continue;
            paths.insert(value);
        }
    }
    return paths;
}

// One row of the layout, with the page it belongs to, so a failure names where a person would look for it.
struct PlacedRow {
    std::string page;
    std::string tab;
    std::string card;
    const LayoutRow* row = nullptr;
};

std::vector<PlacedRow> Flatten(const SettingsLayout& layout) {
    std::vector<PlacedRow> rows;
    for (const LayoutPage& page : layout.pages()) {
        for (const LayoutTab& tab : page.tabs) {
            for (const LayoutCard& card : tab.cards) {
                for (const LayoutRow& row : card.rows) {
                    rows.push_back({page.label, tab.label, card.title, &row});
                }
            }
        }
    }
    return rows;
}

class SettingsLayoutTest : public ::testing::Test {
protected:
    void SetUp() override {
        const std::string text = ReadRepositoryFile(kLayoutPath);
        ASSERT_FALSE(text.empty()) << "the layout asset is missing at " << kLayoutPath;
        ASSERT_TRUE(layout_.Parse(text, error_)) << error_;
        template_keys_ = TemplateKeys(ReadRepositoryFile(kTemplatePath));
        ASSERT_FALSE(template_keys_.empty()) << "the config.ini template could not be read";
    }

    bool KnownToTheProduct(std::string_view key) const {
        const size_t dot = key.find('.');
        if (dot == std::string_view::npos)
            return false;
        const std::string_view section = key.substr(0, dot);
        if (ce::config::FindSchemaEntry(section, key.substr(dot + 1)) != nullptr)
            return true;
        return template_keys_.count(Folded(key)) != 0;
    }

    SettingsLayout layout_;
    std::string error_;
    std::set<std::string> template_keys_;
};

}  // namespace

// The plan's five settings pages, with the tabs it names. A page or tab that disappears takes its settings off a
// user's screen, so the shape is pinned here rather than only in the data file.
TEST_F(SettingsLayoutTest, TheShippedLayoutCoversThePlannedPages) {
    EXPECT_GT(layout_.row_count(), 200u);
    ASSERT_EQ(5u, layout_.pages().size());
    const std::vector<std::vector<std::string>> planned = {
        {"recording", "Capture and video", "Replay buffer", "Face camera", "Streaming"},
        {"audio", "Sources and tracks", "Format", "Sync"},
        {"overlay", "In-game", "Desktop indicator", "Sensors"},
        {"enhancements", "Graphics and pacing", "DLSS and Streamline", "Unreal Engine 5",
         "Third-party tools"},
        {"settings", "Appearance", "Hotkeys and startup", "Backup and logs"},
    };
    for (size_t index = 0; index < planned.size(); ++index) {
        const LayoutPage& page = layout_.pages()[index];
        EXPECT_EQ(planned[index][0], page.id);
        ASSERT_FALSE(page.tabs.empty()) << page.id;
        ASSERT_EQ(planned[index].size() - 1, page.tabs.size()) << page.id;
        for (size_t tab = 0; tab < page.tabs.size(); ++tab) {
            EXPECT_EQ(planned[index][tab + 1], page.tabs[tab].label) << page.id;
            EXPECT_FALSE(page.tabs[tab].cards.empty()) << page.id << "/" << page.tabs[tab].id;
        }
    }
}

// The Overlay page carries the preview pane of slice 1D item 4: a card the page builds itself, so it names no row - what
// it shows is the runtime's pixels from the preview route, not a setting. The two view sources are the other kind: they
// name the rows they present, which is what lets the page lay the DLSS presets out as a grid and the third-party tools
// as a load order without this document growing a widget per presentation.
TEST_F(SettingsLayoutTest, TheOverlayPageCarriesThePreviewPane) {
    const LayoutPage* overlay = nullptr;
    for (const LayoutPage& page : layout_.pages()) {
        if (page.id == "overlay")
            overlay = &page;
    }
    ASSERT_NE(nullptr, overlay) << "the Overlay page is missing";
    const LayoutCard* pane = nullptr;
    for (const LayoutTab& tab : overlay->tabs) {
        for (const LayoutCard& card : tab.cards) {
            if (card.source == "overlay_preview")
                pane = &card;
        }
    }
    ASSERT_NE(nullptr, pane) << "the Overlay page has no preview pane";
    EXPECT_FALSE(pane->title.empty());
    EXPECT_TRUE(pane->rows.empty()) << "a pane names no keys";

    EXPECT_FALSE(PageSourceNamesRows("prefs"));
    EXPECT_FALSE(PageSourceNamesRows("backup"));
    EXPECT_FALSE(PageSourceNamesRows("overlay_preview"));
    EXPECT_TRUE(PageSourceNamesRows("dlss_matrix"));
    EXPECT_TRUE(PageSourceNamesRows("third_party_list"));
    EXPECT_TRUE(ce::frontend::webui::IsPageSource("overlay_preview"));
    EXPECT_FALSE(ce::frontend::webui::IsPageSource("nonsense"));
}

// The Recording page's Face camera tab carries the camera preview pane of slice 1C item 8: a card the page builds, so
// it names no row either - what it shows is one frame from the device the Camera row names, not a setting. The pane is
// what lets the placement rows be judged by a picture instead of by their names, and it sits beside them without
// replacing any of them.
TEST_F(SettingsLayoutTest, TheFaceCameraTabCarriesTheCameraPreviewPane) {
    const LayoutPage* recording = nullptr;
    for (const LayoutPage& page : layout_.pages()) {
        if (page.id == "recording")
            recording = &page;
    }
    ASSERT_NE(nullptr, recording) << "the Recording page is missing";
    const LayoutTab* facecam = nullptr;
    for (const LayoutTab& tab : recording->tabs) {
        if (tab.id == "facecam")
            facecam = &tab;
    }
    ASSERT_NE(nullptr, facecam) << "the Face camera tab is missing";
    const LayoutCard* pane = nullptr;
    for (const LayoutCard& card : facecam->cards) {
        if (card.source == "camera_preview")
            pane = &card;
    }
    ASSERT_NE(nullptr, pane) << "the Face camera tab has no camera preview pane";
    EXPECT_FALSE(pane->title.empty());
    EXPECT_TRUE(pane->rows.empty()) << "a pane names no keys";
    // The pane is beside the rows, not instead of them: the tab keeps the camera card and its placement card.
    EXPECT_GE(facecam->cards.size(), 3u) << "the placement rows the pane is there for are gone";
    EXPECT_FALSE(PageSourceNamesRows("camera_preview"));
    EXPECT_TRUE(ce::frontend::webui::IsPageSource("camera_preview"));
}

// The Recording page's Replay buffer tab carries the live footprint estimator card: it names no keys because it reads
// the current settings draft from the store to compute an approximate size.
TEST_F(SettingsLayoutTest, TheReplayTabCarriesTheReplayEstimatorCard) {
    const LayoutPage* recording = nullptr;
    for (const LayoutPage& page : layout_.pages()) {
        if (page.id == "recording")
            recording = &page;
    }
    ASSERT_NE(nullptr, recording) << "the Recording page is missing";
    const LayoutTab* replay = nullptr;
    for (const LayoutTab& tab : recording->tabs) {
        if (tab.id == "replay")
            replay = &tab;
    }
    ASSERT_NE(nullptr, replay) << "the Replay buffer tab is missing";
    const LayoutCard* estimator = nullptr;
    for (const LayoutCard& card : replay->cards) {
        if (card.source == "replay_estimator")
            estimator = &card;
    }
    ASSERT_NE(nullptr, estimator) << "the Replay buffer tab has no estimator card";
    EXPECT_FALSE(estimator->title.empty());
    EXPECT_TRUE(estimator->rows.empty()) << "the estimator names no keys";
    EXPECT_FALSE(PageSourceNamesRows("replay_estimator"));
    EXPECT_TRUE(ce::frontend::webui::IsPageSource("replay_estimator"));
}

// The Audio page's Sources tab opens with the two main sources, each with its own track buttons, so choosing where a
// source ends up is one press beside its switch. The games' own audio, the overview of the finished tracks and the
// further devices follow as cards the page builds: they are profiles and numbered families, never rows a layout names.
TEST_F(SettingsLayoutTest, TheSourcesTabGivesEverySourceItsOwnTracks) {
    const LayoutTab* sources = nullptr;
    for (const LayoutPage& page : layout_.pages()) {
        for (const LayoutTab& tab : page.tabs) {
            if (page.id == "audio" && tab.id == "sources")
                sources = &tab;
        }
    }
    ASSERT_NE(nullptr, sources) << "the Audio page has no Sources tab";
    ASSERT_EQ(sources->cards.size(), 5u);
    const char* const sections[] = {"SystemAudio", "Microphone"};
    for (size_t index = 0; index < 2; ++index) {
        const LayoutCard& card = sources->cards[index];
        ASSERT_GE(card.rows.size(), 2u) << card.id;
        EXPECT_EQ(card.rows[0].key, std::string(sections[index]) + ".enabled");
        EXPECT_EQ(card.rows[1].key, std::string(sections[index]) + ".track");
        EXPECT_EQ(card.rows[1].widget, LayoutWidget::kTracks);
        EXPECT_FALSE(card.rows[1].expert);
    }
    const char* const built[] = {"audio_apps", "audio_tracks", "audio_devices"};
    for (size_t index = 0; index < 3; ++index) {
        const LayoutCard& card = sources->cards[index + 2];
        EXPECT_EQ(card.source, built[index]);
        EXPECT_TRUE(card.rows.empty()) << card.id << " names no keys";
        EXPECT_FALSE(PageSourceNamesRows(built[index]));
        EXPECT_TRUE(ce::frontend::webui::IsPageSource(built[index]));
    }
}

// The Backup and logs tab carries the plan's read-only half (section 10: the raw settings file, the logs and the redacted
// diagnostic summary) as three cards the page builds, none of them naming a key.
TEST_F(SettingsLayoutTest, TheBackupTabCarriesTheReadOnlyDiagnostics) {
    const LayoutTab* backup = nullptr;
    for (const LayoutPage& page : layout_.pages()) {
        for (const LayoutTab& tab : page.tabs) {
            if (page.id == "settings" && tab.id == "backup")
                backup = &tab;
        }
    }
    ASSERT_NE(nullptr, backup) << "the Settings page has no Backup and logs tab";
    for (const char* source : {"settings_text", "session_logs", "redacted_summary"}) {
        const LayoutCard* found = nullptr;
        for (const LayoutCard& card : backup->cards) {
            if (card.source == source)
                found = &card;
        }
        ASSERT_NE(nullptr, found) << source;
        EXPECT_FALSE(found->title.empty()) << source;
        EXPECT_TRUE(found->rows.empty()) << source << " names no keys";
        EXPECT_TRUE(ce::frontend::webui::IsPageSource(source)) << source;
        EXPECT_FALSE(PageSourceNamesRows(source)) << source;
    }
}

// Every key the schema publishes is placed exactly once, or listed as hidden with a reason. A section family
// ("Profile.*", "SystemAudio.*") names a set the loader expands, not a key: its base section carries the rows, and
// the layout may not name a numbered instance at all (a key with two dots is refused by the loader).
TEST_F(SettingsLayoutTest, EverySchemaKeyHasExactlyOneHome) {
    size_t checked = 0;
    for (const SchemaEntry& entry : SchemaEntries()) {
        // Which sections are families is the schema's answer, not a scan for an asterisk: a member section
        // ("SystemAudio.3") is expanded by the loader and has no row either.
        if (entry.section && IsSchemaSectionPattern(entry.section))
            continue;
        const std::string key = Join(entry);
        SCOPED_TRACE(key);
        size_t homes = 0;
        for (const PlacedRow& placed : Flatten(layout_)) {
            if (SameFolded(placed.row->key, key))
                ++homes;
        }
        if (layout_.FindHidden(key) != nullptr)
            ++homes;
        EXPECT_EQ(1u, homes) << key << " must be placed once or hidden with a reason";
        ++checked;
    }
    SCOPED_TRACE("schema entries checked: " + std::to_string(checked));
}

// A row may only name a key the product has, and the hidden list may not name one it does not have either.
TEST_F(SettingsLayoutTest, EveryPlacedKeyBelongsToTheProduct) {
    std::vector<std::string> unknown;
    for (const PlacedRow& placed : Flatten(layout_)) {
        if (!KnownToTheProduct(placed.row->key))
            unknown.push_back(placed.page + " / " + placed.tab + " / " + placed.card + ": " + placed.row->key);
    }
    for (const ce::frontend::webui::HiddenLayoutKey& entry : layout_.hidden()) {
        if (!KnownToTheProduct(entry.key))
            unknown.push_back("hidden: " + entry.key);
    }
    if (!unknown.empty()) {
        std::string report;
        for (const std::string& line : unknown)
            report += "\n  " + line;
        FAIL() << unknown.size() << " row(s) name a key the product does not have:" << report;
    }
}

// A select or a segmented control shows friendly words, so every value the schema accepts for a placed enum key
// has to be one of the row's labels.
TEST_F(SettingsLayoutTest, EveryEnumValueReadsAsWords) {
    for (const SchemaEntry& entry : SchemaEntries()) {
        if (entry.section && IsSchemaSectionPattern(entry.section))
            continue;  // a family names no row; its base section carries them
        if (entry.type != ce::config::SchemaType::kEnum || entry.values == nullptr || entry.value_count == 0)
            continue;
        const std::string key = Join(entry);
        SCOPED_TRACE(key);
        const LayoutRow* row = layout_.FindRow(key);
        if (row == nullptr) {
            // Hidden on purpose, or not placed yet; that is the previous test's finding, not this one's.
            EXPECT_NE(nullptr, layout_.FindHidden(key)) << key << " is neither placed nor hidden";
            continue;
        }
        for (size_t index = 0; index < entry.value_count; ++index) {
            const std::string_view value(entry.values[index]);
            SCOPED_TRACE(std::string(value));
            const std::string_view label = row->LabelFor(value);
            // A quantity the page writes anyway ("2x", "0") may stand for itself; a stored spelling may not.
            EXPECT_TRUE(label != value || ReadsAsQuantity(value))
                << key << " shows the stored spelling '" << value << "' instead of friendly words";
        }
    }
}

// The layout names a widget by its document name; the editor implements exactly the ones this loader knows, and
// its own list is what the page switches on.
TEST_F(SettingsLayoutTest, EveryWidgetIsOneTheEditorImplements) {
    const std::string editor = ReadRepositoryFile(kEditorPath);
    ASSERT_FALSE(editor.empty()) << "the editor is missing at " << kEditorPath;
    for (std::string_view name : ce::frontend::webui::LayoutWidgetNames()) {
        LayoutWidget parsed = LayoutWidget::kText;
        EXPECT_TRUE(ce::frontend::webui::ParseLayoutWidget(name, parsed)) << name;
        EXPECT_EQ(std::string(name), std::string(ce::frontend::webui::LayoutWidgetName(parsed))) << name;
        const std::string quoted = "'" + std::string(name) + "'";
        EXPECT_NE(std::string::npos, editor.find(quoted))
            << "js/rows.js does not implement the '" << name << "' widget";
    }
    for (const PlacedRow& placed : Flatten(layout_)) {
        const char* name = ce::frontend::webui::LayoutWidgetName(placed.row->widget);
        ASSERT_NE(nullptr, name) << placed.row->key;
        LayoutWidget parsed = LayoutWidget::kText;
        EXPECT_TRUE(ce::frontend::webui::ParseLayoutWidget(name, parsed)) << placed.row->key;
        EXPECT_TRUE(parsed == placed.row->widget) << placed.row->key;
    }
}

// A row that only applies while another key has one value is hidden by the page, and that depends_on key is read
// from the schema. It must therefore be on a page, or the page could never show the row.
TEST_F(SettingsLayoutTest, EveryRowThatDependsOnAnotherKeyFindsIt) {
    for (const SchemaEntry& entry : SchemaEntries()) {
        if (entry.depends_on.key == nullptr)
            continue;
        const std::string gate(entry.depends_on.key);
        SCOPED_TRACE(Join(entry));
        EXPECT_NE(nullptr, layout_.FindRow(gate)) << "the condition '" << gate << "' is not placed on a page";
    }
}

// A hidden key is a decision, so it carries the reason; "not built yet" is a reason, an empty string is not.
TEST_F(SettingsLayoutTest, HiddenKeysExplainThemselves) {
    ASSERT_FALSE(layout_.hidden().empty()) << "the plan has keys the pages deliberately do not show";
    for (const ce::frontend::webui::HiddenLayoutKey& entry : layout_.hidden()) {
        EXPECT_GE(entry.reason.size(), 16u) << entry.key;
        EXPECT_EQ(std::string::npos, entry.reason.find("TODO")) << entry.key;
        EXPECT_EQ('.', entry.reason.back()) << entry.key << " needs a full sentence";
        EXPECT_EQ(nullptr, layout_.FindRow(entry.key)) << entry.key << " is both hidden and placed";
    }
}

// Sentence case, one sentence of help, no configuration spelling in the words a person reads.
TEST_F(SettingsLayoutTest, TheWordsStayReadableOnAPage) {
    for (const PlacedRow& placed : Flatten(layout_)) {
        const LayoutRow& row = *placed.row;
        SCOPED_TRACE(row.key);
        ASSERT_FALSE(row.label.empty());
        ASSERT_FALSE(row.help.empty());
        EXPECT_LE(row.label.size(), 80u);
        EXPECT_LE(row.help.size(), 400u);
        EXPECT_GE(row.label.front(), 'A');
        EXPECT_LE(row.label.front(), 'Z') << "a label starts with a capital letter";
        EXPECT_NE('.', row.label.back()) << "a label carries no full stop";
        EXPECT_EQ('.', row.help.back()) << "help is a sentence";
        EXPECT_EQ(std::string::npos, row.label.find("  "));
        EXPECT_EQ(std::string::npos, row.help.find("  "));
        for (const char c : row.label + row.help) {
            EXPECT_GE(static_cast<unsigned char>(c), 0x20u) << "no control characters";
            EXPECT_LE(static_cast<unsigned char>(c), 0x7Eu) << "ASCII only";
        }
        // "Video.fps" in a label means a configuration name leaked into the page.
        const std::string text = row.label + " " + row.help;
        for (size_t dot = text.find('.'); dot != std::string::npos && dot + 1 < text.size();
             dot = text.find('.', dot + 1)) {
            const char before = dot == 0 ? ' ' : text[dot - 1];
            const char after = text[dot + 1];
            const bool section_like = (before >= 'A' && before <= 'Z');
            const bool key_like = (after >= 'a' && after <= 'z');
            EXPECT_FALSE(section_like && key_like) << "a configuration key reached the words: " << text;
        }
        // A label is what a person reads, so it never carries an identifier's spelling. A label may repeat its own
        // value only where that value is a quantity the page writes anyway ("2x", "200"); "p2", "hq" and "dxgi_dup"
        // are the file's spellings, so a label for them needs words.
        for (const auto& label : row.value_labels) {
            EXPECT_FALSE(label.second.empty()) << row.key << ": " << label.first;
            EXPECT_EQ(std::string::npos, label.second.find('_'))
                << row.key << ": " << label.first << " shows a stored spelling instead of words";
            EXPECT_TRUE(label.first != label.second || ReadsAsQuantity(label.first))
                << row.key << ": " << label.first << " has no friendly wording";
        }
    }
}

// The loader refuses what it cannot render, and says where. Each case is one mistake a person actually makes.
TEST(SettingsLayoutDocument, RefusesADocumentItCannotRender) {
    const std::string good = R"({"version":1,"pages":[{"id":"recording","label":"Recording",
        "icon":"recording","tabs":[{"id":"capture","label":"Capture","cards":[{"id":"video","title":"Video",
        "rows":[{"key":"Video.fps","tier":"basic","widget":"number","label":"Frame rate",
        "help":"The rate the file is written at.","unit":"fps","min":"0","max":"10","step":"0.01"}]}]}]}]})";
    SettingsLayout layout;
    std::string error;
    ASSERT_TRUE(layout.Parse(good, error)) << error;
    EXPECT_EQ(1u, layout.row_count());
    ASSERT_NE(nullptr, layout.FindRow("video.FPS")) << "a lookup is case-insensitive";
    EXPECT_EQ("0", layout.FindRow("video.FPS")->min);
    EXPECT_EQ("10", layout.FindRow("video.FPS")->max);
    EXPECT_EQ("0.01", layout.FindRow("video.FPS")->step);

    const std::string bad_step = R"({"pages":[{"id":"recording","label":"Recording","icon":"recording","tabs":[{"id":"c","label":"C","cards":[{"id":"v","title":"V","rows":[{"key":"Video.fps","tier":"basic","widget":"number","label":"Rate","help":"Rate.","step":"0"}]}]}]}]})";
    EXPECT_FALSE(layout.Parse(bad_step, error));
    EXPECT_NE(std::string::npos, error.find("step")) << error;
    const std::string bad_min = R"({"pages":[{"id":"recording","label":"Recording","icon":"recording","tabs":[{"id":"c","label":"C","cards":[{"id":"v","title":"V","rows":[{"key":"Video.fps","tier":"basic","widget":"number","label":"Rate","help":"Rate.","min":"abc"}]}]}]}]})";
    EXPECT_FALSE(layout.Parse(bad_min, error));
    EXPECT_NE(std::string::npos, error.find("min")) << error;
    const std::string text_step = R"({"pages":[{"id":"recording","label":"Recording","icon":"recording","tabs":[{"id":"c","label":"C","cards":[{"id":"v","title":"V","rows":[{"key":"Video.encoder","tier":"basic","widget":"text","label":"Enc","help":"Enc.","step":"0.1"}]}]}]}]})";
    EXPECT_FALSE(layout.Parse(text_step, error));
    EXPECT_NE(std::string::npos, error.find("step")) << error;
    // The same row twice: a person would edit one and wonder why nothing happened.
    const std::string duplicated = R"({"pages":[{"id":"recording","label":"Recording","icon":"recording",
        "tabs":[{"id":"capture","label":"Capture","cards":[{"id":"video","title":"Video",
        "rows":[{"key":"Video.fps","tier":"basic","widget":"number","label":"Frame rate",
        "help":"The rate the file is written at.","unit":"fps"},
        {"key":"Video.FPS","tier":"expert","widget":"number","label":"Rate","help":"Again."}]}]}]}]})";
    EXPECT_FALSE(layout.Parse(duplicated, error));
    EXPECT_NE(std::string::npos, error.find("twice")) << error;
    // A widget the editor has no control for.
    const std::string unknown_widget = R"({"pages":[{"id":"recording","label":"Recording","icon":"recording",
        "tabs":[{"id":"capture","label":"Capture","cards":[{"id":"video","title":"Video",
        "rows":[{"key":"Video.fps","tier":"basic","widget":"slider","label":"Frame rate","help":"Rate."}]}]}]}]})";
    EXPECT_FALSE(layout.Parse(unknown_widget, error));
    EXPECT_NE(std::string::npos, error.find("widget")) << error;
    // A select whose values would show as stored spellings.
    const std::string unlabelled = R"({"pages":[{"id":"recording","label":"Recording","icon":"recording",
        "tabs":[{"id":"capture","label":"Capture","cards":[{"id":"video","title":"Video",
        "rows":[{"key":"Video.rate_control","tier":"basic","widget":"select","label":"Rate control",
        "help":"How the encoder spends bits."}]}]}]}]})";
    EXPECT_FALSE(layout.Parse(unlabelled, error));
    EXPECT_NE(std::string::npos, error.find("value_labels")) << error;
    // Only a number can stand for "off" with its zero.
    const std::string switched_text = R"({"pages":[{"id":"recording","label":"Recording","icon":"recording",
        "tabs":[{"id":"capture","label":"Capture","cards":[{"id":"video","title":"Video",
        "rows":[{"key":"Video.encoder","tier":"basic","widget":"text","label":"Encoder","help":"The encoder.",
        "switch_key":"Video.enabled"}]}]}]}]})";
    EXPECT_FALSE(layout.Parse(switched_text, error));
    EXPECT_NE(std::string::npos, error.find("switch")) << error;

    // A hidden key with no reason is a silent omission.
    const std::string unexplained = R"({"pages":[{"id":"recording","label":"Recording","icon":"recording",
        "tabs":[{"id":"capture","label":"Capture","cards":[{"id":"video","title":"Video",
        "rows":[{"key":"Video.fps","tier":"basic","widget":"number","label":"Frame rate",
        "help":"The rate the file is written at.","unit":"fps"}]}]}]}],
        "hidden":[{"key":"UI.first_run_done","reason":"Short."}]})";
    EXPECT_FALSE(layout.Parse(unexplained, error));
    EXPECT_NE(std::string::npos, error.find("reason")) << error;

    // A member nobody reads is a typo, not a feature.
    const std::string misspelled = R"({"pages":[{"id":"recording","label":"Recording","icon":"recording",
        "tabs":[{"id":"capture","label":"Capture","cards":[{"id":"video","title":"Video",
        "rows":[{"key":"Video.fps","tier":"basic","widget":"number","lable":"Frame rate",
        "help":"The rate the file is written at.","unit":"fps"}]}]}]}]})";
    EXPECT_FALSE(layout.Parse(misspelled, error));
    EXPECT_NE(std::string::npos, error.find("unknown member")) << error;

    // A card that neither names keys nor says the page builds it.
    const std::string empty_card = R"({"pages":[{"id":"settings","label":"Settings","icon":"settings",
        "tabs":[{"id":"look","label":"Appearance","cards":[{"id":"look","title":"Theme","rows":[]}]}]}]})";
    EXPECT_FALSE(layout.Parse(empty_card, error));
    EXPECT_NE(std::string::npos, error.find("source")) << error;

    // A card the page builds itself may not also name keys.
    const std::string source_with_rows = R"({"pages":[{"id":"settings","label":"Settings","icon":"settings",
        "tabs":[{"id":"look","label":"Appearance","cards":[{"id":"look","title":"Theme","source":"prefs",
        "rows":[{"key":"UI.open_on_launch","tier":"basic","widget":"toggle","label":"Open on launch",
        "help":"Opens the window when CaptureEngine starts."}]}]}]}]})";
    EXPECT_FALSE(layout.Parse(source_with_rows, error));
    EXPECT_NE(std::string::npos, error.find("names no keys")) << error;
}

// The shipped bundle stores the layout content-hashed ("layout/settings_layout.9f3c....json"), so the server finds it
// by the name's stem and never has to know the hash the packer chose.
TEST(SettingsLayoutDocument, FindsTheLayoutInThePackedBundleByItsStem) {
    const std::string text = ce::test_source::ReadFile(std::filesystem::current_path() / kLayoutPath);
    ASSERT_FALSE(text.empty()) << kLayoutPath;
    AssetBundle bundle;
    std::string error;
    ASSERT_TRUE(bundle.Parse(PackBundleForTest({{"layout/settings_layout.9f3c1a5d.json", text},
                                               {"index.html", "<!DOCTYPE html>"}}),
                             error)) << error;
    SettingsLayout layout;
    ASSERT_TRUE(LoadSettingsLayout(bundle, layout, error)) << error;
    EXPECT_GT(layout.row_count(), 200u);
    EXPECT_NE(nullptr, layout.FindRow("Video.fps"));
    ASSERT_NE(nullptr, layout.FindRow("Graphics.sharpen_contrast"));
    EXPECT_EQ("0.1", layout.FindRow("Graphics.sharpen_contrast")->step);
    ASSERT_NE(nullptr, layout.FindRow("UE5.tonemapper_sharpen"));
    EXPECT_EQ("0.01", layout.FindRow("UE5.tonemapper_sharpen")->step);
    EXPECT_NE(nullptr, layout.FindHidden("UI.first_run_done"));

    // A bundle without the document is an error with a sentence, not an empty layout the page would render blank.
    AssetBundle empty;
    ASSERT_TRUE(empty.Parse(PackBundleForTest({{"index.html", "<!DOCTYPE html>"}}), error)) << error;
    SettingsLayout missing;
    EXPECT_FALSE(LoadSettingsLayout(empty, missing, error));
    EXPECT_NE(std::string::npos, error.find("settings_layout")) << error;
    EXPECT_TRUE(missing.empty());
}

// Two copies of the layout in one bundle would let the server validate a document the page never fetches, so the
// loader refuses the ambiguity instead of taking the first entry.
TEST(SettingsLayoutDocument, RefusesTwoCopiesOfTheLayoutInOneBundle) {
    const std::string text = ce::test_source::ReadFile(std::filesystem::current_path() / kLayoutPath);
    ASSERT_FALSE(text.empty()) << kLayoutPath;
    AssetBundle bundle;
    std::string error;
    ASSERT_TRUE(bundle.Parse(PackBundleForTest({{"layout/settings_layout.11111111.json", text},
                                               {"layout/settings_layout.22222222.json", text},
                                               {"index.html", "<!DOCTYPE html>"}}),
                            error))
        << error;
    SettingsLayout layout;
    EXPECT_FALSE(LoadSettingsLayout(bundle, layout, error));
    EXPECT_NE(std::string::npos, error.find("11111111")) << error;
    EXPECT_NE(std::string::npos, error.find("22222222")) << error;
    EXPECT_TRUE(layout.empty());
}

// The page repeats the wire header's path names by hand, because a browser asset cannot include a C++ constant. This
// test keeps the two lists one list: a rename on either side fails here instead of reaching the browser as a 404 for
// a route the server no longer serves.
TEST(SettingsWireContract, ThePageSpeaksThePathsTheHeaderDeclares) {
    const std::string header = ReadRepositoryFile(kWireHeaderPath);
    ASSERT_FALSE(header.empty()) << "the wire header is missing at " << kWireHeaderPath;
    const std::string store = ReadRepositoryFile(kStorePath);
    ASSERT_FALSE(store.empty()) << "the editor's store is missing at " << kStorePath;
    const std::string importer = ReadRepositoryFile(kStoreImportPath);
    ASSERT_FALSE(importer.empty()) << "the store's import half is missing at " << kStoreImportPath;

    const std::set<std::string> declared = NamedSettingsPaths(header, "Path = \"");
    ASSERT_EQ(7u, declared.size()) << "the header declares seven settings paths";

    // Seven on both sides: the import preview is the backup card's, pick_folder is the path row's Browse button, and
    // every path the header declares is one the page asks for, so a route the editor no longer calls cannot keep
    // looking like part of the contract.
    const std::set<std::string> spoken = NamedSettingsPaths(store + importer, "api/v1/settings/");
    ASSERT_EQ(7u, spoken.size()) << "the page speaks seven settings paths";
    EXPECT_EQ(declared, spoken) << "the page and the wire header disagree about the settings paths";
}
