// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The settings routes of webui_settings_api.h (see webui_settings_routes.h for what they own).
#include "frontend/webui/webui_settings_routes.h"

#include "frontend/agent/agent_link.h"
#include "frontend/agent/agent_protocol.h"
#include "frontend/webui/webui_ini_names.h"
#include "frontend/webui/webui_json.h"
#include "frontend/webui/webui_router.h"
#include "frontend/webui/webui_settings_api.h"

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ce::frontend::webui {
namespace {

// The six paths as the router hands them over: relative to the session prefix and without the leading '/'.
constexpr std::string_view kSchemaPath = settings_api::kSchemaPath.substr(1);
constexpr std::string_view kSnapshotPath = settings_api::kSnapshotPath.substr(1);
constexpr std::string_view kDraftPath = settings_api::kDraftPath.substr(1);
constexpr std::string_view kApplyPath = settings_api::kApplyPath.substr(1);
constexpr std::string_view kImportPreviewPath = settings_api::kImportPreviewPath.substr(1);
constexpr std::string_view kPathsPath = settings_api::kPathsPath.substr(1);
constexpr std::string_view kPickFolderPath = settings_api::kPickFolderPath.substr(1);

enum class SettingsRoute { None, Schema, Snapshot, Draft, Apply, ImportPreview, Paths, PickFolder };

SettingsRoute RouteFor(std::string_view path) {
    if (path == kSchemaPath)
        return SettingsRoute::Schema;
    if (path == kSnapshotPath)
        return SettingsRoute::Snapshot;
    if (path == kDraftPath)
        return SettingsRoute::Draft;
    if (path == kApplyPath)
        return SettingsRoute::Apply;
    if (path == kImportPreviewPath)
        return SettingsRoute::ImportPreview;
    if (path == kPathsPath)
        return SettingsRoute::Paths;
    if (path == kPickFolderPath)
        return SettingsRoute::PickFolder;
    return SettingsRoute::None;
}

bool IsReadMethod(std::string_view method) {
    return method == "GET" || method == "HEAD";
}

// The document rebuild below matches a stored address against the section headers the file spells, byte for byte: that
// is text a snapshot already holds, not a name a caller brought, so the trimmed and case-insensitive comparison of
// webui_ini_names.h is not the one to use.
bool StartsWith(std::string_view text, std::string_view prefix) {
    return text.size() >= prefix.size() && text.substr(0, prefix.size()) == prefix;
}

void WriteAnswer(HttpResponse& out, const JsonWriter& writer) {
    if (!writer.complete()) {
        WebUiRouter::WriteError(out, 500, "internal", "The server could not build the answer.");
        return;
    }
    out.status = 200;
    out.SetHeader("Content-Type", "application/json; charset=utf-8");
    out.body = writer.str();
}

// What a runtime without a settings store answers: the uniform refusal with the contract's status.
void WriteUnavailable(HttpResponse& out) {
    WebUiRouter::WriteError(out, 503, "unavailable", "Settings storage is unavailable right now.");
}

void WriteDocument(HttpResponse& out, const SettingsDocument& document) {
    // The runtime wrote the document for the page: it is answered byte for byte, never re-encoded, so a value the
    // settings file holds cannot be escaped twice or not at all.
    if (document.json.empty()) {
        WriteUnavailable(out);
        return;
    }
    out.status = 200;
    out.SetHeader("Content-Type", "application/json; charset=utf-8");
    out.body = document.json;
}

void WriteDiagnostics(JsonWriter& writer, const std::vector<SettingsDiagnostic>& diagnostics) {
    writer.BeginArray();
    for (const SettingsDiagnostic& diagnostic : diagnostics) {
        writer.BeginObject();
        writer.Key("severity");
        writer.String(diagnostic.error ? "error" : "warning");
        writer.Key("key");
        writer.String(diagnostic.key);
        writer.Key("message");
        writer.String(diagnostic.message);
        writer.EndObject();
    }
    writer.EndArray();
}

// The contract's 422 answer: the diagnostics that refused the change, on the rows they belong to.
void WriteRefusal(HttpResponse& out, const std::vector<SettingsDiagnostic>& diagnostics) {
    JsonWriter writer(diagnostics.size() * 128 + 32);
    writer.BeginObject();
    writer.Key("diagnostics");
    WriteDiagnostics(writer, diagnostics);
    writer.EndObject();
    if (!writer.complete()) {
        WebUiRouter::WriteError(out, 500, "internal", "The server could not build the answer.");
        return;
    }
    out.status = 422;
    out.SetHeader("Content-Type", "application/json; charset=utf-8");
    out.body = writer.str();
}

bool HasError(const std::vector<SettingsDiagnostic>& diagnostics) {
    return std::any_of(diagnostics.begin(), diagnostics.end(),
                       [](const SettingsDiagnostic& diagnostic) { return diagnostic.error; });
}

// The bounded JSON body of one settings request, or a written refusal.
bool ReadRequestJson(const HttpRequest& request, size_t limit, JsonValue& out, HttpResponse& response) {
    if (request.body.size() > limit) {
        WebUiRouter::WriteError(response, 413, "body_too_large", "That request is larger than this address accepts.");
        return false;
    }
    JsonLimits limits;
    limits.max_bytes = limit;
    if (!ParseJson(request.body, out, limits).ok()) {
        WebUiRouter::WriteError(response, 400, "invalid_body", "The request body was not valid JSON.");
        return false;
    }
    return true;
}

// One change set of the contract's shape: {"base_revision":N,"profile":"global","values":{...},"removed":[...]}.
// A draft has no base revision (nothing is written); an apply requires it.
bool ReadChange(const JsonValue& body, bool require_base_revision, SettingsChange& out, HttpResponse& response) {
    std::string profile = std::string(settings_api::kGlobalProfile);
    if (const JsonValue* member = body.Member("profile")) {
        if (member->kind != JsonKind::String) {
            WebUiRouter::WriteError(response, 400, "invalid_body", "\"profile\" must be a profile name.");
            return false;
        }
        if (!member->text.empty())
            profile = member->text;
    }
    out.profile = profile;
    if (require_base_revision) {
        int64_t revision = 0;
        if (!body.GetInt("base_revision", revision) || revision < 0) {
            WebUiRouter::WriteError(response, 400, "invalid_body",
                                    "Say which settings revision the change was made against.");
            return false;
        }
        out.base_revision = static_cast<uint64_t>(revision);
    }
    if (const JsonValue* values = body.Member("values")) {
        if (values->kind != JsonKind::Object) {
            WebUiRouter::WriteError(response, 400, "invalid_body", "\"values\" must be an object.");
            return false;
        }
        for (const auto& member : values->members) {
            if (member.second.kind != JsonKind::String) {
                WebUiRouter::WriteError(response, 400, "invalid_body", "Every setting value must be text.");
                return false;
            }
            out.values.push_back(SettingEdit{member.first, member.second.text});
        }
    }
    if (const JsonValue* removed = body.Member("removed")) {
        if (removed->kind != JsonKind::Array) {
            WebUiRouter::WriteError(response, 400, "invalid_body", "\"removed\" must be a list of keys.");
            return false;
        }
        for (const JsonValue& item : removed->items) {
            if (item.kind != JsonKind::String) {
                WebUiRouter::WriteError(response, 400, "invalid_body", "Every removed key must be text.");
                return false;
            }
            out.removed.push_back(item.text);
        }
    }
    return true;
}

// What the draft and the apply need from a snapshot document: the stored text per address, and the profile names, so
// a change set can be layered over the document it edits and a profile name can be checked against what exists.
struct SnapshotView {
    std::vector<SettingEdit> values;
    std::vector<std::string> profiles;
};

bool ReadSnapshotView(const std::string& json, SnapshotView& out) {
    JsonLimits limits;
    limits.max_bytes = json.size() + 1;
    limits.max_depth = 8;
    limits.max_values = 1u << 20;  // one value per stored key; the byte cap bounds it
    JsonValue document;
    if (!ParseJson(json, document, limits).ok())
        return false;
    const JsonValue* values = document.Member("values");
    if (!values || values->kind != JsonKind::Object)
        return false;
    for (const auto& member : values->members) {
        if (member.second.kind == JsonKind::String)
            out.values.push_back(SettingEdit{member.first, member.second.text});
    }
    if (const JsonValue* profiles = document.Member("profiles")) {
        if (profiles->kind == JsonKind::Array) {
            for (const JsonValue& item : profiles->items) {
                std::string name;
                if (item.GetString("name", name))
                    out.profiles.push_back(name);
            }
        }
    }
    return true;
}

// A diagnostic of the route's own layer: it names the row it is about and says what to change.
SettingsDiagnostic Refuse(std::string key, std::string message) {
    SettingsDiagnostic diagnostic;
    diagnostic.error = true;
    diagnostic.key = std::move(key);
    diagnostic.message = std::move(message);
    return diagnostic;
}

// One name as long as the settings API accepts one: a longer name is refused here, on the row it belongs to and with
// the limit named, because the API would refuse the queued edit and the page would have no row to fix.
void CheckNameLength(std::vector<SettingsDiagnostic>& out, const std::string& address, std::string_view name) {
    if (name.size() <= settings_api::kMaxNameBytes)
        return;
    out.push_back(Refuse(address, "This name is longer than config.ini allows (" +
                                      std::to_string(settings_api::kMaxNameBytes) + " bytes at most)."));
}

// Checks a change set against the profile the page named and the addresses config.ini can hold, and normalizes a
// "global" spelling in any case to the one the runtime addresses. Both callers answer 422 with what it collected.
void CheckChange(SettingsChange& change, const SnapshotView& view, std::vector<SettingsDiagnostic>& out) {
    const bool global = ini_names::NamesEqual(change.profile, settings_api::kGlobalProfile);
    if (global)
        change.profile = std::string(settings_api::kGlobalProfile);
    if (!global && !ini_names::ContainsName(view.profiles, change.profile))
        out.push_back(Refuse("", "There is no profile called \"" + change.profile + "\"."));
    // A profile's entries live in its own "Profile.<name>" section, which is the section name every address of the set
    // is written to, so one name covers the whole set.
    const std::string profile_section = ini_names::ProfileSectionName(change.profile);
    const auto check_address = [&out, global, &profile_section](const std::string& address) {
        if (ini_names::NameStartsWith(address, ini_names::kProfileSectionPrefix)) {
            out.push_back(Refuse(address, "This key belongs to a profile; name that profile in the request."));
            return;
        }
        if (!global) {
            // A profile's entries are the keys of its own section: "process" or a qualified "Section.key" override.
            CheckNameLength(out, address, profile_section);
            if (!ini_names::IsWritableName(address)) {
                out.push_back(Refuse(address, "This is not a key config.ini can hold."));
                return;
            }
            CheckNameLength(out, address, address);
            return;
        }
        std::string section;
        std::string key;
        if (!ini_names::SplitSettingAddress(address, section, key)) {
            out.push_back(Refuse(address, "A setting is addressed as Section.key."));
            return;
        }
        CheckNameLength(out, address, section);
        CheckNameLength(out, address, key);
        if (!ini_names::IsWritableName(section) || !ini_names::IsWritableName(key))
            out.push_back(Refuse(address, "This is not a key config.ini can hold."));
    };
    for (const SettingEdit& value : change.values) {
        check_address(value.key);
        if (value.value.size() > settings_api::kMaxValueBytes)
            out.push_back(Refuse(value.key, "This value is longer than config.ini allows (" +
                                                std::to_string(settings_api::kMaxValueBytes) + " bytes at most)."));
        else if (!ini_names::IsWritableValue(value.value))
            out.push_back(Refuse(value.key, "A value is one line of text."));
    }
    for (const std::string& address : change.removed)
        check_address(address);
}

// Where a stored "Section.key" address came from. A profile section's keys may themselves carry a section
// ("Profile.hots.Video.encoder"), so the known profile sections decide those addresses first; every other address is
// split by ini_names::SplitSettingAddress, which keeps a numbered source's member ("SystemAudio.3") in its section.
bool SplitStoredAddress(std::string_view address, const std::vector<std::string>& profile_sections,
                        std::string& section, std::string& key) {
    std::string_view matched;
    for (const std::string& candidate : profile_sections) {
        if (candidate.size() <= matched.size() || !StartsWith(address, candidate) ||
            address.size() <= candidate.size() || address[candidate.size()] != '.') {
            continue;
        }
        matched = candidate;
    }
    if (!matched.empty()) {
        section = std::string(matched);
        key = std::string(address.substr(matched.size() + 1));
        return !key.empty();
    }
    return ini_names::SplitSettingAddress(address, section, key);
}

// One section of a document being rebuilt, in the order the file holds it.
struct SectionLines {
    std::string section;
    std::vector<SettingEdit> lines;
};

// The INI document a change set would write: the stored values, with the change set layered over them. This is what
// the runtime's own loader validates for the draft preview, so the preview sees the same document a commit would.
class DocumentBuilder {
public:
    explicit DocumentBuilder(const std::vector<std::string>& profile_sections) : profile_sections_(profile_sections) {}

    void Seed(const std::vector<SettingEdit>& stored) {
        for (const SettingEdit& value : stored) {
            std::string section;
            std::string key;
            if (SplitStoredAddress(value.key, profile_sections_, section, key))
                Set(section, key, value.value);
        }
    }

    void Set(const std::string& section, const std::string& key, const std::string& value) {
        std::vector<SettingEdit>& lines = LinesOf(section);
        for (SettingEdit& line : lines) {
            if (line.key == key) {
                line.value = value;
                return;
            }
        }
        lines.push_back(SettingEdit{key, value});
    }

    void Remove(const std::string& section, const std::string& key) {
        std::vector<SettingEdit>& lines = LinesOf(section);
        lines.erase(std::remove_if(lines.begin(), lines.end(),
                                   [&key](const SettingEdit& line) { return line.key == key; }),
                    lines.end());
    }

    std::string Text() const {
        std::string text;
        for (const SectionLines& section : sections_) {
            if (section.lines.empty())
                continue;
            text += '[';
            text += section.section;
            text += "]\r\n";
            for (const SettingEdit& line : section.lines) {
                text += line.key;
                text.push_back('=');
                text += line.value;
                text += "\r\n";
            }
        }
        return text;
    }

private:
    std::vector<SettingEdit>& LinesOf(const std::string& section) {
        for (SectionLines& existing : sections_) {
            if (existing.section == section)
                return existing.lines;
        }
        sections_.push_back(SectionLines{section, {}});
        return sections_.back().lines;
    }

    std::vector<std::string> profile_sections_;
    std::vector<SectionLines> sections_;
};

// The "Profile.<name>" sections a snapshot's profiles name, so a stored address can be split at the right dot.
std::vector<std::string> ProfileSections(const SnapshotView& view) {
    std::vector<std::string> sections;
    sections.reserve(view.profiles.size());
    for (const std::string& profile : view.profiles)
        sections.push_back(ini_names::ProfileSectionName(profile));
    // Longest first: a profile name may contain a dot, and the longest match is the one the file holds.
    std::sort(sections.begin(), sections.end(),
              [](const std::string& left, const std::string& right) { return left.size() > right.size(); });
    return sections;
}

// Layers a change set over the stored document. The addresses are already checked, so this cannot fail.
std::string BuildDocumentText(const SnapshotView& view, const SettingsChange& change) {
    const std::vector<std::string> profile_sections = ProfileSections(view);
    DocumentBuilder builder(profile_sections);
    builder.Seed(view.values);
    const bool global = ini_names::NamesEqual(change.profile, settings_api::kGlobalProfile);
    const std::string profile_section = ini_names::ProfileSectionName(change.profile);
    const auto place = [&](const std::string& address, const std::string* value) {
        std::string section = profile_section;
        std::string key = address;
        if (global)
            ini_names::SplitSettingAddress(address, section, key);
        if (value)
            builder.Set(section, key, *value);
        else
            builder.Remove(section, key);
    };
    for (const SettingEdit& item : change.values)
        place(item.key, &item.value);
    for (const std::string& address : change.removed)
        place(address, nullptr);
    return builder.Text();
}

}  // namespace

WebUiSettingsRoutes::WebUiSettingsRoutes(RuntimeFacade& runtime, LogSink log, PreferencesStore* preferences)
    : runtime_(runtime), log_(std::move(log)), preferences_(preferences) {}

void WebUiSettingsRoutes::Log(int32_t level, const std::string& line) const {
    if (log_)
        log_(level, line);
}

bool WebUiSettingsRoutes::Handle(const HttpRequest& request, std::string_view path, HttpResponse& out) {
    if (!path.empty() && path.front() == '/')
        path.remove_prefix(1);
    const SettingsRoute route = RouteFor(path);
    if (route == SettingsRoute::None)
        return false;
    const bool read_only = route == SettingsRoute::Schema || route == SettingsRoute::Snapshot ||
                           route == SettingsRoute::Paths;
    if (read_only && !IsReadMethod(request.method)) {
        WebUiRouter::WriteError(out, 405, "method_not_allowed", "This address only answers GET.");
        return true;
    }
    if (!read_only && request.method != "POST") {
        WebUiRouter::WriteError(out, 405, "method_not_allowed", "This address only accepts POST.");
        return true;
    }
    switch (route) {
        case SettingsRoute::Schema:
            HandleSchema(request, out);
            break;
        case SettingsRoute::Snapshot:
            HandleSnapshot(request, out);
            break;
        case SettingsRoute::Draft:
            HandleDraft(request, out);
            break;
        case SettingsRoute::Apply:
            HandleApply(request, out);
            break;
        case SettingsRoute::ImportPreview:
            HandleImportPreview(request, out);
            break;
        case SettingsRoute::Paths:
            HandlePaths(request, out);
            break;
        case SettingsRoute::PickFolder:
            HandlePickFolder(request, out);
            break;
        case SettingsRoute::None:
            return false;
    }
    return true;
}

void WebUiSettingsRoutes::HandleSchema(const HttpRequest& request, HttpResponse& out) {
    (void)request;
    const SettingsDocument document = runtime_.DescribeSettings();
    if (!document.available) {
        WriteUnavailable(out);
        return;
    }
    // The schema array is the runtime's document; the revision beside it is what the page compares its snapshot with.
    JsonWriter writer(document.json.size() + 64);
    writer.BeginObject();
    writer.Key("revision");
    writer.Unsigned(document.revision);
    writer.Key("schema");
    writer.RawJson(document.json);
    writer.EndObject();
    if (!writer.complete()) {
        Log(2, "[WebUI.Settings] schema response could not be built (" + std::to_string(document.json.size()) +
                   " bytes)");
    }
    WriteAnswer(out, writer);
}

void WebUiSettingsRoutes::HandleSnapshot(const HttpRequest& request, HttpResponse& out) {
    (void)request;
    const SettingsDocument document = runtime_.SnapshotSettings();
    if (!document.available) {
        WriteUnavailable(out);
        return;
    }
    WriteDocument(out, document);
}

void WebUiSettingsRoutes::HandleImportPreview(const HttpRequest& request, HttpResponse& out) {
    JsonValue body;
    if (!ReadRequestJson(request, settings_api::kMaxImportBodyBytes, body, out))
        return;
    std::string format;
    std::string text;
    if (!body.GetString("format", format) || !body.GetString("text", text)) {
        WebUiRouter::WriteError(out, 400, "invalid_body", "Send {\"format\":\"ini\",\"text\":\"<document>\"}.");
        return;
    }
    if (!ini_names::NamesEqual(format, "ini")) {
        // The page converts JSON itself; cengine.dll has no JSON parser and does not import one.
        WebUiRouter::WriteError(out, 400, "unsupported_format", "Only INI documents can be imported here.");
        return;
    }
    const SettingsDocument document = runtime_.ParseSettingsImport(text);
    if (!document.available) {
        WriteUnavailable(out);
        return;
    }
    // A preview answers 200 even when the document has errors: showing them is the point.
    WriteDocument(out, document);
}

void WebUiSettingsRoutes::HandleDraft(const HttpRequest& request, HttpResponse& out) {
    JsonValue body;
    if (!ReadRequestJson(request, settings_api::kMaxEditBodyBytes, body, out))
        return;
    SettingsChange change;
    if (!ReadChange(body, /*require_base_revision=*/false, change, out))
        return;
    const SettingsDocument snapshot = runtime_.SnapshotSettings();
    if (!snapshot.available) {
        WriteUnavailable(out);
        return;
    }
    SnapshotView view;
    if (!ReadSnapshotView(snapshot.json, view)) {
        WebUiRouter::WriteError(out, 500, "internal", "The stored settings could not be read.");
        return;
    }
    std::vector<SettingsDiagnostic> diagnostics;
    CheckChange(change, view, diagnostics);
    if (!diagnostics.empty()) {
        WriteRefusal(out, diagnostics);
        return;
    }
    // Validated by the runtime's own loader over the document the change would write; nothing is stored, so this is
    // the only place a draft verdict can come from.
    const SettingsDocument preview = runtime_.ParseSettingsImport(BuildDocumentText(view, change));
    if (!preview.available) {
        WriteUnavailable(out);
        return;
    }
    if (HasError(preview.diagnostics)) {
        WriteRefusal(out, preview.diagnostics);
        return;
    }
    JsonWriter writer(32);
    writer.BeginObject();
    writer.Key("ok");
    writer.Bool(true);
    writer.EndObject();
    WriteAnswer(out, writer);
}

void WebUiSettingsRoutes::HandleApply(const HttpRequest& request, HttpResponse& out) {
    JsonValue body;
    if (!ReadRequestJson(request, settings_api::kMaxEditBodyBytes, body, out))
        return;
    SettingsChange change;
    if (!ReadChange(body, /*require_base_revision=*/true, change, out))
        return;
    if (change.values.empty() && change.removed.empty()) {
        WebUiRouter::WriteError(out, 400, "invalid_body", "The change set is empty.");
        return;
    }
    const SettingsDocument snapshot = runtime_.SnapshotSettings();
    if (!snapshot.available) {
        WriteUnavailable(out);
        return;
    }
    SnapshotView view;
    if (!ReadSnapshotView(snapshot.json, view)) {
        WebUiRouter::WriteError(out, 500, "internal", "The stored settings could not be read.");
        return;
    }
    std::vector<SettingsDiagnostic> diagnostics;
    CheckChange(change, view, diagnostics);
    if (!diagnostics.empty()) {
        Log(1, "[WebUI.Settings] apply refused before commit (" + std::to_string(diagnostics.size()) +
                   " diagnostic(s))");
        WriteRefusal(out, diagnostics);
        return;
    }
    const size_t key_count = change.values.size() + change.removed.size();
    const SettingsApplyResult result = runtime_.ApplySettings(change);
    switch (result.outcome) {
        case SettingsApplyOutcome::Applied: {
            Log(0, "[WebUI.Settings] apply: " + std::to_string(key_count) + " key(s), revision " +
                       std::to_string(change.base_revision) + " -> " + std::to_string(result.revision));
            JsonWriter writer(96);
            writer.BeginObject();
            writer.Key("revision");
            writer.Unsigned(result.revision);
            writer.Key("request");
            writer.Unsigned(result.request);
            writer.EndObject();
            WriteAnswer(out, writer);
            return;
        }
        case SettingsApplyOutcome::Conflict: {
            Log(1, "[WebUI.Settings] apply conflict: base " + std::to_string(change.base_revision) + ", current " +
                       std::to_string(result.revision));
            // The uniform refusal plus where the settings are now, so the page can reload and retry once.
            JsonWriter writer(160);
            writer.BeginObject();
            writer.Key("error");
            writer.String("conflict");
            writer.Key("message");
            writer.String("The settings changed while this page was open. Reload and apply again.");
            writer.Key("revision");
            writer.Unsigned(result.revision);
            writer.EndObject();
            if (!writer.complete()) {
                WebUiRouter::WriteError(out, 500, "internal", "The server could not build the answer.");
                return;
            }
            out.status = 409;
            out.SetHeader("Content-Type", "application/json; charset=utf-8");
            out.body = writer.str();
            return;
        }
        case SettingsApplyOutcome::Refused:
            Log(1, "[WebUI.Settings] apply refused (" + std::to_string(result.diagnostics.size()) + " diagnostic(s))");
            WriteRefusal(out, result.diagnostics);
            return;
        case SettingsApplyOutcome::Unavailable:
            Log(2, "[WebUI.Settings] apply unavailable");
            WebUiRouter::WriteError(out, 503, "unavailable",
                                    result.message.empty() ? "The settings are not available right now."
                                                           : result.message);
            return;
    }
}

void WebUiSettingsRoutes::HandlePaths(const HttpRequest& request, HttpResponse& out) {
    (void)request;
    SettingsPaths paths;
    if (!runtime_.ResolveSettingsPaths(paths)) {
        WriteUnavailable(out);
        return;
    }
    JsonWriter writer(1024);
    writer.BeginObject();
    writer.Key("config_path");
    writer.String(paths.config_path);
    writer.Key("output_dir");
    writer.String(paths.output_dir);
    writer.Key("replay_dir");
    writer.String(paths.replay_dir);
    writer.Key("screenshot_dir");
    writer.String(paths.screenshot_dir);
    writer.Key("benchmark_dir");
    writer.String(paths.benchmark_dir);
    writer.Key("session_log_dir");
    writer.String(paths.session_log_dir);
    writer.EndObject();
    WriteAnswer(out, writer);
}

void WebUiSettingsRoutes::HandlePickFolder(const HttpRequest& request, HttpResponse& out) {
    std::string start;
    int64_t pick_flag = 0;
    if (!request.body.empty()) {
        JsonValue body;
        if (!ReadRequestJson(request, settings_api::kMaxEditBodyBytes, body, out))
            return;
        if (const JsonValue* value = body.Member("start")) {
            if (value->kind != JsonKind::String) {
                WebUiRouter::WriteError(out, 400, "invalid_body", "\"start\" must be a folder path.");
                return;
            }
            start = value->text;
        }
        if (const JsonValue* kind = body.Member("kind")) {
            if (kind->kind != JsonKind::String || (kind->text != "folder" && kind->text != "dll")) {
                WebUiRouter::WriteError(out, 400, "invalid_body", "\"kind\" must be \"folder\" or \"dll\".");
                return;
            }
            if (kind->text == "dll")
                pick_flag = agent::kPickDll;
        }
    }
    if (start.empty() && preferences_) {
        UiPreferences prefs;
        if (preferences_->Load(prefs))
            start = (pick_flag == agent::kPickDll) ? prefs.last_dll_dir : prefs.last_folder_dir;
    }
    if (start.empty() && pick_flag == 0) {
        SettingsPaths paths;
        if (runtime_.ResolveSettingsPaths(paths)) {
            const std::string* candidates[] = {&paths.output_dir, &paths.replay_dir, &paths.screenshot_dir,
                                               &paths.benchmark_dir, &paths.session_log_dir};
            for (const std::string* candidate : candidates) {
                if (!candidate->empty()) {
                    start = *candidate;
                    break;
                }
            }
        }
    }
    agent::AgentFrame pick = agent::MakeAgentRequest(agent::AgentOp::PickFolder, 0);
    pick.fields.push_back(pick_flag);
    pick.strings.push_back(start);  // empty is the dialog's own starting place
    agent::AgentFrame reply;
    if (agent::AgentLink* link = runtime_.Agent()) {
        reply = link->Call(pick);
    } else {
        agent::NoAgentLink none;
        reply = none.Call(pick);
    }
    const std::string sentence = reply.strings.empty() ? std::string() : reply.strings.front();
    switch (reply.status) {
        case agent::AgentStatus::Ok: {
            const std::string folder = reply.strings.empty() ? std::string() : reply.strings.front();
            if (!folder.empty() && preferences_) {
                std::string remembered = folder;
                if (pick_flag == agent::kPickDll) {
                    const size_t sep = folder.find_last_of("\\/");
                    remembered = sep == std::string::npos ? std::string() : folder.substr(0, sep == 2 ? 3 : sep);
                }
                if (!remembered.empty()) {
                    (void)preferences_->Update([&](UiPreferences& prefs) {
                        std::string& slot =
                            (pick_flag == agent::kPickDll) ? prefs.last_dll_dir : prefs.last_folder_dir;
                        if (slot == remembered)
                            return false;
                        slot = remembered;
                        return true;
                    });
                }
            }
            JsonWriter writer(folder.size() + 64);
            writer.BeginObject();
            writer.Key("cancelled");
            writer.Bool(folder.empty());
            writer.Key("path");
            writer.String(folder);
            writer.EndObject();
            WriteAnswer(out, writer);
            Log(0, folder.empty() ? "[WebUI.Settings] pick_folder: cancelled" : "[WebUI.Settings] pick_folder: selected");
            return;
        }
        case agent::AgentStatus::Unavailable:
            WebUiRouter::WriteError(out, 503, "agent_unavailable",
                                    sentence.empty() ? "The desktop-user agent is not running." : sentence);
            return;
        case agent::AgentStatus::NotImplementedInThisBuild:
            WebUiRouter::WriteError(out, 501, "not_implemented",
                                    sentence.empty() ? "This build cannot open a folder picker." : sentence);
            return;
        case agent::AgentStatus::Refused:
            WebUiRouter::WriteError(out, 409, "refused",
                                    sentence.empty() ? "The folder picker refused that starting folder." : sentence);
            return;
        case agent::AgentStatus::Internal:
            WebUiRouter::WriteError(out, 502, "agent_failed",
                                    sentence.empty() ? "The desktop-user agent could not open the folder picker."
                                                     : sentence);
            return;
    }
}

}  // namespace ce::frontend::webui
