// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The settings schema held to the loader and to the shipped template.
//
// The loader is the only authority on which keys exist and what they resolve to when a file omits them: it is the
// code that reads config.ini. These tests therefore compare the schema against real loads rather than against a
// second list, so a key that is added to a loader, renamed, or given a different fallback cannot leave the schema
// claiming something the product does not do. The directions keep the numbering of the whole: 1 and 2 are below,
// 3a-3e are tests/test_config_schema_data.cpp, and 4 is the template at the end of this file.
//
//   1. every section/key pair a load looks at resolves to a schema entry, and every entry is read by some load path
//      (an entry nothing reads is dead and has to go);
//   2. an entry's default text resolves to the value an absent key resolves to, so a page that writes the default
//      back changes nothing;
//   4. every key of the shipped template resolves to an entry, and an active template line states the schema default
//      unless the fresh profile deliberately differs (the table in that test says where and why).
//
// The helpers both files read are in test_config_schema_shared.h.
#include "test_config_schema_shared.h"
#include "test_config_shared.h"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/config/config_diagnostics.h"
#include "common/config/config_ini_reader.h"
#include "common/config/config_schema.h"
#include "common/config/config_schema_internal.h"
#include "common/config/config_unknown_keys.h"

using namespace ce::test::schema_support;

namespace {

namespace text = ce::config_text;

// What one load looked at, as "section|key" in the schema's own spelling: the tracker folds names the way a lookup
// does, so a pair recorded under a family member or an older section name counts for the section the schema declares.
std::set<std::string> ReadPairSpellings(const ConfigLookupTracker& notes) {
    std::set<std::string> read;
    for (const auto& [section, key] : notes.NotedPairs()) {
        const std::string sectionText = text::WideToCodePage(section, CP_UTF8);
        const std::string keyText = Lower(text::WideToCodePage(key, CP_UTF8));
        read.insert(Lower(CanonicalSection(sectionText)) + "|" + keyText);
        read.insert(Lower(FamilySection(sectionText)) + "|" + keyText);
    }
    return read;
}

std::string DescribeDiagnostics(const ConfigDiagnostics& diagnostics) {
    std::string description;
    for (const ConfigDiagnostic& entry : diagnostics.entries) {
        description += std::to_string(static_cast<int>(entry.kind));
        description += "|" + entry.section + "|" + entry.key + "|" + entry.message + "\n";
    }
    return description;
}

std::string SampleValue(const SchemaEntry& entry) {
    if (entry.default_text && *entry.default_text != '\0')
        return entry.default_text;
    switch (entry.type) {
        case SchemaType::kBool: return "true";
        case SchemaType::kInt:
        case SchemaType::kFloatText: return "1";
        default: return "value";
    }
}

// A document that mentions every key and every legacy spelling of the schema, so a load has to look at all of them.
// A gated group needs its own enabling key: [Streaming] reads its fields only while it is on, and a numbered audio
// source is only read when its enabled key carries a value at all.
std::string CoverageDocument() {
    std::map<std::string, std::vector<std::string>> blocks;
    std::vector<std::string> order;
    auto blockFor = [&](const std::string& section) -> std::vector<std::string>& {
        if (blocks.find(section) == blocks.end())
            order.push_back(section);
        return blocks[section];
    };
    size_t profile = 0;
    for (const SchemaEntry& entry : AllEntries()) {
        const std::string schemaSection = Section(entry);
        if (schemaSection == "Profile.*") {
            // One profile per key: several of these keys answer only when another one is absent (dll_injection
            // before injection_mode before injection), so a single section could not read them all.
            std::vector<std::string>& block = blockFor("Profile.Coverage" + std::to_string(++profile));
            block.push_back("process=coverage" + std::to_string(profile) + ".exe");
            // The profile-local audio keys are only read once the profile configures audio at all.
            if (StartsWith(Key(entry), "audio_") && Key(entry) != "audio_enabled")
                block.push_back("audio_enabled=true");
            block.push_back(Key(entry) + "=" + SampleValue(entry));
            continue;
        }
        const bool gated = schemaSection == "Streaming" || (!schemaSection.empty() && schemaSection.back() == '*');
        std::vector<std::string>& block = blockFor(SectionForDocument(schemaSection));
        if (gated && Key(entry) == "enabled")
            continue;  // the enabling line below already carries a value
        if (gated && block.empty())
            block.push_back("enabled=true");
        block.push_back(Key(entry) + "=" + SampleValue(entry));
        for (size_t index = 0; index < entry.alias_count; ++index) {
            // The legacy spelling is written in the section the loader reads it from, not the canonical one.
            const AliasPair alias = SplitAlias(entry, entry.aliases[index]);
            blockFor(alias.section).push_back(alias.key + "=" + SampleValue(entry));
        }
    }
    std::string document;
    for (const std::string& section : order) {
        document += "[" + section + "]\n";
        for (const std::string& line : blocks[section])
            document += line + "\n";
    }
    return document;
}

// A commented template line documents an optional setting (";key=value", ";[Section]"); every other comment is
// prose, including the CVar examples, which are not config.ini settings at all.
bool IsCommentedSettingLine(const std::string& trimmed) {
    if (trimmed.size() < 2 || trimmed[0] != ';')
        return false;
    if (trimmed[1] == '[')
        return true;
    const std::string body = trimmed.substr(1);
    const size_t equals = body.find('=');
    if (equals == std::string::npos || equals == 0)
        return false;
    const char first = body[0];
    if (std::isalpha(static_cast<unsigned char>(first)) == 0 && first != '_')
        return false;
    for (size_t index = 1; index < equals; ++index) {
        const char ch = body[index];
        const bool allowed = std::isalnum(static_cast<unsigned char>(ch)) != 0 || ch == '_' || ch == '.' || ch == '-';
        if (!allowed)
            return false;
    }
    return true;
}

std::string UncommentedTemplate(const std::string& templateText) {
    std::string result;
    size_t begin = 0;
    while (begin <= templateText.size()) {
        const size_t end = templateText.find('\n', begin);
        std::string line = templateText.substr(begin, end == std::string::npos ? std::string::npos : end - begin);
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        result += (IsCommentedSettingLine(Trimmed(line)) ? Trimmed(line).substr(1) : line) + "\n";
        if (end == std::string::npos)
            break;
        begin = end + 1;
    }
    return result;
}

}  // namespace

// 1a. Every pair a real load looks at is in the schema. The shipped template is the broadest document the product
// itself writes, so a load of it - active, and with every example uncommented - has to stay inside the schema.
TEST(ConfigSchemaCompleteness, EveryKeyALoadLooksAtIsInTheSchema) {
    const std::string templateText = ReadTextFile(DefaultTemplatePath());
    ASSERT_FALSE(templateText.empty());
    const std::vector<std::string> documents{templateText, UncommentedTemplate(templateText)};

    for (const std::string& document : documents) {
        for (const char* process : {"", "game.exe", "My Game"}) {
            const LoadResult loaded = Load(document, process);
            std::string unresolved;
            size_t noted = 0;
            for (const auto& [section, key] : loaded.notes.NotedPairs()) {
                ++noted;
                const std::string sectionText = text::WideToCodePage(section, CP_UTF8);
                const std::string keyText = text::WideToCodePage(key, CP_UTF8);
                if (!Find(sectionText, keyText))
                    unresolved += DescribePair(sectionText, keyText) + "; ";
            }
            EXPECT_GT(noted, 150u) << "the load looked at too few keys to be a coverage check";
            EXPECT_TRUE(unresolved.empty()) << "process '" << process << "' noted keys the schema does not know: "
                                            << unresolved;
        }
    }
}

// 1b. Every entry is read by some load path. The document is generated from the schema itself: every key and every
// legacy spelling in the section that reads it, with the enabling keys the gated groups need. An entry nothing
// reads is dead and has to be removed.
TEST(ConfigSchemaCompleteness, EveryEntryIsReadBySomeLoadPath) {
    const LoadResult loaded = Load(CoverageDocument());
    const std::set<std::string> read = ReadPairSpellings(loaded.notes);
    std::string unread;
    for (const SchemaEntry& entry : AllEntries()) {
        const auto readSpelling = [&read](std::string_view section, std::string_view key) {
            return read.count(Lower(CanonicalSection(section)) + "|" + Lower(std::string(key))) != 0;
        };
        if (readSpelling(Section(entry), Key(entry)))
            continue;
        // A line-oriented pass accepts its key in any section instead of noting a pair.
        if (loaded.notes.KnowsAnySection(CanonicalConfigName(text::CodePageToWide(Key(entry), GetACP()))))
            continue;
        bool viaAlias = false;
        for (size_t index = 0; index < entry.alias_count && !viaAlias; ++index) {
            const AliasPair alias = SplitAlias(entry, entry.aliases[index]);
            viaAlias = readSpelling(alias.section, alias.key);
        }
        if (!viaAlias)
            unread += DescribePair(Section(entry), Key(entry)) + "; ";
    }
    EXPECT_TRUE(unread.empty()) << "no load path reads: " << unread;
}

// 2. A default is the value an absent key resolves to. The two loads differ only by the one line that writes the
// schema default back, so everything the loaded configuration exposes - and every warning about the value - has to
// stay identical.
TEST(ConfigSchemaCompleteness, EveryDefaultIsWhatAnAbsentKeyResolvesTo) {
    std::string failures;
    size_t checked = 0;
    for (const SchemaEntry& entry : AllEntries()) {
        if (!entry.default_text)
            continue;  // the default follows another key or the section number
        const std::string baselineDocument =
            "[" + SectionForDocument(Section(entry)) + "]\n" + ContextFor(entry);
        const std::string probeDocument = baselineDocument + Key(entry) + "=" + entry.default_text + "\n";
        const LoadResult baseline = Load(baselineDocument);
        const LoadResult probe = Load(probeDocument);
        ++checked;
        if (baseline.dump != probe.dump) {
            failures += DescribePair(Section(entry), Key(entry)) + " default '" + entry.default_text +
                        "' changes a value; ";
        }
        if (DescribeDiagnostics(baseline.diagnostics) != DescribeDiagnostics(probe.diagnostics)) {
            failures += DescribePair(Section(entry), Key(entry)) + " default '" + entry.default_text +
                        "' is reported as a problem; ";
        }
    }
    EXPECT_GE(checked, 300u) << "the schema lost its defaults";
    EXPECT_TRUE(failures.empty()) << failures;
}

// 4. The shipped template is what a fresh install runs with. Every key line in it - active or commented - is a key
// the schema knows, and an active line states the schema default unless the fresh profile deliberately differs.
TEST(ConfigSchemaCompleteness, SettingsOnlyTheGamesDllReadsSaySo) {
    // The settings page grays these out in a profile without injection, so a flag on a key that works without the DLL
    // would take a working setting away, and a missing one leaves a row that does nothing.
    const auto needs_injection = [](const char* section, const char* key) {
        const ce::config::SchemaEntry* entry = ce::config::FindSchemaEntry(section, key);
        EXPECT_NE(entry, nullptr) << section << "." << key;
        return entry && (entry->flags & ce::config::kNeedsInjection) != 0;
    };
    EXPECT_TRUE(needs_injection("Overlay", "position"));
    EXPECT_TRUE(needs_injection("FpsLimiter", "general_fps"));
    EXPECT_TRUE(needs_injection("Graphics", "vsync_mode"));
    EXPECT_TRUE(needs_injection("ThirdParty", "reshade_dll_path"));
    EXPECT_TRUE(needs_injection("Benchmark", "duration_seconds"));
    EXPECT_FALSE(needs_injection("Video", "encoder"));
    EXPECT_FALSE(needs_injection("DesktopOverlay", "enabled"));
    EXPECT_FALSE(needs_injection("FaceCamera", "enabled"));
    EXPECT_FALSE(needs_injection("Performance", "process_priority"));
    EXPECT_NE(ce::config::DescribeSchemaJson().find("\"needs_injection\""), std::string::npos);
}

// A reset goes back to what a new settings file holds, which the template spells out where it differs from what a
// missing key means.
TEST(ConfigSchemaInitial, TheSchemaNamesWhatANewFileHoldsWhereItDiffers) {
    const std::vector<ce::config_text::IniStoredValue> fresh = DefaultConfigValues();
    ASSERT_FALSE(fresh.empty()) << "the embedded template must be readable";
    const std::string described = ce::config::DescribeSchemaJson(fresh);
    const auto entry = [&described](const std::string& section, const std::string& key) {
        const size_t begin = described.find("{\"section\":\"" + section + "\",\"key\":\"" + key + "\"");
        EXPECT_NE(begin, std::string::npos) << section << '.' << key;
        return begin == std::string::npos ? std::string() : described.substr(begin, described.find('}', begin) - begin);
    };
    EXPECT_NE(entry("Output", "output_dir").find("\"initial\":\"%VIDEOS%"), std::string::npos)
        << entry("Output", "output_dir");
    EXPECT_NE(entry("DesktopOverlay", "mode").find("\"initial\":\"2\""), std::string::npos);
    EXPECT_EQ(entry("DesktopOverlay", "pad").find("\"initial\""), std::string::npos) << "equal to the default";
    EXPECT_EQ(ce::config::DescribeSchemaJson().find("\"initial\""), std::string::npos);
}

TEST(ConfigSchemaCompleteness, TheShippedTemplateAgreesWithTheSchema) {
    // The fresh profile is not the parser's fallback list: where these differ, config.ini says so on purpose and the
    // reason is the one a user reads on a fresh install. A new divergence has to be added here knowingly.
    struct Exception {
        const char* section;
        const char* key;
        const char* why;
    };
    constexpr Exception kFreshProfileChoices[] = {
        {"Output", "output_dir", "the fresh profile records into the user's Videos folder"},
        {"Output", "screenshot_dir", "the fresh profile keeps screenshots beside the recordings"},
        {"Benchmark", "output_dir", "the fresh profile records benchmarks into Documents"},
        {"Video", "bitrate", "the fresh profile records at 125 Mbps"},
        {"Video", "max_bitrate", "the fresh profile allows 200 Mbps peaks"},
        {"Video", "color_range", "the fresh profile records limited range"},
        {"VideoScaling", "output_resolution", "the fresh profile scales to 1080p"},
        {"VideoScaling", "quality", "the fresh profile scales with the best filter"},
        {"Hotkeys", "start_stop", "the fresh profile binds CTRL+9"},
        {"Hotkeys", "toggle_overlay", "the fresh profile binds CTRL+8"},
        {"Hotkeys", "screenshot", "the fresh profile binds CTRL+0"},
        {"Hotkeys", "audio_only", "the fresh profile binds CTRL+Minus"},
        {"DesktopOverlay", "enabled", "the fresh profile shows the desktop indicator"},
        {"DesktopOverlay", "size", "the fresh indicator dot is 20 px"},
        {"DesktopOverlay", "mode", "the fresh profile is warning-only"},
        {"FpsLimiter", "capture_sync_multiplier", "the fresh profile paces at twice the capture rate"},
        {"FpsLimiter", "general_fps", "the fresh profile limits to 60 fps"},
    };
    auto isFreshProfileChoice = [&](const std::string& section, const std::string& key) {
        for (const Exception& exception : kFreshProfileChoices) {
            if (Lower(exception.section) == Lower(section) && Lower(exception.key) == Lower(key))
                return true;
        }
        return false;
    };

    const std::string templateText = ReadTextFile(DefaultTemplatePath());
    ASSERT_FALSE(templateText.empty());

    std::string section;
    std::string problems;
    size_t activeValues = 0;
    size_t checkedLines = 0;
    size_t begin = 0;
    while (begin <= templateText.size()) {
        const size_t end = templateText.find('\n', begin);
        std::string line = templateText.substr(begin, end == std::string::npos ? std::string::npos : end - begin);
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        begin = end == std::string::npos ? templateText.size() + 1 : end + 1;

        const std::string trimmed = Trimmed(line);
        if (trimmed.empty())
            continue;
        const bool commented = trimmed[0] == ';';
        if (commented && !IsCommentedSettingLine(trimmed))
            continue;
        const std::string body = commented ? Trimmed(trimmed.substr(1)) : trimmed;
        if (body.empty())
            continue;
        if (body[0] == '[') {
            const size_t close = body.find(']');
            section = close == std::string::npos ? body.substr(1) : body.substr(1, close - 1);
            continue;
        }
        const size_t equals = body.find('=');
        if (equals == std::string::npos)
            continue;
        const std::string key = Trimmed(body.substr(0, equals));
        const std::string value = Trimmed(body.substr(equals + 1));
        const SchemaEntry* entry = Find(section, key);
        if (!entry) {
            problems += DescribePair(section, key) + " is not in the schema; ";
            continue;
        }
        ++checkedLines;
        // A profile section's values are examples of use, never a statement about a default.
        if (commented || isFreshProfileChoice(section, key) || Lower(FamilySection(section)) == "profile.*")
            continue;
        ++activeValues;
        const std::string defaultValue = entry->default_text ? entry->default_text : "";
        if (NormalizedText(*entry, value) != NormalizedText(*entry, defaultValue))
            problems += std::format("{} says '{}' but the default is '{}'; ", DescribePair(section, key), value,
                                    defaultValue);
    }
    EXPECT_GT(checkedLines, 250u) << "the template was not parsed";
    EXPECT_GT(activeValues, 150u) << "the active template values were not compared";
    EXPECT_TRUE(problems.empty()) << problems;
}
