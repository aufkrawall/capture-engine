# llm-wiki Log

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

### 2026-12-08 - Web UI completion pass: schema 500 fix, branding, worker pool, UX/devices/URIs, replay estimator, Home recent captures, facade split

- Landed nine focused commits (`81488109..48a5ee45`):
  1. `81488109`: Fixed HTTP 500 on `GET /api/v1/settings/schema` (`JsonWriter::RawJson` scaled validation caps to the
     full runtime schema document while keeping depth/UTF-8/syntax validation) and added `[WebUI.Settings]` logging +
     full runtime `ce_settings_describe()` route regression test.
  2. `25befce2`: Unified user-visible product naming to **Capture Engine** (with a space) across Web UI assets, HTTP
     error pages, tray menu, and dialogs while preserving all technical identifiers.
  3. `751f3fd2`: Added `WebUiWorkerPool` (2 below-normal threads, bounded queue) for blocking routes (`/api/v1/games/*`,
     `/api/v1/library/*`, `/api/v1/benchmarks/*`, `/api/v1/overlay/preview`, `/api/v1/camera/preview`,
     `/api/v1/commands/target/launch`, `/api/v1/settings/pick_folder`, `/api/v1/devices`); hardened route atomics/mutexes;
     added `AgentHost::stop_event_` wakeup, op-aware timeouts, and split `agent_host_security.cpp` under 800 lines.
  4. `90f40d01`: Masked secret-flagged settings with Show/Hide toggle, wired live `UI.show_config_keys` key chips, and
     added `POST /api/v1/settings/pick_folder` + **Browse** buttons on all `path` rows (including wizard Step 1).
  5. `78e43021`: Expanded `Ctrl+K` command palette to search settings across all pages (including help text and INI keys)
     and added **Open** / **Show in folder** action buttons to recording, replay, and screenshot toasts.
  6. `644c4f49`: Split `webui_runtime_facade_capi.cpp` (878 -> 461 lines) into `webui_runtime_facade_settings.cpp` +
     `webui_runtime_facade_internal.h`.
  7. `a6ec8fd4`: Added allowlisted game-launcher URI launch (`IsAllowedGameLaunchUri`, `ShellExecuteExW` as desktop user)
     and inline-confirmed profile deletion (`POST /api/v1/games/remove`).
  8. `f20384cf`: Added `GET /api/v1/devices` (`EnumerateDevices` over `ce_enumerate_*`) and live monitor/camera/audio/
     encoder pickers (`js/devices.js`).
  9. `48a5ee45`: Added live `replay_estimator` card on Recording -> Replay buffer, Home **Time left** stat + **Recent
     captures** strip, aligned `SettingsWireContract` across all 7 settings paths, and fixed the latent `test_7d` E2E
     race (`wait_for_preview_pixel` instead of truthy blank canvas readback).
- Refreshed `llm-wiki/webui.md` and `llm-wiki/webui-agent.md`, and rotated 2026-12-06 entries into `archive-2026-W49f.md`.

### 2026-12-08 - Web UI review follow-up complete: segmenter split, structured too_large retry, cache reparse hardening, mix sample checks, real-segmenter E2E

- Closed every item from the previous handoff in five commits (`08f58435..321d9b1e`):
  1. Split `frontend/agent/agent_media_segment.cpp` (773 lines) into `agent_segment_build.{h,cpp}` (FFmpeg container
     I/O, seeking, pre-roll and fragmented MP4 output; 58 + 465 lines) and `agent_media_segment.cpp` (wire handler,
     path admission, refusal gating and cache; 292 lines).
  2. Extended `kFailedReplyShape` to 0..1 fields with optional `AgentRefusalCode` in field 0 (absent for existing
     refusals, `SegmentTooLarge = 1` for oversized segments), mapped it to `422 segment_too_large` in
     `webui_media_routes.cpp`, and updated `player.js` to halve `pieceMs` only on `422 segment_too_large`, restore
     `pieceMs` on seek walk restarts, and widen `seekPlan` join tolerance to 500 ms with integer ms rounding. Split the
     Node player harness into `tools/tests/webui_player_harness.py` (keeping `test_webui_assets.py` under 800 lines).
  3. Hardened `ReadAgentCacheFile` (`webui_agent_cache_file.cpp`) with `FILE_FLAG_OPEN_REPARSE_POINT` and
     `FILE_ATTRIBUTE_REPARSE_POINT` rejection before path resolution/reads, with symlink and junction tests.
  4. Added decoded AAC waveform assertions in `tests/test_webui_agent_segment_audio_grid.cpp` (2x in-phase sum RMS,
     opposite-phase cancellation <0.02 RMS, and full-scale clipping without integer wraparound).
  5. Added real-segmenter Chromium E2E test `test_8h_the_library_player_plays_seeks_and_switches_tracks_over_real_segments`
     (`tests/webui_library_real_media.h`, isolated `WebUiServerConfig::segment_cache_root`), and fixed `library.js`
     `onTransport` to keep `dialog.stage.dataset.mode` synced on native-to-MSE fallback.
- Refreshed `llm-wiki/webui-library.md` and `llm-wiki/webui-agent.md` to clear stale `ShellExecuteW` / root-restart /
  mix-trim claims and document pre-roll, structured refusals, reparse hardening and the real-segmenter browser step.

### 2026-12-08 - Second Web UI review: pre-roll, mix refusal, B-frame row; handoff state

- Verified against code: (1) encoded pieces began 21-42 ms after their picture (keep_from_ assumed a predecessor), (2)
  MixIn trimmed a track's first run behind the front instead of the audio_mix refusal, (3) player.js `seekPlan`'s +-1 ms
  tolerance restarts the walk on nearly every in-range seek (buffered end sits up to a frame past nextMs) and 422/502 halve
  `pieceMs` for every refusal, never restored. All real.
- Fixed (2) in 8c84dca2 and (1) in the next commit: the segmenter reads the piece's keyframe (`FirstKeyframeStamp`),
  re-seeks `kSegmentAudioPrerollMs` (200) earlier and feeds that sound; `SegmentAudio::SetStart` anchors the encoder at the
  grid sample at or before min(first run, picture start) and keeps from `max(anchor, floor(start) - 1024)` - the frame
  before the one holding the picture, never the priming packet. Copied tracks carry the whole pre-roll (identical packets).
  New rows fail on the old code (5 rows incl. the exact first kept pts).
- Claim (4) (release_held inflates a reordered picture's duration when dts is missing) NOT reproduced: with a real,
  decodable High-profile stream (I_PCM IDRs + skip P/B slices, generated in
  `tests/test_webui_agent_media_segment_pieces.cpp`; source video_delay 2) every output picture lasts 40 ms with and without
  a frame-period fix, so no product change; the row stays as a pin. This build has the H.264 decoder but no H.264 parser:
  a synthetic stream with an unparsable SPS gets dts = pts and the segment is refused ("mux") - real encodes decode in the
  probe, so this only hits garbage bitstreams.
- Left for the next agent: (3) needs the refusal reason on the wire - kFailedReplyShape allows 0 fields; plan was an
  optional field 0 on failed replies (too_large), route code `segment_too_large`, player retries only that, `pieceMs`
  restored on a walk restart, seek join tolerance ~500 ms. Also: `FILE_FLAG_OPEN_REPARSE_POINT` +
  reparse-attribute refusal in `webui_agent_cache_file.cpp`; `llm-wiki/webui-library.md` still says `ShellExecuteW` and
  (near L227) that root changes wait for the next agent start; `llm-wiki/webui-agent.md` needs the pre-roll and the mix
  refusal; a real-segmenter Chromium E2E row (`webui_library_steps.py` still mocks media_segment); a sample-value
  assertion for the mix. `agent_media_segment.cpp` is at 773 lines - split before growing it. No closing gate ran after
  8c84dca2.

### 2026-12-08 - Segment audio review fixes merged and pinned; three small Web UI fixes

- `segmenter-audio-review-fixes` merged (b2b62861), then 8c79ae00 finished the audio unit: encoded pieces start on the
  1024-sample grid, drop packets before `keep_from_` (grid + one frame: the encoder's priming), and run 100 ms
  (`kSegmentAudioOverlapMs`) past the slice; the mix window opens once and moves back to an earlier-starting track while
  nothing is emitted; `-1` encodes ALAC/PCM and copies only browser codecs or undecodable ones. Rows in
  `tests/test_webui_agent_segment_audio_grid.cpp` (55a6648e); each check failed with its fix reverted (off-grid pts 704,
  first pts 47104 < 48000 with priming kept, end 96256 < 100800 without overlap, mix start 4096 > 2048 without the move).
  The frame-writability call has no row: this build's AAC encoder copies samples before `avcodec_send_frame` returns.
- `fragmentTypeOf` answered a type without a track it could not name (458d86d8); `open_external` admitted folders and read
  an undefined `GetLastError` after `ShellExecuteW` (b7fd35a9, now `ShellExecuteExW`, "Win32 2" for a missing file); a
  one-track recording showed the switcher because the file's own audio became a third entry (2fdb8598).
- Rotated this log: 2026-12-05..04 to `archive-2026-W49e.md`, 2026-12-03..02 to `archive-2026-W49d.md`.

### 2026-12-08 - Web UI review fixes: segment confinement, piece timeline, MSE player, settings plumbing, agent roots

- Verified a pasted external review against the tree; fixed what held (commits 53518054..ed771786): the segment
  read-back was opened with the tray's token unconfined (now `webui_agent_cache_file.h`, shared with thumbnails); every
  media segment started at t=0 because the mp4 muxer's `make_zero` default and a missing `frag_discont` (found while
  fixing the player, not in the review; `test_webui_agent_media_segment_pieces.cpp` failed with 0 ms before the fix);
  `player.js` mixed seconds and milliseconds, opened a video-only H.264 SourceBuffer for every file and lost seeks; the
  INI import's 2 MiB bound was unreachable behind the parser's 64 KiB; draft diagnostics were dropped on 422; the error
  pages carried CSP-blocked `<style>`; the agent's roots never followed a settings change.
- Not done here, because another agent's branch `segmenter-audio-review-fixes` (d528222b..07b981c1, unmerged at the
  time) rewrites `agent_segment_audio.cpp`, `agent_file_ops.cpp` and `library.js`: `av_frame_make_writable` before
  refilling the AAC frame, the mix window re-allocated (3.8 MB) whenever it empties, a track whose sound starts before
  the first-arriving track's (refused as `Mix` on that branch), PTS re-sync after the first frame and the clamp of a
  negative start, `OpenTrack` returning false with an Ok outcome, `extended_data` indexing of packed formats, `EAGAIN`
  on send, `av_packet_rescale_ts` on encoded packets, the AAC encoder's 1024-sample priming at every piece boundary of an
  encoded or mixed track, and `open_external`'s `AgentPathKind::Any` / `GetLastError` after `ShellExecuteW`.
- Checked and dropped: ETag/`If-None-Match` handling (immutable assets are never revalidated and the index is
  `no-store`, so a 304 path would never run).

### 2026-12-08 - Web UI slice 2 item 5: the Library page, its six routes and its player

- The page (`js/library.js`, `styles/library.css`) and its transport (`js/player.js`) are the first UI that reads the three
  media folders; `llm-wiki/webui-library.md` is the topic page it produced, and `llm-wiki/webui.md` keeps the shell,
  the server and the other pages. The three new route units are `webui_library_routes.{h,cpp}` (listing, probe, picture
  read) and `webui_library_actions.cpp` (rename, recycle, reveal), with the shared rules in `webui_library_internal.h`
  and the contract in `webui_library_api.h`.
- Two facts the plan assumed and the tree did not hold, both now recorded in the topic page: (1) the agent's `list_folder`
  record carries no write time, so a tile's capture time is read out of the file name, which is where the runtime writes
  it (`<prefix>_YYYYMMDDTHHMMSSmmmZ_p<pid>_s<seq>`); a hand-renamed file shows an em dash. (2) HDR AVIF + SDR PNG pairs
  are real (`screenshot_encoding.cpp` publishes both under one name seed) and the listing joins them; a capture published
  as AVIF alone has no pair.
- Left out on purpose: a track switcher (`media_segment`'s row has no track field - it waits for a row revision) and
  "open in the default player" as an action of its own (no op hands a document to its shell association as the desk user;
  the page's fallback is the existing `reveal`). Both are stated in the page and in the topic page.
