// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/agent/agent_host.h"

#include <sddl.h>

#include <algorithm>
#include <chrono>
#include <vector>

#include "frontend/app/desktop_user_open.h"

namespace ce::frontend::agent {
namespace {

using ::ce::frontend::webui::ConstantTimeEquals;
using ::ce::frontend::webui::FromHex;
using ::ce::frontend::webui::ToHex;

constexpr size_t kReadChunkBytes = 16 * 1024;
constexpr size_t kPipeSuffixBytes = 16;

std::string Win32Text(DWORD code) {
    return "Win32 " + std::to_string(code);
}

int64_t SteadyMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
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

std::string CurrentUserSid() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
        return {};
    const std::string sid = SidStringFromToken(token);
    CloseHandle(token);
    return sid;
}

// The desktop user is the account that owns the shell window: with an elevated tray started through alternate
// credentials that is a different account from ours, and it is the one the agent has to run as.
std::string ShellUserSid() {
    const HWND shell = GetShellWindow();
    if (shell == nullptr)
        return {};
    DWORD process_id = 0;
    GetWindowThreadProcessId(shell, &process_id);
    if (process_id == 0)
        return {};
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, process_id);
    if (process == nullptr)
        return {};
    HANDLE token = nullptr;
    const bool opened = OpenProcessToken(process, TOKEN_QUERY, &token) != FALSE;
    CloseHandle(process);
    if (!opened)
        return {};
    const std::string sid = SidStringFromToken(token);
    CloseHandle(token);
    return sid;
}

std::wstring OwnImagePath() {
    wchar_t path[32768];
    const DWORD length = GetModuleFileNameW(nullptr, path, static_cast<DWORD>(sizeof(path) / sizeof(path[0])));
    return length == 0 ? std::wstring() : std::wstring(path, length);
}

std::wstring ClientImagePath(uint32_t process_id) {
    if (process_id == 0)
        return {};
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, process_id);
    if (process == nullptr)
        return {};
    wchar_t path[32768];
    DWORD size = static_cast<DWORD>(sizeof(path) / sizeof(path[0]));
    const bool read = QueryFullProcessImageNameW(process, 0, path, &size) != FALSE;
    CloseHandle(process);
    return read ? std::wstring(path, size) : std::wstring();
}

// The desktop shell's own token, made primary for a launch: the documented way to start a medium-integrity child
// from an elevated process (CreateProcessWithTokenW needs SeImpersonatePrivilege, which an elevated tray holds).
HANDLE DuplicateShellToken() {
    const HWND shell = GetShellWindow();
    if (shell == nullptr)
        return nullptr;
    DWORD process_id = 0;
    GetWindowThreadProcessId(shell, &process_id);
    if (process_id == 0)
        return nullptr;
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, process_id);
    if (process == nullptr)
        return nullptr;
    HANDLE token = nullptr;
    const bool opened = OpenProcessToken(process, TOKEN_DUPLICATE | TOKEN_QUERY, &token) != FALSE;
    CloseHandle(process);
    if (!opened)
        return nullptr;
    HANDLE primary = nullptr;
    const bool duplicated =
        DuplicateTokenEx(token, TOKEN_ASSIGN_PRIMARY | TOKEN_DUPLICATE | TOKEN_QUERY | TOKEN_ADJUST_DEFAULT |
                                    TOKEN_ADJUST_SESSIONID,
                         nullptr, SecurityImpersonation, TokenPrimary, &primary) != FALSE;
    CloseHandle(token);
    return duplicated ? primary : nullptr;
}

std::string ExitCodeText(DWORD code) {
    return std::to_string(code) + " (" + AgentExitCodeName(static_cast<int>(code)) + ")";
}

// A reply ready for the wire, or "" when it does not fit its op's reply shape. A refusal always fits: it is one
// sentence inside the shape's one string, which is why every refusal can reach the other end.
std::string EncodeReply(const AgentFrame& frame) {
    std::string bytes;
    AgentCodecError error = AgentCodecError::None;
    if (!EncodeAgentFrame(frame, AgentDirection::Response, bytes, error))
        return {};
    return bytes;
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
    // one when the tray user is the desktop user, which is the ordinary unelevated launch.
    std::string text = "D:P(A;;GA;;;";
    text.append(tray_sid);
    text.push_back(')');
    if (!desktop_sid.empty() && desktop_sid != tray_sid) {
        text.append("(A;;GA;;;");
        text.append(desktop_sid);
        text.push_back(')');
    }
    sddl = ToWide(text);
    return !sddl.empty();
}

void ResolveAgentUserSids(std::wstring& tray_sid, std::wstring& desktop_sid) {
    tray_sid.clear();
    desktop_sid.clear();
    const std::string tray = CurrentUserSid();
    if (tray.empty())
        return;
    tray_sid = ToWide(tray);
    const std::string desktop = ShellUserSid();
    if (!desktop.empty() && desktop != tray)
        desktop_sid = ToWide(desktop);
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

AgentHost::AgentHost(AgentHostOptions options) : options_(std::move(options)) {
    if (!options_.random)
        options_.random = ::ce::frontend::webui::SystemRandomBytes;
    if (!options_.now_ms)
        options_.now_ms = [] { return SteadyMs(); };
    restart_ = AgentRestartPolicy(options_.restart_min_interval_ms);
}

AgentHost::~AgentHost() {
    Stop();
}

int64_t AgentHost::now_ms() const {
    return options_.now_ms ? options_.now_ms() : SteadyMs();
}

void AgentHost::Log(int32_t level, const std::string& line) const {
    if (options_.log)
        options_.log(level, "[WebUI.Agent] " + line);
}

std::string AgentHost::NextNonceHex() {
    if (!options_.nonce_hex.empty())
        return options_.nonce_hex;
    uint8_t bytes[kNonceBytes] = {};
    if (!options_.random || !options_.random(bytes, sizeof(bytes)))
        return {};
    return ToHex(bytes, sizeof(bytes));
}

bool AgentHost::Start(std::string& error) {
    std::lock_guard<std::mutex> lock(mutex_);
    return StartLocked(error);
}

bool AgentHost::StartLocked(std::string& error) {
    error.clear();
    if (pipe_ != nullptr)
        return true;
    // An explicit start arms the restart rule; nothing else does, so a route can never launch the agent itself.
    started_once_ = true;
    if (io_event_ == nullptr) {
        io_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (io_event_ == nullptr) {
            error = "the agent pipe event could not be created (" + Win32Text(GetLastError()) + ")";
            return false;
        }
    }
    std::wstring tray_sid;
    std::wstring desktop_sid;
    ResolveAgentUserSids(tray_sid, desktop_sid);
    if (::ce::frontend::IsProcessElevated() && desktop_sid.empty()) {
        // Without the desktop user's SID the agent could only be started with our own elevated token, which is the
        // one thing this process must never do: refuse, and say so, instead of quietly becoming the problem.
        error =
            "an elevated tray cannot start the desktop-user agent: the desktop shell did not name the desktop user";
        Log(2, error);
        return false;
    }
    std::wstring sddl;
    if (!BuildAgentPipeSddl(ToNarrow(tray_sid), ToNarrow(desktop_sid), sddl)) {
        error = "the agent pipe DACL could not be described: no user SID to grant it to";
        Log(2, error);
        return false;
    }
    nonce_hex_ = NextNonceHex();
    if (nonce_hex_.empty()) {
        error = "no randomness for the agent nonce";
        Log(2, error);
        return false;
    }
    uint8_t suffix[kPipeSuffixBytes] = {};
    if (!options_.random || !options_.random(suffix, sizeof(suffix))) {
        error = "no randomness for the agent pipe name";
        Log(2, error);
        return false;
    }
    if (!BuildAgentPipeName(ToHex(suffix, sizeof(suffix)), pipe_name_)) {
        error = "the agent pipe name could not be built";
        Log(2, error);
        return false;
    }
    pipe_ = CreateAgentPipe(pipe_name_, sddl, error);
    if (pipe_ == nullptr) {
        Log(2, error);
        return false;
    }
    const std::wstring image = options_.executable.empty() ? OwnImagePath() : options_.executable;
    if (image.empty()) {
        error = "this executable's own path could not be read";
        TeardownLocked();
        Log(2, error);
        return false;
    }
    const uint32_t parent_pid = options_.parent_pid != 0 ? options_.parent_pid : GetCurrentProcessId();
    std::wstring command_line = L"\"" + image + L"\" --ce-webui-agent --pipe=" + pipe_name_ +
                                L" --nonce=" + ToWide(nonce_hex_) + L" --parent=" + std::to_wstring(parent_pid);
    // The roots are quoted because a settings folder may contain a space, and they are the whole of what the agent
    // may touch: without one it refuses every path it is given instead of guessing at a default. Quoting alone is not
    // enough for a root that ends in a separator - a whole drive, "D:\" - because that backslash would escape the
    // closing quote and arrive as "D:" plus a stray quote, which the agent then drops.
    for (const std::string& root : options_.roots)
        command_line += L" --root=" + QuoteAgentLaunchArgument(ToWide(root));
    if (!SpawnAgent(command_line, error) || !ConnectAndAdmit(error)) {
        Log(2, error);
        TeardownLocked();
        return false;
    }
    restart_.NoteRestart(now_ms());
    Log(0, "started pid " + std::to_string(process_id_) + " on " + ToNarrow(pipe_name_));
    return true;
}

bool AgentHost::SpawnAgent(const std::wstring& command_line, std::string& error) {
    const std::wstring image = options_.executable.empty() ? OwnImagePath() : options_.executable;
    std::vector<wchar_t> mutable_command(command_line.begin(), command_line.end());
    mutable_command.push_back(L'\0');
    STARTUPINFOW startup = {};
    startup.cb = sizeof(startup);
    // A windowless helper never gets a window and never shows the GUI start feedback: the app is a GUI-subsystem
    // image even for this role, and CREATE_NO_WINDOW does not suppress that feedback.
    startup.dwFlags = STARTF_USESHOWWINDOW | STARTF_FORCEOFFFEEDBACK;
    startup.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION process = {};
    // Suspended, so the child cannot run a single instruction before it is inside the job that owns its lifetime.
    const DWORD flags = CREATE_SUSPENDED;
    if (::ce::frontend::IsProcessElevated()) {
        HANDLE token = DuplicateShellToken();
        if (token == nullptr) {
            error = "an elevated tray could not borrow the desktop shell's token to start the agent unelevated";
            return false;
        }
        const BOOL created = CreateProcessWithTokenW(token, 0, image.c_str(), mutable_command.data(), flags, nullptr,
                                                     nullptr, &startup, &process);
        const DWORD code = created ? 0 : GetLastError();
        CloseHandle(token);
        if (!created) {
            error = "the agent could not be started as the desktop user (" + Win32Text(code) + ")";
            return false;
        }
    } else if (!CreateProcessW(image.c_str(), mutable_command.data(), nullptr, nullptr, FALSE, flags, nullptr, nullptr,
                               &startup, &process)) {
        error = "the agent could not be started (" + Win32Text(GetLastError()) + ")";
        return false;
    }
    process_ = process.hProcess;
    process_id_ = process.dwProcessId;
    job_ = CreateJobObjectW(nullptr, nullptr);
    if (job_ == nullptr) {
        error = "the agent's job object could not be created (" + Win32Text(GetLastError()) + ")";
        // The child is still suspended and no job owns it, and the caller only closes process_: nothing would ever
        // resume or end it, so every failed attempt would leave one more stuck process behind while the restart
        // window admitted another attempt ten seconds later. It is ended here, as the two branches below end theirs.
        TerminateProcess(process_, 1);
        CloseHandle(process.hThread);
        return false;
    }
    // KILL_ON_JOB_CLOSE is the tray-crash guarantee: when this process dies the last job handle closes and Windows
    // kills everything the job holds. The commit limit keeps a runaway agent from taking the machine's memory with
    // it, which matters because the page can ask it to read a file of any size. SILENT_BREAKAWAY_OK is what keeps a
    // launched program out of the job (below), and it is a property of the job rather than a flag on each start.
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = AgentJobLimits();
    if (!SetInformationJobObject(job_, JobObjectExtendedLimitInformation, &limits, sizeof(limits)) ||
        !AssignProcessToJobObject(job_, process_)) {
        error = "the agent could not be put in its job (" + Win32Text(GetLastError()) + ")";
        // A suspended child that is not in the job and whose handle is about to be closed would stay suspended
        // forever, so it is ended here rather than left to the job that does not own it.
        TerminateProcess(process_, 1);
        CloseHandle(process.hThread);
        return false;
    }
    if (ResumeThread(process.hThread) == static_cast<DWORD>(-1)) {
        error = "the agent could not be resumed (" + Win32Text(GetLastError()) + ")";
        TerminateProcess(process_, 1);
        CloseHandle(process.hThread);
        return false;
    }
    CloseHandle(process.hThread);
    return true;
}

bool AgentHost::ConnectAndAdmit(std::string& error) {
    OVERLAPPED overlapped = {};
    overlapped.hEvent = io_event_;
    ResetEvent(io_event_);
    const BOOL connected = ConnectNamedPipe(pipe_, &overlapped);
    const DWORD code = connected ? ERROR_SUCCESS : GetLastError();
    if (!connected && code != ERROR_PIPE_CONNECTED) {
        if (code != ERROR_IO_PENDING) {
            error = "the agent pipe could not accept a connection (" + Win32Text(code) + ")";
            return false;
        }
        if (WaitForSingleObject(io_event_, static_cast<DWORD>(options_.connect_timeout_ms)) != WAIT_OBJECT_0) {
            // Cancel before the stack's OVERLAPPED goes away, and wait for the cancellation to complete.
            CancelIoEx(pipe_, &overlapped);
            WaitForSingleObject(io_event_, INFINITE);
            error = "the agent did not connect to its pipe in time";
            return false;
        }
        DWORD transferred = 0;
        if (!GetOverlappedResult(pipe_, &overlapped, &transferred, FALSE)) {
            error = "the agent pipe reported a failed connection (" + Win32Text(GetLastError()) + ")";
            return false;
        }
    }

    AgentFrame hello;
    const int64_t deadline = now_ms() + options_.connect_timeout_ms;
    if (!ReadFrameLocked(AgentDirection::Request, hello, deadline, error))
        return false;
    const std::wstring image = options_.executable.empty() ? OwnImagePath() : options_.executable;
    AgentAdmissionInput input;
    input.expected_nonce_hex = nonce_hex_;
    input.received_nonce_hex = hello.strings.empty() ? std::string() : hello.strings.front();
    input.expected_process_id = process_id_;
    ULONG client_pid = 0;
    if (GetNamedPipeClientProcessId(pipe_, &client_pid))
        input.client_process_id = client_pid;
    input.expected_image = image;
    input.client_image = ClientImagePath(input.client_process_id);
    if (hello.op != AgentOp::Hello) {
        // The agent's first frame is the handshake by contract. Anything else is refused before its content is
        // read as a nonce, so a wrong envelope cannot look like a wrong secret.
        Log(2, "refused a connection: the first frame was not the handshake (op " +
                   std::to_string(static_cast<uint16_t>(hello.op)) + ")");
        std::string ignored;
        WriteFrameLocked(EncodeReply(MakeAgentRefusal(HeaderOf(hello), AgentStatus::Refused,
                                                      "the first frame was not the handshake")),
                         now_ms() + options_.call_timeout_ms, ignored);
        error = "the agent's first frame was not the handshake";
        return false;
    }
    const AgentAdmission admission = DecideAgentAdmission(input);
    if (admission != AgentAdmission::Accepted) {
        // The refusal is answered before the pipe closes, so the agent can name it in its own log rather than
        // guessing from a broken pipe.
        Log(2, "refused a connection: " + std::string(AgentAdmissionName(admission)) + " (client pid " +
                   std::to_string(input.client_process_id) + ")");
        std::string ignored;
        WriteFrameLocked(EncodeReply(MakeAgentRefusal(HeaderOf(hello), AgentStatus::Refused,
                                                      AgentAdmissionName(admission))),
                         now_ms() + options_.call_timeout_ms, ignored);
        error = std::string("the agent was refused: ") + AgentAdmissionName(admission);
        return false;
    }
    AgentFrame verdict;
    verdict.request_id = hello.request_id;
    verdict.op = AgentOp::Hello;
    verdict.status = AgentStatus::Ok;
    return WriteFrameLocked(EncodeReply(verdict), now_ms() + options_.call_timeout_ms, error);
}

void AgentHost::TeardownLocked() {
    if (pipe_ != nullptr) {
        DisconnectNamedPipe(pipe_);
        CloseHandle(pipe_);
        pipe_ = nullptr;
    }
    if (process_ != nullptr) {
        CloseHandle(process_);
        process_ = nullptr;
    }
    if (job_ != nullptr) {
        // Closing the last job handle kills what is still inside, which is what makes a stuck agent impossible to
        // leave behind.
        CloseHandle(job_);
        job_ = nullptr;
    }
    process_id_ = 0;
}

void AgentHost::ReapLocked() {
    if (process_ == nullptr)
        return;
    if (WaitForSingleObject(process_, 0) != WAIT_OBJECT_0)
        return;
    DWORD exit_code = 0;
    const bool known = GetExitCodeProcess(process_, &exit_code) != FALSE;
    Log(known && exit_code == 0 ? 0 : 1,
        "the agent exited with code " + (known ? ExitCodeText(exit_code) : std::string("an unknown code")));
    TeardownLocked();
}

bool AgentHost::RestartLocked(int64_t now) {
    if (!started_once_ || !restart_.MayRestart(now))
        return false;
    restart_.NoteRestart(now);
    std::string error;
    if (StartLocked(error))
        return true;
    Log(1, "restarting the agent failed: " + error);
    return false;
}

void AgentHost::Stop() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (pipe_ == nullptr && process_ == nullptr && job_ == nullptr)
        return;
    if (pipe_ != nullptr) {
        // Closing the pipe is the orderly stop: the agent's read fails, it exits 0, and nothing has to be killed.
        DisconnectNamedPipe(pipe_);
        CloseHandle(pipe_);
        pipe_ = nullptr;
    }
    if (process_ != nullptr) {
        if (WaitForSingleObject(process_, static_cast<DWORD>(options_.exit_wait_ms)) == WAIT_OBJECT_0) {
            DWORD exit_code = 0;
            if (GetExitCodeProcess(process_, &exit_code))
                Log(0, "the agent exited with code " + ExitCodeText(exit_code));
        } else if (job_ != nullptr) {
            Log(1, "the agent did not exit on a closed pipe; terminating its job");
            TerminateJobObject(job_, 1);
        }
        CloseHandle(process_);
        process_ = nullptr;
    }
    if (job_ != nullptr) {
        CloseHandle(job_);
        job_ = nullptr;
    }
    process_id_ = 0;
}

bool AgentHost::running() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return pipe_ != nullptr && process_ != nullptr;
}

bool AgentHost::OverlappedIoLocked(bool writing, char* buffer, size_t capacity, size_t& done, int64_t deadline_ms,
                                   std::string& error) {
    done = 0;
    OVERLAPPED overlapped = {};
    overlapped.hEvent = io_event_;
    ResetEvent(io_event_);
    const DWORD length = static_cast<DWORD>(std::min<size_t>(capacity, 0x7FFFFFFF));
    const BOOL started = writing ? WriteFile(pipe_, buffer, length, nullptr, &overlapped)
                                 : ReadFile(pipe_, buffer, length, nullptr, &overlapped);
    if (!started) {
        const DWORD code = GetLastError();
        if (code != ERROR_IO_PENDING) {
            error = "the agent pipe failed (" + Win32Text(code) + ")";
            return false;
        }
        const int64_t remaining = deadline_ms - now_ms();
        if (remaining <= 0) {
            CancelIoEx(pipe_, &overlapped);
            WaitForSingleObject(io_event_, INFINITE);
            error = "the agent did not answer in time";
            return false;
        }
        const DWORD wait = WaitForSingleObject(io_event_, static_cast<DWORD>(std::min<int64_t>(remaining, 0x7FFFFFFF)));
        if (wait != WAIT_OBJECT_0) {
            CancelIoEx(pipe_, &overlapped);
            WaitForSingleObject(io_event_, INFINITE);
            error = "the agent did not answer in time";
            return false;
        }
    }
    DWORD transferred = 0;
    if (!GetOverlappedResult(pipe_, &overlapped, &transferred, FALSE)) {
        error = "the agent pipe failed (" + Win32Text(GetLastError()) + ")";
        return false;
    }
    done = transferred;
    return true;
}

bool AgentHost::WriteFrameLocked(const std::string& bytes, int64_t deadline_ms, std::string& error) {
    size_t sent = 0;
    while (sent < bytes.size()) {
        size_t done = 0;
        if (!OverlappedIoLocked(true, const_cast<char*>(bytes.data()) + sent, bytes.size() - sent, done, deadline_ms,
                                error))
            return false;
        if (done == 0) {
            error = "the agent pipe accepted no bytes";
            return false;
        }
        sent += done;
    }
    return true;
}

bool AgentHost::ReadFrameLocked(AgentDirection direction, AgentFrame& frame, int64_t deadline_ms, std::string& error) {
    AgentFrameReader reader;
    for (;;) {
        const AgentDecodeResult result = reader.Next(frame, direction);
        if (result.outcome == AgentDecodeOutcome::Frame)
            return true;
        if (result.outcome != AgentDecodeOutcome::MoreNeeded) {
            error = std::string("the agent sent a frame this build cannot read: ") + AgentCodecErrorName(result.error);
            return false;
        }
        char chunk[kReadChunkBytes];
        size_t done = 0;
        if (!OverlappedIoLocked(false, chunk, sizeof(chunk), done, deadline_ms, error))
            return false;
        if (done == 0) {
            error = "the agent closed the pipe";
            return false;
        }
        AgentCodecError append_error = AgentCodecError::None;
        if (!reader.Append(std::string_view(chunk, done), append_error)) {
            error = std::string("the agent sent a frame this build cannot read: ") +
                    AgentCodecErrorName(append_error);
            return false;
        }
    }
}

AgentFrame AgentHost::Call(const AgentFrame& request) {
    std::lock_guard<std::mutex> lock(mutex_);
    ReapLocked();
    const int64_t now = now_ms();
    if (pipe_ == nullptr) {
        // A crashed agent is replaced at most once per restart window; a crash loop must not become a launch loop.
        RestartLocked(now);
        if (pipe_ == nullptr)
            return MakeAgentRefusal(HeaderOf(request), AgentStatus::Unavailable,
                                    "The desktop-user agent is not running.");
    }
    ++call_count_;
    const std::string op_name = AgentOpName(static_cast<uint16_t>(request.op));
    std::string bytes;
    AgentCodecError codec_error = AgentCodecError::None;
    if (!EncodeAgentFrame(request, AgentDirection::Request, bytes, codec_error)) {
        const std::string line = "refused op " + op_name + " before sending it: " + AgentCodecErrorName(codec_error);
        const std::string key = op_name + "/send";
        const auto gate = failure_gate_.Observe(key, line, now);
        if (gate)
            Log(1, line + ::ce::frontend::SuppressedNote(gate.suppressed));
        return MakeAgentRefusal(HeaderOf(request), AgentStatus::Refused, line);
    }
    const int64_t deadline = now + options_.call_timeout_ms;
    std::string error;
    AgentFrame reply;
    if (!WriteFrameLocked(bytes, deadline, error) ||
        !ReadFrameLocked(AgentDirection::Response, reply, deadline, error)) {
        const std::string line = "op " + op_name + " failed: " + error;
        const std::string key = op_name + "/io";
        const auto gate = failure_gate_.Observe(key, line, now);
        if (gate)
            Log(1, line + ::ce::frontend::SuppressedNote(gate.suppressed));
        TeardownLocked();
        return MakeAgentRefusal(HeaderOf(request), AgentStatus::Internal,
                                "The desktop-user agent stopped answering.");
    }
    if (reply.request_id != request.request_id || reply.op != request.op) {
        Log(2, "the agent answered a different request than op " + op_name);
        TeardownLocked();
        return MakeAgentRefusal(HeaderOf(request), AgentStatus::Internal,
                                "The desktop-user agent answered the wrong request.");
    }
    if (!AgentStatusIsOk(static_cast<uint16_t>(reply.status))) {
        const std::string key = op_name + "/" + AgentStatusName(reply.status);
        const auto gate = failure_gate_.Observe(key, key, now);
        if (gate)
            Log(1, key + ::ce::frontend::SuppressedNote(gate.suppressed));
    }
    return reply;
}

}  // namespace ce::frontend::agent
