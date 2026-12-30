# The desktop-user agent

The desktop-user agent is the second process the frontend starts: it performs every user-path action a page asks for -
reading a file, listing a folder, renaming, recycling, revealing, opening a file with the program it is associated with,
picking a folder, launching a program, scanning the machine for installed games - as the person at the desktop rather
than as the tray, which may be elevated. It is
documented here; `llm-wiki/webui.md` carries the server, the pages and their settings.

## The desktop-user agent (slice 1C, skeleton)

Status: the process, the protocol, the pipe, the lifetime rules, the dispatcher, the seven file operations, the two
discovery operations, the `launch` body, the `media_segment` body and the `thumbnail` body all exist, and the tray
starts the process itself with the first page session (see "Lifetime" below). Every op the dispatcher advertises
answers. `frontend/agent/agent_bodies.{h,cpp}` is the one place that creates and installs the bodies, and
`tests/test_webui_agent_bodies.cpp` asks it for every op of the table: until 2026-12-11 `agent_main.cpp` installed them
itself and had left `probe_media` out, so every recording answered "not implemented in this build".
The launch route asks the seam (see "The launch operation" below), so an elevated launch now performs a real launch
through an agent that exists by then; an ordinary tray never reaches the seam, because it launches through the
runtime itself. That answer is reachable for every op: a
reply that is not Ok carries its one sentence and an optional refusal-code field 0 (`kFailedReplyShape`, 0..1 fields:
`AgentRefusalCode`, absent for ordinary refusals and `SegmentTooLarge = 1` for oversized media segments), so a failure
is a frame both ends can always encode. Before that rule held, the agent built a reply with no fields for `open_for_read`, `list_folder`,
`recycle`, `launch`, `thumbnail`, `probe_media`, `media_segment` and `discover_games`, whose Ok replies promise one to
six fields - `recycle` and `launch` one each, `probe_media` six, `discover_games` six; the shape check refused to
encode it, the session ended as a protocol error and the page showed
"the desktop-user agent stopped answering" instead of the sentence.

Why the process exists: the tray may run elevated, and a read, a rename, a folder picker, a thumbnail, a media
probe or a launch performed with an elevated token is an administrator's action, not the desk user's (invariant 3).
`captureengine.exe --ce-webui-agent` is the same image started as the desktop user, dispatched in
`captureengine/app/main_entry.cpp` beside the `--ce-service-*` checks and before the wake and the elevation
bootstrap, so nothing of the app runs in it.

Frame, byte for byte (little endian, one implementation for both ends in `frontend/agent/agent_protocol.cpp`):

```
frame    := u32 payload_bytes | payload              <= 4 MiB, refused rather than truncated
payload  := u32 request_id | u16 op | u16 status | u16 field_count | u16 string_count
            | i64 field[field_count] | string[string_count]
string   := u32 byte_length | byte utf8[...]         no terminator, no interior NUL
```

There is no JSON: each op's table entry (`FindAgentOpSpec`) fixes its field and string counts in each direction and
one per-string bound, and the decoder checks a claimed length against the bytes that actually arrived and against
that bound before it copies anything, so a length on the wire can never size an allocation. Refusals are named:
`frame_too_large`, `truncated`, `unknown_op`, `request_status`, `field_count`, `string_count`, `string_too_long`,
`string_too_short`, `bad_utf8`, `trailing_bytes`. A refusal whose header was readable is answered and the frame is
consumed, so a hostile frame cannot jam the pipe. The answer is a frame of its own: status `refused` and the codec
error's name as its one string, and it encodes for every op because the shape it is checked against does not depend
on the op. A session therefore ends on a frame the reader cannot delimit - a length prefix over 4 MiB, a payload
shorter than the envelope it must contain, or a buffer that would grow past one frame - and on one more frame
after that: the hello verdict. A refused frame, an unknown op and a request that claims an outcome are each
answered and left behind, but a hello verdict whose status is not Ok means the tray refused this process - the
nonce, the client process or its image did not check out - and it ends the session as `HandshakeRefused` with
exit code 4 instead of being answered.

Ops: `hello` (the handshake), then `open_for_read`, `list_folder`, `rename`, `recycle`, `reveal`,
`open_external`, `pick_folder`, `launch`, `thumbnail`, `probe_media`, `media_segment`, `discover_games`,
`find_game_executable` and `list_windows` (row 14, `agent_windows.{h,cpp}`: the programs with a window on the desktop
for the Games page's "Running now", one record "pid|executable|title" per process, largest window first, at most 16); the
seven file operations have bodies (`agent_file_ops.cpp`), `launch` has one
(`agent_launch.cpp`), `discover_games` and `find_game_executable` have theirs in `agent_discovery_ops.cpp`,
`media_segment` has one (`agent_media_segment.cpp` + `agent_segment_build.cpp` + `agent_segment_audio.cpp`, "The media
segment operation" below), `thumbnail` has one in `agent_thumbnail*.cpp` (the section at the end of this page), and
`probe_media` has one in `agent_probe_media.cpp`. Status 0 is success, and that reply carries exactly what its op's row
promises; any other status carries one string, the sentence the page shows, and at most one optional refusal-code field
(`AgentRefusalCode`, absent when `None`), which is what lets an op whose success needs five of them still say why it
failed.
`not_implemented_in_this_build` is deliberately distinct from `refused` so the page can say "could not read this
file" instead of guessing. Each op has its own pending sentence in the table, a `static_assert` refuses to build
while an op code lacks a row, and a test drives every op through a session and pins that the sentences differ, so a
missing body cannot read as a generic failure or as a dead process.

Pipe, created by the tray before it starts the agent: `\\.\pipe\CE_WebUiAgent_<random>`, one instance
(`FILE_FLAG_FIRST_PIPE_INSTANCE`), `PIPE_REJECT_REMOTE_CLIENTS`, a protected DACL (`D:P`) whose only ACEs are the
tray user's SID and - when it differs, which is the elevated-with-alternate-credentials case - the SID of the account
that owns the shell window, and a Medium No-Write-Up mandatory label (`S:(ML;;NW;;;ME)`, added 2026-12-13) so a
medium-integrity agent can always connect to a pipe created by a high-integrity tray while low-integrity/AppContainer
processes remain blocked. Whose token starts the agent is one pure decision, `DecideAgentLaunchIdentity`
(`agent_host_security.cpp`, tests `WebUiAgentHost.*`), over both processes' `AgentTokenElevation` (`Unelevated`,
`SplitElevated` = `TokenElevationTypeFull`, `DefaultElevated` = `TokenElevationTypeDefault` with `TokenIsElevated != 0`,
or `Unknown`) and SIDs: an unelevated tray uses its own token; an elevated tray whose desktop shell is unelevated or
belongs to another account uses the shell's token (`DuplicateShellToken` + `CreateProcessWithTokenW` with
`LOGON_WITH_PROFILE`, `winsta0\default` and `CreateEnvironmentBlock`); when UAC is disabled (`EnableLUA=0`) or the
desktop runs as the built-in Administrator without Admin Approval Mode (both tray and shell are `DefaultElevated` under
the same account), there is no lower-privilege split token to drop to, so the tray uses its own token (`Own`, avoiding
a dependency on `seclogon`); and it refuses when either identity cannot be read or when the shell itself is UAC
`SplitElevated`. On startup `agent_main.cpp` enforces the matching pure check `DecideAgentElevationAllowed`: unelevated
tokens always pass, UAC `SplitElevated` tokens are always refused (`AgentExitCode::Elevated`), and `DefaultElevated`
passes only when the desktop shell is the exact same account with `DefaultElevated`. Until 2026-12-13 `agent_main.cpp`
refused any `IsProcessElevated()` token unconditionally, so UAC-disabled / built-in Administrator sessions failed after
a 5 s timeout because `ConnectAndAdmit` waited only on the pipe event and ignored child exit. `ConnectAndAdmit` now
waits on `{io_event_, process_, stop_event_}` and reports early exits immediately with `FormatAgentExitCode`. Each start
logs `[WebUI.Agent] launch identity: <reason>`. Admission order: the constant-time nonce comparison first, then
`GetNamedPipeClientProcessId`, then `QueryFullProcessImageName` against this executable (ordinal, case-insensitive);
any mismatch answers a refusal and closes the pipe.

Lifetime: the agent is spawned suspended, put in a kill-on-close job with a `JOB_OBJECT_LIMIT_PROCESS_MEMORY` commit
limit of 1 GiB, then resumed (`frontend/agent/agent_host_security.cpp` holds the pipe/SDDL/SID, admission and job-limit
helpers), so a tray crash takes the agent with it and a runaway agent cannot eat the machine. `AgentHost` uses an
internal `stop_event_` so `Stop()` wakes in-flight overlapped pipe waits immediately, and applies op-aware call
timeouts (`AgentCallBudgetMs`: `pick_folder` 300 s, `media_segment` and `discover_games` 30 s, every other op that
touches a file 15 s because a drive may have to spin up, the rest 5 s; a configured timeout below 5000 ms is a test's
and is kept). Callers take their turn in the order they came (`agent_call_queue.h`): with a mutex alone, a thread that
asks again and again overtook the one that waits.
The agent also exits when the process named by `--parent` ends; an elevated tray's pid cannot be opened from
medium integrity, so that rule does not fire there and the job plus the broken pipe are what end the process. A
crash is logged with its exit code, and a lost agent is replaced by the next request, at most twice in any 10 s
(`AgentHost::RestartLocked`, armed only by an explicit `Start`; the first start does not count).

**One slow file took the agent down (0.1.7169 session, fixed 2026-12-26).** Agent started at 27.9 s, `op thumbnail
failed: the agent did not answer in time` at 33.2 s, `refused: choose/no_agent` at 35.2 s, agent replaced at 38.4 s: a
thumbnail took longer than the 5 s a call had, the tray ended the agent, and the restart window counted from the first
start, so for five seconds every action that needs the agent was refused, adding a game included. The page showed the
reason in a toast that left after four seconds. Now pictures are built beside the session's thread (last section), the
restart window stops only a crash loop, and an error toast stays until it is closed (`js/toasts.js`).

When the tray starts it: `frontend/webui/webui_agent_session.{h,cpp}` owns the session's one agent, and
`WebUiController::EnsureStarted` builds it - `AgentHostOptions::roots` are `ResolveAgentRoots`'s answer over the folders
`ce_settings_get_resolved_paths` gives (output, replay, screenshot, benchmark, session log; an empty folder dropped, a
folder named twice once, and `config_path` is not one of them), `executable`, `parent_pid`, `nonce_hex` and every
timeout stay `AgentHost`'s own defaults, and `log` is the frontend's sink. The start is the first page session, not the
tray's launch: a tray that runs silently and never opens a page spawns no agent, `EnsureStarted` returns early while the
session still accepts links so a second click does not start a second process, and a click after an idle close stops
the finished session (agent included) before the next one starts - so one click builds at most one host. That click
waits for it, on the tray thread: the handshake may spend `AgentHostOptions::connect_timeout_ms` (5 s), and a click that
first had to stop a finished session pays its agent's `exit_wait_ms` (2 s) too, so the click is bounded by about 7 s and
the page it would report on does not exist yet. The start is deliberately not moved behind the listener: the facade
takes the link once, when it is built, and every route hands that pointer straight to `LaunchTarget`, so a link that
could appear later would be a second "ask the session per call" rule shared by the tray thread and the route threads -
and the failure a page needs is already answered where the page asks for it, as the launch route's own sentence.
A session that closes between `EnsureStarted` and the bootstrap token is answered, not retried: the retry would stop the
session it just lost and build a second host and agent for one click, and a listener that is closing cannot issue the
link anyway, so the next click is what starts the new session. The started host - or, when `Start` refused, a
`NoAgentLink` carrying that reason - is handed to `MakeCapiRuntimeFacade`'s third argument, which is the link the
launch route asks. The session ends it in one place, `AgentSession::Stop`, which releases the link and so runs
`AgentHost`'s destructor: the pipe closes, the agent exits 0, a stubborn instance is terminated with its job. Two
callers reach it - `WebUiController::Stop`, which stops the server first so nothing answers a page while the agent
goes, and the server itself through `WebUiServerConfig::on_session_end`, which fires once when the idle timer or a
listener failure ended the session on the loop thread, so a closed page does not leave a process behind. Neither path
lets the facade keep the `AgentLink` pointer (`LaunchOptions::agent`) past the link it names: `Stop` releases the facade
ahead of the agent for the same reason the start builds the agent first, and the server's hook calls
`RuntimeFacade::SetAgentLink(nullptr)` before it stops the agent, so a closed page leaves a facade that answers an
elevated launch unavailable rather than one holding a pointer to a session that has ended. The product's seam is
`WebUiControllerOptions::agent_factory` (an `AgentSession::Spawn`), empty in the shipped build, and it has no row of its
own: the controller is not in the test compile set, because its `EnsureStarted` needs a live runtime handle, the RCDATA
bundle and a winsock listener. What the rows cover is the unit the controller runs - `tests/test_webui_agent_session.cpp`
builds an `AgentSession` over a fake `Spawn` directly, so no test starts a process - plus `ResolveAgentRoots`, which is
a free function of that unit precisely because the roots are a security decision: an empty folder dropped, an exact
duplicate kept once, `config_path` never a root, and a refused `ce_settings_get_resolved_paths` yielding no roots.

Tests: `tests/test_webui_agent_protocol.cpp` (the envelope byte for byte, a field array and two strings byte for
byte, a reply literal this build did not write, a round trip of every op in both directions, the refusal of every
op, the 4 MiB refusal, an unknown op, every string bound, UTF-8 and trailing bytes),
`tests/test_webui_agent_server.cpp` (the handshake, the pending sentence for every op in the table, an unknown op
that does not end the session, and the parent-exit rule over an in-memory channel with an injected probe) and
`tests/test_webui_agent_host.cpp` (the pipe name, the DACL text, the admission order, the job limits, the restart
window, and a real pipe that refuses a second instance and whose kernel DACL holds exactly the ACE asked for).
`tests/test_webui_agent_launch.cpp` covers the launch body, the tray's launch decision and the launch route, and
`tests/test_webui_agent_session.cpp` covers the session's one agent: nothing spawned before the first need, one spawn
however often it is asked, the stop (and that a stopped or refused session keeps answering instead of restarting), a
refused start's sentence reaching the launch route with its own words, the server's idle close ending the agent from
the loop thread, that a tray-thread `Stop()` does not use that hook, and the roots filter (`ResolveAgentRoots` over an
injected read: an empty folder, an exact duplicate, a refused read, `config_path`). No test
starts a process or sleeps. `tests/fuzz/fuzz_webui_agent_protocol.cpp` fuzzes the codec with its corpus in
`tests/fuzz/corpus/webui_agent_protocol/`.

### The file operations and their path confinement

`agent_paths.h` is the one place where a path that arrived on the wire becomes a target. It is never the text that an
operation acts on: the agent opens it as the desktop user, asks the kernel which path that handle names
(`GetFinalPathNameByHandleW`, `FILE_NAME_NORMALIZED`), and admits the answer only when it is inside one of the roots.
There are two outcomes - admitted with the canonical path and the open handle, or refused with a named rule and a
sentence - because a clamped path and a path that resolves somewhere else are the two failures this module removes.

The rules, and why each is where it is:

- `"."` and `".."` are refused on the text, before any file system call; a request that climbs out of its folder is an
  attack, not a typo.
- A trailing dot or space is refused rather than trimmed, and so are `CON`/`NUL`/`COM1` and a colon past the drive
  letter. Windows rewrites all of those before it resolves them, so the same text names a different object: trimming
  would make two requests name one file. `/` and a repeated or trailing separator are the opposite case and are
  normalized, because they name the same object; a UNC path and a `\?\` device prefix are refused by their form.
- The final element must not be a reparse point, whichever way it points, because a link is a different object from the
  file the page named and can be repointed after a check. A junction *above* the final element is resolved by the
  kernel, which is exactly why the answer is taken from the handle: the roots are then compared with the path the
  kernel reported, not with the caller's spelling.
- The roots are canonicalized through their own handles when the agent starts and compared case-insensitively on a
  separator boundary, so `C:\out-evil` is not under `C:\out`. They are the folders `ce_settings_get_resolved_paths`
  answers, which only the tray can read: the tray puts them on the agent's launch line as repeated `--root=` values,
  and the agent re-canonicalizes each one, drops the ones it cannot resolve and logs that. A root that does not exist
  yet (open failed with "file/path not found") is the exception: it is kept as a *deferred* root (2026-12-09,
  `AgentRoots::Add`, launch log `the root ... does not exist yet: admitted once it does`), because the runtime creates
  the benchmarks folder with its first report and the recordings folder with its first recording, after the agent
  started, and the session only replaces the agent when the roots' *text* changes. A deferred root is resolved by the
  same rules through its own handle the first time `Contains` misses; one that appears as a link or a file is dropped
  for good. All copies of an `AgentRoots` (file ops, thumbnail, probe, segmenter) share one mutex-guarded state, so one
  resolution serves all of them. Tests: `AgentPathsTest.ADeferredRoot*`. Each value is quoted for
  `CommandLineToArgvW` with any run of trailing backslashes doubled, because one backslash before the closing quote
  would escape it and turn a whole drive - `D:\` - into `D:` plus a stray quote that the agent drops. A folder the
  settings leave empty is no root, and with no root every request is refused with `no_roots`.
- One file is admitted beside the roots, for reading only: the settings file, passed as `--file=` (2026-12-09, the
  Settings page's read-only viewer). `AgentRoots::AddFile` canonicalizes it like a root; `AdmitAbsolute` lets only a
  `File`-kind open (read access) land on it, so `rename`, `recycle`, `reveal` and `open_external` refuse it, and its
  folder - possibly the install folder - never becomes a root (`ResolveAgentRoots` still excludes `config_path`).
  `tests/test_webui_diagnostics.cpp` (`AnAdmittedFileIsReadableAndNothingElseIs`) pins both halves.

`open_for_read` is where the desk user's token shows: the agent opens the file and answers with the *value* of its
handle in its own process (field 0), never with bytes and never with a name the tray would have to reopen, and the
tray calls `DuplicateHandle(agent_process, value, own_process)` because it created the agent and holds
`PROCESS_DUP_HANDLE`. The value is meaningful only inside the agent, no op accepts one as input, and the tray answers
one request at a time under its own lock, so only the caller whose request produced the reply can duplicate it; the
value never reaches the page. The agent leases at most four handles, oldest first, so a page cannot park handles in a
process whose job caps its commit at 1 GiB. Every open shares read, write and delete: a preview must never stop the
person from editing or deleting their own file. Until 2026-12-12 that held only for the agent's own `CreateFileW` opens:
the probe, the thumbnail's keyframe fallback and the segmenter open by path through FFmpeg, whose `_wsopen` shares read
and write only, and such an open made a finished recording's rename fail. FFmpeg patch 0008 now opens with every share
flag (`recording-output-paths.md`); the shell's own thumbnail handler is outside our control, which is why a capture
reservation refuses opens that do not share delete.

`list_folder` enumerates, sorts and then pages, so two listings of one folder agree on what a cursor means: field 0 is
the next cursor (`0` = done), field 1 the entry count, field 2 whether more follow, string 0 the canonical folder and
then one entry per string as `name|size|D|modified` or `name|size|F|modified`, `modified` the last write time in Unix
ms from `FindFirstFileW` (0 = none; 2026-12-09). The record has one writer and one reader,
`FormatListEntryRecord`/`ReadListEntryRecord` in `agent_protocol.h` (`AgentListEntry`): the library, benchmarks and
diagnostics routes used to carry three hand-written parsers. One string per entry and `|`, which Windows forbids in a
name, is what keeps the record unambiguous. A path op's refusal for a target that does not exist carries
`AgentRefusalCode::NotFound` (field 0), which the Benchmarks listing answers as an empty, `missing` folder. A page is 1..255
entries (`kMaxFolderPageEntries`; 15 until 2026-12-23): `kMaxStrings` is 256 for this op alone, a `static_assert` shows
that a full page fits one frame, and `discover_games` (8) and `list_windows` (16) keep their bounds by name. An entry whose name cannot be written as UTF-8, or
one that would carry the record's own `|`, is left out of the page while the cursor still moves past it: one
unrepresentable name must not hide the rest of the folder, and field 1 is the records actually carried.

`open_external` (row 13, appended) is the double-click: request {0,0} is string 0 = the path and reply {0,0} is string 0
= the canonical path the shell was handed, which is `reveal`'s shape because the question and the answer are the same
one path. The body admits the path against the agent's roots first as a file (`AgentPathKind::File`: a folder is
refused, since the shell would open an Explorer window the page never offered; a `.lnk` is refused too, since the shell
would follow it), and only then calls the injected step, so a path outside the folders the settings name is refused
without the shell being asked at all. The product's step is `ShellExecuteExW` with `SEE_MASK_FLAG_NO_UI` (2026-12-08;
it was `ShellExecuteW`, whose failure is a bare `SE_ERR_*` value with the thread's last error undefined): a failure is
FALSE plus the documented `GetLastError`, so the refusal sentence names that code ("Win32 2") and never the path. `reveal` and `open_external` are two rows
because they are two actions: one shows the file in a folder, the other starts the program the desk user's machine
associates with it, and a page that offered one as the other would be lying about what a press does.

`rename` admits both ends: the old path like any other, the new one through its folder and one plain leaf, so the
destination cannot be a spelling a junction redirects later. Both the rules and that split run on one normalized copy
of the wire text, never on the wire's own separators, because a `/` left in the leaf would be a separator the admitted
folder was never checked for while Win32 and the move accept it. The move runs without `MOVEFILE_COPY_ALLOWED`, so a
move across volumes is refused with its code instead of becoming an unbounded copy. `recycle` and `reveal` hand the
canonical path to the injected shell step - `IFileOperation` with `FOFX_RECYCLEONDELETE` and `FOF_ALLOWUNDO` for the
Recycle Bin's undo record, `SHOpenFolderAndSelectItems` for the Explorer window - and `pick_folder` runs
`IFileOpenDialog` on the agent's own single-threaded apartment (`agent_pick_dialog.{h,cpp}`): field 0 says what is chosen,
a folder (0) or an existing `*.exe` (`kPickProgram`, the Games page). The browser holds the foreground and Windows does not
hand it over, so the dialog is owned by a zero-size topmost window on the pointer's monitor, which puts it in front and
gives it a taskbar button; with no owner it opened behind the browser (2026-12-11). Its *start* folder is only a hint - the
nearest existing folder of whatever the row held, or where Windows opens it - and the *choice* is canonicalized but
deliberately not root-confined, since the roots come from the settings and this op exists to change them. A mapped drive
keeps its letter. Network paths are accepted as roots and choices; a share no configured root lies on is refused before
it is opened, so the page cannot make Windows sign in anywhere.

Tests: `tests/test_webui_agent_paths.cpp` is the acceptance table - a `..` escape, a junction that points outside and
one that points inside, a path that only shares a root's text prefix, a trailing dot and a trailing space (with the
assertion that Windows really does resolve the stripped name, so the rule is load-bearing), a UNC path, both device
prefixes in both separator spellings, a reserved device name, an alternate data stream, a component longer than a name
can be, a differently cased spelling of a root and of a file, a mixed-separator rename destination whose folder is a
junction, a missing file with its Win32 code, an empty root list and a root that is a link, a file or a network path.
`tests/test_webui_agent_file_ops.cpp` drives the seven bodies over the same kind of temporary tree with the shell steps
injected, and every reply is checked against the codec, so a body that built a frame its own table refuses cannot
pass; one row proves an entry the page cannot describe is left out while the rest of the page arrives. Three rows are
`open_external`'s: an admitted path reaches the seam with the canonical spelling, a path the roots do not hold, a
missing one, a folder and one whose leaf ends in a dot are refused with the seam never called, and the shell's own
failure becomes the op's sentence with its code and no path in it. A fourth row calls the product's `ShellExecuteExW`
step directly with a path that does not exist (the thread's last error preset to another code), which pins "Win32 2"
without a window opening on the machine running the tests.
`tests/test_webui_agent_host.cpp` reads a quoted `--root=` value back with `CommandLineToArgvW`, so the launch line is
checked against the parser the agent uses. None of these tests sleeps or starts a process.

Nothing in this area is left out: `probe_media`, `media_segment` and `thumbnail` all have bodies in this build. The
launch body and its route are the section below; `media_segment` is the section after it, and the two discovery bodies
and the Games page's routes are what follow.

### The launch operation (slice 1C item 5)

`frontend/agent/agent_launch.{h,cpp}` is the `launch` body, and `agent_main.cpp` installs it beside the six file
operations. Field 0 stays 0 - a program, the only value this build performs, so a `steam://` URI sent as some other
flag is refused rather than silently started as a program - and string 0 is the program's command line: the program
token and then its arguments, which travel verbatim because a profile's `launch=` line carries its own switches and
dropping them would start a different game than the page asked for. `SplitLaunchCommandLine` is the whole of the
parsing: a quoted program (what makes a path with a space one argument), an unquoted program up to the first space,
and the rest untouched; an empty line, an unterminated quote and an empty quote pair name no program and are refused
before the file system is asked anything.

A profile whose `launch=` is an allowlisted game-launcher URI (for example `steam://rungameid/730`) is also supported
through `launch` (`IsAllowedGameLaunchUri` in `frontend/agent/agent_launch.cpp`): the scheme is checked
case-insensitively against a strict allowlist (`steam`, `com.epicgames.launcher`, `uplay`, `ubisoft-connect`,
`battlenet`, `origin`, `origin2`, `xbox`, `goggalaxy`, `riotclient`), whitespace, control characters, quotes and shell
metacharacters (`< > | & ; ^ %`) are refused, and non-allowlisted schemes (`file://`, `http://`, `https://`,
`ms-msdt://`, etc.) are refused. Admitted URIs are opened as the desktop user via `ShellExecuteExW` (`"open"`,
`SEE_MASK_FLAG_NO_UI`), logging only the scheme (`launched uri (<scheme>)`), and `AgentLaunchUriTest` in
`tests/test_webui_agent_launch.cpp` pins allowlist admission, refusal rules and dispatch.

It starts the program as this process's own user. That is invariant 3's whole point rather than an implementation
detail: the agent refused an elevated token when it started (`agent_main.cpp`), so a process created here has the
desk user's rights, and there is no token duplication, no borrowed shell token and no elevation prompt anywhere in
the body. A program that needs administrator rights fails with Windows' own code instead of being started elevated.
`CreateProcessW` is called with `bInheritHandles` FALSE, so the agent's pipe and every other handle it holds stay out
of the game, and both process handles are closed as soon as the identifier is known: the agent does not own the game,
never waits for it, and exiting does not end it.

**Admission is by shape, not against the roots**, and that is a deliberate difference from the file operations. A
launch starts the program the person configured - a profile's `launch=` line, or the executable its own section names
- and not a file the page invents, so the folders that confine a read, a rename, a recycle or a thumbnail (the output,
replay, screenshot, benchmark and session-log roots) would refuse every installed game: a game lives under `C:\Games`
or a launcher's library, never in one of those. What remains is what keeps the op honest, all of it in
`ResolveLaunchTarget` (`agent_paths.h`): an absolute drive path, no UNC or `\\?\` spelling, no `.`/`..` component, no
name Windows would rewrite, no reparse point as the final element, and a file that exists. The launch starts the
canonical path admission answered, never the caller's spelling - and the kernel resolves that path once more inside
`CreateProcessW`, so a file replaced, or a junction created at an ancestor name, between admission and that call is
what runs; the body compares the created process's image with the admitted path and logs the difference instead of
claiming there is none. A folder in place of a program answers the same sentence every file op uses for it. Should a
later unit want to confine launches as well, it belongs here and not in the route.

The job the agent runs in carries `JOB_OBJECT_LIMIT_SILENT_BREAKAWAY_OK` (`AgentJobLimits` in `agent_host.h`). A job
is inherited by its children, so without that flag a launched game would be a member of the agent's job: killed with
the tray by `KILL_ON_JOB_CLOSE`, and bounded by the same 1 GiB `PROCESS_MEMORY` cap the agent itself carries. Silent
breakaway is a property of the job, so the launch body needs no per-start flag and a launch cannot fail because a job
above it forbids leaving; the cost is that every child the agent starts stays out of the job, so a future helper that
must not outlive the tray needs its own end rule (a broken pipe, an explicit kill).

Logging is one line per decision in the agent's own shape: `op launch refused: <reason> (Win32 <n>)`, folded to one
line per op and reason per minute by the same `ChangeGate` the file operations use, and `launched pid <n>` once per
launch, written the moment the process exists and before the reply is put together - a program that runs is never
answered with a refusal, so the line cannot wait for anything that may fail. A created process whose image is not the
admitted path - the kernel resolves that path once more in `CreateProcessW`, so a file replaced or a junction created
at an ancestor name changes what runs - adds one line naming that pid; the launch is not refused for it. Neither line
carries a path: a program's path is the person's own folder layout, and the caller already knows what it asked for.

Tests: `tests/test_webui_agent_launch.cpp` drives the body over a temporary folder with the process creation injected.
It never starts a program and never sleeps. Rows: the admitted program started with its own arguments and the pid in
the reply, a quoted path with a space, a program outside every root still started (the shape-only decision), an
unknown flag, the four spellings that name no program, the five path rules (relative, UNC, device prefix, `..`,
reserved name), a missing file with its Win32 code, a folder, a junction as the final element, a refused start, a
created image that is not the admitted path (one line, the pid still answered, and no line when the two spellings
differ only by case), a started program whose canonical name cannot be written as UTF-8 (reached through its 8.3
spelling, so the pid is logged and the reply carries no path), a start step that says nothing, a build without a start
step, a request without its arguments, the command-line split as a table (including the leading blanks a
`launch= C:\Games\game.exe` line carries), and the install that is what makes the op implemented. Every reply is
checked against the codec.

### The launch route and who performs it

`frontend/webui/webui_launch.{h,cpp}` owns the one decision the route used to take inline: an ordinary tray is already
the person at the desktop, so it calls the runtime's own launch (`ce_target_launch`, which starts the game suspended
and hooks it before a single instruction runs); an elevated tray must not start a user-writable program with its own
token, so it asks the agent, and `CapiRuntimeFacade::LaunchTarget` is the only caller. That decision is a required
constructor argument of `LaunchOptions` and an enum rather than a bool, so a caller cannot leave it out and be read as
"not elevated"; an empty probe is answered as unavailable and starts nothing. The command line travels to the agent
exactly as the request body carried it: the route reads `command` from the POST and hands it on, so the page - not the
server - decides what is launched, normally by sending the profile's `launch` text from the settings snapshot
(`profiles[].launch`). Nothing on this side re-derives that text, checks it against the snapshot, validates it as a
path or logs it, because a launch line can carry a token. A body that names no command reaches the route as an empty
one and answers the route's existing `400 invalid_command` sentence ("Enter a program or a link to launch.") rather
than a second, launch-specific wording.

The agent's answer becomes the route's: status Ok is `200` with `{"request":0,"pid":N,"path":"<canonical program>"}`
(the pid and the path are the reply's field 0 and string 0, and `"request"` is 0 because another process's launch is
not a `ce_request_t`); that path is absent when the agent could not write the started name as UTF-8, because the
Launch row's one string may be empty and a refusal would deny a program that is already running; a refusal is `409`
with the agent's sentence; a build without the body (`NotImplementedInThisBuild`) and a tray with no agent
(`Unavailable`) are both `501`, each carrying its own sentence - the op's "not implemented in this build" line, and the
seam's "not running" one. Without an agent the elevated branch does not fall back to this process's own token: it
answers "The desktop-user agent is not running." and starts nothing. That last branch is the seam's, not the product's:
since the session starts the agent itself, the controller's `MakeCapiRuntimeFacade` call always passes a link - the
started host, or the `NoAgentLink` that carries a refused start's reason - so "no agent at all" is the parameter's own
default (`agent == nullptr`), which `tests/test_webui_agent_launch.cpp` builds to pin the sentence and no product caller
uses. A page that needs the agent in the shipped build reads either the launch answer or "could not be started" plus the
reason.

Tests, same file: an ordinary tray launches through the runtime and never wakes the agent, an elevated tray sends one
request with flags 0 and the command line unchanged and answers the pid and the canonical path, the agent's refusal
sentence reaches the page, no agent is unavailable with the seam's sentence, an agent without a body for the op is
unavailable (a bare `FakeAgent`, so the `NotImplementedInThisBuild` mapping is what the row drives), a `NoAgentLink`
keeps its own `Unavailable`, a missing integrity probe is unavailable and starts nothing, and an empty command never
builds a frame the Launch row cannot carry. Three rows drive the real route over the in-memory transport and the fake
runtime: `200` with `"pid"` and `"path"`, `409` with the agent's words, `501` with the seam's, and `400` for a request
with no command.

The tray now starts that agent itself (see "When the tray starts it" above): `MakeCapiRuntimeFacade` is called with
the session's link, so the elevated branch performs a real launch end to end - the request goes down the pipe, the
agent starts the program as the desk user, and the pid and canonical path travel back as the route's `200`.
"Could not be started" answers appear only for a session whose start refused, and then the page reads that reason. An
ordinary tray still never reaches the agent. Every op has a body and a caller: `discover_games` and
`find_game_executable` are what the Games page asks, `rename`, `recycle`, `reveal` and `open_external` are what the
Library page's four mutations ask (`webui_library_actions.cpp`), `probe_media` is what its facts route asks,
`media_segment` is what its serve path asks, `thumbnail` is what its picture route asks, `list_folder` is what its
listing and the Benchmarks page ask, and `pick_folder` is the one op of the seven file operations that a page calls
from a dialog rather than from the listing.

### The media segment operation (slice 2 item 2)

`frontend/agent/agent_media_segment.{h,cpp}` is the `media_segment` handler (wire op, path admission, refusal gating and
cache), `frontend/agent/agent_segment_build.{h,cpp}` owns the FFmpeg container I/O, seeking, pre-roll and fragmented MP4
output, and `frontend/agent/agent_segment_audio.{h,cpp}` owns audio track selection, transcoding and CPU mixing;
`agent_main.cpp` installs it beside the six file operations, the two discovery bodies and `launch`. It exists because
the Library page has to play a recording the browser cannot demux on its own: a container no `MediaSource`
implementation accepts is re-muxed into the fragmented MP4 (`ftyp`/`moov`, then `moof`/`mdat`) an MSE player appends.

The row: fields 0..3 are the range's start and end in milliseconds, the segment index and the segment count, and field 4
- optional, which is what keeps a four-field caller's answer what it was - is the audio selection. `-1` (the value a
request without the field means) is the audio the file already holds: its first audio stream, re-muxed as it stands when
a browser plays its codec or this build has no decoder for it (what a four-field request answered before the field
existed), and encoded like an ordinal when this build decodes it and a browser does not (ALAC, PCM; since 2026-12-08);
`0..kMaxAudioTracks-1` is one track by its audio-stream ordinal, the number `probe_media` reports for it; `-2` is a mix of
every audio track on the CPU. String 0 is
the path. The reply is field 0 = the segment's byte count, field 1 = 1 when the segment reached its slice's end, string 0 =
the source's canonical path and string 1 = the segment file's own path. It repeats the `open_for_read` handover: the agent
writes the piece into its own cache and answers that path, so no byte of media crosses the pipe.

Index 0 is the init segment: the movie box and no packet at all (`empty_moov` and `default_base_moof`, and no trailer,
because an `mfra` appended to the init bytes would land in a `SourceBuffer` that already carries the movie). Indices
1..count are the media segments, and index i covers the i-th equal slice of `[start, end)`: `start + (i-1) *
(end-start) / count` to `start + i * (end-start) / count`. Each one is built with `frag_keyframe`, so every keyframe
opens a new fragment, and each one begins at the keyframe at or before its slice's start (`av_seek_frame` with
`AVSEEK_FLAG_BACKWARD`): a segment that began mid-GOP could not be decoded on its own. A media segment's bytes are what
the muxer wrote after the header, so the init prefix appears once, in index 0. Timestamps stay the source's own, which
is what lets a player seek by asking for the index whose slice holds the time it wants. The picture is always copied - no
video decoder is opened and no frame is encoded. The sound is `frontend/agent/agent_segment_audio.{h,cpp}`: `-1` is the
file's first audio stream under the rule above, a chosen track whose codec a browser decodes out of MP4 (AAC, Opus,
FLAC) is copied as it stands, ALAC, PCM and anything else is decoded and encoded to AAC, and `-2` decodes every track,
converts them to 48 kHz and one layout with libswresample, sums them and encodes the sum to AAC. A copied segment
therefore costs a re-mux on every machine; an encoded one costs a decode and an encode of one audio track, which is a few
percent of one core. A mix is summed in a bounded window (kMaxMixWindowMs = 10 s of samples) whose front is the least
advanced sample of every track that can still contribute: a track that has ended contributes silence from where it
stopped, a track that has not started yet is waited for while the window has room (a capture's tracks start within
milliseconds of each other, so the window is a few frames), and a track that contributes nothing to the piece at all - its
packets all lie outside the slice - stops holding the front once the window can no longer take the wait, because a piece
must answer a segment and not a refusal. A track whose first sound then appears more than a window behind what was already
written is its own refusal (`audio_mix`) rather than a silently truncated mix. The sum clips at full scale on purpose
(two full-scale tracks clip; a gain would quieten every track that does not). A track whose sound begins before the
first run that arrived moves the window back to it while nothing has been emitted; once the front has emitted past a
track's first sound, `MixIn` refuses the piece (`SegmentAudioOutcome::Mix`) instead of silently dropping that track's
head. The window is allocated once per piece and stays open.

Encoded pieces fit together on one grid and sound from their first picture (2026-12-11): the segmenter finds the piece's
first keyframe (`FirstKeyframeStamp`), re-seeks `kSegmentAudioPrerollMs` (200 ms) earlier so the encoder warms up on
real audio, anchors on the 1024-sample grid at or before `min(first run, picture start)` (`SegmentAudio::SetStart`), and
keeps packets from `ceil(start)` - the first frame that does not begin before the picture. A copied track drops its
packets before the picture the same way. **No sound may lead a piece's picture:** Chromium begins a coded frame group at
the earliest packet of any track and removes what every track holds from there to its own first frame, so 200 ms of
leading sound took 26 pictures of a 120 fps recording off the previous piece's end at every boundary (measured with
`requestVideoFrameCallback` on a real 4K capture; none after the fix). The frame or less of sound missing at a seek
target is inside the gap a browser plays across. The sound runs `kSegmentAudioOverlapMs` (100 ms) past the slice's end, the resamplers' delay and the
encoder's tail flushed and trimmed there, so neighbouring pieces overlap frame for frame on the shared grid. A gap
inside a track is padded with silence; only a jump past a whole window re-anchors the encoder. Copied tracks overlap the
same way.
A count, an index or a range this body cannot honour is refused with the number in the sentence (1..32 segments, index
0..count, a range that ends after it starts, at most 600000 milliseconds per slice). The path is admitted exactly as
the file operations and the probe admit theirs (`agent_paths.h`), so no path rule is duplicated here and a folder, a
link or a path outside the roots is the same refusal it is everywhere else.

Refusals, each one sentence and a stable log reason: `shape` (fewer than four fields or no path), `audio` (a value below
-2 or past the wire's track bound), `count`, `index`, `range`, `span`, the path rules' own names, `encode`, `cache` (no
folder to write segments into), `open` (the demuxer could not read the container, with FFmpeg's code in the line and not
in the sentence), `streams` (no video and no audio), `seek` (a container with no index to seek with - a Matroska whose
trailer never landed, for instance), `mux`, `empty` (the recording ends before the range), `too_large` (a slice past
`kMaxSegmentBytes` = 128 MiB; a segment starts at the keyframe before its slice, so it is never shorter than one group
of pictures, and the former 32 MiB refused a 160 Mbit/s recording whatever slice was asked, carrying `AgentRefusalCode::SegmentTooLarge` in field 0 so the route answers `422
segment_too_large` and the player splits the range into more segments), `no_audio` (a track or a mix was
named and the file holds no audio stream), `audio_track` (an ordinal past the last track, with the count in the
sentence), `audio_encode` (this build cannot decode that track, or the encoder refused) and `audio_mix` (two tracks
further apart than one segment can sum). A file with no audio and a selection of `-1` is not a refusal: it is the
picture-only segment this op has always answered. None of them names a path: the log keeps one gated line per reason and
minute, and `QuietAvLog` puts FFmpeg's own level back after every call, because several demuxers print the file they
could not read.

The cache is `%LOCALAPPDATA%\CaptureEngine\webui_cache\segments` (the plan's thumbnail cache takes the same tree),
made on first use, or a folder an option names - which is how a test writes under `%TEMP%`. A file is named from the
request itself (FNV-1a over the canonical path and the four numbers), so asking twice for one segment rewrites the same
file rather than leaving a second copy behind, and the next write sweeps files older than an hour (at most 256 of them
per sweep). It is a handing-over place, not a library.

A build compiled without FFmpeg (`CE_WEBUI_MEDIA_SEGMENT=0`, which a build with no FFmpeg to link would set) still
compiles this unit: the path is admitted and the op answers `not_implemented_in_this_build` with its own sentence,
which is the plan's stated fallback - the page opens the recording in the person's own player instead of an empty one.

`tests/test_webui_agent_media_segment.cpp` drives the body over synthetic media the muxers write into `%TEMP%`: the init
segment's `ftyp`/`moov` and no `moof`, a media segment that starts at a `moof` box and does not repeat the init, the
sealed flag, the refusal past the recording's end, the path rules, every bound, an unreadable container, the same request
finding the same file, the cache folder made on first use, the sweep of an expired file, the folded refusals, and every Ok
reply checked against the codec. The audio rows are measured rather than assumed: a row writes the init segment and a
media segment into one file, exactly as a player appends them to one `SourceBuffer`, and reads the result back with the
`mov` demuxer - so "the segment carries Opus", "PCM became AAC" and "the mix is as long as the range" are facts of the
file. PCM is the codec those rows use because its packets *are* the samples: a synthetic AAC or ALAC packet is not
decodable, so an encode driven over one would prove nothing. Which codecs are copied is pinned separately, as one
function (`SegmentAudioCopies`) over every codec id this build can meet. `tests/test_webui_agent_segment_audio_grid.cpp`
reads encoded pieces back packet by packet: every packet on the 1024 grid and contiguous, no priming packet, the overlap
past the slice, two neighbours overlapping, a gap kept as silence, `-1` over PCM encoded, a mix moving back to a track
whose packets sit later in the file than its sound begins (written with `av_write_frame` to keep that order), a mix
refusing a late track whose first sound lies behind an already-emitted front, and decoded AAC sample-value checks (two
identical in-phase tones doubling steady-state RMS, opposite-phase tones cancelling to <0.02 RMS, and two 0.80
full-scale tracks clipping cleanly without wraparound).

`probe_media` is what tells a page which tracks exist: its field 5 is how many the reply lists, and strings 2.. carry one
record per track as `ordinal|codec|channels|sample_rate|language`. The ordinal is the number `media_segment`'s field 4
takes, so a page hands back the number it was given; a file with more tracks than `kMaxAudioTracks` (8) reports its first
eight and counts what it sent, so truncation can never offer a track the segmenter refuses. The record itself is one rule
for both ends - `FormatAudioTrackRecord` and `ReadAudioTrackRecord` in `agent_protocol.{h,cpp}`, used by the probe and by
the Library route - because a record the writer can produce and the reader refuses makes the whole file unreadable in the
page: a part is a token of one ASCII alphabet (letters, digits, `_`, `-`, `.`), a channel count or sample rate the file
does not state is written as 0, a codec name or language tag this build cannot spell becomes `other` / `und`, and the bound
is `kMaxAudioTrackBytes`, which the record's own arithmetic maximum is asserted to fit.

## The installed-game scan (slice 1C, item 7)

The scan turns a machine into candidates: one per game it can name an executable for, with a display name, the
absolute executable and the process selector a profile's `process=` line would take. It is `DiscoveryCache` over
`RunDiscoveryScan` in `frontend/agent/discovery_scan.{h,cpp}`, and it is called from the agent process: reading a
game folder is the desk user's action, not an elevated tray's, and a folder one of the readers cannot read must never
be able to slow the process that owns the overlay.

What it reads, one reader per launcher (`discovery_sources.cpp`, `discovery_sources_registry.cpp`): Steam's
`steamapps/libraryfolders.vdf` for the library roots and one `appmanifest_*.acf` per installed app, Epic's
`*.item` files under `<ProgramData>/Epic/EpicGamesLauncher/Data/Manifests`, the registry keys Ubisoft Connect
(`InstallDir`), EA/Origin (`Install Dir`) and GOG (`path`, `gameName`, `exe`) write, the Appx package repository the
shell reads for Xbox packages whose `MicrosoftGame.config` names a game, and Battle.net's
`<ProgramData>/Battle.net/Agent/product.db`. Every manifest goes through the parsers of item 6 and the same 2 MiB
cap, so a document a store would not write is refused there rather than half-read.

The executable is chosen by `ChooseGameExecutable` (`discovery_exe.cpp`): `*-Win64-Shipping.exe`, then the name the
launcher's manifest carried unless it is a starter (another program of the folder is at least eight times as large), then
a program named like the game, then the largest file with a PE signature. The walk stops three directory levels below the
install folder, refuses `unins*`, `*redist*`, `crash*` and `dxsetup*`, skips `*_Data` and dot folders, and never follows a
reparse point. Since 2026-12-12 the choice also carries the game's other builds (`ExeChoice::variants`, at most
`kMaxExeVariants` = 4): programs in the chosen one's folder whose name key shares its first four characters, within a
factor of 2 in size either way (`kVariantSizeRatio`) and with a PE signature. Each gets a label, the part of the file names
the builds do not share, cut at word boundaries (`Game_DX11`/`Game_DX12` -> `DX11`/`DX12`; a plain `Game.exe` beside
`Game_Vulkan.exe` is labelled with its whole stem). The scan lists each build as its own game, `Name (label)`, with the
store's launch command on every one, and the launcher line says `found N (M further builds of a game)`. Before, Strange
Brigade offered only `StrangeBrigade_Vulkan.exe` (all three programs tie on the name rule, the largest won by 0.1 MB) and
its DX12 build could not be added; on the development PC the same rule also surfaced THE FINALS' `Discovery-d`/`-e` and
Avatar's `afop`/`afop_plus`, all real game binaries. Epic's 2026 launcher is read from `%LOCALAPPDATA%\com.epicgames.eglv2\installations.jsonl` beside the old
`.item` files, and Epic and Battle.net games carry the way their store starts them (`DiscoveredGame::launch`). The scan
says nothing about anti-cheat software (`webui.md`, The Games page): its marker table was removed on 2026-12-11.

The whole pass stays inside `DiscoveryBudget` (`discovery_budget.{h,cpp}`): 4096 files read, 16384 directories listed,
1048576 directory entries visited, three levels of depth and 5000 ms of wall clock, checked at every read, listing and
entry. A cancel and the agent's parent-exit probe are the same checked point through `DiscoveryScanOptions::
stop_requested`, and `LimitReason` names which one ended the pass, so the summary line says "stopped: file budget"
or "stopped: stopped" rather than reporting a truncated machine as an empty one.

A record that does not parse, a key that is not there and a library that has moved are counted skips with a fixed
reason (`SkipReason`), never an end to the scan; the per-launcher line is
`[WebUI.Discovery] steam: found 3, skipped 2 (1 metadata refused, 1 no executable), 12 ms`, one per launcher plus a
summary that carries the counters and the stop reason. The cache answers a redrawn page from its last result and only
`Refresh(true)` - the page's own rescan - walks again, and a stopped pass is cached too so a redraw cannot restart it
by itself.

Tests: `tests/test_discovery_exe.cpp` (every ranking rule, the depth limit, a real junction inside the tree and at
the install folder, the refused names, the entry budget and the stop probe),
`tests/test_discovery_scan.cpp` (one synthetic tree per launcher, a refused manifest that leaves the rest of the scan
intact, the report lines byte for byte, the budget, the deadline, a cancel, the 2 MiB cap, the stores' start commands and
the cache with its rescan). `unit_tests.exe --gtest_also_run_disabled_tests --gtest_filter=DiscoveryOnThisPc.*` prints what the scan finds on the machine itself. The machine they run against is `tests/discovery_test_access.h`: a scrub directory the fake access maps
`C:\...` into, and a scripted registry, so no test writes a real key and the file side - sizes, reparse points, the
cap - is the production reader's own behaviour.

### The wire: `discover_games` and `find_game_executable`

`discover_games` (row 11, revised in place) pages the cache: request {3,3} is field 0 = cursor, field 1 = page size
(1..8), field 2 = flags (bit 0 = walk the machine now, 0 = answer the cached scan) and no strings at all - the machine
is the one the agent already runs on, and a caller that could name a root could make the agent read any folder it
wanted. Reply {6,6}: field 0 = the next cursor (0 = done), field 1 = the entries this page carries, field 2 = 1 when
more follow, field 3 = the `LimitReason` code that ended the pass (0..5), field 4 = how many entries are listable in
total and field 5 = the scan generation (`DiscoveryCache::scans()`, 0 = no scan is cached: this process has never
scanned, or a settings change dropped the result the count belongs to). Strings come in pairs: `strings[2i]` is the
record `exe|selector|launcher|launch` and `strings[2i+1]` is the display name verbatim. The name is the second
string rather than a fifth part because it is free text a store wrote and may hold the record's own `|`; a reader
splits the record on `|` and keeps the first four parts, and a record with fewer than four is dropped and counted.

A page is a slice of one list, and the list is derived from the cached result: deduped by executable with an ordinal
case-insensitive compare - the scan appends in launcher order, so the first record is the lowest launcher's - and sorted
by display name and then by executable, both ordinal and without case. The derivation is memoized with the generation it
came from, so a cursor indexes one array and two pages of one scan are two slices of it. A generation the memo was not
built from restarts the page at 0, which is the only case in which a cursor is not honoured and which the reply says
through its own cursor; a cursor past the end answers an empty page with `more` = 0, like `list_folder`. An entry the
wire cannot carry - an executable that is not text, a display name that is not UTF-8, holds an interior NUL or is
longer than the per-string bound, or a record that is not UTF-8 or over that bound - is left out while the cursor
moves past it, is not counted in the total and costs one counted line that says the wire could not carry it, because a
reply the codec refuses is worse than a page with one game fewer. No page is shortened to fit a frame: two strings per
game at that bound is far inside `kMaxPayloadBytes`, so the string count is what fixes a page, and that arithmetic is a
`static_assert` beside `kMaxGamePageEntries`.

`find_game_executable` (row 12, appended) is the ranking of one folder: request {1,1} is field 0 = flags (0 only),
string 0 = the folder; reply {1,1} is field 0 = the `ExeRule` code and two strings - the executable and the selector a
profile's `process=` line takes - followed by the path of every other build (`ExeChoice::variants`, so 2 to
2 + `kMaxExeVariants` strings). `HandleChoose` suggests the ranked executable only when the person's choice is neither it
nor one of those builds. A folder no rule can name an executable in is a `Refused` reply carrying the ranking's own
reason ("the install folder holds no executable", "the install folder could not be listed"), which is the sentence the
page shows. The walk spends a budget of its own, taken through `DiscoveryLimiter::Fresh()` over the limiter the agent
passes in: a page that asks about a hundred folders spends a hundred short budgets rather than the scan's, and the cancel
and parent-exit rule travel with each of them. The folder is not root-confined on purpose - like `pick_folder`, this op
exists to describe something the person just chose - and what bounds it is the walk itself: three levels, no reparse
point followed, the refused names, and the counters.

Tests: `tests/test_webui_agent_discovery_ops.cpp` drives both bodies over `tests/discovery_test_access.h` - page 1 of 2
with the record byte for byte, a display name holding `|` arriving whole, an entry that cannot travel left out while the
cursor moves past it with one counted line saying so, flags 0 after a rescan not scanning again (`scans()` stays 1), a
rescan whose set of games changed restarting the page at 0 for a cursor from the previous scan, an invalidated cache
answering a page whose list, total and reason all describe the same empty state, a budget-stopped pass reporting its
code and staying cached, an empty cache answering generation 0 and total 0, the dedupe and the order, and
`find_game_executable` over a `*-Win64-Shipping.exe` folder, a missing folder, a junction and an
uninstaller-only folder - and every reply is re-encoded and decoded again through the codec.
`tests/test_webui_agent_protocol.cpp` pins a full eight-entry/sixteen-string reply and refuses the ninth, and
`tests/fuzz/corpus/webui_agent_protocol/discover_games_reply.bin` is a seed of that shape.

### What the Games page asks, and when

The tray side of those two bodies is `frontend/webui/webui_games_routes.{h,cpp}` and `webui_games_add.cpp`: the page's
routes of `webui_games_api.h`, and the only traffic the agent sees besides the launch. Three of them ask it:

- `GET /api/v1/games` asks `discover_games` for the cached scan - cursor 0, page size `kMaxGamePageEntries` (8, which is
  what the frame's string bound allows) and **flags 0** on every page - and follows the cursor until the reply says no
  more, so a library of two hundred games is twenty-five round trips and no file system access at all. A generation that
  changed under the cursor (another request rescanned) makes the route drop what it collected and start the newer list at
  its first page, one request later. One document carries at most 512 games (`games_api::kMaxGames`), and when the list
  is longer than that the document says `truncated` rather than pretending it has the whole machine - exactly 512 is
  not longer, so a machine with 512 games is told nothing was left out. The route asks at most `kMaxPages` pages, which
  covers such a list at the frame's page size; a reply that needed more is the route's own `agent_failed` sentence,
  never a silent cut.
  Nothing in the reply is trusted: a page of the wrong shape, or a cursor that does not advance, is the route's own
  sentence under `agent_failed` rather than a loop.
- `POST /api/v1/games/rescan` asks the same op with **flags 1** on its first request and 0 on the pages after it, so the
  machine is walked exactly once per press and the pages of that walk come from the cache it filled.
- `POST /api/v1/games/choose` runs `pick_folder` with `kPickProgram` and no start folder, and then `find_game_executable`
  on the chosen program's folder: the program the ranking would have taken is answered as `suggested` when it is another
  one. An empty answer from the dialog is the op's documented "cancelled"; a folder the ranking refuses only means that
  there is no suggestion.

The link is `RuntimeFacade::Agent()`, read per call and never kept: the session drops it when it ends, and a null one is
answered with the seam's own `NoAgentLink` sentence, so a session whose agent refused to start shows that reason on the
page instead of a second copy of it.

## The thumbnail operation and its cache (slice 2, item 4)

`frontend/agent/agent_thumbnail.{h,cpp}` is the `thumbnail` body, `agent_thumbnail_image.{h,cpp}` the three producers
that make a picture, and `agent_thumbnail_cache.{h,cpp}` the folder they write into. `agent_main.cpp` installs the body
beside the file operations, with `AgentThumbnailDefaults(roots)` - the roots are *copied* for it, because the file
operations take the same folders and both objects keep their admission for the whole session.

Wire: the row was already in the table and its shape did not change - request {3,3} is field 0 = the box's width, field
1 = the box's height and field 2 = the last write time the page's listing knows (0 = not known), with string 0 = the
path. Reply {3,3} is field 0 = the picture's own width, field 1 = its height and field 2 = its size on disk, with
string 0 = **the picture's path inside the agent's cache** - never the recording's - and string 1 = its type, `png` or
`jpeg`, which is the `Content-Type` the tray serves it with. The tray reads the file at that path instead of receiving
bytes across the pipe: a picture is up to 8 MiB and a frame's strings are bounded by `kMaxPathBytes`, so the only shape
that carries a picture is one that names it. What makes that safe is on the tray's side, not the agent's
(`webui_thumbnail_routes.cpp`): the path must resolve, through the handle it was opened from, to a file inside the
tray's own cache folder, and its size must be the count the reply claims.

The picture: `IShellItemImageFactory::GetImage` with `SIIGBF_THUMBNAILONLY | SIIGBF_BIGGERSIZEOK | SIIGBF_RESIZETOFIT`
first, because that is what Explorer shows; a file whose type has no thumbnail provider answers nothing rather than its
icon, and an icon is exactly what a Library tile must not show as if it were a frame. `SIIGBF_THUMBNAILONLY` is the
flag that enforces it. When the shell has none, `DecodeKeyframe` opens the container, takes the best video stream,
seeks to the keyframe at or before one second (`AVSEEK_FLAG_BACKWARD`, and the start of the file for a clip under two
seconds or one whose index was cut away), reads at most `kMaxDecodePackets` (240) packets for its first frame, converts
it with swscale to BGRA and scales it to the box. The picture is then written by `EncodeImage` through WIC - the only
PNG and JPEG encoder this build links, since FFmpeg is configured with `--disable-encoders` and no picture encoder -
straight into the cache file, so a picture is never copied twice on its way in. Whatever a producer
answered is first scaled down to the box (`FitImageIntoBox`, WIC Fant), because the shell hands back the size it has
stored: measured 2026-12-23, 191 of 201 entries for a 320x180 box were 768x432 or 1280x720 PNGs, about 650 KB each, and
a PNG over `kMaxThumbnailImageBytes` (then 2 MiB, 8 MiB since the previews for the whole screen) was refused on every request. PNG only for a shell picture with
transparency (`ResolveTransparency`; alpha 0 everywhere means the provider wrote none), JPEG for everything else; `build_project.py` links `swscale` into
the app for the conversion and `windowscodecs` was already there.

Bounds, because a page can ask this op once per tile: the width is clamped to the stored widths
(`kThumbnailWidths`: 96, 160, 320, 960 for tiles, 1920, 2560, 3840 for an opened recording - the largest one that does not exceed the request, and the smallest for a
request below the set), a height of 0 or less means a square box the width's own size, a height above twice the width
is clamped to it, a picture is at most `kMaxThumbnailEdge` (4096) pixels on an edge, a source frame at most
`kMaxSourceEdge` (16384), and the file must be under the same `kMaxProbeBytes` the media probe refuses on, so a path
naming a disk image is refused before a demuxer meets it. The path itself is admitted by `agent_paths.h` exactly as the
six file operations admit theirs - resolved as the desktop user, refused when it is a link or outside the roots, a
folder refused as a folder - and this body adds no path rule of its own.

The cache is `%LOCALAPPDATA%\CaptureEngine\webui_cache\thumbs` of the account the agent runs as (`SHGetKnownFolderPath`
of `FOLDERID_LocalAppData`, with `%LOCALAPPDATA%` as a second attempt), capped at `kThumbnailCacheBytes` = 256 MiB. The
key is the file's own identity and nothing the page said: the volume serial and file index from
`GetFileInformationByHandle` on the admitted handle, the size, the write time in Unix milliseconds and the box, written
out in the name as `t2_<serial>_<index>_<size>_<mtime>_<w>x<h>.<ext>` so an entry says what it describes and cannot
collide with another. `t2_` is the generation: it changes when one key stands for another picture, and the first sweep
removes entries in the first builds' shape (no prefix) and nothing else it does not know. A re-recorded clip is therefore a different entry, never a stale picture. The order is
least-recently-used: a hit writes the entry's own last write time, and the sweep removes the oldest first until the
total fits - at most `kMaxThumbnailSweepEntries` (32768) entries per pass, half the cap when a pass met more, and the
file the current answer names is never the one removed. A deletion that fails is counted and skipped, and a sweep
writes one line naming the counts and no paths.

What a failure answers, and with which status - the tray maps these two apart, so the difference is load-bearing:

- `Refused` (the tray's 404): `shape` (fewer than three fields or no path), `size` (a negative width), `too_large` (over
  the probe's bound), `no_picture` (the shell has no thumbnail and the file has no frame this build decodes - both
  reasons are logged, so a report says which), `identity` (the handle would not report its identity), and every one of
  `agent_paths.h`'s rules.
- `Internal` (the tray's 502): `cache` (the folder could not be named, created or turned out to be a link - a cache that
  cannot be created is a refusal this body words, not an exception) and `encode` (the picture could not be written, or
  a path could not be described to the page).

**A build never holds the session up.** How long a picture takes is up to the shell's handlers and the drive, so
`agent_thumbnail_build.{h,cpp}` runs each on a thread of its own, at most `kMaxThumbnailBuilds` (3) at a time. A request
waits `kThumbnailAnswerWait` (1 s) and is then refused with `AgentRefusalCode::StillWorking`; the build goes on, and the
next request for the same picture or any later one collects it. The route asks up to ten times (`kMaxQuestions`) and
then answers `503 not_ready`; between two questions every other caller gets its turn. Only the producers run on that
thread: the cache, the log and the sentences stay with the session. The FFmpeg log level is borrowed through one counted
`QuietCodecLog` (`agent_codec_log.h`), because it belongs to the process.

A file that gave no picture is remembered by the same key for `kNoPictureRetryMs` (ten minutes, at most 1024 files, in
memory only), so a tile without a picture does not send it through the shell and the decoder on every redraw.
The request's optional field 3 (`retry=1` on the route, sent for tiles refused before a Refresh) looks at the file again.
The route repeats it until a build has begun: with every slot taken the agent refuses with `AgentRefusalCode::NotStarted`
instead of `StillWorking`, and a question without the field would be answered from that memory.

A cache hit answers without the shell and without the decoder, and its size comes from the picture's own header
(`ReadImageSize`: PNG's IHDR or the first JPEG frame header, read from at most 64 KiB), so a cached file that was deleted
is rebuilt and one that was overwritten with something that is not a picture is rebuilt too - the cache is derived data
and the answer is the picture, never an entry's survival. The page's field 2 is a hint and never an input: the key uses
the file's own time, and a disagreement is one gated `op thumbnail: the page's write time is stale` line.

Tests: `tests/test_webui_agent_thumbnail.cpp` drives the body over injected producers and a cache folder the test owns -
the shell's picture and a second request answered from the cache, the keyframe fallback with its `jpeg` type, both
producers silent (a refusal), the box clamp (1000 -> 960x1000, 50 -> 96x96, 0 -> square), a re-recorded file rebuilt,
the next session finding the previous one's entry, a cache folder that cannot be created (an `Internal` with a sentence), a
deleted entry rebuilt, an entry overwritten with text rebuilt, a cap of one picture evicting the older one while the
answer's own file survives, the shared path admission, the shape check, the log contract (no path in any line, one
gated line per reason per minute) - and two rows over the product's own code: the WIC encoder's PNG and JPEG read back
through `ReadImageSize`, and `DecodeKeyframe` over a Matroska file carrying one JPEG frame built by that encoder (32x18
from a 64x36 frame, and 64x36 for a box that is larger than the source). `tests/test_webui_thumbnail_routes.cpp`
covers the tray's half; see `llm-wiki/webui.md`, "Library thumbnails".
