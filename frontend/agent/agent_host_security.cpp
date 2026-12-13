// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// Pipe security, quoting, SID resolution, admission policy, and job limits for AgentHost (frontend/agent/agent_host.h).
#include "frontend/agent/agent_host.h"

#include <sddl.h>

#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

namespace ce::frontend::agent {
namespace {

using ::ce::frontend::webui::ConstantTimeEquals;
using ::ce::frontend::webui::FromHex;

std::string Win32Text(DWORD code) {
    return "Win32 " + std::to_string(code);
}

std::wstring ToWide(std::string_view text) {
    if (text.empty())
        return {};
    const int length = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (length <= 0)
        return {};
    std::wstring wide(static_cast<size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(), length);
    return wide;
}

std::string ToNarrow(const std::wstring& text) {
    if (text.empty())
        return {};
    const int length = static_cast<int>(text.size());
    const int needed = WideCharToMultiByte(CP_UTF8, 0, text.data(), length, nullptr, 0, nullptr, nullptr);
    if (needed <= 0)
        return {};
    std::string narrow(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), length, narrow.data(), needed, nullptr, nullptr);
    return narrow;
}

bool IsHex(std::string_view text) {
    if (text.empty())
        return false;
    for (const char character : text) {
        const bool digit = character >= '0' && character <= '9';
        const bool lower = character >= 'a' && character <= 'f';
        const bool upper = character >= 'A' && character <= 'F';
        if (!digit && !lower && !upper)
            return false;
    }
    return true;
}

// A SID in its string form is what goes into the SDDL text, so anything that is not "S-1-" followed by digits and
// dashes is refused here: a parenthesis or a colon in that text would rewrite the whole DACL.
bool IsSidShaped(std::string_view sid) {
    if (sid.size() < 5 || sid.size() > 184)
        return false;
    if (!((sid[0] == 'S' || sid[0] == 's') && sid[1] == '-' && sid[2] == '1' && sid[3] == '-'))
        return false;
    for (size_t index = 4; index < sid.size(); ++index) {
        const char character = sid[index];
        if ((character < '0' || character > '9') && character != '-')
            return false;
    }
    return true;
}

std::string SidStringFromToken(HANDLE token) {
    DWORD needed = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
    if (needed == 0)
        return {};
    std::vector<char> buffer(needed);
    if (!GetTokenInformation(token, TokenUser, buffer.data(), needed, &needed))
        return {};
    const auto* user = reinterpret_cast<const TOKEN_USER*>(buffer.data());
    LPWSTR text = nullptr;
    if (!ConvertSidToStringSidW(user->User.Sid, &text) || text == nullptr)
        return {};
    std::string narrow = ToNarrow(text);
    LocalFree(text);
    return narrow;
}

AgentTokenElevation QueryTokenElevation(HANDLE token) {
    if (token == nullptr)
        return AgentTokenElevation::Unknown;
    TOKEN_ELEVATION elevation = {};
    DWORD returned = 0;
    if (!GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &returned))
        return AgentTokenElevation::Unknown;
    if (elevation.TokenIsElevated == 0)
        return AgentTokenElevation::Unelevated;
    TOKEN_ELEVATION_TYPE type = TokenElevationTypeDefault;
    returned = 0;
    if (!GetTokenInformation(token, TokenElevationType, &type, sizeof(type), &returned))
        return AgentTokenElevation::SplitElevated;
    return type == TokenElevationTypeDefault ? AgentTokenElevation::DefaultElevated
                                             : AgentTokenElevation::SplitElevated;
}

struct ProcessTokenIdentity {
    AgentTokenElevation elevation = AgentTokenElevation::Unknown;
    std::string sid;
};

ProcessTokenIdentity QueryCurrentProcessIdentity() {
    ProcessTokenIdentity result;
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
        return result;
    result.elevation = QueryTokenElevation(token);
    result.sid = SidStringFromToken(token);
    CloseHandle(token);
    return result;
}

// The desktop user is the account that owns the shell window: with an elevated tray started through alternate
// credentials that is a different account from ours, and it is the one the agent has to run as.
ProcessTokenIdentity QueryShellProcessIdentity() {
    ProcessTokenIdentity result;
    const HWND shell = GetShellWindow();
    if (shell == nullptr)
        return result;
    DWORD process_id = 0;
    GetWindowThreadProcessId(shell, &process_id);
    if (process_id == 0)
        return result;
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, process_id);
    if (process == nullptr)
        return result;
    HANDLE token = nullptr;
    const bool opened = OpenProcessToken(process, TOKEN_QUERY, &token) != FALSE;
    CloseHandle(process);
    if (!opened)
        return result;
    result.elevation = QueryTokenElevation(token);
    result.sid = SidStringFromToken(token);
    CloseHandle(token);
    return result;
}

}  // namespace

std::wstring QuoteAgentLaunchArgument(std::wstring_view value) {
    // CommandLineToArgvW reads a backslash as escaping the character after it, so a run of backslashes directly before
    // the closing quote would escape that quote and keep reading past the argument. Doubling the run is the rule that
    // makes the quote a quote again: "C:\Games\" is written "C:\Games\\" and read back as C:\Games\.
    size_t trailing = 0;
    while (trailing < value.size() && value[value.size() - 1 - trailing] == L'\\')
        ++trailing;
    std::wstring quoted(1, L'"');
    quoted.append(value);
    quoted.append(trailing, L'\\');
    quoted.push_back(L'"');
    return quoted;
}

bool BuildAgentPipeName(std::string_view random_hex, std::wstring& name) {
    name.clear();
    if (!IsHex(random_hex) || random_hex.size() > 64)
        return false;
    name = L"\\\\.\\pipe\\CE_WebUiAgent_" + ToWide(random_hex);
    return name.size() > 16;
}

bool BuildAgentPipeSddl(std::string_view tray_sid, std::string_view desktop_sid, std::wstring& sddl) {
    sddl.clear();
    if (!IsSidShaped(tray_sid) || (!desktop_sid.empty() && !IsSidShaped(desktop_sid)))
        return false;
    // "D:P" is a protected DACL: nothing is inherited from a parent and nothing is implicit. Two ACEs at most, and
    // one when the tray user is the desktop user, which is the ordinary unelevated launch. "S:(ML;;NW;;;ME)" sets the
    // mandatory integrity label to Medium No-Write-Up so a medium-integrity agent can always connect to a pipe created
    // by an elevated (High IL) tray, while Low-IL / AppContainer processes remain blocked even under the same SID.
    std::string text = "D:P(A;;GA;;;";
    text.append(tray_sid);
    text.push_back(')');
    if (!desktop_sid.empty() && desktop_sid != tray_sid) {
        text.append("(A;;GA;;;");
        text.append(desktop_sid);
        text.push_back(')');
    }
    text.append("S:(ML;;NW;;;ME)");
    sddl = ToWide(text);
    return !sddl.empty();
}

AgentLaunchIdentity DecideAgentLaunchIdentity(AgentTokenElevation tray_elevation, std::string_view tray_sid,
                                              AgentTokenElevation shell_elevation, std::string_view shell_sid) {
    AgentLaunchIdentity identity;
    if (tray_sid.empty()) {
        identity.reason = "this process's own user could not be read";
        return identity;
    }
    if (tray_elevation == AgentTokenElevation::Unknown) {
        identity.reason = "this process's own elevation could not be read";
        return identity;
    }
    identity.tray_sid = std::string(tray_sid);
    // A shell of another account is granted the pipe whichever token starts the agent, because that account is the
    // one the agent then runs as (elevated) or the one at the desk (an unelevated tray started through runas).
    if (!shell_sid.empty() && shell_sid != tray_sid)
        identity.desktop_sid = std::string(shell_sid);
    if (tray_elevation == AgentTokenElevation::Unelevated) {
        identity.token = AgentLaunchToken::Own;
        identity.reason = "unelevated tray, own token";
        return identity;
    }
    if (shell_sid.empty() || shell_elevation == AgentTokenElevation::Unknown) {
        // Without the shell's token the agent could only start with our own elevated one, which is the one thing
        // invariant 3 forbids.
        identity.reason =
            "an elevated tray cannot start the desktop-user agent: the desktop shell's user could not be read";
        return identity;
    }
    if (shell_elevation == AgentTokenElevation::SplitElevated) {
        // The desktop shell itself holds the elevated half of a UAC split token; borrowing it would still hand the
        // agent an elevated UAC token, which agent_main refuses.
        identity.reason =
            "an elevated tray cannot start the desktop-user agent: the desktop shell itself is UAC-elevated";
        return identity;
    }
    if (tray_elevation == AgentTokenElevation::DefaultElevated &&
        shell_elevation == AgentTokenElevation::DefaultElevated && identity.desktop_sid.empty()) {
        // UAC disabled (EnableLUA=0) or built-in Administrator without Admin Approval Mode: the desktop shell itself
        // runs with the same non-split elevated token as this tray, so there is no lower-privilege token to drop to,
        // and Own avoids a needless dependency on the Secondary Logon service.
        identity.token = AgentLaunchToken::Own;
        identity.reason = "elevated desktop shell of the same account (no UAC split token), own token";
        return identity;
    }
    identity.token = AgentLaunchToken::Shell;
    // The same account is the ordinary UAC case: the shell holds the unelevated half of this user's split token.
    identity.reason = identity.desktop_sid.empty() ? "elevated tray, shell token of the same account"
                                                   : "elevated tray, shell token of another account";
    return identity;
}

AgentLaunchIdentity ResolveAgentLaunchIdentity() {
    const ProcessTokenIdentity tray = QueryCurrentProcessIdentity();
    const ProcessTokenIdentity shell = QueryShellProcessIdentity();
    return DecideAgentLaunchIdentity(tray.elevation, tray.sid, shell.elevation, shell.sid);
}

bool DecideAgentElevationAllowed(AgentTokenElevation self_elevation, std::string_view self_sid,
                                 AgentTokenElevation shell_elevation, std::string_view shell_sid) {
    if (self_elevation == AgentTokenElevation::Unelevated)
        return true;
    if (self_elevation != AgentTokenElevation::DefaultElevated)
        return false;
    return shell_elevation == AgentTokenElevation::DefaultElevated && !self_sid.empty() && self_sid == shell_sid;
}

bool IsAgentElevationAllowed() {
    const ProcessTokenIdentity self = QueryCurrentProcessIdentity();
    if (self.elevation == AgentTokenElevation::Unelevated)
        return true;
    if (self.elevation != AgentTokenElevation::DefaultElevated)
        return false;
    const ProcessTokenIdentity shell = QueryShellProcessIdentity();
    return DecideAgentElevationAllowed(self.elevation, self.sid, shell.elevation, shell.sid);
}

std::string FormatAgentExitCode(DWORD code) {
    if (code >= 0x80000000u) {
        char hex[16];
        std::snprintf(hex, sizeof(hex), "0x%08lx", static_cast<unsigned long>(code));
        return std::string(hex) + " (" + AgentExitCodeName(static_cast<int>(code)) + ")";
    }
    return std::to_string(code) + " (" + AgentExitCodeName(static_cast<int>(code)) + ")";
}

HANDLE CreateAgentPipe(const std::wstring& name, const std::wstring& sddl, std::string& error) {
    error.clear();
    if (name.empty()) {
        error = "the agent pipe has no name";
        return nullptr;
    }
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &descriptor, nullptr)) {
        error = "the agent pipe DACL could not be built (" + Win32Text(GetLastError()) + ")";
        return nullptr;
    }
    SECURITY_ATTRIBUTES attributes = {};
    attributes.nLength = sizeof(attributes);
    attributes.lpSecurityDescriptor = descriptor;
    attributes.bInheritHandle = FALSE;
    // One instance only, and none from another machine: a second creator fails instead of joining, and a remote
    // client cannot reach it even if a firewall rule would have allowed the name to be guessed.
    const HANDLE pipe = CreateNamedPipeW(name.c_str(),
                                         PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                         PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                                         1, 64 * 1024, 64 * 1024, 0, &attributes);
    const DWORD code = pipe == INVALID_HANDLE_VALUE ? GetLastError() : 0;
    LocalFree(descriptor);
    if (pipe == INVALID_HANDLE_VALUE) {
        error = "the agent pipe " + ToNarrow(name) + " could not be created (" + Win32Text(code) + ")";
        return nullptr;
    }
    return pipe;
}

const char* AgentAdmissionName(AgentAdmission admission) {
    switch (admission) {
        case AgentAdmission::Accepted:
            return "accepted";
        case AgentAdmission::NonceMismatch:
            return "nonce mismatch";
        case AgentAdmission::NoClientProcess:
            return "the pipe could not name its client";
        case AgentAdmission::ProcessMismatch:
            return "a different process than the one this tray started";
        case AgentAdmission::ImageMismatch:
            return "a different image, or one whose path could not be read";
    }
    return "unknown";
}

AgentAdmission DecideAgentAdmission(const AgentAdmissionInput& input) {
    // The nonce first: it is the per-launch secret, so a mismatch means this is not the agent this tray started,
    // and nothing about the process behind it is worth looking up.
    std::vector<uint8_t> expected;
    std::vector<uint8_t> received;
    if (input.expected_nonce_hex.empty())
        return AgentAdmission::NonceMismatch;
    if (!FromHex(input.expected_nonce_hex, expected) || !FromHex(input.received_nonce_hex, received))
        return AgentAdmission::NonceMismatch;
    if (expected.size() != received.size())
        return AgentAdmission::NonceMismatch;
    if (!ConstantTimeEquals(std::string_view(reinterpret_cast<const char*>(expected.data()), expected.size()),
                            std::string_view(reinterpret_cast<const char*>(received.data()), received.size())))
        return AgentAdmission::NonceMismatch;
    if (input.client_process_id == 0)
        return AgentAdmission::NoClientProcess;
    if (input.expected_process_id != 0 && input.expected_process_id != input.client_process_id)
        return AgentAdmission::ProcessMismatch;
    if (input.client_image.empty() || input.expected_image.empty())
        return AgentAdmission::ImageMismatch;
    // Ordinal and case-insensitive, the way Windows compares two paths of one image.
    if (CompareStringOrdinal(input.client_image.c_str(), -1, input.expected_image.c_str(), -1, TRUE) != CSTR_EQUAL)
        return AgentAdmission::ImageMismatch;
    return AgentAdmission::Accepted;
}

JOBOBJECT_EXTENDED_LIMIT_INFORMATION AgentJobLimits() {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_PROCESS_MEMORY |
                                              JOB_OBJECT_LIMIT_SILENT_BREAKAWAY_OK;
    limits.ProcessMemoryLimit = static_cast<SIZE_T>(1) << 30;
    return limits;
}

}  // namespace ce::frontend::agent
