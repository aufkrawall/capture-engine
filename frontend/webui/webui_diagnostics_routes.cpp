// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The Settings page's read-only diagnostics (webui_diagnostics_api.h): the settings file and the session logs read
// through the desktop-user agent, and the redacted summary built here.
#include "frontend/webui/webui_diagnostics_routes.h"

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "frontend/webui/webui_agent_reads.h"
#include "frontend/webui/webui_diagnostics_api.h"
#include "frontend/webui/webui_json.h"
#include "frontend/webui/webui_router.h"

namespace ce::frontend::webui {
namespace {

using namespace diagnostics_api;

constexpr std::string_view kConfigRoute = kConfigPath.substr(1);
constexpr std::string_view kLogsRoute = kLogsPath.substr(1);
constexpr std::string_view kLogFilesRoute = kLogFilesPath.substr(1);
constexpr std::string_view kLogTailRoute = kLogTailPath.substr(1);
constexpr std::string_view kSummaryRoute = kSummaryPath.substr(1);
constexpr std::string_view kSensorTimesRoute = kSensorTimesPath.substr(1);
constexpr std::string_view kPageProblemRoute = kPageProblemPath.substr(1);

// The file types a log viewer shows as text; a dump or a capture is not one.
constexpr std::string_view kTextSuffixes[] = {".log", ".txt", ".csv", ".json"};

char FoldAscii(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

bool EndsWithFolded(std::string_view text, std::string_view suffix) {
    if (text.size() < suffix.size())
        return false;
    for (size_t index = 0; index < suffix.size(); ++index) {
        if (FoldAscii(text[text.size() - suffix.size() + index]) != suffix[index])
            return false;
    }
    return true;
}

bool IsTextLog(std::string_view name) {
    return std::any_of(std::begin(kTextSuffixes), std::end(kTextSuffixes),
                       [name](std::string_view suffix) { return EndsWithFolded(name, suffix); });
}

// One component of a path: no separator, not "." or "..", no ending Windows rewrites, no character a name cannot hold.
bool IsPlainName(std::string_view name) {
    if (name.empty() || name.size() > kMaxNameBytes || name == "." || name == "..")
        return false;
    if (name.back() == '.' || name.back() == ' ')
        return false;
    return std::none_of(name.begin(), name.end(), [](char c) {
        return c == '\\' || c == '/' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' ||
               c == '|' || static_cast<unsigned char>(c) < 0x20u;
    });
}

std::string JoinFolder(std::string_view folder, std::string_view name) {
    std::string path(folder);
    if (!path.empty() && path.back() != '\\' && path.back() != '/')
        path.push_back('\\');
    path.append(name);
    return path;
}

// "...YYYYMMDD_HHMMSS" -> that stamp, so the newest session sorts first whatever its prefix; "" for any other name.
std::string StampOf(std::string_view name) {
    constexpr size_t kStamp = 15;
    if (name.size() < kStamp)
        return {};
    const std::string_view stamp = name.substr(name.size() - kStamp);
    for (size_t index = 0; index < kStamp; ++index) {
        const char c = stamp[index];
        if (index == 8 ? c != '_' : (c < '0' || c > '9'))
            return {};
    }
    return std::string(stamp);
}

const std::string* Parameter(const std::vector<std::pair<std::string, std::string>>& pairs, std::string_view name) {
    for (const auto& pair : pairs) {
        if (pair.first == name)
            return &pair.second;
    }
    return nullptr;
}

void WriteJson(HttpResponse& out, const JsonWriter& writer) {
    out.status = 200;
    out.SetHeader("Content-Type", "application/json; charset=utf-8");
    out.body = writer.complete()
                   ? writer.str()
                   : std::string("{\"error\":\"internal\",\"message\":\"The server could not build the answer.\"}");
}

void WriteText(HttpResponse& out, std::string body) {
    out.status = 200;
    out.SetHeader("Content-Type", kTextContentType);
    out.body = std::move(body);
}

// One status per agent answer, with the route's own sentence where the agent's would name a path.
void WriteReadFailure(HttpResponse& out, const AgentReadResult& result, std::string_view refused) {
    switch (result.outcome) {
        case AgentReadOutcome::NoAgent:
            WebUiRouter::WriteError(out, 503, kNoAgentCode,
                                    result.sentence.empty() ? "The desktop-user agent is not running." : result.sentence);
            return;
        case AgentReadOutcome::NotImplemented:
            WebUiRouter::WriteError(out, 501, kNotImplementedCode, "This build cannot read that as the desktop user.");
            return;
        case AgentReadOutcome::Refused:
            WebUiRouter::WriteError(out, 404, kUnavailableCode, refused);
            return;
        case AgentReadOutcome::Unreadable:
        case AgentReadOutcome::Ok:
            WebUiRouter::WriteError(out, 502, kUnreadableCode, "The desktop-user agent answered something unreadable.");
            return;
    }
}

}  // namespace

WebUiDiagnosticsRoutes::WebUiDiagnosticsRoutes(RuntimeFacade& runtime, Log log)
    : WebUiDiagnosticsRoutes(runtime, Environment(), std::move(log)) {}

WebUiDiagnosticsRoutes::WebUiDiagnosticsRoutes(RuntimeFacade& runtime, Environment environment, Log log)
    : runtime_(runtime), environment_(std::move(environment)), log_(std::move(log)) {}

bool WebUiDiagnosticsRoutes::Handle(const HttpRequest& request, std::string_view path, const RouteContext& context,
                                    HttpResponse& out) {
    if (!path.empty() && path.front() == '/')
        path.remove_prefix(1);
    if (path == kPageProblemRoute) {
        if (request.method == "POST")
            HandlePageProblem(request, out);
        else
            WebUiRouter::WriteError(out, 405, "method_not_allowed", "This address only accepts POST.");
        return true;
    }
    const bool known = path == kConfigRoute || path == kLogsRoute || path == kLogFilesRoute || path == kLogTailRoute ||
                       path == kSummaryRoute || path == kSensorTimesRoute;
    if (!known)
        return false;
    if (request.method != "GET" && request.method != "HEAD") {
        WebUiRouter::WriteError(out, 405, "method_not_allowed", "This address only answers GET.");
        return true;
    }
    if (path == kConfigRoute)
        HandleConfig(out);
    else if (path == kLogsRoute)
        HandleSessions(out);
    else if (path == kLogFilesRoute)
        HandleFiles(request, out);
    else if (path == kLogTailRoute)
        HandleTail(request, out);
    else if (path == kSensorTimesRoute)
        HandleSensorTimes(request, out);
    else
        HandleSummary(context, out);
    return true;
}

void WebUiDiagnosticsRoutes::HandleSensorTimes(const HttpRequest& request, HttpResponse& out) {
    std::string document = request.method == "GET" ? runtime_.ReadSensorTimes() : std::string();
    if (request.method == "GET" && document.empty()) {
        WebUiRouter::WriteError(out, 503, kUnavailableCode, "Capture Engine did not answer. Try again in a moment.");
        return;
    }
    out.status = 200;
    out.SetHeader("Content-Type", "application/json; charset=utf-8");
    out.body = std::move(document);
}

void WebUiDiagnosticsRoutes::HandlePageProblem(const HttpRequest& request, HttpResponse& out) {
    JsonLimits limits;
    limits.max_bytes = 16 * 1024;
    limits.max_depth = 2;
    limits.max_values = 4;
    JsonValue body;
    std::string detail;
    if (!ParseJson(request.body, body, limits).ok() || !body.GetString("detail", detail) || detail.empty()) {
        WebUiRouter::WriteError(out, 400, "invalid_body", "Send {\"detail\":\"what went wrong\"}.");
        return;
    }
    const bool logged = log_ && problems_.fetch_add(1) < kMaxProblems;
    if (logged) {
        // One line of plain ASCII, whatever a browser puts into its error text.
        detail.resize((std::min)(detail.size(), kMaxProblemBytes));
        for (char& c : detail) {
            if (c < 0x20 || c > 0x7E)
                c = '?';
        }
        log_(1, "[WebUI.Page] a load of the page failed: " + detail);
    }
    JsonWriter writer(64);
    writer.BeginObject();
    writer.Key("logged");
    writer.Bool(logged);
    writer.EndObject();
    WriteJson(out, writer);
}

void WebUiDiagnosticsRoutes::HandleConfig(HttpResponse& out) {
    SettingsPaths paths;
    if (!runtime_.ResolveSettingsPaths(paths) || paths.config_path.empty()) {
        WebUiRouter::WriteError(out, 503, kUnavailableCode, "No settings file is configured.");
        return;
    }
    std::string body;
    uint64_t size = 0;
    bool cut = false;
    // One byte past the bound tells a file that is too large from one that fits exactly.
    const AgentReadResult result = ReadAgentFileTail(runtime_.Agent(), paths.config_path, kMaxConfigBytes + 1, body,
                                                     size, cut);
    if (result.outcome != AgentReadOutcome::Ok) {
        WriteReadFailure(out, result, "The settings file could not be opened (access denied or unavailable).");
        return;
    }
    if (size > kMaxConfigBytes) {
        WebUiRouter::WriteError(out, 413, kConfigTooLargeCode,
                                "The settings file is " + std::to_string(size) + " bytes, more than this page shows.");
        return;
    }
    WriteText(out, std::move(body));
}

void WebUiDiagnosticsRoutes::HandleSessions(HttpResponse& out) {
    SettingsPaths paths;
    if (!runtime_.ResolveSettingsPaths(paths) || paths.session_log_dir.empty()) {
        JsonWriter writer(128);
        writer.BeginObject();
        writer.Key("available");
        writer.Bool(false);
        writer.Key("message");
        writer.String("No session log folder is configured.");
        writer.EndObject();
        WriteJson(out, writer);
        return;
    }
    std::vector<agent::AgentListEntry> entries;
    bool truncated = false;
    // Every entry is read, so the newest sessions are found wherever the agent's order puts them.
    const AgentReadResult result = ListAgentFolder(runtime_.Agent(), paths.session_log_dir, 1024, entries, truncated);
    if (result.outcome != AgentReadOutcome::Ok) {
        WriteReadFailure(out, result, "The session log folder could not be read (access denied or unavailable).");
        return;
    }
    std::vector<std::string> sessions;
    for (const agent::AgentListEntry& entry : entries) {
        if (!entry.file && IsPlainName(entry.name))
            sessions.push_back(entry.name);
    }
    std::sort(sessions.begin(), sessions.end(), [](const std::string& left, const std::string& right) {
        const std::string a = StampOf(left);
        const std::string b = StampOf(right);
        if (a != b)
            return a > b;  // a stamped name sorts before an unstamped one ("" is the smallest)
        return left > right;
    });
    if (sessions.size() > kMaxSessions) {
        sessions.resize(kMaxSessions);
        truncated = true;
    }
    JsonWriter writer(256 + sessions.size() * 64);
    writer.BeginObject();
    writer.Key("available");
    writer.Bool(true);
    writer.Key("truncated");
    writer.Bool(truncated);
    writer.Key("sessions");
    writer.BeginArray();
    for (const std::string& name : sessions) {
        writer.BeginObject();
        writer.Key("name");
        writer.String(name);
        writer.EndObject();
    }
    writer.EndArray();
    writer.EndObject();
    WriteJson(out, writer);
}

void WebUiDiagnosticsRoutes::HandleFiles(const HttpRequest& request, HttpResponse& out) {
    const auto pairs = ParseQuery(request.query);
    const std::string* session = Parameter(pairs, kSessionParameter);
    if (session == nullptr || !IsPlainName(*session)) {
        WebUiRouter::WriteError(out, 400, kInvalidNameCode, "A session is named by its folder name alone.");
        return;
    }
    SettingsPaths paths;
    if (!runtime_.ResolveSettingsPaths(paths) || paths.session_log_dir.empty()) {
        WebUiRouter::WriteError(out, 503, kUnavailableCode, "No session log folder is configured.");
        return;
    }
    std::vector<agent::AgentListEntry> entries;
    bool truncated = false;
    const AgentReadResult result =
        ListAgentFolder(runtime_.Agent(), JoinFolder(paths.session_log_dir, *session), 256, entries, truncated);
    if (result.outcome != AgentReadOutcome::Ok) {
        WriteReadFailure(out, result, "That session folder could not be read (access denied or unavailable).");
        return;
    }
    JsonWriter writer(256 + entries.size() * 64);
    writer.BeginObject();
    writer.Key("files");
    writer.BeginArray();
    size_t listed = 0;
    for (const agent::AgentListEntry& entry : entries) {
        if (!entry.file || !IsTextLog(entry.name) || !IsPlainName(entry.name) || listed == kMaxFiles)
            continue;
        ++listed;
        writer.BeginObject();
        writer.Key("name");
        writer.String(entry.name);
        writer.Key("size");
        writer.Unsigned(entry.size);
        writer.EndObject();
    }
    writer.EndArray();
    writer.EndObject();
    WriteJson(out, writer);
}

void WebUiDiagnosticsRoutes::HandleTail(const HttpRequest& request, HttpResponse& out) {
    const auto pairs = ParseQuery(request.query);
    const std::string* session = Parameter(pairs, kSessionParameter);
    const std::string* file = Parameter(pairs, kFileParameter);
    if (session == nullptr || file == nullptr || !IsPlainName(*session) || !IsPlainName(*file) || !IsTextLog(*file)) {
        WebUiRouter::WriteError(out, 400, kInvalidNameCode, "A log is named by its session and its file name alone.");
        return;
    }
    SettingsPaths paths;
    if (!runtime_.ResolveSettingsPaths(paths) || paths.session_log_dir.empty()) {
        WebUiRouter::WriteError(out, 503, kUnavailableCode, "No session log folder is configured.");
        return;
    }
    std::string body;
    uint64_t size = 0;
    bool cut = false;
    const AgentReadResult result = ReadAgentFileTail(
        runtime_.Agent(), JoinFolder(JoinFolder(paths.session_log_dir, *session), *file), kMaxTailBytes, body, size, cut);
    if (result.outcome != AgentReadOutcome::Ok) {
        WriteReadFailure(out, result, "That log file could not be opened (access denied or unavailable).");
        return;
    }
    WriteText(out, std::move(body));
    out.SetHeader("X-CE-Size", std::to_string(size));
    out.SetHeader("X-CE-Cut", cut ? "1" : "0");
}

void WebUiDiagnosticsRoutes::HandleSummary(const RouteContext& context, HttpResponse& out) {
    DiagnosticInputs inputs;
    inputs.app_version = std::string(context.app_version);
    inputs.api_version = std::string(context.api_version);
    inputs.windows_version = environment_.windows_version ? environment_.windows_version() : std::string();
    inputs.elevated = environment_.elevated && environment_.elevated();
    inputs.status_known = runtime_.GetStatus(inputs.status);
    inputs.recent = runtime_.RecentTargets();
    inputs.agent_running = runtime_.Agent() != nullptr;
    const SettingsDocument snapshot = runtime_.SnapshotSettings();
    if (snapshot.available)
        inputs.snapshot_json = snapshot.json;
    const SettingsDocument schema = runtime_.DescribeSettings();
    if (schema.available)
        inputs.schema_json = schema.json;
    const DiagnosticIdentity identity = environment_.identity ? environment_.identity() : DiagnosticIdentity{};
    WriteText(out, RedactIdentity(BuildDiagnosticSummary(inputs), identity));
}

}  // namespace ce::frontend::webui
