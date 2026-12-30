# Web UI (loopback page)

Status: complete through Slices 1A–1D, 2 and 3 of the web UI plan (kept outside the repository); the sections below
describe what exists in the tree. Last verified: 2026-12-13 (Games profile editing, Find games notice, dot-decimal steppers, UE5 sharpen/gamma, technical terms, DLL picker, hotkey clear, color swatches) against the sources named here.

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

The agent row exists (see "The desktop-user agent" below): the process, the frame codec, the pipe, the lifetime rules,
the dispatcher and thirteen op bodies are in the tree, and every op it advertises answers: `discover_games`,
`find_game_executable`, `pick_folder` and `launch` are what the Games page asks for; `list_folder` and `open_for_read`
are what the Benchmarks page asks for; and every op the Library page needs has a route of its own: `media_segment` and
`open_for_read` are what its two serve paths ask for, `thumbnail` its picture route, `list_folder` its listing,
`probe_media` its facts, and `rename`, `recycle`, `reveal` and `open_external` the four actions a tile offers
(`webui_library_routes.{h,cpp}`, `webui_library_actions.cpp`). The only file the UI touches without the agent is
`%LOCALAPPDATA%\CaptureEngine\webui_prefs.json`, written by the server process itself for a user-facing view preference,
which is not a user-path action in the sense of invariant 4.

## Sources

| Path | Owns |
| --- | --- |
| `frontend/webui/webui_http_parse.cpp`, `webui_http_response.cpp` | single-request HTTP/1.1 parser (incremental, one request per connection, no `Transfer-Encoding`, no obs-fold, no absolute-form target), security headers, serializer, reason phrases, asset content types |
| `frontend/webui/webui_json_read.cpp`, `webui_json_write.cpp` | bounded JSON reader (depth, value, string and byte caps, duplicate-key and UTF-8 rejection) and an append-only writer that latches `ok() == false` on misuse; `RawJson` scales byte/value/string validation caps to the caller's validated payload size so the full runtime schema document serializes cleanly while preserving depth, UTF-8 and syntax checks |
| `frontend/webui/webui_auth.cpp` | per-launch secrets, single-use bootstrap tokens (300 s, four pending), constant-time compare, cookie build/parse |
| `frontend/webui/webui_request_gate.cpp` | socket-free Host / Origin / cookie / CSRF decision with one stable reason per path |
| `frontend/webui/webui_idle.cpp` | PendingAuth → Active → IdleCountdown → Closed over an injected clock |
| `frontend/webui/webui_sse.cpp` | status coalescing to 4 Hz, unchanged documents not resent, 15 s ping, drop on a failed send |
| `frontend/webui/webui_events.{h,cpp}` | the page's event set (plan 5.6): the eight names and the payload of each as one documented contract, the plain-data `RuntimeEvent` the app's loop hands over, and the JSON of `recording`, `replay`, `screenshot` and `hotkey`. No ABI type crosses into `frontend/webui` |
| `frontend/webui/webui_server.cpp`, `webui_worker_pool.{h,cpp}` | deadline-driven poll loop, cross-thread surface (link, event, stop), 32-connection cap, 10 s header deadline, bootstrap route, gate wiring, SSE upgrade, idle shutdown, and a bounded below-normal-priority worker pool (`worker_threads = 2`) that runs slow/blocking routes off the poll loop and wakes the transport on completion |
| `frontend/webui/webui_server_events.cpp` | what the server publishes besides the status sample: one non-blocking drain of the events the app's loop handed over, and the `settings` event a revision change means |
| `frontend/webui/webui_transport_win.cpp` | the only winsock user: non-blocking listener on 127.0.0.1 with `SO_EXCLUSIVEADDRUSE`, ephemeral port, the wake socket, read/write/accept interest per poll |
| `frontend/webui/webui_router.cpp` | `/api/v1/session`, `status`, `target`, `devices`, `prefs`, `commands/*`, the seven settings paths, the index document and asset lookup |
| `frontend/webui/webui_ini_names.{h,cpp}` | the INI-name rules the settings routes and the Games page share: `NamesEqual`/`NameStartsWith`/`ContainsName` (the loader's trimmed, case-insensitive ordinal comparison, written out because a frontend unit includes no `common/` header), `IsWritableName`/`IsWritableValue`, and the profile name a page makes out of typed text - `ProfileNameFromText` keeps only the bytes a section header can hold, collapses blanks, trims and cuts to `kMaxProfileNameBytes` = 248 without ending half a UTF-8 sequence, and `UniqueProfileName` appends ` 2`, ` 3`, ... to the first number no existing name equals. Pure; `tests/test_webui_ini_names.cpp` pins every rule |
| `frontend/webui/webui_settings_routes.cpp` | the seven settings routes of `webui_settings_api.h` (schema, snapshot, draft, apply, import preview, paths, `pick_folder`), every address checked against `webui_ini_names`, with `[WebUI.Settings]` logging and socket-free tests |
| `frontend/webui/webui_games_api.h` | the Games page's wire contract: `GET api/v1/games`, `POST .../rescan`, `POST .../choose`, `POST .../add` (with optional `match_path`), `POST .../add_many`, `POST .../capture`, `POST .../edit` and `POST .../remove`, the document each answers and one status per agent answer |
| `frontend/webui/webui_games_routes.{h,cpp}`, `webui_games_add.cpp`, `webui_games_internal.h` | the Games routes over the facade and the session's `AgentLink` (listing, rescan, program choice, profile add, capture switch and profile removal) |
| `frontend/webui/webui_media_api.h` | the Library page's wire contract: `GET api/v1/library/media?path=` (one bounded byte range of a native MP4/MOV, always a 206) and `GET api/v1/library/segment?path=&start=&end=&index=&count=` (one fragment the agent's `media_segment` wrote), the `Range` grammar accepted, the six statuses each address answers and the bounds (`kMaxRangeBytes` 8 MiB per range, `kMaxSegmentBytes` 32 MiB per segment, 1..32 segments, ten minutes per slice) |
| `frontend/webui/webui_media_routes.{h,cpp}` | the two serve paths over the session's `AgentLink`: the `Range` parser and its 416, the `open_for_read` call whose handle the tray duplicates (never a `CreateFileW` on a path a query named), the `Content-Range`/`Accept-Ranges`/`Content-Length` answer, the `media_segment` call and the bounded read of the file it wrote, and one status per agent answer. `[WebUI.Media]` lines: none - a serve path logs nothing, and the agent's own refusals are the record |
| `frontend/webui/webui_benchmarks_api.h` | The Benchmarks page's wire contract: `GET api/v1/benchmarks` (the report files of the settings' benchmarks folder) and `GET api/v1/benchmarks/report?name=` (one report's bytes as `text/plain`), the name grammar the second address refuses by, and the bounds: 8 MiB per report, 128 reports per document, nine pages of the agent's own fifteen entries. A report is asked for by its file name, never by a path, so the listing hands out no folder and neither address can be pointed at one |
| `frontend/webui/webui_benchmarks_routes.{h,cpp}` | The two paths over the session's `AgentLink`: the listing paged out of `list_folder` (the reports a page keeps, the note and the folder an `.html` name must not be), and the read over the handle `open_for_read` leased, whose length comes from the handle and never from the wire. No `CreateFileW` on a path a query named, one status per agent answer, and no log line of its own |
| `frontend/webui/assets/js/benchmarks_report.js` | The report format as data: the `ce-benchmark-meta` element a current report carries, the `const DATA` literal an older one carries (bare keys quoted, `nan`/`inf` tokens read as null), the run model - statistics and series of one mode - and the CSV and JSON exports. Pure, no DOM and no `eval`, which is what lets the asset test run it under node |
| `frontend/webui/assets/js/benchmarks.js` | The Benchmarks page module: the report table with each report's own header, two to four picked runs, the KPI table with every run's change against the baseline, one chart per run over one time axis and one crosshair, the mode switch, the exports and the link to the original file |
| `frontend/webui/assets/js/games.js`, `games_sources.js`, `game_add.js`, `game_profile.js` | the Games page: the list of games that are set up, the "Find games" lists, the Add game dialog, and the one owner of the injection and capture rules, words and controls (also the card on top of a game's settings pages) |
| `frontend/webui/webui_overlay_routes.cpp` | the one overlay route of `webui_overlay_api.h`: `GET /api/v1/overlay/preview?sample=N` answers the runtime's straight-alpha BGRA canvas with `X-CE-Width`/`X-CE-Height`, repacked to `width * 4` rows so a page never sees a stride. It is the one route that is not a snapshot: it rasterizes the overlay on the loop thread, one font atlas and one canvas per request. `width`/`height` default to 1280x720 and are accepted up to 4096 per edge, so the largest legal request - `?sample=0&width=4096&height=4096` - holds three 64 MiB allocations at once: the renderer's own canvas, the facade's pixel buffer and the route's repacked body. The Overlay page's pane asks for 960x540 (about 2 MiB) and coalesces to one request per 120 ms. The draft travels in the query string, so the 8 KiB request line bounds it and the route needs no limit of its own |
| `frontend/webui/webui_thumbnail_routes.{h,cpp}`, `webui_thumbnail_api.h` | the Library tile's one route of the contract in the header: `GET /api/v1/library/thumbnail?path=&width=&height=&mtime=`. It asks the agent's `thumbnail` op, again while the picture is still being built (at most `kMaxQuestions` times, then 503 `not_ready`), proves the file the reply names resolves inside this process's own cache folder before it opens anything, and answers the bytes with `image/png` or `image/jpeg`, the picture's own size in `X-CE-Width`/`X-CE-Height` and `Cache-Control: private, max-age=60`. One status per agent answer: 404 for a refusal about the file, 502 for the agent's own failure or an answer this build cannot serve, 501 when the build has no body, 503 with no agent, 400 for a request it cannot read. The cache folder is a constructor argument (empty = the default), so its rows point at a temporary directory instead of the account's own |
| `frontend/webui/webui_library_api.h` | the Library page's own contract: `GET api/v1/library` (the media of the three folders the settings name, one document with each record's kind, folder, name, path, size, capture time and HDR pair), `GET .../info?path=` (one file's probed facts), `GET .../image?path=` (one picture's bytes) and `POST .../rename`, `.../recycle`, `.../reveal`, `.../open` (the four mutations). A mutation names a folder word and a file name and never a path, the name rules are the header's, and every status of every address is named there |
| `frontend/webui/webui_library_routes.{h,cpp}`, `webui_library_actions.cpp`, `webui_library_internal.h` | the seven routes over the session's `AgentLink`: the listing paged out of `list_folder` (three folders, one enumeration per page, sixteen pages and 320 records at most), the probe (`probe_media`'s five fields), the picture read over the handle the agent leased, and the four mutations that join a validated name to the settings folder before `rename`, `recycle`, `reveal` or `open_external` is asked. The internal header owns the folder words, the name rules, the capture time the runtime writes into every name and the one status each agent answer becomes |
| `frontend/webui/assets/js/library.js`, `assets/js/library_dialog.js`, `styles/library.css` | the Library page module, the lightbox's own markup and the styles: the grid with the filter row, the tile with the agent's picture and the file's own facts, the lightbox over a picture and over a recording, the HDR variant of a capture, and the four actions |
| `frontend/webui/assets/js/player.js` | the Library's video transport: the pure decision (`decide`) between the native media route, fragmented-MP4 pieces over MSE and "this browser cannot play it", and the player that walks a file in bounded pieces, keeping a window ahead of the playhead |
| `frontend/webui/webui_camera_routes.cpp` | the one camera route of `webui_camera_api.h`: `GET /api/v1/camera/preview?device=<name|id>[&width][&height]` answers one frame of the camera the Face camera tab names, as the same straight-alpha BGRA body, the same `width * 4` repacked rows and the same `X-CE-Width`/`X-CE-Height` headers as the overlay route, with one status per C API answer: 404 for a camera that is not connected, 409 while a recording or the replay buffer owns it, 503 when the runtime has no camera preview at all, and 400 for an edge outside the contract or a device longer than the ABI's 255-byte id. The device is optional: an absent, empty or `default` one (`default` is the row's schema default) is the camera the settings name and reaches the ABI as `""`, so a fresh install asks for its configured camera and no camera list is read for it; any other text is resolved against `ce_enumerate_cameras` - the row's Windows friendly name or its symbolic id, matched case-insensitively, exactly as `mediaengine/video/face_camera_capture.cpp` matches both for a recording - and the `id` of the row it matches is what `ce_camera_preview_frame` receives. Text that matches no row travels on as an id, so the runtime answers it and the 404 sentence ("No camera with that name is connected") is true of a text nothing answered to. `width`/`height` are what the page would like (defaults 1280x720, 16..4096): the ABI takes no size, so the answer's headers are the size the pane must use. Nothing persists: no settings edit is opened for a frame |
| `frontend/webui/webui_runtime_facade_capi.cpp`, `webui_runtime_facade_settings.cpp`, `webui_runtime_facade_internal.h` | the production facade split under the 800-line ceiling: status, target, launch, profile removal (`ce_settings_remove_section`) and `EnumerateDevices` (`ce_enumerate_monitors`, `ce_enumerate_audio_endpoints`, `ce_enumerate_cameras`, `ce_enumerate_encoders`) in `_capi.cpp`; settings schema/snapshot/apply, overlay preview and camera preview in `_settings.cpp`. Links into `unit_tests.exe` |
| `frontend/webui/webui_layout.cpp` | the settings layout loader: bounded JSON through `webui_json`, a refused unknown widget or duplicate key, and a bundle asset found by its content-hashed stem |
| `frontend/webui/assets/layout/settings_layout.json` | pages, tabs, cards and rows: every schema key placed once or listed in `hidden` with a reason |
| `frontend/webui/assets/js/store.js`, `devices.js`, `rows.js`, `rows_collections.js`, `row_binding.js`, `settings_view.js`, `apply_bar.js`, `palette.js` | the editor: per-scope drafts, live device inventory (`GET /api/v1/devices`) for monitor/camera/audio/encoder pickers, the twelve widgets (including `slider` for `Overlay.scale`, masked `secret` inputs + Show/Hide, live `UI.show_config_keys` chips, and `path` Browse/DLL/Folder pickers via `pick_folder` with remembered last directories), live row binding, scope switcher, apply bar with 409 banner, and global `Ctrl+K` palette searching all pages, help text and INI keys |
| `frontend/webui/assets/js/home.js`, `home_summary.js`, `styles/home.css` | Home page: the hero (one headline per runtime state, Start/Stop recording with its in-game key beside it, and `home_summary.js`'s "what a recording will be" lines - encoder/fps/bitrate/container from `ce.store.value` worded through the layout's `value_labels`, the output folder with free space and hours left at the measured or configured bitrate, replay buffer, hotkeys - each a link to its tab; live numbers only while recording), Hooked game, Setup health with a verdict chip, and **Recent captures** tiles (6 newest Library items refreshed on capture events) |
| `frontend/webui/assets/js/shell_chrome.js` | the shell's live chrome on every page: the state chip under the brand (Connecting / Ready + hooked process / recording clock), the top bar's settings search button (opens the palette) and Record / Save replay buttons, from the same `status` document Home reads; `ce.chrome.keys`/`hotkeyKeys`/`hotkeyText` spell a stored chord as key caps (`Hotkeys.start_stop` falls back to F9 like the loader) |
| `frontend/webui/assets/js/wizard.js` | the first-run wizard (slice 1C, item 8): recordings folder (with Browse), encoder, read-only hotkeys, platform offers, and `UI.first_run_done` marker |
| `frontend/webui/assets/js/card_sources.js`, `overlay_preview.js`, `camera_preview.js`, `replay_estimator.js`, `enhancements_views.js` | page-built card sources besides `prefs`/`file`/`backup`: overlay preview pane, camera preview pane, live replay buffer size estimator (`replay_estimator`), DLSS preset grid and third-party load order |
| `common/config/config_schema*.{h,cpp}` | one semantic description of every key the loader reads (type, default, bounds, values, aliases, depends_on, flags), rendered for `ce_settings_describe` |
| `runtime/core/engine_telemetry.cpp` | the API 2.3 readings: elapsed time, frame counters, replay fill, output free space and the hooked target, sampled on the engine thread and published under one lock |
| `assets/icon/*`, `frontend/tray/tray_icon_state.h` | the icon source, the standard-library generator that writes the four multi-size ICO files, and the state selection the tray and its test share |
| `frontend/webui/webui_asset_bundle.cpp`, `webui_assets_rcdata.cpp` | bundle format and the RCDATA reader |
| `frontend/webui/webui_prefs.cpp`, `webui_prefs_file.cpp` | the four view preferences (theme, sidebar, last page, `settingsDetail` basic/advanced) and their atomic file write |
| `frontend/webui/webui_setup_{api.h,routes.*}`, `assets/js/platform_setup.js` | `GET`/`POST /api/v1/setup`: the tray menu's setup items on Settings -> Hotkeys and startup, see `elevation-and-startup.md` ("The Web UI's setup rows") |
| `assets/js/sensor_times.js` | the Sensor read times card, `GET /api/v1/diagnostics/sensor_times`, see `overlay-host-telemetry.md` ("Read times") |
| `frontend/webui/webui_health.cpp` | the Home page's "Setup health" rows from the helpers and `ce_setup_get_status` |
| `tests/test_webui_fixture_server.cpp`, `tools/tests/test_webui_e2e.py` | the browser fixture (`unit_tests.exe --webui-fixture-server`) and the CDP browser test |
| `frontend/webui/webui_controller.cpp` | the frontend's entry point: start on demand, open the page, offer a runtime event to it, stop |
| `frontend/webui/webui_agent_session.{h,cpp}` | the one desktop-user agent a session owns: a start-once rule over an injected factory, the roots resolved through an injected source, the session-end link drop, and the sentence a refused start answers |
| `frontend/agent/agent_protocol.{h,cpp}` | the agent's frame codec and op table: length prefix, request id, op, status, bounded fields and UTF-8 strings, 4 MiB cap, per-op string bounds, one implementation for both ends |
| `frontend/agent/agent_server.{h,cpp}` | the agent side: the hello handshake, the serving loop over an injected channel, the dispatcher (`AgentService`), and the parent-exit rule |
| `frontend/agent/agent_host.{h,cpp}`, `agent_host_security.cpp` | the tray side: pipe creation, SDDL/DACL, kill-on-close job and admission (`agent_host_security.cpp`), restart window, `stop_event_` immediate wakeup on `Stop()`, op-aware timeouts (`pick_folder` 300 s, `media_segment` 30 s, `discover_games` 15 s) and request/response call |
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
   paths belong in the desktop-user agent (Slice 1C), and every route that offers one asks it: the launch route hands an
   elevated tray's command to it, and the Games page's listing, rescan and folder choice are its `discover_games`,
   `find_game_executable` and `pick_folder`. The Library page's two serve paths are the same rule in its hardest form:
   `api/v1/library/media` asks `open_for_read` and reads the handle the tray duplicates out of the agent's process, so
   the bytes are the desktop user's own read even when the tray is elevated, and `api/v1/library/segment` asks
   `media_segment` and reads the file the agent wrote - neither address ever opens a path a query named with the tray's
   token. The Benchmarks page's two serve paths are the same rule: `api/v1/benchmarks` asks `list_folder` for the folder
   the settings resolved and `api/v1/benchmarks/report` asks `open_for_read` for one name inside it. A route reads the session's link per call (`RuntimeFacade::Agent()`) and
   never keeps it, so the pointer the session drops at its end cannot be reached again. The prefs file is written by the
   server itself.
4. **No video encoding.** The UI path never invokes an encoder.
5. **XSS.** DOM text only through `textContent`; `innerHTML`, `outerHTML`, `insertAdjacentHTML`,
   `document.write`, `eval`, `new Function`, inline handlers and `javascript:` URLs are forbidden and linted by
   `tools/tests/test_webui_assets.py`, which also refuses external origins, inline `<script>`/`<style>` and
   orphan assets.
6. **Autostart compatibility.** `--autostart` keeps its exact spelling and never opens the page.
7. **No capture impact.** Server and worker threads run below normal priority, SSE status is coalesced to 4 Hz, and
   fast routes are snapshot reads or non-blocking commands on the poll loop. Slow or interactive routes
   (`/api/v1/games/*`, `/api/v1/library/*`, `/api/v1/benchmarks/*`, `/api/v1/overlay/preview`, `/api/v1/camera/preview`,
   `/api/v1/commands/target/launch`, `/api/v1/settings/pick_folder`, `/api/v1/devices`, `/api/v1/audio/*`) dispatch to `WebUiWorkerPool`
   (2 below-normal-priority threads, bounded queue) so folder pickers, media segmenting, device enumeration and preview
   rasterization never stall live SSE updates or fast controls. Completed work is posted back under a mutex, wakes the
   poll loop via `WebUiTransport::Wake()`, matches the original connection by monotonic `Connection::id` (preventing
   socket-reuse ABA), and keeps `IdleStateMachine` active while workers are pending. Overlay and camera previews keep
   their 4096-pixel edge caps and client-side 120 ms coalescing; Games discovery, Benchmarks and Library keep their
   agent-side paging and size caps.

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

The nine events (plan 5.6's eight plus `command`), and the payload of each, are `frontend/webui/webui_events.h`'s contract; the page
(`js/api.js` lists the names, `js/boot.js` reads the payloads) is the other side of it:

| Event | Payload and publisher |
| --- | --- |
| `status` | the `GET /api/v1/status` document, sampled on a 250 ms grid while a stream is open and sent to a client only when it differs from the one that client has |
| `settings` | `{"revision":N}`. The server compares the revision the status snapshot carries against the last one it announced, so a change costs no runtime call and cannot disagree with the document beside it. The first sample of a session only records where the store starts |
| `recording` | `{"phase":"started\|stopped","state":..,"mode":..,"recordingId":N,"file":"","message":""}` for a state change, and `{"phase":"finalized\|recovered\|failed","recordingId":N,"file":"..","message":".."}` for a file. `state` and `mode` are the status document's own names |
| `replay` | `{"ok":bool,"recordingId":N,"file":"clip.mp4","message":".."}` - a saved or failed replay clip |
| `screenshot` | `{"ok":bool,"file":"shot.png","count":N,"message":".."}` - a taken or failed screenshot, `count` being the files one capture wrote |
| `hotkey` | `{"combo":"CTRL+SHIFT+F10"}` - the runtime's config text for the captured chord, `""` when the capture was canceled or timed out. `js/boot.js` hands it to `ce.hotkeyCapture.event()`, which writes it into the armed row's draft and sentence (`js/hotkey_capture.js`); `""` keeps the stored combination and says "No key pressed; hotkey unchanged." While a capture runs, `ce.hotkeyCapture.active()` is what the shell's Ctrl+K (`boot.js`), the settings tab strip (`settings_view.js`) and the apply bar (`apply_bar.js`) ask before treating a key that still reaches the page as their own |
| `command` | `{"request":N,"ok":bool,"canceled":bool,"message":".."}` (`canceled`: a declined permission window) - `CE_EVENT_COMMAND_COMPLETED` for an asynchronous command, `request` being the id the apply route answered with; `js/command_wait.js` resolves the settings apply that waits for it (15 s, then "not confirmed"), so a save the engine thread could not write is reported instead of claimed |
| `toast` | `{"text":"..","kind":"info\|error"}` - a sentence for the page. **Nothing in the product publishes one today**: the controller's own `PublishToast` had no caller and was removed, and the tray's saved/failed replay and repaired recording travel as `replay` and `recording`, which the page words itself, so one fact is one notification. The name stays in `webui_events.h` and in the page's list because the browser fixture (`toast <text>` in `tests/test_webui_fixture_server.cpp`) and `tests/test_webui_server.cpp` publish through `WebUiServer::PublishEvent`, which is what keeps the channel covered |
| `agent` | reserved, and no publisher: `AgentHost` exposes `running()` and the error of a refused `Start`, not a state a page could show. Three routes now ask the seam (the launch route and the Games page's scan and folder picker) and every one of them answers in the document it asked for, so a state a page has to keep in step is still not what this channel is for. The name is in `webui_events.h` and in the page's list so the two cannot drift; nothing sends it |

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

One loop thread (below normal priority) owns the hub, the connections and the transport, paired with `WebUiWorkerPool`
(`worker_threads = 2`, below normal priority, bounded queue) for blocking routes. Each tick observes the idle rule
(staying active while any connection has `pending_worker`), drains `completed_work_` from workers, then waits in
`WSAPoll` until the next deadline: the 250 ms status sample while a stream is open, a silent connection's header
deadline, the earliest pending token's expiry, or the idle close (`NextDeadlineDelayMs`, capped at 60 s). It serves
what arrived with the clock re-read after the wait. On `Shutdown()`, workers are stopped and joined before
`on_session_end()` tears down the desktop-user agent. The poll watches the listener only while a slot is free and asks
for writability only on sockets with queued output. A closing connection or a stream is never parsed again; its input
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

The agent - its process, the seven file operations and their path confinement, the launch operation and the route that asks
it, the installed-game scan and the discovery wire - is documented in `llm-wiki/webui-agent.md`, beside this page: the
agent has grown past what one page can carry, and the sections below are the server, the pages and their settings.

## Diagnostics

| Prefix | Lines |
| --- | --- |
| `[WebUI]` | listen (port), open requested (tray/wake/launch), `idle shutdown` / `listener-failure shutdown` (uptime, requests, peak clients), `prefs read|write failed (<step>, error <Win32>)` once per distinct cause and `prefs ... works again (+N unchanged)` (a missing file is the first run and silent) |
| `[WebUI.Auth]` | token issued/consumed/expired, `no token: this session has closed` (the controller restarts), `rejected: <reason> (N total)` first per reason and then at most once a minute (ChangeGate heartbeat), plus a final line at the close for what no line carried |
| `[WebUI.SSE]` | client connected/disconnected with counts, `dropped a client that stopped reading`, `event queue full: N events dropped in total`, `settings revision <a> -> <b> (announced, <n> connected)` when the status sample showed a revision the pages had not been told about, and while a page is connected `last 60 s: N status frames, M unchanged samples skipped, E events, P pings, D clients dropped; C connected` (the remainder `at close`) |
| `[WebUI.Agent]` | tray side: `started pid <n> on <pipe>`, `refused a connection: <reason> (client pid <n>)`, `the agent exited with code <n> (<name>)`, `restarting the agent failed: <why>`, `the settings name other folders (N roots, now M), replacing the agent so it may act in them` (AgentSession's roots probe, counts only), and per op `<op>/<status>` when a reply is not Ok and `op <op> failed: <why>` when the call itself broke, each folded to one line per op and status and re-logged at most once a minute with `(+N unchanged)` (ChangeGate). The agent's own lines go to the debugger (`[WebUI.Agent]`, `[WebUI.Agent:warn]`, `[WebUI.Agent:error]`) because that process has no runtime log; `op media_segment refused: <reason>` (with FFmpeg's or Win32's code) is one of them, folded the same way |
| `[WebUI.Media]` | `segment read refused: <reason>` (`unopenable`, `outside_cache` as an error, `size_mismatch`, `read_failed`) when the tray would not read back the segment file the agent named, one line per reason and minute with `(+N unchanged)`; never a path |
| `[WebUI.Discovery]` | `scan: N games from M launchers in T ms (F files, D directories, E entries)`, one line per launcher `steam: found 3, skipped 2 (1 metadata refused, 1 no executable), 12 ms` with `, stopped` on a launcher a bound cut short, and `, stopped: <reason>` on the summary (`stopped`, `time budget`, `file budget`, `directory budget`, `entry budget`), plus `page: N left out (a name or a record the wire cannot carry)` once per derivation a page was built from. The lines carry counts and reasons, never a path, and go through the agent's own log sink |
| `[WebUI.Games]` | the Games page's own decisions, on the server's sink: `rescan: N games, generation G` (one line per press), `added a profile (N settings)` (one line per add), `removed a profile` (one line per remove), `choose: cancelled` / `choose: no executable in the chosen folder` / `choose: a folder was ranked` (one per press), and `refused: <reason>` for every refusal, folded to one line per reason and minute with `(+N unchanged)`. No line carries a path, a profile name or a game name - the person already knows what they picked |
| `[WebUI.Settings]` | schema build failures, `apply: N set, M removed, revision <a> -> <b>` (counts and revisions only, never values), apply conflicts/refusals, and `pick_folder` outcomes (no user paths) |
| `[Hotkey]` | Slice 1C: capture begin/end/timeout |

Tokens, cookies, CSRF values and full links with a token never reach a log line.

## Failure modes worth knowing

- **"The page could not load" (2026-12-31).** The page is ~60 files, one connection each. Windows sometimes refuses one
  `connect` on loopback (`net::ERR_NO_BUFFER_SPACE`; 1 of 316 headless loads of the fixture server, why is unknown), a browser
  does not retry a script, and one missing module made `boot.js` throw. Signature in the log: `token consumed` without a
  following `[WebUI.SSE] client connected` (user session `20261230_155902`, 23:45:59; which file was missing there is not
  known). `js/load_guard.js` now reloads up to three times, `js/api.js` repeats a GET that got no answer once, and the page
  that works reports the missing file: `[WebUI.Page] a load of the page failed: missing: <file> (reloads: n)`.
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
- **An op says "not implemented in this build".** Every op in the table has a body in this build, so the answer now
  means a build that compiled one out (`media_segment` and `thumbnail` sit behind their own units) rather than a missing
  implementation. The sentence is the one the op's own row in the table carries (`FindAgentOpSpec`), so it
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
- **Which version is running.** Under the brand in the sidebar (`appVersion` of `api/v1/session`, `js/shell_chrome.js`); in the narrow
  sidebar it is the icon's tooltip.
- **A second double click starts a second runtime.** The wake is a posted message; `[WebUI] the running instance
  did not answer the wake` means the message was filtered (UIPI on an elevated tray) or the window class was not
  found.
- **A benchmark began without a press, or a chart is flat.** Fixed 2026-12-11. The hotkey's counter
  (`SharedMemoryLayout::benchmark.toggleSeq`) outlives a game, and a new process took the value it found for a press
  (`BenchmarkTogglePresses` now starts counting there; compare `[Benchmark] Recording started` in `hook_debug.log` with
  `Benchmark toggle signaled` in `inject.log`). A game's first frame has no time and was written as 0.001 ms; it is a
  `null` now, and `benchmarks_report.js` reads the old 0.00 ms the same way. `chartReach` caps a frame chart at four
  medians unless the person asks for the full peaks.
- **The Benchmarks page lists nothing.** Read the sentence above the table: "No benchmark reports yet" is a folder
  with no `.html` file in it (the reports are the ones the benchmark hotkey wrote, in the folder `[Benchmarks]
  output_dir` names or next to the executable); a folder that does not exist yet shows the same empty state and says the
  first report creates it (`missing:true`, the agent's `NotFound` refusal code). "Your benchmarks folder could not be
  read." is the agent's own refusal (its `op list_folder refused: <reason>` debugger line names the rule; a folder made
  after the agent started is a deferred root and admitted once it exists, see webui-agent.md), and "CaptureEngine does not know where your
  benchmark reports are." is a runtime that answered no settings paths. A listing that says only the first reports of
  the folder are shown is a folder over 128 reports.
- **A benchmark report says it cannot be read.** The row is a file the extractor met no `const DATA` literal in: a
  report this build did not write, or one whose data block was edited. Its bytes are still served, so the link beside
  the name opens the file itself.
- **A chart is empty for a run whose numbers are there.** Those statistics were written by a version that measured
  nothing (`null`), and the chart draws a gap rather than a zero - the KPI table beside it shows which ones with an em
  dash.
- **The camera pane says "This version cannot show a camera picture yet."**- **The Games page lists no game.** Read the sentence above the list: "Installed games have not been looked for yet." is
  a session that never scanned (press Find installed games), "Looking for installed games stopped early (...)" is a pass
  the scan's own budget ended - the list is what it found before stopping, and pressing again tries again - and "The
  desktop-user agent is not running." is a session whose agent refused to start (grep `[WebUI.Agent]`), with the profile
  list still readable and the form still adding a game by its program path. A page with no sentence and no game is a
  machine whose stores name no game: the scan's `[WebUI.Discovery]` lines say what each launcher skipped and why.
- **Add game says a profile already names the game.** The route joins the scan to the snapshot by the runtime's selector
  rule, so a game that is set up is not added twice; the sentence names that profile. Deleting a profile is available on
  the Games page via **Remove** / **Confirm remove** (`POST /api/v1/games/remove`).
- **A write on the Games page meets a moved settings file.** The page reads the settings again and makes the write once
  more, because what it writes (a profile's injection and capture, a new profile, a removal) does not depend on what was
  there. A second 409 in a row is shown as its sentence.
- **Browse stays open while you pick.** The dialogs run on `WebUiWorkerPool` with a 300 s agent
  timeout so the main loop continues serving status frames, SSE pings and other tabs normally while the dialog is open.
- **A game records no video although it is set up.** Its line on the Games page says "No video": the profile has no
  `video_capture` line, which the loader reads as `none`. Profiles added before 2026-12-11 without an anti-cheat marker
  were written that way; choosing a capture method fixes them.

## The settings pages (slice 1B, page half)

Home, the five settings pages, Games, the Library and Benchmarks work; no page is a placeholder any more.

The Games page is the one page that shows a profile property (`## The Games page` below): the scope selector still names
the profiles the snapshot reports and every row a settings page edits is an overridable key, while a profile's own keys
(`process`, `window_title`, `window_match`, `launch`) reach a person through the Games page's profile list. The snapshot
already carried them (`profiles[]`: name, selectors, `launch`, `injection`, overrides), so that page needed no new store
endpoint - and the profile "Add game" creates is named by `ini_names::UniqueProfileName`
(`frontend/webui/webui_ini_names.h`): what a person typed is filtered to the bytes a section header can hold, its blanks
collapse and trim, and the first number no existing profile name equals is appended. The section itself needed no new
store capability - one commit appends `[Profile.<name>]` with its `process` and `launch` keys and leaves every other byte
of the file as it was (`tests/test_settings_store.cpp`, `CommitCreatesAMissingProfileSectionAndItsKeysReadBack`).

- `frontend/webui/assets/layout/settings_layout.json` is the placement half of the settings UI: pages -> tabs ->
  cards -> rows, plus a `hidden` array naming the keys the pages deliberately do not show and why. A row carries the
  key, `basic`/`expert` tier, one of thirteen widgets, its own words, the friendly text of every enum value and the unit a
  number shows. `common/config/config_schema.h` stays the meaning half; a page tweak never touches C++.
- `frontend/webui/webui_layout.{h,cpp}` parses and validates that document with `webui_json` (strict: an unknown
  member, an unimplemented widget, a key placed twice or a card without rows is refused with its JSON path) and
  exposes `pages()`, `FindRow`, `FindHidden` to the route layer. `LoadSettingsLayout` matches the asset by the
  name's stem because the bundle content-hashes it.
- The editor is `js/store.js` (layout, schema, snapshot, one draft per scope, base revision, deferred live preview,
  diagnostics), `js/rows.js` + `js/rows_collections.js` (the widgets), `js/value_formats.js` (what a field
  shows and takes: `webui-settings-fields.md`), `js/row_binding.js` (one live row: the value, what it inherits, what is
  unsaved, what the runtime refused, and whether `depends_on` applies), `js/settings_view.js` (pages, section tabs,
  the scope switcher and the **Advanced** switch it puts in the top bar's `#page-actions`, and the two-column layout a
  tab with a pane gets), `js/apply_bar.js` (a floating bar shown only while something is unsaved, refused, in conflict
  or saving - "Saving..." until the engine's `command` answer - Ctrl+S, review popover, the 409 banner that asks to
  reload or keep the edits)
  and `js/palette.js` (Ctrl+K over pages, actions and the open page's rows).
- A settings row decides its two columns from its own width, not the window's: `.setting` is a query container and
  `@container (max-width: 600px)` stacks its control under the words (`assets/styles/settings.css`), which the Overlay
  page's 46% preview column needs (its rows are 451 px at a 1280 px window, where a 360 px control left 67 px for the
  words; `test_8r` pins it at 1181/1280/1600 px). Container rules must follow the window rules they override.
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

### Shell and settings layout after the 2026-12-09 redesign

- The shell (`index.html`, `styles/layout.css`): a 248 px sidebar (64 px rail below 1280 px or when pinned) with the
  everyday pages, a "Configure" and a "Tools" group and Settings plus the theme button and the connection state at its
  foot (no footer: `#connection-text` lives in the sidebar). `.main[data-measure]` centres the top bar, tabs and content
  on 1680 px (1240 px for settings pages) and `.main[data-page]` lets a page restyle the shell (Home hides the top bar's
  Record, its hero is the control). `.app` needs `grid-template-rows: minmax(0, 1fr)`: without it the row grows with the
  page and the document scrolls instead of `#content`.
- Advanced rows: each plain card renders its basic rows, then its expert rows (`setting--expert`, an "Advanced" tag).
  `settings_view.js` `refresh()` tucks expert rows (`setting--tucked`) while `ce.shell.advanced()` is false - except a
  row that is dirty or overridden - hides a card with no row left to show, counts the tucked rows in `.settings__more`,
  and marks section tabs holding unsaved edits (`tabs__tab--dirty`). `focusKey` turns Advanced on for a tucked row, so
  the palette still reaches every row. The switch is stored server-side (`settingsDetail`), because the page origin
  changes every launch and `localStorage` would forget it.
- A row (`rows.js`): the reset is an icon button inside `.setting__control` (still `.setting__reset`, hidden unless
  `canReset`), and the origin words are a chip in `.setting__title` beside the label.
- Home reads the connection too: once it is `closed` the hero says "This page was closed" and disables its buttons
  (a closed session's last status is history). Toasts sit bottom right, above the apply bar
  (2026-12-11; at the top they covered the Record menu and a card's own buttons).
- Export secrecy (`store.flags`): a profile key written without its section (`[Profile.x] cpu_prerender_limit=`, which
  the loader applies to every section with that key name) carries the union of those entries' flags; only a key the
  schema does not know fails closed. Before 2026-12-09 every bare profile key read as secret.
- `ce_settings_get_resolved_paths` answers every folder as its writer uses it: `%VIDEOS%`, `%DOCUMENTS%` and environment
  references expanded, a relative folder under the package (the settings file's folder for `benchmark_dir`,
  `ResolveBenchmarksDirectory`), `captures` or `benchmarks` for an empty one. A live-stream target stays the text it is.
  Until 2026-12-11 the capture folders were the stored text, so a default install's Library looked for "%VIDEOS%". The installer creates `<package>\benchmarks` (`installer/install_policy.h` kDataDirectories).

### The 23-point round of 2026-12-11

- **Reset**: the template spells out nearly every key, so "stored" never meant "changed". `ce_settings_describe` carries
  `initial` where a new settings file holds another text than a missing key means (`DefaultConfigValues`), the store
  compares with it (`canReset`, `sameValue`) and a reset writes it. A profile's reset still removes the override.
- **One number for a switch and its value**: a layout row may name a `switch_key` (number rows only); 0 writes the switch
  off, anything else on. The general frame rate limit uses it, and the loader reads `general_fps=0` as no limit.
- **"Not recording" warning**: removed the duplicate switches (`js/record_warning.js`) from My games on 2026-12-13 so
  the Overlay / Desktop indicator settings page stays the single source of truth.
- **Settings inputs (2026-12-13)**: numeric rows (`rows.js`, `rows_collections.js`) use dot-decimal text fields with
  custom stepper buttons (normalizing typed/pasted `,` to `.`) and optional per-row `step`, `min`, `max` metadata in
  `settings_layout.json` (`0.01` on `UE5.tonemapper_sharpen`, `0.05` on `DLSS.dlss_sharpening`, `0.1` on sharpening
  contrast/amount, mip bias, overlay opacity/outline thickness, camera border width); `UE5.display_gamma` uses the same
  preset dropdown as `Graphics.display_gamma`; clicking text or number fields holding `default`, `auto` or `off`
  highlights the word for immediate replacement. Encoder, rate-control, capture-method, color-space and hardware rows
  keep standard technical terms (`NVENC`/`AMF`/`QuickSync`/`WMF`, `VBR`/`CBR`/`CQ`/`CQP`, `WGC`/`DXGI`, `LHM`) beside
  plain descriptions. Path rows omit the duplicate `Default`/`Clear` button (relying on the row reset icon), and
  `POST /api/v1/settings/pick_folder` accepts optional `"kind": "folder" | "dll"` (`kPickDll` / `PickTarget::Dll`):
  `*_dll_path` rows that accept either a file or folder (all except folder-only `DLSS.streamline_dll_path`) offer both
  **DLL** and **Folder** buttons. Optional hotkeys (all except
  `Hotkeys.start_stop`) offer a `Clear` button to unbind to `""`, and hex `*_color` inputs render a live swatch.
- **Search** lights the row it led to (`dom.pointOut`). **Automatic encoder** names both the codec and resolved encoder
  family (`encoderRows.automaticSummary`, e.g. `Automatic (AV1 NVENC)` on a single-family machine, or `NVENC / AMF`
  across multi-GPU systems), and `encoderRows.selectGroups` omits the redundant `*_auto` aliases from the dropdown
  (preserving them with friendly labels if already set in `config.ini`) while grouping **Detected on this PC** above
  **Not detected on this PC**; `ce_enumerate_encoders` reads what the drivers' hardware transforms register, not only
  which vendor is present.
- **Home**: the time left uses the average of the running file once there are 10 s of it, and keeps what it shows until a
  reading is 10% away (`steadyTime`).
- Pure rules of these pages run under node in `tools/tests/test_webui_page_rules.py`.

### Shell, Home and preview changes of 2026-12-10/11

- **Record menu** (`js/record_menu.js`): the top bar's Record and Home's hero share one split button; the menu lists
  screenshot, replay, audio only, benchmark and overlay with their hotkeys and disables what cannot work right now.
- **Home**: the "This session" card is gone. While something records, the hero carries `.hero__live` (time, size, bitrate,
  dropped/repeated frames); a value the runtime has not measured is left out, never shown as a dash. The numbers come from
  `runtime/core/session_readings.{h,cpp}` (`CaptureState::sessionBytes`, published by every capture mode) and
  `runtime/core/output_volume.{h,cpp}` (free space on a worker, `CancelSynchronousIo` on shutdown, so a dead network path
  cannot hold the app loop). Quick launch is the last Games card (`js/quick_launch.js`).
- **Search** closes on a click outside, Esc or its X, and lists game profiles (opens the profile's scope).
- **One scrollbar**: only `#content` scrolls; the sidebar never moves with a page.
- **Thumbnails** (`js/thumbnails.js`, pref `thumbnails` = `all|local|off`, Settings > Appearance): one request at a time,
  visible tiles only, held while the lightbox is open. Each listing item says `"network":true` for a remote folder.
- **Overlay preview** (`js/overlay_preview.js`): the pane is `clamp(400px, 46%, 640px)`; the request carries the profile's
  stored overrides plus the draft for the `Overlay` and `HardwareSensors` sections. `tests/test_overlay_settings_applied.cpp`
  walks the schema and fails when an overlay key changes no pixel.

## The Games page (rebuilt 2026-12-11)

`webui_games_api.h` is the contract. The page has two lists in one card, and the open one, with its order, is a stored
preference (`gamesView`, `gamesSort`, `findSort` in `webui_prefs.h`; the page asks with `ce.shell.pref`):

- **My games** (`js/games.js`) - one line per profile: name, selectors, how many settings it overrides, the injection
  switch, the capture method, and Launch / Edit / Settings / Remove. A press on the switch or the method is saved at once
  (`POST games/capture`, which always writes both `video_capture` and `dll_injection`); **Edit** (`POST games/edit`)
  updates profile name, `.exe`/partial/absolute path selector, and start command (renaming atomically via
  `RuntimeFacade::ReplaceProfile` while preserving stored overrides). Lines are kept and updated in place, and the order
  is only made again when a game comes or goes, so a line never jumps from under the pointer.
- **Find games** (`js/games_sources.js`) - carries a note clarifying that detected games are not added automatically
  until added to My games; offers Installed (the agent's cached scan; the first one is started by opening the list, "Scan
  again" walks again), Recently detected (`games/recent`, known by name only) and Running now
  (`games/running`, read on open and on Refresh, never because something else changed). Rows not set up yet carry a
  box; each list keeps its own ticks (at most `kMaxAddGames` = 64, what one 64 KiB body holds), and the bar above the
  list ticks every row the filter shows and opens `ce.gameAdd.openMany` with them in the list's order.
- **Add a game** (`js/game_add.js`) - the one dialog every way ends in. Browse picks the program *file* (`games/choose`);
  when the scan's ranking would have taken another program of that folder it is offered, never swapped in. Nothing is
  preselected between "Without injection" and "With injection", and Add stays disabled until one is chosen. The
  several-games dialog asks the same question once (`routeChoice`, shared) and posts `games/add_many`: every game
  becomes the profile a single add writes, all in one settings commit (`RuntimeFacade::ApplySettingsTogether`, one
  `ce_settings_begin/commit`), so a refused or conflicting request writes none of them. Games a profile already names,
  or that the same request names twice by process, are skipped and counted rather than refusing the batch.

Injection, decided with the user on 2026-12-11:

- Nothing claims a game is safe to inject into. The scan's anti-cheat marker table is gone: a missing file proves
  nothing, and neither does a missing online mode. Every place shows the same warning with its emblem instead
  (`ce.gameProfile.WARNING`), and turning injection on asks first.
- `js/game_profile.js` owns the rules: on -> the in-game hook; off -> `dxgi_dup` when the profile used the hook or
  followed the global method, else the method stays. `dxgi_dup` is the default without injection because WGC replaces the
  hardware mouse pointer with a slower one, live as well as in the recording. `inherit` is only listed while a profile
  already says it.
- What the list shows is the loader's own decision: the snapshot's `profiles[].injection` and `.capture`
  (`runtime/core/settings_introspection.cpp`).
- While a profile is edited, the settings pages start with the same two controls in a card (`state.game` in
  `js/settings_view.js`), there through the normal draft and apply bar. Without injection, every row whose schema entry
  carries `needs_injection` (`configuration.md`) is `inert` and grayed: whole cards where every row is one, single rows
  otherwise, and the overlay preview with its cards. `Capture.capture_method` is hidden in a profile that does not say
  `inherit`, because it does nothing there.

The join from a game to its profile is the loader's rule (written out in `webui_games_internal.h`, ASCII fold): the most
specific `process=` selector wins, a path outranks a bare file name, the later profile wins between equals, and a window
title never names a game.

What an add writes: `[Profile.<name>]` with `process` (the executable's file name), `launch` (the store's own start
command when the scan knows one, else the quoted program; nothing for a game known by name only), `video_capture` and
`dll_injection`. The name is `ini_names::UniqueProfileName`. Every write goes through `RuntimeFacade::ApplySettings`, so
no second path writes the settings file; the page waits for the `command` answer before it calls anything saved, and
`ce.store.refresh()` then moves the editor to the new revision without dropping its drafts.

Tests: `tests/test_webui_games_{routes,add,sources,page}.cpp` (documents, states, change sets, refusals, conflict, method
table, that nothing in the listing claims a game is safe), and `tools/tests/webui_games_steps.py` in a browser over
`tests/webui_games_browser_fixture.h`, whose profiles really change: the line's controls and the question, sorting and
filtering, the dialog for all sources, graying out, and the geometry of the Record button's two halves.

## The Library (slice 2)

The page, its six routes, its player and its thumbnail route are one topic of their own: **`llm-wiki/webui-library.md`**
has the grid and the facts a tile carries, the HDR pair a screenshot publishes, the lightbox and the two transport paths
(native Range and fragmented pieces over MSE), the one statement this build makes about a recording's audio, the three
actions a tile offers and their routes, and the failure modes each of them has. What is left here is only where the page
sits in the shell: `js/boot.js` mounts `ce.library`, `js/player.js` is loaded before it, and `index.html` carries both and
`styles/library.css`.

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

- **the recordings folder**, as the `path` row of the Recording page: the same widget, Browse button (`POST /api/v1/settings/pick_folder`), draft and validation.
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
- **the elevation service and the PawnIO sensor driver**, as the live rows of the Settings page
  (`ce.platformSetup.build(['elevation_service','sensor_driver'])`): a press acts at once and is no part of what Done
  saves. The step also offers the existing `config/open` command for the rest.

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
person to set a marker by hand. The styles are `styles/wizard.css` (2026-12-09: a two-pane dialog - a rail with the
brand and the four steps as buttons carrying `data-state` done/current/todo and `aria-current="step"`, any step reachable
from it, and the step pane with an icon heading; under 680 px the rail folds into four bars), and `index.html` loads the
module before `js/boot.js`.

`tests/test_webui_fixture_server.cpp` seeds the marker as written so no other browser step meets the wizard, its
`firstrun on|off` command takes the line out again (a first run has no marker line at all, so the page reads the schema
default), and the fixture's `ApplySettings` records it - which is what lets `tools/tests/test_webui_e2e.py` tell "Done
wrote the key" from "the dialog was only closed". Two further commands put the page in states a live install cannot be
asked for on demand: `refuse on|off` answers every apply with one diagnostic, and `settings on|off` answers no settings
route at all. The browser steps use them for the two corrections above: a refused Done or Skip leaves no unsaved change,
names no settings-file key in the review, and still tells the person why; and a marker nobody could read opens nothing.

## The Benchmarks page (slice 3)

`js/benchmarks.js` is the page module `js/boot.js` mounts for Benchmarks (the placeholder it used to show is gone), and
`webui_benchmarks_api.h` is the contract it speaks. A benchmark run writes one standalone HTML report next to the
recordings (`hook/metrics/benchmark_html_report.cpp`), and this page turns a folder of them into a comparison:

- **The listing** - `GET api/v1/benchmarks` - is the report files of the folder `SettingsPaths::benchmark_dir` names,
  paged out of the agent's `list_folder` at its own page size and at most nine pages, so a document carries 128
  reports and a folder past that answers `truncated` instead of reading for longer. A record is kept when it is a file
  whose name ends in `.html` without case (`UPPER.HTML` is a report, `notes.txt` is not, and a folder named
  `folder.html` is not either). `available:false` is a runtime that answered no settings paths. The document names the
  folder's own name for the page's sentence and never the path.
- **One report** - `GET api/v1/benchmarks/report?name=` - is one report's bytes, served as `text/plain; charset=utf-8`
  and never as markup: a report holds a game's name and a person's profile text, and this server never serves
  user-written HTML from its own origin (invariant 5). The route's own rules decide the name: a separator, `.` or `..`,
  a trailing dot or space (the spellings Windows rewrites before it resolves them) is a 400, a name that is not a
  `.html` report is a 415, a name over the agent's 1024 bytes is refused before the agent is asked, and a report over
  8 MiB is a 413 whose sentence names its size. The path the agent is asked about is the settings' folder and that one
  name, so nothing from the query beyond the name reaches it.
- **The extractor** is `js/benchmarks_report.js`, a pure module: it finds the
  `<script type="application/json" id="ce-benchmark-meta">` element (the API, frame generation, resolution, product
  version and profile a current report carries) and the `const DATA = { ... }` literal every report carries, braces
  balanced and strings skipped. The literal is not JSON - an older report predates the meta element and its keys are
  bare JavaScript - so the module quotes those keys itself and reads the `nan`, `inf`, `infinity` and `-nan` tokens a run
  that never measured a statistic used to print as `null`, then calls `JSON.parse`. Nothing is evaluated: no `eval`, no
  `new Function`. A document with neither block is `{ok:false}`, which is what the row says instead of pretending.
- **Opening** - `POST api/v1/benchmarks/open?name=` - hands the file to the desktop user's browser through the agent's
  `open_external`, under the same name rules.
- **One run** opens by its name, with everything its report holds: the machine, the statistics, a chart of any recorded
  column (`METRICS`) and the sensor table (`js/benchmarks_panels.js`). Comparing is the same view with more runs.
- **The page** keeps a report read once per selection, up to four: the first picked run is the baseline, every other
  run's KPI cell carries its change against that baseline (and a percentage of it, left out when the baseline is zero),
  and the frame time is the one row where a bigger number is worse. One canvas per picked run shares one time axis and
  one crosshair, so hovering any chart marks the same second on all of them; a value the report did not measure is a gap
  in the curve, never a drop to zero. The mode switch is the report's own two readings (the frame a game presents and
  `msBetweenDisplayChange`), and the exports are built in the page from what was read - a CSV row per run for the mode on
  screen, or one `ce-benchmark-export/1` JSON document with the statistics and the series - so nothing is written back.
  **Open original** is a `download` link to the report address: the person gets the file byte for byte and opens it from
  their own disk, which is the only way a report is ever rendered as the page it is.

Tests: `tests/test_webui_benchmarks_routes.cpp` pins the listing's records and its paging (a folder that ends, a cursor
that does not move, the 128-report bound), that the request carries the settings' folder and the agent's page size, the
four agent answers with their own words, a frame whose count its strings do not keep, the exact bytes of a report (CRLF,
a closing script tag and a non-ASCII sequence included) with `text/plain`, every name rule, the size bound with its
sentence and the router wiring, plus the two assumptions the page rests on: it asks for the paths the contract declares
and the shell loads it instead of the placeholder. `tools/tests/test_webui_assets.py` runs the extractor under node over
three fixtures in `tests/fixtures/benchmarks` - a current report, one written before the meta element, and one whose
statistics are bare `nan`/`inf`, which is the case that breaks `JSON.parse` - and checks the header, the null statistics,
the series, the token rule (only a whole `nan`/`inf` token becomes null) and both exports. `tools/tests/test_webui_e2e.py`
drives the page in a browser over the fixture server, which writes two reports and a note into its own temporary folder:
the two rows and their order, the current report's header, the legacy one's fallback sentence, the KPI table's values and
its `+4.0` change, a chart per run, the mode switch and the original-file link. The report writer's own rule is
`tests/test_benchmark_manager.cpp`'s: a non-finite statistic and a non-finite per-frame value both come out as `null`, and
no bare token reaches the document.


## Audio routing and Backup and logs (2026-12-09)

The last three user-visible rows of the plan's section 10:

- **Audio -> Sources and tracks** (2026-12-11; before that a source-by-track grid): System audio and Microphone are plain
  cards whose second row is the `tracks` widget (`rows.js` over `js/track_picker.js`: one button per track any source uses
  and a dashed one per unused track on offer: the next new one, and with N tracks in use the gaps in 1..N - so a track
  everything moved off stays reachable, without twenty buttons for a device on track 21).
  The tab starts with `audio_levels` (`js/audio_levels.js`, 2026-12-18): every connected device, its level, its tracks, a
  hint for an output that plays unrecorded, and the microphone test. `GET /api/v1/audio/levels` (4 Hz while visible) reads
  Windows' meters without opening a stream (`webui_audio_levels.cpp`); its answer also keeps `js/devices.js` current, so
  pickers follow hot-plug. `POST /api/v1/audio/listen` opens one microphone for 15 s. `js/audio_devices.js` mirrors the
  recorder's selector rules; both run `tests/audio_device_selector_cases.inc`.
  Three page-built cards follow (`js/audio_cards.js`): `audio_apps` (a line per game
  profile: switch and tracks), `audio_tracks` (what each track of the finished file holds) and `audio_devices`
  (`[SystemAudio.N]`, `[Microphone.N]`). `js/audio_routing_model.js` decides, without DOM. Its rows come from the snapshot's
  `audio` list - the loader's own resolved routing (`common/config/config_audio_routes.h`, `AppConfig::audioRoutes`: every
  source section, state `recorded|disabled|superseded|no_target`, tracks after the loader's defaults N+10/N+20/profile
  position) - with the drafts layered over it, so the page never re-derives a default.
  - A game's audio is `audio_enabled`/`audio_track` in its profile. Global lists every game and writes into that profile's
    draft (`ce.store.at(scope)`); device rows in a profile's scope are ordinary overrides. These bare profile keys are in
    the snapshot's `values` only, never in `overrides`; `store_documents.js` files them under their profile.
  - Switching a game on without a track gives it the track the other games use, unless system audio is on that one, else a
    new track. A source keeps at least one track (switch it off instead).
  - Adding the first `[SystemAudio.N]` writes the main output's switch, because the loader drops a main source without an
    explicit `enabled` once a numbered output exists (`superseded`, offered back as "Record it too").
  - The warning is the template's: a game's own audio and system audio on one track is heard twice. It is judged by the
    game's own routing, so a profile that moves system audio elsewhere raises no false alarm.
  - Root fix underneath (2026-12-09): global addresses split at the first dot, so a numbered member was rebuilt as
    `[SystemAudio] 1.track`; `ini_names::SplitSettingAddress` keeps `<family>.<digits>` together.
- **Unsaved edits of several scopes**: `js/pending_changes.js` is the apply bar's view of every scope with a draft - it
  names the other profiles that hold one, applies them one after another (one change set per scope) and discards them all.
  `js/store_import.js` is the settings import, split out of `store.js`.
- **Settings -> Backup and logs** gained three page-built cards (`js/diagnostics.js`: `settings_text`, `session_logs`,
  `redacted_summary`) over `webui_diagnostics_api.h`. The settings file and the logs are read through the agent
  (`webui_agent_reads.h`: paged `list_folder`, tail of an `open_for_read` handle; never a tray `CreateFileW`); the file
  viewer masks schema-secret values until "Show secret values", and every value while the schema is unknown. The summary
  is built and redacted in C++ (`webui_diagnostics_summary.cpp`): secrets `<hidden>` (all values without a schema), and
  the profile folder, user name and computer name replaced in the whole text (names under three characters are left).
- Found by the new browser step: `js/boot.js` stored the runtime's `hotkey` event but never passed it to
  `js/hotkey_capture.js`, so an armed row never received its chord. Fixed 2026-12-09.

Tests: `test_capi_settings_introspect` (resolved routing), `test_webui_ini_names` + `test_webui_settings_routes`
(numbered split), `test_webui_diagnostics` (routes over a temp tree, redaction, read-only admission), `test_webui_settings_layout` (the
new cards), Node harnesses in `tools/tests/webui_routing_harness.py`, and browser steps 8i-8l in
`tools/tests/webui_settings_steps.py` (audio tracks, redacted summary, hotkey capture).

## State of the plan (2026-12-08)

Slices 1A, 1B, 1C, 1D, 2 and 3 are implemented: Home (with estimated recording time left and a Recent captures strip),
all five settings pages over the runtime's schema (with masked secrets, live `UI.show_config_keys`, `path` Browse
buttons, live device pickers via `GET /api/v1/devices`, and the live `replay_estimator` card), global `Ctrl+K` command
palette search across all pages, actionable capture toasts (**Open** and **Show in folder**), the Games page (with
installed-game scan, Add game, allowlisted launcher URI launch and inline-confirmed profile deletion), overlay and Face
camera live previews, the Library page (with grid, lightbox, audio track switcher, four file actions and real-segment
MSE playback), and the Benchmarks page (with report comparison and charts). User-visible copy spells the product name
consistently as **Capture Engine** (with a space).

The agent installs thirteen ops and every one answers; slow/blocking routes run on `WebUiWorkerPool` (2 below-normal
threads) so folder pickers and media segmenting do not stall the poll loop. Twenty-one schema keys sit in the layout's
`hidden` array with a reason each and remain editable in `config.ini`.

The browser suite drives Chromium over CDP against the fixture server in `unit_tests.exe`, including real-segmenter MSE
playback (`test_8h`), so a failing step fails the gate; inside a nested sandbox the build's self-test registration sets
`CE_WEBUI_BROWSER_NO_SANDBOX=1` when `RR_SANDBOXED=1`. The session calls
`Emulation.setFocusEmulationEnabled` before navigating: a headless target otherwise reports an unfocused document and
Blink dispatches **no** focus events, so neither `blur()` nor moving the focus to another field lets a number row tidy
itself (`test_8p` read the field after leaving it and saw the typed text; the product was fine, the harness was not).
Bind any step that depends on focus to that call rather than to a dispatched `FocusEvent`.

Since 2026-12-09 also built: the audio routing matrix, the Games page's Recently detected and Running now tabs, and the
Backup and logs tab's settings-file viewer, log viewer and redacted diagnostic summary (section above). With them every
row of the plan's section 10 exists. Hand-checks only the user can run remain: elevated vs non-elevated wake, an elevated
Steam URI and exe launch, hotkey capture while a game has focus, and a physical camera preview.

Not built on purpose: gzip in the bundle (loopback, ~680 KB), HTTP keep-alive, a build step that regenerates the bundle
(`test_webui_assets.py` fails the gate on a stale one instead), and the `FILE_SIZE_*` ratchet for assets (the same test
enforces the 800-line ceiling on every asset).

## Slice 1A against the plan (audit 2026-12-04)

Items 1-7 and 10 were built as the plan asks - design tokens, breakpoints, focus ring, reduced motion and the ASCII-only
icon rule match section 9 - and the audit fixed the one that had drifted: the change gate existed without a test or a user
and lost its folded count on a change. Item 8's readings and item 9's target route landed as
`runtime/core/engine_telemetry.cpp` and `runtime/api/runtime_target.cpp`; item 10's Home reads setup health from the
helpers plus `ce_setup_get_status`; item 11 was built there too (the fixture in `unit_tests.exe` and the CDP browser
test); item 12's docs were written after the fact; and section 11's logging was completed by the same audit.
