// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The six settings routes (frontend/webui/webui_settings_routes.cpp): the envelope, the statuses webui_settings_api.h
// names, the bounds on a request body and the document a draft preview hands to the runtime. No socket, no clock and
// no runtime: the in-memory facade answers, and the last test proves the router serves these paths.
#include "frontend/webui/webui_settings_routes.h"

#include "frontend/webui/webui_json.h"
#include "frontend/webui/webui_prefs.h"
#include "frontend/webui/webui_router.h"
#include "frontend/webui/webui_settings_api.h"
#include "include/cengine/cengine.h"
#include "tests/webui_fakes.h"

#include <gtest/gtest.h>

#include <string>
#include <utility>

namespace {

using ce::frontend::webui::AssetBundle;
using ce::frontend::webui::HttpRequest;
using ce::frontend::webui::HttpResponse;
using ce::frontend::webui::JsonKind;
using ce::frontend::webui::JsonLimits;
using ce::frontend::webui::JsonValue;
using ce::frontend::webui::MemoryPreferencesStore;
using ce::frontend::webui::ParseJson;
using ce::frontend::webui::RouteContext;
using ce::frontend::webui::RouteOutcome;
using ce::frontend::webui::SettingsApplyOutcome;
using ce::frontend::webui::SettingsApplyResult;
using ce::frontend::webui::SettingsDiagnostic;
using ce::frontend::webui::WebUiRouter;
using ce::frontend::webui::WebUiSettingsRoutes;
using ce::frontend::webui::settings_api::kMaxEditBodyBytes;
using ce::frontend::webui::settings_api::kMaxImportBodyBytes;
using ce::frontend::webui::settings_api::kMaxNameBytes;
using ce::frontend::webui::settings_api::kMaxValueBytes;
using ce::frontend::webui::testing::FakeRuntime;
using ce::frontend::webui::testing::PackBundleForTest;

HttpRequest Request(std::string method, const std::string& path, std::string body = {}) {
    HttpRequest request;
    request.method = std::move(method);
    request.path = path;
    request.target = path;
    request.body = std::move(body);
    request.version = "HTTP/1.1";
    return request;
}

std::string Route(const char* settings_path) {
    return std::string("api/v1/settings/") + settings_path;
}

JsonValue ParseBody(const HttpResponse& response) {
    JsonValue value;
    const auto result = ParseJson(response.body, value, JsonLimits{});
    EXPECT_TRUE(result.ok()) << ce::frontend::webui::JsonParseErrorMessage(result.error) << ": " << response.body;
    return value;
}

// One member of a document as text (or the empty string), and one as a number; a missing member fails the test
// instead of reading through it.
std::string TextOf(const JsonValue& value, const std::string& name) {
    const JsonValue* member = value.Member(name);
    EXPECT_NE(member, nullptr) << "no member \"" << name << "\"";
    return member ? member->text : std::string();
}

double NumberOf(const JsonValue& value, const std::string& name) {
    const JsonValue* member = value.Member(name);
    EXPECT_NE(member, nullptr) << "no member \"" << name << "\"";
    return member ? member->number : 0.0;
}

JsonValue ItemOf(const JsonValue& value, const std::string& name, size_t index) {
    const JsonValue* member = value.Member(name);
    if (!member || member->kind != JsonKind::Array || index >= member->items.size()) {
        ADD_FAILURE() << "no item " << index << " of \"" << name << "\"";
        return JsonValue{};
    }
    return member->items[index];
}

// One stored settings document of the runtime's shape, the answer a snapshot route passes through. A real snapshot
// lists every stored key, its profile overrides included.
std::string SnapshotDocument() {
    return "{\"revision\":4,\"values\":{\"Video.fps\":\"60\",\"Output.output_dir\":\"Out\","
           "\"Profile.hots.Video.encoder\":\"av1\"},"
           "\"profiles\":[{\"name\":\"hots\",\"selectors\":[\"HeroesOfTheStorm_x64.exe\"],\"launch\":\"\","
           "\"injection\":\"safe\",\"overrides\":{\"Video.encoder\":\"av1\"}}],"
           "\"effective\":{\"global\":{\"Video.fps\":{\"value\":\"60\",\"origin\":\"global\"}},\"hots\":{}}}";
}

// One import preview document with no diagnostics.
std::string ImportDocument() {
    return "{\"revision\":4,\"values\":{\"Video.fps\":\"90\"},\"profiles\":[],"
           "\"effective\":{\"global\":{}},\"diagnostics\":[]}";
}

struct Fixture {
    FakeRuntime runtime;
    MemoryPreferencesStore preferences;
    WebUiSettingsRoutes routes{runtime, {}, &preferences};

    HttpResponse Exchange(const HttpRequest& request) {
        HttpResponse response;
        EXPECT_TRUE(routes.Handle(request, request.path, response));
        return response;
    }
};

TEST(WebUiSettingsRoutes, TheSchemaAnswerWrapsTheRuntimeArrayAndItsRevision) {
    Fixture fixture;
    fixture.runtime.describe_settings.available = true;
    fixture.runtime.describe_settings.revision = 7;
    fixture.runtime.describe_settings.json = "[{\"section\":\"Video\",\"key\":\"fps\",\"type\":\"int\"}]";
    const HttpResponse response = fixture.Exchange(Request("GET", Route("schema")));

    EXPECT_EQ(response.status, 200);
    EXPECT_EQ(response.GetHeader("Content-Type"), "application/json; charset=utf-8");
    const JsonValue document = ParseBody(response);
    EXPECT_EQ(NumberOf(document, "revision"), 7.0);
    const JsonValue* schema = document.Member("schema");
    ASSERT_NE(schema, nullptr);
    EXPECT_EQ(schema->kind, JsonKind::Array);
    EXPECT_EQ(schema->items.size(), 1u);
}

TEST(WebUiSettingsRoutes, TheSnapshotIsAnsweredByteForByte) {
    Fixture fixture;
    fixture.runtime.snapshot_settings.available = true;
    fixture.runtime.snapshot_settings.json = SnapshotDocument();
    const HttpResponse response = fixture.Exchange(Request("GET", Route("snapshot")));

    EXPECT_EQ(response.status, 200);
    EXPECT_EQ(response.body, SnapshotDocument()) << "the runtime wrote it for the page; nothing is re-encoded";
    EXPECT_EQ(response.GetHeader("Content-Type"), "application/json; charset=utf-8");
}

TEST(WebUiSettingsRoutes, ARuntimeWithoutASettingsStoreAnswers503) {
    Fixture fixture;
    for (const char* path : {"schema", "snapshot", "paths"}) {
        const HttpResponse response = fixture.Exchange(Request("GET", Route(path)));
        EXPECT_EQ(response.status, 503) << path;
        EXPECT_EQ(TextOf(ParseBody(response), "error"), "unavailable") << path;
    }
    const HttpResponse draft =
        fixture.Exchange(Request("POST", Route("draft"), "{\"values\":{\"Video.fps\":\"90\"}}"));
    EXPECT_EQ(draft.status, 503);
    const HttpResponse apply =
        fixture.Exchange(Request("POST", Route("apply"), "{\"base_revision\":1,\"values\":{\"Video.fps\":\"90\"}}"));
    EXPECT_EQ(apply.status, 503);
}

TEST(WebUiSettingsRoutes, AWrongMethodAnswersTheUniformRefusal) {
    Fixture fixture;
    const HttpResponse post_snapshot = fixture.Exchange(Request("POST", Route("snapshot")));
    EXPECT_EQ(post_snapshot.status, 405);
    EXPECT_EQ(TextOf(ParseBody(post_snapshot), "error"), "method_not_allowed");
    EXPECT_FALSE(TextOf(ParseBody(post_snapshot), "message").empty());

    const HttpResponse get_apply = fixture.Exchange(Request("GET", Route("apply")));
    EXPECT_EQ(get_apply.status, 405);
    EXPECT_EQ(TextOf(ParseBody(get_apply), "error"), "method_not_allowed");
}

TEST(WebUiSettingsRoutes, TheImportPreviewPassesTheDocumentOnAndAnswersTheRuntime) {
    Fixture fixture;
    fixture.runtime.import_settings.available = true;
    fixture.runtime.import_settings.json = ImportDocument();
    const HttpResponse response =
        fixture.Exchange(Request("POST", Route("import_preview"),
                                 "{\"format\":\"ini\",\"text\":\"[Video]\\r\\nfps=90\\r\\n\"}"));

    EXPECT_EQ(response.status, 200);
    EXPECT_EQ(fixture.runtime.last_import_text, "[Video]\r\nfps=90\r\n") << "the escapes decoded to the document";
    EXPECT_EQ(response.body, ImportDocument()) << "the preview document, diagnostics included, is the runtime's";
}

TEST(WebUiSettingsRoutes, TheImportPreviewRefusesWhatItCannotRead) {
    Fixture fixture;
    const std::string path = Route("import_preview");
    EXPECT_EQ(fixture.Exchange(Request("POST", path, "{\"format\":\"ini\"}")).status, 400);
    EXPECT_EQ(fixture.Exchange(Request("POST", path, "not json")).status, 400);
    const HttpResponse wrong_format =
        fixture.Exchange(Request("POST", path, "{\"format\":\"json\",\"text\":\"{}\"}"));
    EXPECT_EQ(wrong_format.status, 400);
    EXPECT_EQ(TextOf(ParseBody(wrong_format), "error"), "unsupported_format");
    EXPECT_EQ(fixture.runtime.import_reads, 0) << "nothing reached the runtime";
}

TEST(WebUiSettingsRoutes, ABodyOverTheLimitIsRefusedNotTruncated) {
    Fixture fixture;
    const HttpResponse too_large =
        fixture.Exchange(Request("POST", Route("import_preview"), std::string(kMaxImportBodyBytes + 1, 'x')));
    EXPECT_EQ(too_large.status, 413);
    EXPECT_EQ(TextOf(ParseBody(too_large), "error"), "body_too_large");
    EXPECT_EQ(fixture.runtime.import_reads, 0);

    const HttpResponse draft_too_large =
        fixture.Exchange(Request("POST", Route("draft"), std::string(kMaxEditBodyBytes + 1, 'x')));
    EXPECT_EQ(draft_too_large.status, 413);
}

TEST(WebUiSettingsRoutes, TheDraftValidatesTheDocumentTheChangeWouldWrite) {
    Fixture fixture;
    fixture.runtime.snapshot_settings.available = true;
    fixture.runtime.snapshot_settings.json = SnapshotDocument();
    fixture.runtime.import_settings.available = true;
    fixture.runtime.import_settings.json = ImportDocument();
    const HttpResponse response =
        fixture.Exchange(Request("POST", Route("draft"), "{\"values\":{\"Video.fps\":\"90\"}}"));

    EXPECT_EQ(response.status, 200);
    EXPECT_EQ(response.body, "{\"ok\":true}");
    // The validated document is the whole settings file as the change leaves it: every other stored key is still
    // there, and a profile's override keeps its own section.
    const std::string& text = fixture.runtime.last_import_text;
    EXPECT_NE(text.find("[Video]\r\nfps=90\r\n"), std::string::npos) << text;
    EXPECT_NE(text.find("output_dir=Out"), std::string::npos) << text;
    EXPECT_NE(text.find("[Profile.hots]\r\nVideo.encoder=av1\r\n"), std::string::npos) << text;
}

// A numbered audio source's section carries a dot of its own ("[SystemAudio.1]"), so its addresses are split after the
// member's number. Splitting at the first dot used to rebuild a stored "[SystemAudio.1] track=11" as a key "1.track"
// of "[SystemAudio]" in every draft document, and a new source's edit landed in the wrong section too.
TEST(WebUiSettingsRoutes, ADraftKeepsANumberedSourceInItsOwnSection) {
    Fixture fixture;
    fixture.runtime.snapshot_settings.available = true;
    fixture.runtime.snapshot_settings.json =
        "{\"revision\":4,\"values\":{\"SystemAudio.track\":\"1\",\"SystemAudio.1.enabled\":\"true\","
        "\"SystemAudio.1.track\":\"11\"},\"profiles\":[],\"effective\":{\"global\":{}}}";
    fixture.runtime.import_settings.available = true;
    fixture.runtime.import_settings.json = ImportDocument();
    const HttpResponse response = fixture.Exchange(Request(
        "POST", Route("draft"),
        "{\"values\":{\"Microphone.2.enabled\":\"true\",\"Microphone.2.track\":\"2,22\"},"
        "\"removed\":[\"SystemAudio.1.track\"]}"));

    EXPECT_EQ(response.status, 200) << response.body;
    const std::string& text = fixture.runtime.last_import_text;
    EXPECT_NE(text.find("[SystemAudio]\r\ntrack=1\r\n"), std::string::npos) << text;
    EXPECT_NE(text.find("[SystemAudio.1]\r\nenabled=true\r\n"), std::string::npos) << text;
    EXPECT_EQ(text.find("track=11"), std::string::npos) << "the removed key left its own section: " << text;
    EXPECT_NE(text.find("[Microphone.2]\r\nenabled=true\r\ntrack=2,22\r\n"), std::string::npos) << text;
    EXPECT_EQ(text.find("1.track"), std::string::npos) << text;
    EXPECT_EQ(text.find("2.enabled"), std::string::npos) << text;
}

TEST(WebUiSettingsRoutes, TheDraftAnswersTheRuntimesDiagnosticsAsA422) {
    Fixture fixture;
    fixture.runtime.snapshot_settings.available = true;
    fixture.runtime.snapshot_settings.json = SnapshotDocument();
    fixture.runtime.import_settings.available = true;
    fixture.runtime.import_settings.json = ImportDocument();
    fixture.runtime.import_settings.diagnostics = {SettingsDiagnostic{true, "Video.fps", "is not a number"}};
    const HttpResponse response =
        fixture.Exchange(Request("POST", Route("draft"), "{\"values\":{\"Video.fps\":\"bogus\"}}"));

    EXPECT_EQ(response.status, 422);
    const JsonValue document = ParseBody(response);
    const JsonValue diagnostic = ItemOf(document, "diagnostics", 0);
    EXPECT_EQ(TextOf(diagnostic, "severity"), "error");
    EXPECT_EQ(TextOf(diagnostic, "key"), "Video.fps");
    EXPECT_EQ(TextOf(diagnostic, "message"), "is not a number");
}

TEST(WebUiSettingsRoutes, AChangeTheDocumentCannotHoldIsRefusedOnItsRow) {
    Fixture fixture;
    fixture.runtime.snapshot_settings.available = true;
    fixture.runtime.snapshot_settings.json = SnapshotDocument();
    const std::string path = Route("draft");

    const HttpResponse no_section = fixture.Exchange(Request("POST", path, "{\"values\":{\"fps\":\"90\"}}"));
    EXPECT_EQ(no_section.status, 422);
    EXPECT_EQ(TextOf(ItemOf(ParseBody(no_section), "diagnostics", 0), "key"), "fps");

    EXPECT_EQ(fixture.Exchange(Request("POST", path, "{\"values\":{\"Video.fps\":\"90\\n30\"}}")).status, 422)
        << "a value is one line of text";

    const HttpResponse profile_key =
        fixture.Exchange(Request("POST", path, "{\"values\":{\"Profile.hots.process\":\"game.exe\"}}"));
    EXPECT_EQ(profile_key.status, 422) << "a profile address belongs in a profile change";

    const HttpResponse unknown_profile =
        fixture.Exchange(Request("POST", path, "{\"profile\":\"nope\",\"values\":{\"Video.fps\":\"90\"}}"));
    EXPECT_EQ(unknown_profile.status, 422);
    EXPECT_EQ(TextOf(ItemOf(ParseBody(unknown_profile), "diagnostics", 0), "key"), "")
        << "a diagnostic without a row belongs in the apply bar";

    EXPECT_EQ(fixture.runtime.import_reads, 0) << "none of these reached the runtime";
}

TEST(WebUiSettingsRoutes, AProfileChangeAddressesThatProfilesSection) {
    Fixture fixture;
    fixture.runtime.snapshot_settings.available = true;
    fixture.runtime.snapshot_settings.json = SnapshotDocument();
    fixture.runtime.import_settings.available = true;
    fixture.runtime.import_settings.json = ImportDocument();
    const HttpResponse response = fixture.Exchange(Request(
        "POST", Route("draft"), "{\"profile\":\"hots\",\"values\":{\"Video.encoder\":\"hevc\"}}"));

    EXPECT_EQ(response.status, 200);
    const std::string& text = fixture.runtime.last_import_text;
    EXPECT_NE(text.find("[Profile.hots]\r\nVideo.encoder=hevc\r\n"), std::string::npos) << text;
    EXPECT_NE(text.find("[Video]\r\nfps=60\r\n"), std::string::npos) << text
        << "the global section is the one the file holds";
}

TEST(WebUiSettingsRoutes, TheApplySendsTheChangeAndAnswersThePublishedRevision) {
    Fixture fixture;
    fixture.runtime.snapshot_settings.available = true;
    fixture.runtime.snapshot_settings.json = SnapshotDocument();
    fixture.runtime.apply_result = SettingsApplyResult{};
    fixture.runtime.apply_result.outcome = SettingsApplyOutcome::Applied;
    fixture.runtime.apply_result.revision = 8;
    fixture.runtime.apply_result.request = 42;
    const HttpResponse response = fixture.Exchange(
        Request("POST", Route("apply"),
                "{\"base_revision\":7,\"values\":{\"Video.fps\":\"90\"},\"removed\":[\"Video.encoder\"]}"));

    EXPECT_EQ(response.status, 200);
    EXPECT_EQ(response.body, "{\"revision\":8,\"request\":42}");
    EXPECT_EQ(fixture.runtime.applies, 1);
    EXPECT_EQ(fixture.runtime.last_change.base_revision, 7u);
    EXPECT_EQ(fixture.runtime.last_change.profile, "global");
    ASSERT_EQ(fixture.runtime.last_change.values.size(), 1u);
    EXPECT_EQ(fixture.runtime.last_change.values[0].key, "Video.fps");
    EXPECT_EQ(fixture.runtime.last_change.values[0].value, "90");
    ASSERT_EQ(fixture.runtime.last_change.removed.size(), 1u);
    EXPECT_EQ(fixture.runtime.last_change.removed[0], "Video.encoder");
}

TEST(WebUiSettingsRoutes, TheApplyAnswersAConflictWithWhereTheSettingsAreNow) {
    Fixture fixture;
    fixture.runtime.snapshot_settings.available = true;
    fixture.runtime.snapshot_settings.json = SnapshotDocument();
    fixture.runtime.apply_result.outcome = SettingsApplyOutcome::Conflict;
    fixture.runtime.apply_result.revision = 11;
    const HttpResponse response =
        fixture.Exchange(Request("POST", Route("apply"), "{\"base_revision\":7,\"values\":{\"Video.fps\":\"90\"}}"));

    EXPECT_EQ(response.status, 409);
    const JsonValue document = ParseBody(response);
    EXPECT_EQ(TextOf(document, "error"), "conflict");
    EXPECT_EQ(NumberOf(document, "revision"), 11.0);
    EXPECT_FALSE(TextOf(document, "message").empty());
}

TEST(WebUiSettingsRoutes, TheApplyAnswersTheRuntimesRefusalAndItsAbsence) {
    Fixture fixture;
    fixture.runtime.snapshot_settings.available = true;
    fixture.runtime.snapshot_settings.json = SnapshotDocument();
    const std::string path = Route("apply");

    fixture.runtime.apply_result.outcome = SettingsApplyOutcome::Refused;
    fixture.runtime.apply_result.diagnostics = {SettingsDiagnostic{true, "Video.encoder", "unknown encoder"}};
    const HttpResponse refused =
        fixture.Exchange(Request("POST", path, "{\"base_revision\":7,\"values\":{\"Video.encoder\":\"bogus\"}}"));
    EXPECT_EQ(refused.status, 422);
    EXPECT_EQ(TextOf(ItemOf(ParseBody(refused), "diagnostics", 0), "key"), "Video.encoder");

    fixture.runtime.apply_result.outcome = SettingsApplyOutcome::Unavailable;
    fixture.runtime.apply_result.message = "The settings file could not be written.";
    const HttpResponse unavailable =
        fixture.Exchange(Request("POST", path, "{\"base_revision\":7,\"values\":{\"Video.fps\":\"90\"}}"));
    EXPECT_EQ(unavailable.status, 503);
    EXPECT_EQ(TextOf(ParseBody(unavailable), "message"), "The settings file could not be written.");
}

TEST(WebUiSettingsRoutes, TheApplyNeedsARevisionAndSomethingToChange) {
    Fixture fixture;
    fixture.runtime.snapshot_settings.available = true;
    fixture.runtime.snapshot_settings.json = SnapshotDocument();
    const std::string path = Route("apply");

    EXPECT_EQ(fixture.Exchange(Request("POST", path, "{\"values\":{\"Video.fps\":\"90\"}}")).status, 400);
    EXPECT_EQ(fixture.Exchange(Request("POST", path, "{\"base_revision\":1}")).status, 400);
    EXPECT_EQ(fixture.Exchange(Request("POST", path, "{\"base_revision\":-1,\"values\":{\"Video.fps\":\"1\"}}")).status,
              400);
    EXPECT_EQ(fixture.runtime.applies, 0) << "a request the route refuses never reaches the runtime";
}

// A value or a name longer than the settings API accepts is refused on its own row, with the limit in the message:
// the page can point at the field, which a status it only got after queueing could not.
TEST(WebUiSettingsRoutes, AnOversizedValueOrNameIsRefusedOnItsRowBeforeTheRuntimeSeesIt) {
    Fixture fixture;
    fixture.runtime.snapshot_settings.available = true;
    fixture.runtime.snapshot_settings.json = SnapshotDocument();
    const std::string too_long(kMaxValueBytes + 1, 'a');
    const HttpResponse response =
        fixture.Exchange(Request("POST", Route("apply"),
                                 "{\"base_revision\":4,\"values\":{\"Video.fps\":\"" + too_long + "\"}}"));

    EXPECT_EQ(response.status, 422);
    const JsonValue document = ParseBody(response);
    const JsonValue* diagnostics = document.Member("diagnostics");
    ASSERT_NE(diagnostics, nullptr);
    ASSERT_EQ(diagnostics->items.size(), 1u) << "one row is wrong, one diagnostic";
    EXPECT_EQ(TextOf(diagnostics->items[0], "key"), "Video.fps");
    EXPECT_EQ(TextOf(diagnostics->items[0], "severity"), "error");
    const std::string message = TextOf(diagnostics->items[0], "message");
    EXPECT_NE(message.find(std::to_string(kMaxValueBytes)), std::string::npos) << message;
    EXPECT_EQ(fixture.runtime.applies, 0) << "a value the API cannot hold never reaches the runtime";

    // A NAME over the API's bound takes the same route: refused on its row, before the runtime sees the edit.
    const std::string long_name(kMaxNameBytes + 1, 'a');
    const std::string address = "Video." + long_name;
    const HttpResponse name_response = fixture.Exchange(
        Request("POST", Route("apply"), "{\"base_revision\":4,\"values\":{\"" + address + "\":\"90\"}}"));
    EXPECT_EQ(name_response.status, 422);
    const JsonValue name_document = ParseBody(name_response);
    const JsonValue* name_diagnostics = name_document.Member("diagnostics");
    ASSERT_NE(name_diagnostics, nullptr);
    ASSERT_EQ(name_diagnostics->items.size(), 1u) << "one row is wrong, one diagnostic";
    EXPECT_EQ(TextOf(name_diagnostics->items[0], "key"), address);
    EXPECT_EQ(TextOf(name_diagnostics->items[0], "severity"), "error");
    const std::string name_message = TextOf(name_diagnostics->items[0], "message");
    EXPECT_NE(name_message.find(std::to_string(kMaxNameBytes)), std::string::npos) << name_message;
    EXPECT_EQ(fixture.runtime.applies, 0) << "a name the API cannot hold never reaches the runtime";
}

// A commit that writes nothing publishes nothing, so the answer carries the revision the runtime reports, which is the
// base the page sent. Answering base_revision + 1 here is what put a page one revision ahead of the store.
TEST(WebUiSettingsRoutes, AnApplyThatPublishesNothingAnswersTheRevisionTheStoreHolds) {
    Fixture fixture;
    fixture.runtime.snapshot_settings.available = true;
    fixture.runtime.snapshot_settings.json = SnapshotDocument();
    fixture.runtime.apply_result = SettingsApplyResult{};
    fixture.runtime.apply_result.outcome = SettingsApplyOutcome::Applied;
    fixture.runtime.apply_result.revision = 4;  // the page's base: the store did not move
    fixture.runtime.apply_result.request = 9;
    const HttpResponse response = fixture.Exchange(
        Request("POST", Route("apply"), "{\"base_revision\":4,\"removed\":[\"Overlay.position\"]}"));

    EXPECT_EQ(response.status, 200);
    EXPECT_EQ(response.body, "{\"revision\":4,\"request\":9}");
    EXPECT_EQ(fixture.runtime.applies, 1);
}

TEST(WebUiSettingsRoutes, ThePathsAnswerNamesTheSixFolders) {
    Fixture fixture;
    fixture.runtime.paths_known = true;
    fixture.runtime.settings_paths.config_path = "C:/package/config.ini";
    fixture.runtime.settings_paths.output_dir = "D:/Out";
    fixture.runtime.settings_paths.replay_dir = "D:/Replay";
    fixture.runtime.settings_paths.screenshot_dir = "";
    fixture.runtime.settings_paths.benchmark_dir = "D:/Bench";
    fixture.runtime.settings_paths.session_log_dir = "C:/package/logs";
    const HttpResponse response = fixture.Exchange(Request("GET", Route("paths")));

    EXPECT_EQ(response.status, 200);
    const JsonValue document = ParseBody(response);
    EXPECT_EQ(TextOf(document, "config_path"), "C:/package/config.ini");
    EXPECT_EQ(TextOf(document, "output_dir"), "D:/Out");
    EXPECT_EQ(TextOf(document, "replay_dir"), "D:/Replay");
    EXPECT_EQ(TextOf(document, "screenshot_dir"), "") << "an unset folder stays empty, never a made-up default";
    EXPECT_EQ(TextOf(document, "benchmark_dir"), "D:/Bench");
    EXPECT_EQ(TextOf(document, "session_log_dir"), "C:/package/logs");
}

TEST(WebUiSettingsRoutes, AnAddressOutsideTheSettingsNamespaceIsNotOurs) {
    Fixture fixture;
    HttpResponse response;
    EXPECT_FALSE(fixture.routes.Handle(Request("GET", "api/v1/status"), "api/v1/status", response));
    EXPECT_FALSE(fixture.routes.Handle(Request("GET", "api/v1/settings"), "api/v1/settings", response));
    EXPECT_EQ(response.status, 200) << "an unhandled path leaves the answer to the router";
}

// The wiring the router owns: a settings path reaches the routes, and an unknown one still answers its own 404.
TEST(WebUiSettingsRoutes, TheRouterServesTheSettingsPaths) {
    FakeRuntime runtime;
    runtime.paths_known = true;
    runtime.settings_paths.config_path = "C:/package/config.ini";
    MemoryPreferencesStore preferences;
    AssetBundle assets;
    std::string error;
    ASSERT_TRUE(assets.Parse(PackBundleForTest({{"index.html", "<html></html>"}}), error)) << error;
    WebUiRouter router(runtime, assets, preferences);
    RouteContext context;
    context.api_version = "2.3";

    HttpResponse served;
    EXPECT_EQ(router.Handle(Request("GET", Route("paths")), context, served), RouteOutcome::Handled);
    EXPECT_EQ(served.status, 200);
    EXPECT_EQ(TextOf(ParseBody(served), "config_path"), "C:/package/config.ini");

    HttpResponse missing;
    EXPECT_EQ(router.Handle(Request("GET", Route("nonsense")), context, missing), RouteOutcome::Handled);
    EXPECT_EQ(missing.status, 404);
}

TEST(WebUiSettingsRoutes, TheSchemaAnswerHandlesTheFullRuntimeSchemaDocument) {
    size_t needed = 0;
    ASSERT_EQ(ce_settings_describe(nullptr, 0, &needed), CE_OK);
    ASSERT_GT(needed, 2u);
    std::string raw(needed, '\0');
    ASSERT_EQ(ce_settings_describe(raw.data(), raw.size(), &needed), CE_OK);
    raw.resize(needed - 1);

    Fixture fixture;
    fixture.runtime.describe_settings.available = true;
    fixture.runtime.describe_settings.revision = 3;
    fixture.runtime.describe_settings.json = raw;
    const HttpResponse response = fixture.Exchange(Request("GET", Route("schema")));

    ASSERT_EQ(response.status, 200) << response.body;
    JsonValue parsed;
    JsonLimits limits;
    limits.max_bytes = response.body.size() + 1;
    limits.max_values = response.body.size() + 1;
    const auto parse = ParseJson(response.body, parsed, limits);
    ASSERT_TRUE(parse.ok()) << ce::frontend::webui::JsonParseErrorMessage(parse.error);
    EXPECT_EQ(NumberOf(parsed, "revision"), 3.0);
    const JsonValue* schema = parsed.Member("schema");
    ASSERT_NE(schema, nullptr);
    EXPECT_EQ(schema->kind, JsonKind::Array);
    EXPECT_GT(schema->items.size(), 50u);
}

TEST(WebUiSettingsRoutes, TheApplyLogsRevisionTransitionsConflictsAndRefusals) {
    FakeRuntime runtime;
    runtime.snapshot_settings.available = true;
    runtime.snapshot_settings.json = SnapshotDocument();
    std::vector<std::string> lines;
    WebUiSettingsRoutes routes(runtime, [&lines](int32_t, const std::string& line) { lines.push_back(line); });

    runtime.apply_result.outcome = SettingsApplyOutcome::Applied;
    runtime.apply_result.revision = 8;
    runtime.apply_result.request = 1;
    HttpResponse ok_response;
    ASSERT_TRUE(routes.Handle(
        Request("POST", Route("apply"),
                "{\"base_revision\":7,\"values\":{\"Streaming.stream_key\":\"super-secret-value\"}}"),
        Route("apply"), ok_response));
    EXPECT_EQ(ok_response.status, 200);
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_NE(lines[0].find("[WebUI.Settings] apply: 1 key(s), revision 7 -> 8"), std::string::npos) << lines[0];
    EXPECT_EQ(lines[0].find("super-secret-value"), std::string::npos);

    runtime.apply_result.outcome = SettingsApplyOutcome::Conflict;
    runtime.apply_result.revision = 12;
    HttpResponse conflict_response;
    ASSERT_TRUE(routes.Handle(Request("POST", Route("apply"), "{\"base_revision\":8,\"values\":{\"Video.fps\":\"60\"}}"),
                              Route("apply"), conflict_response));
    EXPECT_EQ(conflict_response.status, 409);
    ASSERT_EQ(lines.size(), 2u);
    EXPECT_NE(lines[1].find("[WebUI.Settings] apply conflict: base 8, current 12"), std::string::npos) << lines[1];

    runtime.apply_result.outcome = SettingsApplyOutcome::Refused;
    runtime.apply_result.diagnostics = {SettingsDiagnostic{true, "Video.fps", "out of range"}};
    HttpResponse refused_response;
    ASSERT_TRUE(routes.Handle(Request("POST", Route("apply"), "{\"base_revision\":12,\"values\":{\"Video.fps\":\"0\"}}"),
                              Route("apply"), refused_response));
    EXPECT_EQ(refused_response.status, 422);
    ASSERT_EQ(lines.size(), 3u);
    EXPECT_NE(lines[2].find("[WebUI.Settings] apply refused (1 diagnostic(s))"), std::string::npos) << lines[2];
}

TEST(WebUiSettingsRoutes, PickFolderAsksTheAgentAndHandlesSelectionCancelAndAbsence) {
    struct StubAgent final : ce::frontend::agent::AgentLink {
        ce::frontend::agent::AgentStatus status = ce::frontend::agent::AgentStatus::Ok;
        std::string reply_string;
        std::string last_start;
        int64_t last_flags = -1;
        ce::frontend::agent::AgentFrame Call(const ce::frontend::agent::AgentFrame& req) override {
            last_start = req.strings.empty() ? std::string() : req.strings.front();
            last_flags = req.fields.empty() ? -1 : req.fields.front();
            ce::frontend::agent::AgentFrame out;
            out.request_id = req.request_id;
            out.op = req.op;
            out.status = status;
            if (!reply_string.empty())
                out.strings.push_back(reply_string);
            return out;
        }
    };

    Fixture fixture;
    // Without an agent, answers 503.
    EXPECT_EQ(fixture.Exchange(Request("POST", Route("pick_folder"), "{}")).status, 503);
    EXPECT_EQ(fixture.Exchange(Request("GET", Route("pick_folder"))).status, 405);

    StubAgent agent;
    fixture.runtime.SetAgentLink(&agent);
    fixture.runtime.paths_known = true;
    fixture.runtime.settings_paths.output_dir = "D:\\Captures";

    // First empty folder pick before any folder was remembered falls back to resolved output_dir.
    agent.reply_string.clear();
    const HttpResponse initial_cancel = fixture.Exchange(Request("POST", Route("pick_folder"), "{}"));
    EXPECT_EQ(initial_cancel.status, 200);
    EXPECT_EQ(agent.last_start, "D:\\Captures");
    EXPECT_EQ(agent.last_flags, 0);
    bool cancelled = false;
    const JsonValue initial_cancel_doc = ParseBody(initial_cancel);
    ASSERT_TRUE(initial_cancel_doc.GetBool("cancelled", cancelled));
    EXPECT_TRUE(cancelled);
    EXPECT_EQ(TextOf(initial_cancel_doc, "path"), "");

    // Selected folder is remembered for subsequent empty folder picks.
    agent.reply_string = "E:\\Videos";
    const HttpResponse picked = fixture.Exchange(Request("POST", Route("pick_folder"), "{\"start\":\"D:\\\\Custom\"}"));
    EXPECT_EQ(picked.status, 200);
    EXPECT_EQ(agent.last_start, "D:\\Custom");
    EXPECT_EQ(agent.last_flags, 0);
    const JsonValue picked_doc = ParseBody(picked);
    cancelled = true;
    ASSERT_TRUE(picked_doc.GetBool("cancelled", cancelled));
    EXPECT_FALSE(cancelled);
    EXPECT_EQ(TextOf(picked_doc, "path"), "E:\\Videos");

    // Subsequent empty folder pick uses the remembered folder rather than falling back to output_dir.
    agent.reply_string.clear();
    const HttpResponse remembered_folder = fixture.Exchange(Request("POST", Route("pick_folder"), "{}"));
    EXPECT_EQ(remembered_folder.status, 200);
    EXPECT_EQ(agent.last_start, "E:\\Videos");
    EXPECT_EQ(agent.last_flags, 0);

    // DLL picker forwards kPickDll and does not fall back to the recordings folder when start is empty.
    agent.reply_string = "C:\\Tools\\DLSS\\nvngx_dlss.dll";
    const HttpResponse dll_resp = fixture.Exchange(Request("POST", Route("pick_folder"), "{\"kind\":\"dll\"}"));
    EXPECT_EQ(dll_resp.status, 200);
    EXPECT_EQ(agent.last_flags, ce::frontend::agent::kPickDll);
    EXPECT_EQ(agent.last_start, "");
    const JsonValue dll_doc = ParseBody(dll_resp);
    ASSERT_TRUE(dll_doc.GetBool("cancelled", cancelled));
    EXPECT_FALSE(cancelled);
    EXPECT_EQ(TextOf(dll_doc, "path"), "C:\\Tools\\DLSS\\nvngx_dlss.dll");

    // Next empty DLL pick starts in the parent folder of the last opened DLL file.
    agent.reply_string.clear();
    const HttpResponse dll_remembered = fixture.Exchange(Request("POST", Route("pick_folder"), "{\"kind\":\"dll\"}"));
    EXPECT_EQ(dll_remembered.status, 200);
    EXPECT_EQ(agent.last_flags, ce::frontend::agent::kPickDll);
    EXPECT_EQ(agent.last_start, "C:\\Tools\\DLSS");

    // Explicit start path still takes precedence over the remembered folder, and cancel preserves memory.
    const HttpResponse dll_explicit = fixture.Exchange(
        Request("POST", Route("pick_folder"), "{\"kind\":\"dll\",\"start\":\"D:\\\\Mods\\\\opti.dll\"}"));
    EXPECT_EQ(dll_explicit.status, 200);
    EXPECT_EQ(agent.last_start, "D:\\Mods\\opti.dll");
    const HttpResponse dll_still_remembered =
        fixture.Exchange(Request("POST", Route("pick_folder"), "{\"kind\":\"dll\"}"));
    EXPECT_EQ(dll_still_remembered.status, 200);
    EXPECT_EQ(agent.last_start, "C:\\Tools\\DLSS");

    // Unknown picker kind is refused before calling the agent.
    const HttpResponse bad_kind = fixture.Exchange(Request("POST", Route("pick_folder"), "{\"kind\":\"exe\"}"));
    EXPECT_EQ(bad_kind.status, 400);
    EXPECT_EQ(TextOf(ParseBody(bad_kind), "error"), "invalid_body");
}

}  // namespace
