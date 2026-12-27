// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/agent/agent_host.h"

#include <algorithm>
#include <chrono>
#include <vector>

namespace ce::frontend::agent {
namespace {

using ::ce::frontend::webui::ToHex;

constexpr size_t kReadChunkBytes = 16 * 1024;
constexpr size_t kPipeSuffixBytes = 16;
constexpr size_t kMaxLoggedSentenceBytes = 160;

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

std::wstring ParentDirectoryOf(const std::wstring& path) {
    const size_t separator = path.find_last_of(L"\\/");
    if (separator == std::wstring::npos || separator == 0)
        return {};
    return path.substr(0, separator);
}

// Loads userenv.dll from System32 on demand so CreateProcessWithTokenW can pass the desktop user's own environment
// block (USERPROFILE, LOCALAPPDATA, TEMP) instead of an elevated or alternate-account tray's environment.
class ShellEnvironmentBlock {
public:
    explicit ShellEnvironmentBlock(HANDLE token) {
        using CreateFn = BOOL(WINAPI*)(LPVOID*, HANDLE, BOOL);
        module_ = LoadLibraryExW(L"userenv.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (module_ == nullptr)
            return;
        const auto create = reinterpret_cast<CreateFn>(GetProcAddress(module_, "CreateEnvironmentBlock"));
        destroy_ = reinterpret_cast<DestroyFn>(GetProcAddress(module_, "DestroyEnvironmentBlock"));
        if (create == nullptr || destroy_ == nullptr)
            return;
        if (!create(&block_, token, FALSE))
            block_ = nullptr;
    }
    ~ShellEnvironmentBlock() {
        if (block_ != nullptr && destroy_ != nullptr)
            destroy_(block_);
        if (module_ != nullptr)
            FreeLibrary(module_);
    }
    ShellEnvironmentBlock(const ShellEnvironmentBlock&) = delete;
    ShellEnvironmentBlock& operator=(const ShellEnvironmentBlock&) = delete;

    LPVOID get() const { return block_; }

private:
    using DestroyFn = BOOL(WINAPI*)(LPVOID);
    HMODULE module_ = nullptr;
    DestroyFn destroy_ = nullptr;
    LPVOID block_ = nullptr;
};

std::string ExitCodeText(DWORD code) {
    return FormatAgentExitCode(code);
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

AgentHost::AgentHost(AgentHostOptions options) : options_(std::move(options)) {
    if (!options_.random)
        options_.random = ::ce::frontend::webui::SystemRandomBytes;
    if (!options_.now_ms)
        options_.now_ms = [] { return SteadyMs(); };
    restart_ = AgentRestartPolicy(options_.restart_min_interval_ms);
    stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
}

AgentHost::~AgentHost() {
    Stop();
    if (io_event_ != nullptr) CloseHandle(io_event_);
    if (stop_event_ != nullptr) CloseHandle(stop_event_);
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
    if (stop_event_ != nullptr)
        ResetEvent(stop_event_);
    if (io_event_ == nullptr) {
        io_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (io_event_ == nullptr) {
            error = "the agent pipe event could not be created (" + Win32Text(GetLastError()) + ")";
            return false;
        }
    }
    const AgentLaunchIdentity identity = ResolveAgentLaunchIdentity();
    if (identity.token == AgentLaunchToken::Refused) {
        // Refuse, and say so, rather than start the agent with our own elevated token.
        error = identity.reason;
        Log(2, error);
        return false;
    }
    // One line per start, and starts are throttled by the restart window: the identity is the first thing to read
    // when an elevated tray's agent misbehaves.
    Log(0, std::string("launch identity: ") + identity.reason +
               (identity.desktop_sid.empty() ? std::string() : " (pipe also grants the shell's account)"));
    std::wstring sddl;
    if (!BuildAgentPipeSddl(identity.tray_sid, identity.desktop_sid, sddl)) {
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
    for (const std::string& file : options_.files)
        command_line += L" --file=" + QuoteAgentLaunchArgument(ToWide(file));
    if (!SpawnAgent(command_line, identity.token, error) || !ConnectAndAdmit(error)) {
        Log(2, error);
        TeardownLocked();
        return false;
    }
    Log(0, "started pid " + std::to_string(process_id_) + " on " + ToNarrow(pipe_name_));
    return true;
}

bool AgentHost::SpawnAgent(const std::wstring& command_line, AgentLaunchToken token, std::string& error) {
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
    if (token == AgentLaunchToken::Shell) {
        HANDLE shell_token = DuplicateShellToken();
        if (shell_token == nullptr) {
            error = "an elevated tray could not borrow the desktop shell's token to start the agent unelevated";
            return false;
        }
        // Explicitly target the interactive desktop and pass the desktop user's own environment block, matching
        // installer/integration.cpp's LaunchAsInteractiveUser: without them, Secondary Logon can hand an alternate
        // administrator's USERPROFILE/LOCALAPPDATA or miss desktop binding for interactive dialogs.
        startup.lpDesktop = const_cast<LPWSTR>(L"winsta0\\default");
        ShellEnvironmentBlock environment(shell_token);
        const DWORD shell_flags = flags | (environment.get() != nullptr ? CREATE_UNICODE_ENVIRONMENT : 0);
        const std::wstring work_dir = ParentDirectoryOf(image);
        const BOOL created = CreateProcessWithTokenW(
            shell_token, LOGON_WITH_PROFILE, image.c_str(), mutable_command.data(), shell_flags, environment.get(),
            work_dir.empty() ? nullptr : work_dir.c_str(), &startup, &process);
        const DWORD code = created ? 0 : GetLastError();
        CloseHandle(shell_token);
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
        HANDLE waits[3] = {io_event_, nullptr, nullptr};
        DWORD count = 1;
        DWORD process_index = WAIT_FAILED;
        DWORD stop_index = WAIT_FAILED;
        if (process_ != nullptr) {
            process_index = count;
            waits[count++] = process_;
        }
        if (stop_event_ != nullptr) {
            stop_index = count;
            waits[count++] = stop_event_;
        }
        const DWORD wait = WaitForMultipleObjects(count, waits, FALSE, static_cast<DWORD>(options_.connect_timeout_ms));
        if (wait != WAIT_OBJECT_0) {
            // Cancel before the stack's OVERLAPPED goes away, and wait for the cancellation to complete.
            CancelIoEx(pipe_, &overlapped);
            WaitForSingleObject(io_event_, INFINITE);
            if (process_ != nullptr &&
                (wait == WAIT_OBJECT_0 + process_index || WaitForSingleObject(process_, 0) == WAIT_OBJECT_0)) {
                DWORD exit_code = 0;
                const bool known = GetExitCodeProcess(process_, &exit_code) != FALSE;
                error = "the agent exited before connecting to its pipe (code " +
                        (known ? ExitCodeText(exit_code) : std::string("unknown")) + ")";
            } else if (stop_event_ != nullptr && wait == WAIT_OBJECT_0 + stop_index) {
                error = "the desktop-user agent is stopping";
            } else {
                error = "the agent did not connect to its pipe in time";
            }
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
    if (!ReadFrameLocked(AgentDirection::Request, hello, deadline, error)) {
        if (process_ != nullptr && WaitForSingleObject(process_, 0) == WAIT_OBJECT_0) {
            DWORD exit_code = 0;
            if (GetExitCodeProcess(process_, &exit_code))
                error += " (agent exited with code " + ExitCodeText(exit_code) + ")";
        }
        return false;
    }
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
    // Wake any in-flight overlapped pipe wait (such as a modal folder picker) before acquiring mutex_.
    if (stop_event_ != nullptr)
        SetEvent(stop_event_);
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
        HANDLE waits[2] = {io_event_, stop_event_};
        const DWORD count = stop_event_ != nullptr ? 2u : 1u;
        const DWORD wait = WaitForMultipleObjects(count, waits, FALSE, static_cast<DWORD>(std::min<int64_t>(remaining, 0x7FFFFFFF)));
        if (wait != WAIT_OBJECT_0) {
            CancelIoEx(pipe_, &overlapped);
            WaitForSingleObject(io_event_, INFINITE);
            error = wait == WAIT_OBJECT_0 + 1 ? "the desktop-user agent is stopping" : "the agent did not answer in time";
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

int64_t AgentCallBudgetMs(AgentOp op, int64_t call_timeout_ms) {
    if (call_timeout_ms < kAgentCallTimeoutMs)
        return call_timeout_ms;
    int64_t budget = 0;
    switch (op) {
        case AgentOp::PickFolder:
            budget = 300000;
            break;
        case AgentOp::MediaSegment:
        case AgentOp::DiscoverGames:
            budget = 30000;
            break;
        case AgentOp::OpenForRead:
        case AgentOp::ListFolder:
        case AgentOp::Rename:
        case AgentOp::Recycle:
        case AgentOp::Reveal:
        case AgentOp::Launch:
        case AgentOp::Thumbnail:
        case AgentOp::ProbeMedia:
        case AgentOp::FindGameExecutable:
        case AgentOp::OpenExternal:
            budget = 15000;
            break;
        case AgentOp::Hello:
        case AgentOp::ListWindows:
            break;
    }
    return (std::max)(budget, call_timeout_ms);
}

AgentFrame AgentHost::Call(const AgentFrame& request) {
    const AgentCallQueue::Turn turn(calls_);
    std::lock_guard<std::mutex> lock(mutex_);
    ReapLocked();
    const int64_t now = now_ms();
    if (pipe_ == nullptr) {
        // A lost agent is replaced here, up to the restart policy; a crash loop must not become a launch loop.
        RestartLocked(now);
        if (pipe_ == nullptr)
            return MakeAgentRefusal(HeaderOf(request), AgentStatus::Unavailable,
                                    started_once_ ? "The desktop-user agent is restarting. Try again in a few seconds."
                                                  : "The desktop-user agent is not running.");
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
    // Read again: replacing a lost agent above may have taken seconds that are not this request's.
    const int64_t asked = now_ms();
    const int64_t deadline = asked + AgentCallBudgetMs(request.op, options_.call_timeout_ms);
    std::string error;
    AgentFrame reply;
    if (!WriteFrameLocked(bytes, deadline, error) ||
        !ReadFrameLocked(AgentDirection::Response, reply, deadline, error)) {
        const std::string line = "op " + op_name + " failed after " + std::to_string(now_ms() - asked) + " ms: " + error;
        const std::string key = op_name + "/io";
        const auto gate = failure_gate_.Observe(key, line, now);
        if (gate)
            Log(1, line + ::ce::frontend::SuppressedNote(gate.suppressed));
        TeardownLocked();
        return MakeAgentRefusal(HeaderOf(request), AgentStatus::Internal,
                                "The desktop-user agent stopped answering. Try again.");
    }
    if (reply.request_id != request.request_id || reply.op != request.op) {
        Log(2, "the agent answered a different request than op " + op_name);
        TeardownLocked();
        return MakeAgentRefusal(HeaderOf(request), AgentStatus::Internal,
                                "The desktop-user agent answered the wrong request.");
    }
    if (!AgentStatusIsOk(static_cast<uint16_t>(reply.status))) {
        const std::string key = op_name + "/" + AgentStatusName(reply.status);
        // The agent's sentence is the only record of why: its own log goes to a debugger, not to the session's files.
        std::string line = key;
        if (!reply.strings.empty())
            line += ": " + reply.strings.front().substr(0, kMaxLoggedSentenceBytes);
        const auto gate = failure_gate_.Observe(key, line, now);
        if (gate)
            Log(1, line + ::ce::frontend::SuppressedNote(gate.suppressed));
    }
    return reply;
}

}  // namespace ce::frontend::agent
