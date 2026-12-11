// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The settings schema: the semantics of every config.ini key, owned by the runtime (DR-5 / DR-31).
//
// The schema describes what a key *means* - its type, its default, its bounds, whether it can be overridden per
// profile, whether it may be edited while a recording runs. It deliberately says nothing about wording, grouping,
// order or widgets: placement belongs to the web UI (frontend/webui/assets/layout/settings_layout.json), so a
// page tweak never touches cengine.dll and `ce_settings_describe` (public ABI) never becomes a layout contract.
//
// One copy of every default: `config_defaults.h` holds the constexpr values the loaders and the schema share, and
// a schema entry's `default_text` is the exact text config.ini holds for that default. tests/
// test_config_schema_completeness.cpp fails when the two drift (an empty config must load every value equal to its
// schema default), so neither side can move alone.

#include "common/config/config_ini_reader.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace ce::config {

// The storage shape of a key. `kFloatText` is a decimal number the loader parses as a double (a slider); `kPath`
// and `kHotkey` are validated strings; `kList` is a comma- or space-separated list the UI edits as chips.
enum class SchemaType : uint8_t { kBool, kInt, kFloatText, kString, kEnum, kPath, kHotkey, kList };

// What the loader does with a key, for the UI and the apply policy. Bits, so a key can carry several.
enum SchemaFlags : uint32_t {
    kProfileOverridable = 1u << 0,  // may be overridden in an [Profile.<name>] section
    kAntiCheatSensitive = 1u << 1,  // changes hooking or injection behaviour: the UI warns before applying
    kSecret = 1u << 2,              // never exported and never logged (stream key, webhook token)
    kAppliesLive = 1u << 3,         // takes effect without restarting a recording
    kRequiresAppRestart = 1u << 4,  // applied when the tray process starts again
    kRequiresGameRestart = 1u << 5, // applied to the next hooked process
    kNeedsInjection = 1u << 6,      // read by the DLL in the game: without it the setting does nothing
};

// The key a row only applies while another key has one of `values` ("Overlay.enabled" in {"true"}).
struct SchemaDependsOn {
    const char* key = nullptr;
    const char* const* values = nullptr;
    size_t value_count = 0;
};

// One settings key. All text is UTF-8 and static (process lifetime), so an entry can be copied by value.
struct SchemaEntry {
    const char* section = nullptr;     // "Overlay"; "" is the global section
    const char* key = nullptr;         // "position"
    SchemaType type = SchemaType::kString;
    const char* default_text = nullptr;  // the text config.ini holds when the key is absent
    const char* min_text = nullptr;      // kInt/kFloatText bounds as text; nullptr = none
    const char* max_text = nullptr;
    const char* const* values = nullptr;  // kEnum: the accepted values, in UI order
    size_t value_count = 0;
    const char* const* aliases = nullptr;  // legacy spellings the loader still reads
    size_t alias_count = 0;
    SchemaDependsOn depends_on;
    uint32_t flags = 0;
};

// Every key the schema knows, sorted by (section, key). Built once; the vector lives for the process lifetime.
const std::vector<SchemaEntry>& SchemaEntries();

// nullptr when the schema does not know the pair. Section and key compare case-insensitively, the way a loader
// lookup does.
const SchemaEntry* FindSchemaEntry(std::string_view section, std::string_view key);

// True for a section the loader expands into a family, in both shapes one has: the name the schema declares with an
// asterisk in place of the member ("Profile.*", "SystemAudio.*"), and one real member section ("Profile.hots", the
// legacy "App.hots", "SystemAudio.3", "Microphone.1", the legacy "Audio.2", the compatibility "AppAudio.7"). A named
// family takes any non-empty label, a numbered one only digits, so "Profile" alone, "SystemAudioX.1" and
// "Microphone.foo" are none of them. The schema names the family, not every member.
bool IsSchemaSectionPattern(std::string_view section);

// The schema as the JSON array ce_settings_describe writes; exposed so the C API and the tests share one writer.
// `default` is what a missing key means. `initial` is written beside it where a new config.ini carries another text
// (DefaultConfigValues), because that is the value a person calls the default and the one a reset goes back to.
std::string DescribeSchemaJson(const std::vector<ce::config_text::IniStoredValue>& initial = {});

}  // namespace ce::config
