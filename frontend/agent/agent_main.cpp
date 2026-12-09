// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The desktop-user agent process (llm-wiki/webui.md, slice 1C, invariant 3).
//
// This is the process that performs every user-path action the page asks for: it runs with the desktop user's own
// token, at the desktop user's integrity level, so a file it reads or a program it starts is that person's action
// and not the elevated tray's. WinMain dispatches here on the exact token --ce-webui-agent and returns the value
// below, so this process initializes none of the runtime: no settings, no logging, no session claim.
//
// The tray creates the pipe before it starts this process and passes the name, the per-launch nonce and its own
// pid. The first frame is the nonce, which proves to the tray that this is the agent it started; the tray answers
// with its verdict and the rest of the session is requests and replies. The process also ends when the --parent
// process ends, and the tray's kill-on-close job ends it if the tray itself dies first.
//
// Diagnostics go to the debugger output: this process has no runtime to log into, and the durable record of start,
// connect, refusal and exit code is the tray's own [WebUI.Agent] lines, which also carry this process's exit code.

#include "frontend/app/frontend_main.h"

// shellapi.h for CommandLineToArgvW; frontend_main.h already brought in windows.h.
#include <shellapi.h>

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "frontend/agent/agent_discovery_ops.h"
#include "frontend/agent/agent_file_ops.h"
#include "frontend/agent/agent_launch.h"
#include "frontend/agent/agent_media_segment.h"
#include "frontend/agent/agent_protocol.h"
#include "frontend/agent/agent_server.h"
#include "frontend/agent/agent_thumbnail.h"
#include "frontend/agent/agent_windows.h"
#include "frontend/app/desktop_user_open.h"
#include "frontend/webui/webui_auth.h"

namespace {

using ce::frontend::agent::AgentChannel;
using ce::frontend::agent::AgentDiscoveryOps;
using ce::frontend::agent::AgentDiscoveryOpsOptions;
using ce::frontend::agent::AgentExitCode;
using ce::frontend::agent::AgentFileOps;
using ce::frontend::agent::AgentFileOpsDefaults;
using ce::frontend::agent::AgentFileOpsOptions;
using ce::frontend::agent::AgentLaunch;
using ce::frontend::agent::AgentLaunchDefaults;
using ce::frontend::agent::AgentLaunchOptions;
using ce::frontend::agent::AgentMediaSegment;
using ce::frontend::agent::AgentMediaSegmentOptions;
using ce::frontend::agent::AgentOp;
using ce::frontend::agent::AgentPathRefusalName;
using ce::frontend::agent::AgentRootArgument;
using ce::frontend::agent::AgentRoots;
using ce::frontend::agent::AgentSession;
using ce::frontend::agent::AgentThumbnail;
using ce::frontend::agent::AgentThumbnailDefaults;
using ce::frontend::agent::AgentThumbnailOptions;
using ce::frontend::agent::AgentSessionEnd;
using ce::frontend::agent::AgentSessionEndName;
using ce::frontend::agent::AgentSessionOptions;
using ce::frontend::agent::AgentWait;
using ce::frontend::agent::AddAgentRoots;
using ce::frontend::agent::DiscoveryBudget;
using ce::frontend::agent::DiscoveryCache;
using ce::frontend::agent::DiscoveryLimiter;
using ce::frontend::agent::DiscoveryScanOptions;
using ce::frontend::agent::MakeParentExitProbe;
using ce::frontend::agent::ParentExitProbe;
using ce::frontend::agent::Win32DiscoveryAccess;

constexpr int64_t kWriteTimeoutMs = 5000;
constexpr size_t kReadChunkBytes = 16 * 1024;
constexpr int kConnectAttempts = 20;
constexpr DWORD kConnectAttemptWaitMs = 100;

void DebuggerLog(int32_t level, const std::string& line) {
    const char* tag = level >= 2 ? "[WebUI.Agent:error] " : (level == 1 ? "[WebUI.Agent:warn] " : "[WebUI.Agent] ");
    OutputDebugStringA((std::string(tag) + line + "\n").c_str());
}

std::string Win32Text(DWORD code) {
    return "Win32 " + std::to_string(code);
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

struct AgentArguments {
    std::wstring pipe;
    std::string nonce;
    uint32_t parent = 0;
    // The folders the settings resolve to, as UTF-8, one per --root=. The tray has the runtime that answers
    // ce_settings_get_resolved_paths and this process has none, so they travel with the launch line and the agent
    // confines every path it is given to them.
    std::vector<std::string> roots;
    // Single files admitted for reading only, one per --file= (the settings file, AgentRoots::AddFile).
    std::vector<std::string> files;
    bool complete = false;
};

bool StartsWith(std::wstring_view text, std::wstring_view prefix) {
    return text.size() >= prefix.size() && text.compare(0, prefix.size(), prefix) == 0;
}

bool ParsePid(std::wstring_view text, uint32_t& pid) {
    if (text.empty() || text.size() > 10)
        return false;
    uint64_t value = 0;
    for (const wchar_t character : text) {
        if (character < L'0' || character > L'9')
            return false;
        value = value * 10 + static_cast<uint64_t>(character - L'0');
    }
    if (value == 0 || value > 0xFFFFFFFFull)
        return false;
    pid = static_cast<uint32_t>(value);
    return true;
}

// --pipe=<name> --nonce=<hex> --parent=<pid> --root=<folder> --file=<file>, with --ce-webui-agent ignored. Anything else is
// ignored rather than refused: the tray owns this command line, and a future token must not make an older build fail
// to start. A root that cannot be resolved is skipped by the caller, which refuses every path under it rather than
// admitting the folder it happens to find there.
bool ReadAgentArguments(AgentArguments& arguments) {
    int count = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &count);
    if (argv == nullptr)
        return false;
    bool parsed = true;
    for (int index = 1; index < count && parsed; ++index) {
        const std::wstring_view token(argv[index]);
        if (token == L"--ce-webui-agent") {
            continue;
        }
        if (StartsWith(token, L"--pipe=")) {
            arguments.pipe.assign(token.substr(7));
        } else if (StartsWith(token, L"--nonce=")) {
            arguments.nonce = ToNarrow(std::wstring(token.substr(8)));
        } else if (StartsWith(token, L"--parent=")) {
            parsed = ParsePid(token.substr(9), arguments.parent);
        } else if (StartsWith(token, L"--root=")) {
            arguments.roots.push_back(ToNarrow(std::wstring(token.substr(7))));
        } else if (StartsWith(token, L"--file=")) {
            arguments.files.push_back(ToNarrow(std::wstring(token.substr(7))));
        }
    }
    LocalFree(argv);
    if (!parsed)
        return false;
    // The pipe has to be one of ours, and the nonce has to be the nonce: a malformed line would otherwise become a
    // process that connects somewhere it was not sent or proves nothing when it gets there.
    std::vector<uint8_t> nonce_bytes;
    arguments.complete = StartsWith(arguments.pipe, L"\\\\.\\pipe\\CE_WebUiAgent_") &&
                         ce::frontend::webui::FromHex(arguments.nonce, nonce_bytes) &&
                         nonce_bytes.size() == ce::frontend::agent::kNonceBytes && arguments.parent != 0;
    return arguments.complete;
}

// The agent's side of the tray's pipe, opened overlapped so one wait can give up after a bounded time and let the
// parent-exit rule be checked. The serving loop is single threaded, so at most one operation is ever in flight and
// one event is enough.
class PipeAgentChannel final : public AgentChannel {
public:
    explicit PipeAgentChannel(HANDLE pipe) : pipe_(pipe) {
        io_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }
    ~PipeAgentChannel() override {
        if (io_event_ != nullptr)
            CloseHandle(io_event_);
    }
    PipeAgentChannel(const PipeAgentChannel&) = delete;
    PipeAgentChannel& operator=(const PipeAgentChannel&) = delete;

    AgentWait Wait(int64_t timeout_ms) override {
        if (!received_.empty())
            return AgentWait::Readable;
        if (closed_ || io_event_ == nullptr)
            return AgentWait::Closed;
        if (!reading_) {
            if (!StartRead())
                return AgentWait::Closed;
            if (!reading_)
                return CompleteRead() ? AgentWait::Readable : AgentWait::Closed;
        }
        const DWORD wait = WaitForSingleObject(io_event_, static_cast<DWORD>(std::max<int64_t>(timeout_ms, 1)));
        if (wait == WAIT_TIMEOUT)
            return AgentWait::Timeout;
        if (wait != WAIT_OBJECT_0) {
            closed_ = true;
            error_ = "the wait on the agent pipe failed";
            return AgentWait::Closed;
        }
        reading_ = false;
        return CompleteRead() ? AgentWait::Readable : AgentWait::Closed;
    }

    bool ReadAvailable(std::string& out, std::string& error) override {
        if (received_.empty()) {
            error = error_.empty() ? "the tray closed the pipe" : error_;
            return false;
        }
        out.append(received_);
        received_.clear();
        return true;
    }

    bool Write(std::string_view bytes, std::string& error) override {
        size_t sent = 0;
        while (sent < bytes.size()) {
            OVERLAPPED overlapped = {};
            overlapped.hEvent = io_event_;
            ResetEvent(io_event_);
            const DWORD length = static_cast<DWORD>(std::min<size_t>(bytes.size() - sent, 64 * 1024));
            const BOOL started = WriteFile(pipe_, bytes.data() + sent, length, nullptr, &overlapped);
            if (!started) {
                const DWORD code = GetLastError();
                if (code != ERROR_IO_PENDING) {
                    error = "the pipe failed (" + Win32Text(code) + ")";
                    return false;
                }
                if (WaitForSingleObject(io_event_, static_cast<DWORD>(kWriteTimeoutMs)) != WAIT_OBJECT_0) {
                    CancelIoEx(pipe_, &overlapped);
                    WaitForSingleObject(io_event_, INFINITE);
                    error = "the tray did not read in time";
                    return false;
                }
            }
            DWORD transferred = 0;
            if (!GetOverlappedResult(pipe_, &overlapped, &transferred, FALSE)) {
                error = "the pipe failed (" + Win32Text(GetLastError()) + ")";
                return false;
            }
            if (transferred == 0) {
                error = "the pipe accepted no bytes";
                return false;
            }
            sent += transferred;
        }
        return true;
    }

private:
    bool StartRead() {
        ResetEvent(io_event_);
        read_overlapped_ = {};
        read_overlapped_.hEvent = io_event_;
        const BOOL started = ReadFile(pipe_, chunk_, static_cast<DWORD>(sizeof(chunk_)), nullptr, &read_overlapped_);
        if (started) {
            reading_ = false;
            return true;
        }
        const DWORD code = GetLastError();
        if (code == ERROR_IO_PENDING) {
            reading_ = true;
            return true;
        }
        closed_ = true;
        error_ = "the tray closed the pipe (" + Win32Text(code) + ")";
        return false;
    }

    bool CompleteRead() {
        DWORD transferred = 0;
        if (!GetOverlappedResult(pipe_, &read_overlapped_, &transferred, FALSE)) {
            closed_ = true;
            error_ = "the pipe failed (" + Win32Text(GetLastError()) + ")";
            return false;
        }
        if (transferred == 0) {
            closed_ = true;
            error_ = "the tray closed the pipe";
            return false;
        }
        received_.assign(chunk_, transferred);
        return true;
    }

    HANDLE pipe_ = nullptr;
    HANDLE io_event_ = nullptr;
    OVERLAPPED read_overlapped_ = {};
    char chunk_[kReadChunkBytes] = {};
    std::string received_;
    std::string error_;
    bool reading_ = false;
    bool closed_ = false;
};

HANDLE ConnectAgentPipe(const std::wstring& name) {
    for (int attempt = 0; attempt < kConnectAttempts; ++attempt) {
        const HANDLE pipe = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                        FILE_FLAG_OVERLAPPED, nullptr);
        if (pipe != INVALID_HANDLE_VALUE)
            return pipe;
        const DWORD code = GetLastError();
        if (code != ERROR_PIPE_BUSY && code != ERROR_FILE_NOT_FOUND)
            return INVALID_HANDLE_VALUE;
        // The tray creates the pipe before it starts this process, so a busy name means its own connect is not
        // waiting yet. Wait on it rather than sleeping: the wait ends as soon as the server is there.
        WaitNamedPipeW(name.c_str(), kConnectAttemptWaitMs);
    }
    return INVALID_HANDLE_VALUE;
}

}  // namespace

int RunWebUiAgent() {
    // An agent with an elevated token would perform exactly the user's actions as an administrator, which is the
    // failure mode this process exists to prevent: refuse instead of doing it.
    if (ce::frontend::IsProcessElevated()) {
        DebuggerLog(2, "refusing to run with an elevated token: the agent must be the desktop user");
        return static_cast<int>(AgentExitCode::Elevated);
    }
    AgentArguments arguments;
    if (!ReadAgentArguments(arguments)) {
        DebuggerLog(2, "refusing this command line: --pipe, --nonce and --parent are required and must be well formed");
        return static_cast<int>(AgentExitCode::ArgumentError);
    }
    // SYNCHRONIZE rather than PROCESS_SYNCHRONIZE: they are the same access right (0x00100000), and only the generic
    // spelling exists in the winnt.h this toolchain ships.
    HANDLE parent = OpenProcess(SYNCHRONIZE, FALSE, arguments.parent);
    if (parent == nullptr) {
        // An elevated tray cannot be opened from here at all, and its pid is exactly the case that lands in this
        // branch: the rule then does not fire, and the job object is what ends this process when the tray dies.
        DebuggerLog(1, "cannot watch --parent=" + std::to_string(arguments.parent) + " (" +
                           Win32Text(GetLastError()) + "); the tray's job ends this process");
    }
    const ParentExitProbe parent_exited = MakeParentExitProbe(parent);
    const HANDLE pipe = ConnectAgentPipe(arguments.pipe);
    if (pipe == INVALID_HANDLE_VALUE) {
        DebuggerLog(2, "the agent pipe " + ToNarrow(arguments.pipe) + " could not be opened (" +
                           Win32Text(GetLastError()) + ")");
        if (parent != nullptr)
            CloseHandle(parent);
        return static_cast<int>(AgentExitCode::PipeUnavailable);
    }
    DebuggerLog(0, "connected to the agent pipe, waiting for the handshake");

    // The roots are the folders the settings resolve to. They are read once, at launch: a settings change takes
    // effect with the next agent start, which is also the point at which the tray reads them again. A folder that does
    // not exist yet is deferred and admitted once the runtime creates it (AgentRoots::Add).
    AgentRoots roots;
    std::vector<AgentRootArgument> refused_roots;
    AddAgentRoots(arguments.roots, roots, refused_roots);
    for (const AgentRootArgument& refused : refused_roots) {
        if (refused.deferred)
            DebuggerLog(0, "the root " + refused.text + " does not exist yet: admitted once it does");
        else
            DebuggerLog(1, "ignoring the root " + refused.text + ": " + AgentPathRefusalName(refused.refusal));
    }
    std::vector<AgentRootArgument> refused_files;
    AddAgentFiles(arguments.files, roots, refused_files);
    for (const AgentRootArgument& refused : refused_files)
        DebuggerLog(1, "ignoring the file " + refused.text + ": " + AgentPathRefusalName(refused.refusal));
    if (roots.empty())
        DebuggerLog(1, "no --root was admitted: every path the page asks for will be refused");

    // The media segmenter (plan slice 2 item 2) re-muxes a time range into the fragmented MP4 the Library page's
    // player appends. It admits the same folders the file operations do, copied into its own options before the move
    // below, and writes its segments into the product's own cache under %LOCALAPPDATA%, never into a recording's folder.
    // Declared before the service for the same reason every body is: its handler captures it.
    AgentMediaSegmentOptions media_segment_options;
    media_segment_options.roots = roots;  // a copy: the file operations take their own by value, next
    media_segment_options.log = DebuggerLog;
    AgentMediaSegment media_segment(std::move(media_segment_options));

    // The file operations own the handles they lease to the tray and the service holds six bodies that capture this
    // object, so they are declared before the service: the service is then destroyed first and no handler can outlive
    // the body it calls.
    // The roots are copied rather than moved: the thumbnail body reads the same folders, and both objects have to keep
    // the admission they were given for the whole session.
    AgentFileOpsOptions file_ops_options = AgentFileOpsDefaults(roots);
    file_ops_options.log = DebuggerLog;
    AgentFileOps file_ops(std::move(file_ops_options));

    // The discovery bodies keep the scan's cache and the limiter their single-folder walk spends from, and both are
    // declared before the service for the same reason the file operations are: the handlers capture this object, so
    // everything they reach has to outlive the service they are installed into.
    //
    // The access is the Win32 one, unconfined by --root: this process is the desktop user, so a game folder it lists is
    // that person's own read, and find_game_executable exists to describe a folder the picker just returned - which is
    // the one answer the roots deliberately do not cover. What bounds it instead is the walk itself: three levels, no
    // reparse point followed, and the budget below. The parent-exit probe is the same checked point a session uses, so
    // a scan and a walk stop when the tray that started this process ends.
    Win32DiscoveryAccess discovery_access;
    DiscoveryScanOptions discovery_options;
    discovery_options.stop_requested = parent_exited;
    discovery_options.log = DebuggerLog;
    DiscoveryCache discovery_cache(discovery_access, std::move(discovery_options));
    DiscoveryLimiter discovery_limiter(DiscoveryBudget{}, parent_exited, {});
    AgentDiscoveryOpsOptions discovery_ops_options;
    discovery_ops_options.log = DebuggerLog;
    AgentDiscoveryOps discovery_ops(discovery_access, discovery_cache, discovery_limiter,
                                    std::move(discovery_ops_options));


    // The launch body starts a program as this process's own user, which is the desktop user because this process
    // refused to run with any other token. It owns no state beyond the log gate, and it is declared here for the same
    // reason the file operations are.
    AgentLaunchOptions launch_options = AgentLaunchDefaults();
    launch_options.log = DebuggerLog;
    AgentLaunch launch(std::move(launch_options));

    // The thumbnail body owns the picture cache under this account's own %LOCALAPPDATA%, keyed by each file's identity
    // and capped at 256 MiB (agent_thumbnail_cache.h). It is declared here, beside the other bodies and before the
    // service, for the same reason: the handler captures it.
    AgentThumbnailOptions thumbnail_options = AgentThumbnailDefaults(roots);
    thumbnail_options.log = DebuggerLog;
    AgentThumbnail thumbnails(std::move(thumbnail_options));

    // The running-window list (agent_windows.h): the desktop as this user sees it, never a path from the wire. The tray
    // that started this process is left out of it along with this process itself.
    ce::frontend::agent::AgentWindowOpsOptions window_options =
        ce::frontend::agent::AgentWindowDefaults(arguments.parent);
    window_options.log = DebuggerLog;
    ce::frontend::agent::AgentWindowOps windows(std::move(window_options));

    ce::frontend::agent::AgentService service;
    file_ops.Install(service);
    thumbnails.Install(service);
    discovery_ops.Install(service);
    launch.Install(service);
    media_segment.Install(service);
    windows.Install(service);

    AgentSessionOptions options;
    options.nonce_hex = arguments.nonce;
    options.parent_exited = parent_exited;
    options.log = DebuggerLog;
    int result = 0;
    {
        PipeAgentChannel channel(pipe);
        AgentSession session(service, std::move(options));
        const AgentSessionEnd end = session.Run(channel);
        DebuggerLog(0, std::string("session ended: ") + AgentSessionEndName(end) + " (" + session.last_error() + ")");
        switch (end) {
            case AgentSessionEnd::TrayClosed:
                result = static_cast<int>(AgentExitCode::Ok);
                break;
            case AgentSessionEnd::ParentExited:
                result = static_cast<int>(AgentExitCode::ParentExited);
                break;
            case AgentSessionEnd::HandshakeRefused:
                result = static_cast<int>(AgentExitCode::HandshakeRefused);
                break;
            case AgentSessionEnd::ProtocolError:
                result = static_cast<int>(AgentExitCode::ProtocolError);
                break;
        }
    }
    CloseHandle(pipe);
    if (parent != nullptr)
        CloseHandle(parent);
    return result;
}
