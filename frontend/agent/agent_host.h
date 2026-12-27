// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The tray side of the desktop-user agent (llm-wiki/webui.md, slice 1C, invariant 3).
//
// This file owns the half of the protocol that the tray process performs: it creates the pipe, starts the agent
// as the person at the desktop, proves that the process at the other end is the one it started, and answers the
// routes through AgentLink. It lives in frontend/agent/ rather than frontend/webui/ because it is one end of one
// protocol: the frame layout, the op table and both ends of the conversation stay in one directory, and the web
// UI only sees the AgentLink seam. A file in frontend/webui/ that spawns and supervises a process would also sit
// next to the loopback HTTP code, where the two different trust domains would read as one.
//
// Three things make the agent safe to talk to, and each is a rule here rather than a comment somewhere else:
//   - the pipe exists once (FILE_FLAG_FIRST_PIPE_INSTANCE) and carries no remote clients;
//   - its DACL names exactly two accounts - the tray user and the desktop user - and nobody else, so a process of
//     another user cannot even open it;
//   - a connection is accepted only when the hello frame repeats the per-launch nonce and the connected client is
//     the image this process started, read back through GetNamedPipeClientProcessId rather than trusted.
//
// The agent runs in a kill-on-close job with a 1 GiB commit limit. The job is the guarantee that a tray crash
// does not leave an agent behind: the OS closes the job handle and kills whatever is inside it. A restart after a
// crash is throttled, because a crash loop must not become a process-launch loop.

#include <windows.h>

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "frontend/agent/agent_call_queue.h"
#include "frontend/agent/agent_link.h"
#include "frontend/agent/agent_protocol.h"
#include "frontend/app/log_change_gate.h"
#include "frontend/webui/webui_auth.h"

namespace ce::frontend::agent {

// The pipe's name is \\.\pipe\CE_WebUiAgent_<random>: a fresh rendezvous per agent instance, so a stale name can
// never be reached by a later one. False when the suffix is not 1..64 hex characters.
bool BuildAgentPipeName(std::string_view random_hex, std::wstring& name);

// `value` as one quoted element of the agent's launch line, written the way CommandLineToArgvW reads it back: the whole
// value in quotes, and any run of backslashes directly before the closing quote doubled, since one backslash there
// would escape that quote. A root of "D:\" therefore travels as "D:\\" and arrives as D:\ rather than as D:" - the
// off-by-one-quote that silently left the agent with one root fewer. A path cannot contain a double quote, so no other
// escape is needed. Exposed so the launch line is tested against the parser the agent itself uses.
std::wstring QuoteAgentLaunchArgument(std::wstring_view value);

// The DACL and mandatory label text of the agent pipe: a protected DACL granting generic access to the tray user and,
// when the desktop user is a different account, to that account as well, plus a Medium No-Write-Up mandatory label
// ("S:(ML;;NW;;;ME)") so a medium-integrity agent can always connect to a pipe created by an elevated tray while
// low-integrity / AppContainer processes remain blocked. False when either SID is not shaped like one, because this
// text is parsed as SDDL and a SID carrying a parenthesis would rewrite the whole DACL.
bool BuildAgentPipeSddl(std::string_view tray_sid, std::string_view desktop_sid, std::wstring& sddl);

// How a Windows process token is elevated:
//   - Unelevated: TokenIsElevated == 0 (standard user, or the limited half of a UAC split token).
//   - SplitElevated: TokenIsElevated != 0 with TokenElevationTypeFull (the elevated half of a UAC split token;
//     an unelevated desktop-user token exists for this account).
//   - DefaultElevated: TokenIsElevated != 0 with TokenElevationTypeDefault (UAC disabled / EnableLUA=0, or the
//     built-in Administrator without Admin Approval Mode; no lower-privilege split token exists for this account).
enum class AgentTokenElevation {
    Unknown,
    Unelevated,
    SplitElevated,
    DefaultElevated,
};

// Whose token the agent starts with, and which accounts its pipe grants. An unelevated tray starts it with its own
// token. An elevated tray with a UAC split token (or whose desktop shell runs as another account or unelevated) always
// starts it with the desktop shell's token, never its own (invariant 3). When UAC is disabled or the desktop shell
// itself runs as the built-in Administrator without a split token (both tray and shell are DefaultElevated under the
// same account), the tray's own token already is the desktop user's identity, so Own avoids depending on Secondary
// Logon. Only a shell that cannot be read, a shell that is itself UAC split-elevated, or a tray whose own identity
// cannot be read is refused.
enum class AgentLaunchToken {
    Own,      // CreateProcess with this process's token
    Shell,    // CreateProcessWithToken with the shell's token
    Refused,  // nothing safe to start the agent as; `reason` says why
};

struct AgentLaunchIdentity {
    AgentLaunchToken token = AgentLaunchToken::Refused;
    std::string tray_sid;     // the pipe's first ACE; empty only when refused
    std::string desktop_sid;  // the pipe's second ACE; empty when the shell is the tray's own account
    const char* reason = "";  // a stable phrase for the log line and, when refused, the page's sentence
};

// The decision alone, from values: `shell_sid` is empty when the shell window, its process or its token could not be
// read. Exposed so every branch is tested without an elevated test process.
AgentLaunchIdentity DecideAgentLaunchIdentity(AgentTokenElevation tray_elevation, std::string_view tray_sid,
                                              AgentTokenElevation shell_elevation, std::string_view shell_sid);

// The decision over this process: its elevation, its own user and the desktop shell's elevation and user.
AgentLaunchIdentity ResolveAgentLaunchIdentity();

// Whether the agent process's own token is safe to serve desktop-user requests (invariant 3):
//   - Unelevated is always allowed.
//   - SplitElevated (UAC elevated half) is never allowed.
//   - DefaultElevated (UAC disabled or built-in Administrator without split token) is allowed only when the desktop
//     shell itself runs as the same user with DefaultElevated (so no lower-privilege desktop identity exists).
bool DecideAgentElevationAllowed(AgentTokenElevation self_elevation, std::string_view self_sid,
                                 AgentTokenElevation shell_elevation, std::string_view shell_sid);

// The live check the agent process runs on startup (agent_main.cpp).
bool IsAgentElevationAllowed();

// Human-readable agent exit code for tray diagnostics: decimal plus name for AgentExitCode values, hex plus name for
// Windows NTSTATUS / crash codes (>= 0x80000000).
std::string FormatAgentExitCode(DWORD code);

// Creates the one instance of `name` with the security descriptor `sddl` describes. False and `error` (with the
// raw Win32 code) when that name already has an instance, when the DACL cannot be applied, or when the pipe
// cannot be created.
HANDLE CreateAgentPipe(const std::wstring& name, const std::wstring& sddl, std::string& error);

// Everything the admission decision may look at. It is a plain struct so the rule is one testable function rather
// than a sequence of Win32 calls whose order nobody can re-derive.
struct AgentAdmissionInput {
    std::string expected_nonce_hex;
    std::string received_nonce_hex;
    uint32_t expected_process_id = 0;  // 0 = this tray did not record the pid it started
    uint32_t client_process_id = 0;    // GetNamedPipeClientProcessId, 0 = unknown
    std::wstring expected_image;       // this executable, which is also the agent's image
    std::wstring client_image;         // the connecting process's image, empty = could not be read
};

enum class AgentAdmission {
    Accepted,
    NonceMismatch,
    NoClientProcess,  // the pipe could not name its client at all
    ProcessMismatch,  // a different process than the one this tray started
    ImageMismatch,    // a different image, or one whose path could not be read
};

const char* AgentAdmissionName(AgentAdmission admission);
// The nonce first, then the process, then its image: a wrong nonce is the cheapest and the most meaningful
// refusal, and the later checks are only worth their syscalls once the nonce matched.
AgentAdmission DecideAgentAdmission(const AgentAdmissionInput& input);

// The limits the agent's job carries. KILL_ON_JOB_CLOSE is the tray-crash guarantee and the 1 GiB PROCESS_MEMORY cap
// bounds a runaway agent that the page can ask to read a file of any size. SILENT_BREAKAWAY_OK is what keeps a
// program the agent starts out of that job: a job is inherited by its children, so without it a launched game would
// be killed with the tray and could never allocate past the same gigabyte. It is a property of the job, so the
// launch body needs no per-start flag, and silent rather than opt-in breakaway means a launch cannot fail because a
// job above this one forbids leaving. The cost is that every child the agent starts stays out of the job, so a future
// helper that must not outlive the tray has to be ended by its own rule (a broken pipe, an explicit kill) instead of
// by this job - which is why the flag is here, named, rather than inside SpawnAgent where nobody would find it.
JOBOBJECT_EXTENDED_LIMIT_INFORMATION AgentJobLimits();

// At most two replacements of an agent in any `min_interval_ms`, measured on the injected clock. A crash loop of a
// process that starts and dies in a millisecond would otherwise be an unbounded launch loop. One lost agent is not that
// loop: it is replaced at once, however recently it was started, because until then no page action that needs it works.
class AgentRestartPolicy {
public:
    explicit AgentRestartPolicy(int64_t min_interval_ms = 10000) : min_interval_ms_(min_interval_ms) {}
    bool MayRestart(int64_t now_ms) const {
        return before_last_ms_ < 0 || now_ms - before_last_ms_ >= min_interval_ms_;
    }
    // A replacement, never the first start.
    void NoteRestart(int64_t now_ms) {
        before_last_ms_ = last_restart_ms_;
        last_restart_ms_ = now_ms;
    }
    int64_t last_restart_ms() const { return last_restart_ms_; }

private:
    int64_t min_interval_ms_;
    int64_t last_restart_ms_ = -1;
    int64_t before_last_ms_ = -1;
};

// How long one request may take before the agent counts as stuck and is replaced. `call_timeout_ms` is what an op gets
// that touches no file; one that does may have to wait for a drive to spin up or a share to answer, and a dialog waits
// for a person. A shorter `call_timeout_ms` than the shipped one is a test's, and every op keeps to it.
int64_t AgentCallBudgetMs(AgentOp op, int64_t call_timeout_ms);

constexpr int64_t kAgentCallTimeoutMs = 5000;

struct AgentHostOptions {
    std::wstring executable;    // "" = this process's own image, which is the shipped case
    uint32_t parent_pid = 0;    // 0 = this process, which is what --parent names
    std::string nonce_hex;      // "" = generate 16 random bytes per start
    // The folders the settings resolve to (ce_settings_get_resolved_paths), as UTF-8. Only this process has the
    // runtime that answers them, and only the agent opens the files, so they travel on the launch line: the agent
    // confines every path it is given to exactly these. Empty means the agent admits no path at all and says so for
    // every request, which is the honest answer for a tray with no settings store.
    std::vector<std::string> roots;
    // Single files the agent may read and do nothing else with (--file=): the settings file, whose folder is not a root.
    std::vector<std::string> files;
    int64_t call_timeout_ms = kAgentCallTimeoutMs;
    int64_t connect_timeout_ms = 5000;
    int64_t exit_wait_ms = 2000;
    int64_t restart_min_interval_ms = 10000;
    std::function<int64_t()> now_ms;                             // injected clock
    ::ce::frontend::webui::RandomBytes random;                   // injected randomness
    std::function<void(int32_t, const std::string&)> log;        // 0 info, 1 warning, 2 error
};

class AgentHost final : public AgentLink {
public:
    explicit AgentHost(AgentHostOptions options);
    ~AgentHost() override;
    AgentHost(const AgentHost&) = delete;
    AgentHost& operator=(const AgentHost&) = delete;

    // Creates the pipe, starts the agent and completes the handshake. False and `error` when any step refused;
    // the agent is then not running and every Call answers Unavailable.
    bool Start(std::string& error);
    void Stop();
    bool running() const;

    // One request and one reply, from the web UI's own server threads only. A dead agent is reported as
    // Unavailable and a missing body as NotImplementedInThisBuild; this never fails silently and never throws.
    AgentFrame Call(const AgentFrame& request) override;

    // The file handle an open_for_read reply named, duplicated out of the agent this host started, or null when
    // there is no live agent or the kernel refused. The duplicate is the tray's own handle: same file, same rights,
    // and the agent may close its copy at any time after the reply.
    HANDLE DuplicateFileHandle(int64_t value) override;

private:
    int64_t now_ms() const;
    void Log(int32_t level, const std::string& line) const;
    std::string NextNonceHex();
    // Start's body: the caller already holds mutex_, because Call's restart path shares it.
    bool StartLocked(std::string& error);
    bool SpawnAgent(const std::wstring& command_line, AgentLaunchToken token, std::string& error);
    bool ConnectAndAdmit(std::string& error);
    // Logs the exit code of an instance that has ended and releases its handles, so the next Start begins clean.
    void ReapLocked();
    // Applies the restart throttle and starts a fresh instance; `now_ms` is the caller's one clock reading.
    bool RestartLocked(int64_t now_ms);
    void TeardownLocked();
    bool WriteFrameLocked(const std::string& bytes, int64_t deadline_ms, std::string& error);
    bool ReadFrameLocked(AgentDirection direction, AgentFrame& frame, int64_t deadline_ms, std::string& error);
    bool OverlappedIoLocked(bool writing, char* buffer, size_t capacity, size_t& done, int64_t deadline_ms,
                            std::string& error);

    AgentHostOptions options_;
    AgentCallQueue calls_;      // whose request is next; taken before mutex_
    mutable std::mutex mutex_;  // the seam is called from several web UI server threads
    HANDLE pipe_ = nullptr;
    HANDLE process_ = nullptr;
    HANDLE job_ = nullptr;
    HANDLE io_event_ = nullptr;
    HANDLE stop_event_ = nullptr;
    std::string nonce_hex_;
    std::wstring pipe_name_;
    uint32_t process_id_ = 0;
    uint64_t call_count_ = 0;
    // A restart replaces an agent this tray started. Without an explicit Start there is nothing to replace, so a
    // Call on a host nobody started answers Unavailable instead of launching a process behind the tray's back.
    bool started_once_ = false;
    AgentRestartPolicy restart_;
    ::ce::frontend::ChangeGate failure_gate_{60000};
};

}  // namespace ce::frontend::agent
