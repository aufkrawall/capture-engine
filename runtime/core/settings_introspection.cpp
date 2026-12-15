// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The settings documents the API 2.3 JSON writers publish (see runtime/core/core.h).
//
// One document shape serves both the snapshot and the import preview:
//   {"revision":N,"values":{"Section.key":"stored text"},
//    "profiles":[{"name":"..","selectors":[".."],"process":"..","window_title":"..","launch":"..",
//                 "injection":"safe|injected","capture":"..","overrides":{..}}],
//    "effective":{"global":{"Section.key":{"value":"..","origin":"default|global|profile"}}, "<profile>":{..}},
//    "audio":[{"kind":"system|microphone|application","state":"..","section":"..","process":"..","tracks":[N]}]}
// The import preview adds "diagnostics". Everything a document says about the file comes from the settings store:
// its keys and text (SettingsStore::StoredValues), its revision, and the settings the production loader resolved
// (AppConfig), which is what knows an application profile's injection route and the command its own section names.
// Nothing here re-implements a loader rule, and nothing writes.
//
// An "effective" map holds what a key resolves to: the schema default, the stored value, and - for a profile - its
// own override. The global map carries every key, so "default" and "global" both appear in it; a profile's map carries
// exactly the keys that profile overrides, because the loader layers an override over the global value and not over
// the schema default. A key absent from a profile's map therefore means "whatever the global map answers applies to
// this profile too", which also keeps the document from growing with profiles times the size of the file.
#include "runtime/core/core.h"

#include "runtime/settings/settings_store.h"

#include "common/capture/reserved_capture_output.h"
#include "common/config/config.h"
#include "common/config/config_diagnostics.h"
#include "common/config/config_ini_reader.h"
#include "common/config/config_json.h"
#include "common/config/config_schema.h"
#include "common/config/live_stream_config.h"
#include "common/overlay/overlay_font_policy.h"

#include <algorithm>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ce::engine {
namespace {

using StoredSetting = ce::config_text::IniStoredValue;

constexpr char kDefaultOrigin[] = "default";
constexpr char kGlobalOrigin[] = "global";
constexpr char kProfileOrigin[] = "profile";

// The prefix of every application profile section: [Profile.<name>] (configuration.md).
constexpr std::string_view kProfilePrefix = "Profile.";

bool IsProfileSection(std::string_view section) {
    // The prefix decides the family, in the loader's own name comparison: a profile section is [Profile.<name>].
    return section.size() > kProfilePrefix.size() && ce::config_text::IniNameStartsWith(section, kProfilePrefix);
}

std::string ProfileName(std::string_view section) {
    return std::string(section.substr(kProfilePrefix.size()));
}

// "Section.key", the way a settings document addresses a stored value. The global section (the lines above the first
// header) is the key alone, and the store never reports one: the loader cannot read it.
std::string KeyAddress(std::string_view section, std::string_view key) {
    if (section.empty())
        return std::string(key);
    std::string address(section);
    address.push_back('.');
    address.append(key);
    return address;
}

// One key of an "effective" map.
struct EffectiveEntry {
    std::string value;
    std::string origin;
};

// The "effective" map of one profile: insertion-ordered for a stable document, with an index so seeding the schema
// defaults and then layering the stored text over them stays linear in the number of keys.
class EffectiveMap {
public:
    void Set(const std::string& key, std::string value, const char* origin) {
        const auto found = index_.find(key);
        if (found != index_.end()) {
            entries_[found->second].second.value = std::move(value);
            entries_[found->second].second.origin = origin;
            return;
        }
        index_.emplace(key, entries_.size());
        entries_.emplace_back(key, EffectiveEntry{std::move(value), origin});
    }

    void Append(std::string& out) const {
        out.push_back('{');
        for (size_t index = 0; index < entries_.size(); ++index) {
            if (index != 0)
                out.push_back(',');
            ce::config::AppendJsonString(out, entries_[index].first);
            out += ":{\"value\":";
            ce::config::AppendJsonString(out, entries_[index].second.value);
            out += ",\"origin\":";
            ce::config::AppendJsonString(out, entries_[index].second.origin);
            out.push_back('}');
        }
        out.push_back('}');
    }

private:
    std::vector<std::pair<std::string, EffectiveEntry>> entries_;
    std::map<std::string, size_t> index_;
};

// One [Profile.<name>] section of the file, with what the loader resolved for it.
struct ProfileView {
    std::string name;
    std::string section;                                         // the header as the file spells it
    std::vector<std::pair<std::string, std::string>> overrides;  // "Section.key" -> text
    std::vector<std::string> selectors;
    // The same two strings `selectors` holds, kept apart. Only `process` decides which profile a program is set up
    // under (the loader's FindApplicationProfileForProcessIdentity); a window title is not a file name, and a page
    // that treated one as the other would name the wrong profile for a game whose title reads like an executable.
    std::string process;
    std::string window_title;
    std::string launch;  // the command the section's `launch=` line holds, empty when it holds none
    bool injected = false;
    ApplicationVideoCapture capture = ApplicationVideoCapture::kNone;
};

struct SettingsView {
    uint64_t revision = 0;
    std::vector<StoredSetting> stored;
    const AppConfig* config = nullptr;               // what the loader resolved, null when only the file is known
    const ConfigDiagnostics* diagnostics = nullptr;  // the import preview's diagnostics
};

// A section header as the loader spells it, in the encoding the store lists headers in. The loader enumerates a
// section name in the active code page (ConfigSource::SectionNames, which is what ApplicationProfile::section holds)
// and every other name here is UTF-8, so identity is decided after this one conversion.
std::string SectionAsUtf8(const std::string& section) {
    return ce::config_text::WideToCodePage(ce::config_text::CodePageToWide(section, GetACP()), CP_UTF8);
}

// The profile the loader resolved for this [Profile.<name>] section, which is where its selectors, its injection route
// and its command come from. The section is the identity, not the name: a profile's name is only the suffix of the
// header it came from, so [Profile.Game] and a legacy [App.Game] share one name, and the loader records which of the
// two it made a profile of only in the section it stored. Matching by name alone let a section the loader skipped
// report another section's command and selector. Null when the loader made no profile of this section - it has no
// selector, so nothing matches it - and a header one code page cannot spell fails the comparison too, which reports
// the file's own text rather than a guess.
const ApplicationProfile* FindResolvedProfile(const AppConfig* config, std::string_view section) {
    if (!config)
        return nullptr;
    for (const ApplicationProfile& profile : config->applicationProfiles) {
        if (ce::config_text::IniNamesEqual(SectionAsUtf8(profile.section), section))
            return &profile;
    }
    return nullptr;
}

// True when the loader routes this profile's process through the injected DLL (full capture or overlay-only). The
// loader decides it (injectionMode); an unresolved profile injects nothing.
bool ProfileInjects(const ApplicationProfile* profile) {
    return profile != nullptr && profile->injectionMode != ApplicationInjectionMode::kNone;
}

// The settings' word for a profile's own video source, as `video_capture=` takes it.
const char* VideoCaptureName(ApplicationVideoCapture capture) {
    switch (capture) {
        case ApplicationVideoCapture::kInherit:
            return "inherit";
        case ApplicationVideoCapture::kInject:
            return "inject";
        case ApplicationVideoCapture::kWgc:
            return "wgc";
        case ApplicationVideoCapture::kDxgiDup:
            return "dxgi_dup";
        case ApplicationVideoCapture::kNone:
            break;
    }
    return "none";
}

// The selectors a profile matches with, in the order the loader combines them: the process name or path, then the
// window title. `selectors` is what a page lists; `process` and `window_title` keep the same two strings apart,
// because only the first decides which profile a program is set up under. A section the loader made no profile of
// reports the text its own lines hold, so the page still shows what the file says.
void FillProfileSelectors(const ApplicationProfile* resolved, const std::vector<StoredSetting>& stored,
                          std::string_view section, ProfileView& profile) {
    if (resolved) {
        profile.process = resolved->target.pattern;
        profile.window_title = resolved->target.windowName;
    } else {
        for (const StoredSetting& line : stored) {
            if (!ce::config_text::IniNamesEqual(line.section, section))
                continue;
            // The key names compare the way the lookup compares them, like the section above: the store lists a key as
            // the file spells it, and a file may spell one Process= or Window_Title= and still select a target.
            if (ce::config_text::IniNamesEqual(line.key, "process"))
                profile.process = line.value;
            else if (ce::config_text::IniNamesEqual(line.key, "window_title"))
                profile.window_title = line.value;
        }
    }
    if (!profile.process.empty())
        profile.selectors.push_back(profile.process);
    if (!profile.window_title.empty())
        profile.selectors.push_back(profile.window_title);
}

// The command the section's own `launch=` line holds, or empty when it holds none. The loader resolves it, because it
// is the reader that applies the file's lookup to the text (the UTF-8 spelling of a path, and the verbatim read that
// keeps a command's quotes); a section the loader made no profile of reports the text its own line stores, so a page
// still shows what the file says. Nothing invents a command: a section without the line reports the empty text.
std::string ProfileLaunch(const ApplicationProfile* resolved, const std::vector<StoredSetting>& stored,
                          std::string_view section) {
    if (resolved)
        return resolved->launchCommand;
    for (const StoredSetting& line : stored) {
        if (ce::config_text::IniNamesEqual(line.section, section) && ce::config_text::IniNamesEqual(line.key, "launch"))
            return line.value;
    }
    return {};
}

// The file's keys, split into the global ones and one entry per profile section, in file order.
void CollectSections(const SettingsView& view, std::vector<StoredSetting>& global, std::vector<ProfileView>& profiles) {
    for (const StoredSetting& line : view.stored) {
        if (!IsProfileSection(line.section)) {
            global.push_back(line);
            continue;
        }
        const std::string name = ProfileName(line.section);
        auto found = std::find_if(profiles.begin(), profiles.end(), [&name](const ProfileView& profile) {
            return ce::config_text::IniNamesEqual(profile.name, name);
        });
        if (found == profiles.end()) {
            profiles.push_back(ProfileView{name, line.section, {}, {}, {}, {}, {}, false});
            found = profiles.end() - 1;
        }
        // A key that carries a section ("Video.encoder") is an override of that setting; a bare key ("process") is a
        // setting of the profile itself and has no global counterpart to override.
        if (line.key.find('.') != std::string::npos)
            found->overrides.emplace_back(line.key, line.value);
    }
    for (ProfileView& profile : profiles) {
        // The section, not the name: only the section the loader made a profile of describes this entry.
        const ApplicationProfile* resolved = FindResolvedProfile(view.config, profile.section);
        profile.injected = ProfileInjects(resolved);
        if (resolved)
            profile.capture = resolved->videoCapture;
        FillProfileSelectors(resolved, view.stored, profile.section, profile);
        profile.launch = ProfileLaunch(resolved, view.stored, profile.section);
    }
}

void AppendValues(std::string& out, const std::vector<StoredSetting>& stored) {
    out.push_back('{');
    for (size_t index = 0; index < stored.size(); ++index) {
        if (index != 0)
            out.push_back(',');
        ce::config::AppendJsonString(out, KeyAddress(stored[index].section, stored[index].key));
        out.push_back(':');
        ce::config::AppendJsonString(out, stored[index].value);
    }
    out.push_back('}');
}

void AppendProfiles(std::string& out, const std::vector<ProfileView>& profiles) {
    out.push_back('[');
    for (size_t index = 0; index < profiles.size(); ++index) {
        const ProfileView& profile = profiles[index];
        if (index != 0)
            out.push_back(',');
        out += "{\"name\":";
        ce::config::AppendJsonString(out, profile.name);
        out += ",\"selectors\":[";
        for (size_t selector = 0; selector < profile.selectors.size(); ++selector) {
            if (selector != 0)
                out.push_back(',');
            ce::config::AppendJsonString(out, profile.selectors[selector]);
        }
        out += "],\"process\":";
        // The selector that decides which profile a program is set up under, kept apart from the window title that
        // `selectors` also lists: a page that compared a title against a file name would name the wrong profile. Empty
        // when the section selects nothing by process.
        ce::config::AppendJsonString(out, profile.process);
        out += ",\"window_title\":";
        ce::config::AppendJsonString(out, profile.window_title);
        out += ",\"launch\":";
        // The command the file names for this profile, and the empty text when it names none. The loader reads it as
        // data and starts nothing, so this document is the only place the command reaches a page until the Games page
        // can launch a game; `injection` beside it is the loader's own decision, not the file's text.
        ce::config::AppendJsonString(out, profile.launch);
        out += ",\"injection\":";
        ce::config::AppendJsonString(out, profile.injected ? "injected" : "safe");
        out += ",\"capture\":";
        // What the profile asks for, which is not what it records with: "inherit" follows the global capture method.
        ce::config::AppendJsonString(out, VideoCaptureName(profile.capture));
        out += ",\"overrides\":{";
        for (size_t override_index = 0; override_index < profile.overrides.size(); ++override_index) {
            if (override_index != 0)
                out.push_back(',');
            ce::config::AppendJsonString(out, profile.overrides[override_index].first);
            out.push_back(':');
            ce::config::AppendJsonString(out, profile.overrides[override_index].second);
        }
        out += "}}";
    }
    out.push_back(']');
}

// Seeds an effective map with the schema defaults the page renders: every known key. A schema section pattern
// (Profile.*, SystemAudio.N) names a family, not one addressable key.
void SeedDefaults(EffectiveMap& map) {
    for (const ce::config::SchemaEntry& entry : ce::config::SchemaEntries()) {
        const std::string_view section = entry.section ? entry.section : "";
        if (ce::config::IsSchemaSectionPattern(section))
            continue;
        map.Set(KeyAddress(section, entry.key ? entry.key : ""), entry.default_text ? entry.default_text : "",
                kDefaultOrigin);
    }
}

// [Overlay] scale replaced font_size, which the loader still reads while the file has no scale. The page has a row for
// the new key only, so that row has to show the size in use and not the schema default. The old key at its own default
// changes nothing: every settings file written before the rename spells that one out.
void ShowLegacyOverlaySizeAsScale(EffectiveMap& map, const std::vector<StoredSetting>& global,
                                  const AppConfig* config) {
    const auto stores = [&global](std::string_view key) {
        return std::any_of(global.begin(), global.end(), [key](const StoredSetting& line) {
            return ce::config_text::IniNamesEqual(line.section, "Overlay") &&
                   ce::config_text::IniNamesEqual(line.key, key);
        });
    };
    if (config && config->overlay.scalePercent != ce::overlay_font::kDefaultScalePercent && !stores("scale") &&
        stores("font_size")) {
        map.Set("Overlay.scale", std::to_string(config->overlay.scalePercent), kGlobalOrigin);
    }
}

void AppendEffective(std::string& out, const AppConfig* config, const std::vector<StoredSetting>& global,
                     const std::vector<ProfileView>& profiles) {
    out += "{\"global\":";
    {
        EffectiveMap map;
        SeedDefaults(map);
        for (const StoredSetting& line : global)
            map.Set(KeyAddress(line.section, line.key), line.value, kGlobalOrigin);
        ShowLegacyOverlaySizeAsScale(map, global, config);
        map.Append(out);
    }
    // A profile's map carries exactly the keys the profile overrides. It deliberately repeats no global answer: the
    // loader layers a profile's overrides over the global values, not over the schema defaults, so a default the
    // file does not hold would be a value no process of that profile ever sees.
    for (const ProfileView& profile : profiles) {
        out.push_back(',');
        ce::config::AppendJsonString(out, profile.name);
        out.push_back(':');
        EffectiveMap map;
        for (const auto& override_entry : profile.overrides)
            map.Set(override_entry.first, override_entry.second, kProfileOrigin);
        map.Append(out);
    }
    out.push_back('}');
}

// "Section.key" for a diagnostic: the row the page shows it on. A diagnostic the loader tied to a section only (an
// unknown section) is the section's name; one it tied to nothing is shown in the apply bar and has an empty key.
std::string DiagnosticKey(const ConfigDiagnostic& diagnostic) {
    if (diagnostic.section.empty())
        return diagnostic.key;
    if (diagnostic.key.empty())
        return diagnostic.section;
    return KeyAddress(diagnostic.section, diagnostic.key);
}

void AppendDiagnostic(std::string& out, bool& first, const std::string& key, const ConfigDiagnostic& diagnostic) {
    if (!first)
        out.push_back(',');
    first = false;
    out += "{\"severity\":";
    const bool error = diagnostic.severity == ConfigDiagnosticSeverity::kError;
    ce::config::AppendJsonString(out, error ? "error" : "warning");
    out += ",\"key\":";
    ce::config::AppendJsonString(out, key);
    out += ",\"message\":";
    ce::config::AppendJsonString(out, diagnostic.message);
    out.push_back('}');
}

// The diagnostics as the document carries them. A page can only mark a row, so a section nothing reads - which the
// loader reports once, with an empty key - is named here by every line the imported document holds in it. A section
// with no line at all keeps its own entry, because there is nothing narrower to name. The document stops at the same
// count the sink stops at, so a pasted document cannot make the answer grow with the number of lines it misspells.
//
// Naming lines spends that one budget once per line, so an expansion is capped at the budget minus one slot for
// every diagnostic the sink still holds behind it. The invariant is that a diagnostic the sink kept is always
// written: an earlier section cannot take the slot a later diagnostic needs, however many lines it spells.
void AppendDiagnostics(std::string& out, const ConfigDiagnostics& diagnostics,
                       const std::vector<StoredSetting>& stored) {
    out.push_back('[');
    bool first = true;
    size_t written = 0;
    const size_t held = diagnostics.entries.size();
    for (size_t held_index = 0; held_index < held && written < ConfigDiagnostics::kMaxEntries; ++held_index) {
        const ConfigDiagnostic& diagnostic = diagnostics.entries[held_index];
        if (diagnostic.kind == ConfigDiagnosticKind::kUnknownSection) {
            // One slot each is held back for the diagnostics still behind this one, so none of them can be
            // starved; a sink past its own cap (Add keeps entries <= kMaxEntries) reserves no more than that.
            const size_t behind = held - held_index - 1;
            const size_t reserved =
                behind < ConfigDiagnostics::kMaxEntries ? behind : ConfigDiagnostics::kMaxEntries - 1;
            const size_t expansion_limit = ConfigDiagnostics::kMaxEntries - reserved;
            bool namedLine = false;
            for (const StoredSetting& line : stored) {
                if (written == expansion_limit)
                    break;
                if (!ce::config_text::IniNamesEqual(line.section, diagnostic.section))
                    continue;
                AppendDiagnostic(out, first, KeyAddress(line.section, line.key), diagnostic);
                ++written;
                namedLine = true;
            }
            if (namedLine)
                continue;
        }
        AppendDiagnostic(out, first, DiagnosticKey(diagnostic), diagnostic);
        ++written;
    }
    out.push_back(']');
}

// The audio routing the loader resolved (config_audio_routes.h): every source section the file names, recorded or not,
// with the tracks it lands on after the loader's own defaults. A page draws its routing matrix from this rather than
// re-deriving a default track or the rule that lets a numbered output source replace the main one.
void AppendAudioRoutes(std::string& out, const AppConfig* config) {
    out.push_back('[');
    if (config) {
        for (size_t index = 0; index < config->audioRoutes.size(); ++index) {
            const AudioRoute& route = config->audioRoutes[index];
            if (index != 0)
                out.push_back(',');
            out += "{\"kind\":";
            ce::config::AppendJsonString(out, AudioRouteKindName(route.kind));
            out += ",\"state\":";
            ce::config::AppendJsonString(out, AudioRouteStateName(route.state));
            out += ",\"section\":";
            // A profile's section is the loader's active-code-page spelling; every other name is ASCII already.
            ce::config::AppendJsonString(out, SectionAsUtf8(route.section));
            out += ",\"process\":";
            ce::config::AppendJsonString(out, route.process);
            out += ",\"tracks\":[";
            for (size_t track = 0; track < route.tracks.size(); ++track) {
                if (track != 0)
                    out.push_back(',');
                out += std::to_string(route.tracks[track]);
            }
            out += "]}";
        }
    }
    out.push_back(']');
}

std::string BuildDocument(const SettingsView& view) {
    std::vector<StoredSetting> global;
    std::vector<ProfileView> profiles;
    CollectSections(view, global, profiles);
    std::string out;
    out.reserve(256 + view.stored.size() * 48);
    out += "{\"revision\":";
    out += std::to_string(view.revision);
    out += ",\"values\":";
    AppendValues(out, view.stored);
    out += ",\"profiles\":";
    AppendProfiles(out, profiles);
    out += ",\"effective\":";
    AppendEffective(out, view.config, global, profiles);
    out += ",\"audio\":";
    AppendAudioRoutes(out, view.config);
    if (view.diagnostics) {
        out += ",\"diagnostics\":";
        AppendDiagnostics(out, *view.diagnostics, view.stored);
    }
    out.push_back('}');
    return out;
}

// The stored text of a key, with the aliased spelling the loader still reads when the canonical key is absent. An
// empty canonical value wins, exactly as the loader's own compatibility lookup behaves.
std::string StoredOrAlias(const SettingsReader& settings, std::string_view section, std::string_view key,
                          std::string_view alias_section, std::string_view alias_key) {
    const std::optional<std::string> canonical = settings.Value(section, key);
    if (canonical)
        return *canonical;
    const std::optional<std::string> alias = settings.Value(alias_section, alias_key);
    return alias ? *alias : std::string();
}

// The folder the runtime writes its session logs into is <package>\logs; the settings are the package's config.ini,
// so the settings file's own folder is the anchor this seam has. runtime/api derives the same folder from the package
// folder it resolved, which differs only for a client that pointed settings_path at a file outside its package.
std::string SessionLogsFolder(std::string_view config_path) {
    const size_t separator = config_path.find_last_of("\\/");
    if (separator == std::string_view::npos)
        return {};
    std::string folder(config_path.substr(0, separator));
    folder += "\\logs";
    return folder;
}

// A folder of the settings as an absolute path: %VIDEOS%, %DOCUMENTS% and environment references expanded the way the
// capture path expands them (ResolveCaptureDirectory), a relative one put under `base`. Handing the stored text on made
// the Library and Benchmarks pages of a default install look for a folder literally named "%VIDEOS%". Nothing is created,
// and a mapped drive letter stays, because the desktop-user agent that opens the folder has it.
std::string ResolvedFolder(const std::string& configured, const std::filesystem::path& base) {
    const std::wstring expanded = ce::capture_output::ExpandConfiguredPathReferences(
        ce::config_text::CodePageToWide(configured, CP_UTF8));
    std::filesystem::path folder(expanded);
    if (folder.is_relative() && !base.empty())
        folder = base / folder;
    folder.make_preferred();
    return ce::config_text::WideToCodePage(folder.wstring(), CP_UTF8);
}

// A capture folder as the media engine resolves it, including its default for an empty one. A live-stream target is no
// folder and stays the text it is.
std::string CaptureFolder(const std::string& configured) {
    if (ce::live_stream::IsLiveStreamTarget(configured))
        return configured;
    return ResolvedFolder(configured.empty() ? std::string("captures") : configured,
                          ce::capture_output::GetPackageDirectory());
}

// The benchmarks folder as the report writer resolves it (hook/metrics/benchmark_html_report.cpp,
// ResolveBenchmarksDirectory): an absolute value is used as it is; an empty or relative one lives in the folder that
// holds the logs - the settings file's own folder - as "benchmarks" or under the relative name. Handing the stored text
// on unresolved made the Benchmarks page answer a default install with "does not know where your benchmark reports
// are" (empty) or "The path is not an absolute drive path." (relative) while the reports sat in <package>\benchmarks.
std::string BenchmarkFolder(std::string_view config_path, const std::string& configured) {
    const size_t separator = config_path.find_last_of("\\/");
    const std::string base(separator == std::string_view::npos ? std::string_view() : config_path.substr(0, separator));
    return ResolvedFolder(configured.empty() ? std::string("benchmarks") : configured,
                          std::filesystem::path(ce::config_text::CodePageToWide(base, CP_UTF8)));
}

}  // namespace

bool DescribeSettingsSchemaJson(std::string& out) {
    out = ce::config::DescribeSchemaJson(DefaultConfigValues());
    return true;
}

bool SnapshotSettingsJson(const SettingsReader& settings, std::string& out) {
    // One read: the profiles, the keys and the revision of a document must describe one published state, so a commit
    // landing while it is built cannot answer profile data of one revision beside the keys of the next.
    ce::runtime::SettingsStore::Published published = settings.ReadPublished();
    if (!published.config)
        return false;
    SettingsView view;
    view.revision = published.revision;
    view.stored = std::move(published.stored);
    view.config = published.config.get();
    out = BuildDocument(view);
    return true;
}

bool ParseSettingsImportJson(const SettingsReader& settings, std::string_view ini, std::string& out) {
    if (!settings.Current())
        return false;
    const ce::config_text::IniDocument document = ce::config_text::ParseUtf8Ini(ini);
    // The production loader validates the pasted text, with the same promotion a commit applies: a value it had to
    // reject is an error in the preview too, so a preview never promises a write that commit would refuse.
    AppConfig loaded;
    const ConfigDiagnostics diagnostics = ce::runtime::SettingsStore::Validate(document, loaded);
    SettingsView view;
    view.revision = settings.Revision();
    view.stored = ce::config_text::IniStoredValues(document);
    view.config = &loaded;
    view.diagnostics = &diagnostics;
    out = BuildDocument(view);
    return true;
}

bool SettingsResolvedPaths(const SettingsReader& settings, std::vector<std::string>& out) {
    if (!settings.Current())
        return false;
    const std::string config_path = settings.Path();
    // Every folder is the one its writer uses. The replay folder inherits the video output folder, which is what the
    // replay buffer's own documentation says an empty value means.
    const std::string output_dir = StoredOrAlias(settings, "Output", "output_dir", "Video", "output_dir");
    std::string replay_dir = settings.Value("ReplayBuffer", "output_dir").value_or(std::string());
    if (replay_dir.empty())
        replay_dir = output_dir;
    const std::string screenshot_dir =
        StoredOrAlias(settings, "Output", "screenshot_dir", "Screenshot", "screenshot_dir");
    const std::string benchmark_dir =
        BenchmarkFolder(config_path, settings.Value("Benchmark", "output_dir").value_or(std::string()));
    out.clear();
    out.push_back(config_path);
    out.push_back(CaptureFolder(output_dir));
    out.push_back(CaptureFolder(replay_dir));
    out.push_back(CaptureFolder(screenshot_dir));
    out.push_back(benchmark_dir);
    out.push_back(SessionLogsFolder(config_path));
    return true;
}

}  // namespace ce::engine
