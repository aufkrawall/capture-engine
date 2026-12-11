// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The seven file operations the page can ask the desktop-user agent for (llm-wiki/webui.md, slice 1C item 4).
//
// Each one is the body of one row of the protocol table: open_for_read, list_folder, rename, recycle, reveal,
// open_external and pick_folder. Every body starts from a path that arrived on the wire, hands it to the confinement in
// agent_paths.h, and then acts on the canonical path that came back and on nothing else. A refusal is an
// AgentStatus::Refused frame whose single string is the sentence for that rule - the status the page renders - so
// nothing here clamps a path, ignores an argument it does not understand, or turns a failure into an empty success.
//
// Four steps need the shell rather than the file system, and each is injected so the decision the op takes is tested
// over a temporary folder without a desktop, a dialog or a sleep:
//   - recycle deletes through IFileOperation with FOFX_RECYCLEONDELETE, which is what puts the item in the person's
//     Recycle Bin with an undo record instead of unlinking it;
//   - reveal opens an Explorer window with the item selected (SHOpenFolderAndSelectItems);
//   - open_external hands the item to the program Windows associates with it (ShellExecuteW with the "open" verb),
//     which is the double-click and not the folder;
//   - pick_folder runs IFileOpenDialog, for a folder or for a program file, on the agent's own single-threaded apartment.
//
// The agent process is the desktop user, so a dialog it shows belongs to that person's session. It is shown with no
// owner window on purpose: the tray may be another process at another integrity level, and a dialog owned by a window
// it cannot reach is a dialog that never appears.
//
// How the opened file crosses the pipe (open_for_read): the agent opens the path as the desktop user and replies with
// the numeric value of that handle in its own process, never with the bytes and never with a name the tray would have
// to reopen. The tray calls DuplicateHandle(agent_process, value, its own process) once - it created the agent, so it
// holds PROCESS_DUP_HANDLE - and from then on it reads the file through its own handle. Three properties make that
// safe to do:
//   - the value is only meaningful inside the agent's process, with the agent's token; a leaked number is not a
//     capability for anybody else, and nothing on the wire accepts a handle value as input, so no op can ask the agent
//     to touch a handle it did not open for that very request;
//   - the agent leases at most kMaxOpenFileLeases handles, oldest first, so a page that opens thousands of files
//     cannot make the agent hold thousands of them in a job limited to 1 GiB, and a value is closed only once four
//     further opens have been answered - long after the tray duplicated it;
//   - the tray answers one request at a time under its own lock, so a reply can only be duplicated by the caller whose
//     request produced it: there is no second caller in flight that could name the value, and the value never reaches
//     the page, which is why a client that did not send this request has nothing to abuse.
// A caller who reuses a value after the tray closed it gets an error from the kernel, never another file: a handle
// value is not a name, and the agent never reopens by number.

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "frontend/agent/agent_paths.h"
#include "frontend/agent/agent_pick_dialog.h"
#include "frontend/agent/agent_protocol.h"
#include "frontend/agent/agent_server.h"
#include "frontend/app/log_change_gate.h"

namespace ce::frontend::agent {

// The number of opened files the agent keeps alive for the tray to duplicate. Four is enough for the one round trip a
// reply needs plus a retry, and small enough that a page cannot use this op to park handles.
constexpr size_t kMaxOpenFileLeases = 4;

// How many entries one list_folder page carries. The reply's strings are the folder plus one entry record each, and
// the frame's own string bound is kMaxStrings, so a page can never promise more than it can encode.
constexpr int64_t kMaxFolderPageEntries = static_cast<int64_t>(kMaxStrings) - 1;

// The shell steps and the roots, injected. A default-constructed struct has no roots, no shell steps and no log, which
// is the state a test starts from; AgentFileOpsDefaults() fills in the product's own shell steps.
struct AgentFileOpsOptions {
    AgentRoots roots;
    // Moves the item to the Recycle Bin. False and `why` when nothing was recycled.
    std::function<bool(const std::wstring& path, std::string& why)> recycle;
    // Shows the item in an Explorer window with it selected.
    std::function<bool(const std::wstring& path, std::string& why)> reveal;
    // Opens the item with the program Windows associates with it, the way a double-click does. False and `why` - which
    // names the shell's own code - when the shell would not start it.
    std::function<bool(const std::wstring& path, std::string& why)> open_external;
    // Shows the folder or program dialog (agent_pick_dialog.h); `start` may be empty. True with an empty `chosen` is the
    // person cancelling, false with a `why` is the dialog itself failing - the two are different answers for the page.
    std::function<bool(PickTarget target, const std::wstring& start, std::wstring& chosen, std::string& why)> pick;
    std::function<void(int32_t, const std::string&)> log;  // 0 info, 1 warning, 2 error
};

// The product's recycle, reveal, opener and picker, with `roots` copied in and no log.
AgentFileOpsOptions AgentFileOpsDefaults(AgentRoots roots);

// The seven bodies. One object per agent session: it owns the file leases it hands out, the apartment the dialog needs
// and the gate that keeps a refused op from writing one log line per request.
class AgentFileOps {
public:
    explicit AgentFileOps(AgentFileOpsOptions options);
    ~AgentFileOps();
    AgentFileOps(const AgentFileOps&) = delete;
    AgentFileOps& operator=(const AgentFileOps&) = delete;

    // Installs every body into `service`. This object must outlive that use.
    void Install(AgentService& service);

    AgentFrame OpenForRead(const AgentFrame& request);
    AgentFrame ListFolder(const AgentFrame& request);
    AgentFrame Rename(const AgentFrame& request);
    AgentFrame Recycle(const AgentFrame& request);
    AgentFrame Reveal(const AgentFrame& request);
    AgentFrame OpenExternal(const AgentFrame& request);
    AgentFrame PickFolder(const AgentFrame& request);

private:
    // An Ok reply for `request` with these fields and strings.
    AgentFrame Reply(const AgentFrame& request, std::vector<int64_t> fields, std::vector<std::string> strings) const;
    // A refusal of `request` carrying the sentence for `answer`, with the Win32 code appended when there is one.
    AgentFrame Refuse(const AgentFrame& request, const AgentPathAnswer& answer);
    // A refusal of `request` carrying `sentence`, for a reason that is not a path rule: an argument this build cannot
    // honour, or a shell step that failed. `reason` is the stable token the log line carries.
    AgentFrame Refuse(const AgentFrame& request, const char* reason, std::string sentence);
    // The one line a refused op writes, folded to one per op and reason so a page asking in a loop cannot flood the
    // log. `reason` is the stable name, never the path.
    void LogRefusal(const AgentFrame& request, const char* reason, DWORD win32);

    AgentFileOpsOptions options_;
    std::vector<AgentHandle> leases_;  // oldest first
    // The folder a page walk is in, as its first page read it. A page is fifteen names, so reading the folder again for
    // each would cost a share one whole enumeration per fifteen files, and a file that appeared in between would shift
    // the names the cursor counts.
    struct FolderWalk;
    std::unique_ptr<FolderWalk> walk_;
    // The apartment the folder dialog needs on the thread that runs it. RPC_E_CHANGED_MODE is not a failure: a thread
    // that is already multi-threaded can still show a modal dialog of its own.
    bool com_initialized_ = false;
    // A refused op is worth one line per reason and minute; a page that retries a refusal is not an event.
    ::ce::frontend::ChangeGate refusal_gate_{60000};
};

}  // namespace ce::frontend::agent
