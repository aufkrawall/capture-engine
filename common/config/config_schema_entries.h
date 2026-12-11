// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The shorthand the schema's area builders are written in.
//
// A SchemaEntry has twelve fields and most keys use four of them; writing every entry as one aggregate
// initializer would make a missing field shift the rest into the wrong slots silently. Each shape
// therefore names the fields it has, so an entry reads as the fact it states.
//
// Conventions the builders follow:
//   - `default_text` is the exact text config_defaults.h holds, and the text the loader normalizes to.
//     A key whose default is derived from another key or from its section number carries none.
//   - An alias is a legacy spelling the loader still reads: a bare key in the same section, or
//     "Section.key" when the loader reads the older location of the same value.
//   - `values` lists a closed vocabulary a page can offer as choices: a set the config layer validates,
//     or one the product documents exhaustively (the container names, the rate-control modes). A key whose
//     text is genuinely open - a path, an encoder name, an option list, an arbitrary WxH resolution, a
//     vendor-SDK knob whose accepted values move with the driver - is kString and has none.
//   - kProfileOverridable is the default because the loader honours a profile override for every key it
//     reads through ConfigReader. The line-oriented compatibility lists and the [Profile.*] family itself
//     are the exceptions and pass `kGlobalOnly`.
//   - kAppliesLive marks a key a config reload applies to something that keeps running (the overlay, the
//     desktop indicator, the limiter, the graphics/DLSS/UE5 publication, the sensor service, logging).
//     kRequiresGameRestart marks a key only a newly hooked process reads; kRequiresAppRestart one the
//     runtime or the window reads when it starts. Everything else takes effect with the next use - the
//     next recording, the next capture start - and carries neither bit.

#include "common/config/config_schema.h"

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <string_view>

namespace ce::config::detail {

// No override, no live effect: a line-oriented compatibility list, or a family's own key.
inline constexpr uint32_t kGlobalOnly = 0;

namespace entry_detail {

// The sections only the DLL inside the game reads. It is a fact of the section, not of one key, so no entry has to
// remember it: a key added to one of them carries kNeedsInjection by itself.
constexpr bool IsInGameSection(std::string_view section) {
    for (const std::string_view in_game : {std::string_view("Benchmark"), std::string_view("DLSS"),
                                           std::string_view("FpsLimiter"), std::string_view("Graphics"),
                                           std::string_view("Overlay"), std::string_view("ThirdParty"),
                                           std::string_view("UE5")}) {
        if (section == in_game)
            return true;
    }
    return false;
}

inline SchemaEntry Make(const char* section, const char* key, SchemaType type, const char* defaultValue,
                        uint32_t flags) {
    SchemaEntry entry;
    entry.section = section;
    entry.key = key;
    entry.type = type;
    entry.default_text = defaultValue;
    entry.flags = flags | (IsInGameSection(section) ? uint32_t{kNeedsInjection} : 0u);
    return entry;
}

// The lists a SchemaEntry points at have to outlive the builder call, so a builder hands its own list over instead of
// pointing at a local one. A function-local static would not carry that job: it belongs to the function
// specialization, so every call passing the same argument types - which is every call, since an alias is always a
// `const char*` - would share the list of whichever call ran first. The store keeps one block per call and answers a
// pointer that never moves.
const char* const* RegisterTextList(const char* const* values, size_t count);

}  // namespace entry_detail

inline SchemaEntry Bool(const char* section, const char* key, const char* defaultValue,
                        uint32_t flags = kProfileOverridable) {
    return entry_detail::Make(section, key, SchemaType::kBool, defaultValue, flags);
}

inline SchemaEntry Int(const char* section, const char* key, const char* defaultValue, const char* minText,
                       const char* maxText, uint32_t flags = kProfileOverridable) {
    SchemaEntry entry = entry_detail::Make(section, key, SchemaType::kInt, defaultValue, flags);
    entry.min_text = minText;
    entry.max_text = maxText;
    return entry;
}

inline SchemaEntry Float(const char* section, const char* key, const char* defaultValue, const char* minText,
                         const char* maxText, uint32_t flags = kProfileOverridable) {
    SchemaEntry entry = entry_detail::Make(section, key, SchemaType::kFloatText, defaultValue, flags);
    entry.min_text = minText;
    entry.max_text = maxText;
    return entry;
}

inline SchemaEntry Text(const char* section, const char* key, const char* defaultValue,
                        uint32_t flags = kProfileOverridable) {
    return entry_detail::Make(section, key, SchemaType::kString, defaultValue, flags);
}

inline SchemaEntry Path(const char* section, const char* key, const char* defaultValue,
                        uint32_t flags = kProfileOverridable) {
    return entry_detail::Make(section, key, SchemaType::kPath, defaultValue, flags);
}

inline SchemaEntry List(const char* section, const char* key, const char* defaultValue,
                        uint32_t flags = kProfileOverridable) {
    return entry_detail::Make(section, key, SchemaType::kList, defaultValue, flags);
}

inline SchemaEntry Hotkey(const char* section, const char* key, const char* defaultValue,
                          uint32_t flags = kProfileOverridable) {
    return entry_detail::Make(section, key, SchemaType::kHotkey, defaultValue, flags);
}

// The value count comes from the array, so a list cannot disagree with its own length.
template <size_t N>
inline SchemaEntry Enum(const char* section, const char* key, const char* defaultValue, const char* const (&values)[N],
                        uint32_t flags = kProfileOverridable) {
    SchemaEntry entry = entry_detail::Make(section, key, SchemaType::kEnum, defaultValue, flags);
    entry.values = values;
    entry.value_count = N;
    return entry;
}

// The spelling list of a legacy location. The spellings outlive the call through the registry's own store
// (entry_detail::RegisterTextList), so an entry can be copied out of a builder by value and still name its aliases.
template <typename... Names>
inline SchemaEntry WithAliases(SchemaEntry entry, Names... names) {
    const char* const spellings[] = {names...};
    entry.aliases = entry_detail::RegisterTextList(spellings, sizeof...(names));
    entry.alias_count = sizeof...(names);
    return entry;
}

// The values another key must have for this row to apply ("[Streaming] service" needs enabled=true).
template <typename... Values>
inline SchemaEntry WithDependsOn(SchemaEntry entry, const char* key, Values... values) {
    const char* const required[] = {values...};
    entry.depends_on.key = key;
    entry.depends_on.values = entry_detail::RegisterTextList(required, sizeof...(values));
    entry.depends_on.value_count = sizeof...(values);
    return entry;
}

}  // namespace ce::config::detail
