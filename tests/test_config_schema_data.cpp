// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The settings schema's own data, held to the loader.
//
// Whether a load reads an entry is the coverage direction's question (tests/test_config_schema_completeness.cpp);
// here the entry has to hold together by itself. The numbering of the whole is kept, so 3a-3e below are the third
// direction and 1, 2 and 4 stay with the coverage and template tests.
//
//   3. the entry's own data is consistent: an enum default is one of its values, a numeric default is inside its
//      bounds, a dependency names a key that exists, and no key is declared twice; a numeric bound is also where
//      the loader stops accepting the value, so the two cannot drift apart;
//   3e. a value reader names a key the schema actually declares.
//
// The helpers both files read are in test_config_schema_shared.h.
#include "test_config_shared.h"  // the gtest macros the tests below use travel with this header
#include "test_config_schema_shared.h"

#include <format>
#include <map>
#include <string>

#include "common/config/config_schema.h"

namespace schema = ce::config;
namespace values = ce::test::schema_values;

using namespace ce::test::schema_support;

using ce::config::SchemaEntry;
using ce::config::SchemaType;

// 3a. No key is declared twice: the merged registry would silently drop the second one.
TEST(ConfigSchemaData, NoKeyIsDeclaredTwice) {
    std::map<std::string, size_t> seen;
    std::string duplicates;
    for (const SchemaEntry& entry : AllEntries()) {
        if (++seen[Lower(Section(entry)) + "|" + Lower(Key(entry))] > 1)
            duplicates += DescribePair(Section(entry), Key(entry)) + "; ";
    }
    EXPECT_TRUE(duplicates.empty()) << duplicates;
    EXPECT_EQ(schema::SchemaEntries().size(), AllEntries().size());
}

// 3b. The entry's data holds together: an enum default is one of its values, a default parses as the type the entry
// claims, and a declared bound contains it.
TEST(ConfigSchemaData, DefaultsFitTheirTypeAndBounds) {
    std::string problems;
    for (const SchemaEntry& entry : AllEntries()) {
        const std::string id = DescribePair(Section(entry), Key(entry));
        if (Key(entry).empty() || Section(entry).empty()) {
            problems += id + " has an empty name; ";
            continue;
        }
        if (entry.type == SchemaType::kEnum) {
            if (!entry.values || entry.value_count == 0) {
                problems += id + " is an enum without values; ";
                continue;
            }
            bool found = false;
            for (size_t index = 0; index < entry.value_count && entry.default_text; ++index)
                found = found || Lower(entry.values[index]) == Lower(entry.default_text);
            if (entry.default_text && !found)
                problems += id + " default '" + entry.default_text + "' is not one of its values; ";
        } else if (entry.values != nullptr) {
            problems += id + " lists values but is not an enum; ";
        }
        if (entry.min_text || entry.max_text) {
            if (entry.min_text && entry.max_text) {
                double minimum = 0.0;
                double maximum = 0.0;
                if (!TryNumber(entry.min_text, &minimum) || !TryNumber(entry.max_text, &maximum))
                    problems += id + " has a bound that is not a number; ";
                else if (minimum > maximum)
                    problems += id + " has inverted bounds; ";
            }
            if (entry.type != SchemaType::kInt && entry.type != SchemaType::kFloatText)
                problems += id + " declares bounds but is not numeric; ";
        }
        if (!entry.default_text || *entry.default_text == '\0')
            continue;
        const std::string normalized = NormalizedText(entry, entry.default_text);
        if (entry.type == SchemaType::kBool && normalized != "true" && normalized != "false")
            problems += id + " default '" + entry.default_text + "' is not a boolean spelling; ";
        if (entry.type == SchemaType::kInt || entry.type == SchemaType::kFloatText) {
            double number = 0.0;
            if (!TryNumber(entry.default_text, &number)) {
                problems += id + " default '" + entry.default_text + "' is not a number; ";
                continue;
            }
            double minimum = 0.0;
            double maximum = 0.0;
            if (entry.min_text && TryNumber(entry.min_text, &minimum) && number < minimum)
                problems += id + " default is below '" + entry.min_text + "'; ";
            if (entry.max_text && TryNumber(entry.max_text, &maximum) && number > maximum)
                problems += id + " default is above '" + entry.max_text + "'; ";
        }
    }
    EXPECT_TRUE(problems.empty()) << problems;
}

// 3c. A declared bound is where the loader stops accepting the value. For every numeric entry the load has to agree
// with the number the schema prints beside it: a value at either bound resolves as written, and one step outside it
// is not taken as written. A loader that stops earlier than the schema makes the page refuse a value the load
// accepts; one that runs further makes the page offer a value the load discards.
TEST(ConfigSchemaData, BoundsAgreeWithTheLoader) {
    // A bounded key this comparison cannot observe, with the reason. All four reach the device only through
    // ApplyProfile, which needs a valid destination and an H.264 encoder that a bare document cannot supply, so no
    // reader in the table above ever sees them. The loop below fails when a numeric entry is neither probed nor
    // listed here, so a bound cannot slip past the test by having no reader.
    struct Unprobeable {
        const char* section;
        const char* key;
        const char* why;
    };
    constexpr Unprobeable kUnprobeableBounds[] = {
        {"Streaming", "audio_bitrate", "applied to the profile's audio bitrate"},
        {"Streaming", "b_frames", "applied to the profile's B-frame count"},
        {"Streaming", "max_fps", "applied to the profile's frame rate"},
        {"Streaming", "video_bitrate", "applied to the profile's video bitrate"},
    };
    auto isUnprobeable = [&](const std::string& section, const std::string& key) {
        for (const Unprobeable& listed : kUnprobeableBounds) {
            if (Lower(listed.section) == Lower(section) && Lower(listed.key) == Lower(key))
                return true;
        }
        return false;
    };

    // The document a bound is probed in: the entry's own section and the lines it needs to be read at all. An
    // [AppAudio.N] source is only created once it names a process, so that selector is added to ContextFor.
    auto boundDocument = [](const SchemaEntry& entry, const std::string& line) {
        std::string document = "[" + SectionForDocument(Section(entry)) + "]\n" + ContextFor(entry);
        if (Section(entry) == "AppAudio.*")
            document += "process=context.exe\n";
        return document + line;
    };

    std::string problems;
    size_t checked = 0;
    for (const SchemaEntry& entry : AllEntries()) {
        if (!entry.min_text && !entry.max_text)
            continue;
        if (entry.type != SchemaType::kInt && entry.type != SchemaType::kFloatText)
            continue;  // 3b reports a bound on an entry whose type has none
        const std::string id = DescribePair(Section(entry), Key(entry));
        const values::ValueReader* reader = values::FindReader(Section(entry), Key(entry));
        if (!reader) {
            if (!isUnprobeable(Section(entry), Key(entry)))
                problems += id + " has a bound no load can be compared against; ";
            continue;
        }
        const LoadResult baseline = Load(boundDocument(entry, ""));
        const std::string absent = NormalizedText(entry, reader->read(baseline.config));
        ++checked;
        // direction -1 probes the minimum, +1 the maximum; both bounds are legal text and have to resolve as such.
        const auto probeBound = [&](const char* boundText, int direction) {
            if (!boundText)
                return;
            const LoadResult loaded = Load(boundDocument(entry, Key(entry) + "=" + boundText + "\n"));
            const std::string resolved = NormalizedText(entry, reader->read(loaded.config));
            const std::string atBound = NormalizedText(entry, boundText);
            if (resolved != atBound)
                problems += std::format("{} at its bound '{}' resolves to '{}'; ", id, boundText, resolved);
            std::string outside;
            if (!StepOutsideBound(boundText, direction, &outside))
                return;  // 3b reports a bound that is not a number
            const LoadResult stepped = Load(boundDocument(entry, Key(entry) + "=" + outside + "\n"));
            const std::string steppedValue = NormalizedText(entry, reader->read(stepped.config));
            // One step outside is illegal text, and every loader answers that the same two ways: it keeps what an
            // absent key resolves to (the bounded readers and the hand-written checks), or it stops at the declared
            // bound itself (the smoothness buffer's floor at zero). A third answer means the envelopes differ.
            if (steppedValue != absent && steppedValue != atBound)
                problems += std::format("{} accepts '{}' outside its bound '{}' as '{}'; ", id, outside, boundText,
                                        steppedValue);
        };
        probeBound(entry.min_text, -1);
        probeBound(entry.max_text, 1);
    }

    // A listed key has to be a real bounded key no reader can see, so the table cannot silence a new bound.
    for (const Unprobeable& listed : kUnprobeableBounds) {
        const std::string id = DescribePair(listed.section, listed.key);
        const SchemaEntry* entry = Find(listed.section, listed.key);
        if (!entry)
            problems += id + " is listed as unprobeable but is not in the schema; ";
        else if (!entry->min_text && !entry->max_text)
            problems += id + " is listed as unprobeable but carries no bound; ";
        if (values::FindReader(listed.section, listed.key))
            problems += id + " is listed as unprobeable but a reader can see it; ";
    }
    EXPECT_GE(checked, 40u) << "the schema lost its numeric bounds";
    EXPECT_TRUE(problems.empty()) << problems;
}

// 3d. A condition names a key the schema declares.
TEST(ConfigSchemaData, DependenciesNameAnExistingKey) {
    std::string problems;
    for (const SchemaEntry& entry : AllEntries()) {
        if (!entry.depends_on.key)
            continue;
        const std::string id = DescribePair(Section(entry), Key(entry));
        // The condition names the key as "Section.key", the way a page reads it.
        const std::string reference = entry.depends_on.key;
        const size_t dot = reference.find('.');
        const SchemaEntry* target = dot == std::string::npos
                                        ? Find(Section(entry), reference)
                                        : Find(reference.substr(0, dot), reference.substr(dot + 1));
        if (!target)
            problems += std::format("{} depends on unknown '{}'; ", id, reference);
        else if (entry.depends_on.value_count == 0 || !entry.depends_on.values)
            problems += std::format("{} depends on '{}' without a value; ", id, reference);
    }
    EXPECT_TRUE(problems.empty()) << problems;
}

// 3e. A value reader names a key the schema declares: a reader for a key that no longer exists would silently stop
// covering anything.
TEST(ConfigSchemaData, EveryValueReaderNamesASchemaKey) {
    std::string problems;
    for (const values::ValueReader& reader : values::Readers()) {
        if (!Find(reader.section, reader.key))
            problems += DescribePair(reader.section, reader.key) + "; ";
    }
    EXPECT_TRUE(problems.empty()) << "value readers without a schema entry: " << problems;
    EXPECT_GE(values::Readers().size(), 300u);
}

// Canonical enum values exclude duplicate loader aliases so UI pickers only show distinct choices.
TEST(ConfigSchemaData, CanonicalEnumsExcludeDuplicateAliases) {
    const auto valuesOf = [](const char* section, const char* key) {
        std::vector<std::string> out;
        const SchemaEntry* entry = Find(section, key);
        if (entry && entry->values) {
            for (size_t i = 0; i < entry->value_count; ++i)
                out.emplace_back(entry->values[i]);
        }
        return out;
    };
    EXPECT_EQ(valuesOf("Capture", "auto_fullscreen_capture"),
              (std::vector<std::string>{"dxgi_dup", "wgc_window"}));
    EXPECT_EQ(valuesOf("FpsLimiter", "capture_sync_limiter_mode"),
              (std::vector<std::string>{"auto", "basic", "reflex"}));
    EXPECT_EQ(valuesOf("FpsLimiter", "general_limiter_mode"),
              (std::vector<std::string>{"auto", "basic", "reflex"}));
}
