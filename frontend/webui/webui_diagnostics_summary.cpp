// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The diagnostic summary and its redaction (webui_diagnostics_summary.h).
#include "frontend/webui/webui_diagnostics_summary.h"

#include <windows.h>

#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "frontend/webui/webui_json.h"

namespace ce::frontend::webui {
namespace {

char FoldAscii(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

std::string Folded(std::string_view text) {
    std::string out(text);
    for (char& c : out)
        c = FoldAscii(c);
    return out;
}

void ReplaceAll(std::string& text, std::string_view needle, std::string_view replacement) {
    if (needle.size() < 3)
        return;
    const std::string folded_needle = Folded(needle);
    std::string folded = Folded(text);
    size_t at = folded.find(folded_needle);
    while (at != std::string::npos) {
        text.replace(at, needle.size(), replacement);
        folded.replace(at, needle.size(), replacement);
        at = folded.find(folded_needle, at + replacement.size());
    }
}

std::string ToUtf8(const wchar_t* text, size_t length) {
    if (length == 0)
        return {};
    const int needed = WideCharToMultiByte(CP_UTF8, 0, text, static_cast<int>(length), nullptr, 0, nullptr, nullptr);
    if (needed <= 0)
        return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, static_cast<int>(length), out.data(), needed, nullptr, nullptr);
    return out;
}

// The keys the schema flags secret, folded. `known` is false when the schema could not be read, and then no value can be
// told apart from a secret, so the caller hides every one.
std::set<std::string> SecretKeys(const std::string& schema_json, bool& known) {
    std::set<std::string> keys;
    known = false;
    JsonValue schema;
    if (schema_json.empty() || !ParseJson(schema_json, schema, JsonLimits{}).ok())
        return keys;
    const JsonValue* list = schema.kind == JsonKind::Array ? &schema : schema.Member("schema");
    if (list == nullptr || list->kind != JsonKind::Array)
        return keys;
    known = true;
    for (const JsonValue& entry : list->items) {
        const JsonValue* flags = entry.Member("flags");
        if (flags == nullptr || flags->kind != JsonKind::Array)
            continue;
        bool secret = false;
        for (const JsonValue& flag : flags->items)
            secret = secret || (flag.kind == JsonKind::String && flag.text == "secret");
        std::string section;
        std::string key;
        if (!secret || !entry.GetString("section", section) || !entry.GetString("key", key))
            continue;
        if (!section.empty())
            section += '.';
        section += key;
        keys.insert(Folded(section));
    }
    return keys;
}

// True when `address` ("Section.key", or a profile's "Profile.name.Section.key") names a key the schema flags secret.
// A profile address is matched on its setting part, and fails closed when the setting cannot be told apart.
bool IsSecret(const std::set<std::string>& secrets, std::string_view address) {
    const std::string name = Folded(address);
    if (secrets.count(name) != 0)
        return true;
    for (const std::string& secret : secrets) {
        if (name.size() > secret.size() && name.compare(name.size() - secret.size(), secret.size(), secret) == 0 &&
            name[name.size() - secret.size() - 1] == '.')
            return true;
    }
    return false;
}

void Line(std::string& out, std::string_view label, std::string_view value) {
    out += label;
    out += ": ";
    out += value;
    out += "\r\n";
}

std::string TargetLine(const TargetSnapshot& target) {
    std::string line = target.process_name.empty() ? "(unnamed)" : target.process_name;
    line += " (";
    line += GraphicsApiName(target.graphics_api);
    const std::string fg = FrameGenerationName(target.fg_kind);
    if (fg != "none")
        line += ", " + fg + " x" + std::to_string(target.fg_factor);
    if (target.fps_milli != 0)
        line += ", " + std::to_string(target.fps_milli / 1000) + " fps";
    line += target.injected ? ", injected" : ", not injected";
    if (!target.profile_name.empty())
        line += ", profile " + target.profile_name;
    line += ")";
    return line;
}

}  // namespace

DiagnosticIdentity CurrentDiagnosticIdentity() {
    DiagnosticIdentity identity;
    wchar_t buffer[MAX_PATH * 2] = {};
    DWORD length = GetEnvironmentVariableW(L"USERPROFILE", buffer, static_cast<DWORD>(sizeof(buffer) / sizeof(buffer[0])));
    if (length > 0 && length < sizeof(buffer) / sizeof(buffer[0]))
        identity.user_profile = ToUtf8(buffer, length);
    DWORD size = static_cast<DWORD>(sizeof(buffer) / sizeof(buffer[0]));
    if (GetUserNameW(buffer, &size) && size > 1)
        identity.user_name = ToUtf8(buffer, size - 1);
    size = static_cast<DWORD>(sizeof(buffer) / sizeof(buffer[0]));
    if (GetComputerNameW(buffer, &size))
        identity.computer_name = ToUtf8(buffer, size);
    return identity;
}

std::string RedactIdentity(std::string text, const DiagnosticIdentity& identity) {
    // The folder first: it holds the user name, and "%USERPROFILE%" reads better than "C:\Users\<user>".
    ReplaceAll(text, identity.user_profile, "%USERPROFILE%");
    ReplaceAll(text, identity.user_name, "<user>");
    ReplaceAll(text, identity.computer_name, "<computer>");
    return text;
}

std::string BuildDiagnosticSummary(const DiagnosticInputs& inputs) {
    std::string out = "Capture Engine diagnostic summary\r\n";
    Line(out, "Version", inputs.app_version + " (API " + inputs.api_version + ")");
    Line(out, "Windows", inputs.windows_version.empty() ? "unknown" : inputs.windows_version);
    Line(out, "Elevated", inputs.elevated ? "yes" : "no");
    if (inputs.status_known) {
        const StatusSnapshot& status = inputs.status;
        Line(out, "Runtime", std::string(RuntimeStateName(status.runtime_state)) + ", recording " +
                                 RecordingStateName(static_cast<RecordingState>(status.recording_state)) +
                                 ", helpers ready " + std::to_string(status.helpers_ready));
        Line(out, "Hooked game", status.has_target ? TargetLine(status.target) : "none");
        std::string health;
        for (const HealthEntry& entry : status.health) {
            if (!health.empty())
                health += "; ";
            health += entry.id + (entry.ok ? " ok" : " needs attention");
        }
        Line(out, "Setup", health.empty() ? "nothing reported" : health);
        if (!status.output_folder.empty()) {
            std::string folder = status.output_folder;
            if (status.output_free_bytes)
                folder += " (" + std::to_string(*status.output_free_bytes / (1024ull * 1024ull * 1024ull)) + " GiB free)";
            Line(out, "Output folder", folder);
        }
    } else {
        Line(out, "Runtime", "not answering");
    }
    std::string recent;
    for (const TargetSnapshot& target : inputs.recent) {
        if (!recent.empty())
            recent += ", ";
        recent += TargetLine(target);
    }
    Line(out, "Recently hooked", recent.empty() ? "none" : recent);
    Line(out, "Desktop-user agent", inputs.agent_running ? "running" : "not running");

    JsonValue snapshot;
    if (inputs.snapshot_json.empty() || !ParseJson(inputs.snapshot_json, snapshot, JsonLimits{}).ok()) {
        Line(out, "Settings", "not available");
        return out;
    }
    bool schema_known = false;
    const std::set<std::string> secrets = SecretKeys(inputs.schema_json, schema_known);
    const JsonValue* values = snapshot.Member("values");
    const JsonValue* profiles = snapshot.Member("profiles");
    std::string profile_names;
    if (profiles != nullptr && profiles->kind == JsonKind::Array) {
        for (const JsonValue& profile : profiles->items) {
            std::string name;
            if (profile.GetString("name", name))
                profile_names += (profile_names.empty() ? "" : ", ") + name;
        }
    }
    Line(out, "Profiles", profile_names.empty() ? "none" : profile_names);
    out += "Stored settings:\r\n";
    size_t count = 0;
    if (values != nullptr && values->kind == JsonKind::Object) {
        for (const auto& member : values->members) {
            if (member.second.kind != JsonKind::String)
                continue;
            const bool hidden = !schema_known || IsSecret(secrets, member.first);
            out += "  " + member.first + " = " +
                   (hidden && !member.second.text.empty() ? std::string("<hidden>") : member.second.text) + "\r\n";
            ++count;
        }
    }
    if (count == 0)
        out += "  (none: every setting takes its default)\r\n";
    return out;
}

std::string CurrentWindowsVersion() {
    using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    auto get_version = ntdll ? reinterpret_cast<RtlGetVersionFn>(GetProcAddress(ntdll, "RtlGetVersion")) : nullptr;
    OSVERSIONINFOW info{};
    info.dwOSVersionInfoSize = sizeof(info);
    if (!get_version || get_version(&info) != 0)
        return {};
    return std::to_string(info.dwMajorVersion) + "." + std::to_string(info.dwMinorVersion) + "." +
           std::to_string(info.dwBuildNumber);
}

bool CurrentProcessElevated() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
        return false;
    TOKEN_ELEVATION elevation{};
    DWORD size = 0;
    const bool elevated =
        GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &size) && elevation.TokenIsElevated;
    CloseHandle(token);
    return elevated;
}

}  // namespace ce::frontend::webui
