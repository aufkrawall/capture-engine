# Web UI (loopback page)

Status: in progress. Slices 1A and 1B of the web UI plan (kept outside the repository) are built; the sections below
describe what exists in the tree and mark what does not. Last verified: 2026-12-04 (after the schema, the settings API
and the settings editor merged) against the sources named here.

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

The agent row exists as the skeleton of Slice 1C (see "The desktop-user agent" below): the process, the frame
codec, the pipe, the lifetime rules and the dispatcher are in the tree, and every user-path op still answers
`not_implemented_in_this_build`, so no route asks it for anything yet. Until an op gets its body, the only file the
UI touches is `%LOCALAPPDATA%\CaptureEngine\webui_prefs.json`, written by the server process itself for a
user-facing view preference, which is not a user-path action in the sense of invariant 4.

## Sources

| Path | Owns |
| --- | --- |
| `frontend/webui/webui_http_parse.cpp`, `webui_http_response.cpp` | single-request HTTP/1.1 parser (incremental, one request per connection, no `Transfer-Encoding`, no obs-fold, no absolute-form target), security headers, serializer, reason phrases, asset content types |
| `frontend/webui/webui_json_read.cpp`, `webui_json_write.cpp` | bounded JSON reader (depth, value, string and byte caps, duplicate-key and UTF-8 rejection) and an append-only writer that latches `ok() == false` on misuse |
| `frontend/webui/webui_auth.cpp` | per-launch secrets, single-use bootstrap tokens (300 s, four pending), constant-time compare, cookie build/parse |
| `frontend/webui/webui_request_gate.cpp` | socket-free Host / Origin / cookie / CSRF decision with one stable reason per path |
| `frontend/webui/webui_idle.cpp` | PendingAuth → Active → IdleCountdown → Closed over an injected clock |
| `frontend/webui/webui_sse.cpp` | status coalescing to 4 Hz, unchanged documents not resent, 15 s ping, drop on a failed send |
| `frontend/webui/webui_events.{h,cpp}` | the page's event set (plan 5.6): the eight names and the payload of each as one documented contract, the plain-data `RuntimeEvent` the app's loop hands over, and the JSON of `recording`, `replay`, `screenshot` and `hotkey`. No ABI type crosses into `frontend/webui` |
| `frontend/webui/webui_server.cpp` | deadline-driven poll loop, the cross-thread surface (link, event, stop), 32-connection cap, 10 s header deadline, bootstrap route, gate wiring, SSE upgrade, idle shutdown |
| `frontend/webui/webui_server_events.cpp` | what the server publishes besides the status sample: one non-blocking drain of the events the app's loop handed over, and the `settings` event a revision change means |
| `frontend/webui/webui_transport_win.cpp` | the only winsock user: non-blocking listener on 127.0.0.1 with `SO_EXCLUSIVEADDRUSE`, ephemeral port, the wake socket, read/write/accept interest per poll |
| `frontend/webui/webui_router.cpp` | `/api/v1/session`, `status`, `target`, `prefs`, `commands/*`, the six settings paths, the index document and asset lookup |
| `frontend/webui/webui_ini_names.{h,cpp}` | the INI-name rules the settings routes and the Games page share: `NamesEqual`/`NameStartsWith`/`ContainsName` (the loader's trimmed, case-insensitive ordinal comparison, written out because a frontend unit includes no `common/` header), `IsWritableName`/`IsWritableValue`, and the profile name a page makes out of typed text - `ProfileNameFromText` keeps only the bytes a section header can hold, collapses blanks, trims and cuts to `kMaxProfileNameBytes` = 248 without ending half a UTF-8 sequence, and `UniqueProfileName` appends ` 2`, ` 3`, ... to the first number no existing name equals. Pure; `tests/test_webui_ini_names.cpp` pins every rule |
| `frontend/webui/webui_settings_routes.cpp` | the six settings routes of `webui_settings_api.h` (schema, snapshot, draft, apply, import preview, paths), every address checked against the rules of `webui_ini_names`, tested without a socket |
| `frontend/webui/webui_overlay_routes.cpp` | the one overlay route of `webui_overlay_api.h`: `GET /api/v1/overlay/preview?sample=N` answers the runtime's straight-alpha BGRA canvas with `X-CE-Width`/`X-CE-Height`, repacked to `width * 4` rows so a page never sees a stride. It is the one route that is not a snapshot: it rasterizes the overlay on the loop thread, one font atlas and one canvas per request. `width`/`height` default to 1280x720 and are accepted up to 4096 per edge, so the largest legal request - `?sample=0&width=4096&height=4096` - holds three 64 MiB allocations at once: the renderer's own canvas, the facade's pixel buffer and the route's repacked body. The Overlay page's pane asks for 960x540 (about 2 MiB) and coalesces to one request per 120 ms. The draft travels in the query string, so the 8 KiB request line bounds it and the route needs no limit of its own |
| `frontend/webui/webui_camera_routes.cpp` | the one camera route of `webui_camera_api.h`: `GET /api/v1/camera/preview?device=<name|id>[&width][&height]` answers one frame of the camera the Face camera tab names, as the same straight-alpha BGRA body, the same `width * 4` repacked rows and the same `X-CE-Width`/`X-CE-Height` headers as the overlay route, with one status per C API answer: 404 for a camera that is not connected, 409 while a recording or the replay buffer owns it, 503 when the runtime has no camera preview at all, and 400 for an edge outside the contract or a device longer than the ABI's 255-byte id. The device is optional: an absent, empty or `default` one (`default` is the row's schema default) is the camera the settings name and reaches the ABI as `""`, so a fresh install asks for its configured camera and no camera list is read for it; any other text is resolved against `ce_enumerate_cameras` - the row's Windows friendly name or its symbolic id, matched case-insensitively, exactly as `mediaengine/video/face_camera_capture.cpp` matches both for a recording - and the `id` of the row it matches is what `ce_camera_preview_frame` receives. Text that matches no row travels on as an id, so the runtime answers it and the 404 sentence ("No camera with that name is connected") is true of a text nothing answered to. `width`/`height` are what the page would like (defaults 1280x720, 16..4096): the ABI takes no size, so the answer's headers are the size the pane must use. Nothing persists: no settings edit is opened for a frame |
| `frontend/webui/webui_runtime_facade_capi.cpp` | the production facade: status and target readings as optionals, the settings documents and the apply answer, the overlay preview - which opens the page's draft as an open C API edit (`ce_settings_begin`/`ce_settings_set`), passes it to `ce_overlay_render_preview`, sizes the buffer from that call's NULL-buffer answer and discards the edit, so a preview never writes a setting - and the camera frame, the same two-call buffer query over `ce_camera_preview_frame`, whose answer is checked against the capacity it filled before it becomes a picture. Behind the frame sits the `ce_enumerate_cameras` read (the same two-call count-then-fill contract) that the route resolves the Camera row's text against. It links into `unit_tests.exe` so the apply answer, the preview and the camera's state mapping are tested over a ready runtime |
| `frontend/webui/webui_layout.cpp` | the settings layout loader: bounded JSON through `webui_json`, a refused unknown widget or duplicate key, and a bundle asset found by its content-hashed stem |
| `frontend/webui/assets/layout/settings_layout.json` | pages, tabs, cards and rows: every schema key placed once or listed in `hidden` with a reason |
| `frontend/webui/assets/js/store.js`, `rows.js`, `row_binding.js`, `settings_view.js`, `apply_bar.js`, `palette.js` | the editor: per-scope drafts, the ten widgets, one live row binding (value, inheritance, diagnostics, `depends_on`), the scope switcher, the apply bar with its conflict banner, and the command palette |
| `frontend/webui/assets/js/wizard.js` | the first-run wizard (slice 1C, item 8): the recordings folder and the encoder as the Recording page's own rows, the hotkeys as a read-only overview, the platform offers as state plus the settings file, and the marker it writes through the draft.
| `frontend/webui/assets/js/card_sources.js`, `overlay_preview.js`, `camera_preview.js`, `enhancements_views.js` | the card sources a layout may name besides `prefs`/`file`/`backup`: the overlay pane, the camera pane, the view sources and the backwards-compatible aliases.
| `common/config/config_schema*.{h,cpp}` | one semantic description of every key the loader reads (type, default, bounds, values, aliases, depends_on, flags), rendered for `ce_settings_describe` |
| `runtime/core/engine_telemetry.cpp` | the API 2.3 readings: elapsed time, frame counters, replay fill, output free space and the hooked target, sampled on the engine thread and published under one lock |
| `assets/icon/*`, `frontend/tray/tray_icon_state.h` | the icon source, the standard-library generator that writes the four multi-size ICO files, and the state selection the tray and its test share |
| `frontend/webui/webui_asset_bundle.cpp`, `webui_assets_rcdata.cpp` | bundle format and the RCDATA reader |
| `frontend/webui/webui_prefs.cpp`, `webui_prefs_file.cpp` | the three view preferences and their atomic file write |
| `frontend/webui/webui_health.cpp` | the Home page's "Setup health" rows from the helpers and `ce_setup_get_status` |
| `tests/test_webui_fixture_server.cpp`, `tools/tests/test_webui_e2e.py` | the browser fixture (`CE_WEBUI_FIXTURE=1`) and the CDP browser test |
| `frontend/webui/webui_controller.cpp` | the frontend's entry point: start on demand, open the page, offer a runtime event to it, stop |
| `frontend/webui/webui_agent_session.{h,cpp}` | the one desktop-user agent a session owns: a start-once rule over an injected factory, the roots resolved through an injected source, the session-end link drop, and the sentence a refused start answers |
| `frontend/agent/agent_protocol.{h,cpp}` | the agent's frame codec and op table: length prefix, request id, op, status, bounded fields and UTF-8 strings, 4 MiB cap, per-op string bounds, one implementation for both ends |
| `frontend/agent/agent_server.{h,cpp}` | the agent side: the hello handshake, the serving loop over an injected channel, the dispatcher (`AgentService`), and the parent-exit rule |
| `frontend/agent/agent_host.{h,cpp}` | the tray side: pipe creation and its DACL, the kill-on-close job and spawn, the admission decision, the restart window and the request/response call |
| `frontend/agent/agent_link.h` | the seam the routes will use, with `NoAgentLink` (the agent is not running) and the `FakeAgent` for route tests |
| `frontend/agent/agent_main.cpp` | `RunWebUiAgent()`: the `--ce-webui-agent` process, its argument checks and its overlapped pipe channel |
| `frontend/webui/assets/**` | `index.html`, `styles/*.css`, `js/*.js`, icons |
| `tools/build/pack_webui_assets.py` | content-hashed bundle writer (`--write`, `--check`) |
| `tools/tests/test_webui_assets.py` | asset lint, registered as a Python self-test: forbidden APIs, no external origin, every reference resolving inside the bundle, and every computed attribute name guarded |
| `tests/fuzz/fuzz_webui_json.cpp`, `tests/fuzz/fuzz_webui_http.cpp` | the two fuzz harnesses the slice promised, with corpora in `tests/fuzz/corpus/webui_json` and `webui_http` and their frontend units in `FUZZ_TARGET_EXTRA_SOURCES` |
| `frontend/app/log_change_gate.h` | log-on-change with counted repeats and an optional heartbeat, `ce::log_meter::ChangeGate`'s contract keyed by line (the frontend cannot include `common/`); used for gate rejections and prefs failures |
| `frontend/app/runtime_notice.{h,cpp}` | the one wording of a saved/failed replay and a recovered recording for the tray balloon and the log line; an open page words its own toast from the `replay`/`recording` event it receives |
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
7. **No capture impact.** Server threads run below normal priority, SSE status is coalesced to 4 Hz, and every
   route but two is a snapshot read or a non-blocking command. The first exception is `GET
   /api/v1/overlay/preview`, which rasterizes the overlay on the loop thread: it is a read (nothing is written,
   no encoder or hook is touched) but it is work, so it costs one font atlas and one canvas-sized raster per
   request and delays other requests that arrive meanwhile. Its bounds are the route's own: at most 4096 pixels
   per edge, which is a 64 MiB buffer in the adapter and a 64 MiB body on the way out; the pane asks for 960x540
   and coalesces changes to one request per 120 ms. The second is `GET /api/v1/camera/preview`, the same kind of
   read of a different resource, with a cost the ABI adds to it: a camera is a single-client device, so the route
   asks the runtime for a frame and answers 409 instead of opening a second client while a recording or the replay
   buffer owns it. Per request that is a device open and one frame, plus one `ce_enumerate_cameras` read when the
   request names a camera (a name is resolved to the id the ABI takes, and the configured camera is asked for
   without a list), bounded by the same 4096-pixel edge on the request and on the answer: the request's edges are
   refused above it, and so is a frame a device reports wider or taller than it, before the adapter allocates
   anything - so the 64 MiB figure is a ceiling this build enforces rather than one it hopes the hardware meets;
   the pane asks 640x360 and makes one request per settled Camera row or Refresh press,
   never on a timer.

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
upgrades to `text/event-stream`. `js/sse_worker.js` multiplexes one `EventSource` per tab group through
a `SharedWorker` with a `BroadcastChannel` fallback. A ping (`: ping`) keeps a quiet stream alive every 15 s
(counted from the stream's start) and its failure drops the client. A page that stops reading may leave 256 KiB
queued; past that the hub drops it and the server closes its socket, so the page's `EventSource` reconnects. Before
2026-12-04 the socket stayed open, and a page that resumed reading got the backlog and then silence (a frozen page).

The eight events of plan 5.6, and the payload of each, are `frontend/webui/webui_events.h`'s contract; the page
(`js/api.js` lists the names, `js/boot.js` reads the payloads) is the other side of it:

| Event | Payload and publisher |
| --- | --- |
| `status` | the `GET /api/v1/status` document, sampled on a 250 ms grid while a stream is open and sent to a client only when it differs from the one that client has |
| `settings` | `{"revision":N}`. The server compares the revision the status snapshot carries against the last one it announced, so a change costs no runtime call and cannot disagree with the document beside it. The first sample of a session only records where the store starts |
| `recording` | `{"phase":"started\|stopped","state":..,"mode":..,"recordingId":N,"file":"","message":""}` for a state change, and `{"phase":"finalized\|recovered\|failed","recordingId":N,"file":"..","message":".."}` for a file. `state` and `mode` are the status document's own names |
| `replay` | `{"ok":bool,"recordingId":N,"file":"clip.mp4","message":".."}` - a saved or failed replay clip |
| `screenshot` | `{"ok":bool,"file":"shot.png","count":N,"message":".."}` - a taken or failed screenshot, `count` being the files one capture wrote |
| `hotkey` | `{"combo":"CTRL+SHIFT+F10"}` - the runtime's config text for the captured chord, `""` when the capture was canceled or timed out. The page holds it (`ce.shell.hotkey()`) for the capture unit; no row shows it yet |
| `toast` | `{"text":"..","kind":"info\|error"}` - a sentence for the page. **Nothing in the product publishes one today**: the controller's own `PublishToast` had no caller and was removed, and the tray's saved/failed replay and repaired recording travel as `replay` and `recording`, which the page words itself, so one fact is one notification. The name stays in `webui_events.h` and in the page's list because the browser fixture (`toast <text>` in `tests/test_webui_fixture_server.cpp`) and `tests/test_webui_server.cpp` publish through `WebUiServer::PublishEvent`, which is what keeps the channel covered |
| `agent` | reserved, and no publisher: `AgentHost` exposes `running()` and the error of a refused `Start`, not a state a page could show, and no route asks the seam yet. The name is in `webui_events.h` and in the page's list so the two cannot drift; nothing sends it |

`recording`, `replay`, `screenshot` and `hotkey` come from the runtime's events. The C API's event queue has one
consumer - the app's event loop, `frontend/app/frontend_main.cpp` - so that loop offers every event it takes to
`WebUiController::PublishRuntimeEvent`, which keeps the ones a page acts on as plain data
(`webui_runtime_facade_capi.h`, `FromRuntimeEvent`) and queues them on the facade. The server drains that queue at the
start of each tick (`WebUiServer::DeliverRuntimeEvents`) and publishes one frame per event: it never waits for one, and
it drains the queue with no page connected too, so a screenshot taken while nothing was open does not toast minutes
later at the next page. The queue is bounded (128 events, oldest dropped); the state a dropped notice carried is in the
status frame.

That translation is pinned over a bare `ce_event_t` and not only over a hand-built `RuntimeEvent`:
`tests/test_webui_events.cpp`'s "the ABI adapter" rows assert, per ABI code, the kind, the union member read and the
leaf name the page is told, so a whole-path `file` or a field taken from the wrong member fails there - the other
payload rows build their own plain-data event and cannot see this step.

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
`IssueBootstrapToken` takes, so a link is either issued first (and keeps the session) or refused; a click whose token
was refused is answered, and the next click is what `Stop()`s the finished session and starts a new one
(`WebUiController::EnsureStarted`). `OpenPage` itself does not retry: a second round inside one click would stop the
session it had just lost and build a second host and a second agent for one page. The session's agent
ends with it in that same close (`WebUiServerConfig::on_session_end`, fired once from `WebUiServer::Shutdown`), so a
page that idles out leaves no agent process behind and the next click starts a fresh one. Before this, a click at the
moment of the idle close opened a link to a dead port. The log line carries uptime, request count and peak clients.

## The desktop-user agent

The agent - its process, the six file operations and their path confinement, the launch operation and the route that asks
it, the installed-game scan and the discovery wire - is documented in `llm-wiki/webui-agent.md`, beside this page: the
agent has grown past what one page can carry, and the sections below are the server, the pages and their settings.

## Diagnostics

| Prefix | Lines |
| --- | --- |
| `[WebUI]` | listen (port), open requested (tray/wake/launch), `idle shutdown` / `listener-failure shutdown` (uptime, requests, peak clients), `prefs read|write failed (<step>, error <Win32>)` once per distinct cause and `prefs ... works again (+N unchanged)` (a missing file is the first run and silent) |
| `[WebUI.Auth]` | token issued/consumed/expired, `no token: this session has closed` (the controller restarts), `rejected: <reason> (N total)` first per reason and then at most once a minute (ChangeGate heartbeat), plus a final line at the close for what no line carried |
| `[WebUI.SSE]` | client connected/disconnected with counts, `dropped a client that stopped reading`, `event queue full: N events dropped in total`, `settings revision <a> -> <b> (announced, <n> connected)` when the status sample showed a revision the pages had not been told about, and while a page is connected `last 60 s: N status frames, M unchanged samples skipped, E events, P pings, D clients dropped; C connected` (the remainder `at close`) |
| `[WebUI.Agent]` | tray side: `started pid <n> on <pipe>`, `refused a connection: <reason> (client pid <n>)`, `the agent exited with code <n> (<name>)`, `restarting the agent failed: <why>`, and per op `<op>/<status>` when a reply is not Ok and `op <op> failed: <why>` when the call itself broke, each folded to one line per op and status and re-logged at most once a minute with `(+N unchanged)` (ChangeGate). The agent's own lines go to the debugger (`[WebUI.Agent]`, `[WebUI.Agent:warn]`, `[WebUI.Agent:error]`) because that process has no runtime log |
| `[WebUI.Discovery]` | `scan: N games from M launchers in T ms (F files, D directories, E entries)`, one line per launcher `steam: found 3, skipped 2 (1 metadata refused, 1 no executable), 12 ms` with `, stopped` on a launcher a bound cut short, and `, stopped: <reason>` on the summary (`stopped`, `time budget`, `file budget`, `directory budget`, `entry budget`), plus `page: N left out (a name or a record the wire cannot carry)` once per derivation a page was built from. The lines carry counts and reasons, never a path, and go through the agent's own log sink |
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
- **A page shows no toast for a screenshot or a replay.** The frame only exists once the app's event loop has offered
  the runtime event to `WebUiController::PublishRuntimeEvent` and the server has drained its queue on a tick: look for
  the event count in the `[WebUI.SSE] last 60 s` line, and for `event queue full: N events dropped in total`, which
  means the requests outran the loop. A name missing from `js/api.js`'s list is never listened for at all, so a page
  that receives nothing while the count grows is one whose list is behind (`tools/tests/test_webui_assets.py` does
  not check that list against the server).
- **The settings editor reloads by itself.** That is the `settings` event: another writer committed a revision this
  page did not write (the settings file, another tab, an API client). The page reloads only when it holds no draft;
  with drafts it keeps them and the apply answers `409` instead of writing over the change it never saw.
- **An open tab says "CaptureEngine closed this page".** Its session probe was refused or not recognised: the tray
  exited or restarted. A tab that stays on "Reconnecting" has a server that still answers `api/v1/session`.
- **A refused launch.** The route no longer has a fixed answer for it. An ordinary tray launches through the runtime
  (`ce_target_launch`), so the refusal is the runtime's; an elevated tray asks the desktop-user agent (invariant 3),
  and the answer is the agent's own sentence - `409` for a refusal, from `not_absolute` to `reparse_point`, with the
  rule name in the agent's `op launch refused: <reason>` debugger line. A `501` naming "The desktop-user agent could
  not be started" is a session whose agent refused to start: grep `[WebUI.Agent] the agent did not start, this session
  has none` for the reason, which the page is showing too. A launch with no command at all is still the route's own
  `400` "Enter a program or a link to launch.".
- **An op says "not implemented in this build".** That is the intended answer for the four user-path ops that still
  have no body (`thumbnail`, `probe_media`, `media_segment`, `discover_games`): the process, the pipe and the protocol
  exist, the body does not. The sentence is the one the op's own row in the table carries (`FindAgentOpSpec`), so it
  names what the missing body would have done and no op shares another's words. The tray logs
  `[WebUI.Agent] <op>/<status>` for a reply that is not Ok - grep `launch/not_implemented_in_this_build` - and the
  agent's own `op <op>: <status>` line goes to the debugger under `[WebUI.Agent]`.
- **A launch fails with a Win32 code.** Read the agent's sentence: `open_failed` with `Win32 2` is a program that is
  not there any more, `Win32 5` behind `create` is the desk user being refused, and `Win32 193` is a file Windows
  cannot run as a program. A launched game that dies when the tray exits would mean the agent's job lost
  `JOB_OBJECT_LIMIT_SILENT_BREAKAWAY_OK` (`AgentJobLimits`).
- **A second double click opens two tabs.** It should not: the tray debounces the wake to one request per 500 ms.
- **The wizard asks again on every start.** Its apply did not reach the settings, and the toast says which answer it
  got (`409` for a revision that moved, the `422` diagnostics, `503` for a runtime without a settings store). Closing the
  dialog writes nothing by design, so a `[UI] first_run_done` that is absent from `config.ini` is the same symptom by
  hand; `first_run_done` is also one of the layout's `hidden` keys, so no row can set it either.
- **A second double click starts a second runtime.** The wake is a posted message; `[WebUI] the running instance
  did not answer the wake` means the message was filtered (UIPI on an elevated tray) or the window class was not
  found.
- **The camera pane says "This version cannot show a camera picture yet."** That is the runtime's answer for every
  device: `ce_camera_preview_frame` (`runtime/api/runtime_preview.cpp`) validates its arguments and answers
  `CE_E_UNSUPPORTED` until the device unit behind it lands. The route turns that into 503 with the
  `camera_unsupported` code and the pane shows the sentence, so nothing in the page is broken. The other two answers
  have their own words: "A recording is using the camera" (409) while a recording or the replay buffer holds the
  device, and "No camera with that name is connected" (404) for a Camera row whose name or id matches no camera in
  the runtime's list.

## The settings pages (slice 1B, page half)

Home and the five settings pages work; Games, Library and Benchmarks keep an honest empty state and, where their
settings live in the settings file, an "Open settings file" button (`config/open`, the tray's "Open config" through
`OpenForDesktopUser`).

No page shows a profile property today: the scope selector names the profiles the snapshot reports, and every row a
page edits is an overridable key. A profile's own keys (`process`, `window_title`, `window_match`, `launch`) therefore
reach a person through the settings file until the Games page exists; the snapshot already carries them, `launch` as
each profile's command line (`profiles[].launch`), so that page needs no new endpoint. The profile that "Add game"
creates is named by `ini_names::UniqueProfileName` (`frontend/webui/webui_ini_names.h`): what a person typed is
filtered to the bytes a section header can hold, its blanks collapse and trim, and the first number no existing
profile name equals is appended. The section itself needs no new store capability - one commit appends
`[Profile.<name>]` with its `process` and `launch` keys and leaves every other byte of the file as it was
(`tests/test_settings_store.cpp`, `CommitCreatesAMissingProfileSectionAndItsKeysReadBack`).

- `frontend/webui/assets/layout/settings_layout.json` is the placement half of the settings UI: pages -> tabs ->
  cards -> rows, plus a `hidden` array naming the keys the pages deliberately do not show and why. A row carries the
  key, `basic`/`expert` tier, one of ten widgets, its own words, the friendly text of every enum value and the unit a
  number shows. `common/config/config_schema.h` stays the meaning half; a page tweak never touches C++.
- `frontend/webui/webui_layout.{h,cpp}` parses and validates that document with `webui_json` (strict: an unknown
  member, an unimplemented widget, a key placed twice or a card without rows is refused with its JSON path) and
  exposes `pages()`, `FindRow`, `FindHidden` to the route layer. `LoadSettingsLayout` matches the asset by the
  name's stem because the bundle content-hashes it.
- The editor is `js/store.js` (layout, schema, snapshot, one draft per scope, base revision, deferred live preview,
  diagnostics), `js/rows.js` (the ten widgets), `js/row_binding.js` (one live row: the value, what it inherits, what is
  unsaved, what the runtime refused, and whether `depends_on` applies), `js/settings_view.js` (pages, section tabs,
  scope switcher, expert disclosures with a changed count, and the two-column layout a tab with a pane gets),
  `js/apply_bar.js` (sticky bar, Ctrl+S, review popover, the 409 banner that asks to reload or keep the edits)
  and `js/palette.js` (Ctrl+K over pages, actions and the open page's rows).
- A card may name a `source` instead of rows. `prefs`, `file` and `backup` are the shell's own; `overlay_preview`
  names no row either and is rendered in its own sticky column beside the cards, which is what keeps the Overlay
  page's picture in view while a row is edited; `dlss_matrix` and `third_party_list` name the rows they present and
  lay them out as a grid and as an ordered list. The registry is `js/card_sources.js`, and `webui_layout.cpp`
  (`IsPageSource`) refuses a source the page does not build, so a layout cannot name a card nothing renders.
- The preview pane asks `GET /api/v1/overlay/preview` once per settled change (120 ms), carries the scope's pending
  `[Overlay]` values as an encoded `draft` object so a change is visible before Apply, sizes its canvas from the
  answer's headers, swaps BGRA into the RGBA order `putImageData` takes, and drops an answer a newer request has
  replaced. It never disables a row: the picture is a read beside the editor, not a step in it. The wire carries
  text and has no removal channel, so a key the user reset travels as the schema's default text when the schema
  describes the key and is left out of the draft otherwise. Two cases therefore show the saved settings rather than
  the draft: a key the schema does not describe, and a value the store refuses. A reset in a profile scope previews
  the schema default rather than the global value.
- The Face camera tab carries the camera frame in a second pane (`js/camera_preview.js` over `webui_camera_api.h`), in
  the same sticky column beside the Camera card and the placement card, which keeps both card groups where they were.
  The device is the `FaceCamera.device` value of the scope on screen, sent back as the row's text and shown above the
  canvas; the pane asks the route when that value changes (one request per settled change, 120 ms, at most one in
  flight) or when Refresh is pressed, and never on a timer. The answer's two headers size the canvas - a camera's
  frame is the device's size, not the 640x360 the pane asked for - and its BGRA bytes are swapped into `putImageData`.
  The route speaks that row's vocabulary rather than the C API's: an absent, empty or `default` device (`default` is the
  row's schema default, matched case-insensitively the way `mediaengine/video/face_camera_capture.cpp` matches it) is
  the camera the settings name and reaches the ABI as `""`, so a fresh install asks for its configured camera; any
  other text is resolved against `ce_enumerate_cameras`, and both of the row's spellings reach the camera they name -
  the Windows friendly name the row's help invites and the symbolic id, matched case-insensitively as the capture path
  matches both - because the `id` of the row that matches is what the frame call receives. A text no row matches
  travels on as an id, so it is the runtime's own 404 that answers it, with the sentence "No camera with that name is
  connected, so choose another camera." The label above the picture uses the row's own words: a row holding `default`
  reads `Camera: Automatic` (the row's help word for that camera) and any other device reads `Camera: <value>`. Every
  refusal is one sentence in the same muted line, one machine code each: a recording or the replay buffer that owns the
  camera (409 `camera_busy`), a camera that is not connected (404 `unknown_device`), a runtime without the preview (503
  `camera_unsupported`) and a runtime that answered nothing for another reason (503 `unavailable`, in the runtime's own
  words). An empty Camera row asks for nothing - the pane's own choice, because the row that means the configured
  camera is the one that says `default` - and it says `No camera named yet` rather than labelling a picture it never
  asked for. A tab with no camera at all is the 404 sentence. No row is ever disabled for a frame.
- The backup card is `js/backup.js` (the card: format and secrets controls, the drop box, the preview list) over
  `js/backup_documents.js` (the documents: the JSON and INI writers, Blob and clipboard delivery, the JSON-to-INI
  conversion, the profile-section check). The layout names it with `"source": "backup"`, one of the page-built
  sources in `js/card_sources.js`. Export runs in the page from the snapshot, so no request carries a value out, and a key
  the schema flags `secret` stays out of either format unless the switch is turned on - the switch reads that flag
  from `GET /api/v1/settings/schema`, is off at every page load and names what it would write.
- Import is preview first: the document goes to `import_preview` as INI (a pasted JSON document is converted in the
  page, because the runtime has no JSON parser), the card lists every changing key in its row's words with every
  diagnostic, and only a confirmation writes - through the editor's own apply, naming the revision the preview
  answered, so a settings change that landed in between arrives as the ordinary 409 question. A document carrying a
  `[Profile.*]` section is refused before the request, because an apply names one profile and those values would land
  in the global settings.
- `tools/build/pack_webui_assets.py` rewrites `.json` references as well as `.js`/`.css`/`.svg`/`.png`/`.ico`:
  content-hashed names are the bundle's only names, and the layout is a document the page fetches.
- `tests/test_webui_overlay_routes.cpp` pins the preview route over the fake facade: the answer's geometry headers and
  packed rows, the sample, the canvas and the draft it forwards, the refusals (unknown sample, edge out of range,
  malformed draft, non-GET), and the path the pane and the wire header agree on.
- `tests/test_webui_camera_routes.cpp` pins the camera route the same way: the repacked frame and the size in its
  headers, both edges it forwards (and the route's defaults), the row's device vocabulary (absent, empty and
  `default`/`Default` all reach the runtime as `""` without reading the camera list, and a name over 255 bytes is the
  one device refusal, whose sentence names the bound), the two spellings resolved to one id (a `ce_enumerate_cameras`
  row is matched by its friendly name or by its id, case-insensitively, and the row's id is what the frame call
  receives; a text no row matches travels on and becomes the runtime's own 404; the list is read once per named device),
  the decoder's two cases through the server's own parser (`%00` is the parser's 400 before any route runs, and another
  control byte decodes and has its pair dropped, so the request arrives as the configured camera), the canvas bounds,
  the three C API answers with their own statuses, machine codes and sentences (busy, unknown device, no preview) plus
  the generic `unavailable` that a refusing runtime with no state behind it gets, a frame whose rows do not fit its
  buffer, a write method, HEAD reading the frame with the serializer dropping its length and body, the router wiring,
  and the pane that asks the declared path, builds a canvas and labels a `default` row with the row's own word.
  `tests/test_cengine_api_settings.cpp` covers the production adapter over a ready runtime: there `RenderCameraPreview`
  answers `PreviewRefusal::Unsupported`, which is what `ce_camera_preview_frame` reports while its device unit is
  missing, and it reaches no setting on the way.
- `tests/test_webui_settings_layout.cpp` holds the two halves together: every schema key placed once or hidden,
  no unknown key (a placed key must be known to the schema or written by `captureengine/config.ini.template`), every
  enum value worded, every widget implemented by `js/rows.js`, every `depends_on` key placed. A placed key must be
  known to the schema or written by `captureengine/config.ini.template`, and a commented example counts only where it
  is plain INI, so prose about a word cannot become a key. With the schema registry filled, both directions run. It also
  pins the two panes as layout cards: the Overlay page's `overlay_preview` and the Face camera tab's `camera_preview`
  name no row, and the tab that carries a pane keeps every card it had.

## The first-run wizard (slice 1C, item 8)

`js/wizard.js` is a page module, not a layout page and not a card source: it opens a modal `<dialog>` over whatever page
the shell has already mounted, and only while the snapshot's `[UI] first_run_done` is absent or holds none of the loader's
true spellings (`shouldShow`; `js/boot.js` asks it once, after the first page and the event stream are up). It also asks
for the store's own load failure: `ready` is true even when the settings could not be read, so the marker there is
unknown rather than absent - `""` with no schema and no snapshot, a schema default nobody read otherwise. That is the
page of a session that has closed, and reloading it after CaptureEngine went away would otherwise put "Set up
CaptureEngine" over the closed-page state, where Done can only fail. With a load failure no dialog opens, the store's
sentence stays where the settings belong (`settings_view.js`), and the next start that can read the settings asks. Its
four steps are the plan's, in the plan's order:

- **the recordings folder**, as the `path` row of the Recording page: the same widget, the same draft and therefore the
  same validation, because a folder window is the desktop-user agent's `pick_folder` and the route that would ask it does
  not exist. The step says in words that the path is typed.
- **the encoder**, offering the schema's values with the friendly words of the layout's `Video.encoder` row and showing
  the value the settings already hold - Automatic unless a person chose otherwise - with one sentence on what Automatic
  picks and why.
- **the seven `[Hotkeys]` combinations**, read from the snapshot, named with the layout's own labels and written through
  `ce.rows.describeHotkey` (`CTRL+5` reads "Ctrl + 5"), and read-only: capturing a chord is
  `runtime/desktop/hotkey_input_hook.*` plus `CE_EVENT_HOTKEY_CAPTURED`, a unit of its own. The step says the keys work
  while CaptureEngine runs and names no window, because that is what the runtime does: they are registered with the
  system (`RegisterHotKey(NULL, ...)`) and the low-level keyboard hook exists precisely so a foreground game that
  suppresses application hotkeys cannot swallow them (`hotkey_input_hook.h`). A first-run user must not read that a
  running game has to be in front.
- **the elevation service and the PawnIO sensor driver**, each with what it does and the state `GET api/v1/status`
  reports for it (`elevation_service` and `sensor_driver` in the health list, so an item the list does not carry is "Not
  installed"). Neither can be set up from the page, and there is no setup route: the step says both are handled from the
  tray menu (`frontend/tray/tray.cpp`) and offers the existing `config/open` command for the rest.

Done and Skip are one write: `ce.store.set('UI.first_run_done', 'true')` on the global scope followed by
`ce.store.apply` - the editor's own draft and apply, no new route and no second write surface. Both close the dialog even
when that apply failed, and a failure is a toast carrying the runtime's own diagnostics (a `409` names the revision that
moved, a `422` its sentences). A refusal also takes the marker back out of the draft, because nothing was written: the
key is put back the way the store itself resets a row (`reset` for a settings file that never held it, which adds no
removal, and the stored text through `set` for one that did). Without that, a leftover would print the INI address in the
apply bar's review - the layout places no row for the key, so the popover names the key - and `anyDirty` would stay true,
so `js/boot.js` would stop reloading a settings page when another tab saved until the person discarded. A person's own
unapplied edits to other rows stay in the draft, since the same apply carried them.

The `<dialog>` element owns Escape and the focus trap, so a person who closes the window writes nothing and the next
start asks again - which is the whole reason the marker is a stored setting rather than a session flag. Nothing was
added to `settings_layout.json`: `UI.first_run_done` stays one of its `hidden` keys, because a row for it would ask a
person to set a marker by hand. The styles are the `.wizard` block of `styles/views.css`, and `index.html` loads the
module before `js/boot.js`.

`tests/test_webui_fixture_server.cpp` seeds the marker as written so no other browser step meets the wizard, its
`firstrun on|off` command takes the line out again (a first run has no marker line at all, so the page reads the schema
default), and the fixture's `ApplySettings` records it - which is what lets `tools/tests/test_webui_e2e.py` tell "Done
wrote the key" from "the dialog was only closed". Two further commands put the page in states a live install cannot be
asked for on demand: `refuse on|off` answers every apply with one diagnostic, and `settings on|off` answers no settings
route at all. The browser steps use them for the two corrections above: a refused Done or Skip leaves no unsaved change,
names no settings-file key in the review, and still tells the person why; and a marker nobody could read opens nothing.

## Not implemented yet (handoff, 2026-12-06)

Slices 1A, 1B and 1D exist: Home, the Recording, Audio, Overlay, Enhancements and Settings pages as real editors over the
runtime's schema, the overlay core moved out of `hook/`, and its preview served by `GET /api/v1/overlay/preview` and
painted beside the rows from the values a user has edited but not applied.

1C is the desktop-user agent. Nine of its ops have bodies: `open_for_read` (the tray duplicates the handle, so the read is
the desk user's), `list_folder`, `rename`, `recycle`, `reveal` and `pick_folder` - admitted against the roots the tray
passes on the launch line, each refusal one sentence - plus `launch` (admitted by shape, see "The launch operation"),
`discover_games` and `find_game_executable`. `thumbnail`, `probe_media` and `media_segment` still answer
`not_implemented_in_this_build`. The agent starts with the first page session and ends with it ("When the tray starts
it"), so an elevated tray performs a launch end to end; no route asks the two discovery bodies yet.

One route asks the seam: `POST /api/v1/commands/target/launch`, through `webui_launch.{h,cpp}`, with the resolved
profile command and the tray's own integrity deciding whether the runtime or the agent performs it. The tray starts the
agent now - `webui_agent_session.{h,cpp}` over `AgentHost`, with the roots from `ce_settings_get_resolved_paths`,
started with the first page session and stopped with it (plan section 8, "Start" and "Lifetime"; see "When the tray starts
it" above) - so an elevated launch reaches a real agent end to end, and a session whose start refused answers `501` with
that reason instead of the seam's "not running".

Game discovery is built and tested inside the agent - the launcher sources, the ranking, the marker table and the bounded
walk (512 files, 1024 directories, 32768 entries, depth 3, 5000 ms) - and the two ops that hand it out. Nothing in the tray
calls them yet: `discover_games` and `find_game_executable` have their bodies and an agent to run them, but no route asks
either, and the Games page and Add game are still missing.

Item 8's Recording half is the Face camera pane: `GET /api/v1/camera/preview` reads one frame of the camera the
`FaceCamera.device` row names, and `RenderCameraPreview` is its adapter. Every device answers `CE_E_UNSUPPORTED` today,
because the unit behind `ce_camera_preview_frame` has not landed, so the pane shows "This version cannot show a camera
picture yet." under the code `camera_unsupported`; the busy and not-found arms are pinned over the fake facade, and the
real state in `tests/test_cengine_api_settings.cpp`. Also not started: 2 (Library) and 3 (Benchmarks); the tray icons are
done.

Open inside 1B: the browser end-to-end steps. They run: `tools/tests/test_webui_e2e.py` drives a Chromium-family browser
over CDP against the fixture server in `unit_tests.exe`, so a failing step fails the gate. Inside a nested sandbox, where
Chromium's GPU process is killed and the browser aborts before its DevTools port appears, `CE_WEBUI_BROWSER_NO_SANDBOX=1`
starts it without its own sandbox - safe because the page under test is our own loopback document - and the build's
self-test registration sets that variable when `RR_SANDBOXED=1`. Sixteen steps pass. `llm-wiki/configuration.md` is
written. What the editor does not offer yet: a `path` row is a text field, because a folder picker belongs in the
desktop-user agent (invariant 3) and `pick_folder` has no route; 21 schema keys sit in the layout's `hidden` array with a
reason each and work from the settings file.

Item 8 landed as `runtime/core/engine_telemetry.cpp` plus `runtime/api/runtime_target.cpp`; `recording_bytes`,
`recording_bitrate_kbps` and `benchmark_active` stay 0 because nothing publishes them. Item 9 reports the live target.

Not built on purpose: the worker threads for blocking runtime calls (a facade call is a snapshot or an admission, so
routes run on the loop thread; the overlay preview is the one call doing real work there, see invariant 7), gzip in the
bundle, HTTP keep-alive, a build step that regenerates the bundle, and the `FILE_SIZE_*` ratchet for assets.

## Slice 1A against the plan (audit 2026-12-04)

Items 1-7 and 10 were built as the plan asks - design tokens, breakpoints, focus ring, reduced motion and the ASCII-only
icon rule match section 9 - and the audit fixed the one that had drifted: the change gate existed without a test or a user
and lost its folded count on a change. Item 8's readings and item 9's target route landed as
`runtime/core/engine_telemetry.cpp` and `runtime/api/runtime_target.cpp`; item 10's Home reads setup health from the
helpers plus `ce_setup_get_status`; item 11 was built there too (the fixture in `unit_tests.exe` and the CDP browser
test); item 12's docs were written after the fact; and section 11's logging was completed by the same audit.
