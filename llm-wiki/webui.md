# Web UI (loopback page)

Status: in progress. Slice 1A of `llm-wiki/webui-plan.md` is being built in commit order; the sections below
describe what exists in the tree and mark what does not. Last verified: 2026-12-04 (after the audit against the
plan, `fix(webui): close a stream whose page stopped reading ...` and the commits around it) against the sources named
here.

## What it is

A browser tab served by a loopback HTTP server inside `captureengine.exe`, started on demand and stopped by an
idle timer. The page is the CaptureEngine window: Home, Games, Recording, Audio, Overlay, Enhancements, Library,
Benchmarks and Settings over the runtime's own settings schema.

```
Browser tab --HTTP/1.1 + SSE, 127.0.0.1:<ephemeral>--> captureengine.exe (tray process)
                                                        frontend/webui  --C API-->  cengine.dll (runtime)
                                                        frontend/webui  --named pipe-->  captureengine.exe --ce-webui-agent
                                                                                          (desktop user, medium IL)
```

The agent row is Slice 1C and not implemented yet. Until it exists, the only file the UI touches is
`%LOCALAPPDATA%\CaptureEngine\webui_prefs.json`, written by the server process itself for a user-facing view
preference, which is not a user-path action in the sense of invariant 4.

## Sources

| Path | Owns |
| --- | --- |
| `frontend/webui/webui_http_parse.cpp`, `webui_http_response.cpp` | single-request HTTP/1.1 parser (incremental, one request per connection, no `Transfer-Encoding`, no obs-fold, no absolute-form target), security headers, serializer, reason phrases, asset content types |
| `frontend/webui/webui_json_read.cpp`, `webui_json_write.cpp` | bounded JSON reader (depth, value, string and byte caps, duplicate-key and UTF-8 rejection) and an append-only writer that latches `ok() == false` on misuse |
| `frontend/webui/webui_auth.cpp` | per-launch secrets, single-use bootstrap tokens (300 s, four pending), constant-time compare, cookie build/parse |
| `frontend/webui/webui_request_gate.cpp` | socket-free Host / Origin / cookie / CSRF decision with one stable reason per path |
| `frontend/webui/webui_idle.cpp` | PendingAuth → Active → IdleCountdown → Closed over an injected clock |
| `frontend/webui/webui_sse.cpp` | status coalescing to 4 Hz, unchanged documents not resent, 15 s ping, drop on a failed send |
| `frontend/webui/webui_server.cpp` | deadline-driven poll loop, the cross-thread surface (link, event, stop), 32-connection cap, 10 s header deadline, bootstrap route, gate wiring, SSE upgrade, idle shutdown |
| `frontend/webui/webui_transport_win.cpp` | the only winsock user: non-blocking listener on 127.0.0.1 with `SO_EXCLUSIVEADDRUSE`, ephemeral port, the wake socket, read/write/accept interest per poll |
| `frontend/webui/webui_router.cpp` | `/api/v1/session`, `status`, `target`, `prefs`, `commands/*`, the index document and asset lookup |
| `frontend/webui/webui_asset_bundle.cpp`, `webui_assets_rcdata.cpp` | bundle format and the RCDATA reader |
| `frontend/webui/webui_prefs.cpp`, `webui_prefs_file.cpp` | the three view preferences and their atomic file write |
| `frontend/webui/webui_health.cpp` | the Home page's "Setup health" rows from the helpers and `ce_setup_get_status` |
| `tests/test_webui_fixture_server.cpp`, `tools/tests/test_webui_e2e.py` | the browser fixture (`CE_WEBUI_FIXTURE=1`) and the CDP browser test |
| `frontend/webui/webui_controller.cpp` | the frontend's entry point: start on demand, open the page, publish a toast, stop |
| `frontend/webui/assets/**` | `index.html`, `styles/*.css`, `js/*.js`, icons |
| `tools/build/pack_webui_assets.py` | content-hashed bundle writer (`--write`, `--check`) |
| `tools/tests/test_webui_assets.py` | asset lint, registered as a Python self-test: forbidden APIs, no external origin, every reference resolving inside the bundle, and every computed attribute name guarded |
| `tests/fuzz/fuzz_webui_json.cpp`, `tests/fuzz/fuzz_webui_http.cpp` | the two fuzz harnesses the slice promised, with corpora in `tests/fuzz/corpus/webui_json` and `webui_http` and their frontend units in `FUZZ_TARGET_EXTRA_SOURCES` |
| `frontend/app/log_change_gate.h` | log-on-change with counted repeats and an optional heartbeat, `ce::log_meter::ChangeGate`'s contract keyed by line (the frontend cannot include `common/`); used for gate rejections and prefs failures |
| `frontend/app/runtime_notice.{h,cpp}` | the one wording of a saved/failed replay and a recovered recording, shown as tray balloon and page toast |
| `frontend/app/instance_wake.{h,cpp}` | the wake message a second launch posts |
| `frontend/tray/tray.cpp` | the receiver: `CaptureEngine_OpenUi`, `ChangeWindowMessageFilterEx`, left click and the default menu item |
| `common/config/config.h` (`UiConfig`), `config_load_misc.cpp` | `[UI] open_on_launch`, `show_config_keys`, `first_run_done` |

## Invariants this code holds itself to

1. **Boundaries.** `frontend/**` includes only `frontend/**`, `include/cengine/**` and system headers.
   `captureengine/app/main_entry.cpp` reaches the frontend through its existing `frontend_main.h` exception
   (M7) - the wake before the elevation bootstrap is a function in that header, not a new module edge.
2. **One runtime per session.** Routes never call the C API directly; they read a `RuntimeFacade` snapshot, so
   every route is unit tested against an in-memory fake and the production adapter
   (`webui_runtime_facade_capi.cpp`) is a thin translation.
3. **No privilege escalation.** Reads, writes, deletes, thumbnails, media parsing and launches of user-chosen
   paths belong in the desktop-user agent (Slice 1C). Until it exists, no such action is offered: the page can
   only issue the runtime's own commands. The prefs file is written by the server itself.
4. **No video encoding.** The UI path never invokes an encoder.
5. **XSS.** DOM text only through `textContent`; `innerHTML`, `outerHTML`, `insertAdjacentHTML`,
   `document.write`, `eval`, `new Function`, inline handlers and `javascript:` URLs are forbidden and linted by
   `tools/tests/test_webui_assets.py`, which also refuses external origins, inline `<script>`/`<style>` and
   orphan assets.
6. **Autostart compatibility.** `--autostart` keeps its exact spelling and never opens the page.
7. **No capture impact.** Server threads run below normal priority, SSE status is coalesced to 4 Hz and every
   route is a snapshot read or a non-blocking command.

## Launch matrix

| Launch | Behaviour |
| --- | --- |
| no arguments, not running | start; after `CE_RUNTIME_READY` open the page when `[UI] open_on_launch` is not `false` (default `true`) |
| no arguments (or `--ui`), already running | post `CaptureEngine_OpenUi` before the elevation bootstrap and exit 0 |
| `--ui` | as above, and opens even when `open_on_launch=false` |
| `--autostart`, `--silent` | start silently, never open; an instance already running is only *detected* (`WakeIntent::Quiet`), never asked for the page |
| `--restart-from-pid=` | never wakes |
| `--launch`, `--auto-record=`, `--config=`, `--list-monitors`, `--license`, `--ce-*`, `--mode=` | never wakes and never auto-opens, keep today's behaviour |

`--ui`, `--silent` and `--autostart` count only before `--launch`, because everything behind it belongs to the
game. `tests/test_frontend_command_line.cpp` pins each row and each token inside a `--launch` tail. The wake is a
posted message debounced to one per 500 ms in the tray, ignored while the tray is shutting down, and reported as
`source: wake` so the log distinguishes it from a click.

## Handshake and request gate

1. Tray: `OpenForDesktopUser("http://127.0.0.1:<port>/s/<prefix>/auth?token=<t>")`.
2. `GET /s/<prefix>/auth`: the request gate with only the cookie lifted (`GateConfig::require_cookie = false`: Host
   and Origin as below, a refused attempt leaves the token unused), constant-time token match, unused, at most 300 s
   old. Success consumes the token, answers `302` to `/s/<prefix>/` and sets `ce_sid` scoped to `Path=/s/<prefix>/`.
   Failure answers `410` with a self-contained page ("This link has expired. Click the CaptureEngine tray icon to
   open it again.").
3. Every other route requires `Host == 127.0.0.1:<port>` verbatim, `Origin` (if present) `==
   http://127.0.0.1:<port>`, the path-scoped cookie, and `X-CE-CSRF` on `POST`/`PUT`/`DELETE`. Limits: request
   line 8 KiB, headers 16 KiB over 64 lines, body 64 KiB, no `Transfer-Encoding`, 32 connections, 10 s to
   complete the headers.

The prefix matters because cookies ignore the port: two CaptureEngine instances would otherwise overwrite each
other's cookie. API answers carry the same CSP and `nosniff` as everything else plus `Cache-Control: no-store`,
because they carry the CSRF token and live state. The query string is parsed raw and each pair is decoded exactly
once, so an escaped `&` or `+` inside a token is data, not a separator.

## Event stream

`GET /s/<prefix>/events` (GET only; any other method is `405`, so it cannot hold a slot and count as a tab)
upgrades to `text/event-stream`. Events: `status` (sampled on a 250 ms grid while a stream is open, always the same
document as `GET /api/v1/status`, and sent to a client only when it differs from the one that client has), `toast`,
`recording`, `settings`, `agent`, `hotkey`. `js/sse_worker.js` multiplexes one `EventSource` per tab group through
a `SharedWorker` with a `BroadcastChannel` fallback. A ping (`: ping`) keeps a quiet stream alive every 15 s
(counted from the stream's start) and its failure drops the client. A page that stops reading may leave 256 KiB
queued; past that the hub drops it and the server closes its socket, so the page's `EventSource` reconnects. Before
2026-12-04 the socket stayed open, and a page that resumed reading got the backlog and then silence (a frozen page).
Toasts today: the app's event loop sends the tray's replay-saved/failed and recovered-recording notices
(`DescribeRuntimeNotice`) through `WebUiController::PublishToast`; `recording`, `settings`, `agent` and `hotkey`
have no publisher yet.

A stream error makes `js/api.js` probe `api/v1/session` once: a refused request or `403/404/410` means the session's
server is gone (a session is never served again on a port it closed), so the page closes its stream, sends the
worker `{t:'stop'}` for every tab and shows "CaptureEngine closed this page. Click the tray icon to open it again."
A `200` leaves the browser's own retry running. Without the probe, `EventSource` retries a refused port forever.

## Server loop and threads

One loop thread (below normal priority) owns the hub, the connections and the transport. Each tick observes the idle
rule, then waits in `WSAPoll` until the next deadline: the 250 ms status sample while a stream is open, a silent
connection's header deadline, the earliest pending token's expiry, or the idle close (`NextDeadlineDelayMs`, capped
at 60 s). It serves what arrived with the clock re-read after the wait. The poll watches the listener only while a
slot is free (a pending connection would otherwise end every wait while the server refuses it) and asks for
writability only on sockets with queued output. A closing connection or a stream is never parsed again; its input
is drained so the close stays graceful.

Other threads touch exactly three members: `IssueBootstrapToken`, `PublishEvent` and `Stop` (plus
`accepting_links()`). The first two take `lifecycle_mutex_` and then call `WebUiTransport::Wake()` (a UDP socket on
loopback connected to itself); `PublishEvent` only queues (256 events, oldest dropped and counted), the loop delivers.
`Stop` wakes and joins.

## Idle shutdown

`IdleStateMachine`: a pending bootstrap token or a connected stream disarm the timer; with neither, 60 s later the
server closes its listener, joins its thread and frees its state. The close is decided under the lock
`IssueBootstrapToken` takes, so a link is either issued first (and keeps the session) or refused; the controller then
`Stop()`s the finished session and starts a new one (`WebUiController::OpenPage`, two rounds). Before this, a click
at the moment of the idle close opened a link to a dead port. The log line carries uptime, request count and peak
clients.

## Diagnostics

| Prefix | Lines |
| --- | --- |
| `[WebUI]` | listen (port), open requested (tray/wake/launch), `idle shutdown` / `listener-failure shutdown` (uptime, requests, peak clients), `prefs read|write failed (<step>, error <Win32>)` once per distinct cause and `prefs ... works again (+N unchanged)` (a missing file is the first run and silent) |
| `[WebUI.Auth]` | token issued/consumed/expired, `no token: this session has closed` (the controller restarts), `rejected: <reason> (N total)` first per reason and then at most once a minute (ChangeGate heartbeat), plus a final line at the close for what no line carried |
| `[WebUI.SSE]` | client connected/disconnected with counts, `dropped a client that stopped reading`, `event queue full: N events dropped in total`, and while a page is connected `last 60 s: N status frames, M unchanged samples skipped, E events, P pings, D clients dropped; C connected` (the remainder `at close`) |
| `[WebUI.Agent]` | Slice 1C: start, connect, nonce or image mismatch, exit code, restart, op failures |
| `[Hotkey]` | Slice 1C: capture begin/end/timeout |

Tokens, cookies, CSRF values and full links with a token never reach a log line.

## Failure modes worth knowing

- **The bundle is stale.** `webui_assets_rcdata.cpp` refuses a bundle it cannot parse, the tray reports "could
  not open the page", and `tools/tests/test_webui_assets.py` fails the gate until
  `python tools/build/pack_webui_assets.py --write` runs. `--check` is the same test without the file write.
- **The page never loads.** Check `[WebUI] listening` for the port, then whether the tray opened a link at all
  (`[WebUI] open requested`). A `[WebUI.Auth] rejected: host` line means the browser reached the server with a
  different `Host` than the bound one - a proxy or a manually edited URL.
- **The page closes after a minute.** That is the idle timer: no tab was connected. Clicking the tray icon issues
  a fresh token.
- **A page shows stale values and never reconnects.** Look for `[WebUI.SSE] dropped a client that stopped reading`:
  the server closed that stream, and the page should have reconnected. The minute summary shows whether status
  frames were still being sent.
- **An open tab says "CaptureEngine closed this page".** Its session probe was refused or not recognised: the tray
  exited or restarted. A tab that stays on "Reconnecting" has a server that still answers `api/v1/session`.
- **A refused launch.** An elevated tray answers `501` with "Launching from an elevated CaptureEngine is not available
  yet." until the desktop-user agent exists (invariant 3); the router passes the facade's sentence through.
- **A second double click opens two tabs.** It should not: the tray debounces the wake to one request per 500 ms.
- **A second double click starts a second runtime.** The wake is a posted message; `[WebUI] the running instance
  did not answer the wake` means the message was filtered (UIPI on an elevated tray) or the window class was not
  found.

## Not implemented yet (handoff, 2026-12-04)

Of the plan's seven parts only Slice 1A exists, and only the Home page works. Every other page shows what it will
hold and, where its settings live in the settings file, an "Open settings file" button (`config/open`, the tray's
"Open config" through `OpenForDesktopUser`). Not started: the standalone tray icons, 1B (settings schema, C API 6.3,
layout and editor: Recording, Audio, Overlay, Enhancements, Settings), 1C (agent, devices, hotkey capture, launch
profiles, discovery, Games page, first-run wizard, toasts with Open/Show in folder), 1D (overlay core move, preview,
Enhancements page), 2 (Library) and 3 (Benchmarks).

Slice 1A is open in two places:

- **Item 8, C API 2.3 telemetry and target** (`ce_status_info_t` extension, `ce_target_info_t`,
  `ce_runtime_get_target`; `ce_runtime_get_recent_targets` only serves 1C's Games page). The facade and the status
  document are ready: every reading is `std::optional` and goes out as `null` until the runtime reports it.
  Sources found in the tree: the runtime already maps the inject helper's `SharedMemoryLayout` read-only (see
  `PseudoOverlay::EnsureSharedMemoryMapping`), whose `runtimeState` (`capture_state.h`) carries `recordingStartTime`,
  `gameFPS`, `currentFPS`, `hostDroppedFrames`, `duplicateFrames`, `replayBufferedMs` and `replayBufferBytes`, plus
  `GetSourcePid()` for the hooked process and `fgPublication` (active, multiplier) for frame generation. Not found:
  the hooked graphics API and the bytes written to the output file; both need a new publication (hook or media
  helper) or a different source. Free space belongs to the runtime (it owns the output folder setting).
- **Item 9** is complete once item 8 lands (the target route reports `null` until then).

Built late, by the audit: item 11 as `WebUiFixtureServer.Serve` inside `unit_tests.exe` (only with
`CE_WEBUI_FIXTURE=1`; real server, transport and committed bundle over a scripted runtime, stdin commands) and
`tools/tests/test_webui_e2e.py` (headless Chrome/Brave/Edge over CDP, registered as the `webui_e2e` self-test,
skipped with its reason when no browser or `unit_tests.exe` exists; `CE_WEBUI_E2E_SCREENSHOTS=<folder>` saves PNGs).
It found the two bugs a user reported from a live install: the shell's footer took the stretching grid row (empty
banner host was `display:none` under positional rows) and unmeasured free space read "0 B". New page behaviour gets
a step in that test.

Not built from the plan on purpose or not yet: the two worker threads for blocking runtime calls (every facade call
is a status snapshot or a C API admission that answers with a request id, so routes run on the loop thread; the
setup status is cached for 5 s for that reason), gzip in the bundle (loopback only), HTTP keep-alive (one request per
connection; the page's traffic is one stream plus a few fetches), a build step that regenerates the bundle (it is
committed; the asset self-test fails the gate when it is stale) and the `FILE_SIZE_*` ratchet for assets (the asset
lint enforces the same 800-line ceiling).

## Slice 1A against the plan (audit 2026-12-04)

| Item | State |
| --- | --- |
| 1-7, 10 | built; design tokens, breakpoints, focus ring, reduced motion and the ASCII-only icon rule match section 9 |
| 6 | the change gate existed without a test or a user and lost its folded count on a change; fixed, tested, now used |
| 8 | not built (see above) |
| 9 | partial: routes exist, the target is `null` until item 8 |
| 10 | Home only; the "Setup health" card now reads helpers plus `ce_setup_get_status` (`webui_health.cpp`) |
| 11 | built by the audit (fixture in `unit_tests.exe` + CDP browser test) |
| 12 | done after the fact (this page, `fuzzing.md`, `elevation-and-startup.md`, `log/recent.md`) |
| section 11 logging | completed by the audit: SSE minute summary, dropped client, prefs failures, gated rejections |
