# llm-wiki Log

### 2026-12-13 - Home "Active game" showed Graphics API None / 0 fps (hook published neither)

- User session `20261213_111110` (build 0.1.7700, Heroes of the Storm, DXUP `DX11 -> DX12`): hook log had the label transition and the overlay drew 21 fps, but Home's card read `None` / `0 fps`. Cause: `InjectTelemetrySource::DescribeTarget` read `CaptureState::currentFPS`, which only the Vulkan layer's never-called `LayerIPC_UpdateFrameTiming` wrote (media zeroes it), and left `graphicsApi` at its "not reported" default - nothing in `hook/` published the label (`OverlayAdapter::graphicsAPI` stayed process-local).
- Fix (`graphics-api-reporting.md`, "Published to the runtime"): `CaptureState::injectTarget` (PID-tagged API / rate / rate-tick), the pure reduction in `common/ipc/shared_defs_detail/target_telemetry.h`, the throttled `ce::target_telemetry::Publisher` called from `OverlayAdapter::RenderOverlay` before the show-overlay return; the engine reads it with `ReadForProcess(pid, vulkanClaim, now)`. Tests: `tests/test_target_telemetry.cpp`.
- Pending: user retest of Home on a DX11/DX12/Vulkan game (see rate fall to 0 after alt-tab pause > 2 s).

### 2026-12-13 - Explicit `capture_method=inject` without a running game & deferred staging reservation

- User session `20261213_103112` (build 0.1.7698): starting a recording with global `capture_method=inject` and no whitelisted game running kept `PseudoOverlay` stuck on `STARTING RECORDING...`, reserved an empty `capture_stage_*.mkv` on the output share, and ran system/mic/app audio capture until stopped manually (pre-live cancel).
- Fix (`recording-output-paths.md`): deferred `ReserveOutputStagingFile` from `VideoEncoder::Start()` to `VideoEncoder::OpenOutputAndWriteHeader()` (`VideoEncoderReinitTest`), and added `EvaluateInjectTargetReadiness` + `RecordingFailureCode::NoInjectTarget` / `OverlayNotificationType::NoInjectTarget` (`"No injected game active"`) in `StartRecording`, `RecordingSession`/`RecordingOwner`, and `CompleteAbortedRecordingStart` so explicit inject starts fail fast before audio/staging warm-up whenever no live capture-capable hooked process is active (including overlay-only hooks).

### 2026-12-13 - Missing DX12 overlay on AMD driver-delegated FFX (`amdxcffx64.dll`, Crimson Desert / RX 9070 XT)

- User session `20261213_073638` (build 0.1.7165, Crimson Desert DX12 on RX 9070 XT, ReShade+RTSS+Steam loaded): 17,428 presents, `overlay_enabled=1`, `overlay_reset=0 / overlay_record=0 / overlay_submit=0` for the entire session (both FSR FG ON and OFF).
- Root cause: `amd_fidelityfx_framegeneration_dx12.dll` delegated proxy swapchain creation/presentation to `DriverStore\...\amdxcffx64.dll`. `DX12_TryInstallFFXProxyPresentHook` required exact `presentModule == ffxModule` and rejected the hook 59 times. Because Crimson Desert uses no-callback FFX with zero `RegisterUiResource` calls and keeps the proxy swapchain alive while FG is OFF, the topmost route stayed `draw=0` (10,201 marker probes; ownership grant only runs from proxy prework) and `DetourPresent`'s fallback hit `g_CachedFFXUiTexture == nullptr` in both ON and suspended-OFF states; `[PRESENT ORIGIN]` also misclassified `amdxcffx64.dll` as `application`.
- Fix (`frame-generation/guardrails.md`): added `amdxcffx` to `IsFFXFrameGenerationModulePath` and `IsOfficialAMDFFXRuntimeModuleName` (negative tests for `amdxc64.dll`), added `IsDriverDelegatedFFXBackendModulePath` / `SelectPreferredFFXStackModulePath` so swapchain-create stack discovery still prefers the API loader DLL when both appear, guarded `ServicePendingRuntimeRetarget` against export-less driver backends, and updated `DX12_TryInstallFFXProxyPresentHook` (`IsFFXProxyPresentEntryInRuntime`) to hook `Present`/`Present1` and publish `presentModule` (`amdxcffx64.dll`) as the presenting FFX runtime image.
- Pending: user retest on Crimson Desert (RX 9070 XT) with FSR FG ON and OFF.

### 2026-12-13 - Elevated-host session IPC ACLs, resident Vulkan layer DX12 guard, and zero-target `VulkanLayerTargets` hygiene

- Follow-up audit of elevated portable runs (`20261212_092059`) and Vulkan/DX12 startup found three unfixed gaps:
  1. `inject` / `media` / `logger` created session shared-memory mappings and events with `NULL` `SECURITY_ATTRIBUTES` and left the elevated inject process DACL without `SYNCHRONIZE` for the user SID, risking `ERROR_ACCESS_DENIED` when a medium-IL game connects via `OpenFileMappingW` / `OpenProcess(SYNCHRONIZE)` (`e98ef076`; `process-ipc.md`, `SessionIpcSecurityTest.*`).
  2. `CheckAndInstallHooks` and `DX12Hook::Init` ignored a resident `VK_LAYER_CE_overlay` before the first `vkCreateSwapchainKHR` published `vulkanLayerClaim`, allowing speculative DX12 WARP/watchdog/Present bootstrap when a Vulkan game loaded `d3d12.dll` early (`63aa2d1f`; `dx12-injection-bootstrap.md`, `VulkanRendererPolicyTest.*`).
  3. Zero-target startups deleted `HKCU\Software\CaptureEngine\VulkanLayerTargets` in `VulkanLayerResidency(false)`, then `PopulateWhitelistCache` immediately re-wrote the 3 trace test exes under `log_level=trace` (`b205e4f8`; `dx12-injection-bootstrap.md`, `VulkanLayerTargetListTest.ZeroInjectableTargetsClearsPersistedListEvenUnderTraceLogging`).
- Pending: live hardware run with elevated CE against a medium-IL Steam/Vulkan game (e.g. Dota 2 / Longshot).

### 2026-12-13 - Web UI agent timed out on UAC-disabled / elevated-shell systems ("did not connect to its pipe in time")

- User session `20261212_154721` (build 0.1.7164, elevation service active): `elevated=true`,
  `[WebUI.Agent] launch identity: elevated tray, shell token of the same account`, then 5.004 s later
  `the agent did not connect to its pipe in time`, blocking Browse, Find games and Add a game (`refused: scan/no_agent`,
  `choose/no_agent`).
- Root cause: when UAC is disabled (`EnableLUA=0`) or the built-in Administrator runs the desktop without Admin Approval
  Mode, `explorer.exe` itself has `TokenIsElevated=1` (`TokenElevationTypeDefault`). `DuplicateShellToken()` handed that
  token to the agent, `agent_main.cpp` refused `IsProcessElevated()` unconditionally (`AgentExitCode::Elevated` = 7), and
  `AgentHost::ConnectAndAdmit` waited only on `io_event_` (never `process_`), hiding exit code 7 behind a 5 s timeout.
- Fix (`webui-agent.md`, Pipe): classified `AgentTokenElevation` (`Unelevated`, `SplitElevated`, `DefaultElevated`),
  updated `DecideAgentLaunchIdentity` and `DecideAgentElevationAllowed` (UAC split-elevated still always refused;
  same-account `DefaultElevated` matches an equally `DefaultElevated` desktop shell and uses `Own` without requiring
  `seclogon`), added `S:(ML;;NW;;;ME)` to `BuildAgentPipeSddl`, passed `LOGON_WITH_PROFILE` / `winsta0\default` /
  `CreateEnvironmentBlock` for `Shell` launches, and waited on `process_` in `ConnectAndAdmit` to surface early exit
  codes immediately (`WebUiAgentHost.*`).
- Pending: confirmation on an affected UAC-disabled / built-in Administrator user system.

### 2026-12-12 - Dota 2 Vulkan SDR overlay colors washed out on `_SRGB` swapchains

- Session `20261212_130144`: `vulkan_layer.log` showed `Render pass format=43` (`VK_FORMAT_R8G8B8A8_SRGB`) with
  `encoding=SDR-G22-P709`. Because `hdrMode=0` wrote sRGB vertex colors verbatim to an `_SRGB` attachment, hardware
  linear-to-sRGB OETF double-gamma-encoded every label (GPU/CPU/RAM/VRAM washed out toward white).
- Fix (`overlay-rendering.md`): added `kOverlayModeSdrSrgbTarget = 3` in `presentation_color.h` + `IsVulkanSrgbFormat` /
  `IsDxgiSrgbFormat`, linearized in both Vulkan SPIR-V and DirectX HLSL overlay shaders when `hdrMode > 2.5` (zero extra
  passes/copies), inspected bound RTV desc format in `dx11_hook_overlay.cpp`, and saved/disabled/restored
  `GL_FRAMEBUFFER_SRGB` on GL 3.0+ in `gl_overlay_state_policy.h`. Verified with unit tests and real WARP D3D11 sRGB
  pixel readback (`DX11OverlayBackendTest.SrgbRenderTargetModePreservesSrgbOverlayColors`).
- Pending: live Dota 2 Vulkan visual confirmation.

### 2026-12-12 - Vulkan HDR game showed "DX12" and saved washed-out screenshots (late attach)

- Session 20261212_092059: the game was added while running, so CE injected 65 s late and the Vulkan layer never
  loaded. The DX12 hook took NVIDIA's DXGI transport (`module=nvoglv64.dll`); its HDR10 colour space was set before
  the attach (`tracked=0`), so the screenshot was one SDR PNG. The normal start path (layer resident) is unchanged.
- Fixes (`dx12-injection-bootstrap.md`, `screenshots.md`): driver-transport detection by ICD exports keeps CE's
  pacing/latency/buffer overrides off it and labels "Vulkan (via DXGI)"; unknown vs default colour space with a WGC
  retake on HDR displays; Games add `running` + restart hint; `[Scan] Late attach` warning; d3d12 log wording.
- Pending: live late attach on an HDR Vulkan title; a Dota 2 Vulkan session log.

### 2026-12-12 - Finished recording kept its capture_stage_ name (rename error 32)

- Session 20261212_100830: `output_renamed_to_staging error=32`. Our handles were closed; the thumbnail cache showed a
  Web UI thumbnail of the staging file (pre-trailer size) at 10:09:01.300 against the rename at .283 - Home re-lists
  recents on every recording event.
- Three fixes (`recording-output-paths.md`, `webui-library.md`): FFmpeg patch 0008 (file opens share delete); the
  reservation holds DELETE and renames/deletes through its own handle, writers use `kWriterShareMode`, PNG via memory
  stream; the web UI marks staging files `inProgress` and refuses to picture, probe or play them while writing.
- Pending: a hardware recording stopped from Home, a replay save, PNG/AVIF screenshots, audio-only.

### 2026-12-12 - Games: profile delete always refused; Strange Brigade's DX12 build not found

- Delete said "[Profile.Strange Brigade] process/window_title='' is invalid": `ce_settings_remove_section` left the empty
  header, an invalid profile, so the commit check refused every delete. Now the section goes (`configuration.md`,
  settings introspection API).
- Discovery offered only `StrangeBrigade_Vulkan.exe`: the three programs tie on the name rule. Builds beside the chosen
  one are now listed as variants (`webui-agent.md`, the executable ranking).
- "Adding sometimes fails silently": no evidence. Session 20261212_091918 has one add (succeeded); 20261212_090406 has two
  Browse dialogs answered ERROR_CANCELLED by Windows. Every add outcome and refusal is logged, and the page turns every
  failed request into a visible message.
- Pending: delete, both Strange Brigade entries and adding the DX12 one on hardware.

### 2026-12-12 - Elevated tray refused its own desktop-user agent (portable build)

- User report (portable, no elevation service): "desktop-user agent could not be started ... the desktop shell did not
  name the desktop user", Browse opened nothing, Find games empty, Library empty. Root cause: `ResolveAgentUserSids`
  left the desktop SID empty both for an unreadable shell and for a shell of the *same* account, and an elevated tray
  refused on empty - i.e. in the ordinary UAC split-token case. Now `DecideAgentLaunchIdentity` (`webui-agent.md`, Pipe).
- VALIDATED 2026-12-12 on portable 0.1.7683: "launch identity: elevated tray, shell token of the same account", agent
  started, admitted and replaced on a root change; Browse, discovery and Library worked for the user.

### 2026-12-11 - Streaming became its own start; recording and streaming in the tray menu

- `[Streaming] enabled=true` used to turn every recording start into a broadcast while the UI said "Start recording".
  Current state: `live-streaming.md` ("A stream is its own start").
- The recording commands moved from `engine.cpp` (over 800 lines) to `engine_recording.cpp`.
- Pending: a real stream from a game, switching stream -> recording -> stream, and the tray items.

### 2026-12-11 - Library playback jumped at every piece; a benchmark started itself

- Sound that led a piece's picture by the pre-roll made Chromium delete the previous piece's last 26 pictures
  (`webui-agent.md`). The rows that pinned the lead were wrong about what a seek needs, and are turned around.
- The player never named the length on its `MediaSource`; a stale press counter started a benchmark in the next game;
  an untimed first frame flattened its chart (`webui-library.md`, `webui.md`).
- Pending: the installed build in the person's own browser window, native HDR output, the benchmark hotkey in a game.

### 2026-12-11 - Web UI: a 23-point round, and real 10-bit AV1 captures in the browser

- Current state: `webui.md` ("The 23-point round"), `webui-library.md` (player), `webui-agent.md` (bodies, segment size),
  `configuration.md` (`initial`), `overlay-rendering.md` (name colors), `pseudo-overlay.md` (mode 3).
- Root causes worth keeping: the shipped agent never installed `probe_media` although body and tests existed, so the
  player waited for a length for ever (tests now ask the installer, not the body); resolved paths were the stored text;
  "stored" was taken for "changed" in the reset rule; a 32 MiB piece limit below one group of pictures at 160 Mbit/s; a
  dialog's close event that arrives after the next file was opened put the old one back.
- Force DLSS super resolution (UE5) is implemented but has never run in a game; its rows are marked experimental.
- Pending: the installed build with a real agent, the desktop warning's mode 3 and the overlay's name colors in a game.

### 2026-12-11 - Web UI: network folders, game discovery, the Games page and injection per game

- `3146dfd1`, `93a205a9` and the Games commit after them. Current state: `webui.md` ("The Games page"), `webui-agent.md`
  (pick dialog, scan), `configuration.md` (`needs_injection`).
- Root causes worth keeping: the agent refused every UNC path, and a mapped folder came back as UNC; a background
  process's dialog needs a topmost owner to show in front of a browser; Home and the Library read the first files by name,
  not the newest; Battle.net's `product.db` keeps the install path in field 3 -> 1; Epic's 2026 launcher writes a new
  journal; the Xbox packages spent the scan's budget before Battle.net's turn.
- Add game used to write no `video_capture` without an anti-cheat marker, and the loader reads a missing line as `none`:
  such profiles recorded no video. Every add now writes both facts.
- The Record button looked rough outside Home because `.button` (components.css) loads after layout.css and beat the
  single-class rule for the arrow half: full padding and four rounded corners.
- Pending: a recording into a network folder, the dialogs over a real browser, starting an Epic and a Battle.net game
  from the page.

### 2026-12-11 - Talos: a screenshot under DLSS frame generation hung the GPU

- Session `20261211_092313` (0.1.7668): inject recording, Steam, ReShade, OptiScaler, both third-party exclusions on. The
  held clean screenshot left its request pending, PostSL served it too and took the readback slot, and the refused hold
  released its texture, list and allocator in flight. Now one owner with the readback prepared first; see `screenshots.md`
  ("Held D3D12 screenshot"). Vulkan, D3D11, D3D9 and OpenGL holds were checked: their present sites honour the frame's
  capture marks, and Vulkan fences its slot whether or not the readback was taken.
- No CE dump existed: UE reports a lost device with exception `0x8000` (the exception stream of every GPU crash Talos
  recorded), CE knew only the assertion `0x4000`, and the exit with code 3 from the game's own image read as quitting with
  FG on. Both the exception and an exit that follows device removal dump now; see `regression-testing-and-logging.md`.
- New log line: `Screenshot request N read from back buffer` names the direct route, so a shot's route is never inferred.
- Pending: a hardware run of the same stack. Expect `CE's overlay drawn onto the clean pre-third-party screenshot ... queued=1`.

### 2026-12-11 - Reduced non-whitelisted game footprint (Vulkan gate, process identity, sensors)

- `1b18f8e2`..`b415fd3e`: Five targeted reductions with zero UX regression:
  - `QueryProcessIdentity()` now tries handle-less `SystemProcessIdInformation` before `OpenProcess`, and `InjectionManager::IsWhitelisted()` pre-filters path selectors by executable basename before querying full paths.
  - `VK_LAYER_CE_gate` no longer calls `GateLog()` / writes `vulkan_layer_early.log` on decline under default `log_level=trace` (opt-in via `CE_VULKAN_GATE_LOG=1`); empty/deny-only policies short-circuit before parent/shared-memory lookups; `ReadActiveSourcePid()` maps only the header prefix before `runtimeState`.
  - `VulkanLayerResidency` registers `ImplicitLayers` only when `HasInjectableTargets(config)` is true (or on `--launch`), and prunes CE-owned entries on startup/reload when zero injectable targets remain while staying resident across shutdown when targets exist.
  - Installer pre-stages `<installDir>\vulkan_layers\b<build>` (read-only Program Files ACLs); `BuildRegistrationPlan` reuses it when complete instead of copying unsigned DLLs into `%LOCALAPPDATA%` (portable builds retain `%LOCALAPPDATA%` fallback; uninstall cleans both).
  - `sensor_service.cpp` activates `HardwareSensorSources` only for injected targets (`TargetNeedsHardwareSensors`), leaving WGC/DXGI screen-grab recordings free of hardware sensor bridge wakeups without touching the system PawnIO driver.

### 2026-12-11 - Tray menu theme, settings reset in setup

- Tray: Win32 popup menus are light unless the process opts in through uxtheme; see `process-ipc.md`. Verified with a
  rendered menu in the dark theme; light theme, a live switch and contrast themes are covered by the injected tests only.
- Setup: "Reset all settings to the defaults" with a dated backup; see `installer.md` ("Settings reset").
- Found on the way: the settings undo journal was applied to whatever `config.ini` existed at the next start, so it could
  overwrite a file that had replaced the torn one. It now compares creation time with the journal's last write.
- Pending: a real elevated update with the reset ticked.

### 2026-12-11 - Web UI: fifteen points of user feedback

- `a18c631a`..`02358e2e`, one commit per area: search, scrollbars, advanced rows, record menu, Home's live strip, thumbnails,
  overlay settings and preview, Audio page. Current state: `webui.md` ("Shell, Home and preview changes", "Audio routing"),
  `webui-library.md`, `overlay-rendering.md`.
- Root causes worth keeping: session size and bitrate were only measured in one capture mode (Home's card was empty in the
  others); free space was asked on the app loop and never for UNC paths; nine overlay keys were parsed, saved and drawn by
  nothing since the layout rewrite; a profile's bare keys (`audio_enabled`) never reached the page's per-profile index.
- An existing `config.ini` that still spells the old overlay colours now shows them; `auto` is the neutral look.
- Pending: no recording, game or real installation has run on it yet.

### 2026-12-09 - Idle CPU and timer-wakeup reduction in elevation service and helpers

- Live idle WMI perf sampling on Windows 11 showed the two dominant idle costs were the brokered LHM `.NET` sensor
  bridge (~2.78% of 1 core, 20.7 ctx/s, 68 MB RAM, continuously polling and discarding samples with no target) and
  `elevationservice/service_trace.cpp`'s 8 ms `FlushTraceW` thread (~0.80% of 1 core, 151 ctx/s + 73.7 ctx/s on
  `System` `nt!EtwpLogger`), while `ControlTraceW(EVENT_TRACE_CONTROL_QUERY)` confirmed Windows 11 already honored
  `LogFileMode=0x18800110` (`EVENT_TRACE_USE_MS_FLUSH_TIMER`) with `FlushTimer=1` ms (`BuffersWritten` ~1/s).
- `02ea4d81`: Added `captureengine/sensors/sensor_idle_policy.h` (`IdleLifecycle`, 15 s idle retention) and reordered
  `sensor_service.cpp` so native NVML/PDH providers and the LHM bridge start only once a target is active, never sample
  while idle, and tear down cleanly after 15 s idle (`SensorIdlePolicyTest.*`).
- `a143c35e`: Added `HasKernelMillisecondFlushTimer` / `SessionUsesKernelMillisecondFlush` in
  `common/platform/display_timing_etw.h`; `elevationservice/service_trace.cpp` and `display_timing_service.cpp` now skip
  redundant 8 ms `FlushTraceW` polling when the kernel millisecond flush timer is confirmed active, retaining 8 ms as
  a fallback (`DisplayTimingSessionModeTest.*`).
- `449b5aba`: `logger_service` now waits indefinitely on `LogRingReadyEvent` once attached to an idle session
  (`LoggerServicePolicyTest.*`), and warm-started `media` helpers wait on their IPC doorbell at 50 ms instead of
  polling every 5 ms while not recording (`MediaRoleContextTest.*`).
- Live post-install idle re-measurement on the newly packaged service remains pending user install.

### 2026-12-09 - Web UI redesign, second part: Library day groups, deferred agent roots, wizard layout

- `list_folder` records gained the write time (`name|size|F|modified`); one `FormatListEntryRecord`/
  `ReadListEntryRecord` pair replaced three route-local parsers. Library items carry `modifiedMs` and the page groups by
  day (`js/library_days.js`); thumbnails now send the real write time as `mtime`.
- Root cause found on the way: `AgentRoots` dropped a configured folder that did not exist at agent start, so the
  benchmarks folder made by the first report (or a recordings folder made by the first recording) stayed refused all
  session - the session only restarts the agent when the roots' text changes. Deferred roots fix it
  (`AgentPathsTest.ADeferredRoot*`); a missing listed folder now refuses with `AgentRefusalCode::NotFound`, which the
  Benchmarks route answers as `missing:true` and the page as an empty state.
- Wizard: two-pane layout in `styles/wizard.css` (out of `views.css`). Browser suite 26/26 with rail and day checks.
- Not covered by a browser step: the Benchmarks empty state (the fixture always has reports); its route is unit-tested.

### 2026-12-09 - Web UI redesign, first part: shell, Home, settings rows; settings saves under Program Files

- `4c7e98e8`: `config.ini` saves rewrite in place (with an undo journal under `%LOCALAPPDATA%`) when its folder refuses
  new files, which is every Program Files install - the cause of the first-run wizard reopening on every start.
  `b490c93f`: the apply route's request id comes back as the `command` event, so the page reports the real write.
- Redesign (approved via `temp/webui-redesign-preview/`): new tokens/shell, `shell_chrome.js`, Home hero +
  `home_summary.js`, inline advanced rows behind a stored `settingsDetail` preference, floating apply bar.
- Found while previewing: without `.app { grid-template-rows: minmax(0, 1fr) }` the document scrolled instead of
  `#content`. 25 browser steps pass after the pinned geometry (no footer, 248/64 px sidebar) was updated.
- Details: `webui.md` ("Shell and settings layout after the 2026-12-09 redesign").

### 2026-12-09 - Web UI plan section 10 complete: audio routing matrix, Games find tabs, Backup and logs

- Commits `c1105eb3..f3fccc70`: split `store.js`/`rows.js`/`settings.css` below 750; numbered audio addresses kept in
  their own section (`ini_names::SplitSettingAddress`; the draft used to rebuild `[SystemAudio.1]` as `1.track`);
  `AppConfig::audioRoutes` published as the snapshot's `audio`; the routing matrix; `list_windows` + recent targets on
  the Games page; settings-file/log viewers through the agent (settings file admitted read-only via `--file=`) and the
  server-redacted diagnostic summary; `boot.js` now hands the `hotkey` event to the armed row (capture never finished).
- Evidence: the new browser step 8l failed before the `boot.js` fix and passed after; 25 browser steps pass.
- Details: `webui.md` ("Audio routing, the Games find tabs and Backup and logs"), `webui-agent.md` (`list_windows`,
  read-only file admission).
