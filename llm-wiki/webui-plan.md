# CaptureEngine Web UI: Implementation Plan (v3)

Status: all slices implemented (1A-1D, 2, 3, icons) and every row of section 10 built (2026-12-09); details, the
items not built on purpose and the hand-checks still open are in `webui.md` ("State of the plan").
Written 2026-12-04; supersedes the two earlier pasted drafts.
Facts tagged *(verified)* were checked against the tree on 2026-12-04. The code stays the source of
truth: re-check every anchor before editing it, and stop (§14) when one no longer holds.

---

## 0. How to execute this plan

- Work the slices in order. Each numbered **commit** below is one self-contained commit: its targeted
  tests-only run passes, `CHANGELOG.md` (`## Unreleased`) carries the user-visible part, and the
  secret-leak checks of `llm-wiki/secret-leak-prevention.md` ran before and after it.
- Inner loop: `python build.py --incremental --tests-only --run-tests --gtest-filter=<suite> --skip-updates --concise`;
  product code outside the tests-only build: `python tools/refactor/syntax_check.py --changed`.
- One closing gate per slice, after its last commit: `python build.py --incremental --run-tests --skip-updates --concise`
  (fresh `build/packages/captureengine-setup-<version>.exe`, never `--skip-package`). Findings get
  follow-up fix commits, no history rewrite.
- Parsers and IPC boundaries (HTTP, JSON, agent protocol, launcher manifests) get a fuzz harness in
  the same commit: `python build.py --no-build --run-fuzz --fuzz-seconds 30 --skip-updates --concise`.
- Before closing a slice: `python tools/check_module_boundaries.py`, `python tools/check_cengine_exports.py`,
  `python tools/manage_changelog.py --validate`. Lint (`--no-build --lint`) once per slice, after a full product build.
- Every commit that adds behaviour adds its regression tests and its log lines (§11). No sleeps or
  timing assumptions in tests: inject clocks, transports and facades.

---

## 1. Decisions

| Topic | Decision | Rejected, and why |
| --- | --- | --- |
| Host | Browser tab served by a loopback server inside `captureengine.exe`, started on demand. | WebView2 window: would remove the port/auth machinery and give a real window, but is not chosen now. The assets stay host-agnostic (all I/O through `js/api.js`, no reliance on cookies in JS) so a WebView2 host can be added later. |
| Settings semantics | Runtime-owned schema (`common/config/config_schema*`), exported by `cengine.dll`. | JS defaults/ranges (DR-5/DR-31: one owner). |
| Settings layout and wording | Web UI owns placement, tier, widgets, labels and help text (`frontend/webui/assets/layout/`). | Layout in the runtime schema: `ce_settings_describe` is public ABI, so page layout would become an SDK contract and every UI tweak would rebuild `cengine.dll`. |
| Work on user paths | One **desktop-user agent** process (`captureengine.exe --ce-webui-agent`, frontend-owned) does file actions, folder picker, thumbnails, media probing/remux, game discovery and (when elevated) launches. | Per-call impersonation in the tray process: shell thumbnail handlers and manifest parsers would run inside the tray process, and HKCU/LOCALAPPDATA are wrong under over-the-shoulder elevation. |
| Overlay preview | Runtime renders BGRA pixels with the shared CPU overlay renderer; the browser paints them on a canvas. | PNG via WIC in `cengine.dll`: WIC PNG code lives only in `captureengine/media/screenshot_encoding.cpp` *(verified)*, which the runtime may not include; encoding is wasted work. |
| Game launch | The server resolves a profile's `launch=` value. Not elevated: existing `ce_target_launch` (`include/cengine/cengine.h:153` *(verified)*). Elevated: the agent starts it as the desktop user, and CaptureEngine's normal process detection injects. | A new `ce_target_launch_profile` (duplicates `ce_target_launch`); launching a user-writable command elevated (privilege escalation, see invariant 4). |
| Hotkey recording | Runtime keyboard hook in a capture mode that swallows keys. | Browser `keydown`: cannot see Win combinations, PrintScreen key-down or browser-reserved keys, and names keys differently from the runtime. |
| Media playback | Native MP4/MOV via `Range`; everything else as fragmented-MP4 segments over MSE, produced by the agent on demand. | Full-file remux cache: duplicates multi-GB files. |
| Encoders | The UI and agent never invoke a video encoder (HW or SW). | Thumbnail/preview transcodes would compete with recordings for NVENC/AMF/QSV, and `libaom_av1`/`libsvtav1` are CPU-heavy. |

---

## 2. Invariants (every commit)

1. **Boundaries.** `frontend/**` includes only `frontend/**`, `include/cengine/**`, system and third-party
   headers (`tools/module_boundaries.json`). Third-party headers such as FFmpeg's are not module edges
   (`tools/check_module_boundaries.py`, `include_edges`) *(verified)*. `captureengine/app/main_entry.cpp ->
   frontend/app/frontend_main.h` is an existing exception (M7) *(verified)*: reuse it, add no new exception.
   `*_internal.h` headers are includable only from their own directory.
2. **One runtime per session (DR-7, DR-48).** The web server talks to the runtime through a narrow
   `RuntimeFacade`; tests use an in-memory fake and test-only window class / message / pipe names.
3. **Public C API (DR-14).** Fixed-width types, `#define` constants, `struct_size` extent copies like
   `ce_runtime_get_status` (`cengine.h:136-139` *(verified)*), `CE_E_BUFFER_TOO_SMALL` (`-14`) plus
   `*needed` for variable output. No floats (the header has none *(verified)*). Every export in header
   order in `runtime/api/cengine.def`. No JSON **parser** in `cengine.dll` (a writer is fine).
   App-only features (agent, discovery, media library) never enter the public ABI (DR-12).
4. **No privilege escalation.** `config.ini` is user-writable (`common/config/config.cpp:401`,
   `GrantUsersModify`) *(verified)* and "Launch elevated" runs the tray process as administrator
   (`captureengine/elevation/startup_control.cpp:360`) *(verified)*. Therefore every read, write, delete,
   rename, folder pick, thumbnail, media parse, registry scan or launch that takes a user-chosen path
   or command runs in the agent as the desktop user. The tray process never acts on agent data with
   its own privileges.
5. **No video encoding** from the UI path. Audio-only CPU transcodes (ALAC/PCM to AAC/Opus) are allowed.
6. **XSS.** DOM text only via `textContent`/properties; `innerHTML`, `outerHTML`, `insertAdjacentHTML`,
   `document.write`, `eval`, `new Function` and inline event handlers are forbidden and linted (§12).
   Benchmark `.html` files are never served as `text/html`.
7. **Autostart compatibility.** `kApplicationAutostartArguments = L"--autostart"`
   (`common/setup/startup_policy.h:194`) and its comparisons (`captureengine/elevation/startup_autostart.cpp:131`,
   `:293-295`) *(verified)* stay byte-identical.
8. **No capture impact.** Server and agent work never runs on capture, encode or hook threads; server
   threads run below normal priority; SSE status is coalesced (≤ 4 Hz).
9. **File size.** ≤ 800 lines (target 750) for C++, Python, `llm-wiki/**/*.md`, and (new) web assets.
10. **PE budgets.** `.data` ≤ 256 KiB, `.tls` ≤ 16 KiB (`tools/verify_pe_hardening.py:30-31`) *(verified)*;
    web assets ship as read-only `RCDATA`.

---

## 3. Architecture

```
Browser tab --HTTP/1.1 + SSE, 127.0.0.1:<ephemeral>--> captureengine.exe (tray process)
                                                        frontend/webui  --C API-->  cengine.dll (runtime)
                                                        frontend/webui  --named pipe-->  captureengine.exe --ce-webui-agent
                                                                                          (desktop user, medium IL)
```

| Directory | Owns |
| --- | --- |
| `frontend/webui/` | HTTP parser, JSON reader/writer, auth, request gate, server loop, SSE hub, routes, prefs, asset lookup, `RuntimeFacade` (+ fake), agent client. |
| `frontend/webui/assets/` | `index.html`, `styles/*.css`, `js/*.js`, `layout/settings_layout.json`, SVG icons. |
| `frontend/agent/` | Agent main, protocol codec, pipe server side, file actions, folder picker, launches, thumbnails, media probe/fMP4 segmenter (FFmpeg), discovery parsers and scanner. |
| `common/config/` | `config_defaults.h`, `config_schema*.{h,cpp}`. |
| `common/overlay/` | The CPU overlay core moved out of `hook/overlay/` (Slice 1D). |
| `runtime/api/`, `runtime/core/` | New C API (§6). `runtime/api/` may include only `runtime/api/`, `include/cengine/`, `runtime/core/core.h`, `common/logging/`, `common/platform/` *(verified)*: implementations live in `runtime/core/`. |
| `runtime/desktop/hotkey_input_hook.*` | Hotkey capture mode. |

**Threads (tray process):** one server thread (`WSAPoll` over listener + clients, deadline-driven), two
workers for blocking runtime calls and agent round-trips, one agent-pipe reader. Below-normal priority.

**Agent dispatch:** `main_entry.cpp` checks the exact token `--ce-webui-agent` next to the existing
`--ce-service-*` checks *(verified, lines 14-17)* and calls `ce::frontend::RunWebUiAgent()` declared in
`frontend_main.h`. Do not use `--mode=`: `role_host::TryRun` owns that namespace.

---

## 4. Process lifecycle and command line

### 4.1 Launch matrix

| Launch | Behaviour |
| --- | --- |
| No arguments, not running | Start; after `CE_RUNTIME_READY` open the UI if `[UI] open_on_launch=true` (default). |
| No arguments (or only `--ui`), already running | `TryWakeRunningFrontend` posts the wake message before `Bootstrap()` (no UAC prompt) and exits 0; the running instance opens the UI. |
| `--ui` | As above, and opens the UI even when `open_on_launch=false`. |
| `--autostart`, `--silent` | Start silently in the tray; never open the UI. |
| `--restart-from-pid=` | **Never wakes.** `frontend/app/driver_prompts.cpp:40` restarts with it while the old tray window still exists; `frontend_main.cpp:195` waits for that instance *(verified)*. |
| `--launch`, `--auto-record=`, `--config=`, `--list-monitors`, `--license`, `--ce-*`, `--mode=` | Never wake; keep today's behaviour (a second runtime still gets `CE_E_BUSY` and the "already running" box, `frontend_main.cpp:255` *(verified)*). Never auto-open the UI. |

### 4.2 Parsing rules
- `--ui`, `--silent`, `--autostart` are exact, case-insensitive argv tokens and count only **before**
  `--launch` (which takes the rest of the line, `frontend/app/command_line.h`) *(verified)*.
- Golden tests in `tests/test_frontend_command_line.cpp` *(verified exists)*: each new token, each token
  appearing inside a `--launch` tail, and every exclusion row above.

### 4.3 Wake message
- `RegisterWindowMessageW(L"CaptureEngine_OpenUi")`, posted to the session's `CaptureEngineTray` window
  (`frontend/tray/tray.cpp:52` *(verified)*); `ChangeWindowMessageFilterEx(..., MSGFLT_ALLOW)` so a
  medium-IL launch reaches an elevated tray; 500 ms debounce on the receiver. Class and message names
  are injectable for tests.

### 4.4 Tray
- Left click opens the UI (today it opens `config.ini`, `tray.cpp:332` *(verified)*).
- Menu: **Open CaptureEngine** (default, bold) on top; keep **Open config** for INI users; the rest unchanged.

### 4.5 `[UI]` section
`open_on_launch=true` and `show_config_keys=false` are new schema keys. The frontend reads them with
`ce_settings_get` after READY (DR-31), never from the file.

---

## 5. Server, authentication and transport

### 5.1 Secrets (per server spin-up, `BCryptGenRandom`)
`sessionPrefix` 12 bytes (24 hex), `cookieValue` 32 bytes, `csrfToken` 32 bytes. Bootstrap tokens:
32 bytes each, single-use, 300 s TTL, up to 4 pending (one per "Open" click).

### 5.2 Handshake
1. Open: `OpenForDesktopUser("http://127.0.0.1:<port>/s/<prefix>/auth?token=<t>")`.
2. `GET /s/<prefix>/auth`: Host check; constant-time token match; unused; age ≤ 300 s. Success: consume,
   `302 Location: /s/<prefix>/`, `Set-Cookie: ce_sid=<cookieValue>; HttpOnly; SameSite=Strict; Path=/s/<prefix>/`.
   Failure: `410 Gone` with a self-contained page "This link has expired. Click the CaptureEngine tray icon to open it again."
3. The path-scoped cookie is the fix for cookies ignoring ports: browsers send it only to `/s/<prefix>/…`.

### 5.3 Request gate (every route but `/auth`)
`Host == 127.0.0.1:<port>` verbatim; `Origin`, if present, `== http://127.0.0.1:<port>`; cookie matches
(constant time); mutating methods also need `X-CE-CSRF` (from `GET …/api/v1/session`). Limits: request
line 8 KiB, headers 16 KiB / 64 lines, JSON bodies 64 KiB, INI import 2 MiB, no `Transfer-Encoding`,
32 connections, 10 s to complete headers (deadline in the poll loop, injected clock in tests).

### 5.4 Response headers
`Content-Security-Policy: default-src 'self'; img-src 'self' data: blob:; media-src 'self' blob:; object-src 'none'; base-uri 'none'; form-action 'self'; frame-ancestors 'none'`
(no `'unsafe-inline'`: styles set through `element.style` are not affected by CSP), `X-Content-Type-Options: nosniff`,
`Referrer-Policy: no-referrer`, `Cross-Origin-Opener-Policy: same-origin`, `Cache-Control: no-store` on `/api/*` and `/auth`;
assets `Cache-Control: max-age=31536000, immutable` under content-hashed names.

### 5.5 Idle state machine (unit-tested with a fake clock)
`PendingAuth` (any unexpired unused token) → timer disarmed. `Active` (SSE clients > 0) → disarmed.
`IdleCountdown` (no pending token, no clients) → after 60 s close the listener, join threads, free state,
and stop the agent. SSE sends `: ping` every 15 s; a failed send drops the client.

### 5.6 SSE
One stream per tab group via `js/sse_worker.js` (`SharedWorker`, `BroadcastChannel` fallback). Events:
`status` (coalesced ≤ 4 Hz), `settings` (revision change), `recording`, `replay`, `screenshot`, `toast`,
`hotkey`, `agent`. On disconnect the page shows "CaptureEngine closed this page after a minute without use.
Click the tray icon to open it again."

### 5.7 UI preferences
`%LOCALAPPDATA%\CaptureEngine\webui_prefs.json`: `theme` (`system|dark|light`), `sidebar` (`auto|rail|full`),
`lastPage`. Origins change per launch, so nothing persistent lives in `localStorage`.

---

## 6. Runtime C API additions (v2.3)

Version rule: the first commit that adds an export bumps `CE_API_VERSION_MINOR` 2 → 3
(`cengine.h:34` *(verified)*); later slices add to 2.3 only while no stable release shipped it, else 2.4.

```c
/* 6.1 Recording telemetry: APPENDED to ce_status_info_t (extent copy keeps old clients working). */
    int64_t  recording_elapsed_us;
    uint64_t recording_bytes;
    uint32_t recording_bitrate_kbps;
    uint32_t video_frames_dropped;
    uint32_t video_frames_repeated;
    uint32_t replay_fill_permille;      /* 0..1000 */
    uint64_t output_free_bytes;         /* volume of the active output folder */

/* 6.2 Hooked target */
#define CE_GRAPHICS_API_NONE 0 /* ... D3D8, D3D9, D3D10, D3D11, D3D12, VULKAN, OPENGL, DDRAW */
#define CE_FG_NONE 0           /* ... DLSS, FSR, XEFG, SMOOTH_MOTION */
typedef struct ce_target_info {
    uint32_t struct_size;
    uint32_t pid;
    char     process_name[256];         /* UTF-8 */
    char     profile_name[256];         /* UTF-8, "" = global */
    int32_t  graphics_api;              /* CE_GRAPHICS_API_* */
    int32_t  fg_kind;                   /* CE_FG_* */
    uint32_t fg_factor;                 /* 1 = no generation */
    uint32_t fps_milli;                 /* presented fps x 1000 */
    uint32_t injected;                  /* 0/1 */
    uint32_t overlay_visible;           /* 0/1 */
    uint32_t benchmark_active;          /* 0/1 */
} ce_target_info_t;
CE_API ce_status_t ce_runtime_get_target(const ce_runtime_t* rt, ce_target_info_t* out); /* CE_E_NOT_FOUND = none */
CE_API ce_status_t ce_runtime_get_recent_targets(const ce_runtime_t* rt, ce_target_info_t* items, uint32_t item_size,
                                                 uint32_t capacity, uint32_t* count);    /* newest first, max 32 */

/* 6.3 Settings introspection (UTF-8 JSON; *needed includes the terminator; retry on CE_E_BUFFER_TOO_SMALL). */
CE_API ce_status_t ce_settings_describe(char* json, size_t capacity, size_t* needed);              /* no runtime */
CE_API ce_status_t ce_settings_snapshot(ce_runtime_t* rt, char* json, size_t capacity, size_t* needed);
CE_API ce_status_t ce_settings_remove_section(ce_settings_edit_t* edit, const char* section);
CE_API ce_status_t ce_settings_parse_import(ce_runtime_t* rt, const char* ini, size_t length,
                                            char* json, size_t capacity, size_t* needed);
typedef struct ce_resolved_paths {
    uint32_t struct_size;
    char config_path[1024], output_dir[1024], replay_dir[1024], screenshot_dir[1024],
         benchmark_dir[1024], session_log_dir[1024];
} ce_resolved_paths_t;
CE_API ce_status_t ce_settings_get_resolved_paths(const ce_runtime_t* rt, ce_resolved_paths_t* out);

/* 6.4 Hotkey capture */
#define CE_EVENT_HOTKEY_CAPTURED 13     /* 11 and 12 are taken (cengine.h:166-167). data.hotkey_captured.combo:
                                           const char*, config text, "" = canceled/timeout */
CE_API ce_status_t ce_hotkey_capture_begin(ce_runtime_t* rt, uint32_t timeout_ms, ce_request_t* out); /* max 15000 */
CE_API ce_status_t ce_hotkey_capture_cancel(ce_runtime_t* rt);

/* 6.5 Devices (follow ce_enumerate_monitors' item_size/capacity/count contract, cengine.h:312-323) */
CE_API ce_status_t ce_enumerate_audio_endpoints(ce_audio_endpoint_info_t* items, uint32_t item_size,
                                                uint32_t capacity, uint32_t* count);
CE_API ce_status_t ce_enumerate_cameras(ce_camera_info_t* items, uint32_t item_size, uint32_t capacity,
                                        uint32_t* count);
CE_API ce_status_t ce_enumerate_encoders(ce_encoder_info_t* items, uint32_t item_size, uint32_t capacity,
                                         uint32_t* count);

/* 6.6 Pixels (straight-alpha BGRA, top-down) */
typedef struct ce_image {
    uint32_t struct_size;
    uint32_t width, height, stride;
    uint8_t* pixels;                    /* caller-owned */
    size_t   capacity;
    size_t   needed;                    /* set by the runtime */
} ce_image_t;
#define CE_OVERLAY_SAMPLE_NORMAL 0
#define CE_OVERLAY_SAMPLE_FRAME_GENERATION 1
#define CE_OVERLAY_SAMPLE_ENCODER_OVERLOAD 2
CE_API ce_status_t ce_overlay_render_preview(ce_runtime_t* rt, const ce_settings_edit_t* draft /* NULL = saved */,
                                             int32_t sample, uint32_t game_width, uint32_t game_height,
                                             ce_image_t* out);
CE_API ce_status_t ce_camera_preview_frame(ce_runtime_t* rt, const char* device, ce_image_t* out);
                                             /* CE_E_BUSY while recording or replay buffering own the camera */
```

`ce_settings_describe` JSON (one entry):
`{"section":"Overlay","key":"position","type":"enum","default":"TopLeft","values":["TopLeft","TopRight","BottomLeft","BottomRight"],"flags":["profile","live"],"depends_on":{"key":"Overlay.enabled","values":["true"]}}`.
`ce_settings_snapshot` JSON: `revision`, `values` (stored text per `Section.key`), `profiles` (name,
selectors, `launch`, `injection` = `safe|injected` computed by the runtime, overrides), and
`effective[profile]` values with `origin` = `default|global|profile`.

---

## 7. Settings model

### 7.1 One copy of defaults
`common/config/config_defaults.h`: `constexpr` defaults and bounds used by both `config_load_*.cpp`
and the schema. Pure refactor commit; loader behaviour byte-identical.

### 7.2 Schema entry (semantics only)
`section, key, type (bool|int|float_text|string|enum|path|hotkey|list), default, min, max, values, aliases,
depends_on {key, values}, flags`. Flags: `kProfileOverridable`, `kAntiCheatSensitive`, `kSecret`,
`kAppliesLive`, `kRequiresAppRestart`, `kRequiresGameRestart`. Dynamic patterns: `[Profile.*]`,
`[SystemAudio.1..8]`, `[Microphone.1..8]` (`config_load_audio.cpp:38`, `:82` *(verified)*), legacy aliases
(`[Audio.N]`, `[AppAudio.N]`). Profile overrides are `Section.key=value` inside `[Profile.<name>]`
(`config.ini.template` around line 1210; `ConfigLookupTracker::KnowsAsProfileOverride`) *(verified)*.
Split by area to stay under 750 lines (`config_schema_capture.cpp`, `…_output.cpp`, `…_overlay.cpp`, `…_tweaks.cpp`).

### 7.3 Drift tests (`tests/test_config_schema_completeness.cpp`)
1. Every pair the loader notes in `ConfigLookupTracker` (`common/config/config_unknown_keys.h:33`) is in
   the schema, and every schema key is noted.
2. An empty config loads every value equal to its schema default.
3. Out-of-range and invalid values produce the diagnostics the schema declares.
4. Every key in `captureengine/config.ini.template` (commented or not) shows the schema default.

### 7.4 Layout file and its completeness test
`frontend/webui/assets/layout/settings_layout.json`: pages → tabs → cards → rows. Row:
`{"key":"Overlay.position","tier":"basic","widget":"segmented","label":"Screen corner","help":"…","value_labels":{"TopLeft":"Top left"}}`.
`tests/test_webui_settings_layout.cpp` (tests may include everything) loads the JSON with
`frontend/webui/webui_json` and the schema: every schema key placed exactly once (or listed in an
explicit `hidden` array with a reason), no unknown keys, every enum value labelled.

### 7.5 Edit flow
Draft lives in the browser store. Live previews send the draft to `POST …/api/v1/draft`; the server keeps
one `ce_settings_edit_t` per tab (discarded on Apply, Discard, or 10 min idle). Apply posts the change set
with `base_revision`; mismatch → `409` and a conflict banner (Reload / Keep mine). Commit diagnostics map
to rows by `Section.key`.

---

## 8. Desktop-user agent

- **Start.** Not elevated: `CreateProcessW` of our own exe. Elevated: through the desktop shell, the route
  `OpenForDesktopUser` already uses (`desktop_user_open.cpp:102`, `GetShellWindow`) *(verified)*, so the
  agent runs at medium IL as the person at the desktop. Arguments: `--ce-webui-agent --pipe=<name> --nonce=<hex> --parent=<pid>`.
- **Pipe.** Created by the tray before the start: `\\.\pipe\CE_WebUiAgent_<random>`, `FILE_FLAG_FIRST_PIPE_INSTANCE`,
  `PIPE_REJECT_REMOTE_CLIENTS`, DACL = desktop user SID + tray user. On connect: nonce match,
  `GetNamedPipeClientProcessId` image path equals our exe. Threat model: the agent has the desktop
  user's rights only; the tray never performs a privileged action based on agent data.
- **Lifetime.** The tray assigns the agent to a kill-on-close job with a 1 GiB commit limit (an elevated
  tray can open the medium-IL agent); the agent also exits when `--parent` ends. Started on first need,
  stopped with the server. A crash is logged with its exit code; restart at most once per 10 s; the
  failing item shows "Could not read this file".
- **Protocol.** `frontend/agent/agent_protocol.{h,cpp}`: length-prefixed frames (≤ 4 MiB), request id,
  op, fixed fields, UTF-8 strings with bounds. Fuzzed (`tests/fuzz/fuzz_webui_agent_protocol.cpp`).
- **Ops.** `open_for_read` (agent opens as the user, tray `DuplicateHandle`s it out of the agent: no
  bytes through the pipe, access checked as the user), `list_folder`, `rename`, `recycle`
  (`IFileOperation`), `reveal`, `open_external` (`ShellExecuteW`, the "open" verb), `pick_folder`
  (`IFileOpenDialog`), `launch` (URI via `ShellExecuteExW`, exe via `CreateProcessW`), `thumbnail`,
  `probe_media`, `media_segment`, `discover_games`, `find_game_executable`.
- **Path confinement.** Media and benchmark ids are opaque; the agent opens the target, resolves it with
  `GetFinalPathNameByHandleW`, rejects reparse points, and requires the result under one of the
  resolved roots from `ce_settings_get_resolved_paths`.

---

## 9. Visual design system

### 9.1 Tokens
| Token | Dark | Light |
| --- | --- | --- |
| canvas / card / elevated | `#0C0E12` / `#13161C` / `#1B1F28` | `#F6F7F9` / `#FFFFFF` / `#EFF2F6` |
| border | `#262C38` | `#D8DFE9` |
| text / muted | `#EDF0F5` / `#8D96A5` (6.1:1 on card) | `#111827` / `#475569` |
| accent (fill, white text) | `#2563EB` (5.2:1), hover `#1D4ED8` | same |
| accent text on canvas | `#60A5FA` | `#1D4ED8` |

### 9.2 Status colours: one meaning each, always with an icon or text
| Meaning | Dark | Light | Shape |
| --- | --- | --- | --- |
| Recording, errors | `#E5484D` | `#DC2626` | filled dot / error icon |
| Injected (anti-cheat notice) | `#E5A00D` | `#B45309` | shield |
| Safe / healthy | `#30A46C` | `#047857` | check |
| Replay buffer | `#38BDF8` | `#0369A1` | ring |
| Modified | accent | accent | small dot + "Modified" in the row's reset tooltip |

Amber means injection only; "modified" uses the accent, so the two never look alike.

### 9.3 Type, spacing, motion
`system-ui` (Segoe UI Variable on Windows 11), 13/14 px body, 12 px meta, 20/24 px headings;
`font-variant-numeric: tabular-nums` for all telemetry. 4 px grid; radii 6 (controls) / 10 (cards).
Dark elevation through borders, not shadows. Motion 120–160 ms ease-out; `prefers-reduced-motion`
removes pulses and slides. Focus: 2 px accent ring, 2 px offset, on `:focus-visible`.

### 9.4 Layout and breakpoints
≥ 1280 px: full sidebar (220 px). 960–1279 px: icon rail (56 px) with tooltips. < 960 px: rail, and
preview panes stack above their controls. Content max width 1120 px; settings pages use two columns
of cards ≥ 1100 px content width, one below.

### 9.5 Components
Grouped rows inside cards (hairline dividers, label left, control right, help text under the label);
segmented control; toggle; select with friendly value labels; number with unit suffix; path picker
(agent); hotkey field (runtime capture); matrix (audio routing, DLSS presets); collapsed **Expert**
accordion with an "N changed" count; sticky apply bar; toast; banner; command palette.

### 9.6 Copy rules
Sentence case. No API names, ports, revisions, file-format jargon or INI keys in the UI; INI keys only in
row tooltips and when **Show config keys** is on. Friendly values (`dxgi_dup` → "Desktop Duplication
(whole monitor)"). Units always shown. Errors say what happened and what to do.

### 9.7 Icons
One SVG set, 16 px, 1.5 px stroke, `currentColor` (`js/icons.js`); no Unicode glyphs or emoji.
Tray icons (Standalone track): idle is **neutral** (platinum viewfinder, no colour); recording adds a
red dot; replay a sky ring; shutting down a hollow frame. Check legibility at 16/20/24 px on light
and dark taskbars before committing.

---

## 10. Pages (information architecture)

| Nav | Sub-tabs | Content |
| --- | --- | --- |
| **Home** | – | Hero: state, timer, file size, bitrate, free space and time left, dropped/repeated frames, replay fill; hooked game card (API, frame generation, fps, injected/safe); quick launch; recent captures with thumbnails; setup health. |
| **Games** | – | Profiles: selectors, `launch`, capture route, anti-cheat posture, override count; Add game (Installed, Recently detected, Running windows, Manual). No settings here: the scope switcher edits overrides. |
| **Recording** | Capture & video · Replay buffer · Face camera · Streaming | Monitor picker, encoder (with friendly auto explanation), replay size estimator, camera placement with runtime preview frame, masked stream key. |
| **Audio** | Sources & tracks · Format · Sync (Expert) | Routing matrix with same-track warning. |
| **Overlay** | In-game · Desktop indicator · Sensors | Sticky preview (sample switcher, backdrop: dark, bright, checker, or one of the user's screenshots). |
| **Enhancements** | Graphics & pacing · DLSS & Streamline · Unreal Engine 5 · Third-party tools | Preset matrix, UE5 ladder, ordered DLL list. |
| **Library** | All · Recordings · Replays · Screenshots | Slice 2. |
| **Benchmarks** | – | Slice 3. |
| **Settings** | Appearance · Hotkeys & startup · Backup & logs | Theme, config keys toggle, platform setup, hotkeys, export/import, raw `config.ini` (read-only), logs, "Copy diagnostic summary" (redacted). |

Every settings page has the scope switcher "Editing: Global ▾" (lists profiles); inherited values show
muted with "From global", overridden ones show "Override" and a reset button.

**First run** (no `[UI] first_run_done`): output folder, encoder (auto, explained), hotkeys overview,
platform setup offers (elevation service, PawnIO), Done. **Empty states** for every list. **Toasts** for
replay saved / screenshot taken / recording finalized with Open and Show in folder.

---

## 11. Logging

Through the frontend's existing log (`FrontendLog`, `frontend/app/frontend_main.cpp:30`, attached to the
runtime log) *(verified)*. The frontend cannot include `common/` (no `ce::log_meter::ChangeGate`): add
`frontend/app/log_change_gate.h` with the same log-on-change-count-repeats semantics and a test. Single
lines, stable prefixes; never log tokens, cookies, CSRF values, stream keys or full URLs with a token.

| Prefix | Events |
| --- | --- |
| `[WebUI]` | listen (port), open requested (source: tray/wake/launch), idle shutdown (uptime, requests, peak clients), prefs read/write failure |
| `[WebUI.Auth]` | token issued/consumed/expired; rejections by reason (host, origin, cookie, csrf, token) via change gate with counts |
| `[WebUI.SSE]` | client count changes (gated), dropped client, coalesced-event summary every 60 s while active |
| `[WebUI.Settings]` | apply (n keys, revision a→b), conflict, diagnostics count |
| `[WebUI.Agent]` | start (elevated route or direct), connect, nonce/image mismatch, exit code, restart, op failures by op (gated) |
| `[WebUI.Discovery]` | per launcher: found n, skipped n (reason), time ms |
| `[Hotkey]` | capture begin/end/timeout (runtime side) |

---

## 12. Test infrastructure

- **C++ (gtest):** HTTP parser, JSON, auth and request gate (every rejection), idle state machine (fake
  clock), SSE hub, routes over `FakeRuntimeFacade` + `FakeAgent`, agent protocol, discovery parsers,
  layout completeness, command line, wake message, C API (schema JSON well-formed, snapshot revision,
  remove_section, preview pixel hash vs. the hook's renderer on the same draw list).
- **Fuzz:** `fuzz_webui_http.cpp`, `fuzz_webui_json.cpp`, `fuzz_webui_agent_protocol.cpp`,
  `fuzz_game_manifests.cpp`, each with `tests/fuzz/corpus/<name>/` and registered in `FUZZ_TARGET_CORPUS`
  (`tools/build/build_fuzz.py`, moved out of `build_packaging.py` on 2026-12-04).
- **Asset lint (always runs):** `tools/tests/test_webui_assets.py`: forbidden APIs (invariant 6), no
  inline handlers, no external URLs, every `textContent` sink, JS/CSS ≤ 800 lines. Register in
  `tools/python_tool_self_tests.py` (list at lines 33-53) *(verified)*; extend `FILE_SIZE_*` in
  `tools/build/build_tests.py:492-511` to `frontend/webui/assets/**/*.{js,css}` *(verified location)*.
- **Browser E2E:** `tools/tests/test_webui_e2e.py`, stdlib only (minimal RFC 6455 client for CDP), drives a
  Chromium-family browser found on the machine (Chrome, Brave, Edge; Edge is not installed on this PC
  *(verified)*) with a temporary `--user-data-dir`, against `webui_fixture_server.exe` (tests build:
  `frontend/webui` + fakes; prints `READY url=<bootstrap url>`, exits when stdin closes). Waits only on
  DOM state via CDP. Registered as a self-test; with no browser it is a unittest skip whose reason the
  closing report must quote. Security behaviour is **not** tested here (C++ covers it).

---

## 13. Slices and commits

### Standalone: icons (any time)
1. `assets/icon/captureengine_icon.svg`, `assets/icon/generate_icons.py` (stdlib, writes multi-size ICO:
   16, 20, 24, 32, 48, 64, 128, 256), regenerate `captureengine/icon_idle.ico`, `icon_recording.ico`,
   `icon_shutdown.ico`, add `icon_replay.ico`; `IDI_ICON_REPLAY 104` in `frontend/tray/tray_resources.h`
   *(currently 1, 102, 103 verified)*, `captureengine/captureengine.rc`; tray selects replay when the buffer
   runs without a recording. Test: icon-state selection. Review PNG renders at 16/20/24 px.

### Slice 1A: foundation and a live Home page
1. Command-line tokens + `TryWakeRunningFrontend` + wake message (receiver runs today's left-click
   action for now) + exclusions (§4.1) + tests (`tests/test_instance_wakeup.cpp`).
2. `[UI] open_on_launch`, `show_config_keys`, `first_run_done` in the loader and template.
3. `frontend/webui/webui_http.{h,cpp}` + tests + `fuzz_webui_http`.
4. `frontend/webui/webui_json.{h,cpp}` (depth ≤ 16, sizes bounded, UTF-8 validated) + tests + `fuzz_webui_json`.
5. `webui_auth.{h,cpp}` + `webui_request_gate.{h,cpp}` (socket-free) + tests for every rejection.
6. `webui_server.{h,cpp}` (poll loop, deadlines, SSE hub, idle machine; transport and clock injected) +
   `frontend/app/log_change_gate.h` + `[WebUI]` logging + tests.
7. `tools/build/pack_webui_assets.py` (content-hashed bundle, gzip, SHA-256 ETags) + `IDR_WEBUI_BUNDLE`
   in `captureengine/captureengine.rc` + `webui_assets.{h,cpp}` + build hook + asset lint self-test + size ratchet.
8. C API 6.1 + 6.2 (`runtime/core/` + `runtime/api/runtime_status.cpp`, def order, version 2.3) + tests.
9. `webui_runtime_facade.h`, production adapter, fake; routes `session`, `status`, `target`, `commands/*`.
10. Assets: shell, tokens, icons, SSE worker, Home page, paused and expired pages, prefs route;
    `frontend_main.cpp` wiring (open on READY per §4.1, tray click, wake); tray menu item.
11. `webui_fixture_server.exe` + `tools/tests/test_webui_e2e.py` (Home renders, theme persists, paused overlay).
12. Wiki: `llm-wiki/webui.md` (architecture, invariants, protocol, diagnostics), `repo-map.md`, `index.md`,
    `elevation-and-startup.md` (wake rules), `fuzzing.md`, `log/recent.md`.
Closing gate. Manual check by the user: elevated and non-elevated wake, autostart silent, driver-prompt restart.

### Slice 1B: schema and the settings engine
1. `config_defaults.h` extraction (pure refactor; existing config tests unchanged).
2. `config_schema*` + `tests/test_config_schema_completeness.cpp` (four checks, §7.3).
3. C API 6.3 (`ce_settings_describe`, `_snapshot`, `_remove_section`, `_get_resolved_paths`, `_parse_import`)
   + tests (JSON well-formed via the frontend reader in tests; escaping; retry contract).
4. `settings_layout.json` (all pages) + `tests/test_webui_settings_layout.cpp`.
5. `js/store.js`, `js/settings_view.js`, `js/rows.js` (widgets), scope switcher, inheritance display,
   Expert accordions, per-row reset; routes `schema`, `snapshot`, `draft`, `apply`.
6. Apply bar (`Ctrl+S`, diff popover, diagnostics on rows, `409` banner), command palette (`Ctrl+K`, labels,
   help, INI keys, actions; opens accordions and focuses the row).
7. Export/import (JSON or INI; secrets excluded unless ticked; import preview from `ce_settings_parse_import`).
8. E2E: render, scope switch, apply/discard, diagnostics, palette jump. Wiki: `configuration.md` (schema, `[UI]`).
Closing gate.

### Slice 1C: agent, devices, hotkeys, games and core pages
1. C API 6.4: hotkey capture mode in `runtime/desktop/hotkey_input_hook.*` (arms the low-level hook for
   the capture, swallows every key while armed so Ctrl+W or a CE hotkey cannot fire, Esc cancels,
   15 s cap) + `CE_EVENT_HOTKEY_CAPTURED` + tests with injected key events.
2. C API 6.5 + `ce_runtime_get_recent_targets` + tests.
3. Agent skeleton: `frontend/agent/` main, protocol, pipe (§8), start routes, job, parent watch,
   dispatch in `main_entry.cpp`, `FakeAgent`, `fuzz_webui_agent_protocol` + tests.
4. Agent file ops (`open_for_read`, `list_folder`, `rename`, `recycle`, `reveal`, `open_external`,
   `pick_folder`) + path confinement tests (reparse point, `..`, other root).
5. `launch=` profile key (loader, schema, layout) + agent `launch` + server launch route (§1 Game launch) + tests.
6. Discovery parsers: `vdf`, Epic `.item` JSON (reuse `webui_json`), XML subset (EA `installerdata.xml`,
   `MicrosoftGame.config`, `AppxManifest.xml`), Battle.net `product.db` (bounded protobuf wire reader);
   2 MiB file cap, depth ≤ 16 + `fuzz_game_manifests` + golden tests from synthetic fixtures.
7. Discovery orchestration in the agent: registry/store sources (Steam, Epic, Ubisoft, EA/Origin, GOG,
   Xbox/Game Pass, Battle.net), exe ranking (depth ≤ 3, no reparse traversal, filters `unins*`, `*redist*`,
   `crash*`, `dxsetup*`; prefers manifest exe, `*-Win64-Shipping.exe`, `*_x64.exe` under `Support64`,
   largest PE), generic anti-cheat markers → suggestion "Safe" + reason; cache + rescan + logging.
8. Pages: Games (+ Add game), Recording (+ `ce_camera_preview_frame`), Audio, Settings (Hotkeys uses
   capture), first-run wizard, toasts.
9. E2E for these pages; wiki (`webui.md` agent section, `configuration.md` `launch=`).
Closing gate. Manual: elevated tray launching a Steam URI and an exe profile; hotkey capture with a game running.

### Slice 1D: overlay preview and Enhancements
1. **Detach:** `hook/overlay/custom_overlay.cpp` uses `HookLogImportant` (lines 53, 60, 214) and
   `IsProcessTerminating` (line 29) from `hook/runtime/hook_common.h` (line 10) *(verified)*: replace with an
   injected log sink + lifecycle query set by the hook at init. Overlay tests unchanged.
2. **Move only** to `common/overlay/`: `custom_overlay.{h,cpp}`, `custom_font.{h,cpp}`,
   `overlay_layout_policy.h` (header-only), `overlay_font_policy.h`, `overlay_panel.{h,cpp}`,
   `overlay_panel_internal.h`, `overlay_panel_draw.{h,cpp}`, `overlay_cpu_raster.{h,cpp}`,
   `custom_overlay_cpu_raster_backend.h` *(all verified present)*. Update build lists
   (`tools/build/build_common.py`, `build_cengine.py`, `build_test_sources.py` *(verified present)*; find
   the hook DLL list too). `tests/test_overlay_panel_preview.cpp` *(verified present)* must pass unchanged.
3. C API `ce_overlay_render_preview` (+ deterministic samples in `common/overlay/overlay_preview_samples.cpp`)
   + tests (pixel hash against the hook-side draw list).
4. Overlay page (route returns raw RGBA with `X-CE-Width/Height`; canvas `putImageData`; 120 ms debounce)
   + Enhancements page (preset matrix, UE5 ladder, DLL list). E2E. Wiki (`overlay-rendering.md`: shared core).
Closing gate.

### Slice 2: Library
1. Agent `probe_media` (container, streams, codecs, duration, HDR flags; demuxers already built:
   `concat, matroska, mov, mp4`, `tools/build/build_ffmpeg.py:633` *(verified)*).
2. Agent `media_segment`: keyframe-aligned fMP4 init + media segments for a time range and a chosen
   audio track, or a CPU mix of all tracks; video and FLAC/AAC/Opus copied, ALAC/PCM to AAC. Server
   route streams them; `js/player.js` uses MSE with `MediaSource.isTypeSupported` and falls back to
   "Open in your video player".
3. Native MP4/MOV: `Range` (206) over a handle from `open_for_read`.
4. Agent `thumbnail` (`IShellItemImageFactory`, FFmpeg keyframe fallback; cache in the user's
   `%LOCALAPPDATA%\CaptureEngine\webui_cache\thumbs`, LRU 256 MiB).
5. Library page: grid, filters, HDR AVIF + SDR PNG pairs, lightbox, track switcher, rename, recycle,
   show in folder, open externally (the `open_external` op, `ShellExecuteW` with the "open" verb). E2E with
   fixture media. Wiki. Closing gate.

### Slice 3: Benchmarks
1. `hook/metrics/benchmark_html_report.cpp`: add `<script type="application/json" id="ce-benchmark-meta">`
   (API, frame generation, resolution, version, profile). Keep `const DATA = {…}` (line 329 *(verified)*).
   The `stats` block streams raw doubles (lines 349-366 *(verified)*): write non-finite values as `null`
   so neither the report's own script nor the extractor meets a bare `nan`/`inf`. Test with a NaN stat.
2. List and read via the agent; serve `text/plain`. `js/benchmarks.js` extracts the meta block or, for old
   files, the `const DATA` literal (bare keys and numbers: quote the keys, map `nan`/`inf` tokens to `null`,
   then `JSON.parse`; never `eval`) + header table.
3. Page: library table, compare 2–4 runs, KPI and delta table, canvas charts with synced crosshair,
   CSV/JSON export, open original. E2E. Wiki. Closing gate.

---

## 14. Stop and re-plan triggers

1. A change needs a new `module_boundaries.json` exception, or the frontend would need `common/`.
2. A verified anchor above no longer holds.
3. The overlay detach finds `hook/` dependencies beyond `hook_common.h` in the moved files.
4. A test or fuzz target still fails after two fix attempts.
5. A file would pass 750 lines and has no clean logical split.
6. Any step would run user-path work or a user-writable command with the tray's elevated token.

## 15. Open questions (user decisions)

1. Agent crash dumps: the agent cannot use the runtime crash handler (frontend cannot include `common/`).
   Accept "exit code logged, item marked unreadable", or give the agent a runtime-hosted dump route?
2. UI launches while elevated lose suspended early injection (the agent starts the game, detection
   injects). Acceptable, or should elevated launches be offered only for URI profiles?
3. Launcher discovery scope: all seven in Slice 1C, or Steam, Epic and "Recently detected" first?
4. WebView2 host later (§1 Host): keep the assets host-agnostic, or drop that requirement?
