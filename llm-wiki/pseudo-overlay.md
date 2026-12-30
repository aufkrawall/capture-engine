# Pseudo-Overlay

Last cross-checked: 2026-08-11 (DPI scaling follows the anchor monitor's effective DPI instead of the anchor window's awareness-dependent DPI)

Primary sources:
- `runtime/desktop/pseudo_overlay.h`
- `runtime/desktop/pseudo_overlay.cpp`
- `common/overlay/pseudo_overlay_profile_policy.h`
- `common/overlay/pseudo_overlay_focus_grace.h`
- `common/overlay/pseudo_overlay_focus_grace.cpp`
- `common/overlay/pseudo_overlay_visibility.h` (`ShouldPseudoOverlayBeVisible` pure policy)
- `common/overlay/recording_indicator_policy.h`
- `common/capture/capture_policy/recording_health.h`
- `common/ipc/shared_defs.h` (`RecordingStartIntent`, recording health, and finalization notification fields)
- `common/config/config.h` (`PseudoOverlayConfig`)
- `common/config/config.cpp` (`process_list` parsing, `foreground_acquire_grace_ms`)
- `tests/test_pseudo_overlay_thread.cpp`
- `tests/test_pseudo_overlay_visibility.cpp`
- `captureengine/media/status_overlay_sync.{h,cpp}` (media half of the capture-dark protocol)

## Overview

Controller-side overlay for WGC capture (no injection required). It uses two layered top-level popup windows (`WS_EX_LAYERED | WS_EX_TOPMOST`) running entirely in `captureengine.exe`. A dedicated pseudo-overlay message thread owns window classes, windows, GDI resources, the timer, shared-memory mappings, and every render/update call. Controller calls only publish synchronized desired state and post refresh messages.

The controller pre-resolves `[DesktopOverlay]` once for each process-backed `[Profile.*]` and publishes those compact settings to the overlay thread. While idle, the foreground process selects the effective settings. At the recording-start edge that profile is pinned so focus changes do not alter the active indicator; for injected video, the hook's actual source PID can replace the provisional foreground choice. Title-only profiles do not own setting overrides because the general profile override contract requires `process`.

- `hOv_` (`CE_PseudoOv` class): indicator circle (amber=start pending, red=recording)
- `hWarn_` (`CE_PseudoWarn` class): status/notification text (`STARTING RECORDING...`, `STARTING AUDIO...`, `NOT RECORDING`, capacity/recovery/degraded health, recording finalization, or screenshot saved)

Off by default since 2026-12-30: the shipped template says `enabled=false` (before, `true` with `mode=2`, so every added
game without injection blinked NOT RECORDING). Files written by an older template keep their `true`. While neither the
global nor a profile setting enables it, `DesktopOverlay::Apply` keeps no overlay object at all - switching it off stops the
thread, timer and windows (before, a hidden thread went on polling the foreground window).

Both windows have `WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE` to prevent focus stealing.

## Modes

| Mode | Value | Behavior |
|------|-------|----------|
| `InformationIndicator` | 0 | Amber pending or red live indicator circle only |
| `WarningAndIndicator` | 1 | Indicator plus amber startup text or `NOT RECORDING` warning |
| `WarningOnly` | 2 | Amber startup text or `NOT RECORDING`; windowless during established recording except sanctioned notifications |
| `MessagesOnly` | 3 | No dot and no warning; the startup text and every notification stay. The Games page's warning switch writes it |

## DPI Scaling

The pseudo-overlay runs in `captureengine.exe`, which is PerMonitorV2-aware via its
manifest, so its layered windows are presented in physical pixels on the anchor monitor.
The font height (`-S(40)`), circle insets, and text padding are multiplied by
`scale = dpi / 96`, where `dpi` is the **anchor monitor's effective DPI**
(`GetDpiForMonitor(MDT_EFFECTIVE_DPI)`, pure fallback policy in
`common/overlay/pseudo_overlay_dpi_policy.h`).

The scale deliberately does NOT come from `GetDpiForWindow(anchorWindow)`: that API
returns the DPI as seen through the *window owner's* DPI-awareness context (always 96
for DPI-unaware apps, the system DPI for system-DPI-aware apps, and the monitor DPI only
for per-monitor-aware apps). Using it made the overlay text change size on the same
monitor whenever the foreground app switched between differently-aware processes, and a
transient `GetDpiForWindow() == 0` fell back to the primary-monitor-oriented system DPI.
An additional startup bug: the no-window fallback used the `stickyAnchorDpi_ = 96`
member, which is truthy, so the first anchor resolution always yielded a hardcoded 96
instead of `GetDpiForSystem()` until an anchor window appeared. All three paths now
resolve to the anchor monitor's effective DPI with `GetDpiForSystem()` / 96 only as
fallbacks (`ResolveAnchorInfo` -> `GetMonitorEffectiveDpi`).

**Invariant:** on one monitor, the overlay font size is identical regardless of which
process owns the foreground/anchor window; it changes only when the anchor monitor
changes or its effective DPI changes.

Regression coverage: `tests/test_pseudo_overlay_dpi.cpp` (monitor DPI wins, system-DPI
fallback, never-0 contract).

## Timer

- A thread timer fires every **500ms** and drives shared-state polling, focus/anchor policy, warning blinking, notifications, and rendering.
- Controller intent, config, screenshot, and overload changes post `kMsgRefresh` to the UI thread, so hotkey feedback does not wait for the next timer tick.
- Media-owned status changes (live recording, terminal failure, capture-dark request) arrive through the status-sync event below instead of the 500 ms poll. See "Capture-Dark Handshake".
- `Init` waits at most five seconds for a readiness event after the thread creates its message queue and UI resources. `Shutdown` posts `kMsgShutdown`, joins the thread, and leaves all window/GDI/shared-memory teardown on the owning thread.

## Visibility Policy & Mode-2 "Inactive While Recording" Contract

Whether the overlay should have ANY visible window this update is decided by the pure helper
`ce::pseudo_overlay::ShouldPseudoOverlayBeVisible(...)` in `common/overlay/pseudo_overlay_visibility.h`
(unit-tested in `tests/test_pseudo_overlay_visibility.cpp`). The live `ShouldOverlayBeVisible`
wrapper in `pseudo_overlay.cpp` just fills the inputs and delegates.

Visibility terms:
- **Indicator** — pending or live recording state and `mode != 2`.
- **Startup text** — pending video/audio state and `mode != 0`, unless the media-owned capture-dark request is set (see "Capture-Dark Handshake").
- **NOT-RECORDING warning** — `warnVisible` only while the resolved state is idle.
- **Recording-health warning** — `showEncoderOverloadWarn && now < overloadWarnUntil`; active overload, recovery debt, and latched degradation have distinct text.
- **Recording-finalization notification** — idle-only finalizing/saved/degraded/canceled/failed feedback from the shared media-owned notification.
- **Screenshot notification** — `now < screenshotNotifyUntil`.
- **Ghost keepalive** — `alwaysRender` (explicit opt-in).

**Mode-2 contract:** with `mode=2` and a recording active, the overlay is inactive (no windows,
no `UpdateLayeredWindow`/`SetWindowPos`, no `EnsureOverlayWindows`) **except** sanctioned
recording-health and screenshot notifications. Those may spawn a short-lived topmost
window mid-recording (accepted as singular slight-stutter events). The steady-state timer does NOT
call `UpdateOverlay` in this state; only lightweight CPU polling runs (no window/plane work).

## Capture-Dark Handshake (2026-08-05)

A screen-grab recording captures the composited desktop, so this overlay's own recording-start status is captured with it. Two independent latencies used to put `STARTING RECORDING...` into the recorded file:

1. The live transition is published by the **media** child into shared memory, and the overlay only observed it on its next **500 ms** poll (160 ms measured in a real session).
2. The first live frame's content predates the live handoff by the whole WGC/DXGI content delay (332 ms measured), because the look-ahead reservoir is captured during warmup and preserved across the handoff.

Roughly half a second of amber startup status therefore ended up at the start of recorded files, whatever the notification latency. The fix cuts at the only correct point: **the status must be off screen before the capture pipeline starts**, not when file output goes live.

- **Flag:** `kCaptureRuntimeFlagStatusOverlayDarkForCapture` (media-owned, `runtimeFlags`). While set, the pending startup status renders nothing — text *and* amber indicator circle, all modes (`OverlayVisibilityInputs::statusDarkForCapture`, unit-tested in `tests/test_pseudo_overlay_visibility.cpp`). Live indicators are never affected: media releases the request in the same publication that turns the state live.
- **Events:** `Local\CE_StatusSync_<controllerPid>` and `Local\CE_StatusDark_<controllerPid>` (`GenerateStatusOverlaySyncEventName` / `GenerateStatusOverlayDarkAckEventName`). The overlay keys them on its own PID; media uses the controller PID its IPC endpoint authenticated against the pipe server (`ProcessIPCServer::ControllerPid()`), so the pair cannot bind to a foreign process and a unit-test process gets its own isolated pair.
- **Flow:** media sets the flag and signals sync immediately before `StartWgcRecordingCapture` / the encoder thread (`ce::status_overlay::RequestDarkForCapture`), then waits up to **300 ms** for the ack. A dedicated watcher thread in `PseudoOverlay` waits on the sync event and posts `kMsgStatusSync`; the **UI thread** — the only thread that owns windows and GDI — updates the overlay, calls `DwmFlush()` twice, and only then sets the ack. Two flushes because hiding a layered window is asynchronous to composition: the first flush can still return for the pass that was already in flight with the window in it.
- **Fail-open everywhere:** no overlay (disabled by config, never created) means no events, so media logs `No controller status consumer` and continues with no wait at all. An unresponsive consumer costs the bounded 300 ms and a `[StatusOverlayDark]` warning; a recording start is never blocked. Since 2026-10-19 `RequestDarkForCapture` returns a `DarkHandshake` (`kNoConsumer` / `kAcknowledged` / `kTimedOut`) and logs one `[StatusOverlayDark] handshake=<name> waitedMs=<n>` line per recording start; consumer presence is the event pair itself (both events must open), so no spawn flag is needed. `tests/test_status_overlay_sync.cpp` decides the path from the outcome, never from elapsed time.
- **Release:** `SetRecordingVisibleState` (both directions) and `PublishRecordingStartFailure` clear the flag and signal sync, so the live REC indicator also stops waiting for the 500 ms poll.
- **Inject overlay:** `overlay_adapter` honors the same flag (`FrameLayoutSnapshot::recordingStatusDark`) so an injected game captured through WGC does not draw the startup status into the frames capture is about to read. Best-effort: the hook picks the flag up on its next present and does not participate in the acknowledgement.

## Recording Health And Finalization Feedback

`show_encoder_overload_warnings` defaults to true and now covers the recording-level health result, not only the current encoder bottleneck bit. Sustained capacity loss can show `!VIDEO DEGRADED!`; after capacity returns while CFR debt is still being repaid it can show `!RECOVERING!`. These warnings consume telemetry only and never change encoder settings, frame scheduling, timestamps, or audio.

The controller's stop-command `Ack` means only that media accepted the stop. The pseudo-overlay therefore shows `Finalizing recording...` at that point and does not claim success. The disposable media child publishes `Recording saved` or `Recording saved - video/audio/audio and video degraded` only after `MediaEngine_StopRecording` has completed its bounded stop attempt and the output was actually published. Pre-live cancellation reports `Recording canceled`; trailer/close/publication failure reports `Recording failed`. A writer timeout remains a strict analyzer/process-lifetime fault, but it cannot turn an already closed and published playable file into a false “not saved” result. The immutable per-recording manifest records the actual publication outcome with `output_saved`. Completion notifications are idle-only and a new recording-start intent clears stale feedback, so an older media child cannot cover a newer active recording. Completion wording and warning color come from one table shared with the in-game overlay (`common/capture/output_completion_notification.h`); the pseudo overlay maps the shared `OverlayNotificationType` onto its own kinds and back through `common/overlay/pseudo_overlay_completion.h` (round trip unit-tested). The degraded values 5/9 mean video; 11-14 are audio and audio-and-video (IPC version 65).

## Recording-Start State Contract

- The controller publishes `RecordingStartIntent::Video` or `AudioOnly` before media/limiter readiness waits and posts an immediate refresh. The shared intent stays active through encoder calibration and hidden-frame warm-up; it has no timeout and does not start the timer.
- The UI thread resolves shared `isRecording`, `audioOnly`, and start intent through `recording_indicator::SelectState`. Live state wins over a stale pending bit.
- Pending video renders amber `STARTING RECORDING...`; pending audio renders amber `STARTING AUDIO...`. A pending transition clears the blinking `NOT RECORDING` state and aborts foreground-acquire grace so feedback can render immediately.
- Pending startup text has priority over screenshot, recording-health, finalization, and `NOT RECORDING` text. Recording-health polling remains gated on established recording.
- Media clears the intent only when it publishes live recording, stop/cancel occurs, or startup fails. The controller also clears its direct-thread fallback on every readiness/command/child-exit/shutdown terminal path.
- Inject-overlay handoff suppression (bypassable via `[DesktopOverlay] coexist_with_inject=true`), profile/global `enabled` and mode, anchoring, foreground behavior, and `alwaysRender` keepalive still apply.

## Message-Pump Health

The two topmost layered windows are now owned and pumped by a dedicated UI thread. Multi-second controller waits such as:
- record-start: `EnsureLimiterProcessReady(10000)` (`main.cpp` ~679, only if `captureSyncEnabled`)
- config-reload: `SyncLoggerAndSensorProcesses` (5s+5s) + `SyncLimiterProcess` (10s) (`main.cpp` ~1341)
- process teardown/sync: `ShutdownIpcChildProcess(…,5000)`, `WaitForSingleObject(processHandle,…)`

can still delay tray work and global-hotkey handling on the controller thread, but cannot starve pseudo-overlay windows after the hotkey has been handled. `[Controller] Main-thread blocked ...` now describes tray/hotkey impact. `[PseudoOverlay] UI-thread stall ...` reports a gap on the dedicated thread itself; it is no longer evidence of controller starvation. The disabled-window lifecycle test verifies cross-thread refresh and joined shutdown without timing sleeps.

## Foreground-Acquire Grace Period (Alt+Tab-in settle)

When a profiled or compatibility-listed target PID (re)acquires foreground focus, the visible pseudo-overlay is
suppressed for `foreground_acquire_grace_ms` (default **2000ms**) before the first
`ShowWindow` / `SetWindowPos` / `UpdateLayeredWindow` call. This avoids racing Windows
MPO / DXGI fullscreen buffer rebinds on Alt+Tab-in, which on some drivers can freeze
the game window (a likely Windows MPO bug, not a CE code bug).

**What is delayed during grace:**
- `EnsureOverlayWindows()` window creation
- `ShowWindow(SW_SHOWNA)` indicator + warning
- `SetWindowPos` move/resize of the topmost popups
- `UpdateLayeredWindow` GDI composition

**What still runs during grace:**
- Sticky anchor refresh (`ResolveAnchorInfo()`) so the first post-grace frame is in-position
- Warning blink phase advance (driven by `OnTimerTick` before `UpdateOverlay`) so the first
  post-grace frame is in-phase with the 2s-on / 1s-off cycle
- All internal state transitions (warnActive_, lastOv_, etc.)

**Abort signals (commit immediately even during grace):**
- Recording indicator state change, including the initial pending transition — the
  `recordingStateChanged` flag in the helper short-circuits to `suppressVisibleOverlay=false`
- `foreground_acquire_grace_ms` config change — `UpdateConfig` resets the in-flight grace
  so the new value is honored on the next acquire

**Logging breadcrumbs** (in `pseudo_overlay.cpp`):
- `Foreground grace started pid=… grace=…ms (was: hadTarget=…, prevPid=…)`
- `Foreground grace elapsed pid=… waited=…ms`
- `Foreground grace aborted: focus_lost (was pid=…)`
- `Foreground grace reset: grace_ms changed N -> M`
- `Foreground grace skipped: grace_ms=0 (pid=…)`

**Config:**
```ini
[DesktopOverlay]
foreground_acquire_grace_ms=2000   ; 0 disables, 10s max
```

The pure policy helper `ce::pseudo_overlay::ComputeFocusGraceDecision(...)` in
`common/overlay/pseudo_overlay_focus_grace.h` is fully unit-testable without Windows APIs.
See `tests/test_pseudo_overlay_focus_grace.cpp` for the focused regression coverage.

**Asymmetry:** focus-out is NOT debounced — when the user Alt+Tabs AWAY from the
whitelisted game, the windows destroy immediately (current behavior). Only the
focus-IN path is debounced, which is the direction that races MPO / fullscreen rebinds.

## NOT RECORDING Warning Logic

Every timer tick in `OnTimerTick()`:

1. Resolve the foreground process and its effective application-profile settings
2. Treat a video profile as a warning target automatically; otherwise check the global compatibility `process_list`
3. If that target is focused and the recording state is idle → activate blinking warning
4. Blink pattern: 2s visible / 1s hidden (3000ms cycle)
5. If match is lost or recording becomes pending/live → deactivate warning
6. Foreground-grace tracking is updated first; the warning blink phase is advanced
   during grace so the first visible frame after grace is in-phase.

## Foreground Process Detection (`IsForegroundTarget`)

`RefreshActiveProfileConfig()` obtains the foreground HWND/PID, caches the normalized executable name while that PID remains foreground, and performs an exact case-insensitive lookup in the pre-resolved profile settings. A video profile is a warning target without another whitelist. If there is no video-profile match, the pure policy helper checks the global pipe-delimited `process_list`. `IsForegroundTarget()` then returns the cached result without repeating process queries several times in one overlay update.

While a recording is pending/live, the selected profile remains pinned. A matching source PID from an injected-video profile is stronger evidence and can replace the foreground selection. WGC/DXGI routes retain the profile chosen at the hotkey edge because they do not publish an injected source PID.

`GetForegroundTargetPid()` is a lighter-weight variant that returns the raw foreground
PID without consulting the whitelisted process list — used to feed the grace policy.

## process_list Compatibility Parsing

`common/config/config.cpp:1205-1221` — supports two formats:

**Pipe-delimited (single line):**
```
process_list=Game1.exe|Game2.exe
```
Handled directly: `NormalizePseudoOverlayProcessList(rest)`.

**Multi-line parenthesized block:**
```
process_list=(
Game1.exe
Game2.exe
)
```
First-pass parser enters multi-line mode when `rest == "("` after Trim.

## Known Pitfalls

- **Trim charset**: `Trim()` default chars = `" \t\r\n\"()"`. For the process_list opener check, use `Trim(rest, " \t\r\n\"")` — omitting `()` — so `"("` is preserved as the comparison value.
- **`;` comments inside multi-line blocks are skipped** at `config.cpp:938-939` before reaching the pseudo-process-list handler. Entries starting with `;` are silently ignored.
- **Empty multi-line block**: If all entries are `;`-commented, `pseudoProcessList` stays empty, `pseudoProcessListSet` is true, and the `GetStr` fallback is blocked. Process list remains empty — no warning possible.
- **Profile replacement:** a process-backed video profile is already a warning target. Keep `process_list` only for unprofiled extra processes or existing configs; profile-local `DesktopOverlay.process_list` is intentionally not used as a second routing mechanism.
- **Grace transition tick renders**: On a mid-session PID change, the very first tick after the transition renders normally (so the overlay repositions onto the new monitor), and the *next* tick starts suppressing. This is the only intentional "violation" of the soft wait — a true 2-second freeze on PID change would make monitor-switch feel laggy. The focus-IN-from-another-app case (no prior whitelisted focus) is the one that always suppresses on the transition tick.
- **Grace never blocks startup feedback**: the resolved pending/live state change is passed to the helper as an abort signal, so the hotkey's pending indicator is committed immediately.

## Debug Logging

High-frequency pseudo-overlay diagnostic logging uses `LogDebug` (only visible at debug/trace log levels):
- foreground PID/process changes and the controller's count of resolved DesktopOverlay application profiles
- `OnTimerTick`: warning activation/deactivation with reason
- `UpdateOverlay`: mode/isRecording/warnVisible/ghost/shouldHaveVisible, suppression reason, warning window position/size

`LogInfo` breadcrumbs for grace transitions (visible at info level):
- grace started, grace elapsed (with waited ms), grace aborted (focus_lost),
  grace reset (config change), grace skipped (grace_ms=0).
- resolved recording-indicator transitions and dedicated-thread startup/shutdown.
- active DesktopOverlay setting source changes (`global` or the profile section), emitted only on transitions.

## Source Anchors

| Component | File | Lines |
|-----------|------|-------|
| Config struct | `common/config/config.h` | 274-289 |
| Profile selection policy | `common/overlay/pseudo_overlay_profile_policy.h` | full |
| `foreground_acquire_grace_ms` config | `common/config/config.cpp` | ~1389 |
| Grace policy header | `common/overlay/pseudo_overlay_focus_grace.h` | full |
| Grace policy implementation | `common/overlay/pseudo_overlay_focus_grace.cpp` | full |
| DPI resolution policy (pure) | `common/overlay/pseudo_overlay_dpi_policy.h` | full |
| DPI policy tests | `tests/test_pseudo_overlay_dpi.cpp` | full |
| Monitor-effective-DPI resolution | `runtime/desktop/pseudo_overlay_internal.h` | `GetMonitorEffectiveDpi` |
| Anchor DPI wiring | `runtime/desktop/pseudo_overlay_state.cpp` | `ResolveAnchorInfo` |
| Visibility policy (pure) | `common/overlay/pseudo_overlay_visibility.h` | full |
| Visibility tests | `tests/test_pseudo_overlay_visibility.cpp` | full |
| Recording-state policy | `common/overlay/recording_indicator_policy.h` | full |
| Capture-dark protocol (media) | `captureengine/media/status_overlay_sync.cpp` | full |
| Capture-dark watcher/ack | `runtime/desktop/pseudo_overlay.cpp` | `StartStatusSyncWatcher`, `StatusSyncWatcherMain`, `HandleStatusSyncOnUiThread` |
| Instant intent publication | `captureengine/app/main.cpp` | `PublishRecordingStartIntent`, recording hotkey paths |
| Thread lifecycle / refresh | `runtime/desktop/pseudo_overlay.cpp` | `Init`, `ThreadMain`, `PostRefresh`, `Shutdown` |
| UI-thread stall diagnostic | `runtime/desktop/pseudo_overlay.cpp` | `OnTimerTick` (`lastTimerTickMs_`, `kPumpStallWarnMs`) |
| Controller block timer | `captureengine/app/main.cpp` | `MainThreadBlockTimer` + record-start/config-reload wraps |
| Pseudo-overlay header | `runtime/desktop/pseudo_overlay.h` | full |
| Pseudo-overlay implementation | `runtime/desktop/pseudo_overlay.cpp` | full |
| Grace state update + decision | `runtime/desktop/pseudo_overlay.cpp` | `UpdateForegroundGraceState` / `EvaluateForegroundGrace` |
| Grace gate inside `UpdateOverlay` | `runtime/desktop/pseudo_overlay.cpp` | after the inject suppression check, before `EnsureOverlayWindows` |
| Tests (config) | `tests/test_config.cpp` | 221-289 |
| Tests (grace policy) | `tests/test_pseudo_overlay_focus_grace.cpp` | full |
| Tests (thread lifecycle) | `tests/test_pseudo_overlay_thread.cpp` | full |

## Open Questions / Stale-risk

- Stale-risk: medium until the dedicated-thread/pending presentation receives fresh game/runtime validation. Pure policy, lifecycle smoke, focused native tests, product compilation, and full automated tests are authoritative for the covered boundaries.
- Process-backed foreground/profile selection and injected-source correction are automated; a fresh runtime pass should still confirm WGC profile pinning and Alt+Tab behavior with two differently configured profiles.
- `SetTimer(NULL, ... TimerProc)` is created and destroyed on the dedicated thread and dispatched by that thread's `GetMessage` loop.
- 2s default is a heuristic. If the MPO/buffer rebind is observed to take longer on
  specific games/drivers, the user can raise `foreground_acquire_grace_ms` up to 10s.
  No upper bound beyond 10s to avoid hiding the indicator for a full minute if someone
  misconfigures it.
- Grace only applies to the pseudo-overlay; the inject (DX12 hook) overlay already
  has its own well-tested focus-loss/focus-acquire handling in
  `hook/d3d12/dx12_overlay_policy.h` and the D3D12 wrapper. The two layers are
  intentionally independent.

## Verification

- The focused config/profile/visibility/thread gate passed all 101 selected tests across six suites.
- Clean product build `0.1.5084` passed both hook architectures, CaptureEngine/MediaEngine, packaging, both Vulkan layers, and binary/PDB verification.
- Exact-build no-build validation passed all 1,726 native tests in 132 suites plus all five Python tool self-tests.
