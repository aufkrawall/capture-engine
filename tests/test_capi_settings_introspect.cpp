// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The settings introspection writers of the C ABI (llm-wiki/library/03 "Settings"): the snapshot, the INI import
// preview, the resolved paths and remove_section, plus the JSON string writer they share with the schema. The engine
// is assembled from fakes through the test seam (runtime/api/capi_testing.h), but its settings are a real store over a
// config.ini in a temporary directory, so every document under test is the production one. Every wait is on a runtime
// event with a generous bound; nothing sleeps.
#include "include/cengine/cengine.h"

#include "common/config/config_json.h"
#include "engine_test_fakes.h"
#include "frontend/webui/webui_json.h"
#include "runtime/api/capi_testing.h"
#include "runtime/api/runtime_desc.h"
#include "runtime/core/runtime_internal.h"
#include "runtime/core/store_settings_source.h"
#include "runtime/settings/settings_store.h"

#include <windows.h>

#include <gtest/gtest.h>

#include <cstddef>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {

using ce::frontend::webui::JsonKind;
using ce::frontend::webui::JsonLimits;
using ce::frontend::webui::JsonValue;
using ce::frontend::webui::ParseJson;
using ce::runtime::SettingsStore;
using engine_test::ChildrenScript;
using engine_test::FakeChildren;
using engine_test::kWaitMs;
namespace engine = ce::engine;
namespace settings_text = ce::config;
namespace testing_seam = ce::capi::testing;

// Reads one of the API's JSON documents through its buffer contract: a NULL buffer queries the size, and the exact
// buffer then receives the document with its terminator.
template <class Reader>
std::string ReadJson(Reader&& reader) {
    size_t needed = 0;
    EXPECT_EQ(reader(nullptr, 0, &needed), CE_OK);
    if (needed < 2)
        return {};
    std::string buffer(needed, '\0');
    EXPECT_EQ(reader(buffer.data(), buffer.size(), &needed), CE_OK);
    buffer.resize(needed - 1);
    return buffer;
}

// The document as the frontend's reader sees it, which also proves it is valid JSON and valid UTF-8.
JsonValue ParseDocument(const std::string& text) {
    JsonValue value;
    const auto result = ParseJson(text, value, JsonLimits{.max_bytes = 512 * 1024, .max_values = 16384});
    EXPECT_TRUE(result.ok()) << ce::frontend::webui::JsonParseErrorMessage(result.error);
    return value;
}

// The text a document's "values" member holds for one address, or nullopt when it names none.
std::optional<std::string> ValueOf(const JsonValue& document, const std::string& address) {
    const JsonValue* values = document.Member("values");
    if (!values || values->kind != JsonKind::Object)
        return std::nullopt;
    const JsonValue* value = values->Member(address);
    if (!value || value->kind != JsonKind::String)
        return std::nullopt;
    return value->text;
}

// One "effective" entry (value, origin) of a profile's map, or two empty strings when the key is absent.
std::pair<std::string, std::string> EffectiveOf(const JsonValue& document, const std::string& profile,
                                                const std::string& address) {
    const JsonValue* effective = document.Member("effective");
    if (!effective || effective->kind != JsonKind::Object)
        return {};
    const JsonValue* map = effective->Member(profile);
    if (!map || map->kind != JsonKind::Object)
        return {};
    const JsonValue* entry = map->Member(address);
    if (!entry || entry->kind != JsonKind::Object)
        return {};
    std::string value;
    std::string origin;
    entry->GetString("value", value);
    entry->GetString("origin", origin);
    return {value, origin};
}

// One entry of the document's "profiles" array, by name; null when the array does not name it.
const JsonValue* ProfileOf(const JsonValue& document, const std::string& name) {
    const JsonValue* profiles = document.Member("profiles");
    if (!profiles || profiles->kind != JsonKind::Array)
        return nullptr;
    for (const JsonValue& profile : profiles->items) {
        std::string profile_name;
        if (profile.GetString("name", profile_name) && profile_name == name)
            return &profile;
    }
    return nullptr;
}

// A profile's injection route and its selectors, joined for one comparison.
std::string ProfileSummary(const JsonValue& profile) {
    std::string injection;
    profile.GetString("injection", injection);
    std::string summary = injection;
    const JsonValue* selectors = profile.Member("selectors");
    if (selectors && selectors->kind == JsonKind::Array) {
        for (const JsonValue& selector : selectors->items)
            summary += " " + selector.text;
    }
    return summary;
}

// The severity the document reports for one key, or "" when it reports no diagnostic for it.
std::string SeverityOf(const JsonValue& document, const std::string& key) {
    const JsonValue* diagnostics = document.Member("diagnostics");
    if (!diagnostics || diagnostics->kind != JsonKind::Array)
        return {};
    for (const JsonValue& diagnostic : diagnostics->items) {
        std::string diagnostic_key;
        if (!diagnostic.GetString("key", diagnostic_key) || diagnostic_key != key)
            continue;
        std::string severity;
        diagnostic.GetString("severity", severity);
        return severity;
    }
    return {};
}

// The wait a commit needs: the runtime's COMMAND_COMPLETED for `request`, whatever its status.
std::optional<ce_status_t> WaitForCompletion(ce_runtime_t* rt, ce_request_t request) {
    for (int reads = 0; reads < 4096; ++reads) {
        const ce_event_t* event = nullptr;
        if (ce_runtime_next_event(rt, kWaitMs, &event) != CE_OK || !event)
            return std::nullopt;
        const bool matched = event->type == CE_EVENT_COMMAND_COMPLETED && event->request == request;
        const ce_status_t status = event->status;
        EXPECT_EQ(ce_runtime_release_event(rt, event), CE_OK);
        if (matched)
            return status;
    }
    return std::nullopt;
}

// A path in the encoding the API's documents use (UTF-8), independent of the active code page.
std::string Utf8Path(const std::filesystem::path& path) {
    const std::wstring wide = path.wstring();
    if (wide.empty())
        return {};
    const int length =
        WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (length <= 0)
        return {};
    std::string utf8(static_cast<size_t>(length), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), utf8.data(), length, nullptr, nullptr);
    return utf8;
}

// A directory under the temp path for one test, removed with everything in it.
class TempConfigDirectory {
public:
    TempConfigDirectory() {
        const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
        path_ = std::filesystem::temp_directory_path() /
                ("cengine_settings_introspect." + std::to_string(GetCurrentProcessId()) + "." + info->name());
        std::filesystem::remove_all(path_);
        std::filesystem::create_directories(path_);
    }
    ~TempConfigDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }
    TempConfigDirectory(const TempConfigDirectory&) = delete;
    TempConfigDirectory& operator=(const TempConfigDirectory&) = delete;
    std::filesystem::path config() const {
        return path_ / "config.ini";
    }
    std::filesystem::path path() const {
        return path_;
    }

private:
    std::filesystem::path path_;
};

// One runtime over a real store: the config.ini is written first, then the store is built on it, so a test never has
// to wait for the store's external-edit poll to notice its own write.
class CapiSettingsIntrospectTest : public ::testing::Test {
protected:
    void TearDown() override {
        if (rt_) {
            ce_runtime_request_shutdown(rt_);
            ce_runtime_shutdown(rt_, kWaitMs);
            ce_runtime_destroy(rt_);
            rt_ = nullptr;
        }
        testing_seam::SetRuntimeFactory({});
    }

    // Writes config.ini and starts a runtime over a store on it; returns the handle (null when creation failed).
    ce_runtime_t* Start(const std::string& config_text) {
        {
            std::ofstream file(directory_.config(), std::ios::binary | std::ios::trunc);
            file << config_text;
        }
        store_ = std::make_shared<SettingsStore>(directory_.config().wstring());
        testing_seam::SetRuntimeFactory([this](const engine::RuntimeOptions& options, ce_status_t* status) {
            engine::RuntimeParts parts;
            parts.options = options;
            parts.store = store_;
            auto script = children_;
            parts.makeChildren = [script](void (*)(), bool (*)()) {
                return std::unique_ptr<ce::runtime::HostChildren>(std::make_unique<FakeChildren>(script));
            };
            parts.settings = engine::MakeStoreSettings(store_);
            return engine::RuntimeFactory::Assemble(std::move(parts), status);
        });
        ce_runtime_desc_t desc{};
        EXPECT_EQ(ce_runtime_desc_init(&desc, sizeof(desc), CE_API_VERSION), CE_OK);
        desc.client_name = "settings-introspect-test";
        desc.features = CE_FEATURE_WATCH_SETTINGS;
        ce_runtime_t* rt = nullptr;
        EXPECT_EQ(ce_runtime_create(&desc, &rt), CE_OK);
        rt_ = rt;
        for (int reads = 0; rt && reads < 64; ++reads) {
            const ce_event_t* event = nullptr;
            if (ce_runtime_next_event(rt, kWaitMs, &event) != CE_OK || !event)
                break;
            const bool ready = event->type == CE_EVENT_RUNTIME_STATE && event->data.runtime.state == CE_RUNTIME_READY;
            EXPECT_EQ(ce_runtime_release_event(rt, event), CE_OK);
            if (ready)
                break;
        }
        return rt;
    }

    std::string ReadConfig() const {
        std::ifstream file(directory_.config(), std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    }

    std::string Snapshot(ce_runtime_t* rt) {
        return ReadJson([rt](char* json, size_t capacity, size_t* needed) {
            return ce_settings_snapshot(rt, json, capacity, needed);
        });
    }

    std::string ImportPreview(ce_runtime_t* rt, const std::string& ini) {
        return ReadJson([rt, &ini](char* json, size_t capacity, size_t* needed) {
            return ce_settings_parse_import(rt, ini.data(), ini.size(), json, capacity, needed);
        });
    }

    // The stored value of a key through the API, or "" when it is absent.
    std::string Get(ce_runtime_t* rt, const char* section, const char* key) {
        size_t needed = 0;
        if (ce_settings_get(rt, section, key, nullptr, 0, &needed) != CE_OK)
            return {};
        std::string value(needed, '\0');
        EXPECT_EQ(ce_settings_get(rt, section, key, value.data(), value.size(), &needed), CE_OK);
        value.resize(needed - 1);
        return value;
    }

    TempConfigDirectory directory_;
    std::shared_ptr<ChildrenScript> children_ = std::make_shared<ChildrenScript>();
    std::shared_ptr<SettingsStore> store_;
    ce_runtime_t* rt_ = nullptr;
};

const char* const kProfileConfig =
    "[Output]\r\n"
    "output_dir=D:\\Games\r\n"
    "\r\n"
    "[Video]\r\n"
    "fps=60\r\n"
    "encoder=\"hevc\"\r\n"
    "\r\n"
    "[Profile.hots]\r\n"
    "process=HeroesOfTheStorm_x64.exe\r\n"
    "video_capture=dxgi_dup\r\n"
    "Video.encoder=av1\r\n"
    "\r\n"
    "[Profile.Injected]\r\n"
    "process=InjectedGame.exe\r\n"
    "video_capture=inject\r\n";

TEST_F(CapiSettingsIntrospectTest, TheSnapshotReportsEveryStoredKeyAndItsRevision) {
    ce_runtime_t* rt = Start(kProfileConfig);
    ASSERT_NE(rt, nullptr);
    const JsonValue document = ParseDocument(Snapshot(rt));

    const JsonValue* revision = document.Member("revision");
    ASSERT_NE(revision, nullptr);
    EXPECT_EQ(revision->number, static_cast<double>(store_->Revision()));
    EXPECT_EQ(ValueOf(document, "Output.output_dir"), std::optional<std::string>("D:\\Games"));
    EXPECT_EQ(ValueOf(document, "Video.fps"), std::optional<std::string>("60"));
    EXPECT_EQ(ValueOf(document, "Video.encoder"), std::optional<std::string>("hevc"))
        << "a value in a matching quote pair loses it, as a lookup does";
    EXPECT_EQ(ValueOf(document, "Profile.hots.process"), std::optional<std::string>("HeroesOfTheStorm_x64.exe"));
    EXPECT_EQ(ValueOf(document, "Profile.hots.Video.encoder"), std::optional<std::string>("av1"));
    EXPECT_EQ(ValueOf(document, "Video.missing"), std::nullopt) << "a key the file does not hold is absent";
}

TEST_F(CapiSettingsIntrospectTest, TheSnapshotReportsEachProfileAndWhereAValueComesFrom) {
    ce_runtime_t* rt = Start(kProfileConfig);
    ASSERT_NE(rt, nullptr);
    const JsonValue document = ParseDocument(Snapshot(rt));

    const JsonValue* hots = ProfileOf(document, "hots");
    ASSERT_NE(hots, nullptr);
    EXPECT_EQ(ProfileSummary(*hots), "safe HeroesOfTheStorm_x64.exe")
        << "dxgi_dup does not inject, and the loader decided that, not this document";
    // The selector that decides which profile a program is set up under is published apart from the window title, so a
    // page does not have to guess which of the two it is reading (`webui_games_internal.h` reads `process`).
    std::string process;
    ASSERT_TRUE(hots->GetString("process", process));
    EXPECT_EQ(process, "HeroesOfTheStorm_x64.exe");
    std::string window_title;
    ASSERT_TRUE(hots->GetString("window_title", window_title));
    EXPECT_EQ(window_title, "");
    const JsonValue* injected = ProfileOf(document, "Injected");
    ASSERT_NE(injected, nullptr);
    EXPECT_EQ(ProfileSummary(*injected), "injected InjectedGame.exe") << "video_capture=inject routes through the DLL";
    EXPECT_EQ(ProfileOf(document, "missing"), nullptr);
    std::string capture;
    ASSERT_TRUE(hots->GetString("capture", capture));
    EXPECT_EQ(capture, "dxgi_dup");
    ASSERT_TRUE(injected->GetString("capture", capture));
    EXPECT_EQ(capture, "inject");

    // A stored key is "global"; a profile's qualified key is its own override, and the profile inherits nothing it
    // cannot override.
    EXPECT_EQ(EffectiveOf(document, "global", "Video.fps"), std::make_pair(std::string("60"), std::string("global")));
    EXPECT_EQ(EffectiveOf(document, "hots", "Video.encoder"),
              std::make_pair(std::string("av1"), std::string("profile")));
    EXPECT_EQ(EffectiveOf(document, "Injected", "Video.encoder"), std::make_pair(std::string(), std::string()));
}

// A file from before [Overlay] scale replaced font_size: the loader still sizes the overlay by the old key, so the page's
// only row for it has to show that size instead of the 100% the schema would answer.
TEST_F(CapiSettingsIntrospectTest, ALegacyFontSizeIsReportedAsTheOverlayScaleInUse) {
    ce_runtime_t* rt = Start("[Overlay]\r\nfont_size=28\r\n");
    ASSERT_NE(rt, nullptr);
    const JsonValue document = ParseDocument(Snapshot(rt));
    EXPECT_EQ(EffectiveOf(document, "global", "Overlay.scale"),
              std::make_pair(std::string("200"), std::string("global")));
    EXPECT_EQ(ValueOf(document, "Overlay.scale"), std::nullopt) << "the file holds no scale";

    // The import preview answers for the pasted document. A scale wins over the old key, and the old key's own default,
    // which every older settings file spells out, is no setting at all.
    EXPECT_EQ(EffectiveOf(ParseDocument(ImportPreview(rt, "[Overlay]\r\nscale=85\r\nfont_size=28\r\n")), "global",
                          "Overlay.scale"),
              std::make_pair(std::string("85"), std::string("global")));
    EXPECT_EQ(EffectiveOf(ParseDocument(ImportPreview(rt, "[Overlay]\r\nfont_size=0\r\n")), "global", "Overlay.scale"),
              std::make_pair(std::string("100"), std::string("default")));
}

// The audio routing is the loader's own answer: every source section with its state and the tracks it lands on after
// the loader's defaults, so the Audio page's matrix never re-derives a default track (N+10 for a numbered output) or
// the rule that a numbered output replaces a main source whose switch the file does not set.
TEST_F(CapiSettingsIntrospectTest, TheSnapshotReportsTheResolvedAudioRouting) {
    ce_runtime_t* rt = Start(
        "[Microphone]\r\n"
        "enabled=true\r\n"
        "track=1,2\r\n"
        "\r\n"
        "[SystemAudio.2]\r\n"
        "enabled=true\r\n"
        "\r\n"
        "[Microphone.1]\r\n"
        "enabled=false\r\n"
        "\r\n"
        "[Profile.Game]\r\n"
        "process=Game.exe\r\n"
        "audio_enabled=true\r\n"
        "audio_track=1\r\n");
    ASSERT_NE(rt, nullptr);
    const JsonValue document = ParseDocument(Snapshot(rt));
    const JsonValue* audio = document.Member("audio");
    ASSERT_NE(audio, nullptr);
    ASSERT_EQ(audio->kind, JsonKind::Array);

    struct Route {
        std::string kind, state, section, process, tracks;
    };
    std::vector<Route> routes;
    for (const JsonValue& item : audio->items) {
        Route route;
        item.GetString("kind", route.kind);
        item.GetString("state", route.state);
        item.GetString("section", route.section);
        item.GetString("process", route.process);
        const JsonValue* tracks = item.Member("tracks");
        ASSERT_NE(tracks, nullptr);
        for (const JsonValue& track : tracks->items)
            route.tracks += (route.tracks.empty() ? "" : ",") + track.text;
        routes.push_back(route);
    }
    ASSERT_EQ(routes.size(), 5u);
    // [SystemAudio] sets no switch while [SystemAudio.2] exists, so the loader records only the numbered output.
    EXPECT_EQ(routes[0].section, "SystemAudio");
    EXPECT_EQ(routes[0].state, "superseded");
    EXPECT_EQ(routes[0].tracks, "1");
    EXPECT_EQ(routes[1].section, "SystemAudio.2");
    EXPECT_EQ(routes[1].state, "recorded");
    EXPECT_EQ(routes[1].tracks, "12") << "a numbered output's default track is N+10";
    EXPECT_EQ(routes[2].section, "Microphone");
    EXPECT_EQ(routes[2].kind, "microphone");
    EXPECT_EQ(routes[2].tracks, "1,2");
    EXPECT_EQ(routes[3].section, "Microphone.1");
    EXPECT_EQ(routes[3].state, "disabled");
    EXPECT_EQ(routes[3].tracks, "21") << "a numbered microphone's default track is N+20";
    EXPECT_EQ(routes[4].kind, "application");
    EXPECT_EQ(routes[4].section, "Profile.Game");
    EXPECT_EQ(routes[4].process, "Game.exe");
    EXPECT_EQ(routes[4].tracks, "1");
}

// The command a profile names is the file's text, reported as the profile's own property: it is not an override of a
// global setting, and a profile that names none reports the empty text rather than an invented command.
TEST_F(CapiSettingsIntrospectTest, TheSnapshotReportsTheCommandEachProfileNames) {
    ce_runtime_t* rt = Start(
        "[Profile.Named]\r\n"
        "process=NamedGame.exe\r\n"
        "launch=\"C:\\Games\\Named Game\\game.exe\" -novid\r\n"
        "\r\n"
        "[Profile.Plain]\r\n"
        "process=PlainGame.exe\r\n");
    ASSERT_NE(rt, nullptr);
    const JsonValue document = ParseDocument(Snapshot(rt));

    const JsonValue* named = ProfileOf(document, "Named");
    ASSERT_NE(named, nullptr);
    std::string launch;
    ASSERT_TRUE(named->GetString("launch", launch));
    EXPECT_EQ(launch, "\"C:\\Games\\Named Game\\game.exe\" -novid");
    EXPECT_EQ(ValueOf(document, "Profile.Named.launch"), std::optional<std::string>(launch))
        << "the values map and the profile entry report one text";

    const JsonValue* plain = ProfileOf(document, "Plain");
    ASSERT_NE(plain, nullptr);
    ASSERT_TRUE(plain->GetString("launch", launch));
    EXPECT_EQ(launch, "") << "a profile that names no command reports the empty text";
    std::string capture;
    ASSERT_TRUE(plain->GetString("capture", capture));
    EXPECT_EQ(capture, "none") << "a profile without video_capture records no video, and a page has to be able to say so";

    const JsonValue* overrides = named->Member("overrides");
    ASSERT_NE(overrides, nullptr);
    EXPECT_EQ(overrides->Member("launch"), nullptr) << "the command is the profile's own key, never an override";
}

// The section is the identity, not the name. A [Profile.Game] the loader made no profile of - no process, no
// window_title, so nothing can match it - shares its name with a legacy [App.Game], which the loader does make a
// profile of, and the name alone cannot tell the two apart. The entry therefore reports the Profile section's own text:
// its empty selector list, its launch and no injection, never the App section's. Reverting
// runtime/core/settings_introspection.cpp:146 to the name comparison - IniNamesEqual(profile.Name(), name), with
// CollectSections passing profile.name as it did - breaks all three assertions below: launch reads "B", the selectors
// report AppGame.exe and injection reports "injected".
TEST_F(CapiSettingsIntrospectTest, TheSnapshotReportsTheSectionNotAProfileOfTheSameName) {
    ce_runtime_t* rt = Start(
        "[Profile.Game]\r\n"
        "launch=A\r\n"
        "\r\n"
        "[App.Game]\r\n"
        "process=AppGame.exe\r\n"
        "launch=B\r\n");
    ASSERT_NE(rt, nullptr);
    const JsonValue document = ParseDocument(Snapshot(rt));

    const JsonValue* game = ProfileOf(document, "Game");
    ASSERT_NE(game, nullptr) << "the file's [Profile.Game] section is described";
    const JsonValue* selectors = game->Member("selectors");
    ASSERT_NE(selectors, nullptr);
    EXPECT_EQ(selectors->items.size(), 0u) << "the App section's process is not this section's selector";
    std::string injection;
    ASSERT_TRUE(game->GetString("injection", injection));
    EXPECT_EQ(injection, "safe") << "a section the loader skipped injects nothing";
    std::string launch;
    ASSERT_TRUE(game->GetString("launch", launch));
    EXPECT_EQ(launch, "A") << "this section's own line, never the App section's B";
}

// A command a page clears is written back as `launch=""`, and that pair is not a command: the verbatim read answers it
// as the empty text, so a profile the file cleared names nothing instead of a command of two quote characters that a
// launch would refuse. Both maps the snapshot publishes agree on it.
TEST_F(CapiSettingsIntrospectTest, TheSnapshotReportsAClearedCommandAsNoCommand) {
    ce_runtime_t* rt = Start(
        "[Profile.Cleared]\r\n"
        "process=ClearedGame.exe\r\n"
        "launch=\"\"\r\n");
    ASSERT_NE(rt, nullptr);
    const JsonValue document = ParseDocument(Snapshot(rt));

    const JsonValue* cleared = ProfileOf(document, "Cleared");
    ASSERT_NE(cleared, nullptr);
    std::string launch;
    ASSERT_TRUE(cleared->GetString("launch", launch));
    EXPECT_EQ(launch, "") << "one empty quote pair is a cleared command, not a command of two quote characters";
    EXPECT_EQ(ValueOf(document, "Profile.Cleared.launch"), std::optional<std::string>(""))
        << "the stored value a page reads agrees: no command";
}

TEST_F(CapiSettingsIntrospectTest, TheSnapshotEscapesWhatTheFileHoldsRaw) {
    // A quoted pair at the ends would be stripped by a lookup; these are inside, so the document carries them.
    ce_runtime_t* rt = Start("[Output]\r\noutput_dir=D:\\a\"b\tc\\\\d\r\n");
    ASSERT_NE(rt, nullptr);
    const std::string text = Snapshot(rt);
    EXPECT_NE(text.find("\\\""), std::string::npos) << "the quote is escaped";
    EXPECT_NE(text.find("\\\\"), std::string::npos) << "the backslashes are escaped";
    EXPECT_NE(text.find("\\t"), std::string::npos) << "the tab is an escape, never a raw control character";
    const JsonValue document = ParseDocument(text);
    EXPECT_EQ(ValueOf(document, "Output.output_dir"), std::optional<std::string>("D:\\a\"b\tc\\\\d"));
}

TEST_F(CapiSettingsIntrospectTest, TheSnapshotFollowsTheWriterBufferContract) {
    ce_runtime_t* rt = Start(kProfileConfig);
    ASSERT_NE(rt, nullptr);
    size_t needed = 0;
    EXPECT_EQ(ce_settings_snapshot(rt, nullptr, 0, &needed), CE_OK);
    EXPECT_GT(needed, 2u);

    std::string small(needed - 1, '\0');
    size_t needed_again = 0;
    EXPECT_EQ(ce_settings_snapshot(rt, small.data(), small.size(), &needed_again), CE_E_BUFFER_TOO_SMALL);
    EXPECT_EQ(needed_again, needed);

    std::string exact(needed, '\x7f');
    EXPECT_EQ(ce_settings_snapshot(rt, exact.data(), exact.size(), nullptr), CE_OK);
    EXPECT_EQ(exact.back(), '\0');
    EXPECT_EQ(exact.front(), '{');
    EXPECT_EQ(exact[needed - 2], '}');
    EXPECT_EQ(ce_settings_snapshot(nullptr, nullptr, 0, &needed), CE_E_INVALID_ARGUMENT);
}

TEST_F(CapiSettingsIntrospectTest, TheImportPreviewAnswersTheImportedDocumentAndWritesNothing) {
    ce_runtime_t* rt = Start("[Video]\r\nfps=60\r\n");
    ASSERT_NE(rt, nullptr);
    const uint64_t revision = store_->Revision();
    const JsonValue document =
        ParseDocument(ImportPreview(rt, "[Video]\r\nfps=120\r\n\r\n[Output]\r\noutput_dir=D:\\Imported\r\n"));

    EXPECT_EQ(ValueOf(document, "Video.fps"), std::optional<std::string>("120")) << "the imported text wins";
    EXPECT_EQ(ValueOf(document, "Output.output_dir"), std::optional<std::string>("D:\\Imported"));
    EXPECT_EQ(ValueOf(document, "Video.encoder"), std::nullopt) << "the imported document holds no encoder";
    const JsonValue* revision_entry = document.Member("revision");
    ASSERT_NE(revision_entry, nullptr);
    EXPECT_EQ(revision_entry->number, static_cast<double>(revision));
    EXPECT_EQ(SeverityOf(document, "Video.fps"), "") << "nothing to report about a valid document";

    EXPECT_EQ(store_->Revision(), revision) << "a preview publishes nothing";
    EXPECT_EQ(Get(rt, "Video", "fps"), "60") << "and stores nothing";
    EXPECT_NE(ReadConfig().find("fps=60"), std::string::npos);
}

TEST_F(CapiSettingsIntrospectTest, TheImportPreviewReportsWhatTheLoaderRefuses) {
    ce_runtime_t* rt = Start("[Video]\r\nfps=60\r\n");
    ASSERT_NE(rt, nullptr);
    const JsonValue document =
        ParseDocument(ImportPreview(rt, "[Capture]\r\ncapture_method=bogus_method\r\n\r\n[Nonsense]\r\nkey=1\r\n"));

    EXPECT_EQ(SeverityOf(document, "Capture.capture_method"), "error")
        << "a value the loader had to reject is an error, exactly as a commit would answer";
    EXPECT_EQ(SeverityOf(document, "Nonsense.key"), "warning") << "a key nothing reads is a warning";
    EXPECT_EQ(ValueOf(document, "Capture.capture_method"), std::optional<std::string>("bogus_method"))
        << "the preview shows what the document says, not what the loader fell back to";
}

TEST_F(CapiSettingsIntrospectTest, TheImportPreviewFollowsTheWriterBufferContract) {
    ce_runtime_t* rt = Start("[Video]\r\nfps=60\r\n");
    ASSERT_NE(rt, nullptr);
    const std::string ini = "[Video]\r\nfps=90\r\n";
    size_t needed = 0;
    EXPECT_EQ(ce_settings_parse_import(rt, ini.data(), ini.size(), nullptr, 0, &needed), CE_OK);
    std::string small(needed - 1, '\0');
    EXPECT_EQ(ce_settings_parse_import(rt, ini.data(), ini.size(), small.data(), small.size(), nullptr),
              CE_E_BUFFER_TOO_SMALL);
    std::string exact(needed, '\0');
    EXPECT_EQ(ce_settings_parse_import(rt, ini.data(), ini.size(), exact.data(), exact.size(), nullptr), CE_OK);
    EXPECT_EQ(exact.back(), '\0');

    EXPECT_EQ(ce_settings_parse_import(rt, nullptr, 4, nullptr, 0, &needed), CE_E_INVALID_ARGUMENT);
    EXPECT_EQ(ce_settings_parse_import(rt, nullptr, 0, nullptr, 0, &needed), CE_OK) << "an empty document still parses";
    EXPECT_EQ(ce_settings_parse_import(nullptr, ini.data(), ini.size(), nullptr, 0, &needed), CE_E_INVALID_ARGUMENT);
}

TEST_F(CapiSettingsIntrospectTest, RemoveSectionQueuesEveryStoredKeyOfTheSection) {
    ce_runtime_t* rt = Start("[Video]\r\nfps=60\r\nencoder=hevc\r\n\r\n[Output]\r\noutput_dir=D:\\Out\r\n");
    ASSERT_NE(rt, nullptr);
    ce_settings_edit_t* edit = nullptr;
    ASSERT_EQ(ce_settings_begin(rt, &edit), CE_OK);
    ASSERT_NE(edit, nullptr);
    // A queued change of the same section is part of what "remove the section" removes.
    EXPECT_EQ(ce_settings_set(edit, "Video", "fps", "90"), CE_OK);
    EXPECT_EQ(ce_settings_remove_section(edit, "video"), CE_OK) << "section names compare case-insensitively";

    ce_request_t request = 0;
    ASSERT_EQ(ce_settings_commit(edit, &request), CE_OK);
    const std::optional<ce_status_t> completed = WaitForCompletion(rt, request);
    if (!completed)
        FAIL() << "completed has no value";
    EXPECT_EQ(*completed, CE_OK);

    const std::string text = ReadConfig();
    EXPECT_EQ(text.find("fps="), std::string::npos) << text;
    EXPECT_EQ(text.find("encoder="), std::string::npos) << text;
    EXPECT_EQ(text.find("[Video]"), std::string::npos) << "the section itself goes: " << text;
    EXPECT_NE(text.find("output_dir=D:\\Out"), std::string::npos) << "another section is untouched";
    EXPECT_EQ(Get(rt, "Video", "fps"), "");
}

// The Games page's delete. The removal took the profile's keys and left "[Profile.Game]" behind, which the loader
// refuses as a profile without a target ("process/window_title='' is invalid"), so the check refused every commit and
// the profile could not be deleted at all.
TEST_F(CapiSettingsIntrospectTest, RemoveSectionDeletesAProfileTheLoaderWouldOtherwiseRefuse) {
    ce_runtime_t* rt = Start(
        "[Video]\r\nfps=60\r\n\r\n[Profile.Game]\r\nprocess=Game_Vulkan.exe\r\n"
        "launch=\"D:\\Games\\Game\\bin\\Game_Vulkan.exe\"\r\nvideo_capture=inject\r\ndll_injection=always\r\n");
    ASSERT_NE(rt, nullptr);
    ce_settings_edit_t* edit = nullptr;
    ASSERT_EQ(ce_settings_begin(rt, &edit), CE_OK);
    ASSERT_NE(edit, nullptr);
    ASSERT_EQ(ce_settings_remove_section(edit, "Profile.Game"), CE_OK);
    ce_request_t request = 0;
    ASSERT_EQ(ce_settings_commit(edit, &request), CE_OK) << "the check must accept the file without the profile";
    const std::optional<ce_status_t> completed = WaitForCompletion(rt, request);
    ASSERT_TRUE(completed.has_value());
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access) - the ASSERT_TRUE above guarantees a value
    EXPECT_EQ(*completed, CE_OK);
    EXPECT_EQ(ReadConfig(), "[Video]\r\nfps=60\r\n") << "the text from before the profile was added";
}

// A multi-line list is part of its section: removing the section takes its continuation lines with it, which a
// key-by-key removal could never do (it refused such a section outright).
TEST_F(CapiSettingsIntrospectTest, RemoveSectionTakesAMultiLineListWithIt) {
    ce_runtime_t* rt = Start("[Video]\r\nfps=60\r\n\r\n[DesktopOverlay]\r\nprocess_list=(\r\ngame.exe\r\n)\r\n");
    ASSERT_NE(rt, nullptr);
    ce_settings_edit_t* edit = nullptr;
    ASSERT_EQ(ce_settings_begin(rt, &edit), CE_OK);
    ASSERT_NE(edit, nullptr);
    ASSERT_EQ(ce_settings_remove_section(edit, "DesktopOverlay"), CE_OK);
    ce_request_t request = 0;
    ASSERT_EQ(ce_settings_commit(edit, &request), CE_OK);
    const std::optional<ce_status_t> completed = WaitForCompletion(rt, request);
    ASSERT_TRUE(completed.has_value());
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access) - the ASSERT_TRUE above guarantees a value
    EXPECT_EQ(*completed, CE_OK);
    EXPECT_EQ(ReadConfig(), "[Video]\r\nfps=60\r\n");
}

TEST_F(CapiSettingsIntrospectTest, RemoveSectionAcceptsASectionTheFileDoesNotHave) {
    ce_runtime_t* rt = Start("[Video]\r\nfps=60\r\n");
    ASSERT_NE(rt, nullptr);
    ce_settings_edit_t* edit = nullptr;
    ASSERT_EQ(ce_settings_begin(rt, &edit), CE_OK);
    ASSERT_NE(edit, nullptr);
    EXPECT_EQ(ce_settings_remove_section(edit, "Missing"), CE_OK) << "nothing to remove is not an error";
    EXPECT_EQ(ce_settings_remove_section(edit, nullptr), CE_E_INVALID_ARGUMENT);
    EXPECT_EQ(ce_settings_remove_section(nullptr, "Video"), CE_E_INVALID_ARGUMENT);
    ce_settings_discard(edit);
    EXPECT_NE(ReadConfig().find("fps=60"), std::string::npos);
}

TEST_F(CapiSettingsIntrospectTest, TheResolvedPathsNameTheFoldersTheSettingsHold) {
    ce_runtime_t* rt = Start(
        "[Output]\r\noutput_dir=D:\\Out\r\nscreenshot_dir=D:\\Shots\r\n\r\n"
        "[ReplayBuffer]\r\noutput_dir=D:\\Replays\r\n\r\n"
        "[Benchmark]\r\noutput_dir=D:\\Bench\r\n");
    ASSERT_NE(rt, nullptr);
    ce_resolved_paths_t paths{};
    paths.struct_size = sizeof(paths);
    ASSERT_EQ(ce_settings_get_resolved_paths(rt, &paths), CE_OK);
    EXPECT_EQ(std::string(paths.config_path), Utf8Path(directory_.config()));
    EXPECT_EQ(std::string(paths.output_dir), "D:\\Out");
    EXPECT_EQ(std::string(paths.replay_dir), "D:\\Replays");
    EXPECT_EQ(std::string(paths.screenshot_dir), "D:\\Shots");
    EXPECT_EQ(std::string(paths.benchmark_dir), "D:\\Bench");
    EXPECT_EQ(std::string(paths.session_log_dir), Utf8Path(directory_.path()) + "\\logs")
        << "the runtime's session logs sit beside config.ini";
}

TEST_F(CapiSettingsIntrospectTest, AnEmptyReplayFolderInheritsTheVideoOutputFolder) {
    ce_runtime_t* rt = Start("[Output]\r\noutput_dir=D:\\Out\r\n");
    ASSERT_NE(rt, nullptr);
    ce_resolved_paths_t paths{};
    paths.struct_size = sizeof(paths);
    ASSERT_EQ(ce_settings_get_resolved_paths(rt, &paths), CE_OK);
    EXPECT_EQ(std::string(paths.replay_dir), "D:\\Out") << "the replay buffer's own documentation says an empty"
                                                           " folder inherits [Output] output_dir";
    const std::string shots(paths.screenshot_dir);
    EXPECT_TRUE(std::filesystem::path(shots).is_absolute()) << shots;
    EXPECT_EQ(std::filesystem::path(shots).filename(), "captures") << "an unset folder is the one the writer uses";
    EXPECT_EQ(std::string(paths.benchmark_dir), Utf8Path(directory_.path()) + "\\benchmarks")
        << "the report writer's default is the package's benchmarks folder, and the page has to find it there";
}

// The template's own values. The stored text went out as it was, so the Library and Benchmarks pages of a default install
// looked for a folder literally named "%VIDEOS%".
TEST_F(CapiSettingsIntrospectTest, TheWindowsFolderNamesAreExpanded) {
    ce_runtime_t* rt = Start(
        "[Output]\r\noutput_dir=%VIDEOS%\\CE\r\nscreenshot_dir=%DOCUMENTS%/CE Shots\r\n\r\n"
        "[Benchmark]\r\noutput_dir=%DOCUMENTS%\\CE Bench\r\n");
    ASSERT_NE(rt, nullptr);
    ce_resolved_paths_t paths{};
    paths.struct_size = sizeof(paths);
    ASSERT_EQ(ce_settings_get_resolved_paths(rt, &paths), CE_OK);
    const std::pair<const char*, const char*> expected[] = {{paths.output_dir, "CE"},
                                                            {paths.replay_dir, "CE"},
                                                            {paths.screenshot_dir, "CE Shots"},
                                                            {paths.benchmark_dir, "CE Bench"}};
    for (const auto& [folder, name] : expected) {
        const std::string text(folder);
        EXPECT_EQ(text.find('%'), std::string::npos) << text;
        EXPECT_EQ(text.find('/'), std::string::npos) << text;
        EXPECT_TRUE(std::filesystem::path(text).is_absolute()) << text;
        EXPECT_EQ(std::filesystem::path(text).filename(), name) << text;
    }
}

TEST_F(CapiSettingsIntrospectTest, ALiveStreamTargetIsNoFolder) {
    ce_runtime_t* rt = Start("[Output]\r\noutput_dir=rtmp://127.0.0.1/live\r\n");
    ASSERT_NE(rt, nullptr);
    ce_resolved_paths_t paths{};
    paths.struct_size = sizeof(paths);
    ASSERT_EQ(ce_settings_get_resolved_paths(rt, &paths), CE_OK);
    EXPECT_EQ(std::string(paths.output_dir), "rtmp://127.0.0.1/live");
}

// The report writer resolves a relative [Benchmark] output_dir under the package folder (benchmark_html_report.cpp), so
// the path a page lists is that folder - not the stored text, which the desktop-user agent refuses as not absolute.
TEST_F(CapiSettingsIntrospectTest, ARelativeBenchmarkFolderLivesInThePackageFolder) {
    ce_runtime_t* rt = Start("[Benchmark]\r\noutput_dir=reports\\bench\r\n");
    ASSERT_NE(rt, nullptr);
    ce_resolved_paths_t paths{};
    paths.struct_size = sizeof(paths);
    ASSERT_EQ(ce_settings_get_resolved_paths(rt, &paths), CE_OK);
    EXPECT_EQ(std::string(paths.benchmark_dir), Utf8Path(directory_.path()) + "\\reports\\bench");
}

TEST_F(CapiSettingsIntrospectTest, TheResolvedPathsFollowTheCallersExtent) {
    ce_runtime_t* rt = Start("[Output]\r\noutput_dir=D:\\Out\r\n");
    ASSERT_NE(rt, nullptr);
    ce_resolved_paths_t paths{};
    std::memset(&paths, 'x', sizeof(paths));  // every byte a covered field writes is overwritten
    paths.struct_size = offsetof(ce_resolved_paths_t, output_dir);
    ASSERT_EQ(ce_settings_get_resolved_paths(rt, &paths), CE_OK);
    EXPECT_EQ(std::string(paths.config_path), Utf8Path(directory_.config())) << "config_path is in the extent";
    EXPECT_EQ(paths.output_dir[0], 'x') << "a field the caller's extent does not cover is never written";

    paths.struct_size = offsetof(ce_resolved_paths_t, config_path) + sizeof(paths.config_path) - 1;
    EXPECT_EQ(ce_settings_get_resolved_paths(rt, &paths), CE_E_INVALID_ARGUMENT);
    EXPECT_EQ(ce_settings_get_resolved_paths(rt, nullptr), CE_E_INVALID_ARGUMENT);
    EXPECT_EQ(ce_settings_get_resolved_paths(nullptr, &paths), CE_E_INVALID_ARGUMENT);
}

TEST(SettingsJsonEscaping, QuotesBackslashesAndControlCharactersSurviveTheRoundTrip) {
    // 0x01 and 0x1F are two control characters; the split keeps each hex escape unambiguous.
    const std::string text =
        "a\"b\\c\td\ne\r\x01"
        "f\x1F";
    std::string json;
    settings_text::AppendJsonString(json, text);
    const JsonValue document = ParseDocument("{\"v\":" + json + "}");
    const JsonValue* value = document.Member("v");
    ASSERT_NE(value, nullptr);
    EXPECT_EQ(value->kind, JsonKind::String);
    EXPECT_EQ(value->text, text);
}

TEST(SettingsJsonEscaping, BytesThatAreNotUtf8BecomeTheReplacementCharacter) {
    // The tail is a lone 0xE4 lead byte, which no JSON string may carry.
    const std::string broken = std::string("ok ") + "\xE4";
    std::string json;
    settings_text::AppendJsonString(json, broken);
    EXPECT_NE(json.find("\xEF\xBF\xBD"), std::string::npos) << json;
    const JsonValue document = ParseDocument("{\"v\":" + json + "}");
    const JsonValue* value = document.Member("v");
    ASSERT_NE(value, nullptr);
    EXPECT_EQ(value->text, "ok \xEF\xBF\xBD");
}

}  // namespace
