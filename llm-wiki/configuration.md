# Configuration

Last cross-checked: 2026-12-05 (the settings schema and its flags, the families the schema spells as a pattern, the
API 2.3 introspection buffer contract and document shapes, and the [UI] keys)

Primary sources:
- `captureengine/config.ini.template`
- `captureengine/captureengine.rc`
- `common/config/config_resource.h`
- `common/config/config.{h,cpp}`
- `common/config/config_defaults.h`
- `common/config/config_schema.h`
- `common/config/config_schema_entries.h`
- `common/config/config_schema_internal.h`
- `common/config/config_schema.cpp`
- `common/config/config_schema_{capture,output,overlay,tweaks,audio,app}.cpp`
- `common/config/config_json.{h,cpp}`
- `common/config/config_load_core.cpp`
- `common/config/config_load_ue5.cpp`
- `common/config/config_load_overlay.cpp`
- `common/config/config_load_face_camera.cpp`
- `common/config/config_load_misc.cpp`
- `common/config/config_load_audio.cpp`
- `common/config/config_load_streaming.cpp`
- `common/config/face_camera_config.h`
- `include/cengine/cengine.h` (the settings and settings-introspection blocks)
- `runtime/api/settings_introspect.cpp`
- `runtime/core/settings_introspection.cpp`
- `frontend/webui/webui_settings_api.h`
- `frontend/webui/webui_ini_names.{h,cpp}`
- `frontend/webui/assets/layout/settings_layout.json`
- `frontend/app/frontend_main.cpp`
- `frontend/app/command_line.h`
- `common/logging/log_privacy.h`
- `captureengine/injection/inject_config.cpp`
- `captureengine/injection/inject_config_publication.cpp`
- `common/platform/monitor_selection.{h,cpp}`
- `common/capture/screen_grab_privacy.{h,cpp}`
- `captureengine/media/media_main.cpp`
- `captureengine/media/screen_grab_privacy_runtime.{h,cpp}`
- `tests/config_template.rc`
- `tests/test_config.cpp`
- `tests/test_config_ue5.cpp`
- `tests/test_config_override.cpp`
- `tests/test_config_hardware_sensors.cpp`
- `tests/test_config_ui_section.cpp`
- `tests/test_config_schema_completeness.cpp`
- `tests/test_config_schema_values.h`
- `tests/test_webui_settings_layout.cpp`
- `tests/test_monitor_selection.cpp`
- `testapp/run_tests.py`

## Summary

Vulkan admission preserves explicit selector denials through parent-renderer inheritance and persisted-list fallback.
The gate and full layer use `layer_participation::DecideParticipation`; a compatible host's explicit denial wins,
while an unmatched process can still use a persisted admission. `VulkanLayerParticipationTest` exercises the actual
negotiation unit with a published parent and child allow/deny policies (2026-10-31).

`captureengine/config.ini.template` is the only authored first-run configuration. The CaptureEngine executable embeds its exact UTF-8 bytes as `RCDATA`; `CreateDefaultConfig` writes that resource only when `config.ini` is absent. The unit-test executable embeds the same resource and proves the generated file is byte-for-byte identical to the source template. The integration-test harness also reads the same template when it must create a temporary config.

An existing `config.ini` is never merged or replaced automatically. Active values in the template define the fresh-user profile. Parser fallbacks for keys missing from an older file are compatibility behavior and can intentionally differ from that explicit fresh profile; changing the template therefore does not silently migrate existing installations. Template comments say what a setting does, needs and risks; implementation detail belongs in the topic pages (trimmed 2026-10-26 from 1370 to 1244 lines; the developer switches `overlay_observer_*` and `dx12_focus_analysis` are still read from `[Diagnostics]`/`[Overlay]` but no longer listed, and `tools/tracing/gpu_trace.py` inserts the latter under `[Overlay]` when absent).

## First-run creation invariants

- Product and tests compile the same `captureengine/config.ini.template` into their executable resource tables under `IDR_DEFAULT_CONFIG`.
- Creation uses `CREATE_NEW`, so simultaneous processes cannot overwrite a file another process just created.
- `CreateDefaultConfig(path)` (public in `config.h`, returns the Windows status) gives the new file the installer's
  Users Modify ACE (`common/platform/user_editable_access.h`) when the process is elevated; otherwise an elevated CE
  under Program Files would create a `config.ini` only administrators can edit. Unelevated creation is unchanged
  (no `WRITE_DAC` requested). Unelevated CE cannot create a file in Program Files at all: `SettingsStore` keeps the
  status from construction (the log does not exist yet) and its first `Poll` logs it once,
  `[Settings] config.ini is missing and could not be created (error=5, ...)`; setup recreates it.
  Tests: `tests/test_first_run_config.cpp`, `SettingsStoreTest.MissingFileThatCannotBeCreated...` (2026-10-21).
- No `config.ini` means the template's settings, on every route: `LoadDefaultConfigTemplate` (`config.h`) loads the
  embedded template without writing anything. `LoadConfig` uses it when the file is missing and creation failed (every
  role: media, inject, overlay policy); `SettingsStore` publishes it for any incoherent first read (missing, empty,
  changing). Before 2026-10-24 the store published bare `AppConfig{}` (no hotkey at all, fps 0, no output folder) and
  the roles got the parser's per-key fallbacks (start_stop F9, no screenshot key, empty output dirs): an install whose
  config.ini was deleted had dead Ctrl+9/Ctrl+0 (`20261024_192815`, `Global hotkeys started (owned=0/5 ...)`).
  The hook DLLs embed no template and keep the parser fallbacks (they log `[Config] ... this module embeds no
  template`); embedding it there would also let a game process create CE's config.ini. Log: `[Config] config.ini is
  missing and could not be created ...`, ChangeGate per creation error. Tests: `ExpectFreshInstallSettings`
  (`tests/test_config_shared.h`) over every fresh-install route, `TheEmbeddedTemplateLoadsCleanly...` (zero warnings).
- A deleted config.ini under Program Files is restored by the elevation service (2026-10-24): when creation fails
  with `ERROR_ACCESS_DENIED`, `SettingsStore` calls its injected restorer once at construction (synchronous, the service
  start can take up to 5 s); `runtime_create.cpp` injects `RestoreConfigThroughElevationService` only for the package's
  own `config.ini`. The service (`Operation::RestoreConfig`, `kConfigRestoreCapability`, no payload) writes its own
  embedded template (`elevationservice/service.rc`) into the folder its runtime was staged under
  (`ApplicationFolderForServiceExecutable`) via `CreateDefaultConfigInFolder`: folder opened no-follow and pinned (no
  `FILE_SHARE_DELETE`), refused when it is a reparse point, CREATE_NEW + `FILE_FLAG_OPEN_REPARSE_POINT`, final-path
  check of the new file (removed unfilled when misplaced), Users Modify entry. Skipped when the service preference is
  off (`ERROR_SERVICE_DISABLED`), unreachable (`ERROR_SERVICE_NOT_ACTIVE`) or older (`ERROR_NOT_SUPPORTED`).
  `CreateDefaultConfig` also opens no-follow now (an elevated run in a user-writable folder followed a planted link).
  Logs: `[Settings] config.ini was missing; the elevation service restored it (result=0, N ms)` or `service=<code>` in
  the creation warning. Tests: `SettingsStoreTest.AFolderThatRefusesTheFile...`, `FirstRunConfigTest.TheServiceRestore*`,
  `ALinkAtTheNameIsNeverFollowed` (fails without the flag). VALIDATED 0.1.7319 (`20261024_222619`): restored in
  31 ms, file byte-identical to the template, explicit Users Modify entry, owner Administrators (LocalSystem's).
- The tray's "Open config" opens the file through `frontend/app/desktop_user_open.cpp`: an elevated app hands it to
  Explorer's `IShellDispatch2::ShellExecute` so the editor runs unelevated as the desktop user (an elevated editor
  that saves by temp file + rename replaces `config.ini` and drops its Users ACE). Direct `ShellExecuteW` when not
  elevated, or as the logged fallback when no desktop shell answers. Log: `[Controller] Open config: ...`.
  Not covered by automated tests (it starts the user's editor); see `log/recent.md` 2026-10-21.
- Writing `config.ini` through the Settings API (`runtime/settings/settings_file_writer.{h,cpp}`): atomic replacement
  creates a `CREATE_NEW` + `FILE_FLAG_OPEN_REPARSE_POINT` temp file beside `config.ini` and renames it over the target,
  falling back to an undo-journaled in-place rewrite when the folder denies new files (unelevated under Program Files).
  Before `MoveFileExW`, atomic replacement copies any explicit ACEs or protected DACL from the target's no-follow handle
  onto the replacement handle while retaining parent-inherited ACEs, so an elevated Web UI save under Program Files
  never strips `config.ini`'s explicit `BUILTIN\Users` Modify ACE (`20261213_084545` -> `20261213_101002`, error 5 on
  subsequent unelevated save). When elevated (`openToUsers`) and the target's DACL was readable (or absent) and not
  protected/denied, if the replacement grants `BUILTIN\Users` read-only access without write (shared Program Files
  layout), it also restores `Users` Modify via `GrantUsersModify` without widening private user folders. Tests:
  `tests/test_settings_file_writer.cpp` (`AtomicReplacePreserves*`, `ElevatedReplace*`).
- A partial/failed write is removed. A missing resource fails safely and leaves ordinary parser fallbacks available; it does not synthesize a second hardcoded template.
- Any new or renamed documented option belongs in the template plus focused semantic tests. Do not reintroduce a raw config string in `common/config/config.cpp`.
- Options deliberately kept out of the user-facing profile, including compatibility-only VFR paths, remain parser-supported only when there is a specific reason.

## Current section layout and compatibility

- Fresh configs group capture selection in `[Capture]`, ordinary WGC behavior in `[WGC]` (including `wgc_same_device_capture`; it lives here, not in `[Diagnostics]`), file locations/container in `[Output]`, scaling in `[VideoScaling]`, UE engine overrides in `[UE5]`, NVIDIA runtime overrides in `[DLSS]`, audio timing in `[AudioSync]`, optional LibreHardwareMonitor overlay telemetry in `[HardwareSensors]`, in-game benchmark settings in `[Benchmark]` (start delay, duration, output directory, with hotkey under `[Hotkeys] benchmark=CTRL+7`), logging in `[Logging]`, and troubleshooting switches in `[Diagnostics]`.
- `[DesktopOverlay]` is the canonical name for the non-injected screen-corner window. `[Overlay]` remains the injected overlay. Any `[DesktopOverlay]` setting can be qualified inside a process-backed application profile, for example `DesktopOverlay.mode=1`.
- `[WindowHeartbeat] enabled=false` is an independent controller-side presentation-stall recovery. Process-backed profiles accept `WindowHeartbeat.enabled=true|false`; the global value supplies their default. Only this qualified profile key is read, so a legacy bare `enabled` cannot turn it on accidentally. While an enabled process has a background window, its DXGI Present calls are watched in the elevation service's display trace or a dedicated CE-owned trace session (`CE_PresentProgress_<pid>`, when running with administrator rights); a call open longer than `TdrDelay` gets a 1 px move-and-back, then a 1 px resize-and-back of the window. Title-only profiles are excluded. No injection route is added. See [window-heartbeat.md](window-heartbeat.md) for selection, lifecycle, diagnostics and limitations.
- `[Audio]` is the legacy section spelling of the single default render source (`[SystemAudio]`), and its values also supply the encoding defaults the numbered sources and profile-local audio inherit. `[SystemAudio]` and `[SystemAudio.N]` describe render-output sources; `[Microphone]` / `[Microphone.N]` describe inputs. New per-application audio belongs in the application's `[Profile.*]` section beside its video/injection route and setting overrides. `[AppAudio.N]` remains readable for existing configs.
- Existing locations remain aliases: `[General]`, `[Scaling]`, `[Screenshot]`, `[pseudo-overlay]`, `[Audio]` source keys, `[Audio.N]`, DLSS keys in `[Graphics]`, and `copy_queue_priority` in `[Performance]`. The new location wins when both are present, including an intentionally empty canonical value.
- Canonical profiles are named `[Profile.<label>]` sections with no fixed numeric limit; `[Profile.1]` remains valid. `process` selects by complete executable name or Windows image-path suffix, case-insensitively. A selector containing `/` or `\` matches a complete-component suffix (`Modded\game.exe` matches `D:\Games\Modded\game.exe` but not `NotModded\game.exe`); a full drive path matches only that installation. Longer path selectors win over shorter paths and name-only selectors, while name-only remains the fallback. A drive-letter path may be unquoted; quote it when combining it with `process:window:match` syntax. Selector and process identity text is UTF-8/UTF-16 end to end, not active-code-page text. `window_title` can refine the chosen window or stand alone for WGC/DXGI routing. `window_match=exact|contains|contains_or_class` controls only the title match; the last form also checks the window class. Injection and app audio require a process selector.
- `video_capture=inherit|inject|wgc|dxgi_dup|none` chooses the application's video source and determines normal DLL behavior. `inject` implies full injection for video, the injected overlay, and graphics overrides; it needs no second setting. WGC, DXGI Duplication, and `none` do not normally inject. `inherit` follows `[Capture] capture_method`; global `auto` normally resolves to injected capture. The older `global` and `default` values remain aliases for `inherit`.
- `dll_injection` is optional and only overrides that normal relationship. `always` also injects for WGC, DXGI Duplication, or a profile with no video so the injected overlay and graphics overrides remain available. `never` blocks injection; if the resolved video source is inject, the profile fails closed to no video route. `when_needed` remains accepted as an explicit spelling of the default source-driven behavior, but fresh examples omit it. A new profile that omits `video_capture` contributes no video target even with `dll_injection=always`; this keeps overlay-only profiles independent from video routing.
- A profile's `launch=` is the command that starts that game. The loader itself never starts a process; the web UI does, with the command the page sends: `POST /api/v1/commands/target/launch` takes that text as its `command` and performs it through the runtime when the tray is the user and, when the tray is elevated, hands it to the desktop-user agent instead. That agent exists whenever a page session does: `frontend/webui/webui_controller.cpp` starts it with the first page (`frontend/webui/webui_agent_session.{h,cpp}`, the roots from `ce_settings_get_resolved_paths`) and stops it with the session, so an elevated launch performs a real launch as the desk user and answers the pid and the canonical program. A session whose agent refused to start answers `501` with that reason, and a tray that never opened a page has no agent to ask (llm-wiki/webui.md, "The launch route and who performs it"). The line is still data here: the loader validates, expands and launches nothing. The settings snapshot does read it - it publishes the text as that profile's `launch` field (`frontend/webui/webui_settings_api.h`), so a settings page can show and edit it, and that published text is what the page normally sends back as the launch route's command. Reading a setting is where the loader stops, so the snapshot is provenance for the command, never a check on it. It is a property of the profile itself, like `process`: there is no global launch command, so it is read from that one section (`ReadVerbatimIniValueUtf8`, which answers the line text without the quote step below), never inherited, and declared in the schema's `[Profile.*]` family with `kGlobalOnly` - no `profile` flag, so no page offers it as an override. An absent line, an empty value, a value of blanks and a value of one empty quote pair (`launch=""`, the spelling a writer uses to clear a string) all mean "no command", and none of them is a diagnostic: keeping that pair would make a cleared line a command of two quote characters, which a launch refuses with `ERROR_INVALID_PARAMETER`, so the verbatim read answers an empty pair as the empty text while a pair with text between it keeps its quotes. The text is data: nothing validates it as a path, expands it or starts it, and it is never logged because a command line can carry a token. Quotes are where this key diverges from every other one. The ordinary read removes a pair of quotes that encloses the whole value, and its test is only whether the first and last character are the same quote: `launch="C:\Games\game.exe"` would lose the pair, and `launch="C:\Games\game.exe" -novid` would keep it by accident of its last character. A command line needs the pair, because that is what makes a quoted path one argument, so the launch line is read verbatim and keeps every quote the file spells: the first form reads back as `"C:\Games\game.exe"` where `window_title="My Game"` in the same section reads back as `My Game`. The verbatim read answers the file's own text in every encoding a `config.ini` is saved in: a UTF-16 file's BOM is detected the way the profile API detects it (`DecodeUtf16Bom`) instead of decoding its code units as active-code-page bytes, so a UTF-16 config keeps its launch line as it keeps every other key. Tests: `tests/test_config_profile_launch.cpp` (loader) and `tests/test_capi_settings_introspect.cpp` (the snapshot field).
- The older `injection_mode=capture|overlay|none` and `injection=normal|inject|overlay|none` spellings remain compatibility inputs with their exact historical behavior. `dll_injection` wins when both schemas are present. Legacy injection settings can still imply the inherited video route when `video_capture` is absent; legacy `[App.*]` sections still imply capture injection.
- Fresh configs no longer contain `[Injection] whitelist`, `overlay_whitelist`, or `wgc_window_detection`. The loader still reads them for compatibility and converts profile routes into the same internal runtime lists. A canonical profile removes legacy entries for the same process/window before its route is added, including a `none` route. Overlapping profiles are diagnosed and the later profile wins; a canonical profile wins over an overlapping legacy `[App.*]` section.
- The profile reference explains the source-driven default before the optional DLL override. Three commented examples cover DXGI Duplication plus DesktopOverlay/app audio with an optional `never` safety lock, injected video without a redundant DLL setting, and DXGI Duplication with `always` for the injected overlay/graphics overrides. They use distinct executable names and do not create active default profiles.

## The settings schema (2026-12-05)

`common/config/config_schema.h` is the one semantic description of every key the loader reads: one `SchemaEntry` per
`(section, key)` with the storage type, the text `config.ini` holds when the key is absent, an optional numeric window,
the closed set of values an enum accepts, the legacy spellings the loader still reads, the key a row only applies
under, and the flags a consumer owes. Six area builders fill it - `config_schema_{capture,output,overlay,tweaks,audio,
app}.cpp`, one area per file so no unit reaches the 800-line ceiling - and `config_schema.cpp` merges them: sort by
`(section, key)` compared the way a loader compares names (case-insensitively, one ASCII byte at a time), then drop a
repeated pair. That duplicate is why the drift suite counts declarations before the merge: after it, one of the two
descriptions would silently never apply. `FindSchemaEntry` answers one lookup, `IsSchemaSectionPattern` answers "is this
a family" (below), and `DescribeSchemaJson` is the single writer behind `ce_settings_describe`, so the C API and the
tests that exercise its buffer contract read one rendering.

The eight types are `bool`, `int`, `float_text`, `string`, `enum`, `path`, `hotkey` and `list`. `values` is reserved for
a vocabulary the product closes - one the config layer validates, or one it documents exhaustively (the container
names, the rate-control modes); an encoder name, an option list, an arbitrary `WxH` resolution or a vendor-SDK knob
whose accepted values move with the driver stays `string` and offers no choices. Every `default_text` is the text
`config_defaults.h` holds and the loaders normalize to, and a key whose default is derived from another key or from its
own section number carries none (`[SystemAudio.N] track`, a profile's `audio_track`).

What the schema deliberately does not say is wording, grouping, order or widgets. Placement is
`frontend/webui/assets/layout/settings_layout.json` - the pages, their rows and a `hidden` array with a reason per
unplaced key - so a page tweak never touches `cengine.dll` and `ce_settings_describe` never becomes a layout contract.
The two halves meet in `tests/test_webui_settings_layout.cpp`, described in [webui.md](webui.md).

### The loader stays authoritative

The schema describes; the loader decides. A key exists because some load path reads it, and the value an absent key
resolves to is what that path produces, so the schema is never the place to correct behaviour: the fix is the loader or
the expectation. Two failures follow, and they are different problems:

- a key a load reads that the schema does not describe is a setting no page can render and no export can validate. It
  is invisible rather than wrong, which is why finding it takes a generated document and not a review of the schema.
- a schema entry no load path reads is a promise to nobody: the page would draw a row whose value nothing consults.

`MergeAndSort` enforces neither direction beyond dropping a duplicate; the contract lives in
`tests/test_config_schema_completeness.cpp`, which compares the schema against real loads
(`LoadConfigFromDocument` plus the whole loaded `AppConfig`, rendered by `tests/test_config_schema_values.h`) instead of
against a second list of key names. A second list would only have to agree with itself.

### What the drift suite asserts

Five requirements, realised as nine cases in two fixtures (`ConfigSchemaCompleteness`, `ConfigSchemaData`). Each failure
names a drift, not a test.

1. Completeness in both directions (`ConfigSchemaCompleteness`). `EveryKeyALoadLooksAtIsInTheSchema` loads the shipped
   template twice - as it ships and with every commented example uncommented - for three process contexts (`""`,
   `game.exe`, `My Game`) and requires every `(section, key)` pair the load noted to resolve to an entry, plus more
   than 150 noted pairs so a load that stopped reading cannot pass as coverage. `EveryEntryIsReadBySomeLoadPath`
   generates the document from the schema itself: every key, every alias in the section the loader reads that alias
   from, the enabling key of each gated group, and one profile per `[Profile.*]` key, because several of them answer
   only when a sibling is absent (`dll_injection` before `injection_mode` before `injection`). Every entry has to be
   noted. A failure is a key one side knows and the other does not.
2. `EveryDefaultIsWhatAnAbsentKeyResolvesTo` loads two documents that differ only by one line writing the entry's own
   default back, and requires the loaded configuration and the diagnostics to stay identical. A failure means a page
   that writes the default back changes behaviour, or that the documented default is reported as a problem: either way
   the row lies about the file.
3. The entry's own data (`ConfigSchemaData`). `NoKeyIsDeclaredTwice` counts declarations before the merge.
   `DefaultsFitTheirTypeAndBounds` requires a non-empty name on both halves, an enum default that is one of its values,
   values only on an enum, numeric bounds that are numbers in order, and a numeric default inside them.
   `BoundsAgreeWithTheLoader` loads each bounded key at its minimum, at its maximum and one whole step outside each,
   and requires the bound itself to resolve as written and the value outside to end where an absent key ends or at the
   declared bound itself; a bound no reader can observe has to be listed in `kUnprobeableBounds` with its reason, and
   that table is cross-checked (the key must exist, carry a bound and have no reader) so it cannot silence a new one.
   `DependenciesNameAnExistingKey` requires `depends_on` to name a declared key with at least one value.
4. `TheShippedTemplateAgreesWithTheSchema` walks the shipped template, active and commented key lines alike, and
   requires every pair to be known and every active value to equal the schema default - unless the pair is listed in
   `kFreshProfileChoices` with the reason a user reads on a fresh install (16 entries: the Videos and Documents output
   folders, 125 Mbps with 200 Mbps peaks, limited range, 1080p downscale with the best filter, the CTRL+9/CTRL+8/CTRL+0/
   CTRL+Minus binds, the 20 px warning-only desktop indicator, and 60 fps with a doubled capture-sync multiplier). A
   profile example is exempt, because it demonstrates use and never states a default.
5. `EveryValueReaderNamesASchemaKey` requires each value reader of `tests/test_config_schema_values.h` to name a
   declared key, so a reader for a key that moved cannot quietly stop comparing anything.

The suite also refuses to pass on an empty schema: at least 300 defaults, 300 value readers, 40 numeric bounds, 250
template lines and 150 active template values have to be compared. Two consequences are worth knowing before touching
either side. A numeric bound is where the loader stops accepting the value, so the two cannot drift apart without the
test naming which one moved. And a deliberate fresh-profile divergence has to be recorded in `kFreshProfileChoices`
knowingly; changing the template alone fails the check, which is the point - the parser fallback and the fresh-install
profile may differ, but only on purpose.

State at 2026-12-05, so the next reader is not surprised by red output: five cases fail and are recorded in the merge
commit `5da36107` instead of being papered over. Three are in this suite - item 1 fails in both directions (legacy
`[General]` aliases the schema does not declare; the reverse direction counts an alias as unread) and
`[Injection] startup_creator_hosts` states a default an absent key does not resolve to - and two are in the
introspection suite (the per-profile snapshot and the import preview's warning severity). Each is drift to fix;
loosening an assertion to reach green would remove the only thing that keeps the two halves equal.

### The flags

Seven bits, and each names what a consumer owes rather than what the loader does. `ce_settings_describe` publishes them as
the strings a page reads.

- `profile` (`kProfileOverridable`, the builders' default) - the loader honours an override in `[Profile.<name>]`,
  written as `Section.key` or as the bare key. One flagged key takes the qualified form only: the loader reads
  `[WindowHeartbeat] enabled` inside a profile as `WindowHeartbeat.enabled` (`common/config/config_load.cpp`), so a
  bare `enabled=` there changes the heartbeat not at all - the flag says the key may be overridden in a profile, not
  that both spellings reach it. `kGlobalOnly` (0) marks the exceptions: the line-oriented compatibility lists, whose
  entries are lines of their own, and the `[Profile.*]` family's own keys, which have no global counterpart.
  `ce_settings_snapshot` carries in a profile's `effective` map only what that profile itself overrides, so a key
  absent from it is one the global answer applies to. Beside it a profile carries the loader's own decisions:
  `injection` (`safe`/`injected`, from `injectionMode`) and `capture` (its video source, `none` without a
  `video_capture` line).
- `anticheat` (`kAntiCheatSensitive`) - the key changes what is hooked or injected, so a consumer warns before it
  applies one. Today: the `[Injection]` compatibility lists, the `[ThirdParty]` DLL paths and custom list, the `[DLSS]`
  runtime path overrides with `streamline_upgrade`, and in a profile the `process` selector, `dll_injection`,
  `injection_mode`, `injection` and `video_capture`.
- `secret` (`kSecret`) - never exported and never logged. Today `[Streaming] url`, `server` and `stream_key`: `url`
  holds the key whenever a file states the ingest destination in full, `server` is a private endpoint, and joined they
  are the credential. What honours it today is the log path, not the schema: the loader writes
  `[LiveStream] ... endpoint=<redacted>`, and every libav* message is filtered through
  `ce::privacy::RedactStreamEndpointsForLog`, which keeps scheme and host and replaces everything from the first path
  separator. What does not exist yet is an export: `ce_settings_snapshot` returns the stored text as the file holds it,
  and the settings page indexes `flags` per row without acting on them. An export, a diff report or a log line added
  later has to consult this bit before it writes a secret out.
- `live` (`kAppliesLive`) - a reload applies it to something that keeps running: the overlay, the desktop indicator, the
  limiter, the graphics/DLSS/UE5 publication, the sensor service, logging.
- `app_restart` (`kRequiresAppRestart`) - read when the tray process starts again: `[UI] open_on_launch`,
  `[Runtime] isolated_helpers`.
- `game_restart` (`kRequiresGameRestart`) - read by the next hooked process: the `[ThirdParty]` DLL paths and custom
  list, and the `[DLSS]` runtime path overrides with `streamline_upgrade`.
- `needs_injection` (`kNeedsInjection`) - only the DLL inside the game reads it. A fact of the section, set by the
  builders' own `Make` for `[Overlay]`, `[FpsLimiter]`, `[Graphics]`, `[DLSS]`, `[UE5]`, `[ThirdParty]` and
  `[Benchmark]`; the settings page grays those rows out in a profile whose injection is off.
- A key with neither timing bit takes effect at its next use - the next recording, the next capture start - which is
  also why most keys carry neither.

### The families a page cannot name

Four section families are expanded by the loader, and the schema names the family once instead of every member:
`[Profile.<name>]` (with the legacy `[App.<name>]`), `[SystemAudio.N]` (with the legacy `[Audio.N]`), `[Microphone.N]`
and the compatibility `[AppAudio.N]`. The family is spelled with an asterisk in place of the member
(`"SystemAudio.*"`, `"Profile.*"`), and `IsSchemaSectionPattern` is the one place that says which spellings are a
family. It answers true for both shapes one has: the name the schema declares, and a real member section. A named
family takes the file's own label, so `[Profile.hots]` and the legacy `[App.hots]` are members; a numbered one takes
digits only, so `[SystemAudio.3]`, `[Microphone.1]`, the legacy `[Audio.2]` and the compatibility `[AppAudio.7]` are.
`[Profile]` alone, `SystemAudioX.1` and `Microphone.foo` are none of them.

A family is not a key a page can name. The number is the file's and the loader expands it itself - 1 through 8 for the
three numbered families (`kMaxAudioSections`), while named profiles are not capped - so a member's default is derived
rather than stated (`[SystemAudio.N] track` is N+10, `[Microphone.N]` N+20, `[AppAudio.N]` N+2, and a profile's
`audio_track` follows its position), and no single text would be true for the family. The layout cannot place a member
either: its key grammar is one dot (`IsSettingsKey` in `frontend/webui/webui_layout.cpp`),
`tests/test_webui_settings_layout.cpp` skips exactly the sections `IsSchemaSectionPattern` names, and the base
section carries the rows - the Audio page's `sources` tab edits `[SystemAudio]` and `[Microphone]`, while a numbered
source stays something a person writes in `config.ini`. Its keys still reach the page through the snapshot's `values`,
under the spelling the file uses, and a diagnostic about one is reported against that spelling.

`[Audio]` is the legacy section spelling of the single `[SystemAudio]` source, key for key: each of those nine entries
carries the alias `Audio.<key>` (`Audio.enabled`, `Audio.codec`, `Audio.capture_latency_ms`, ...), and the canonical
spelling wins when both are present. `[Audio.N]` is the same setting's legacy spelling for the numbered sources: the
loader pairs the two sections in every `GetStrCompat` call and `IsSchemaSectionPattern` answers true for both spellings
of the family, so the schema declares one family rather than two. Both stay readable because existing files hold them.
A fresh file carries an active `[Audio]` and an active `[SystemAudio]`: `[Audio]` holds the shared encoding defaults
(`codec`, `bitrate`, `sample_rate`, `bit_depth`, `downmix`) that every numbered source and every profile-local source
inherits, `[SystemAudio]` holds only `enabled`, `device` and `track`, and the note under it says the numbered
sections' encoding settings come from `[Audio]`. No `[Audio.N]` is written: a fresh numbered source is
`[SystemAudio.N]`.

## The settings introspection API (API 2.3, 2026-12-05)

Five writers in `include/cengine/cengine.h` (API 2.3), implemented by `runtime/api/settings_introspect.cpp` over
`runtime/core/settings_introspection.cpp`. They exist so a client can render and diff the settings without a second
parser and without reading the file itself. `ce_settings_describe` needs no runtime; `ce_settings_snapshot` and
`ce_settings_parse_import` need a live one, `ce_settings_get_resolved_paths` reads it, and
`ce_settings_remove_section` resolves the runtime its open edit belongs to. A destroyed handle answers
`CE_E_INVALID_ARGUMENT` instead of being read.

- One buffer contract, implemented by one function (`WriteJsonDocument`): a NULL `json` only queries `*needed` and
  answers `CE_OK`; a buffer smaller than the document writes nothing and answers `CE_E_BUFFER_TOO_SMALL`; `*needed` is
  set whenever it is non-NULL and counts the terminating NUL. A caller therefore asks once for the size and once for
  the document, and a document that grew in between answers with a new size instead of a truncated body. It is the same
  contract `ce_settings_get` documents.
- `ce_settings_describe` writes the schema array: `{"section","key","type","default"}` plus whichever of `min`, `max`,
  `values`, `aliases`, `flags` and `depends_on` apply. `type` is one of the eight names above, `flags` are the six
  names above, and `default` is the text a missing key means. `initial` stands beside it where the template, and so a new
  `config.ini`, holds another text: that is what a person calls the default.
- `ce_settings_snapshot` reads one published state, so the profiles, the keys and the revision of one document belong to
  one revision. `values` holds what the file stores, addressed as `"Section.key"`; `profiles` holds what the loader
  resolved per `[Profile.*]` (`selectors`, `injection` as `safe|injected`, the section's qualified `overrides`, and
  `launch`: the command the profile's own `launch=` line names, the empty text when it names none, or the line's stored
  text when the loader made no profile of the section). `effective` has one map per scope, and `origin` always
  names the layer the text came from:
  - `effective.global` carries every key the schema knows with `origin` `default` (the file stores nothing, the text is
    the schema's) or `global` (the file stores it); a stored key the schema does not declare is carried too, as
    `global`.
  - A profile's map is that profile's own answer, never the file resolved for it: it carries the section's own
    qualified overrides as `origin` `profile`, and nothing else - no global text and no seeded defaults. Layering the
    global value there would repeat an answer that lives in `effective.global` once and would make the document grow
    with profiles times file size.
  - A key absent from a profile's map is one that profile does not resolve itself, and there the global answer applies:
    the entry `effective.global` gives for that key, with its own origin. `frontend/webui/assets/js/store.js` is the
    consumer: it reads the current scope's map for a row's value and origin and, for a key that map does not carry,
    treats the row as inherited rather than owned by the scope (`inherited`). `rows.js` labels such a row from
    `inheritedFrom`, which reports `global` only for an `origin` of `global` inside that scope's map.
  - A key absent from `values` is not in the file and takes its default; that absence is the answer too.
- `ce_settings_parse_import` takes INI and writes the same document with the pasted text in `values` plus
  `diagnostics`. It validates through the production loader with the promotion a commit applies, so a preview never
  promises a write the commit would refuse, and it writes nothing.
- `ce_settings_remove_section` works on an open edit instead and removes the section itself: a `SettingsEdit` with
  `removeSection` (`RemoveIniSection` in `common/config/config_ini_edit.cpp`) deletes the header, the keys and a
  multi-line list's continuation lines of every section of that name, plus the blank separator above the header, so a
  removed appended section gives back the earlier text. Per-key removals of the section's non-list keys are queued
  ahead of it for readers of a pending edit (the overlay preview). Until 2026-12-12 it removed only the keys and left
  the header: an empty `[Profile.*]` is a profile without a target, the commit check refused it
  (`process/window_title='' is invalid`), and the Games page could never delete a profile. It used to refuse a section
  with a list key; that refusal is gone because the whole section is removed.
- `ce_settings_get_resolved_paths` returns the settings file and the folders the settings resolve to in a
  `struct_size`-prefixed struct, filling a field only when the caller's extent covers it and cutting text on a UTF-8
  boundary when it does not fit (a `struct_size` that does not even reach `config_path` is `CE_E_INVALID_ARGUMENT`).
  A folder the settings leave empty stays `""` and the runtime then uses its own default; `replay_dir` inherits
  `output_dir` when empty, and `session_log_dir` is `<the config.ini folder>\logs`.

`cengine.dll` contains no JSON parser: these writers write, the import preview alone reads, and it reads INI. The HTTP
side - paths, bodies, body and name limits, the `revision` the schema and snapshot routes report, the `409 conflict` an
apply answers for a stale base revision - is `frontend/webui/webui_settings_api.h`, the one header the routes and the
page agree on. The page half is [webui.md](webui.md).

## The [UI] keys (2026-12-05)

`[UI] open_on_launch`, `show_config_keys` and `first_run_done` are the desktop window's own settings, loaded into
`UiConfig` (`common/config/config.h`, `common/config/config_load_misc.cpp`). The section is optional and all three keys
are declared to the unknown-key pass, so a shipped `[UI]` line never warns; a value the loader cannot read falls back to
that key's default and warns with the value and the accepted spellings (`tests/test_config_ui_section.cpp`).

- `open_on_launch` (default true, `profile|app_restart`) is read through the settings API after the runtime reports
  READY and never from the file. The frontend must not grow an INI reader of its own: the runtime already owns the
  file, its encoding and its defaults, so `frontend/app/frontend_main.cpp` asks
  `ce_settings_get(runtime, "UI", "open_on_launch", ...)`, takes `CE_E_NOT_FOUND` as "keep the caller's default"
  (true), logs `[WebUI] Could not read UI.open_on_launch; using the default` for any other failure, and accepts exactly
  the boolean spellings the loader accepts, so an unrecognised value keeps the default in both. Deciding after READY
  also keeps it off the startup path: no second copy of the file, no second parse, and no way for the app and its own
  settings page to disagree about one line. `--ui` opens the page whatever the key says; `--silent` and `--autostart`
  never do; a line with a job of its own (`--launch`, `--auto-record=`, `--config=`, a helper token, `--list-monitors`,
  `--license`, `--restart-from-pid=`) never opens it either (`frontend/app/command_line.h`).
- `show_config_keys` (default false) is what the template promises as "true also lists the config.ini section and key
  of every setting in the window". It is placed on the Settings page's appearance tab as an expert toggle ("Show
  settings file names") and reaches `AppConfig`, but no view reads it yet, so the page shows the layout's own words and
  the promise is a setting nobody has implemented - not a broken one.
- `first_run_done` (default false) is a marker CaptureEngine writes itself once the one-time first-run page has been
  shown, which is exactly why it is one of the layout's `hidden` keys. The first-run wizard writes it through the
  settings API, for the global settings, when it is finished or skipped ([webui.md](webui.md)); a row for it would ask a
  person to set a marker by hand.
- `open_on_launch` also carries `profile`, because a `[Profile.*]` section may write it; the window reads the global
  key, because it decides once, before any game is known.

## Important user-facing semantics

- `capture_method` selects the global video acquisition policy, not whether a process is injected. A profile can therefore request WGC/DXGI video with `dll_injection=always` for the injected overlay and graphics overrides; hook-side video publication stays disabled while the screen-grab backend is active.
- `[Capture] monitor=auto|primary|window|cursor|id:<stable-id>` selects the physical display for monitor-scope WGC/DXGI capture. `auto` resolves the known target window first, then an eligible foreground window, then the Windows primary display. `window` requires a matched target window; `cursor` is resolved once when recording starts. `CaptureEngine.exe --list-monitors` prints copyable DisplayConfig-backed IDs. A profile may use bare `monitor=` or `Capture.monitor=`. Explicit selectors fail closed if unavailable and never redirect capture to another display; DXGI may still fall back to WGC for the same resolved monitor. One recording has one monitor source; arbitrary multi-monitor compositing is not implemented.
- `[Capture] black_when_no_fullscreen_focus=false` is an opt-in, best-effort WGC/DXGI privacy mask and supports `Capture.black_when_no_fullscreen_focus=true` in a profile. Window capture reveals only when that exact root window is foreground and fullscreen-like; monitor capture reveals only when the foreground fullscreen-like window occupies the selected monitor. Missing, changing, or ambiguous state produces opaque black, including cursor and overlays. Audio capture, timestamps, CFR/VFR scheduling, synchronization, and finalization continue. Windows can briefly misreport focus or bounds, so this is not a guaranteed privacy/redaction boundary and can mask or reveal incorrectly. The check uses documented passive window-state APIs and does not inspect or interact with the captured process. For anti-cheat-sensitive use, the profile must still select WGC/DXGI and set `dll_injection=never`; the mask itself does not make an injected profile safe or claim universal anti-cheat approval.
- Use qualified keys such as `Video.encoder` or `Graphics.vsync_mode` in `[Profile.*]`. Profile-local app audio uses the unambiguous `audio_enabled`, `audio_track`, `audio_codec`, `audio_bitrate`, `audio_sample_rate`, `audio_bit_depth`, `audio_downmix`, and `audio_capture_latency_ms` keys. Named profiles and the profile-local audio sources they carry are not capped at eight; the legacy numbered families are (`[SystemAudio.N]`, `[Microphone.N]` and `[AppAudio.N]` stop at 8, `kMaxAudioSections`). A numeric profile with `audio_enabled` still shadows the same-numbered legacy `[AppAudio.N]`.
- Profile override resolution (`ConfigReader::GetStr`, `config_load_internal.h`): `Section.key` first, then the bare `key`, then the global value. A bare key therefore answers for every section that reads that name; kept for old configs (2026-10-26 decision: compatibility over rejecting them). About 250 keys are unique, so bare and qualified are equivalent there; about 23 template keys are shared (`enabled` x9, `preset`/`qp`/`lookahead` x3, `fps`, `bitrate`, `device`, `track`, `display_gamma`, `hdr_paper_white`, ...), and the loader also counts numbered sections: a bare `enabled=true` reaches 32 sections (streaming, face camera, microphone, every `[SystemAudio.N]`/`[Microphone.N]`/`[AppAudio.N]`). `ReportBareOverrideFanOut` (`config_load.cpp`) reports each bare key that answered more than one section once per load with a matched profile: one ChangeGate-limited `Config: [Profile.X] N bare key(s) change several sections: ...` warning plus one `kNotice` diagnostic per key; a key that `Section.key` already took for one section only counts the sections it still reached. Tests: `tests/test_config_profile_bare_keys.cpp`; the uncommented template examples must raise none (`test_config_unknown_keys.cpp`).
- Overlap left as is: the profile field `audio_capture_latency_ms` (per-app audio) is also the bare spelling of `[AudioSync] audio_capture_latency_ms`, so in that game's recordings the profile value becomes the shared render-endpoint latency (and a positive one skips autodetect). That matches the one-latency-per-endpoint model in `AudioConfig` (`config.h`); not changed without A/V evidence.
- The fresh profile example block also shows per-application `ThirdParty.reshade_dll_path` / `ThirdParty.optiscaler_dll_path` / `ThirdParty.specialk_dll_path` / `ThirdParty.custom_dll_paths` overrides, handled by the same `ConfigReader::GetStr` override fallback. An empty profile value inherits the global `[ThirdParty]` path; `ThirdParty.custom_dll_paths=off` clears a global custom DLL list for that profile. List reading preserves quotes from section entries and trims whitespace only, so a single quoted comma-containing path stays one item (global, alias and profile regressions, 2026-10-12).
- Process-backed profiles can override every `[DesktopOverlay]` setting with qualified keys. While idle, the controller-side overlay follows the foreground profile. Once a video/audio recording starts it pins that profile so Alt+Tab does not change the indicator's mode, position, or appearance midway through the session; an actual injected-video source PID supersedes the provisional foreground selection.
- `[DesktopOverlay] show_encoder_overload_warnings=true` is the fresh-template and parser default. It covers sustained encoder/mux pressure, immutable-CFR recovery debt, and a latched video-degraded result; it never changes or downgrades encoder settings. Existing configs that explicitly set `false` remain authoritative.
- Every process-backed application profile with a video route is automatically a `NOT RECORDING` warning target. `[DesktopOverlay] process_list` is now a global compatibility fallback for older configs and extra unprofiled processes; it is not needed beside a video profile. Profiles with `video_capture=none` do not become warning targets merely because they configure app audio.
- Logical audio track IDs are `1..255`. A source can fan out to several IDs, duplicate IDs within one list are discarded, and different sources sharing an ID are mixed. Capturing one application through both system loopback and profile/legacy app audio on the same track can duplicate the signal and produce comb filtering.
- `sample_rate=default` means 48000 Hz; Opus always uses 48000 Hz. `bit_depth=default` means 24-bit for ALAC, FLAC, and PCM, while AAC and Opus ignore it. `downmix=false` preserves the main source layout and `true` converts the track to stereo.
- Video `color_space=auto` follows the captured source contract. Explicit `bt709` defines an SDR file and tone-maps HDR/scRGB or packed PQ input before BT.709 encoding; it never only relabels HDR pixels. Explicit `bt2020` preserves an HDR source as BT.2020/PQ but selects SDR BT.2020 transfer characteristics for an SDR source rather than falsely tagging those pixels as PQ. Fresh configs use `bit_depth=auto`, which selects 10-bit for HDR and 8-bit for ordinary SDR; old files are not auto-migrated. HDR output requires HEVC or AV1 through NVENC/AMF/QSV, while H.264 HDR and Media Foundation HDR fail closed. `[Video] hdr_nominal_peak_nits=1000` is the configurable 100-10000-nit mastering/content-light compatibility ceiling. It is intentionally nominal because composed screen capture has no measured mastering/MaxCLL/MaxFALL data.
- `[Screenshot] color_space=both|auto|bt709` is independent of the video setting. `both` is the default: an HDR source is published twice from the one capture, as a 10-bit BT.2020/PQ AVIF and a tone-mapped BT.709/sRGB PNG under one shared name seed, so the pair differs only by extension. `auto` preserves HDR as AVIF only and saves SDR as PNG; `bt709` tone-maps any HDR source to an ordinary BT.709/sRGB PNG. A source that is not in HDR has no second variant under any policy and always yields exactly one PNG. Missing or invalid values fall back to `both`. The option is present in the first-run template, but existing configs are intentionally not auto-merged; add the section explicitly when migrating an installed config.
- `[HardwareSensors] enabled=off|auto|on` controls the optional LibreHardwareMonitor bridge. Since 2026-09-03 the bridge is native first-party code inside `captureengine.exe` (`--sensor-bridge` role) rather than a PowerShell script beside it, so the only files a user supplies are LibreHardwareMonitor's own; nothing else about the option surface changed. `auto` silently retains native CPU/GPU/RAM/VRAM usage telemetry when the separately supplied files are absent; `on` additionally warns with only the missing safe filenames. `poll_interval_ms` accepts 250-10000; an active bridge also lowers the dedicated sensor-service wake interval to that value below one second, so sub-second sampling is actually published rather than accumulating in its pipe. Each metric selector is `off`, `auto`, or a bounded exact LibreHardwareMonitor identifier containing only ASCII letters, digits, `/`, `_`, `-`, and `.`; malformed values fall back independently. Nine selectors default to `auto` and the two GPU extras `gpu_hotspot_temperature` / `gpu_memory_temperature` to `off` (`overlay-rendering.md`, "GPU hotspot and memory temperature") (`cpu_temperature`, `gpu_temperature`, `cpu_package_power`, `gpu_package_power`, `gpu_fan`, `cpu_core_clock`, `gpu_core_clock`, `gpu_memory_clock`, `gpu_voltage`); the previously conservative power/fan defaults were only needed while an unreadable rail could surface as a real zero. Existing `[Overlay] show_cpu` and `show_gpu` remain the row/display toggles. A live change to any effective hardware-sensor option restarts the long-lived sensor service (and the logger sharing its shutdown event), so selectors do not remain latched until the next application launch. Since 2026-10-21 (libcengine M26) `backend=auto|native|lhm` (default `auto`, invalid values fall back to it) chooses the source per metric (`captureengine/sensors/native_sensors.cpp`): `auto` reads NVIDIA GPU temperature, power, core and memory clock through NVML and fan, voltage, hotspot and memory temperature through NVAPI (since 2026-12-30, `overlay-host-telemetry.md`) when the machine has exactly one hardware GPU and it is that NVIDIA GPU, and CPU average/maximum clocks from the `Processor Information` performance counters (effective clock = Processor Frequency x % Processor Performance; the average covers the highest efficiency class on hybrid CPUs, like the bridge's P-core average), and hands only the remaining metrics to the bridge, which is not started when nothing is left; a selector may also name its source (`nvml|nvapi|windows|lhm`, since 2026-12-31; which one can read which value: `common/config/hardware_sensor_source.h`), which goes before `backend` and has no fallback; otherwise only `auto` selectors are served natively, an exact LibreHardwareMonitor identifier stays on the bridge. `native` never starts the bridge (the rest reads unavailable); `lhm` is the previous behavior. The sensor service logs the plan once at start: `[Sensors] sources (backend=auto): cpu_temperature=lhm gpu_temperature=nvml ...`.
- `[FaceCamera]` configures an optional camera picture-in-picture layer. It is disabled by default and accepts an exact camera identity, native resolution/FPS preference, nine anchors or custom output-space placement, bounded width/margin/opacity, rectangle/rounded/circle shape, fill/stretch crop, mirroring, analytic border, and stale-frame timeout. Every key can use the normal `FaceCamera.<key>` process-profile override form. Camera acquisition never blocks the encoder and the overlay is composed on the encoder GPU; see `face-camera-overlay.md`.
- NVENC `lookahead` is deliberately not Boolean: it accepts `off`, `auto`, or a depth from `1` through `31`. `spatial_aq` and `temporal_aq` are independent Booleans, and `aq_strength` applies only to spatial AQ (`0` asks NVENC to choose, otherwise `1..15`).
- NVENC `split_encode=0..4` controls native single-session split-frame encoding for HEVC and AV1. `0` explicitly disables it and is the fresh/default policy; `1` forces splitting when multiple engines exist and lets the driver choose the strip count; `2..4` request that many physical encoder strips when available. H.264 accepts only `0`. The former `auto`, `disabled`, and `forced` spellings remain compatibility inputs for existing configs, where `auto` retains NVIDIA's preset/tuning/resolution policy. Splitting favors throughput over a small amount of compression efficiency; it is not multiple independent recordings or GOP concatenation.
- NVIDIA Smooth Motion compatibility is detected and applied automatically. There is no user-facing compatibility switch; failures must be fixed in the detection/compatibility code.
- `[UE5] force_ray_reconstruction=on` is the canonical opt-in x64 location for persistent selection of an existing
  NVIDIA plugin's `r.NGX.DLSS.DenoiserMode=1` read. Legacy `[DLSS]` and `[Graphics]` input remains readable, while
  the canonical global location wins when several globals are present. Existing section-qualified legacy profile
  values retain profile precedence over globals. It does not change Engine.ini, add absent RR inputs, or falsify
  runtime capability/support results.
- `[UE5] ray_reconstruction_optimal_settings=off|light|medium|high|full` applies a strict cost-ranked ladder of
  quality bundles. `light` hands the Lumen reflection screen-space/temporal reconstruction and SSR temporal
  accumulation to RR *only while RR is evaluated* (the game's own values pass through otherwise) and disables the
  reflection bilateral filter; `medium` also sets the Lumen reflection downsample factor to 1 and adds every
  cost-free stabilizer and engine-default floor (screen-probe history and its direction cycle, full-resolution
  integration, spatial filter passes, the MegaLights sample tier); `high` adds Epic's bilinear screen-probe
  interpolation (`StochasticInterpolation=0`), faster surface-cache lighting updates, virtual-shadow ray counts and
  local LOD bias, the radiance-cache probe resolution and the reflection firefly clamp; `full` adds the Cinematic
  16-wide octahedron (4x traces per probe), the radiance-cache probe budget, full-resolution MegaLights and
  full-resolution short-range AO on UE 5.6+. Details and evidence: `ue5-cvar-overrides.md`.
  `Temporal.MaxFramesAccumulated` and `MaxRayDirections` are floors, so a game-tuned longer history or a wider
  direction set is kept. It does not include `r.NGX.DLSS.DenoiserMode` or imply the independent force policy, and
  legacy `on`/Boolean-true inputs remain compatibility aliases for `full`. Missing CVars are logged and skipped;
  adding `high` renumbered the shared-memory preset byte (`full` 3 -> 4) and moved `SHARED_MEMORY_VERSION` 57 -> 58.
- `[UE5] custom_cvar_overrides` is a comma-separated final-precedence list for any CVar already present in
  `ce::ue5_cvar::kSpecs`. Names are case-insensitive; normalized aliases such as `tonemapper_sharpen` drop a leading
  `r.`/`t.` and replace dots with underscores. Each value must match the known Int32/Float type; unsupported,
  malformed, and non-finite entries are logged and ignored independently, while later duplicates win. `off` clears
  the list, including from a process-backed profile.
- `[UE5] disable_post_processing_effects=on` persistently disables built-in tonemapper sharpening, film grain/grain
  quantization, vignette, motion blur, and scene-color fringe through dedicated CVars/show flags. It deliberately
  does not lower `r.Tonemapper.Quality` or globally disable game-authored post-process materials. A finite
  `tonemapper_sharpen=0..10` takes precedence over only the bundle's sharpen=0 while retaining every other disable;
  `default` leaves sharpen untouched unless the bundle is enabled.
- `[UE5] internal_fps_limit=default|off|1..1000` overrides UE5's own engine frame rate limiter (`t.MaxFPS`),
  independent of CaptureEngine's own fps limiter. `off`/`0` disables the engine limiter; fractional caps such as
  `59.94` are accepted because `t.MaxFPS` is a float.
- `[UE5] internal_anisotropic_filtering=default|off|1x|2x|4x|8x|16x` sets UE5's internal `r.MaxAnisotropy` and
  `r.VT.MaxAnisotropy` CVars to one shared level, independent of the general `[Graphics] anisotropic_filtering`
  sampler override. `off`/`1x` disables anisotropic filtering.
- `[DLSS] ngx_ota=default|off|on` governs NVIDIA's NGX over-the-air updates for the injected process, and it exists
  because the driver's OTA store can silently beat the configured `dlss_*_dll_path` / `streamline_dll_path` set.
  Session `20260918_162809` is the case: Alan Wake 2's Streamline resolved its `sl.common` core to
  `C:\ProgramData\NVIDIA\NGX\models\sl_common_0\versions\134656\files\1B0_E658703.dll`, so CE correctly refused all
  six `sl.*` redirects rather than build a version-mixed stack, and the user's `npi\sl` runtime never loaded.
  - `off` acts through two mechanisms. **Refusing the `nvngx_update.exe` launch is the one that always applies**,
    because it is decided at the moment of the launch and therefore cannot be too late. **Hardware-validated in
    session `20260919_194818`: 15 attempts, 15 refused, zero updater processes created**, and the configured
    `npi\sl` NGX runtimes (`nvngx_dlss`/`dlssd`/`dlssg`) loaded instead of the OTA store's. It fires only if the
    calling module's `kernel32!CreateProcessA/W` import slots are CE's. Both `_nvngx.dll` and `nvngx.dll` import
    those two by name and can map long after CE's DllMain and hook-thread IAT passes, so late-loaded modules get
    their process-creation imports patched from the module-load notification as well
    (`PatchProcessCreationIatForLateLoadedModule`); unlike the loader half, that is not gated on a configured path
    override. The `CreateProcessW` decision is made on the caller's wide string: it used to go through a `MAX_PATH`
    narrow conversion, and `WideCharToMultiByte` writes nothing when the buffer is too small, so a long command
    line silently escaped.
  - The injector's own termination of a running `nvngx_update.exe` (process-start handler, startup scan,
    `TargetLaunchSweep`) is the backstop for an updater a target launched before the hook existed. Since
    2026-10-15 it reaches only an updater whose parent is a whitelisted target that predates it
    (`ShouldHostTerminateUpdater`, `injection_ota_watchdog.cpp`); it used to kill every updater on the machine by
    image name, so non-target games lost NGX updates while CaptureEngine ran. Spared updaters log
    `Left NGX updater ... is not a CaptureEngine target`. Consequence: a non-target game may still refresh the shared
    model store; a profile that must pin its runtimes uses the `dlss_*_dll_path` overrides.
  - `__NGX_DISABLE_UPDATER=1` is the **optimization on top**: where CE wins the race, NGX skips the launch entirely
    ("OTA disabled by environment. Using embedded snippet only") and no process, `Global\NGX_Updater_update_0`
    contention or per-feature retry happens at all. `_nvngx.dll` reads it once via `GetEnvironmentStringsW`, so CE
    publishes it from `DllMain` using the injector's already-published mode rather than from the hook thread's
    config load (~550 ms later in `20260918_224737`), and in launcher processes too, where the launched game
    inherits it before CE's DLL is in that process.
    - **It does not win in a title that pulls NGX in through a static import chain, and cannot.** In
      `20260919_194818` `_nvngx.dll` was already mapped when CE's `DllMain` ran - it appears in that pass's IAT
      patch list, not the late-load path - so it had initialised, and read its environment, before CE existed in
      the process. CE published the variable at 19:48:28.974 and NGX attempted its first launch at 19:48:29.270.
      Refusal lines in the log are therefore **normal and expected**, not a sign the feature is degraded.
  - `off` also *attempts* to clear
    `eAllowOTA | eLoadDownloadedPlugins` from the game's own `slInit` preferences - the refusal only stops new
    downloads, so the preference strip is what would stop already-downloaded plugins loading - but **that half is
    opportunistic and does not work for a title that initialises Streamline during startup.** CE injects after
    process creation (~490 ms in session `20260918_230525`), and Alan Wake 2 had already completed `slInit` before
    CE's `DllMain`: `sl.common` never appears as an observed module load, only in the already-loaded scan. Three
    successive attempts to win that race failed - off the generation classification, off the hook thread's config
    load, and finally from `DllMain` itself - and only the third proved the call precedes CE entirely, rather than
    any of CE's install positions merely being late. Launching the game from CE is the only thing that would
    change it and is out of scope. The per-run verdict is in `hook_debug.log`:
    `slInit route installed=1, slInit seen through CE=0`.
  - Both mechanisms share one hard boundary: they cover what happens after CE is injected. The
    process-creation-to-`DllMain` gap measured 243-498 ms across three sessions, and NGX is demonstrably active in
    it, so a first burst of updaters can predate CE. Session `20260918_223542` observed nine, all parented to the
    game, created in that window. How many escape after the DllMain-time environment publish is **unmeasured**.
    Updaters spawned by a process CE is not in at all (an NVIDIA service, the NVIDIA app) are out of reach by
    construction - but the nine in that session were all children of the game, which is the case this covers.
  - `on` is the opposite forced mode: the launch is never refused, an inherited `__NGX_DISABLE_UPDATER` is cleared,
    and `CurrentProcessOwnsProcessLocalRuntimeOverrides()` returns false so CE's own `nvngx_*`/`sl.*` path overrides
    stand down and the driver's OTA files are what actually loads.
  - `default` is completely inert - no refusal, no environment write, no override suppression, no preference edit -
    and an unrecognized value falls back to it rather than to either forced mode.
  - Nothing is written to the registry, `nvngx_config.txt`, `nvngx_ota_updates_config.txt` or the model store, and
    the updater is never invoked with its own (undocumented) CLI flags. All of it is process-local.
- `[DLSS] ngx_log=default|off|on|verbose` sets NGX's own `__NGX_LOG_LEVEL` and, for `on` and `verbose`, routes
  NGX's log into the CE session directory via `__NGX_LOG_PATH_OVERRIDE` / `__NGX_ENABLE_OVERRIDE_LOG_PATH`. The fresh
  template and a config missing the key both use `on`; only an explicit `default` leaves NGX untouched. It is
  honoured at any CE log level including `none`, because it is an explicit user request rather than CE diagnostics.
- `[ThirdParty] reshade_dll_path` / `optiscaler_dll_path` / `specialk_dll_path` / `custom_dll_paths` configure the
  injected hook's early loads of user-supplied ReShade / OptiScaler / Special K and additional custom third-party
  DLLs. For the three named tools, each value is a file (loaded verbatim) or a folder (the per-bitness default name
  is appended). `custom_dll_paths` accepts a comma-separated list of explicit DLL file paths (unquoted or
  single/double-quoted, preserving internal spaces and commas inside quotes); `off` clears a global list in a
  profile. They are consumed by the hook directly from `config.ini`, not transported over the shared-memory ABI;
  see `third-party-dll-loading.md`.
- `msaa_samples`, `sgssaa`, and `disable_auto_mip_bias` remain parser/runtime-compatible graphics overrides but are intentionally absent from the fresh template. They are specialized legacy controls rather than useful defaults.
- `device=` of an output or microphone: empty follows the Windows default, `communications` the default for calls, anything else is one device by endpoint id or by name, also under another USB port number (`common/config/audio_device_selector.h`).
- Each recorded output has its own render latency; process loopback shares the default output's. Microphones use the separate input latency domain. Fresh configs disable microphone capture for privacy/predictability.
- Empty video and screenshot output directories both resolve to the `captures` directory beside the executable. The two paths are independent when customized. `crash_dump_dir` accepts only a safe relative subfolder beneath `logs`; absolute and parent-traversal paths are ignored.
- Hotkeys are delivered on two paths that share one dispatch. `RegisterHotKey` is the registration of record and posts `WM_HOTKEY`; a `WH_KEYBOARD_LL` hook on its own pump-only thread (`runtime/desktop/hotkey_input_hook.cpp`) posts `main_kMsgHotkeyFromInputHook`. The second path exists because a foreground application that registers its raw-input keyboard with `RIDEV_NOHOTKEYS` switches off application hotkey processing for the whole desktop - DOOM Eternal does (usage page 1 / usage 6, `dwFlags=0x200`), so no process received `WM_HOTKEY` at all while it had focus. Both paths call the same `DispatchHotkey(id)`, and they can never both fire: the hook returns 1 for a matched key, and a consumed key never reaches hotkey processing. The hook only serves combinations `RegisterHotKey` actually granted this process, so one another application owns is left to that application; it reads its binding table with `TryAcquireSRWLockShared` and never waits, because a low-level hook that blocks stalls input for every process on the desktop. Matching semantics (exact modifier set, `MOD_NOREPEAT`, consuming the release of a consumed press) live in `common/overlay/hotkey_matcher.h`. The hook never reads modifiers with `GetAsyncKeyState` inside its callback: Windows calls the callback before updating the asynchronous key state, and a key consumed by the hotkey capture never updates it. `HotkeyModifierTracker` (`common/overlay/hotkey_matcher.h`) takes the asynchronous state before each event (it covers every earlier event, also releases on the secure desktop that the hook never sees) except for modifiers a capture consumed, and then applies the event itself, tracking both sides of each modifier; this is what preserves Ctrl/Alt/Shift/Win in recorded chords and in configured-hotkey matching. AltGr arrives as left Ctrl + right Alt and is therefore recorded and matched as `CTRL+ALT+...`. The hook thread is the one CE thread the whole desktop waits on, so (2026-09-22) it never logs (it only counts; `ReportHotkeyInputHookDiagnostics()` logs from the controller loop, and deliveries are logged on receipt of `main_kMsgHotkeyFromInputHook`, whose `lParam` carries the vk), runs at `THREAD_PRIORITY_TIME_CRITICAL`, and measures every callback's age against the user's `LowLevelHooksTimeout` (`common/overlay/keyboard_hook_policy.h`, default 300 ms, capped at 1000). Windows removes an LL hook silently after repeated timeouts (11th timeout on Windows 7+), so a callback older than half the timeout posts a re-arm: install a fresh hook, then unhook the old one - a failing unhook proves the system had already removed it (`systemRemovals`). A callback past the full timeout is bookkept but never consumed or acted on, because the application already has that key. The crash handler's `RegisterCrashPreDumpCallback` removes the hook before a controller dump suspends the process. Log lines: `[Hotkey] Keyboard hook answered late`, `re-armed`, `Windows had already removed the keyboard hook`. Pinned by `tests/test_desktop_input_latency.cpp`.
- An empty optional hotkey disables it. `start_stop` is the exception and falls back to F9 so recording cannot be left without a toggle. `toggle_overlay` (default `CTRL+8`) hides/shows the injected in-game overlay at runtime without a restart. It flips the *effective* visibility, so a profile that overrides `[Overlay] enabled` cannot swallow the first press, and it survives every republication (injection, hook-source change) until a config reload makes the file authoritative again.
- The inject process publishes exactly one resolved config into shared memory, and every publication resolves the active target's `[Profile.*]` section first. Publishing an unresolved base config drops that target's graphics/DLSS/UE5 overrides, which the hook then restores as `configuration disabled` mid-session; `captureengine/injection/inject_config_publication.cpp` funnels all of it through one `PublishConfigLocked` under one mutex, which is also what keeps the overlay-config seqlock single-writer against injection worker threads.
- Choosing `video_capture=inject` or `dll_injection=always` can trigger anti-cheat protection. Do not use either for multiplayer/anti-cheat software unless injection is known to be permitted; `never` remains available as an explicit safety lock. For Vulkan titles the resident implicit-layer gate is still mapped (it declines and hooks nothing); see `dx12-injection-bootstrap.md`.
- Desktop-overlay mode 2 is warning-only. With the shipped mode 2 profile there is no steady recording dot.
- `[Overlay] copy_queue_priority` controls the injected D3D12 overlay's DIRECT queue priority, not a copy queue. The key name is retained for compatibility.
- `[Overlay] frametime_source=display_change|presentation` selects the injected overlay's frame-time/FPS/variance source. `display_change` is the shipped default and includes generated output plus variable-refresh screen cadence; it falls back to presentation timing while the out-of-process timestamp stream is unavailable. `presentation` preserves the former application-presentation measurement.
- `[Overlay] show_system_latency=true` enables the injected PC-latency row. `PC Latency~` uses Reflex/PCL frame markers but still estimates average input wait; `Latency est.` is the marker-free Present-to-display plus frame-cadence fallback. Neither includes peripherals or physical display scanout, and unsupported/stale measurements render unavailable.
- `[Overlay] layout=hero|list|meters|strip|strip_vertical`, `scale` (50–300% in 1% steps, default 100%, multiplied on top of Windows display DPI; silent legacy fallback from `font_size` when `scale` is absent), `font` (any installed font, `auto` or empty for Bahnschrift SemiBold with fallbacks), `font_weight` (`auto` or 100-900) and `text_outline_thickness` all apply live while a game runs (`Renderer::ReloadFont` + `RendererBackend::UpdateFontTexture`). A font name that does not fit its 63 bytes is refused, not truncated. `compact_mode` and `horizontal_mode` were never implemented and are gone; a config that still has them is unaffected. See `overlay-rendering.md`.
- `[Overlay] capture_include_third_party_overlays` and `screenshot_include_third_party_overlays` (both default `true`, ABI 79) decide whether injected recordings and injected screenshots contain third-party injected overlays such as RTSS, Steam, Discord, EOS, Rockstar Social Club, Ubisoft Connect, Overwolf, the NVIDIA overlay, ReShade, SpecialK and other OSD tools - that list is open-ended and grows through the shared classifier, not a documented enumeration. Frame-generation runtimes (DLSS FG/Streamline, FSR FG, XeFG, Smooth Motion), present interposers and OptiScaler are deliberately never classified as third-party overlays, so upscaling or FG work cannot trigger an early snapshot of an incomplete frame. Both keys are ordinary parser booleans, so `[Profile.*]` override works like any other `Overlay.` key, and both enter `OverlayConfigEquals` (`hook/overlay/overlay_adapter_internal.h`) and the publication hash (`captureengine/injection/inject_config.cpp`), so a live change republishes and is summary-visible. `false` moves the capture to the frame's first third-party overlay draw/submit, before that overlay's GPU work is forwarded, and the Present site then skips its own copy for that frame; a frame without a third-party draw still captures at the Present site, so no frame or request is dropped. That pre-overlay point also precedes CE's own overlay composite: on D3D12 (every frame-generation route included) and D3D11/D3D10, `capture_include_overlay`/`screenshot_include_overlay=true` get CE's overlay drawn onto the clean copy on the GPU before it is published or read back (no extra copy for a recording, one for a screenshot); Vulkan, D3D9, D3D8, DirectDraw and OpenGL still let `false` take precedence there - CE's own overlay is absent from such a frame too. A frame without a foreign overlay draw keeps including CE's own overlay exactly as before. `true` adds no extra pre-overlay capture work (the per-frame demand evaluation still runs) and keeps the previous ordering: a foreign overlay that draws before CE's capture point is included, one that draws later is not. Nothing here patches a `dxgi!Present` entry or reorders foreign GPU work, so overlay coexistence and topmost draw order are unchanged. Screen capture (WGC, DXGI Duplication) copies the composited display output and cannot exclude an overlay drawn into the game window. Canonical contract, shared policy and caller classifier: [dx12-overlay-third-party-coexistence.md](dx12-overlay-third-party-coexistence.md).

## Validation boundary

- User-facing booleans accept `true/false`, `1/0`, `yes/no`, and `on/off`; malformed values use the documented fallback and emit a rate-limited warning.
- `[UE5]` settings default off/default and are live-reloadable. ABI 45 introduced the four-level RR settings byte plus
  a 64-bit custom-spec mask and 64 type-validated values; ABI 46 added pre-injection profile-target discovery. ABI 47
  transports the four resolved NVIDIA runtime paths, DLSS indicator mode, and exact split-renderer child identity so
  the final Vulkan renderer consumes the same profile as its parent. Versioned mappings/events isolate older processes.
- ABI 48 adds `OverlayConfig::frameTimeSource` and the sensor-to-overlay display-timestamp ring. The versioned mapping and discovery names move together with the layout.
- ABI 55 carries nine optional hardware-sensor values plus independent validity bits in `SharedSystemMetrics` (ABI 50 added the first five; ABI 55 appended CPU/GPU core clock, GPU memory clock and GPU core voltage). They are controller configuration, not `OverlayConfig`; no managed code or selector string crosses into an injected process.
- ABI 51 adds final-presented-output and expected-display timing metadata to each `FrameSlot`.
- ABI 52 adds `OverlayConfig::showSystemLatency`.
- ABI 84 turns the HDR flag into the process that presents HDR (`recording-output-paths.md`); the layout is unchanged.
- ABI 98 (`SHARED_MEMORY_VERSION = 98`) adds `CaptureState::repairNoticeExpiry` (runtime -> both overlays).
- ABI 97 (`SHARED_MEMORY_VERSION = 97`) adds `FrameSlot::consumerPid`, the process that took a frame (`cfr-capture-sync.md`).
- ABI 96 (`SHARED_MEMORY_VERSION = 96`) adds `SharedGraphicsConfig::keepColorCalibration` in former alignment padding.
- ABI 95 makes number, status and result of a screenshot request one value (`screenshots.md`).
- ABI 93 combines the HDR tracking layout (89–92 on the HDR branch) with `SharedDisplayTiming::rendererOutput` (89 on main), the present rate and frame generator of a separate renderer process (`display-timing-split-renderer.md`). Earlier builds of either branch must use separate mappings.
- ABI 88 (`SHARED_MEMORY_VERSION = 88`) puts the process that began it into the upper half of the transport generation (`TransportReplacedByAnother`); the layout is unchanged.
- ABI 87 (`SHARED_MEMORY_VERSION = 87`) replaces the process that presents HDR with a report per process and adds two capture flags per frame (`recording-output-paths.md`).
- ABI 86 (`SHARED_MEMORY_VERSION = 86`) adds `CaptureState::gpuSchedulingStuck` (media engine -> runtime status).
- ABI 85 (`SHARED_MEMORY_VERSION = 85`) appends the GPU hotspot and GPU memory temperatures and their validity bits to `SharedSystemMetrics`.
- ABI 80 (`SHARED_MEMORY_VERSION = 80`) adds the streaming start-intent flag; the layout is unchanged.
- ABI 79 adds `OverlayConfig::captureIncludeThirdPartyOverlays` and `OverlayConfig::screenshotIncludeThirdPartyOverlays` (both default `true`), placed after `screenshotIncludeOverlay` and ahead of the display-element fields in `abi_constants_and_config.h`. The versioned mapping and event names move with the layout, so a hook or Vulkan layer built against ABI 78 shares no memory with this build instead of reading the new fields at the old offsets.
- Audio track lists accept unique IDs from `1` through `255`; invalid entries are ignored and an entirely invalid list uses its section default.
- Overlay padding, font size, corner radius, alpha, outline thickness, and text-update interval have finite documented bounds. Pseudo-overlay geometry/mode/grace values also fall back rather than being silently clamped to a different edge value.
- Overlay colors are exactly six hexadecimal RGB digits with an optional leading `#`; malformed strings use the documented palette fallback.

## Diagnostics / stale-risk

- Windows INI lookup is case-insensitive. The manual compatibility parser also accepts either case for `[Injection]`, `[DesktopOverlay]`, and legacy `[pseudo-overlay]`; multiline key spellings and semicolon comments should still follow the old syntax when maintaining an existing file.
- Resource parity is proven in the native config suite. Any new build path that links `common/config/config.cpp` and can create a config must also provide the resource or explicitly establish that creation is not its responsibility.
- Config annotations are a broad surface and can drift as behavior changes. When changing capture, audio, graphics, overlay, output, or performance behavior, check this page, the authoritative template and the schema entry - the schema's default and bounds are what the settings page offers - and run the drift suite above rather than updating parser comments alone.
- Title-only profiles can route WGC/DXGI video, but arbitrary per-app setting overrides (including `DesktopOverlay.*`) require `process`, matching the general profile override contract.

## Verification

- The focused config/profile/pseudo-overlay/injected-overlay gate covers generated-template parity, the system-latency default/parser, hardware-sensor defaults/bounds/identifier validation, the fullscreen-focus blackout default/global/profile parsing and warning annotation, source-driven WGC/DXGI behavior, injection overrides, safe invalid-value fallback, compatibility-key precedence, overlay-only profiles, legacy behavior, and all three commented examples. Focused config plus encoder-option coverage additionally passes the NVENC split-encode parser/default and planning matrix.
- Clean product build `0.1.5105` passed x64/x86 hooks, MediaEngine/CaptureEngine, 149 unit-test objects, 30 test apps, both Vulkan layers, packaging, import closure, PE mitigations, effective CFG, architecture, and PDB checks.
- The exact `0.1.5105` no-build gate passed the complete native suite and all six Python tool self-tests.

## Text encoding and hot reload (2026-09-24)

- Values are read through `ce::config_text::ReadIniValue` (`common/config/config_text_encoding.*`). A UTF-8 `config.ini`
  (BOM, or non-ASCII bytes that are all valid UTF-8) is parsed from its own bytes by `common/config/config_ini_reader.*`
  (cached per path/write time/size) and answered in the active code page; an ANSI file still goes through
  `GetPrivateProfileStringA`. Verified 2026-09-24: kernel32's A profile API decodes and re-encodes with CP_ACP, which
  is lossless on 1252 but loses UTF-8 on 932/936/949/950 ("日本語テスト" on 932, "ゲーム" on 936). Section and key
  arguments and `ReadIniSectionNames`/`ReadIniSectionLines` results are code-page text; comparisons are
  case-insensitive in UTF-16 (`CompareStringOrdinal`).
- The reader's grammar was measured against the real API and is locked by a differential test
  (`tests/test_config_ini_reader.cpp`): CR LF/LF/lone CR, space/tab trimming (also of requested names), `;` comments
  (`#` is not), `[name` up to the first `]`, first section of a name only, first key wins, keyless lines listed by
  the section read but not found as keys, a matching `"`/`'` pair stripped on lookup, default trailing blanks
  stripped. One deliberate difference: a UTF-8 BOM is skipped (the API hid the first section behind it). Note: the
  API writes into its name arguments when trimming them - never pass it read-only literals with trailing blanks.
- The controller reloads only after the file identity (write time + size) is stable across two checks and never an
  empty/missing file (`common/config/config_reload_policy.h`); checks run every 250 ms while a change settles, else 1 s.
- `kReload` is a request, not the commit (audit 4): the controller primes the whole file
  (`ce::config_text::PrimeConfigDocument`), loads into a default-initialized candidate preserving only the host
  log destination, and commits the identity only when
  `IsCoherentLoad` holds (readable before, `ConfigReadFailureCount` unchanged during, identity unchanged after);
  otherwise `DeferReload` and retry. Children (inject, media) still re-read the file themselves after the command.
- Optional hotkeys are assigned on every load (blank/deleted = disabled); all omitted keys revert to defaults
  in `ConfigurationState::Poll`, including WGC compact-pool and startup creator settings (2026-10-12 regression).
- Install folders the code page cannot express resolve through `ce::path::AnsiCompatiblePath` (exact ANSI or the 8.3
  short name), now header-only in `common/platform/ansi_path.h` (`ce::ansi_path::CompatiblePath`, `ModuleDirectoryAnsi`,
  `ModuleFileNameAnsi`, `ModulePathW`) so the Vulkan layer can use it; CP_UTF8 as ACP no longer returns "".
- Hook `GetModuleFileNameA` inventory (2026-09-24): converted where the path is opened or derived - crash-dump
  fallback dir (was UTF-8 into ANSI consumers), external dump helper path, `GetSessionLogsDirectory` fallback, Vulkan
  layer DLL/game dirs, `ce_dx12_dred`/`ce_dx12_debug_layer`/`ce_dx12_trace` flag files, `StreamlineShipsWithApplication`,
  and every version-resource probe (`dll_utils.h` is wide; `Module*` HMODULE forms for DXVK, ReShade/Special K/
  OptiScaler, Streamline generation/inventory; the layer's private copy was removed). Deliberately left narrow:
  base-name attribution/logging (file names are ASCII), System32-prefix checks (ASCII system dir), config-sourced
  override paths (already code-page text). `tests/test_ansi_path_lookups.cpp` guards the converted sites.
