# Regression Testing And Logging

Log-meter slot ownership cross-checked: 2026-10-04. Other sections last cross-checked: 2026-09-23 (first-chance crash handling, helper exception streams, late IPC replies, output-finalization retention, and injected callback regressions)

Primary sources:
- `AGENTS.md`
- `build.py`
- `common/config/config.cpp`
- `common/ipc/shared_defs.h`
- `captureengine/injection/injection.cpp`
- `captureengine/app/main.cpp`
- `captureengine/injection/inject_main.cpp`
- `runtime/desktop/pseudo_overlay.cpp`
- `hook/d3d12/dx12_hook_main.cpp`
- `hook/ffx/ffx_hook.cpp`
- `hook/d3d11/dx11_hook.cpp`
- `hook/streamline/streamline_hook.cpp`
- `hook/runtime/main.cpp`
- `hook/overlay/overlay_compat.h`
- `hook/present/dxgi_shared.cpp`
- `hook/d3d12/dx12_overlay_policy.h`
- `hook/runtime/freeze_watchdog.cpp`
- `hook/runtime/freeze_watchdog.h`
- `hook/pacing/fps_limiter.h`
- `hook/pacing/fps_limiter_policy.h`
- `hook/pacing/reflex_limiter.h`
- `hook/pacing/reflex_limiter.h`
- `hook/overlay/overlay_metrics_publisher.cpp`
- `hook/metrics/performance_metrics.cpp`
- `hook/metrics/performance_metrics.h`
- `hook/wrappers/dxgi_swapchain_wrap.cpp`
- `hook/wrappers/wrapper_hooks.cpp`
- `hook/hooking/iat_hook.h`
- `hook/wrappers/d3d11_devicecontext_wrap.cpp`
- `hook/hooking/iat_hook.cpp`
- `hook/hooking/inline_hook.cpp`
- `hook/hooking/inline_hook_policy.h`
- `common/crash/crash_dump_policy.h`
- `common/crash/crash_first_chance.{h,cpp}`
- `common/crash/crash_symbol_store.{h,cpp}`
- `common/crash/crash_handler.cpp`
- `common/crash/crash_dump_writer.cpp`
- `captureengine/diagnostics/dump_helper.cpp`
- `hook/runtime/main_fatal_dump.cpp`
- `hook/present/dxgi_shared_steam_veh.cpp`
- `hook/ffx/ffx_hook_install.cpp`
- `common/ipc/process_ipc.cpp`
- `common/ipc/process_ipc.h`
- `captureengine/media/media_main_encoder_05a_loop_wgc_select.cpp`
- `mediaengine/video/video_encoder_write.cpp`
- `mediaengine/engine/mediaengine_audio_loop_commit.cpp`
- `mediaengine/engine/mediaengine_audio_pull_mix_source.cpp`
- `tests/test_dx12_fg_trace_replay.cpp`
- `tests/test_dxgi_shared.cpp`
- `tests/test_crash_dump_policy.cpp`
- `tests/test_crash_handler.cpp`
- `tests/test_overlay_fg_status_publication.cpp`
- `testapp/dx12_fg_switch_test.cpp`
- `tests/test_fps_limiter.cpp`
- `tests/test_process_ipc.cpp`
- `tests/test_config.cpp`
- `tests/test_audio_encoder.cpp`
- `tests/test_audio_resampler.cpp`
- `tests/test_audio_latency_probe.cpp`
- `testapp/av_sync_stimulus.h`
- `testapp/dx12_av_sync_test.cpp`
- `tools/analysis/analyze_av_sync_stimulus.py`
- `tools/analysis/run_av_sync_matrix.py`
- `tests/test_av_sync_stimulus.cpp`
- `tests/test_config_override.cpp`
- `tests/test_shared_runtime_state.cpp`
- `installed/captureengine/logs/20260602_215620`
- `installed/captureengine/logs/20260602_215334`
- `installed/captureengine/logs/20260602_213952`
- `installed/captureengine/logs/20260602_161416`
- `installed/captureengine/logs/20260602_030350`
- `installed/captureengine/logs/20260602_161000_gtafreezestartwithfsrfg`
- `installed/captureengine/logs/20260601_212556`
- `installed/captureengine/logs/20260811_032044`
- `installed/captureengine/logs/20260810_224930`
- `tests/test_streamline_runtime_policy.cpp`

## Core Expectations

Test fixtures that create files or load private DLL copies should use `tests/scoped_test_directory.h`:
`ScopedTestDirectory` exclusively creates each lifetime's directory using PID plus a monotonic sequence, and
cleans it up without throwing. Fixed names and `GetTickCount64()` are not unique; several fast tests can share
a clock tick, and Windows can still be retiring deleted files. The full 2026-10-31 gate exposed both failures
in `PerfLoggerTest` and `NgxDrsCachedPointerRetargetTest`. Close fixture-owned handles/modules before the
directory owner is destroyed; use RAII so assertion failures follow that same order. No cleanup sleeps/retries.
Repeating these suites also exposed `PerfLogger` retaining frame counters after `Shutdown`; all successful CSV
opens now reset the per-file sequence, QPC anchor, and summary, not only a force-rebind of an open file.

Suites whose assertions need a machine prerequisite use `tests/test_environment_prerequisite.h`:
`UserHiveIsWritable()` (a throwaway volatile key under `HKCU\Software` can be created and deleted) and
`VideosKnownFolderIsAvailable()` (`FOLDERID_Videos` resolves and accepts a new directory), with `CE_SKIP_IF_*`
guards that record a `GTEST_SKIP()` naming the missing environment. A restricted account - the process runs as a
sandbox user whose SID is not the profile owner's - reports ERROR_ACCESS_DENIED for both, and the guards keep such
a run honest (skipped, never a failure the code under test cannot cause). The body-facing guard is a macro
because `GTEST_SKIP()` inside a function only returns from that function; in a fixture `SetUp` the void `SkipIf*`
form is enough, since gtest does not run the body once a skip is recorded. Never derive such a skip from an
assertion result, and check the prerequisite itself (registry write, known-folder creation), not a proxy such as
`whoami`.

- `python tools/analysis/run_av_sync_matrix.py --contention-gate` is the long HAGS-on capture-contention profile. It requires `hagsEnabled=1` log evidence; runs DXGI duplication, WGC, and DX12 inject at 4K120 true 10-bit/high-entropy p1/p5/p6/p7 pressure; repeats every combination three times; and starts deterministic CPU contention workers only during each scenario. Dry-run/self-test validates construction but is not hardware acceptance evidence.
- Contention triage uses backend-prefixed upstream names (`wgc_upstream_producer_starvation` or `dxgi_dup_upstream_producer_starvation`) plus `duplication_consumer_starvation`, `capture_gpu_queue_starvation`, `hardware_encoder_starvation`, and `media_cpu_starvation`. A DXGI `DupMissed` count alone is `dxgi_dup_delivery_gap` context; `duplication_consumer_starvation` additionally requires overload or hard pool/ingress exhaustion. Soft retained-cap trims/decimation alone do not prove pool pressure. Recording-level encoder/mux cause plus material CFR debt remains authoritative after terminal overload clears, with downstream source/pool symptoms retained as context. Interpret HAGS and video-memory budgets as context rather than causal proof.
- The repo is regression-paranoid. Fixes for one overlay or FG case are expected not to regress another one.
- When changing risky logic, add or update focused regression tests where feasible.
- Add enough debug logging to avoid making decisions from insufficient evidence.
- For Win32 failures, include `GetLastError()` when useful.
- For COM and D3D failures, include the `HRESULT` when useful.

## Hook log line format (since 0.1.6946)

`hook_debug.log` / `nvngx_debug.log`: `HH:MM:SS.mmm T<tid> #<seq> p<pid> message`
(`hook/runtime/hook_common.cpp` `LogToFileAtomic`). `#<seq>` counts per file, so a gap is a line that
file lost. Several hooked processes can share the file; each process's first line is
`DllMain: Process '<exe>' pid=<pid> x64|x86 is a whitelisted hook target`. Only `[WARN]`/`[ERROR]`
tags remain (`[INFO]` marked nothing). `vulkan_layer.log` uses the same time/tid/pid columns and
starts each process with `=== Layer DLL Loaded: <exe> pid=<pid> <arch> ===` (again in the new session's
file after a host reconnect); a layer line goes to the host's `vulkan-layer.log` only when the layer could
not open `vulkan_layer.log` itself. Hook lines in `hook_debug.log` arrive two ways - the logger drains the
shared ring, overflow lines and those without a reading host are appended directly - and both follow a reconnect since
2026-10-25 (`dx12-injection-bootstrap.md`).
Older sessions use `[HH:MM:SS.mmm] [T:x] [S:N] [<exe>]` with a process-global `S` counter.

Hook direct writes and the logger service share append files. Since 2026-10-12 both use
`common/logging/log_record.h::AppendLogRecord`: message and CRLF are one checked `WriteFile`.
Separate writes let another append handle splice two records together (three merged rows in
`20261012_153926`; only one of the digest's four apparent sequence gaps was an actual counted
drop). The hook's contended file-cache lock now opens an independent append handle without
waiting; cache-lock contention alone no longer loses a record. Genuine path/open/write failures
remain counted, failed loss-report writes restore their counters, and service failures are
change-gated with PID/file/error/loss totals and invalidate the cached handle for the next record.
`LogRecordTest` verifies 400 intact, unique records through concurrent independent Windows append
handles, plus invalid-handle/size errors; production wiring fails against the former two-write paths.

The shared ring remains ABI-compatible (128 slots of 512 bytes, committed byte and 32-bit cursors). Since 2026-12-18 a
record that does not fit a slot takes up to eight in a row (first slot `{n` instead of `[`), and the game's threads use the
ring for nearly everything: in `20261218_140856` the render thread had written about 1000 such lines per 18 minutes to the
file itself. `HookLogImportant` and the Vulkan layer use the ring once the host has proven to read it (`HasLogConsumer`)
and go back to the file when the host is gone, so the lines around its end are kept.
`common/logging/log_ring.h` supplies the hook/Vulkan producer and service consumer protocol:
read the released cursor before a fresh write snapshot on every reservation attempt, never reserve
on full, and commit only after filling a complete record. A stale write snapshot followed by a
newer read cursor used to underflow unsigned subtraction and falsely report saturation. Records
longer than eight slots take direct append instead of truncating. The service resumes `readIndex`, copies
each committed record before releasing its slot, and bounds each drain to the captured write
snapshot; shutdown gets one final snapshot, never an unbounded wait for a stalled writer.
`LogRingTest` covers those interleavings, commit order, restart backlog, exact slot boundaries and
32-bit wrap. `log_digest.py` recovers merged native records in old files and reports repeated
sequence numbers separately; the supplied session now reports three recovered merges and one
actual missing record, matching its counted fallback failure. Log-prefix counters are bounded
to native 64-bit sequence / 32-bit PID widths, including malformed-input self-tests.

The hook's log functions carry `format(printf)` since 2026-12-25, so the compiler compares every format string with its arguments,
in x86 too. Before, a missing `%u` in the DirectDraw presentation summary gave a counter to `%s`, which crashes the game once it is
not zero, and Vulkan handles printed with `%p` shifted the rest of the line in 32-bit processes, where they are 64-bit integers:
print them as `0x%llx` with `LayerLogHandle()`. `HRESULT` and `DWORD` are `long`: `%08lX`, `%lu`.

## Logger wakeup contract (2026-10-27)

The logger waits on the session's auto-reset `LogRingReady_1` event alongside its stop,
shutdown and controller-lifetime handles. `TryPushLogRecord` signals **after every committed
record**, including a commit behind an earlier uncommitted reservation. Signaling only the
empty-to-nonempty edge can strand a consumer that used the later producer's notification and
then found the head uncommitted. Auto-reset preserves a signal published before the wait and
coalesces bursts; stop/lifetime handles precede activity so shutdown still wins. Ring layout,
capacity and ABI are unchanged. The names use `CE_SESSION_NAMESPACE`, including isolated test
names. One handle per module survives static teardown and logger restart; the OS closes it.

The former 100/250 ms waits let an idle 128-slot ring fill during startup even though the
consumer could drain it. Session `20261026_234233` reported 14 fallbacks during injection
startup without missing lines. Event notification removes that avoidable idle delay; bounded
polling remains for discovery and event creation failure, and direct append still preserves
records if a burst outruns consumer scheduling or storage. It cannot promise no overflow under
arbitrary load. Startup logs report event-driven operation or its native creation error.

`LogRingTest` verifies notification before waiting, nonempty/blocked-head commits, no wakeup
for rejected records, and 256 records through a four-slot ring using event handshakes with zero
overflows. The first two wakeup checks failed with the old producer. `ServiceLifetimeWaitTest`
verifies activity interrupts an infinite wait and that simultaneous stop wins, without sleeps.
Sources: `common/logging/log_ring{,_wakeup}.h`, `captureengine/diagnostics/logger_service.cpp`,
`captureengine/elevation/service_lifetime_wait.h`.

## Raw timing residual diagnostics (2026-10-27)

The session analyzer emits `<backend>_raw_timing_residual_exceeded` when selection residuals are
bounded but raw mean-absolute/p95/late-max residuals exceed their existing 5/10/25 ms thresholds.
These aggregates establish a discrepancy, not a clock-domain offset or scale error. The warning
alone no longer asserts `ce_visual_timeline_fault`; independent unsafe-delay, policy, packet or
content evidence still sets its own fault. Do not increase thresholds to clear a borderline run.

JSON evidence `wgc_raw_timing_residuals` includes total matching summaries, thresholds in us, and
up to 20 examples with raw and selection values plus exceeded metric names. CLI output shows at
most three examples and `clock_domain=not_established`. The legacy fault key
`wgc_timestamp_domain_mismatch` remains present and false for compatibility; summary residuals
alone no longer emit that verdict. No paired-clock evidence currently exists to establish it.

Regression evidence: session `20261027_123847` r0002 retains its 11 ms raw p95 warning (selection
p95 6 ms) without the former inferred clock-domain/visual fault. Synthetic checks cover the exact
10 ms boundary, 11 ms discrepancy, capped diagnostics and independently unsafe timing retaining
its visual fault. Sources: `tools/analysis/analyze_capture_av_wgc_faults.py`,
`analyze_capture_av_session_triage.py`, `analyze_capture_av_report.py`, and analyzer self-tests.

## Log metering conventions

Trace/debug logs must stay readable: unconditional per-frame, per-tick, or
per-retry log lines are spam and bury the transitions that matter. The default
`log_level` is `trace`, so "demote to trace" saves nothing; meter instead.
Measured volume and the families fixed on 2026-10-02 are in `refactor-roadmap.md`
("Log findings").

- **Log on change, count the repeats** (preferred for per-frame/per-call lines):
  `ce::log_meter::ChangeGate` + `FieldKey(...)` in `common/logging/log_meter.h`
  (tests `tests/test_log_meter.cpp`). Key only the fields whose change matters;
  leave counters, sequence numbers and rotating back-buffer pointers out. Append
  `SuppressedNote(verdict.suppressed)` so each logged line says how many identical
  repeats it stands for. `ObserveOrEvery(key, callIndex, stride)` adds a heartbeat;
  `Force(key)` logs a window's last line. Examples: PostSL `SUBMIT`
  (`hook/d3d12/dx12_hook_postsl_render_submit.cpp`), Reinit/Post-transition/PostFGOff
  windows, `FG LEGACY DECISION` (`hook/fg/fg_session_state.cpp`).
- **Routine controller oscillations need a policy category**: app-audio drain active/slack changes
  are grouped by `AppAudioDrainDiagnostics`, retaining exact observed transitions, last-observed-state
  durations, ranges and peaks in 5 s summaries. First activation and exceptional context/reason changes
  remain immediate. Flush at epoch/stop boundaries and reset on a new timeline/recording; see
  `multi-audio-capture.md` (2026-10-27). A full state key would preserve the original chatter.
- **Interleaved sources need a gate each**: when several queues, threads or API entry
  points share one line, a single ChangeGate keyed by source+state sees a "change" at
  every alternation and logs them all. Use `StreamChangeGate<N>::Observe(stream, key)`
  (stream = the source, key = the state). Bounded probing uses all free capacity for collisions. Claimed slots
  keep their owners: resetting a gate after publishing a new owner can race observations and hide
  a first line or mix streams. A stream without a slot logs every call rather than evicting another;
  `UINT64_MAX` is the reserved owner and also logs every call. Saturation and simultaneous collisions
  are covered by `LogMeterStreamChangeGateTest` (2026-10-04). 0.1.6951 regressed exactly this way: Streamline
  UI-tag opportunities (`hook/streamline/streamline_hook_api.cpp`, slSetTagForFrame and
  slEvaluateFeature alternate every frame) wrote 102k lines in three minutes of GTA and the
  hook log ring dropped 1412 lines; the protected-FFX ECL pass-through
  (`hook/d3d12/dx12_hook_ecl.cpp`, game and runtime queues) wrote 3k. `log_digest.py`
  now reports any template with >=5000 lines and >=20% of a file as `LOG FLOOD`.
  The stream must also contain whatever the game cycles per call: The Witcher 3 Remastered sends one tag per
  slSetTagForFrame call and cycles the buffer type (13 types, same api/feature/viewport/numTags), so the call
  shape alone put all 13 into one stream and every call logged (20261008_220437: 21k of 25k lines). The tag
  types are now part of the stream (`ce::streamline_ui_tag_log::Stream`), the gate has 64 slots, and the heartbeat
  is counted per stream (`StreamChangeGate::ObserveOrEveryPerStream`, `kHeartbeatStride`) because a shared index
  runs N times faster with N streams. Types alone were not enough (20261008_221807, 0.1.7052: 1915 of 4438
  lines left): W3 sends types 0 and 1 twice per frame, once with the 1280x720 resource and once with a null
  resource (clearing the tag), and those alternate inside one stream. `TagKinds` therefore also folds in
  "has a resource". Lesson: check the residue of a fixed flood against the raw lines, not only the template count.
- **Once per key**: `ce::log_meter::KeyedOnce<N>` for "once per module/handle" lines
  (Steam overlay detection, late-loaded CreateProcess patching, FFX modules without exports).
- **Narrative to one line**: a multi-step operation logs one summary line (inline-hook
  install: `InlineHook: Installed <target> -> <detour> tramp= patch= entry=<hex> jmpBack=`),
  never one line per step or per byte.
- **Repeated resolves**: `ScopedQuietConfigLog` (`common/config/config.h`) silences
  `LoadConfig`'s informational narrative for sweeps such as the inject child's per-target
  prewarm, which logs one `[Inject] Prewarmed N target configs` summary instead.
- State summaries: log on change (first call + whenever any displayed parameter
  differs), not every evaluation. Applied to
  `[PseudoOverlay] UpdateOverlay` (`runtime/desktop/pseudo_overlay_render.cpp`,
  the NOT RECORDING blink phase excluded) and `[Inject Thread] Read handle for texIdx`
  (`captureengine/media/media_main_threads_inject.cpp`, per-slot handle change detection).
- Hot-path heartbeats without a meaningful key: `ce::log_meter::ShouldLogCadence(callIndex,
  firstBurstCount, stride)` — first N calls, then every stride-th. Applied to the wrapper IAT
  retry scan (`hook/wrappers/wrapper_hooks_devices.cpp`, first 10, then every 300th, plus
  log-on-summary-change).
- Retry/scan paths: never log the same "Initializing..." line on every retry.
  `IAT: Initializing D3D11 hooks...` now uses the same
  `ShouldLogRepeatedIATScan` metering as D3D9/D3D10/DDraw
  (`hook/hooking/iat_hook_init.cpp`), and the FFX per-export "found at"
  lines are logged only for a newly seen module (`hook/ffx/ffx_hook_install.cpp`).
  The FFX module-level "Found module"/"Installing hooks for module" lines are
  additionally metered (first 10 + every 300th) because a module without
  hookable exports (e.g. real nvngx_dlssg.dll) never latches as hooked and
  used to re-log both lines every ~1 s scan (`hook/ffx/ffx_hook_api.cpp`).
- Trace-only relocation detail: inline-hook per-instruction lines (one hex string each) are
  limited to the first 4 installs and every 100th install (`hook/hooking/inline_hook.cpp`).
- NVNGX preset hints (`hook/ngx/nvngx_hook_internal.h`): `UpdatePresetHint`
  logs only when the observed value actually changes (SR hints via the existing
  atomic array, RR hints via a new per-quality sentinel array), and the
  unconditional `SetI: Overriding` line is deduped through `LogOncePerParam`.
- Held-mode transitions: log "entered" only when the entry has a reason to hold.
  `[WGC CFR] Low-source mode entered` was re-logged at up to ~3.6 Hz with zero
  "exited" lines (649/1203 per session) because the immediate-exit path
  (`!encoderTooSlowForTargetCurrent && bufferedReserveRecovered`) reverts the
  entry on the next policy tick while the source stays below target, and the
  enter hold (120 ms) is shorter than the flap cycle. The log is gated on
  `encoderTooSlowForTargetCurrent || !bufferedReserveRecovered`
  (`captureengine/media/media_main_encoder_05a_loop_wgc_select.cpp`); flap entries are
  still counted in the session summary (`lowSourceImmediateExits`), and source
  state stays visible at 1 Hz in the CFR jitter-budget diagnostics. This is a
  log-only gate; the flap itself was left unchanged pending runtime smoothness
  validation.
- Trend diagnostics don't need 1 Hz where redundant higher-signal lines exist:
  `[VideoEncoder] QUEUE STATS` moved from every 100 to every 600 video frames
  (~5 s at 120 fps; the CRITICAL overflow line keeps firing on the first
  cadence hit, and the 1 Hz `[EncoderThread] Alive` heartbeat reports queue
  depth), and `[VideoEncoder] Queuing audio pkt` from every 100 to every 500
  audio packets (~5-10 s; the 1 Hz `[AppDiag] consume` line and `[MuxAudio]`
  cadence already cover flow).
- Mux write-queue pressure is edge-logged, not polled (`mediaengine/mux/mux_queue_pressure.h`,
  `VideoEncoder::WriteFrame`/`ObserveMuxWrite`, tests `tests/test_mux_queue_pressure.cpp`):
  `Mux write queue reached N% of its limit` fires once per 25/50/75% band per episode and
  `Mux write queue recovered` once below 12.5%, each with writer-vs-encoder MB/s, writer
  busy share inside `av_interleaved_write_frame` (>=90% = output target stalling) and the
  slowest write. Single writes >=250 ms are information, not a warning (`Output target paused: N write(s)
  took ...`, the first at once, then one sum per minute and the rest at the end, `SlowMuxWriteLog`); until
  2026-12-20 they were `WARNING: Mux write blocked` every 5 s, also with the queue 10% full. Added
  after `logs/20260927_040737` r0005 reached 421/512 MB during a network-share stall with
  only `QUEUE STATS` INFO lines to show it. The CFR byte budget that acts on this pressure logs
  `[CFR MUX BUDGET] entered|pacing|exited` (fill, writer/capacity/enqueue MB/s, writer busy,
  average capacity and demand, byte share, observed fresh share, fresh cap; progress every 5 s) and
  `[CFR MUX BUDGET SUMMARY]` at stop. Since 2026-12-30 a slow destination shows in `[OutputSpool]` lines first
  (`recording-output-paths.md`); the queue only fills when the local disk cannot help.
- Do NOT throttle the audio-sync smoking-gun lines: `[AppDiag] place`/`consume`
  stay at their 1 s cadence (they pin the app-track-silence/backlog failure
  class; ~2 lines/s per app source is the accepted cost), as do
  `[AppAudioCapture] Source Sync`/`Content`.
- Already-fine patterns to keep: windowed summaries (`DX12 DIAG: ECL timing/10s`),
  `LogOncePerParam` (keyed by parameter and message format), log-on-diff FG
  plan/transition lines, and bounded "first K after transition" windows that log
  their first line, changes and last line.

## High-Value Existing Test Files
- `tests/test_fg_session_state.cpp`
  - Planner/session snapshot invariants, queue-role planning, and planner-side publication/authority coverage for the new FG session layer.
- `tests/test_dx12_fg_trace_replay.cpp`
  - Transition-sequence tests for Talos-style and GTA-style FG behavior.
- `tests/test_dxgi_shared.cpp`
  - DXGI/DX12 routing, bypass, Steam coexistence, Streamline startup activation, PostSL, and Present/Present1 parity coverage.
- `tests/test_crash_dump_policy.cpp`, `tests/test_crash_handler.cpp`
  - Crash dump naming/policy, external dump storm suppression/termination thresholds, watchdog dump hygiene, and hook-DLL binary regression strings for crash/FG startup recovery paths.
- `tests/test_overlay_fg_status_publication.cpp`
  - Visible FG label and multiplier publication behavior.
- `tests/flow/test_flow_fsr_menu_pixels.cpp`, `tests/flow/graph_motion_oracle.h` (unit: `tests/test_graph_motion_oracle.cpp`)
  - FG flow pixel oracle: each FidelityFX output read back after its Present (`flow_host_output_probe.cpp`, host
    executable, directly above DXGI; the nested presenter probe in `sl_dlss_g.cpp` likewise samples after Present).
    A readback from runtime-image code before Present becomes CE's final-batch anchor, and runtime-image frames
    inside the Present chain break CE's runtime-Present-site detection: both made CE look broken when it was not.
    `CE_FLOW_MAGENTA_GRAPH=1` gives the graph a unique color; the oracle matches per-column line profiles between
    consecutive outputs and fails holds/catch-ups/rewinds (residual > 0.3 px = rescale, not motion). Mutating the
    cursor to hold every 16th draw fails every judged phase.
- `tests/test_fps_limiter.cpp`
  - FPS limiter behavior and compatibility policy tests, including explicit Reflex limiter ABI/device/cadence coverage, GTA-safe game-owned Reflex handoff rules, and basic timer cadence coverage that must not depend on helper-process release events.
- `tests/test_process_ipc.cpp`
  - Named-pipe connection/reconnect coverage for the controller-to-child IPC path. Tests use unique override pipe names so local production services or stale pipe instances cannot determine pass/fail.
- `tests/test_config.cpp`, `tests/test_config_override.cpp`, `tests/test_shared_runtime_state.cpp`
  - Config, override, and shared-memory coverage for `Overlay.observer_only`, `Overlay.observer_policy_only`, `Overlay.observer_startup_present_only`, and other runtime-visible overlay config fields.
- `tests/test_recording_health.cpp`, `tests/test_capture_pipeline_policy.cpp`, `tests/test_audio_sync_utils.cpp`, `tests/test_mux_invariants.cpp`
  - CFR capture cadence/audio/mux invariants, including WGC and inject stop-drain behavior, disabled wall-clock audio anchoring for CFR, final audio packet clamping, packet-level duration diagnostics, and source-limited versus hard-overload policy.
- `tests/test_audio_encoder.cpp`, `tests/test_audio_sync_utils.cpp`, `tests/test_audio_resampler.cpp`, `tests/test_config.cpp`
  - Audio codec/config/layout coverage: PCM alias resolution, PCM bit-depth variants, Opus/libopus 48 kHz policy, lossy multichannel bitrate scaling, multichannel packet output, channel-mask preserving resampling, inheritance/override behavior for audio quality/downmix fields, packed/interleaved silence buffer sizing, pure-silence tracks for AAC/ALAC/FLAC/Opus/PCM, and AAC/Opus final packet clamp/skip metadata.
- `tests/test_audio_latency_probe.cpp`
  - Audio-only render-to-loopback probe DSP/cache coverage: near-inaudible marker constraints, likely-audible sample-rate rejection, Goertzel detection/rejection, latency recovery, v2 cache-key metadata, and stale-cache invalidation.
- `tests/test_av_sync_stimulus.cpp`
  - Shared deterministic A/V stimulus contract: event schedule, frame-marker encode/decode, palette recovery, zero-crossing audio transition boundaries, and smooth-lane wrap behavior.

## Useful Existing Logging Points
- `captureengine/injection/injection.cpp`
  - Detailed delayed-injection logs for wait-loop start, D3D12 detection, fallback path, and injection attempt.
  - Startup-scan pending injection should log `Launching deferred injection thread for ...` once a target is whitelisted, not already injected, and not recently failed. If a whitelisted process sits forever after startup scan with no launch line, re-check lock ownership around `InjectionManager::Update()` and the locked already-injected/recent-failure checks.
- `captureengine/app/main.cpp`
  - `session_manifest.txt` records `overlay_enabled`, `overlay_observer_only`, `overlay_observer_policy_only`, and `overlay_observer_startup_present_only` so passive-vs-staged-vs-active sessions are self-describing.
  - A stop-command ACK logs that media finalization continues asynchronously. `Finalizing` is not success; saved/degraded/canceled/failed is media-owned completion feedback after trailer/close/probe completion and the actual output-publication result.
- `captureengine/injection/inject_main.cpp`
  - Shared-memory config summary logs overlay enabled vs `observerOnly` / `observerPolicyOnly` / `observerStartupPresentOnly` alongside graphics override state.
- `runtime/desktop/pseudo_overlay.cpp`
  - Logs pseudo-overlay suppression and resume during injected-overlay handoff.
- `mediaengine/audio/audio_capture.cpp` / `mediaengine/audio/app_audio_capture.cpp` / `mediaengine/audio/audio_resampler.cpp` / `mediaengine/audio/audio_encoder.cpp`
  - Audio-format diagnostics should show endpoint/app requested format, channel masks, resampler input/output layouts, and resolved codec policy. For codec failures, confirm the log says `requested=... resolved=...`; `pcm` should resolve to a concrete PCM encoder and `opus` should resolve to `libopus`.
  - If Opus or PCM initialization fails before media samples are encoded, verify the bundled FFmpeg build first: Windows `--skip-updates` reuses the existing FFmpeg DLLs, and the expected bundle now includes `libopus`, `pcm_s16le`, `pcm_s24le`, and `pcm_f32le`.
  - Hybrid automatic A/V sync evidence should include `[AVSyncProbe]` endpoint/cache/marker details or an explicit fallback, `[AVSyncAuto]` passive inputs, probe input, chosen delay, confidence, reason, and stop summary, plus `[AVSyncApply]` WGC selection-bias or inject reserve-frame application. Low confidence means no guessed render-domain delay was applied.
  - For silent or inactive-source recordings, confirm `Silence queue`, final packet clamp, and end-skip side-data logs where applicable. All enabled tracks should encode real zero samples through their selected codec rather than relying on sparse gaps.
  - For process-loopback sources that first become active late, confirm `[AudioLoop] Late app source live join ... suppressedGap=... preservedGap=... process=...` and `[STOP AUDIO] Source ... qjoin=... qjoinKeep=...` instead of old multi-second source-local backlog replay.
  - Healthy process-loopback shutdown OR mid-recording re-activation logs `[ProcessLoopback] client stopped and released (...)` (M24; before 2026-10-21 `Abandoning process-loopback COM interfaces ...`). A `crash.log` or `.dmp` in the run is still a strict triage failure. Stream-recovery breadcrumbs `FATAL stream error ... attempting re-activation`, `Process-loopback silent stall ...`, and `Stream recovery summary ...` are expected only when a capture stream actually died mid-session.
- `mediaengine/video/video_encoder.cpp`
  - Mux shutdown logs `mux_closed` before optional post-mux probing. Post-write media validation logs `post_mux_probe_start`, `post_mux_probe_complete`, `post_mux_probe_timeout`, or `post_mux_probe_cancelled`; use a completed reopened-file result as the external stream-duration authority after trailer write.
  - A post-mux probe timeout is a validation/probe fault, not proof that the muxer still owns shutdown. The destructor must return and later captures must be able to start.
  - `Stop: ERROR writer_finalize_timeout ...` is a strict mux ownership fault. After this line, the async writer still owns the FFmpeg context and CE must not run `Sync Stop: Finalizing file...` on the same context. Old logs containing both the timeout/detach warning and sync finalization point to the double-finalize crash family.
- `captureengine/media/media_main.cpp`
  - `[RECORDING CAPACITY]` reports health transitions with current/peak CFR debt, encoder/mux cause, sustain/encode evidence, and `settingsChanged=0|1` (1: the mux byte budget lowered the bitrate) `policy=observe_and_preserve_cfr_audio`. `[RECORDING HEALTH]` is the final recording-level result. `[RECORDING FINALIZATION]` and the immutable manifest prove when media has actually completed rather than merely accepted stop.
- `mediaengine/mediaengine_impl*.cpp`
  - `[PullAudio] App source gap silence ...` shows source-local padding for a started app source that has no buffered samples. This is the expected behavior for sparse app-audio sources in duplicate or mixed routing; a whole-track stall is not acceptable.
  - `[PullAudio] Source primed ... app=0|1` makes the source type explicit. The analyzers ignore a late `app=0` prime for app-backlog classification, require a matching live join for a late `app=1` prime, and use stop-summary `process=-|name` only for historical logs. Ambiguous legacy evidence remains strict.
  - `[PullAudio] WARNING: Source underrun ... forceDrain=0` is a live audio underrun and remains strict. `forceDrain=1` means stop-tail padding during final endpoint drain; analyzers keep it visible as `audio_stop_tail_padding`, but it is diagnostic rather than failing when decoded strict markers/spread, CE zero residuals, and final packet/post-mux durations are clean.
  - `[PullAudio] Stop force-drain backlog ... forceDrain=1` is retained post-target input excluded from the exported endpoint and becomes diagnostic `audio_stop_force_drain_backlog` context. Live `forceDrain=0` extreme drift remains strict. For historical logs, downgrade occurs only when the latest per-source `[AppDrain]` state proves force drain; unmatched legacy warnings remain strict.
  - `[AudioEpoch] WARNING: restored recording-sticky source bootstrap eligibility` means the pull owner repaired an impossible liveness state and is a strict event even though the recording may continue.
  - `[StopAudio] forceDrain ... iterations=...` shows final bounded drain progress. `forceDrain incomplete` and `forceDrain made no progress` are strict follow-up evidence.
  - `[A/V SYNC CHECK]` and `[A/V SYNC SUMMARY]` expose `audio_vs_encoded_us`, `audio_vs_target_us`, `audio_vs_scheduled_us`, `residual_samples`, `target_samples`, and `cursor_samples` per track. In settled CFR, `residual_samples=0` is the hard zero-drift invariant; `[A/V ZERO DRIFT WARNING]` is a strict audio timeline fault even when final packet/container durations match.
- `testapp/dx12_av_sync_test.cpp`
  - Deterministic content-level capture stimulus. App logs must include `AVSYNC START`, `AVSYNC EVENT`, `AVSYNC FRAME`, `AVSYNC AUDIO_BUFFER`, `AVSYNC WARNING`, and `AVSYNC SUMMARY`. The manifest `dx12_av_sync_test_manifest.json` is required evidence for decoding event colors, audio frequencies, marker geometry, slow/fast motion-lane geometry, QPC anchors, requested/render geometry, fullscreen/window-chrome/borderless state, and app-side timing. Windowed mode defaults to borderless so WGC captures only the rendered client area.
- `tools/analysis/analyze_av_sync_stimulus.py`
  - Stimulus-aware MKV analyzer. Failure classes intentionally distinguish `planned_source_stall`, `unplanned_repeat_cluster`, `corrupted_video_frame`, `visual_judder`, `video_content_drift`, `missing_marker`, `audio_marker_missing`, `audio_video_event_offset`, `audio_video_offset_slope`, `inter_track_spread`, `decode_error`, and `ce_strict_log_event`. It auto-scales video decode for marker readability, decodes both motion lanes when present, uses Goertzel refinement around audio transition edges, reports per-track offset slope plus matched-offset span, fails on `[A/V ZERO DRIFT WARNING]`, and keeps benign `trimmed=0` bootstrap logs out of strict audio-trim failures. Short-run slope fails only when the fitted slope exceeds the `ms/min` threshold and the matched offsets move by more than the excursion guard. Source-local stop padding and stop-force-drain backlog are diagnostic; live/unclassified extreme drift remains strict. Mixed and microphone streams should be passed as non-strict ordinals when used as opportunistic evidence; missing opportunistic/non-strict tracks must not poison strict inter-track spread.
- `tools/analysis/run_av_sync_matrix.py`
  - Automated CE runner for WGC/inject, AAC/ALAC/FLAC/Opus/PCM, and target-FPS cases. Bare execution is the fast WGC/inject ALAC/AAC 60/120 zero-drift gate; optional passes cover codec finalization, stress, late app-source joins, sync smoothness, full matrix, and long soak. The adaptive high-entropy 4K120 `--wgc-overload-gate` tries NVENC p5/p6/p7 and fails as inconclusive unless logs prove encoder pressure, overload flags, encoder-limited cadence, and material shortfall. A current fixed result preserves packet/audio integrity and bounded grid-relative residuals while using repeats for missing capacity; legacy encoder-limited output-slot drops are not required. The runner snapshots/restores config, kills stale stimulus processes, uses fullscreen/topmost tear-free defaults, records artifacts/reports per scenario, and keeps pure system/app tracks strict while explicitly marked late/mixed/microphone routes may remain diagnostic.
- `tools/analysis/analyze_capture_av.py`
  - Session triage reports `multi_app_audio_track_stall`, genuine `late_app_source_backlog`, strict zero-drift/live-audio faults, encoder-overload policy faults, mux/probe/crash faults, and source/capacity attribution separately. Authoritative `[RECORDING HEALTH]` or manifest evidence preserves encoder/mux timeline-debt causality after current overload clears. For old logs only, material WGC/DXGI visual debt plus encoder-overload evidence and no hard pool evidence can conservatively infer the same degraded cause; soft source/pool symptoms then become downstream context. When packet/audio endpoints are exact and every audio overrun/underrun/resync/destroyed-sample/short-track counter is clean, encoder-backlog latency/extreme-drift lines are recovered context rather than false audio faults, but any concrete audio-integrity evidence remains strict. Exact decoded endpoints are necessary but do not prove content sync. Full scans retain a bounded RMS-envelope signature across the entire decoded duration (target 250 Hz, at most 500,000 points per track), prioritize windows around logged late joins/accepted epochs plus uniform and joint-activity windows, and search +/-2 seconds with coarse-to-fine normalized correlation. A `ce_audio_content_sync_fault` requires at least two windows with a repeatable offset of at least 20 ms, correlation at least 0.60, a distinct peak, and offsets within 30 ms of a common cluster; isolated/periodic ambiguity stays diagnostic. Runtime backend telemetry is authoritative over the configured manifest: single-backend diagnostics stay `wgc_*` or `dxgi_dup_*`; ordered DXGI→WGC fallback reports `dxgi_dup_to_wgc`, preserves backend history, adds transition context, and uses neutral `screen_capture_*` names. Fully lower-bound clean single-backend source limitation remains context. Across a proven DXGI→WGC producer-domain reset, a bounded aggregate lower-bound gap (10%, with a five-tick short-run accounting floor) also remains context only with exact final mux evidence, proven source starvation, clean encoder/mux/pool state, a complete runtime smoothness verdict, and zero policy-added repeats/clusters/holds, soft-safe misses, post-selection rejects, mixed policy, or evidence-incomplete counters; the same evidence without a transition stays strict. Live `[AppLatency]` warnings become `app_audio_latency_within_slack` only when the final target-relative distribution proves them benign. Media logs may be legacy `media.log` or immutable recording logs; multiple recordings require explicit selection and missing/overwritten evidence is classified.
- `hook/d3d12/dx12_hook_main.cpp`
  - Logs when observer-only suppresses early PostSL registration, PostSL callback execution, and DX12 overlay/PostSL transition management.
  - Fresh runtime-owned Streamline startup handoffs now log retained startup activation swapchain capture/release and DX12 startup activation service success/failure. A startup activation callback must use a retained or fresh non-null swapchain; a `nullptr` callback from Streamline flush/ECL-expiry paths is a regression.
  - Publishes the currently discovered DX12 queue/swapchain device to native driver limiter consumers and logs the source, device, queue, and HookContext update/conflict state. This matters for the explicit Reflex limiter mode that lazy-inits from `HookContext`.
  - Startup-overlay resume diagnostics now also log whether CE is still waiting for a usable foreground window or intentionally tracking a same-process foreground window instead of the old swapchain HWND, which matters for late no-FG startup handoffs that can otherwise self-latch on `remaining=0ms`.
  - Native-FSR callback traces now also log callback-side HDR classification (`DX12: FFX present callback HDR check ... colorSpace=... isHDR=...`) and the FFX UI-composition contract (`premulAlpha=%d`) so visual FSR callback regressions can be distinguished from queue/routing failures.
  - Native-FSR no-callback routing should be visible and must stay distinct from the CE FFX present-callback bridge. Healthy GTA-style no-callback sessions log `Native FSR enabled with no app present callback`, `Native FSR present routing configured ... internalNoCallback=1`, and `Native FSR uses AMD internal no-callback composition; allowing normal overlay rendering`. They should not log CE installing or firing `DX12_RenderOverlayViaFFXPresentCallback` for that same enabled configure. Callback-bridge sessions with real app callbacks still use `FFX present callback rendered overlay on runtime-owned FSR path`.
  - Official AMD FFX startup swapchain creation before enabled `ffxConfigure` proof should log `Protected official FFX startup swapchain pass-through` and avoid CE-side Present-hook refresh, queue-ownership mutation, FFX export inspection, hook retry, deferred probes, capture, and separate overlay GPU work during the fragile startup window. If live Streamline/PostSL is active, it should also log `Protected official FFX startup immediately quiesced Streamline/PostSL` immediately, before AMD owns the swapchain. A staged Direct queue may be retained as deferred takeover data, but it is not a pre-enable render queue. Expected protected-window breadcrumbs are `Protected official FFX startup pending - keeping ProcessFrame tracking-only`, `Protected official FFX startup suppressing separate overlay GPU work`, and, on protected swapchain pointer churn, `Preserving overlay backend across protected official FFX startup swapchain change`. Sustained real render progress without direct FFX proof must only log `Protected official FFX startup has sustained frame progress but remains quiesced`; a `Finalizing ... after sustained frame progress`, `... keeping ProcessFrame overlay-only`, `... using staged runtime queue for overlay-only rendering`, or protected-startup cooldown-bypass line is now a regression. GTA freeze dumps `20260525_195848_gtafreeze` and `20260602_153554` showed that progress-only graduation and staged-queue pre-enable overlay-only ECLs can wedge AMD FSR threads in `ffxQuery`.
  - Early native-FSR interception should be visible before the first FSR preload caches function pointers. Useful breadcrumbs are `FFX Hook: Registered module-filtered dynamic hooks for FFX exports`, `FFX Hook: Using IAT/dynamic hooks for protected official FFX module`, and `GetProcAddress: Intercepted FFX API ffxConfigure`.
  - DX12 overlay no-blanking regressions should be diagnosed from visibility-path logs, not by reintroducing broad overlay suspension. Transition cooldowns should not clear a backend-ready overlay; only zero-sized/iconic swapchains are hard-suspend reasons. Startup-overlay compatibility may log `DX12: Continuing DX12 overlay submissions while startup-overlay compatibility window is active` when Social/EOS/Steam-like modules are still settling but the overlay backend is already initialized.
- `hook/d3d11/dx11_hook.cpp` / `hook/wrappers/wrapper_hooks.cpp`
  - DX10 overlay diagnostics should prove the route, backend, and target binding: `DetourPresent: Routing D3D10 swapchain through shared DX10/DX11 ProcessFrame path`, `DX10: OverlayAdapter initialized`, and `DX10: Overlay RTV ready ...`. D3D10 device creation plus DXGI Present traffic without these lines means the swapchain is classified but not drawing overlay. The DX10 RTV must be released through `g_mainRenderTargetView10` / resize cleanup so CE does not keep an old backbuffer alive across `ResizeBuffers`.
  - D3D11 forced-AF diagnostics should prove both coverage and safety: per-context `DX11: Deferred AF bootstrap ...`, `DX11: Runtime AF hook ensure ...`, `Wrapper: AF draw hook hit`, `Wrapper: AF sampler bind tracked`, `Wrapper: AF allow`, and `Wrapper: AF reconciled` lines show the draw path is active; detailed `AF skip` lines explain conservative skips.
  - `backbuffer_count` should be proven at swapchain creation, not only after a resolution change. D3D11 `CreateDeviceAndSwapChain`, `CreateSwapChain`, and `CreateSwapChainForHwnd` paths log requested/actual buffer counts when an override is configured. DX12 swapchain refresh logs actual buffer count in `hook/d3d12/dx12_hook_main.cpp`.
  - `cpu_prerender_limit` can still be active when `IDXGIDevice1::SetMaximumFrameLatency` fails: for D3D11, `Created manual prerender query ring buffer` plus `Prerender buffered wait lookback=...` proves the query-ring fallback is enforcing the limit.
- `hook/pacing/fps_limiter.h` / `hook/pacing/reflex_limiter.h`
  - Basic/timer fallback limiter pacing is hook-local. Per-game config can enable the limiter after startup, so the hook must not wait for helper-process release events before running local cadence. For a 140 FPS basic cap, `fps_limiter_trace.log` should show `Apply: LOCAL timer start ...` and periodic `Apply: LOCAL timer stats ...`; repeated `TIMEOUT waiting for release` in basic/timer fallback mode is a regression.
  - Explicit Reflex limiter fallback logs now include whether a native device was available, and the Reflex limiter logs missing SetSleepMode/Sleep pointers, missing devices, SetSleepMode failures, and NvAPI Sleep failures with device/interval/game-active context.
  - The Reflex sleep-mode ABI should remain 44 bytes with `version=0x0001002C`. A `PushFpsLimit failed` line with `status=-9` and a larger version such as `0x00010038` means CE is sending an incompatible NvAPI struct and explicit Reflex mode will fall back to timer pacing even when `device=1`.
  - Explicit Reflex mode without observed game-owned `slReflexSleep` should not rely on a microsecond CE-owned `NvAPI_D3D_Sleep` alone. On DXGI/DX12, Talos-style sessions should log `Apply: REFLEX post-present cadence ... sleepOk=...`, with the local wait happening after `Present` returns so the game starts the next simulation/render frame fresh. Older single-phase call sites may still log `Apply: REFLEX local cadence ...`; that is a fallback shape, not the desired Talos low-latency DXGI/DX12 path.
  - Explicit Reflex mode should not use implicit DXGI `SetMaximumFrameLatency(1)` or DX11/DX12 prerender-limit clamps as a latency workaround. Those queue overrides are not required when the Reflex handoff is correct, and they were removed after the Talos 60 ms latency investigation.
  - Manual explicit Reflex activation should log `ReflexLimiter: Re-armed manual FPS limit with low-latency reset before push ...` before the first capped `Pushed FPS limit ... lowLatency=1` call after activation, target changes, or device changes. Talos `20260430_181933_talos` showed that the same OFF -> ON edge produced the user's observed latency drop when done manually through a config basic -> reflex toggle.
  - `ReflexLimiter::Init()` must never store the exported `nvapi_QueryInterface` over a published inline-hook trampoline (`ShouldAdoptExportedNvApiQueryInterface`; hang `witcher3windownotappear`, see `log/recent.md`). A hang with no window, both the game's main thread and CE's hook thread at `ReflexDetour_QueryInterface+0x73` and `origQueryInterface_` equal to the export itself, is this loop; `ReflexLimiter: Init kept the published nvapi_QueryInterface trampoline` is the guard firing.
  - Manual explicit Reflex now has a filtered `nvapi_QueryInterface` hook path. Expected diagnostics are the early `ReflexLimiter: Early filtered nvapi_QueryInterface hook armed from config.ini...` (or shared-memory) log before late NvAPI readiness, registration logs for the filtered dynamic/IAT hook, wrapper-return logs such as `ReflexLimiter: Returning SetSleepMode wrapper...` / `ReflexLimiter: Returning Sleep wrapper...` for game callers, and pass-through reason logs for Streamline/FFX runtimes, third-party overlays, system modules, and CE modules. If the first filtered-hook registration still appears only beside `ReflexLimiter: Ready` after NvAPI loads and no wrapper-return logs follow, the game-owned low-latency handoff is still being armed too late.
  - Game-owned Reflex handoff remains intentionally strict in auto/non-manual paths: require fresh stable game sleep and no recent present-gap churn before skipping CE's local cadence. Manual explicit Reflex may use CE-owned post-Present cadence as fallback, including while DLSS FG is active, but the desired Talos low-latency path is for the game-owned NvAPI Sleep wrapper to run `ApplyHybridPacingBeforeNativeSleep()` at the game's Reflex sleep point and then forward to the original driver pointer. GTA Reflex/DLSS FG switching should stay protected because sensitive runtime callers receive original driver pointers and GTA's comparison path does not enable CE's manual limiter.
- `hook/runtime/freeze_watchdog.cpp`
  - When a frame-generation runtime owns presentation, freeze monitoring must continue even if the process is backgrounded and no ordinary game Present is in flight. GTA `20260602_161000_gtafreezestartwithfsrfg` showed AMD presenter/interpolation hangs can sit inside `amd_fidelityfx_dx12!ffxQuery` and may otherwise require an Alt+Tab before dump capture triggers. Watchdog status logs include `runtimePresentation=1` while that monitor is forced. The pure policy helper is covered by `FreezeWatchdogKeepsRuntimePresentationMonitoredInBackground`.
- `hook/streamline/streamline_hook.cpp`
  - Logs pure observer-only FG transition pass-through versus staged observer-policy-only startup-policy handling.
  - Streamline feature-hook discovery now scans all loaded `sl.*.dll` modules, not only `sl.interposer.dll` / `sl.common.dll`, so feature-owner DLLs such as `sl.dlss_g.dll` can arm direct-import fallbacks even when export-inline patching fails.
  - Fresh `sl.*.dll` load notifications now immediately inspect that module in addition to the periodic hook-thread scan. The log line records whether `slGetFeatureFunction`, `slSetD3DDevice`, DLSSG SetOptions/GetState, and Reflex feature hooks are ready after the load.
  - Direct-import fallback diagnostics now log owner-resolution failures and one-shot fallback-unavailable reasons. Use these lines to distinguish "no loaded module imports this feature directly yet" from a true hook-resolution failure.
  - `slGetFeatureFunction` diagnostics now log one-shot lookup outcomes for DLSSG and Reflex feature functions, including the original target, delivered target, hook readiness, and whether wrapper substitution happened. Returned-pointer wrapper fallbacks and proactive-resolution gaps are also logged once.
  - Fresh `sl.*.dll` module-load notification should log `Deferred proactive feature-function lookup during module load` for DLSSG/Reflex feature lookup. That path may inspect direct exports/IAT readiness, but must not re-enter Streamline's plugin feature lookup while `slInit` can still be mutating plugin state.
  - Logs current `slReflexSetOptions` and legacy `slReflexSetConstants` state changes, including incoming and forwarded `frameLimitUs`, CE limiter target, Streamline/DLSS/FSR runtime flags, and the resolved runtime mode. A nonzero incoming `frameLimitUs` is meaningful even when Reflex low-latency mode is off; CE override values must not be treated as game-owned Reflex activation.
  - Logs transition-level `slDLSSGSetOptions` requests with requested/forwarded mode, generated-frame override state, forwarded vs suppressed call state, result code, runtime mode, Streamline signal, and startup-protection flags. Use these lines to prove whether a final DLSSG OFF actually reached Streamline before chasing Reflex/NvAPI driver state.
  - Samples successful `slDLSSGGetState` calls with the supplied options mode/generated-frame request, runtime fence evidence, update decision, and whether `slDLSSGSetOptions` is hook-ready. This is intended for 2D-menu stale-label investigations where `GetState` may remain active even after the user changed menu settings.
  - Logs source-specific suppression when post-settling `slDLSSGGetState` OFF polls are held through the 30-frame PostSL warmup proof window. In GTA `20260425_000339`, Reflex/NVAPI hooks were inactive, while the decisive collapse was a GetState OFF immediately after frame-12 stabilization ended.
  - Loaded-module feature-owner scans now retry transient Toolhelp `ERROR_BAD_LENGTH` failures and log retry recovery. Talos `20260425_173428` showed this error early in the session, so a single failed module snapshot must not permanently suppress later `sl.*.dll` fallback discovery.
- `hook/present/dxgi_shared.cpp`
  - Logs startup bypass and Streamline routing details, with explicit rate limiting in high-frequency paths. For GTA-style pure-DLSS startup, `Streamline startup normal-route transport allowed` with `transportRisk=0` / `steamRisk=0` is the healthy shape; `Streamline startup normal-route bypass` should now mean a real stale/third-party Present-hook risk exists.
  - Logs DXGI factory source selection for FG compatibility. `DXGI factory export source selected=live` should be used for app-thread FG handoffs so upstream interposers such as Streamline still see factory creation; `selected=unhooked ... callerRuntime=1` should be used for direct runtime callers.
- `hook/wrappers/dxgi_swapchain_wrap.cpp`
  - DX12 focus-loss sessions must not force `SyncInterval=0` or `DXGI_PRESENT_DO_NOT_WAIT`. Expected logs say `preserving Present pacing (D3D12 focus-loss safety)`. The old `SyncInterval 1->0 + DO_NOT_WAIT` breadcrumb is acceptable only for non-DX12 unfocused flip-model paths where compatible. x86 DX12 Alt+Tab testing should treat `DX12: GPU device removed (0x887A0006)` after a burst of unfocused `DO_NOT_WAIT` logs as the old failure family.
  - x86 DX12 focus-loss testing (v10): the overlay must STAY VISIBLE in steady states (focused AND unfocused-but-visible); it may be briefly absent ONLY during the actual Alt+Tab mode switch. Verify `DX12 focus-loss sync policy=v10 focus-transition-hold`; on each focus change `DX12: Focus-change edge (regained/lost foreground) — holding ...` then `Holding overlay/capture backbuffer work during focus-change mode switch` then `Resuming overlay/capture backbuffer work — focus-change mode switch settled`; and the v8 not-presentable hold `Holding overlay/capture backbuffer work while swapchain is NOT presentable` only when occluded/iconic/zero-sized. Root cause (DRED): any CE backbuffer touch — draw (v8) OR copy (v9 offscreen) — pure-hangs (`pageFaultVA=0`) mid iflip<->composited switch; v9 offscreen is retired. DRED must be armed: `DX12 DRED: armed auto-breadcrumbs ... before device creation` (confirm with `llvm-strings capture_hook_x86.dll | grep "DX12 DRED: armed"`). If a hang recurs, the `DX12 DRED: ===== device-removed extended data` block shows the hung op: if it's during the hold window raise `kFocusTransitionHoldFrames`; if it's in STEADY unfocused (no recent edge) then steady-unfocused direct draw is unsafe.
- `hook/metrics/performance_metrics.cpp`
  - Percentile FPS helpers are hot-path overlay code and should avoid per-frame heap allocation/full sort work. If this area changes, keep `PerformanceMetricsTest.LowPercentilesUseWorstFrameTimesWithoutHeapSortDependency` or an equivalent regression around worst-frame percentile behavior.
- `hook/hooking/iat_hook.cpp`
  - Logs Streamline proxy DXGI factory export pass-through. A healthy DLSS-G switch-app run includes `GetProcAddress: Leaving Streamline proxy export CreateDXGIFactory1 from sl.interposer.dll unmodified`, while Streamline feature APIs remain hookable through their dedicated feature paths.
  - A module-filtered dynamic hook must preserve a resolved pointer owned by another image (or by no discoverable
    image). `GetProcAddress: Preserving foreign-resolved ... the filtered CE hook is not returned` proves this safety
    boundary fired. Replacing it with CE's wrapper can make two interceptors save one another as their originals and
    recurse. `IATHookDynamicFilterTest.FilteredHookPreservesForeignResolvedTargets`,
    `IATHookExportResolverTest.DirectResolutionBypassesGetProcAddressWithoutChangingTheOwner`, and
    `NgxModulePolicy.ReentryGateOwnsOnlyTheOutermostCall` are the focused regression floor.
- `hook/hooking/inline_hook.cpp`
  - Bypass/deep-hook diagnostics should prove external patch resume safety. `Extended resume offset past patched fill bytes` means CE skipped over a third-party `E9 ... CC ...` patch span and resumed only at a verified disk-matching instruction boundary.
- `hook/runtime/freeze_watchdog.cpp`
  - Logs watchdog startup, monitored thread selection, dialog-triggered dumps, freeze-triggered dumps, explicit immediate dump requests, duplicate immediate-dump suppression, and temp/rename watchdog dump writes. Watchdog dump capture is one-shot per run; ordinary freeze dumps still do not force-kill the game.
  - **A background pause cannot consume a foreground freeze deadline.** Verified against Metro 2033 Redux
    in `20261028_131959`: foreground lost at 13:59:21, swapchain recreation at 14:00:52.859, then a false
    `Render thread frozen for 91 seconds` at 14:00:52.960 as the game regained focus. Microsoft symbols and
    the archived matching CE PDB loaded successfully; the game/render thread `4E58` was in Steam's window
    handling (`win32u!NtUserPostMessage`), not a stuck CE Present. `freeze_monitoring_window.h:MonitoringWindow`
    owns the active interval separately from the actual heartbeat. `IsFrozen` suspends it only when the existing
    background policy suppresses monitoring; resuming starts a new interval, and subsequent real heartbeats
    advance its deadline normally. In-flight Presents, removed devices and FG runtime ownership keep monitoring
    active in the background. Start/reconnect reset the interval. Do not synthesize a heartbeat on focus return:
    render-thread-dialog/termination attribution depends on actual Present progress. Transition logs state why
    monitoring suspended/resumed; status retains raw `elapsed` and adds `monitorElapsed`; a dump's stated freeze
    duration uses the monitored interval. Deterministic coverage: `FreezeMonitoringWindowTest.*`; existing
    `FreezeWatchdogPolicyTest.*` covers helper-thread ownership, dialog attribution and external dump routing.
  - A same-process `#32770` dialog is diagnostic context. Only a known-critical error such as `ERR_GFX_STATE`
    can trigger a dump on its own. An ordinary dialog uses the same evidence and deadline as a presentation
    freeze. In HOTS session `20261109_000731`, the game main thread was in `DialogBoxParamW` /
    `NtUserWaitMessage`. The dialog closed before graphics initialization, and the same process went on to
    present 358,453 frames. Gothic II + Steam session `20260915_124517` recorded a false dump for an overlay
    dialog while DirectDraw continued at 144 FPS.
  - **The window the application presents into is never a blocking dialog, whatever class it is registered with.** Gothic II's own render window is `#32770` with no title, so session `20260916_005504` wrote a 29 MB dialog dump for the window CE was compositing into while the game ran at ~270 presentations a second. CE always knows that window - `SetPresentationWindow` publishes it from the DirectDraw target change - and `DialogWindowCanBlockPresentation` excludes it from the scan. An unknown presentation window still permits dialog observation.
  - **A DirectDraw title must be able to trip the watchdog.** The same session showed the other half: every application `Flip` failed, the success-gated heartbeat never armed the render loop, and `ShouldAssertRenderThreadFreeze` therefore refused for the whole run - `no authoritative present is in flight (monitoredTid=0 d3dObserved=0 ...)` every ten seconds while the game was genuinely wedged. An application that called a presentation and got an answer has a live render thread whatever the runtime answered, so `NoteDirectDrawPresentationAttempt` arms the heartbeat after every classified presentation call returns, not only after an accepted one.
  - DX12 focus-transition device removal should request an immediate freeze dump asynchronously instead of relying on a later manual halt. The v7 focus-loss path latches this once per hook run when a device-lost Present/overlay check occurs while a recent focus-loss/reacquire window is active; healthy traces without device removal will not emit the dump request.
  - **A freeze claim requires authoritative live render-loop evidence.** `ShouldAssertRenderThreadFreeze` gates every timeout-based dump on one of: live evidence for the API that owns final presentation, a Present in flight inside CE's D3D hook, a removed device, or an FG runtime owning presentation. The watchdog is armed from `DX12Hook::Init()` on a hook-install worker thread, so without that gate the elapsed timer measures "CE did not see a present", not a hang. Status lines retain historical `renderLoopObserved=` for diagnosis and add `liveEvidence=`, `vulkanLayerActive=`, and `vulkanPresentInFlight=`. The `Adopted render thread tid=... from the first present heartbeat` line replaces the old behaviour of naming the worker thread — `Heartbeat()` adopts only while no FG runtime owns presentation, so a Streamline/FFX worker can never be mistaken for the game's render thread, and DX12's provenance-checked `SetMonitoredThread` outranks any adoption.
  - Vulkan liveness arrives through the PID-scoped shared-memory claim plus tagged present/thread publications, folded into the ordinary heartbeat by `PollCrossApiPresentLiveness` on each 500 ms watchdog poll. It claims the current published thread before applying the two-second recency gate, so a `vkQueuePresentKHR` call that is genuinely stuck remains both evidence and the exact dump target. Normal return clears the publication. Worker-pool target changes log for the first eight switches and powers of two thereafter, with the total in status, instead of producing two lines per second indefinitely. This replaced a `vulkan-1.dll loaded && d3d12.dll not loaded` module guess that a Vulkan game defeats as soon as anything pulls `d3d12.dll` in — CE's own DX12 interop does. Strange Brigade Vulkan `20260818_190149` remains the first regression: it was running at 144 FPS when the old module guess dumped it.
  - While the Vulkan layer owns final presentation, historical D3D helper activity is deliberately not live evidence: Vulkan WSI can traverse CE-observed DXGI/D3D12 helper paths, and engines can rotate `vkQueuePresentKHR` across an ordinary worker pool. DOOM Eternal `20260913_154630` is the regression. An ECL helper heartbeat permanently set the old D3D-observed latch, presents stopped normally at 15:57:01, and the watchdog dumped at 15:57:33 while naming the last sampled worker, tid 20308. Its dump stack is an ordinary idTech event wait (`NtWaitForSingleObject` -> `WaitForSingleObjectEx` -> game code), not CE, Vulkan, or a driver stall; the same game instance resumed family-2 presents at 15:59:33. A returned Vulkan call therefore withdraws current evidence even while the layer remains attached. Once layer ownership ends, genuine D3D-observed history becomes authoritative again.
  - **A freeze the application explains itself is recorded with stacks, not with its memory.** When the `#32770` window CE found is owned by the very thread CE monitors for presents, that thread is running the dialog's modal message pump - which is why the heartbeat went stale - so the cause is already established and the process's memory has nothing to add. `FreezeIsExplainedByApplicationDialog` turns that into a stack-only dump: `kStackOnlyDumpType` (thread stacks, thread info, unloaded modules) instead of `kRichCrashDumpType`, about a megabyte instead of the 30 MB Gothic II session `20260916_014133` wrote for its own `Error-Message` box. Memory ranges a dump callback contributes - the WoW64 32-bit stacks - are still written, so a 32-bit target stays walkable. The scope reaches the external helper as `--dump-helper-scope=stacks`; every other dump producer keeps the rich dump. Expect `the monitored render thread (tid=...) owns ... - capturing stacks only` and `stackOnly=1` on the helper lines. A known-critical `ERR_GFX_STATE` dialog is excluded deliberately.
  - **An exit that follows the application's own error box is dumped, whatever the exit code.** When the watchdog finds a dialog owned by the monitored render thread (`FreezeIsExplainedByApplicationDialog`), `NoteRenderThreadDialog` records the heartbeat at that moment and logs the dialog's Static/Edit text (`ReadDialogBodyTextBounded`, bounded sends, one line). `TerminationFollowsRenderThreadDialog` is true while no presentation has advanced the heartbeat since; `ShouldCapturePreTerminationDump`'s `terminationFollowsApplicationErrorDialog` then takes the minimal-first pre-termination dump even for exit code 0 (`FatalExitDump: Termination follows a modal dialog on the render thread ...`). Deliberately independent of whether the box is still visible at exit - the 500 ms poll would make that racy. Gothic II `20260924_233030` dismissed its `Error-Message` after ~3 s and called ExitProcess(0), so neither the five-second dialog dump nor the code-0 exit wrote anything. Known false positive: a title that asks "really quit?" in a render-thread message box gets one minimal dump. `tests/test_render_thread_dialog_exit.cpp`.
  - Freeze dumps take the same external-helper route as the crash worker (`ShouldPreferExternalCrashDumpHelper`), because an in-process dbghelp walk under a foreign overlay suspends every thread for ~60 s — the freeze dump then *is* the freeze the user reports. Expect `Foreign overlay loaded — capturing the freeze dump with the external helper` followed by `External helper captured the freeze dump`; with a foreign overlay loaded and the helper unavailable, `Skipping the in-process freeze dump` is correct and a missing dump is the intended outcome.
  - **The device-loss latch describes the lost device, not the process.** `DXGIShared::g_SharedState.deviceRemovedFatal` stops CE's Present processing and every heartbeat, so a game spinning on a dead device gets a dump. It used to clear only on a new D3D12 device; HotS on DXUP (`20261028_092712`) lost its D3D12 device, recovered onto a plain D3D11 swapchain presenting 613 frames per 10 s on another thread, and the watchdog dumped `Render thread frozen for 30 seconds` anyway (status `elapsed=0.6/10.7/20.7s`, `monitoredTid` still the dead D3D12 present thread). `DXGIShared::NotePresentDeviceResult` (policy `hook/present/device_loss_latch.h`, `tests/test_device_loss_latch.cpp`) is now the one owner fed by every real Present result, the device-lost passthroughs included: a lost result latches (`DXGI: Device lost on ...`), the first successful Present afterwards clears it and `forceMonitor` (`DXGI: ... succeeded ... after a device loss - its device is alive`). A Present on a lost device fails with `DXGI_ERROR_DEVICE_REMOVED`, so success is proof. Still open: `monitoredTid` keeps naming the dead thread after such a recovery, so a later genuine freeze dump would target it.
  - **The external helper must not inherit the game's DLL search.** CreateProcess hands the child the parent's `SetDllDirectory`; HotS sets `...\Heroes of the Storm\Support64\` (the dump's ntdll DLL-directory string is 0x6A bytes = those 53 chars), whose DXUP `d3d11.dll` lacks `CreateDirect3D11DeviceFromDXGIDevice`, a static import of `captureengine.exe`. The helper exited `0xC0000139` in 8 ms (`External pre-termination dump helper failed (... exit=3221225785)`) and the in-process fallback stalled the game 2.8 s. Reproduction without a game: set that DLL directory in a throwaway parent and start `captureengine.exe --dump-helper` (bad arguments, exits 2 when it loads); set `SEM_FAILCRITICALERRORS` first or Windows shows an "entry point not found" box. Fix: `--dependent-load-flag=0xA00` on `captureengine.exe` (`get_executable_dll_search_link_flags`; `llvm-readobj --coff-load-config` shows `DependentLoadFlags: 0xA00`).
- `hook/runtime/main.cpp`
  - Logs installation of the `dbghelp.dll!MiniDumpWriteDump` mirror hook, successful/failed re-emission of externally handled dumps into the active session folder, duplicate external crash signature suppression, and repeated strong external dump storm termination. External dump mirrors and supplemental CE-owned dumps are written through `.inprogress` paths and renamed only after success/non-empty validation.
  - Pre-termination dump diagnostics should include both import/dynamic hook installation and any lower-level inline export hooks: `FatalExitDump: Installed pre-termination dump hooks`, `FatalExitDump: Installed inline pre-termination hook`, and, for crash-like current-process exits, `FatalExitDump: Capturing pre-termination dump before crash-like process exit`.
  - **A live FG runtime at exit is not evidence of an abnormal exit.** The active-FG fallback in `ShouldCapturePreTerminationDump` exists for an FG runtime killing the process while tearing down, but quitting never turns frame generation off first, so every game that uses FG reaches its exit with the flags still set. Portal RTX sessions `20260901_202149` and `20260902_071853` are the regression: the 64-bit `NvRemixBridge.exe` renderer ends itself with `TerminateProcess(1)` from its own image on every quit, and each run wrote a 191 MB "crash" dump and spent 2.5 s doing it, while the two real crashes in the same log set (DOOM `STATUS_BREAKPOINT`, Witcher 3 access violation) were caught by the crash-like exit code and never needed the fallback. The fallback now also requires `TerminationOrigin != kPrimaryModule`: a request raised from the process's own executable with a non-crash exit code is the application quitting. Anything raised from a loaded module, and anything unresolvable (`kUnknown`), still dumps — the classifier fails open. Crash machinery is unaffected, because abort/terminate/`_purecall`/fail-fast all report a crash-like code and return before the fallback, statically linked CRT included.
  - **A termination request is attributed to the frame that made it, never to the layer carrying it.** One request reaches CE at every layer it passes through on the same thread — the application calls `TerminateProcess` and KERNELBASE calls `NtTerminateProcess`; `exit()` calls `ExitProcess`, which calls `RtlExitUserProcess`, which calls `NtTerminateProcess` — and only the outermost layer still has the requester as its immediate caller. Portal RTX session `20260914_130052` is the regression: the `TerminateProcess` hook resolved `kPrimaryModule` for `NvRemixBridge.exe+0x10D6B` and correctly suppressed the dump, then the `NtTerminateProcess` hook saw `KERNELBASE.dll+0x100159` as its caller, called the same request `loaded-module`, and wrote the 183 MB dump the first hook had just refused (`origin=loaded-module` one line after the suppression line). `ResolveTerminationOrigin` therefore answers directly only when the immediate caller is attributable; when that caller is CE's own hook or one of the forwarding layers it walks `RtlCaptureStackBackTrace` and takes the first frame that is neither.
  - Every classification is a range check against bounds cached by `CacheTerminationOriginModuleBounds()` while the fatal hooks are installed — the executable, CE's own image, and `ce::crash_dump_policy::kTerminationPlumbingModuleNames` (ntdll, kernel32, KERNELBASE, ucrtbase, msvcrt, vcruntime140). It deliberately makes no loader call on the termination path, where whatever is tearing the process down may already hold the loader lock, and where `NtTerminateProcess` is reached from `RtlExitUserProcess` with that lock held by the terminating thread itself. The plumbing list stays narrow rather than covering the Windows directory wholesale, because NVIDIA's FG runtimes load from the DriverStore under that directory and an FG runtime killing the process during teardown is exactly what the fallback exists to capture. Unresolved frames, an uncached executable and a stack of nothing but forwarding layers all resolve to `kUnknown`, which still dumps.
  - A suppressed dump is never silent: `FatalExitDump: Skipping pre-termination dump - the application terminated itself from its own image with a non-crash exit code` is logged once per process with the caller address and module **plus `requester=`/`requesterModule=`**, and the capture line carries `origin=primary-module|loaded-module|unknown` with the same requester pair. The two are what distinguish a genuine layered false positive from a real loaded-module exit.
- `common/crash/crash_dump_writer.cpp`
  - The vectored handler sees every first-chance exception in the host process
    (`ce::crash_dump_policy::ClassifyFirstChanceException`). A first-chance exception is not a crash: Mono
    (Unity) and the JVM turn access violations into null checks and safepoints, emulators map memory through
    them, .NET and LuaJIT raise error-severity codes for every managed/script exception. Inherently fatal
    codes (`IsInherentlyFatalExceptionCode`: stack overflow, fail-fast/GS, heap corruption, fatal user
    callback) and undebugged hardware faults inside the module hosting CE's handler dump immediately. The
    latter covers access violations, in-page errors, illegal/privileged instructions and integer divide-by-zero;
    the immutable module range is cached before VEH registration, with no loader walk on the exception path. CE
    does not use those faults as control flow. A game can consume a CE fault in its own SEH handler and then
    hang or exit cleanly, so waiting for an unhandled filter, crash exit or foreground freeze loses the dump
    (Witcher 3/ReShade startup, 20261009_093652). Foreign hardware faults retain record-only handling,
    Unreal's fatal path (assertion `0x4000`, GPU crash `0x8000`) gets its quick assert dump (capped per process,
    `gpu_crash_*` for the latter; unknown until Talos `20261211_092313`, which left no CE dump), an undebugged `STATUS_BREAKPOINT` is recorded
    like a hardware fault (handled anti-cheat/hook-race int3s are the common case, and an immediate dump there
    latched `g_DumpSuccessfullyWritten`, so the real crash that followed got no dump; an escaped breakpoint
    still dumps via `forceDump`, the termination hooks - `kBreakpointExceptionExitCode` is crash-like - or WER
    LocalDumps adoption), application-defined codes (customer bit) and C++ EH are ignored, and every other
    error-severity fault is only **recorded** (`common/crash/crash_first_chance.{h,cpp}`: fixed per-thread
    slots, no allocation/lock/I/O). A vectored continue handler forgets a thread's record when any handler
    resumes execution. Recorded foreign faults dump when the process dies of them: the unhandled filter re-enters with
    `forceDump`, and the pre-termination hooks dump a non-zero exit that follows an unresolved fault
    (`IsTerminationFollowingUnresolvedFault`: the terminating thread is still inside exception dispatch - a
    KiUserExceptionDispatcher/RtlRaiseException frame on its stack), using the recorded context. A saved
    record alone cannot prove an ordinary non-zero exit is crash-associated after handled SEH unwind. Exit code 0 qualifies only
    inside Windows' `UnhandledExceptionFilter` (a title's crash reporter ending with ExitProcess(0), `20261227_195808`). A non-zero exit
    with the game's D3D12 device removed and no dump captured yet dumps too (`follows_device_removal`; the device is asked
    once, at the first termination hook, never on exit code 0; D3D11 is not asked). Wukong `20260817_052857` is the older regression (RPC_S_CALL_CANCELLED
    dumped twice); the 2026-09-23 audit is the newer one (each handled AV cost a dump stall, the dump budget
    and three crash.log writes). The duplicate last-position registration is gone.
  - **`STATUS_ASSERTION_FAILURE` (`0xC0000420`) is recorded, not dumped: an assertion is control flow for its
    raiser.** It left `IsInherentlyFatalExceptionCode` for the reason the `STATUS_BREAKPOINT` case above already
    carries - a title that handles its own assertion keeps running past it, so an immediate dump buys a
    process-wide stall and latches `g_DumpSuccessfullyWritten`, and the real crash gets no dump at all.
    `ClassifyFirstChanceException` now answers `kRecordFault` (error severity, customer bit clear). Reference
    case: HotS under DXVK, session `logs/20261130_140011` (`C:\Program Files\Capture Engine\logs\20261130_140011`),
    build 0.1.7550 - 339 records of the same `0xC0000420` at `HeroesOfTheStorm_x64.exe+0x137A983` on
    `Play Main Thread` between 14:00:41.933 and 14:01:56.052. Under the old policy the first one dumped
    (`MiniDumpWriteDump` 14:00:41.937 to 14:00:42.126, ~190 ms of in-process stall, then `EXCEPTION_CONTINUE_SEARCH`
    and that thread ran on) and the other 338 logged only
    `Dump already successfully written by previous handler, skipping`. `tests/test_crash_dump_policy.cpp` owns the
    expectation. An escaped assertion still dumps: the unhandled filter re-enters with `forceDump`, the termination
    hooks dump a termination inside its dispatch, and WER LocalDumps adoption covers a route that bypasses every
    in-process hook.
  - External-helper dumps carry the exception stream: `ExternalDumpException` passes the EXCEPTION_POINTERS address and thread id, and the x64 helper writes them with `ClientPointers=TRUE` (same-bitness targets only; `WriteSupplementalCrashDump` retries without the stream if dbghelp cannot read it). Freeze dumps prefer the helper whenever it is registered (`ShouldPreferExternalFreezeDumpHelper`).
  - `RegisterWithWER` ORs its bits into the host's existing error mode and WER flags instead of replacing them.
  - With a foreign overlay loaded the worker captures through the external helper first and refuses the in-process fallback entirely (`ShouldPreferExternalCrashDumpHelper` + the existing `ShouldUseInProcessMiniDumpFallbackAfterExternalHelperFailure`). dbghelp reads every module's version resource through the overlay's loader/version hooks while all other threads stay suspended; the same session measured 61.6 s per `MiniDumpNormal`. The hook publishes the helper and the overlay predicate through `RegisterCrashDumpEnvironmentHooks` before `InstallCrashHandler`; nothing registered keeps the plain in-process path (captureengine's own processes).
- `hook/overlay/overlay_metrics_publisher.cpp`
  - Logs FG publication state changes and invariant violations.
- `hook/fg/fg_session_state.cpp`
  - Emits `FG SNAPSHOT`, `FG INVARIANT`, `FG EVENT`, `FG PLAN`, `FG PLAN DIFF`, `FG TRANSITION`, and `FG LEGACY DECISION` lines, and updates `session_manifest.txt` with planner/session metadata.

## Practical Regression Checklist
- After ordinary source changes, the required final product baseline is `python build.py --incremental --skip-updates --concise`, followed by relevant focused tests or `python build.py --no-build --run-tests --skip-updates --concise` before committing. Use the clean `python build.py --skip-updates --concise` build gate for `build.py`, compiler/linker/hardening, dependency/toolchain/FFmpeg, generated-build, shared-ABI/layout, or cache-suspicion work; like the incremental gate it builds only, so the separate test command above is not optional. `python build.py --verify --skip-updates --concise` is the complete gate (clean product build, full suite, Python self-tests, scope-complete lint ratchet, and fresh or exact-input-proven ASan/UBSan regression coverage) and is required before committing build-system, toolchain/hardening, shared-ABI, analyzer-policy, or capture/CFR/FG/audio changes. The gates are nested, not cumulative: when `--verify` is required it is the only gate to run. Verification automatically reuses only content-proven clang-tidy units and sanitizer success, overlaps sanitizer misses with the clean product build, and reruns changed/ambiguous inputs; manual incremental/test/lint pre-gates therefore waste quota without increasing coverage. Use guarded `python build.py --resume --skip-updates --concise` only for the immediately preceding failed top-level build when its identity and build-script fingerprint still match. `build.py.md` is the canonical detailed decision rule.
- For broader one-shot validation when time warrants, `python build.py --verify --skip-updates --concise` is still useful. After that run finishes, read `build/verification/latest_summary.txt` first and `build/verification/latest_manifest.json` second instead of scraping the full build log unless the summary says a step failed and you need the larger log.
- Do not leave a shell sitting in a passive watch loop waiting for that run to finish. Re-read `build/verification/latest_summary.txt` or `latest_manifest.json` directly when you need status; those files are the explicit completion contract for long-running verification/build work.
- If you need the full top-level log from the last verification/build run, use `build/verification/latest_build.log`; the nested sanitizer child now writes to its own dedicated log inside the same verification bundle.
- If you touch runtime classification, queue routing, startup bypass, or overlay publication, add or update unit tests in the closest policy or replay suite.
- If you touch Streamline Reflex integration, verify both the current `slReflexSetOptions` path and the legacy `slReflexSetConstants` path. GTA `installed/captureengine/logs/20260424_020300` had no constants traffic, so tests/logging that only exercise the legacy path are not enough.
- If you touch explicit Reflex limiter mode, verify that `fps_limiter_trace.log` does not merely report `limiter=reflex` while timer fallback is active. For DXGI/DX12 Talos latency validation, the preferred evidence is game-owned NvAPI Sleep handoff through the filtered QueryInterface wrapper; CE-owned post-Present cadence plus NvAPI Sleep success is the fallback while waiting for stable game sleep. Verify no implicit frame-queue/prerender clamp is reintroduced, and verify Streamline/FFX/overlay/system callers still receive original driver pointers so GTA game-owned Reflex/DLSS FG switching remains outside the CE manual limiter path.
- If you touch basic/timer FPS limiter pacing, verify `FpsLimiterTest.GeneralBasicUsesLocalCadenceWithoutLimiterProcessTimeout` and confirm the trace cannot spend one helper-event timeout per frame before local cadence runs.
- If you touch native-FSR callback rendering, verify both callback-side color/composition contracts explicitly: 10-bit UNORM outputs must not be treated as HDR without probing the real display color space, and callback-side diagnostics should still reveal the resolved HDR decision and whether FFX requested premultiplied-alpha UI composition.
- If you touch mixed FSR/DLSS switching, run `dx12_fg_switch_test.exe` standalone and injected. The expected app log sequence is OFF -> FSR -> DLSS -> FSR automatically, then successful manual/key-driven transitions in every direction as needed. The injected session must show both `DX12: FFX present callback rendered overlay on runtime-owned FSR path` and `Post-SL overlay SUBMIT`, with no `.dmp`, no `0x887A`, and no lingering test or CaptureEngine processes afterward.
- If you touch dynamic `GetProcAddress`, DXGI factory wrappers, Streamline proxy exports, or FG runtime queue capture, verify the mixed switch app with injection and check for all of: Streamline proxy `CreateDXGIFactory1` left unmodified, CE Present vtable ownership released before post-FSR Streamline handoff, DLSS `runtime=DLSS_FG active=1` plus PostSL submits, FSR callback overlay renders during active and suspended windows, no dumps, and no device removal. Also check the app log is free of `eDLSSGStatusFailCommonConstantsInvalid` and that `slDLSSGGetState` reports generated frames during the DLSS phase.
- If you touch protected official FFX startup, verify `DXGISharedTest.ProtectedOfficialFFXStartupQuiescesLiveStreamlinePostSLImmediately` and the hook-DLL binary-string coverage in `CrashHandlerBinaryTest.HookDllContainsLazyExecRegressionStrings`. The immediate quiesce log is the regression breadcrumb for the stale-DLSS-PostSL-while-FFX-takes-over crash family.
- If you touch native-FSR callback rendering or callback-side HDR setup, verify the weak-swapchain family too: once runtime-owned FSR callback rendering starts, the callback thread must not need to probe DXGI output state through a raw non-AddRef'd swapchain pointer that may already be stale. The callback path should be able to use cached trusted HDR/color-space state captured earlier from a live swapchain (`ProcessFrame` or `ffxConfigure(... swapChain=...)`), and the logs should make that explicit when it happens.
- If you touch native-FSR callback-backend lifecycle or any normal-overlay cleanup path that can run during FSR suspension windows, verify the temporary suspend/resume family explicitly too: a transient `ffxConfigure(frameGenerationEnabled=0)` while the runtime-owned swapchain still owns Present must not unnecessarily tear down the dedicated callback backend, GTA/Talos traces should clearly show whether CE preserved or re-used that backend, and a quick resume on the same runtime-owned path must not reopen the `amd_fidelityfx_dx12!ffxQuery` deadlock family.
- If you touch official AMD FFX startup swapchain handling, verify the pass-through invariant explicitly: before a direct enabled `ffxConfigure` proves CE can safely mutate the path, create-swapchain hooks may latch startup arming and stage a Direct queue only as deferred takeover data. They must not refresh Present hooks, claim queue ownership, inspect official AMD FFX exports, retry hooks, run probes, capture, or submit separate overlay GPU work. Live Streamline/PostSL must still be quiesced immediately if it is active. Regression coverage should include `DXGISharedTest.ProtectedOfficialFFXStartupQuiescesCESideEffectsUntilDirectConfigure`, `DXGISharedTest.ProtectedOfficialFFXStartupDoesNotAllowSeparateOverlayOnlyBeforeProof`, `DXGISharedTest.ProtectedOfficialFFXStartupOverlayOnlyDoesNotBypassFGCooldownWithStagedQueue`, `DXGISharedTest.ProtectedOfficialFFXStartupPreservesBackendAcrossSwapchainChangeUntilProof`, `DXGISharedTest.ProtectedOfficialFFXStartupQuiescesLiveStreamlinePostSLImmediately`, and `CrashHandlerBinaryTest.HookDllContainsLazyExecRegressionStrings`.
- If you touch runtime-owned native-FSR overlay ownership or injected DX12 overlay suppression, verify the explicit native-FSR OFF teardown window too: while `HookHasRuntimeOwnedNativeFGPresentPath()` is still true, CE must not fall back to separate injected DX12 overlay GPU work on the runtime-owned FFX queue just because the temporary effective runtime label says `Off`. GTA/Talos traces should make that ownership visible: no resumed deadlock in `amd_fidelityfx_dx12!ffxQuery`, no cold callback-backend re-init on the same runtime-owned path, and no normal injected overlay reinit/submit path taking over that same FFX-owned queue during the explicit `enabled=0` teardown window unless ownership has truly ended.
- If you touch `hook/fg/fg_session_state.*` or move a decision under the planner/session layer, verify both sides: focused unit coverage for the planner/session output and the existing reducer/replay/publication compatibility suites that still depend on the old public contract.
- If you use `Overlay.enabled=false` as a diagnosis baseline, verify from the logs that there is actually no DX12 overlay/PostSL/startup-policy activity. Hidden overlay and passive observer-only are not equivalent.
- If you touch `Overlay.observer_only`, `Overlay.observer_policy_only`, or `Overlay.observer_startup_present_only`, verify the intended split explicitly: pure observer-only still has no pre-FG overlay submits, no early/PostSL callback install/use, no special Streamline synthetic/startup Present routing, and no startup-window Streamline mutation; observer-policy-only may restore only the Streamline startup-policy family while DX12/PostSL/startup-Present behavior stays passive; observer-startup-present-only may further restore only the remaining non-Streamline startup-Present probe pieces while PostSL callback install/use and rendering still stay passive, and Streamline-originated startup-handoff Presents must stay synthetic in observer mode.
- If you touch watchdog ownership or dump-trigger conditions, verify that helper heartbeats do not silently retarget the monitored thread and that explicit stall conditions still produce an automatic dump.
- If you touch watchdog ownership or dump-trigger conditions, also verify that an immediate dump request targeting the current render/present thread is handled asynchronously instead of trying to suspend/capture that same thread inline.
- If you touch watchdog ownership or dump-trigger conditions, also verify the one-shot latch and temp/rename contract: repeated immediate watchdog requests in one watchdog run must not rewrite the same dump path, and a failed/interrupted dump must not leave a zero-byte `.dmp`.
- If you touch external crash capture or `MiniDumpWriteDump` interception, verify both dump families explicitly: CE's own VEH/watchdog dumps still write to the session folder, and externally handled dumps (for example Rockstar / Streamline crash paths) get mirrored into the same session folder with source-hashed `external_<original-name>_<hash>.dmp` names instead of being stranded only in an external crash directory. If the target process handle is still usable, also verify the supplemental CE-owned artifact path: the same externally handled crash should additionally yield one `crash_external_<original-name>_<hash>.dmp` in the session folder. Repeated strong external crash signatures should produce one mirror plus one supplemental dump, log duplicate suppression afterward, and request one controlled termination only after at least three strong hits in 30 seconds after the supplemental dump was captured. Weak signatures may dedupe but must not force termination.
- If you touch Streamline startup activation, verify the retained-swapchain family explicitly: authoritative runtime-owned Streamline handoff must retain an activation swapchain before any startup bypass return, retained swapchains should be preferred while synthetic startup activation is pending or PostSL is active-but-unconfirmed, Streamline flush/ECL-expiry paths should request the DX12 activation service instead of calling PostSL with `nullptr`, and retained refs must be released on confirmation, FG off, swapchain invalidation/resize, lifecycle reset, replacement, and shutdown.
- If you touch Streamline stall detection, verify that top-level `Present1` traffic counts as forward progress alongside `Present`; otherwise `Present STALLED` can become a false positive on games/runtimes that switch entrypoints during DLSS activation.
- If you touch Streamline startup-window or state-signal logic, verify that the startup transition window is only armed by fresh activation/handoff edges and cannot be kept alive indefinitely by steady-state active `GetState` / `SetOptions` polls.
- If you touch startup-window extension or deferred-OFF churn handling, verify separately that extending the window does not reset the one-shot top-level startup-handoff Present latch; a later deferred OFF must not reopen a second promoted top-level Present in the same handoff.
- If you touch startup-window extension or deferred-OFF churn handling, also verify that the OFF-extension latch is still one-shot per churn burst. A later steady-state active `GetState` / `SetOptions` poll must not silently re-prime the extension latch and keep the startup window alive indefinitely during a post-FSR DLSS comeback.
- If you touch deferred startup-window OFF replay after a post-FSR comeback, verify both halves explicitly: half-armed explicit `SetOptions(ON)` post-FSR comebacks must keep stale OFF churn deferred past literal startup-window expiry, and once that comeback is already the live effective signal the stale buffered OFF must be dropped rather than replayed later into the recovered DLSS epoch.
- If you touch deferred startup-window OFF replay after a Streamline/DLSS startup more broadly, verify the pure-DLSS family too: a fresh explicit `all FG off -> DLSS FG` startup with `hadFSR=0` must not reactivate PostSL at startup-window expiry and then immediately replay a stale buffered `slDLSSGSetOptions(OFF)` on the next `GetState` poll before first confirmed render. GTA `20260421_204230` proved that the same stale-OFF seam can exist outside the older post-FSR family.
- If you touch SetOptions-owned Streamline runtime reduction or stale suppressed-OFF handling, verify that intentionally swallowed startup-protected `slDLSSGSetOptions(OFF)` churn does not still mutate CE's own live viewport/runtime state. GTA `20260421_213224` proved that this can be a separate seam from direct OFF replay: CE can log `Dropping stale suppressed slDLSSGSetOptions(OFF) ... startup is already stably active`, yet still later self-publish `runtime=STREAMLINE_NO_FG active=0` and tear the startup down if the local SetOptions reducer was already poisoned by the swallowed OFF.
- If you touch deferred startup-window OFF replay after a post-FSR comeback, also verify the short first-confirmed-startup-settling window explicitly: a stale `GetState` / `SetOptions(OFF)` churn edge must not tear the comeback back down immediately after the first `Post-SL overlay SUBMIT #1` while PostSL is still inside the confirmed-startup-settling guard.
- If you touch the confirmed-startup-settling guard itself, verify the exact boundary frame explicitly too: a post-FSR DLSS comeback that already reached `Post-SL overlay SUBMIT #8` must still remain startup-protected through that eighth confirmed frame, and must not immediately log `FG state transition ON->OFF via GetState` on the next stale runtime poll. Talos should continue past the same boundary into sustained PostSL submits.
- If you touch the post-settling runtime-state stabilization window, verify that stale OFF churn stays deferred through frames 9-12 after first confirmed PostSL render, and that the first post-settling `GetState OFF` is still suppressed during that window. GTA `20260422_132835` proved that dropping stale OFF immediately when settling ends can collapse the just-proven DLSS FG session. The stabilization phase intentionally does not widen broader startup-routing or cooldown behavior; it only extends Streamline stale-OFF protection.
- If you touch source-specific Streamline `GetState` OFF handling, verify the pure-DLSS frame 13-30 warmup-proof family separately from explicit `slDLSSGSetOptions(OFF)`: GetState OFF jitter may stay deferred until the PostSL warmup proof threshold, but deliberate SetOptions OFF suppression must not be widened by that rule. GTA `20260425_000339` proved that a GetState OFF at frame 13 can still collapse an otherwise submitting PostSL startup.
- If you touch Streamline feature-module discovery or direct-import fallbacks, verify that all `sl.*.dll` feature owners are considered and that repeated scans are idempotent. Talos `20260425_002642` proved that a 2D-menu DLSS FG disable can be missed if CE never observes the explicit `slDLSSGSetOptions(OFF)` edge and only polls active `slDLSSGGetState`.
- If you touch fresh module-load hooks, verify that the immediate load-notification inspection and the periodic hook-thread scan stay idempotent and agree on hook readiness. Talos `20260425_181251` still showed no Streamline OFF edge in the 2D menu, so future traces need to preserve the lookup/fallback/GetState diagnostics that prove whether the OFF call is missing or just bypassing one capture seam.
- If you touch deferred startup-window OFF replay after a post-FSR comeback, verify the later `GetState`-only startup family too: once the shared DX12 policy already proves `safePostFSRBootstrapPath=1` on a fresh authoritative Streamline handoff, stale suppressed OFF churn must stay deferred past startup-window expiry for that comeback as well. Otherwise GTA can activate PostSL on the fresh handoff queue and then immediately replay the old OFF on the next line before first confirmed render.
- If you touch heuristic FSR detection or queue-change/ECL-pattern activation, verify the fresh authoritative Streamline startup-handoff family too: on a fresh post-FSR Streamline handoff queue, CE must not relabel the path as `FSR_FG` while Streamline still reports `runtime=STREAMLINE_NO_FG active=0`. GTA `20260421_161500` proved that stale heuristic FSR on the fresh Streamline handoff queue can poison the later DLSS comeback back into the old unsafe `OFF->ON via GetState` / `synthetic re-entrant #1` / external `sl-sha-11cf43f.dmp` family.
- If you touch Streamline startup-handoff lifetime or explicit-activation provenance, verify the mixed-order post-FSR startup family too: a fresh authoritative Streamline handoff must stay `streamlineStartupHandoffPending=1` while synthetic startup is still half-armed, and a later real `slDLSSGSetOptions(ON)` must still upgrade the current live comeback to explicit provenance even if `GetState` surfaced `active=1` first. GTA `20260421_170319` proved that losing either half can recreate the same bad shape: false queue-change `FSR_FG` relabel on the fresh Streamline handoff queue, then `OFF->ON via GetState`, `Treating Streamline-originated Present as synthetic re-entrant #1`, and repeated external `sl-sha-11cf43f.dmp` dumps.
- If you touch post-FSR inactive recovery queue reuse, verify that a fresh authoritative Streamline handoff to a different non-origGame `scQueue` invalidates older `lastWorkingQ` proof from the previous DLSS epoch. Otherwise a failed later startup on the new queue can still make non-FG recovery reinitialize on the older queue and reopen `devRemoved=0x887A002B` / `ERR_GFX_STATE`.
- If you touch FG cooldown or late-ON preservation around post-FSR DLSS comeback, verify that an already active-but-unconfirmed PostSL startup path survives the remaining generic cooldown too. A later cooldown/scene-gap path must not drop `postSLActive` back to `0` while the same comeback is still half-armed, or GTA can restart the same comeback into a second `PostSL REACTIVATED` epoch before first confirmation and make the overlay look lost even though it eventually comes back.
- If you touch overlay reinit cooldown or dormant PostSL startup preservation, verify the pure-DLSS runtime-owned handoff family too: once synthetic PostSL startup is already half-armed, the overlay-reinit cooldown path itself must not force-clear that same startup and restart it into `PostSL REACTIVATED (epoch=2 ...)` before first confirmation. GTA `20260421_213224` proved that the main FG cooldown preservation rule alone is not sufficient if the parallel overlay-reinit cooldown branch still re-disables PostSL on the runtime-owned Streamline `scQueue`.
- If you touch PostSL bootstrap, dormant synthetic startup activation, or scene-gap cooldown logic, verify the fresh pure-DLSS runtime-owned handoff family too: once a fresh authoritative Streamline handoff has already moved pure-DLSS startup onto a new runtime-owned `scQueue`, PostSL must be able to rebuild torn-down overlay state on that new swapchain even if `ProcessFrame` is still active, and a large frametime gap must not inject a fresh scene-transition overlay cooldown while that same synthetic startup is still half-armed. GTA `20260421_223723` proved that otherwise CE can spend dozens of callback entries on `PostSL SKIP — state unavailable ... init=0 sync=0 ...` and then self-delay the first confirmed submit with `Scene transition detected ... cooldown 30 frames`, even though the startup would otherwise have confirmed much earlier.
- If you touch pure-DLSS startup-handoff lifetime, startup-settling protection, or scene-gap cooldown logic, verify the next narrower pure-DLSS family too: after a fresh runtime-owned Streamline handoff already reaches `PostSL CONFIRMED rendering` and the first `Post-SL overlay SUBMIT` lines, CE must still keep that same startup startup-protected through the short confirmed-startup-settling window. GTA `20260421_235555` proved that if CE clears the startup-handoff protection or allows a new scene-gap cooldown there, the next Streamline-originated Present can still fall back to `Treating Streamline-originated Present as synthetic re-entrant #1` and reopen the old patched-`dxgi!CDXGISwapChain::Present+0x5` crash family even though the first confirmed PostSL submits already succeeded.
- If you touch native-FSR/runtime-owned ownership latches together with a later explicit Streamline/DLSS comeback, verify that stale native-FSR Present ownership is really cleared once the explicit Streamline comeback has reclaimed the preserved non-origGame `scQueue`. GTA/Talos traces should not keep logging `runtime=DLSS_FG runtimeOwnedNativeFG=1` on that later explicit DLSS startup path just because the prior FFX teardown had not fully unwound yet.
- If you touch FFX hook refresh, export discovery, or periodic hook rescans, verify the stale-export family too: long late-session GTA/FSR teardown can leave the hook thread revalidating previously seen `ffxCreateContext` / `ffxDestroyContext` / `ffxConfigure` export addresses while the runtime is mutating or rebuilding those entrypoints. Validation must treat unreadable export addresses as normal churn and never read opcode bytes from them directly. Focused coverage should exercise the expected-detour, changed-detour, and unreadable-target cases.
- If you touch the startup-overlay post-resume gate, verify both candidate-foreground families explicitly: the exact swapchain window still works when it remains foreground, and a late no-FG startup handoff can also start the countdown on a usable same-process foreground window instead of latching forever on `Keeping overlay rendering deferred ... (remaining=0ms)`. The targeted diagnostics should make the active reason visible (`still waiting for a usable foreground window` vs `tracking usable same-process foreground window`).
- If you touch promoted Streamline startup-handoff Present routing, verify the active and staged observer paths separately: active mode may still need the selected handoff Present to reach the top-level CE processing path and return via the bypass/original DXGI Present path, but observer mode must not accidentally promote that Streamline-originated handoff Present once the staged seam has been narrowed back to the synthetic route.
- If you touch dormant PostSL startup activation, verify both startup families explicitly: pure DLSS startup must be able to promote PostSL even when Streamline only emits a very short synthetic Present burst, while post-FSR DLSS startup still waits for safe bootstrap evidence before PostSL fully activates. Safe post-FSR evidence can be the older wrapper/direct bootstrap path, or the newer 2D-menu proof where the fresh runtime-owned Streamline `scQueue` is also the live command queue and CE already tracks that queue's ECL submit path.
- If you touch post-FSR PostSL safe-bootstrap rules, verify the menu-only runtime-owned swapchain path too: after `FSR FG -> DLSS FG`, Streamline may already have moved to a fresh non-origGame `scQueue` and the live command queue may match it, but no SL wrapper queue may appear until 3D rendering resumes. In that shape, a tracked ECL submit path on the runtime-owned `scQueue` is the safety proof; `safeBootstrap=0` strands the overlay in the 2D menu.
- If you touch the pure-DLSS startup-window gating, verify both layers separately: real PostSL rendering must still defer while the startup window is active, and the gated PostSL callback itself must also stay dormant for the top-level-handoff wrapper-progress family until the startup window expires. Otherwise CE can still perturb Streamline just by entering the callback and spending the only decisive callback on warm-up.
- If you touch the black-window DLSS startup diagnostics, verify that the pure-DLSS startup-handoff family can request an immediate dump from wrapper-only forward progress even when top-level Present traffic vanishes before the normal 30-frame `SetOptions` stall detector or the 30-second freeze watchdog timeout would fire.
- If you touch when the startup transition window is cleared, verify that the first successful PostSL startup submit does not immediately lose startup-churn protection; a transient `ON->OFF->ON` right after `Post-SL overlay SUBMIT #1` must stay on the dormant-callback path instead of triggering a full OFF teardown.
- If you touch pure-DLSS PostSL submission routing, verify that once the selected live swapchain queue already resolves to the real/original D3D12 ECL entrypoint, CE uses that direct path instead of falling back to a virtual `ExecuteCommandLists` submit on the same queue.
- If you touch runtime-owned queue hook policy, verify both sides explicitly: native/runtime-owned FSR queues still avoid the old timing-sensitive hook path, while authoritative Streamline runtime-owned swapchain queues still expose enough ECL tracking for later DLSS handoffs.
- If you touch mixed Streamline/FFX create-swapchain queue classification, verify that current authoritative FFX ownership overrides stale Streamline provenance on the same non-origGame queue. Otherwise CE can accidentally keep a native/runtime-owned FSR queue on the `ExecuteCommandLists` detour path and reopen the old `amd_fidelityfx_dx12!ffxQuery` deadlock family even though the callback overlay bridge itself is correct.
- If you touch DXGI Streamline Present-routing detection or re-enable logic, verify the native-FSR/runtime-owned takeover window too: Streamline routing must stay disabled not only while the effective runtime label already says `FSR_FG`, but also during the explicit native-FSR OFF teardown window where FFX still owns presentation on the runtime-owned swapchain. Otherwise CE can silently re-attach Streamline's Present-hook chain in the middle of an FFX-owned handoff and reopen mixed-runtime Present conflicts even though queue-hook policy is already correct.
- If you touch create-swapchain queue capture or caller classification, verify that duplicate deep/inline/global capture of the same authoritative Streamline queue does not drop its hookable/runtime-owned identity, and also does not falsely re-arm the startup handoff window once the queue is already known.
- If you touch DXGI Present-hook refresh or repair logic, verify that later runtime-created live swapchains can still re-anchor Present/Present1 interception when the active Present path moves to a different vtable after startup.
- If you touch DX10/D3D10 classification or overlay setup, verify that D3D10 swapchains enter the shared DX10/DX11 `ProcessFrame` path and that the overlay binds an explicit swapchain backbuffer RTV instead of relying on whatever render target the app left bound.
- If you touch the DX10/DX11 capture-texture slot selector, remember that `ID3D10Query`/`ID3D11Query` EVENT queries return `DXGI_ERROR_INVALID_CALL` (0x887A0001), not `S_OK`, until they have been `End()`ed. Accepting only `S_OK` makes every freshly created slot look GPU-busy, so no copy is ever issued and capture wedges with zero frames and no diagnostics. Readiness must go through `ClassifyCaptureCopyQuerySlot` (`common/capture/capture_base.h`), gated on the per-slot `copyQueryIssued` flag; `CaptureBaseTest.NeverIssuedCopyQueryDoesNotBlockSlotReuse` and `CaptureBaseTest.SlotScanSucceedsWhenNoCopyQueryHasBeenIssuedYet` pin it. DX11 normally hides the defect behind fences, so exercise the no-fence path too. Slot starvation is now reported by `DX10Capture:`/`DX11Capture: No capture texture slot available (consecutive=...)`.
- If you touch any hook whose target is called from a hot render loop, do not rely on IAT patching alone. An optimizing compiler may hoist the `__imp_*` load out of the loop and keep the address in a register, so a patch applied after injection is never observed (`opengl_test.exe` caches `SwapBuffers` in `r13`; `opengl_legacy_test.exe` reloads it per iteration, which is the whole reason only one of them showed an overlay). Swap entry points are inline-hooked in `hook/opengl/opengl_hook_install.cpp` and log `OpenGL: Inline hook installed for <module>!<export>`; a `Inline hook failed ...` line means only IAT-routed callers are covered.
- Inline-hook trampolines must be allocated near their target. `AllocateTrampolinePool` picks the closest free block because the first free block above `target - 2GB` puts rewritten RIP-relative displacements out of range and fails installs that were previously fine (this is what kept `opengl32!wglSwapBuffers` and `wglSwapLayerBuffers` unhooked). `InlineHook: RIP-relative fixup out of range` is the symptom.
- `python .\testapp\run_tests.py --api dx10` covers D3D10 inject capture end to end (`DX10 Capture Initialized` plus `DX10Capture: [n] Copying to texture`). DX10 had no integration target at all before 2026-08-07, which is why a total capture wedge shipped unnoticed.
- If you touch D3D12 focus-loss or unfocused swapchain throttling, verify the x86 DX12 Alt+Tab/focus-loss family manually with irregular short/long intervals. The overlay must STAY VISIBLE whenever the window is visible (unfocused-but-visible included) — focus is NOT a reason to hide it. D3D12 must preserve Present pacing, preserve overlay backend/resources/state, and hold CE's direct swapchain backbuffer overlay/capture work ONLY when the swapchain is not presentable (occluded/iconic/zero-size); avoid using DXGI frame-latency waitables as the correctness gate; do not reintroduce `DO_NOT_WAIT`, overlay backend teardown, or focus-based overlay hiding. The legacy focus-edge counter is telemetry/DRED-window state only and is covered by `DXGISharedTest.D3D12FocusTransitionTelemetryTracksOnlyTheModeSwitchWindow`; it must never become a render gate. Other coverage includes `DXGISharedTest.D3D12FocusLossPreservesPresentPacing`, `DXGISharedTest.D3D12FocusLossFrameLatencyWaitableProbeIsDisabledForPresentPassthrough`, `DXGISharedTest.D3D12NonPresentableSwapchainHoldsBackbufferWork`, `DXGISharedTest.D3D12UnfocusedButVisibleSwapchainKeepsOverlayVisible`, `DXGISharedTest.D3D12FocusTransitionDeviceRemovalDumpRequestsOnlyOnceForRecentTransition`, `DXGISharedTest.D3D12NonPresentableHoldPolicyIsPresentPathAgnostic`, and `DXGISharedTest.IncompleteFocusLossFenceOnlyHoldsBackbufferWork`. DRED arming/dump and current v13 markers are pinned by `CrashHandlerBinaryTest.HookDllContainsLazyExecRegressionStrings`.
- If you touch x86 DX12 OSD text, keep `DXGISharedTest.X86Dx12TextUsesSolidGeometry`, `RendererSolidTextTest.PreferredSolidTextEmitsOnlySolidCommands`, and `FontAtlasTest.GlyphSpansReconstructQuantizedCoverageForPrintableAscii` green. A fresh runtime validation must cover both uncapped steady rendering and Alt+Tab on 32-bit DX12 before reintroducing any font SRV/root-resource read; other 32-bit graphics APIs and x64 DX12 do not establish safety for that driver path.
- If you change how FG mode transitions are interpreted, verify both routing behavior and visible overlay status behavior.
- If you change injection or overlay handoff behavior, verify the runtime flags and pseudo-overlay suppression path.
- Prefer fast focused unit tests while iterating, then run broader coverage before considering the work complete.
- After build or test infrastructure changes, verify both direct `unit_tests.exe` execution and the `python build.py --run-tests` path.
- FG switching, overlay routes, PostSL/FFX/Streamline transitions: run the FG flow scenarios (`--tests-only --flow-tests --run-tests --gtest-filter="Flow*"`, build.py.md) and add one that mirrors the user's sequence; they run the real hook and check CE's own coverage ledger against a physical-present tally (design: refactor-roadmap.md "FG flow harness").
- After build/test workflow changes, verify the focused iteration path too: `python build.py --run-tests --tests-only --skip-updates --gtest-filter=...` should stop before the expensive product builds and should show live compile/test progress instead of going silent for long periods.
- If `ProcessIPCTest.*` fails at the initial `Connect(1000)` assertion, first distinguish a real IPC regression from environment leakage: tests should be using unique override pipe names, and the override pipe security descriptor should allow the test process to open the client side for both read and write. A plain production pipe name can collide with running helpers and make the test result meaningless.
- If you touch perf CSV durability, verify that `perf_metrics_*.csv` gains rows during long-running and hang/crash sessions instead of relying on a clean-process shutdown to flush buffered data.
- If you touch A/V sync, CFR smoothness, WGC source-starvation, WGC encoder-overload cadence, app-audio source timing, or mux duration/probe logging, start with the deterministic fast zero-drift stimulus workflow: `tools/analysis/run_av_sync_matrix.py --fast-zero-drift` for synthetic quick evidence and `tools/analysis/analyze_capture_av.py --session-dir <logs> --json-out <report.json>` for real-session attribution. Add `--late-app-source-gate`, `--codec-finalization-pass`, `--short-stress`, `--full-matrix`, or `--long-soak` when the touched area warrants broader coverage. The triage report should separate source Present gaps / WGC source starvation / WGC encoder-limited judder / late app-source backlog from CE encoder/mux backpressure, probe/shutdown faults, process crashes, and audio/visual timeline faults. Use scenario-local `ce_logs` snapshots from the matrix runner for durable evidence; global `installed/captureengine/logs/<session>` folders can rotate away.
- If a real-world report records the same app-audio source to multiple tracks, also inspect `multi_app_audio_track_stall`, per-track stop summaries, and `App source gap silence` evidence. The supported fix direction is source-local silence padding and per-track cursor preservation, not disabling duplicate routing.
- If a real-world report says app audio sounds delayed despite exact final durations, inspect `Source primed ... lateStart`, `Late app source live join`, `qjoin/qjoinKeep`, started-source underruns, and crash/probe evidence. Exact final stream length is required but not sufficient for content sync.
- **`total_us` in `perf_metrics_*.csv` is not comparable across overlay routes, and comparing it that way
  invents performance problems that do not exist.** For D3D12 it is the whole `ProcessFrame` span
  (`dx12_hook_process_session_stage1_prepare_frame.cpp` sets `perfMetrics.qpcUs`, `FrameProcessSession::LogFrameMetrics`
  closes it), so it includes the overlay render only when the overlay draws on the **normal** route. On
  the PostSL and FFX present-callback routes the draw happens at a different call site and falls outside
  the span entirely; its cost is reported by `[OVERLAY COST] ... ceAvgUs=` instead. Session
  `20260920_225326` showed Strange Brigade at 104 us median against Talos at 12 us and looked like a 9x
  regression; within Talos alone `total_us` was 429 us over frames 2-20 on the normal route and collapsed
  to 6.5 us at the `OVERLAY HANDOFF ... route=post-sl prevRoute=normal` at present ~46. Adding Talos's
  own route counter back (`ceAvgUs=91`) gives 103 us against Strange Brigade's 104 us - the same cost,
  split across two counters in one title and combined into one in the other. Always check which route
  drew the overlay before comparing `total_us` between titles or across an FG transition. Note also that
  the sub-phase columns (`overlay_us`, `capture_us`, `render_us`, `execute_us`) are only populated when a
  PerfLogger debug sample is active, so an all-zero breakdown is normal and does not mean the work was
  free. DX11 (2026-10-17): the row of a DX11/DX10 present is `DXGIShared::DX11PresentPerfRow`
  (`hook/present/dx11_present_perf_row.h`), owned by CE's swapchain wrapper (`Present`, `Present1`) or
  by the DXGI detours on the real swapchain, `DXGIShared::DetourPresent` (`ExecutePresentCore`) and
  `DXGIShared::DetourPresent1`: `overlay_us`, `capture_us`, `overlay_gpu_us` (timestamp queries,
  CSV-only), `pre_present_us`, `present_call_us` (the down-call alone; `ExecutePresentCore` restarts it
  at each forward site, so a declined guarded Steam invoke and the SL route's frame-latency wait stay
  pre-present) and `post_present_us`; the hook log names the owner on each hook's first row and on
  changes (`[PERF CSV] present row of <hook>`; `DX11 present row of` before 2026-10-18). Until then
  `Present1` wrote no DX11 row at all and a real-swapchain DX11 `Present` only the `DetourPresent`
  catch-all (`total_us`, no CE columns), which unknown APIs still get. D3D12 (2026-10-18): both DXGI
  detours construct the same row object with `holdsInnerRow`; it hands `PerfLogger::LogFrame` a
  thread-local sink (`PerfLogger::SetInnerRowSink`), so the ProcessFrame row (logged before the Present,
  `total_us` still its span) is held and written after the down-call with `pre_present_us`,
  `present_call_us`, `post_present_us` and this present's `fps_limit_wait_us` (ProcessFrame's own value
  was the previous present's wait). `overlay_us` is the normal route's overlay CPU time (back-buffer
  lookup to submission end, `CompleteDrawSubmissionMetrics`), plus every PostSL draw on the thread
  (`PerfLogger::NoteDrawOutsideRow`, from `InvokePostSLCallbackForFinalOutputPresent`), which also adds to
  `total_us` unless the row's span already covers it; until 0.1.7422 it read 0 on PostSL routes. Still 0 on the
  FFX callback route, whose draw runs on AMD's thread. With no ProcessFrame row the held row is the catch-all (`total_us` = the whole hook, the forward included). A ProcessFrame row from
  a nested present on the same thread (Streamline's synchronous re-entry) is held by the outer row. Unit
  tests: `tests/test_dx11_present_perf_row.cpp` (`AHeldInnerRow...`, `AHoldingRow...`, `TheHoldEnds...`).
  D3D11 rows also carry `prerender_wait_us` (the CPU prerender wait of the present, not in `total_us`). The wrapper's real `Present` re-enters `DetourPresent`,
  whose routing returns (`ctx.inWrapperPresent`) before the core opens a row. The DX11 module's own
  `DetourDX11Present`/`DetourDX11Present1` were installed by no hook path after c99bb3a3 ("unify DXGI
  hooks") and were deleted on 2026-10-17 with `dx11_hook_oPresent*` and the helpers only they used.
- Present summary clocks (`hook/metrics/present_phase_clock.h`, 2026-10-17): the `[PERF] DX12 Present summary`
  line (`PerfLogger::CommitDebugSample`, every 32 samples of one present in 64) takes its wrapper phases
  (`swapchain_acquire`, `metrics_update`, `process_frame_external`, `fps_limiter`, `present_call`) from
  `ce::PresentPhaseClock`, which stamps only while the DX11 CSV row or this frame's debug sample needs it.
  From c5ed6479 (2026-10-12) to then the stamps were gated by the DX11-only CSV flag while the sample's
  fields were written anyway, so a D3D12 summary showed `now - 0` (absolute QPC microseconds cut to int32,
  arbitrary and often negative) for four phases and `swapchain_acquire avg=0.000`. `wrapper_total`,
  `process_frame`, `overlay_*`, `capture` and `csv_write` were always right (own stamps). Any such summary
  from a build before this is unusable for those five phases; the CSV rows were never affected.
- `perf_metrics_*.csv` now has an appended `qpc_delta_us` column. Existing readers should ignore unknown trailing columns; new stutter triage should prefer `qpc_delta_us` over recomputing gaps when present.
- Post-mux audio deltas at or below one audio sample or one mux timebase tick are informational rounding evidence, not strict warnings. Larger `Post-mux audio duration mismatch` lines remain strict.

## Useful Commands
```powershell
python build.py --verify --skip-updates
python build.py --run-tests --skip-updates
python build.py --run-tests --tests-only --skip-updates --gtest-filter=DXGISharedTest.*
python build.py --sanitize --run-tests --skip-updates
python build.py --run-integration-tests --skip-updates
python build.py --full-integration --skip-updates

& ".\tests\unit_tests.exe" --gtest_list_tests
& ".\tests\unit_tests.exe"
& ".\tests\unit_tests.exe" --gtest_filter=ConfigTest.ParseOverlayInclusionOptions:ConfigOverrideTest.SimpleOverride:SharedDefsTest.OverlayConfigSeqlockPublishesStableSnapshot
& ".\tests\unit_tests.exe" --gtest_filter=DX12FGTraceReplayTest.*
& ".\tests\unit_tests.exe" --gtest_filter=OverlayFGStatusPublicationTest.*

python .\testapp\run_tests.py --api dx9 --arch both --tests 1 --duration 5 --min-frames 60
python .\testapp\run_tests.py --api all --arch both --tests 1 --duration 5 --min-frames 60

python .\tools\tools/analysis/run_av_sync_matrix.py --fast-zero-drift --keep-going
python .\tools\tools/analysis/run_av_sync_matrix.py --codec-finalization-pass --keep-going
python .\tools\tools/analysis/run_av_sync_matrix.py --short-stress --keep-going
python .\tools\tools/analysis/run_av_sync_matrix.py --sync-smoothness-gate --keep-going
python .\tools\tools/analysis/run_av_sync_matrix.py --late-app-source-gate --keep-going
python .\tools\tools/analysis/run_av_sync_matrix.py --wgc-overload-gate --keep-going
python .\tools\tools/analysis/run_av_sync_matrix.py --full-matrix --include-source-stall --keep-going
python .\tools\tools/analysis/run_av_sync_matrix.py --long-soak --long-soak-minutes 40
python .\tools\tools/analysis/run_av_sync_matrix.py --capture-methods wgc,inject --codecs alac --fps 60 --duration-sec 7
python .\tools\tools/analysis/analyze_capture_av.py --session-dir .\installed\captureengine\logs\<session> --json-out .\installed\captureengine\logs\<session>\av_triage_report.json
python .\tools\tools/analysis/analyze_capture_av.py --session-dir .\installed\captureengine\logs\<session> --recording-id r0001 --capture <capture.mkv> --metadata-only --ffprobe <ffprobe path resolved from the discovery manifest, see debug-tools.md>

powershell -ExecutionPolicy Bypass -File .\analysis\analyze_dump.ps1 .\installed\captureengine\logs\<session>\<dump>.dmp
```

For a multi-recording session, select the immutable recording ID or exact media log before attaching one capture. Attached captures honor the same scan mode as standalone analysis: the default/full scan performs authoritative packet coverage and decoded-audio endpoint checks, while `--metadata-only` performs only the fast stream/container probe and is explicitly non-authoritative. Metadata-only results must not create audio/visual timeline faults or claim exact endpoints; use the full scan or decoded matrix gate when exact capture integrity is required.

## Dump Analysis Notes
- Windows-host builds now emit sidecar `.pdb` files via clang CodeView debug info plus `lld` PDB emission, so `cdb.exe`, WinDbg, and Visual Studio can load native symbols without switching the build to MSVC.
- `analysis/analyze_dump.ps1` now prefers dump-local archived symbols under `<dump-dir>\symbols\captureengine` first, then falls back to repo-local symbol locations in `installed/captureengine`, `tests`, and `installed/testapp`.
- The helper also adds a Microsoft symbol-server cache under `build/symbols-cache` by default so system DLL frames resolve more reliably.
- `SetCrashDumpDirectory()` now snapshots the current CE runtime PE/PDB set into `<session-log-dir>\symbols\captureengine\` so later dump analysis is not tied to whatever binaries happen to be installed after future rebuilds.
- Direct CE crash dumps now use richer `MiniDumpWriteDump` flag sets first, including thread info, unloaded modules, handle data, process-thread data, and full-memory metadata, with compatibility fallbacks if a target process rejects the richer combination.
- The injected hook now also mirrors successful in-process external `MiniDumpWriteDump` calls into the active CE session folder when the original dump path lives elsewhere. This is intended for fast-crash families that are handled by the game/runtime rather than CE's own unhandled-exception path.
- Legacy standalone `.dbg` files are not produced; `.pdb` is now the intended Windows symbol format in this repo.

### The one crash class no CE handler can ever record

`__fastfail(code)` compiles to `int 29h`. The kernel builds the exception record with `FirstChance = FALSE`, so
**user-mode dispatch is skipped entirely**: no vectored handler, no SEH frame and no unhandled-exception filter
runs. CE installs all three and none of them can fire. The process is simply gone with exit code `0xC0000409`
(`STATUS_STACK_BUFFER_OVERRUN`), whatever subcode raised it — a `/GS` cookie check, a CFG indirect-call check, or
the UCRT's `abort()` (`FAST_FAIL_FATAL_APP_EXIT`, the subcode an unhandled C++ exception reaching `std::terminate`
produces).

Consequences, and what CE does about them:

- **CE's session directory will contain no dump.** Do not read that as "CE was not involved" — read the exit code.
  `ce::crash_dump_policy::DescribeProcessExitCodeClass` names the class, and the injector's exit line carries it.
- **WER is the only recorder.** `ce::wer_dump_adoption` claims WerFault's dump for the tracked pid and moves it into
  the session directory as `crash_wer_<image>_pid<pid>.dmp`, looking in the per-image `DumpFolder`, the global
  `DumpFolder`, then `%LOCALAPPDATA%\CrashDumps`. WerFault runs after the target is gone and takes seconds for a
  large game, so the claim is retried on the injector's normal poll ticks (never a sleep) until it lands or the
  60 s window expires, and "WerFault has finished" is proven by an exclusive open, not by elapsed time.
- **LocalDumps is an `HKEY_LOCAL_MACHINE` key.** CE used to write the same values under HKCU as a "last resort" for
  exactly this case; WER never read them. Session `20260919_154534` proves it directly — the HKCU key for
  `witcher3.exe` named the CE session directory and WER still wrote to `%LOCALAPPDATA%\CrashDumps`. Those writes
  are gone, and the controller purges the per-game leftovers (they embedded the user's own paths) on startup.
- **`SEM_NOGPFAULTERRORBOX` is no longer set.** It makes the default `UnhandledExceptionFilter` terminate without
  invoking WER at all, which is the opposite of what the WER registration exists for. The report UI stays suppressed
  through `WerSetFlags`' queueing flag. This matches the rule the build itself already followed
  (`tools/build/build_common.py`).
- If no dump turns up anywhere, the injector logs the exact elevated one-liner that enables LocalDumps machine-wide.

Reading such a dump: `.ecxr` reports `Subcode: 0x7 FAST_FAIL_FATAL_APP_EXIT`, and the frame below the `int 29h` is
the CRT `abort()`/`std::terminate` pair, so the interesting frame is the third one down.

## Logging Guidance
- **Every thread CE starts carries a name** (`common/platform/thread_label.h`, M21): `ce::platform::NameCurrentThread`
  at the thread entry (`NameMediaThread` in the media role adds the recording id). Names are the system thread
  description, so dumps, WPA, Process Explorer and `crash.log` (`Faulting thread tid=... name='...'`, written by the
  dump worker) attribute a crash or hang to its role when several roles share one process. New threads get a name too.
- **In-process residue:** `[MediaTeardown] residue sessions=K handles=+N threads=+N gdi=+N user=+N private=+X MiB
  vram=+Y MiB` when the last thread-transport media session is closed (`runtime/children/process_residue.h`,
  host children), `[RuntimeTeardown] residue ...` when a runtime is destroyed. The first idle transition of a process
  absorbs one-time caches; growth across later ones is a leak. `tools/run_sdk_outside_repo.py` prints them per round
  (`--strict-residue` fails on counted growth after round one).
- **A log sink inside an injected DLL must be one CE owns.** Never write to the host process's `stdout`/`stderr`:
  they belong to the game, and an inherited pipe with no live reader blocks `WriteFile` forever, freezing whichever
  game thread happened to log (DOOM Eternal `20260819_034454` — the present thread, wedged in `NtWriteFile` inside
  `FpsLimiter::Apply`, with every other layer thread stacked behind it on the CRT stream lock).
  `VulkanSwapchainImagePolicySourceTest.LayerNeverWritesToTheHostStandardStreams` enforces this for the layer.
- **Log privacy is enforced centrally; do not bypass it.** Every funnel scrubs lines before they reach disk or the
  SHM ring: `ce::privacy::RedactUserAccountComponents` masks `\Users\<account>` path components (length-preserving
  `*` fill — redaction must never grow a formatted line, because funnels format into fixed-capacity buffers) inside
  `common/logging/logging.cpp` (`Log`), `hook/runtime/hook_common.cpp` (`LogToFileAtomic`, covering hook_debug/nvngx logs and
  the logger-service SHM consumer), and the Vulkan layer's `EarlyLog`/`LayerLog`/incompatible-discovery report.
  User-configured output paths additionally collapse to root + leaf via `ce::privacy::CollapsePathForLog` at the
  video-encoder/audio-only/screenshot/reserved-output call sites, so a shared log shows `H:\...\capture_*.mkv`,
  never private folder names. Hardware model, game process names, PIDs, and timestamps stay logged deliberately:
  high diagnostic value, not directly identifying. Regression coverage: `tests/test_log_privacy.cpp`.
  Last verified 2026-08-23.
- **One log file per role, also inside one process (DR-40, 2026-10-20).** `ce::log::OpenSink(path)` opens a role's
  file (same header as `Log_Init`); `ce::log::SinkScope` binds it to the calling thread; unbound threads write the
  process log. A role running on a runtime thread gets its sink from the thread host, named like its helper's file
  (`GetProcessLogFileName`), and every thread a role starts must take `ce::log::CurrentSink()` at creation and bind it
  inside (inject: WMI sink, ETW consumer, poller, delayed injection; media: `MediaSessionBinding` binds the session's
  sink). The level stays process-wide; only a process that owns itself calls `Log_SetLevel`. A thread that forgets the
  binding writes the runtime log instead of the role file: wrong file, never a crash. Tests: `tests/test_log_sinks.cpp`.
- **A thread that logs never waits for a file (2026-12-18).** `common/logging/log_file_writer.h`: `Append` queues the line,
  one writer thread per file hands it to the system, normally within a millisecond. Before, every `Log()` wrote and flushed
  under the process-wide lock, and one write of 1110 ms froze the encoder thread for that long. A log is complete after
  `Log_Shutdown` or with the last reference to its sink; tests read it only then. A crashing process flushes the
  process log and every open sink (`OpenWriters`) for up to 0.5 s in all before its dump (`Log_FlushBeforeCrashDump`,
  `CrashPreDumpStage::Flush`, after the keyboard hook's `Release`; the main process only since 2026-12-22); a process killed from outside or by a fail-fast can lose its last
  millisecond. `[LOGGING] Writing this file took N ms` explains hitches other programs had at that moment. A game's
  own threads hand their lines to the logger through shared memory, see "Hook log line format".
- Prefer logs that make transition and ownership changes reconstructible later.
- Keep logs specific enough to compare traces across regressions.
- Rate-limit logs in per-frame paths so diagnosis stays useful instead of turning into noise.
- When the runtime is inferring state from weak evidence, bias toward adding more diagnostics before adding more heuristics.

## Open Questions / Stale-Risk
- Stale risk is medium because tests and logs evolve along with the runtime.
- `Overlay.observer_only` and `Overlay.observer_policy_only` span config, shared-memory, DX12, DXGI, and Streamline hook paths, so stale risk increases quickly if only one side gets updated.
- If a DX12 or FG bug fix lands without new coverage or better logs, this page should be revisited immediately.
