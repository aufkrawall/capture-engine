# Process IPC And Restricted Children

Last cross-checked: 2026-10-18 (child doorbell for command latency; earlier: owned controller lifecycle/stop outcomes, validated inject control operations)

Primary sources:
- `common/platform/restricted_child_process.{h,cpp}`
- `common/ipc/process_ipc.{h,cpp}`
- `common/platform/process_identity.{h,cpp}`
- `common/ipc/shared_defs.h`
- `captureengine/app/main.cpp, captureengine/injection/inject_main.cpp, captureengine/media/media_main.cpp`
- `captureengine/{ipc,logger_service,sensor_service}.cpp`
- `captureengine/app/tray.{h,cpp}`
- `hook/runtime/ipc_client.cpp`
- `captureengine/injection/inject_config_publication.{h,cpp}`
- `tests/test_process_ipc.cpp`
- `tests/test_config_reload_reinit_policy.cpp`
- `tests/test_process_identity.cpp`
- `tests/test_tray_source.cpp`
- `tests/{test_shared_runtime_state,test_logger_service_policy}.cpp`

## Summary

Controller-to-inject/media commands use a private channel created for each spawned child. The controller creates a unique connected duplex named-pipe pair, marks only the child endpoint inheritable, and launches through `RestrictedChildProcess` with `STARTUPINFOEX` plus `PROC_THREAD_ATTRIBUTE_HANDLE_LIST`. Production children no longer reconnect to a public fixed pipe name. A broken channel is terminal for that child instance and the controller performs a clean respawn.

An ordinary video or audio-only stop is an authenticated media command, not an intentional broken pipe. Media clears every hook-facing recording flag and any older shared stop/start command, acknowledges acceptance before encoder/mux finalization, then finalizes and exits as a disposable child. The controller can release its endpoint immediately without blocking tray/hotkey work on trailer writing or the post-mux probe. An accepted stop publishes `Finalizing`; only media completion can replace it with saved, saved-with-video-degradation, canceled, or failed. That includes a stop that arrives BEFORE the recording ever started: the media child is spawned on the hotkey and needs seconds to go live (render->loopback probe, engine init, capture routing), and a stop inside that window used to discard the queued start and exit silently, leaving `Finalizing` on screen for its full 60 s expiry and the manifest with no finalization record for a recording that produced no file (session `20260918_235601`, r0003/r0004). `media_main_g_RecordingEverStarted` latches in `StartRecording`, and both stop routes call `CompleteAbortedRecordingStart`, which finalizes the aborted start as `recording_canceled`. The shared-memory route clears the hook-facing state (intent, capture-requested, recording-visible, screen-grab target) first, because `CompleteRecordingFinalization` suppresses its notification while a newer recording looks active. `MediaEngine_StopRecording` returns true only when the output was actually published, so a trailer/close/publication failure cannot become a false saved message. The controller asks inject to publish the shared-memory stop only when media did not accept the private command. Therefore `media channel failed during peek` remains evidence of a real channel failure, not normal stop noise, and an inject fallback cannot leave a stale `cmdStopRecording` for the next media child.

RecordingSession owns controller requested/pending state and observes media live independently of
command acceptance. ReconcileControllerRecording reads health through InjectControlChannel, then
correlates available request, child health and media live timestamp evidence. Snapshot.pendingSince
replaces the removed main_g_RecordingStartRequestTick. ResolveRecordingStartupTiming retains media
stamp versus observation fallback behavior; stale stamps cannot confirm a new start. Stop clears
intent before media-first/inject-fallback commands, retains explicit rejection versus acknowledgement
uncertainty, and releases the media endpoint for restart without claiming completed output. The
private child_recording_stop adapter and real-session tests exercise those operations. Low-frequency
inject intent/health/notification operations own scoped discovery/map/ABI/target validation and never
return borrowed mappings. Independently loaded atomics do not form a transactional snapshot. Current
source/test contracts and remaining ABI/fuzz/game validation are in [refactor-contracts.md](refactor-contracts.md).

Failure feedback is not limited to finalization. Every media-side start failure (`PublishRecordingStartFailure`) publishes the same transient `RecordingFailed` shared-memory notification that both the inject overlay and the pseudo overlay render, after already clearing the start intent and `isRecording`. The controller republishes `RecordingFailed` (with a fresh 7 s expiry) when it consumes a recorded failure code, when it aborts a start for its own reasons (media readiness, inject command/channel failure, audio-only equivalents), or when a required child exits before the recording becomes live. If the media process dies while a recording is live, the controller reports the failed capture, clears the hook-facing recording state so the REC indicator cannot stay stuck, and still respawns an idle media child for the next recording; auto-record is disabled on that loss just as on a recorded integrity failure.

The pipe security descriptor grants access only to SYSTEM and the current user. The child verifies that the inherited pipe's server PID is the controller. The controller accepts startup only when the versioned handshake contains the exact spawned child PID, expected mode, and per-channel cryptographically generated 128-bit nonce.

The separate high-volume inject shared-memory transport is also an exact internal ABI, not a backward-compatible prefix protocol. The current ABI (version 91, whose colour reports are one value per observer, whose ring slots name the display of their frame and whose encoder textures name who asks for and uses them; 90, whose source can be held for its recording and whose colour reports name window and size per observer; 89 with one frame writer at a time, sources with a session number, geometry per frame, two observers per colour report and screenshot requests addressed to one game, see `recording-output-paths.md`; 88, whose transport generation names the process that began it; 87 replaced the one process that presents HDR with a report per process; 86 added the stuck GPU scheduling flag; 85 appended the GPU hotspot and memory temperatures; ABI 68 added the highest physical CPU core clock on 2026-10-05, ABI 78 the Replay Buffer intent/runtime flags, notifications and replay completion fields, ABI 79 the third-party overlay inclusion booleans, ABI 80 the streaming start intent, ABI 84 the process that presents HDR) uses version-isolated main/discovery mapping names and publishes magic only after construction and full header/config initialization. Consumers must validate exact version, `sizeof(SharedMemoryLayout)`, and a compiled fingerprint of major/nested sizes and offsets before dereferencing any payload. The transport carries the media-owned seqlocked screen-grab target PID/LUID snapshot plus media-owned recording-health flags/current/peak debt and finalization notifications; none can trigger injection or hook configuration.

Process identity uses only `OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION)` plus `QueryFullProcessImageName`. A failed query returns an empty result with the real Windows error; it can never leak a partially overwritten `unknown` sentinel into profile selection. Exact application-profile window matching retains the PID/name established by the selected window, so a later transient query failure cannot demote a confirmed WGC/DXGI profile. This is ordinary documented out-of-process inspection: no target-memory read, DLL injection, concealment, or anti-cheat bypass is involved; `dll_injection=never` remains genuinely non-injected (for Vulkan titles, apart from the declining implicit-layer gate the Vulkan loader maps; see `dx12-injection-bootstrap.md`).

CaptureEngine is linked as a Windows GUI-subsystem image even when the same executable runs a windowless internal role. Every restricted internal spawn therefore sets `STARTF_FORCEOFFFEEDBACK`; `CREATE_NO_WINDOW` alone does not suppress GUI process-start cursor feedback. This covers ordinary media/logger/sensor/inject children and disposable process-loopback workers, while explicit user game/launcher starts retain normal Windows feedback. The controller also clears any external launch feedback at its earliest controller-only dispatch and creates its hidden tray owner before Vulkan registration or child startup can extend the busy cursor. The hook's hidden same-image dump helper uses the same feedback opt-out.

That tray owner is a hidden top-level tool window (`WS_EX_TOOLWINDOW | WS_EX_TOPMOST`) so it receives Explorer's registered `TaskbarCreated` broadcast. Explorer owns notification-area state and discards it when Explorer exits or crashes; the controller therefore republishes the existing `NOTIFYICONDATA` with `NIM_ADD` when the taskbar is recreated. This preserves the current idle, recording, or shutdown icon and tooltip rather than resetting presentation state. The window binds its `TrayIcon` instance during `WM_NCCREATE`, before broadcasts can be dispatched, and intentional removal permanently disarms recovery. Restore success/failure is logged without adding polling or steady-state work. When displaying the tray right-click context menu, the controller temporarily drops `WS_EX_NOACTIVATE`, positions `hWnd` at the cursor, attaches foreground thread input if needed, excludes the taskbar rectangle via `TrackPopupMenuEx` with `TPMPARAMS.rcExclude`, positions the menu upward (`TPM_BOTTOMALIGN | TPM_VERTICAL`) above bottom-docked taskbars, and relies on `hWnd`'s `WS_EX_TOPMOST` style (and `WM_INITMENUPOPUP` reinforcing `HWND_TOPMOST` on `#32768` after creation) so the context menu (including its Close button) always opens on top of and above the Windows taskbar even with fullscreen borderless games running, without breaking User32 menu window creation. `frontend/tray/tray_menu_theme.*` makes the menu follow the Windows app theme (`AppsUseLightTheme`) by calling uxtheme ordinals 135/104/136 (`SetPreferredAppMode(AllowDark)`, `RefreshImmersiveColorPolicyState`, `FlushMenuThemes`) before every menu: there is no documented API for Win32 popup menus, ordinal 135 is a different function before build 18362, and `[Tray] Menu theme:` logs the outcome (2026-12-11, checked with a rendered menu on build 26300, dark theme).

Terminal video-output failure must end the encoder worker before a phase retries, even with CFR
stop-drain debt. Otherwise a media owner blocks forever joining its worker; retiring the failed
command channel can then let a new child race the old child's shared capture-phase publication.
The 2026-10-12 fix checks the existing output-failure latch in the production iteration runner and
monitors repeat-only output too, so ordinary owner shutdown/join completes. Source and regression
anchors: `common/capture/encoder_iteration.h`, `media_main_encoder_00_session.cpp`,
`media_main_encoder_07_loop_emit.cpp`, `tests/test_encoder_failure_shutdown.cpp` and
[cfr-capture-sync.md](cfr-capture-sync.md#terminal-video-output-shutdown-2026-10-12).

Application-audio workers also carry atomic startup job membership through the restricted
launcher. Their non-inherited, per-worker kill-on-close job belongs to the media owner, so a
forced parent exit cannot leave dormant loopback workers. Protocol and handle-list inheritance
are unchanged; job-less launch callers retain existing behavior. See
[multi-audio-capture.md](multi-audio-capture.md#audio-worker-owner-lifetime-2026-10-12).

## Shared-Memory Contract

- Owners use placement construction so every interprocess atomic has begun its C++ lifetime; zeroing raw atomic storage is forbidden.
- `magic` is the publication barrier and is stored last. The header also carries exact version, size, and ABI fingerprint. Main mappings are exclusive; an existing PID/version mapping is a startup failure rather than memory to overwrite.
- The fixed discovery mapping is version-isolated and carries `BUILD_NUMBER` for diagnostics only. Compatibility is gated on the compiled ABI signature (`ValidateDiscoveryInfo`), never on the build number: requiring an exact build match stranded resident hooks and Vulkan layers across rebuilds (session `20260818_231619`), so a rebuilt binary with an unchanged layout re-attaches cleanly while any semantic field change bumps `SHARED_MEMORY_VERSION` (which also renames the mappings). A live advertised inject PID blocks a second owner; a mapping retained by a client after its owner exited is withdrawn and safely reused. Shutdown withdraws discovery before closing the main mapping.
- Controller, media, sensor, logger, pseudo-overlay, screenshot, hook, and Vulkan-layer entry points validate the same header. A mismatched binary fails closed and logs its observed/expected header instead of reading shifted telemetry, frame, or log fields.
- Incremental compile signatures include project dependency-header contents as well as source/compiler/flags. This prevents a checkout/restore with older header mtimes from reusing objects compiled against another shared layout.

## Shared Rings And Session Logs

- Shared log producers reserve slots with a CAS on the monotonic write index, write the bounded slot, then release-publish its committed flag. The host logger stops at the first uncommitted reservation and clears slots after append.
- Logger output uses the immutable per-session `DiscoveryInfo.logsPath`; executable-relative `logs` is only a no-discovery fallback. The filename prefix is copied into owned storage and restricted to a single safe basename, so every accepted IPC log stays inside the corresponding session ID directory.
- The controller alone writes `session_manifest.txt`. Each disposable media child inherits a strict controller-issued recording ID and writes `media_<recording-id>_<pid>.log` plus `recording_<recording-id>_<pid>.manifest`; a later recording therefore cannot truncate earlier evidence or replace controller session metadata. After media-engine stop completes, media appends finalization status, `output_saved`, recording-health cause/flags/current/peak CFR debt plus capacity-attributed debt growth, `encoder_settings_changed=0`, and `finalization_complete=1` to that manifest. `tools/analysis/analyze_capture_av.py` refuses ambiguous multi-recording sessions unless a recording ID/media log is selected (or `--all-recordings` is used), derives the selected recording's QPC bounds before consuming session-spanning performance CSVs, suppresses unscoped gap attribution when those bounds are unavailable, and reports an explicit `ce_recording_output_not_saved` fault when the completed manifest says publication failed. It reports `recording_evidence_missing_or_overwritten` when legacy controller start counts exceed surviving media logs. **Finalization result (2026-10-19, library M6; `common/ipc/media_finalization.h`):** the media child also reports what became of its recording without depending on logging. Its exit code stays 0 (loop ended, nothing finalized) or 1 (init failure; also the controller's forced `TerminateProcess` code) unless a recording finalized, in which case it is `0x4345` in the high half, degraded/stream/path-omitted flags in bits 8-15 and status 1 saved / 2 failed / 3 canceled in the low byte (a published file is "saved" even when the stop was a cancel request). The output path travels through a per-child anonymous mapping (`ResultSlot`, seqlock, UTF-8 NUL-separated paths, a path that cannot fit is omitted, never truncated) that the spawner creates, passes as the trailing `SpawnChildProcess` argument (`--media-result-handle=0x..`, inheritable for that launch only) and reads after exit with `Resolve(exitCode, slotResult)` (slot wins; a child with neither is `kLost`). Live-stream targets never report a path. The manifest gains `finalization_result`, `finalization_flags`, `media_exit_code`, `output_files` and collapsed `output_path[_N]`. The source of the path is `MediaEngine_GetLastOutputPath` (cleared at every stop, set only for a published file).
- Integration summaries default to the latest corresponding session directory rather than the global log root. An explicit `--results-json` path remains an intentional caller override.
- The frame-ring producer window must remain at most `FRAME_RING_SIZE`. Media refuses an inject start/reset with a corrupt window and publishes a recording-integrity failure instead of silently creating a zero-frame recording.
- Vulkan layer-owned and encoder-owned producer pools use all 16 shared texture lease slots. Four slots can deadlock when the media scheduler retains five or more frames for measured loopback A/V delay and fence headroom: every texture remains leased while the consumer waits for one additional frame. The integration runner therefore requires final nonzero encoder output statistics; overlay/performance samples alone cannot prove recording success.

## Message Contract

Protocol 2 has an exact 52-byte packed header and at most 256 payload bytes. Validation covers magic, version, header size, exact read and total sizes, message kind, opcode, sender mode, sender PID, sequence, nonce, payload termination, and opcode-specific payload shape. Short, oversized, stale, unknown, mismatched, and malformed messages are rejected. Invalid-message logging is rate limited.

`StopRecording` accepts `Ack` as an acceptance response as well as the legacy completion response. The disposable media child intentionally uses `Ack` before finalization; completion is proven by its finalization log, immutable manifest, media-owned shared notification, and process exit rather than by holding the controller command call open.

The private pipe name is only a transient rendezvous used while the controller already holds the connected endpoint; it is not a stable production API. The child receives the endpoint handle, controller PID, and nonce on its command line and strictly parses their complete values before using the channel.

## The `ReloadConfig` Ack Budget

A child's reply window is a contract on the work its handler may do, not a detail.
`ProcessIPCClient::SendCommand` waits 1000 ms. For a state-changing command
(start/stop recording, overlay toggles, shutdown) a timeout still closes the
channel and `CheckChildProcessHealth::recoverProcess` spawns a replacement: the
child may have acted on a command the controller concluded it had not, and the
teardown is what makes the child unwind it. For `ReloadConfig` and `Ping`
(`ClassifyReplyTimeout`, 2026-09-23) one missed reply keeps the channel: the
sequence is remembered as unanswered and its late reply, if it comes, is discarded
by the next command's read loop. A second miss while one is outstanding still
breaks the channel - that child is not serving its pipe. Before this, one slow
reload ack made the media child see a fatal disconnect and stop a live recording.
The media child also acks `ReloadConfig` before doing the reload (an idle reload
re-creates encoders). `tests/test_process_ipc_late_reply.cpp` drives a real client
against an in-process fake child. The inject child still acks after the reload,
because the controller reads what that handler publishes; its cost remains the
contract described below.

The media engine separately defers the config object itself when a reload
arrives during a recording. Audio, frame, and stop paths read that object
without `muxMutex`; replacing its strings and vectors in place raced those
readers even though the reload never rebuilt the live encoders. The latest
settings are applied under `muxMutex` at the next `StartRecording`, preserving
the running recording's configuration. See `MediaEngine::ReloadConfig`,
`ApplyConfigDeferredDuringRecording`, and `tests/test_mediaengine_config_reload.cpp`.

For the inject child this is expensive far beyond the child itself. Losing the
host makes every injected hook run `DeactivateHookRuntimeAndWaitForHost`: graphics
overrides off, `FFXHook::EnterDormant`, `UE5::ShutdownOverrides`, capture disabled,
the shared FPS limiter shut down, and the `injectOverlayPending`/`Active` flags
cleared - which un-suppresses the controller's pseudo overlay, so a game configured
for the inject overlay visibly gets the desktop "NOT RECORDING" warning instead.
Reactivation then pays the full UE5 console-registry sweep again (645 MB, ~100 s in
session `20260920_192913`). A config edit that changed nothing but sharpen keys cost
7.2 s of dormancy and ~100 s of re-scan that way.

The cause was `SetPublicationBaseConfig` warming the resolved-config cache for every
whitelist entry inline. Each warm is a full `ReadLiteralIniValue` pass over
`config.ini` (~178 ms measured at trace level), so 28 configured targets meant ~4.9 s
inside a 1 s window. The prewarm itself is wanted - it makes the injector's
pre-`LoadLibrary` publish, which carries `ngx_ota` mode, a cache hit - so it was moved
onto a worker thread rather than removed:

- `SetPublicationBaseConfig` bumps `configGeneration`, drops every cached resolve
  (they describe the replaced file), queues the previously-resolved targets ahead of
  the whitelists, and signals the worker.
- The worker never holds the publication mutex across a resolve, and discards any
  result whose generation no longer matches.
- `ResolveActiveConfigLocked` still resolves and caches on demand, so the sweep is
  an optimization and never a correctness input.
- `StopPublicationWarmup` joins the worker before inject unmaps its shared memory.
- The handler logs its own duration and warns past 500 ms.

Anything added to a command handler is subject to the same budget. Prefer publishing
what the ack must prove and deferring the rest.

The budget also includes how long a command waits before the child even reads it. The
inject child looked at its pipe (`PeekNamedPipe` in `ProcessIPCServer::PollCommand`) once
per main-loop pass, which slept 250 ms idle and 100 ms with a game, while the controller's
main thread waited for the ack: every config reload froze tray and global hotkeys for
250-313 ms (`[Controller] Main-thread blocked ... config-reload service sync`, sessions
`20261016_200607`, `20261016_224237`, `20261017_144320`, `20261018_005433`: the inject
handler ran 74.5 ms of it, starting ~250 ms after the send). Since 2026-10-18 each IPC
child gets a doorbell: `PrepareChildEndpoint` creates an inheritable unnamed auto-reset
event (`--ipc-wake=0x...`, in the spawn's explicit handle list, un-inherited after launch),
`SendCommand` sets it once the command is in the pipe, and the inject loop waits on it
(`ProcessIPCServer::WaitForCommand`) instead of sleeping, so it reads the command at once
and keeps its 100/250 ms cadence for the rest of its work. The ring carries no data: the
authenticated pipe stays the only channel, and a spurious ring only makes the loop peek an
empty pipe. The child accepts the handle only if it is inheritable and `ResetEvent` succeeds
(an event), otherwise it logs and keeps the old cadence. The controller sends one command at a
time and waits for its reply, so one ring per command cannot coalesce two pending commands. The
media child polls every 1-5 ms and does not wait on it. `tests/test_process_ipc_doorbell.cpp`
spawns the test binary as a real child that waits up to 30 s for the ring while the parent's
Ping has a 10 s window.

## Child Launcher Invariants

- Only handles listed in the attribute list are inherited.
- Invalid handles, attribute-list setup failure, or process creation failure abort the spawn and close owned resources.
- The same launcher is used by normal process IPC and the private disposable `captureengine.exe --process-loopback-worker` boundary; the latter inherits exactly its mapping, packet event, and stop event.
- Restricted internal children are noninteractive GUI-subsystem processes and must launch with `STARTF_FORCEOFFFEEDBACK`. Do not substitute `CREATE_NO_WINDOW`, which Windows ignores for GUI applications, and do not apply this policy to an explicitly user-launched game or launcher.
- Only Controller mode may reset the cursor to an arrow. Worker/private modes must not change the user's current cursor; their parent launcher suppresses feedback instead.
- Internal controller/child binaries are shipped atomically; protocol compatibility with independently upgraded binaries is not supported.

## Tests And Diagnostics

`tests/test_process_ipc.cpp` covers exact message validation, strict recording-ID parsing/naming, valid commands/responses, bad kind/opcode/mode/PID/nonce/sequence/size/payload, strict startup arguments, private-pipe source invariants, restricted handle-list spawning, accept-before-finalize media stop ordering, media-owned completion placement, manifest finalization, and fallback placement, the inherited session A/V latency channel handed to each media child, plus launch-feedback and earliest Controller-only cursor/tray ordering. `tests/test_process_identity.cpp` locks limited-query-only identity and empty-on-failure behavior. Shared-memory/host-metrics tests cover ABI 38's screen-grab target snapshot, recording-health defaults/publication fields, and capture-device LUID provenance. Analyzer self-tests cover multi-recording refusal/selection, legacy overwritten-evidence classification, and recording-health attribution.

The focused `TrayIconSourceTest.*` gate passed. Incremental product build `0.1.5089` passed both hook architectures, CaptureEngine/MediaEngine, packaging, both Vulkan layers, import closure, PE mitigations, architecture, and PDB checks. The exact-build no-build gate passed the complete native suite and all five Python tool self-tests.

## Recording detachment publication barrier (2026-11-07)

`MediaEngine_DetachSharedMem` is a package-private DLL entry loaded by
`captureengine/app/mediaengine_loader.cpp`. A handle lease pins instance-owned
`RecordingMemory`, so detach needs neither the codec's `apiMutex` nor `muxMutex`.
It waits only for short state publications, copies the last completed state and
switches the engine/encoder route in the same exclusive critical section. Copying
before this barrier could lose the last producer update. Mutable publications use
shared guards; ordinary reads remain atomic and const. Codec, GPU, waits and logging
must never run under a publication guard. Late texture creation uses the current
route and cannot rebind the old live layout. Changed generations get one log each.

`DetachFromSharedLiveState` first stops inject ingest and hands over its ring. It
excludes media worker publications while the DLL takes its own barrier and copies
the snapshot. Both routes then point at that same private layout.
The finishing host retains both mappings
and the pixel buffer until all workers join; borrowed reads may still finish on the
old mapping. New recordings may reuse the live mapping only after safe detach.
An early stop before engine creation seeds the private host state directly.
`RecordingMemoryTest` and `MediaEngineHandleTest` cover old publication completion,
stale snapshot refresh, late writes, early abort, invalid handles, and detach while
another thread holds the codec lock, without sleeps or elapsed-time assertions.
`MediaEngine_GetLastFrameEncodeTimeUs`/`FenceWaitUs` read instance-owned atomics
without `apiMutex`: the inject thread samples them every perf interval and the stop
path joins that thread (unbounded) before detaching, so the old locked getters
coupled inject-capture stops to any stalled codec call. Covered by
`MediaEngineHandleTest.CaptureThreadTimingGettersDoNotWaitForTheCodecLock`;
`RecordingMemoryTest.DetachWaitsForAnInFlightPublicationAndCopiesItsWrite`
observes the barrier through an injected lock, so it fails deterministically
without it. Root cause and codec repair:
[multi-audio-capture.md](multi-audio-capture.md#native-aac-nmr-retry-hang-and-repair-2026-11-07).

### Encoder texture export (lock split, 2026-11-07)

`MediaEngine_CreateSharedCaptureTextures`/`MediaEngine_ReleaseEncoderTextures` take no
`apiMutex` or `muxMutex`. The media main loop owns allocation on producer request
and the inject thread joins before the stop acknowledgment.
The 16 KMT textures the DXVK layer imports belong to
`MediaEngineInstance::encoderTextures` (`mediaengine/video/encoder_texture_export.h`),
which owns its own D3D11 device on the published adapter LUID and two leaf locks:
`serialize_` for Ensure/Release device work, `state_` for swapping or pinning the set. The
encoder reaches the slots by KMT handle through `ExportedTextureViews`, opening each on
its own device once per export generation. It pins the set before releasing `state_` and
calling the driver, so a slow open cannot hold up Ensure/Release.
OpenSharedResource aliases the allocation, so the path
stays zero-copy; inject frames take their LUID from the same shared-memory field, so both
devices sit on one adapter. The encoder therefore never preserves its device across
`CleanupResources` any more; the export outlives encoder and engine re-creation and is
released by the host call, the screen-grab switch, or silently with the pipeline.
An identical request keeps the set and republishes a withdrawn handshake. A change in
size, format or LUID retires the old set and its publication first. The Vulkan layer
requests a replacement after old swapchain leases and GPU copies drain.
`ValidateEncoderKmtOffer` also withdraws a mismatched offer before asynchronous
adoption drains any relay leases. The offer carries the allocation's own LUID.
The Vulkan producer owns the fence and commits a compatible pool after its timeline
is ready. A failed import withdraws the offer and keeps the layer-owned route running; the
request flag stays up so media republishes the kept set and `CaptureFrame` looks again after
`kEncoderKmtImportRetryFrames` (60) capture frames, at most `kEncoderKmtImportAttempts` (4)
failures per swapchain (`ce::EncoderKmtImportRetry`, `inject_transport_snapshot.h`). The last
failure clears the flag, so media stops advertising; a new swapchain or the host republish
(`RepublishCaptureTransportForHost`) resets the budget. Until 2026-11-07 the failure branch cleared
the flag at once, which made its own 60-frame retry unreachable (the flag was no longer
re-asserted per frame). `CaptureBaseShmTest` covers withdrawal
and acceptance of the replacement and the bounded retry policy. A detached route keeps late exports private.
Failures leave no partial publication and are
metered (`[EncoderTextures] Export failed at <stage>`).
Covered by `EncoderTextureExportTest` (WARP publication, re-request, resize, format and
adapter change, retired view lifetime, release, producer timeline ownership and
pixel readback, and detached route) and `MediaEngineHandleTest.EncoderTextureExportsDoNotWaitForTheCodecLock`.
With `apiMutex` put back into the create export, that test hangs (verified 2026-11-07).

### Cross-integrity session IPC security (2026-12-13)

`common/ipc/session_ipc_security.{h,cpp}` owns the security descriptor applied to cross-process session mappings and events created by an elevated Capture Engine and opened by medium-integrity hooks or the Vulkan layer inside games:

- `BuildSessionIpcSddl(ownerSid, desktopSid)` emits `D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;<ownerSid>)[(A;;GA;;;<desktopSid>)]S:(ML;;NW;;;ME)`, granting SYSTEM, Administrators, the host user, and (under alternate-account UAC) the interactive desktop shell user while keeping Low-IL / AppContainer blocked from writing. `QueryDesktopShellUserSid()` resolves `user32.dll` dynamically via `GetModuleHandleW` so headless binaries linking `common_sources()` gain no `user32` import.
- Applied via `SharedSecurityAttributes()` to `SharedMemoryLayout`, `DiscoveryInfo`, `ShmemBuffer` (`inject_main.cpp`), `SelectorPolicy` (`selector_policy_mapping.h` / `inject_config_publication.cpp`), `CE_InjectHostStopping_*` (`inject_lifecycle.cpp`), per-PID reactivation events (`injection_internal.h`), `CE_InjectFrameReady_*` (`media_main_wgc.cpp`), `Local\CE_Screenshot_*` (`screenshot.cpp`), and `LogRingReady_1` (`logger_service.cpp`).
- `GrantCurrentProcessSynchronizeForSessionPeers()` adds `SYNCHRONIZE`-only (`0x00100000`) ACEs for the session user SID(s) on the elevated inject process so medium-IL `IPCClient::ConnectLocked()` and `LayerHostLifecycleThread` can call `OpenProcess(SYNCHRONIZE, FALSE, hostPid)` without granting termination or mutation rights. Covered by `SessionIpcSecurityTest.*` (`tests/test_session_ipc_security.cpp`); live elevated-host + medium-IL Steam game verification remains pending.

## Open Questions / Stale-risk

- Logger and sensor process behavior remains outside the private pipe-command set, but both are strict consumers of the shared-memory ABI.
- Real anti-malware/injection-heavy runtime testing remains useful because inherited-handle launch behavior can be affected by third-party process instrumentation.
- CaptureEngine cannot prevent feedback that an external shell applies before `WinMain` begins; it minimizes that interval with the earliest Controller-only cursor reset and hidden UI owner. Fresh ordinary startup/application-audio churn observation remains the runtime confirmation boundary.
- Session `20260718_223556` proved Explorer changed from PID 9084 to PID 16712 while the controller remained healthy, but it was captured on build `0.1.5088`, before tray recovery existed. A real Explorer restart on `0.1.5089` or later remains the runtime confirmation boundary for the restored-icon diagnostics.
- A shared-memory ABI version/layout change intentionally requires a fresh target process: the mapping names embed the version, so an already-injected older DLL cannot hot-upgrade its compiled layout. A rebuild with an unchanged layout re-attaches (the ABI signature gates, not the build number). Fresh runtime validation of the media-owned completion notification and recording-health publication remains pending.
