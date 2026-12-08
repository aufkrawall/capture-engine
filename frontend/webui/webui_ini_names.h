// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The INI-name rules of the web UI: the name a config.ini section or key can hold, the comparison a lookup uses for
// such a name, and the profile name a page makes out of text a person typed.
//
// The settings routes (webui_settings_routes.cpp) ask these rules about every address a change set carries. The Games
// page's "Add game" (webui plan, section 13 slice 1C item 8) names the profile it creates with them: the typed text
// becomes a name ProfileNameFromText accepts, and the name the change set writes is the one UniqueProfileName answers.
// Every rule is pure, so tests/test_webui_ini_names.cpp pins each one without a socket, a clock or a runtime.
//
// The comparison is the loader's: the blanks around a name are not part of it, and two names are equal when
// CompareStringOrdinal with ignoreCase says so - ordinal over the whole UTF-16 range, not an ASCII fold
// (common/config/config_ini_reader.cpp, IniNamesEqual and IniNameStartsWith). It is written out here because a
// frontend unit may include no common/ header (tools/module_boundaries.json), so this copy has to stay in step with
// that one.
//
// What a name may hold is the route's own boundary as much as the file format's: a document the settings routes build
// must not be malformed, so a name carries no line break, no NUL, no '=' and nothing that would start another section
// or a comment. A value is one line.

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "frontend/webui/webui_settings_api.h"

namespace ce::frontend::webui::ini_names {

// The prefix every profile's section carries: "[Profile.<name>]". A profile's name is the suffix, and the family is
// found by a prefix because a name may itself contain a dot.
inline constexpr std::string_view kProfileSectionPrefix = "Profile.";

// The longest profile name: the whole "[Profile.<name>]" header stays inside the settings API's name bound, because
// that header is the section name an edit of the profile is written to.
inline constexpr size_t kMaxProfileNameBytes = settings_api::kMaxNameBytes - kProfileSectionPrefix.size();

// The name a profile gets when the text it was made from holds nothing a name can keep.
inline constexpr std::string_view kFallbackProfileName = "Profile";

// The comparison a section or key lookup uses: true when the two names are the same with the blanks around them
// dropped and case ignored. Both arguments are UTF-8.
bool NamesEqual(std::string_view left, std::string_view right);

// The same comparison over the beginning of `name`: true when the trimmed name starts with the trimmed prefix. This is
// the test an "[Profile.<name>]" header needs, where a family of names is told apart by a prefix.
bool NameStartsWith(std::string_view name, std::string_view prefix);

// True when one of `names` is `name` under the comparison above: what "this profile already exists" means.
bool ContainsName(const std::vector<std::string>& names, std::string_view name);

// The section families the loader expands into numbered members: "[SystemAudio.3]", "[Microphone.1]", the legacy
// "[Audio.2]" and the compatibility "[AppAudio.7]" (common/config/config_load_audio.cpp, mirrored by
// common/config/config_schema.cpp's family table). A member's name carries a dot, so an address cannot be split at its
// first one.
inline constexpr std::string_view kNumberedSectionFamilies[] = {"SystemAudio", "Microphone", "Audio", "AppAudio"};

// Splits a global settings address ("Section.key") into its section and key. A numbered member keeps its number in
// the section: "SystemAudio.3.track" is the key "track" of "[SystemAudio.3]", never the key "3.track" of
// "[SystemAudio]". Every other address splits at its first dot, because no other section name holds one ("Profile.*"
// addresses are a profile's and never reach this split). False for an address with no section or no key.
bool SplitSettingAddress(std::string_view address, std::string& section, std::string& key);

// One name config.ini can hold as a section or a key. False for an empty name, for one that would start a comment or
// a section header, and for one carrying a line break, NUL, '=', '[' or ']'.
bool IsWritableName(std::string_view name);

// One value config.ini can hold: a single line of text, with no line break and no NUL.
bool IsWritableValue(std::string_view value);

// The name in `profile`, as the section an edit of that profile is written to: "Profile.<profile>".
std::string ProfileSectionName(std::string_view profile);

// The profile name `text` makes: only the bytes a name can hold are kept, a run of blanks becomes one blank, the
// blanks at either end are dropped, and the result is cut to kMaxProfileNameBytes without ending half a UTF-8
// sequence. Text that keeps nothing makes kFallbackProfileName. `text` is UTF-8, which is the only thing a request
// body reaches the routes as (webui_json_read.cpp rejects anything else), so the answer is always a name a section can
// hold.
std::string ProfileNameFromText(std::string_view text);

// The name a new profile gets when `desired` is taken: the name ProfileNameFromText makes of `desired`, or the first
// of "<that> 2", "<that> 3", ... that no name in `existing` equals - case and surrounding blanks ignored, because that
// is how the loader tells two names apart. Each candidate is cut to kMaxProfileNameBytes the same way, so a long name
// keeps its suffix. At most `existing.size()` candidates can be taken, so the search ends inside the names it lists.
std::string UniqueProfileName(std::string_view desired, const std::vector<std::string>& existing);

}  // namespace ce::frontend::webui::ini_names
