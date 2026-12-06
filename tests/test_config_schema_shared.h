#pragma once

// The schema drift tests' shared helpers: the registry as the area builders produce it, the fold from a name a load
// recorded to the section the schema declares, and the load plus value comparison a default is judged with.
//
// tests/test_config_schema_completeness.cpp and tests/test_config_schema_data.cpp both read them, so they live here
// beside test_config_schema_values.h, which holds the other test-wide table. Every function is inline: both
// translation units of the test binary include this header.

#include "test_config_schema_values.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

#include "common/config/config.h"
#include "common/config/config_diagnostics.h"
#include "common/config/config_ini_reader.h"
#include "common/config/config_schema.h"
#include "common/config/config_schema_internal.h"
#include "common/config/config_unknown_keys.h"

namespace ce::test::schema_support {

namespace text = ce::config_text;
namespace schema_detail = ce::config::detail;
namespace values = ce::test::schema_values;

using ce::config::SchemaEntry;
using ce::config::SchemaType;

inline std::string Lower(std::string value) {
    for (char& ch : value) {
        if (ch >= 'A' && ch <= 'Z')
            ch = static_cast<char>(ch - 'A' + 'a');
    }
    return value;
}

inline std::string Trimmed(std::string value) {
    const size_t first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos)
        return {};
    const size_t last = value.find_last_not_of(" \t\r\n");
    return value.substr(first, last - first + 1);
}

inline bool StartsWith(std::string_view value, std::string_view prefix) {
    return value.size() >= prefix.size() && value.compare(0, prefix.size(), prefix) == 0;
}

inline bool IsDigits(std::string_view value) {
    if (value.empty())
        return false;
    for (const char ch : value) {
        if (ch < '0' || ch > '9')
            return false;
    }
    return true;
}

inline std::string Section(const SchemaEntry& entry) {
    return entry.section ? entry.section : "";
}

inline std::string Key(const SchemaEntry& entry) {
    return entry.key ? entry.key : "";
}

inline std::string DescribePair(std::string_view section, std::string_view key) {
    return "[" + std::string(section) + "] " + std::string(key);
}

// Every entry exactly as the area builders produce it, duplicates included: the merged registry sorts and
// de-duplicates, so only this view can prove that no key is declared twice.
inline const std::vector<SchemaEntry>& AllEntries() {
    static const std::vector<SchemaEntry> entries = [] {
        std::vector<SchemaEntry> all;
        for (const std::vector<SchemaEntry>& part :
             {schema_detail::BuildCaptureSchema(), schema_detail::BuildOutputSchema(),
              schema_detail::BuildOverlaySchema(), schema_detail::BuildTweaksSchema(),
              schema_detail::BuildAudioSchema(), schema_detail::BuildAppSchema()}) {
            all.insert(all.end(), part.begin(), part.end());
        }
        return all;
    }();
    return entries;
}

// A numbered audio member the loader reads. [SystemAudio.N], [Microphone.N], [AppAudio.N] and the legacy [Audio.N]
// are looped 1..kMaxAudioSections (config_load_audio.cpp) in the spelling "%d" writes, so a section past that number,
// or one padded with a leading zero the loader never formats, is one no load path reads - a pair the unknown-key pass
// warns about. Folding such a name onto the family would let a template line name a member the loader never reads
// while this suite calls it covered.
inline bool IsAudioMember(std::string_view suffix) {
    if (!IsDigits(suffix))
        return false;
    if (suffix.size() > 1 && suffix.front() == '0')
        return false;
    int number = 0;
    for (const char digit : suffix) {
        number = number * 10 + (digit - '0');
        if (number > kMaxAudioSections)
            return false;
    }
    return number >= 1;
}

// The section the loader really reads for a name: a member it reads becomes the family the schema declares. A member
// it does not read keeps its own name, so the pair stays unresolved and the unknown-key pass and this suite agree.
inline std::string FamilySection(std::string_view section) {
    const std::string lowered = Lower(std::string(section));
    if (StartsWith(lowered, "profile.") || StartsWith(lowered, "app."))
        return "Profile.*";
    for (const char* family : {"SystemAudio", "Microphone", "AppAudio"}) {
        const std::string prefix = Lower(std::string(family) + ".");
        if (StartsWith(lowered, prefix) && IsAudioMember(std::string_view(lowered).substr(prefix.size())))
            return std::string(family) + ".*";
    }
    // [Audio.N] is the legacy spelling of [SystemAudio.N].
    if (StartsWith(lowered, "audio.") && IsAudioMember(std::string_view(lowered).substr(6)))
        return "SystemAudio.*";
    return std::string(section);
}

inline std::string CanonicalSection(std::string_view section) {
    const std::string family = FamilySection(section);
    if (family != section)
        return family;
    // [Audio] is the legacy section of the single [SystemAudio] source.
    if (Lower(std::string(section)) == "audio")
        return "SystemAudio";
    return std::string(section);
}

// The base name a family member, its legacy spelling and the family itself share: "Audio.1", "SystemAudio.2" and
// "SystemAudio.*" all name the one system audio source, so a profile override written for one is read for the family.
inline std::string FamilyBase(std::string_view section) {
    std::string canonical = CanonicalSection(section);
    if (canonical.size() > 2 && canonical.compare(canonical.size() - 2, 2, ".*") == 0)
        canonical.resize(canonical.size() - 2);
    return canonical;
}

// An alias is a bare key of the entry's own section, or "Section.key" for the older location of the value.
struct AliasPair {
    std::string section;
    std::string key;
};

inline AliasPair SplitAlias(const SchemaEntry& entry, const char* alias) {
    const std::string spelling = alias ? alias : "";
    const size_t dot = spelling.find('.');
    if (dot == std::string::npos)
        return {Section(entry), spelling};
    return {spelling.substr(0, dot), spelling.substr(dot + 1)};
}

// True when a profile key - "Audio.1.enabled" or a bare "enabled" - names a location the loader reads `entry` from:
// a numbered or legacy member stands for the family the schema declares, and a bare key stands on its own.
inline bool MatchesSetting(const SchemaEntry& entry, const std::string& prefix, bool qualified,
                           const std::string& setting) {
    const bool sectionMatches = !qualified || Lower(FamilyBase(Section(entry))) == Lower(FamilyBase(prefix));
    if (sectionMatches && setting == Lower(Key(entry)))
        return true;
    for (size_t index = 0; index < entry.alias_count; ++index) {
        const AliasPair alias = SplitAlias(entry, entry.aliases[index]);
        if (setting != Lower(alias.key))
            continue;
        if (!qualified || Lower(FamilyBase(alias.section)) == Lower(FamilyBase(prefix)))
            return true;
    }
    return false;
}

inline const SchemaEntry* Find(std::string_view rawSection, std::string_view rawKey) {
    const std::string section = Lower(CanonicalSection(rawSection));
    const std::string key = Lower(std::string(rawKey));
    for (const SchemaEntry& entry : AllEntries()) {
        if (Lower(Section(entry)) == section && Lower(Key(entry)) == key)
            return &entry;
    }
    for (const SchemaEntry& entry : AllEntries()) {
        for (size_t index = 0; index < entry.alias_count; ++index) {
            const AliasPair alias = SplitAlias(entry, entry.aliases[index]);
            if (Lower(alias.section) == section && Lower(alias.key) == key)
                return &entry;
        }
    }
    // A profile section accepts every spelling the loader reads a global setting from, qualified or bare.
    if (section == "profile.*") {
        const size_t dot = key.rfind('.');
        const bool qualified = dot != std::string::npos;
        const std::string prefix = qualified ? key.substr(0, dot) : std::string();
        const std::string setting = qualified ? key.substr(dot + 1) : key;
        for (const SchemaEntry& entry : AllEntries()) {
            if (Lower(Section(entry)) == "profile.*")
                continue;
            if (MatchesSetting(entry, prefix, qualified, setting))
                return &entry;
        }
    }
    return nullptr;
}

// ---- Loading ----

struct LoadResult {
    AppConfig config;
    ConfigDiagnostics diagnostics;
    ConfigLookupTracker notes;
    std::string dump;
};

inline LoadResult Load(const std::string& document, const char* process = "") {
    LoadResult result;
    const text::IniDocument parsed = text::ParseUtf8Ini(document);
    result.diagnostics.noted = &result.notes;
    LoadConfigFromDocument(parsed, result.config, process, &result.diagnostics);
    // The record is complete; the pointer must not outlive the load that filled it.
    result.diagnostics.noted = nullptr;
    result.dump = values::Dump(result.config);
    return result;
}

inline std::string SectionForDocument(const std::string& schemaSection) {
    if (schemaSection == "SystemAudio.*")
        return "SystemAudio.1";
    if (schemaSection == "Microphone.*")
        return "Microphone.1";
    if (schemaSection == "AppAudio.*")
        return "AppAudio.1";
    if (schemaSection == "Profile.*")
        return "Profile.Coverage";
    return schemaSection;
}

// The lines a key needs before it is read at all: a gated group's enabling key, and a profile's process selector
// plus the profile-local audio switch for the keys that are only read once audio is configured.
inline std::string ContextFor(const SchemaEntry& entry) {
    const std::string section = Section(entry);
    const std::string key = Key(entry);
    if (key == "enabled")
        return {};  // the enabling key itself: the comparison has to leave it alone
    if (section == "Streaming")
        return "enabled=true\n";
    if (section == "Profile.*") {
        if (key == "process")
            return {};
        if (StartsWith(key, "audio_") && key != "audio_enabled")
            return "process=test.exe\naudio_enabled=true\n";
        return "process=test.exe\n";
    }
    if (!section.empty() && section.back() == '*')
        return "enabled=true\n";
    return {};
}

// ---- Value comparison ----

inline bool TryNumber(const std::string& raw, double* out) {
    std::string prepared = Trimmed(raw);
    for (char& ch : prepared) {
        if (ch == ',')
            ch = '.';
    }
    if (prepared.empty())
        return false;
    char* end = nullptr;
    const double parsed = std::strtod(prepared.c_str(), &end);
    if (end == nullptr || *end != '\0')
        return false;
    *out = parsed;
    return true;
}

// The text two spellings of one value compare as: a boolean folds its synonyms, a number compares as a number, and
// everything else ignores case and surrounding blanks.
inline std::string NormalizedText(const SchemaEntry& entry, const std::string& value) {
    const std::string lowered = Lower(Trimmed(value));
    switch (entry.type) {
        case SchemaType::kBool:
            if (lowered == "true" || lowered == "1" || lowered == "yes" || lowered == "on")
                return "true";
            if (lowered == "false" || lowered == "0" || lowered == "no" || lowered == "off")
                return "false";
            return lowered;
        case SchemaType::kInt:
        case SchemaType::kFloatText: {
            double number = 0.0;
            if (!TryNumber(value, &number))
                return lowered;
            char written[64] = {};
            std::snprintf(written, sizeof(written), "%.3f", number);
            return written;
        }
        default: return lowered;
    }
}

// The text one step outside a bound: a value the schema prints as illegal. A whole step keeps an integer entry on
// integers and lands outside every float bound the schema declares.
inline bool StepOutsideBound(const char* boundText, int direction, std::string* out) {
    double bound = 0.0;
    if (!TryNumber(boundText, &bound))
        return false;
    char written[64] = {};
    std::snprintf(written, sizeof(written), "%g", bound + (direction < 0 ? -1.0 : 1.0));
    *out = written;
    return true;
}

}  // namespace ce::test::schema_support
